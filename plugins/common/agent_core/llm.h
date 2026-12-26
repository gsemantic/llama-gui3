// llm.h — потоковый доступ к LLM через C-ABI хоста (llm_chat_stream).
//
// Самодостаточно: знает только plugin_api.h. Разбирает нативные tool_calls
// из дельт и отдаёт накопленный ход.
#pragma once

#include "agent_ns.h"

#include "json.h"
#include "plugins/plugin_api.h"

#include <atomic>
#include <functional>
#include <string>
#include <vector>

namespace AGENT_NS {

// Обрыв ответа по лимиту токенов: текст нужно продолжить, а не считать
// итоговым. Провайдеры пишут по-разному ("length" у OpenAI-совместимых,
// "max_tokens" у части локальных).
inline bool finish_reason_truncated(const std::string& reason) {
    return reason == "length" || reason == "max_tokens";
}

// Склейка продолжений: если модель повторила хвост уже написанного в начале
// продолжения, не дублируем его. Без общего префикса просто дописываем.
inline std::string merge_continuation(const std::string& base,
                                     const std::string& add) {
    if (base.empty()) return add;
    if (add.empty()) return base;
    const size_t max = base.size() < add.size() ? base.size() : add.size();
    for (size_t n = max; n > 0; --n) {
        if (base.compare(base.size() - n, n, add, 0, n) == 0)
            return base + add.substr(n);
    }
    return base + add;
}

// Транзиентная ошибка провайдера: тот же запрос имеет смысл повторить.
// Отказы по авторизации/валидности/возможностям не повторяем.
inline bool is_retryable_llm_error(const std::string& error) {
    if (error.empty()) return false;
    const char* const fatal[] = {"401", "403", "invalid", "no provider",
                                "too old", "cancelled", "rejected"};
    for (const char* f : fatal) {
        if (error.find(f) != std::string::npos) return false;
    }
    const char* const transient[] = {"429", "rate", "timeout", "timed out",
                                     "connection", "502", "503", "504",
                                     "overloaded", "empty", "stream"};
    for (const char* t : transient) {
        if (error.find(t) != std::string::npos) return true;
    }
    return false;
}

// Похоже ли, что ответ оборван, хотя провайдер прислал finish_reason=stop:
// незакрытый ``` блок или несбалансированные скобки в прозе (не в коде).
// Нужно, чтобы модель не отдавала половину фразы как итог.
inline bool looks_incomplete_answer(const std::string& text) {
    if (text.size() < 200) return false;
    bool in_code = false;
    int round = 0, square = 0, curly = 0;
    size_t pos = 0;
    for (;;) {
        const size_t fence = text.find("```", pos);
        const std::string seg =
            text.substr(pos, fence == std::string::npos ? std::string::npos
                                                       : fence - pos);
        if (!in_code) {
            for (char c : seg) {
                if (c == '(') ++round;
                else if (c == ')') --round;
                else if (c == '[') ++square;
                else if (c == ']') --square;
                else if (c == '{') ++curly;
                else if (c == '}') --curly;
            }
        }
        if (fence == std::string::npos) break;
        in_code = !in_code;
        pos = fence + 3;
    }
    if (in_code) return true;  // блок кода не закрыт
    return round > 0 || square > 0 || curly > 0;
}

// Сообщение пользователя: строка или OpenAI-массив частей с вложениями
// (изображения из on_message_ex).
inline Json make_user_message(const std::string& text,
                              const std::string& attachments_json) {
    Json m = Json::object();
    m.set("role", Json(std::string("user")));
    Json att;
    std::string err;
    if (!attachments_json.empty() &&
        Json::parse(attachments_json, att, &err) && att.is_array() &&
        att.size() > 0) {
        Json parts = Json::array();
        Json t = Json::object();
        t.set("type", Json(std::string("text")));
        t.set("text", Json(text));
        parts.push_back(t);
        for (size_t i = 0; i < att.size(); ++i) parts.push_back(att.at(i));
        m.set("content", parts);
    } else {
        m.set("content", Json(text));
    }
    return m;
}

// Вложения (base64) одноразовые: в сохраняемой истории оставляем только
// текст, иначе session_state.json растёт на мегабайты.
inline Json strip_message_attachments(const Json& messages) {
    if (!messages.is_array()) return messages;
    Json out = Json::array();
    for (size_t i = 0; i < messages.size(); ++i) {
        Json m = messages.at(i);
        const Json& content = m.get("content");
        if (content.is_array()) {
            std::string text;
            for (size_t k = 0; k < content.size(); ++k) {
                const Json& part = content.at(k);
                if (part.get("type").as_string_or("") != "text") continue;
                const std::string t = part.get("text").as_string_or("");
                if (t.empty()) continue;
                if (!text.empty()) text += "\n";
                text += t;
            }
            if (!text.empty()) text += "\n[attached image omitted from history]";
            m.set("content", Json(text));
        }
        out.push_back(m);
    }
    return out;
}

// История могла быть записана старой версией плагина: content иногда
// оказывался не строкой (например, true для tool-результата). Хост
// принимает только строку, массив частей или null, поэтому нормализуем
// при загрузке, а не теряем весь диалог из-за одного сообщения.
inline Json sanitize_history_content(const Json& messages) {
    if (!messages.is_array()) return messages;
    Json out = Json::array();
    for (size_t i = 0; i < messages.size(); ++i) {
        Json m = messages.at(i);
        if (m.is_object() && m.has("content")) {
            const Json& content = m.get("content");
            if (!content.is_string() && !content.is_array() && !content.is_null()) {
                m.set("content", Json(content.dump()));
            }
        }
        out.push_back(m);
    }
    return out;
}

struct ToolCall {
    std::string id;
    std::string name;
    std::string arguments;  // сырой JSON-фрагмент (аргументы)
};

struct LlmTurn {
    bool ok = false;
    std::string content;
    std::string reasoning;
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

} // namespace AGENT_NS