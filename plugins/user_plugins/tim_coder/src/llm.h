// llm.h — потоковый доступ к LLM через C-ABI хоста (llm_chat_stream).
//
// Самодостаточно: знает только plugin_api.h. Разбирает нативные tool_calls
// из дельт и отдаёт накопленный ход.
#pragma once

#include "plugins/plugin_api.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace tim {

struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments;  // сырой JSON-фрагмент (аргументы)
};

struct LlmTurn {
    bool ok = false;
    std::string content;
    std::string finish_reason;
    std::string error;
    bool tools_rejected = false;
    long long prompt_tokens = 0;
    long long completion_tokens = 0;
    std::vector<ToolCall> tool_calls;
};

class Llm {
public:
    Llm(LlamaPluginHost* host, const LlamaHostApi* api) : host_(host), api_(api) {}

    // Есть ли в хосте стриминговый путь (он же несёт нативные tools).
    bool available() const;

    // Один ход. on_text зовётся на каждый кусок текста (kind=0).
    // cancel: если станет true — ход прерывается через llm_chat_cancel.
    // Возвращает false при отказе (out.error заполнен).
    bool run(const std::string& system_prompt,
             const std::string& messages_json,
             const std::string& request_json,
             LlmTurn& out,
             const std::function<void(const std::string&)>& on_text,
             std::atomic<bool>& cancel);

private:
    LlamaPluginHost* host_;
    const LlamaHostApi* api_;
};

} // namespace tim