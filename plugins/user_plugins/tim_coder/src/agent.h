// agent.h — агент-цикл tim_coder: LLM ↔ инструменты до финального ответа.
#pragma once

#include "json.h"
#include "llm.h"

#include <atomic>
#include <functional>
#include <string>

namespace tim {

struct AgentConfig {
    std::string root;       // корень проекта
    std::string skills_dir; // каталог markdown-навыков
    int max_steps = 30;     // предохранитель от бесконечного цикла
    Json history = Json::array(); // история предыдущих ходов (для памяти в рамках сессии)
    // Разбирать ТЕКСТОВЫЕ вызовы инструментов (fallback для моделей без
    // нативных tool_calls). По умолчанию ВЫКЛ — нативный путь основной.
    bool textual_tool_calls = true;
    // Диагностический лог (через api->log хоста). Пусто — не логировать.
    std::function<void(const std::string&)> log;
    // Отправка события в чат (строка с управляющим байтом в начале:
    // \\x01 статус, \\x02 инструмент, \\x03 ошибка). Пусто — не отправлять.
    std::function<void(const std::string&)> push_event;
    // Учёт использования токенов (prompt, completion).
    std::function<void(long long, long long)> on_usage;
};

class Agent {
public:
    Agent(LlamaPluginHost* host, const LlamaHostApi* api, AgentConfig cfg)
        : host_(host), api_(api), llm_(host, api), cfg_(std::move(cfg)) {}

    // Прогоняет сообщение пользователя до конца. Возвращает финальный текст
    // или сообщение об ошибке (начинается с "error: " / "cancelled").
    std::string run(const std::string& user_message, std::atomic<bool>& cancel);

private:
    LlamaPluginHost* host_;
    const LlamaHostApi* api_;
    Llm llm_;
    AgentConfig cfg_;
};

} // namespace tim