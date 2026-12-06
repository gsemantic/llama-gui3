// agent.cpp — реализация агент-цикла.
#include "agent.h"
#include "json.h"
#include "skills.h"
#include "toolcall_text.h"
#include "tools.h"

namespace tim {

namespace {

std::string base_prompt() {
    return R"(Ты — tim_coder, минимальный AI-кодер, работающий в терминале проекта.
Ты решаешь задачи по коду: читаешь, правишь, запускаешь команды и ищешь по проекту.

Правила:
- Отвечай кратко и по делу.
- Чтобы узнать факт о проекте — используй инструменты (read/grep/glob/list), а не догадки.
- Правки вноси через edit/write; перед правкой прочитай файл.
- Команды запускай через bash.
- Не выдумывай содержимое файлов: сначала прочитай.
- Не повторяй один и тот же вызов инструмента, если он уже дал ответ.
- Как только информации достаточно — дай итоговый ответ БЕЗ вызова инструментов.)";
}

std::string tools_request() {
    return std::string("{\"tools\":") + build_tools_json() +
           ",\"tool_choice\":\"auto\"}";
}

} // namespace

std::string Agent::run(const std::string& user_message, std::atomic<bool>& cancel) {
    const std::vector<Skill> skills = load_skills(cfg_.skills_dir);
    const std::string system_prompt = base_prompt() + skills_prompt(skills);
    const std::string full_tools = tools_request();

    if (cfg_.log)
        cfg_.log("start: root=" + cfg_.root + ", skills=" +
                 std::to_string(skills.size()));

    Json messages = Json::array();
    {
        Json u = Json::object();
        u.set("role", Json(std::string("user")));
        u.set("content", Json(user_message));
        messages.push_back(u);
    }

    bool tools_enabled = true;
    std::string last_text;
    std::string last_sig;
    int same_streak = 0;

    for (int step = 0; step < cfg_.max_steps + 1; ++step) {
        if (cancel.load()) return "cancelled";

        const std::string request_json = tools_enabled ? full_tools : std::string("{}");
        LlmTurn turn;
        std::string streamed;
        const bool ok = llm_.run(
            system_prompt, messages.dump(), request_json, turn,
            [&](const std::string& t) { streamed += t; }, cancel);
        if (!ok) {
            if (turn.error == "cancelled" || cancel.load()) return "cancelled";
            if (cfg_.log) cfg_.log("step " + std::to_string(step) + " error: " + turn.error);
            return "error: " + turn.error;
        }
        // Если нативных вызовов нет, но модель написала вызов ТЕКСТОМ
        // (некоторые провайдеры/модели так делают) — разбираем и выполняем.
        // По умолчанию ВЫКЛЮЧЕНО: нативный путь основной. Включается
        // настройкой tim_coder.textual_tool_calls=1 или env
        // TIM_CODER_TEXTUAL_TOOL_CALLS=1.
        if (cfg_.textual_tool_calls && turn.tool_calls.empty()) {
            const std::string raw = !turn.content.empty() ? turn.content : streamed;
            if (raw.find("<tool_call") != std::string::npos ||
                raw.find("<function=") != std::string::npos) {
                std::vector<ToolCall> textual = parse_textual_tool_calls(raw);
                if (!textual.empty()) {
                    turn.tool_calls = std::move(textual);
                    turn.content = strip_tool_call_blocks(raw);
                    if (cfg_.log)
                        cfg_.log("parsed textual tool_calls=" +
                                 std::to_string(turn.tool_calls.size()));
                }
            }
        }

        // Fallback выключен, а модель всё равно написала вызов текстом —
        // не показываем сырую разметку, а даём понятную подсказку.
        if (!cfg_.textual_tool_calls && turn.tool_calls.empty()) {
            const std::string raw = !turn.content.empty() ? turn.content : streamed;
            if (raw.find("<tool_call") != std::string::npos ||
                raw.find("<function=") != std::string::npos) {
                turn.content =
                    "Модель вернула вызов инструмента в текстовом формате, "
                    "но текстовый fallback выключен. Включите его настройкой "
                    "tim_coder.textual_tool_calls=1 (или env "
                    "TIM_CODER_TEXTUAL_TOOL_CALLS=1) либо выберите модель с "
                    "надёжными нативными tool calls.";
                if (cfg_.log)
                    cfg_.log("textual tool call ignored (fallback disabled)");
            }
        }

        if (!turn.content.empty()) last_text = turn.content;
        else if (!streamed.empty() && turn.tool_calls.empty()) last_text = streamed;

        if (cfg_.log)
            cfg_.log("step " + std::to_string(step) +
                     ": tools_enabled=" + (tools_enabled ? "1" : "0") +
                     ", tool_calls=" + std::to_string(turn.tool_calls.size()) +
                     ", content=" + std::to_string(last_text.size()) +
                     ", tools_rejected=" + (turn.tools_rejected ? "1" : "0"));

        // Провайдер отказал в tools — дальше идём без них (текстовый режим).
        if (turn.tools_rejected) {
            tools_enabled = false;
            if (cfg_.log) cfg_.log("provider reported tools_rejected -> tools off");
        }

        if (turn.tool_calls.empty()) return last_text;

        // Инструменты уже выключены, а модель всё равно зовёт их — завершаемся,
        // чтобы не крутить бесконечный цикл.
        if (!tools_enabled) {
            if (cfg_.log) cfg_.log("tool_calls while tools off -> stop");
            return last_text.empty()
                       ? "Модель не приняла вызов инструментов. Выберите модель с "
                         "поддержкой нативных tool calls (например, облачную через "
                         "kilo gateway)."
                       : last_text;
        }

        // Ассистентский ход с нативными вызовами.
        Json am = Json::object();
        am.set("role", Json(std::string("assistant")));
        am.set("content", Json(turn.content));
        Json tcs = Json::array();
        std::string sig;
        // Уникальные tool_call ids на весь диалог.
        //
        // Хост синтезирует id вызовов из index (call_0, call_1, …) заново на
        // КАЖДОМ ходу и не отдаёт исходный id провайдера. Без переименования
        // в истории появляются повторяющиеся tool_call_id, и провайдер может
        // сопоставить результат не с тем вызовом (модель начинает повторять
        // один и тот же инструмент). Шаг в id делает их уникальными.
        std::vector<std::string> call_ids;
        call_ids.reserve(turn.tool_calls.size());
        for (size_t k = 0; k < turn.tool_calls.size(); ++k)
            call_ids.push_back("call_" + std::to_string(step) + "_" + std::to_string(k));

        for (size_t k = 0; k < turn.tool_calls.size(); ++k) {
            const auto& c = turn.tool_calls[k];
            Json tc = Json::object();
            tc.set("id", Json(call_ids[k]));
            tc.set("type", Json(std::string("function")));
            Json fn = Json::object();
            fn.set("name", Json(c.name));
            fn.set("arguments", Json(c.arguments));
            tc.set("function", fn);
            tcs.push_back(tc);

            sig += c.name;
            sig += '\x1f';
            sig += c.arguments;
            sig += '\x1e';
        }
        am.set("tool_calls", tcs);
        messages.push_back(am);

        // Выполняем инструменты и кладём результаты.
        for (size_t k = 0; k < turn.tool_calls.size(); ++k) {
            const auto& c = turn.tool_calls[k];
            if (cfg_.log) cfg_.log("  call " + c.name + " " + c.arguments.substr(0, 120));
            Json tm = Json::object();
            tm.set("role", Json(std::string("tool")));
            tm.set("tool_call_id", Json(call_ids[k]));

            Json args = Json::object();
            std::string perr;
            if (!c.arguments.empty() &&
                !Json::parse(c.arguments, args, &perr)) {
                tm.set("content", Json("error: invalid JSON arguments: " + perr));
                messages.push_back(tm);
                continue;
            }
            ToolResult r = execute_tool(c.name, args, cfg_.root);
            tm.set("content", Json(r.text));
            messages.push_back(tm);
        }

        // Защита от вырожденного цикла: одна и та же пачка вызовов повторяется
        // третий раз подряд (порог 2), либо это последний шаг — финализируем.
        if (sig == last_sig) ++same_streak;
        else { same_streak = 0; last_sig = sig; }

        if (same_streak >= 2 || step + 1 >= cfg_.max_steps) {
            if (cfg_.log)
                cfg_.log("finalize: repeated=" + std::to_string(same_streak) +
                         ", last_step=" + (step + 1 >= cfg_.max_steps ? "1" : "0"));
            tools_enabled = false;
            Json n = Json::object();
            n.set("role", Json(std::string("user")));
            n.set("content", Json(std::string(
                "Достаточно данных. Дай окончательный ответ пользователю. "
                "Не вызывай инструменты.")));
            messages.push_back(n);
        }
    }

    if (!last_text.empty()) return last_text;
    return "error: max steps reached (" + std::to_string(cfg_.max_steps) + ")";
}

} // namespace tim
