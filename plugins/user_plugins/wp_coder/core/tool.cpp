// tool.cpp — ToolContext, сборка схем, валидация аргументов (И1.3–1.6).

#include "tool.h"
#include "engine.h"
#include "agent_components.h"
#include "command_policy.h"
#include "tools_registry.h"

#include <algorithm>
#include <cstdio>
#include <mutex>
#include <utility>
#include <vector>

namespace coder {

/* И6.7: токен хода. nullptr, если ход без токена (тесты, служебные
 * вызовы) — инструмент обязан это трактовать как «отменять нечем». */
AbortToken* ToolContext::abort() const
{
    return state_ ? state_->turn_abort.get() : nullptr;
}

/* И11.10: короткая форма «прервали?» для инструментов. Отсутствие токена —
 * НЕ отмена: ход без токена (тест, служебный вызов) отменять нечем, и
 * инструмент обязан отработать до конца. */
bool ToolContext::cancelled() const
{
    AbortToken* token = abort();
    return token != nullptr && token->aborted();
}

/* ======================================================================
 * Флаги
 * ====================================================================== */

const char* tool_flag_names(unsigned flags) {
    static thread_local std::string names;
    names.clear();
    struct Item { unsigned bit; const char* name; };
    static const Item items[] = {
        {TF_READ_ONLY,    "read_only"},
        {TF_WRITES_FILES, "writes_files"},
        {TF_EXECUTES,     "executes"},
        {TF_NETWORK,      "network"},
        {TF_DESTRUCTIVE,  "destructive"},
        {TF_SLOW,         "slow"},
        {TF_UNCLASSIFIED, "unclassified"},
        {TF_CONFIRM_EVERY_CALL, "confirm_every_call"},
    };
    for (const auto& it : items) {
        if (tf_has(flags, static_cast<ToolFlag>(it.bit))) {
            if (!names.empty()) names += "|";
            names += it.name;
        }
    }
    if (names.empty()) names = "none";
    return names.c_str();
}

/* ======================================================================
 * ToolContext
 * ====================================================================== */

EngineState& ToolContext::state() const { return *state_; }
HostCallbacks& ToolContext::callbacks() const { return *cb_; }

int ToolContext::mode() const {
    /* mode меняется из UI-потока, читаем под тем же мьютексом, что и его
     * записывают (state_.mtx — он же защищает остальное состояние). */
    std::lock_guard<std::mutex> lk(state_->mtx);
    return state_->mode;
}

bool ToolContext::plan_mode() const {
    std::lock_guard<std::mutex> lk(state_->mtx);
    return state_->plan_mode;
}

bool ToolContext::research_mode() const { return mode() == 1; }
bool ToolContext::review_mode() const { return mode() == 2; }

std::string ToolContext::project_dir() const {
    std::lock_guard<std::mutex> lk(state_->mtx);
    return state_->project_dir;
}

std::string ToolContext::php_bin() const {
    std::lock_guard<std::mutex> lk(state_->mtx);
    return state_->php_bin;
}

std::string ToolContext::check_external_permission(const std::string& abs_path) {
    /* PermissionGate внутри переводит агента в WaitingPermission и
     * возвращает текст отказа. Лок здесь НЕ держим — gate берёт
     * state_.mtx сам, а std::mutex нерекурсивный (дедлок D1).
     *
     * Событие «Требуется разрешение» публикуется через Engine: у него
     * единственная очередь событий и подписка UI. Дублировать очередь
     * в ToolContext означало бы второе место, куда UI не смотрит. */
    auto push = [](AgentEvent::Kind k, const std::string& t) {
        Engine::instance().push_event(k, t);
    };
    PermissionGate gate(*state_, *cb_, push);
    return gate.check(abs_path);
}

bool ToolContext::propose_write(const std::string& rel_path,
                                const std::string& content) {
    if (!plan_mode()) return false;
    std::lock_guard<std::mutex> lk(state_->mtx);
    state_->pending.push_back({rel_path, content});
    return true;
}

/* ======================================================================
 * Сборка схемы
 * ====================================================================== */

namespace {

json::JsonValue prop(const char* type, const char* description) {
    json::JsonValue p = json::JsonValue::object();
    p.set("type", type);
    if (description && description[0]) p.set("description", description);
    return p;
}

} // anonymous namespace

SchemaBuilder& SchemaBuilder::str(const char* name, const char* description) {
    props_.set(name, prop("string", description));
    return *this;
}

SchemaBuilder& SchemaBuilder::integer(const char* name, const char* description) {
    props_.set(name, prop("integer", description));
    return *this;
}

SchemaBuilder& SchemaBuilder::integer_range(const char* name,
                                            const char* description,
                                            long long min_value,
                                            long long max_value) {
    json::JsonValue p = prop("integer", description);
    p.set("minimum", min_value);
    p.set("maximum", max_value);
    props_.set(name, p);
    return *this;
}

SchemaBuilder& SchemaBuilder::number(const char* name, const char* description) {
    props_.set(name, prop("number", description));
    return *this;
}

SchemaBuilder& SchemaBuilder::boolean(const char* name, const char* description) {
    props_.set(name, prop("boolean", description));
    return *this;
}

SchemaBuilder& SchemaBuilder::object_array(const char* name,
                                           const char* description,
                                           const char* item_description) {
    json::JsonValue item = json::JsonValue::object();
    item.set("type", "object");
    if (item_description && item_description[0])
        item.set("description", item_description);
    json::JsonValue p = json::JsonValue::object();
    p.set("type", "array");
    if (description && description[0]) p.set("description", description);
    p.set("items", std::move(item));
    props_.set(name, p);
    return *this;
}

SchemaBuilder& SchemaBuilder::string_enum(const char* name, const char* description,
                                          const std::vector<std::string>& values) {
    json::JsonValue p = prop("string", description);
    json::JsonValue list = json::JsonValue::array();
    for (const auto& v : values) list.push_back(v);
    p.set("enum", list);
    props_.set(name, p);
    return *this;
}

SchemaBuilder& SchemaBuilder::required(const char* name) {
    required_.push_back(name);
    return *this;
}

SchemaBuilder& SchemaBuilder::strict() {
    strict_ = true;
    return *this;
}

json::JsonValue SchemaBuilder::build() const {
    json::JsonValue schema = json::JsonValue::object();
    schema.set("type", "object");
    schema.set("properties", props_);
    schema.set("required", required_);
    schema.set("additionalProperties", !strict_);
    return schema;
}

json::JsonValue schema_path_only(const char* description) {
    SchemaBuilder b;
    b.str("path", description).required("path");
    return b.build();
}

/* ======================================================================
 * Валидация аргументов (И1.6)
 * ====================================================================== */

namespace {

/* Человекочитаемое имя типа в сообщении модели. */
std::string describe(const json::JsonValue& v) {
    switch (v.type()) {
        case json::JsonValue::Type::Null:   return "null";
        case json::JsonValue::Type::Bool:   return "true/false";
        case json::JsonValue::Type::Int:    return "integer";
        case json::JsonValue::Type::Double: return "number";
        case json::JsonValue::Type::String: return "string";
        case json::JsonValue::Type::Array:  return "array";
        case json::JsonValue::Type::Object: return "object";
    }
    return "value";
}

/* Перечислить ключи объекта для сообщения: "path, root, pattern". */
std::string join_keys(const std::vector<std::string>& keys) {
    std::string s;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (i) s += ", ";
        s += keys[i];
    }
    return s;
}

/* Перечислить значения enum: "a, b, c". */
std::string join_enum(const json::JsonValue& list) {
    std::string s;
    for (size_t i = 0; i < list.size(); ++i) {
        if (i) s += ", ";
        s += list.at(i).as_string();
    }
    return s;
}

/* Число в сообщении модели: целые без дробной части. */
std::string number_text(const json::JsonValue& v) {
    if (v.type() == json::JsonValue::Type::Int) return std::to_string(v.as_int());
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%g", v.as_double());
    return buf;
}

/* Соответствие типа схеме.
 *
 * Числа и логические значения допускаются в «приводимом» виде: локальные
 * модели стабильно присылают "5" вместо 5 и "true" вместо true, а
 * обработчик всё равно прочитает их через get_int/as_bool. Отклонять
 * такой вызов значит заставлять модель тратить шаг на исправление
 * того, что и так сработает. Строки, наоборот, не приводятся:
 * number вместо path — это ошибка, а не формат. */
bool type_matches(const std::string& expected, const json::JsonValue& v) {
    using T = json::JsonValue::Type;
    if (expected == "string") return v.type() == T::String;
    if (expected == "integer") {
        if (v.type() == T::Int) return true;
        if (v.type() != T::String) return false;
        /* Строка должна целиком быть числом, иначе это мусор. */
        const std::string& s = v.as_string();
        if (s.empty()) return false;
        char* end = nullptr;
        std::strtoll(s.c_str(), &end, 10);
        return end != s.c_str() && *end == '\0';
    }
    if (expected == "number") {
        if (v.is_number()) return true;
        if (v.type() != T::String) return false;
        const std::string& s = v.as_string();
        if (s.empty()) return false;
        char* end = nullptr;
        std::strtod(s.c_str(), &end);
        return end != s.c_str() && *end == '\0';
    }
    if (expected == "boolean") {
        return v.type() == T::Bool || v.type() == T::String
            || v.type() == T::Int;
    }
    if (expected == "array") return v.type() == T::Array;
    if (expected == "object") return v.type() == T::Object;
    /* Неизвестный тип в схеме — не повод отклонять вызов. */
    return true;
}

/* Проверка одного значения по описанию свойства. */
bool check_property(const std::string& name, const json::JsonValue& schema,
                    const json::JsonValue& value, std::string& detail) {
    const std::string expected = schema.get_string("type");
    if (!expected.empty() && !type_matches(expected, value)) {
        detail = "parameter '" + name + "' must be " + expected
               + ", got " + describe(value);
        return false;
    }
    if (schema.has("enum")) {
        const json::JsonValue& list = schema.get("enum");
        bool found = false;
        for (size_t i = 0; i < list.size(); ++i) {
            if (list.at(i).as_string() == value.as_string()) { found = true; break; }
        }
        if (!found) {
            detail = "parameter '" + name + "' must be one of ["
                   + join_enum(list) + "], got '" + value.as_string() + "'";
            return false;
        }
    }
    if (value.is_number() && schema.has("minimum")) {
        if (value.as_double() < schema.get_double("minimum")) {
            detail = "parameter '" + name + "' must be >= "
                   + number_text(schema.get("minimum"))
                   + ", got " + number_text(value);
            return false;
        }
    }
    if (value.is_number() && schema.has("maximum")) {
        if (value.as_double() > schema.get_double("maximum")) {
            detail = "parameter '" + name + "' must be <= "
                   + number_text(schema.get("maximum"))
                   + ", got " + number_text(value);
            return false;
        }
    }
    return true;
}

} // anonymous namespace

bool validate_tool_args(const json::JsonValue& parameters,
                        const json::JsonValue& args,
                        std::string& detail) {
    detail.clear();
    /* Схемы нет — валидировать нечего (старый инструмент без схемы). */
    if (parameters.is_null() || !parameters.is_object()) return true;
    if (!args.is_object()) {
        detail = "arguments must be a JSON object";
        return false;
    }

    const json::JsonValue& props = parameters.get("properties");
    if (parameters.has("required")) {
        const json::JsonValue& req = parameters.get("required");
        for (size_t i = 0; i < req.size(); ++i) {
            const std::string name = req.at(i).as_string();
            if (name.empty() || args.has(name)) continue;
            detail = "missing required parameter '" + name + "'";
            if (props.is_object() && props.size() > 0) {
                detail += "; expected parameters: " + join_keys(props.keys());
            }
            return false;
        }
    }

    if (props.is_object()) {
        for (const auto& entry : props.entries()) {
            if (!args.has(entry.first)) continue;
            if (!check_property(entry.first, *entry.second,
                                args.get(entry.first), detail)) {
                return false;
            }
        }
    }

    /* Неизвестные ключи: по умолчанию разрешены (см. SchemaBuilder::strict),
     * строгий режим включается осознанно. */
    if (parameters.get_bool("additionalProperties", true) == false) {
        for (const auto& key : args.keys()) {
            if (props.is_object() && props.has(key)) continue;
            if (key == "tool") continue;   /* имя инструмента — не параметр */
            detail = "unknown parameter '" + key + "'";
            if (props.is_object() && props.size() > 0) {
                detail += "; expected parameters: " + join_keys(props.keys());
            }
            return false;
        }
    }
    return true;
}

std::string invalid_arguments_message(const std::string& tool_name,
                                      const std::string& detail) {
    std::string msg = "The " + tool_name
         + " tool was called with invalid arguments: " + detail
         + ". Please rewrite the input so it satisfies the expected schema.";
    /* write_file пишет файл ЦЕЛИКОМ: если модель передала offset/query/k/
     * номера строк, это почти всегда попытка точечной правки не тем
     * инструментом (ses_000000000496). Называем правильный инструмент прямо,
     * иначе модель повторит тот же вызов. */
    if (tool_name == "write_file" &&
        detail.find("unknown parameter") != std::string::npos) {
        msg += " write_file replaces the WHOLE file (path + content only); "
               "to change part of a file use edit_file (k..query) or "
               "search_replace (query/content), or pass full_rewrite=true for "
               "an intentional full rewrite.";
    }
    return msg;
}

/* ======================================================================
 * Политика режимов (И1.7)
 * ====================================================================== */

namespace {

/* Текст отказа. Обязан быть actionable: модель должна и сообщить
 * пользователю причину, и не начать подбирать другой инструмент наугад,
 * поэтому здесь перечисляются конкретные нарушенные флаги. */
std::string make_refusal(const std::string& tool_name, unsigned flags,
                         const char* mode_name, const char* tail) {
    std::string reasons;
    auto add = [&reasons](const char* what) {
        if (!reasons.empty()) reasons += ", ";
        reasons += what;
    };
    if (tf_has(flags, TF_WRITES_FILES)) add("меняет файлы");
    if (tf_has(flags, TF_EXECUTES)) add("запускает код");
    if (tf_has(flags, TF_DESTRUCTIVE)) add("делает необратимые изменения");
    if (reasons.empty()) add("не помечен как read_only");
    return "[запрещено режимом] Инструмент " + tool_name + ": " + reasons
         + " (" + tail + "), а режим " + mode_name + " этого не допускает."
         + "\nНЕ ПОВТОРЯЙ вызов и не подменяй его другим инструментом."
           " Скажи пользователю, что задача требует режима Code"
           " (Настройки → Режим), и дождись его решения."
         + "\nПродолжай работу теми инструментами, которые доступны.";
}

} // anonymous namespace

std::string check_tool_mode_policy(const std::string& tool_name, unsigned flags,
                                   int mode, bool plan_mode) {
    if (tf_has(flags, TF_UNCLASSIFIED)) {
        return "[запрещено режимом] Инструмент " + tool_name
             + " не классифицирован (флаги не заданы), поэтому в режимах"
               " Research и «сначала план» он недоступен."
             + "\nНЕ ПОВТОРЯЙ вызов. Работай доступными инструментами.";
    }
    if (mode != 1 && !plan_mode) return "";

    /* Research: пропускаем только явно помеченные «ничего не меняют».
     * Считать EXECUTES запретом нельзя — git_status тоже запускает
     * команду, но он читает, и запрещать его в режиме «только чтение»
     * бессмысленно. */
    const bool research = (mode == 1);
    if (research) {
        if (!tf_has(flags, TF_READ_ONLY)) {
            return make_refusal(tool_name, flags, "Research (только чтение)",
                                "меняет состояние: файлы, код или данные");
        }
        return "";
    }
    if ((flags & kPlanForbidden) == 0u) return "";

    return make_refusal(tool_name, flags, "«сначала план»",
                        "запускает код или делает необратимые изменения");
}

std::string check_tool_mode_policy(const std::string& tool_name,
                                   const ToolDef& def, int mode, bool plan_mode) {
    return check_tool_mode_policy(tool_name, def.flags, mode, plan_mode);
}

/* --- И2.5/2.9: значение и ключ разрешения --- */

std::string permission_key_of(const ToolDef& def) {
    return def.permission_key.empty() ? def.name : def.permission_key;
}

std::vector<std::string> visible_tool_names(
        const std::vector<ToolDef>& all,
        const std::function<bool(const std::string&)>& denied_whole_key) {
    std::vector<std::string> out;
    out.reserve(all.size());
    for (const ToolDef& def : all) {
        if (denied_whole_key(permission_key_of(def))) continue;
        out.push_back(def.name);
    }
    return out;
}

std::vector<std::string> substitute_patch_editors(
        const std::vector<std::string>& visible) {
    /* И12.4: убираются `edit` и `write` нашего словаря — write_file и
     * search_replace.
     *
     * Почему именно эти два, а не все пишущие. Задача названа «edit+write»,
     * и это имена порта: `write` — это write_file, `edit` — это поиск и
     * замена строки, то есть search_replace. `edit_file` (замена диапазона
     * строк) в порту НЕ имеет соответствия: это наш собственный инструмент,
     * и подмена выдуманного для него основания означала бы убрать у
     * gpt-* возможность, которую задача не просила убирать. Отмечено
     * отклонением 205, а не сделано молча. */
    static const std::vector<std::string> kReplaced = {"write_file",
                                                       "search_replace"};
    std::vector<std::string> out;
    out.reserve(visible.size());
    for (const std::string& name : visible) {
        bool replaced = false;
        for (const std::string& r : kReplaced) {
            if (name == r) { replaced = true; break; }
        }
        if (!replaced) out.push_back(name);
    }
    return out;
}

/* И15.2 (BEHAVIOR_PARITY_PLAN): базовый набор для профиля "basic".
 *
 * 16 инструментов, покрывающих обычную работу агента. Набор назван
 * здесь, а не у вызывающего, потому что и каталог промпта, и нативные
 * спецификации (`tools`) обязаны показывать ОДИН набор — иначе модель
 * читает одно, а звать может другое (тот же класс, что D2). */
std::vector<std::string> basic_tool_set() {
    return {
        "read_file", "write_file", "edit_file", "search_replace",
        "apply_patch", "bash", "grep_search", "glob", "list",
        "repo_map", "todowrite", "todoread", "task", "finish",
        /* Навыки: DETAIL без LIST бесполезен — модель не знает имён, которые
         * можно запросить. Раньше в облачном basic list_skills не было, и
         * навыки (wp_theme, github, site_replication) были недостижимы. */
        "skill_detail", "list_skills",
        /* Сеть. web_fetch — статика (CSS/JSON/robots), download_url — бинарные
         * файлы (картинки/шрифты/архивы). headless_render и screenshot нужны
         * WP-задаче «повтори вёрстку референса»: curl не исполняет JS и
         * возвращает пустую SPA-оболочку. Эти инструменты регистрирует модуль
         * wordpress, поэтому вне WP-проекта они просто не попадут в каталог. */
        "web_fetch", "download_url", "headless_render", "screenshot",
        /* И16: развилка решений — часть обычной работы, а не «модуль»:
         * без неё агент в basic не может спросить человека о выборе. */
        "ask_user",
    };
}

std::vector<std::string> apply_tool_profile(
        const std::vector<std::string>& visible, const std::string& profile) {
    /* "basic" оставляет только базовый набор; всё остальное (включая
     * "extended", пустое и неизвестное) — без изменений. Неизвестный
     * профиль не сужает набор: сужение по опечатке молча спрятало бы
     * инструменты, и это было бы хуже, чем «как раньше». */
    if (profile != "basic") return visible;
    const std::vector<std::string> basic = basic_tool_set();
    std::vector<std::string> out;
    out.reserve(visible.size());
    for (const std::string& name : visible) {
        for (const std::string& b : basic) {
            if (name == b) { out.push_back(name); break; }
        }
    }
    return out;
}

std::string canonical_permission_key(const std::string& name, bool* known) {
    if (known) *known = false;
    if (name.empty()) return name;

    const std::vector<ToolDef> all = ToolsRegistry::instance().defs();
    for (const ToolDef& d : all) {
        if (d.name != name) continue;
        if (known) *known = true;
        return permission_key_of(d);
    }
    /* Имя уже является ключом («bash», «read», «write»): правило,
     * написанное для группы, должно работать и когда инструментов в
     * группе несколько (все пять пишущих инструментов — ключ
     * «write», и «bash: запретить» не должен означать «один
     * конкретный инструмент запрещён»). */
    for (const ToolDef& d : all) {
        if (permission_key_of(d) != name) continue;
        if (known) *known = true;
        return name;
    }
    /* Псевдонимы словаря порта: в opencode редактирование — это
     * `edit`, и оно покрывает write/edit/patch одним ключом. У нас
     * ключ этой группы называется `write` (см. permission_key у
     * write_file/apply_patch/search_replace/edit_file/undo_edit), и
     * менять его означало бы обнулить уже сохранённые правила
     * пользователя в настройках. Поэтому приводим ЧУЖИЕ имена к
     * нашему ключу, а не свой — к чужому. */
    static const std::vector<std::pair<std::string, std::string>> kAliases = {
        {"edit", "write"},
        {"multiedit", "write"},
        {"patch", "write"},
        {"apply_patch", "write"},
    };
    for (const auto& kv : kAliases) {
        if (kv.first != name) continue;
        if (known) *known = true;
        return kv.second;
    }
    return name;
}

std::string permission_pattern(const ToolDef& def, const json::JsonValue& args) {
    /* Порядок = приоритет. «path» раньше «url»: у одного инструмента
     * могут быть оба (скажем, скачать файл по URL в путь), и вопрос
     * должен звучать про то, что инструмент меняет, а не откуда он
     * это взял. */
    /* И8.13: `subagent_type` — тоже значение, о котором идёт решение.
     * Без него паттерн у `task` всегда был «*», и правило вида
     * «task: wp_explore → запретить» не могло существовать: правило
     * «всем подряд» не отличает «не звать вовсе» от «не звать
     * конкретного», а модель в списке субагентов видела бы ровно того,
     * кого звать запрещено. */
    static const char* kPatternArgs[] = {
        "path", "file", "filePath", "command", "cmd", "cli",
        "url", "host", "query", "name", "branch", "site", "subagent_type"
    };
    if (!args.is_object()) return "*";
    for (const char* key : kPatternArgs) {
        if (!args.has(key)) continue;
        const json::JsonValue& v = args.get(key);
        if (!v.is_string()) continue;
        const std::string s = v.as_string();
        if (!s.empty()) return s;
    }
    /* Нечего предъявлять — решение по факту вызова инструмента. */
    return "*";
}

std::string permission_suggested_pattern(const ToolDef& def,
                                        const std::string& pattern) {
    /* И13.6: обязательное подтверждение — кнопки «Всегда» нет вовсе.
     *
     * Здесь, а не в панели и не в движке: suggested — единственное
     * значение, из которого берётся и кнопка (`can_always = !suggested
     * .empty()` в permission_panel.cpp), и правило (`PermissionEngine::
     * reply` пишет его только при непустом suggested). Пустой suggested
     * убирает оба следствия разом, и правило не появится даже если
     * кнопку отрисовать где-то ещё.
     *
     * Проверено на живом материале, чем это опасно было: у `git_add` без
     * пути паттерн вопроса — «*», и одно нажатие «Всегда» писало правило
     * `git: * → allow`, после чего `git_commit` и `git_checkout` шли
     * молча. У `git_commit` паттерн — сообщение коммита, то есть строка,
     * которую выбрала модель; правило разрешений писалось ею. */
    if (tf_has(def.flags, TF_CONFIRM_EVERY_CALL)) return std::string();
    if (pattern.empty() || pattern == "*") return "*";
    /* И3.5: когда значение — это команда, «всегда» = безопасный префикс.
     * «Всегда разрешить git status --porcelain» не должно разрешить
     * git push --force, поэтому CommandPolicy::always_pattern сужает
     * шаблон до «бинарник + подкоманда». Для путей и URL значение
     * остаётся как есть: сужать каталог до подкаталога нельзя, это
     * был бы другой инструмент. */
    static const char* kCommandKeys[] = {"bash", "docker", "cron", "ssh", "deploy"};
    const std::string key = permission_key_of(def);
    for (const char* k : kCommandKeys) {
        if (key == k) return command_policy().always_pattern(pattern);
    }
    return pattern;
}

} // namespace coder
