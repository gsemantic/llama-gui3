// plugin_main.cpp — точка входа плагина tim_coder.
//
// Самодостаточный плагин-агент: экспортирует 5 функций ABI и регистрирует
// режим агента "tim_coder". Вся логика — в agent.cpp/tools.cpp/skills.cpp.
#include "plugins/plugin_api.h"

#include "agent.h"
#include "compaction.h"
#include "rag_policy.h"
#include "tools.h"

#include "imgui.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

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
    // Лог сессии, к которой вернулись через resume: следующий ход должен
    // дописаться в него, а не создать новый файл (иначе одна сессия
    // оказывается размазана по двум логам, а session_id — по третьему).
    std::string pending;

    const std::string& log_path() const { return path; }

    // Имя текущей сессии без расширения — попадает в локаторы архива.
    std::string session_name() {
        std::lock_guard<std::mutex> lk(mtx);
        if (path.empty()) return std::string();
        return fs::path(path).stem().string();
    }

    // При следующем ходе открыть существующий лог на дозапись.
    void set_next_log(const std::string& p) {
        std::lock_guard<std::mutex> lk(mtx);
        pending = p;
    }

    // Закрыть текущий лог, чтобы следующий ход создал новый файл. Нужно и
    // кнопке «New session», и инструменту session_new: иначе они чистили бы
    // историю, но продолжали писать в тот же лог, а Sessions не рос.
    void rotate() {
        std::lock_guard<std::mutex> lk(mtx);
        if (out.is_open()) {
            out << "\n=== session rotated ===\n";
            out.flush();
            out.close();
        }
        enabled = false;
        session_open = false;
        path.clear();
        pending.clear();
    }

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

        // Resume вернул нас в существующую сессию: дописываем её лог.
        const bool appending = !pending.empty();
        if (appending) {
            path = pending;
            pending.clear();
        }

        out.open(path, appending ? (std::ios::out | std::ios::app)
                                 : (std::ios::out | std::ios::trunc));
        if (!out) return false;
        enabled = true;
        session_open = true;

        if (appending) {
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
    // Пользовательские ходы в текущей сессии.
    std::atomic<long long> turns{0};
    // Токены prompt последнего обращения к модели (≈ размер контекста).
    std::atomic<long long> last_prompt_tokens{0};
    // Максимальный prompt за текущую сессию — «пик» окна.
    std::atomic<long long> peak_prompt_tokens{0};
    // Размер окна контекста текущей модели (токены), кэш из хоста.
    std::atomic<long long> context_window{0};
    // Сжатия контекста: попытки, из них результативные (контекст ушёл под
    // порог), сколько сообщений ушло в архив и размер контекста до/после
    // последнего сжатия.
    std::atomic<long long> compaction_attempts{0};
    std::atomic<long long> effective_compactions{0};
    std::atomic<long long> archived_messages{0};
    std::atomic<long long> last_compact_before{0};
    std::atomic<long long> last_compact_after{0};
    // last_prompt после ручного сжатия — оценка по истории, а не usage
    // последнего запроса. UI помечает это, чтобы цифра не выглядела точной.
    std::atomic<bool> last_prompt_from_compaction{false};
};
static TimMetrics g_metrics;

// Единая точка учёта сжатия: и автоматического (agent loop), и ручного
// (кнопка). Попытка считается всегда, когда история была выше порога;
// остальные поля обновляются только при реальном изменении.
void record_compaction_metrics(const tim::CompactStats& st) {
    if (!st.attempted) return;
    g_metrics.compaction_attempts.fetch_add(1, std::memory_order_relaxed);
    if (!st.changed) return;
    if (st.effective)
        g_metrics.effective_compactions.fetch_add(1, std::memory_order_relaxed);
    g_metrics.archived_messages.fetch_add(st.archived_messages,
                                          std::memory_order_relaxed);
    g_metrics.last_compact_before.store(st.tokens_before,
                                        std::memory_order_relaxed);
    g_metrics.last_compact_after.store(st.tokens_after,
                                       std::memory_order_relaxed);
}

// История диалога в рамках текущей работы плагина (память между сообщениями).
// tim::tim::g_history используется (см. tools.cpp)

std::mutex g_busy_mutex;
std::atomic<bool> g_busy{false};
std::atomic<bool> g_cancel{false};

// Пользователь продолжает ранее сохранённую сессию: session_id держим за
// ней (архив и память этой сессии), а не за новым лог-файлом.
std::atomic<bool> g_session_pinned{false};
// Настройки изменились не через вкладку Settings (resume меняет root):
// окно должно перечитать их при следующем кадре.
std::atomic<bool> g_settings_ui_dirty{false};
// Счётчик подмен истории вне агент-цикла (resume / new session).
// on_message не перезаписывает историю, если за время хода он изменился.

// Новая сессия: ротация лога, открепление resume и новый каталог архива.
void switch_to_new_session_log() {
    g_session_logger.rotate();
    g_session_pinned.store(false, std::memory_order_relaxed);
    tim::session_id = "default";
    tim::g_history_generation.fetch_add(1, std::memory_order_relaxed);
}

// Пользовательская очистка всех сессий: закрыть текущий лог, удалить логи,
// сохранённые состояния, архив и их RAG-индексы, очистить историю и начать
// с чистой новой сессии. Возвращает число удалённых файлов/записей.
int clear_all_sessions(bool clear_memory) {
    // Сначала закрываем лог: иначе удаляли бы файл, в который ещё пишем.
    g_session_logger.rotate();
    const int removed = tim::clear_saved_sessions(clear_memory);
    {
        std::lock_guard<std::mutex> lk(tim::g_history_mtx);
        tim::g_history = tim::Json::array();
    }
    switch_to_new_session_log();
    tim::save_history();
    return removed;
}

std::string get_setting(const std::string& key, const std::string& def) {
    if (!g_api || !g_api->settings_get) return def;
    char* v = g_api->settings_get(g_host, key.c_str());
    if (!v) return def;
    std::string s(v);
    if (g_api->free_string) g_api->free_string(g_host, v);
    return s.empty() ? def : s;
}

int get_setting_int(const std::string& key, int def) {
    const std::string s = get_setting(key, "");
    if (s.empty()) return def;
    try {
        return std::stoi(s);
    } catch (...) {
        return def;
    }
}

double get_setting_double(const std::string& key, double def) {
    const std::string s = get_setting(key, "");
    if (s.empty()) return def;
    try {
        return std::stod(s);
    } catch (...) {
        return def;
    }
}

bool get_setting_bool(const std::string& key, bool def) {
    const std::string s = get_setting(key, "");
    if (s.empty()) return def;
    return s == "1" || s == "true" || s == "on" || s == "yes";
}

// Локальные ли эмбеддинги RAG. Настройки rag.* принадлежат хосту, и
// settings_get их не отдаёт (только custom), поэтому спрашиваем поле ABI.
// -1 = хост не умеет/не ответил: политика трактует это консервативно.
int query_rag_embedding_local() {
    if (!g_api || !g_host) return -1;
    const size_t need = offsetof(LlamaHostApi, rag_embedding_info) +
                        sizeof(g_api->rag_embedding_info);
    if (static_cast<size_t>(g_api->size) < need) return -1;
    if (!g_api->rag_embedding_info) return -1;
    char* raw = g_api->rag_embedding_info(g_host);
    if (!raw) return -1;
    const std::string text(raw);
    if (g_api->free_string) g_api->free_string(g_host, raw);
    tim::Json j;
    std::string err;
    if (!tim::Json::parse(text, j, &err)) return -1;
    if (!j.get("ok").as_bool(false)) return -1;
    return j.get("local").as_bool(false) ? 1 : 0;
}

// Лимиты текущей модели из каталога хоста. 0 — хост не сообщил.
void read_model_limits(long long* context, long long* max_output) {
    if (context) *context = 0;
    if (max_output) *max_output = 0;
    if (!g_api || !g_host || !g_api->model_current) return;
    const size_t need = offsetof(LlamaHostApi, model_current) +
                        sizeof(g_api->model_current);
    if (static_cast<size_t>(g_api->size) < need) return;

    char* raw = g_api->model_current(g_host);
    if (!raw) return;
    const std::string s(raw);
    if (g_api->free_string) g_api->free_string(g_host, raw);

    tim::Json j;
    std::string err;
    if (!tim::Json::parse(s, j, &err)) return;
    long long c = j.get("context").as_int(0);
    if (c <= 0) c = j.get("context_window").as_int(0);
    long long mo = j.get("max_output").as_int(0);
    if (context) *context = c;
    if (max_output) *max_output = mo;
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

char* run_agent_turn(LlamaPluginHost* host, const char* user_message,
                     const char* attachments_json) {
    (void)host;
    if (!g_api || !g_host) return strdup("error: plugin not initialized");

    std::lock_guard<std::mutex> lk(g_busy_mutex);
    g_busy.store(true);
    g_cancel.store(false);

    const std::string project_root =
        get_setting("tim_coder.project_root", ".");
    // У каждого проекта своя история: при смене корня текущая беседа
    // сохраняется, а из выбранного проекта загружается его. Делаем это ДО
    // снимка generation, иначе смена проекта в начале хода выглядела бы как
    // «историю подменили во время хода» и результат не сохранился бы.
    tim::switch_project_history(project_root);
    const unsigned long long history_gen_at_start =
        tim::g_history_generation.load(std::memory_order_relaxed);

    tim::AgentConfig cfg;
    cfg.root = project_root;
    cfg.skills_dir = resolve_skills_dir();
    // По умолчанию навыки идут индексом: в промпте только имя, описание и
    // путь, тело читается через read по необходимости. full возвращает
    // прежнее поведение, off отключает навыки совсем.
    cfg.skills_mode = get_setting("tim_coder.skills_mode", "index");
    if (cfg.skills_mode != "full" && cfg.skills_mode != "index" &&
        cfg.skills_mode != "off")
        cfg.skills_mode = "index";
    // Профиль инструментов: на маленьких задачах не тащим схемы веба,
    // картинок и RAG в каждый запрос.
    cfg.tool_profile = get_setting("tim_coder.tool_profile", "full");
    if (cfg.tool_profile != "full" && cfg.tool_profile != "code" &&
        cfg.tool_profile != "minimal")
        cfg.tool_profile = "full";
    cfg.max_steps = get_setting_int("tim_coder.max_steps", 30);
    if (cfg.max_steps <= 0) cfg.max_steps = 30;
    cfg.model_role = get_setting("tim_coder.model_role", "");
    cfg.escalation_role = get_setting("tim_coder.escalation_role", "");
    cfg.rag_policy = tim::resolve_rag_policy(
        get_setting("tim_coder.rag_policy", "auto"),
        query_rag_embedding_local());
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

    // Сжатие контекста: лимиты модели + пользовательские настройки.
    cfg.compact_enabled = get_setting_bool("tim_coder.compact_enabled", true);
    cfg.compact_threshold = get_setting_double("tim_coder.compact_threshold", 0.75);
    cfg.compact_keep_turns = get_setting_int("tim_coder.compact_keep_turns", 4);
    long long ctx_window = 0, max_output = 0;
    read_model_limits(&ctx_window, &max_output);
    cfg.context_window = ctx_window;
    cfg.max_output_tokens = max_output;
    g_metrics.context_window.store(ctx_window, std::memory_order_relaxed);

    const std::string msg = user_message ? user_message : "";
    bool new_session = g_session_logger.start(msg, cfg.root, cfg.skills_dir, cfg.max_steps);

    // Архив привязан к имени лог-файла; без этого все сессии писали бы
    // локаторы в один каталог. При resume сессия уже выбрана пользователем,
    // и новый лог-файл не должен её перебивать.
    if (!g_session_pinned.load(std::memory_order_relaxed)) {
        tim::session_id = g_session_logger.session_name();
        if (tim::session_id.empty()) tim::session_id = "default";
    }

    if (new_session) {
        ++g_metrics.sessions;
        // Метрики «за сессию». Prompt/completion-токены намеренно остаются
        // накопительными за всё время работы плагина.
        g_metrics.turns.store(0, std::memory_order_relaxed);
        g_metrics.last_prompt_tokens.store(0, std::memory_order_relaxed);
        g_metrics.peak_prompt_tokens.store(0, std::memory_order_relaxed);
        g_metrics.compaction_attempts.store(0, std::memory_order_relaxed);
        g_metrics.effective_compactions.store(0, std::memory_order_relaxed);
        g_metrics.archived_messages.store(0, std::memory_order_relaxed);
        g_metrics.last_compact_before.store(0, std::memory_order_relaxed);
        g_metrics.last_compact_after.store(0, std::memory_order_relaxed);
        g_metrics.last_prompt_from_compaction.store(false,
                                                    std::memory_order_relaxed);
    }
    g_metrics.turns.fetch_add(1, std::memory_order_relaxed);

    cfg.history = tim::g_history;
    // Сжатая история должна вернуться в плагин, иначе следующее сообщение
    // снова принесёт весь старый контекст и сжатие будет повторяться.
    tim::Json working_history = tim::Json::array();
    cfg.history_out = &working_history;

    cfg.on_usage = [](long long p, long long c) {
        g_metrics.prompt_tokens.fetch_add(p, std::memory_order_relaxed);
        g_metrics.completion_tokens.fetch_add(c, std::memory_order_relaxed);
        g_metrics.last_prompt_tokens.store(p, std::memory_order_relaxed);
        g_metrics.last_prompt_from_compaction.store(false,
                                                    std::memory_order_relaxed);
        long long cur = g_metrics.peak_prompt_tokens.load(std::memory_order_relaxed);
        while (p > cur &&
               !g_metrics.peak_prompt_tokens.compare_exchange_weak(
                   cur, p, std::memory_order_relaxed, std::memory_order_relaxed)) {
        }
    };
    cfg.on_compaction = [](const tim::CompactStats& st) {
        record_compaction_metrics(st);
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
    std::string result = agent.run(
        msg, g_cancel, attachments_json ? attachments_json : "[]");

    // Сохраняем уже сжатую историю и финальный ответ. Так следующий ход
    // начинает с сводки/хвоста, а не с полного старого транскрипта.
    //
    // Если во время хода история была заменена (session_resume/session_new),
    // working_history относится к прежнему диалогу и записывать его поверх
    // восстановленной истории нельзя.
    if (tim::g_history_generation.load(std::memory_order_relaxed) ==
        history_gen_at_start) {
        std::lock_guard<std::mutex> lk(tim::g_history_mtx);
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

        // Жёсткий лимит сообщений — только страховка на случай, когда
        // сжатие выключено. При включённом compaction политикой контекста
        // владеет она (у неё есть окно модели), а молчаливая обрезка по
        // числу сообщений обходила бы и сводку, и архив.
        const size_t kMaxHistoryMessages = 100;
        if (!cfg.compact_enabled &&
            tim::g_history.size() > kMaxHistoryMessages) {
            tim::trim_history_to_cap(tim::g_history, kMaxHistoryMessages);
        }
    }

    // Сохраняем историю на диск, чтобы она пережила выгрузку приложения.
    tim::save_history();

    g_session_logger.finish(result);

    g_busy.store(false);
    return strdup(result.c_str());
}

// Обычный вход без вложений и мультимодальный (on_message_ex) с ними.
char* on_message(LlamaPluginHost* host, const char* user_message,
                 void* user_data) {
    (void)user_data;
    return run_agent_turn(host, user_message, nullptr);
}

char* on_message_ex(LlamaPluginHost* host, const char* user_message,
                    const char* attachments_json, void* user_data) {
    (void)user_data;
    return run_agent_turn(host, user_message, attachments_json);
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

    // Хост и API для dialog_input (sudo и т.п.).
    tim::g_host = host;
    tim::g_api = api;

    // Долгие инструменты (генерация изображения) видят кнопку Стоп.
    tim::is_cancelled = []() { return g_cancel.load(); };

    // Инструмент session_new чистит историю сам; здесь — только ротация
    // лога, чтобы следующая сессия получила новый файл и новый каталог
    // архива.
    tim::request_new_session = []() { switch_to_new_session_log(); };

    // Возврат к более ранней сессии: pinned session_id сохраняет её архив и
    // память, следующий ход дописывается в её же лог. Project root НЕ
    // меняем автоматически (иначе одна фраза «resume» уводит работу в другой
    // проект) — root из лога передаётся, только когда пользователь явно
    // переключил проект кнопкой в окне Sessions.
    tim::request_resume_session = [](const std::string& session_name,
                                     const std::string& root) {
        g_session_logger.rotate();
        g_session_pinned.store(true, std::memory_order_relaxed);
        tim::session_id = fs::path(session_name).stem().string();
        if (tim::session_id.empty()) tim::session_id = "default";
        g_session_logger.set_next_log(
            (fs::path(tim::data_dir) / "tim_coder" / "sessions" / session_name)
                .string());
        if (!root.empty() && g_api && g_host && g_api->settings_set) {
            if (g_api->settings_set(g_host, "tim_coder.project_root",
                                    root.c_str())) {
                g_settings_ui_dirty.store(true, std::memory_order_relaxed);
            }
        }
        tim::g_history_generation.fetch_add(1, std::memory_order_relaxed);
    };

    // Восстанавливаем историю диалога из локального файла (если есть).
    tim::load_history();
    // План прошлой работы (todo) переживает перезапуск.
    tim::load_plan();
    // История активного проекта (session_state.json) и реестр проектов.
    tim::switch_project_history(get_setting("tim_coder.project_root", "."));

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

    // Headless-браузер хоста (append-only): рендер страницы с JS и консоль,
    // как в devtools. Без этого агент знал только curl и отказывался от
    // браузера, хотя хост его умеет.
    if (api->size >=
            offsetof(LlamaHostApi, site_parse) + sizeof(api->site_parse) &&
        api->site_parse) {
        tim::site_parse = [host, api](const std::string& url,
                                     const std::string& opts) -> std::string {
            char* p = api->site_parse(host, url.c_str(), opts.c_str());
            std::string s = p ? p : "";
            if (p && api->free_string) api->free_string(host, p);
            return s;
        };
    }

    // Интерактивный браузер хоста (append-only): CDP-сессия с кликами,
    // вводом и eval для проверки залогиненного UI.
    if (api->size >=
            offsetof(LlamaHostApi, browser_open) + sizeof(api->browser_open) &&
        api->browser_open && api->browser_run && api->browser_close) {
        tim::browser_open = [host, api](const std::string& url,
                                       const std::string& opts) -> void* {
            return api->browser_open(host, url.c_str(), opts.c_str());
        };
        tim::browser_run = [host, api](void* h, const std::string& script,
                                       int timeout_ms) -> std::string {
            char* p = api->browser_run(host, h, script.c_str(), timeout_ms);
            std::string s = p ? p : "";
            if (p && api->free_string) api->free_string(host, p);
            return s;
        };
        tim::browser_close = [host, api](void* h) {
            api->browser_close(host, h);
        };
    }

    // Автоиндексация прошлых сессий в RAG при старте (в фоне, чтобы не
    // блокировать init). Делает историю прошлых диалогов доступной через
    // memory_search без ручного вызова memory_index.
    std::thread([]() {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        // Если RAG недоступен в хосте — ничего не индексируем.
        if (!tim::rag_index_document_ex && !tim::rag_process_document) {
            if (g_api && g_host && g_api->log) {
                g_api->log(g_host, LLAMA_LOG_INFO,
                           "tim_coder: RAG unavailable, skip auto memory_index");
            }
            return;
        }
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
    mode.on_message_ex = on_message_ex;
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
    static char buf_model_role[128] = "";
    static char buf_escalation_role[128] = "";
    static int max_steps = 30;
    static bool textual = true;
    static int rag_policy_index = 0;
    static int rag_embedding_local = -1;  // кэш ответа хоста: не каждый кадр
    static bool compact_enabled = true;
    static float compact_threshold = 0.75f;
    static int compact_keep_turns = 4;
    static bool loaded = false;

    // Resume мог сменить project root в обход этой вкладки — перечитываем
    // настройки, чтобы поле показало актуальное значение.
    if (g_settings_ui_dirty.exchange(false, std::memory_order_relaxed)) {
        loaded = false;
    }

    if (!loaded) {
        std::string r = get_setting("tim_coder.project_root", ".");
        std::strncpy(buf_root, r.c_str(), sizeof(buf_root) - 1);
        buf_root[sizeof(buf_root) - 1] = '\0';
        std::string s = get_setting("tim_coder.skills_dir", "plugins/tim_coder/skills");
        std::strncpy(buf_skills, s.c_str(), sizeof(buf_skills) - 1);
        buf_skills[sizeof(buf_skills) - 1] = '\0';
        max_steps = get_setting_int("tim_coder.max_steps", 30);
        if (max_steps <= 0) max_steps = 30;
        std::string mr = get_setting("tim_coder.model_role", "");
        std::strncpy(buf_model_role, mr.c_str(), sizeof(buf_model_role) - 1);
        buf_model_role[sizeof(buf_model_role) - 1] = '\0';
        std::string er = get_setting("tim_coder.escalation_role", "");
        std::strncpy(buf_escalation_role, er.c_str(), sizeof(buf_escalation_role) - 1);
        buf_escalation_role[sizeof(buf_escalation_role) - 1] = '\0';
        textual = get_setting_bool("tim_coder.textual_tool_calls", true);
        {
            const std::string rp = get_setting("tim_coder.rag_policy", "auto");
            rag_policy_index =
                rp == "free" ? 1 : (rp == "paid" ? 2 : (rp == "off" ? 3 : 0));
            rag_embedding_local = query_rag_embedding_local();
        }
        compact_enabled = get_setting_bool("tim_coder.compact_enabled", true);
        compact_threshold = static_cast<float>(
            get_setting_double("tim_coder.compact_threshold", 0.75));
        if (compact_threshold < 0.5f) compact_threshold = 0.5f;
        if (compact_threshold > 0.95f) compact_threshold = 0.95f;
        compact_keep_turns = get_setting_int("tim_coder.compact_keep_turns", 4);
        if (compact_keep_turns < 1) compact_keep_turns = 1;
        if (compact_keep_turns > 20) compact_keep_turns = 20;
        loaded = true;
    }

    ImGui::SetNextWindowSize(ImVec2(420, 360), ImGuiCond_FirstUseEver);
    // Крестик окна: закрытие через X должно сообщать хосту, иначе
    // WindowManager (и галочка в меню Window) остаются в состоянии "открыто".
    bool window_open = true;
    if (ImGui::Begin("Tim Coder", &window_open)) {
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
                if (max_steps <= 0) max_steps = 1;
                ImGui::InputText("Model role", buf_model_role,
                                 sizeof(buf_model_role));
                ImGui::TextWrapped(
                    "Role or model name from the host model routing "
                    "(empty = session model).");
                ImGui::InputText("Escalation role", buf_escalation_role,
                                 sizeof(buf_escalation_role));
                ImGui::TextWrapped(
                    "Retry a failed step once with this role "
                    "(empty = no escalation).");
                ImGui::Checkbox("Textual tool calls (fallback)", &textual);

                static const char* rag_policy_items[] = {"auto", "free", "paid",
                                                         "off"};
                ImGui::Combo("RAG policy", &rag_policy_index, rag_policy_items,
                             IM_ARRAYSIZE(rag_policy_items));
                {
                    const int emb = rag_embedding_local;
                    ImGui::TextWrapped(
                        "Resolved: %s (embeddings: %s). auto = free for a "
                        "local model/loopback server, paid otherwise.",
                        tim::resolve_rag_policy(
                            rag_policy_items[rag_policy_index], emb).c_str(),
                        emb < 0 ? "unknown" : (emb ? "local" : "remote"));
                }

                ImGui::Separator();
                ImGui::TextUnformatted("Context compaction");
                ImGui::Checkbox("Enabled", &compact_enabled);
                ImGui::SliderFloat("Threshold", &compact_threshold, 0.5f, 0.95f,
                                   "%.2f of usable context");
                ImGui::InputInt("Keep recent turns", &compact_keep_turns);
                if (compact_keep_turns < 1) compact_keep_turns = 1;
                if (compact_keep_turns > 20) compact_keep_turns = 20;
                ImGui::TextWrapped(
                    "When the history reaches the threshold, old turns are "
                    "replaced by a summary, large tool outputs are archived, "
                    "and details stay reachable via archive_search.");

                if (ImGui::Button("Save")) {
                    if (g_api->settings_set) {
                        g_api->settings_set(g_host, "tim_coder.project_root", buf_root);
                        g_api->settings_set(g_host, "tim_coder.skills_dir", buf_skills);
                        g_api->settings_set(g_host, "tim_coder.max_steps",
                                            std::to_string(max_steps).c_str());
                        g_api->settings_set(g_host, "tim_coder.model_role",
                                            buf_model_role);
                        g_api->settings_set(g_host, "tim_coder.escalation_role",
                                            buf_escalation_role);
                        g_api->settings_set(g_host, "tim_coder.textual_tool_calls",
                                            textual ? "1" : "0");
                        g_api->settings_set(g_host, "tim_coder.rag_policy",
                                            rag_policy_items[rag_policy_index]);
                        rag_embedding_local = query_rag_embedding_local();
                        g_api->settings_set(g_host, "tim_coder.compact_enabled",
                                            compact_enabled ? "1" : "0");
                        g_api->settings_set(g_host, "tim_coder.compact_threshold",
                                            std::to_string(compact_threshold).c_str());
                        g_api->settings_set(g_host, "tim_coder.compact_keep_turns",
                                            std::to_string(compact_keep_turns).c_str());
                    }
                }
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Metrics")) {
                const long long prompt_total =
                    g_metrics.prompt_tokens.load(std::memory_order_relaxed);
                const long long completion_total =
                    g_metrics.completion_tokens.load(std::memory_order_relaxed);
                const long long last_prompt =
                    g_metrics.last_prompt_tokens.load(std::memory_order_relaxed);
                const long long peak_prompt =
                    g_metrics.peak_prompt_tokens.load(std::memory_order_relaxed);
                const bool last_prompt_estimate =
                    g_metrics.last_prompt_from_compaction.load(
                        std::memory_order_relaxed);

                // Явно различаем накопительные (за всё время) и
                // посессионные счётчики: после сжатия первые только растут,
                // а вторые показывают текущее состояние.
                ImGui::Text("Sessions (total): %d",
                            g_metrics.sessions.load(std::memory_order_relaxed));
                ImGui::Text("Turns (session): %lld",
                            (long long)g_metrics.turns.load(std::memory_order_relaxed));
                ImGui::Text("Prompt tokens (total): %lld", (long long)prompt_total);
                ImGui::Text("Completion tokens (total): %lld",
                            (long long)completion_total);
                ImGui::Text("Total tokens (total): %lld",
                            (long long)(prompt_total + completion_total));
                ImGui::Text("Last prompt (session): %lld", (long long)last_prompt);
                ImGui::Text("Peak prompt (session): %lld", (long long)peak_prompt);

                // Размер окна модели и степень его расхода. Текущий расход —
                // это ПОСЛЕДНИЙ prompt, а не пик: пик упирается в максимум и
                // выглядит как «счётчик перестал расти».
                ImGui::Separator();
                static long long cached_window = 0;
                static std::chrono::steady_clock::time_point cached_at{};
                static bool cached_valid = false;
                auto now = std::chrono::steady_clock::now();
                if (!cached_valid || (now - cached_at) > std::chrono::seconds(2)) {
                    long long w = 0;
                    long long mo = 0;
                    read_model_limits(&w, &mo);
                    cached_window = w;
                    cached_at = now;
                    cached_valid = true;
                    g_metrics.context_window.store(w, std::memory_order_relaxed);
                }
                long long window = cached_window;
                if (window <= 0) window = g_metrics.context_window.load(std::memory_order_relaxed);

                ImGui::Text("Model context window: %lld tokens", window);
                const char* usage_note =
                    last_prompt_estimate ? " (history estimate after manual compaction)"
                                         : "";
                if (window > 0) {
                    double pct = 100.0 * static_cast<double>(last_prompt) /
                                 static_cast<double>(window);
                    ImGui::Text("Current window usage: %lld tokens (%.1f%%)%s",
                                (long long)last_prompt, pct, usage_note);
                } else {
                    ImGui::Text("Current window usage: %lld tokens (window unknown)%s",
                                (long long)last_prompt, usage_note);
                }

                ImGui::Separator();
                ImGui::Text("Compaction attempts (session): %lld",
                            (long long)g_metrics.compaction_attempts.load(
                                std::memory_order_relaxed));
                ImGui::Text("Effective compactions (session): %lld",
                            (long long)g_metrics.effective_compactions.load(
                                std::memory_order_relaxed));
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip(
                        "Attempts that brought the context below the trigger "
                        "threshold. Attempts that only prune a little keep the "
                        "context above it and will run again on the next step.");
                }
                ImGui::Text("Archived messages (session): %lld",
                            (long long)g_metrics.archived_messages.load(std::memory_order_relaxed));
                ImGui::Text("Last compaction (session): %lld -> %lld tokens",
                            (long long)g_metrics.last_compact_before.load(std::memory_order_relaxed),
                            (long long)g_metrics.last_compact_after.load(std::memory_order_relaxed));

                if (ImGui::Button("Compact history now")) {
                    tim::CompactConfig cc;
                    long long ctx = 0, mo = 0;
                    read_model_limits(&ctx, &mo);
                    cc.context_tokens = ctx;
                    cc.max_output_tokens = mo;
                    cc.overhead_tokens =
                        tim::estimate_tokens(tim::build_tools_json());
                    cc.threshold = compact_threshold;
                    cc.keep_recent_turns = compact_keep_turns;
                    cc.enabled = true;
                    tim::CompactStats st;
                    {
                        std::lock_guard<std::mutex> lk(tim::g_history_mtx);
                        st = tim::compact_messages(tim::g_history, std::string(), cc);
                    }
                    if (st.attempted) {
                        if (st.changed) {
                            tim::save_history();
                            // Сразу обновляем текущий размер контекста, иначе
                            // «Current window usage» остаётся старым до
                            // следующего запроса к модели. Это оценка по
                            // истории (без system prompt/tools) — UI её
                            // помечает.
                            g_metrics.last_prompt_tokens.store(
                                st.tokens_after, std::memory_order_relaxed);
                            g_metrics.last_prompt_from_compaction.store(
                                true, std::memory_order_relaxed);
                        }
                        record_compaction_metrics(st);
                    }
                }
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Memory")) {
                ImGui::Text("Sessions dir: %s/tim_coder/sessions", tim::data_dir.c_str());
                ImGui::TextWrapped("Use memory_search / memory_index / session_list / session_resume tools in chat.");
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Sessions")) {
                ImGui::TextWrapped("Every request is logged in tim_coder/sessions. "
                                   "Resume restores the history of an earlier "
                                   "session and keeps writing to its log; the "
                                   "project root stays as it is unless you "
                                   "switch it below.");
                ImGui::Separator();
                ImGui::TextUnformatted("Projects (each keeps its own history):");
                const tim::Json reg = tim::project_list();
                const std::string active = reg.get("active").as_string_or("");
                ImGui::Text("Active project: %s", active.c_str());
                ImGui::TextWrapped(
                    "Each project keeps its own conversation history. "
                    "Open switches tim_coder.project_root and loads that "
                    "project's history (the current one is saved first).");
                static std::string project_status;
                static std::string pending_forget;
                static bool want_open_forget_popup = false;
                const tim::Json& list = reg.get("projects");
                if (!list.is_array() || list.size() == 0) {
                    ImGui::TextDisabled("no projects yet");
                }
                for (size_t i = 0; i < list.size(); ++i) {
                    const tim::Json& e = list.at(i);
                    const std::string root = e.get("root").as_string_or("");
                    if (root.empty()) continue;
                    ImGui::PushID(root.c_str());
                    if (root == active) {
                        ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f),
                                           "● %s", root.c_str());
                    } else {
                        if (ImGui::SmallButton("Open")) {
                            if (g_busy.load()) {
                                project_status =
                                    "cannot switch while the agent is working";
                            } else if (g_api && g_host && g_api->settings_set &&
                                       g_api->settings_set(
                                           g_host, "tim_coder.project_root",
                                           root.c_str())) {
                                tim::switch_project_history(root);
                                g_settings_ui_dirty.store(
                                    true, std::memory_order_relaxed);
                                project_status = "switched to " + root;
                            } else {
                                project_status =
                                    "error: cannot set project root";
                            }
                        }
                        ImGui::SameLine();
                        ImGui::Text("%s", root.c_str());
                    }
                    ImGui::SameLine();
                    const long long stamp = e.get("last_used").as_int(0);
                    char when[32] = "never";
                    if (stamp > 0) {
                        std::time_t t = static_cast<std::time_t>(stamp);
                        std::tm tm{};
                        localtime_r(&t, &tm);
                        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", &tm);
                    }
                    ImGui::TextDisabled("(%lld msgs, %s)",
                                        e.get("messages").as_int(0), when);
                    if (root != active) {
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Forget")) {
                            pending_forget = root;
                            want_open_forget_popup = true;
                        }
                    }
                    ImGui::PopID();
                }
                if (!project_status.empty()) {
                    ImGui::Separator();
                    ImGui::TextWrapped("%s", project_status.c_str());
                }
                if (want_open_forget_popup) {
                    ImGui::OpenPopup("Forget project?");
                    want_open_forget_popup = false;
                }
                if (ImGui::BeginPopupModal("Forget project?", nullptr,
                                           ImGuiWindowFlags_AlwaysAutoResize)) {
                    ImGui::TextWrapped("Delete the saved history of:");
                    ImGui::TextWrapped("%s", pending_forget.c_str());
                    if (ImGui::Button("Forget")) {
                        project_status =
                            tim::remove_project(pending_forget)
                                ? "forgot " + pending_forget
                                : "error: cannot forget the active project";
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
                ImGui::Separator();
                ImGui::Text("History messages: %d", (int)([&]{ std::lock_guard<std::mutex> lk(tim::g_history_mtx); return tim::g_history.size(); }()));
                ImGui::Text("Current session: %s", tim::session_id.c_str());
                ImGui::Text("Current project root: %s",
                            get_setting("tim_coder.project_root", ".").c_str());
                if (g_session_pinned.load(std::memory_order_relaxed)) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("(resumed)");
                }
                if (ImGui::Button("New session (clear history)")) {
                    {
                        std::lock_guard<std::mutex> lk(tim::g_history_mtx);
                        tim::g_history = tim::Json::array();
                    }
                    tim::save_history();
                    // Ротация лога: следующий ход создаст новый файл и
                    // каталог архива, а счётчик Sessions увеличится.
                    switch_to_new_session_log();
                }

                static std::string resume_status;
                static std::string pending_project_switch;
                static bool want_open_project_popup = false;
                static bool want_open_clear_popup = false;

                ImGui::SameLine();
                if (ImGui::Button("Clear all sessions...")) {
                    want_open_clear_popup = true;
                }
                if (want_open_clear_popup) {
                    ImGui::OpenPopup("Clear all sessions?");
                    want_open_clear_popup = false;
                }
                if (ImGui::BeginPopupModal("Clear all sessions?", nullptr,
                                           ImGuiWindowFlags_AlwaysAutoResize)) {
                    ImGui::TextWrapped(
                        "Delete ALL saved sessions: logs, saved states, the "
                        "context archive and the archive index. "
                        "The current conversation is cleared too. "
                        "This cannot be undone.");
                    static bool clear_memory_too = false;
                    ImGui::Checkbox("Also clear long-term memory (memory_search)",
                                    &clear_memory_too);
                    ImGui::TextDisabled(
                        "Off by default: memory is accumulated knowledge, not "
                        "the session list.");
                    if (g_busy.load()) {
                        ImGui::TextDisabled("The agent is working right now — stop it first.");
                    } else if (ImGui::Button("Delete all")) {
                        const int removed = clear_all_sessions(clear_memory_too);
                        resume_status =
                            "cleared: " + std::to_string(removed) +
                            " files/entries removed" +
                            (clear_memory_too ? " (memory cleared)" : " (memory kept)");
                        clear_memory_too = false;
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }

                ImGui::Separator();
                ImGui::TextUnformatted("Earlier sessions:");
                fs::path sessions_dir = fs::path(tim::data_dir) / "tim_coder" / "sessions";
                std::error_code ec;
                std::vector<std::string> files;
                for (auto& e : fs::directory_iterator(sessions_dir, ec)) {
                    if (e.is_regular_file() && e.path().extension() == ".log")
                        files.push_back(e.path().filename().string());
                }
                // Свежие сверху: имя содержит дату и время.
                std::sort(files.begin(), files.end(), std::greater<std::string>());
                if (files.empty()) {
                    ImGui::TextDisabled("no saved sessions");
                }
                // Окно небольшое: показываем последние 20 (как и хранит логгер).
                for (size_t i = 0; i < files.size() && i < 20; ++i) {
                    ImGui::PushID(files[i].c_str());
                    std::string preview;
                    std::string session_root;
                    {
                        std::ifstream f(sessions_dir / files[i]);
                        std::string line;
                        while (std::getline(f, line)) {
                            if (line.rfind("root: ", 0) == 0 && session_root.empty())
                                session_root = line.substr(6);
                            if (line.rfind("user_message: ", 0) == 0 && preview.empty())
                                preview = line.substr(14);
                            if (!session_root.empty() && !preview.empty()) break;
                        }
                    }
                    if (preview.size() > 60) preview = preview.substr(0, 60) + "...";
                    if (ImGui::SmallButton("Resume")) {
                        const tim::ToolResult r = tim::resume_session(files[i]);
                        resume_status = r.text;
                    }
                    // Проект сессии виден сразу: иначе resume из другого
                    // проекта выглядит как «Tim Coder переключился сам».
                    if (!session_root.empty()) {
                        ImGui::SameLine();
                        if (session_root != get_setting("tim_coder.project_root", ".")) {
                            if (ImGui::SmallButton("Switch project")) {
                                pending_project_switch = session_root;
                                want_open_project_popup = true;
                            }
                            ImGui::SameLine();
                        }
                        ImGui::TextDisabled("[root: %s]", session_root.c_str());
                    } else {
                        ImGui::SameLine();
                    }
                    ImGui::Text("%s", files[i].c_str());
                    if (!preview.empty()) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("%s", preview.c_str());
                    }
                    ImGui::PopID();
                }

                // Переключение проекта — явное действие пользователя, а не
                // побочный эффект resume. OpenPopup нельзя звать внутри
                // BeginPopupModal-проверки, поэтому открываем отдельно.
                if (want_open_project_popup) {
                    ImGui::OpenPopup("Switch project?");
                    want_open_project_popup = false;
                }
                if (ImGui::BeginPopupModal("Switch project?", nullptr,
                                           ImGuiWindowFlags_AlwaysAutoResize)) {
                    ImGui::Text("Set tim_coder.project_root to:");
                    ImGui::TextWrapped("%s", pending_project_switch.c_str());
                    if (ImGui::Button("Switch")) {
                        if (g_api && g_host && g_api->settings_set &&
                            g_api->settings_set(g_host, "tim_coder.project_root",
                                                pending_project_switch.c_str())) {
                            g_settings_ui_dirty.store(true, std::memory_order_relaxed);
                            resume_status = "project root switched to " +
                                             pending_project_switch;
                            pending_project_switch.clear();
                        } else {
                            resume_status = "error: cannot switch project root";
                        }
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel")) {
                        ImGui::CloseCurrentPopup();
                    }
                    ImGui::EndPopup();
                }
                if (!resume_status.empty()) {
                    ImGui::Separator();
                    ImGui::TextWrapped("%s", resume_status.c_str());
                }
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Plan")) {
                const tim::Json plan = tim::plan_snapshot();
                if (plan.size() == 0) {
                    ImGui::TextDisabled("no plan");
                } else {
                    for (size_t i = 0; i < plan.size(); ++i) {
                        const tim::Json& e = plan.at(i);
                        const std::string st = e.get("status").as_string_or("pending");
                        const std::string text = e.get("text").as_string_or("");
                        const int n = static_cast<int>(i + 1);
                        if (st == "done") {
                            ImGui::TextDisabled("[x] %d. %s", n, text.c_str());
                        } else if (st == "in_progress") {
                            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
                                               "[>] %d. %s", n, text.c_str());
                        } else {
                            ImGui::Text("[ ] %d. %s", n, text.c_str());
                        }
                    }
                }
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();

    if (!window_open && g_api->window_set_visible) {
        g_api->window_set_visible(g_host, g_window, 0);
    }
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