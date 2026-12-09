// plugin_main.cpp — точка входа плагина tim_coder.
//
// Самодостаточный плагин-агент: экспортирует 5 функций ABI и регистрирует
// режим агента "tim_coder". Вся логика — в agent.cpp/tools.cpp/skills.cpp.
#include "plugins/plugin_api.h"

#include "agent.h"
#include "tools.h"

#include "imgui.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

namespace {

LlamaPluginHost* g_host = nullptr;
const LlamaHostApi* g_api = nullptr;

namespace fs = std::filesystem;

static std::atomic<uint64_t> g_session_seq{0};

struct SessionLogger {
    std::mutex mtx;
    std::ofstream out;
    std::string dir;
    std::string path;
    bool enabled = false;
    bool session_open = false;

    const std::string& log_path() const { return path; }

    std::string data_dir() const {
        if (g_api && g_api->path_data_dir) {
            const char* p = g_api->path_data_dir(g_host);
            if (p && *p) return std::string(p);
        }
        return std::string(".");
    }

    bool start(const std::string& user_message, const std::string& root,
               const std::string& skills_dir, int max_steps) {
        std::lock_guard<std::mutex> lk(mtx);
        dir = data_dir() + "/tim_coder/sessions";
        std::error_code ec;
        fs::create_directories(dir, ec);

        auto now = std::chrono::system_clock::now();
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
        localtime_r(&t, &tm);

        // Если сессия уже открыта — не создаём новый файл, а дописываем ход.
        if (session_open && out.is_open()) {
            enabled = true;
            out << "\n=== turn ===\n";
            out << "time: " << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "\n";
            out << "user_message: " << user_message << "\n";
            out << "root: " << root << "\n";
            out << "skills_dir: " << skills_dir << "\n";
            out << "max_steps: " << max_steps << "\n";
            out << "=========================\n\n";
            out.flush();
            return false;
        }

        // Новая сессия: создаём лог-файл.
        std::ostringstream name;
        name << "session_" << std::put_time(&tm, "%Y%m%d_%H%M%S") << "_"
             << g_session_seq.fetch_add(1) << ".log";
        path = dir + "/" + name.str();

        out.open(path, std::ios::out | std::ios::trunc);
        if (!out) return false;
        enabled = true;
        session_open = true;

        out << "=== tim_coder session ===\n";
        out << "started: " << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "\n";
        out << "user_message: " << user_message << "\n";
        out << "root: " << root << "\n";
        out << "skills_dir: " << skills_dir << "\n";
        out << "max_steps: " << max_steps << "\n";
        out << "log_file: " << path << "\n";
        out << "=========================\n\n";
        out.flush();

        prune_locked();
        return true;
    }

    void log(const std::string& m) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!enabled || !out.is_open()) return;
        auto now = std::chrono::system_clock::now();
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
        localtime_r(&t, &tm);
        out << "[" << std::put_time(&tm, "%H:%M:%S") << "] " << m << "\n";
        out.flush();
    }

    void shutdown() {
        std::lock_guard<std::mutex> lk(mtx);
        if (out.is_open()) {
            out << "\n=== session closed ===\n";
            out.flush();
            out.close();
        }
        enabled = false;
        session_open = false;
    }

    void finish(const std::string& result) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!enabled || !out.is_open()) {
            enabled = false;
            return;
        }
        auto now = std::chrono::system_clock::now();
        std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
        localtime_r(&t, &tm);
        out << "[" << std::put_time(&tm, "%H:%M:%S") << "] TURN RESULT: "
            << result << "\n";
        out << "\n=== turn end ===\n";
        out.flush();
        // Файл не закрываем: сессия продолжается до выгрузки плагина.
    }

private:
    void prune_locked() {
        std::vector<std::string> files;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(dir, ec)) {
            if (!e.is_regular_file()) continue;
            std::string fn = e.path().filename().string();
            if (fn.rfind("session_", 0) != 0) continue;
            if (fn.size() < 5 || fn.substr(fn.size() - 4) != ".log") continue;
            files.push_back(fn);
        }
        std::sort(files.begin(), files.end());
        if (files.size() <= 20) return;
        size_t to_delete = files.size() - 20;
        for (size_t i = 0; i < to_delete; ++i) {
            fs::remove(dir + "/" + files[i], ec);
        }
    }
};

static SessionLogger g_session_logger;

static LlamaPluginWindow* g_window = nullptr;
static LlamaPluginMenu* g_menu = nullptr;

struct TimMetrics {
    std::atomic<long long> prompt_tokens{0};
    std::atomic<long long> completion_tokens{0};
    std::atomic<int> sessions{0};
    // Токены prompt последнего обращения к модели (≈ размер контекста).
    std::atomic<long long> last_prompt_tokens{0};
    // Максимальный prompt за текущую сессию — «расход» окна.
    std::atomic<long long> peak_prompt_tokens{0};
    // Размер окна контекста текущей модели (токены), кэш из хоста.
    std::atomic<long long> context_window{0};
};
static TimMetrics g_metrics;

// История диалога в рамках текущей работы плагина (память между сообщениями).
// tim::tim::g_history используется (см. tools.cpp)

std::mutex g_busy_mutex;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_cancel{false};

std::string get_setting(const std::string& key, const std::string& def) {
    if (!g_api || !g_api->settings_get) return def;
    char* v = g_api->settings_get(g_host, key.c_str());
    if (!v) return def;
    std::string s(v);
    if (g_api->free_string) g_api->free_string(g_host, v);
    return s.empty() ? def : s;
}

std::string resolve_skills_dir() {
    std::string s = get_setting("tim_coder.skills_dir", "");
    if (!s.empty()) return s;
    if (g_api && g_api->path_plugins_dir) {
        const char* pd = g_api->path_plugins_dir(g_host);
        if (pd && *pd) return std::string(pd) + "/tim_coder/skills";
    }
#ifdef TIM_CODER_SKILLS_DIR
    return std::string(TIM_CODER_SKILLS_DIR);
#else
    return std::string("skills");
#endif
}

char* on_message(LlamaPluginHost* host, const char* user_message, void* user_data) {
    (void)host; (void)user_data;
    if (!g_api || !g_host) return strdup("error: plugin not initialized");

    std::lock_guard<std::mutex> lk(g_busy_mutex);
    g_busy.store(true);
    g_cancel.store(false);

    tim::AgentConfig cfg;
    cfg.root = get_setting("tim_coder.project_root", ".");
    cfg.skills_dir = resolve_skills_dir();
    cfg.max_steps = 30;
    // Текстовый fallback вызовов — по умолчанию ВЫКЛ. Быстро включить:
    // настройка tim_coder.textual_tool_calls=1 или env
    // TIM_CODER_TEXTUAL_TOOL_CALLS=1.
    {
        std::string tv = get_setting("tim_coder.textual_tool_calls", "1");
        if (tv.empty()) {
            if (const char* e = std::getenv("TIM_CODER_TEXTUAL_TOOL_CALLS")) tv = e;
        }
        cfg.textual_tool_calls = (tv == "1" || tv == "true" || tv == "on");
    }

    const std::string msg = user_message ? user_message : "";
    bool new_session = g_session_logger.start(msg, cfg.root, cfg.skills_dir, cfg.max_steps);

    if (new_session) {
        ++g_metrics.sessions;
        g_metrics.last_prompt_tokens.store(0, std::memory_order_relaxed);
        g_metrics.peak_prompt_tokens.store(0, std::memory_order_relaxed);
    }
    cfg.history = tim::g_history;
    cfg.on_usage = [](long long p, long long c) {
        g_metrics.prompt_tokens.fetch_add(p, std::memory_order_relaxed);
        g_metrics.completion_tokens.fetch_add(c, std::memory_order_relaxed);
        g_metrics.last_prompt_tokens.store(p, std::memory_order_relaxed);
        long long cur = g_metrics.peak_prompt_tokens.load(std::memory_order_relaxed);
        while (p > cur &&
               !g_metrics.peak_prompt_tokens.compare_exchange_weak(
                   cur, p, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    };

    cfg.log = [](const std::string& m) {
        if (g_api && g_api->log)
            g_api->log(g_host, LLAMA_LOG_INFO, ("tim_coder: " + m).c_str());
        g_session_logger.log(m);
    };
    cfg.push_event = [](const std::string& m) {
        if (g_api && g_api->agent_mode_push_event)
            g_api->agent_mode_push_event(g_host, m.c_str());
    };

    tim::Agent agent(g_host, g_api, cfg);
    std::string result = agent.run(msg, g_cancel);

    // Сохраняем ход в историю диалога (чтобы агент помнил предыдущие вопросы).
    {
        tim::Json u = tim::Json::object();
        u.set("role", tim::Json(std::string("user")));
        u.set("content", tim::Json(msg));
        tim::g_history.push_back(u);
        tim::Json a = tim::Json::object();
        a.set("role", tim::Json(std::string("assistant")));
        a.set("content", tim::Json(result));
        tim::g_history.push_back(a);
        if (tim::g_history.size() > 100) {
            tim::Json trimmed = tim::Json::array();
            for (size_t i = tim::g_history.size() - 100; i < tim::g_history.size(); ++i) {
                trimmed.push_back(tim::g_history.at(i));
            }
            tim::g_history = trimmed;
        }
    }

    // Сохраняем историю на диск, чтобы она пережила выгрузку приложения.
    tim::save_history();

    g_session_logger.finish(result);

    g_busy.store(false);
    return strdup(result.c_str());
}

void on_stop(LlamaPluginHost* host, void* user_data) {
    (void)host; (void)user_data;
    g_cancel.store(true);
}

int is_busy(LlamaPluginHost* host, void* user_data) {
    (void)host; (void)user_data;
    return g_busy.load() ? 1 : 0;
}

} // namespace

extern "C" {

LLAMA_PLUGIN_EXPORT const char* ll_plugin_api_version(void) {
    return LLAMA_PLUGIN_API_VERSION;
}

LLAMA_PLUGIN_EXPORT const LlamaPluginInfo* ll_plugin_info(void) {
    static const LlamaPluginInfo info = {
        "tim_coder",
        TIM_CODER_VERSION,
        "Экспериментальный минимальный AI-кодер (bash/read/write/edit/glob/grep/list + навыки)",
        "llama-gui",
    };
    return &info;
}

LLAMA_PLUGIN_EXPORT int ll_plugin_init(LlamaPluginHost* host,
                                       const LlamaHostApi* api) {
    if (!host || !api) return 1;
    g_host = host;
    g_api = api;

    // Команда открытия окна настроек.
    if (api->command_register)
        api->command_register(host, "tim_coder_open_window", [](void*) {
            if (g_api && g_host && g_window && g_api->window_set_visible)
                g_api->window_set_visible(g_host, g_window, 1);
        }, nullptr, "Open Tim Coder settings", "Ctrl+Shift+T");

    // Окно настроек/метрик.
    if (api->window_register)
        g_window = api->window_register(host, "tim_coder", "Tim Coder");

    // Меню.
    if (api->menu_add) {
        g_menu = api->menu_add(host, "Window");
        if (g_menu && api->menu_add_item) {
            api->menu_add_item(host, g_menu, "Tim Coder Settings",
                               "tim_coder_open_window", "Ctrl+Shift+T");
        }
    }

    // Каталог данных хоста для инструментов (память/RAG).
    if (api->path_data_dir) {
        const char* p = api->path_data_dir(host);
        tim::data_dir = (p && *p) ? std::string(p) : std::string(".");
    } else {
        tim::data_dir = ".";
    }

    // Восстанавливаем историю диалога из локального файла (если есть).
    tim::load_history();

    // Прокидываем RAG хоста в инструменты (если поддерживается).
    if (api->rag_search_ex)
        tim::rag_search_ex = [host, api](const std::string& scope,
                                         const std::string& query, int k,
                                         const std::string& path_filter) -> std::string {
            char* p = api->rag_search_ex(host, scope.c_str(), query.c_str(), k,
                                         path_filter.c_str());
            std::string s = p ? p : "";
            if (p && api->free_string) api->free_string(host, p);
            return s;
        };
    if (api->rag_index_document_ex)
        tim::rag_index_document_ex = [host, api](const std::string& scope,
                                                const std::string& path,
                                                const std::string& opts) -> std::string {
            char* p = api->rag_index_document_ex(host, scope.c_str(),
                                                  path.c_str(), opts.c_str());
            std::string s = p ? p : "";
            if (p && api->free_string) api->free_string(host, p);
            return s;
        };
    if (api->rag_scope_info)
        tim::rag_scope_info = [host, api](const std::string& scope) -> std::string {
            char* p = api->rag_scope_info(host, scope.c_str());
            std::string s = p ? p : "";
            if (p && api->free_string) api->free_string(host, p);
            return s;
        };
    if (api->rag_scope_clear)
        tim::rag_scope_clear = [host, api](const std::string& scope) -> int {
            return api->rag_scope_clear(host, scope.c_str());
        };
    if (api->rag_process_document)
        tim::rag_process_document = [host, api](const std::string& path) -> bool {
            return api->rag_process_document(host, path.c_str()) == 1;
        };

    // Автоиндексация прошлых сессий в RAG при старте (в фоне, чтобы не
    // блокировать init). Делает историю прошлых диалогов доступной через
    // memory_search без ручного вызова memory_index.
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        try {
            tim::Json args = tim::Json::object();
            tim::ToolResult r = tim::execute_tool("memory_index", args, ".");
            if (g_api && g_host && g_api->log) {
                g_api->log(g_host, LLAMA_LOG_INFO,
                           ("tim_coder: auto memory_index: " + r.text).c_str());
            }
        } catch (...) {
        }
    }).detach();

    static LlamaPluginAgentMode mode = {};
    mode.name = "tim_coder";
    mode.display_name = "Tim Coder";
    mode.on_message = on_message;
    mode.on_stop = on_stop;
    mode.is_busy = is_busy;
    mode.user_data = nullptr;

    if (api->agent_mode_register) api->agent_mode_register(host, &mode);
    if (api->log) api->log(host, LLAMA_LOG_INFO, "tim_coder: agent mode registered");

    return 0;
}

LLAMA_PLUGIN_EXPORT void ll_plugin_render(void) {
    if (!g_host || !g_api || !g_window) return;
    if (!ImGui::GetCurrentContext()) return;
    if (g_api->window_is_visible && g_api->window_is_visible(g_host, g_window) != 1) return;

    static char buf_root[512] = ".";
    static char buf_skills[512] = "plugins/tim_coder/skills";
    static int max_steps = 30;
    static bool textual = true;
    static bool loaded = false;

    if (!loaded) {
        std::string r = get_setting("tim_coder.project_root", ".");
        std::strncpy(buf_root, r.c_str(), sizeof(buf_root) - 1);
        buf_root[sizeof(buf_root) - 1] = '\0';
        std::string s = get_setting("tim_coder.skills_dir", "plugins/tim_coder/skills");
        std::strncpy(buf_skills, s.c_str(), sizeof(buf_skills) - 1);
        buf_skills[sizeof(buf_skills) - 1] = '\0';
        std::string ms = get_setting("tim_coder.max_steps", "30");
        try { max_steps = std::stoi(ms); } catch (...) { max_steps = 30; }
        if (max_steps <= 0) max_steps = 30;
        std::string tv = get_setting("tim_coder.textual_tool_calls", "1");
        textual = (tv == "1" || tv == "true" || tv == "on");
        loaded = true;
    }

    ImGui::SetNextWindowSize(ImVec2(420, 360), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Tim Coder")) {
        if (ImGui::BeginTabBar("tim_coder_tabs")) {
            if (ImGui::BeginTabItem("Settings")) {
                ImGui::InputText("Project root", buf_root, sizeof(buf_root));
                if (g_api->dialog_pick_directory &&
                    ImGui::Button("Browse root...")) {
                    g_api->dialog_pick_directory(g_host, "Select project root",
                                                buf_root, [](void* ud, const char* path) {
                        if (ud && path) {
                            char* b = static_cast<char*>(ud);
                            std::strncpy(b, path, 511);
                            b[511] = '\0';
                        }
                    }, buf_root);
                }
                ImGui::InputText("Skills dir", buf_skills, sizeof(buf_skills));
                if (g_api->dialog_pick_directory &&
                    ImGui::Button("Browse skills...")) {
                    g_api->dialog_pick_directory(g_host, "Select skills dir",
                                                buf_skills, [](void* ud, const char* path) {
                        if (ud && path) {
                            char* b = static_cast<char*>(ud);
                            std::strncpy(b, path, 511);
                            b[511] = '\0';
                        }
                    }, buf_skills);
                }
                ImGui::InputInt("Max steps", &max_steps);
                ImGui::Checkbox("Textual tool calls (fallback)", &textual);
                if (ImGui::Button("Save")) {
                    if (g_api->settings_set) {
                        g_api->settings_set(g_host, "tim_coder.project_root", buf_root);
                        g_api->settings_set(g_host, "tim_coder.skills_dir", buf_skills);
                        g_api->settings_set(g_host, "tim_coder.max_steps",
                                            std::to_string(max_steps).c_str());
                        g_api->settings_set(g_host, "tim_coder.textual_tool_calls",
                                            textual ? "1" : "0");
                    }
                }
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Metrics")) {
                ImGui::Text("Sessions: %d", g_metrics.sessions.load(std::memory_order_relaxed));
                ImGui::Text("Prompt tokens: %lld", (long long)g_metrics.prompt_tokens.load(std::memory_order_relaxed));
                ImGui::Text("Completion tokens: %lld", (long long)g_metrics.completion_tokens.load(std::memory_order_relaxed));
                ImGui::Text("Total tokens: %lld",
                            (long long)(g_metrics.prompt_tokens.load(std::memory_order_relaxed) +
                                        g_metrics.completion_tokens.load(std::memory_order_relaxed)));

                // Размер окна модели и степень его расхода.
                ImGui::Separator();
                static long long cached_window = 0;
                static std::chrono::steady_clock::time_point cached_at{};
                static bool cached_valid = false;
                auto now = std::chrono::steady_clock::now();
                if (!cached_valid || (now - cached_at) > std::chrono::seconds(2)) {
                    long long w = 0;
                    if (g_api && g_host && g_api->size >=
                            (uint32_t)(offsetof(LlamaHostApi, model_current) +
                                       sizeof(g_api->model_current)) &&
                        g_api->model_current) {
                        char* raw = g_api->model_current(g_host);
                        if (raw) {
                            std::string s(raw);
                            if (g_api->free_string) g_api->free_string(g_host, raw);
                            tim::Json j;
                            std::string err;
                            if (tim::Json::parse(s, j, &err)) {
                                w = j.get("context").as_int(0);
                                if (w <= 0) {
                                    // Запасной ключ, если хост отдал иначе.
                                    w = j.get("context_window").as_int(0);
                                }
                            }
                        }
                    }
                    cached_window = w;
                    cached_at = now;
                    cached_valid = true;
                    g_metrics.context_window.store(w, std::memory_order_relaxed);
                }
                long long window = cached_window;
                if (window <= 0) window = g_metrics.context_window.load(std::memory_order_relaxed);

                ImGui::Text("Model context window: %lld tokens", window);
                long long used = g_metrics.peak_prompt_tokens.load(std::memory_order_relaxed);
                if (used <= 0) used = g_metrics.last_prompt_tokens.load(std::memory_order_relaxed);
                if (window > 0) {
                    double pct = 100.0 * static_cast<double>(used) /
                                 static_cast<double>(window);
                    ImGui::Text("Window usage: %lld tokens (%.1f%%)", used, pct);
                } else {
                    ImGui::Text("Window usage: unknown (model window unavailable)");
                }
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Memory")) {
                ImGui::Text("Sessions dir: %s/tim_coder/sessions", tim::data_dir.c_str());
                ImGui::TextWrapped("Use memory_search / memory_index / session_list / session_resume tools in chat.");
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Sessions")) {
                ImGui::TextWrapped("Sessions are saved per request in tim_coder/sessions.");
                ImGui::TextWrapped("Use session_list to see them and session_resume <file> to load one into context.");
                ImGui::TextWrapped("Conversation history is persisted to session_state.json and restored on startup.");
                ImGui::Text("History messages: %d", (int)tim::g_history.size());
                if (ImGui::Button("New session (clear history)")) {
                    tim::g_history = tim::Json::array();
                    tim::save_history();
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
}

LLAMA_PLUGIN_EXPORT void ll_plugin_shutdown(void) {
    g_cancel.store(true);
    // Дадим текущему ходу завершиться, чтобы колбэки не пришли в выгруженный код.
    for (int i = 0; i < 100 && g_busy.load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    // Сохраняем историю диалога перед выгрузкой.
    tim::save_history();
    // Закрываем лог сессии.
    g_session_logger.shutdown();
    g_window = nullptr;
    g_menu = nullptr;
    g_host = nullptr;
    g_api = nullptr;
}

} // extern "C"