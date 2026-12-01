/*
 * test_message.cpp — И5.4: сессионная модель сообщений.
 *
 * Проверяются три вещи, и все три — про то, что модель увидит в
 * истории, а не про наличие полей:
 *
 *  1. Часть несёт ровно свои данные (таблица «вид → заполненные
 *     аксессоры»). Аксессор, вызванный на чужом виде, обязан быть пуст:
 *     иначе у части-инструмента отросло бы «размышление», и UI
 *     нарисовал бы то, чего агент не говорил.
 *  2. Четыре состояния вызова РАЗЛИЧИМЫ. Прежних двух («есть текст
 *     результата / нет») не хватало: прерванный посреди инструмента ход
 *     выглядел как «инструмента не было», и результат терялся молча.
 *     На этом различии построено условие завершения хода (И5.8).
 *  3. Ход с вызовом инструментов НЕ помещается в одно сообщение, и
 *     to_model_messages обязан его разделить: вызов — реплика
 *     ассистента, результат — реплика пользователя. Склеенное сообщение
 *     сказало бы модели, что результат написала она сама.
 */

#include "test_framework.h"
#include "test_printers.h"
#include "../core/id_prefix.h"
#include "../core/json_utils.h"
#include "../core/limits.h"
#include "../core/message.h"
#include "../core/session_store.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <map>
#include <ostream>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace coder;

namespace {

json::JsonValue read_args() {
    json::JsonValue a = json::JsonValue::object();
    a.set("path", "core/engine.cpp");
    a.set("offset", 42);
    return a;
}

/* Один вызов = одна часть, состояние которой меняется на месте. Именно
 * так устроена модель: две части на один вызов означали бы, что одна из
 * них навсегда осталась «не начатой». */
MessagePart running_call(const char* call_id, const char* tool,
                         const json::JsonValue& args, std::string raw,
                         const std::string& result) {
    MessagePart p = MessagePart::tool(call_id, tool, args, std::move(raw));
    p.set_running();
    ToolOutput out;
    out.output = result;
    p.set_result(out);
    return p;
}

MessagePart refused_running_call(const char* call_id, const char* tool,
                                 const json::JsonValue& args, std::string raw,
                                 const std::string& error) {
    MessagePart p = MessagePart::tool(call_id, tool, args, std::move(raw));
    p.set_running();
    p.set_error(error);
    return p;
}

MessagePart finished_call() {
    ToolOutput out;
    out.output = "прочитал 404 строки";
    return MessagePart::tool("call_0", "read_file", read_args())
        .set_result(out);
}

MessagePart refused_call() {
    return MessagePart::tool("call_0", "deploy", read_args())
        .set_error("[отказ] пользователь не разрешил");
}

/* Имена аксессоров, у которых значение непустое. */
std::vector<std::string> filled_accessors(const MessagePart& p) {
    std::vector<std::string> v;
    if (!p.text().empty()) v.push_back("text");
    if (!p.raw_call().empty()) v.push_back("raw_call");
    if (!p.call_id().empty()) v.push_back("call_id");
    if (!p.tool_name().empty()) v.push_back("tool_name");
    if (p.args().type() != json::JsonValue::Type::Null) v.push_back("args");
    if (!p.output().output.empty() || !p.output().title.empty() ||
        !p.output().metadata.is_null() || p.output().truncated) {
        v.push_back("output");
    }
    if (!p.error().empty()) v.push_back("error");
    if (!p.step_name().empty()) v.push_back("step_name");
    if (!p.snapshot_hash().empty()) v.push_back("snapshot_hash");
    if (p.files().type() != json::JsonValue::Type::Null) v.push_back("files");
    if (!p.task_id().empty()) v.push_back("task_id");
    if (!p.subagent().empty()) v.push_back("subagent");
    if (!p.image_url().empty()) v.push_back("image_url");
    if (!p.image_media_type().empty()) v.push_back("image_media_type");
    if (!p.replaced_ids().empty()) v.push_back("replaced_ids");
    if (p.attempt() != 0) v.push_back("attempt");
    if (p.next_attempt_in_ms() != 0) v.push_back("next_attempt_in_ms");
    return v;
}

std::vector<PartKind> all_kinds() {
    return {
        PartKind::Text,      PartKind::Reasoning,   PartKind::Tool,
        PartKind::StepStart, PartKind::StepFinish,  PartKind::Patch,
        PartKind::Retry,     PartKind::Compaction,  PartKind::CompactionContinue,
        PartKind::Subtask,   PartKind::Image,
    };
}

/* По одной части каждого вида, заполненной «по-всей-вашей» — и таблица
 * ожиданий: вид → аксессоры, которые обязаны быть заполнены. */
std::vector<MessagePart> sample_parts() {
    json::JsonValue files = json::JsonValue::array();
    files.push_back(json::JsonValue("core/engine.cpp"));
    return {
        MessagePart::text("итог"),
        MessagePart::reasoning("рассуждение"),
        finished_call(),
        MessagePart::step_start("step_1"),
        MessagePart::step_finish("step_1"),
        MessagePart::patch("a1b2c3", files),
        MessagePart::retry(2, 1500),
        MessagePart::compaction("сводка", {"msg_1", "msg_2"}),
        MessagePart::compaction_continue(),
        MessagePart::subtask("ses_child", "wp_explore"),
        MessagePart::image("data:image/png;base64,iVBORw0KGgo=",
                           "image/png"),
    };
}

std::map<std::string, std::vector<std::string>> expected_filled() {
    return {
        {"text",       {"text"}},
        {"reasoning",  {"text"}},
        /* Часть-вызов в таблице без сырого блока: raw_call заполняется
         * только когда блок был (его проверяет отдельный тест). */
        {"tool",       {"call_id", "tool_name", "args", "output"}},
        {"step_start", {"step_name"}},
        {"step_finish",{"step_name"}},
        {"patch",      {"snapshot_hash", "files"}},
        {"retry",      {"attempt", "next_attempt_in_ms"}},
        {"compaction", {"text", "replaced_ids"}},
        {"compaction_continue", {"text"}},
        {"subtask",    {"task_id", "subagent"}},
        {"image",      {"image_url", "image_media_type"}},
    };
}

/* Ход ассистента: текст, вызов, результат. Самая частая форма. */
Message tool_turn() {
    Message m;
    m.id = "msg_2";
    m.role = kRoleAssistant;
    m.parent_id = "msg_1";
    m.parts.push_back(MessagePart::text("Смотрю файл."));
    m.parts.push_back(running_call("call_0", "read_file", read_args(),
                                   "{\"tool\":\"read_file\"}",
                                   "engine.h — Универсальный ReAct-движок"));
    return m;
}

} // namespace

/* --- Виды частей --- */

TEST(message_part_kinds_are_named_and_closed) {
    std::set<std::string> names;
    for (PartKind k : all_kinds()) {
        const char* name = part_kind_name(k);
        ASSERT_TRUE(name != nullptr);
        ASSERT_TRUE(std::string(name) != "unknown");
        names.insert(name);
    }
    /* Одиннадцать видов: шесть работают, четыре (Patch, Retry, Subtask и
     * запись сжатой истории) объявлены заранее под И10, И12.6, И8 и
     * 7.10 — чтобы файл сессии не пришлось менять по формату при их
     * появлении, — и Image, единственный, кто несёт НЕ текст, а байты.
     *
     * Число здесь и в every_part_kind_is_in_the_test_table — не одно и то
     * же место: первое следит, что список не забыли расширить, второе — что
     * ни один вид не остался без проверки полей. */
    ASSERT_EQ(names.size(), size_t(11));
    ASSERT_EQ(all_kinds().size(), size_t(11));
    ASSERT_EQ(std::string(part_kind_name(static_cast<PartKind>(99))),
              std::string("unknown"));
}

TEST(every_part_kind_is_in_the_test_table) {
    /* Список видов в тесте написан руками, а перечисление в switch — в
     * коде, и до И7.7 они разошлись бы молча: новый вид добавлялся в
     * enum, таблица проверок о нём не знала, и «девять видов» оставалось
     * верным числом при десяти. Проверка обходит enum по имени до
     * «unknown» и требует, чтобы каждый вид был в таблице — иначе вид,
     * для которого никто не придумал проверку, просто не проверяется.
     *
     * Имя намеренно кириллицей: тесты этого файла английские, а названия
     * проверок читаются в выводе, где английский «every_part_kind…» рядом
     * с кучей таких же не отличить от прочих. */
    std::set<PartKind> listed;
    for (PartKind k : all_kinds()) listed.insert(k);
    for (int i = 0;; ++i) {
        const PartKind k = static_cast<PartKind>(i);
        if (std::string(part_kind_name(k)) == "unknown") break;
        if (!listed.count(k)) {
            std::cerr << "  вид части " << part_kind_name(k)
                      << " не в таблице all_kinds(): для него нет ни"
                      << " проверки полей, ни round-trip. Добавь его в"
                      << " all_kinds(), sample_parts() и expected_filled()."
                      << std::endl;
        }
        ASSERT_TRUE(listed.count(k) == 1);
    }
    ASSERT_EQ(listed.size(), size_t(11));
}

TEST(an_unfinished_call_hides_its_output_from_everyone) {
    /* Механизм, на котором держится правило «прореживание не трогает
     * незавершённые вызовы» (И7.9): у вызова, который ещё не отработал,
     * вывода НЕТ — не «вывод есть, но его нельзя показывать».
     *
     * Проверка живёт здесь, а не рядом с прореживанием, потому что
     * обеспечено оно здесь: аксессор output() отдаёт пустой результат для
     * любого состояния, кроме completed. Правило держится один раз и для
     * всех вызывающих (UI, сводка, оценка объёма), а не в каждом по
     * своему разу — иначе оно разъехалось бы при первом же новом
     * читателе history.
     *
     * Первая версия проверки жила рядом с прореживанием и строила фикстуру
     * «работающий вызов с непустым output» — такого вызова не существует,
     * set_result кладёт результат и сразу переводит вызов в completed.
     * Фикстура проходила при любом коде, то есть проверяла себя. */
    ToolOutput out;
    out.title = "bash";
    out.output = "вывод на 4000 символов";

    MessagePart running = MessagePart::tool("call_0", "bash").set_result(out);
    running.set_running();
    ASSERT_EQ(std::string(running.state_name()), std::string("running"));
    ASSERT_TRUE(running.output().output.empty());
    /* Работающий вызов — ещё не исход: has_result() ложно, и это тот же
     * признак, на котором стоит условие завершения хода (И5.8). */
    ASSERT_FALSE(running.has_result());

    MessagePart pending = MessagePart::tool("call_1", "bash");
    ASSERT_TRUE(pending.output().output.empty());

    /* Отказ — тоже не вывод, а error(), и путать их нельзя. */
    MessagePart failed = MessagePart::tool("call_2", "bash").set_error("нет");
    ASSERT_TRUE(failed.output().output.empty());
    ASSERT_EQ(failed.error(), std::string("нет"));

    /* Завершённый — единственный, у кого вывод есть. */
    MessagePart done = MessagePart::tool("call_3", "bash").set_result(out);
    ASSERT_EQ(done.output().output, std::string("вывод на 4000 символов"));
}

TEST(the_continuation_kind_is_named_as_in_the_port) {
    /* Имя вида — это тег в файле сессии и в JSON для UI. Оно совпадает с
     * маркером порта (metadata.compaction_continue), и переименование
     * молча отрезало бы от UI и файла сессии всё, что по этому имени
     * ищется: тот же класс, что версия в четырёх файлах (D12). */
    ASSERT_EQ(std::string(part_kind_name(PartKind::CompactionContinue)),
              std::string("compaction_continue"));
}

TEST(message_part_carries_only_its_own_payload) {
    const std::vector<MessagePart> parts = sample_parts();
    const std::map<std::string, std::vector<std::string>> expected =
        expected_filled();
    for (const MessagePart& p : parts) {
        const std::vector<std::string> got = filled_accessors(p);
        const std::vector<std::string>& want =
            expected.at(part_kind_name(p.kind()));
        if (got != want) {
            std::cerr << "  вид " << p.kind_name() << ": заполнено [";
            for (const std::string& s : got) std::cerr << s << " ";
            std::cerr << "], ожидалось [";
            for (const std::string& s : want) std::cerr << s << " ";
            std::cerr << "]" << std::endl;
        }
        ASSERT_TRUE(got == want);
        ASSERT_EQ(p.is(p.kind()), true);
        ASSERT_EQ(std::string(p.kind_name()),
                  std::string(part_kind_name(p.kind())));
    }
}

TEST(message_part_tool_state_changes_ignore_other_kinds) {
    /* Состояние инструмента у текстовой части не существует. Молчаливый
     * no-op здесь был бы опаснее отказа, поэтому он закреплён тестом. */
    MessagePart t = MessagePart::text("итог");
    ToolOutput out;
    out.output = "мусор";
    t.set_running();
    t.set_result(out);
    t.set_error("мусор");
    ASSERT_EQ(t.kind(), PartKind::Text);
    /* Состояние осталось прежним — именно это и отличает no-op от
     * «тихо испорченной части». */
    ASSERT_EQ(t.state(), ToolState::Pending);
    ASSERT_TRUE(t.output().output.empty());
    ASSERT_TRUE(t.error().empty());
    ASSERT_EQ(t.text(), std::string("итог"));
}

/* --- Четыре состояния вызова --- */

TEST(tool_state_four_states_are_distinguishable) {
    std::set<std::string> names;
    const ToolState states[] = {ToolState::Pending, ToolState::Running,
                                ToolState::Completed, ToolState::Error};
    for (ToolState s : states) {
        const char* name = tool_state_name(s);
        ASSERT_TRUE(name != nullptr);
        names.insert(name);
    }
    ASSERT_EQ(names.size(), size_t(4));

    /* И главное различие, которого раньше не было: «не начал» и «начал,
     * но не закончил» — разные состояния, и оба означают открытую
     * часть. */
    MessagePart pending = MessagePart::tool("call_0", "read_file", read_args());
    MessagePart running = MessagePart::tool("call_0", "read_file", read_args())
                              .set_running();
    ASSERT_EQ(pending.state(), ToolState::Pending);
    ASSERT_EQ(running.state(), ToolState::Running);
    ASSERT_TRUE(pending.is_open());
    ASSERT_TRUE(running.is_open());

    const MessagePart done = finished_call();
    ASSERT_EQ(done.state(), ToolState::Completed);
    ASSERT_TRUE(done.has_result());
    ASSERT_TRUE(!done.is_open());

    const MessagePart refused = refused_call();
    ASSERT_EQ(refused.state(), ToolState::Error);
    ASSERT_TRUE(refused.has_result());
    ASSERT_TRUE(!refused.is_open());
}

TEST(tool_part_keeps_exactly_one_outcome) {
    /* Успех, потом ошибка: остаётся ошибка, а чужой вывод из output()
     * убрался — иначе UI нарисовал бы результат успешного вызова как
     * результат текущего. */
    MessagePart p = finished_call();
    ASSERT_EQ(p.output().output, std::string("прочитал 404 строки"));
    p.set_error("сбой");
    ASSERT_EQ(p.state(), ToolState::Error);
    ASSERT_TRUE(p.output().output.empty());
    ASSERT_EQ(p.error(), std::string("сбой"));

    /* И наоборот: после успеха старой ошибки не остаётся. */
    MessagePart q = refused_call();
    q.set_result(ToolOutput());
    ASSERT_EQ(q.state(), ToolState::Completed);
    ASSERT_TRUE(q.error().empty());
}

/* --- Message --- */

TEST(message_text_joins_only_text_parts) {
    Message m = tool_turn();
    m.parts.insert(m.parts.begin(), MessagePart::reasoning("размышление"));
    ASSERT_EQ(m.text(), std::string("Смотрю файл."));
    ASSERT_EQ(m.is_assistant(), true);
    ASSERT_EQ(m.parent_id, std::string("msg_1"));
    /* Вызов закрыт результатом, поэтому незакрытых частей нет — это и
     * есть условие, на котором И5.8 решит, что ход закончен. */
    ASSERT_TRUE(!m.has_open_tool_part());

    /* Два текстовых блока склеиваются абзацем, а не слитно. */
    Message two;
    two.role = kRoleAssistant;
    two.parts.push_back(MessagePart::text("первый"));
    two.parts.push_back(MessagePart::text("второй"));
    ASSERT_EQ(two.text(), std::string("первый\n\nвторой"));
}

TEST(message_reports_an_open_tool_part) {
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(MessagePart::tool("call_0", "read_file", read_args()));
    ASSERT_TRUE(m.has_open_tool_part());
    m.parts.back().set_running();
    ASSERT_TRUE(m.has_open_tool_part());
    m.parts.back().set_result(ToolOutput());
    ASSERT_TRUE(!m.has_open_tool_part());

    /* Текстовая часть открытым инструментом не считается. */
    Message text_only;
    text_only.role = kRoleAssistant;
    text_only.parts.push_back(MessagePart::text("итог"));
    ASSERT_TRUE(!text_only.has_open_tool_part());
}

/* --- Сборка истории для модели --- */

TEST(to_model_messages_splits_a_tool_turn_in_two) {
    const std::vector<ModelMessage> msgs = to_model_messages({tool_turn()});
    ASSERT_EQ(msgs.size(), size_t(2));
    /* Реплика ассистента: текст и ЕГО СОБСТВЕННЫЙ вызов. */
    ASSERT_EQ(msgs[0].role, std::string(kRoleAssistant));
    ASSERT_TRUE(msgs[0].content.find("Смотрю файл.") != std::string::npos);
    ASSERT_TRUE(msgs[0].content.find("{\"tool\":\"read_file\"}") !=
                std::string::npos);
    /* Реплика пользователя: результат. Метка та же, что и раньше, — модель
     * о ней знает из системного промпта. */
    ASSERT_EQ(msgs[1].role, std::string(kRoleUser));
    ASSERT_TRUE(msgs[1].content.rfind("RESULT [read_file]:\n", 0) == 0);
    ASSERT_TRUE(msgs[1].content.find("Универсальный ReAct-движок") !=
                std::string::npos);
    /* Результата в реплике ассистента быть не должно: иначе модель
     * решит, что сама его выдумала. */
    ASSERT_TRUE(msgs[0].content.find("RESULT") == std::string::npos);
}

TEST(to_model_messages_include_reasoning_is_opt_in) {
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(MessagePart::reasoning("думаю так"));
    m.parts.push_back(MessagePart::text("ответ"));

    /* По умолчанию (локальный путь) reasoning в реплику НЕ попадает. */
    const std::vector<ModelMessage> off = to_model_messages({m});
    ASSERT_EQ(off.size(), size_t(1));
    ASSERT_TRUE(off[0].reasoning.empty());
    ASSERT_TRUE(off[0].content.find("думаю") == std::string::npos);
    ASSERT_TRUE(off[0].content.find("ответ") != std::string::npos);

    /* include_reasoning=true (облачный путь): reasoning уходит в
     * ModelMessage.reasoning, но НЕ в content (это разные каналы). */
    const std::vector<ModelMessage> on = to_model_messages({m}, true);
    ASSERT_EQ(on.size(), size_t(1));
    ASSERT_EQ(on[0].reasoning, std::string("думаю так"));
    ASSERT_TRUE(on[0].content.find("думаю") == std::string::npos);
    ASSERT_TRUE(on[0].content.find("ответ") != std::string::npos);
}

TEST(to_model_messages_structured_tools_uses_tool_calls_and_tool_role) {
    /* Структурированный путь (structured_tools=true): вызов — в
     * ModelMessage.tool_calls, результат — реплика role="tool" с
     * tool_call_id, а не текст «RESULT [x]:». */
    ToolOutput out;
    out.output = "содержимое файла";
    MessagePart call = MessagePart::tool("call_1", "read_file", read_args());
    call.set_result(out);
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(call);

    const std::vector<ModelMessage> msgs = to_model_messages({m}, false, true);
    ASSERT_EQ(msgs.size(), size_t(2));
    /* Вызов — у ассистента, структурой. */
    ASSERT_EQ(msgs[0].role, std::string(kRoleAssistant));
    ASSERT_EQ(msgs[0].tool_calls.size(), size_t(1));
    ASSERT_EQ(msgs[0].tool_calls[0].id, std::string("call_1"));
    ASSERT_EQ(msgs[0].tool_calls[0].name, std::string("read_file"));
    /* Текстового «RESULT» в структурированном пути нет. */
    ASSERT_TRUE(msgs[0].content.find("RESULT") == std::string::npos);
    /* Результат — отдельной репликой tool с привязкой по id. */
    ASSERT_EQ(msgs[1].role, std::string("tool"));
    ASSERT_EQ(msgs[1].tool_call_id, std::string("call_1"));
    ASSERT_TRUE(msgs[1].content.find("содержимое файла") != std::string::npos);
    ASSERT_TRUE(msgs[1].content.find("RESULT") == std::string::npos);

    /* Текстовый путь (structured_tools=false) — прежний формат. */
    const std::vector<ModelMessage> text = to_model_messages({m});
    ASSERT_EQ(text.size(), size_t(2));
    ASSERT_TRUE(text[0].tool_calls.empty());
    ASSERT_EQ(text[1].role, std::string(kRoleUser));
    ASSERT_TRUE(text[1].content.rfind("RESULT [read_file]:", 0) == 0);
}

TEST(to_model_messages_leaves_a_call_whose_result_is_pending) {
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(MessagePart::text("Начинаю."));
    m.parts.push_back(MessagePart::tool("call_0", "bash", read_args(),
                                        "{\"tool\":\"bash\"}"));
    m.parts.back().set_running();

    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(1));
    ASSERT_EQ(msgs[0].role, std::string(kRoleAssistant));
    ASSERT_TRUE(msgs[0].content.find("bash") != std::string::npos);
    ASSERT_TRUE(msgs[0].content.find("RESULT") == std::string::npos);
    /* Фундамент условия завершения И5.8: ход с таким вызовом закрыть
     * нельзя, и модель должна знать, что вызов ещё идёт. */
    ASSERT_TRUE(m.has_open_tool_part());
}

TEST(to_model_messages_keeps_the_raw_block_the_model_wrote) {
    const std::string raw = "```json\n{\"tool\": \"read_file\", \"path\": \"a.txt\"}\n```";
    Message m;
    m.role = kRoleAssistant;
    MessagePart call = MessagePart::tool("call_0", "read_file", read_args(), raw);
    ASSERT_EQ(call.raw_call(), raw);
    /* Сырой блок читается только через raw_call: через text() он
     * недостижим, и поле было бы «записью в никуда». */
    ASSERT_TRUE(call.text().empty());
    m.parts.push_back(std::move(call));
    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(1));
    /* Байт в байт: пересборка блока из аргументов дала бы модели другой
     * текст её же вызова. */
    ASSERT_EQ(msgs[0].content, raw);
}

/* Нативный вызов приходит без блока: тогда транскрипт собирается из
 * аргументов. Это тоже текст самой модели, а не новый формат. */
TEST(to_model_messages_synthesizes_a_call_for_a_native_tool_call) {
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(MessagePart::tool("call_x", "read_file", read_args()));
    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(1));
    json::JsonValue block;
    ASSERT_TRUE(json::JsonValue::parse(msgs[0].content, block));
    ASSERT_EQ(block.get_string("tool"), std::string("read_file"));
    ASSERT_EQ(block.get_string("path"), std::string("core/engine.cpp"));
    ASSERT_EQ(block.get_int("offset"), 42);
}

TEST(to_model_messages_drops_reasoning_and_service_parts) {
    /* Размышление и служебные виды в транскрипт не попадают: у них нет
     * формата, о котором модель знает, а заводить строку без записи в
     * kBaseSystemPrompt — значит повторить D2. */
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(MessagePart::reasoning("внутренний текст модели"));
    m.parts.push_back(MessagePart::step_start("step_1"));
    m.parts.push_back(MessagePart::step_finish("step_1"));
    m.parts.push_back(MessagePart::patch("a1b2", json::JsonValue::array()));
    m.parts.push_back(MessagePart::retry(2, 1000));
    m.parts.push_back(MessagePart::subtask("ses_x", "wp_explore"));
    m.parts.push_back(MessagePart::text("итог"));
    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(1));
    ASSERT_EQ(msgs[0].content, std::string("итог"));
    /* Пустое сообщение модель не должно получать: половина провайдеров
     * считает его ошибкой протокола. */
    Message only_noise;
    only_noise.role = kRoleAssistant;
    only_noise.parts.push_back(MessagePart::reasoning("размышление"));
    only_noise.parts.push_back(MessagePart::step_start("step_1"));
    ASSERT_TRUE(to_model_messages({only_noise}).empty());
}

TEST(to_model_messages_reports_a_refusal_as_a_result) {
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(refused_running_call(
        "call_0", "deploy", read_args(), "{\"tool\":\"deploy\"}",
        "[отказ] пользователь не разрешил"));
    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(2));
    ASSERT_EQ(msgs[1].role, std::string(kRoleUser));
    ASSERT_TRUE(msgs[1].content.rfind("RESULT [deploy]:\n", 0) == 0);
    ASSERT_TRUE(msgs[1].content.find("[отказ]") != std::string::npos);
}

TEST(to_model_messages_keeps_history_order_and_parent_id_out_of_it) {
    /* Порядок задаётся массивом, а не parent_id: после компакшна (И7.8)
     * массив перестаёт быть хронологическим, и сортировка по parent_id
     * переставила бы ходы. */
    Message first;
    first.id = "msg_9";
    first.role = kRoleAssistant;
    first.parts.push_back(MessagePart::text("девятый"));
    Message second;
    second.id = "msg_1";
    second.role = kRoleUser;
    second.parent_id = "msg_9";
    second.parts.push_back(MessagePart::text("первый по id"));
    Message third;
    third.id = "msg_5";
    third.role = kRoleAssistant;
    third.parent_id = "msg_1";
    third.parts.push_back(MessagePart::text("пятый"));

    const std::vector<ModelMessage> msgs =
        to_model_messages({first, second, third});
    ASSERT_EQ(msgs.size(), size_t(3));
    ASSERT_EQ(msgs[0].content, std::string("девятый"));
    ASSERT_EQ(msgs[1].content, std::string("первый по id"));
    ASSERT_EQ(msgs[2].content, std::string("пятый"));
    ASSERT_EQ(msgs[0].role, std::string(kRoleAssistant));
    ASSERT_EQ(msgs[1].role, std::string(kRoleUser));
    ASSERT_EQ(msgs[2].role, std::string(kRoleAssistant));
}

TEST(to_model_messages_falls_back_to_user_for_an_unknown_role) {
    /* Роль приходит из файла сессии, и пустая строка не должна дать
     * сообщение без роли: половина провайдеров такое не принимает. */
    Message m;
    m.role = "";
    m.parts.push_back(MessagePart::text("задача"));
    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(1));
    ASSERT_EQ(msgs[0].role, std::string(kRoleUser));
}

TEST(to_model_messages_handles_two_calls_in_one_turn) {
    /* Вызов, результат, вызов, результат — четыре реплики, и порядок
     * именно такой. */
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(running_call("call_0", "read_file", read_args(),
                                   "{\"tool\":\"read_file\"}",
                                   "содержимое a"));
    m.parts.push_back(running_call("call_1", "glob", read_args(),
                                   "{\"tool\":\"glob\"}",
                                   "список файлов"));

    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(4));
    ASSERT_TRUE(msgs[0].content.find("read_file") != std::string::npos);
    ASSERT_TRUE(msgs[1].content.find("содержимое a") != std::string::npos);
    ASSERT_TRUE(msgs[2].content.find("glob") != std::string::npos);
    ASSERT_TRUE(msgs[3].content.find("список файлов") != std::string::npos);
    ASSERT_TRUE(!m.has_open_tool_part());
}

TEST(to_model_messages_splits_text_around_a_result) {
    /* Текст после результата — это отдельная реплика ассистента, а не
     * продолжение реплики пользователя: иначе модель примет свой же
     * вывод за реплику пользователя. */
    Message m;
    m.role = kRoleAssistant;
    m.parts.push_back(MessagePart::text("до вызова"));
    m.parts.push_back(running_call("call_0", "read_file", read_args(),
                                   "{\"tool\":\"read_file\"}", "результат"));
    m.parts.push_back(MessagePart::text("после вызова"));

    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_EQ(msgs.size(), size_t(3));
    ASSERT_TRUE(msgs[0].content.find("до вызова") != std::string::npos);
    ASSERT_TRUE(msgs[1].content.find("результат") != std::string::npos);
    ASSERT_EQ(msgs[2].role, std::string(kRoleAssistant));
    ASSERT_EQ(msgs[2].content, std::string("после вызова"));
}

/* ======================================================================
 * И5.5: идентификаторы
 * ====================================================================== */

TEST(ids_are_prefixed_and_padded_to_a_fixed_width) {
    IdSequence seq;
    const std::string m = seq.next_msg();
    const std::string p = seq.next_part();
    const std::string s = seq.next_session();
    ASSERT_TRUE(id_has_prefix(m, kMsgPrefix));
    ASSERT_TRUE(id_has_prefix(p, kPartPrefix));
    ASSERT_TRUE(id_has_prefix(s, kSessionPrefix));
    /* Префиксы разные: иначе в логе не отличить сообщение от части. */
    ASSERT_TRUE(!id_has_prefix(m, kPartPrefix));
    ASSERT_EQ(m.size(), std::strlen(kMsgPrefix) + kIdDigits);
    ASSERT_EQ(m, std::string("msg_000000000001"));
    ASSERT_EQ(p, std::string("prt_000000000002"));
    ASSERT_EQ(s, std::string("ses_000000000003"));
}

/* Главное свойство: сортировка строк совпадает с порядком выдачи.
 * Без дополнения нулями «msg_9» оказывается больше «msg_10», и
 * отсортированная история разъезжается на десятом сообщении. */
TEST(ids_sort_in_the_order_they_were_issued) {
    IdSequence seq;
    std::vector<std::string> issued;
    for (int i = 0; i < 25; ++i) issued.push_back(seq.next_msg());
    /* Специально проверим переход через разряд: 9 → 10. */
    ASSERT_EQ(issued[8], std::string("msg_000000000009"));
    ASSERT_EQ(issued[9], std::string("msg_000000000010"));

    std::vector<std::string> sorted = issued;
    std::sort(sorted.begin(), sorted.end());
    ASSERT_TRUE(sorted == issued);
    for (size_t i = 1; i < sorted.size(); ++i) {
        ASSERT_TRUE(sorted[i - 1] < sorted[i]);
    }
}

TEST(ids_survive_a_loaded_session) {
    /* Счётчик процесса стартует с нуля, а в файле сессии уже есть
     * msg_000000000412 (И5.6). Без observe() первый новый ход получил бы
     * занятый идентификатор, и два сообщения слиплись бы в одно — молча,
     * потому что обе части выглядели бы валидно. */
    IdSequence seq;
    seq.observe("msg_000000000412");
    seq.observe("prt_000000000413");
    const std::string fresh = seq.next_msg();
    ASSERT_EQ(fresh, std::string("msg_000000000414"));
    ASSERT_TRUE(id_number("msg_000000000412") == 412);

    /* Чужой формат счётчик не двигает: иначе мусор в файле сессии
     * сдвинул бы нумерацию на миллион. */
    IdSequence clean;
    clean.observe("не идентификатор");
    clean.observe("msg_1");
    clean.observe("");
    ASSERT_EQ(clean.next_msg(), std::string("msg_000000000001"));
}

/* Честно о границах этой проверки: потокобезопасность счётчика
 * обеспечивается ТИПОМ (std::atomic внутри), а не этим тестом. Тест
 * ловит обычную ошибку «счётчик — просто int», потому что при таком
 * количестве identфикаторов пересечение случается, но гарантировать
 * его нельзя, и «тест, который иногда ловит» не следует выдавать за
 * доказательство. Настоящая защита здесь — сам тип. */
TEST(ids_are_unique_under_concurrent_use) {
    /* Идентификатор может создать и worker-поток агента, и UI-поток при
     * открытии сессии. Пересечение дало бы два сообщения с одним id. */
    IdSequence seq;
    const int kThreads = 8;
    const int kPerThread = 3000;
    std::vector<std::vector<std::string>> got(kThreads);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&seq, &got, t] {
            for (int i = 0; i < kPerThread; ++i) {
                got[t].push_back(seq.next_msg());
            }
        });
    }
    for (std::thread& th : threads) th.join();

    std::vector<std::string> all;
    for (const auto& v : got) {
        for (const std::string& id : v) all.push_back(id);
    }
    ASSERT_EQ(all.size(), size_t(kThreads * kPerThread));
    std::vector<std::string> sorted = all;
    std::sort(sorted.begin(), sorted.end());
    const auto last = std::unique(sorted.begin(), sorted.end());
    ASSERT_EQ(last - sorted.begin(), static_cast<long>(sorted.size()));
}

/* ======================================================================
 * И5.8: условие завершения хода
 *
 * Проверяется ТАБЛИЦЕЙ, а не тремя тестами: условие — это перечисление
 * «почему задача ещё не закрыта», и ценность проверки в том, что перечислены
 * все причины, а не две из них. Одна пропущенная причина выглядит как
 * «цикл просто иногда идёт дальше», и найти её можно только по симптому.
 *
 * Таблица собирается из настоящих объектов (ответ свёрнут из событий,
 * сообщение склеено через turn_to_message), а не из ручных структур: тогда
 * проверка ловит и рассинхрон между свёрткой и вердиктом, а не только
 * опечатку в самой функции.
 * ====================================================================== */

namespace {

/* Ответ с указанной причиной остановки и текстом нужной длины. */
LlmResponse response_with(const std::string& finish, size_t text_len) {
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(std::string(text_len, 'x')));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish(finish));
    return r;
}

/* Ход из ответа: ровно так, как его собирает цикл. */
Message turn_of(const LlmResponse& response, const std::string& parent) {
    return turn_to_message(response, parent);
}

struct VerdictCase {
    const char* what;
    LlmResponse response;
    Message turn;
    std::string last_user_id;
    TurnVerdict expected;
};

}  // namespace

TEST(turn_verdict_tells_every_reason_the_task_is_not_over) {
    const std::string kUser = "msg_000000000001";
    const std::string kLong = std::string(400, 'x');

    /* Ход с вызовом инструмента: даже при длинном тексте и «stop» от хоста
     * задача не закрыта. Проверяется вторая копия finish — ту, что
     * проставляет адаптер (core/llm_source.h). */
    LlmResponse with_call = response_with("tool-calls", 400);
    LlmResponse::reduce(with_call, LlmEvent::tool_call(
        "call_0", "list_skills", json::JsonValue::object()));
    Message call_turn = turn_of(with_call, kUser);
    /* Часть осталась незакрытой — как в момент, когда инструмент ещё
     * работает. */
    ASSERT_TRUE(call_turn.has_open_tool_part());

    std::vector<VerdictCase> cases = {
        {"finish = tool-calls", response_with("tool-calls", 400),
         turn_of(response_with("tool-calls", 400), kUser), kUser,
         TurnVerdict::NeedsTools},
        /* length — ответ оборван лимитом токенов, а не завершён: такой
         * текст (особенно у reasoning-моделей) нельзя принимать за итог. */
        {"причина остановки length", response_with("length", 400),
         turn_of(response_with("length", 400), kUser), kUser,
         TurnVerdict::Truncated},
        {"finish пуст", response_with("", 400),
         turn_of(response_with("", 400), kUser), kUser, TurnVerdict::NeedsTools},
        /* Незакрытый вызов при finish=tool-calls: первым срабатывает
         * условие 1, и это неважно — закрывать нельзя ни так, ни иначе. */
        {"вызов без исхода", response_with("tool-calls", 400), call_turn, kUser,
         TurnVerdict::NeedsTools},
        {"ход отвечает не на последнюю реплику",
         response_with("stop", 400),
         turn_of(response_with("stop", 400), kUser), "msg_000000000009",
         TurnVerdict::NotLastUser},
        {"текст короче порога", response_with("stop", 10),
         turn_of(response_with("stop", 10), kUser), kUser, TurnVerdict::TooShort},
        {"нормальный итог", response_with("stop", 400),
         turn_of(response_with("stop", 400), kUser), kUser, TurnVerdict::Completed},
    };

    for (const VerdictCase& c : cases) {
        const TurnVerdict got = turn_verdict(c.response, c.turn, c.last_user_id);
        if (got != c.expected) {
            std::cerr << "  причина «" << c.what << "»: ждали "
                      << turn_verdict_name(c.expected) << ", получили "
                      << turn_verdict_name(got) << std::endl;
        }
        ASSERT_EQ((int)got, (int)c.expected);
        ASSERT_TRUE(turn_completes_task(c.response, c.turn, c.last_user_id) ==
                    (c.expected == TurnVerdict::Completed));
    }
}

/* Оборванный итог виден и при finish=stop: шлюзы (kilo, particle-1)
 * отвечают `stop`, хотя текст кончился на открытой скобке. Такой ход не
 * должен закрывать задачу, иначе в чате остаётся половина ответа. */
TEST(answer_looks_truncated_catches_a_cut_final_answer) {
    ASSERT_TRUE(answer_looks_truncated("Пишу файл, осталось:("));
    ASSERT_TRUE(answer_looks_truncated("Вот пример: `print(1)"));
    ASSERT_TRUE(answer_looks_truncated("```python\nprint(1)"));
    ASSERT_TRUE(answer_looks_truncated("Список пунктов:"));
    ASSERT_FALSE(answer_looks_truncated("Готово: файл записан, тесты зелёные."));
    ASSERT_FALSE(answer_looks_truncated(
        "Пример: `calc(2)` — вызов корректен, скобки закрыты."));
    /* Сессия 0.18.10: поток закрылся на одном символе «П», все прочие
     * признаки молчали, и обрывок был принят за итог. */
    ASSERT_TRUE(answer_looks_truncated(
        "Также поддержка процентов? В AST это не пройдёт. П"));
    ASSERT_FALSE(answer_looks_truncated("Обновил до версии 2"));
    ASSERT_FALSE(answer_looks_truncated(""));
}

/* План из сессии 0.18.10: русские формы будущего времени. Старый список
 * маркеров находил только «Напишу», порог в два маркера не срабатывал, и
 * ход закрывал задачу без правки файла. */
TEST(looks_like_planning_text_recognises_russian_future_actions) {
    const std::string plan =
        "Файл calculator.py обрывается на строке 128. Нужно переписать "
        "целиком. Перепишу целиком: ядро + инженерные функции + CLI + GUI. "
        "Сделаю инженерный калькулятор: добавлю sin/cos/tan, log, sqrt. "
        "Напишу файл целиком. Плюс тесты. Реализация: _FUNCTIONS как "
        "словарь. Использую math.cbrt, если есть.";
    ASSERT_TRUE(looks_like_planning_text(plan));

    /* Итоговый отчёт в прошедшем времени планом не считается. */
    ASSERT_FALSE(looks_like_planning_text(
        "Переписал calculator.py целиком, добавил инженерные функции, "
        "создал тесты. Тесты проходят."));
}

/* План планировщика остаётся в сессии для UI, но модели не показывается.
 * В сессии 0.18.10 реплика ассистента «[ПЛАН] …» подтолкнула модель
 * продолжить план вместо правки файла. */
TEST(planner_plan_is_not_projected_to_model_history) {
    std::vector<Message> h;
    h.push_back(Message::user("Сделай калькулятор инженерным."));

    Message plan = Message::assistant(h.back().id);
    plan.parts.push_back(MessagePart::text("[ПЛАН]\n1. Прочитать файл."));
    h.push_back(plan);

    Message answer = Message::assistant(h.back().id);
    answer.parts.push_back(MessagePart::text("Готово: файл переписан."));
    h.push_back(answer);

    ASSERT_TRUE(message_is_plan(plan));
    ASSERT_FALSE(message_is_plan(answer));

    const std::vector<ModelMessage> msgs = to_model_messages(h);
    ASSERT_EQ(msgs.size(), (size_t)2);
    for (const ModelMessage& m : msgs) {
        ASSERT_TRUE(m.content.find("[ПЛАН]") == std::string::npos);
    }
}

TEST(turn_verdict_does_not_close_task_on_a_plan_instead_of_work) {
    const std::string kUser = "msg_000000000001";
    const std::string plan =
        "The file is broken. Plan: rewrite it as an engineering calculator. "
        "Let me write the new calculator.py. Design: safe AST evaluation, "
        "trigonometry, logarithms. " + std::string(200, 'x');
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(plan));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(looks_like_planning_text(plan));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::PlanningText);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));

    /* Отчёт без маркеров будущего действия закрывает задачу. */
    ASSERT_FALSE(looks_like_planning_text(
        "Готово: файл calculator.py перезаписан, тесты проходят."));
}

TEST(turn_verdict_does_not_close_task_on_tool_args_json) {
    const std::string kUser = "msg_000000000001";
    const std::string json_args =
        R"({"path": "/home/alex/projects/reader/reader/formats/epub.py", "content": "\"\"\"Парсер EPUB\\nfrom pathlib import Path\\n)" +
        std::string(350, 'x') + R"("})";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(json_args));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(looks_like_tool_args_json(json_args));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));

    /* Обычный JSON-отчёт с answer/summary не считается аргументами. */
    ASSERT_FALSE(looks_like_tool_args_json(
        R"({"answer": "готово", "summary": "файл записан"})"));
}

TEST(turn_verdict_does_not_close_task_on_a_printed_todowrite) {
    /* ses_000000000032: модель напечатала `{"todos": [...]}` как финальный
     * ответ. JSON сбалансирован, ключи content/id/priority/status давали
     * только одно совпадение, а command_key не срабатывал — план уезжал в
     * чат сырым JSON. `todos` — это аргументы todowrite, а не отчёт. */
    const std::string kUser = "msg_000000000001";
    const std::string json_args =
        R"({"todos": [{"content": "Убрать мусорные каталоги", "id": "1", "priority": "high", "status": "completed"}]})";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(json_args));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(looks_like_tool_args_json(json_args));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
}

TEST(turn_verdict_does_not_close_task_on_a_json_array_of_tool_calls) {
    /* Б3 / BEHAVIOR_PARITY_PLAN И14.2: модель печатает МАССИВ вызовов
     * `[{"name":…,"arguments":{…}}]` текстом. Раньше детектор смотрел только
     * на `{`, массив проходил как `Completed` и уезжал в чат сырым JSON —
     * вместо отчёта пользователь видел неудобный массив. Массив — это вызов
     * (или их список), а не отчёт, и вести себя должен как одиночный объект. */
    const std::string kUser = "msg_000000000001";
    const std::string json_array =
        R"([{"name": "read_file", "arguments": {"path": "main.py"}}])";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(json_array));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(looks_like_tool_args_json(json_array));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
    /* Обычный JSON-массив-ОТЧЁТ (ключи ответа) массивом вызовов не считается. */
    ASSERT_FALSE(looks_like_tool_args_json(
        R"([{"summary": "готово"}, {"report": "файл записан"}])"));
}

TEST(turn_verdict_distinguishes_a_json_report_array_from_a_tool_array) {
    /* И15.3 / BEHAVIOR_PARITY_PLAN: массив — это вызов, только если внутри
 * ключи инструмента. Массив-ОТЧЁТ (ключи answer/summary/report/message)
 * обязан закрывать задачу как Completed, а не уходить в ToolArgsJson.
 * Иначе модель, которая честно оформила отчёт массивом, зациклится на
 * «это вызов, вызови инструмент». */
    const std::string kUser = "msg_000000000001";
    /* Достаточно длинный, чтобы пройти порог итога (300 символов): иначе
 * verdict = TooShort, и проверка падала бы не по своей причине.
 * Свой разделитель JSON: в тексте есть `)"`, которое закрыло бы R"(...)". */
    const std::string report_array =
        R"JSON([{"summary": "Работа выполнена полностью. Все файлы записаны, собраны и проверены — компиляция прошла, smoke-тесты зелёные, ошибок в консоли нет. Дополнительно проверены крайние случаи и совместимость с соседним кодом."}, {"report": "Подробности и список изменённых файлов приведены в журнале изменений."}])JSON";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(report_array));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_FALSE(looks_like_tool_args_json(report_array));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::Completed);
    ASSERT_TRUE(turn_completes_task(r, turn, kUser));
}

TEST(turn_verdict_does_not_show_an_unclosed_json_tool_call_in_chat) {
    /* ses_000000000514: модель печатала `{"path":…, "content":…}` как
 * финальный ответ, но JSON был ОБРЫВАН (нет финальной `}`), а последний
 * символ — кавычка. Ни `looks_like_tool_args_json` (требует баланса
 * скобок), ни `answer_looks_truncated` (смотрел только на последний
 * символ) его не ловили → JSON уезжал в чат вместо отчёта.
 * Теперь незакрытый JSON, начинающийся с `{`/`[`, считается обрывом
 * (Truncated), и цикл просит продолжить/дожать, а не закрывает задачу. */
    const std::string kUser = "msg_000000000001";
    /* Ровно как в логе: начинается с {, внутри path+content, НЕТ закрывающей }. */
    const std::string unclosed =
        R"({"path": "agness/ai/client.py", "content": "class AIHttpClient: )"
        + std::string(320, 'x') + R"(")";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(unclosed));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    /* Это НЕ готовый отчёт. */
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
    /* И это НЕ «вызов с валидными аргументами» — он оборван, а не завершён. */
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::Truncated);
}

TEST(turn_verdict_detects_tool_args_json_after_leading_text) {
    /* ses_000000000100, msg66: модель писала «19 тестов зелёные…» и ТОЛЬКО
 * потом печатала `{"todos": [...]}`. Старый looks_like_tool_args_json
 * смотрел на ПЕРВЫЙ символ текста — «1» из «19…» — и JSON в конце не
 * видел, поэтому финальный ответ уезжал в чат вместе с массивом todos.
 * Теперь ищем сбалансированный JSON-блок в любом месте и, если он
 * «доминирующий» (текст до него короткий), считаем это вызовом. */
    const std::string kUser = "msg_000000000001";
    const std::string with_text =
        "19 тестов зелёные. Пункт 6 закрыт — перехожу к браузеру.\n\n"
        R"({"todos": [{"content": "Оценить состояние", "id": "1"}]})";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(with_text));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    /* JSON-блок с ключом todos — это вызов todowrite, а не финальный отчёт,
 * даже если перед ним есть текст. */
    ASSERT_TRUE(looks_like_tool_args_json(with_text));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
}

TEST(turn_verdict_detects_tool_args_json_at_the_tail_of_a_long_report) {
    /* ses_000000000161: модель писала длинный отчёт, а в САМОМ КОНЦЕ
 * печатала `{"todos": [...]}`. Правило «доминирующего блока» (текст до
 * JSON ≤200 символов) считало такой блок не вызовом: `before` большой →
 * JSON снова уезжал в чат как «финальный отчёт». Теперь блок ловится и в
 * хвосте (после него только пробелы/разметка). */
    const std::string kUser = "msg_000000000001";
    /* Длинное вступление заведомо больше 200 символов. */
    std::string preamble = "Готово. За этот заход сделано: ";
    for (int i = 0; i < 12; ++i)
        preamble += "прочитаны файлы, переписаны модули, прогнаны тесты; ";
    const std::string with_text =
        preamble + "\n\n" +
        R"({"todos": [{"content": "Осталось", "id": "9", "status": "pending"}]})";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(with_text));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(looks_like_tool_args_json(with_text));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
}

TEST(turn_verdict_keeps_a_json_example_in_the_middle_of_a_report) {
    /* Отчёт с JSON-примером ПО СЕРЕДИНЕ (после него ещё много прозы) —
     * это отчёт, а не вызов: иначе модель, которая честно объясняет
     * формат, зациклилась бы на «это вызов, вызови инструмент». */
    const std::string kUser = "msg_000000000001";
    const std::string report =
        std::string(400, 'п') +
        R"( — формат такой: {"path": "a.py", "content": "..."} — )" +
        std::string(400, 'z');
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(report));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    /* JSON-пример в середине, после него ещё текст → не хвост и не начало. */
    ASSERT_FALSE(looks_like_tool_args_json(report));
    ASSERT_TRUE(turn_completes_task(r, turn, kUser));
}

TEST(turn_verdict_respects_runtime_min_len) {
    /* Порог итога — runtime-настройка (limit_min_final_answer_len).
     * Раньше здесь была константа, и профиль не мог её менять. */
    const std::string kUser = "msg_000000000001";
    const std::string answer = "Готово: файл записан, тесты проходят.";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(answer));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_EQ((int)turn_verdict(r, turn, kUser, answer.size()),
              (int)TurnVerdict::Completed);
    ASSERT_EQ((int)turn_verdict(r, turn, kUser, answer.size() + 1),
              (int)TurnVerdict::TooShort);
    /* Дефолт оставляет прежнее поведение (300). */
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::TooShort);
}

TEST(turn_verdict_does_not_show_task_arguments_in_chat) {
    /* Сессия 0.18.20: на «запусти субагента» модель напечатала
     * {"background":"да","description":...,"prompt":...} текстом. Ключей
     * path/content/cli у task нет, поэтому JSON считался финальным
     * ответом и уходил в чат сырым. */
    const std::string kUser = "msg_000000000001";
    const std::string task_args =
        R"({"background": "да", "description": "Двухполосный режим и тема",)"
        R"( "prompt": "Проект reader2. )" + std::string(350, 'x') + R"("})";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(task_args));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(looks_like_tool_args_json(task_args));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
}

TEST(turn_verdict_does_not_close_task_on_an_unfinished_final_answer) {    const std::string kUser = "msg_000000000001";
    /* Достаточно длинный текст, но последняя скобка открыта. */
    const std::string cut =
        std::string(350, 'x') + " converting `N%` to `(";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(cut));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(r.text().size() >= limits::kMinFinalAnswerLen);
    ASSERT_EQ((int)turn_verdict(r, turn, kUser), (int)TurnVerdict::Truncated);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
}

TEST(looks_like_code_answer_separates_report_from_code_dump) {    /* Отчёт с коротким примером — отчёт: пример половину текста не
     * занимает. Тот случай, ради которого порог и выбран. */
    const std::string report =
        "Готово. Создал файл main.py с калькулятором на tkinter: поле ввода, "
        "цифры, операции, равно. Запуск: python3 main.py.\n\n"
        "Пример использования:\n```python\nimport main\n```\n"
        "Если нужно меню или память вычислений — скажи.";
    ASSERT_TRUE(!looks_like_code_answer(report));

    /* Код вместо отчёта: фенс занимает почти весь текст. */
    std::string code = "```python\n";
    code += std::string(600, 'x');
    code += "\n```\n";
    ASSERT_TRUE(looks_like_code_answer(code));

    /* Протокольные метки в тексте — блок вызова не вырезался. */
    ASSERT_TRUE(looks_like_code_answer(
        std::string(500, ' ') + "wp_action\nTOOL: write_file"));
    ASSERT_TRUE(looks_like_code_answer("CONTENT_BEGIN\nimport os\n"));
    /* Пустой и чистый текст — не код. */
    ASSERT_TRUE(!looks_like_code_answer(""));
    ASSERT_TRUE(!looks_like_code_answer("Просто текст без кода."));
}

TEST(turn_verdict_does_not_close_task_on_code_instead_of_report) {
    /* И12.х: длинный «итог» из сплошного кода — не Completed. Ход без
     * вызовов с 4355 символами кода закрывал задачу «выполненной», хотя
     * файл так и не был записан (наблюдение qwen-flash: калькулятор). */
    const std::string kUser = "msg_000000000001";
    const std::string code = "```python\n" + std::string(700, 'x') + "\n```\n";

    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(code));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    ASSERT_TRUE(r.text().size() >= limits::kMinFinalAnswerLen);
    ASSERT_EQ((int)turn_verdict(r, turn, kUser), (int)TurnVerdict::CodeAnswer);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));

    /* Ход С вызовом тем же текстом — проверка кода к нему не применяется:
     * условие 5 требует ход без вызовов. Закрытый вызов при finish=stop
     * ведёт себя как в таблице И5.8 (см.
     * turn_verdict_sees_an_open_tool_part_even_with_a_final_finish): без
     * оснований продолжать — Completed, и код в тексте вызова — норма. */
    LlmResponse::reduce(r, LlmEvent::tool_call(
        "call_0", "write_file", json::JsonValue::object()));
    LlmResponse::reduce(r, LlmEvent::tool_result("call_0", ToolOutput()));
    const Message call_turn = turn_of(r, kUser);
    ASSERT_FALSE(call_turn.has_open_tool_part());
    ASSERT_EQ((int)turn_verdict(r, call_turn, kUser),
              (int)TurnVerdict::Completed);
}

TEST(turn_verdict_sees_an_open_tool_part_even_with_a_final_finish) {
    /* Порядок условий: незакрытая часть важнее «stop». Иначе задача
     * закроется по тексту, потеряв результат инструмента. */
    const std::string kUser = "msg_000000000001";
    LlmResponse r = response_with("stop", 400);
    Message turn = turn_of(r, kUser);
    /* Ровно то состояние, в котором оказывается ход с вызовом: finish
     * приведён адаптером к «tool-calls», но проверим и второй случай —
     * когда причина остановки «stop», а вызов не закрыт. */
    LlmResponse open = response_with("stop", 400);
    LlmResponse::reduce(open, LlmEvent::tool_call(
        "call_0", "list_skills", json::JsonValue::object()));
    Message open_turn = turn_of(open, kUser);
    ASSERT_TRUE(open_turn.has_open_tool_part());
    ASSERT_EQ((int)turn_verdict(open, open_turn, kUser),
              (int)TurnVerdict::ToolStillOpen);

    /* Закрытый вызов тех же данных — оснований продолжать нет. */
    LlmResponse::reduce(open, LlmEvent::tool_result("call_0", ToolOutput()));
    sync_tool_parts(open_turn, open);
    ASSERT_FALSE(open_turn.has_open_tool_part());
    ASSERT_EQ((int)turn_verdict(open, open_turn, kUser),
              (int)TurnVerdict::Completed);
    /* И turn (без вызовов) тоже закрыт — вывод не зависит от лишних
     * частей, а проверка не падает на пустой. */
    ASSERT_EQ((int)turn_verdict(r, turn, kUser), (int)TurnVerdict::Completed);
}

/* ======================================================================
 * И8.11: извлечение результата задачи из хода
 *
 * Проверяется на Message, потому что это чистая функция ответа хода, а
 * инструмент `task` зовёт её (subagent → run_subagent_turn). Четыре
 * случая — четыре разных ответа, и каждый из них в рантайме выглядел бы
 * одинаково, если бы порядок был не тот.
 * ====================================================================== */

TEST(a_turn_text_is_the_answer_even_when_a_tool_failed_beside_it) {
    Message turn;
    turn.role = kRoleAssistant;
    turn.parts.push_back(MessagePart::text("Прочитал, но вывода нет."));

    /* Случай, ради которого порядок «текст, потом остальное» выбран: у хода
     * есть И текст, И упавший вызов. Отдать ошибку вызова — значит
     * выбросить объяснение, которое субагент уже составил. */
    ToolOutput out;
    out.output = "вывод";
    turn.parts.push_back(MessagePart::tool("call_0", "read_file").set_error(
        "[запрещено] инструмент запрещён правилом"));
    turn.parts.push_back(MessagePart::tool("call_1", "bash").set_result(out));

    ASSERT_EQ(turn.task_answer(), std::string("Прочитал, но вывода нет."));
}

TEST(a_turn_without_text_falls_back_to_the_error_of_its_last_call) {
    Message turn;
    turn.role = kRoleAssistant;
    ToolOutput out;
    out.output = "вывод";
    /* Хелпер, который отработал, и потом хелпер, который нет: итог хода —
     * ПОСЛЕДНИЙ вызов, и его ошибка полезнее вывода предыдущего. */
    turn.parts.push_back(MessagePart::tool("call_0", "bash").set_result(out));
    turn.parts.push_back(MessagePart::tool("call_1", "grep_search").set_error(
        "[ошибка] файла нет"));

    ASSERT_EQ(turn.task_answer(), std::string("[ошибка] файла нет"));
}

TEST(a_turn_without_text_falls_back_to_the_output_of_its_last_call) {
    Message turn;
    turn.role = kRoleAssistant;
    ToolOutput out;
    out.output = "структура проекта";
    turn.parts.push_back(MessagePart::tool("call_0", "list").set_result(out));

    ASSERT_EQ(turn.task_answer(), std::string("структура проекта"));
}

TEST(a_turn_with_nothing_to_answer_answers_nothing) {
    /* Не «текст по умолчанию» и не вывод ПЕРВОГО вызова: пустой ответ
     * обязан остаться пустым, иначе вызывающий получит то, чего
     * субагент не говорил. */
    Message turn;
    turn.role = kRoleAssistant;
    turn.parts.push_back(MessagePart::reasoning("размышление без ответа"));
    ASSERT_EQ(turn.task_answer(), std::string());

    /* Незакрытый вызов — не ответ: ход не закончен, и его вывода ещё
     * нет. */
    Message running;
    running.role = kRoleAssistant;
    running.parts.push_back(
        MessagePart::tool("call_0", "bash").set_running());
    ASSERT_EQ(running.task_answer(), std::string());

    /* И незакрытый вызов НЕ ОТМЕНЯЕТ то, что уже есть: у хода, который
     * оборвался на втором вызове, ответом остаётся вывод первого.
     * Проверка отдельная от предыдущей, потому что по построению они
     * различаются только ей: у вызова в состоянии «работает» вывода нет
     * вовсе (И7.9), так что «взять его» молча даёт пустоту — и без этой
     * строки порядок выбора между вызовами не был бы виден. */
    Message interrupted;
    interrupted.role = kRoleAssistant;
    ToolOutput out;
    out.output = "промежуточный";
    interrupted.parts.push_back(
        MessagePart::tool("call_0", "bash").set_result(out));
    interrupted.parts.push_back(
        MessagePart::tool("call_1", "bash").set_running());
    ASSERT_EQ(interrupted.task_answer(), std::string("промежуточный"));
    /* Порядок дел: пустой результат открытого вызова — тоже пустой. */
    ToolOutput none;
    Message pending;
    pending.role = kRoleAssistant;
    pending.parts.push_back(MessagePart::tool("call_1", "bash").set_result(none));
    ASSERT_EQ(pending.task_answer(), std::string());
}

/* ======================================================================
 * И11.3: длительность вызова
 * ======================================================================
 *
 * Проверяется МЕХАНИЗМ, а не то, что «время где-то есть»: до И11.3 в
 * модели не было ни одного поля времени, и «длительность хода» было нечем
 * показать. Источник выбран один (шапка core/timeline.h, отклонение 152) —
 * интервал между двумя переходами состояния, которые у вызова и так есть.
 *
 * Сон здесь НЕ украшение: без реального интервала между set_running и
 * set_result проверка «время посчиталось» была бы зелёной и на коде, где
 * длительность всегда 0. */

namespace {

/* Пауза, после которой длительность обязана быть не меньше. Сон короче
 * запрошенного не бывает, а длиннее — бывает, поэтому проверки только
 * на «не меньше». */
void sleep_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

} // namespace

TEST(the_duration_of_a_call_is_measured_between_its_start_and_its_outcome) {
    MessagePart call = MessagePart::tool("call_0", "read_file");
    /* До старта времени нет, и это НЕ ноль: ноль означал бы «отработал
     * мгновенно», а правды здесь не известно. */
    ASSERT_EQ(call.state(), ToolState::Pending);
    ASSERT_FALSE(call.has_duration());
    ASSERT_TRUE(call.duration_ms() < 0);

    call.set_running();
    ASSERT_EQ(call.state(), ToolState::Running);
    /* У работающего вызова времени ещё нет — закрывать его нечем, и
     * «работает, 0 мс» на дереве читалось бы как «отработал мгновенно». */
    ASSERT_TRUE(call.duration_ms() < 0);

    sleep_ms(30);
    call.set_result(ToolOutput());
    ASSERT_EQ(call.state(), ToolState::Completed);
    ASSERT_TRUE(call.has_duration());
    if (call.duration_ms() < 30) {
        std::cerr << "  длительность " << call.duration_ms()
                  << " мс корота интервала 30 мс" << std::endl;
    }
    ASSERT_TRUE(call.duration_ms() >= 30);
}

TEST(a_refused_call_is_timed_too_and_not_only_a_successful_one) {
    /* Отказ — тоже исход вызова. Без времени остались бы ровно те
     * вызовы, о которых человек хочет знать больше всего: тот, который
     * он не разрешил, и тот, которому отказал режим. */
    MessagePart refused = MessagePart::tool("call_1", "bash").set_running();
    sleep_ms(20);
    refused.set_error("[отказ] пользователь не разрешил");
    ASSERT_EQ(refused.state(), ToolState::Error);
    if (refused.duration_ms() < 20) {
        std::cerr << "  у отказавшегося вызова длительность "
                  << refused.duration_ms() << " мс" << std::endl;
    }
    ASSERT_TRUE(refused.duration_ms() >= 20);
}

TEST(the_second_set_running_does_not_move_the_start_of_the_call) {
    /* Ровно то, что делает цикл: set_running перед запуском инструмента,
     * а потом sync_tool_parts закрывает вызов — и по дороге может снова
     * коснуться состояния. Если бы второе касание двигало начало, у части
     * с задержкой между стартом и закрытием длительность съехала бы в
     * ноль, и это молча выглядело бы как «инструмент отработал мгновенно». */
    MessagePart call = MessagePart::tool("call_2", "bash");
    call.set_running();
    sleep_ms(25);
    call.set_running();
    sleep_ms(25);
    call.set_result(ToolOutput());
    if (call.duration_ms() < 50) {
        std::cerr << "  повторный set_running съел начало: длительность "
                << call.duration_ms() << " мс вместо 50+ мс" << std::endl;
    }
    ASSERT_TRUE(call.duration_ms() >= 50);
}

TEST(a_part_that_never_ran_has_no_duration_and_a_text_part_never_gets_one) {
    /* Вызов, закрытый ошибкой ещё в адаптере (мусорный блок вызова),
     * никогда не начинал работу — и времени у него нет. То же у части не
     * того вида: состояние инструмента не может быть у текстовой
     * части. */
    MessagePart broken = MessagePart::tool("call_3", "bash");
    broken.set_error("[ошибка] блок вызова не разобран");
    ASSERT_EQ(broken.state(), ToolState::Error);
    ASSERT_FALSE(broken.has_duration());

    MessagePart text = MessagePart::text("просто текст");
    text.set_running();
    text.set_result(ToolOutput());
    ASSERT_EQ(text.kind(), PartKind::Text);
    ASSERT_FALSE(text.has_duration());
}

TEST(the_second_outcome_does_not_measure_the_call_again) {
    /* Ровно то, что делает цикл с ходом из ДВУХ вызовов: синхронизация
     * закрывает все вызовы ответа, поэтому после второго инструмента
     * первый закрывается ВТОРЫМ разом. Без защиты «посчитать один раз» его
     * длительность выросла бы на время второго вызова, и дерево показало
     * бы первому вызову время, которого он не занимал. */
    MessagePart first = MessagePart::tool("call_0", "read_file").set_running();
    sleep_ms(20);
    first.set_result(ToolOutput());
    const long long after_first = first.duration_ms();
    ASSERT_TRUE(after_first >= 20);
    /* Второй вызов отработал, синхронизация прошла по обоим. */
    MessagePart second = MessagePart::tool("call_1", "bash").set_running();
    sleep_ms(20);
    second.set_result(ToolOutput());
    first.set_result(ToolOutput());
    if (first.duration_ms() != after_first) {
        std::cerr << "  повторный исход переписал длительность: было "
                  << after_first << ", стало " << first.duration_ms()
                  << " мс" << std::endl;
    }
    ASSERT_EQ(first.duration_ms(), after_first);
}

TEST(a_duration_that_came_from_the_file_is_a_value_and_not_a_measurement) {
    /* Разбор файла сессии — единственный законный путь восстановить
     * длительность: процесса, который её мерил, после перезагрузки уже
     * нет. Значение поэтому просто кладётся, а не вычисляется заново. */
    MessagePart restored = MessagePart::tool("call_4", "read_file");
    restored.restore_duration_ms(1500);
    ASSERT_TRUE(restored.has_duration());
    ASSERT_EQ(restored.duration_ms(), 1500LL);
    ASSERT_EQ((int)restored.state(), (int)ToolState::Pending);

    /* Отрицательное значение — не длительность: правдоподобная цифра из
     * битой строки не должна становиться временем вызова. */
    MessagePart bad = MessagePart::tool("call_5", "read_file");
    bad.restore_duration_ms(-7);
    ASSERT_FALSE(bad.has_duration());
}

/* Короткий JSON-вызов инструмента (например, bash `{"command":...}`) РАНЬШЕ
 * уходил в TooShort: длина < порога итога, а ToolArgsJson проверялся после.
 * В ses_000000000496 это привело к тому, что reminder советовал write_file
 * вместо нужного bash. Теперь ToolArgsJson проверяется ДО TooShort. */
TEST(turn_verdict_tool_args_json_beats_too_short_for_command) {
    const std::string kUser = "msg_000000000001";
    const std::string json_cmd =
        R"({"command": "cd /tmp && python3 -c \"import PyQt5\" 2>&1 | head -5"})";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(json_cmd));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);

    /* Короче порога итога (300), но это аргументы инструмента, а не ответ. */
    ASSERT_TRUE(json_cmd.size() < 300);
    ASSERT_TRUE(looks_like_tool_args_json(json_cmd));
    ASSERT_EQ((int)turn_verdict(r, turn, kUser),
              (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));

    /* Короткий обычный текст по-прежнему TooShort, а не ToolArgsJson. */
    const std::string plain = "ещё думаю";
    LlmResponse r2;
    LlmResponse::reduce(r2, LlmEvent::text_start());
    LlmResponse::reduce(r2, LlmEvent::text_delta(plain));
    LlmResponse::reduce(r2, LlmEvent::text_end());
    LlmResponse::reduce(r2, LlmEvent::finish("stop"));
    const Message turn2 = turn_of(r2, kUser);
    ASSERT_EQ((int)turn_verdict(r2, turn2, kUser), (int)TurnVerdict::TooShort);
}

/* ses_000000000514: провайдер (kilo-auto) дописал к JSON вызова хвост
 * </rfl:parameter>, из-за чего текст не оканчивался на '}' и old-guard
 * считал его «финальным отчётом». Новый разбор берёт первый сбалансированный
 * {…} и игнорирует хвост. */
TEST(tool_args_json_with_trailing_markup_is_still_a_call) {
    const std::string kUser = "msg_000000000001";
    const std::string text =
        R"({"path": "reader2/main_window.py", "query": "    def on_recent(self):\n            menu.setOptions(QInputDialog.UseListViewForAlternatives)\n"})"
        "\n</rfl:parameter>";
    ASSERT_TRUE(looks_like_tool_args_json(text));
    ASSERT_TRUE(looks_like_tool_call_markup(text));
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    LlmResponse::reduce(r, LlmEvent::text_delta(text));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);
    ASSERT_EQ((int)turn_verdict(r, turn, kUser), (int)TurnVerdict::ToolArgsJson);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
}

TEST(tool_call_markup_is_detected_but_prose_is_not) {
    ASSERT_TRUE(looks_like_tool_call_markup(
        "<rfl:parameter name=\"path\">x</rfl:parameter>"));
    ASSERT_TRUE(looks_like_tool_call_markup("<tool_call>foo</tool_call>"));
    ASSERT_TRUE(looks_like_tool_call_markup("<function_call>bar"));
    ASSERT_FALSE(looks_like_tool_call_markup("Обычный текстовый отчёт без тегов."));
    /* JSON-отчёт с явными ключами ответа — НЕ аргументы инструмента. */
    ASSERT_FALSE(looks_like_tool_args_json(
        R"({"summary": "готово", "files": ["a.py"]})"));
}

/* ses_000000000006: агент сжёг все шаги и закончил отчётом «исправьте
 * вручную строку 12». Такой текст — не итог, а передача работы
 * пользователю. Детектор называет маркеры, а не «упоминает ли текст
 * пользователя вообще»: обычный отчёт («запустите программу командой …»)
 * передачей не считается. */
TEST(looks_like_user_handoff_catches_delegation_not_mentions) {
    ASSERT_TRUE(looks_like_user_handoff(
        "В library.py нужно исправить вручную строку 12."));
    ASSERT_TRUE(looks_like_user_handoff("Остальное сделайте сами."));
    ASSERT_TRUE(looks_like_user_handoff("Проверьте у себя перед запуском."));
    ASSERT_TRUE(looks_like_user_handoff("Please fix it manually."));
    /* Обыenciones отчёт: как запустить — это инструкция, а не передача. */
    ASSERT_FALSE(looks_like_user_handoff(
        "Готово. Запустить: venv/bin/python main.py. Тесты зелёные."));
    ASSERT_FALSE(looks_like_user_handoff(
        "Файл settings_dialog.py изменён, тема теперь применяется."));
}

/* Ход с передачей работы пользователю не должен закрывать задачу. */
TEST(turn_verdict_rejects_a_report_that_hands_work_to_the_user) {
    const std::string kUser = "msg_000000000001";
    LlmResponse r;
    LlmResponse::reduce(r, LlmEvent::text_start());
    /* Текст обязан быть ДЛИННЕ порога итога: иначе сработает TooShort
 * (он проверяется раньше), и проверка не увидела бы передачу работы. */
    LlmResponse::reduce(r, LlmEvent::text_delta(
        "Правки в меню настроек внесены, тема и макет теперь применяются. "
        "Но в library.py нужно исправить вручную строку 12 — я не успел, "
        "и пагинацию по страницам тоже не сделал. Проверьте у себя перед "
        "запуском: запустите smoke-тесты и посмотрите, всё ли работает. "
        "Остальное доделайте сами, у меня кончился бюджет шагов."));
    LlmResponse::reduce(r, LlmEvent::text_end());
    LlmResponse::reduce(r, LlmEvent::finish("stop"));
    const Message turn = turn_of(r, kUser);
    ASSERT_EQ((int)turn_verdict(r, turn, kUser), (int)TurnVerdict::HandedOff);
    ASSERT_FALSE(turn_completes_task(r, turn, kUser));
}

/* --- Изображения (мультимодальность) --- */

/* Реплика из одной картинки — ЗАКОННАЯ, и она обязана доехать до модели.
 *
 * Это ровно тот случай, на котором всё ломалось: человек присылает
 * скриншот без подписи, и «пустой текст» не должен съедать реплику. До
 * правки such реплика либо терялась (пустой pending не флашился), либо
 * уезжала с `"content": ""` — то есть модель отвечала «не вижу картинки».
 */
TEST(to_model_messages_delivers_an_image_without_any_text) {
    Message m = Message::user(std::string(),
                              {ImagePart{"data:image/png;base64,AAAA", "image/png"}});
    const std::vector<ModelMessage> msgs = to_model_messages({m});

    ASSERT_EQ(msgs.size(), size_t(1));
    ASSERT_EQ(msgs[0].role, std::string(kRoleUser));
    ASSERT_TRUE(msgs[0].content.empty());
    ASSERT_EQ(msgs[0].images.size(), size_t(1));
    ASSERT_EQ(msgs[0].images[0].url, std::string("data:image/png;base64,AAAA"));
    ASSERT_EQ(msgs[0].images[0].media_type, std::string("image/png"));
}

/* Картинка приезжает ВМЕСТЕ с текстом, в одной реплике: вопрос и
 * присланное — это одна реплика человека, а не две. */
TEST(to_model_messages_keeps_image_and_text_in_one_message) {
    Message m = Message::user("что здесь не так?",
                              {ImagePart{"data:image/jpeg;base64,BBBB", "image/jpeg"}});
    const std::vector<ModelMessage> msgs = to_model_messages({m});

    ASSERT_EQ(msgs.size(), size_t(1));
    ASSERT_EQ(msgs[0].content, std::string("что здесь не так?"));
    ASSERT_EQ(msgs[0].images.size(), size_t(1));
    ASSERT_EQ(msgs[0].images[0].url, std::string("data:image/jpeg;base64,BBBB"));
}

/* Две картинки не теряются и сохраняют порядок: порядок вложений человек
 * видит в списке под полем ввода, и он же определяет, в каком порядке
 * изображения приходят модели. */
TEST(to_model_messages_keeps_every_image_in_order) {
    Message m = Message::user(std::string(), {
        ImagePart{"data:image/png;base64,AAA", "image/png"},
        ImagePart{"data:image/png;base64,BBB", "image/png"},
    });
    const std::vector<ModelMessage> msgs = to_model_messages({m});

    ASSERT_EQ(msgs.size(), size_t(1));
    ASSERT_EQ(msgs[0].images.size(), size_t(2));
    ASSERT_TRUE(msgs[0].images[0].url.find("AAA") != std::string::npos);
    ASSERT_TRUE(msgs[0].images[1].url.find("BBB") != std::string::npos);
}

/* Картинка НЕ приклеивается к реплике ассистента.
 *
 * Изображения присылает человек, и «я видел картинку» в реплике
 * ассистента — не формат OpenAI, а выдумка: половина провайдеров ответит
 * на такую реплику ошибкой разбора, и это выглядело бы как «модель
 * сломалась», хотя сломалось бы прикрепление.
 */
TEST(to_model_messages_never_attaches_images_to_an_assistant_turn) {
    Message a;
    a.role = kRoleAssistant;
    a.parts.push_back(MessagePart::image("data:image/png;base64,AAA",
                                         "image/png"));
    a.parts.push_back(MessagePart::text("Вижу скриншот."));

    const std::vector<ModelMessage> msgs = to_model_messages({a});
    ASSERT_EQ(msgs.size(), size_t(1));
    ASSERT_EQ(msgs[0].role, std::string(kRoleAssistant));
    ASSERT_TRUE(msgs[0].images.empty());
}

/* Пустой url — не изображение: такая часть пропускается, а не уезжает
 * провайдеру как `{"type":"image_url","image_url":{"url":""}}`. */
TEST(to_model_messages_drops_an_image_without_a_url) {
    Message m = Message::user(std::string(), {ImagePart{"", "image/png"}});
    const std::vector<ModelMessage> msgs = to_model_messages({m});
    ASSERT_TRUE(msgs.empty());
}

/* Изображение переживает файл сессии.
 *
 * Проверяется не «часть записалась», а «вернулась РАБОЧЕЙ»: без обратного
 * разбора round-trip был бы зелёным на записи, которая ничего не
 * восстанавливает, — ровно тот класс дефекта, который в И11.3 стоил
 * «длительность есть в файле, но её никто не читает».
 */
TEST(image_part_survives_the_session_file) {
    Message m = Message::user("по скриншоту",
                              {ImagePart{"data:image/png;base64,CCCC", "image/png"}});
    SessionFile f;
    f.messages.push_back(m);

    /* Свой каталог, а не общий хелпер: tmp_dir() живёт в
     * test_session_store.cpp и этому файлу не виден, а заводить общий
     * ради одного вызова значило бы новую точку, которую надо помнить в
     * двух местах. */
    const std::string path =
        std::string("/tmp/wp_coder_img_msg_") + std::to_string(::getpid()) +
        ".json";
    /* Причина печатается ДО проверки, а не после: ASSERT_TRUE в этом
     * наборе не поддерживает `<<` (см. test_framework.h), и падение
     * «ASSERT_TRUE failed» на ошибке сохранения не сказало бы, ЧТО именно
     * не сохранилось. */
    std::string save_err;
    if (!SessionArchive::save(path, f, &save_err)) {
        std::cerr << "  сессия не сохранилась: " << save_err << std::endl;
    }
    ASSERT_TRUE(save_err.empty());

    SessionFile back;
    std::string err;
    if (!SessionArchive::load(path, back, &err)) {
        std::cerr << "  сессия не прочиталась: " << err << std::endl;
    }
    ASSERT_TRUE(err.empty());

    ASSERT_EQ(back.messages.size(), size_t(1));
    const std::vector<MessagePart>& parts = back.messages[0].parts;
    ASSERT_EQ(parts.size(), size_t(2));
    ASSERT_TRUE(parts[0].is(PartKind::Image));
    ASSERT_EQ(parts[0].image_url(), std::string("data:image/png;base64,CCCC"));
    ASSERT_EQ(parts[0].image_media_type(), std::string("image/png"));
    ASSERT_TRUE(parts[1].is(PartKind::Text));
    std::remove(path.c_str());
}

/* Retry — служебная часть для пост-мортема: она сохраняется в сессии, но
 * НЕ уходит модели. Иначе причина отказа провайдера («429 rate limited»)
 * попала бы в контекст как реплика ассистента и сбила бы следующий ход. */
TEST(retry_part_is_persisted_but_not_sent_to_the_model) {
    Message u = Message::user("привет");
    Message a = Message::assistant(u.id);
    a.parts.push_back(MessagePart::retry(2, 1500, "429 rate limited"));

    const std::vector<ModelMessage> only_retry = to_model_messages({u, a});
    /* Сообщение без содержимого отбрасывается: у модели остаётся только
     * реплика человека. */
    ASSERT_EQ(only_retry.size(), size_t(1));
    ASSERT_EQ(only_retry[0].role, std::string(kRoleUser));

    /* Следующий настоящий ход доставляется, и причина повтора в него не
     * протекает. */
    Message next = Message::assistant(u.id);
    next.parts.push_back(MessagePart::text("итог"));
    const std::vector<ModelMessage> both = to_model_messages({u, a, next});
    ASSERT_EQ(both.size(), size_t(2));
    ASSERT_TRUE(both[1].content.find("429") == std::string::npos);
    ASSERT_TRUE(both[1].content.find("итог") != std::string::npos);
}
