#pragma once
/*
 * agent.h — минимальный агент-кодер.
 *
 * Один модуль, без доменов. Работает ТОЛЬКО через нативные инструменты:
 * объявляет tools в request_json, получает вызовы через on_tool_delta,
 * исполняет их и повторяет цикл, пока модель не ответит без вызовов.
 */
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct LlamaPluginHost;
struct LlamaHostApi;

namespace coder {

struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments;
};

struct Msg {
    std::string role; // "user" | "assistant" | "tool"
    std::string content;
    std::string tool_call_id; // для role="tool"
    std::vector<ToolCall> tool_calls; // для role="assistant"
};

class Agent {
public:
    Agent() = default;
    ~Agent();

    void start(LlamaPluginHost* host, const LlamaHostApi* api);
    void submit(const std::string& message);
    void request_stop();
    bool is_busy() const;

private:
    void worker();
    bool run_task(const std::string& message);
    std::string build_messages_json() const;
    std::string build_request_json() const;
    void push_chat(const std::string& text);

    LlamaPluginHost* host_ = nullptr;
    const LlamaHostApi* api_ = nullptr;

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::vector<std::string> queue_;
    std::vector<Msg> history_;
    bool stop_ = false;
    bool running_ = false;
    std::thread thread_;

    std::atomic<bool> cancel_requested_{false};
    void* stream_handle_ = nullptr; // == user_data стрима, ключ отмены
    std::mutex handle_mtx_;
};

} // namespace coder