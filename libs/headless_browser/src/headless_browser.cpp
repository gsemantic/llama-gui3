#include "headless_browser/headless_browser.h"

#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <cerrno>

namespace headless_browser {
namespace {

// Дефолтный User-Agent — реальный браузер (Chromium), чтобы сайты не блокировали
// headless-браузер как бота (некоторые отдают 302/челлендж для пустого UA).
const char* kDefaultUserAgent =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/126.0.0.0 YaBrowser/24.7.0.0 "
    "Yowser/2.5 Safari/537.36";

// Распространённые имена headless-браузеров для автопоиска, когда
// browser_path не указан явно или не найден.
static const char* kBrowserNames[] = {
    "chromium",          // Debian/Ubuntu, Arch и др.
    "chromium-browser",  // Debian/Ubuntu (альтернативное имя)
    "google-chrome",     // Google Chrome (стабильная)
    "google-chrome-stable", // Google Chrome (явное имя)
    "chrome",            // Краткое имя (некоторые дистрибутивы)
    "chrome-browser",    // Ещё один вариант
    nullptr,
};

// Разрешает browser_path в абсолютный путь к исполняемому файлу (поиск в PATH
// для имени без слэшей). Если настроенный browser_path не найден, пробует
// распространённые альтернативы (chromium-browser, google-chrome, …).
// Возвращает false, если ни один браузер не доступен.
bool resolve_browser(const RenderOptions& opts, std::string& out_path) {
    const std::string bp = opts.browser_path.empty() ? "chromium" : opts.browser_path;
    if (bp.find('/') != std::string::npos) {
        if (access(bp.c_str(), X_OK) == 0) {
            out_path = bp;
            return true;
        }
        return false;
    }
    const char* penv = std::getenv("PATH");
    if (!penv) return false;
    const std::string paths = penv;

    // Ищем сначала имя из конфига, потом все альтернативы.
    auto try_name = [&](const std::string& name) -> bool {
        std::size_t start = 0;
        while (start <= paths.size()) {
            const std::size_t col = paths.find(':', start);
            const std::string dir = paths.substr(start,
                col == std::string::npos ? std::string::npos : col - start);
            const std::string cand = dir + "/" + name;
            if (access(cand.c_str(), X_OK) == 0) {
                out_path = cand;
                return true;
            }
            if (col == std::string::npos) break;
            start = col + 1;
        }
        return false;
    };

    if (try_name(bp)) return true;
    // Не нашли — пробуем альтернативные имена.
    for (const char** alt = kBrowserNames; *alt; ++alt) {
        if (bp == *alt) continue;  // уже пробовали
        if (try_name(*alt)) return true;
    }
    return false;
}

// Запускает браузер с заданными аргументами и захватывает его stdout (в out).
// Возвращает true, если процесс завершился и что-то выдал; при превышении
// wall-clock таймаута — убивает процесс и возвращает false.
//
// Если err_out не nullptr, stderr НЕ отправляется в /dev/null, а тоже
// захватывается (нужно для консоли страницы: Chromium с
// --enable-logging=stderr печатает console.* в stderr).
bool spawn_and_capture(const std::string& browser,
                        const std::vector<std::string>& args,
                        int timeout_ms, std::size_t max_output_bytes,
                        std::string& out, std::string* error,
                        bool require_output = true,
                        std::string* err_out = nullptr,
                        std::size_t max_err_bytes = 4 * 1024 * 1024) {
    int pipefd[2];
    if (pipe(pipefd) != 0) {
        if (error) *error = "pipe() не удался";
        return false;
    }
    int errfd[2] = {-1, -1};
    if (err_out && pipe(errfd) != 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        if (error) *error = "pipe() для stderr не удался";
        return false;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        if (err_out) {
            close(errfd[0]);
            close(errfd[1]);
        }
        if (error) *error = "fork() не удался";
        return false;
    }

    if (pid == 0) {
        // Дочерний процесс: stdout → труба, stderr → труба (или /dev/null).
        dup2(pipefd[1], 1);
        close(pipefd[0]);
        close(pipefd[1]);
        if (err_out) {
            dup2(errfd[1], 2);
            close(errfd[0]);
            close(errfd[1]);
        } else {
            const int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, 2);
                close(devnull);
            }
        }
        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        // argv[0] должен быть именем исполняемого файла (как требует execvp и
        // ожидают программы вроде Chromium), иначе аргументы «съезжают».
        argv.push_back(const_cast<char*>(browser.c_str()));
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(browser.c_str(), argv.data());
        _exit(127);  // execvp не вернулся — браузер не запустился
    }

    // Родитель: читаем stdout (и stderr) с учётом предельного времени.
    close(pipefd[1]);
    if (err_out) close(errfd[1]);
    const auto deadline = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 30000);

    bool out_open = true;
    bool err_open = (err_out != nullptr);
    bool timed_out = false;
    char buf[4096];

    while (out_open || err_open) {
        const auto now = std::chrono::steady_clock::now();
        const int remain_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        if (remain_ms <= 0) {
            timed_out = true;
            break;
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        int maxfd = -1;
        if (out_open) {
            FD_SET(pipefd[0], &rfds);
            if (pipefd[0] > maxfd) maxfd = pipefd[0];
        }
        if (err_open) {
            FD_SET(errfd[0], &rfds);
            if (errfd[0] > maxfd) maxfd = errfd[0];
        }
        struct timeval tv;
        tv.tv_sec = remain_ms / 1000;
        tv.tv_usec = (remain_ms % 1000) * 1000;
        const int sel = select(maxfd + 1, &rfds, nullptr, nullptr, &tv);
        if (sel < 0) {
            // EINTR: select прерван сигналом (напр. SIGCHLD от дочерних
            // процессов Chromium) — это не сбой, просто повторяем ожидание.
            if (errno == EINTR) continue;
            break;
        }
        if (sel == 0) {
            timed_out = true;  // истёк предельный таймаут
            break;
        }

        if (out_open && FD_ISSET(pipefd[0], &rfds)) {
            const ssize_t n = read(pipefd[0], buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                out_open = false;
            } else if (n == 0) {
                out_open = false;  // EOF
            } else {
                if (out.size() + static_cast<std::size_t>(n) > max_output_bytes) {
                    // Превышен лимит вывода — отсекаем лишнее и прекращаем
                    // читать stdout (процесс добьёт общий таймаут/waitpid).
                    const std::size_t room = max_output_bytes - out.size();
                    out.append(buf, room);
                    out_open = false;
                } else {
                    out.append(buf, static_cast<std::size_t>(n));
                }
            }
        }

        if (err_open && FD_ISSET(errfd[0], &rfds)) {
            const ssize_t n = read(errfd[0], buf, sizeof(buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                err_open = false;
            } else if (n == 0) {
                err_open = false;  // EOF
            } else {
                if (err_out->size() + static_cast<std::size_t>(n) > max_err_bytes) {
                    const std::size_t room = max_err_bytes - err_out->size();
                    err_out->append(buf, room);
                    err_open = false;
                } else {
                    err_out->append(buf, static_cast<std::size_t>(n));
                }
            }
        }
    }

    if (out_open) close(pipefd[0]);
    if (err_out && err_open) close(errfd[0]);
    if (timed_out) kill(pid, SIGKILL);

    int status = 0;
    waitpid(pid, &status, 0);
    if (timed_out && error) *error = "истекло время ожидания браузера";
    if (require_output && out.empty()) {
        if (error && !timed_out)
            *error = "браузер не вернул данных (возможно, истекло время)";
        return false;
    }
    return true;
}

// Удаляет из строки блоки <tag ...>...</tag> (script/style), не трогая вложенность
// имена. Достаточно грубо, но для оценки «видимого» текста хватает.
void strip_blocks(std::string& t, const char* tag) {
    const std::string open = std::string("<") + tag;
    const std::string close = std::string("</") + tag + ">";
    std::size_t pos = 0;
    while ((pos = t.find(open, pos)) != std::string::npos) {
        const std::size_t body = t.find('>', pos);
        if (body == std::string::npos) break;
        const std::size_t end = t.find(close, body);
        if (end == std::string::npos) break;
        t.erase(pos, end + close.size() - pos);
    }
}

} // namespace

std::size_t visible_letter_count(const std::string& html) {
    std::string s = html;
    strip_blocks(s, "script");
    strip_blocks(s, "style");
    std::string text;
    bool intag = false;
    for (char c : s) {
        if (c == '<') intag = true;
        else if (c == '>') intag = false;
        else if (!intag) text.push_back(c);
    }
    std::size_t n = 0;
    for (unsigned char c : text) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c > 127) n++;
    }
    return n;
}

bool is_thin_content(const std::string& html, std::size_t threshold) {
    return visible_letter_count(html) < threshold;
}

namespace {

std::vector<std::string> base_args(const RenderOptions& opts, const std::string& url) {
    const std::string ua =
        opts.user_agent.empty() ? std::string(kDefaultUserAgent) : opts.user_agent;
    // --timeout ограничивает ожидание загрузки страницы на стороне Chromium.
    // Без него страницы, которые «висят» (DDoS-Guard, бесконечные редиректы,
    // не закрывающие соединение сокеты), не отдают --dump-dom вообще, и
    // процесс приходится убивать по внешнему wall-clock таймауту — тогда
    // пользователь получает «истекло время», хотя DOM уже частично готов.
    // Берём чуть меньше wall-clock лимита, чтобы Chromium успел сериализовать
    // DOM и завершиться сам.
    const int wall = opts.timeout_ms > 0 ? opts.timeout_ms : 30000;
    // Запас 5 с: Chromium после --timeout ещё сериализует DOM и завершает
    // дочерние процессы. Если поставить page_timeout == wall, внешний
    // kill сработает раньше, чем браузер успеет отдать --dump-dom.
    const int page_timeout_ms = wall > 6000 ? wall - 5000 : wall / 2;
    std::vector<std::string> args = {
        "--headless",
        "--no-sandbox",
        "--disable-gpu",
        "--disable-dev-shm-usage",
        "--ignore-certificate-errors",
        // Консоль страницы (console.log/warn/error) Chromium печатает в stderr
        // в виде строк "INFO:CONSOLE". Без этого флага её не увидеть вообще.
        // stderr основного рендера (render_dom/screenshot) отбрасывается, а
        // render_page() его захватывает и разбирает.
        "--enable-logging=stderr",
        "--timeout=" + std::to_string(page_timeout_ms),
        "--user-agent=" + ua,
    };
    // Виртуальное время ускоряет JS, но на «живых» сайтах с таймерами и
    // загрузкой может, наоборот, держать страницу в подвешенном состоянии.
    // 0 = не передавать флаг и дать странице загрузиться обычным образом.
    if (opts.virtual_time_budget_ms > 0) {
        args.push_back("--virtual-time-budget=" +
                       std::to_string(opts.virtual_time_budget_ms));
    }
    args.push_back(url);
    return args;
}

} // namespace

bool available(const RenderOptions& opts) {
    std::string path;
    return resolve_browser(opts, path);
}

std::string render_dom(const std::string& url, const RenderOptions& opts,
                       std::string* error) {
    std::string browser;
    if (!resolve_browser(opts, browser)) {
        if (error) {
            *error = "браузер не найден: " +
                     (opts.browser_path.empty() ? std::string("chromium")
                                                : opts.browser_path);
        }
        return "";
    }

    std::vector<std::string> args = base_args(opts, url);
    args.push_back("--dump-dom");

    std::string out;
    if (!spawn_and_capture(browser, args, opts.timeout_ms,
                           static_cast<std::size_t>(opts.max_output_bytes), out,
                           error)) {
        return "";
    }
    return out;
}

// ---------------------------------------------------------------------------
// Разбор stderr Chromium в сообщения консоли страницы.
//
// Формат строки (Chromium >= 100):
//   [PID:TID:MMDD/HHMMSS.ffffff:LEVEL:CONSOLE:LINE] "text", source: URL (LINE)
// Встречаются варианты без source и старый вид "ERROR:CONSOLE(LINE)]".
// Разбор намеренно терпимый: нераспознанные строки просто пропускаются.
// ---------------------------------------------------------------------------
namespace {

std::string trim_copy(const std::string& s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

std::string unescape_console(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '\\' || i + 1 >= s.size()) {
            out.push_back(s[i]);
            continue;
        }
        const char c = s[++i];
        switch (c) {
            case 'n': out.push_back('\n'); break;
            case 'r': out.push_back('\r'); break;
            case 't': out.push_back('\t'); break;
            case '"': out.push_back('"'); break;
            case '\\': out.push_back('\\'); break;
            default: out.push_back('\\'); out.push_back(c); break;
        }
    }
    return out;
}

bool parse_int(const std::string& s, int& out) {
    if (s.empty()) return false;
    int v = 0;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + (c - '0');
    }
    out = v;
    return true;
}

// Разбирает одну строку stderr. true — если это сообщение консоли.
bool parse_console_line(const std::string& line, ConsoleMessage& msg) {
    const std::size_t marker = line.find(":CONSOLE");
    if (marker == std::string::npos) return false;

    // Уровень — токен между предыдущим ':' и ":CONSOLE".
    const std::size_t level_sep = line.rfind(':', marker == 0 ? 0 : marker - 1);
    if (level_sep != std::string::npos && level_sep < marker) {
        const std::string lvl = line.substr(level_sep + 1, marker - level_sep - 1);
        if (lvl == "INFO") msg.level = "INFO";
        else if (lvl == "WARNING" || lvl == "WARN") msg.level = "WARNING";
        else if (lvl == "ERROR") msg.level = "ERROR";
        else if (lvl == "VERBOSE" || lvl == "DEBUG") msg.level = "DEBUG";
        else msg.level = lvl;
    }
    if (msg.level.empty()) msg.level = "INFO";

    // Номер строки: после ":CONSOLE:" до ']' (или ')').
    std::size_t p = marker + std::strlen(":CONSOLE");
    if (p < line.size() && line[p] == ':') ++p;
    if (p < line.size() && line[p] == '(') ++p;
    const std::size_t num_end = line.find_first_of("])", p);
    if (num_end != std::string::npos) {
        int n = 0;
        if (parse_int(line.substr(p, num_end - p), n)) msg.line = n;
        p = num_end + 1;
    }
    std::string rest = trim_copy(line.substr(p));
    if (rest.empty()) return true;

    // Текст: первая "строка в кавычках" (с экранированием) либо весь остаток.
    if (rest.front() == '"') {
        std::size_t i = 1;
        std::string raw;
        bool closed = false;
        for (; i < rest.size(); ++i) {
            if (rest[i] == '\\' && i + 1 < rest.size()) {
                raw.push_back(rest[i]);
                raw.push_back(rest[++i]);
                continue;
            }
            if (rest[i] == '"') { closed = true; ++i; break; }
            raw.push_back(rest[i]);
        }
        msg.text = unescape_console(raw);
        if (closed) rest = trim_copy(rest.substr(i));
        else rest.clear();
    } else {
        const std::size_t src = rest.find(", source:");
        msg.text = trim_copy(src == std::string::npos ? rest : rest.substr(0, src));
        rest = (src == std::string::npos) ? std::string() : trim_copy(rest.substr(src + 2));
    }

    // source: URL (LINE) — хвост после «source:».
    std::size_t sp = rest.find("source:");
    if (sp != std::string::npos) {
        std::string src = trim_copy(rest.substr(sp + std::strlen("source:")));
        const std::size_t paren = src.rfind(" (");
        if (paren != std::string::npos && !src.empty() && src.back() == ')') {
            int n = 0;
            if (parse_int(src.substr(paren + 2, src.size() - paren - 3), n)) msg.line = n;
            src = trim_copy(src.substr(0, paren));
        }
        msg.source = src;
    }
    return true;
}

} // namespace

void parse_console_log(const std::string& stderr_text,
                       std::vector<ConsoleMessage>& out) {
    std::size_t start = 0;
    while (start <= stderr_text.size()) {
        const std::size_t nl = stderr_text.find('\n', start);
        const std::string line = stderr_text.substr(
            start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty()) {
            ConsoleMessage msg;
            if (parse_console_line(line, msg) && !msg.text.empty()) {
                out.push_back(std::move(msg));
            }
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
}

int ConsoleMessage::severity() const {
    if (level == "ERROR") return 3;
    if (level == "WARNING" || level == "WARN") return 2;
    if (level == "DEBUG") return 0;
    return 1;
}

bool render_page(const std::string& url, const RenderOptions& opts,
                 RenderPageResult& out_result, std::string* error) {
    std::string browser;
    if (!resolve_browser(opts, browser)) {
        if (error) {
            *error = "браузер не найден: " +
                     (opts.browser_path.empty() ? std::string("chromium")
                                                : opts.browser_path);
        }
        return false;
    }

    std::vector<std::string> args = base_args(opts, url);
    args.push_back("--dump-dom");

    std::string raw_err;
    const bool ok = spawn_and_capture(
        browser, args, opts.timeout_ms,
        static_cast<std::size_t>(opts.max_output_bytes), out_result.dom, error,
        /*require_output=*/true, &raw_err);

    out_result.console.clear();
    parse_console_log(raw_err, out_result.console);
    // Сырой лог оставляем только при сбое: в норме он весит сотни КБ и
    // нужен лишь чтобы объяснить, почему консоль пуста/страница не открылась.
    out_result.console_raw = ok ? std::string() : raw_err;
    return ok && !out_result.dom.empty();
}

bool screenshot(const std::string& url, const std::string& out_path,
                const RenderOptions& opts, std::string* error) {
    std::string browser;
    if (!resolve_browser(opts, browser)) {
        if (error) {
            *error = "браузер не найден: " +
                     (opts.browser_path.empty() ? std::string("chromium")
                                                : opts.browser_path);
        }
        return false;
    }

    std::vector<std::string> args = base_args(opts, url);
    args.push_back("--screenshot=" + out_path);
    args.push_back("--window-size=" + std::to_string(opts.window_width) + "," +
                   std::to_string(opts.window_height));

    std::string out;
    if (!spawn_and_capture(browser, args, opts.timeout_ms,
                           static_cast<std::size_t>(opts.max_output_bytes), out,
                           error, /*require_output=*/false)) {
        return false;
    }
    // Chromium пишет PNG в out_path; проверяем, что файл появился и не пустой.
    struct stat st {};
    if (stat(out_path.c_str(), &st) != 0 || st.st_size == 0) {
        if (error) *error = "скриншот не создан (файл отсутствует или пустой)";
        return false;
    }
    return true;
}

} // namespace headless_browser
