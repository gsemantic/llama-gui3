// llm.cpp — реализация потокового доступа к LLM.
#include "llm.h"
#include "json.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <map>
#include <mutex>

namespace AGENT_NS {

namespace {

struct Ctx {
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;

    bool ok = false;
    std::string content;
    std::string reasoning;
    std::string finish_reason;
    std::string error;
    bool tools_rejected = false;

    long long prompt_tokens = 0;
    long long completion_tokens = 0;

    std::map<std::string, ToolCall> calls;
    std::vector<std::string> order;

    std::function<void(const std::string&)> on_text;
};

void on_delta_trampoline(void* ud, const char* text, int kind) {
    auto* c = static_cast<Ctx*>(ud);
    if (!text) return;
    std::string t(text);
    if (t.empty()) return;
    if (kind == 0) {
        {
            std::lock_guard<std::mutex> lk(c->mtx);
            c->content += t;
        }
        if (c->on_text) c->on_text(t);
    } else if (kind == 1) {
        {
            std::lock_guard<std::mutex> lk(c->mtx);
            c->reasoning += t;
        }
    }
}

void on_tool_trampoline(void* ud, const char* call_id, const char* tool_name,
                        const char* fragment) {
    auto* c = static_cast<Ctx*>(ud);
    std::string id = call_id ? call_id : "";
    if (id.empty()) id = "call_" + std::to_string(c->order.size());
    std::lock_guard<std::mutex> lk(c->mtx);
    auto it = c->calls.find(id);
    if (it == c->calls.end()) {
        it = c->calls.emplace(id, ToolCall{id, "", ""}).first;
        c->order.push_back(id);
    }
    if (tool_name && *tool_name) it->second.name = tool_name;
    if (fragment && *fragment) it->second.arguments += fragment;
}

void on_done_trampoline(void* ud, const char* result_json) {
    auto* c = static_cast<Ctx*>(ud);
    std::string rj = result_json ? result_json : "";

    // Держим мьютекс на всём теле: дельты текста могут идти из другого
    // потока, а content ниже читается без отдельной блокировки.
    std::lock_guard<std::mutex> lk(c->mtx);
    Json j;
    std::string perr;
    if (Json::parse(rj, j, &perr)) {
        c->ok = j.get("ok").as_int(0) == 1;
        c->finish_reason = json_string(j, "finish_reason");
        c->error = json_string(j, "error");
        // tools_rejected приходит ЧИСЛОМ (0/1); ключ мог и отсутствовать.
        c->tools_rejected = j.has("tools_rejected") && j.get("tools_rejected").as_int(0) == 1;
        c->prompt_tokens = j.get("prompt_tokens").as_int(0);
        c->completion_tokens = j.get("completion_tokens").as_int(0);
        // Если дельт текста не было, берём content из результата.
        if (c->content.empty() && j.get("content").is_string())
            c->content = j.get("content").as_string();
    } else {
        c->ok = false;
        c->error = "bad result_json: " + perr;
    }
    c->done = true;
    c->cv.notify_all();
}

} // namespace

bool Llm::available() const {
    if (!api_) return false;
    return api_->size >= offsetof(LlamaHostApi, llm_chat_stream) +
                               sizeof(api_->llm_chat_stream);
}

bool Llm::run(const std::string& system_prompt,
              const std::string& messages_json,
              const std::string& request_json,
              LlmTurn& out,
              const std::function<void(const std::string&)>& on_text,
              std::atomic<bool>& cancel) {
    out = LlmTurn{};
    if (!available()) {
        out.error = "host too old: llm_chat_stream unavailable";
        return false;
    }
    if (api_ && api_->llm_is_connected && !api_->llm_is_connected(host_)) {
        out.error = "no provider: local server down and no cloud key";
        return false;
    }

    Ctx c;
    c.on_text = on_text;

    const int started = api_->llm_chat_stream(
        host_, system_prompt.c_str(), messages_json.c_str(), request_json.c_str(),
        &c, on_delta_trampoline, on_tool_trampoline, on_done_trampoline);
    if (!started) {
        out.error = "llm_chat_stream rejected the request";
        return false;
    }

    // Ждём on_done, периодически проверяя отмену.
    {
        std::unique_lock<std::mutex> lk(c.mtx);
        while (!c.done) {
            if (cancel.load()) {
                lk.unlock();
                if (api_->llm_chat_cancel) api_->llm_chat_cancel(host_, &c);
                lk.lock();
                if (c.done) break;
                // Дадим хосту закрыть поток, но не зависнем навсегда.
                if (c.cv.wait_for(lk, std::chrono::seconds(5),
                                  [&] { return c.done; }))
                    break;
                out.error = "cancelled";
                return false;
            }
            if (c.cv.wait_for(lk, std::chrono::milliseconds(100),
                              [&] { return c.done; }))
                break;
        }
    }

    out.ok = c.ok;
    out.content = c.content;
    out.reasoning = c.reasoning;
    out.finish_reason = c.finish_reason;
    out.error = c.error;
    out.tools_rejected = c.tools_rejected;
    out.prompt_tokens = c.prompt_tokens;
    out.completion_tokens = c.completion_tokens;
    out.tool_calls.reserve(c.order.size());
    for (const auto& id : c.order) out.tool_calls.push_back(c.calls[id]);
    return out.ok;
}

} // namespace AGENT_NS