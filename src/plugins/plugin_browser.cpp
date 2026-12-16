// plugin_browser.cpp — интерактивная сессия headless Chromium (CDP over pipe).
//
// Браузер запускается с --remote-debugging-pipe: команды и события идут
// NUL-терминированными JSON-сообщениями через fd 3 (в браузер) и fd 4 (из
// браузера). Так не нужны ни WebSocket, ни HTTP-порт, ни внешние библиотеки.
#include "plugins/plugin_browser.h"
#include "plugins/plugin_json_util.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace llama_gui {
namespace plugin {

namespace {

using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

long long ms_left(Clock::time_point deadline) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                                Clock::now())
        .count();
}

// Экранирование строки в JS-литерал.
std::string js_str(const std::string& s) { return dump_json_safe(json(s)); }

std::string base64_decode(const std::string& in) {
    static const std::string alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int8_t table[256];
    std::memset(table, -1, sizeof(table));
    for (size_t i = 0; i < alphabet.size(); ++i)
        table[static_cast<unsigned char>(alphabet[i])] = static_cast<int8_t>(i);

    std::string out;
    out.reserve(in.size() * 3 / 4);
    int val = 0;
    int bits = -8;
    for (unsigned char c : in) {
        if (c == '=') break;
        const int8_t d = table[c];
        if (d < 0) continue;
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((val >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

std::string base64_save_png(const std::string& data, const std::string& path) {
    const std::string bytes = base64_decode(data);
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return "";
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    return f ? path : std::string();
}

constexpr size_t kMaxTextOut = 30000;

std::string cut_text(const std::string& s) {
    if (s.size() <= kMaxTextOut) return s;
    return s.substr(0, kMaxTextOut) + "\n...[truncated]";
}

}  // namespace

struct BrowserSession::Impl {
    std::mutex mtx;
#ifdef _WIN32
    bool dead = true;
#else
    pid_t pid = -1;
    int to_child = -1;
    int from_child = -1;
    bool dead = false;
#endif
    std::string read_buf;
    std::string session_id;
    std::string target_id;
    std::string profile_dir;
    int next_id = 1;
    json console = json::array();
    json exceptions = json::array();
    json network = json::array();
    std::map<std::string, std::string> request_urls;

    // --- низкий уровень: сообщения CDP ---

    bool write_msg(const json& msg) {
#ifndef _WIN32
        if (to_child < 0 || dead) return false;
        const std::string s = dump_json_safe(msg) + '\0';
        size_t off = 0;
        while (off < s.size()) {
            const ssize_t n =
                ::write(to_child, s.data() + off, s.size() - off);
            if (n < 0) {
                if (errno == EINTR) continue;
                dead = true;
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
#else
        (void)msg;
        return false;
#endif
    }

    bool read_msg(json* out, int timeout_ms) {
#ifndef _WIN32
        if (from_child < 0 || !out) return false;
        const auto deadline =
            Clock::now() + std::chrono::milliseconds(std::max(0, timeout_ms));
        for (;;) {
            const size_t zero = read_buf.find('\0');
            if (zero != std::string::npos) {
                std::string raw = read_buf.substr(0, zero);
                read_buf.erase(0, zero + 1);
                json m = json::parse(raw, nullptr, false);
                if (m.is_discarded()) continue;  // мусорное сообщение пропускаем
                *out = std::move(m);
                return true;
            }
            const long long left = ms_left(deadline);
            if (left <= 0) return false;
            pollfd p{from_child, POLLIN, 0};
            const int rc = ::poll(&p, 1, static_cast<int>(left));
            if (rc < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (rc == 0) return false;  // таймаут
            char buf[65536];
            const ssize_t n = ::read(from_child, buf, sizeof(buf));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                dead = true;
                return false;
            }
            read_buf.append(buf, static_cast<size_t>(n));
        }
#else
        (void)out; (void)timeout_ms;
        return false;
#endif
    }

    void handle_event(const json& m) {
        const std::string method = m.value("method", "");
        const json p = m.value("params", json::object());
        if (method == "Runtime.consoleAPICalled") {
            json e = {{"level", p.value("type", "")}};
            std::string text;
            if (p.contains("args")) {
                for (const auto& arg : p["args"]) {
                    if (arg.contains("value") && !arg["value"].is_null()) {
                        text += arg["value"].is_string()
                                    ? arg["value"].get<std::string>()
                                    : arg["value"].dump();
                    } else if (arg.contains("description")) {
                        text += arg["description"].get<std::string>();
                    }
                    text += ' ';
                }
            }
            e["text"] = text;
            if (p.contains("stackTrace") && p["stackTrace"].contains("callFrames") &&
                !p["stackTrace"]["callFrames"].empty()) {
                const json& f = p["stackTrace"]["callFrames"][0];
                e["source"] = f.value("url", "");
                e["line"] = f.value("lineNumber", 0);
            }
            console.push_back(std::move(e));
        } else if (method == "Runtime.exceptionThrown") {
            const json d = p.value("exceptionDetails", json::object());
            json e = {{"text", d.value("text", "")},
                      {"source", d.value("url", "")},
                      {"line", d.value("lineNumber", 0)}};
            if (d.contains("exception") && d["exception"].contains("description")) {
                e["text"] = e["text"].get<std::string>() + " " +
                            d["exception"]["description"].get<std::string>();
            }
            exceptions.push_back(std::move(e));
        } else if (method == "Network.requestWillBeSent") {
            const json req = p.value("request", json::object());
            request_urls[p.value("requestId", "")] = req.value("url", "");
        } else if (method == "Network.responseReceived") {
            const json resp = p.value("response", json::object());
            network.push_back({{"url", resp.value("url", "")},
                               {"status", resp.value("status", 0)},
                               {"mime", resp.value("mimeType", "")}});
            if (network.size() > 300) network.erase(network.begin());
        } else if (method == "Network.loadingFailed") {
            const std::string rid = p.value("requestId", "");
            auto it = request_urls.find(rid);
            network.push_back(
                {{"url", it == request_urls.end() ? std::string() : it->second},
                 {"error", p.value("errorText", "loading failed")}});
            if (network.size() > 300) network.erase(network.begin());
        } else if (method == "Page.javascriptDialogOpening") {
            // Модальный alert()/confirm() иначе повесил бы страницу.
            json h = {{"id", next_id++},
                      {"method", "Page.handleJavaScriptDialog"},
                      {"params", {{"accept", true}}}};
            if (!session_id.empty()) h["sessionId"] = session_id;
            write_msg(h);
        }
    }

    bool command(const std::string& method, const json& params, json* result,
                 int timeout_ms, std::string* error) {
        const int id = next_id++;
        json msg = {{"id", id}, {"method", method}};
        if (!params.is_null()) msg["params"] = params;
        if (!session_id.empty()) msg["sessionId"] = session_id;
        if (!write_msg(msg)) {
            if (error) *error = "browser pipe is closed";
            return false;
        }
        auto deadline = Clock::now() + std::chrono::milliseconds(
                                          std::max(0, timeout_ms));
        for (;;) {
            json m;
            if (!read_msg(&m, static_cast<int>(ms_left(deadline)))) {
                if (error) *error = dead ? "browser exited"
                                        : "timeout waiting for " + method;
                return false;
            }
            if (m.contains("method")) {
                handle_event(m);
                continue;
            }
            if (m.value("id", 0) != id) continue;  // ответ на другой запрос
            if (m.contains("error")) {
                if (error)
                    *error = method + ": " +
                             m["error"].value("message", std::string("error"));
                return false;
            }
            if (result) *result = m.value("result", json::object());
            return true;
        }
    }

    bool eval(const std::string& expr, json* value, int timeout_ms,
              std::string* error) {
        json res;
        if (!command("Runtime.evaluate",
                     {{"expression", expr},
                      {"returnByValue", true},
                      {"awaitPromise", true}},
                     &res, timeout_ms, error))
            return false;
        if (res.contains("exceptionDetails")) {
            if (error) {
                *error = res["exceptionDetails"].value("text", "JS exception");
                if (res["exceptionDetails"].contains("exception") &&
                    res["exceptionDetails"]["exception"].contains("description")) {
                    *error += ": " + res["exceptionDetails"]["exception"]
                                               ["description"]
                                                   .get<std::string>();
                }
            }
            return false;
        }
        if (value) *value = res.value("result", json::object()).value("value", json());
        return true;
    }

    bool pump_for(int ms) {
        auto deadline = Clock::now() + std::chrono::milliseconds(std::max(0, ms));
        for (;;) {
            const long long left = ms_left(deadline);
            if (left <= 0) return true;
            json m;
            if (!read_msg(&m, static_cast<int>(left))) return !dead;
            if (m.contains("method")) handle_event(m);
        }
    }

    bool wait_ready(int timeout_ms) {
        auto deadline = Clock::now() + std::chrono::milliseconds(
                                          std::max(0, timeout_ms));
        while (ms_left(deadline) > 0) {
            json v;
            std::string e;
            if (!eval("document.readyState", &v,
                      static_cast<int>(
                          std::min<long long>(1000, ms_left(deadline))),
                      &e))
                return false;  // контекст мог смениться навигацией
            if (v.is_string() && v.get<std::string>() == "complete")
                return true;
            pump_for(100);
        }
        return false;
    }

    bool navigate(const std::string& url, int timeout_ms, std::string* error) {
        json res;
        if (!command("Page.navigate", {{"url", url}}, &res, timeout_ms, error))
            return false;
        if (res.contains("errorText")) {
            if (error) *error = res["errorText"].get<std::string>();
            return false;
        }
        // Ждём готовности, но не дольше лимита: «висящие» страницы не должны
        // съедать весь бюджет хода. Незавершённая загрузка не ошибка: агент
        // сам решит, что делать дальше.
        wait_ready(timeout_ms);
        return true;
    }

#ifndef _WIN32
    bool spawn(const std::string& browser_path, const std::string& user_data_dir,
               int width, int height, std::string* error) {
        int in[2] = {-1, -1};
        int out[2] = {-1, -1};
        if (::pipe(in) != 0 || ::pipe(out) != 0) {
            if (in[0] >= 0) { ::close(in[0]); ::close(in[1]); }
            if (error) *error = "pipe() failed";
            return false;
        }
        pid = ::fork();
        if (pid < 0) {
            ::close(in[0]); ::close(in[1]);
            ::close(out[0]); ::close(out[1]);
            if (error) *error = "fork() failed";
            return false;
        }
        if (pid == 0) {
            ::setpgid(0, 0);
            int src_in = in[0];
            int src_out = out[1];
            // Если источники уже заняли fd 3/4, сначала уводим их в сторону.
            if (src_in == 3 || src_in == 4 || src_out == 3 || src_out == 4) {
                src_in = ::fcntl(src_in, F_DUPFD, 10);
                src_out = ::fcntl(src_out, F_DUPFD, 10);
            }
            ::dup2(src_in, 3);
            ::dup2(src_out, 4);
            const int devnull = ::open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                ::dup2(devnull, 0);
                ::dup2(devnull, 1);
                ::dup2(devnull, 2);
                if (devnull > 4) ::close(devnull);
            }
            for (int fd : {in[0], in[1], out[0], out[1]}) {
                if (fd > 4) ::close(fd);
            }
            const std::string profile = "--user-data-dir=" + user_data_dir;
            const std::string size = "--window-size=" + std::to_string(width) +
                                     "," + std::to_string(height);
            ::execlp(browser_path.c_str(), browser_path.c_str(),
                     "--headless=new", "--no-sandbox", "--disable-gpu",
                     "--ignore-certificate-errors", "--remote-debugging-pipe",
                     profile.c_str(), size.c_str(), "about:blank",
                     static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ::setpgid(pid, pid);  // гонка с child-вызовом setpgid безопасна
        ::close(in[0]);
        ::close(out[1]);
        to_child = in[1];
        from_child = out[0];
        return true;
    }

    void kill_browser() {
        if (pid > 0) {
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
            int status = 0;
            ::waitpid(pid, &status, 0);
            pid = -1;
        }
        if (to_child >= 0) { ::close(to_child); to_child = -1; }
        if (from_child >= 0) { ::close(from_child); from_child = -1; }
        dead = true;
        if (!profile_dir.empty()) {
            std::error_code ec;
            std::filesystem::remove_all(profile_dir, ec);
            profile_dir.clear();
        }
    }
#endif

    bool open(const std::string& url, const std::string& opts_json,
              std::string* error) {
        std::lock_guard<std::mutex> lk(mtx);
#ifndef _WIN32
        json opts = json::object();
        if (!opts_json.empty()) {
            json parsed = json::parse(opts_json, nullptr, false);
            if (!parsed.is_discarded() && parsed.is_object()) opts = parsed;
        }
        const std::string browser = opts.value("browser_path", "chromium");
        std::string profile = opts.value("user_data_dir", "");
        const bool temp_profile = profile.empty();
        if (temp_profile) {
            char tmpl[] = "/tmp/tim_browser_XXXXXX";
            const char* d = ::mkdtemp(tmpl);
            if (!d) {
                if (error) *error = "mkdtemp() failed";
                return false;
            }
            profile = d;
        }
        profile_dir = temp_profile ? profile : std::string();
        const int timeout = opts.value("timeout_ms", 30000);
        const int width = opts.value("window_width", 1280);
        const int height = opts.value("window_height", 800);

        if (!spawn(browser, profile, width, height, error)) {
            kill_browser();
            return false;
        }
        json res;
        if (!command("Target.createTarget", {{"url", "about:blank"}}, &res,
                     timeout, error)) {
            kill_browser();
            return false;
        }
        target_id = res.value("targetId", "");
        if (!command("Target.attachToTarget",
                     {{"targetId", target_id}, {"flatten", true}}, &res,
                     timeout, error)) {
            kill_browser();
            return false;
        }
        session_id = res.value("sessionId", "");
        if (session_id.empty() ||
            !command("Page.enable", json::object(), nullptr, timeout, error) ||
            !command("Runtime.enable", json::object(), nullptr, timeout, error) ||
            !command("Network.enable", json::object(), nullptr, timeout, error)) {
            if (error && error->empty()) *error = "attach failed";
            kill_browser();
            return false;
        }
        if (!url.empty()) {
            // Для open(url) навигация необязательна к успеху: сессия уже
            // жива, а ошибку загрузки агент увидит в тексте.
            std::string nav_error;
            if (!navigate(url, timeout, &nav_error) && error)
                *error = nav_error;
            return true;
        }
        return true;
#else
        (void)url; (void)opts_json;
        if (error) *error = "interactive browser is not supported on Windows";
        return false;
#endif
    }

    json do_action(const json& act, int timeout_ms) {
        const std::string action = act.value("action", "");
        json r = {{"action", action}, {"ok", false}};
        std::string error;
        if (action == "goto") {
            const std::string url = act.value("url", "");
            if (url.empty()) { r["error"] = "missing url"; return r; }
            if (!navigate(url, timeout_ms, &error)) { r["error"] = error; return r; }
            json title;
            if (eval("document.title", &title, timeout_ms, &error))
                r["title"] = title;
            r["ok"] = true;
        } else if (action == "wait") {
            int ms = act.value("ms", 500);
            if (ms < 0) ms = 0;
            if (ms > timeout_ms) ms = timeout_ms;
            pump_for(ms);
            r["ok"] = true;
        } else if (action == "wait_load") {
            r["ok"] = wait_ready(timeout_ms);
            if (!r["ok"].get<bool>()) r["error"] = "load timeout";
        } else if (action == "wait_for") {
            const std::string sel = act.value("selector", "");
            if (sel.empty()) { r["error"] = "missing selector"; return r; }
            int limit = act.value("timeout_ms", timeout_ms);
            if (limit > timeout_ms) limit = timeout_ms;
            auto deadline =
                Clock::now() + std::chrono::milliseconds(std::max(0, limit));
            const std::string expr =
                "!!document.querySelector(" + js_str(sel) + ")";
            bool found = false;
            while (ms_left(deadline) > 0) {
                json v;
                if (!eval(expr, &v,
                          static_cast<int>(std::min<long long>(1000, ms_left(deadline))),
                          &error))
                    break;
                if (v.is_boolean() && v.get<bool>()) { found = true; break; }
                pump_for(150);
            }
            r["ok"] = found;
            if (!found) r["error"] = "selector not found: " + sel;
        } else if (action == "click") {
            const std::string sel = act.value("selector", "");
            if (sel.empty()) { r["error"] = "missing selector"; return r; }
            const std::string expr =
                "(() => { const el = document.querySelector(" + js_str(sel) +
                "); if (!el) return {ok:false, error:'selector not found'}; "
                "el.scrollIntoView({block:'center'}); el.click(); "
                "return {ok:true}; })()";
            json v;
            if (!eval(expr, &v, timeout_ms, &error)) { r["error"] = error; return r; }
            r = v.is_object() ? v : json{{"ok", true}};
            r["action"] = action;
        } else if (action == "cookie") {
            const std::string name = act.value("name", "");
            const std::string value = act.value("value", "");
            const std::string url = act.value("url", "");
            if (name.empty() || url.empty()) {
                r["error"] = "cookie needs name and url";
                return r;
            }
            json res;
            if (!command("Network.setCookie",
                         {{"name", name}, {"value", value}, {"url", url}},
                         &res, timeout_ms, &error)) {
                r["error"] = error;
                return r;
            }
            r["ok"] = res.value("success", true);
        } else if (action == "fill") {
            const std::string sel = act.value("selector", "");
            const std::string value = act.value("value", "");
            if (sel.empty()) { r["error"] = "missing selector"; return r; }
            const std::string expr =
                "(() => { const el = document.querySelector(" + js_str(sel) +
                "); if (!el) return {ok:false, error:'selector not found'}; "
                "el.focus(); el.value = " + js_str(value) +
                "; el.dispatchEvent(new Event('input', {bubbles:true})); "
                "el.dispatchEvent(new Event('change', {bubbles:true})); "
                "return {ok:true, value: el.value}; })()";
            json v;
            if (!eval(expr, &v, timeout_ms, &error)) { r["error"] = error; return r; }
            r = v.is_object() ? v : json{{"ok", true}};
            r["action"] = action;
        } else if (action == "eval") {
            const std::string expr = act.value("expr", "");
            if (expr.empty()) { r["error"] = "missing expr"; return r; }
            json v;
            if (!eval(expr, &v, timeout_ms, &error)) { r["error"] = error; return r; }
            r["ok"] = true;
            r["value"] = v;
        } else if (action == "text") {
            json v;
            if (!eval("document.body ? document.body.innerText : ''", &v,
                      timeout_ms, &error)) {
                r["error"] = error;
                return r;
            }
            r["ok"] = true;
            r["value"] = cut_text(v.is_string() ? v.get<std::string>() : v.dump());
        } else if (action == "html") {
            const std::string sel = act.value("selector", "");
            const std::string expr =
                sel.empty()
                    ? "document.documentElement.outerHTML"
                    : "(() => { const el = document.querySelector(" +
                          js_str(sel) + "); return el ? el.outerHTML : null; })()";
            json v;
            if (!eval(expr, &v, timeout_ms, &error)) { r["error"] = error; return r; }
            r["ok"] = true;
            r["value"] = v.is_string() ? json(cut_text(v.get<std::string>())) : v;
        } else if (action == "screenshot") {
            std::string path = act.value("path", "");
            if (path.empty()) {
                path = profile_dir.empty()
                           ? "/tmp/tim_browser_shot.png"
                           : profile_dir + "/shot.png";
            }
            json res;
            if (!command("Page.captureScreenshot", {{"format", "png"}}, &res,
                         timeout_ms, &error)) {
                r["error"] = error;
                return r;
            }
            const std::string saved =
                base64_save_png(res.value("data", ""), path);
            if (saved.empty()) {
                r["error"] = "cannot write screenshot: " + path;
                return r;
            }
            r["ok"] = true;
            r["path"] = saved;
        } else {
            r["error"] = "unknown action: " + action;
        }
        return r;
    }

    std::string run(const std::string& script_json, int timeout_ms) {
        std::lock_guard<std::mutex> lk(mtx);
        json out = {{"ok", true}, {"results", json::array()}};
        if (session_id.empty() || dead) {
            return json{{"ok", false}, {"error", "browser session is not open"}}
                .dump();
        }
        json script = json::parse(script_json, nullptr, false);
        if (script.is_discarded() || !script.is_array()) {
            return json{{"ok", false},
                        {"error", "script_json must be a JSON array"}}
                .dump();
        }
        if (timeout_ms <= 0) timeout_ms = 60000;
        auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
        console = json::array();
        exceptions = json::array();
        network = json::array();
        request_urls.clear();
        for (const auto& act : script) {
            const long long left = ms_left(deadline);
            if (left <= 0) {
                out["results"].push_back(
                    {{"action", act.value("action", "")},
                     {"ok", false},
                     {"error", "timeout"}});
                out["ok"] = false;
                break;
            }
            json r = do_action(act, static_cast<int>(left));
            const bool ok = r.value("ok", false);
            out["results"].push_back(r);
            if (!ok) {
                out["ok"] = false;
                break;
            }
        }
        out["console"] = console;
        out["exceptions"] = exceptions;
        out["network"] = network;
        console = json::array();
        exceptions = json::array();
        network = json::array();
        return dump_json_safe(out);
    }

    void close() {
        std::lock_guard<std::mutex> lk(mtx);
#ifndef _WIN32
        kill_browser();
#endif
    }
};

BrowserSession::BrowserSession() : impl_(new Impl()) {}
BrowserSession::~BrowserSession() { close(); }

bool BrowserSession::open(const std::string& url, const std::string& opts_json,
                          std::string* error) {
    return impl_->open(url, opts_json, error);
}

std::string BrowserSession::run(const std::string& script_json,
                                int timeout_ms) {
    return impl_->run(script_json, timeout_ms);
}

void BrowserSession::close() { impl_->close(); }

bool BrowserSession::alive() const {
    std::lock_guard<std::mutex> lk(impl_->mtx);
#ifdef _WIN32
    return false;
#else
    return impl_->pid > 0 && !impl_->dead;
#endif
}

}  // namespace plugin
}  // namespace llama_gui
