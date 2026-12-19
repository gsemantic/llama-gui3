// terminal_log.cpp — перехват stdout/stderr процесса в кольцевой буфер.
//
// Потоки остаются видимыми в терминале: байты читаются из pipe'ов и
// пишутся в исходные дескрипторы (tee), а копия уходит в ограниченный
// буфер для инструмента агента (tim_coder: terminal_log).
#include "core/terminal_log.h"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

namespace llama_gui {
namespace core {

namespace {

constexpr size_t kDefaultMaxBytes = 256 * 1024;

void write_all(int fd, const char* data, size_t len) {
    while (len > 0) {
        ssize_t n = write(fd, data, len);
        if (n > 0) {
            data += n;
            len -= static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

} // namespace

TerminalLog& TerminalLog::instance() {
    static TerminalLog log;
    return log;
}

TerminalLog::~TerminalLog() { uninstall(); }

bool TerminalLog::install(size_t max_bytes) {
    if (installed_) return true;

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
#ifdef __linux__
    if (pipe2(out_pipe, O_CLOEXEC) != 0) return false;
    if (pipe2(err_pipe, O_CLOEXEC) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return false;
    }
#else
    if (pipe(out_pipe) != 0) return false;
    if (pipe(err_pipe) != 0) {
        close(out_pipe[0]);
        close(out_pipe[1]);
        return false;
    }
#endif
    saved_out_ = dup(STDOUT_FILENO);
    saved_err_ = dup(STDERR_FILENO);
    if (saved_out_ < 0 || saved_err_ < 0) {
        if (saved_out_ >= 0) close(saved_out_);
        if (saved_err_ >= 0) close(saved_err_);
        saved_out_ = saved_err_ = -1;
        close(out_pipe[0]);
        close(out_pipe[1]);
        close(err_pipe[0]);
        close(err_pipe[1]);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        max_bytes_ = max_bytes > 0 ? max_bytes : kDefaultMaxBytes;
    }
    out_read_ = out_pipe[0];
    err_read_ = err_pipe[0];

    running_ = true;
    reader_ = std::thread([this] { reader_loop(); });

    // Всё, что уже накоплено в буферах stdio, должно уйти в терминал ДО
    // подмены дескрипторов, иначе строки потеряются.
    fflush(stdout);
    fflush(stderr);

    dup2(out_pipe[1], STDOUT_FILENO);
    dup2(err_pipe[1], STDERR_FILENO);
    close(out_pipe[1]);
    close(err_pipe[1]);

    // После подмены потоки идут в pipe (а это полная буферизация):
    // возвращаем построчный режим, чтобы вывод не «залипал».
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);

    installed_ = true;
    return true;
}

void TerminalLog::uninstall() {
    if (!installed_) return;

    fflush(stdout);
    fflush(stderr);

    // Возвращаем потоки на место: dup2 закрывает pipe'овые write-концы,
    // и читающий поток увидит EOF (или дождётся таймаута poll).
    dup2(saved_out_, STDOUT_FILENO);
    dup2(saved_err_, STDERR_FILENO);

    running_ = false;
    if (reader_.joinable()) reader_.join();

    // Дескрипторы закрываем только после join: поток ещё пишет в них tee.
    if (saved_out_ >= 0) close(saved_out_);
    if (saved_err_ >= 0) close(saved_err_);
    saved_out_ = saved_err_ = -1;
    out_read_ = err_read_ = -1;
    installed_ = false;
}

void TerminalLog::reader_loop() {
    /* Запись в исходный дескриптор не должна ронять процесс, если
     * терминал/pipe-получатель уже закрыт: SIGPIPE блокируем только в
     * этом потоке, остальные потоки сохраняют стандартную реакцию. */
    sigset_t pipe_set;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, nullptr);

    struct pollfd fds[2] = {
        {out_read_, POLLIN, 0},
        {err_read_, POLLIN, 0},
    };
    int saved[2] = {saved_out_, saved_err_};
    bool open[2] = {true, true};

    char buf[8192];
    while (true) {
        if (!open[0] && !open[1]) break;
        const int ready = poll(fds, 2, 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        // Останов просили, а читать больше нечего — выходим, не ждём EOF
        // от возможных наследников pipe'а.
        if (ready == 0 && !running_) break;

        for (int i = 0; i < 2; ++i) {
            if (!open[i] || fds[i].fd < 0) continue;
            if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            const ssize_t n = read(fds[i].fd, buf, sizeof(buf));
            if (n > 0) {
                if (saved[i] >= 0) {
                    write_all(saved[i], buf, static_cast<size_t>(n));
                }
                append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                close(fds[i].fd);
                fds[i].fd = -1;
                open[i] = false;
            } else if (errno != EINTR) {
                close(fds[i].fd);
                fds[i].fd = -1;
                open[i] = false;
            }
        }
    }
}

void TerminalLog::append(const char* data, size_t len) {
    if (!data || len == 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    buffer_.append(data, len);
    if (buffer_.size() <= max_bytes_) return;

    size_t drop = buffer_.size() - max_bytes_;
    // Режем по началу строки, чтобы хвост не начинался с половины строки.
    const size_t nl = buffer_.find('\n', drop);
    if (nl != std::string::npos && nl < drop + 4096) drop = nl + 1;
    buffer_.erase(0, drop);
}

std::string TerminalLog::tail(size_t max_chars) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer_.empty()) return std::string();
    size_t start = 0;
    if (max_chars > 0 && buffer_.size() > max_chars) {
        start = buffer_.size() - max_chars;
        // Не начинать с середины UTF-8-символа (continuation 10xxxxxx).
        while (start < buffer_.size() &&
               (static_cast<unsigned char>(buffer_[start]) & 0xC0) == 0x80) {
            ++start;
        }
    }
    return buffer_.substr(start);
}

void TerminalLog::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    buffer_.clear();
}

} // namespace core
} // namespace llama_gui
