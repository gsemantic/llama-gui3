// agent_mode.cpp — News Rewriter как режим агента в основном чате.
//
// Каркас повторяет tim_coder (on_message/on_stop/is_busy/render_extras), но
// ядро цикла берётся из скопированного src/agent_core, а предметные
// инструменты — из news_tools.cpp. ImGui вызывается ТОЛЬКО в render_extras
// (UI-поток); on_message может выполняться в потоке отправки чата.
#include "agent_mode.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

#include "agent_bridge.h"
#include "agent_core/agent.h"
#include "agent_core/compaction.h"
#include "agent_core/json.h"
#include "agent_core/skills.h"
#include "agent_core/tools.h"
#include "config_store.h"
#include "worker.h"

#include "imgui.h"

namespace news_rewriter {
namespace {

namespace fs = std::filesystem;

std::mutex g_busy_mutex;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_cancel{false};

std::string host_setting(const std::string& key, const std::string& def) {
    LlamaPluginHost* host = agent_bridge::host();
    const LlamaHostApi* api = agent_bridge::api();
    if (!host || !api || !api->settings_get) return def;
    char* v = api->settings_get(host, key.c_str());
    if (!v) return def;
    std::string s(v);
    if (api->free_string) api->free_string(host, v);
    // settings_get отдаёт значение как хранится: строки бывают в кавычках.
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"')
        s = s.substr(1, s.size() - 2);
    return s.empty() ? def : s;
}

int host_setting_int(const std::string& key, int def) {
    const std::string s = host_setting(key, "");
    if (s.empty()) return def;
    try {
        return std::stoi(s);
    } catch (...) {
        return def;
    }
}

double host_setting_double(const std::string& key, double def) {
    const std::string s = host_setting(key, "");
    if (s.empty()) return def;
    try {
        return std::stod(s);
    } catch (...) {
        return def;
    }
}

bool host_setting_bool(const std::string& key, bool def) {
    const std::string s = host_setting(key, "");
    if (s.empty()) return def;
    return s == "1" || s == "true" || s == "on" || s == "yes";
}

std::string resolve_skills_dir() {
    const std::string from_setting = host_setting("news_rewriter.agent.skills_dir", "");
    if (!from_setting.empty()) return from_setting;

    LlamaPluginHost* host = agent_bridge::host();
    const LlamaHostApi* api = agent_bridge::api();
    if (host && api && api->path_plugins_dir) {
        const char* pd = api->path_plugins_dir(host);
        if (pd && *pd) return std::string(pd) + "/news_rewriter/skills";
    }
#ifdef NEWS_REWRITER_SKILLS_DIR
    return std::string(NEWS_REWRITER_SKILLS_DIR);
#else
    return std::string("skills");
#endif
}

// Рабочий каталог агента: здесь живут снапшоты страниц и служебные файлы,
// которые видят файловые инструменты (read/list/glob/grep). Путь считает
// agent_bridge, чтобы инструменты и цикл агента смотрели в один каталог.
std::string resolve_work_dir() {
    const std::string dir = agent_bridge::agent_root();
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

// Лимиты текущей модели из каталога хоста (0 — хост не сообщил).
void read_model_limits(long long* context, long long* max_output) {
    if (context) *context = 0;
    if (max_output) *max_output = 0;
    LlamaPluginHost* host = agent_bridge::host();
    const LlamaHostApi* api = agent_bridge::api();
    if (!host || !api || !api->model_current) return;
    const size_t need =
        offsetof(LlamaHostApi, model_current) + sizeof(api->model_current);
    if (static_cast<size_t>(api->size) < need) return;

    char* raw = api->model_current(host);
    if (!raw) return;
    const std::string s(raw);
    if (api->free_string) api->free_string(host, raw);

    tim::Json j;
    std::string err;
    if (!tim::Json::parse(s, j, &err)) return;
    long long c = j.get("context").as_int(0);
    if (c <= 0) c = j.get("context_window").as_int(0);
    if (context) *context = c;
    if (max_output) *max_output = j.get("max_output").as_int(0);
}

char* on_message(LlamaPluginHost* host, const char* user_message, void* user_data) {
    (void)host;
    (void)user_data;
    LlamaPluginHost* h = agent_bridge::host();
    const LlamaHostApi* api = agent_bridge::api();
    if (!h || !api) return strdup("error: plugin not initialized");

    std::lock_guard<std::mutex> lk(g_busy_mutex);
    g_busy.store(true);
    g_cancel.store(false);
    // Долгие инструменты (генерация изображения ждёт хост кусками по 250 мс)
    // видят кнопку Стоп: без этого ожидание нельзя прервать.
    tim::is_cancelled = []() { return g_cancel.load(); };
    // Сброс busy при любом выходе, включая исключение (иначе кнопка «Стоп»
    // и признак занятости остались бы навсегда).
    struct BusyGuard {
        ~BusyGuard() { g_busy.store(false); }
    } busy_guard;

    tim::AgentConfig cfg;
    cfg.root = resolve_work_dir();
    cfg.skills_dir = resolve_skills_dir();
    cfg.max_steps = host_setting_int("news_rewriter.agent.max_steps", 24);
    if (cfg.max_steps <= 0) cfg.max_steps = 24;

    const std::string textual = host_setting("news_rewriter.agent.textual_tool_calls", "1");
    cfg.textual_tool_calls = (textual == "1" || textual == "true" || textual == "on");

    cfg.compact_enabled = host_setting_bool("news_rewriter.agent.compact_enabled", true);
    cfg.compact_threshold =
        host_setting_double("news_rewriter.agent.compact_threshold", 0.75);
    cfg.compact_keep_turns =
        host_setting_int("news_rewriter.agent.compact_keep_turns", 4);
    read_model_limits(&cfg.context_window, &cfg.max_output_tokens);

    const std::string msg = user_message ? user_message : "";

    cfg.history = tim::g_history;
    tim::Json working_history = tim::Json::array();
    cfg.history_out = &working_history;

    cfg.log = [](const std::string& m) {
        LlamaPluginHost* hh = agent_bridge::host();
        const LlamaHostApi* aa = agent_bridge::api();
        if (hh && aa && aa->log)
            aa->log(hh, LLAMA_LOG_INFO, ("news_rewriter agent: " + m).c_str());
    };
    cfg.push_event = [](const std::string& m) {
        LlamaPluginHost* hh = agent_bridge::host();
        const LlamaHostApi* aa = agent_bridge::api();
        if (hh && aa && aa->agent_mode_push_event)
            aa->agent_mode_push_event(hh, m.c_str());
    };

    tim::Agent agent(h, api, cfg);
    std::string result = agent.run(msg, g_cancel);

    {
        std::lock_guard<std::mutex> hist_lk(tim::g_history_mtx);
        if (working_history.is_array()) tim::g_history = working_history;
        bool already_saved = false;
        if (tim::g_history.size() > 0) {
            const tim::Json& last = tim::g_history.at(tim::g_history.size() - 1);
            already_saved =
                last.get("role").as_string_or("") == "assistant" &&
                last.get("content").as_string_or("") == result;
        }
        if (!already_saved) {
            tim::Json a = tim::Json::object();
            a.set("role", tim::Json(std::string("assistant")));
            a.set("content", tim::Json(result));
            tim::g_history.push_back(a);
        }
    }
    tim::save_history();

    return strdup(result.c_str());
}

void on_stop(LlamaPluginHost* host, void* user_data) {
    (void)host;
    (void)user_data;
    g_cancel.store(true);
}

int is_busy(LlamaPluginHost* host, void* user_data) {
    (void)host;
    (void)user_data;
    return g_busy.load() ? 1 : 0;
}

void render_extras(LlamaPluginHost* host, void* user_data) {
    (void)user_data;
    Worker* worker = agent_bridge::worker();
    if (!worker) return;
    const WorkerState st = worker->snapshot();
    const ConfigStore* store = agent_bridge::config_store();
    const int sources = store
        ? static_cast<int>(store->get().sources.size()) : 0;

    ImGui::Separator();
    if (g_busy.load()) {
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.0f, 1.0f), "Агент: работает…");
        ImGui::SameLine();
    }
    ImGui::TextDisabled(
        "News Rewriter: %s | источников: %d | задач: %d | готово: %d, ошибок: %d",
        st.running ? "обход идёт" : "простаивает", sources, st.pending_tasks,
        st.done_count, st.error_count);
    if (!st.last_message.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("| %s", st.last_message.c_str());
    }

    if (st.running) {
        if (ImGui::SmallButton("Остановить обход")) {
            worker->post(Command{CmdType::Stop});
        }
    } else if (ImGui::SmallButton("Обойти сейчас")) {
        worker->post(Command{CmdType::RunNow});
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Открыть окно News Rewriter")) {
        if (host && agent_bridge::api() && agent_bridge::api()->command_execute)
            agent_bridge::api()->command_execute(host, "news_rewriter_open");
    }

    // Мини-форма главных параметров рерайта прямо в чате. Пишет в тот же
    // ConfigStore, что окно и агент, поэтому значения не расходятся.
    ConfigStore* store_mut = agent_bridge::config_store();
    if (store_mut && ImGui::TreeNode("Параметры рерайта##nr_agent_rewrite")) {
        static char lang[64] = "";
        static char tone[160] = "";
        static int max_words = 0;
        static std::uint64_t form_gen = static_cast<std::uint64_t>(-1);
        const std::uint64_t gen_now = store_mut->generation();
        if (gen_now != form_gen) {
            const Config cfg = store_mut->get();
            std::snprintf(lang, sizeof(lang), "%s", cfg.rewrite.language.c_str());
            std::snprintf(tone, sizeof(tone), "%s", cfg.rewrite.tone.c_str());
            max_words = cfg.rewrite.max_words;
            form_gen = gen_now;
        }
        ImGui::SetNextItemWidth(70.0f);
        ImGui::InputText("Язык##nr_agent_lang", lang, sizeof(lang));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.0f);
        ImGui::InputText("Тон##nr_agent_tone", tone, sizeof(tone));
        ImGui::SetNextItemWidth(90.0f);
        ImGui::InputInt("Слов##nr_agent_words", &max_words);
        if (max_words < 0) max_words = 0;
        if (ImGui::Button("Применить параметры##nr_agent_apply")) {
            Json patch = Json::object();
            Json rewrite = Json::object();
            rewrite["language"] = lang;
            rewrite["tone"] = tone;
            rewrite["max_words"] = max_words;
            patch["rewrite"] = rewrite;
            std::string error;
            if (store_mut->patch(patch, &error)) {
                form_gen = store_mut->generation();
            }
        }
        ImGui::TreePop();
    }
}

} // namespace

void register_agent_mode(LlamaPluginHost* host, const LlamaHostApi* api) {
    if (!host || !api || !api->agent_mode_register) return;

    static LlamaPluginAgentMode mode = {};
    mode.name = "news_rewriter";
    mode.display_name = "News Rewriter";
    mode.on_message = on_message;
    mode.on_message_ex = nullptr;
    mode.render_extras = render_extras;
    mode.user_data = nullptr;
    mode.on_stop = on_stop;
    mode.is_busy = is_busy;
    api->agent_mode_register(host, &mode);
    if (api->log)
        api->log(host, LLAMA_LOG_INFO,
                 "news_rewriter: agent mode registered (News Rewriter)");
}

void shutdown_agent_mode() {
    g_cancel.store(true);
    // Дождаться хода, чтобы колбэки llm_chat_stream не пришли в выгруженный код.
    for (int i = 0; i < 100 && g_busy.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

} // namespace news_rewriter
