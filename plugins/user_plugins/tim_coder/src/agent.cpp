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
- Как только информации достаточно — внеси изменения через edit/write и запусти проверки, затем дай итоговый ответ БЕЗ вызова инструментов.
- Не останавливайся на фразе-плане («Let me inspect…»): если нужно прочитать файл, вызови read в этом же ходе.)";
}

std::string tools_request() {
    return std::string("{\"tools\":") + build_tools_json() +
           ",\"tool_choice\":\"auto\"}";
}

// Бюджет истории запроса. Без него длинная сессия (cat/read целых файлов
// на каждом шаге) переoverflow-ит окно модели, и провайдер начинает
// отклонять запросы. Старые результаты инструментов при переполнении
// заменяются меткой: свежий контекст и парность tool_call_id сохраняются.
constexpr size_t kMaxMessageChars = 160000;
constexpr size_t kMaxToolResultChars = 12000;

void prune_old_tool_results(Json& messages) {
    if (!messages.is_array()) return;
    size_t total = messages.dump().size();
    if (total <= kMaxMessageChars) return;
    for (size_t i = 0; i < messages.size() && total > kMaxMessageChars; ++i) {
        Json& m = messages.at(i);
        if (m.get("role").as_string_or("") != "tool") continue;
        const std::string c = m.get("content").as_string_or("");
        if (c.size() <= 200) continue;
        const std::string repl = "[old tool result cleared to save context]";
        if (total >= c.size()) total -= c.size();
        total += repl.size();
        m.set("content", Json(repl));
    }
}

std::string clip_tool_result(const std::string& text) {
    if (text.size() <= kMaxToolResultChars) return text;
    return text.substr(0, kMaxToolResultChars) + "\n...[truncated]";
}

} // namespace

std::string Agent::run(const std::string& user_message, std::atomic<bool>& cancel) {
    const std::vector<Skill> skills = load_skills(cfg_.skills_dir);
    const std::string system_prompt = base_prompt() +
        "\n\nProject root: " + cfg_.root +
        "\nbash already runs in the project root; do not cd to /workspace." +
        "\n\nДолговременная память: у тебя есть инструменты memory_search и "
        "memory_index. Используй memory_search, когда пользователь ссылается "
        "на предыдущие задачи/решения/файлы из прошлых сессий, чтобы "
        "подгрузить только релевантные фрагменты, а не всю историю. "
        "memory_index переиндексирует логи сессий. " +
        "session_list покажет сохранённые сессии, session_resume загрузит " +
        "выбранную в контекст для продолжения работы, session_new начнёт " +
        "новую сессию (очистит историю). История диалога сохраняется " +
        "между запусками приложения в session_state.json." +
        skills_prompt(skills);
    const std::string full_tools = tools_request();

    if (cfg_.log) {
        cfg_.log("start: root=" + cfg_.root + ", skills=" +
                 std::to_string(skills.size()));
        cfg_.log("user_message: " + user_message);
        cfg_.log("system_prompt:\n" + system_prompt);
    }

    Json messages = cfg_.history;
    if (!messages.is_array()) messages = Json::array();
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
    int nudge_count = 0;
    bool require_tool_next = false;

    auto push_event = [&](const std::string& s) {
        if (cfg_.push_event) cfg_.push_event(s);
    };

    const int initial_limit = cfg_.max_steps > 0 ? cfg_.max_steps : 12;
    int max_steps = initial_limit;
    // Даём агенту возможность продолжить после первого лимита (одно
    // расширение), чтобы сложные задачи успели применить изменения, а не
    // останавливались на исследовании с отключёнными инструментами.
    const int hard_limit = (initial_limit * 2 < 120) ? initial_limit * 2 : 120;

    for (int step = 0; step < max_steps + 1; ++step) {
        if (cancel.load()) {
            if (cfg_.log) cfg_.log("cancelled");
            return "cancelled";
        }
        if (cfg_.log) cfg_.log("step " + std::to_string(step) +
                                " messages_chars: " +
                                std::to_string(messages.dump().size()));

        prune_old_tool_results(messages);
        std::string request_json = tools_enabled ? full_tools : std::string("{}");
        if (require_tool_next && tools_enabled) {
            // Принудительно требуем вызов инструмента после заглушки.
            request_json = std::string("{\"tools\":") + build_tools_json() +
                           ",\"tool_choice\":\"required\"}";
            require_tool_next = false;
        }
        LlmTurn turn;
        std::string streamed;
        const bool ok = llm_.run(
            system_prompt, messages.dump(), request_json, turn,
            [&](const std::string& t) { streamed += t; }, cancel);
        if (!ok) {
            if (turn.error == "cancelled" || cancel.load()) return "cancelled";
            if (cfg_.log) cfg_.log("step " + std::to_string(step) + " error: " + turn.error);
            if (cfg_.log) cfg_.log("RETURN error: " + turn.error);
            return "error: " + turn.error;
        }
        if (cfg_.on_usage) cfg_.on_usage(turn.prompt_tokens, turn.completion_tokens);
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

        // Показываем рассуждение модели (если есть) как статус, чтобы
        // пользователь видел, что агент делает, а не только финальный ответ.
        if (!turn.content.empty() && !turn.tool_calls.empty()) {
            std::string s = turn.content;
            if (s.size() > 300) s = s.substr(0, 300) + "…";
            push_event("\x01" + s);
        }

        if (cfg_.log) {
            if (!turn.content.empty()) cfg_.log("assistant content: " + turn.content);
            if (!streamed.empty() && streamed != turn.content)
                cfg_.log("streamed: " + streamed);
            if (!turn.finish_reason.empty())
                cfg_.log("finish_reason: " + turn.finish_reason);
            if (turn.tools_rejected) cfg_.log("tools_rejected: true");
        }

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

        if (turn.tool_calls.empty()) {
            // Модель иногда останавливается на фразе-плане («Let me inspect…»)
            // без реальных правок. Подталкиваем её продолжить и применить изменения.
            const bool looks_like_stub =
                last_text.find("Let me") != std::string::npos ||
                last_text.find("inspect") != std::string::npos ||
                last_text.size() < 80;
            if (looks_like_stub && nudge_count < 5 && step < max_steps) {
                ++nudge_count;
                require_tool_next = true;
                if (cfg_.log) cfg_.log("nudge: model stopped with a stub, asking to apply changes");
                Json n = Json::object();
                n.set("role", Json(std::string("user")));
                n.set("content", Json(std::string(
                    "STOP PLANNING. Your previous answer was only a plan and "
                    "changed nothing. In THIS response you MUST call at least "
                    "one tool (edit/write/bash) that modifies the project. "
                    "Do not output a plan or 'Let me...' text.")));
                messages.push_back(n);
                continue;
            }
            if (cfg_.log) cfg_.log("FINAL (no tool calls): " + last_text);
            return last_text;
        }

        // Инструменты уже выключены, а модель всё равно зовёт их — завершаемся,
        // чтобы не крутить бесконечный цикл.
        if (!tools_enabled) {
            if (cfg_.log) cfg_.log("tool_calls while tools off -> stop");
            if (cfg_.log) cfg_.log("RETURN tools_off: " + last_text);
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
        std::vector<Json> call_args;
        call_args.reserve(turn.tool_calls.size());
        std::vector<std::string> stored_args;
        stored_args.reserve(turn.tool_calls.size());
        std::vector<char> arg_valid;
        arg_valid.reserve(turn.tool_calls.size());
        for (size_t k = 0; k < turn.tool_calls.size(); ++k)
            call_ids.push_back("call_" + std::to_string(step) + "_" + std::to_string(k));

        for (size_t k = 0; k < turn.tool_calls.size(); ++k) {
            const auto& c = turn.tool_calls[k];
            // Нативные tool_calls: аргументы ДОЛЖНЫ быть валидным JSON-объектом,
            // иначе провайдер отклонит следующий запрос (400). Модель иногда
            // присылает мусор — нормализуем: невалидное -> "{}", а результат
            // инструмента сообщит об ошибке.
            Json parsed = Json::object();
            std::string perr;
            std::string args_str = c.arguments;
            bool ok = true;
            if (args_str.empty() || !Json::parse(args_str, parsed, &perr) ||
                !parsed.is_object()) {
                ok = false;
                if (cfg_.log)
                    cfg_.log("  invalid tool args for " + c.name + ": " +
                             (perr.empty() ? args_str.substr(0, 120) : perr));
                args_str = "{}";
                parsed = Json::object();
            }
            stored_args.push_back(args_str);
            call_args.push_back(parsed);
            arg_valid.push_back(ok ? 1 : 0);

            Json tc = Json::object();
            tc.set("id", Json(call_ids[k]));
            tc.set("type", Json(std::string("function")));
            Json fn = Json::object();
            fn.set("name", Json(c.name));
            fn.set("arguments", Json(args_str));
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
            if (cfg_.log) cfg_.log("  call " + c.name + " args: " + stored_args[k]);
            Json tm = Json::object();
            tm.set("role", Json(std::string("tool")));
            tm.set("tool_call_id", Json(call_ids[k]));

            if (!arg_valid[k]) {
                tm.set("content", Json("error: invalid JSON arguments"));
                messages.push_back(tm);
                if (cfg_.log) cfg_.log("  result " + c.name +
                                        " (error): invalid JSON arguments");
                push_event("\x03" + std::string("invalid JSON arguments for ") + c.name);
                continue;
            }

            ToolResult r = execute_tool(c.name, call_args[k], cfg_.root);
            if (cfg_.log)
                cfg_.log("  result " + c.name + " (" +
                         (r.is_error ? "error" : "ok") + "): " + r.text);
            tm.set("content", Json(clip_tool_result(r.text)));
            messages.push_back(tm);

            // Показываем действие и его результат в чате (а не только в логе).
            {
                std::string safe = r.text;
                if (safe.size() > 300) safe = safe.substr(0, 300) + "…";
                std::string args = stored_args[k];
                if (args.size() > 120) args = args.substr(0, 120) + "…";
                const char* prefix = r.is_error ? "\x03" : "\x02";
                std::string line = std::string(prefix) + "```text\n" +
                                   c.name + "(" + args + ") -> " + safe + "\n```";
                push_event(line);
            }
        }

        // Защита от вырожденного цикла: одна и та же пачка вызовов повторяется
        // третий раз подряд (порог 2), либо это последний шаг — финализируем.
        if (sig == last_sig) ++same_streak;
        else { same_streak = 0; last_sig = sig; }

        const bool repeated = same_streak >= 2;
        const bool at_limit = (step + 1 >= max_steps);

        if (repeated) {
            if (cfg_.log)
                cfg_.log("finalize: repeated=" + std::to_string(same_streak));
            push_event("\x01" + std::string("Повторяющиеся вызовы — завершаю и даю итоговый ответ."));
            tools_enabled = false;
            Json n = Json::object();
            n.set("role", Json(std::string("user")));
            n.set("content", Json(std::string(
                "Достаточно данных. Дай окончательный ответ пользователю. "
                "Не вызывай инструменты.")));
            messages.push_back(n);
        } else if (at_limit && max_steps < hard_limit) {
            int new_limit = max_steps + initial_limit;
            if (new_limit > hard_limit) new_limit = hard_limit;
            if (cfg_.log)
                cfg_.log("extending step limit: " + std::to_string(max_steps) +
                         " -> " + std::to_string(new_limit));
            push_event("\x01" + std::string("Расширяю лимит шагов: ") +
                       std::to_string(max_steps) + " -> " +
                       std::to_string(new_limit));
            max_steps = new_limit;
        } else if (at_limit) {
            if (cfg_.log)
                cfg_.log("finalize: hard limit reached (" +
                         std::to_string(hard_limit) + ")");
            tools_enabled = false;
            Json n = Json::object();
            n.set("role", Json(std::string("user")));
            n.set("content", Json(std::string(
                "Достаточно данных. Дай окончательный ответ пользователю. "
                "Не вызывай инструменты.")));
            messages.push_back(n);
        }
    }

    if (!last_text.empty()) {
        if (cfg_.log) cfg_.log("FINAL (max steps tail): " + last_text);
        return last_text;
    }
    if (cfg_.log) cfg_.log("RETURN max_steps_reached");
    return "error: max steps reached (" + std::to_string(max_steps) + ")";
}

} // namespace tim
