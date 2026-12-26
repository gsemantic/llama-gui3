// agent.h — общий цикл агента: LLM ↔ инструменты до финального ответа.
//
// Один исходник на все плагины (namespace AGENT_NS). Всё, что зависит от
// плагина или режима, приходит через AgentHooks: промпт, набор инструментов,
// их выполнение и права. Сам цикл ничего не знает о tim_coder или news.
#pragma once

#include "compaction.h"
#include "json.h"
#include "llm.h"
#include "skills.h"
#include "tools_base.h"

#include <atomic>
#include <functional>
#include <string>

namespace AGENT_NS {

// Хуки режима. Пустой хук означает «в этом режиме возможности нет»:
// цикл деградирует (нет инструментов, нет промпта), а не падает.
struct AgentHooks {
    // Полный системный промпт режима. skills уже загружены из skills_dir.
    std::function<std::string(const std::string& root,
                              const std::vector<Skill>& skills)>
        build_system_prompt;
    // JSON запроса инструментов: {"tools":[...],"tool_choice":...}.
    // profile — из AgentConfig::tool_profile; required — требовать вызов.
    std::function<std::string(const std::string& profile, bool required)>
        build_tools_request;
    // Выполнить инструмент режима. root — корень проекта агента.
    std::function<ToolResult(const std::string& name, const Json& args,
                             const std::string& root)>
        execute_tool;
    // Безопасно ли выполнять инструмент параллельно с другими (только чтение).
    std::function<bool(const std::string& name)> is_read_only;
    // Инструмент переключил сессию/проект: цикл завершает текущий ход.
    std::function<bool(const std::string& name)> is_session_tool;
    // Пользователь нажал Стоп. По умолчанию — cancel, переданный в run().
    std::function<bool()> is_cancelled;
};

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
    // Параметры сэмплирования пресета (<=0/пусто — не менять).
    double temperature = -1.0;
    std::string reasoning;   // off/low/medium/high; пусто — дефолт модели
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
    // нативных tool_calls). По умолчанию ВКЛ.
    bool textual_tool_calls = true;

    // Всё плагинное: промпт, инструменты, их выполнение и права.
    AgentHooks hooks;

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

// Общие куски системного промпта: текущая дата и инструкции проекта
// (AGENTS.md или CLAUDE.md из корня). Режим составляет свой текст сам, но
// эти два куска одинаковы для всех и живут в ядре.
std::string prompt_today_stamp();
std::string prompt_project_instructions(const std::string& root);

} // namespace AGENT_NS
