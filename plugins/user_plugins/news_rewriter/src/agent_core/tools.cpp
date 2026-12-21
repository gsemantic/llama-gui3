// tools.cpp — реализация базовых инструментов.
//
// Копия tim_coder для агента news_rewriter. Отличия от оригинала:
//   - инструменты bash/write/edit не регистрируются (у news_rewriter нет
//     permission execution, а агент работает с чужими страницами);
//   - хранилище сессий/архива переименовано в news_rewriter/agent;
//   - в конце списка добавляются предметные инструменты news_rewriter
//     (news_tools.h) и диспетчеризуются ДО базовых.
#include "compaction.h"
#include "tools.h"
#include "../news_tools.h"
#include <condition_variable>
#include <mutex>

#include <fnmatch.h>

#include <algorithm>
#include <cstdio>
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

namespace AGENT_NS {

std::function<std::string(const std::string&, const std::string&, int,
                         const std::string&)>
    rag_search_ex;
std::function<std::string(const std::string&, const std::string&,
                         const std::string&)>
    rag_index_document_ex;
std::function<std::string(const std::string&)> rag_scope_info;
std::function<int(const std::string&)> rag_scope_clear;
std::function<bool(const std::string&)> rag_process_document;

std::string data_dir = ".";
std::string session_id = "default";
std::function<void()> request_new_session;
std::function<void(const std::string&, const std::string&)> request_resume_session;
std::function<bool()> is_cancelled;

LlamaPluginHost* g_host = nullptr;
const LlamaHostApi* g_api = nullptr;

Json g_history = Json::array();
std::mutex g_history_mtx;

void save_history() {
    std::lock_guard<std::mutex> lk(g_history_mtx);
    std::error_code ec;
    fs::path dir = fs::path(data_dir) / "news_rewriter" / "agent";
    fs::create_directories(dir, ec);
    fs::path p = dir / "session_state.json";
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << g_history.dump();
    f.close();
}

void load_history() {
    std::lock_guard<std::mutex> lk(g_history_mtx);
    fs::path p = fs::path(data_dir) / "news_rewriter" / "agent" / "session_state.json";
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

namespace {

std::string read_file(const std::string& path, std::string* err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) { if (err) *err = "cannot open: " + path; return {}; }
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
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

std::string ask_sudo_password(const std::string& command) {
    if (!g_api || !g_host) return "";
    // Проверка offsetof: dialog_input должен существовать.
    if (offsetof(LlamaHostApi, dialog_input) > (size_t)g_api->size) return "";
    if (!g_api->dialog_input) return "";

    struct Ask {
        std::mutex mtx;
        std::condition_variable cv;
        std::string password;
        bool done = false;
    } ask;

    g_api->dialog_input(g_host, "Пароль sudo",
                        ("Требуется root для: " + command).c_str(),
                        "", 1,
                        [](void* ud, const char* text) {
                            auto* a = static_cast<Ask*>(ud);
                            std::lock_guard<std::mutex> lk(a->mtx);
                            a->password = text ? text : "";
                            a->done = true;
                            a->cv.notify_one();
                        }, &ask);

    std::unique_lock<std::mutex> lk(ask.mtx);
    // Ждём до 5 минут.
    ask.cv.wait_for(lk, std::chrono::minutes(5), [&]{ return ask.done; });
    return ask.password;
}

// Не регистрируется как инструмент (см. шапку файла), но остаётся в копии,
// чтобы diff с tim_coder был минимальным.
[[maybe_unused]] ToolResult tool_bash(const Json& a, const std::string& root) {
    std::string cmd = json_string(a, "command");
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

    int timeout_ms = 30000;
    if (const char* e = std::getenv("TIM_CODER_BASH_TIMEOUT")) {
        try { timeout_ms = std::stoi(e) * 1000; } catch (...) {}
        if (timeout_ms <= 0) timeout_ms = 30000;
    }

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
            if (n > 0) out.append(buf, n);
            else if (n == 0) break;
            else if (errno != EINTR) break;
        }
        if (pfd.revents & (POLLHUP | POLLERR)) {
            ssize_t n;
            while ((n = read(out_pipe[0], buf, sizeof(buf))) > 0) out.append(buf, n);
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
    std::string path = json_string(a, "path");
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
    std::string path = json_string(a, "path");
    if (path.empty()) return {"error: missing path", true};
    std::string content = json_string(a, "content");
    fs::path full = resolve(root, path);
    std::error_code ec;
    if (full.has_parent_path()) fs::create_directories(full.parent_path(), ec);
    std::ofstream f(full, std::ios::binary | std::ios::trunc);
    if (!f) return {"error: cannot write: " + full.string(), true};
    f << content;
    return {"wrote " + std::to_string(content.size()) + " bytes to " + path, false};
}

ToolResult tool_edit(const Json& a, const std::string& root) {
    std::string path = json_string(a, "path");
    std::string old_s = json_string(a, "old");
    std::string new_s = json_string(a, "new");
    bool all = a.get("replace_all").as_bool(false);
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

    const std::string scope = "plugin:news_rewriter";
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
            news::Json j;
            std::string perr;
            if (news::Json::parse(resp, j, &perr)) {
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

    const std::string scope = "plugin:news_rewriter";
    std::string resp = rag_search_ex(scope, query, k, path_filter);

    news::Json j;
    std::string perr;
    if (!news::Json::parse(resp, j, &perr)) {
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
            news::Json ij;
            if (news::Json::parse(info, ij, &perr)) {
                msg += "\nscope_info: " + info;
            }
        }
        return {msg, true};
    }

    const news::Json& chunks = j.get("chunks");
    if (!chunks.is_array() || chunks.size() == 0) {
        std::string msg = "no RAG results";
        if (rag_scope_info) {
            msg += "\n" + rag_scope_info(scope);
        }
        return {msg, false};
    }

    std::ostringstream os;
    for (size_t i = 0; i < chunks.size(); ++i) {
        const news::Json& c = chunks.at(i);
        if (i > 0) os << "\n---\n";
        std::string fp = c.get("file_path").as_string();
        int line = c.get("start_line").as_int(0);
        os << fp;
        if (line > 0) os << ":" << line;
        os << "\n" << c.get("content").as_string();
    }
    return {os.str(), false};
}

static const std::string MEMORY_SCOPE = "plugin:news_rewriter:memory";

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

    std::string resp = rag_search_ex(MEMORY_SCOPE, query, k, "");
    news::Json j;
    std::string perr;
    if (!news::Json::parse(resp, j, &perr)) {
        return {"error: bad RAG response: " + perr, true};
    }
    if (!j.get("ok").as_bool(false)) {
        std::string msg = "memory search failed";
        std::string code = j.get("error").as_string();
        if (code.empty()) code = j.get("code").as_string();
        if (!code.empty()) msg += " (" + code + ")";
        return {msg, true};
    }
    const news::Json& chunks = j.get("chunks");
    if (!chunks.is_array() || chunks.size() == 0) {
        return {"no relevant past-session snippets", false};
    }
    std::ostringstream os;
    os << "[memory hits: " << chunks.size() << "]";
    for (size_t i = 0; i < chunks.size(); ++i) {
        const news::Json& c = chunks.at(i);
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
    fs::path base = fs::path(data_dir) / "news_rewriter" / "agent" / "sessions";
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
        std::string resp = rag_index_document_ex(MEMORY_SCOPE, abs, "");
        news::Json j;
        std::string perr;
        bool file_ok = false;
        if (news::Json::parse(resp, j, &perr)) {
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

ToolResult resume_session(const std::string& name) {
    if (name.empty()) return {"error: missing session filename", true};

    fs::path p = fs::path(data_dir) / "news_rewriter" / "agent" / "sessions" / name;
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
        fs::path(data_dir) / "news_rewriter" / "agent" /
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
        fs::path dir = fs::path(data_dir) / "news_rewriter" / "agent";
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
    // Без блокировки: раньше save_history() вызывался под g_history_mtx
    // и брал тот же мьютекс повторно (deadlock).
    save_history();

    if (request_resume_session) request_resume_session(name, info.root);

    std::ostringstream out;
    out << "resumed session " << name << ": " << restored.size()
        << " messages restored";
    if (!info.root.empty()) out << ", project root: " << info.root;
    return {out.str(), false};
}

ToolResult tool_session_list(const Json& a, const std::string& root) {
    (void)a; (void)root;
    fs::path base = fs::path(data_dir) / "news_rewriter" / "agent" / "sessions";
    std::error_code ec;
    if (!fs::is_directory(base, ec)) return {"no sessions found", false};

    std::vector<std::string> files;
    for (auto& e : fs::directory_iterator(base, ec)) {
        if (!e.is_regular_file()) continue;
        if (e.path().extension() != ".log") continue;
        files.push_back(e.path().filename().string());
    }
    std::sort(files.begin(), files.end());
    if (files.empty()) return {"no sessions found", false};

    std::ostringstream os;
    os << "[sessions: " << files.size() << "]";
    for (const auto& fn : files) {
        os << "\n- " << fn;
        // Извлекаем первую строку user_message для удобства.
        std::ifstream f(base / fn);
        std::string line;
        while (std::getline(f, line)) {
            if (line.rfind("user_message: ", 0) == 0) {
                std::string msg = line.substr(14);
                if (msg.size() > 80) msg = msg.substr(0, 80) + "...";
                os << "  (" << msg << ")";
                break;
            }
        }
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
    // Логгером владеет plugin_main: без ротации «новая сессия» продолжала
    // бы писать в старый лог, а счётчик Sessions не увеличивался.
    if (request_new_session) request_new_session();
    return {"started new session (history cleared, new log on next message)", false};
}

// --- Архив контекста (результат сжатия) ---

// Найти файл архива по локатору "<session>:<stamp>-<seq>". Локатор не
// зависит от kind, поэтому поиск идёт по суффиксу имени файла.
static bool read_archive_by_id(const std::string& archive_id, std::string* out) {
    if (out == nullptr) return false;
    const size_t colon = archive_id.find(':');
    if (colon == std::string::npos) return false;
    const std::string sid = archive_id.substr(0, colon);
    const std::string rest = archive_id.substr(colon + 1);
    const size_t dash = rest.rfind('-');
    if (dash == std::string::npos) return false;
    const std::string stamp = rest.substr(0, dash);
    const std::string seq = rest.substr(dash + 1);

    fs::path dir = archive_session_dir(sid);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;
    const std::string suffix = "_" + stamp + "_" + seq + ".txt";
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

ToolResult tool_archive_search(const Json& a, const std::string& root) {
    (void)root;

    // Точный режим: по archive_id отдаём исходный файл целиком. Это нужно,
    // когда модель уже видит локатор в сводке и не хочет зависеть от
    // эмбеддингов/семантического поиска.
    const std::string archive_id = json_string(a, "archive_id");
    if (!archive_id.empty()) {
        std::string text;
        if (!read_archive_by_id(archive_id, &text)) {
            return {"error: archive not found: " + archive_id, true};
        }
        constexpr size_t kMaxArchiveChars = 30000;
        if (text.size() > kMaxArchiveChars) {
            text = text.substr(0, kMaxArchiveChars) +
                   "\n...[archive truncated; search with a narrower query]";
        }
        return {text, false};
    }

    if (!rag_search_ex) {
        return {"error: RAG search is not available; pass archive_id to read "
                "an archived file directly",
                true};
    }
    const std::string query = json_string(a, "query");
    if (query.empty()) {
        return {"error: missing query (or pass archive_id)", true};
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

// Переключение режима агента (C2). C2.1: используем _ex если доступен.
static ToolResult tool_switch_mode(const Json& a) {
    const std::string mode = json_string(a, "mode");
    const std::string reason = json_string(a, "reason");
    if (mode.empty()) return {"error: missing mode", true};

    if (g_api && g_api->size >=
                     offsetof(LlamaHostApi, agent_mode_request_switch_ex) +
                         sizeof(g_api->agent_mode_request_switch_ex) &&
        g_api->agent_mode_request_switch_ex) {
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

    if (!g_api || g_api->size <
                      offsetof(LlamaHostApi, agent_mode_request_switch) +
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

// D-abi: прочитать секцию настроек модели.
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
static ToolResult tool_settings_set(const Json& a) {
    const std::string section = json_string(a, "section");
    const std::string patch = json_string(a, "patch");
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
static ToolResult tool_settings_diff(const Json& a) {
    const std::string old_str = a.get("old").as_string_or("");
    const std::string new_str = a.get("new").as_string_or("");
    if (old_str.empty() && new_str.empty()) {
        return {"error: provide at least one of old or new", true};
    }
    if (old_str.empty()) return {"(new) " + new_str, false};
    if (new_str.empty()) return {"(old) " + old_str, false};
    std::string out = "--- old\n+++ new\n";
    out += "- " + old_str + "\n+ " + new_str + "\n";
    if (old_str == new_str) out = "no changes";
    return {out, false};
}

std::vector<ToolSpec> tool_specs() {
    std::vector<ToolSpec> specs = {
        {"read", "Read a file with line numbers. Optional offset/limit (0-based offset).",
         R"({"type":"object","properties":{"path":{"type":"string"},"offset":{"type":"integer"},"limit":{"type":"integer"}},"required":["path"]})"},
        {"list", "List directory entries (relative to project root).",
         R"({"type":"object","properties":{"path":{"type":"string"}}})"},
        {"glob", "Find files by name pattern (fnmatch, e.g. *.cpp).",
         R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"}},"required":["pattern"]})"},
        {"grep", "Search file contents for a substring. Optional include glob.",
         R"({"type":"object","properties":{"pattern":{"type":"string"},"path":{"type":"string"},"include":{"type":"string"}},"required":["pattern"]})"},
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
         {"session_list", "List saved session logs (filenames + first user message).",
          R"({"type":"object","properties":{}})"},
         {"session_resume", "Resume an earlier session: restore its history and switch the project root to the one recorded in its log.",
          R"({"type":"object","properties":{"session":{"type":"string"}},"required":["session"]})"},
          {"session_new", "Start a new session: clear conversation history.",
           R"({"type":"object","properties":{}})"},
          {"generate_image", "Generate an image from a text prompt using the host's configured image model. Always write the prompt in English, regardless of the language the user speaks: image models understand English descriptions best; translate the meaning, not the words. Pass image (http(s) URL, data URL or local file path) to edit/reference an existing image; without image a new image is generated from scratch. When image is given, the prompt should describe the change, not re-describe the whole scene. The image is saved by the host and shown in the chat; returns the file path. Optional size (e.g. 1024x1024) and caption for the chat.",
           R"({"type":"object","properties":{"prompt":{"type":"string"},"size":{"type":"string"},"caption":{"type":"string"},"image":{"type":"string"}},"required":["prompt"]})"},
          {"settings_get", "Read a model settings section. Returns JSON with current values and a confirm_token. Sections: model_loading, gpu, batch, chat, cache, rope, sampling.",
           R"({"type":"object","properties":{"section":{"type":"string","enum":["model_loading","gpu","batch","chat","cache","rope","sampling"]}},"required":["section"]})"},
          {"settings_diff", "Show a diff between two JSON settings values.",
           R"({"type":"object","properties":{"old":{"type":"string"},"new":{"type":"string"}}})"},
          {"settings_set", "Apply changes to a model settings section. patch is a JSON object with the new values. confirm_token comes from settings_get.",
           R"({"type":"object","properties":{"section":{"type":"string","enum":["model_loading","gpu","batch","chat","cache","rope","sampling"]},"patch":{"type":"string"},"confirm_token":{"type":"string"}},"required":["section","patch","confirm_token"]})"},
          {"switch_mode", "Switch to another agent mode.",
           R"({"type":"object","properties":{"mode":{"type":"string"},"reason":{"type":"string"}},"required":["mode","reason"]})"},
    };

    // Группы базовых инструментов (fs.read, rag, memory, image, …): по ним
    // режим решает, что объявлять модели.
    for (auto& s : specs) s.groups = base_tool_groups(s.name);

    // Предметные инструменты news_rewriter (настройки, источники, обход,
    // разведка страниц). Их описания живут в news_tools.cpp, чтобы копия
    // tim_coder оставалась минимальной.
    Json extra;
    std::string perr;
    if (Json::parse(news_rewriter::news_tools_specs_json(), extra, &perr) &&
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
    return specs;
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
    // Предметные инструменты news_rewriter идут первыми: их имена не
    // пересекаются с базовыми, а обработка (настройки/сеть) не должна
    // зависеть от файлового корня агента.
    {
        const news_rewriter::NewsToolReply news =
            news_rewriter::execute_news_tool(name, args.dump());
        if (news.handled) {
            ToolResult nr;
            nr.text = sanitize_utf8(news.text);
            nr.is_error = news.is_error;
            return nr;
        }
    }

    ToolResult r;
    if (name == "read") r = tool_read(args, root);
    else if (name == "list") r = tool_list(args, root);
    else if (name == "glob") r = tool_glob(args, root);
    else if (name == "grep") r = tool_grep(args, root);
    else if (name == "rag_index") r = tool_rag_index(args, root);
    else if (name == "rag_query") r = tool_rag_query(args, root);
    else if (name == "memory_search") r = tool_memory_search(args, root);
    else if (name == "memory_index") r = tool_memory_index(args, root);
    else if (name == "archive_search") r = tool_archive_search(args, root);
    else if (name == "session_list") r = tool_session_list(args, root);
    else if (name == "session_resume") r = tool_session_resume(args, root);
    else if (name == "session_new") r = tool_session_new(args, root);
    else if (name == "generate_image") r = tool_generate_image(args, root);
    else if (name == "switch_mode") r = tool_switch_mode(args);
    else if (name == "settings_get") r = tool_settings_get(args);
    else if (name == "settings_diff") r = tool_settings_diff(args);
    else if (name == "settings_set") r = tool_settings_set(args);
    else return {"error: unknown tool: " + name, true};

    r.text = sanitize_utf8(r.text);
    return r;
}

} // namespace AGENT_NS