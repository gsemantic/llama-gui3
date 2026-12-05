// message.cpp — сессионная модель сообщений (И5.4), работа с историей (И5.7).

#include "message.h"
#include "json_utils.h"
#include "limits.h"
#include "prompts.h"   /* kCompactionContinueText: единственный источник текста
                       * реплики автопродолжения (И7.7) */

namespace coder {
namespace {

const std::string& empty_string() {
    static const std::string kEmpty;
    return kEmpty;
}

const json::JsonValue& empty_json() {
    static const json::JsonValue kEmpty;
    return kEmpty;
}

const std::vector<std::string>& empty_ids() {
    static const std::vector<std::string> kEmpty;
    return kEmpty;
}

const ToolOutput& empty_output() {
    static const ToolOutput kEmpty;
    return kEmpty;
}

bool is_tool_part(const MessagePart& p) {
    return p.kind() == PartKind::Tool;
}

/* Результат или отказ: то, что уходит модели отдельной репликой. */
bool is_tool_outcome(const MessagePart& p) {
    return is_tool_part(p) && p.has_result();
}

} // namespace

const char* tool_state_name(ToolState s) {
    switch (s) {
        case ToolState::Pending:   return "pending";
        case ToolState::Running:   return "running";
        case ToolState::Completed: return "completed";
        case ToolState::Error:     return "error";
    }
    return "?";
}

const char* part_kind_name(PartKind k) {
    switch (k) {
        case PartKind::Text:       return "text";
        case PartKind::Reasoning:  return "reasoning";
        case PartKind::Tool:       return "tool";
        case PartKind::StepStart:  return "step_start";
        case PartKind::StepFinish: return "step_finish";
        case PartKind::Patch:      return "patch";
        case PartKind::Retry:      return "retry";
        case PartKind::Compaction: return "compaction";
        /* Имя вида — это тег в файле сессии и в JSON для UI (И7.7).
         * Оно совпадает с маркером порта (metadata.compaction_continue),
         * и менять его молча нельзя: сессия, записанная старой версией,
         * перестанет читаться, а читается она этим же кодом. */
        case PartKind::CompactionContinue: return "compaction_continue";
        case PartKind::Subtask:    return "subtask";
        /* Имя вида — тег в файле сессии и в JSON для UI. «image» короткое
         * и совпадает с природой вида; отдельного маркера в промпте у него
         * нет (см. правило в message.h: служебные виды не имеют формата). */
        case PartKind::Image:      return "image";
    }
    return "unknown";
}

/* --- Фабрики --- */

MessagePart MessagePart::text(std::string text) {
    MessagePart p(PartKind::Text);
    p.text_ = std::move(text);
    return p;
}

MessagePart MessagePart::reasoning(std::string text) {
    MessagePart p(PartKind::Reasoning);
    p.text_ = std::move(text);
    return p;
}

MessagePart MessagePart::tool(std::string call_id, std::string tool_name,
                              json::JsonValue args) {
    return tool(std::move(call_id), std::move(tool_name), std::move(args),
                std::string());
}

MessagePart MessagePart::tool(std::string call_id, std::string tool_name,
                              json::JsonValue args, std::string raw_block) {
    MessagePart p(PartKind::Tool);
    p.call_id_ = std::move(call_id);
    p.tool_name_ = std::move(tool_name);
    p.args_ = std::move(args);
    /* Сырой блок вызова хранится рядом с разобранными аргументами.
     * В транскрипт уходит ИМЕННО он, а не пересобранный из аргументов:
     * модель должна увидеть тот же блок, который сама и написала. Иначе
     * на следующем шаге она получит другой текст своего же вызова и не
     * сможет соотнести его с тем, что собиралась сделать. Пустой блок —
     * обычное дело при нативном вызове: тогда транскрипт собирается из
     * аргументов, и это всё равно текст самой модели. */
    p.text_ = std::move(raw_block);
    return p;
}

MessagePart MessagePart::step_start(std::string step_name) {
    MessagePart p(PartKind::StepStart);
    p.step_name_ = std::move(step_name);
    return p;
}

MessagePart MessagePart::step_finish(std::string step_name) {
    MessagePart p(PartKind::StepFinish);
    p.step_name_ = std::move(step_name);
    return p;
}

MessagePart MessagePart::patch(std::string snapshot_hash,
                               json::JsonValue files) {
    MessagePart p(PartKind::Patch);
    p.snapshot_hash_ = std::move(snapshot_hash);
    p.files_ = std::move(files);
    return p;
}

MessagePart MessagePart::retry(int attempt, int next_attempt_in_ms,
                               std::string reason) {
    MessagePart p(PartKind::Retry);
    p.attempt_ = attempt;
    p.next_attempt_in_ms_ = next_attempt_in_ms;
    p.text_ = std::move(reason);
    return p;
}

const std::string& MessagePart::retry_reason() const {
    static const std::string kEmpty;
    return kind_ == PartKind::Retry ? text_ : kEmpty;
}

MessagePart MessagePart::compaction(std::string summary,
                                    std::vector<std::string> replaced_ids) {
    MessagePart p(PartKind::Compaction);
    p.text_ = std::move(summary);
    p.replaced_ids_ = std::move(replaced_ids);
    return p;
}

MessagePart MessagePart::compaction_continue() {
    MessagePart p(PartKind::CompactionContinue);
    p.text_ = kCompactionContinueText;
    return p;
}

MessagePart MessagePart::image(std::string url, std::string media_type) {
    MessagePart p(PartKind::Image);
    p.image_url_ = std::move(url);
    p.image_media_type_ = std::move(media_type);
    return p;
}

MessagePart MessagePart::subtask(std::string task_id, std::string subagent) {
    MessagePart p(PartKind::Subtask);
    p.task_id_ = std::move(task_id);
    p.subagent_ = std::move(subagent);
    return p;
}

/* --- Аксессоры --- */

const std::string& MessagePart::text() const {
    if (kind_ != PartKind::Text && kind_ != PartKind::Reasoning &&
        kind_ != PartKind::Compaction &&
        kind_ != PartKind::CompactionContinue) {
        return empty_string();
    }
    return text_;
}

const std::string& MessagePart::call_id() const {
    if (!is_tool_part(*this)) return empty_string();
    return call_id_;
}

const std::string& MessagePart::tool_name() const {
    if (!is_tool_part(*this)) return empty_string();
    return tool_name_;
}

const json::JsonValue& MessagePart::args() const {
    if (!is_tool_part(*this)) return empty_json();
    return args_;
}

const std::string& MessagePart::raw_call() const {
    if (!is_tool_part(*this)) return empty_string();
    return text_;
}

const ToolOutput& MessagePart::output() const {
    if (!is_tool_part(*this) || state_ != ToolState::Completed) {
        return empty_output();
    }
    return output_;
}

const std::string& MessagePart::error() const {
    if (!is_tool_part(*this) || state_ != ToolState::Error) {
        return empty_string();
    }
    return error_;
}

bool MessagePart::has_result() const {
    return is_tool_part(*this) &&
           (state_ == ToolState::Completed || state_ == ToolState::Error);
}

const std::string& MessagePart::step_name() const {
    if (kind_ != PartKind::StepStart && kind_ != PartKind::StepFinish) {
        return empty_string();
    }
    return step_name_;
}

const std::string& MessagePart::snapshot_hash() const {
    if (kind_ != PartKind::Patch) return empty_string();
    return snapshot_hash_;
}

const json::JsonValue& MessagePart::files() const {
    if (kind_ != PartKind::Patch) return empty_json();
    return files_;
}

const std::string& MessagePart::task_id() const {
    if (kind_ != PartKind::Subtask) return empty_string();
    return task_id_;
}

const std::string& MessagePart::subagent() const {
    if (kind_ != PartKind::Subtask) return empty_string();
    return subagent_;
}

const std::vector<std::string>& MessagePart::replaced_ids() const {
    if (kind_ != PartKind::Compaction) return empty_ids();
    return replaced_ids_;
}

/* Геттеры изображения отвечают ПУСТОЙ СТРОКОЙ на части других видов, а не
 * значением поля: иначе чтение `image_url()` у текстовой части отдавало бы
 * случайные байты, и «у картинки нет url» стало бы неотличимо от «это не
 * картинка» — то есть от молчаливой ошибки. То же правило, что у
 * step_name/snapshot_hash/task_id выше. */
const std::string& MessagePart::image_url() const {
    if (kind_ != PartKind::Image) return empty_string();
    return image_url_;
}

const std::string& MessagePart::image_media_type() const {
    if (kind_ != PartKind::Image) return empty_string();
    return image_media_type_;
}

/* --- Переходы состояния вызова --- */

void MessagePart::begin_timing() {
    /* Начало пишется ОДИН раз. Повторный set_running (синхронизация
     * состояния вызова, sync_tool_parts) не должен сдвигать начало: иначе
     * длительность считалась бы от последнего касания, а не от старта. */
    if (!timing_started_) {
        timing_started_ = true;
        started_at_ = std::chrono::steady_clock::now();
    }
}

void MessagePart::finish_timing() {
    if (!timing_started_ || duration_ms_ >= 0) return;
    duration_ms_ = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - started_at_)
                       .count();
}

MessagePart& MessagePart::set_running() {
    if (is_tool_part(*this)) {
        begin_timing();
        state_ = ToolState::Running;
    }
    return *this;
}

MessagePart& MessagePart::set_result(ToolOutput out) {
    if (!is_tool_part(*this)) return *this;
    output_ = std::move(out);
    error_.clear();
    state_ = ToolState::Completed;
    finish_timing();
    return *this;
}

MessagePart& MessagePart::restore_duration_ms(long long ms) {
    if (!is_tool_part(*this) || ms < 0) return *this;
    duration_ms_ = ms;
    return *this;
}

MessagePart& MessagePart::clear_output() {
    /* Только на ЗАВЕРШЁННОМ вызове: у работающего инструмента вывода ещё
     * нет, а у отказавшего он и так короткий, и метка «очищено» на отказе
     * сбила бы с толку. Возврат ссылки — как у соседних переходов. */
    if (!is_tool_part(*this) || state_ != ToolState::Completed) return *this;
    output_cleared_ = true;
    return *this;
}

MessagePart& MessagePart::set_error(std::string error) {
    if (!is_tool_part(*this)) return *this;
    error_ = std::move(error);
    /* Прежний результат сбрасывается: у вызова может быть ровно один
     * исход, и оставшийся в output() вывод успешного вызова выглядел бы
     * как результат текущего. */
    output_ = ToolOutput();
    state_ = ToolState::Error;
    /* Отказ — тоже исход вызова, и он занимал столько же времени, сколько
     * занял бы успех: сюда попадает и ожидание разрешения человека, и
     * отказ режима. Длительность без исхода осталась бы «не измерено»,
     * то есть у дерева не было бы времени именно у тех вызовов, о которых
     * человек хочет знать больше всего. */
    finish_timing();
    return *this;
}

/* --- Message --- */

Message Message::user(std::string text) {
    Message m;
    m.id = ids().next_msg();
    m.role = kRoleUser;
    if (!text.empty()) m.parts.push_back(MessagePart::text(std::move(text)));
    return m;
}

Message Message::user(std::string text, std::vector<ImagePart> images) {
    Message m = Message::user(std::string());
    /* Картинки — ДО текста (см. объявление в message.h). Часть без текста
     * не создаётся: пустая текстовая часть у половины провайдеров считается
     * ошибкой разбора, а реплика из одних изображений — законный формат. */
    for (auto& img : images) {
        if (img.url.empty()) continue;
        m.parts.push_back(MessagePart::image(std::move(img.url),
                                             std::move(img.media_type)));
    }
    if (!text.empty()) m.parts.push_back(MessagePart::text(std::move(text)));
    return m;
}

Message Message::assistant(std::string parent_id) {
    Message m;
    m.id = ids().next_msg();
    m.role = kRoleAssistant;
    m.parent_id = std::move(parent_id);
    return m;
}

Message Message::compaction_continue() {
    Message m = Message::user(std::string());
    m.parts.push_back(MessagePart::compaction_continue());
    return m;
}

bool Message::has_open_tool_part() const {
    for (const MessagePart& p : parts) {
        if (p.is_open()) return true;
    }
    return false;
}

std::string Message::text() const {
    std::string out;
    for (const MessagePart& p : parts) {
        if (p.kind() != PartKind::Text) continue;
        if (!out.empty()) out += "\n\n";
        out += p.text();
    }
    return out;
}

std::string Message::task_answer() const {
    /* 1. Текст хода: он и есть ответ, всё остальное — запасной путь. */
    const std::string own = text();
    if (!own.empty()) return own;

    /* 2 и 3. Последняя ЗАКРЫТАЯ tool-часть: ошибка важнее вывода.
     * Порядок частей не перебирается «до последней ошибки» — берётся
     * именно последний вызов хода, потому что он и есть его итог, а
     * ошибка трёхшаговой давности описывала бы уже не то, чем закончился
     * ход. */
    const MessagePart* last_tool = nullptr;
    for (const MessagePart& p : parts) {
        if (p.kind() != PartKind::Tool) continue;
        if (p.state() == ToolState::Pending || p.state() == ToolState::Running) {
            continue;
        }
        last_tool = &p;
    }
    if (last_tool == nullptr) return std::string();
    if (last_tool->state() == ToolState::Error && !last_tool->error().empty()) {
        return last_tool->error();
    }
    return last_tool->output().output;
}

std::string Message::to_model_string() const {
    const std::vector<ModelMessage> msgs = to_model_messages({*this});
    std::string out;
    for (const ModelMessage& m : msgs) {
        if (!out.empty()) out += "\n\n";
        out += m.content;
    }
    return out;
}

/* ======================================================================
 * Сборка истории для модели
 * ====================================================================== */

namespace {

/* Текст части для транскрипта. Пустая строка означает «в транскрипт не
 * попадает» (размышление, служебные виды) — см. правила в message.h.
 *
 * Часть-инструмент сюда не попадает: она даёт сразу два куска в разные
 * реплики (см. tool_call_text / tool_result_text). */
std::string part_to_model_text(const MessagePart& p) {
    if (p.kind() == PartKind::Text) return p.text();
    /* Реплика автопродолжения — инструкция, а не пометка (И7.7), поэтому
     * она УХОДИТ модели вопреки правилу «служебные виды молчат». Если бы
     * она молчала, агент после сжатия останавливался бы на сводке, и
     * выглядело бы это как «сжатие прошло, задача закрыта». */
    if (p.kind() == PartKind::CompactionContinue) return p.text();
    return std::string();
}

/* Реплика пользователя: результат или отказ. Формат тот же, что был до
 * И5 («RESULT [инструмент]:»), и модель о нём знает из системного
 * промпта — новая строка формата не заводится.
 *
 * Очищенный прореживанием результат (И7.9) отдаётся одной меткой вместо
 * текста: метка названа в kBaseSystemPrompt, и именно поэтому модель знает,
 * что текст убран из-за объёма и его надо получить повторным вызовом, а не
 * выдумать. Само свойство — на части, а не здесь: строка рендерится зря,
 * если часть не очищена, и наоборот. */
std::string tool_result_text(const MessagePart& p) {
    const std::string body = p.output_cleared()
        ? limits::kClearedToolOutput
        : (p.state() == ToolState::Error ? p.error() : p.output().output);
    return "RESULT [" + p.tool_name() + "]:\n" + body;
}

} // namespace

/* Реплика ассистента: сам вызов. Вне анонимного пространства — им
 * пользуется и сводка компакшна (И7.4), и второй сборщик означал бы
 * второй протокол вызова (см. объявление в message.h). */
std::string tool_call_text(const MessagePart& p) {
    if (!p.raw_call().empty()) return p.raw_call();
    if (p.tool_name().empty()) return std::string();
    /* Нативный вызов приходит без блока: собираем JSON из аргументов. Это
     * тоже текст самой модели, а не новый формат. */
    json::JsonValue block = p.args();
    if (!block.is_object()) block = json::JsonValue::object();
    block.set("tool", p.tool_name());
    return block.dump();
}

bool message_is_plan(const Message& m) {
    return m.is_assistant() && m.text().rfind("[ПЛАН]", 0) == 0;
}

std::vector<ModelMessage> to_model_messages(const std::vector<Message>& history,
                                            bool include_reasoning,
                                            bool structured_tools) {
    std::vector<ModelMessage> out;
    for (const Message& m : history) {
        /* План планировщика модели НЕ показывается. Он остаётся в сессии
         * и в UI, но из контекста исключён: реплика ассистента «[ПЛАН] …»
         * читается моделью как «я уже начал планировать», и продолжение
         * плана становится естественнее выполнения. Наблюдение 0.18.10:
         * после плана модель три шага читала файлы, а затем выдала ещё
         * один план — с теми же пунктами, что и первый. */
        if (message_is_plan(m)) continue;
        std::string pending;      /* накопитель текущей реплики */
        /* И14.7: «размышление» ассистента, накопленное для следующей
         * реплики. Уходит в ModelMessage.reasoning ТОЛЬКО у ассистента и
         * только при include_reasoning (облачный путь); у пользователя
         * reasoning не бывает, и в локальном пути поле остаётся пустым. */
        std::string pending_reasoning;
        /* И14.7 (структурированная история): накопленные нативные вызовы
         * ассистента. Уходят в ModelMessage.tool_calls при flush; у
         * пользователя их не бывает. */
        std::vector<ModelToolCall> pending_tool_calls;
        /* Изображения, НАКОПЛЕННЫЕ для следующей реплики.
         *
         * Прицепляются к реплике ПОЛЬЗОВАТЕЛЯ и только к ней: картинку
         * присылает человек, и «я видел изображение» в реплике ассистента —
         * не формат OpenAI, а выдумка (в отличие от текста, где у ассистента
         * есть свои накопления — вызовы и сводки).
         *
         * Копия, а не ссылка: накопитель живёт до конца сообщения, и
         * ссылаться на него после flush() значило бы отдать модели
         * содержимое следующего хода. */
        std::vector<ImagePart> pending_images;
        const std::string role =
            m.role.empty() ? std::string(kRoleUser) : m.role;

        const auto flush = [&](void) {
            /* Пустой текст при непустых картинках — НЕ повод выбросить
             * реплику: это ровно случай «человек прислал одну картинку без
             * подписи». Отправить `"content": [{"type":"image_url",…}]` —
             * законный формат, и именно он и есть смысл мультимодальности. */
            if (pending.empty() && pending_images.empty() &&
                pending_reasoning.empty() && pending_tool_calls.empty())
                return;
            ModelMessage msg;
            msg.role = role;
            msg.content = pending;
            /* Картинки — только пользователю: у ассистента их не бывает, и
             * отправка изображения в его роли дала бы провайдеру реплику,
             * которой он не ждёт (ошибка разбора вместо ответа). */
            if (role == kRoleUser) msg.images = pending_images;
            /* Reasoning — только ассистенту: это его собственная мысль,
             * и в реплике пользователя она была бы выдумкой. */
            if (role == kRoleAssistant) msg.reasoning = pending_reasoning;
            /* Структурированные вызовы — только ассистенту. */
            if (role == kRoleAssistant)
                msg.tool_calls = std::move(pending_tool_calls);
            out.push_back(std::move(msg));
            pending.clear();
            pending_images.clear();
            pending_reasoning.clear();
            pending_tool_calls.clear();
        };
        const auto append = [&](const std::string& t) {
            if (t.empty()) return;
            if (!pending.empty()) pending += "\n\n";
            pending += t;
        };

        for (const MessagePart& p : m.parts) {
            /* И14.7: размышление — отдельный канал, а не текст реплики.
             * В транскрипт (content) оно НЕ попадает и раньше; теперь при
             * include_reasoning оно уходит в ModelMessage.reasoning, откуда
             * хост кладёт его в reasoning_content. continue, чтобы
             * part_to_model_text (для Reasoning возвращающий "") не считался
             * дважды. */
            if (p.is(PartKind::Reasoning)) {
                if (include_reasoning && !p.text().empty()) {
                    if (!pending_reasoning.empty()) pending_reasoning += "\n\n";
                    pending_reasoning += p.text();
                }
                continue;
            }
            if (is_tool_part(p)) {
                /* И14.7 (структурированная история): нативный вызов уходит
                 * в ModelMessage.tool_calls, результат — отдельной репликой
                 * role="tool" с tool_call_id. Текстовый путь (ниже) остаётся
                 * для локали и для облака без подтверждённого нативного
                 * вызова. */
                if (structured_tools) {
                    pending_tool_calls.push_back(
                        {p.call_id(), p.tool_name(), p.args().dump()});
                    if (is_tool_outcome(p)) {
                        flush();
                        ModelMessage r;
                        r.role = "tool";
                        r.tool_call_id = p.call_id();
                        r.content =
                            p.output_cleared()
                                ? limits::kClearedToolOutput
                                : (p.state() == ToolState::Error
                                       ? p.error()
                                       : p.output().output);
                        out.push_back(std::move(r));
                    }
                    continue;
                }
                /* Вызов — реплика ассистента, исход — реплика
                 * пользователя. Одна часть хранит и то, и другое, потому
                 * что вызов у неё один; разнести их по репликам обязано
                 * здесь, иначе модель либо не увидит, что вызывала, либо
                 * решит, что результат написала сама. */
                append(tool_call_text(p));
                if (is_tool_outcome(p)) {
                    flush();
                    out.push_back({std::string(kRoleUser),
                                   tool_result_text(p)});
                }
                continue;
            }
            if (p.is(PartKind::Image)) {
                /* Накопление, а не text: картинка приходит в общей
                 * последовательности с текстом («вот скриншот: …»), и
                 * разнести их по репликам значило бы потерять порядок —
                 * то есть ответ на вопрос «что на картинке?» приехал бы
                 * раньше самой картинки. */
                if (p.image_url().empty()) continue;
                pending_images.push_back(
                    {p.image_url(), p.image_media_type()});
                continue;
            }
            if (p.is(PartKind::Compaction)) {
                /* Сводка лежит в ПОЛЬЗОВАТЕЛЬСКОМ сообщении (так её
                 * создаёт сжатие, И7.8), но по происхождению это ответ
                 * агента-сводщика. Поэтому в транскрипте она становится
                 * отдельной репликой ассистента, а не куском
                 * пользовательской.
                 *
                 * Репликой, а не склейкой: склеенная со сводкой
                 * пользовательская реплика означала бы «человек попросил
                 * составить сводку» — а на такое модель отвечает не
                 * продолжением работы, а новым заданием, то есть агент
                 * после сжатия начал бы СНОВА. Роль здесь не украшение:
                 * она сообщает, кому принадлежит написанное.
                 *
                 * Пустой текст не отправляется (тот же протокольный
                 * страх, что у пустых кусков в message.h): сообщение без
                 * содержимого половина провайдеров считает ошибкой. */
                flush();
                if (!p.text().empty()) {
                    out.push_back({std::string(kRoleAssistant), p.text()});
                }
                continue;
            }
            append(part_to_model_text(p));
        }
        flush();
    }
    return out;
}

/* ======================================================================
 * Работа с историей (И5.7)
 * ====================================================================== */

const Message* find_message(const std::vector<Message>& history,
                            const std::string& id) {
    if (id.empty()) return nullptr;
    for (const Message& m : history) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

Message* find_message(std::vector<Message>& history, const std::string& id) {
    /* const_cast здесь — единственное место во всём ядре, где один и тот же
     * алгоритм отдаёт и «прочитать», и «изменить». Разыменовывать
     * не-константный указатель константной функции нельзя, а второй
     * обход того же кода — это два места, где придётся вспомнить про
     * сравнение идентификаторов. */
    return const_cast<Message*>(find_message(
        static_cast<const std::vector<Message>&>(history), id));
}

const MessagePart* find_tool_part(const Message& msg,
                                  const std::string& call_id) {
    if (call_id.empty()) return nullptr;
    for (const MessagePart& p : msg.parts) {
        if (p.kind() != PartKind::Tool) continue;
        if (p.call_id() == call_id) return &p;
    }
    return nullptr;
}

MessagePart* find_tool_part(Message& msg, const std::string& call_id) {
    return const_cast<MessagePart*>(find_tool_part(
        static_cast<const Message&>(msg), call_id));
}

const Message* last_user_message(const std::vector<Message>& history) {
    for (size_t i = history.size(); i > 0; --i) {
        if (history[i - 1].is_user()) return &history[i - 1];
    }
    return nullptr;
}

Message turn_to_message(const LlmResponse& response,
                        const std::string& parent_id) {
    Message m = Message::assistant(parent_id);
    if (!response.reasoning().empty()) {
        m.parts.push_back(MessagePart::reasoning(response.reasoning()));
    }
    if (!response.text().empty()) {
        m.parts.push_back(MessagePart::text(response.text()));
    }
    for (const LlmToolCall& c : response.tool_calls()) {
        MessagePart part = MessagePart::tool(c.call_id, c.name, c.arguments,
                                             c.raw_input);
        /* Вызов, который провайдер закрыл ошибкой (мусор в аргументах,
         * аргументы без имени инструмента), остаётся закрытым: ждать
         * результата, которого не будет, нельзя — иначе условие
         * завершения (И5.8) не наступит никогда, и ход будет висеть
         * открытым до конца сессии. */
        if (c.finished && c.failed) {
            part.set_error(c.error);
        } else if (c.finished) {
            part.set_result(c.output);
        }
        m.parts.push_back(std::move(part));
    }
    return m;
}

void sync_tool_parts(Message& msg, const LlmResponse& response) {
    for (const LlmToolCall& c : response.tool_calls()) {
        MessagePart* part = find_tool_part(msg, c.call_id);
        /* Вызова нет в сообщении — закрывать нечего. Молчаливый выход
         * здесь опасен только в одну сторону: вызов без части остался бы
         * без исхода и висел бы открытым, поэтому это проверяется тестом
         * на отсутствие такой ситуации, а не «сеттером на всякий случай». */
        if (!part) continue;
        if (c.finished && c.failed) {
            part->set_error(c.error);
        } else if (c.finished) {
            part->set_result(c.output);
        } else if (part->state() == ToolState::Pending) {
            part->set_running();
        }
    }
}

const char* turn_verdict_name(TurnVerdict v) {
    switch (v) {
        case TurnVerdict::Completed:     return "completed";
        case TurnVerdict::NeedsTools:    return "needs_tools";
        case TurnVerdict::ToolStillOpen: return "tool_still_open";
        case TurnVerdict::NotLastUser:   return "not_last_user";
        case TurnVerdict::TooShort:      return "too_short";
        case TurnVerdict::Truncated:     return "truncated";
        case TurnVerdict::CodeAnswer:    return "code_answer";
        case TurnVerdict::PlanningText:  return "planning_text";
        case TurnVerdict::ToolArgsJson:  return "tool_args_json";
        case TurnVerdict::HandedOff:     return "handed_off";
    }
    return "unknown";
}

bool looks_like_code_answer(const std::string& text) {
    /* Протокольные метки в тексте — блок вызова, который парсер не
     * вырезал (например, оборванный). Код уже в тексте, отчёта нет. */
    if (text.find("wp_action") != std::string::npos ||
        text.find("CONTENT_BEGIN") != std::string::npos) {
        return true;
    }
    /* Огороженный код, занимающий больше половины текста. Считается
     * длина СИНТАКСИСА фенса тоже: пример на 5 строк в отчёте на 30
     * строк половину не займёт, а код, выданный вместо отчёта, займёт
     * почти весь ответ. */
    size_t fenced = 0;
    for (size_t a = text.find("```"); a != std::string::npos;
         a = text.find("```", a + 3)) {
        const size_t b = text.find("```", a + 3);
        if (b == std::string::npos) break;
        fenced += b + 3 - a;
        a = b;  /* следующий find начнёт после этой пары */
    }
    return fenced * 2 > text.size();
}

bool answer_looks_truncated(const std::string& text) {
    const size_t end = text.find_last_not_of(" \t\r\n");
    if (end == std::string::npos) return false;

    /* Незакрытый блок кода. Каждая пара ``` даёт два вхождения; нечётное
     * число означает, что открывающий фенс остался без закрывающего. */
    size_t fences = 0;
    for (size_t p = text.find("```"); p != std::string::npos;
         p = text.find("```", p + 3)) {
        ++fences;
    }
    if (fences % 2 != 0) return true;

    /* Незакрытый inline-код. У тройных фенсов кратность 3 не меняет
     * чётность, поэтому достаточно посчитать все обратные кавычки. */
    size_t ticks = 0;
    for (char c : text) {
        if (c == '`') ++ticks;
    }
    if (ticks % 2 != 0) return true;

    const char last = text[end];
    /* Список/мысль оборваны на вводном знаке. */
    if (last == ':' || last == ',' || last == ';' || last == '-' ||
        last == '=') {
        return true;
    }

    /* Незакрытый JSON-объект/массив (Б3 / BEHAVIOR_PARITY_PLAN И14.2).
     *
     * Симптом из ses_000000000514: модель печатала `{"path":…, "content":…}`
     * как финальный ответ, но JSON был ОБРЫВАН (нет финальной `}`), а
 * последний символ — кавычка. Старая проверка «открытая скобка» смотрела
 * только на последний символ и молчала; `looks_like_tool_args_json`
 * требовал сбалансированных скобок и тоже молчал → JSON уезжал в чат.
 *
 * Проверка СОЗНАЧНО узкая: только когда текст НАЧИНАЕТСЯ с `{` или `[`
 * (то есть это JSON-вызов/массив, а не проза со скобкой внутри), и
 * скобки не сбалансированы. Иначе любой отчёт с `{` в примере кода
 * считался бы обрывом и цикл вымогал бы «продолжи» вечно — это было бы
 * хуже, чем «JSON в чате». Баланс считаем с учётом строк и escape. */
    {
        const size_t fb = text.find_first_not_of(" \t\r\n");
        if (fb != std::string::npos && (text[fb] == '{' || text[fb] == '[')) {
            long long depth = 0;
            bool in_str = false;
            for (size_t k = fb; k < text.size(); ++k) {
                const char c = text[k];
                if (in_str) {
                    if (c == '\\' && k + 1 < text.size()) { ++k; continue; }
                    if (c == '"') in_str = false;
                } else {
                    if (c == '"') in_str = true;
                    else if (c == '{' || c == '[') ++depth;
                    else if (c == '}' || c == ']') --depth;
                }
            }
            /* depth != 0 — незакрытая/лишняя структура; это обрыв JSON,
 * а не готовый ответ. */
            if (depth != 0) return true;
        }
    }

    /* Открытая скобка, которой не хватило закрывающей. Считаем только
     * круглые/квадратные/фигурные и только когда последний символ —
     * открывающий: несбалансированная скобка внутри кода сама по себе
     * не доказывает обрыв. */
    const auto count = [&text](char c) {
        size_t n = 0;
        for (char x : text) {
            if (x == c) ++n;
        }
        return n;
    };
    if (last == '(' && count('(') > count(')')) return true;
    if (last == '[' && count('[') > count(']')) return true;
    if (last == '{' && count('{') > count('}')) return true;

    /* Обрыв ПОСРЕДИ СЛОВА. Шлюз закрывает поток с finish=stop ровно на
     * последнем символе: в сессии 0.18.10 ответ кончался одним «П», и
     * такой ход был принят за готовый итог, потому что все признаки выше
     * молчали. Последнее слово из одного символа не бывает концом
     * осмысленного отчёта: буква без точки, стоящая после пробела, —
     * это признак обрыва, а не стиля. Цифры и знаки не считаются:
     * «... версия 2» — нормальный конец. */
    size_t word_start = end + 1;
    while (word_start > 0) {
        const unsigned char c = static_cast<unsigned char>(text[word_start - 1]);
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') break;
        --word_start;
    }
    const size_t word_len = end + 1 - word_start;
    if (word_len == 1) {
        const unsigned char c = static_cast<unsigned char>(text[word_start]);
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) return true;
    }
    /* Кириллическая буква занимает два байта. */
    if (word_len == 2 &&
        static_cast<unsigned char>(text[word_start]) >= 0xC0) {
        return true;
    }

    return false;
}

bool looks_like_planning_text(const std::string& text) {
    /* Маркеры — только БУДУЩЕЕ действие: «Сделаю», «Перепишу», «Напишу».
     * Прошедшее время («сделал», «переписал», «готово») в список не
     * входит, иначе нормальный итоговый отчёт закрывался бы как план.
     *
     * Русские формы добавлены после сессии 0.18.10: модель написала
     * «перепишу целиком… сделаю инженерный калькулятор… напишу файл
     * целиком… добавлю параметр… использую math.cbrt», то есть чистый
     * план, а в списке было всего три русских маркера — совпал один, и
     * ход закрыл задачу без правки файла. */
    static const char* kMarkers[] = {
        "Let me ", "I'll ", "I will ", "I need to ", "Next, I ",
        "First, I ", "Then I ", "Plan:", "Design:",
        "Сейчас я ", "Теперь я ", "Напишу ", "План:", "Перепишу ",
        "Добавлю ", "Сделаю ", "Создам ", "Обновлю ", "Изменю ",
        "Реализую ", "Проверю ", "Затем ", "Далее ", "После этого ",
        "Нужно решить ", "Нужно добавить ", "Использую ", "Реализация:",
        "Требуется ",
    };
    int hits = 0;
    for (const char* m : kMarkers) {
        if (text.find(m) != std::string::npos) ++hits;
    }
    return hits >= 2;
}

bool looks_like_tool_args_json(const std::string& text) {
    const size_t b = text.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return false;

    /* Б3 (BEHAVIOR_PARITY_PLAN И14.2): массив `[…]` распознаётся так же,
     * как объект `{…}`. Раньше проверялся только `{`, и модель, напечатавшая
     * массив вызовов `[{"name":…,"arguments":{…}}]`, отдавала его
     * пользователю как «финальный отчёт»: вместо отчёта в чат уезжал JSON,
     * неудобный для чтения. Массив — это не отчёт, а вызов (или их список),
     * и относиться к нему надо так же, как к одиночному объекту.
     *
     * Б3.2 (ses_000000000100): JSON-блок может НЕ начинать текст. Модель
     * писала «19 тестов зелёные…\n\n{"todos": […]}» — текст начинался с
     * прозы, а `{` был в середине. Старая проверка смотрела только на
     * ПЕРВЫЙ символ и молчала → JSON-массив уезжал в чат как «отчёт».
     *
     * Б3.3 (ses_000000000161): JSON-вызов может стоять в КОНЦЕ длинного
     * отчёта. Правило «доминирующего блока» (текст до него ≤200 символов)
     * ловило короткое вступление, но длинный отчёт + короткий `{"todos":…}`
     * в конце проходил: `before` большой → блок не «доминирующий» → JSON
     * снова уезжал в чат. Теперь блок считается вызовом, если он либо
     * доминирующий, либо стоит в ХВОСТЕ (после него только пробелы и
     * известная разметка). Это ловит «отчёт + todos в конце», но не
     * считает вызовом JSON-пример в середине прозы. */

    /* Тело JSON — аргументы инструмента? Ключи ответа (summary/report/
     * answer/message) → отчёт, не трогаем. Иначе: ≥2 ключа инструмента или
     * командный ключ. Массив `[{"name":…,"arguments":…}]` — отдельный
     * случай: name/arguments в kKeys не входят. */
    static const char* kKeys[] = {
        "\"path\"", "\"content\"", "\"cli\"", "\"query\"", "\"pattern\"",
        "\"root\"", "\"url\"", "\"command\"", "\"file\"", "\"patch\"",
        /* Инструмент task: его аргументы не содержат path/cli, и без
         * этих ключей JSON уходил в чат как «финальный ответ». */
        "\"prompt\"", "\"background\"", "\"description\"",
        "\"subagent_type\"", "\"task_id\"",
        /* todowrite: аргументы — только `{"todos": [...]}`. Без этого
         * ключа сбалансированный JSON плана уходил в чат как «итоговый
         * ответ» (ses_000000000032). */
        "\"todos\"",
    };
    const auto body_is_tool_args = [](const std::string& body) -> bool {
        if (body.find("\"summary\"") != std::string::npos ||
            body.find("\"report\"") != std::string::npos ||
            body.find("\"answer\"") != std::string::npos ||
            body.find("\"message\"") != std::string::npos) {
            return false;
        }
        int hits = 0;
        for (const char* k : kKeys) {
            if (body.find(k) != std::string::npos) ++hits;
        }
        const bool command_key =
            body.find("\"cli\"") != std::string::npos ||
            body.find("\"query\"") != std::string::npos ||
            body.find("\"command\"") != std::string::npos ||
            body.find("\"prompt\"") != std::string::npos ||
            body.find("\"todos\"") != std::string::npos;
        if (hits >= 2 || command_key) return true;
        /* Б3 / И14.2: массив вызовов `[{"name":…,"arguments":{…}}]` —
         * name + arguments/args. Проверка на «массив» обязательна:
         * объект с name/arguments — это чей-то отчёт о вызове. */
        if (!body.empty() && body[0] == '[') {
            const bool has_name = body.find("\"name\"") != std::string::npos;
            const bool has_args = body.find("\"arguments\"") != std::string::npos ||
                                 body.find("\"args\"") != std::string::npos;
            if (has_name && has_args) return true;
        }
        return false;
    };

    /* Хвост после блока — только пробелы и известная XML-разметка
     * (`</rfl:parameter>`, `</function>`, …)? Это признак, что вызов
     * стоит в конце хода, а не в середине прозаического отчёта. */
    const auto only_markup_after = [&text](size_t from) -> bool {
        size_t i = from;
        while (i < text.size()) {
            const char c = text[i];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { ++i; continue; }
            if (c == '<') {
                const size_t gt = text.find('>', i);
                if (gt == std::string::npos) return false;
                i = gt + 1;
                continue;
            }
            return false;
        }
        return true;
    };

    /* Перебираем ВЕРХНЕУРОВНЕВЫЕ сбалансированные блоки `{…}`/`[…]`. */
    size_t pos = text.find_first_of("{[");
    while (pos != std::string::npos) {
        size_t i = pos + 1;
        int depth = 1;
        bool in_str = false;
        while (i < text.size() && depth > 0) {
            const char c = text[i];
            if (in_str) {
                if (c == '\\' && i + 1 < text.size()) { i += 2; continue; }
                if (c == '"') in_str = false;
            } else {
                if (c == '"') in_str = true;
                else if (c == '{' || c == '[') ++depth;
                else if (c == '}' || c == ']') --depth;
            }
            ++i;
        }
        /* Незакрытая скобка: остаток текста — внутри неё, новых
         * верхнеуровневых блоков уже не будет. */
        if (depth != 0) return false;

        const size_t block_end = i;  /* на один символ за закрывающей */
        const std::string body = text.substr(pos, block_end - pos);
        if (body_is_tool_args(body)) {
            const size_t before = pos - b;
            const size_t block_len = block_end - pos;
            /* Доминирующий (у начала) ИЛИ в хвосте (после — только
             * разметка). Ровно эти два случая дают «JSON вместо отчёта»;
             * JSON-пример в середине прозы не трогаем. */
            const bool dominant = before <= 200 || before <= block_len;
            if (dominant || only_markup_after(block_end)) return true;
        }
        pos = text.find_first_of("{[", block_end);
    }
    return false;
}

/* Строка в НИЖНЕМ регистре: ASCII + кириллица (UTF-8).
 *
 * Нужна, потому что маркеры ниже написаны строчными, а текст — обычная
 * проза с заглавными буквами: «Проверьте у себя…» не находило
 * «проверьте у себя». Сравнение без регистра — единственный способ
 * поймать фразу в любом падеже и с любой заглавной, не перечисляя
 * варианты.
 *
 * Кириллица в UTF-8: А–П = D0 90..D0 9F → а–п = D0 B0..D0 BF;
 * Р–Я = D0 A0..D0 AF → р–я = D1 80..D1 8F; Ё = D0 81 → ё = D1 91. */
std::string to_lower_utf8(const std::string& s) {
    std::string out = s;
    for (size_t i = 0; i + 1 < out.size();) {
        const unsigned char c0 = static_cast<unsigned char>(out[i]);
        if (c0 == 0xD0) {
            const unsigned char c1 = static_cast<unsigned char>(out[i + 1]);
            if (c1 >= 0x90 && c1 <= 0x9F) { out[i+1] = static_cast<char>(c1 + 0x20); i += 2; continue; }
            if (c1 >= 0xA0 && c1 <= 0xAF) { out[i] = 0xD1; out[i+1] = static_cast<char>(c1 - 0x20); i += 2; continue; }
            if (c1 == 0x81) { out[i] = 0xD1; out[i+1] = 0x91; i += 2; continue; }  /* Ё → ё */
            i += 2; continue;
        }
        if (c0 >= 'A' && c0 <= 'Z') { out[i] = static_cast<char>(c0 - 'A' + 'a'); i += 1; continue; }
        ++i;
    }
    return out;
}

bool contains_ci(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return false;
    return to_lower_utf8(haystack).find(to_lower_utf8(needle)) != std::string::npos;
}

/* Похож ли финальный отчёт на ПЕРЕДАЧУ работы пользователю.
 *
 * Зачем: в ses_000000000006 агент потратил все 30 шагов и закончил
 * отчётом «рекомендую перепроверить… исправьте вручную строку 12». Это
 * не отчёт о работе, а отписка: задача не выполнена, но закрывается как
 * выполненная. Промпт такое запрещает (kAgentBuildPrompt), но на слов
 * полагаться нельзя — модель под давлением бюджета всё равно сдаётся.
 *
 * Правило консервативное: маркер должен ОБОЗНАЧАТЬ передачу работы, а не
 * просто упоминать пользователя. Фразы вроде «запустите приложение
 * командой …» (это как раз инструкция, а не передача) не совпадают,
 * потому что в списке нет «запустите» вообще. */
bool looks_like_user_handoff(const std::string& text) {
    static const char* kMarkers[] = {
        /* прямая передача правки (любые формы: повелительное и
         * инфинитив — «нужно исправить вручную» тоже передача) */
        "исправьте вручную", "исправь вручную", "исправить вручную",
        "поправьте вручную", "поправь вручную", "поправить вручную",
        "внесите правки вручную", "внеси правки вручную",
        "внести правки вручную",
        "доделайте вручную", "доделай вручную", "доделать вручную",
        "сделайте сами", "сделай сам", "сделать сами", "сделать сам",
        "сделайте это сами", "сделай это сам",
        "остальное сделайте", "остальное сделай",
        "продолжите сами", "продолжи сам",
        /* передача проверки */
        "проверьте у себя", "проверь у себя", "проверить у себя",
        "запустите у себя", "запусти у себя", "запустить у себя",
        "проверьте сами", "проверь сам", "проверить самим",
        "протестируйте у себя", "протестировать у себя",
        /* английские эквиваленты (модели часто отвечают по-английски) */
        "fix it yourself", "fix it manually",
        "do it yourself", "the rest is up to you",
        "please fix", "please verify it yourself",
        "run it yourself", "test it yourself",
    };
    /* Сравнение БЕЗ регистра: маркеры написаны строчными, а текст —
     * обычная проза с заглавными буквами. */
    for (const char* m : kMarkers) {
        if (contains_ci(text, m)) return true;
    }
    return false;
}

/* XML-подобная разметка вызова инструмента (некоторые провайдеры отдают
 * tool-call тегами, а не нативным полем): <rfl:parameter>, <tool_call>,
 * <function_call> и т.п. Отличаем от JSON-аргументов: это отдельный, более
 * общий признак «текст — это вызов, а не проза». */
bool looks_like_tool_call_markup(const std::string& text) {
    static const char* kTags[] = {
        "<rfl:parameter", "</rfl:parameter>",
        "<tool_call", "</tool_call>",
        "<function_call", "</function_call>",
        "<tool_use", "</tool_use>",
        "<|tool_call", "<tool_call>",
    };
    for (const char* t : kTags) {
        if (text.find(t) != std::string::npos) return true;
    }
    return false;
}

TurnVerdict turn_verdict(const LlmResponse& response, const Message& turn,
                         const std::string& last_user_id,
                         size_t min_len) {
    /* 1. Провайдер остановился, чтобы вызвать инструмент, — ход не финальный.
     * «unknown» и пустая причина — в том же списке: неизвестная причина
     * остановки не доказывает завершения, и закрывать по ней задачу —
     * значит потерять остаток ответа. */
    const std::string& finish = response.finish_reason();
    bool has_finish_call = false;
    for (const LlmToolCall& c : response.tool_calls()) {
        if (c.name == "finish") { has_finish_call = true; break; }
    }
    /* Явный сигнал завершения (И15.3): если модель вызвала finish, ход
     * считается финальным, даже если finish_reason == "tool-calls". */
    if (!has_finish_call &&
        (finish.empty() || finish == "tool-calls" || finish == "unknown")) {
        return TurnVerdict::NeedsTools;
    }
    /* length — ответ ОБОРВАН, а не завершён. Раньше такой текст
     * (особенно у reasoning-моделей, где размышление занимает весь лимит)
     * считался итогом: в чат уезжала половина мысли, а в сессии оставался
     * «финальный ответ» без вывода. */
    if (finish == "length") {
        return TurnVerdict::Truncated;
    }
    /* finish=stop — ещё не доказательство, что мысль закончена: шлюзы
     * (наблюдение на kilo/particle-1, 2026-11) отвечают `stop` и на
     * обрыве по лимиту. Такой ход раньше закрывал задачу, и в чат уходил
     * огрызок итогового ответа. Незакрытая скобка/кавычка/фенс — повод
     * попросить продолжить, а не считать ответ готовым. */
    if (response.tool_calls().empty() &&
        answer_looks_truncated(response.text())) {
        return TurnVerdict::Truncated;
    }
    /* 2. Незакрытая часть-вызов: результата ещё нет, и он был бы потерян. */
    if (turn.has_open_tool_part()) return TurnVerdict::ToolStillOpen;
    /* 3. Ход отвечает на не самое свежее сообщение пользователя: значит, пока
     * он шёл, человек написал ещё одно, и закрывать нечего. */
    if (turn.parent_id != last_user_id) return TurnVerdict::NotLastUser;
    /* Явный сигнал завершения (И15.3): finish вызван и все условия выше
     * выполнены — ход финальный, эвристики не нужны. */
    if (has_finish_call) {
        return TurnVerdict::Completed;
    }
    /* 4. JSON-аргументы инструмента, напечатанные текстом, — не отчёт, даже
     * если они короче порога итога. Проверяется ДО TooShort: в сессии
     * ses_000000000496 короткий `{"command":...}` уходил в TooShort, и
     * reminder советовал write_file вместо нужного bash. */
    if (response.tool_calls().empty() &&
        (looks_like_tool_args_json(response.text()) ||
         looks_like_tool_call_markup(response.text()))) {
        return TurnVerdict::ToolArgsJson;
    }
    /* 5. Слишком короткий текст — это «начало работы», а не итог. */
    if (response.text().size() < min_len) {
        return TurnVerdict::TooShort;
    }
    /* 5. Длинный «итог» из сплошного кода — тоже не итог: модель выдала
     * код в чат вместо записи в файл, и длина текста проходила порог.
     * Проверяется только у хода БЕЗ вызовов: ход с вызовом — не финальный
     * по определению (условие 1), и код в его тексте — нормальное
     * сопровождение вызова. */
    if (response.tool_calls().empty() &&
        looks_like_code_answer(response.text())) {
        return TurnVerdict::CodeAnswer;
    }
    /* 7. «Итог» — это план на будущее, а не выполненная работа. Модель
     * после осмотра проекта писала «Plan: … Let me write…» без вызова
     * инструмента; длина проходила порог, и задача закрывалась, хотя
     * файл не менялся. */
    if (response.tool_calls().empty() &&
        looks_like_planning_text(response.text())) {
        return TurnVerdict::PlanningText;
    }
    /* 8. «Итог» — это передача работы пользователю. В ses_000000000006
     * агент сжёг все 30 шагов и закончил «исправьте вручную строку 12».
     * Такой отчёт нельзя принимать: задача не выполнена, но выглядит
     * закрытой. */
    if (response.tool_calls().empty() &&
        looks_like_user_handoff(response.text())) {
        return TurnVerdict::HandedOff;
    }
    /* JSON-аргументы инструмента текстом проверены выше (п. 4), до TooShort. */
    return TurnVerdict::Completed;
}

bool turn_completes_task(const LlmResponse& response, const Message& turn,
                         const std::string& last_user_id) {
    return turn_verdict(response, turn, last_user_id) == TurnVerdict::Completed;
}

size_t model_history_chars(const std::vector<Message>& history) {
    size_t total = 0;
    for (const ModelMessage& m : to_model_messages(history)) {
        total += m.content.size();
    }
    return total;
}

namespace {

/* Обрезок по границе UTF-8: ровно до многобайтового символа резать
 * нельзя — в истории появился бы битый байт, который молча ломает и
 * разбор файла сессии, и вывод в UI. */
std::string cut(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    std::string head = text::utf8_prefix(s, max_bytes);
    head += "…";
    return head;
}

const char* kReasoningStub = "(размышление сжато)";

/* Сжать одну часть по правилам compress_history.
 *
 * Текст хода и реплика человека НЕ трогаются: в тексте живёт рассуждение
 * и итог, а реплика человека — сама задача. Раньше текст обрезался до
 * 60 байт, и на следующем ходу модель не видела ни своей мысли, ни
 * продолжения задания; именно это выглядело как «агент теряет нить».
 *
 * Результат инструмента не заменяется заглушкой, а помечается clearing'ом
 * (MessagePart::clear_output): в транскрипт уходит документированная метка
 * kClearedToolOutput, а сам вывод остаётся в сессии и в окне. Заглушка
 * «[сжат] …» не была описана в системном промпте, и модель читала её как
 * содержимое инструмента, а не как «текст убран из-за объёма». */
void compress_part(MessagePart& p) {
    if (p.kind() == PartKind::Reasoning) {
        /* Размышление в транскрипт не попадает, поэтому это самый дешёвый
         * способ освободить место: смысл для модели не теряется. */
        p = MessagePart::reasoning(kReasoningStub);
        return;
    }
    if (!is_tool_part(p)) return;
    /* САМ вызов не трогаем: стереть его — значит оставить его результат
     * сиротой («RESULT [read_file]» без вызова, который его вызвал). */
    if (p.state() == ToolState::Completed) {
        /* clear_output, а не set_result(stub): вызов остаётся завершённым,
         * сырой вывод — в сессии и в UI, а модель получает метку, которая
         * названа в kBaseSystemPrompt. */
        p.clear_output();
    } else if (p.state() == ToolState::Error) {
        const std::string err = cut(p.error(), 120);
        if (err != p.error()) p.set_error(err);
    }
}

} // namespace

void compress_history(std::vector<Message>& history, size_t budget,
                      size_t keep_recent) {
    size_t total = model_history_chars(history);
    if (total <= budget) return;
    const size_t n = history.size();
    /* Первую задачу не трогаем: сжать задачу — значит отнять у модели её
     * цель. Последние keep_recent сообщений тоже не трогаем: это текущий
     * и предыдущий ход, и именно их результаты модель использует, чтобы
     * не читать файлы заново. Раньше защищался только ПОСЛЕДНИЙ ход, и
     * на старте следующего хода все прочитанные файлы оказывались
     * заглушками — отсюда «каждый раз начинает с осмотра проекта».
     *
     * Реплики человека пропускаются целиком: они короткие, а их обрезка
     * стоила модели продолжения задания. */
    const size_t protected_from =
        n > keep_recent ? n - keep_recent : 0;
    const auto compress_one = [&total](Message& m) {
        if (m.is_user()) return;
        const size_t before = model_history_chars({m});
        for (MessagePart& p : m.parts) compress_part(p);
        const size_t after = model_history_chars({m});
        if (after < before) total -= (before - after);
    };

    /* Первый проход: всё, что старше защищённого куска. */
    for (size_t i = 1; i < protected_from && total > budget; ++i) {
        compress_one(history[i]);
    }
    /* Второй проход — аварийный: если защищённый кусок сам больше бюджета
     * (например, один ход на 20 000 символов при локальном лимите 4 000),
     * сжимаем и его, но ПОСЛЕДНЕЕ сообщение и реплики человека не трогаем.
     * Без этого прохода история, в которой все сообщения «свежие», не
     * сжималась бы вовсе. */
    for (size_t i = protected_from; i + 1 < n && total > budget; ++i) {
        compress_one(history[i]);
    }
}

} // namespace coder
