// agent.h — агент-цикл tim_coder: LLM ↔ инструменты до финального ответа.
#pragma once

#include "llm.h"

#include <atomic>
#include <functional>
#include <string>

namespace tim {

struct AgentConfig {
    std::string root;       // корень проекта
    std::string skills_dir; // каталог markdown-навыков
    int max_steps = 12;     // предохранитель от бесконечного цикла
    // Разбирать ТЕКСТОВЫЕ вызовы инструментов (fallback для моделей без
    // нативных tool_calls). По умолчанию ВЫКЛ — нативный путь основной.
    bool textual_tool_calls = false;
    // Диагностический лог (через api->log хоста). Пусто — не логировать.
    std::function<void(const std::string&)> log;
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