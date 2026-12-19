// agent.h — агент-цикл tim_coder: LLM ↔ инструменты до финального ответа.
#pragma once

#include "compaction.h"
#include "json.h"
#include "llm.h"

#include <atomic>
#include <functional>
#include <string>

namespace tim {

struct AgentConfig {
    std::string root;       // корень проекта
    std::string skills_dir; // каталог markdown-навыков
    // full|index|off: тела навыков в промпте, только индекс или выкл.
    std::string skills_mode = "full";
    // full|code|minimal: какие инструменты объявлять модели (экономия
    // схемного промпта на маленьких задачах).
    std::string tool_profile = "full";
    int max_steps = 30;     // предохранитель от бесконечного цикла
    // Роль/имя модели для маршрутизации хоста (request_json.model).
    // Пусто — модель сессии.
    std::string model_role;
    // Роль для ПОВТОРА упавшего шага. Пусто — без эскалации.
    std::string escalation_role;
    Json history = Json::array(); // история предыдущих ходов (для памяти в рамках сессии)
    // Если задан — после прогона сюда кладётся фактическая история с учётом
    // сжатия (сводка + хвост). Без этого плагин сохранял бы исходную
    // историю, и сжатие пришлось бы повторять на каждом ходе.
    Json* history_out = nullptr;

    // Сжатие контекста. context_window/max_output берутся из
    // host_model_current; 0 — хост не сообщил, тогда работает запасной
    // порог по символам.
    long long context_window = 0;
    long long max_output_tokens = 0;
    bool compact_enabled = true;
    double compact_threshold = 0.75;
    int compact_keep_turns = 4;
    // Разбирать ТЕКСТОВЫЕ вызовы инструментов (fallback для моделей без
    // нативных tool_calls). По умолчанию ВЫКЛ — нативный путь основной.
    bool textual_tool_calls = true;
    // Политика RAG: free|paid|off (см. rag_policy.h). Влияет только на
    // подсказку агенту, не на сам индекс. Неизвестность = paid.
    std::string rag_policy = "paid";
    // Диагностический лог (через api->log хоста). Пусто — не логировать.
    std::function<void(const std::string&)> log;
    // Отправка события в чат (строка с управляющим байтом в начале:
    // \\x01 статус, \\x02 инструмент, \\x03 ошибка). Пусто — не отправлять.
    std::function<void(const std::string&)> push_event;
    // Учёт использования токенов (prompt, completion).
    std::function<void(long long, long long)> on_usage;
    // Результат сжатия — для вкладки Metrics (до/после, архив, число
    // сообщений).
    std::function<void(const CompactStats&)> on_compaction;
};

class Agent {
public:
    Agent(LlamaPluginHost* host, const LlamaHostApi* api, AgentConfig cfg)
        : host_(host), api_(api), llm_(host, api), cfg_(std::move(cfg)) {}

    // Прогоняет сообщение пользователя до конца. Возвращает финальный текст
    // или сообщение об ошибке (начинается с "error: " / "cancelled").
    std::string run(const std::string& user_message, std::atomic<bool>& cancel,
                    const std::string& attachments_json = std::string("[]"));

private:
    LlamaPluginHost* host_;
    const LlamaHostApi* api_;
    Llm llm_;
    AgentConfig cfg_;
};

} // namespace tim