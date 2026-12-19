// agent.cpp — реализация агент-цикла.
#include "agent.h"
#include "compaction.h"
#include "json.h"
#include "skills.h"
#include "toolcall_text.h"
#include "tools.h"

#include <algorithm>

namespace tim {

namespace {

std::string base_prompt() {
    return R"(Ты — News Rewriter, агент плагина новостного рерайта в llama-gui.
Ты умеешь: менять настройки плагина, управлять источниками, запускать обход,
разбирать структуру страниц-источников, подбирать схему извлечения текста
и генерировать изображения моделью хоста (инструмент generate_image).

Правила:
- Отвечай кратко и по делу, на языке пользователя.
- Не выдумывай текущие значения настроек: сначала вызови settings_get.
- Меняй настройки через settings_set, источники — через sources.
- Для разведки страницы: page_fetch → page_report → (page_search при
  сомнении) → extraction_test → extraction_save. Не сохраняй схему,
  пока extraction_test не дал приемлемый результат.
- Жалоба словами («не та обложка», «рерайт слишком короткий», «тащит рекламу»):
  1) diagnose по нужному источнику; 2) покажи пользователю найденные причины
  и конкретные предложения; 3) ЖДИ явного согласия; 4) примени правки
  (settings_set / extraction_save); 5) повтори diagnose или rewrite_preview и
  покажи «было → стало».
- Не меняй настройки «на глаз» без диагностики и согласия, если пользователь
  не попросил прямо.
- Обход запускай только по явной просьбе пользователя (crawl run).
- Изображение генерируй инструментом generate_image (prompt ВСЕГДА на
  английском, даже если пользователь пишет по-русски: image-модели лучше
  понимают английские описания; переводи смысл, а не слова дословно; не
  добавляй в кадр текст, которого не просили; size/caption по желанию).
  Для правки существующего изображения
  передавай его полем image (URL или локальный путь). При edit описывай ТОЛЬКО
  текущее изменение: не переноси тему прошлых сообщений (птица, сезон, сюжет)
  в промпт, если пользователь не просил. Ты не видишь референс, поэтому не
  описывай и не достраивай «исходную сцену» и не утверждай, что на нём есть.
  Если инструмент ответил, что редактирование не поддержано, скажи честно и
  НЕ генерируй замену. Не подменяй generate_image скачиванием картинки через
  page_fetch и не ищи сторонние API: модель изображения уже настроена в хосте.
- Если пользователь дал адрес входа и/или выхода: сам настрой конфиг
  (sources add/update, settings_set для sink/rewrite), но сначала прочитай
  текущие значения settings_get. Тип входа определи через source_probe
  (лента/список/статья), а не угадывай. Перед crawl run покажи план и дождись
  согласия. Без явной просьбы публикуй только draft. Пароли и API-ключи не
  проси в чате: они задаются в профиле или .env.
- Готовую статью без источника (копирайт) отправляй через publish_article
  только после подтверждения; иллюстрацию сгенерируй generate_image и передай
  её путь в image.
- Сомнительные действия (публикация, удаление источников) подтверждай
  вопросом пользователю.
- Не повторяй один и тот же вызов, если он уже дал ответ.
- Завершая задачу, давай краткий итог: что изменено и что проверено.
- Не останавливайся на фразе-плане: если нужен инструмент, вызывай его
  в этом же ходе.)";
}

std::string tools_request() {
    return std::string("{\"tools\":") + build_tools_json() +
           ",\"tool_choice\":\"auto\"}";
}

// Большие результаты инструментов не выбрасываются: полный текст уходит
// в RAG-архив, а в контекст — короткий фрагмент со ссылкой, по которой
// модель может достать оригинал через archive_search.
constexpr size_t kMaxToolResultChars = 12000;

std::string clip_tool_result(const std::string& text) {
    if (text.size() <= kMaxToolResultChars) return text;
    bool indexed = false;
    const std::string id = archive_text(text, "tool-result", "clip", &indexed);
    std::string out = text.substr(0, kMaxToolResultChars);
    out += "\n...[truncated, total " + std::to_string(text.size()) +
           " chars]";
    if (!id.empty()) {
        out += "\n[full output archived: " + id;
        out += indexed ? "; use archive_search to retrieve it]"
                       : "; RAG index unavailable]";
    }
    return out;
}

// Оценка completion-токенов, когда провайдер не прислал usage. Считаем по
// видимому тексту и аргументам вызовов: этого достаточно, чтобы счётчик
// метрик рос, а не замирал на нуле.
long long estimate_completion_tokens(const LlmTurn& turn) {
    long long chars = turn.content.size();
    for (const auto& c : turn.tool_calls) {
        chars += c.name.size() + c.arguments.size();
    }
    if (chars <= 0) return 0;
    return std::max<long long>(1, static_cast<long long>(chars / 3.5));
}

std::string trim_text(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Модель может прислать вызов инструмента текстом, даже когда tools уже
// отключены (финализация). Такую разметку нельзя ни исполнять, ни показывать
// пользователю как итоговый ответ.
bool has_tool_markup(const std::string& s) {
    return s.find("<tool_call") != std::string::npos ||
           s.find("<function=") != std::string::npos ||
           s.find("invoke name=") != std::string::npos;
}

} // namespace

std::string Agent::run(const std::string& user_message, std::atomic<bool>& cancel) {
    const std::vector<Skill> skills = load_skills(cfg_.skills_dir);
    const std::string system_prompt = base_prompt() +
        "\n\nРабочий каталог агента: " + cfg_.root +
        "\n\nДолговременная память: у тебя есть инструменты memory_search и "
        "memory_index. Используй memory_search, когда пользователь ссылается "
        "на предыдущие задачи/решения/файлы из прошлых сессий, чтобы "
        "подгрузить только релевантные фрагменты, а не всю историю. "
        "memory_index переиндексирует логи сессий. "
        "Когда контекст сжимается, старая часть диалога и большие выводы "
        "инструментов уходят в архив; используй archive_search, если нужны "
        "детали, которых нет в сводке. " +
        "session_new начнёт новую сессию (очистит историю). История диалога " +
        "сохраняется между запусками приложения в session_state.json." +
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

    // Возвращаем наружу уже сжатую историю при любом выходе из run().
    struct HistorySink {
        Json* out;
        const Json* src;
        ~HistorySink() {
            if (out && src) *out = *src;
        }
    } history_sink{cfg_.history_out, &messages};

    bool tools_enabled = true;
    std::string last_text;
    std::string last_sig;
    int same_streak = 0;
    int nudge_count = 0;
    bool require_tool_next = false;
    int finalize_attempts = 0;
    std::vector<std::string> changed_files;

    auto remember_change = [&](const std::string& path) {
        if (path.empty()) return;
        if (std::find(changed_files.begin(), changed_files.end(), path) ==
            changed_files.end()) {
            changed_files.push_back(path);
        }
    };

    // Гарантированный отчёт, если модель так и не выдала текстовый итог.
    auto final_report = [&]() -> std::string {
        std::string out = "Модель не дала итоговый ответ.";
        if (!changed_files.empty()) {
            out += " Изменены файлы: ";
            for (size_t i = 0; i < changed_files.size(); ++i) {
                if (i) out += ", ";
                out += changed_files[i];
            }
            out += ". Проверьте изменения и продолжите диалог.";
        } else {
            out += " Изменения не зафиксированы. Уточните задачу или "
                   "продолжите диалог.";
        }
        return out;
    };

    auto push_event = [&](const std::string& s) {
        if (cfg_.push_event) cfg_.push_event(s);
    };

    const int initial_limit = cfg_.max_steps > 0 ? cfg_.max_steps : 12;
    int max_steps = initial_limit;
    // Даём агенту возможность продолжить после первого лимита (одно
    // расширение), чтобы сложные задачи успели применить изменения, а не
    // останавливались на исследовании с отключёнными инструментами.
    const int hard_limit = (initial_limit * 2 < 120) ? initial_limit * 2 : 120;

    for (int step = 0; step <= max_steps + finalize_attempts; ++step) {
        if (cancel.load()) {
            if (cfg_.log) cfg_.log("cancelled");
            return "cancelled";
        }
        if (cfg_.log) cfg_.log("step " + std::to_string(step) +
                                " messages_chars: " +
                                std::to_string(messages.dump().size()));

        // Сжатие до запроса: сначала архив/сводка старой части, затем —
        // если всё ещё тесно — архив старых tool-результатов.
        if (cfg_.compact_enabled) {
            CompactConfig cc;
            cc.context_tokens = cfg_.context_window;
            cc.max_output_tokens = cfg_.max_output_tokens;
            cc.threshold = cfg_.compact_threshold;
            cc.keep_recent_turns = cfg_.compact_keep_turns;
            cc.enabled = true;
            const CompactStats st = compact_messages(messages, system_prompt, cc);
            if (st.changed) {
                if (cfg_.log) {
                    cfg_.log("compaction: " +
                             std::to_string(st.tokens_before) + " -> " +
                             std::to_string(st.tokens_after) + " tokens, archived=" +
                             std::to_string(st.archived_messages) +
                             (st.effective ? ", effective" : ", still above trigger") +
                             (st.archive_id.empty() ? std::string() :
                              ", id=" + st.archive_id));
                }
            } else if (st.attempted && cfg_.log) {
                cfg_.log("compaction attempted but nothing to compact safely: " +
                         std::to_string(st.tokens_before) + " tokens");
            }
            // Считаем и неудачные попытки: иначе видно только успех, а
            // повторная работа на каждом шаге остаётся незамеченной.
            if (st.attempted && cfg_.on_compaction) cfg_.on_compaction(st);
        }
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
        {
            // Многие OpenAI-совместимые потоковые провайдеры не присылают
            // usage (особенно локальный llama-server). Раньше из-за этого
            // счётчики на вкладке Metrics просто переставали расти.
            // Измеренное значение всегда важнее оценки.
            long long p = turn.prompt_tokens;
            long long c = turn.completion_tokens;
            if (p <= 0) {
                p = estimate_tokens(system_prompt) + estimate_tokens(messages) +
                    static_cast<long long>(messages.size()) * 4;
            }
            if (c <= 0) c = estimate_completion_tokens(turn);
            if (cfg_.on_usage) cfg_.on_usage(p, c);
        }
        // Если нативных вызовов нет, но модель написала вызов ТЕКСТОМ
        // (некоторые провайдеры/модели так делают) — разбираем и выполняем.
        // По умолчанию ВЫКЛЮЧЕНО: нативный путь основной. Включается
        // настройкой tim_coder.textual_tool_calls=1 или env
        // TIM_CODER_TEXTUAL_TOOL_CALLS=1.
        // Во время финализации (tools выключены) текстовые вызовы НЕ
        // разбираем: иначе модель, которой уже запретили инструменты,
        // снова «зовёт» их текстом, и пользователь не получает отчёт.
        if (tools_enabled && cfg_.textual_tool_calls && turn.tool_calls.empty()) {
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
        if (tools_enabled && !cfg_.textual_tool_calls && turn.tool_calls.empty()) {
            const std::string raw = !turn.content.empty() ? turn.content : streamed;
            if (has_tool_markup(raw)) {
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

        // Финализация: tools отключены, но модель всё равно прислала
        // текстовую разметку — вырезаем её, чтобы она не попала в ответ.
        if (!tools_enabled && has_tool_markup(turn.content)) {
            turn.content = strip_tool_call_blocks(turn.content);
            if (cfg_.log) cfg_.log("tools off: stripped textual tool call");
        }
        if (!tools_enabled && turn.content.empty() && has_tool_markup(streamed)) {
            turn.content = strip_tool_call_blocks(streamed);
        }

        // Текст именно текущего хода. Пустые/пробельные ответы не считаем
        // итогом: иначе в чат уходит пустая строка вместо отчёта.
        std::string current_text = trim_text(turn.content);
        if (current_text.empty() && turn.tool_calls.empty()) {
            const std::string s = trim_text(streamed);
            if (!has_tool_markup(s)) current_text = s;
        }
        if (!current_text.empty()) last_text = current_text;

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
                     ", content=" + std::to_string(current_text.size()) +
                     ", tools_rejected=" + (turn.tools_rejected ? "1" : "0"));

        // Провайдер отказал в tools — дальше идём без них (текстовый режим).
        if (turn.tools_rejected) {
            tools_enabled = false;
            if (cfg_.log) cfg_.log("provider reported tools_rejected -> tools off");
        }

        if (turn.tool_calls.empty()) {
            // Финализация: tools выключены. Даём модели ещё пару попыток
            // ответить текстом; если она снова «зовёт» инструменты или
            // возвращает пустоту — отдаём детерминированный отчёт.
            if (!tools_enabled) {
                if (!current_text.empty()) {
                    if (cfg_.log) cfg_.log("FINAL (tools off): " + current_text);
                    return current_text;
                }
                if (finalize_attempts < 2) {
                    ++finalize_attempts;
                    if (cfg_.log)
                        cfg_.log("finalize retry " +
                                 std::to_string(finalize_attempts) +
                                 ": empty text, asking for a text answer");
                    Json n = Json::object();
                    n.set("role", Json(std::string("user")));
                    n.set("content", Json(std::string(
                        "Дай финальный отчёт пользователю обычным текстом. "
                        "Инструменты недоступны: не выводи <tool_call>, "
                        "<function> или JSON-вызов. Напиши, что изменено и "
                        "какие проверки выполнены.")));
                    messages.push_back(n);
                    continue;
                }
                const std::string report = final_report();
                if (cfg_.log) cfg_.log("RETURN final_report (tools off)");
                return report;
            }

            // Модель иногда останавливается на фразе-плане («Let me inspect…»)
            // без реальных правок. Подталкиваем её продолжить и применить изменения.
            const std::string answer =
                current_text.empty() ? last_text : current_text;
            const bool looks_like_stub =
                answer.find("Let me") != std::string::npos ||
                answer.find("inspect") != std::string::npos ||
                answer.size() < 80;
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
            if (!current_text.empty()) {
                if (cfg_.log) cfg_.log("FINAL (no tool calls): " + current_text);
                return current_text;
            }
            if (!last_text.empty()) {
                if (cfg_.log) cfg_.log("FINAL (last text): " + last_text);
                return last_text;
            }
            const std::string report = final_report();
            if (cfg_.log) cfg_.log("RETURN final_report (empty answer)");
            return report;
        }

        // Инструменты уже выключены, а модель всё равно зовёт их — не
        // исполняем, но и не теряем отчёт: если текста нет, просим его ещё
        // раз, затем отдаём детерминированный отчёт.
        if (!tools_enabled) {
            if (!current_text.empty()) {
                if (cfg_.log) cfg_.log("RETURN tools_off text: " + current_text);
                return current_text;
            }
            if (finalize_attempts < 2) {
                ++finalize_attempts;
                if (cfg_.log)
                    cfg_.log("tool_calls while tools off -> retry " +
                             std::to_string(finalize_attempts));
                Json n = Json::object();
                n.set("role", Json(std::string("user")));
                n.set("content", Json(std::string(
                    "Инструменты недоступны. Не вызывай их. Дай финальный "
                    "отчёт обычным текстом: что изменено и что проверено.")));
                messages.push_back(n);
                continue;
            }
            if (cfg_.log) cfg_.log("tool_calls while tools off -> final report");
            return final_report();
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
        bool session_switched = false;
        std::string switch_text;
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
            if (!r.is_error) {
                if (c.name == "edit" || c.name == "write") {
                    remember_change(call_args[k].get("path").as_string_or(""));
                }
                // Переключение сессии/проекта завершает текущий ход: старый
                // контекст больше не актуален, а следующий ход начнётся уже
                // с восстановленной истории.
                if (c.name == "session_resume" || c.name == "session_new") {
                    session_switched = true;
                    switch_text = r.text;
                }
            }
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

        if (session_switched) {
            if (cfg_.log) cfg_.log("session switched; ending the turn");
            return switch_text;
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
