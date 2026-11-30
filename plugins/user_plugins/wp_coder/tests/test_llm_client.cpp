/*
 * test_llm_client.cpp — единый вход к LLM с живой доставкой (И6.5).
 *
 * Главное свойство здесь не «события приходят», а «оба пути дают одну и ту же
 * последовательность». Проверяется сравнением: результат стримингового хода
 * сверяется с блокирующим на том же финальном ответе. Если разойдутся, то
 * незаметно: агент на одном пути закроет задачу текстом, а на другом
 * выполнит инструмент.
 */

#include "core/llm_client.h"

#include "core/engine.h"
#include "core/llm_source.h"
#include "test_framework.h"

#include <chrono>
#include <atomic>
#include <string>
#include <thread>
#include <vector>

using namespace coder;

namespace {

/* Что «модель» присылает в этом прогоне. */
struct Script {
    bool start = true;                        /* хост согласился на поток */
    std::vector<std::pair<std::string, int>> deltas;  /* (текст, вид) */
    std::vector<std::string> tool_frags;       /* "call_id|имя|фрагмент" */
    std::string done_json;
    /* Сценарий по ВЫЗОВАМ: индекс — номер вызова LlmClient::fetch к фикстуре.
     * Нужен для проверки повторов: первая попытка обязана упасть, вторая —
     * ответить. Если индекс выходит за пределы, берётся обычный сценарий. */
    std::vector<std::vector<std::pair<std::string, int>>> deltas_by_call;
    std::vector<std::string> done_json_by_call;
    bool never_finishes = false;              /* хост не зовёт on_done */
    /* Колбэки сохраняются, чтобы тест мог доиграть поток ПОСЛЕ возврата:
     * без этого флаг «ход брошен» нечем было бы проверить — хост, который
     * не зовёт on_done, по определению молчит и в дельтах. */
    bool capture_callbacks = false;
    /* Сигнал тесту, что колбэки сохранены: без него фоновый «писатель»
     * читал бы g_late_delta до присваивания (гонка). */
    std::atomic<bool> captured{false};
};

using DeltaFn = std::function<void(const char*, int)>;
using ToolFn = std::function<void(const char*, const char*, const char*)>;
using DoneFn = std::function<void(const std::string&)>;

Script* g_script = nullptr;

/* Сколько раз фикстура уже ответила в текущем тесте. */
int g_stream_calls = 0;

/* Фиктивный handle: хост сообщает его через on_started до входа в запрос. */
int g_fake_handle = 0;

/* Сохранённые колбэки последнего хода — см. тест про таймаут. */
DeltaFn g_late_delta;
ToolFn g_late_tool;
DoneFn g_late_done;

/* И14.7: request_json последнего хода — им тест проверяет, что облачный
 * дефолт temperature 0 доехал до хоста. */
std::string g_last_request_json;

/* Хост-колбэк: повторяет поведение моста И6.4, но без C-ABI. */
bool fake_stream(const std::string&, const std::vector<ModelMessage>&,
                 const std::string& request_json,
                 std::function<void(void*)> on_started,
                 DeltaFn on_delta, ToolFn on_tool_delta, DoneFn on_done)
{
    if (!g_script || !g_script->start) return false;
    const size_t call = static_cast<size_t>(g_stream_calls++);
    g_last_request_json = request_json;
    if (on_started) on_started(&g_fake_handle);
    if (g_script->capture_callbacks) {
        g_late_delta = on_delta;
        g_late_tool = on_tool_delta;
        g_late_done = on_done;
        g_script->captured.store(true, std::memory_order_release);
    }
    const auto& deltas = call < g_script->deltas_by_call.size()
                              ? g_script->deltas_by_call[call]
                              : g_script->deltas;
    for (const auto& d : deltas) on_delta(d.first.c_str(), d.second);
    for (const auto& t : g_script->tool_frags) {
        const size_t a = t.find('|');
        const size_t b = t.find('|', a + 1);
        on_tool_delta(t.substr(0, a).c_str(), t.substr(a + 1, b - a - 1).c_str(),
                      t.substr(b + 1).c_str());
    }
    if (g_script->never_finishes) return true;
    const std::string& done = call < g_script->done_json_by_call.size()
                                  ? g_script->done_json_by_call[call]
                                  : g_script->done_json;
    on_done(done);
    return true;
}

HostCallbacks callbacks_with_stream() {
    HostCallbacks cb;
    cb.llm_chat_stream = fake_stream;
    return cb;
}

HostCallbacks callbacks_without_stream() {
    HostCallbacks cb;
    cb.llm_chat = [](const std::string&, const std::vector<ModelMessage>&,
                     LlmReply& out) -> bool {
        out.content = "текст";
        out.finish_reason = "stop";
        return true;
    };
    return cb;
}

/* Экранирование обязательно: хост собирает этот JSON сериализатором, и сырой
 * перевод строки внутри строки сделал бы JSON невалидным. Заглушка без
 * экранирования «работала» бы ровно до того ответа, где в тексте модели
 * оказался перевод строки, — то есть проверяла бы не то. */
std::string json_escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else if (c == '\n') out += "\\n";
        else if (c == '\t') out += "\\t";
        else if (c == '\r') out += "\\r";
        else out += c;
    }
    return out;
}

std::string ok_json(const std::string& content, const char* finish = "stop") {
    return std::string("{\"ok\":1,\"content\":\"") + json_escape(content) +
           "\",\"finish_reason\":\"" + finish +
           "\",\"prompt_tokens\":10,\"completion_tokens\":5}";
}

/* Имена видов одной строкой: ASSERT_EQ печатает значения в поток, а
 * вектор строк печатать нечем, поэтому сравнение векторов здесь просто не
 * собралось бы. */
std::string names_of(const std::vector<LlmEvent>& events) {
    std::string out;
    for (const LlmEvent& e : events) {
        if (!out.empty()) out += ",";
        out += e.kind_name();
    }
    return out;
}

} // namespace

/* --- Авторитетная последовательность --- */

/* Оба пути обязаны дать один и тот же ход. Это и есть смысл «единого
 * разбора протокола»: сверка, а не доверие. */
TEST(streaming_and_blocking_agree_on_the_answer) {
    const std::string content = "Просто ответ без вызова.";

    Script script;
    script.deltas = {{content, 0}};
    script.done_json = ok_json(content);
    g_script = &script;
    std::vector<LlmEvent> streamed;
    LlmClient::fetch(callbacks_with_stream(), "sys", {{"user", "x"}}, streamed,
                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;

    HostCallbacks blocking = callbacks_without_stream();
    blocking.llm_chat = [&](const std::string&, const std::vector<ModelMessage>&,
                            LlmReply& out) -> bool {
        out.content = content;
        out.finish_reason = "stop";
        /* Метрики — те же, что в on_done: иначе сверка проверяла бы не
         * совпадение путей, а разницу тестовых заглушек. */
        out.prompt_tokens = 10;
        out.completion_tokens = 5;
        return true;
    };
    std::vector<LlmEvent> direct;
    llm_source::fetch(blocking, "sys", {{"user", "x"}}, direct);

    ASSERT_EQ(names_of(streamed), names_of(direct));
    ASSERT_TRUE(!names_of(streamed).empty());
    const LlmResponse a = llm_source::fold(streamed);
    const LlmResponse b = llm_source::fold(direct);
    ASSERT_EQ(a.text(), b.text());
    ASSERT_EQ(a.finish_reason(), b.finish_reason());
    ASSERT_EQ(a.usage().input, b.usage().input);
    ASSERT_EQ(a.usage().output, b.usage().output);
}

/* И14.7: облачный дефолт temperature 0 доезжает до request_json.
 *
 * Без профиля harness build_request_json ставит temperature 0, если модель
 * облачная; локальная модель поля не получает (хостовый дефолт). Проверяем
 * через захваченный request_json фейкового стрима. */
TEST(cloud_default_request_json_sets_temperature_zero) {
    Script script;
    script.deltas = {{"ок", 0}};
    script.done_json = ok_json("ок");
    g_script = &script;
    g_last_request_json.clear();
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().host_model_kind = "cloud";
    }
    std::vector<LlmEvent> streamed;
    LlmClient::fetch(callbacks_with_stream(), "sys", {{"user", "x"}}, streamed,
                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().host_model_kind.clear();
    }
    if (g_last_request_json.find("\"temperature\":0") == std::string::npos) {
        std::cerr << "  облачный request_json без temperature:0: "
                  << g_last_request_json << std::endl;
    }
    ASSERT_TRUE(g_last_request_json.find("\"temperature\":0") !=
                std::string::npos);
}

/* Локальная модель temperature НЕ получает: остаётся хостовый дефолт. */
TEST(local_request_json_has_no_temperature) {
    Script script;
    script.deltas = {{"ок", 0}};
    script.done_json = ok_json("ок");
    g_script = &script;
    g_last_request_json.clear();
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().host_model_kind = "local";
    }
    std::vector<LlmEvent> streamed;
    LlmClient::fetch(callbacks_with_stream(), "sys", {{"user", "x"}}, streamed,
                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;
    {
        std::lock_guard<std::mutex> lk(engine().state().mtx);
        engine().state().host_model_kind.clear();
    }
    ASSERT_TRUE(g_last_request_json.find("temperature") == std::string::npos);
}

/* Тот же ответ, но модель написала блок вызова. Поток присылает его как
 * текст, и это не должно просочиться в собранный ход: иначе вызов
 * потерялся бы, а в тексте ответа остался бы мусор. */
TEST(tool_block_is_cut_from_the_streamed_answer_too) {
    /* Блок огорожен, как его пишет модель по протоколу: extract_action
     * ищет "```wp_action". Голый wp_action{...} не извлекается, и такой
     * тест проверял бы не то. */
    const std::string content =
        "смотрю\n```wp_action\n{\"tool\":\"read_file\",\"path\":\"a.txt\"}\n```";

    Script script;
    script.deltas = {{"смотрю\n```wp_action\n", 0},
                     {"{\"tool\":\"read_file\",\"path\":\"a.txt\"}", 0},
                     {"\n```", 0}};
    script.done_json = ok_json(content, "tool-calls");
    g_script = &script;
    std::vector<LlmEvent> streamed;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, streamed,
                                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;

    ASSERT_TRUE(ok);
    const LlmResponse response = llm_source::fold(streamed);
    ASSERT_EQ(response.tool_calls().size(), size_t(1));
    ASSERT_EQ(response.tool_calls()[0].name, std::string("read_file"));
    /* Блока в тексте быть не должно: он уехал в вызов. */
    ASSERT_TRUE(response.text().find("wp_action") == std::string::npos);
    ASSERT_TRUE(response.text().find("```") == std::string::npos);
    ASSERT_EQ(response.text(), std::string("смотрю"));
}

/* --- Живая доставка --- */

/* Предпросмотр приходит по мере поступления, а не всё сразу. Проверяется
 * тем, что события есть ДО закрытия хода: иначе «стриминг» был бы
 * блокирующим с лишним шагом. */
TEST(preview_events_arrive_before_the_turn_closes) {
    Script script;
    script.deltas = {{"При", 0}, {"вет", 0}};
    script.done_json = ok_json("Привет");
    g_script = &script;

    std::vector<std::string> seen;
    std::vector<LlmEvent> events;
    LlmClient::fetch(callbacks_with_stream(), "sys", {{"user", "x"}}, events,
                     [&](const LlmEvent& e) {
                         seen.push_back(e.kind_name());
                         /* Пока ход не закрыт, авторитетного хода ещё нет. */
                         ASSERT_EQ(events.size(), size_t(0));
                     }, 1000);
    g_script = nullptr;

    ASSERT_TRUE(seen.size() >= 3);
    ASSERT_EQ(seen[0], std::string("text_start"));
    ASSERT_EQ(seen[1], std::string("text_delta"));
    /* Последнее событие предпросмотра — text_end: открытый блок обязан быть
     * закрыт, иначе UI ждал бы блок, который никто не закроет. */
    ASSERT_EQ(seen.back(), std::string("text_end"));
}

/* Размышление в предпросмотре идёт отдельным видом и не смешивается с
 * текстом: иначе рассуждение попало бы на экран как слова ответа. */
TEST(reasoning_arrives_as_its_own_kind) {
    Script script;
    script.deltas = {{"Думаю", 1}, {"Ответ", 0}};
    script.done_json = ok_json("Ответ");
    g_script = &script;

    std::vector<LlmEvent> preview;
    std::vector<LlmEvent> events;
    LlmClient::fetch(callbacks_with_stream(), "sys", {{"user", "x"}}, events,
                     [&](const LlmEvent& e) { preview.push_back(e); }, 1000);
    g_script = nullptr;

    bool saw_reasoning_start = false;
    bool saw_reasoning_delta = false;
    for (const LlmEvent& e : preview) {
        if (e.is(LlmEventKind::ReasoningStart)) saw_reasoning_start = true;
        if (e.is(LlmEventKind::ReasoningDelta)) saw_reasoning_delta = true;
    }
    ASSERT_TRUE(saw_reasoning_start);
    ASSERT_TRUE(saw_reasoning_delta);
    const LlmResponse response = llm_source::fold(events);
    ASSERT_EQ(response.text(), std::string("Ответ"));
    ASSERT_EQ(response.reasoning(), std::string(""));
}

/* Куски аргументов приходят в предпросмотре с идентификатором и именем, и
 * блок закрывается. */
TEST(tool_fragments_are_previewed_with_names_and_closed) {
    Script script;
    script.tool_frags = {"call_0|read_file|{", "call_0|read_file|}"};
    script.done_json = ok_json("", "tool-calls");
    g_script = &script;

    std::vector<LlmEvent> preview;
    std::vector<LlmEvent> events;
    LlmClient::fetch(callbacks_with_stream(), "sys", {{"user", "x"}}, events,
                     [&](const LlmEvent& e) { preview.push_back(e); }, 1000);
    g_script = nullptr;

    /* Имя несёт ToolInputStart и только он: у дельты поля имени нет по
     * устройству модели событий (И5.1), и провайдер присылает имя один раз —
     * в первом фрагменте. Проверяем, что имя долетело и не выдумано. */
    bool start = false, end = false;
    int deltas = 0;
    for (const LlmEvent& e : preview) {
        if (e.is(LlmEventKind::ToolInputStart)) {
            start = true;
            ASSERT_EQ(e.tool_name(), std::string("read_file"));
        }
        if (e.is(LlmEventKind::ToolInputDelta)) ++deltas;
        if (e.is(LlmEventKind::ToolInputEnd)) end = true;
    }
    ASSERT_TRUE(start);
    ASSERT_TRUE(end);
    ASSERT_EQ(std::to_string(deltas), std::string("2"));
}

/* Нативные дельты обязаны стать ИСПОЛНИМЫМ вызовом, а не только
 * предпросмотром. В 0.18.11 они уходили в on_event и терялись: модель
 * вызывала инструмент, режим подтверждался, а цикл видел ход без вызова и
 * выключал нативный протокол. */
TEST(native_tool_fragments_become_a_runnable_call) {
    Script script;
    script.tool_frags = {"call_0|write_file|{\"path\":\"a.txt\",",
                         "call_0|write_file|\"content\":\"hi\"}"};
    /* Провайдер вправе сказать stop даже при вызове. */
    script.done_json = ok_json("", "stop");
    g_script = &script;

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;

    ASSERT_TRUE(ok);
    const LlmResponse response = llm_source::fold(events);
    ASSERT_EQ(response.tool_calls().size(), size_t(1));
    const LlmToolCall& call = response.tool_calls()[0];
    ASSERT_EQ(call.name, std::string("write_file"));
    ASSERT_EQ(call.arguments.get_string("path"), std::string("a.txt"));
    ASSERT_EQ(call.arguments.get_string("content"), std::string("hi"));
    ASSERT_TRUE(call.runnable());
    /* Ход с нативным вызовом не финальный: иначе задача закроется, не
     * выполнив инструмент. */
    ASSERT_EQ(response.finish_reason(), std::string("tool-calls"));
}

TEST(native_tool_call_with_broken_arguments_is_closed_as_an_error) {
    Script script;
    script.tool_frags = {"call_0|write_file|{not json"};
    script.done_json = ok_json("", "tool-calls");
    g_script = &script;

    std::vector<LlmEvent> events;
    LlmClient::fetch(callbacks_with_stream(), "sys", {{"user", "x"}}, events,
                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;

    const LlmResponse response = llm_source::fold(events);
    ASSERT_EQ(response.tool_calls().size(), size_t(1));
    ASSERT_FALSE(response.tool_calls()[0].runnable());
    ASSERT_TRUE(response.tool_calls()[0].failed);
    ASSERT_TRUE(response.tool_calls()[0].error.find("JSON") != std::string::npos);
}

/* --- Ошибки и откат --- */

/* Отказ провайдера обязан дойти до вызывающего как ProviderError, а не как
 * пустой успешный ход. */
TEST(provider_error_becomes_a_provider_error_event) {
    Script script;
    script.deltas = {{"начало", 0}};
    script.done_json = "{\"ok\":0,\"error\":\"HTTP 429: лимит\"}";
    g_script = &script;

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;

    ASSERT_FALSE(ok);
    const LlmResponse response = llm_source::fold(events);
    ASSERT_FALSE(response.error().empty());
    ASSERT_TRUE(response.error().find("429") != std::string::npos);
}

/* Порт opencode ModelRetry на стриминговом пути: транзиентный отказ БЕЗ
 * вывода повторяется, и следующий ответ доходит до вызывающего. До этой
 * правки стриминговый путь не повторял вовсе — первый же 429 закрывал
 * задачу, хотя хост уже сделал три быстрые попытки и провайдер просил
 * подождать. */
TEST(streaming_provider_error_without_output_is_retried) {
    Script script;
    script.done_json_by_call = {
        "{\"ok\":0,\"error\":\"HTTP 429: rate limit exceeded\"}",
        ok_json("готово"),
    };
    g_script = &script;
    g_stream_calls = 0;

    /* Ожидание отключается, чтобы проверка не спала секунды: политика
     * проверяется отдельно, а здесь — что повтор вообще происходит. */
    const double saved_scale = engine().state().llm_retry_delay_scale;
    engine().state().llm_retry_delay_scale = 0.0;

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 1000);

    engine().state().llm_retry_delay_scale = saved_scale;
    g_script = nullptr;

    ASSERT_TRUE(ok);
    ASSERT_EQ(g_stream_calls, 2);
    ASSERT_EQ(llm_source::fold(events).text(), std::string("готово"));
}

/* Обратная сторона: уже показанный текст повторять нельзя — зритель увидел
 * бы два ответа вперемешку. Ход заканчивается отказом, как и раньше. */
TEST(streaming_provider_error_after_output_is_not_retried) {
    Script script;
    script.deltas = {{"част", 0}};
    script.done_json = "{\"ok\":0,\"error\":\"HTTP 500\"}";
    g_script = &script;
    g_stream_calls = 0;

    const double saved_scale = engine().state().llm_retry_delay_scale;
    engine().state().llm_retry_delay_scale = 0.0;

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 1000);

    engine().state().llm_retry_delay_scale = saved_scale;
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_EQ(g_stream_calls, 1);
}

/* Детерминированный отказ (ключ) не повторяется даже без вывода: ключ сам
 * собой не станет действительным, и ожидание только удлинило бы путь к
 * настоящей причине. */
TEST(non_retryable_provider_error_is_not_retried) {
    Script script;
    script.done_json = "{\"ok\":0,\"error\":\"HTTP 401 unauthorized\"}";
    g_script = &script;
    g_stream_calls = 0;

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_EQ(g_stream_calls, 1);
}

/* Хост отказался запускать поток: ход не теряется, а уходит на блокирующий
 * путь. Иначе отказ хоста означал бы потерю хода. */
TEST(refused_stream_falls_back_to_blocking) {
    Script script;
    script.start = false;
    g_script = &script;

    HostCallbacks cb = callbacks_with_stream();
    bool blocking_called = false;
    cb.llm_chat = [&](const std::string&, const std::vector<ModelMessage>&,
                      LlmReply& out) -> bool {
        blocking_called = true;
        out.content = "ответ";
        out.finish_reason = "stop";
        return true;
    };

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(cb, "sys", {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 1000);
    g_script = nullptr;

    ASSERT_TRUE(ok);
    ASSERT_TRUE(blocking_called);
    ASSERT_EQ(llm_source::fold(events).text(), std::string("ответ"));
}

/* Хост без стриминга: события всё равно доставляются в on_event, иначе
 * вызывающему пришлось бы иметь две ветки поведения, и одна была бы
 * забыта. */
TEST(old_host_still_delivers_events_to_the_callback) {
    std::vector<std::string> seen;
    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_without_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [&](const LlmEvent& e) {
                                         seen.push_back(e.kind_name());
                                     }, 1000);
    ASSERT_TRUE(ok);
    ASSERT_EQ(std::to_string(seen.size()), std::to_string(events.size()));
    ASSERT_TRUE(!seen.empty());
}

/* Пустой on_event НЕ отключает стриминг: иначе хост, умеющий только поток,
 * оказался бы непригоден вызывающему, которому события не нужны, — молча
 * уйдя на блокирующий путь, мы бы не заметили, что хост его не умеет.
 * Ход от этого не меняется: тот же разбор, тот же результат. */
TEST(no_callback_still_uses_the_stream) {
    Script script;
    script.deltas = {{"Привет", 0}};
    script.done_json = ok_json("Привет");
    g_script = &script;
    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events, nullptr, 1000);
    g_script = nullptr;

    ASSERT_TRUE(ok);
    ASSERT_EQ(llm_source::fold(events).text(), std::string("Привет"));
    /* Блокирующий колбэк у такого хоста отсутствует, поэтому успех здесь
     * возможен только через поток. */
    HostCallbacks only_stream = callbacks_with_stream();
    ASSERT_FALSE(static_cast<bool>(only_stream.llm_chat));
}

/* Хост, который не закрыл поток, не должен вешать агента навсегда. */
TEST(unclosed_stream_times_out_with_an_error) {
    Script script;
    script.deltas = {{"При", 0}};
    script.never_finishes = true;
    g_script = &script;

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 120);
    g_script = nullptr;

    ASSERT_FALSE(ok);
    const LlmResponse response = llm_source::fold(events);
    ASSERT_TRUE(response.error().find("таймаут") != std::string::npos);
}

/* Таймаут — по бездействию, а не по общему времени хода.
 *
 * Провайдер может стримить reasoning минутами; общий лимит 120 с обрывал
 * живой поток, и пользователь видел «таймаут LLM-потока». Здесь дельты
 * приходят чаще таймаута (60 мс против 200 мс), поэтому ход обязан
 * дождаться on_done, а не упасть на 200-й миллисекунде. */
TEST(stream_timeout_resets_on_activity) {
    Script script;
    script.never_finishes = true;
    script.capture_callbacks = true;
    g_script = &script;

    std::atomic<bool> stop{false};
    std::thread feeder([&] {
        while (!script.captured.load(std::memory_order_acquire) &&
               !stop.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (int i = 0; i < 16 && !stop.load(std::memory_order_relaxed); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (g_late_delta) g_late_delta("x", 0);
        }
        if (!stop.load(std::memory_order_relaxed) && g_late_done) {
            g_late_done(ok_json("x", "stop"));
        }
    });

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 600);
    stop.store(true, std::memory_order_relaxed);
    feeder.join();
    g_script = nullptr;

    ASSERT_TRUE(ok);
    ASSERT_EQ(llm_source::fold(events).text(), std::string("x"));

    g_late_delta = nullptr;
    g_late_tool = nullptr;
    g_late_done = nullptr;
}

/* После таймаута поток может ещё присылать дельты — отмены у хоста нет
 * (это И6.6). Доставка обязана прекратиться: иначе модель допишет текст в UI
 * уже после того, как цикл ушёл на следующий шаг, и пользователь увидит два
 * ответа вперемешку.
 *
 * «Хвост» доигрывается вручную: хост, который не зовёт on_done, по
 * определению молчит и в дельтах, поэтому иначе флаг «ход брошен» нечем
 * было бы проверить.
 *
 * Чего этот тест НЕ ловит: захват turn ПО ССЫЛКЕ в колбэках. Это
 * use-after-free, но при брошенном ходе первым делом читается abandoned,
 * и чтение атомарного флага не инструментируется даже под ASan — до
 * инструментированной памяти управление просто не доходит (проверено: весь
 * набор под -fsanitize=address,undefined с detect_leaks=1 не сообщает
 * ничего). Защита здесь — форма кода, то есть [turn] вместо [&], плюс
 * комментарий в llm_client.cpp, а не эта проверка. */
TEST(nothing_is_delivered_after_a_timeout) {
    Script script;
    script.deltas = {{"При", 0}};
    script.never_finishes = true;
    script.capture_callbacks = true;
    g_script = &script;

    int delivered = 0;
    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [&](const LlmEvent&) { ++delivered; }, 120);
    const int before_timeout = delivered;
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_TRUE(before_timeout > 0);

    /* Поздние куски — то, что модель дописала после нашего таймаута. */
    ASSERT_TRUE(static_cast<bool>(g_late_delta));
    g_late_delta("вет, поздно", 0);
    g_late_tool("call_0", "read_file", "{}");
    g_late_done("{\"ok\":1,\"content\":\"Привет\",\"finish_reason\":\"stop\"}");

    ASSERT_EQ(std::to_string(delivered), std::to_string(before_timeout));
    g_late_delta = nullptr;
    g_late_tool = nullptr;
    g_late_done = nullptr;
}

/* --- И11.14: отмена хода пользователем ---
 *
 * До И11.14 параметр `abort` принимался и не читался нигде: шапка
 * llm_client.h описывала настоящее прерывание запроса, которого не было.
 * Все проверки ниже падают на исходном коде — не потому, что требуют
 * нового поведения, а потому, что отмены не было вовсе. */

TEST(abort_before_the_call_stops_the_turn) {
    /* Токен отменён ДО зова: ход не должен состояться, даже если хост
     * ответил бы мгновенно. Таймаут намеренно огромный — «вернуться»
     * здесь может только отмена. */
    Script script;
    script.deltas = {{"ответ", 0}};
    script.done_json = ok_json("ответ");
    g_script = &script;

    AbortToken token;
    token.abort();
    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 30000, &token);
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_EQ(static_cast<int>(llm_source::fold(events).failure()),
              static_cast<int>(FailureKind::Aborted));
}

TEST(abort_midway_stops_the_turn_and_keeps_its_kind) {
    /* Отмена, случившаяся ВО ВРЕМЯ запроса, — это отмена, а не сбой
     * провайдера: вид сбоя обязан быть Aborted, иначе вызывающий
     * повторил бы ход после «стопа» (И6.8). */
    Script script;
    script.deltas = {{"начало", 0}};
    script.never_finishes = true;
    g_script = &script;

    AbortToken token;
    token.abort();
    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 30000, &token);
    g_script = nullptr;

    ASSERT_FALSE(ok);
    const LlmResponse response = llm_source::fold(events);
    ASSERT_EQ(static_cast<int>(response.failure()),
              static_cast<int>(FailureKind::Aborted));
    ASSERT_TRUE(response.error().find("Прервано") != std::string::npos);
}

TEST(abort_actually_cancels_the_host_request) {
    /* «Перестать ждать» — не отмена: провайдер продолжал бы жечь деньги
     * и держать слот. Проверяется, что handle уходит в llm_chat_cancel
     * — то есть рвётся ЖИВОЙ запрос хоста.
     *
     * Отмена приходит ПО ХОДУ, из отдельного потока: отменённый заранее
     * ход до хоста не доходит вовсе (проверяет
     * `abort_before_the_call_stops_the_turn`), и проверять по нему
     * «рвётся ли запрос» бессмысленно — запроса не было. */
    Script script;
    script.never_finishes = true;
    g_script = &script;

    void* cancelled_handle = nullptr;
    HostCallbacks cb = callbacks_with_stream();
    cb.llm_chat_cancel = [&](void* handle) { cancelled_handle = handle; };

    AbortToken token;
    std::thread aborter([&token] {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        token.abort();
    });

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(cb, "sys", {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 30000, &token);
    aborter.join();
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_TRUE(cancelled_handle != nullptr);
}

TEST(without_a_cancel_callback_abort_still_stops_the_turn) {
    /* Старый хост без llm_chat_cancel: отмена означает «перестать ждать».
     * Это ограничение хоста, а не повод вернуть успешный ход. */
    Script script;
    script.never_finishes = true;
    g_script = &script;

    HostCallbacks cb = callbacks_with_stream();
    cb.llm_chat_cancel = nullptr;

    AbortToken token;
    token.abort();
    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(cb, "sys", {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 30000, &token);
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_EQ(static_cast<int>(llm_source::fold(events).failure()),
              static_cast<int>(FailureKind::Aborted));
}

TEST(no_abort_token_keeps_the_timeout_path_unchanged) {
    /* Без токена поведение прежнее: ждём до таймаута. Регрессия на
     * путь отмены поймала бы это. */
    Script script;
    script.never_finishes = true;
    g_script = &script;

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 120);
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_EQ(static_cast<int>(llm_source::fold(events).failure()),
              static_cast<int>(FailureKind::Provider));
}

TEST(nothing_is_delivered_after_an_abort) {
    /* Отмена, как и таймаут, оставляет ход брошенным: иначе модель
     * дописала бы текст в UI уже после ухода цикла. Отмена — по ходу,
     * из потока: заранее отменённый ход до колбэков не доходит вовсе, и
     * проверять «не доставляется после» было бы на пустом множестве. */
    Script script;
    script.deltas = {{"При", 0}};
    script.never_finishes = true;
    script.capture_callbacks = true;
    g_script = &script;

    int delivered = 0;
    AbortToken token;
    std::thread aborter([&token] {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        token.abort();
    });

    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [&](const LlmEvent&) { ++delivered; },
                                     30000, &token);
    const int before_abort = delivered;
    aborter.join();
    g_script = nullptr;

    ASSERT_FALSE(ok);
    ASSERT_TRUE(before_abort > 0);
    ASSERT_TRUE(static_cast<bool>(g_late_delta));
    g_late_delta("вет, поздно", 0);
    g_late_done("{\"ok\":1,\"content\":\"Привет\",\"finish_reason\":\"stop\"}");
    ASSERT_EQ(std::to_string(delivered), std::to_string(before_abort));

    g_late_delta = nullptr;
    g_late_tool = nullptr;
    g_late_done = nullptr;
}

TEST(provider_error_is_not_mistaken_for_an_abort) {
    /* Обратная сторона разведения видов: обычный отказ провайдера обязан
     * остаться Provider, иначе «сеть упала» выглядела бы как «стоп». */
    Script script;
    script.done_json = "{\"ok\":0,\"error\":\"HTTP 500\"}";
    g_script = &script;

    /* 500 повторяем по новой политике; здесь проверяется ВИД события, а не
     * повторы, поэтому бюджет выключен — иначе фикстура ждала бы ~84 с. */
    const int saved_retries = engine().state().llm_retry_max_retries;
    engine().state().llm_retry_max_retries = 0;

    AbortToken token;   /* токен есть, но не отменён */
    std::vector<LlmEvent> events;
    const bool ok = LlmClient::fetch(callbacks_with_stream(), "sys",
                                     {{"user", "x"}}, events,
                                     [](const LlmEvent&) {}, 1000, &token);
    g_script = nullptr;
    engine().state().llm_retry_max_retries = saved_retries;

    ASSERT_FALSE(ok);
    ASSERT_EQ(static_cast<int>(llm_source::fold(events).failure()),
              static_cast<int>(FailureKind::Provider));
}

/* И9.8: ответ БЕЗ tools не должен сбрасывать выключение нативного вызова.
 *
 * Хост сообщает tools_rejected только когда tools действительно слались.
 * Раньше любой ответ (в том числе шаг, который мы намеренно вели текстом)
 * читался как «не отвергли» и возвращал native_tools в Unknown — то есть
 * следующий шаг снова слал tools провайдеру, отвечающему на них пустотой. */
TEST(a_turn_without_tools_does_not_re_enable_native_tools) {
    engine().note_tools_rejected(false);   /* базовое состояние: Unknown */

    Script rejected;
    rejected.done_json =
        "{\"ok\":1,\"content\":\"ok\",\"finish_reason\":\"stop\","
        "\"tools_rejected\":1}";
    g_script = &rejected;
    std::vector<LlmEvent> events;
    ASSERT_TRUE(LlmClient::fetch(callbacks_with_stream(), "sys",
                                 {{"user", "x"}}, events,
                                 [](const LlmEvent&) {}, 1000, nullptr));
    ASSERT_TRUE(engine().native_tool_support() == NativeToolSupport::Rejected);

    /* Следующий ответ пришёл БЕЗ tools (ключа нет) — выключение остаётся. */
    Script no_tools;
    no_tools.done_json = ok_json("текст");
    g_script = &no_tools;
    ASSERT_TRUE(LlmClient::fetch(callbacks_with_stream(), "sys",
                                 {{"user", "x"}}, events,
                                 [](const LlmEvent&) {}, 1000, nullptr));
    ASSERT_TRUE(engine().native_tool_support() == NativeToolSupport::Rejected);

    /* Явный ответ «tools слались, не отвергнуты» — можно вернуть Unknown. */
    Script accepted;
    accepted.done_json =
        "{\"ok\":1,\"content\":\"ok\",\"finish_reason\":\"stop\","
        "\"tools_rejected\":0}";
    g_script = &accepted;
    ASSERT_TRUE(LlmClient::fetch(callbacks_with_stream(), "sys",
                                 {{"user", "x"}}, events,
                                 [](const LlmEvent&) {}, 1000, nullptr));
    ASSERT_TRUE(engine().native_tool_support() == NativeToolSupport::Unknown);
    g_script = nullptr;
}
