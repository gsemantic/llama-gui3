// llm_client.cpp — единый вход к LLM с живой доставкой событий (И6.5).

#include "llm_client.h"

#include "llm_error.h"
#include "model_retry.h"
#include "retry.h"
#include "llm_source.h"
#include "json_utils.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iomanip>
#include <locale>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

namespace coder {
namespace {

/* Есть ли в строке что-то, кроме пробельных символов.
 *
 * Нужно, чтобы отличить настоящий ответ от вырожденного: провайдер может
 * прислать «\n\n» и закрыть поток. Повторять такой ход безопасно (показывать
 * нечего), а вот повторять ход, где уже напечатан текст, нельзя — зритель
 * увидит два ответа вперемешку. */
bool has_non_space(const std::string& s) {
    for (unsigned char c : s) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f' &&
            c != '\v') {
            return true;
        }
    }
    return false;
}

int64_t monotonic_now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
        .count();
}


/*
 * Живое состояние одного хода.
 *
 * Владеется разделяемым указателем, потому что на него смотрят колбэки
 * хоста, а они переживают вызов: если ждать on_done по condition_variable,
 * то после возврата из fetch состояние ещё нужно живому потоку (см. путь
 * по таймауту — он продолжает присылать дельты в никуда).
 */
struct LiveTurn {
    std::mutex mtx;
    std::condition_variable done_cv;
    bool done = false;

    /* Когда последний раз приходили данные от провайдера. Нужен для
     * таймаута БЕЗДЕЙСТВИЯ, а не общего времени хода: reasoning-модель
     * может законно стримить размышление минутами, и общий лимит
     * обрывал бы живой поток. */
    std::chrono::steady_clock::time_point last_activity =
        std::chrono::steady_clock::now();

    /* После таймаута ход брошен: колбэки обязаны перестать что-либо
     * отдавать, иначе модель допишет текст в UI уже после того, как цикл
     * ушёл на следующий шаг, и пользователь увидит два ответа вперемешку. */
    std::atomic<bool> abandoned{false};

    /* Предпросмотр: что доставлять в on_event. */
    bool text_open = false;
    bool reasoning_open = false;
    std::map<std::string, bool> tool_open;   /* call_id → блок открыт */
    /* И12.2: приходила ли дельта НАРИВНОГО вызова.
     *
     * Отдельным флагом, а не размером tool_open: тот очищается в
     * close_open_blocks перед концом хода, и к моменту разбора ответа он
     * уже пуст. Смотреть пришлось бы в момент закрытия — это другой код и
     * другая причина, а доказательство нативного вызова обязано читаться
     * там, где видны именно его дельты. */
    bool saw_native_tool = false;
    /* Был ли в этом ходу ЗНАЧИМЫЙ вывод: текст с непробельным символом,
     * размышление или фрагмент вызова. По нему решается, можно ли повторять:
     * ход, о котором зритель уже что-то увидел, повторять нельзя. */
    bool saw_meaningful = false;
    /* Накопленные НАТИВНЫЕ вызовы: id, имя и склеенные аргументы.
     *
     * Без этого накопления вызов существовал только в предпросмотре:
     * куски аргументов уходили в on_event (панель стриминга), а
     * авторитетный поток событий собирался из `reply.content`, где
     * нативного вызова нет вовсе. Модель вызывала инструмент, плагин
     * подтверждал нативный режим (saw_native_tool) и... не выполнял
     * вызов: `run_task` видел пустой ход и отключал нативный протокол.
     * Наблюдение 0.18.11 на particle-1/kilo.
     *
     * Порядок — по первому появлению id: провайдер нумерует вызовы
     * индексом, и модель вправе прислать несколько за один ход. */
    struct NativeCall {
        std::string call_id;
        std::string name;
        std::string arguments;
    };
    std::vector<NativeCall> native_calls;
    std::map<std::string, size_t> native_index;  /* call_id → native_calls */
    /* Финальный JSON приходит в on_done, который зовут уже после нашего
     * ожидания; он лежит здесь, а не в локальной переменной fetch: колбэк
     * живёт дольше вызова, и запись в локальную переменную была бы записью
     * по висячей ссылке. */
    std::string result_json;

    std::function<void(const LlmEvent&)> on_event;
    /* handle того же вызова, который передан хосту: отмена придёт ровно с
     * ним, и второй идентификатор разошёлся бы с первым. */
    void* host_handle = nullptr;
};

void emit(LiveTurn& turn, const LlmEvent& event)
{
    if (turn.abandoned.load()) return;
    if (turn.on_event) turn.on_event(event);
}

/* Живой текст. Пока блок печатается, он открыт; закрывается он вместе с
 * ходом, а не по последней дельте: провайдер может прислать пустую. */
void on_text_delta(LiveTurn& turn, const std::string& text)
{
    if (turn.abandoned.load() || text.empty()) return;
    turn.last_activity = std::chrono::steady_clock::now();
    if (has_non_space(text)) turn.saw_meaningful = true;
    if (!turn.text_open) {
        turn.text_open = true;
        emit(turn, LlmEvent::text_start());
    }
    emit(turn, LlmEvent::text_delta(text));
}

void on_reasoning_delta(LiveTurn& turn, const std::string& text)
{
    if (turn.abandoned.load() || text.empty()) return;
    turn.last_activity = std::chrono::steady_clock::now();
    if (has_non_space(text)) turn.saw_meaningful = true;
    if (!turn.reasoning_open) {
        turn.reasoning_open = true;
        emit(turn, LlmEvent::reasoning_start());
    }
    emit(turn, LlmEvent::reasoning_delta(text));
}

void on_tool_delta(LiveTurn& turn, const char* call_id, const char* tool_name,
                   const char* fragment)
{
    if (turn.abandoned.load() || !call_id) return;
    const bool has_name = tool_name && *tool_name;
    const bool has_fragment = fragment && *fragment;
    if (!has_name && !has_fragment) return;

    turn.last_activity = std::chrono::steady_clock::now();
    const std::string id(call_id);
    const std::string name = has_name ? std::string(tool_name) : std::string();
    if (has_name || has_non_space(fragment ? fragment : "")) {
        turn.saw_meaningful = true;
    }
    /* Имя приходит в первом фрагменте; позже оно не повторяется. Сохраняем
     * его в накопителе рядом с аргументами — именно эта пара станет
     * авторитетным ToolCall. */
    turn.saw_native_tool = true;
    auto it = turn.native_index.find(id);
    if (it == turn.native_index.end()) {
        turn.native_index.emplace(id, turn.native_calls.size());
        turn.native_calls.push_back({id, name, has_fragment ? std::string(fragment)
                                                            : std::string()});
    } else {
        LiveTurn::NativeCall& c = turn.native_calls[it->second];
        if (!name.empty()) c.name = name;
        if (has_fragment) c.arguments += fragment;
    }

    if (!turn.tool_open[id]) {
        turn.tool_open[id] = true;
        emit(turn, LlmEvent::tool_input_start(id, name));
    }
    if (has_fragment) emit(turn, LlmEvent::tool_input_delta(id, std::string(fragment)));
}

/* Закрытие открытых блоков перед концом хода. Порядок тот же, что и при
 * разборе целого ответа: сначала текст, потом ввод вызовов. */
void close_open_blocks(LiveTurn& turn)
{
    if (turn.reasoning_open) {
        turn.reasoning_open = false;
        emit(turn, LlmEvent::reasoning_end());
    }
    if (turn.text_open) {
        turn.text_open = false;
        emit(turn, LlmEvent::text_end());
    }
    for (const auto& kv : turn.tool_open) {
        if (!kv.second) continue;
        emit(turn, LlmEvent::tool_input_end(kv.first));
    }
    turn.tool_open.clear();
}

/* Финальный JSON хоста → LlmReply. Та же раскладка, что у llm_chat_messages,
 * и разбирается теми же json::str / json::int_. */
LlmReply reply_from_result(const std::string& json_text)
{
    LlmReply reply;
    if (json::int_(json_text, "ok") != 1) {
        std::string err = json::str(json_text, "error");
        reply.error = err.empty() ? "поток закрылся без результата" : err;
        return reply;
    }
    reply.content = json::str(json_text, "content");
    reply.finish_reason = json::str(json_text, "finish_reason");
    reply.prompt_tokens = json::int_(json_text, "prompt_tokens");
    reply.completion_tokens = json::int_(json_text, "completion_tokens");
    /* И12.2: провайдер ОТКАЗАЛ из-за tools, и хост повторил запрос без них.
     *
     * Ключ появляется в ответе ТОЛЬКО когда инструменты действительно слались,
     * поэтому «отказа не было» и «инструментов не было» не сливаются:
     * второе не должно выключать нативный вызов у провайдера, которому их
     * и не предлагали. */
    /* Ключ приходит ЧИСЛОМ (0/1), а не булевым: булево json::int_ не
     * принимает и вернул бы 0 — то есть «отказа не было», и нативный
     * вызов не выключался бы никогда. Хост и плагин обязаны сойтись в
     * формате, и этот комментарий — половина контракта. */
    reply.tools_reported =
        json_text.find("\"tools_rejected\"") != std::string::npos;
    reply.tools_rejected = json::int_(json_text, "tools_rejected") == 1;
    /* И12.x: фактическая модель из ответа (для роутеров). */
    reply.resolved_model = json::str(json_text, "model");
    return reply;
}

/* Нативные вызовы, накопленные из дельт, → авторитетные события хода.
 *
 * Вставляются ПЕРЕД закрытием шага: reply_to_events уже положил
 * StepFinish и Finish последними двумя событиями, а вызов обязан быть
 * закрыт до них — иначе условие завершения (И5.8) увидит незакрытую
 * часть, а LlmResponse не сможет собрать аргументы.
 *
 * Аргументы разбираются здесь, а не на каждой дельте: провайдер вправе
 * присылать JSON кусками, и частичный разбор был бы вторым парсером
 * протокола. Ошибка разбора — не молчание: вызов закрывается ошибкой и
 * модель увидит настоящую причину на следующем шаге. */
void append_native_tool_events(const std::vector<LiveTurn::NativeCall>& calls,
                               std::vector<LlmEvent>& events)
{
    if (calls.empty()) return;
    std::vector<LlmEvent> native;
    native.reserve(calls.size() * 4);
    for (const auto& c : calls) {
        if (c.name.empty()) {
            native.push_back(LlmEvent::tool_error(
                c.call_id, "native tool call without a tool name"));
            continue;
        }
        native.push_back(LlmEvent::tool_input_start(c.call_id, c.name));
        if (!c.arguments.empty()) {
            native.push_back(LlmEvent::tool_input_delta(c.call_id, c.arguments));
        }
        json::JsonValue args = json::JsonValue::object();
        if (!c.arguments.empty()) {
            std::string parse_error;
            if (!json::JsonValue::parse(c.arguments, args, &parse_error)) {
                native.push_back(LlmEvent::tool_input_end(c.call_id));
                native.push_back(LlmEvent::tool_error(
                    c.call_id, "native tool arguments are not valid JSON (" +
                                   parse_error + "): " +
                                   text::utf8_prefix(c.arguments, 200)));
                continue;
            }
        }
        native.push_back(LlmEvent::tool_call(c.call_id, c.name, args));
        native.push_back(LlmEvent::tool_input_end(c.call_id));
    }
    const size_t at = events.size() >= 2 ? events.size() - 2 : 0;
    events.insert(events.begin() + static_cast<std::ptrdiff_t>(at),
                  native.begin(), native.end());
}

/* И12.2 (+ И11.14): request_json — параметры генерации активного профиля
 * harness И инструменты для нативного вызова.
 *
 * Это ЕДИНСТВЕННОЕ место, где параметры генерации доезжают до хоста:
 * `llm_chat_stream` шлёт request_json, и хост читает из него
 * temperature/max_tokens/top_p/top_k/stop
 * (src/plugins/plugin_manager.cpp:585). До И11.14 здесь была пустая
 * строка, и четыре поставленных профиля были файлами, которые читает,
 * но не применяет, никто.
 *
 * Пустой результат — НЕ ошибка: профиль не задан, или в нём этих полей
 * нет, и тогда хост берёт свои умолчания. Пустая строка и «{}» для
 * хоста равнозначны, а «{}» вводит в заблуждение при отладке.
 *
 * Копия, а не ссылка: профиль принадлежит состоянию движка, и читать его
 * после отпускания лока — читать из чужой памяти. */
std::string build_request_json()
{
    harness::Profile p;
    std::string error;
    /* Профиля может не быть — и это не мешает слать инструменты:
     * у пустого профиля has_* = false, и поля генерации просто не
     * попадут в запрос. Раньше здесь был ранний выход, который при
     * отсутствии профиля уводил бы и tools тоже. */
    engine().session_profile(&p, &error);

    std::string j = "{";
    bool first = true;
    const auto sep = [&] {
        if (!first) j += ",";
        first = false;
    };
    /* max_tokens — только положительный: хост трактует v > 0 как
     * «применить», а ноль и отрицательное отбросил бы сам (там `if (v >
     * 0)`), но слать их всё равно незачем. */
    if (p.has_max_tokens && p.max_tokens > 0) {
        sep();
        j += "\"max_tokens\":" + std::to_string(p.max_tokens);
    }
    if (p.has_temperature) {
        sep();
        /* Дробное без локали: std::to_string даёт «0.700000», и хост
         * принимает это как число, но печать в лог выглядела бы
         * неопрятно. */
        std::ostringstream os;
        os.imbue(std::locale::classic());
        os << p.temperature;
        j += "\"temperature\":" + os.str();
    } else if (engine().is_cloud_model()) {
        /* И14.7: облачный дефолт — temperature 0. Хост по умолчанию берёт
         * chat.temperature (0.6 из settings.ini), и на сильной модели это
         * лишняя случайность в коде. Профиль важнее (ветка выше), а без
         * профиля у облака ставим 0 — детерминированно, как у opencode.
         * Локальную модель не трогаем: там остаётся хостовый дефолт. */
        sep();
        j += "\"temperature\":0";
    }
    /* И12.2: инструменты для нативного вызова.
     *
     * Слать их, пока нет ОТКАЗА: первая попытка — это и есть проверка, и она
     * стоит ноль дополнительных запросов, потому что идёт на тот же сервер,
     * который и так должен ответить. Молча сразу ничего не слать нельзя —
     * тогда нативный вызов не включался бы никогда, и объявить его
     * «неработающим» было бы неверно.
     *
     * Отказ приходит ключом tools_rejected в ответе хоста и снимает
     * инструменты со СЛЕДУЮЩЕГО хода, а не с текущего: текущий уже ушёл.
     *
     * Список — тот же, что в каталоге промпта (Engine::visible_tools),
     * иначе модель получила бы в промпте один набор, а вызвать другой. */
    if (!engine().native_tools_blocked()) {
        sep();
        j += "\"tools\":" +
             ToolsRegistry::instance().build_tool_specs_json(engine().visible_tools());
    }
    j += "}";
    return first ? std::string() : j;
}

} // namespace

bool LlmClient::fetch(const HostCallbacks& cb, const std::string& sys_prompt,
                      const std::vector<ModelMessage>& history,
                      std::vector<LlmEvent>& out_events,
                      const std::function<void(const LlmEvent&)>& on_event,
int timeout_ms,
                       AbortToken* abort)
{
    /* И11.14: токен отменён ДО зова — ход не начинается вовсе.
     *
     * Без этой проверки отменённый ход всё равно уходил бы провайдеру:
     * ожидание начиналось бы со срезом в 50 мс, за это время хост отвечал
     * (или почти отвечал), и `done` побеждал `aborted` — то есть
     * «стоп» тихо превращался в успешный ход. Проверка найдена
     * проверкой, а не рассуждением: на исходном коде падал
     * `abort_before_the_call_stops_the_turn`.
     *
     * Стоит ли он того: «стоп» нажали, а ход всё равно оплачен провайдеру
     * и разобран циклом как обычный ответ. */
    if (abort && abort->aborted()) {
        out_events.push_back(LlmEvent::aborted("Прервано пользователем"));
        if (on_event) on_event(out_events.back());
        return false;
    }

    /* Нет стриминга (старый хост) — блокирующий путь. Колбэк при этом всё
     * равно получает события, иначе вызывающему пришлось бы держать две
     * ветки поведения, и одна со временем была бы забыта. */
    if (!cb.llm_chat_stream) {
        if (!llm_source::fetch(cb, sys_prompt, history, out_events)) return false;
        if (on_event) {
            for (const LlmEvent& e : out_events) on_event(e);
        }
        return true;
    }

    /* Пустой on_event — НЕ повод отказаться от стриминга. Иначе хост,
     * умеющий только поток, оказался бы непригоден для вызывающего, который
     * событий не хочет (например, в тесте, которому нужен результат): молча
     * уйдя на блокирующий путь, мы бы не заметили, что хост его не умеет.
     *
     * deliver — копия: параметр объявлен как const&, и «подменить колбэк»
     * через него нельзя, а писать вызывающему в двух местах значило бы
     * разойтись при следующей правке. */
    std::function<void(const LlmEvent&)> deliver = on_event;
    if (!deliver) deliver = [](const LlmEvent&) {};

    /* Политика повторов вызова модели (порт opencode ModelRetry).
     *
     * ЗАЧЕМ ЗДЕСЬ, А НЕ В ХОСТЕ. Хост уже повторяет запрос до трёх раз,
     * но останавливается через несколько секунд, а бесплатный тариф
     * отвечает 429 на минуты. opencode на этом месте держит долгий цикл:
     * 10 повторов с потолком 10 с на промежуток, `retry-after` сервера и
     * отдельный часовой бюджет для недоступной сети. Без него первый же
     * 429 после трёх быстрых попыток хоста закрывал задачу, и пользователь
     * видел «провайдер не ответил» там, где opencode дожидался и отвечал.
     *
     * Повторяем ТОЛЬКО ход без значимого вывода: если текст уже напечатан,
     * второй ответ наложился бы на первый в панели стриминга (у
     * авторитетной истории дубля не будет, но зритель увидит мешанину).
     * Это осознанное сужение: opencode умеет переигрывать ход с сохранённым
     * частичным выводом, а у нас для этого нет отмены уже показанного. */
    ModelRetryConfig retry_config;
    {
        const auto& st = engine().state();
        if (st.llm_retry_max_retries >= 0) {
            retry_config.max_retries = st.llm_retry_max_retries;
        }
    }
    ModelRetryPolicy retry_policy(retry_config);
    const double retry_delay_scale = engine().state().llm_retry_delay_scale;

    LlmReply reply;
    std::shared_ptr<LiveTurn> turn;
    for (;;) {
        turn = std::make_shared<LiveTurn>();
        turn->on_event = deliver;
        /*
         * Лок берут ТОЛЬКО колбэки, а ожидание — только для wait_for. Держать
         * лок на время вызова хоста нельзя: хост зовёт on_done синхронно из
         * этого вызова, и on_done, берущий лок, повесил бы ход на себе же.
         * Гонку «on_done успел между вызовом и ожиданием» снимает предикат
         * wait_for, а не удержание лока.
         */
        const bool started = cb.llm_chat_stream(
            sys_prompt, history,
            /* И11.14: параметры генерации активного профиля harness. Раньше
             * здесь была пустая строка, и поля профиля, о которых И9.7
             * писал «применяется на стриминговом пути», не применялись
             * нигде. */
            build_request_json(),
            /* handle приходит до входа в хоста: отменять можно только живой
             * поток, и узнать его handle иначе неоткуда. */
            [turn](void* handle) { turn->host_handle = handle; },
            /* Захват turn ПО ЗНАЧЕНИЮ (копия разделяемого указателя), а не по
             * ссылке. Колбэки живут дольше вызова — это и есть смысл
             * разделяемого владения, и захват по ссылке свёл бы его на нет:
             * после таймаута «поздняя» дельта писала бы в локальную переменную
             * ушедшего кадра. */
            [turn](const char* text, int kind) {
                const std::string s = text ? text : "";
                std::lock_guard<std::mutex> lk(turn->mtx);
                if (kind == 1) on_reasoning_delta(*turn, s);
                else on_text_delta(*turn, s);
            },
            [turn](const char* call_id, const char* tool, const char* fragment) {
                std::lock_guard<std::mutex> lk(turn->mtx);
                on_tool_delta(*turn, call_id, tool, fragment);
            },
            [turn](const std::string& json_text) {
                std::lock_guard<std::mutex> lk(turn->mtx);
                turn->result_json = json_text;
                close_open_blocks(*turn);
                turn->done = true;
                turn->done_cv.notify_all();
            });

        {
            if (!started) {
                /* Хост не запустил поток: on_done не будет. Откатываемся на
                 * блокирующий путь, чтобы ход не потерялся из-за того, что
                 * хост отказал. */
                std::vector<LlmEvent> blocking;
                const bool ok = llm_source::fetch(cb, sys_prompt, history, blocking);
                for (const LlmEvent& e : blocking) deliver(e);
                out_events = std::move(blocking);
                return ok;
            }

            const int wait_ms = timeout_ms > 0 ? timeout_ms : engine().state().llm_timeout_ms;
            std::unique_lock<std::mutex> guard(turn->mtx);
            /* И11.14: ждём ТРИ условия, а не одно.
             *
             * Прежде здесь был `wait_for(..., предикат done)`, а параметр
             * `abort` принимался и не читался нигде: отмена, описанная в
             * шапке llm_client.h, не существовала. «Стоп» посреди хода ждал
             * ответа провайдера до конца — то есть выглядел как «он думает».
             *
             * Почему срез, а не предикат с abort->aborted(): у токена СВОЙ
             * condition_variable, и разбудить чужое ожидание из него нельзя
             * — а ждать приходится именно на done_cv. Поэтому ожидание
             * нарезается срезами и между ними спрашивается токен.
             *
             * Срез — 50 мс: отмена ощущается мгновенно, а ложных
             * пробуждений за минуту ожидания около тысячи, и каждая —
             * lock/unlock на мьютексе токена. Обратная сторона названа прямо:
             * это опрос, и его НЕЛЬЗЯ применять там, где отмена должна
             * будить работу (инструмент ждёт kill по токену — И6.7). Здесь
             * ждать и нечего: ход уже идёт, его прерывание делает хост.
             *
             * Таймаут — по БЕЗДЕЙСТВИЮ, а не по общему времени: любая дельта
             * (текст, reasoning, фрагмент вызова) сбрасывает счётчик. Общий
             * лимит рвал живой поток reasoning-модели на 120-й секунде, и
             * пользователь видел «таймаут LLM-потока», хотя провайдер
             * продолжал отвечать. */
            constexpr int kSliceMs = 50;
            bool finished = false;
            bool aborted = false;
            int idle_ms = 0;
            auto last_activity = turn->last_activity;
            while (idle_ms < wait_ms) {
                const int slice = (wait_ms - idle_ms) < kSliceMs
                                      ? (wait_ms - idle_ms) : kSliceMs;
                /* Без предиката: done будит notify, дельты — нет, но 50-мс
                 * срез и так проверяет last_activity. */
                turn->done_cv.wait_for(guard, std::chrono::milliseconds(slice));
                if (turn->done) {
                    finished = true;
                    break;
                }
                if (abort && abort->aborted()) {
                    aborted = true;
                    break;
                }
                if (turn->last_activity != last_activity) {
                    last_activity = turn->last_activity;
                    idle_ms = 0;
                } else {
                    idle_ms += slice;
                }
            }

            if (aborted) {
                /* Порядок «done важнее отмены» — не из вежливости, а из
                 * безопасности хоста. `aborted` выставляется только в ветке,
                 * где `done` ложно: если on_done уже пришёл, поток ЗАКРЫТ и
                 * handle освобождён host'ом, а `llm_chat_cancel` по нему
                 * обратился бы к освобождённому объекту. Поэтому отменяется
                 * только живой поток — ровно то, что значит «отменять
                 * запрос», и ровно то, чего нельзя сделать с уже пришедшим
                 * ответом.
                 *
                 * Плата названа: если ответ успел прийти в то же окно, что и
                 * «стоп», ход будет обработан как успешный. Это безопасно —
                 * цикл всё равно проверяет abort_requested между шагами и
                 * остановится, то есть лишнего действия агента не будет. */
                /* Ход рвётся НАСТОЯЩИМ отменением запроса, а не «перестаём
                 * ждать»: иначе провайдер продолжал бы жечь деньги и держать
                 * слот, а пользователь — смотреть на «печать», которой уже
                 * никто не слушает.
                 *
                 * handle берётся ПОД локом и обнуляется: хост зовёт on_done
                 * уже после отмены, и второй отменяющий вызов по тому же
                 * handle был бы вызовом освобождённого объекта.
                 *
                 * Порядок «сначала флаг, потом unlock» обязателен: пока
                 * ждёт on_done, он берёт тот же лок, и отмена, сделанная
                 * после unlock, оставила бы колбэк дописывать в UI. */
                void* handle = turn->host_handle;
                turn->host_handle = nullptr;
                turn->abandoned.store(true);
                guard.unlock();
                if (handle && cb.llm_chat_cancel) cb.llm_chat_cancel(handle);
                /* Вид сбоя — Aborted, а не Provider: «стоп» не повторяют, а
                 * «провайдер не ответил» повторяют (И6.8). */
                out_events.push_back(LlmEvent::aborted("Прервано пользователем"));
                return false;
            }

            if (!finished) {
                /* Хост не закрыл поток и данных не было wait_ms подряд.
                 * Поток может прийти и позже, поэтому он помечается
                 * брошенным: иначе «печать» продолжилась бы в UI после того,
                 * как цикл ушёл дальше. */
                turn->abandoned.store(true);
                out_events.push_back(LlmEvent::provider_error(
                    "таймаут LLM-потока: нет данных от провайдера за " +
                    std::to_string(wait_ms) + " мс"));
                return false;
            }
        }

        /* Отказ провайдера разбирается ЗДЕСЬ, а не через reply_to_events: тот
         * про поле error не знает вовсе — он раскладывает успешный ответ. На
         * блокирующем пути это делает llm_source::fetch, и если бы стриминг
         * молчал, провайдерская ошибка превратилась бы в пустой успешный ход:
         * ровно тот дефект, из-за которого И6.1 ввёл ok в on_done. */
        reply = reply_from_result(turn->result_json);
        if (!reply.error.empty()) {
            const ProviderFailure failure = classify_provider_failure(reply.error);
            /* Значимый вывод уже ушёл зрителю — повтор наложил бы второй ответ
             * на первый. Отказ по контексту, ключу и фильтру не повторяется
             * по построению (это решает классификатор, не этот цикл). */
            const bool may_retry = failure.retryable && !turn->saw_meaningful;
            /* `retry-after` через ABI сегодня не приходит, но поле читается:
             * хост, который его отдаст, начнёт управлять паузами без правок
             * здесь (то же соглашение, что у blocking-пути в llm_slots.cpp). */
            const int server_ms = json::int_(turn->result_json, "retry_after_ms");
            thread_local std::mt19937 retry_rng(std::random_device{}());
            std::uniform_real_distribution<double> roll(0.0, 1.0);
            const std::optional<ModelRetryDecision> decision = retry_policy.next(
                may_retry, reply.error, server_ms > 0 ? server_ms : -1,
                monotonic_now_ms(), roll(retry_rng));
            if (!decision) {
                out_events.push_back(LlmEvent::provider_error(reply.error));
                return false;
            }
            /* Уведомление — в ленту событий: повтор, о котором не сказано,
             * выглядит как зависание. */
            engine().push_event(
                AgentEvent::Retry,
                retry_notice(reply.error, failure.kind, decision->attempt - 2,
                             retry_config.max_retries + 1, decision->delay_ms));
            /* И12.6: тот же повтор — в историю сессии, чтобы причина и
             * пауза пережили перезапуск (лента событий — нет). */
            engine().record_retry(decision->attempt, decision->delay_ms,
                                  reply.error);
            /* Неудавшаяся попытка бросается до сна: хост может прислать
             * позднюю дельту уже после того, как мы ушли на следующую, и она
             * дописала бы текст чужого хода. */
            turn->abandoned.store(true);
            const int total_ms = static_cast<int>(
                static_cast<double>(decision->delay_ms) *
                (retry_delay_scale < 0.0 ? 0.0 : retry_delay_scale));
            for (int waited = 0; waited < total_ms; waited += 100) {
                if (abort && abort->aborted()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(
                    std::min(100, total_ms - waited)));
            }
            if (abort && abort->aborted()) {
                out_events.push_back(LlmEvent::aborted("Прервано пользователем"));
                return false;
            }
            continue;
        }
        break;
    } // for (;;) — попытки вызова модели

    /* Нативные вызовы собраны из дельт. Копия под локом: колбэк хоста
     * мог ещё дописывать, а читать чужой вектор без лока — гонка. */
    std::vector<LiveTurn::NativeCall> native_calls;
    {
        std::lock_guard<std::mutex> lk(turn->mtx);
        native_calls = turn->native_calls;
    }
    /* Провайдер при нативном вызове может прислать stop вместо tool-calls.
     * Без этой правки ход с вызовом выглядел бы финальным ответом: цикл
     * закрыл бы задачу, а инструмент не выполнил. */
    if (!native_calls.empty() &&
        (reply.finish_reason.empty() || reply.finish_reason == "stop")) {
        reply.finish_reason = "tool-calls";
    }

    /* И12.2: отказ по tools — сюда, ДО разбора ответа. Это НЕ ошибка хода:
     * ход состоялся, провайдер просто не умеет нативный вызов и ответил
     * текстом. Записать это в историю значило бы показать модели ошибку
     * там, где её нет, и человек узнал бы о выключенном нативном вызове
     * из пустого сообщения. */
    /* Отсутствие ключа — не «не отвергли», а «не слали»: сбрасывать
     * выключение нативного вызова по такому ответу нельзя, иначе шаг,
     * который мы намеренно вели текстом, снова включил бы tools. */
    if (reply.tools_reported) {
        engine().note_tools_rejected(reply.tools_rejected);
    }
    /* И12.x: реальная модель из ответа → семейство для следующих ходов. */
    if (!reply.resolved_model.empty()) {
        engine().note_resolved_model(reply.resolved_model);
    }

    /* И12.2: подтверждение нативного вызова.
     *
     * Здесь, а не в цикле агента, потому что ТОЛЬКО этот класс видел
     * on_tool_delta — то есть дельты вызова, которые присылает провайдер.
     * Разобранный текстовый блок попадает в tool_calls() точно так же, и в
     * цикле эти два неразличимы: там оба уже готовые вызовы.
     *
     * Именно поэтому подтверждение нельзя поручать разбору ответа: блок
     * wp_action, написанный моделью текстом, выглядел бы как доказательство
     * нативного вызова, и со второго-третьего хода промпт перестал бы
     * требовать блок — то есть единственный способ позвать инструмент
     * исчез бы у модели, которая его использовала. */
    if (turn->saw_native_tool) engine().note_native_tool_seen();

    /* Авторитетная последовательность — из финального ответа тем же
     * разбором, что и на блокирующем пути. Разбор один, поэтому разойтись
     * эти пути не могут; предпросмотр в on_event для этого не годится
     * (блок вызова в нём ещё не вырезан).
     *
     * Нативные вызовы добавляются ПОСЛЕ, но вставляются ПЕРЕД закрытием
     * шага (см. append_native_tool_events): их нет в reply.content, и без
     * этого шага цикл получал ход без вызова — ровно то, из-за чего
     * нативный режим выключался на particle-1. */
    llm_source::reply_to_events(reply, out_events);
    /* Если в тексте уже был разобран wp_action, второй (нативный) вызов
     * того же хода был бы дублем с тем же call_id. Текст — запасной путь,
     * нативный — основной; дублировать нельзя ни тот, ни другой. */
    bool text_call_found = false;
    for (const LlmEvent& e : out_events) {
        if (e.is(LlmEventKind::ToolCall)) { text_call_found = true; break; }
    }
    if (!text_call_found) append_native_tool_events(native_calls, out_events);
    return true;
}

} // namespace coder
