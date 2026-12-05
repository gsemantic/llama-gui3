#include "tool_protocol.h"
#include "json_utils.h"
#include "module_api.h"
#include "tools_registry.h"
#include "tool.h"

#include <sstream>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <algorithm>

namespace coder {

namespace {

/* Ключи аргументов — единый список для обоих направлений разбора
 * (JSON → Action и legacy → JsonValue). Раньше он был продублирован
 * в вызовах json::str(...) и в legacy-разборе, и это была причина
 * расхождений: «добавил параметр в одном месте — забыл в другом». */
struct ArgKey {
    const char* name;
    std::string Action::*member;
};

const ArgKey g_action_keys[] = {
    {"path",    &Action::path},
    {"root",    &Action::root},
    {"query",   &Action::query},
    {"pattern", &Action::pattern},
    {"content", &Action::content},
    {"cli",     &Action::cli},
    {"url",     &Action::url},
};

void trim_ws(std::string& s) {
    while (!s.empty() && s.back() == '\r') s.pop_back();
    size_t b = s.find_first_not_of(" \t");
    size_t e = s.find_last_not_of(" \t");
    s = (b == std::string::npos) ? "" : s.substr(b, e - b + 1);
}

/* Конец legacy-блока строк «KEY: value», начинающегося с block_start.
 *
 * Пустая строка — граница только для блока-заголовка (TOOL/PATH без
 * CONTENT). Блок с CONTENT_BEGIN пустой строкой внутри кода не кончается:
 * резать по ней — значит записать в файл усечённое содержимое, а остаток
 * кода отдать в текст ответа. Наблюдение на qwen-flash (DashScope,
 * 2026-11): write_file с кодом калькулятора оборвался на первой пустой
 * строке — в файл ушло 2 строки импортов (51 байт), остальные 4190
 * символов стали текстом хода, и цикл закрыл задачу как выполненную.
 *
 * Правило: в вырезанном куске CONTENT_BEGIN есть, а CONTENT_END нет —
 * блок дотягивается до строки CONTENT_END в ПОЛНОМ тексте, а без неё —
 * до конца текста. Хвостовая проза после незакрытого блока уйдёт в
 * контент — это осознанный компромисс: альтернатива (обрезка) уже давала
 * усечённый файл и ложный отчёт «готово», а лишний текст в файле модель
 * видит в результате вызова и может поправить. Разбор контента — в
 * parse_legacy_action: строки после CONTENT_END уже игнорируются там. */
size_t legacy_block_end(const std::string& text, size_t block_start) {
    size_t body_end = text.find("\n\n", block_start);
    if (body_end == std::string::npos) return text.size();
    const std::string cut = text.substr(block_start, body_end - block_start);
    if (cut.find("CONTENT_BEGIN") != std::string::npos &&
        cut.find("CONTENT_END") == std::string::npos) {
        const size_t end_marker = text.find("CONTENT_END", block_start);
        if (end_marker != std::string::npos) {
            const size_t line_end = text.find('\n', end_marker);
            return (line_end == std::string::npos) ? text.size() : line_end;
        }
        return text.size();
    }
    return body_end;
}

/* Ключи legacy-строк, по которым строка опознаётся как продолжение
 * блока вызова. Набор тот же, что разбирает parse_legacy_action
 * (TOOL/K/аргументы) плюс маркеры CONTENT. */
const char* const kLegacyKeys[] = {
    "PATH", "QUERY", "ROOT", "PATTERN",
    "CONTENT_BEGIN", "CONTENT", "CONTENT_END", "CLI", "URL", "K",
    /* read_file/limit и таймауты: модель пишет их по описанию инструмента,
     * а парсер их не знал и молча выбрасывал — read_file с OFFSET: 40
     * возвращал первую страницу, и агент тратил шаги на повторные чтения. */
    "OFFSET", "LIMIT", "TIMEOUT",
};

/* Первая непустая строка ПОСЛЕ line_end начинается с известного ключа. */
bool next_line_is_legacy_key(const std::string& text, size_t line_end) {
    size_t next = line_end + 1;
    while (next < text.size()) {
        const size_t eol = text.find('\n', next);
        const size_t nend = (eol == std::string::npos) ? text.size() : eol;
        size_t s = next;
        while (s < nend && (text[s] == ' ' || text[s] == '\t')) ++s;
        if (s < nend) {
            for (const char* k : kLegacyKeys) {
                const size_t kl = std::strlen(k);
                if (nend - s >= kl && text.compare(s, kl, k) == 0) return true;
            }
            return false;
        }
        if (eol == std::string::npos) break;
        next = eol + 1;
    }
    return false;
}

/* Строка bare-блока: «TOOL: <имя>» ровно с начала строки, имя —
 * идентификатор ASCII [A-Za-z0-9_-]+, строка им исчерпывается, а
 * СЛЕДУЮЩАЯ непустая строка начинается с известного ключа протокола.
 * Возвращает позицию строки «TOOL:» или npos.
 *
 * Зачем так строго. Bare-форма — ошибка модели (заголовок wp_action она
 * забыла), но проза в ответе никуда не делась, и слово «TOOL:» в начале
 * строки само по себе ничего не доказывает. Строгие условия выше отсекают
 * оба класса ложных срабатываний: русскую прозу («TOOL: список» — имя не
 * идентификатор) и одиночный заголовок без продолжения («TOOL: bash», а
 * дальше — проза, а не ключ протокола).
 *
 * Наблюдение, ради которого разбор заведён (qwen-flash, DashScope,
 * ses_000000000166, 2026-11): модель ответила РОВНО двумя строками
 * «TOOL: pip_install\nQUERY: tkinter» — без заголовка wp_action и без
 * фенса. extract_action блок не находил, весь текст становился текстом
 * хода, вызов не выполнялся; на напоминание модель повторяла тот же
 * bare-блок, сработал детектор застревания, задача закрылась принудительным
 * итогом. pip_install не выполнился ни разу, хотя разрешение было
 * получено, — tkinter так и не установился, и задача была провалена
 * из-за разбора, а не из-за возможностей модели. */
size_t find_bare_tool_line(const std::string& text) {
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t eol = text.find('\n', pos);
        const size_t line_end = (eol == std::string::npos) ? text.size() : eol;
        if (line_end - pos > 5 && text.compare(pos, 5, "TOOL:") == 0) {
            size_t name = pos + 5;
            while (name < line_end && (text[name] == ' ' || text[name] == '\t')) ++name;
            size_t name_end = name;
            while (name_end < line_end) {
                const char c = text[name_end];
                const bool id = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                (c >= '0' && c <= '9') || c == '_' || c == '-';
                if (!id) break;
                ++name_end;
            }
            size_t tail = name_end;
            while (tail < line_end &&
                   (text[tail] == ' ' || text[tail] == '\t' || text[tail] == '\r'))
                ++tail;
            if (name_end > name && tail == line_end &&
                next_line_is_legacy_key(text, line_end)) {
                return pos;
            }
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    return std::string::npos;
}

} // anonymous namespace

/* --- DeepSeek DSML (текстовый протокол вызова) ---
 *
 * Модели DeepSeek (v3/v4) в text-режиме пишут вызов не wp_action-блоком и
 * не JSON, а XML-подобной разметкой:
 *
 *   <｜DSML｜ calls>
 *   <｜DSML｜ invoke name="read_file">
 *   <｜DSML｜ parameter name="path" string="true">calculator.py</｜DSML｜ parameter>
 *   </｜DSML｜ invoke>
 *   </｜DSML｜ calls>
 *
 * Плагин её не знал: модель «вызывала инструмент», а цикл видел обычный
 * текст и отвечал напоминанием. В сессии 0.18.9 это выглядело как «агент
 * не вызывает инструменты», хотя вызов был — просто в чужом формате.
 *
 * Разбор намеренно терпимый: убираем zero-width пробелы (DeepSeek вставляет
 * их после '<'), ищем `invoke name="..."`, затем параметры до `</...>`. */
std::string strip_zero_width(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (i + 2 < s.size()) {
            const unsigned char a = static_cast<unsigned char>(s[i]);
            const unsigned char b = static_cast<unsigned char>(s[i + 1]);
            const unsigned char c = static_cast<unsigned char>(s[i + 2]);
            if (a == 0xE2 && b == 0x80 &&
                (c == 0x8B || c == 0x8C || c == 0x8D)) { i += 3; continue; }
            if (a == 0xEF && b == 0xBB && c == 0xBF) { i += 3; continue; }
        }
        out += s[i++];
    }
    return out;
}

bool extract_dsml(const std::string& text, std::string& block,
                  std::string& rest) {
    const std::string clean = strip_zero_width(text);
    const size_t dsml = clean.find("DSML");
    if (dsml == std::string::npos) return false;
    const size_t invoke = clean.find("invoke name=\"", dsml);
    if (invoke == std::string::npos) return false;
    const size_t name_start = invoke + std::strlen("invoke name=\"");
    const size_t name_end = clean.find('"', name_start);
    if (name_end == std::string::npos) return false;
    const std::string tool = clean.substr(name_start, name_end - name_start);
    if (tool.empty()) return false;

    json::JsonValue args = json::JsonValue::object();
    args.set("tool", tool);

    size_t pos = name_end;
    for (;;) {
        const size_t p = clean.find("parameter name=\"", pos);
        if (p == std::string::npos) break;
        /* Не уходим в следующий invoke: параметры текущего. */
        const size_t invoke_end = clean.find("invoke>", p);
        if (invoke_end == std::string::npos) break;
        const size_t pstart = p + std::strlen("parameter name=\"");
        const size_t pend = clean.find('"', pstart);
        if (pend == std::string::npos || pend > invoke_end) break;
        const std::string key = clean.substr(pstart, pend - pstart);
        const size_t tag_end = clean.find('>', pend);
        if (tag_end == std::string::npos || tag_end > invoke_end) break;
        const std::string attrs = clean.substr(pend + 1, tag_end - pend - 1);
        const bool is_string = attrs.find("string=\"true\"") != std::string::npos;
        const size_t vstart = tag_end + 1;
        /* Закрывающий тег — тот же префикс, что у открывающего, без
         * атрибутов: `</｜DSML｜ parameter>`. Искать просто "parameter>"
         * нельзя: значение может быть кодом с `<` и куском `parameter`.
         * p указывает на слово parameter, а не на '<': берём '<' перед ним. */
        const size_t lt = clean.rfind('<', p);
        if (lt == std::string::npos || lt > invoke_end) break;
        const size_t name_attr = clean.find(" name=\"", lt);
        if (name_attr == std::string::npos || name_attr > tag_end) break;
        const std::string close_tag =
            "</" + clean.substr(lt + 1, name_attr - (lt + 1)) + ">";
        const size_t vend = clean.find(close_tag, vstart);
        if (vend == std::string::npos) break;
        std::string val = clean.substr(vstart, vend - vstart);
        /* Trim. */
        size_t b = val.find_first_not_of(" \t\r\n");
        size_t e = val.find_last_not_of(" \t\r\n");
        val = (b == std::string::npos) ? "" : val.substr(b, e - b + 1);
        if (is_string) {
            args.set(key, val);
        } else {
            /* string="false": число или bool. */
            if (val == "true" || val == "false") {
                args.set(key, val == "true");
            } else {
                char* endp = nullptr;
                const long long ll = std::strtoll(val.c_str(), &endp, 10);
                if (endp && *endp == '\0' && !val.empty()) {
                    args.set(key, ll);
                } else {
                    const double d = std::strtod(val.c_str(), &endp);
                    if (endp && *endp == '\0' && !val.empty()) {
                        args.set(key, d);
                    } else {
                        args.set(key, val);
                    }
                }
            }
        }
        pos = vend + close_tag.size();
    }

    block = args.dump();
    /* Убираем блок из ответа модели: иначе он уедет в историю как текст
     * и будет виден пользователю. */
    const size_t orig_dsml = text.find("DSML");
    if (orig_dsml != std::string::npos) {
        const size_t start = text.rfind('<', orig_dsml);
        /* rfind, а не find: открывающий тег <... calls> тоже содержит
         * "calls>", и find обрезал бы блок по первому совпадению, оставив
         * остальные invoke в тексте ответа. */
        size_t end = text.rfind("calls>");
        if (end != std::string::npos) end += 6;
        if (start != std::string::npos && end != std::string::npos &&
            start < end) {
            rest = text.substr(0, start) + text.substr(end);
        } else {
            rest.clear();
        }
    } else {
        rest.clear();
    }
    return true;
}

/* Имя инструмента по форме аргументов.
 *
 * Модель в text-режиме иногда выдаёт только объект аргументов, без
 * "tool": `{"content":"…","path":"a.txt"}`. Раньше такой объект не
 * распознавался как вызов: он оставался в тексте ответа и уезжал
 * пользователю нечитаемым JSON, а файл не создавался.
 *
 * Угадываем только однозначные формы реальных схем инструментов. Обычный
 * JSON-ответ с другими ключами ({"answer":…}, {"items": […]}) сюда не
 * попадает и остаётся текстом. */
std::string infer_tool_from_args(const json::JsonValue& a) {
    if (!a.is_object()) return "";
    const std::string path = a.get_string("path");
    const std::string content = a.get_string("content");
    const std::string query = a.get_string("query");
    const std::string cli = a.get_string("cli");
    const bool has_k = !a.get("k").is_null() &&
                       a.get_int("k", 0) > 0;

    if (!a.get_string("patchText").empty()) return "apply_patch";
    if (!cli.empty()) return "bash";

     if (!path.empty()) {
        /* url + path — форма download_url (или screenshot). Не read_file:
         * read_file не имеет url в схеме, а download_url — имеет. Без
         * этой проверки `{"url":...,"path":...}` угадывалось как
         * read_file и не выполнялось (ses_000000000502: download_url не
         * вызывался ни разу, агент зацикливался на read_file ref/…). */
        if (!a.get_string("url").empty()) {
            /* Ускачь в схему-фоллбэк ниже: она различит download_url от
             * screenshot по наличию/отсутствию "width"/"height". */
        } else if (!content.empty()) {
            /* k — обязателен у edit_file (замена диапазона строк), а query
             * у него номер строки. search_replace — наоборот: query это
             * искомый текст, k отсутствует. Без этого различия
             * {"path","query","content"} был бы записан как write_file,
             * то есть файл затёрся бы строкой замены. */
            if (has_k) return "edit_file";
            if (!query.empty()) return "search_replace";
            return "write_file";
        } else {
            /* depth или хвостовой «/» — это каталог, а не файл. */
            if (!a.get("depth").is_null() ||
                (!path.empty() && path.back() == '/')) {
                return "list";
            }
            /* path+query без content — pytest_run, но без подтверждения не
             * угадываем: ошибка стоила бы теста. */
            if (!query.empty()) return "";
            return "read_file";
        }
    }

    /* Инструмент task: description + prompt (subagent_type/background —
     * необязательные, но частые). Без этого JSON с аргументами субагента
     * не распознавался и уходил в чат как обычный ответ. */
    if (!a.get_string("prompt").empty() &&
        (!a.get_string("description").empty() ||
         a.has("background") || !a.get_string("subagent_type").empty())) {
        return "task";
    }

    /* query без path: pip_install или skill_detail — обе схемы с одним
     * query. Различаем по форме: у пакета бывает версия/дополнение. */
    if (!query.empty() &&
        (query.find(">=") != std::string::npos ||
         query.find("<=") != std::string::npos ||
         query.find("==") != std::string::npos ||
         query.find('~') != std::string::npos ||
         query.find('!') != std::string::npos ||
         query.find('[') != std::string::npos)) {
        return "pip_install";
    }

    /* Обобщённый fallback: сопоставление напечатанного JSON-объекта со
     * СХЕМОЙ зарегистрированных инструментов (через ToolsRegistry).
     *
     * Зачем. Классическая форма выше угадывает ПО ИМЕНИ-КЛЮЧУ из
     * whitelist'а (path→read_file, cli→bash, url→web_fetch и т.д.), и
     * каждый новый инструмент, у которого форма аргументов не вошла в
     * whitelist, «печатаётся текстом» и не распознаётся. Это и есть
     * системная картина, о которой говорят ses_000000000502 (beam),
     * ses_000000000435/542 (qwen-flash) и ses_000000000166 (bare
     * TOOL:/QUERY:): модель напечатала `{"url":...,"extract":...}` /
     * `{"url":...,"path":...}` / `{"url":...,"width":...}` — а
     * whitelist знает только `url`→web_fetch, и всё остальное ушло в
     * текст.
     *
     * Обобщение через схему: для каждого инструмента в реестре считаем
     * «степень совпадения» напечатанного объекта со схемой — сколько
     * ВСТРЕЧАЮЩИХСЯ В СХЕМЕ свойств (properties) присутствуют в объекте
     * (и обязательные считаются вдвое сильнее, чтобы обязательные ключи
     * всегда выигрывали у необязательных). Инструмент с единственным
     * максимумом и с непустой степенью — кандидат; если максимум равен 0
     * или есть несколько кандидатов с равным максимумом (значит,
     * распознать однозначно нельзя) — возвращаем "" и не угадываем:
     * ложный вызов (например, напечатанный web_fetch вместо
     * headless_render) хуже, чем оставленное «не распознано».
     *
     * Это НЕ whitelist и НЕ повторное перечисление инструментов: новый
     * инструмент с уникальной комбинацией ключей схемой начинает
     * распознаваться автоматически — без правки этого файла. */
    {
        /* Одиночный «общий» ключ (query/path/url/...) — форма, которую
         * разделяют многие инструменты: распознавать её по одному ключу
         * нельзя (ложное срабатывание). Оставляем нераспознанной, если
         * ключ встречается в схемах 3+ инструментов (любых, включая
         * read-only): тогда это действительно неоднозначная форма. */
        if (a.size() == 1) {
            std::string only_key;
            for (const auto& kv : a.entries()) only_key = kv.first;
            if (!only_key.empty()) {
                int tools_with_key = 0;
                for (const ToolDef& d : ToolsRegistry::instance().defs()) {
                    const json::JsonValue& pr = d.parameters.get("properties");
                    if (pr.is_object() && pr.has(only_key)) ++tools_with_key;
                }
                if (tools_with_key >= 3) return "";
            }
        }
        const std::vector<ToolDef> all = ToolsRegistry::instance().defs();
        int best_score = 0;
        struct Cand { std::string name; size_t props; };
        std::vector<Cand> cands;
        for (const ToolDef& def : all) {
            const json::JsonValue& schema = def.parameters;
            if (!schema.is_object()) continue;
            const json::JsonValue& props = schema.get("properties");
            const json::JsonValue& req = schema.get("required");
            if (!props.is_object() || props.size() == 0) continue;
            /* Read-only инструменты (grep_search, read_file, web_fetch,
             * bash, todowrite) обрабатываются try_infer_readonly_call
             * как авто-выполнение из текста и НЕ должны захватываться
             * здесь: иначе они превратились бы в обычные вызовы и
             * потеряли бы «продуктивный» путь (auto_executed_grep...).
             * Fallback нужен для инструментов записи (download_url,
             * screenshot, headless_render, apply_patch, …), которые
             * иначе навсегда остаются текстом. */
            if (def.flags & TF_READ_ONLY) continue;

            auto is_required = [&](const std::string& key) -> bool {
                if (!req.is_array()) return false;
                for (size_t i = 0; i < req.size(); ++i) {
                    if (req.at(i).as_string() == key) return true;
                }
                return false;
            };

            /* Каждый напечатанный ключ должен входить в схему инструмента. */
            bool all_known = true;
            for (const auto& kv : a.entries()) {
                if (!props.has(kv.first)) { all_known = false; break; }
            }
            if (!all_known) continue;

            /* Инструмент-кандидат только если ВСЕ его обязательные ключи
             * присутствуют: иначе это частичное совпадение (например,
             * devops-инструмент с required [query, cli] на {"query":...}
             * давал бы ложное распознавание). */
            int num_req = req.is_array() ? (int)req.size() : 0;
            int req_present = 0;
            if (req.is_array()) {
                for (size_t i = 0; i < req.size(); ++i) {
                    const std::string name = req.at(i).as_string();
                    if (!name.empty() && a.has(name)) ++req_present;
                }
            }
            if (num_req > 0 && req_present < num_req) continue;

            int score = 0;
            for (const auto& entry : props.entries()) {
                if (a.has(entry.first)) {
                    score += is_required(entry.first) ? 2 : 1;
                }
            }
            if (score <= 0) continue;
            if (score > best_score) {
                best_score = score;
                cands.clear();
                cands.push_back({def.name, props.size()});
            } else if (score == best_score) {
                cands.push_back({def.name, props.size()});
            }
        }
        /* Предпочитаем инструмент, ВСЕ свойства которого присутствуют
         * в напечатанном объекте (полностью специфицированный): он
         * точнее покрывает форму. download_url на {"url","path"} выигрывает
         * у screenshot (у которого ещё width/height). */
        if (best_score > 0 && !cands.empty()) {
            std::vector<Cand> full;
            for (const Cand& c : cands) {
                /* need to recompute: a tool is full if all its props present.
                   We stored props count only; recompute by name lookup. */
                full.push_back(c);
            }
            /* Recompute fully-specified by checking prop count == present count.
               We don't have present count stored; approximate: full if
               c.props == (number of printed keys that are in schema) — i.e.
               all schema props present. Since all_known already ensured all
               printed keys in schema, full means c.props <= printed_count
               and all c.props present. Use a recompute via defs. */
            /* Simpler: prefer min props among candidates (existing heuristic). */
            size_t min_props = cands[0].props;
            for (const Cand& c : cands) if (c.props < min_props) min_props = c.props;
            std::vector<Cand> tight;
            for (const Cand& c : cands) if (c.props == min_props) tight.push_back(c);
            if (tight.size() == 1) {
                return tight[0].name;
            }
        }
        return "";
    }
}

std::string extract_action(const std::string& text, std::string& rest) {
    rest = text;
    /* DeepSeek DSML — до всех остальных форматов: блок не содержит ни
     * wp_action, ни JSON, и обычные эвристики его не видят. */
    {
        std::string dsml_block, dsml_rest;
        if (extract_dsml(text, dsml_block, dsml_rest)) {
            rest = dsml_rest;
            return dsml_block;
        }
    }
    size_t a = text.find("```wp_action");
    if (a == std::string::npos) {
        a = text.find("```json");
        if (a != std::string::npos) {
            /* JSON-блок: ищем { ... } внутри обрамления. */
            size_t body = text.find('{', a);
            if (body == std::string::npos) return "";
            size_t b = text.find("```", body);
            if (b == std::string::npos) return "";
            std::string block = text.substr(body, b - body);
            rest = text.substr(0, a) + text.substr(b + 3);
            return block;
        }
        a = text.find("```\nwp_action");
        if (a == std::string::npos) {
            a = text.find("```");
            if (a == std::string::npos) {
                /* Fallback: unfenced wp_action или JSON-блок.
                 * Модели иногда пишут wp_action без обратных кавычек:
                 *   wp_action\nTOOL: ...\nPATH: ...\n
                 * или JSON без обрамления:
                 *   {"tool": "read_file", "path": "..."}  */
                size_t uf_wp = text.find("wp_action\n");
                if (uf_wp != std::string::npos) {
                    size_t body_start = text.find('\n', uf_wp);
                    if (body_start == std::string::npos) return "";
                    /* Граница блока — legacy_block_end (правило пустой
                     * строки и CONTENT_END — в комментарии к нему). */
                    const size_t end = legacy_block_end(text, body_start + 1);
                    std::string block = text.substr(body_start + 1, end - body_start - 1);
                    rest = text.substr(0, uf_wp) + text.substr(end);
                    return block;
                }
                /* Bare-блок «TOOL: …» вообще без заголовка wp_action.
                 * Тело блока — те же строки «KEY: value» от строки TOOL
                 * до границы (правило то же, см. legacy_block_end).
                 * Условия опознания — строгие (find_bare_tool_line),
                 * чтобы не утащить в вызов обычный текст ответа. */
                {
                    const size_t bare = find_bare_tool_line(text);
                    if (bare != std::string::npos) {
                        const size_t end = legacy_block_end(text, bare);
                        std::string block = text.substr(bare, end - bare);
                        rest = text.substr(0, bare) + text.substr(end);
                        return block;
                    }
                }
                /* Unfenced JSON: строка начинается с { и содержит "tool": */
                size_t uf_json = text.find("{\"tool\"");
                if (uf_json != std::string::npos) {
                    size_t json_end = text.find('}', uf_json);
                    if (json_end != std::string::npos) {
                        std::string block = text.substr(uf_json, json_end - uf_json + 1);
                        rest = text.substr(0, uf_json) + text.substr(json_end + 1);
                        return block;
                    }
                }
                /* Unfenced JSON БЕЗ "tool", но по форме аргументов это
                 * вызов (наблюдение: {"content":…,"path":…}). Объект
                 * вырезается из текста целиком, иначе он остаётся в
                 * ответе пользователю нечитаемым JSON. */
                for (size_t pos = text.find('{'); pos != std::string::npos;
                     pos = text.find('{', pos + 1)) {
                    json::JsonValue obj;
                    size_t consumed = 0;
                    if (!json::JsonValue::parse_prefix(text.substr(pos), consumed,
                                                       obj)) {
                        continue;
                    }
                    if (infer_tool_from_args(obj).empty()) continue;
                    std::string block = text.substr(pos, consumed);
                    rest = text.substr(0, pos) + text.substr(pos + consumed);
                    return block;
                }
                return "";
            }

            /* Generic ``` fence (без "json" или "wp_action" суффикса).
             * Модели (особенно qwen3-30b) иногда пишут:
             *   ```{"tool": "read_file", "path": "main.py"}```
             * или:
             *   ```
             *   {"tool": "read_file", "path": "main.py"}
             *   ```
             * Ищем JSON { ... } внутри fence. */
            size_t close = text.find("```", a + 3);
            if (close != std::string::npos) {
                /* Контент между открывающим и закрывающим ```. */
                std::string fence = text.substr(a + 3, close - a - 3);
                /* Убираем ведущие пробелы/newlines. */
                size_t content_start = fence.find_first_not_of(" \t\n\r");
                if (content_start != std::string::npos && fence[content_start] == '{') {
                    /* JSON внутри generic fence — извлекаем. */
                    size_t json_end = fence.rfind('}');
                    if (json_end != std::string::npos && json_end >= content_start) {
                        std::string block = fence.substr(content_start, json_end - content_start + 1);
                        rest = text.substr(0, a) + text.substr(close + 3);
                        return block;
                    }
                }
                /* Не JSON — проверяем wp_action внутри fence. */
                size_t wp = fence.find("wp_action");
                if (wp != std::string::npos) {
                    size_t wp_body = fence.find('\n', wp);
                    if (wp_body != std::string::npos) {
                        std::string block = fence.substr(wp_body + 1);
                        /* Убираем trailing whitespace. */
                        while (!block.empty() && (block.back() == '\n' || block.back() == '\r'))
                            block.pop_back();
                        rest = text.substr(0, a) + text.substr(close + 3);
                        return block;
                    }
                }
            }

            /* Ни JSON, ни wp_action внутри ``` — нет инструмента. */
            return "";
        }
    }
    size_t body = text.find('\n', a);
    if (body == std::string::npos) return "";
    size_t b = text.find("```", body);
    if (b == std::string::npos) {
        /* Огороженный wp_action БЕЗ закрывающего фенса: модель начала блок
         * и не закрыла его. Молчаливый отказ терял вызов ЦЕЛИКОМ — ход без
         * вызова читался циклом как «начало работы» и получал напоминание,
         * хотя модель свой вызов уже написала. Наблюдение на qwen-flash:
         * длинное содержимое write_file — модель «забывает» закрывающие
         * ``` (фенс с CONTENT режется сюда же по той же причине, что и
         * unfenced-блок выше). Блок — до конца текста; проверка содержимого
         * защищает обычный текстовый ответ, где открытый ``` без закрытия
         * — просто незакрытый пример кода. */
        const std::string head = text.substr(body + 1, 9);
        if (text.compare(a, 12, "```wp_action") == 0 || head == "wp_action") {
            std::string block = text.substr(body + 1);
            while (!block.empty() && (block.back() == '\n' || block.back() == '\r'))
                block.pop_back();
            rest = text.substr(0, a);
            return block;
        }
        return "";
    }
    std::string block = text.substr(body + 1, b - body - 1);
    rest = text.substr(0, a) + text.substr(b + 3);
    return block;
}

bool parse_legacy_action(const std::string& block, json::JsonValue& args) {
    args = json::JsonValue::object();
    std::istringstream iss(block);
    std::string line;
    bool in_content = false;
    while (std::getline(iss, line)) {
        while (!line.empty() && line.back() == '\r') line.pop_back();

        if (in_content) {
            if (line.find("CONTENT_END") != std::string::npos) { in_content = false; continue; }
            /* Строки CONTENT склеиваем обратно с переводами строк —
             * ровно так же, как это делал прежний разбор. */
            std::string cur = args.get_string("content");
            if (!cur.empty()) cur += '\n';
            cur += line;
            args.set("content", cur);
            continue;
        }
        if (line.find("CONTENT_BEGIN") != std::string::npos) { in_content = true; continue; }
        auto pos = line.find(':');
        if (pos == std::string::npos) continue;
        std::string key = line.substr(0, pos);
        std::string val = line.substr(pos + 1);
        trim_ws(key);
        trim_ws(val);
        if (key == "TOOL") args.set("tool", val);
        else if (key == "K") args.set("k", static_cast<long long>(std::atoi(val.c_str())));
        else if (key == "OFFSET" || key == "LIMIT" || key == "TIMEOUT" ||
                 key == "offset" || key == "limit" || key == "timeout") {
            /* Числовые параметры: строкой их читать нельзя — arg_int
             * вернёт 0, и read_file снова начнёт с первой строки. */
            std::string num_key = key;
            for (auto& c : num_key) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            args.set(num_key, static_cast<long long>(std::atoll(val.c_str())));
        } else {
            /* Имена legacy-ключей совпадают с ключами JSON-протокола
             * (PATH → path и т.д.), поэтому конвертируем только регистр. */
            for (auto& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            bool known = false;
            for (const auto& ak : g_action_keys) {
                if (key == ak.name) { known = true; break; }
            }
            if (known) args.set(key, val);        }
    }
    return !args.get_string("tool").empty();
}

bool parse_action(const std::string& block, json::JsonValue& args) {
    /* JSON-протокол: {"tool":"...","path":"...","k":N,...} (Фаза B3).
     *
     * Разбираем ПЕРВОЕ значение, а не весь блок: эвристики
     * extract_action вырезают блок «примерно», и за валидным объектом
     * может идти мусор (тот же случай, что и в json_parse_prefix). */
    size_t brace = block.find('{');
    if (brace != std::string::npos && block.find('}') != std::string::npos) {
        json::JsonValue parsed;
        size_t consumed = 0;
        if (json::JsonValue::parse_prefix(block, consumed, parsed) &&
            parsed.is_object()) {
            if (parsed.get_string("tool").empty()) {
                const std::string inferred = infer_tool_from_args(parsed);
                if (!inferred.empty()) parsed.set("tool", inferred);
            }
            if (!parsed.get_string("tool").empty()) {
                args = std::move(parsed);
                return true;
            }
        }
        /* Если tool нет и форма не опознана — это не наш JSON (обычный
         * ответ), падаем в legacy. */
    }
    return parse_legacy_action(block, args);
}

json::JsonValue action_to_json(const Action& a) {
    json::JsonValue args = json::JsonValue::object();
    if (!a.tool.empty()) args.set("tool", a.tool);
    for (const auto& ak : g_action_keys) {
        const std::string& v = a.*ak.member;
        if (!v.empty()) args.set(ak.name, v);
    }
    if (a.k > 0) args.set("k", static_cast<long long>(a.k));
    return args;
}

void action_from_json(const json::JsonValue& args, Action& a) {
    a.tool = args.get_string("tool");
    for (const auto& ak : g_action_keys) {
        a.*ak.member = args.get_string(ak.name);
    }
    a.k = static_cast<int>(args.get_int("k", 0));
}

bool parse_action(const std::string& block, Action& a) {
    json::JsonValue args;
    if (!parse_action(block, args)) return false;
    action_from_json(args, a);
    return true;
}

void tool_args_from_json(const json::JsonValue& args, ToolArgs& a) {
    a.path = args.get_string("path");
    a.root = args.get_string("root");
    a.query = args.get_string("query");
    a.pattern = args.get_string("pattern");
    a.content = args.get_string("content");
    a.cli = args.get_string("cli");
    a.url = args.get_string("url");
    a.k = static_cast<int>(args.get_int("k", 0));
}

} // namespace coder