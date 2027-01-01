// agent.cpp — реализация агент-цикла.
#include "agent.h"
#include "compaction.h"
#include "escalation.h"
#include "json.h"
#include "skills.h"
#include "toolcall_text.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <sstream>
#include <thread>

namespace AGENT_NS {

namespace {

// Нейтральный промпт, если режим не задал свой: ядро должно работать и без
// плагинной настройки (тесты, отладка).
std::string default_prompt(const std::string& root,
                           const std::vector<Skill>& skills,
                           const std::string& skills_mode) {
    return std::string("Ты — агент llama-gui. Отвечай кратко и по делу.") +
           "\n\nProject root: " + root +
           "\nCurrent date: " + prompt_today_stamp() +
           prompt_project_instructions(root) +
           skills_prompt(skills, skills_mode);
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

std::string prompt_today_stamp() {
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[16] = {0};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return buf;
}

std::string prompt_project_instructions(const std::string& root) {
    const char* names[] = {"AGENTS.md", "CLAUDE.md"};
    for (const char* name : names) {
        std::ifstream f(std::filesystem::path(root) / name, std::ios::binary);
        if (!f) continue;
        std::ostringstream ss;
        ss << f.rdbuf();
        std::string text = ss.str();
        if (text.empty()) continue;
        constexpr size_t kMax = 20000;
        if (text.size() > kMax)
            text = text.substr(0, kMax) + "\n...[truncated]";
        return std::string("\n\n## Инструкции проекта (") + name + ")\n" + text;
    }
    return std::string();
}

std::string Agent::run(const std::string& user_message,
                       std::atomic<bool>& cancel,
                       const std::string& attachments_json) {
    const std::vector<Skill> skills = load_skills(cfg_.skills_dir);
    const std::string system_prompt =
        cfg_.hooks.build_system_prompt
            ? cfg_.hooks.build_system_prompt(cfg_.root, skills)
            : default_prompt(cfg_.root, skills, cfg_.skills_mode);
    const std::string full_tools =
        cfg_.hooks.build_tools_request
            ? cfg_.hooks.build_tools_request(cfg_.tool_profile, false)
            : std::string("{}");
    // JSON инструментов уходит в запрос отдельно от messages, но занимает
    // то же окно модели: учитываем его в бюджете сжатия.
    const long long tools_tokens = estimate_tokens(full_tools);
    auto cancelled = [&]() {
        return cfg_.hooks.is_cancelled ? cfg_.hooks.is_cancelled()
                                      : cancel.load();
    };

    if (cfg_.log) {
        std::ostringstream ctx;
        ctx << "context: window=" << cfg_.context_window
            << " tokens, max_output=" << cfg_.max_output_tokens
            << ", tools~" << tools_tokens << " tokens, compaction="
            << (cfg_.compact_enabled ? "on" : "off")
            << ", threshold=" << cfg_.compact_threshold
            << ", keep_turns=" << cfg_.compact_keep_turns;
        cfg_.log(ctx.str());
        cfg_.log("start: root=" + cfg_.root + ", skills=" +
                 std::to_string(skills.size()));
        cfg_.log("model_role: " + (cfg_.model_role.empty() ? std::string("session (default)") : cfg_.model_role) + ", escalation_role: " + (cfg_.escalation_role.empty() ? std::string("(none)") : cfg_.escalation_role));
cfg_.log("user_message: " + user_message);
        cfg_.log("system_prompt:\n" + system_prompt);
    }

    Json messages = sanitize_history_content(cfg_.history);
    if (!messages.is_array()) messages = Json::array();
    messages.push_back(make_user_message(user_message, attachments_json));

    // Возвращаем наружу уже сжатую историю при любом выходе из run().
    // Вложения не сохраняем: base64-картинка нужна только текущему запросу.
    struct HistorySink {
        Json* out;
        const Json* src;
        ~HistorySink() {
            if (out && src) *out = strip_message_attachments(*src);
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
    // Уже полученная часть ответа, оборванного по лимиту токенов: следующая
    // генерация продолжает её, а не начинает заново.
    std::string carried_text;
    int continuation_count = 0;
    // Ошибки инструментов подряд: после двух подряд просим сменить подход,
    // а не повторять тот же упавший вызов.
    int consecutive_errors = 0;
    int error_nudges = 0;
    int tool_calls_total = 0;
    // Файлы изменены после последней успешной команды: перед финальным
    // ответом один раз просим запустить проверку.
    bool dirty_since_check = false;
    bool verify_nudged = false;
    int incomplete_nudges = 0;
    int empty_answer_nudges = 0;    // Сколько шагов подряд модель вызывает только read-only инструменты
    // (grep/read/glob/list без write/edit/bash).
    int read_only_streak = 0;
    int read_only_nudges = 0;
    std::map<std::string, std::string> failed_calls;  // сигнатура -> ошибка
    auto with_carried = [&](const std::string& t) {
        return carried_text.empty() ? t : merge_continuation(carried_text, t);
    };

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
        if (cancelled()) {
            if (cfg_.log) cfg_.log("cancelled");
            return "cancelled";
        }
        if (cfg_.log) cfg_.log("step " + std::to_string(step) +
                                " messages_chars: " +
                                std::to_string(messages.dump().size()));

        // Сжатие до запроса: сначала архив/сводка старой части, затем —
        // если всё ещё тесно — архив старых tool-результатов.
        if (cfg_.compact_enabled) {
            static size_t last_failed_compact_size = 0;
            const size_t cur_size = messages.dump().size();
            const bool skip_compact =
                (last_failed_compact_size != 0 &&
                 last_failed_compact_size == cur_size);
            if (skip_compact) {
                if (cfg_.log)
                    cfg_.log("compaction skipped: no progress on identical input");
            } else {
                CompactConfig cc;
                cc.context_tokens = cfg_.context_window;
                cc.max_output_tokens = cfg_.max_output_tokens;
                cc.overhead_tokens = tools_tokens;
                cc.threshold = cfg_.compact_threshold;
                cc.keep_recent_turns = cfg_.compact_keep_turns;
                cc.enabled = true;
                const CompactStats st = compact_messages(messages, system_prompt, cc);
                if (st.changed) {
                    last_failed_compact_size = 0;
                    if (cfg_.log) {
                        cfg_.log("compaction: " +
                                 std::to_string(st.tokens_before) + " -> " +
                                 std::to_string(st.tokens_after) + " tokens, archived=" +
                                 std::to_string(st.archived_messages) +
                                 ", pruned_tools=" +
                                 std::to_string(st.pruned_tool_results_count) +
                                 (st.effective ? ", effective" : ", still above trigger") +
                                 (st.archive_id.empty() ? std::string() :
                                  ", id=" + st.archive_id));
                    }
                } else if (st.attempted && cfg_.log) {
                    cfg_.log("compaction attempted but nothing to compact safely: " +
                             std::to_string(st.tokens_before) + " tokens");
                    last_failed_compact_size = cur_size;
                }
                // Считаем и неудачные попытки: иначе видно только успех, а
                // повторная работа на каждом шаге остаётся незамеченной.
                if (st.attempted && cfg_.on_compaction) cfg_.on_compaction(st);
            }
        }
        std::string request_json = tools_enabled ? full_tools : std::string("{}");
        if (require_tool_next && tools_enabled) {
            // Принудительно требуем вызов инструмента после заглушки.
            request_json =
                cfg_.hooks.build_tools_request
                    ? cfg_.hooks.build_tools_request(cfg_.tool_profile, true)
                    : std::string("{}");
            require_tool_next = false;
        }
        /* Маршрутизация: роль уходит в request_json, хост сам решает,
         * какой провайдер и модель за ней стоят. Пустая роль ничего не
         * меняет. */
        /* Признак агентского запроса: даже когда tools отключены (финализация),
         * хост не должен подставлять reasoning_content в content — иначе
         * размышление модели уходит пользователю как итоговый ответ.
         * Ставим флаг через JSON, а не строковую вставку: так он не теряется
         * из-за пробелов/переносов и гарантированно доходит до хоста. */
        {
            Json r;
            std::string perr;
            if (Json::parse(request_json, r, &perr) && r.is_object()) {
                r.set("agent", Json(true));
                request_json = r.dump();
            } else if (request_json == "{}") {
                request_json = "{\"agent\":true}";
            }
        }
        const std::string base_request_json = request_json;
        request_json = with_model_role(base_request_json, cfg_.model_role);

        /* max_tokens из адаптивного лимита вставляем в request_json.
         * Хост парсит его и передаёт провайдеру. */
        if (cfg_.max_output_tokens > 0) {
            std::string token_field = ",\"max_tokens\":" +
                std::to_string(cfg_.max_output_tokens);
            /* Вставляем перед закрывающей } — либо в tools-объект,
             * либо в пустой {}. */
            if (request_json.size() > 1 && request_json.back() == '}') {
                request_json.insert(request_json.size() - 1, token_field);
            }
        }
        if (cfg_.temperature > 0) {
            std::string t_field = ",\"temperature\":" +
                std::to_string(cfg_.temperature);
            if (request_json.size() > 1 && request_json.back() == '}') {
                request_json.insert(request_json.size() - 1, t_field);
            }
        }
        if (!cfg_.reasoning.empty()) {
            std::string r_field = ",\"reasoning_effort\":\"" + cfg_.reasoning + "\"";
            if (request_json.size() > 1 && request_json.back() == '}') {
                request_json.insert(request_json.size() - 1, r_field);
            }
        }

        LlmTurn turn;
        std::string streamed;
        bool ok = false;
        // Повтор транзиентной ошибки (429/5xx/сеть): без этого при пустой
        // роли эскалации один сбой провайдера заканчивал весь ход.
        for (int attempt = 0;; ++attempt) {
            streamed.clear();
            ok = llm_.run(
                system_prompt, messages.dump(), request_json, turn,
                [&](const std::string& t) { streamed += t; }, cancel);

            /* Роль могла устареть: реестр моделей и провайдеры меняются в
             * течение сеанса. Не блокируем агента из-за этого — один повтор
             * на модели по умолчанию, с явной записью в лог. */
            if (!ok && !cfg_.model_role.empty() &&
                turn.error == "llm_chat_stream rejected the request") {
                if (cfg_.log) {
                    cfg_.log("model role '" + cfg_.model_role +
                             "' rejected by host, retrying with the default model");
                }
                streamed.clear();
                ok = llm_.run(
                    system_prompt, messages.dump(), base_request_json, turn,
                    [&](const std::string& t) { streamed += t; }, cancel);
                if (!ok && turn.error == "llm_chat_stream rejected the request") {
                    turn.error += " (model role: " + cfg_.model_role + ")";
                }
            }

            /* Эскалация: шаг упал — один раз повторяем его сильной моделью.
             * Правило «когда повторять» живёт в escalation.h и проверяется
             * тестом. */
            const EscalationDecision escalation = decide_escalation(
                ok, cancelled(), turn.error, cfg_.model_role,
                cfg_.escalation_role);
            if (escalation.retry) {
                if (cfg_.log) {
                    cfg_.log("step " + std::to_string(step) + " failed (" +
                             turn.error + "), escalating to " + escalation.role);
                }
                LlmTurn retry;
                std::string retry_streamed;
                const std::string escalated =
                    with_model_role(request_json, escalation.role);
                ok = llm_.run(
                    system_prompt, messages.dump(), escalated, retry,
                    [&](const std::string& t) { retry_streamed += t; }, cancel);
                turn = retry;
                streamed = retry_streamed;
                break;
            }
            if (ok || cancelled() || turn.error == "cancelled") break;
            if (attempt >= 2 || !is_retryable_llm_error(turn.error)) break;
            if (cfg_.log)
                cfg_.log("transient error (" + turn.error + "), retry " +
                         std::to_string(attempt + 1));
            std::this_thread::sleep_for(std::chrono::seconds(attempt + 1));
        }
        if (!ok) {
            if (turn.error == "cancelled" || cancelled()) return "cancelled";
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

        // Рассуждение модели (если провайдер отдал его отдельным каналом)
        // показываем в чате серым сворачиваемым блоком, а не как итоговый
        // ответ. Оборачиваем в <think>…</think>, чтобы UI отрисовал его
        // через тот же механизм, что и thinking-блоки.
        if (!turn.reasoning.empty() && cfg_.push_event) {
            std::string r = turn.reasoning;
            if (r.size() > 4000) r = r.substr(0, 4000) + "\n…";
            cfg_.push_event("\x04" + std::string("<think>") + r + "</think>");
        }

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

        // Ответ оборван по лимиту токенов: просим продолжение, а не отдаём
        // половину фразы как итог. Только для текстового хода без вызовов.
        if (finish_reason_truncated(turn.finish_reason) &&
            turn.tool_calls.empty() && tools_enabled &&
            continuation_count < 2 && !current_text.empty()) {
            ++continuation_count;
            carried_text = merge_continuation(carried_text, current_text);
            if (cfg_.log)
                cfg_.log("length-continuation " +
                         std::to_string(continuation_count) + ": " +
                         std::to_string(carried_text.size()) + " chars");
            Json am = Json::object();
            am.set("role", Json(std::string("assistant")));
            am.set("content", Json(current_text));
            messages.push_back(am);
            Json n = Json::object();
            n.set("role", Json(std::string("user")));
            n.set("content", Json(std::string(
                "Продолжи ответ ровно с того места, где он оборвался. "
                "Не повторяй уже написанное, не начинай заново.")));
            messages.push_back(n);
            continue;
        }
        /* Адаптивное снижение max_tokens на 20% после finish=length
         * (без продолжения — значит модель упёрлась и не может завершить).
         * Снижаем лимит, чтобы следующий ход был короче. */
        if (finish_reason_truncated(turn.finish_reason)) {
            long long current = cfg_.max_output_tokens;
            if (current > 4096) {
                cfg_.max_output_tokens =
                    std::max<long long>(4096, current * 8 / 10);
                if (cfg_.log) {
                    cfg_.log("adaptive max_output: " +
                             std::to_string(current) + " -> " +
                             std::to_string(cfg_.max_output_tokens));
                }
            }
        } else if (cfg_.max_output_tokens > 0) {
            /* Успешный ход — восстанавливаем лимит. */
            cfg_.max_output_tokens = 0;
        }

        if (turn.tool_calls.empty()) {
            // Финализация: tools выключены. Даём модели ещё пару попыток
            // ответить текстом; если она снова «зовёт» инструменты или
            // возвращает пустоту — отдаём детерминированный отчёт.
            if (!tools_enabled) {
                if (!current_text.empty()) {
                    if (cfg_.log) cfg_.log("FINAL (tools off): " + current_text);
                    return with_carried(current_text);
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
            // Короткий ответ после реальной работы («Готово.») планом не считаем.
            const std::string answer =
                current_text.empty() ? last_text : current_text;
            // Считаем ответ «заглушкой-планом» только если он реально похож
            // на план без действий: начинается с типичной фразы-намерения
            // или обрывается двоеточием. Обычные слова («Нужно», «Теперь»,
            // «Проверим») внутри готового ответа не должны превращать его
            // в план — иначе агент бесконечно nudges и не завершает ход.
            // Короткий ответ после реальной работы («Готово.») планом не
            // считаем; заглушкой считаем только очень короткий ответ при
            // полном отсутствии вызовов инструментов.
            // Только явные фразы-намерения, с которых начинается план без
            // действий. Обычные слова («Готово», «Теперь», «Нужно», «Итог»),
            // которыми модель начинает финальный отчёт, сюда НЕ входят —
            // иначе агент принимал готовый ответ за заглушку и нуджил
            // модель снова, что выглядело как «остановка на каждом шаге».
            const bool starts_with_plan_phrase =
                answer.rfind("Let me", 0) == 0 ||
                answer.rfind("let me", 0) == 0 ||
                answer.rfind("I'll", 0) == 0 ||
                answer.rfind("I will", 0) == 0 ||
                answer.rfind("Now I", 0) == 0 ||
                answer.rfind("Давайте", 0) == 0 ||
                answer.rfind("Анализирую", 0) == 0 ||
                answer.rfind("Сейчас", 0) == 0 ||
                answer.rfind("Начн", 0) == 0 ||
                answer.rfind("Сначала", 0) == 0 ||
                answer.rfind("Сперва", 0) == 0 ||
                answer.rfind("Приступ", 0) == 0 ||
                answer.rfind("So answer", 0) == 0;
            // Короткий ответ без вызовов инструментов в этом ходе —
            // вероятный план/заглушка, но только если агент ещё ничего не
            // сделал в текущем ходе. После реальной работы короткий итог
            // («Заголовок: …», «Готово.») — нормальный финал.
            const bool has_done_work = (tool_calls_total > 0);
            const bool looks_like_stub =
                starts_with_plan_phrase ||
                (!answer.empty() && answer.back() == ':') ||
                (!has_done_work && answer.size() < 40);
            if (looks_like_stub && step < max_steps && nudge_count < 6) {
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
            // Провайдер сказал stop, но текст явно оборван (незакрытый
            // блок кода/скобка): просим закончить, а не отдаём половину.
            if (!current_text.empty() && incomplete_nudges < 1 &&
                step < max_steps &&
                looks_incomplete_answer(current_text)) {
                ++incomplete_nudges;
                carried_text = merge_continuation(carried_text, current_text);
                if (cfg_.log)
                    cfg_.log("nudge: answer looks incomplete, asking to finish");
                Json am = Json::object();
                am.set("role", Json(std::string("assistant")));
                am.set("content", Json(current_text));
                messages.push_back(am);
                Json n = Json::object();
                n.set("role", Json(std::string("user")));
                n.set("content", Json(std::string(
                    "Ответ оборвался (незакрытый блок кода или скобка). "
                    "Продолжи ровно с места обрыва и закончи ответ. "
                    "Не повторяй уже написанное.")));
                messages.push_back(n);
                continue;
            }
            // Правки были, а проверки после них нет: один раз просим
            // запустить сборку/тесты, прежде чем принимать итоговый ответ.
            if (dirty_since_check && !verify_nudged &&
                step < max_steps) {
                verify_nudged = true;
                ++nudge_count;
                require_tool_next = true;
                if (cfg_.log)
                    cfg_.log("nudge: files changed but not verified yet");
                Json n = Json::object();
                n.set("role", Json(std::string("user")));
                n.set("content", Json(std::string(
                    "Ты изменил файлы, но не запустил проверку после последней "
                    "правки. Запусти сборку/тесты (bash), исправь ошибки и "
                    "только потом давай итоговый ответ.")));
                messages.push_back(n);
                continue;
            }
            if (!current_text.empty()) {
                if (cfg_.log) cfg_.log("FINAL (no tool calls): " + current_text);
                return with_carried(current_text);
            }
            if (!last_text.empty()) {
                if (cfg_.log) cfg_.log("FINAL (last text): " + last_text);
                return with_carried(last_text);
            }
            // Модель иногда возвращает пустой ответ после успешного вызова
            // инструментов (например, из-за большого контекста). Один раз
            // просим дать краткий итог, прежде чем отдавать детерминированный
            // отчёт.
            if (tool_calls_total > 0 && empty_answer_nudges < 1 &&
                step < max_steps) {
                ++empty_answer_nudges;
                if (cfg_.log) cfg_.log("nudge: empty answer after tools, asking for final summary");
                Json n = Json::object();
                n.set("role", Json(std::string("user")));
                n.set("content", Json(std::string(
                    "Ты вызвал инструменты, но не дал итоговый ответ. "
                    "Дай краткий итог пользователю обычным текстом: что "
                    "проверено и что изменено. Не вызывай инструменты.")));
                messages.push_back(n);
                continue;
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
                return with_carried(current_text);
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

        // Независимые read-only вызовы в одной пачке выполняем параллельно:
        // это ускоряет разведку (много read/grep за шаг), а результаты всё
        // равно кладутся в исходном порядке. Пачку с любым изменяющим
        // вызовом не распараллеливаем, иначе read мог бы не увидеть write.
        std::map<size_t, std::future<ToolResult>> pending;
        auto run_tool = [&](const std::string& name, const Json& args) {
            if (!cfg_.hooks.execute_tool) {
                return ToolResult{"error: no tools in this mode", true};
            }
            return cfg_.hooks.execute_tool(name, args, cfg_.root);
        };
        {
            bool all_parallel = turn.tool_calls.size() > 1;
            for (size_t k = 0; all_parallel && k < turn.tool_calls.size(); ++k) {
                const auto& c = turn.tool_calls[k];
                const std::string sig = c.name + '\x1f' + stored_args[k];
                const bool read_only =
                    cfg_.hooks.is_read_only && cfg_.hooks.is_read_only(c.name);
                if (!arg_valid[k] || failed_calls.count(sig) > 0 || !read_only) {
                    all_parallel = false;
                }
            }
            if (all_parallel) {
                for (size_t k = 0; k < turn.tool_calls.size(); ++k) {
                    const std::string name = turn.tool_calls[k].name;
                    const Json args = call_args[k];
                    const std::string root = cfg_.root;
                    const auto exec = cfg_.hooks.execute_tool;
                    pending.emplace(
                        k, std::async(std::launch::async,
                                      [exec, name, args, root]() {
                                          return exec(name, args, root);
                                      }));
                }
            }
        }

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

            // Тот же самый вызов уже падал в этом ходе: не исполняем его
            // снова (модель часто повторяет упавшую команду дословно),
            // а возвращаем ошибку с требованием сменить подход.
            const std::string call_sig = c.name + '\x1f' + stored_args[k];
            auto failed = failed_calls.find(call_sig);
            if (failed != failed_calls.end()) {
                std::string prev = failed->second;
                if (prev.size() > 500) prev = prev.substr(0, 500) + "…";
                tm.set("content", Json(
                    "error: this exact call already failed earlier: " + prev +
                    "\nDo not repeat it: change the command/approach or check "
                    "your assumption first."));
                messages.push_back(tm);
                ++consecutive_errors;
                if (cfg_.log)
                    cfg_.log("  result " + c.name +
                             " (error): repeated failed call blocked");
                push_event("\x03" + std::string("repeated failed call blocked: ") +
                           c.name);
                continue;
            }

            ToolResult r;
            auto pit = pending.find(k);
            if (pit != pending.end()) r = pit->second.get();
            else r = run_tool(c.name, call_args[k]);
            ++tool_calls_total;
            if (r.is_error) {
                ++consecutive_errors;
                failed_calls[call_sig] = r.text;
            } else {
                consecutive_errors = 0;
                if (c.name == "edit" || c.name == "write") {
                    std::string changed =
                        call_args[k].get("path").as_string_or("");
                    if (changed.empty())
                        changed = call_args[k].get("file_path").as_string_or("");
                    remember_change(changed);
                    dirty_since_check = true;
                }
                if (c.name == "bash") dirty_since_check = false;
                // Переключение сессии/проекта завершает текущий ход: старый
                // контекст больше не актуален, а следующий ход начнётся уже
                // с восстановленной истории.
                const bool session_tool =
                    cfg_.hooks.is_session_tool
                        ? cfg_.hooks.is_session_tool(c.name)
                        : (c.name == "session_resume" || c.name == "session_new");
                if (session_tool) {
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

        // Подсчёт подряд идущих read-only шагов. Если модель N шагов подряд
        // только читает (grep/read/glob/list) и ни разу не пишет (write/edit)
        // и не запускает bash — nudgen сменить подход.
        {
            bool all_read_only = (turn.tool_calls.size() > 0);
            for (size_t k = 0; all_read_only && k < turn.tool_calls.size(); ++k) {
                const bool ro = cfg_.hooks.is_read_only &&
                    cfg_.hooks.is_read_only(turn.tool_calls[k].name);
                if (!ro) all_read_only = false;
            }
            if (all_read_only) ++read_only_streak;
            else read_only_streak = 0;
        }

        // Две ошибки подряд: модель застряла. Просим прочитать ошибку и
        // сменить подход, но не выключаем инструменты.
        if (consecutive_errors >= 2 && error_nudges < 3 && step < max_steps) {
            ++error_nudges;
            if (cfg_.log)
                cfg_.log("nudge: " + std::to_string(consecutive_errors) +
                         " tool errors in a row, asking to change approach");
            Json n = Json::object();
            n.set("role", Json(std::string("user")));
            n.set("content", Json(std::string(
                "Последние вызовы инструментов падают. Прочитай stderr и код "
                "выхода, не повторяй тот же вызов; смени подход или сначала "
                "проверь предположение.")));
            messages.push_back(n);
        }

        // Слишком много read-only шагов подряд: модель только читает, но
        // не применяет изменения. После 8 шагов подряд — просим перейти к
        // правкам или дать итоговый ответ.
        if (read_only_streak >= 8 && read_only_nudges < 3 && step < max_steps) {
            ++read_only_nudges;
            if (cfg_.log)
                cfg_.log("nudge: read-only streak " +
                         std::to_string(read_only_streak) +
                         ", asking to apply changes");
            Json n = Json::object();
            n.set("role", Json(std::string("user")));
            n.set("content", Json(std::string(
                "Ты уже " + std::to_string(read_only_streak) + " шагов подряд "
                "только читаешь файлы. Пора применить изменения или дать "
                "итоговый ответ пользователю.")));
            messages.push_back(n);
            continue;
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
        } else if (at_limit && max_steps < hard_limit &&
                   !changed_files.empty()) {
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
        return with_carried(last_text);
    }
    if (cfg_.log) cfg_.log("RETURN max_steps_reached");
    return "error: max steps reached (" + std::to_string(max_steps) + ")";
}

} // namespace AGENT_NS
