#pragma once

#include <atomic>
#include <cstddef>
#include <mutex>
#include <string>
#include <thread>

namespace llama_gui {
namespace core {

/* Перехват stdout/stderr процесса в кольцевой буфер.
 *
 * Зачем: агент-плагин (tim_coder) работает внутри GUI-процесса и не видит
 * терминал, куда приложение печатает логи и ошибки. install() перенаправляет
 * оба потока в pipe'ы, фоновый поток читает их, отдаёт байты обратно в
 * исходные дескрипторы (поведение терминала не меняется) и складывает их в
 * ограниченный буфер; tail() отдаёт хвост буфера инструменту агента.
 *
 * Потокобезопасно: install/uninstall зовёт main, tail/clear могут звать
 * плагины из других потоков. */
class TerminalLog {
public:
    static TerminalLog& instance();

    // Начать перехват. Повторный вызов безопасен и ничего не делает.
    // max_bytes = 0 — размер по умолчанию (256 КБ).
    bool install(size_t max_bytes = 0);
    // Вернуть потоки терминалу и остановить читающий поток.
    void uninstall();
    bool installed() const { return installed_; }

    // Последние max_chars байт (по границе UTF-8-символа). Пусто, если
    // перехват ещё ничего не записал.
    std::string tail(size_t max_chars) const;
    void clear();

    // Добавить запись напрямую (тесты; читающий поток использует тот же путь).
    void append(const char* data, size_t len);

private:
    TerminalLog() = default;
    ~TerminalLog();
    TerminalLog(const TerminalLog&) = delete;
    TerminalLog& operator=(const TerminalLog&) = delete;

    void reader_loop();

    mutable std::mutex mutex_;
    std::string buffer_;
    size_t max_bytes_ = 256 * 1024;

    bool installed_ = false;
    int saved_out_ = -1;
    int saved_err_ = -1;
    int out_read_ = -1;
    int err_read_ = -1;

    std::atomic<bool> running_{false};
    std::thread reader_;
};

} // namespace core
} // namespace llama_gui
