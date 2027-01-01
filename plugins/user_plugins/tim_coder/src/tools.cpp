// tools.cpp — реализация базовых инструментов.
#include "compaction.h"
#include "repomap.h"
#include "tools.h"
#include <condition_variable>
#include <mutex>

#include <fnmatch.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <ctime>
#include <memory>
#include <set>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <chrono>
#include <unistd.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <fcntl.h>
#include <cerrno>

namespace fs = std::filesystem;

namespace tim {

std::function<std::string(const std::string&, const std::string&, int,
                         const std::string&)>
    rag_search_ex;
std::function<std::string(const std::string&, const std::string&,
                         const std::string&)>
    rag_index_document_ex;
std::function<std::string(const std::string&)> rag_scope_info;
std::function<int(const std::string&)> rag_scope_clear;
std::function<std::string(const std::string&, const std::string&)>
    rag_scope_remove_document;
std::function<bool(const std::string&)> rag_process_document;
std::function<std::string(const std::string&, const std::string&)> site_parse;
std::function<std::string(const std::string&, const std::string&)> web_search;
std::function<void*(const std::string&, const std::string&)> browser_open;
std::function<std::string(void*, const std::string&, int)> browser_run;
std::function<void(void*)> browser_close;

std::string data_dir = ".";

std::function<std::string(const std::string& mode)> metrics_provider;
std::string mode_name;
std::string session_id = "default";
std::function<void()> request_new_session;
std::function<void(const std::string&, const std::string&)> request_resume_session;
std::function<bool()> is_cancelled;

// Мост к предметным инструментам news (заполняется plugin_main при init).
std::function<std::string()> news_tools_specs_provider;
std::function<std::pair<std::string, bool>(const std::string&, const std::string&)>
    news_tools_executor;

// RAG-скоуп долговременной памяти (архивный скоуп объявлен в compaction.h).
const char* kMemoryScope = "plugin:tim_coder:memory";

LlamaPluginHost* g_host = nullptr;
const LlamaHostApi* g_api = nullptr;

std::vector<std::string> g_available_agent_roles;

std::function<std::string(const std::string&, const std::string&,
                          const std::string&, const std::string&,
                          const std::string&)>
    run_delegated_task;

namespace {

// Каталог активного режима. Базовый режим исторически лежит прямо в
// <data_dir>/tim_coder (совместимость с уже сохранёнными сессиями), остальные
// режимы — в подкаталогах.
fs::path mode_dir_path() {
    fs::path base = fs::path(data_dir) / "tim_coder";
    if (!mode_name.empty() && mode_name != "tim_coder") base /= mode_name;
    return base;
}

} // namespace

std::string mode_data_dir() { return mode_dir_path().string(); }

Json g_history = Json::array();
std::mutex g_history_mtx;

// Счётчик подмен истории вне агент-цикла (resume / new session / смена
// проекта). Агент в конце хода не перезаписывает историю, если он изменился.
std::atomic<unsigned long long> g_history_generation{0};

// План задачи (todo). Отдельный мьютекс: окно читает план из UI-потока,
// пока агент его обновляет.
std::mutex g_plan_mtx;
Json g_plan = Json::array();

void save_history() {
    std::lock_guard<std::mutex> lk(g_history_mtx);
    std::error_code ec;
    fs::path dir = mode_dir_path();
    fs::create_directories(dir, ec);
    fs::path p = dir / "session_state.json";
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << g_history.dump();
    f.close();
}

void load_history() {
    std::lock_guard<std::mutex> lk(g_history_mtx);
    fs::path p = mode_dir_path() / "session_state.json";
    std::error_code ec;
    if (!fs::exists(p, ec)) {
        g_history = Json::array();
        return;
    }
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        g_history = Json::array();
        return;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    std::string content = ss.str();
    Json j;
    std::string err;
    if (Json::parse(content, j, &err) && j.is_array()) {
        g_history = j;
    } else {
        g_history = Json::array();
    }
}

size_t trim_history_to_cap(Json& history, size_t cap) {
    if (!history.is_array() || cap == 0 || history.size() <= cap) return 0;
    auto role = [&](size_t i) {
        return history.at(i).get("role").as_string_or("");
    };
    size_t start = history.size() - cap;
    // Граница по началу пользовательского хода: не разрываем пару
    // tool_call/tool_result и оставляем агенту задачу, а не середину шага.
    while (start < history.size() && role(start) != "user") ++start;
    if (start >= history.size()) start = history.size() - cap;
    // Даже в запасном варианте не начинаем с tool-результата: без
    // предшествующего tool_call он невалиден для провайдера.
    while (start < history.size() && role(start) == "tool") ++start;
    if (start >= history.size()) return 0;

    Json trimmed = Json::array();
    for (size_t i = start; i < history.size(); ++i) trimmed.push_back(history.at(i));
    const size_t removed = history.size() - trimmed.size();
    history = trimmed;
    return removed;
}

/** Инжектировать g_history в чат хоста через chat_inject_history API.
 *  Вызывается после load_history() (при старте) и после resume_session(). */
void inject_history_to_host() {
    if (!g_api || !g_host) return;
    if (!g_api->chat_inject_history) return;  // старый хост
    if (!g_history.is_array()) return;
    // Пустая история — явная очистка экрана чата хоста: раньше функция
    // молча возвращалась и старые сообщения оставались на экране.
    if (g_history.size() == 0) {
        if (g_api && g_host && g_api->chat_inject_history)
            g_api->chat_inject_history(g_host, "[]");
        return;
    }

    // Собираем JSON-массив для хоста: только user/assistant, без system/tool
    Json filtered = Json::array();
    for (size_t i = 0; i < g_history.size(); ++i) {
        const Json& msg = g_history.at(i);
        std::string role = msg.get("role").as_string_or("");
        std::string content = msg.get("content").as_string_or("");
        if (role.empty() || content.empty()) continue;
        // В чат хоста показываем только пользовательские и итоговые ответы
        // ассистента. tool/system-сообщения — внутренняя механика агента,
        // их инжекция делала всю историю «зелёной» (как ответ модели).
        if (role != "user" && role != "assistant") continue;

        Json entry = Json::object();
        entry.set("role", Json(role));
        entry.set("content", Json(content));
        filtered.push_back(std::move(entry));
    }
    if (filtered.size() == 0) return;

    const std::string json_str = filtered.dump();
    g_api->chat_inject_history(g_host, json_str.c_str());
    // Прокрутка вниз уже внутри inject_history
}

namespace {

void save_plan_locked() {
    std::error_code ec;
    fs::path dir = mode_dir_path();
    fs::create_directories(dir, ec);
    std::ofstream f(dir / "plan.json", std::ios::binary | std::ios::trunc);
    if (f) f << g_plan.dump();
}

std::string render_plan_locked() {
    if (g_plan.size() == 0) return "plan is empty";
    std::ostringstream os;
    os << "[plan]";
    for (size_t i = 0; i < g_plan.size(); ++i) {
        const Json& e = g_plan.at(i);
        const std::string st = e.get("status").as_string_or("pending");
        const char* mark =
            st == "done" ? "x" : (st == "in_progress" ? ">" : " ");
        os << "\n[" << mark << "] " << (i + 1) << ". "
           << e.get("text").as_string_or("");
    }
    return os.str();
}

}  // namespace

Json plan_snapshot() {
    std::lock_guard<std::mutex> lk(g_plan_mtx);
    return g_plan;
}

void load_plan() {
    std::lock_guard<std::mutex> lk(g_plan_mtx);
    fs::path p = mode_dir_path() / "plan.json";
    std::ifstream f(p, std::ios::binary);
    if (!f) {
        g_plan = Json::array();
        return;
    }
    std::ostringstream ss;
    ss << f.rdbuf();
    Json j;
    std::string err;
    if (Json::parse(ss.str(), j, &err) && j.is_array()) {
        g_plan = j;
    } else {
        g_plan = Json::array();
    }
}

namespace {

// --- История диалога по проектам ---
//
// Активный проект хранится в session_state.json (его читают resume и
// старые механизмы), остальные — в projects/<hash>.json. Реестр
// projects.json держит список проектов для выбора пользователем.
std::mutex g_projects_mtx;
Json g_projects = Json::object();
std::string g_active_project;
bool g_projects_loaded = false;
std::string g_projects_data_dir;

unsigned long long fnv1a64(const std::string& s) {
    unsigned long long h = 1469598103934665603ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

std::string project_key(const std::string& root) {
    char buf[32] = {0};
    std::snprintf(buf, sizeof(buf), "%016llx", fnv1a64(root));
    return std::string(buf);
}

fs::path tim_dir() { return mode_dir_path(); }
fs::path projects_dir() { return tim_dir() / "projects"; }
fs::path project_history_path(const std::string& root) {
    return projects_dir() / (project_key(root) + ".json");
}
fs::path projects_registry_path() { return tim_dir() / "projects.json"; }
fs::path active_history_path() { return tim_dir() / "session_state.json"; }

void load_projects_locked() {
    // data_dir меняется в тестах (и мог бы меняться в хосте) — реестр
    // перечитываем при смене каталога.
    if (g_projects_loaded && g_projects_data_dir == data_dir) return;
    g_projects_loaded = true;
    g_projects_data_dir = data_dir;
    g_projects = Json::object();
    g_projects.set("active", Json(std::string()));
    g_projects.set("projects", Json::array());
    g_active_project.clear();
    std::ifstream f(projects_registry_path(), std::ios::binary);
    if (f) {
        std::ostringstream ss;
        ss << f.rdbuf();
        Json j;
        std::string err;
        if (Json::parse(ss.str(), j, &err) && j.is_object()) {
            g_projects = j;
            if (!g_projects.get("projects").is_array())
                g_projects.set("projects", Json::array());
        }
    }
    g_active_project = g_projects.get("active").as_string_or("");
}

void save_projects_locked() {
    std::error_code ec;
    fs::create_directories(tim_dir(), ec);
    g_projects.set("active", Json(g_active_project));
    std::ofstream f(projects_registry_path(),
                    std::ios::binary | std::ios::trunc);
    if (f) f << g_projects.dump();
}

size_t history_size() {
    std::lock_guard<std::mutex> lk(g_history_mtx);
    return g_history.size();
}

void upsert_project_locked(const std::string& root, size_t messages,
                           bool touch) {
    Json projects = g_projects.get("projects");
    if (!projects.is_array()) projects = Json::array();
    bool found = false;
    for (size_t i = 0; i < projects.size(); ++i) {
        Json& e = projects.at(i);
        if (e.get("root").as_string_or("") != root) continue;
        e.set("messages", Json(static_cast<long long>(messages)));
        if (touch) e.set("last_used", Json(static_cast<long long>(std::time(nullptr))));
        found = true;
        break;
    }
    if (!found) {
        Json e = Json::object();
        e.set("root", Json(root));
        e.set("messages", Json(static_cast<long long>(messages)));
        e.set("last_used", Json(static_cast<long long>(std::time(nullptr))));
        projects.push_back(e);
    }
    g_projects.set("projects", projects);
}

void switch_project_locked(const std::string& root) {
    std::error_code ec;
    if (g_active_project.empty()) {
        // Миграция: текущая история (session_state.json) принадлежит root.
        g_active_project = root;
        fs::create_directories(projects_dir(), ec);
        if (fs::exists(active_history_path(), ec)) {
            fs::copy_file(active_history_path(), project_history_path(root),
                          fs::copy_options::overwrite_existing, ec);
        }
        upsert_project_locked(root, history_size(), true);
        save_projects_locked();
        return;
    }
    if (root == g_active_project) {
        // Уже активен: обновляем только метаданные (и счётчик сообщений).
        upsert_project_locked(root, history_size(), false);
        save_projects_locked();
        return;
    }
    fs::create_directories(projects_dir(), ec);

    // Сохраняем историю текущего проекта.
    if (!g_active_project.empty()) {
        save_history();  // session_state.json = текущая история
        if (fs::exists(active_history_path(), ec)) {
            fs::copy_file(active_history_path(),
                          project_history_path(g_active_project),
                          fs::copy_options::overwrite_existing, ec);
        }
        upsert_project_locked(g_active_project, history_size(), true);
    }

    // Загружаем историю выбранного проекта (или пустую).
    const fs::path target = project_history_path(root);
    if (fs::exists(target, ec)) {
        fs::copy_file(target, active_history_path(),
                      fs::copy_options::overwrite_existing, ec);
    } else {
        std::ofstream f(active_history_path(),
                        std::ios::binary | std::ios::trunc);
        if (f) f << "[]";
    }
    load_history();
    g_active_project = root;
    upsert_project_locked(root, history_size(), true);
    save_projects_locked();
    // История в памяти заменена: агент в конце хода не должен записать поверх.
    g_history_generation.fetch_add(1, std::memory_order_relaxed);
}

}  // namespace

void switch_project_history(const std::string& root) {
    if (root.empty()) return;
    std::lock_guard<std::mutex> lk(g_projects_mtx);
    load_projects_locked();
    switch_project_locked(root);
}

void reset_project_state() {
    std::lock_guard<std::mutex> lk(g_projects_mtx);
    g_projects_loaded = false;
    g_projects_data_dir.clear();
    g_active_project.clear();
    g_projects = Json::object();
}

Json project_list() {
    std::lock_guard<std::mutex> lk(g_projects_mtx);
    load_projects_locked();
    Json projects = g_projects.get("projects");
    if (!projects.is_array()) projects = Json::array();
    const size_t active_messages = history_size();
    for (size_t i = 0; i < projects.size(); ++i) {
        Json& e = projects.at(i);
        if (e.get("root").as_string_or("") == g_active_project)
            e.set("messages", Json(static_cast<long long>(active_messages)));
    }
    // Свежие сверху: список маленький, сортировка по индексам.
    std::vector<std::pair<long long, size_t>> order;
    order.reserve(projects.size());
    for (size_t i = 0; i < projects.size(); ++i)
        order.emplace_back(projects.at(i).get("last_used").as_int(0), i);
    std::sort(order.begin(), order.end(),
              [](const auto& a, const auto& b) { return a.first > b.first; });
    Json sorted = Json::array();
    for (const auto& o : order) sorted.push_back(projects.at(o.second));

    Json out = Json::object();
    out.set("active", Json(g_active_project));
    out.set("projects", sorted);
    return out;
}

bool remove_project(const std::string& root) {
    if (root.empty()) return false;
    std::lock_guard<std::mutex> lk(g_projects_mtx);
    load_projects_locked();
    if (root == g_active_project) return false;  // сначала переключиться
    std::error_code ec;
    fs::remove(project_history_path(root), ec);
    Json projects = g_projects.get("projects");
    Json kept = Json::array();
    if (projects.is_array()) {
        for (size_t i = 0; i < projects.size(); ++i) {
            if (projects.at(i).get("root").as_string_or("") == root) continue;
            kept.push_back(projects.at(i));
        }
    }
    g_projects.set("projects", kept);
    save_projects_locked();
    return true;
}

namespace {

// Лимит на размер читаемого файла: без него агент, прочитавший гигантский
// лог/бинарник/proc-файл, выделял бы гигабайты в RAM и мог «повесить»
// систему (swap thrashing). Читаем не больше kMaxReadBytes, хвост обрезаем.
std::string read_file(const std::string& path, std::string* err) {
    std::error_code ec;
    const auto sz = fs::file_size(path, ec);
    if (ec) { if (err) *err = "cannot stat: " + path; return {}; }
    constexpr size_t kMaxReadBytes = 10 * 1024 * 1024;  // 10 МБ
    std::ifstream f(path, std::ios::binary);
    if (!f) { if (err) *err = "cannot open: " + path; return {}; }
    std::string out;
    out.reserve(std::min<size_t>(sz, kMaxReadBytes));
    char buf[65536];
    size_t total = 0;
    while (total < kMaxReadBytes && f) {
        f.read(buf, sizeof(buf));
        const size_t n = (size_t)f.gcount();
        if (n == 0) break;
        const size_t take = std::min(n, kMaxReadBytes - total);
        out.append(buf, take);
        total += take;
        if (take < n) break;
    }
    if (sz > kMaxReadBytes && err) {
        *err = "";  // не ошибка, просто усечение; вызывающий видит обрезанный текст
    }
    return out;
}

// Безопасное соединение root +相对ный путь (без выхода за root).
fs::path resolve(const std::string& root, const std::string& p) {
    fs::path base(root);
    fs::path rel(p);
    if (rel.is_absolute()) return rel;
    return base / rel;
}

std::string rel_to(const std::string& root, const fs::path& p) {
    std::error_code ec;
    fs::path r = fs::relative(p, fs::path(root), ec);
    if (ec) return p.string();
    return r.string();
}

// Аргумент по основному имени или алиасу: модели из других харнессов
// присылают file_path/old_string/cmd вместо path/old/command, и без этого
// вызов падал бы на «missing path», тратя шаг.
std::string arg_str(const Json& a, const std::string& key,
                    const std::string& alias = std::string()) {
    std::string v = json_string(a, key);
    if (v.empty() && !alias.empty()) v = json_string(a, alias);
    return v;
}

namespace {

// Блокирующий ввод через host dialog_input.
//
// Колбэк хоста может прийти ПОЗЖЕ таймаута: диалог остаётся на экране
// (модальное окно или вопрос в ленте чата), а поток плагина уже ушёл.
// Поэтому состояние живёт в shared_ptr: его держат и ожидающий поток, и
// колбэк; поздний ответ освобождает последнюю ссылку, а не пишет в
// освобождённый стек. Если диалог не ответили никогда, остаётся одна
// небольшая утечка на диалог — это дешевле use-after-free.
struct DialogAsk {
    std::mutex mtx;
    std::condition_variable cv;
    std::string text;
    bool done = false;
};

std::string dialog_input_blocking(const char* title,
                                  const std::string& message,
                                  const std::string& default_value,
                                  int password) {
    if (!g_api || !g_host) return "";
    // Проверка offsetof: dialog_input должен существовать.
    if (offsetof(LlamaHostApi, dialog_input) > (size_t)g_api->size) return "";
    if (!g_api->dialog_input) return "";

    auto state = std::make_shared<DialogAsk>();
    auto* holder = new std::shared_ptr<DialogAsk>(state);

    g_api->dialog_input(g_host, title, message.c_str(),
                        default_value.c_str(), password,
                        [](void* ud, const char* text) {
                            auto* h =
                                static_cast<std::shared_ptr<DialogAsk>*>(ud);
                            {
                                std::lock_guard<std::mutex> lk((*h)->mtx);
                                (*h)->text = text ? text : "";
                                (*h)->done = true;
                            }
                            (*h)->cv.notify_one();
                            delete h;
                        }, holder);

    std::unique_lock<std::mutex> lk(state->mtx);
    // Ждём до 5 минут.
    state->cv.wait_for(lk, std::chrono::minutes(5),
                       [&] { return state->done; });
    return state->text;
}

} // namespace

std::string ask_sudo_password(const std::string& command) {
    return dialog_input_blocking("Пароль sudo",
                                 "Требуется root для: " + command, "", 1);
}

// Уточняющий вопрос пользователю через штатный диалог хоста. Пусто при
// отмене/недоступности диалога.
std::string ask_user_question(const std::string& question) {
    return dialog_input_blocking("Вопрос агента", question, "", 0);
}

ToolResult tool_bash(const Json& a, const std::string& root) {
    std::string cmd = arg_str(a, "command", "cmd");
    if (cmd.empty()) return {"error: missing command", true};

    // Команды выполняются в корне проекта.
    if (!root.empty()) {
        std::string esc;
        esc.reserve(root.size());
        for (char c : root) {
            if (c == '\'') esc += "'\\''";
            else esc += c;
        }
        cmd = "cd '" + esc + "' && (" + cmd + ")";
    }

    int timeout_ms = 120000;
    if (const char* e = std::getenv("TIM_CODER_BASH_TIMEOUT")) {
        try { timeout_ms = std::stoi(e) * 1000; } catch (...) {}
    }
    const long long arg_timeout = json_int(a, "timeout_ms", 0);
    if (arg_timeout > 0) timeout_ms = static_cast<int>(arg_timeout);
    if (timeout_ms < 1000) timeout_ms = 1000;
    if (timeout_ms > 900000) timeout_ms = 900000;

    // Определяем, нужен ли sudo (слово "sudo" как отдельный токен).
    bool needs_sudo = false;
    {
        std::string t = cmd;
        // простая проверка: ищем "sudo" с границами
        size_t pos = 0;
        while ((pos = t.find("sudo", pos)) != std::string::npos) {
            bool left_ok = (pos == 0) || (!std::isalnum((unsigned char)t[pos-1]) && t[pos-1] != '_');
            size_t end = pos + 4;
            bool right_ok = (end >= t.size()) || (!std::isalnum((unsigned char)t[end]) && t[end] != '_');
            if (left_ok && right_ok) { needs_sudo = true; break; }
            pos = end;
        }
    }

    std::string password;
    if (needs_sudo) {
        password = ask_sudo_password(cmd);
        if (password.empty()) {
            return {"error: sudo password not provided (cancelled or unavailable)", true};
        }
    }

    // Запуск команды (с опциональным sudo -S через stdin).
    int out_pipe[2];
    if (pipe(out_pipe) != 0) return {"error: pipe failed", true};
    int in_pipe[2] = {-1, -1};
    if (needs_sudo) {
        if (pipe(in_pipe) != 0) {
            close(out_pipe[0]); close(out_pipe[1]);
            return {"error: pipe failed", true};
        }
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]); close(out_pipe[1]);
        if (needs_sudo) { close(in_pipe[0]); close(in_pipe[1]); }
        return {"error: fork failed", true};
    }
    if (pid == 0) {
        setpgid(0, 0);
        close(out_pipe[0]);
        dup2(out_pipe[1], STDOUT_FILENO);
        dup2(out_pipe[1], STDERR_FILENO);
        close(out_pipe[1]);
        if (needs_sudo) {
            close(in_pipe[1]);
            dup2(in_pipe[0], STDIN_FILENO);
            close(in_pipe[0]);
            execlp("sudo", "sudo", "-S", "sh", "-c", cmd.c_str(), (char*)NULL);
        } else {
            execl("/bin/sh", "sh", "-c", cmd.c_str(), (char*)NULL);
        }
        _exit(127);
    }

    // Родитель.
    close(out_pipe[1]);
    if (needs_sudo) {
        close(in_pipe[0]);
        std::string pdata = password + "\n";
        // записываем пароль (может быть частичная запись)
        size_t written = 0;
        while (written < pdata.size()) {
            ssize_t n = write(in_pipe[1], pdata.c_str() + written, pdata.size() - written);
            if (n < 0) {
                if (errno == EINTR) continue;
                break;
            }
            written += (size_t)n;
        }
        close(in_pipe[1]);
    }

    std::string out;
    char buf[4096];
    auto startt = std::chrono::steady_clock::now();
    bool timed_out = false;
    bool output_limit_hit = false;
    constexpr size_t kMaxOutputBytes = 10 * 1024 * 1024;  // 10 МБ
    while (true) {
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startt).count();
        if (elapsed >= timeout_ms) { timed_out = true; break; }
        int remaining = timeout_ms - (int)elapsed;
        if (remaining <= 0) { timed_out = true; break; }
        struct pollfd pfd;
        pfd.fd = out_pipe[0];
        pfd.events = POLLIN;
        int rc = poll(&pfd, 1, std::min(remaining, 1000));
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;
        if (pfd.revents & POLLIN) {
            ssize_t n = read(out_pipe[0], buf, sizeof(buf));
            if (n > 0) {
                if (out.size() + (size_t)n > kMaxOutputBytes) {
                    const size_t take = kMaxOutputBytes > out.size()
                                            ? kMaxOutputBytes - out.size()
                                            : 0;
                    if (take > 0) out.append(buf, take);
                    output_limit_hit = true;
                    break;
                }
                out.append(buf, n);
            } else if (n == 0) break;
            else if (errno != EINTR) break;
        }
        if (pfd.revents & (POLLHUP | POLLERR)) {
            ssize_t n;
            while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0) {
                if (out.size() + (size_t)n > kMaxOutputBytes) {
                    const size_t take = kMaxOutputBytes > out.size()
                                            ? kMaxOutputBytes - out.size()
                                            : 0;
                    if (take > 0) out.append(buf, take);
                    output_limit_hit = true;
                    break;
                }
                out.append(buf, n);
            }
            break;
        }
    }
    close(out_pipe[0]);

    // Фильтруем пароль из вывода.
    if (needs_sudo && !password.empty()) {
        size_t pos = 0;
        while ((pos = out.find(password, pos)) != std::string::npos) {
            out.replace(pos, password.size(), "***");
            pos += 3;
        }
    }

    if (output_limit_hit) {
        kill(-pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        std::string text = out;
        if (text.size() > 30000) text = text.substr(0, 30000) + "\n...[truncated]";
        return {text + "\n[output limit " +
                std::to_string(kMaxOutputBytes / (1024 * 1024)) +
                "MB exceeded, process killed]", true};
    }
    if (timed_out) {
        kill(-pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        std::string text = out;
        if (text.size() > 30000) text = text.substr(0, 30000) + "\n...[truncated]";
        return {text + "\n[timeout after " + std::to_string(timeout_ms / 1000) +
                "s]", true};
    }

    int status = 0;
    waitpid(pid, &status, 0);
    int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    std::string text = out;
    if (text.size() > 30000) text = text.substr(0, 30000) + "\n...[truncated]";
    std::ostringstream os;
    os << text;
    if (rc != 0) os << "\n[exit code " << rc << "]";
    return {os.str(), rc != 0};
}

}

ToolResult tool_read(const Json& a, const std::string& root) {
    std::string path = arg_str(a, "path", "file_path");
    if (path.empty()) return {"error: missing path", true};
    std::string err;
    std::string content = read_file(resolve(root, path).string(), &err);
    if (!err.empty()) return {err, true};
    if (content.find('\0') != std::string::npos)
        return {"error: binary file, cannot display as text", true};
    long long offset = json_int(a, "offset", 0);
    long long limit = json_int(a, "limit", 0);
    std::istringstream in(content);
    std::string line;
    std::ostringstream os;
    long long idx = 0, printed = 0;
    while (std::getline(in, line)) {
        if (idx < offset) { ++idx; continue; }
        if (limit > 0 && printed >= limit) break;
        os << (idx + 1) << "\t" << line << "\n";
        ++idx; ++printed;
    }
    std::string out = os.str();
    if (out.size() > 30000) out = out.substr(0, 30000) + "\n...[truncated]";
    return {out, false};
}

ToolResult tool_write(const Json& a, const std::string& root) {
    std::string path = arg_str(a, "path", "file_path");
    if (path.empty()) return {"error: missing path", true};
    std::string content = json_string(a, "content");
    fs::path full = resolve(root, path);
    std::error_code ec;
    if (full.has_parent_path()) fs::create_directories(full.parent_path(), ec);

    // Защита от «write вместо edit»: модель нередко присылает в write
    // фрагмент файла (одну функцию), и trunc молча уничтожает остальное.
    // Если файл существует и новый текст радикально меньше старого,
    // требуем явный force.
    const bool exists = fs::exists(full, ec) && fs::is_regular_file(full, ec);
    if (exists && !a.get("force").as_bool(false)) {
        const auto old_size = fs::file_size(full, ec);
        constexpr size_t kGuardMinOld = 2000;
        if (!ec && old_size >= kGuardMinOld &&
            content.size() * 2 < static_cast<size_t>(old_size)) {
            return {"error: refusing to overwrite " + path + " (" +
                        std::to_string(old_size) + " -> " +
                        std::to_string(content.size()) +
                        " bytes). Use edit for a partial change, or pass "
                        "force=true if the whole file really should shrink.",
                    true};
        }
    }

    std::ofstream f(full, std::ios::binary | std::ios::trunc);
    if (!f) return {"error: cannot write: " + full.string(), true};
    f << content;
    return {"wrote " + std::to_string(content.size()) + " bytes to " + path, false};
}

ToolResult tool_edit(const Json& a, const std::string& root) {
    std::string path = arg_str(a, "path", "file_path");
    std::string old_s = arg_str(a, "old", "old_string");
    std::string new_s = arg_str(a, "new", "new_string");
    bool all = a.get("replace_all").as_bool(false) ||
               a.get("replaceAll").as_bool(false);
    if (path.empty()) return {"error: missing path", true};
    std::string content = read_file(resolve(root, path).string(), nullptr);
    if (old_s.empty()) return {"error: old string is empty", true};
    size_t pos = content.find(old_s);
    if (pos == std::string::npos) return {"error: old string not found", true};
    size_t count = 0;
    if (all) {
        std::string out;
        size_t p = 0;
        for (;;) {
            size_t q = content.find(old_s, p);
            if (q == std::string::npos) { out += content.substr(p); break; }
            out += content.substr(p, q - p);
            out += new_s;
            p = q + old_s.size();
            ++count;
        }
        content.swap(out);
    } else {
        content.replace(pos, old_s.size(), new_s);
        count = 1;
    }
    std::ofstream f(resolve(root, path), std::ios::binary | std::ios::trunc);
    if (!f) return {"error: cannot write: " + path, true};
    f << content;
    return {"replaced " + std::to_string(count) + " occurrence(s) in " + path, false};
}

ToolResult tool_list(const Json& a, const std::string& root) {
    std::string path = json_string(a, "path");
    fs::path dir = path.empty() ? fs::path(root) : resolve(root, path);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return {"error: not a directory: " + dir.string(), true};
    std::ostringstream os;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        os << (e.is_directory() ? "d " : "f ") << e.path().filename().string() << "\n";
    }
    return {os.str(), false};
}

ToolResult tool_glob(const Json& a, const std::string& root) {
    std::string pattern = json_string(a, "pattern");
    if (pattern.empty()) return {"error: missing pattern", true};
    fs::path base = json_string(a, "path").empty() ? fs::path(root)
                                                   : resolve(root, json_string(a, "path"));
    std::error_code ec;
    std::ostringstream os;
    size_t count = 0;
    for (const auto& e : fs::recursive_directory_iterator(base, ec)) {
        if (count >= 200) { os << "...[truncated]\n"; break; }
        std::string name = e.path().filename().string();
        if (fnmatch(pattern.c_str(), name.c_str(), 0) == 0) {
            os << rel_to(root, e.path()) << "\n";
            ++count;
        }
    }
    return {os.str(), false};
}

ToolResult tool_grep(const Json& a, const std::string& root) {
    std::string pattern = json_string(a, "pattern");
    if (pattern.empty()) return {"error: missing pattern", true};
    fs::path base = json_string(a, "path").empty() ? fs::path(root)
                                                   : resolve(root, json_string(a, "path"));
    std::string include = json_string(a, "include");
    std::error_code ec;
    std::ostringstream os;
    size_t hits = 0;
    for (const auto& e : fs::recursive_directory_iterator(base, ec)) {
        if (!e.is_regular_file()) continue;
        {
            std::string rel = rel_to(root, e.path());
            if (rel.rfind(".git/", 0) == 0) continue;
        }
        {
            std::ifstream fbin(e.path(), std::ios::binary);
            char buf[4096];
            fbin.read(buf, sizeof(buf));
            size_t got = (size_t)fbin.gcount();
            bool binary = false;
            for (size_t i = 0; i < got; ++i) if (buf[i] == '\0') { binary = true; break; }
            if (binary) continue;
        }
        if (hits >= 100) { os << "...[truncated]\n"; break; }
        if (!include.empty() &&
            fnmatch(include.c_str(), e.path().filename().string().c_str(), 0) != 0)
            continue;
        std::ifstream f(e.path());
        if (!f) continue;
        std::string line;
        long long ln = 0;
        while (std::getline(f, line)) {
            ++ln;
            if (line.find(pattern) != std::string::npos) {
                os << rel_to(root, e.path()) << ":" << ln << ": " << line << "\n";
                ++hits;
                if (hits >= 100) break;
            }
        }
    }
    if (hits == 0) return {"no matches", false};
    return {os.str(), false};
}

// --- RAG helpers ---
static bool has_ext(const std::string& name, const std::vector<std::string>& exts) {
    std::string lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char c) { return std::tolower(c); });
    for (const auto& e : exts) {
        if (lower.size() >= e.size() &&
            lower.compare(lower.size() - e.size(), e.size(), e) == 0)
            return true;
    }
    return false;
}

static std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',') {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else if (c != ' ') {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static const std::vector<std::string>& default_rag_exts() {
    static const std::vector<std::string> v = {
        ".cpp", ".h", ".hpp", ".c", ".py", ".js", ".ts", ".java", ".go",
        ".rs", ".php", ".md", ".txt", ".json", ".yaml", ".yml", ".toml",
        ".cmake", ".sh"};
    return v;
}

static bool skip_dir_name(const std::string& name) {
    static const std::set<std::string> skip = {
        ".git", "build", "node_modules", ".vscode", ".config", "_backups",
        "bench_results", "kv_cache", "external", "deps", "wp_coder",
        "snapshots", ".mimocode", ".yenisei-bg"};
    return skip.count(name) > 0;
}

ToolResult tool_rag_index(const Json& a, const std::string& root) {
    if (!rag_index_document_ex && !rag_process_document) {
        return {"error: RAG is not available in this host (no rag functions)",
                true};
    }
    std::string base_str = json_string(a, "root");
    if (base_str.empty()) base_str = root;
    fs::path base = base_str.empty() ? fs::path(root) : resolve(root, base_str);
    std::error_code ec;
    if (!fs::is_directory(base, ec)) {
        return {"error: not a directory: " + base.string(), true};
    }

    std::vector<std::string> exts;
    std::string ext_arg = json_string(a, "extensions");
    if (!ext_arg.empty()) exts = split_csv(ext_arg);
    if (exts.empty()) exts = default_rag_exts();

    long long max_files = json_int(a, "max_files", 500);
    if (max_files <= 0) max_files = 500;

    // Собираем файлы.
    std::vector<fs::path> files;
    for (auto it = fs::recursive_directory_iterator(base, ec);
         it != fs::recursive_directory_iterator(); ++it) {
        if (ec) break;
        if (it->is_directory()) {
            if (skip_dir_name(it->path().filename().string())) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file()) continue;
        if (!has_ext(it->path().filename().string(), exts)) continue;
        files.push_back(it->path());
        if ((long long)files.size() >= max_files) break;
    }

    if (files.empty()) {
        return {"no matching files to index", false};
    }

    const std::string scope = "plugin:tim_coder";
    int ok = 0;
    int failed = 0;
    bool truncated = false;
    std::string trunc_reason;
    for (const auto& fp : files) {
        std::string abs = fs::weakly_canonical(fp, ec).string();
        if (ec || abs.empty()) abs = fs::absolute(fp).string();
        bool file_ok = false;
        if (rag_index_document_ex) {
            std::string resp = rag_index_document_ex(scope, abs, "");
            tim::Json j;
            std::string perr;
            if (tim::Json::parse(resp, j, &perr)) {
                file_ok = j.get("ok").as_bool(false);
                if (j.get("truncated").as_bool(false)) {
                    truncated = true;
                    std::string r = j.get("reason").as_string();
                    if (!r.empty()) trunc_reason = r;
                }
            }
        } else if (rag_process_document) {
            file_ok = rag_process_document(abs);
        }
        if (file_ok) ++ok;
        else ++failed;
    }

    std::ostringstream s;
    s << "[indexed " << ok << "/" << files.size() << " files in RAG scope "
      << scope << "]";
    if (failed > 0) s << "\n[failed: " << failed << "]";
    if (truncated)
        s << "\n[warning: quota/deadline truncated index"
          << (trunc_reason.empty() ? "" : (": " + trunc_reason)) << "]";
    if ((long long)files.size() >= max_files)
        s << "\n[limit reached: max_files=" << max_files
          << ", index may be partial]";
    return {s.str(), failed > 0 && ok == 0};
}

ToolResult tool_rag_query(const Json& a, const std::string& root) {
    (void)root;
    if (!rag_search_ex) {
        // Легаси-путь: rag_build_prompt через host? В tim_coder не прокинут.
        return {"error: RAG search is not available in this host", true};
    }
    std::string query = json_string(a, "query");
    if (query.empty()) return {"error: missing query", true};
    int k = static_cast<int>(json_int(a, "k", 8));
    if (k <= 0) k = 8;
    if (k > 50) k = 50;
    std::string path_filter = json_string(a, "path_filter");

    const std::string scope = "plugin:tim_coder";
    std::string resp = rag_search_ex(scope, query, k, path_filter);

    tim::Json j;
    std::string perr;
    if (!tim::Json::parse(resp, j, &perr)) {
        return {"error: bad RAG response: " + perr, true};
    }
    if (!j.get("ok").as_bool(false)) {
        std::string code = j.get("error").as_string();
        if (code.empty()) code = j.get("code").as_string();
        std::string msg = "RAG search failed";
        if (!code.empty()) msg += " (" + code + ")";
        // Подсказка по статусу скоупа, если доступно.
        if (rag_scope_info) {
            std::string info = rag_scope_info(scope);
            tim::Json ij;
            if (tim::Json::parse(info, ij, &perr)) {
                msg += "\nscope_info: " + info;
            }
        }
        return {msg, true};
    }

    const tim::Json& chunks = j.get("chunks");
    if (!chunks.is_array() || chunks.size() == 0) {
        std::string msg = "no RAG results";
        if (rag_scope_info) {
            msg += "\n" + rag_scope_info(scope);
        }
        return {msg, false};
    }

    std::ostringstream os;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const tim::Json& c = chunks.at(i);
        if (i > 0) os << "\n---\n";
        std::string fp = c.get("file_path").as_string();
        int line = c.get("start_line").as_int(0);
        os << fp;
        if (line > 0) os << ":" << line;
        os << "\n" << c.get("content").as_string();
    }
    return {os.str(), false};
}

ToolResult tool_memory_search(const Json& a, const std::string& root) {
    (void)root;
    if (!rag_search_ex) {
        return {"error: RAG search is not available in this host", true};
    }
    std::string query = json_string(a, "query");
    if (query.empty()) return {"error: missing query", true};
    int k = static_cast<int>(json_int(a, "k", 5));
    if (k <= 0) k = 5;
    if (k > 20) k = 20;

    std::string resp = rag_search_ex(kMemoryScope, query, k, "");
    tim::Json j;
    std::string perr;
    if (!tim::Json::parse(resp, j, &perr)) {
        return {"error: bad RAG response: " + perr, true};
    }
    if (!j.get("ok").as_bool(false)) {
        std::string msg = "memory search failed";
        std::string code = j.get("error").as_string();
        if (code.empty()) code = j.get("code").as_string();
        if (!code.empty()) msg += " (" + code + ")";
        return {msg, true};
    }
    const tim::Json& chunks = j.get("chunks");
    if (!chunks.is_array() || chunks.size() == 0) {
        return {"no relevant past-session snippets", false};
    }
    std::ostringstream os;
    os << "[memory hits: " << chunks.size() << "]";
    for (size_t i = 0; i < chunks.size(); ++i) {
        const tim::Json& c = chunks.at(i);
        os << "\n---\n";
        std::string fp = c.get("file_path").as_string();
        int line = c.get("start_line").as_int(0);
        os << fp;
        if (line > 0) os << ":" << line;
        os << "\n" << c.get("content").as_string();
    }
    return {os.str(), false};
}

ToolResult tool_memory_index(const Json& a, const std::string& root) {
    (void)a;
    (void)root;
    if (!rag_index_document_ex) {
        return {"error: RAG index is not available in this host", true};
    }
    // Индексируем все логи сессий из каталога данных.
    fs::path base = mode_dir_path() / "sessions";
    std::error_code ec;
    if (!fs::is_directory(base, ec)) {
        return {"no session logs to index", false};
    }
    int ok = 0;
    int failed = 0;
    int count = 0;
    for (auto& e : fs::directory_iterator(base, ec)) {
        if (!e.is_regular_file()) continue;
        if (e.path().extension() != ".log") continue;
        std::string abs = fs::weakly_canonical(e.path(), ec).string();
        if (ec || abs.empty()) abs = fs::absolute(e.path()).string();
        std::string resp = rag_index_document_ex(kMemoryScope, abs, "");
        tim::Json j;
        std::string perr;
        bool file_ok = false;
        if (tim::Json::parse(resp, j, &perr)) {
            file_ok = j.get("ok").as_bool(false);
        }
        if (file_ok) ++ok;
        else ++failed;
        ++count;
    }
    std::ostringstream s;
    s << "[memory indexed " << ok << "/" << count << " session logs]";
    if (failed > 0) s << "\n[failed: " << failed << "]";
    if (count == 0) s << "\n[no .log files found]";
    return {s.str(), failed > 0 && ok == 0};
}

namespace {

bool starts_with(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

// Строка лога с меткой времени: "[HH:MM:SS] ...".
bool is_timestamped_line(const std::string& line) {
    if (line.size() < 12 || line[0] != '[') return false;
    for (size_t i = 1; i <= 8; ++i) {
        const char c = line[i];
        if (i == 3 || i == 6) {
            if (c != ':') return false;
        } else if (c < '0' || c > '9') {
            return false;
        }
    }
    return line[9] == ']' && line[10] == ' ';
}

std::string trim_copy(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Имя сессии как компонент пути (то же правило, что у архива в compaction).
std::string file_component(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        out.push_back(ok ? c : '_');
    }
    return out.empty() ? std::string("default") : out;
}

// Ограничения на восстановление: длинная сессия не должна сама по себе
// раздувать контекст до запроса. Подробности остаются в логе/архиве.
constexpr size_t kMaxReplayMessageChars = 8000;
constexpr size_t kMaxReplayMessages = 200;

} // namespace

SessionLogInfo parse_session_log(const std::string& content) {
    SessionLogInfo info;
    std::istringstream in(content);
    std::string line;

    enum class Ev { None, Skip, User, Assistant, Call, Result };
    Ev ev = Ev::None;
    std::string buf;
    std::string call_name;
    std::string pending_call;

    auto emit = [&](const std::string& role, std::string text) {
        text = trim_copy(text);
        if (text.empty()) return;
        if (text.size() > kMaxReplayMessageChars) {
            text = text.substr(0, kMaxReplayMessageChars) +
                   "\n...[truncated when restoring the session]";
        }
        // Заголовок и первая строка хода дублируют user_message.
        if (role == "user" && info.history.size() > 0) {
            const Json& last = info.history.at(info.history.size() - 1);
            if (last.get("role").as_string_or("") == "user" &&
                last.get("content").as_string_or("") == text) {
                return;
            }
        }
        Json m = Json::object();
        m.set("role", Json(role));
        m.set("content", Json(text));
        info.history.push_back(m);
        if (role == "user" && info.first_user_message.empty())
            info.first_user_message = text;
    };

    auto flush = [&]() {
        switch (ev) {
            case Ev::User:
                emit("user", buf);
                break;
            case Ev::Assistant:
                emit("assistant", buf);
                break;
            case Ev::Call:
                // Предыдущий вызов без результата не теряем.
                if (!pending_call.empty()) emit("assistant", pending_call);
                pending_call = call_name + "(" + trim_copy(buf) + ")";
                break;
            case Ev::Result: {
                std::string text = "```text\n";
                text += pending_call.empty() ? std::string("tool result")
                                             : pending_call;
                text += " -> ";
                text += trim_copy(buf);
                text += "\n```";
                emit("assistant", text);
                pending_call.clear();
                break;
            }
            case Ev::Skip:
            case Ev::None:
                break;
        }
        ev = Ev::None;
        buf.clear();
        call_name.clear();
    };

    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (!is_timestamped_line(line)) {
            // Заголовок сессии/хода. root пишется в каждом ходе: берём
            // последний, то есть проект, в котором сессию оставили.
            if (starts_with(line, "root: ")) {
                info.root = trim_copy(line.substr(6));
                continue;
            }
            if (starts_with(line, "user_message: ")) {
                flush();
                ev = Ev::User;
                buf = line.substr(14);
                continue;
            }
            if (starts_with(line, "===") || starts_with(line, "time: ") ||
                starts_with(line, "skills_dir: ") ||
                starts_with(line, "max_steps: ") ||
                starts_with(line, "log_file: ") ||
                starts_with(line, "started: ")) {
                continue;
            }
            // Продолжение предыдущего события (многострочный контент).
            if (ev != Ev::None && ev != Ev::Skip) {
                buf += "\n";
                buf += line;
            }
            continue;
        }

        flush();
        const std::string body = line.substr(11);
        if (starts_with(body, "user_message: ")) {
            ev = Ev::User;
            buf = body.substr(14);
        } else if (starts_with(body, "assistant content: ")) {
            ev = Ev::Assistant;
            buf = body.substr(19);
        } else if (starts_with(body, "  call ")) {
            const std::string rest = body.substr(7);
            const size_t args_pos = rest.find(" args: ");
            if (args_pos == std::string::npos) {
                ev = Ev::Skip;
            } else {
                call_name = rest.substr(0, args_pos);
                buf = rest.substr(args_pos + 7);
                ev = Ev::Call;
            }
        } else if (starts_with(body, "  result ")) {
            const std::string rest = body.substr(9);
            const size_t sep = rest.find("):");
            if (sep == std::string::npos) {
                ev = Ev::Skip;
            } else {
                buf = rest.substr(sep + 2);
                ev = Ev::Result;
            }
        } else if (starts_with(body, "TURN RESULT: ")) {
            ev = Ev::Assistant;
            buf = body.substr(13);
        } else {
            // step/finish_reason/compaction/system_prompt и прочее.
            ev = Ev::Skip;
        }
    }
    flush();

    // Слишком длинную историю режем по границе пользовательского хода.
    if (info.history.size() > kMaxReplayMessages) {
        size_t start = info.history.size() - kMaxReplayMessages;
        while (start < info.history.size() &&
               info.history.at(start).get("role").as_string_or("") != "user") {
            ++start;
        }
        if (start >= info.history.size())
            start = info.history.size() - kMaxReplayMessages;
        Json trimmed = Json::array();
        for (size_t i = start; i < info.history.size(); ++i)
            trimmed.push_back(info.history.at(i));
        info.history = trimmed;
    }
    return info;
}

ToolResult resume_session(const std::string& name, bool switch_project) {
    if (name.empty()) return {"error: missing session filename", true};

    fs::path p = mode_dir_path() / "sessions" / name;
    std::error_code ec;
    if (!fs::exists(p, ec)) {
        // Попробуем как абсолютный путь.
        p = name;
        if (!fs::exists(p, ec))
            return {"error: session not found: " + name, true};
    }

    std::ifstream f(p, std::ios::binary);
    if (!f) return {"error: cannot open session: " + name, true};
    std::ostringstream ss;
    ss << f.rdbuf();
    const std::string content = ss.str();

    const SessionLogInfo info = parse_session_log(content);
    const std::string stem = p.stem().string();

    // Сохранённое при прошлом уходе из этой сессии состояние точнее
    // реконструкции по логу: в нём уже есть сжатая история.
    Json restored = Json::array();
    const fs::path state_path =
        mode_dir_path() /
        ("session_state." + file_component(stem) + ".json");
    if (fs::exists(state_path, ec)) {
        std::ifstream sf(state_path, std::ios::binary);
        if (sf) {
            std::ostringstream state_ss;
            state_ss << sf.rdbuf();
            Json j;
            std::string err;
            if (Json::parse(state_ss.str(), j, &err) && j.is_array()) {
                restored = j;
            }
        }
    }
    if (restored.size() == 0) restored = info.history;
    if (restored.size() == 0) {
        // Совсем ничего не разобрали: оставляем хотя бы заголовок лога.
        Json sys = Json::object();
        sys.set("role", Json(std::string("system")));
        sys.set("content",
                Json("Resumed session " + name +
                     (info.root.empty() ? std::string()
                                        : " (project root: " + info.root + ")") +
                     ":\n" + content.substr(0, 12000) + "\n...[truncated]"));
        restored.push_back(sys);
    }

    {
        std::lock_guard<std::mutex> lk(g_history_mtx);
        // Текущую историю не теряем: кладём её в отдельный файл, из
        // которого её можно восстановить повторным resume.
        std::error_code wec;
        fs::path dir = mode_dir_path();
        fs::create_directories(dir, wec);
        const std::string cur =
            (session_id.empty() || session_id == "default")
                ? std::string("previous")
                : session_id;
        std::ofstream backup(dir / ("session_state." + file_component(cur) +
                                    ".json"),
                             std::ios::binary | std::ios::trunc);
        if (backup) backup << g_history.dump();
        g_history = restored;
    }
    // Инжектируем восстановленную историю в чат хоста.
    inject_history_to_host();

    // Без блокировки: раньше save_history() вызывался под g_history_mtx
    // и брал тот же мьютекс повторно (deadlock).
    save_history();

    if (request_resume_session)
        request_resume_session(name, switch_project ? info.root : std::string());

    std::ostringstream out;
    out << "resumed session " << name << ": " << restored.size()
        << " messages restored";
    if (!info.root.empty()) {
        if (switch_project) {
            out << ", project root switched to: " << info.root;
        } else {
            out << ", project root of that session: " << info.root
                << " (current project is unchanged; the Sessions window can "
                   "switch after confirmation)";
        }
    }
    return {out.str(), false};
}

ToolResult tool_session_list(const Json& a, const std::string& root) {
    (void)root;
    const std::string mode = json_string(a, "mode");
    const std::string root_filter = json_string(a, "root");
    // Список пар (имя режима, каталог с sessions/). По умолчанию — текущий
    // режим, чтобы поведение не изменилось для старых вызовов/тестов.
    std::vector<std::pair<std::string, fs::path>> targets;
    const fs::path base_root = fs::path(data_dir) / "tim_coder";
    if (mode.empty() || mode == "current") {
        std::string m = mode_name.empty() ? "tim_coder" : mode_name;
        fs::path base = base_root;
        if (m != "tim_coder") base /= m;
        targets.emplace_back(m, base);
    } else if (mode == "all") {
        if (fs::is_directory(base_root / "sessions")) {
            targets.emplace_back("tim_coder", base_root);
        }
        std::error_code ec;
        for (auto& e : fs::directory_iterator(base_root, ec)) {
            if (!e.is_directory()) continue;
            const std::string name = e.path().filename().string();
            if (name == "sessions" || name == "repomap" ||
                name == "projects" || name == "archive")
                continue;
            if (fs::is_directory(e.path() / "sessions"))
                targets.emplace_back(name, e.path());
        }
    } else {
        fs::path base = base_root;
        if (mode != "tim_coder") base /= mode;
        targets.emplace_back(mode, base);
    }

    std::ostringstream os;
    size_t total = 0;
    bool any = false;
    for (const auto& [mname, base] : targets) {
        std::error_code ec;
        fs::path sessions = base / "sessions";
        if (!fs::is_directory(sessions, ec)) continue;
        std::vector<std::string> files;
        for (auto& e : fs::directory_iterator(sessions, ec)) {
            if (!e.is_regular_file()) continue;
            if (e.path().extension() != ".log") continue;
            files.push_back(e.path().filename().string());
        }
        // Фильтр по проекту: показываем только сессии, чей root содержит
        // подстроку. Помогает не путать проекты (например, llama-gui vs anna).
        if (!root_filter.empty()) {
            std::vector<std::string> filtered;
            for (const auto& fn : files) {
                std::ifstream rf(sessions / fn);
                std::string rline, rroot;
                while (std::getline(rf, rline)) {
                    if (rline.rfind("root: ", 0) == 0) {
                        rroot = rline.substr(6);
                        break;
                    }
                }
                if (rroot.find(root_filter) != std::string::npos)
                    filtered.push_back(fn);
            }
            files.swap(filtered);
        }
        std::sort(files.begin(), files.end());
        if (files.empty()) continue;
        any = true;
        total += files.size();
        if (targets.size() > 1) os << "\n## mode: " << mname << " (" << files.size() << ")\n";
        else os << "[sessions: " << files.size() << "]";
        for (const auto& fn : files) {
            os << "\n- " << fn;
            // Полный путь: read может открыть лог напрямую (в т.ч. из другого режима).
            os << "  [path: " << (sessions / fn).string() << "]";
            std::ifstream f(sessions / fn);
            std::string line;
            std::string root;
            std::string first;
            while (std::getline(f, line)) {
                if (line.rfind("root: ", 0) == 0 && root.empty())
                    root = line.substr(6);
                if (line.rfind("user_message: ", 0) == 0 && first.empty())
                    first = line.substr(14);
                if (!root.empty() && !first.empty()) break;
            }
            if (!root.empty()) os << "  [root: " << root << "]";
            if (!first.empty()) {
                if (first.size() > 80) first = first.substr(0, 80) + "...";
                os << "  (" << first << ")";
            }
        }
    }
    if (!any) return {"no sessions found", false};
    if (targets.size() > 1) {
        std::ostringstream head;
        head << "[sessions: " << total << " across " << targets.size() << " modes]";
        return {head.str() + os.str(), false};
    }
    return {os.str(), false};
}

ToolResult tool_session_resume(const Json& a, const std::string& root) {
    (void)root;
    return resume_session(json_string(a, "session"));
}

ToolResult tool_session_new(const Json& a, const std::string& root) {
    (void)a; (void)root;
    {
        std::lock_guard<std::mutex> lk(g_history_mtx);
        g_history = Json::array();
    }
    save_history();
    // Очищаем экран чата хоста, иначе старые сообщения остаются видны.
    inject_history_to_host();
    // Логгером владеет plugin_main: без ротации «новая сессия» продолжала
    // бы писать в старый лог, а счётчик Sessions не увеличивался.
    if (request_new_session) request_new_session();
    return {"started new session (history cleared, new log on next message)", false};
}

// План многошаговой задачи: модель перезаписывает чек-лист по ходу работы,
// а окно плагина показывает его пользователю.
ToolResult tool_todo(const Json& a, const std::string& root) {
    (void)root;
    std::lock_guard<std::mutex> lk(g_plan_mtx);
    const Json& items = a.get("items");
    if (items.is_array()) {
        Json plan = Json::array();
        for (size_t i = 0; i < items.size(); ++i) {
            const Json& it = items.at(i);
            std::string text;
            std::string status = "pending";
            if (it.is_string()) {
                text = it.as_string();
            } else if (it.is_object()) {
                text = it.get("text").as_string_or("");
                status = it.get("status").as_string_or("pending");
            }
            if (text.empty()) continue;
            if (status != "done" && status != "in_progress") status = "pending";
            Json e = Json::object();
            e.set("text", Json(text));
            e.set("status", Json(status));
            plan.push_back(e);
        }
        g_plan = plan;
        save_plan_locked();
    }
    return {render_plan_locked(), false};
}

int clear_saved_sessions(bool clear_memory) {
    std::error_code ec;
    int removed = 0;
    const fs::path dir = mode_dir_path();

    // Логи сессий: именно они наполняют список Sessions.
    const fs::path sessions = dir / "sessions";
    if (fs::is_directory(sessions, ec)) {
        for (auto& e : fs::directory_iterator(sessions, ec)) {
            if (e.is_regular_file() && fs::remove(e.path(), ec)) ++removed;
        }
    }

    // Сохранённые состояния сессий (session_state*.json): resume иначе
    // возвращал бы историю уже удалённых сессий.
    if (fs::is_directory(dir, ec)) {
        for (auto& e : fs::directory_iterator(dir, ec)) {
            const std::string fn = e.path().filename().string();
            if (fn.rfind("session_state", 0) == 0 &&
                e.path().extension() == ".json") {
                if (fs::remove(e.path(), ec)) ++removed;
            }
        }
    }

    // Архив сжатого контекста: чистим по каталогам сессий (по session_id),
    // а не сносим весь корень одним махом — так каждый архив аккуратно
    // убирается вместе со своими RAG-чанками.
    {
        const fs::path aroot = archive_root();
        std::error_code aec;
        if (fs::is_directory(aroot, aec)) {
            for (auto& e : fs::directory_iterator(aroot, aec)) {
                if (!e.is_directory()) continue;
                const std::string sid = e.path().filename().string();
                removed += tim::clear_session_archive(sid);
            }
        }
        // На старом хосте (нет rag_scope_remove_document) файлы уже ушли,
        // но индекс остался — добиваем весь скоуп, если можем.
        if (!rag_scope_remove_document && rag_scope_clear) {
            rag_scope_clear(kArchiveScope);
        }
    }

    // План задачи относится к текущей работе — сбрасываем вместе с сессиями.
    {
        std::lock_guard<std::mutex> lk(g_plan_mtx);
        g_plan = Json::array();
        fs::remove(dir / "plan.json", ec);
    }

    // Истории проектов удаляем, но список проектов (их корни) оставляем:
    // пользователь должен иметь возможность выбрать их снова.
    {
        std::lock_guard<std::mutex> lk(g_projects_mtx);
        load_projects_locked();
        fs::remove_all(projects_dir(), ec);
        Json projects = g_projects.get("projects");
        if (projects.is_array()) {
            for (size_t i = 0; i < projects.size(); ++i)
                projects.at(i).set("messages",
                                   Json(static_cast<long long>(0)));
            g_projects.set("projects", projects);
        }
        save_projects_locked();
    }

    // RAG-индексы: архив принадлежит удалённым сессиям и чистится всегда.
    // Долговременная память (memory_search) — накопленные знания, поэтому
    // её трогаем только по явному выбору пользователя: иначе «очистка
    // списка сессий» выглядит как «агент поглупел».
    if (rag_scope_clear) {
        if (clear_memory) rag_scope_clear(kMemoryScope);
        // Архив уже очищен по путям (clear_session_archive), если доступен
        // rag_scope_remove_document. Иначе — добиваем весь скоуп.
        if (!rag_scope_remove_document) {
            rag_scope_clear(kArchiveScope);
        }
    }
    return removed;
}

// --- Архив контекста (результат сжатия) ---

// Найти файл архива по локатору "<session>:<hash>". Имя файла ключуется
// хэшем содержимого (compaction.cpp), поэтому поиск идёт по суффиксу
// "_<hash>.txt" — независимо от kind.
static bool read_archive_by_id(const std::string& archive_id, std::string* out) {
    if (out == nullptr) return false;
    const size_t colon = archive_id.find(':');
    if (colon == std::string::npos) return false;
    const std::string sid = archive_id.substr(0, colon);
    const std::string hashhex = archive_id.substr(colon + 1);
    if (hashhex.empty()) return false;

    fs::path dir = archive_session_dir(sid);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;
    const std::string suffix = "_" + hashhex + ".txt";
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file()) continue;
        const std::string fn = e.path().filename().string();
        if (fn.size() >= suffix.size() &&
            fn.compare(fn.size() - suffix.size(), suffix.size(), suffix) == 0) {
            *out = read_file(e.path().string(), nullptr);
            return true;
        }
    }
    return false;
}

ToolResult tool_archive_clear(const Json& a, const std::string& root) {
    (void)root;
    std::string sid = json_string(a, "session");
    if (sid.empty()) sid = session_id;
    if (sid.empty()) sid = "default";

    int removed = tim::clear_session_archive(sid);

    std::ostringstream os;
    os << "[archive cleared: " << removed << " files removed for session "
       << sid << "]";
    if (!rag_scope_remove_document) {
        os << "\n[RAG index not touched: rag_scope_remove_document unavailable; "
              "files removed only]";
    }
    return {os.str(), false};
}

ToolResult tool_archive_search(const Json& a, const std::string& root) {
    (void)root;

    // Точный режим: по archive_id отдаём исходный файл целиком. Это нужно,
    // когда модель уже видит локатор в сводке и не хочет зависеть от
    // эмбеддингов/семантического поиска.
    const std::string archive_id = json_string(a, "archive_id");
    if (!archive_id.empty()) {
        std::string text;
        if (!read_archive_by_id(archive_id, &text)) {
            return {"error: archive not found: " + archive_id +
                    " (possibly cleared or expired)", true};
        }
        constexpr size_t kMaxArchiveChars = 30000;
        if (text.size() > kMaxArchiveChars) {
            text = text.substr(0, kMaxArchiveChars) +
                   "\n...[archive truncated; search with a narrower query]";
        }
        return {text, false};
    }

    const std::string query = json_string(a, "query");
    if (query.empty()) {
        return {"error: missing query (or pass archive_id)", true};
    }

    if (!rag_search_ex) {
        // Fallback без RAG: линейный поиск по файлам архива.
        const std::string session = json_string(a, "session");
        const bool all_sessions = a.get("all_sessions").as_bool(false);
        std::vector<fs::path> roots;
        if (all_sessions) {
            roots.push_back(archive_root());
        } else {
            const std::string sid = !session.empty() ? session : session_id;
            if (!sid.empty() && sid != "default")
                roots.push_back(archive_session_dir(sid));
            else
                roots.push_back(archive_root());
        }
        int k = static_cast<int>(json_int(a, "k", 6));
        if (k <= 0) k = 6;
        if (k > 20) k = 20;

        // case-insensitive поиск
        std::string q = query;
        std::transform(q.begin(), q.end(), q.begin(),
                       [](unsigned char c) { return std::tolower(c); });

        std::ostringstream os;
        int hits = 0;
        for (const auto& rootp : roots) {
            std::error_code ec;
            if (!fs::exists(rootp, ec)) continue;
            // рекурсивный обход
            for (auto it = fs::recursive_directory_iterator(rootp, ec);
                 it != fs::recursive_directory_iterator(); ++it) {
                if (ec) break;
                if (!it->is_regular_file()) continue;
                if (it->path().extension() != ".txt") continue;
                std::string content = read_file(it->path().string(), nullptr);
                if (content.empty()) continue;
                std::string lower = content;
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return std::tolower(c); });
                size_t pos = lower.find(q);
                if (pos == std::string::npos) continue;
                // номер строки
                int line = 1;
                for (size_t i = 0; i < pos && i < content.size(); ++i)
                    if (content[i] == '\n') ++line;
                // snippet
                size_t start = pos > 120 ? pos - 120 : 0;
                size_t end = std::min(content.size(), pos + query.size() + 120);
                std::string snippet = content.substr(start, end - start);
                // заменить переводы строк на пробелы
                for (char& c : snippet)
                    if (c == '\n' || c == '\r') c = ' ';
                if (hits > 0) os << "\n---\n";
                os << it->path().string() << ":" << line << "\n" << snippet;
                ++hits;
                if (hits >= k) break;
            }
            if (hits >= k) break;
        }
        if (hits == 0) return {"no archive results (linear fallback)", false};
        return {"[archive hits (linear): " + std::to_string(hits) + "]" +
                    os.str(),
                false};
    }

    int k = static_cast<int>(json_int(a, "k", 6));
    if (k <= 0) k = 6;
    if (k > 20) k = 20;

    std::string path_filter = json_string(a, "path_filter");
    const std::string session = json_string(a, "session");
    const bool all_sessions = a.get("all_sessions").as_bool(false);
    if (path_filter.empty() && !all_sessions) {
        const std::string sid = !session.empty() ? session : session_id;
        if (!sid.empty() && sid != "default") {
            // path_filter — подстрока пути; так поиск ограничивается
            // каталогом нужной сессии, а не всем архивом плагина.
            path_filter = archive_session_rel(sid);
        }
    }

    std::string resp = rag_search_ex(kArchiveScope, query, k, path_filter);
    Json j;
    std::string perr;
    if (!Json::parse(resp, j, &perr)) {
        return {"error: bad RAG response: " + perr, true};
    }
    if (!j.get("ok").as_bool(false)) {
        std::string code = j.get("error").as_string();
        if (code.empty()) code = j.get("code").as_string();
        std::string msg = "archive search failed";
        if (!code.empty()) msg += " (" + code + ")";
        return {msg, true};
    }

    const Json& chunks = j.get("chunks");
    if (!chunks.is_array() || chunks.size() == 0) {
        return {"no archive results" +
                    (path_filter.empty() ? std::string()
                                         : " for filter: " + path_filter),
                false};
    }

    std::ostringstream os;
    os << "[archive hits: " << chunks.size() << "]";
    for (size_t i = 0; i < chunks.size(); ++i) {
        const Json& c = chunks.at(i);
        os << "\n---\n";
        std::string fp = c.get("file_path").as_string();
        int line = c.get("start_line").as_int(0);
        os << fp;
        if (line > 0) os << ":" << line;
        os << "\n" << c.get("content").as_string();
    }
    return {os.str(), false};
}


// Уточняющий вопрос пользователю: лучше спросить, чем угадать не то.
ToolResult tool_ask_user(const Json& a) {
    const std::string q = arg_str(a, "question", "prompt");
    if (q.empty()) return {"error: missing question", true};
    if (!g_api || !g_host)
        return {"error: user dialog is not available in this host", true};
    const std::string answer = ask_user_question(q);
    if (answer.empty())
        return {"user did not answer (dialog cancelled or unavailable)", true};
    return {"user answer: " + answer, false};
}

// Перехваченный терминальный вывод хоста (stdout/stderr процесса
// llama-gui). Агент работает внутри процесса и самого терминала не
// видит: ошибки загрузки, логи плагинов и падения сервера читаются здесь.
ToolResult tool_terminal_log(const Json& a) {
    if (!g_api || !g_host)
        return {"error: terminal log is not available in this host", true};
    const size_t need = offsetof(LlamaHostApi, terminal_log_read) +
                        sizeof(g_api->terminal_log_read);
    if (static_cast<size_t>(g_api->size) < need || !g_api->terminal_log_read)
        return {"error: this host does not expose the terminal log", true};

    long long max_chars = json_int(a, "max_chars", 12000);
    if (max_chars < 500) max_chars = 500;
    if (max_chars > 200000) max_chars = 200000;

    char* raw = g_api->terminal_log_read(g_host, static_cast<int>(max_chars));
    if (!raw) return {"error: terminal log read failed", true};
    std::string text(raw);
    if (g_api->free_string) g_api->free_string(g_host, raw);

    // Необязательный фильтр по строкам (подстрока без учёта регистра):
    // в логе много шума, а модели обычно нужна одна ошибка.
    const std::string pattern = json_string(a, "pattern");
    if (!pattern.empty()) {
        std::string needle = pattern;
        std::transform(needle.begin(), needle.end(), needle.begin(),
                       [](unsigned char c) { return (char)std::tolower(c); });
        std::istringstream in(text);
        std::ostringstream out;
        std::string line;
        while (std::getline(in, line)) {
            std::string lower = line;
            std::transform(lower.begin(), lower.end(), lower.begin(),
                           [](unsigned char c) { return (char)std::tolower(c); });
            if (lower.find(needle) != std::string::npos) out << line << '\n';
        }
        text = out.str();
        if (text.empty())
            return {"no terminal log lines match '" + pattern + "'", false};
    }
    if (text.empty()) return {"terminal log is empty", false};
    return {text, false};
}

// Метрики текущей сессии и накопительные счётчики плагина: расход токенов,
// ходы, размер контекста, сжатия. Источник — g_metrics плагина (plugin_main).
ToolResult tool_metrics(const Json& a) {
    if (!metrics_provider)
        return {"error: metrics are not available in this host", true};
    const std::string mode = json_string(a, "mode");
    const std::string out = metrics_provider(mode);
    if (out.empty()) return {"error: metrics provider returned empty", true};
    return {out, false};
}

// Headless-браузер хоста (Chromium): рендер страницы с исполнением JS,
// текст/структура и консоль (аналог devtools). Ответ хоста уже JSON.
ToolResult tool_web_render(const Json& a) {
    if (!site_parse) {
        return {"error: this host does not provide the headless browser",
                true};
    }
    const std::string url = json_string(a, "url");
    if (url.empty()) return {"error: missing url", true};

    Json opts = Json::object();
    opts.set("include_text", Json(a.get("include_text").as_bool(true)));
    opts.set("include_structure",
             Json(a.get("include_structure").as_bool(false)));
    opts.set("include_console",
             Json(a.get("include_console").as_bool(true)));
    opts.set("keep_html", Json(a.get("keep_html").as_bool(false)));
    const long long timeout = json_int(a, "timeout_ms", 30000);
    if (timeout > 0) opts.set("timeout_ms", Json(timeout));
    const long long max_text = json_int(a, "max_text_chars", 20000);
    if (max_text > 0) opts.set("max_text_chars", Json(max_text));

    const std::string resp = site_parse(url, opts.dump());
    Json j;
    std::string perr;
    if (Json::parse(resp, j, &perr) && !j.get("ok").as_bool(false)) {
        const std::string err = j.get("error").as_string();
        return {"error: headless browser failed: " +
                    (err.empty() ? resp : err),
                true};
    }
    return {resp, false};
}

ToolResult tool_web_search(const Json& a) {
    if (!web_search) {
        return {"error: this host does not provide web search", true};
    }
    const std::string query = json_string(a, "query");
    if (query.empty()) return {"error: missing query", true};

    Json opts = Json::object();
    const std::string provider = json_string(a, "provider");
    if (!provider.empty()) opts.set("provider", Json(provider));
    const long long max_results = json_int(a, "max_results", 0);
    if (max_results > 0) opts.set("max_results", Json(max_results));

    const std::string resp = web_search(query, opts.dump());
    Json j;
    std::string perr;
    if (Json::parse(resp, j, &perr) && !j.get("ok").as_bool(false)) {
        const std::string err = j.get("error").as_string();
        return {"error: web search failed: " +
                    (err.empty() ? resp : err),
                true};
    }
    return {resp, false};
}

// Интерактивный браузер: сценарий действий в одной сессии. В отличие от
// web_render умеет кликать, вводить текст и выполнять JS на залогиненной
// странице; консоль и исключения возвращаются в ответе.
ToolResult tool_browser(const Json& a) {
    if (!browser_open || !browser_run || !browser_close) {
        return {"error: this host does not provide the interactive browser",
                true};
    }
    Json script = Json::array();
    const std::string url = json_string(a, "url");
    if (!url.empty()) {
        Json g = Json::object();
        g.set("action", Json(std::string("goto")));
        g.set("url", Json(url));
        script.push_back(g);
    }
    const Json& actions = a.get("actions");
    if (actions.is_array()) {
        for (size_t i = 0; i < actions.size(); ++i)
            script.push_back(actions.at(i));
    }
    if (script.size() == 0) {
        return {"error: nothing to do (pass url or actions)", true};
    }

    long long timeout = json_int(a, "timeout_ms", 60000);
    if (timeout < 1000) timeout = 1000;
    if (timeout > 300000) timeout = 300000;

    void* handle = browser_open("", "{}");
    if (!handle) return {"error: cannot start the browser session", true};
    const std::string resp =
        browser_run(handle, script.dump(), static_cast<int>(timeout));
    browser_close(handle);

    Json parsed;
    std::string perr;
    if (Json::parse(resp, parsed, &perr) && !parsed.get("ok").as_bool(false)) {
        return {resp, true};
    }
    return {resp, false};
}

// Генерация изображения через возможность хоста (image_generate_*).
// Асинхронный ABI ждём короткими кусками: так видна кнопка Стоп и не
// блокируется отмена. Сам файл сохраняет хост, плагин только просит.
ToolResult tool_generate_image(const Json& a, const std::string& root) {
    if (!g_api || !g_host) {
        return {"error: host API is not available", true};
    }
    const std::size_t needed =
        offsetof(LlamaHostApi, image_generate_start) + sizeof(void*);
    if (g_api->size < needed || !g_api->image_generate_start ||
        !g_api->image_generate_wait || !g_api->image_generate_cancel) {
        return {"error: this host does not support image generation", true};
    }

    const std::string prompt = json_string(a, "prompt");
    if (prompt.empty()) {
        return {"error: missing prompt", true};
    }

    /* image превращает генерацию в редактирование. Если хост не умеет
     * edit, честно отказываем: нельзя сгенерировать «похожее» и выдать
     * это за правку исходника. */
    const std::string image = json_string(a, "image");
    const bool edit = !image.empty();
    if (edit) {
        const std::size_t edit_needed =
            offsetof(LlamaHostApi, image_edit_start) + sizeof(void*);
        if (g_api->size < edit_needed || !g_api->image_edit_start) {
            return {"error: this host does not support image editing; the reference was NOT used and no image was generated", true};
        }
    }

    Json req = Json::object();
    req.set("prompt", Json(prompt));
    const std::string size = json_string(a, "size");
    if (!size.empty()) req.set("size", Json(size));
    if (edit) {
        if (image.rfind("http://", 0) == 0 || image.rfind("https://", 0) == 0 ||
            image.rfind("data:", 0) == 0) {
            req.set("reference_url", Json(image));
        } else {
            /* Относительный путь модель понимает от корня проекта (там
             * работает bash), а не от CWD процесса хоста. */
            fs::path ref(image);
            if (ref.is_relative() && !root.empty()) ref = fs::path(root) / ref;
            req.set("reference_path", Json(ref.string()));
        }
    }
    const std::string request_json = req.dump();

    void* handle = edit
        ? g_api->image_edit_start(g_host, request_json.c_str())
        : g_api->image_generate_start(g_host, request_json.c_str());
    if (!handle) {
        return {"error: image generation was rejected (check [image] settings and the host log)", true};
    }

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::minutes(15);
    bool cancel_sent = false;
    std::string final_json;
    for (;;) {
        char* raw = g_api->image_generate_wait(g_host, handle, 250);
        if (!raw) {
            g_api->image_generate_cancel(g_host, handle);
            return {"error: host returned no answer for the image job", true};
        }
        const std::string text = raw;
        if (g_api->free_string) g_api->free_string(g_host, raw);

        Json parsed;
        std::string parse_error;
        if (!Json::parse(text, parsed, &parse_error)) {
            return {"error: bad JSON from host: " + parse_error, true};
        }
        if (json_string(parsed, "code") == "timeout") {
            if (!cancel_sent && is_cancelled && is_cancelled()) {
                g_api->image_generate_cancel(g_host, handle);
                cancel_sent = true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                g_api->image_generate_cancel(g_host, handle);
                return {"error: image generation timed out", true};
            }
            continue;
        }
        final_json = text;
        break;
    }

    Json result;
    std::string parse_error;
    if (!Json::parse(final_json, result, &parse_error)) {
        return {"error: bad JSON from host: " + parse_error, true};
    }
    if (!result.get("ok").as_bool(false)) {
        const std::string code = json_string(result, "code");
        const std::string message = json_string(result, "error");
        std::string text = "error: image generation failed";
        if (!code.empty()) text += " [" + code + "]";
        if (!message.empty()) text += ": " + message;
        return {text, true};
    }

    const std::string caption =
        json_string(a, "caption", prompt.substr(0, 200));
    std::string paths;
    const Json& files = result.get("files");
    if (files.is_array()) {
        for (size_t i = 0; i < files.size(); ++i) {
            const std::string path = json_string(files.at(i), "path");
            if (path.empty()) continue;
            if (offsetof(LlamaHostApi, agent_mode_push_image) + sizeof(void*) <=
                    g_api->size &&
                g_api->agent_mode_push_image) {
                g_api->agent_mode_push_image(g_host, path.c_str(), caption.c_str());
            }
            if (!paths.empty()) paths += "\n";
            paths += path;
        }
    }
    if (paths.empty()) {
        return {"error: host reported success but returned no image path", true};
    }

    std::string text = "image saved: " + paths;
    const std::string model = json_string(result, "model");
    if (!model.empty()) text += "\nmodel: " + model;
    const Json& cost = result.get("cost_usd");
    if (cost.is_number()) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%.4f", cost.as_double());
        text += "\ncost: $" + std::string(buf);
    } else {
        text += "\ncost: unknown";
    }
    return {text, false};
}

// Переключение режима агента (C2). Вызывается через хост ABI; проверка
// offsetof в плагине, а не в цикле: старый хост не падает.
// C2.1: используем agent_mode_request_switch_ex если доступен, чтобы
// исходное сообщение пользователя было перенаправлено в новый режим.
static ToolResult tool_switch_mode(const Json& a) {
    const std::string mode = json_string(a, "mode");
    const std::string reason = json_string(a, "reason");
    if (mode.empty()) return {"error: missing mode", true};

    // C2.1: пробуем расширенную версию с перенаправлением сообщения.
    if (g_api && g_api->size >= offsetof(LlamaHostApi,
                                         agent_mode_request_switch_ex) +
                                    sizeof(g_api->agent_mode_request_switch_ex) &&
        g_api->agent_mode_request_switch_ex) {
        // Ищем исходное сообщение пользователя в истории. Берём последнее
        // user-сообщение, которое и было отправлено в этот ход.
        std::string user_msg;
        if (g_history.is_array() && g_history.size() > 0) {
            for (size_t i = g_history.size(); i > 0; --i) {
                const Json& m = g_history.at(i - 1);
                if (m.get("role").as_string_or("") == "user") {
                    user_msg = m.get("content").as_string_or("");
                    break;
                }
            }
        }
        const int result = g_api->agent_mode_request_switch_ex(
            g_host, mode.c_str(), reason.c_str(),
            user_msg.empty() ? nullptr : user_msg.c_str());
        if (result == 1) return {"switched and re-dispatched", false};
        return {"declined by user", false};
    }

    // Падаем назад на обычную версию.
    if (!g_api || g_api->size < offsetof(LlamaHostApi,
                                         agent_mode_request_switch) +
                                    sizeof(g_api->agent_mode_request_switch) ||
        !g_api->agent_mode_request_switch) {
        return {"error: mode switching is not available in this host version",
                true};
    }

    const int result =
        g_api->agent_mode_request_switch(g_host, mode.c_str(), reason.c_str());
    if (result == 1) return {"switched", false};
    return {"declined by user", false};
}

// Информация о роли из реестра хоста (A1/A2). Помогает модели выбрать
// пресет и понять права/лимиты до делегирования.
static ToolResult tool_role_info(const Json& a, const std::string& root) {
    (void)root;
    const std::string role = json_string(a, "role");
    if (role.empty()) return {"error: missing role", true};
    if (!g_api || g_api->size < offsetof(LlamaHostApi, model_role_info) +
                                    sizeof(g_api->model_role_info) ||
        !g_api->model_role_info) {
        return {"error: role info is not available in this host version", true};
    }
    char* raw = g_api->model_role_info(g_host, role.c_str());
    if (!raw) return {"error: host returned no role info", true};
    std::string result(raw);
    if (g_api->free_string) g_api->free_string(g_host, raw);
    return {result, false};
}

// Делегирование задачи другой роли (A2). Реализация в plugin_main, через
// мост run_delegated_task; tools.cpp только проверяет аргументы и вызывает
// её. Изоляция, лимиты и подтверждение живут в plugin_main.
static ToolResult tool_delegate(const Json& a, const std::string& root) {
    const std::string role = json_string(a, "role");
    const std::string preset = json_string(a, "preset");
    const std::string task = json_string(a, "task");
    if (role.empty()) return {"error: missing role", true};
    if (task.empty()) return {"error: missing task", true};
    if (!run_delegated_task) {
        return {"error: delegation is not available in this host version", true};
    }
    std::string context_json = "{}";
    if (a.has("context")) {
        try { context_json = a.get("context").dump(); } catch (...) {}
    }
    if (context_json.empty()) context_json = "{}";
    std::string result = run_delegated_task(role, preset, task, context_json, root);
    if (result.empty()) return {"error: delegation returned no result", true};
    bool is_error = false;
    tim::Json parsed;
    std::string perr;
    if (tim::Json::parse(result, parsed, &perr) && parsed.is_object()) {
        if (!parsed.get("ok").as_bool(true)) is_error = true;
        const std::string status = parsed.get("status").as_string_or("");
        if (status == "failed" || status == "cancelled") is_error = true;
    }
    return {result, is_error};
}

// Независимое ревью (A3): собирает git diff/проверки и запускает роль-
// reviewer/auditor/architect в read-only режиме. Возвращает JSON-вердикт.
static ToolResult tool_review(const Json& a, const std::string& root) {
    const std::string role = json_string(a, "role").empty()
                                 ? std::string("strong")
                                 : json_string(a, "role");
    const std::string preset = json_string(a, "preset");
    const std::string task = json_string(a, "task");
    if (task.empty()) return {"error: missing task", true};
    if (!run_delegated_task) {
        return {"error: delegation is not available in this host version", true};
    }

    std::vector<std::string> acceptance;
    if (a.has("acceptance") && a.get("acceptance").is_array()) {
        for (size_t i = 0; i < a.get("acceptance").size(); ++i)
            acceptance.push_back(a.get("acceptance").at(i).as_string_or(""));
    }
    std::vector<std::string> files;
    if (a.has("files") && a.get("files").is_array()) {
        for (size_t i = 0; i < a.get("files").size(); ++i)
            files.push_back(a.get("files").at(i).as_string_or(""));
    }
    const std::string test_cmd = json_string(a, "test_command");

    // Собираем объективные данные: статус git, дифф, вывод проверки.
    tim::Json bash_args = tim::Json::object();
    bash_args.set("command", tim::Json(std::string("git status --short 2>/dev/null")));
    tim::ToolResult status_r = tim::execute_tool("bash", bash_args, root);

    tim::Json bash_diff = tim::Json::object();
    bash_diff.set("command",
                  tim::Json(std::string("git diff --stat 2>/dev/null")));
    tim::ToolResult stat_r = tim::execute_tool("bash", bash_diff, root);

    tim::Json bash_full = tim::Json::object();
    bash_full.set("command",
                  tim::Json(std::string("git diff 2>/dev/null | head -n 500")));
    tim::ToolResult diff_r = tim::execute_tool("bash", bash_full, root);

    std::string test_out;
    if (!test_cmd.empty()) {
        tim::Json bash_test = tim::Json::object();
        bash_test.set("command", tim::Json(test_cmd));
        tim::ToolResult tr = tim::execute_tool("bash", bash_test, root);
        test_out = tr.text;
        if (test_out.size() > 6000) test_out.resize(6000);
    }

    std::ostringstream review_task;
    review_task << "You are an independent reviewer/auditor. Return ONLY valid "
                   "JSON, no markdown, with keys: verdict "
                   "(approve|changes_requested|reject), issues (array of objects "
                   "{file,line,severity,message,suggestion}), required_checks "
                   "(array of strings).\\n\\n";
    review_task << "Task under review:\\n" << task << "\\n\\n";
    if (!acceptance.empty()) {
        review_task << "Acceptance criteria:\\n";
        for (const auto& c : acceptance) review_task << "- " << c << "\\n";
        review_task << "\\n";
    }
    if (!files.empty()) {
        review_task << "Changed/related files:\\n";
        for (const auto& f : files) review_task << "- " << f << "\\n";
        review_task << "\\n";
    }
    review_task << "Git status:\\n" << status_r.text << "\\n\\n";
    review_task << "Git diff stat:\\n" << stat_r.text << "\\n\\n";
    review_task << "Git diff (truncated):\\n" << diff_r.text << "\\n\\n";
    if (!test_out.empty()) {
        review_task << "Test/build output:\\n" << test_out << "\\n\\n";
    }
    review_task << "Review the evidence. Do not edit files. Point out concrete "
                   "issues with file and line when possible. Approve only if "
                   "acceptance criteria and checks are satisfied.";

    tim::Json ctx = tim::Json::object();
    tim::Json files_arr = tim::Json::array();
    for (const auto& f : files) files_arr.push_back(tim::Json(f));
    ctx.set("files", files_arr);
    ctx.set("max_chars", tim::Json(8000LL));
    std::string context_json = ctx.dump();

    std::string result = run_delegated_task(role, preset, review_task.str(),
                                            context_json, root);
    if (result.empty()) {
        return {"error: review returned no result", true};
    }

    tim::Json parsed;
    std::string perr;
    if (!tim::Json::parse(result, parsed, &perr) || !parsed.is_object()) {
        return {result, true};
    }
    const std::string summary = parsed.get("summary").as_string_or(result);

    tim::Json verdict;
    std::string vErr;
    if (tim::Json::parse(summary, verdict, &vErr) && verdict.is_object()) {
        if (!verdict.has("verdict")) verdict.set("verdict", tim::Json(std::string("changes_requested")));
        if (!verdict.has("issues")) verdict.set("issues", tim::Json::array());
        if (!verdict.has("required_checks")) verdict.set("required_checks", tim::Json::array());
        // Добавляем служебные поля, чтобы родитель видел роль/модель.
        verdict.set("role", tim::Json(role));
        verdict.set("raw_summary", tim::Json(summary));
        return {verdict.dump(), false};
    }

    // Если модель не вернула JSON, оборачиваем текст как замечание.
    tim::Json fallback = tim::Json::object();
    fallback.set("verdict", tim::Json(std::string("changes_requested")));
    tim::Json issues = tim::Json::array();
    tim::Json issue = tim::Json::object();
    issue.set("severity", tim::Json(std::string("info")));
    issue.set("message", tim::Json(summary));
    issues.push_back(issue);
    fallback.set("issues", issues);
    fallback.set("required_checks", tim::Json::array());
    fallback.set("role", tim::Json(role));
    fallback.set("raw_summary", tim::Json(summary));
    return {fallback.dump(), false};
}

// Автоцикл ревью (A3): review -> fix -> review, не более max_rounds.
static ToolResult tool_review_loop(const Json& a, const std::string& root) {
    const std::string worker_role =
        json_string(a, "worker_role").empty()
            ? std::string("fast")
            : json_string(a, "worker_role");
    const std::string worker_preset = json_string(a, "worker_preset");
    const std::string reviewer_role =
        json_string(a, "reviewer_role").empty()
            ? std::string("strong")
            : json_string(a, "reviewer_role");
    const std::string reviewer_preset = json_string(a, "reviewer_preset");
    const std::string task = json_string(a, "task");
    if (task.empty()) return {"error: missing task", true};

    std::vector<std::string> acceptance;
    if (a.has("acceptance") && a.get("acceptance").is_array()) {
        for (size_t i = 0; i < a.get("acceptance").size(); ++i)
            acceptance.push_back(a.get("acceptance").at(i).as_string_or(""));
    }
    std::vector<std::string> files;
    if (a.has("files") && a.get("files").is_array()) {
        for (size_t i = 0; i < a.get("files").size(); ++i)
            files.push_back(a.get("files").at(i).as_string_or(""));
    }
    const std::string test_cmd = json_string(a, "test_command");
    int max_rounds = a.has("max_rounds") ? (int)a.get("max_rounds").as_int() : 2;
    if (max_rounds < 1) max_rounds = 1;
    if (max_rounds > 2) max_rounds = 2;

    tim::Json rounds = tim::Json::array();
    tim::Json final_review;
    std::string final_verdict = "changes_requested";

    for (int round = 1; round <= max_rounds; ++round) {
        tim::Json review_args = tim::Json::object();
        review_args.set("role", tim::Json(reviewer_role));
        if (!reviewer_preset.empty())
            review_args.set("preset", tim::Json(reviewer_preset));
        review_args.set("task", tim::Json(task));
        tim::Json acc = tim::Json::array();
        for (const auto& c : acceptance) acc.push_back(tim::Json(c));
        review_args.set("acceptance", acc);
        tim::Json fs = tim::Json::array();
        for (const auto& f : files) fs.push_back(tim::Json(f));
        review_args.set("files", fs);
        if (!test_cmd.empty())
            review_args.set("test_command", tim::Json(test_cmd));

        tim::ToolResult review_r =
            tool_review(review_args, root);
        tim::Json review_json;
        std::string perr;
        if (!tim::Json::parse(review_r.text, review_json, &perr) ||
            !review_json.is_object()) {
            tim::Json out = tim::Json::object();
            out.set("status", tim::Json(std::string("failed")));
            out.set("error", tim::Json(std::string("review returned bad JSON")));
            out.set("round", tim::Json((long long)round));
            out.set("raw", tim::Json(review_r.text));
            return {out.dump(), true};
        }

        tim::Json round_obj = tim::Json::object();
        round_obj.set("round", tim::Json((long long)round));
        round_obj.set("review", review_json);
        final_review = review_json;
        final_verdict = review_json.get("verdict").as_string_or("changes_requested");

        if (final_verdict == "approve" || final_verdict == "reject" ||
            round == max_rounds) {
            rounds.push_back(round_obj);
            break;
        }

        // Собираем замечания для исправления.
        std::ostringstream issues_text;
        const tim::Json& issues = review_json.get("issues");
        if (issues.is_array()) {
            for (size_t i = 0; i < issues.size(); ++i) {
                const tim::Json& it = issues.at(i);
                issues_text << "- " << it.get("severity").as_string_or("issue")
                            << ": " << it.get("message").as_string_or("") << "\\n";
                const std::string file = it.get("file").as_string_or("");
                const long long line = it.get("line").as_int(0);
                if (!file.empty()) {
                    issues_text << "  file: " << file;
                    if (line > 0) issues_text << ":" << line;
                    issues_text << "\\n";
                }
                const std::string sug = it.get("suggestion").as_string_or("");
                if (!sug.empty()) issues_text << "  suggestion: " << sug << "\\n";
            }
        }

        std::ostringstream fix_task;
        fix_task << "Fix the review issues for this task. Make minimal changes "
                    "and run relevant checks.\\n\\nOriginal task:\\n"
                 << task << "\\n\\nAcceptance criteria:\\n";
        for (const auto& c : acceptance) fix_task << "- " << c << "\\n";
        fix_task << "\\nReview issues to fix:\\n" << issues_text.str();

        tim::Json fix_args = tim::Json::object();
        fix_args.set("role", tim::Json(worker_role));
        if (!worker_preset.empty())
            fix_args.set("preset", tim::Json(worker_preset));
        fix_args.set("task", tim::Json(fix_task.str()));
        tim::Json facc = tim::Json::array();
        for (const auto& c : acceptance) facc.push_back(tim::Json(c));
        fix_args.set("acceptance", facc);
        tim::Json fctx = tim::Json::object();
        tim::Json ffiles = tim::Json::array();
        for (const auto& f : files) ffiles.push_back(tim::Json(f));
        fctx.set("files", ffiles);
        fctx.set("max_chars", tim::Json(8000LL));
        fix_args.set("context", fctx);

        tim::ToolResult fix_r = tool_delegate(fix_args, root);
        tim::Json fix_json;
        std::string fperr;
        if (!tim::Json::parse(fix_r.text, fix_json, &fperr) ||
            !fix_json.is_object()) {
            round_obj.set("fix", tim::Json(fix_r.text));
            rounds.push_back(round_obj);
            tim::Json out = tim::Json::object();
            out.set("status", tim::Json(std::string("failed")));
            out.set("error", tim::Json(std::string("fix delegation returned bad JSON")));
            out.set("rounds", rounds);
            return {out.dump(), true};
        }
        round_obj.set("fix", fix_json);
        rounds.push_back(round_obj);

        const std::string fstatus = fix_json.get("status").as_string_or("");
        if (fstatus == "failed" || fstatus == "cancelled") {
            tim::Json out = tim::Json::object();
            out.set("status", tim::Json(fstatus));
            out.set("error", tim::Json(std::string("fix delegation failed")));
            out.set("rounds", rounds);
            return {out.dump(), true};
        }
    }

    tim::Json out = tim::Json::object();
    out.set("status", tim::Json(final_verdict == "approve" ? std::string("approved")
                                                          : final_verdict));
    out.set("final_verdict", tim::Json(final_verdict));
    out.set("rounds", rounds);
    out.set("final_review", final_review);
    return {out.dump(), false};
}

// D-abi: прочитать секцию настроек модели. Возвращает JSON с текущими
// значениями и confirm_token. Проверяет offsetof.
static ToolResult tool_settings_get(const Json& a) {
    const std::string section = json_string(a, "section");
    if (section.empty()) return {"error: missing section", true};
    if (!g_api || g_api->size <
                      offsetof(LlamaHostApi, settings_model_get) +
                          sizeof(g_api->settings_model_get) ||
        !g_api->settings_model_get) {
        return {"error: settings access is not available in this host version",
                true};
    }
    char* raw = g_api->settings_model_get(g_host, section.c_str());
    if (!raw) return {"error: host returned no response", true};
    std::string result(raw);
    if (g_api->free_string) g_api->free_string(g_host, raw);
    return {result, false};
}

// D-abi: применить изменения к секции настроек модели.
// confirm_token — из ответа settings_get. Только с валидным токеном.
static ToolResult tool_settings_set(const Json& a) {
    const std::string section = json_string(a, "section");
    // patch может прийти как JSON-строка (по схеме) или как объект —
    // модели часто передают объект напрямую. Принимаем оба варианта,
    // иначе получаем ложную ошибку «missing ... patch».
    std::string patch;
    if (const Json* p = a.find_path("patch")) {
        patch = p->is_string() ? p->as_string() : p->dump();
    }
    const std::string token = json_string(a, "confirm_token");
    if (section.empty() || patch.empty() || token.empty()) {
        return {"error: missing section, patch or confirm_token", true};
    }
    if (!g_api || g_api->size <
                      offsetof(LlamaHostApi, settings_model_set) +
                          sizeof(g_api->settings_model_set) ||
        !g_api->settings_model_set) {
        return {"error: settings access is not available in this host version",
                true};
    }
    const int ok =
        g_api->settings_model_set(g_host, section.c_str(), patch.c_str(),
                                   token.c_str());
    if (ok) return {"settings updated (server restart may be needed)", false};
    return {"error: settings update rejected (invalid token or section)", true};
}

// D-abi: показать diff между двумя JSON-значениями.
// Принимает old и new (JSON-строки), возвращает текстовый diff.
static ToolResult tool_settings_diff(const Json& a) {
    const std::string old_str = a.get("old").as_string_or("");
    const std::string new_str = a.get("new").as_string_or("");
    if (old_str.empty() && new_str.empty()) {
        return {"error: provide at least one of old or new", true};
    }
    if (old_str.empty()) return {"(new) " + new_str, false};
    if (new_str.empty()) return {"(old) " + old_str, false};
    // Простейший diff: показываем обе строки.
    std::string out = "--- old\n+++ new\n";
    out += "- " + old_str + "\n+ " + new_str + "\n";
    if (old_str == new_str) out = "no changes";
    return {out, false};
}

std::vector<ToolSpec> tool_specs() {
    std::vector<ToolSpec> specs = {
        {"bash", "Run a shell command in the project root. Returns stdout+stderr and exit code. Optional timeout_ms (default 120000, max 900000).",
         R"({"type":"object","properties":{"command":{"type":"string"},"timeout_ms":{"type":"integer"}},"required":["command"]})"},
        {"read", "Read a file with line numbers. Optional offset/limit (0-based offset).",
         R"({"type":"object","properties":{"path":{"type":"string"},"offset":{"type":"integer"},"limit":{"type":"integer"}},"required":["path"]})"},
        {"write", "Write (overwrite) a file with the given content. Refuses a drastic shrink unless force=true; use edit for partial changes.",
         R"({"type":"object","properties":{"path":{"type":"string"},"content":{"type":"string"},"force":{"type":"boolean"}},"required":["path","content"]})"},
        {"edit", "Replace an exact string in a file. Set replace_all for all occurrences.",
         R"({"type":"object","properties":{"path":{"type":"string"},"old":{"type":"string"},"new":{"type":"string"},"replace_all":{"type":"boolean"}},"required":["path","old","new"]})"},
        {"list", "List directory entries (relative to project root).",
         R"({"type":"object","properties":{"path":{"type":"string"}}})"},
        {"glob", "Find files by name pattern (fnmatch, e.g. *.cpp).",
         R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"}},"required":["pattern"]})"},
        {"grep", "Search file contents for a substring. Optional include glob.",
         R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"},"include":{"type":"string"}},"required":["pattern"]})"},
        {"repo_map", "Compact map of the project for orientation: files ranked by importance with their symbols (functions/classes and line numbers) and incoming link counts. Local only (host AST or text scan), cached on disk, output bounded by max_chars. Prefer it to dozens of grep/read calls; zoom with path/query. With reverse=true and path=<file|dir>, list what depends on it (transitively, up to depth) - use it before refactoring. tests_for=<file|dir> lists only the test files that depend on it (up to depth) - use it to judge the risk of a change. mode=arch groups files into modules (depth = directory levels), shows module edges, cycles, entry points and build files; each module carries its test file count. mode=dupes finds copied blocks across files (normalized lines, min_lines window, top candidates with line ranges). mode=impact with symbol=<name> lists where the symbol is defined and where it is called/included/inherited (from host AST references; marked approximate when a file was not parsed as AST). out=<relative path> writes the full JSON there (requires format=json) and returns only a summary, so a project schema does not pass through the context.",
         R"({"type":"object","properties":{"path":{"type":"string"},"query":{"type":"string"},"max_chars":{"type":"integer"},"max_files":{"type":"integer"},"refresh":{"type":"boolean"},"reverse":{"type":"boolean"},"depth":{"type":"integer"},"format":{"type":"string","enum":["text","json"]},"mode":{"type":"string","enum":["map","arch","impact","dupes"]},"symbol":{"type":"string"},"tests_for":{"type":"string"},"min_lines":{"type":"integer"},"out":{"type":"string"}}})"},
         {"rag_index", "Index project files into RAG for semantic search. Optional root/extensions/max_files.",
          R"({"type":"object","properties":{"root":{"type":"string"},"extensions":{"type":"string"},"max_files":{"type":"integer"}}})"},
         {"rag_query", "Semantic search over the RAG index. Returns relevant code chunks.",
          R"({"type":"object","properties":{"query":{"type":"string"},"k":{"type":"integer"},"path_filter":{"type":"string"}},"required":["query"]})"},
         {"memory_search", "Search long-term memory (past sessions) for relevant snippets.",
          R"({"type":"object","properties":{"query":{"type":"string"},"k":{"type":"integer"}},"required":["query"]})"},
         {"memory_index", "Index past session logs into long-term memory (RAG). No args.",
          R"({"type":"object","properties":{}})"},
         {"archive_search", "Retrieve details compacted out of the context: search the RAG archive, or pass an archive_id (shown in compaction summaries) to read that archived transcript directly.",
          R"({"type":"object","properties":{"query":{"type":"string"},"archive_id":{"type":"string"},"session":{"type":"string"},"k":{"type":"integer"},"path_filter":{"type":"string"},"all_sessions":{"type":"boolean"}}})"},
          {"archive_clear", "Clear the context archive (compacted transcripts) for a session: remove its files and their RAG chunks. Defaults to the current session.",
           R"({"type":"object","properties":{"session":{"type":"string"}}})"},
         {"session_list", "List saved session logs (filenames + first user message + full path). Optional mode: mode name (tim_coder/tim_helper/assistant/news), 'current' (default) or 'all' (all modes).",
          R"({"type":"object","properties":{"mode":{"type":"string"},"root":{"type":"string"}}})"},
         {"session_resume", "Resume an earlier session: restore its history and keep writing to its log. The project root is not changed automatically; the session's root is reported.",
          R"({"type":"object","properties":{"session":{"type":"string"}},"required":["session"]})"},
          {"session_new", "Start a new session: clear conversation history.",
           R"({"type":"object","properties":{}})"},
          {"ask_user", "Ask the user a clarifying question (blocking). If you offer choices, put them one per line numbered 1., 2., ... - they become clickable buttons in the chat; the user can also type a free-form answer. Use only when the task is ambiguous and guessing would do the wrong thing; do not ask about facts you can check yourself.",
           R"({"type":"object","properties":{"question":{"type":"string"}},"required":["question"]})"},
          {"terminal_log", "Read the tail of the llama-gui process terminal output (stdout/stderr captured since startup): startup logs, plugin messages, server errors. This is the HOST terminal, not the analyzed project's terminal - for project output use bash (it runs in the project root) or read the project's own log file. Optional max_chars (default 12000) and pattern (case-insensitive line filter).",
           R"({"type":"object","properties":{"max_chars":{"type":"integer"},"pattern":{"type":"string"}}})"},
           {"metrics", "Usage metrics for a session: token spend (prompt/completion/total, per-session and cumulative), turns, last/peak prompt size, model context window usage, compaction counters. Optional mode: mode name (tim_coder/tim_helper/assistant/news), 'current' (default) or 'all'. Use mode=\"tim_coder\" to inspect the coder session from another mode.",
            R"({"type":"object","properties":{"mode":{"type":"string"}}})"},
          {"todo", "Keep the plan of a multi-step task. Pass items (array of {text,status}, status: pending|in_progress|done) to set/update the whole checklist; omit items to read it; pass an empty array to clear it.",
           R"({"type":"object","properties":{"items":{"type":"array","items":{"type":"object","properties":{"text":{"type":"string"},"status":{"type":"string"}},"required":["text"]}}}})"},
          {"web_render", "Open a URL in the host's headless Chromium (JavaScript executes) and return the rendered page: text, optional structure, and the browser console messages (devtools-style errors/warnings). Use it instead of curl for JS-rendered pages or when you need console errors.",
           R"({"type":"object","properties":{"url":{"type":"string"},"include_text":{"type":"boolean"},"include_structure":{"type":"boolean"},"include_console":{"type":"boolean"},"keep_html":{"type":"boolean"},"timeout_ms":{"type":"integer"},"max_text_chars":{"type":"integer"}},"required":["url"]})"},
          {"web_search", "Search the web via the host's configured search provider. Returns normalized results {title,url,snippet}.",
            R"({"type":"object","properties":{"query":{"type":"string"},"provider":{"type":"string"},"max_results":{"type":"integer"}},"required":["query"]})"},
          {"browser", "Interactive headless Chromium session: open url and/or run actions, then return results, browser console, JS exceptions and network responses. actions: [{action:'goto',url},{action:'wait',ms},{action:'wait_load'},{action:'wait_for',selector,timeout_ms},{action:'click',selector},{action:'fill',selector,value},{action:'cookie',name,value,url},{action:'eval',expr},{action:'text'},{action:'html',selector?},{action:'screenshot',path?}]. Use it for logged-in UI checks and devtools-style debugging.",
           R"({"type":"object","properties":{"url":{"type":"string"},"actions":{"type":"array","items":{"type":"object"}},"timeout_ms":{"type":"integer"}}})"},
          {"generate_image", "Generate an image from a text prompt using the host's configured image model. Pass image (http(s) URL, data URL or local file path) to edit/reference an existing image; without image a new image is generated from scratch. When image is given, the prompt should describe the change, not re-describe the whole scene. The image is saved by the host and shown in the chat; returns the file path. Optional size (e.g. 1024x1024) and caption for the chat.",
           R"({"type":"object","properties":{"prompt":{"type":"string"},"size":{"type":"string"},"caption":{"type":"string"},"image":{"type":"string"}},"required":["prompt"]})"},
          {"role_info", "Inspect a model role from the host routing registry: real model, agent behavior, read-only flag, tools, delegate/escalate links, limits and presets. Use before delegate/review to choose a preset.",
           R"({"type":"object","properties":{"role":{"type":"string"}},"required":["role"]})"},
          {"delegate", "Delegate a bounded task to another agent role (e.g. fast) and get a structured result. Use for routine subtasks (search, reading, running tests/builds) as well as large mechanical work or an independent review: delegate to fast instead of doing them yourself when possible. Fields: role (target role, e.g. \"fast\"), preset (optional named preset from that role), task, acceptance (array of criteria), context ({files, snippets, max_chars}). Returns JSON with status, summary, changes, verification, issues, questions, artifact, usage.",
           R"({"type":"object","properties":{"role":{"type":"string"},"preset":{"type":"string"},"task":{"type":"string"},"acceptance":{"type":"array","items":{"type":"string"}},"context":{"type":"object","properties":{"files":{"type":"array","items":{"type":"string"}},"snippets":{"type":"array","items":{"type":"object"}},"max_chars":{"type":"integer"}}}},"required":["role","task"]})"},
          {"review", "Run an independent review/audit of a task or change. Collects git diff and optional test output, then runs a read-only reviewer role (default strong) and returns a JSON verdict: {verdict: approve|changes_requested|reject, issues:[{file,line,severity,message,suggestion}], required_checks:[...]}. Use after edits and before finalizing; limit review/fix cycles to two rounds.",
           R"({"type":"object","properties":{"role":{"type":"string"},"preset":{"type":"string"},"task":{"type":"string"},"acceptance":{"type":"array","items":{"type":"string"}},"files":{"type":"array","items":{"type":"string"}},"test_command":{"type":"string"}},"required":["task"]})"},
          {"review_loop", "Run up to max_rounds (default 2, max 3) of review -> fix -> review. reviewer_role reviews; worker_role applies fixes. Returns JSON with final_verdict and rounds (each review/fix). Use for non-trivial changes; confirmations still apply per delegation/review.",
           R"({"type":"object","properties":{"worker_role":{"type":"string"},"worker_preset":{"type":"string"},"reviewer_role":{"type":"string"},"reviewer_preset":{"type":"string"},"task":{"type":"string"},"acceptance":{"type":"array","items":{"type":"string"}},"files":{"type":"array","items":{"type":"string"}},"test_command":{"type":"string"},"max_rounds":{"type":"integer"}},"required":["task"]})"},
          {"switch_mode", "Передать управление другому режиму агента (пользователь увидит смену названия в селекторе «режим» и подтвердит). Сначала спроси пользователя через ask_user, затем вызови этот инструмент. mode — имя зарегистрированного режима (tim_coder, tim_helper, ...). reason объясняет причину. Возвращает 'switched'/'declined by user'/'unknown mode'. Для внутренней подзадачи без смены режима используй delegate.",
           R"({"type":"object","properties":{"mode":{"type":"string"},"reason":{"type":"string"}},"required":["mode","reason"]})"},
          {"settings_get", "Read a model settings section. Returns JSON with current values and a confirm_token. Pass the token to settings_set to apply changes. Sections: model_loading, gpu, batch, chat, cache, rope, sampling.",\
           R"({"type":"object","properties":{"section":{"type":"string","enum":["model_loading","gpu","batch","chat","cache","rope","sampling","model_routing"]}},"required":["section"]})"},\
          {"settings_diff", "Show a diff between two JSON settings values. Pass old and/or new as JSON strings. Use it to show the user what changes before applying.",\
           R"({"type":"object","properties":{"old":{"type":"string"},"new":{"type":"string"}}})"},\
          {"settings_set", "Apply changes to a model settings section. patch is a JSON object with the new values (flat keys). confirm_token comes from settings_get. The host validates the token, makes a backup, and applies the change. Server restart may be needed afterwards.",\
           R"({"type":"object","properties":{"section":{"type":"string","enum":["model_loading","gpu","batch","chat","cache","rope","sampling","model_routing"]},"patch":{"type":"string"},"confirm_token":{"type":"string"}},"required":["section","patch","confirm_token"]})"},
    };
    // Группы возможностей: по ним режим решает, что объявлять модели.

    // Инструменты домена news (через function pointer — тесты его не ставят).
    if (news_tools_specs_provider) {
        Json extra;
        std::string perr;
        if (Json::parse(news_tools_specs_provider(), extra, &perr) &&
            extra.is_array()) {
            for (size_t i = 0; i < extra.size(); ++i) {
                const Json& e = extra.at(i);
                const std::string n = e.get("name").as_string_or("");
                if (n.empty()) continue;
                specs.push_back({n,
                                 e.get("description").as_string_or(""),
                                 e.get("parameters").dump(),
                                 {"news.domain"}});
            }
        }
    }
    // Ролевые инструменты объявляем только тогда, когда в реестре хоста
    // есть роли с agent-профилем: иначе модель звала бы delegate/review
    // вслепую и получала бы отказ.
    if (g_available_agent_roles.empty()) {
        specs.erase(std::remove_if(specs.begin(), specs.end(),
                                  [](const ToolSpec& s) {
                                      return s.name == "delegate" ||
                                             s.name == "review" ||
                                             s.name == "review_loop" ||
                                             s.name == "role_info";
                                  }),
                    specs.end());
    }
    for (auto& s : specs) s.groups = base_tool_groups(s.name);
    return specs;
}

bool tool_profile_has(const std::string& profile, const std::string& tool) {
    for (const auto& s : tool_specs()) {
        if (s.name == tool) return tool_profile_allows(profile, s.groups);
    }
    return true;
}

std::string build_tools_json(const std::string& profile) {
    Json arr = Json::array();
    for (const auto& s : tool_specs()) {
        if (!tool_profile_allows(profile, s.groups)) continue;
        Json fn = Json::object();
        fn.set("name", Json(s.name));
        fn.set("description", Json(s.description));
        std::string perr;
        Json params;
        if (Json::parse(s.parameters_json, params, &perr)) fn.set("parameters", params);
        else fn.set("parameters", Json::object());
        Json entry = Json::object();
        entry.set("type", Json(std::string("function")));
        entry.set("function", fn);
        arr.push_back(entry);
    }
    return arr.dump();
}

static bool is_valid_utf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        size_t len = 0;
        if (c < 0x80) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        else return false;
        if (i + len > s.size()) return false;
        for (size_t j = 1; j < len; ++j) {
            if (((unsigned char)s[i + j] & 0xC0) != 0x80) return false;
        }
        i += len;
    }
    return true;
}

static std::string sanitize_utf8(const std::string& s) {
    if (is_valid_utf8(s)) return s;
    std::string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        size_t len = 0;
        if (c < 0x80) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        else len = 0;
        bool ok = len > 0 && i + len <= s.size();
        if (ok) {
            for (size_t j = 1; j < len; ++j) {
                if (((unsigned char)s[i + j] & 0xC0) != 0x80) { ok = false; break; }
            }
        }
        if (ok) {
            out.append(s, i, len);
            i += len;
        } else {
            out += "\\xEF\\xBF\\xBD"; // U+FFFD
            ++i;
        }
    }
    return out;
}

ToolResult execute_tool(const std::string& name, const Json& args,
                        const std::string& root) {
    ToolResult r;
    if (name == "bash") r = tool_bash(args, root);
    else if (name == "read") r = tool_read(args, root);
    else if (name == "write") r = tool_write(args, root);
    else if (name == "edit") r = tool_edit(args, root);
    else if (name == "list") r = tool_list(args, root);
    else if (name == "glob") r = tool_glob(args, root);
    else if (name == "grep") r = tool_grep(args, root);
    else if (name == "repo_map") r = tool_repo_map(args, root);
    else if (name == "rag_index") r = tool_rag_index(args, root);
    else if (name == "rag_query") r = tool_rag_query(args, root);
    else if (name == "memory_search") r = tool_memory_search(args, root);
    else if (name == "memory_index") r = tool_memory_index(args, root);
    else if (name == "archive_search") r = tool_archive_search(args, root);
    else if (name == "archive_clear") r = tool_archive_clear(args, root);
    else if (name == "session_list") r = tool_session_list(args, root);
    else if (name == "session_resume") r = tool_session_resume(args, root);
    else if (name == "session_new") r = tool_session_new(args, root);
    else if (name == "ask_user") r = tool_ask_user(args);
    else if (name == "terminal_log") r = tool_terminal_log(args);
    else if (name == "metrics") r = tool_metrics(args);
    else if (name == "todo") r = tool_todo(args, root);
    else if (name == "web_render") r = tool_web_render(args);
    else if (name == "web_search") r = tool_web_search(args);
    else if (name == "browser") r = tool_browser(args);
    else if (name == "generate_image") r = tool_generate_image(args, root);
    else if (name == "switch_mode") r = tool_switch_mode(args);
    else if (name == "delegate") r = tool_delegate(args, root);
    else if (name == "role_info") r = tool_role_info(args, root);
    else if (name == "review") r = tool_review(args, root);
    else if (name == "review_loop") r = tool_review_loop(args, root);
    else if (name == "settings_get") r = tool_settings_get(args);
    else if (name == "settings_diff") r = tool_settings_diff(args);
    else if (name == "settings_set") r = tool_settings_set(args);
    else {
        // Предметные инструменты news (news.domain).
        if (news_tools_executor) {
            const auto news = news_tools_executor(name, args.dump());
            if (news.second) {  // handled
                r.text = sanitize_utf8(news.first);
                r.is_error = news.first.rfind("error:", 0) == 0;
            } else {
                return {"error: unknown tool: " + name, true};
            }
        } else {
            return {"error: unknown tool: " + name, true};
        }
    }

    r.text = sanitize_utf8(r.text);
    return r;
}

bool tool_is_read_only(const std::string& name) {
    return name == "read" || name == "list" || name == "glob" ||
           name == "grep" || name == "terminal_log" || name == "metrics";
}

} // namespace tim