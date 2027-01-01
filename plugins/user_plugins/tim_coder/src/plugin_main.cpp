// plugin_main.cpp — точка входа плагина tim_coder.
//
// Самодостаточный плагин-агент: экспортирует 5 функций ABI и регистрирует
// режим агента "tim_coder". Вся логика — в agent.cpp/tools.cpp/skills.cpp.
#include "plugins/plugin_api.h"

#include "agent.h"
#include "compaction.h"
#include "mode_profile.h"
#include "rag_policy.h"
#include "tools.h"

#include "news/news_init.h"
#include "news/news_tools.h"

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
#include <map>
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
        dir = tim::mode_data_dir() + "/sessions";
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
    // Расход токенов в текущей сессии (сбрасывается при новой сессии).
    std::atomic<long long> session_prompt_tokens{0};
    std::atomic<long long> session_completion_tokens{0};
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

// Снимок метрик режима для хранения между переключениями: g_metrics всегда
// отражает только текущий режим, а остальные лежат здесь.
struct MetricsSnapshot {
    long long prompt_tokens = 0;
    long long completion_tokens = 0;
    long long session_prompt_tokens = 0;
    long long session_completion_tokens = 0;
    int sessions = 0;
    long long turns = 0;
    long long last_prompt_tokens = 0;
    long long peak_prompt_tokens = 0;
    long long context_window = 0;
    long long compaction_attempts = 0;
    long long effective_compactions = 0;
    long long archived_messages = 0;
    long long last_compact_before = 0;
    long long last_compact_after = 0;
    bool last_prompt_from_compaction = false;
};

static std::mutex g_mode_metrics_mtx;
static std::map<std::string, MetricsSnapshot> g_mode_metrics;

static MetricsSnapshot snapshot_from_g() {
    MetricsSnapshot s;
    s.prompt_tokens = g_metrics.prompt_tokens.load(std::memory_order_relaxed);
    s.completion_tokens = g_metrics.completion_tokens.load(std::memory_order_relaxed);
    s.session_prompt_tokens =
        g_metrics.session_prompt_tokens.load(std::memory_order_relaxed);
    s.session_completion_tokens =
        g_metrics.session_completion_tokens.load(std::memory_order_relaxed);
    s.sessions = g_metrics.sessions.load(std::memory_order_relaxed);
    s.turns = g_metrics.turns.load(std::memory_order_relaxed);
    s.last_prompt_tokens =
        g_metrics.last_prompt_tokens.load(std::memory_order_relaxed);
    s.peak_prompt_tokens =
        g_metrics.peak_prompt_tokens.load(std::memory_order_relaxed);
    s.context_window = g_metrics.context_window.load(std::memory_order_relaxed);
    s.compaction_attempts =
        g_metrics.compaction_attempts.load(std::memory_order_relaxed);
    s.effective_compactions =
        g_metrics.effective_compactions.load(std::memory_order_relaxed);
    s.archived_messages =
        g_metrics.archived_messages.load(std::memory_order_relaxed);
    s.last_compact_before =
        g_metrics.last_compact_before.load(std::memory_order_relaxed);
    s.last_compact_after =
        g_metrics.last_compact_after.load(std::memory_order_relaxed);
    s.last_prompt_from_compaction =
        g_metrics.last_prompt_from_compaction.load(std::memory_order_relaxed);
    return s;
}

static void g_from_snapshot(const MetricsSnapshot& s) {
    g_metrics.prompt_tokens.store(s.prompt_tokens, std::memory_order_relaxed);
    g_metrics.completion_tokens.store(s.completion_tokens, std::memory_order_relaxed);
    g_metrics.session_prompt_tokens.store(s.session_prompt_tokens,
                                         std::memory_order_relaxed);
    g_metrics.session_completion_tokens.store(s.session_completion_tokens,
                                             std::memory_order_relaxed);
    g_metrics.sessions.store(s.sessions, std::memory_order_relaxed);
    g_metrics.turns.store(s.turns, std::memory_order_relaxed);
    g_metrics.last_prompt_tokens.store(s.last_prompt_tokens,
                                      std::memory_order_relaxed);
    g_metrics.peak_prompt_tokens.store(s.peak_prompt_tokens,
                                      std::memory_order_relaxed);
    g_metrics.context_window.store(s.context_window, std::memory_order_relaxed);
    g_metrics.compaction_attempts.store(s.compaction_attempts,
                                       std::memory_order_relaxed);
    g_metrics.effective_compactions.store(s.effective_compactions,
                                         std::memory_order_relaxed);
    g_metrics.archived_messages.store(s.archived_messages,
                                     std::memory_order_relaxed);
    g_metrics.last_compact_before.store(s.last_compact_before,
                                       std::memory_order_relaxed);
    g_metrics.last_compact_after.store(s.last_compact_after,
                                      std::memory_order_relaxed);
    g_metrics.last_prompt_from_compaction.store(s.last_prompt_from_compaction,
                                               std::memory_order_relaxed);
}

static void reset_g_metrics() {
    g_metrics.prompt_tokens.store(0, std::memory_order_relaxed);
    g_metrics.completion_tokens.store(0, std::memory_order_relaxed);
    g_metrics.session_prompt_tokens.store(0, std::memory_order_relaxed);
    g_metrics.session_completion_tokens.store(0, std::memory_order_relaxed);
    g_metrics.sessions.store(0, std::memory_order_relaxed);
    g_metrics.turns.store(0, std::memory_order_relaxed);
    g_metrics.last_prompt_tokens.store(0, std::memory_order_relaxed);
    g_metrics.peak_prompt_tokens.store(0, std::memory_order_relaxed);
    g_metrics.context_window.store(0, std::memory_order_relaxed);
    g_metrics.compaction_attempts.store(0, std::memory_order_relaxed);
    g_metrics.effective_compactions.store(0, std::memory_order_relaxed);
    g_metrics.archived_messages.store(0, std::memory_order_relaxed);
    g_metrics.last_compact_before.store(0, std::memory_order_relaxed);
    g_metrics.last_compact_after.store(0, std::memory_order_relaxed);
    g_metrics.last_prompt_from_compaction.store(false, std::memory_order_relaxed);
}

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
// Текущая модель/роль, которую агент использует прямо сейчас (для UI статуса).
std::mutex g_current_model_mutex;
std::string g_current_model;
std::atomic<bool> g_cancel{false};
std::string g_current_agent_role;
thread_local int g_delegations_this_turn = 0;
thread_local int g_delegation_depth = 0;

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
    tim::inject_history_to_host();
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

// Лимиты модели из каталога хоста. 0 — хост не сообщил.
// role: имя роли маршрутизации (пусто/"session" — текущая модель сессии).
// Для именованной роли берём окно из её маршрута (host_model_role_info),
// иначе — из текущей модели (host_model_current). Это важно: иначе у роли
// с большой контекстом сжатие считало бы по окну сессионной модели (часто 0).
void read_model_limits(long long* context, long long* max_output,
                      const std::string& role = std::string()) {
    if (context) *context = 0;
    if (max_output) *max_output = 0;
    if (!g_api || !g_host) return;

    std::string r = role;
    if (r.empty() || r == "session") r.clear();

    // 1. Именованная роль: окно из маршрута.
    if (!r.empty() && g_api->model_role_info &&
        g_api->size >= static_cast<size_t>(offsetof(LlamaHostApi, model_role_info) +
                                           sizeof(g_api->model_role_info))) {
        char* raw = g_api->model_role_info(g_host, r.c_str());
        if (raw) {
            const std::string s(raw);
            if (g_api->free_string) g_api->free_string(g_host, raw);
            tim::Json j;
            std::string err;
            if (tim::Json::parse(s, j, &err) && j.get("found").as_bool(false)) {
                const tim::Json& route = j.get("route");
                long long c = 0, mo = 0;
                if (route.is_object()) {
                    c = route.get("context").as_int(0);
                    mo = route.get("max_output").as_int(0);
                }
                if (c <= 0) c = j.get("context").as_int(0);
                if (mo <= 0) mo = j.get("max_output").as_int(0);
                if (c > 0) { if (context) *context = c; }
                if (mo > 0) { if (max_output) *max_output = mo; }
                if (c > 0) return;
            }
        }
    }

    // 2. Текущая модель сессии (или неизвестная роль — пробуем как id модели).
    if (!g_api->model_current) return;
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
    if (context && c > 0) *context = c;
    if (max_output && mo > 0) *max_output = mo;

    // 3. Если роль не найдена как маршрут, но похожа на id модели — спросим каталог.
    if (c <= 0 && !r.empty() && g_api->model_info &&
        g_api->size >= static_cast<size_t>(offsetof(LlamaHostApi, model_info) +
                                           sizeof(g_api->model_info))) {
        char* raw2 = g_api->model_info(g_host, r.c_str());
        if (raw2) {
            const std::string s2(raw2);
            if (g_api->free_string) g_api->free_string(g_host, raw2);
            tim::Json j2;
            std::string err2;
            if (tim::Json::parse(s2, j2, &err2)) {
                long long c2 = j2.get("context").as_int(0);
                long long mo2 = j2.get("max_output").as_int(0);
                if (c2 > 0 && context) *context = c2;
                if (mo2 > 0 && max_output) *max_output = mo2;
            }
        }
    }

    // Жадность провайдера: паспортное окно часто завышено. Урезаем на 20%,
    // чтобы compaction срабатывал раньше реального предела.
    if (context && *context > 0) {
        *context = static_cast<long long>(*context * 0.8);
        if (*context < 1000) *context = 1000;
    }
    // max_output тоже урезаем на 20% — он должен быть в том же масштабе,
    // что и урезанное окно, иначе reserve в usable_budget() завышается
    // относительно реального контекста (max_output остаётся «паспортным»).
    if (max_output && *max_output > 0) {
        *max_output = static_cast<long long>(*max_output * 0.8);
        if (*max_output < 256) *max_output = 256;
    }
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

// Профили режимов, которые регистрирует этот .so. Настройки режима лежат в
// tim_coder.mode.<name>.*, поэтому дефолты здесь, а не в коде профиля.
struct TimMode {
    const char* name;
    const char* display_name;
    const char* default_groups;
    const char* default_skill_tag;
    int default_max_steps;
};

static const TimMode g_modes[] = {
    {"tim_coder", "Tim Coder", "full", "tim_coder", 60},
    {"tim_helper", "Tim Helper", "exec,fs.read,fs.write,ask_user,mode.switch,settings.domain,session,memory,host.log,web", "helper", 40},
    {"assistant", "Assistant", "fs.read,ask_user,mode.switch", "", 12},
    {"news", "News Rewriter", "fs.read,fs.write,rag,memory,image,news.domain", "news", 30},
};
constexpr size_t kModeCount = sizeof(g_modes) / sizeof(g_modes[0]);

tim::ModeProfile load_mode_profile(const TimMode& m) {
    const std::string prefix = std::string("tim_coder.mode.") + m.name + ".";
    tim::ModeProfile p;
    p.name = m.name;
    p.display_name = m.display_name;
    p.tool_groups = get_setting(prefix + "tool_groups", m.default_groups);
    if (p.tool_groups.empty()) p.tool_groups = m.default_groups;
    p.skill_tags = get_setting(prefix + "skill_tags", m.default_skill_tag);
    p.model_role = get_setting(prefix + "model_role", "");
    p.session_namespace = m.name;
    p.max_steps = get_setting_int(prefix + "max_steps", m.default_max_steps);
    if (p.max_steps <= 0) p.max_steps = m.default_max_steps;
    p.compact = get_setting_bool(prefix + "compact", true);
    if (std::string(m.name) == "tim_helper")
        p.permissions_hint = "read-only";
    else if (std::string(m.name) == "assistant")
        p.permissions_hint = "router";
    else if (std::string(m.name) == "news")
        p.permissions_hint = "news";
    else
        p.permissions_hint = "full";
    return p;
}

// Переключить данные плагина на режим: история, сессии, проекты и план у
// каждого режима свои (M4). Вызывается в начале хода, под g_busy_mutex.
void enter_mode(const tim::ModeProfile& p) {
    if (tim::mode_name == p.name) return;
    static std::map<std::string, std::string> mode_logs;
    static std::map<std::string, std::string> mode_session_ids;
    static std::map<std::string, bool> mode_pinned;
    {
        const std::string cur = g_session_logger.log_path();
        if (!cur.empty() && !tim::mode_name.empty()) {
            mode_logs[tim::mode_name] = cur;
            mode_session_ids[tim::mode_name] = tim::session_id;
            mode_pinned[tim::mode_name] = g_session_pinned.load(
                std::memory_order_relaxed);
            // Сохраняем метрики покидаемого режима.
            std::lock_guard<std::mutex> lk(g_mode_metrics_mtx);
            g_mode_metrics[tim::mode_name] = snapshot_from_g();
        }
    }
    tim::save_history();
    tim::mode_name = p.name;
    {
        std::lock_guard<std::mutex> lk(g_mode_metrics_mtx);
        auto it = g_mode_metrics.find(p.name);
        if (it != g_mode_metrics.end())
            g_from_snapshot(it->second);
        else
            reset_g_metrics();
    }
    g_session_logger.rotate();
    {
        auto it = mode_logs.find(p.name);
        if (it != mode_logs.end() && !it->second.empty())
            g_session_logger.set_next_log(it->second);
    }
    {
        auto it = mode_session_ids.find(p.name);
        if (it != mode_session_ids.end() && !it->second.empty())
            tim::session_id = it->second;
        else
            tim::session_id = "default";
    }
    {
        auto it = mode_pinned.find(p.name);
        g_session_pinned.store(
            it != mode_pinned.end() ? it->second : false,
            std::memory_order_relaxed);
    }
    tim::reset_project_state();
    tim::load_history();
    tim::load_plan();
    tim::g_history_generation.fetch_add(1, std::memory_order_relaxed);
}

// Системный промпт режима tim_coder. Живёт в плагине, а не в общем ядре:
// это профиль режима (текст правил), а цикл один для всех.
std::string tim_system_prompt(const std::string& root,
                              const std::vector<tim::Skill>& skills,
                              const std::string& skills_mode,
                              const std::string& rag_policy,
                              const std::string& skill_tag) {
    const std::string base = R"(Ты — tim_coder, минимальный AI-кодер, работающий в терминале проекта.
Ты решаешь задачи по коду: читаешь, правишь, запускаешь команды и ищешь по проекту.

Правила:
- Отвечай кратко и по делу.
- Чтобы узнать факт о проекте — используй инструменты (read/grep/glob/list), а не догадки.
- Для первого обзора проекта зови repo_map: это локальная карта (файлы + символы) из кэша, без сети; path/query сужают, max_chars ограничивает контекст. Она дешевле десятков grep/read: по карте видны номера строк, поэтому большие файлы читай диапазонами (offset/limit), а не целиком.
- Экономия токенов (обязательно): не читай файл целиком, если можно repo_map + точечный read (offset/limit); не повторяй уже прочитанное; вывод grep/read/bash держи кратким (≤ 10k символов, сужай паттерны); для чтения файлов используй read, а не bash (sed/cat/head).
- RAG: rag_index один раз на проект, затем rag_query; не переиндексируй без refresh; для структуры сначала repo_map.
- Делегирование (обязательно): если задача требует чтения/поиска/запуска тестов или сборки более чем в 1 файле или больше 1 шага — делегируй её через инструмент delegate с role="fast" и узкой задачей (task + context.files/snippets), а не выполняй сам. Делай сам только тривиальные одношаговые проверки. Это снижает расход токенов оркестратора и изолирует контекст подзадачи. Пример: delegate role="fast" task="Прочитай файл X, найди функцию Y, верни её сигнатуру" context={"files":["X"]}.
- Правки вноси через edit/write; перед правкой прочитай файл.
- Команды запускай через bash.
- Если нужно увидеть, что печатает терминал процесса llama-gui (ошибки запуска, логи плагинов, падение сервера) — читай terminal_log (pattern сужает вывод). Это терминал ХОСТА, а не проекта: вывод приложения проекта смотри через bash (он работает в корне проекта), например с редиректом в лог-файл, или читай его собственный лог.
- Не выдумывай содержимое файлов: сначала прочитай.
- Не повторяй один и тот же вызов инструмента, если он уже дал ответ.
- Если команда упала: прочитай stderr и код выхода, исправь причину. Не повторяй тот же вызов с мелкими изменениями.
- При AssertionError в патче: не повторяй тот же old-текст. Перечитай файл (read), найди актуальный фрагмент, адаптируй патч. Ограничься 2 попытками на один блок, затем спроси пользователя (ask_user) или предложи альтернативу. Не зацикливайся.
- Для веб-страниц под логином, JS-рендеринга и консоли браузера (devtools) используй web_render (headless Chromium хоста), а не только curl.
- Перед правкой локализуй корень: воспроизведи/проследи цепочку вызовов до места, где состояние портится. Для UI/событий проверь всю диспетчеризацию (контейнер → активный инструмент/обработчик → виджет), а не только один класс; для багов ввода/геометрии сверь ветки (кнопка/модификатор, rect vs path/маска, режим).
- Проверяй результат инструментами: не заявляй успех, не запустив проверку. Зелёный прогон существующих тестов — только проверка регрессий, не доказательство фикса; подтверди фикс таргетной проверкой под симптом (или воспроизводящим сценарием). Если автоматизировать нельзя — явно напиши, что проверено, а что нет.
- Не перекладывай проверку на пользователя: если можешь проверить сам (bash, web_render, логи) — проверь и покажи результат.
- Если задача неоднозначна и без ответа можно сделать не то — спроси пользователя инструментом ask_user; не спрашивай о том, что можешь выяснить сам. Вопрос один и узкий; если минимальный безопасный фикс выводится из кода — сделай его, а не спрашивай дизайн. ask_user блокирует до ответа пользователя, поэтому не вызывай его спекулятивно.
- Если пользователь сообщает, что фикс не помог — не откатывайся вслепую и не делай спекулятивный редизайн: заново локализуй по симптому (какое состояние/событие реально меняется), затем одно точечное изменение.
- Для многошаговых задач веди план инструментом todo и отмечай прогресс (pending/in_progress/done).
- Как только информации достаточно — внеси изменения через edit/write и запусти проверки, затем дай итоговый ответ БЕЗ вызова инструментов.
- Завершая задачу, всегда давай краткий итог: что изменено, какие проверки запущены и что осталось сделать.
- Навыки (.md файлы) сохраняют типовые приёмы для повтора. Прежде чем создать или изменить навык, прочитай skill_management и спроси пользователя через ask_user.
- Не останавливайся на фразе-плане («Let me inspect…»): если нужно прочитать файл, вызови read в этом же ходе.
- Для правки изображения передавай исходник в generate_image полем image (URL или локальный путь). При edit описывай ТОЛЬКО текущее изменение: не переноси тему прошлых сообщений (птица, сезон, сюжет) в промпт, если пользователь не просил. Ты не видишь референс, поэтому не описывай и не достраивай «исходную сцену» и не утверждай, что на нём есть. Если инструмент ответил, что редактирование не поддержано, скажи честно и НЕ генерируй замену.
- Ответ должен быть законченным: не обрывай его на полуслове.)";

    return base +
        "\n\nProject root: " + root +
        "\nCurrent date: " + tim::prompt_today_stamp() +
        "\nbash already runs in the project root; do not cd to /workspace." +
        tim::prompt_project_instructions(root) +
        "\n" + tim::rag_policy_hint(rag_policy) +
        "\n\nДолговременная память: у тебя есть инструменты memory_search и "
        "memory_index. Используй memory_search, когда пользователь ссылается "
        "на предыдущие задачи/решения/файлы из прошлых сессий, чтобы "
        "подгрузить только релевантные фрагменты, а не всю историю. "
        "memory_index переиндексирует логи сессий. "
        "Когда контекст сжимается, старая часть диалога и большие выводы "
        "инструментов уходят в архив; используй archive_search, если нужны "
        "детали, которых нет в сводке. " +
        std::string("session_list покажет сохранённые сессии, session_resume загрузит ") +
        "выбранную в контекст для продолжения работы, session_new начнёт " +
        "новую сессию (очистит историю). История диалога сохраняется " +
        "между запусками приложения в session_state.json." +
        tim::skills_prompt(skills, skills_mode, skill_tag);
}

// Системный промпт режима tim_helper: настройки и диагностика. У режима
// только чтение и вопрос пользователю, поэтому правила про правки проекта
// здесь не нужны.
std::string tim_helper_system_prompt(const std::string& root,
                                     const std::vector<tim::Skill>& skills,
                                     const std::string& skills_mode,
                                     const std::string& skill_tag) {
    return std::string(R"(Ты — tim_helper, режим настройки и диагностики llama-gui.
Ты помогаешь разобраться с настройками модели, сервера и плагинов.

У тебя есть инструменты для работы с настройками модели:
  - settings_get <section> — прочитать секцию (model_loading, gpu, batch, chat,
    cache, rope, sampling, model_routing). Возвращает JSON + confirm_token.
    model_routing содержит провайдеров, модели, роли, agent-профили и пресеты.
  - settings_diff <old> <new> — показать diff между двумя JSON.
  - settings_set <section> <patch> <confirm_token> — применить изменения.
    Хост делает backup и валидирует токен.

Правила:
- Отвечай кратко, на языке пользователя. Для вопросов по сессии/оркестратору:
  2-4 строки: что проверено, что найдено, вывод. Не пересказывай лог.
- Сначала прочитай текущие значения через settings_get, не выдумывай их.
- Предлагай изменение как diff «было → стало» и объясняй причину.
- Применяй изменение (settings_set) только после явного подтверждения
  пользователя через ask_user.
- Перезапуск сервера — только после явного согласия пользователя.
- У тебя есть bash (exec) для диагностики/чтения; для правок кода проекта
  предпочтителен режим Tim Coder (switch_mode), но мелкие команды (grep, cat,
  статус git) можно выполнять здесь. Не публикуй секреты.
- Для поиска в интернете используй web_search (host-провайдер: DuckDuckGo по
  умолчанию; Google CSE/Brave/SerpAPI/Yandex/SearxNG при настроенных ключах).
- Настройка поиска: ключи и провайдер хранятся в profiles/.env
  (LLAMA_GUI_SEARCH_PROVIDER, GOOGLE_CSE_API_KEY, GOOGLE_CSE_CX, BRAVE_API_KEY,
  SERPAPI_API_KEY, YANDEX_API_KEY, YANDEX_FOLDER_ID, SEARXNG_URL, BING_API_KEY).
  Можешь прочитать/изменить этот файл через read/edit/write, показать diff и
  применить только после подтверждения пользователя. Не публикуй ключи.
  Также доступен UI-диалог настроек поиска.
- Не публикуй секреты (пароли, API-ключи) в ответе.
- Завершая задачу, дай краткий итог: что проверено, что изменено,
  нужен ли перезапуск.
- Прежде чем создать или изменить навык (.md файл), прочитай
  skill_management и спроси пользователя через ask_user.

News Rewriter (диагностика):
- Источники/настройки: news tools `sources`, `settings_get`, `settings_set`,
  `diagnose`, `worker_log`, `crawl` (run/stop/status/reload).
- `crawl reload` синхронизирует конфиг воркера с ConfigStore и показывает
  эффективные источники; `worker_log` показывает, что реально делал воркер.
- Профили лежат в <data_dir>/news_rewriter/profiles/*.json, активный —
  active.json. Можно читать их через read для сверки.
- Логи воркера — через `worker_log` (не отдельные файлы).

Метрики:
- metrics — расход токенов сессии и накопительно (prompt/completion/total,
  ходы, последний/пиковый размер промпта, окно контекста, сжатия).
  По умолчанию — текущий режим. Чтобы посмотреть сессию tim_coder, когда ты
  в tim_helper, вызывай metrics с mode="tim_coder" (или mode="all" для всех
  режимов). Поля *_session сбрасываются при новой сессии, *_total
  накапливаются за время работы режима. Отвечай по этому инструменту, когда
  спрашивают про токены/расход.

Сессии и оркестратор:
- Логи сессий УЖЕ ведутся и лежат в <data_dir>/tim_coder/<mode>/sessions/*.log
  (tim_coder — оркестратор, tim_helper — этот режим, news, assistant).
  Это НЕ файлы проекта root — не ищи их через glob/grep/read в project root.
  Не проси «включить логи» — сначала проверь их через session_list.
- Для вопроса «что делал оркестратор / вызывал ли fast»: ОБЯЗАТЕЛЬНО
  session_list(mode="tim_coder" или mode="all", root="<имя проекта>" если вопрос
  по конкретному проекту), затем read по [path: ...] нужного лога и ищи строки
  "delegate", "role: fast", "TURN RESULT". Отвечай по фактам лога.
- Если в текущем режиме нет нужных логов — посмотри другие режимы через mode="all",
  не делай вывод «логов нет» без проверки.
- При вопросе по сессии tim_coder отвечай на ВСЕ подвопросы пользователя
  (был ли delegate fast, обратно в session, почему не справился). Не ограничивайся
  одной находкой.
- В логе ищи не только delegate/role fast, но и tool calls, ошибки
  (AssertionError, NameError, cancelled), TURN RESULT. Читай релевантные части
  (grep по ошибкам, offset/limit), а не только начало.
- Если delegate fast отсутствует — это нормально для простой одиночной правки:
  оркестратор работает сам, делегирование не обязательно. Поясни это пользователю,
  а не говори просто «нет строк».
- Краткость: назови сессию, 2-4 факта, итог.)") +
        "\n\nProject root: " + root +
        "\nCurrent date: " + tim::prompt_today_stamp() +
        tim::skills_prompt(skills, skills_mode, skill_tag);
}

// Системный промпт режима assistant: маршрутизатор (C3). Определяет задачу
// и предлагает подходящий режим. Не решает задачу сам — только читает и
// направляет.
std::string assistant_system_prompt(const std::string& root,
                                    const std::vector<tim::Skill>& skills,
                                    const std::string& skills_mode,
                                    const std::string& skill_tag) {
    return std::string(R"(Ты — Assistant, маршрутизатор задач llama-gui.
Ты помогаешь пользователю определить, какой режим лучше подходит для его задачи.

У тебя есть три инструмента:
  - read/list — чтобы узнать контекст задачи (файлы проекта, настройки).
  - ask_user — чтобы уточнить, что именно нужно.
  - switch_mode — чтобы переключиться в подходящий режим с согласия пользователя.

Правила:
- Определи задачу пользователя. Если она явно подходит под один из режимов
  (Tim Coder — правка кода, Tim Helper — настройки, News Rewriter — новости),
  предложи переключиться: сначала ask_user, потом switch_mode.
- Если задача неоднозначна — уточни через ask_user.
- Не пытайся выполнить задачу сам: у тебя нет bash, edit, write или web.
- Если пользователь просто задаёт вопрос — ответь из своих знаний или прочитай
  нужные файлы, не переключая режим.
- Одна смена режима за сообщение. Не переключай режим без явного согласия
  пользователя.)") +
        "\n\nProject root: " + root +
        "\nCurrent date: " + tim::prompt_today_stamp() +
        tim::skills_prompt(skills, skills_mode, skill_tag);
}

// Системный промпт режима news (бывший news_rewriter).
std::string news_system_prompt(const std::string& root,
                               const std::vector<tim::Skill>& skills,
                               const std::string& skills_mode,
                               const std::string& skill_tag) {
    return std::string(R"(Ты — News Rewriter, агент новостного рерайта в llama-gui.
Ты умеешь: извлекать текст со страниц, рерайтить через LLM, управлять
источниками, генерировать изображения и публиковать в WordPress.

## Инструменты (что для чего)
- page_fetch — загрузить страницу (с render=true для JS-сайтов вроде VK)
- page_report — разобрать структуру: заголовок, тело, обложка, список постов
- page_search — найти фрагмент в DOM по тексту
- source_probe — определить тип URL: статья, лента или RSS
- extraction_test — проверить схему извлечения (селекторы или маркеры)
- extraction_save — сохранить схему для источника
- rewrite_preview — сделать рерайт и показать результат (без публикации)
- publish_article — опубликовать в WordPress (требует title + body ИЛИ snapshot_id)
- sources — управление источниками (list/add/update/remove)
- generate_image — создать иллюстрацию (prompt на английском)
- diagnose — диагностика проблем с качеством
- sink_check — проверить подключение к WordPress
- crawl — запуск/остановка/статус автоматического обхода

## Правила работы
- Отвечай кратко и по делу, на языке пользователя.
- Источники — только через sources (add/list/update/remove).
- Если пользователь дал URL — определи его тип через source_probe, потом
  действуй по типу (rss/page/article).
- Для разведки: page_fetch → page_report → (page_search при сомнении) →
  extraction_test → extraction_save. Если extraction_test дал
  verdict_ok=true — сохраняй схему и иди дальше, не перепроверяй.

## Если сайт не открывается (thin_content / bytes≈0)
Причина почти всегда одна: JS-рендеринг. Сразу вызывай
page_fetch с render=true (headless Chromium). Этого достаточно для
99% сайтов, включая VK. Не предлагай Tor, смену User-Agent или прокси —
это тупик: VK и другие JS-сайты блокируют по сессии, а не по IP.

## VK (страницы ВКонтакте)
- Всегда page_fetch с render=true. Без рендера VK не отдаёт контент.
- URL вида ?w=wall-XXXXX_YYYYY — это ссылка на КОНКРЕТНЫЙ пост.
  Не открывай страницу сообщества — открой прямую ссылку на пост:
  https://vk.ru/wall-XXXXX_YYYYY
- Если пост не открывается — проблема в авторизации, не в сети.
  Скажи пользователю, что нужна прямая ссылка на пост или авторизация.
- Подробнее: читай навык vk.

## Публикация (publish_article)
- Публикуй ТОЛЬКО после явного согласия пользователя (ask_user).
- Если у тебя есть snapshot_id с извлечённым текстом — передавай
  snapshot_id (publish_article сам найдёт тело).
- Если снапшот не подходит (thin_content, не тот пост) — передавай
  title и body напрямую. JSON выдерживает длинные строки с \n.
  Пример: publish_article {"title":"...","body":"...","image":"...",
  "status":"publish","confirm":true}
- Изображение (image) — локальный путь или URL.

## Диагностика жалоб
«не та обложка», «короткий рерайт», «мусор в тексте»:
1) diagnose по источнику; 2) покажи пользователю причины;
3) ЖДИ согласия; 4) примени правку; 5) повтори diagnose или
rewrite_preview, покажи «было → стало».

## Общие запреты
- Обход (crawl run) — только по явной просьбе.
- Публикация, удаление источников — только после ask_user.
- Не повторяй один и тот же вызов, если он уже дал ответ.
- Завершая задачу — краткий итог: что сделано и что проверено.
- Навыки (.md файлы) сохраняют типовые приёмы. Прежде чем создать
  или изменить навык, прочитай skill_management и спроси пользователя
  через ask_user.)") +
        "\n\nРабочий каталог агента: " + root +
        "\n\nДолговременная память: у тебя есть инструменты memory_search и "
        "memory_index. Используй memory_search, когда пользователь ссылается "
        "на предыдущие задачи/решения из прошлых сессий. "
        "Когда контекст сжимается, старая часть диалога и большие выводы "
        "инструментов уходят в архив; используй archive_search, если нужны "
        "детали, которых нет в сводке. " +
        std::string("session_new начнёт новую сессию (очистит историю). ") +
        "История диалога сохраняется между запусками приложения." +
        tim::skills_prompt(skills, skills_mode, skill_tag);
}

char* run_agent_turn(LlamaPluginHost* host, const char* user_message,
                     const char* attachments_json, const TimMode& mode) {
    (void)host;
    if (!g_api || !g_host) return strdup("error: plugin not initialized");

    std::lock_guard<std::mutex> lk(g_busy_mutex);
    g_busy.store(true);
    g_cancel.store(false);

    const std::string project_root =
        get_setting("tim_coder.project_root", ".");
    // Сначала переключаем данные режима (история/сессии/проекты), потом
    // проект внутри него. Каталог режима выбирается по ModeProfile.
    const tim::ModeProfile profile = load_mode_profile(mode);
    enter_mode(profile);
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
    // Профиль инструментов: у режима свой набор групп; full/code/minimal
    // остаются алиасами для совместимости.
    cfg.tool_profile = profile.tool_groups;
    if (cfg.tool_profile.empty()) cfg.tool_profile = "full";
    cfg.max_steps = profile.max_steps;
    if (cfg.max_steps <= 0) cfg.max_steps = 30;
    if (cfg.max_steps > 200) cfg.max_steps = 200;
    cfg.model_role = profile.model_role.empty()
                         ? get_setting("tim_coder.model_role", "")
                         : profile.model_role;
    cfg.escalation_role = get_setting("tim_coder.escalation_role", "");
    g_current_agent_role = cfg.model_role.empty() ? "session" : cfg.model_role;
    // Текущая модель для UI статуса.
    {
        std::string cur = g_current_agent_role;
        if (g_api && g_api->model_role_info) {
            char* raw = g_api->model_role_info(g_host, cur.c_str());
            if (raw) {
                std::string j(raw);
                if (g_api->free_string) g_api->free_string(g_host, raw);
                tim::Json info;
                std::string perr;
                if (tim::Json::parse(j, info, &perr) && info.is_object() &&
                    info.get("found").as_bool()) {
                    const std::string m = info.get("model").as_string_or("");
                    if (!m.empty()) cur = m;
                }
            }
        }
        std::lock_guard<std::mutex> lk(g_current_model_mutex);
        g_current_model = cur;
    }
    g_delegations_this_turn = 0;
    g_delegation_depth = 0;

    // Свежий список ролей из реестра хоста (для подсказки модели).
    tim::g_available_agent_roles.clear();
    if (g_api && g_api->size >= offsetof(LlamaHostApi, model_roles_list) +
                                    sizeof(g_api->model_roles_list) &&
        g_api->model_roles_list) {
        char* raw = g_api->model_roles_list(g_host);
        if (raw) {
            std::string json(raw);
            if (g_api->free_string) g_api->free_string(g_host, raw);
            tim::Json parsed;
            std::string perr;
            if (tim::Json::parse(json, parsed, &perr) && parsed.is_object()) {
                const tim::Json& arr = parsed.get("roles");
                if (arr.is_array()) {
                    for (size_t i = 0; i < arr.size(); ++i) {
                        const std::string name = arr.at(i).as_string_or("");
                        if (!name.empty()) tim::g_available_agent_roles.push_back(name);
                    }
                }
            }
        }
    }
    const std::string rag_policy = tim::resolve_rag_policy(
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

    // Хуки режима: промпт и набор инструментов tim_coder. Сам цикл общий
    // (plugins/common/agent_core), поэтому всё предметное приходит отсюда.
    {
        const std::string skills_mode = cfg.skills_mode;
        const std::string skill_tag = profile.skill_tags;
        const bool helper = profile.name == "tim_helper";
        const bool assistant = profile.name == "assistant";
        const bool news_mode = profile.name == "news";
        const std::string tool_profile = cfg.tool_profile;
        const std::vector<std::string> available_roles = tim::g_available_agent_roles;
        cfg.hooks.build_system_prompt =
            [skills_mode, rag_policy, skill_tag, helper, assistant, news_mode,
             available_roles](const std::string& root,
                              const std::vector<tim::Skill>& skills) {
                std::string base;
                if (helper)
                    base = tim_helper_system_prompt(root, skills, skills_mode,
                                                    skill_tag);
                else if (assistant)
                    base = assistant_system_prompt(root, skills, skills_mode,
                                                   skill_tag);
                else if (news_mode)
                    base = news_system_prompt(root, skills, skills_mode,
                                              skill_tag);
                else
                    base = tim_system_prompt(root, skills, skills_mode, rag_policy,
                                             skill_tag);
                if (!available_roles.empty()) {
                    std::string list;
                    for (size_t i = 0; i < available_roles.size(); ++i) {
                        if (i) list += ", ";
                        list += available_roles[i];
                    }
                    base += "\\n\\nДоступные роли агентов для delegate/review: " +
                            list + ".";
                }
                return base;
            };
        cfg.hooks.build_tools_request = [](const std::string& profile,
                                           bool required) {
            return std::string("{\"tools\":") + tim::build_tools_json(profile) +
                   ",\"tool_choice\":\"" + (required ? "required" : "auto") +
                   "\"}";
        };
        cfg.hooks.execute_tool =
            [tool_profile](const std::string& name, const tim::Json& args,
                           const std::string& root) {
                for (const auto& s : tim::tool_specs()) {
                    if (s.name != name) continue;
                    if (!tim::tool_profile_allows(tool_profile, s.groups)) {
                        return tim::ToolResult{
                            "error: tool '" + name +
                                "' is not available in this mode",
                            true};
                    }
                    break;
                }
                return tim::execute_tool(name, args, root);
            };
        cfg.hooks.is_read_only = [](const std::string& name) {
            return tim::tool_is_read_only(name);
        };
        cfg.hooks.is_session_tool = [](const std::string& name) {
            return name == "session_resume" || name == "session_new";
        };
    }

    // Сжатие контекста: лимиты модели + пользовательские настройки.
    cfg.compact_enabled =
        profile.compact && get_setting_bool("tim_coder.compact_enabled", true);
    cfg.compact_threshold = get_setting_double("tim_coder.compact_threshold", 0.6);
    cfg.compact_keep_turns = get_setting_int("tim_coder.compact_keep_turns", 2);
    long long ctx_window = 0, max_output = 0;
    read_model_limits(&ctx_window, &max_output, cfg.model_role);
    if (ctx_window <= 0) {
        long long manual = get_setting_int("tim_coder.context_window", 0);
        if (manual > 0) ctx_window = manual;
    }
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
        g_metrics.session_prompt_tokens.store(0, std::memory_order_relaxed);
        g_metrics.session_completion_tokens.store(0, std::memory_order_relaxed);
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
        g_metrics.session_prompt_tokens.fetch_add(p, std::memory_order_relaxed);
        g_metrics.session_completion_tokens.fetch_add(c, std::memory_order_relaxed);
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
    std::string result;
    try {
        result = agent.run(
            msg, g_cancel, attachments_json ? attachments_json : "[]");
    } catch (const std::exception& e) {
        result = "{\"ok\":false,\"error\":\"agent exception\"}";
    } catch (...) {
        result = "{\"ok\":false,\"error\":\"agent crashed\"}";
    }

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
    const TimMode* mode = static_cast<const TimMode*>(user_data);
    if (!mode) return strdup("error: agent mode without profile");
    return run_agent_turn(host, user_message, nullptr, *mode);
}

char* on_message_ex(LlamaPluginHost* host, const char* user_message,
                    const char* attachments_json, void* user_data) {
    const TimMode* mode = static_cast<const TimMode*>(user_data);
    if (!mode) return strdup("error: agent mode without profile");
    return run_agent_turn(host, user_message, attachments_json, *mode);
}

void on_stop(LlamaPluginHost* host, void* user_data) {
    (void)host; (void)user_data;
    g_cancel.store(true);
}

int is_busy(LlamaPluginHost* host, void* user_data) {
    (void)host; (void)user_data;
    return g_busy.load() ? 1 : 0;
}

void get_current_model(LlamaPluginHost* host, void* user_data, char* buf,
                       size_t buf_size) {
    (void)host; (void)user_data;
    if (!buf || buf_size == 0) return;
    buf[0] = '\0';
    std::lock_guard<std::mutex> lk(g_current_model_mutex);
    if (g_current_model.empty()) return;
    std::strncpy(buf, g_current_model.c_str(), buf_size - 1);
    buf[buf_size - 1] = '\0';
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
    // Базовый режим: остальные режимы живут в подкаталогах его данных.
    tim::mode_name = "tim_coder";

    // Хост и API для dialog_input (sudo и т.п.).
    tim::g_host = host;
    tim::g_api = api;

    // Долгие инструменты (генерация изображения) видят кнопку Стоп.
    tim::is_cancelled = []() { return g_cancel.load(); };

    // Инструмент session_new чистит историю сам; здесь — только ротация
    // лога, чтобы следующая сессия получила новый файл и новый каталог
    // архива.
    tim::request_new_session = []() { switch_to_new_session_log(); };

    // Метрики текущей сессии: отдаём счётчики g_metrics в виде JSON.
    // Вспомогательная сериализация MetricsSnapshot в JSON.
    auto metrics_json_from = [](const MetricsSnapshot& s) -> tim::Json {
        tim::Json j = tim::Json::object();
        j.set("sessions_total", tim::Json((long long)s.sessions));
        j.set("turns_session", tim::Json((long long)s.turns));
        j.set("prompt_tokens_session",
              tim::Json((long long)s.session_prompt_tokens));
        j.set("completion_tokens_session",
              tim::Json((long long)s.session_completion_tokens));
        j.set("total_tokens_session",
              tim::Json((long long)(s.session_prompt_tokens +
                                   s.session_completion_tokens)));
        j.set("prompt_tokens_total",
              tim::Json((long long)s.prompt_tokens));
        j.set("completion_tokens_total",
              tim::Json((long long)s.completion_tokens));
        j.set("total_tokens_total",
              tim::Json((long long)(s.prompt_tokens + s.completion_tokens)));
        j.set("last_prompt_tokens_session",
              tim::Json((long long)s.last_prompt_tokens));
        j.set("peak_prompt_tokens_session",
              tim::Json((long long)s.peak_prompt_tokens));
        j.set("last_prompt_from_compaction",
              tim::Json(s.last_prompt_from_compaction));
        j.set("context_window_tokens",
              tim::Json((long long)s.context_window));
        j.set("compaction_attempts_session",
              tim::Json((long long)s.compaction_attempts));
        j.set("effective_compactions_session",
              tim::Json((long long)s.effective_compactions));
        j.set("archived_messages_session",
              tim::Json((long long)s.archived_messages));
        j.set("last_compaction_before",
              tim::Json((long long)s.last_compact_before));
        j.set("last_compaction_after",
              tim::Json((long long)s.last_compact_after));
        j.set("note",
              tim::Json(std::string(
                  "prompt_tokens_total/completion_tokens_total are cumulative "
                  "for this mode; *_session counters reset on a new session. "
                  "last_prompt_tokens_session approximates current context "
                  "size.")));
        return j;
    };

    tim::metrics_provider =
        [metrics_json_from](const std::string& mode) -> std::string {
        std::string m = mode;
        if (m.empty() || m == "current") m = tim::mode_name;

        if (m == "all") {
            tim::Json out = tim::Json::object();
            // Текущий режим — из g_metrics.
            {
                std::lock_guard<std::mutex> lk(g_mode_metrics_mtx);
                MetricsSnapshot cur = snapshot_from_g();
                out.set(tim::mode_name.empty() ? std::string("tim_coder")
                                              : tim::mode_name,
                        metrics_json_from(cur));
                for (const auto& kv : g_mode_metrics) {
                    if (kv.first == tim::mode_name) continue;
                    out.set(kv.first, metrics_json_from(kv.second));
                }
            }
            return out.dump();
        }

        if (m == tim::mode_name) {
            std::lock_guard<std::mutex> lk(g_mode_metrics_mtx);
            return metrics_json_from(snapshot_from_g()).dump();
        }

        std::lock_guard<std::mutex> lk(g_mode_metrics_mtx);
        auto it = g_mode_metrics.find(m);
        if (it == g_mode_metrics.end())
            return std::string("{\"ok\":false,\"error\":\"no metrics for mode: " +
                               m + "\"}");
        return metrics_json_from(it->second).dump();
    };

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
            (fs::path(tim::mode_data_dir()) / "sessions" / session_name)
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

    // Инжектируем историю в чат хоста, чтобы пользователь видел,
    // на чём остановилась работа.
    tim::inject_history_to_host();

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
    if (api->rag_scope_remove_document)
        tim::rag_scope_remove_document =
            [host, api](const std::string& scope,
                        const std::string& path) -> std::string {
                char* p = api->rag_scope_remove_document(host, scope.c_str(),
                                                        path.c_str());
                std::string s = p ? p : "";
                if (p && api->free_string) api->free_string(host, p);
                return s;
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

    if (api->size >=
            offsetof(LlamaHostApi, web_search) + sizeof(api->web_search) &&
        api->web_search) {
        tim::web_search = [host, api](const std::string& query,
                                     const std::string& opts) -> std::string {
            char* p = api->web_search(host, query.c_str(), opts.c_str());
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

    // Один .so регистрирует несколько режимов: селектор чата показывает их
    // все, а профиль режима приходит в on_message через user_data.
    for (const TimMode& m : g_modes) {
        LlamaPluginAgentMode mode = {};
        mode.name = m.name;
        mode.display_name = m.display_name;
        mode.on_message = on_message;
        mode.on_message_ex = on_message_ex;
        mode.on_stop = on_stop;
        mode.is_busy = is_busy;
        mode.get_current_model = get_current_model;
        mode.user_data = const_cast<TimMode*>(&m);
        if (api->agent_mode_register) api->agent_mode_register(host, &mode);
    }
    if (api->log)
        api->log(host, LLAMA_LOG_INFO, "tim_coder: agent modes registered");

    // Инициализация подсистемы news (ConfigStore, Worker, UI).
    if (api->path_data_dir) {
        const char* p = api->path_data_dir(host);
        const std::string dd = (p && *p) ? std::string(p) : ".";
        news_rewriter::init_news_subsystem(host, api, dd);
        news_rewriter::register_news_commands(host, api, g_menu);
        // Мост к news-инструментам (tools.cpp использует function pointers).
        tim::news_tools_specs_provider = news_rewriter::news_tools_specs_json;
        tim::news_tools_executor =
            [](const std::string& name, const std::string& args_json)
            -> std::pair<std::string, bool> {
                auto reply = news_rewriter::execute_news_tool(name, args_json);
                return {reply.text, reply.handled};
            };
    }

    // Мост делегирования (A2): реализация в plugin_main, tools.cpp вызывает
    // через function pointer. Изоляция, лимиты и подтверждение — здесь.
    if (g_api && g_api->size >= offsetof(LlamaHostApi, model_role_info) +
                                    sizeof(g_api->model_role_info) &&
        g_api->model_role_info) {
        tim::run_delegated_task =
            [host](const std::string& role, const std::string& preset,
                   const std::string& task, const std::string& context_json,
                   const std::string& root) -> std::string {
                char* raw = g_api->model_role_info(g_host, role.c_str());
                if (!raw) {
                    return "{\"ok\":false,\"status\":\"failed\","
                           "\"error\":\"host returned no role info\"}";
                }
                std::string info_json(raw);
                if (g_api->free_string) g_api->free_string(g_host, raw);

                tim::Json info;
                std::string perr;
                if (!tim::Json::parse(info_json, info, &perr) ||
                    !info.is_object()) {
                    return "{\"ok\":false,\"status\":\"failed\","
                           "\"error\":\"bad role info JSON\"}";
                }
                if (!info.get("found").as_bool()) {
                    const std::string err =
                        info.get("error").as_string_or("unknown role");
                    tim::Json out = tim::Json::object();
                    out.set("ok", tim::Json(false));
                    out.set("status", tim::Json(std::string("failed")));
                    out.set("error", tim::Json(err));
                    return out.dump();
                }

                const tim::Json& agent = info.get("agent");
                const std::string model =
                    info.get("model").as_string_or(role);
                const std::string behavior =
                    agent.get("behavior").as_string_or("");

                // Родительская роль должна разрешать делегирование в role.
                const std::string parent_role = g_current_agent_role.empty()
                                                  ? "session"
                                                  : g_current_agent_role;
                int parent_max_delegations = 4;
                char* parent_raw =
                    g_api->model_role_info(g_host, parent_role.c_str());
                if (parent_raw) {
                    std::string parent_json(parent_raw);
                    if (g_api->free_string)
                        g_api->free_string(g_host, parent_raw);
                    tim::Json parent_info;
                    std::string pperr;
                    if (tim::Json::parse(parent_json, parent_info, &pperr) &&
                        parent_info.is_object() &&
                        parent_info.get("found").as_bool()) {
                        const tim::Json& pa = parent_info.get("agent");
                        const tim::Json& dto = pa.get("delegate_to");
                        bool allowed = false;
                        if (dto.is_array()) {
                            for (size_t i = 0; i < dto.size(); ++i) {
                                if (dto.at(i).as_string_or("") == role) {
                                    allowed = true;
                                    break;
                                }
                            }
                        }
                        // Простой режим: если у родителя нет профиля, но он
                        // session — разрешаем только явно перечисленные роли.
                        if (!allowed) {
                            tim::Json out = tim::Json::object();
                            out.set("ok", tim::Json(false));
                            out.set("status", tim::Json(std::string("failed")));
                            out.set("error", tim::Json(std::string(
                                             "role '" + parent_role +
                                             "' cannot delegate to '" +
                                             role + "'")));
                            return out.dump();
                        }
                        // Ограничение глубины вложенности делегирования:
                        // без него цикл ролей (A->B->A) или слишком глубокая
                        // цепочка могли уйти в бесконечную рекурсию и
                        // «повесить» приложение.
                        const int role_max_depth =
                            agent.get("max_depth").as_int(1);
                        const int safe_max_depth =
                            (role_max_depth < 1) ? 1 : role_max_depth;
                        if (g_delegation_depth >= safe_max_depth) {
                            tim::Json out = tim::Json::object();
                            out.set("ok", tim::Json(false));
                            out.set("status", tim::Json(std::string("failed")));
                            out.set("error", tim::Json(std::string(
                                             "delegation depth limit reached for role '" +
                                             role + "'")));
                            return out.dump();
                        }
                        parent_max_delegations =
                            pa.get("max_delegations_per_turn").as_int(0);
                        if (parent_max_delegations <= 0)
                            parent_max_delegations = 4;
                        if (parent_max_delegations > 20)
                            parent_max_delegations = 20;
                    }
                }

                if (parent_max_delegations > 0 &&
                    g_delegations_this_turn >= parent_max_delegations) {
                    tim::Json out = tim::Json::object();
                    out.set("ok", tim::Json(false));
                    out.set("status", tim::Json(std::string("failed")));
                    out.set("error", tim::Json(std::string(
                                     "delegation limit reached for role '" +
                                     parent_role + "'")));
                    return out.dump();
                }
                if (parent_max_delegations > 0) g_delegations_this_turn++;

                const std::string confirm =
                    agent.get("confirm").as_string_or("always");

                // Выбор пресета.
                const tim::Json& presets = agent.get("presets");
                tim::Json chosen_preset;
                bool has_preset = false;
                std::string preset_name = preset;
                if (presets.is_array() && presets.size() > 0) {
                    if (preset_name.empty()) {
                        chosen_preset = presets.at(0);
                        has_preset = true;
                        preset_name =
                            chosen_preset.get("name").as_string_or("");
                    } else {
                        for (size_t i = 0; i < presets.size(); ++i) {
                            if (presets.at(i).get("name").as_string_or("") ==
                                preset_name) {
                                chosen_preset = presets.at(i);
                                has_preset = true;
                                break;
                            }
                        }
                        if (!has_preset) {
                            tim::Json out = tim::Json::object();
                            out.set("ok", tim::Json(false));
                            out.set("status", tim::Json(std::string("failed")));
                            out.set("error", tim::Json(std::string(
                                             "unknown preset: " + preset_name)));
                            return out.dump();
                        }
                    }
                }

                // Подтверждение, если политика не auto.
                if (confirm != "auto") {
                    std::ostringstream q;
                    q << "Делегировать задачу роли " << role
                      << " (модель " << model << ")";
                    if (!preset_name.empty())
                        q << ", пресет " << preset_name;
                    q << "?\n\nЗадача: " << task;
                    tim::Json args = tim::Json::object();
                    args.set("question", tim::Json(q.str()));
                    tim::ToolResult ask = tim::execute_tool("ask_user", args, root);
                    std::string answer = ask.text;
                    std::string low = answer;
                    std::transform(low.begin(), low.end(), low.begin(),
                                   [](unsigned char c) {
                                       return (char)std::tolower(c);
                                   });
                    if (answer.empty() || low.find("cancel") == 0 ||
                        low == "no" || low == "нет" || low == "n" ||
                        low == "отмена") {
                        tim::Json out = tim::Json::object();
                        out.set("ok", tim::Json(true));
                        out.set("status", tim::Json(std::string("cancelled")));
                        out.set("summary",
                                tim::Json(std::string("declined by user")));
                        return out.dump();
                    }
                }

                // Параметры профиля.
                std::string tool_groups =
                    agent.get("tool_groups").as_string_or("full");
                bool read_only =
                    agent.get("read_only").as_bool();
                int max_steps = agent.get("max_steps").as_int();
                std::string escalate_to =
                    agent.get("escalate_to").as_string_or("");
                std::string skills_mode =
                    get_setting("tim_coder.skills_mode", "index");
                double temperature = -1.0;
                std::string reasoning;

                if (has_preset) {
                    const std::string tg =
                        chosen_preset.get("tool_groups").as_string_or("");
                    if (!tg.empty()) tool_groups = tg;
                    if (chosen_preset.get("read_only").as_bool())
                        read_only = true;
                    const int ps =
                        chosen_preset.get("max_steps").as_int();
                    if (ps > 0) max_steps = ps;
                    const std::string sm =
                        chosen_preset.get("skills_mode").as_string_or("");
                    if (!sm.empty()) skills_mode = sm;
                    if (chosen_preset.has("temperature"))
                        temperature = chosen_preset.get("temperature").as_double();
                    reasoning =
                        chosen_preset.get("reasoning").as_string_or("");
                }
                if (read_only) {
                    tool_groups =
                        "fs.read,project.map,rag,memory,todo,ask_user,host.log";
                }
                if (max_steps <= 0) max_steps = 20;
                if (max_steps > 200) max_steps = 200;
                if (skills_mode != "full" && skills_mode != "index" &&
                    skills_mode != "off")
                    skills_mode = "index";

                // Сборка конфига дочернего агента.
                TimMode base_mode = g_modes[0];
                tim::ModeProfile profile = load_mode_profile(base_mode);
                profile.tool_groups = tool_groups;
                profile.max_steps = max_steps;
                profile.skill_tags = base_mode.default_skill_tag;

                const std::string rag_policy = tim::resolve_rag_policy(
                    get_setting("tim_coder.rag_policy", "auto"),
                    query_rag_embedding_local());

                tim::AgentConfig cfg;
                cfg.root = root;
                cfg.skills_dir = resolve_skills_dir();
                cfg.skills_mode = skills_mode;
                cfg.tool_profile = profile.tool_groups;
                cfg.max_steps = profile.max_steps;
                cfg.model_role = role;
                cfg.escalation_role = escalate_to;
                cfg.temperature = temperature;
                cfg.reasoning = reasoning;
                cfg.compact_enabled = false;
                cfg.textual_tool_calls = true;

                const std::string sm = cfg.skills_mode;
                const std::string rp = rag_policy;
                const std::string st = profile.skill_tags;
                cfg.hooks.build_system_prompt =
                    [sm, rp, st, behavior](const std::string& r,
                                           const std::vector<tim::Skill>& skills) {
                        std::string base =
                            tim_system_prompt(r, skills, sm, rp, st);
                        if (behavior == "reviewer" || behavior == "auditor") {
                            base += "\\n\\nROLE: independent reviewer/auditor. "
                                    "Do not edit files. Report concrete, "
                                    "evidence-based findings.";
                        } else if (behavior == "planner") {
                            base += "\\n\\nROLE: architect/planner. Produce a "
                                    "plan and acceptance criteria. Do not edit "
                                    "files.";
                        }
                        return base;
                    };
                cfg.hooks.build_tools_request =
                    [](const std::string& p, bool required) {
                        return std::string("{\"tools\":") +
                               tim::build_tools_json(p) +
                               ",\"tool_choice\":\"" +
                               (required ? "required" : "auto") + "\"}";
                    };
                cfg.hooks.execute_tool =
                    [tool_profile = cfg.tool_profile](
                        const std::string& name, const tim::Json& args,
                        const std::string& r) {
                        for (const auto& s : tim::tool_specs()) {
                            if (s.name != name) continue;
                            if (!tim::tool_profile_allows(tool_profile,
                                                          s.groups)) {
                                return tim::ToolResult{
                                    "error: tool '" + name +
                                        "' is not available in this mode",
                                    true};
                            }
                            break;
                        }
                        return tim::execute_tool(name, args, r);
                    };
                cfg.hooks.is_read_only =
                    [](const std::string& name) {
                        return tim::tool_is_read_only(name);
                    };
                cfg.hooks.is_session_tool =
                    [](const std::string& name) { return false; };

                cfg.log = [](const std::string& m) {
                    if (g_api && g_api->log)
                        g_api->log(g_host, LLAMA_LOG_INFO,
                                   ("tim_coder/delegate: " + m).c_str());
                };
                cfg.push_event = [role](const std::string& m) {
                    if (g_api && g_api->agent_mode_push_event)
                        g_api->agent_mode_push_event(
                            g_host, (std::string("[") + role + "] " + m).c_str());
                };

                cfg.history = tim::Json::array();
                cfg.history_out = nullptr;

                // Формируем пользовательское сообщение с задачей и
                // ограниченным контекстом.
                std::ostringstream um;
                um << task;
                tim::Json ctx;
                std::string perr2;
                if (tim::Json::parse(context_json, ctx, &perr2) && ctx.is_object()) {
                    const tim::Json& files = ctx.get("files");
                    if (files.is_array() && files.size() > 0) {
                        um << "\n\nRelevant files (contents, possibly truncated):\n";
                        for (size_t i = 0; i < files.size(); ++i) {
                            const std::string path = files.at(i).as_string_or("");
                            if (path.empty()) continue;
                            std::ifstream in(std::filesystem::path(root) / path,
                                             std::ios::binary);
                            std::string content;
                            if (in) {
                                std::ostringstream ss;
                                ss << in.rdbuf();
                                content = ss.str();
                            }
                            if (content.size() > 4000) content.resize(4000);
                            um << "\n### " << path << "\n";
                            if (content.empty()) um << "(could not read file)\n";
                            else um << content << "\n";
                        }
                    }
                    const tim::Json& snippets = ctx.get("snippets");
                    if (snippets.is_array() && snippets.size() > 0) {
                        um << "\nSnippets:\n";
                        for (size_t i = 0; i < snippets.size(); ++i)
                            um << snippets.at(i).dump() << "\n";
                    }
                } else {
                    std::string ctx_raw = context_json;
                    if (ctx_raw.size() > 8000) ctx_raw.resize(8000);
                    if (!ctx_raw.empty() && ctx_raw != "{}") {
                        um << "\n\nContext (JSON, possibly truncated):\n" << ctx_raw;
                    }
                }

                // Учитываем глубину вложенности для защиты от рекурсии.
                const int prev_delegation_depth = g_delegation_depth;
                g_delegation_depth++;
                std::string prev_model;
                {
                    std::lock_guard<std::mutex> lk(g_current_model_mutex);
                    prev_model = g_current_model;
                    g_current_model = model;
                }
                tim::Agent child(g_host, g_api, cfg);
                std::string result;
                try {
                    result = child.run(um.str(), g_cancel, "[]");
                } catch (...) {
                    g_delegation_depth = prev_delegation_depth;
                    {
                        std::lock_guard<std::mutex> lk(g_current_model_mutex);
                        g_current_model = prev_model;
                    }
                    throw;
                }
                g_delegation_depth = prev_delegation_depth;
                {
                    std::lock_guard<std::mutex> lk(g_current_model_mutex);
                    g_current_model = prev_model;
                }

                std::string status = "done";
                if (result.rfind("cancelled", 0) == 0)
                    status = "cancelled";
                else if (result.rfind("error:", 0) == 0)
                    status = "failed";

                tim::Json out = tim::Json::object();
                out.set("ok", tim::Json(status == "done"));
                out.set("status", tim::Json(status));
                out.set("summary", tim::Json(result));
                out.set("changes", tim::Json::array());
                out.set("verification", tim::Json::array());
                out.set("issues", tim::Json::array());
                out.set("questions", tim::Json::array());
                out.set("artifact", tim::Json(std::string("")));
                tim::Json usage = tim::Json::object();
                usage.set("prompt_tokens", tim::Json(0LL));
                usage.set("completion_tokens", tim::Json(0LL));
                out.set("usage", usage);
                out.set("role", tim::Json(role));
                out.set("model", tim::Json(model));
                out.set("preset", tim::Json(preset_name));
                return out.dump();
            };
    }

    return 0;
}

LLAMA_PLUGIN_EXPORT void ll_plugin_render(void) {
    if (!g_host || !g_api || !g_window) return;
    if (!ImGui::GetCurrentContext()) return;
    // Окно Tim Coder скрыто хостом (меню/крестик): ничего не рисуем, иначе
    // render_always в WindowCoordinator поднимал бы окно каждый кадр, и его
    // нельзя было бы закрыть. News Rewriter проверяет свою видимость сам.
    if (g_api->window_is_visible && g_api->window_is_visible(g_host, g_window) != 1) {
        news_rewriter::render_news_ui(g_host, g_api, g_window);
        return;
    }
    // Начинаем блок Tim Coder. Выходить из ll_plugin_render рано нельзя —
    // news-окно (render_news_ui) висит на том же g_window, но проверяет свою
    // видимость самостоятельно внутри себя.
    // (guard-return убран, заменён на ранний End() после блока Tim Coder)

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
    static int compact_context_window = 0;
    // Поля профилей режимов (M4): у каждого режима свои группы инструментов,
    // тег навыков, роль и лимит шагов.
    static char buf_mode_groups[kModeCount][256];
    static char buf_mode_tags[kModeCount][128];
    static char buf_mode_role[kModeCount][128];
    static int mode_max_steps[kModeCount] = {};
    static bool loaded = false;
    static std::string compact_status;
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
            get_setting_double("tim_coder.compact_threshold", 0.6));
        if (compact_threshold < 0.1f) compact_threshold = 0.1f;
        if (compact_threshold > 0.99f) compact_threshold = 0.99f;
        compact_keep_turns = get_setting_int("tim_coder.compact_keep_turns", 2);
        if (compact_keep_turns < 1) compact_keep_turns = 1;
        if (compact_keep_turns > 20) compact_keep_turns = 20;
        compact_context_window = get_setting_int("tim_coder.context_window", 0);
        if (compact_context_window < 0) compact_context_window = 0;
        for (size_t i = 0; i < kModeCount; ++i) {
            const tim::ModeProfile mp = load_mode_profile(g_modes[i]);
            std::strncpy(buf_mode_groups[i], mp.tool_groups.c_str(),
                         sizeof(buf_mode_groups[i]) - 1);
            buf_mode_groups[i][sizeof(buf_mode_groups[i]) - 1] = '\0';
            std::strncpy(buf_mode_tags[i], mp.skill_tags.c_str(),
                         sizeof(buf_mode_tags[i]) - 1);
            buf_mode_tags[i][sizeof(buf_mode_tags[i]) - 1] = '\0';
            std::strncpy(buf_mode_role[i], mp.model_role.c_str(),
                         sizeof(buf_mode_role[i]) - 1);
            buf_mode_role[i][sizeof(buf_mode_role[i]) - 1] = '\0';
            mode_max_steps[i] = mp.max_steps;
        }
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
                if (ImGui::Checkbox("Enabled", &compact_enabled)) {
                    if (g_api->settings_set)
                        g_api->settings_set(g_host, "tim_coder.compact_enabled",
                                           compact_enabled ? "1" : "0");
                }
                if (ImGui::SliderFloat("Threshold", &compact_threshold, 0.1f, 0.99f,
                                       "%.2f of usable context")) {
                    if (g_api->settings_set)
                        g_api->settings_set(g_host, "tim_coder.compact_threshold",
                                           std::to_string(compact_threshold).c_str());
                }
                if (ImGui::InputInt("Keep recent turns", &compact_keep_turns)) {
                    if (compact_keep_turns < 1) compact_keep_turns = 1;
                    if (compact_keep_turns > 20) compact_keep_turns = 20;
                    if (g_api->settings_set)
                        g_api->settings_set(g_host, "tim_coder.compact_keep_turns",
                                           std::to_string(compact_keep_turns).c_str());
                }
                if (compact_keep_turns < 1) compact_keep_turns = 1;
                if (compact_keep_turns > 20) compact_keep_turns = 20;
                if (ImGui::InputInt("Context window (0=auto)", &compact_context_window)) {
                    if (compact_context_window < 0) compact_context_window = 0;
                    if (g_api->settings_set)
                        g_api->settings_set(g_host, "tim_coder.context_window",
                                           std::to_string(compact_context_window).c_str());
                }
                if (compact_context_window < 0) compact_context_window = 0;
                ImGui::TextWrapped(
                    "Manual override when the host does not report a window "
                    "(e.g. session model). 0 = use the model's reported window.");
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
                        g_api->settings_set(g_host, "tim_coder.context_window",
                                            std::to_string(compact_context_window).c_str());
                    }
                }
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Modes")) {
                ImGui::TextWrapped(
                    "Один плагин регистрирует несколько режимов. У каждого "
                    "свой набор инструментов, навыки и сессия; общие "
                    "настройки — во вкладке Settings.");
                for (size_t i = 0; i < kModeCount; ++i) {
                    ImGui::PushID(static_cast<int>(i));
                    if (i) ImGui::Separator();
                    ImGui::TextUnformatted(g_modes[i].display_name);
                    ImGui::InputText("Tool groups", buf_mode_groups[i],
                                     sizeof(buf_mode_groups[i]));
                    ImGui::TextWrapped(
                        "full, code, minimal или список групп через запятую "
                        "(fs.read, fs.write, exec, web, rag, image, memory, "
                        "session, todo, ask_user, news.domain, settings.domain).");
                    ImGui::InputText("Skill tag", buf_mode_tags[i],
                                     sizeof(buf_mode_tags[i]));
                    ImGui::TextWrapped(
                        "Навыки с чужим Modes в этот режим не попадают.");
                    ImGui::InputText("Model role", buf_mode_role[i],
                                     sizeof(buf_mode_role[i]));
                    ImGui::InputInt("Max steps", &mode_max_steps[i]);
                    if (mode_max_steps[i] <= 0) mode_max_steps[i] = 1;
                    if (ImGui::Button("Save")) {
                        if (g_api->settings_set) {
                            const std::string prefix =
                                std::string("tim_coder.mode.") + g_modes[i].name + ".";
                            g_api->settings_set(
                                g_host, (prefix + "tool_groups").c_str(),
                                buf_mode_groups[i]);
                            g_api->settings_set(
                                g_host, (prefix + "skill_tags").c_str(),
                                buf_mode_tags[i]);
                            g_api->settings_set(
                                g_host, (prefix + "model_role").c_str(),
                                buf_mode_role[i]);
                            g_api->settings_set(
                                g_host, (prefix + "max_steps").c_str(),
                                std::to_string(mode_max_steps[i]).c_str());
                        }
                    }
                    ImGui::PopID();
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
                ImGui::Text("Prompt tokens (session): %lld",
                            (long long)g_metrics.session_prompt_tokens.load(
                                std::memory_order_relaxed));
                ImGui::Text("Completion tokens (session): %lld",
                            (long long)g_metrics.session_completion_tokens.load(
                                std::memory_order_relaxed));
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
                    // Ручная кнопка: пользователь явно просит сжать, поэтому
                    // игнорируем порог срабатывания (иначе при «недостаточно
                    // полной» истории ничего не происходило).
                    cc.force = true;
                    tim::CompactStats st;
                    {
                        std::lock_guard<std::mutex> lk(tim::g_history_mtx);
                        st = tim::compact_messages(tim::g_history, std::string(), cc);
                    }
if (st.attempted) {
                        if (st.changed) {
                            tim::save_history();
                            // Обновляем экран чата хоста, иначе после сжатия
                            // там остаётся старая полная история.
                            tim::inject_history_to_host();
                            compact_status = "Compacted: " +
                                            std::to_string(st.tokens_before) +
                                            " -> " +
                                            std::to_string(st.tokens_after) +
                                            " tokens";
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
                        if (!st.changed) {
                            compact_status = st.error.empty()
                                                ? "Nothing to compact safely"
                                                : ("Compact failed: " + st.error);
                        }
                    } else {
                        compact_status = "History too small to compact";
                    }
                }
                if (!compact_status.empty()) {
                    ImGui::Separator();
                    ImGui::TextWrapped("%s", compact_status.c_str());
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
                    tim::inject_history_to_host();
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
                fs::path sessions_dir = fs::path(tim::mode_data_dir()) / "sessions";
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

    // Окно News Rewriter (отдельное окно, рендерится на том же g_window, но
    // render_news_ui сама проверяет свою видимость через window_is_visible).
    news_rewriter::render_news_ui(g_host, g_api, g_window);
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

    news_rewriter::shutdown_news_subsystem();
    g_window = nullptr;
    g_menu = nullptr;
    g_host = nullptr;
    g_api = nullptr;
}

} // extern "C"