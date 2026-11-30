#include "site_parser/site_parser.h"

#include "html_dom.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <sstream>

namespace site_parser {

ParseOptions::ParseOptions() {
    // Для реальных сайтов виртуальное время часто вредно: страница с
    // таймерами/аналитикой не «дозревает» и Chromium висит до таймаута.
    // Разбору нужен обычный ход времени; ограничивает его --timeout.
    render.virtual_time_budget_ms = 0;
}

namespace {

using detail::Node;

bool is_skip_text_tag(const std::string& t) {
    return t == "script" || t == "style" || t == "noscript" ||
           t == "template" || t == "svg" || t == "canvas" ||
           t == "head" || t == "meta" || t == "link";
}

bool is_block_tag(const std::string& t) {
    static const char* kBlocks[] = {
        "address", "article", "aside", "blockquote", "body", "dd", "div",
        "dl", "dt", "fieldset", "figcaption", "figure", "footer", "form",
        "h1", "h2", "h3", "h4", "h5", "h6", "header", "hr", "html", "li",
        "main", "nav", "ol", "p", "pre", "section", "table", "tbody", "td",
        "tfoot", "th", "thead", "tr", "ul", "br"};
    for (const char* b : kBlocks) {
        if (t == b) return true;
    }
    return false;
}

bool is_structural_tag(const std::string& t) {
    static const char* kStruct[] = {
        "html", "body", "header", "nav", "main", "article", "section",
        "aside", "footer", "div", "span", "p", "h1", "h2", "h3", "h4",
        "h5", "h6", "ul", "ol", "li", "dl", "dt", "dd", "table", "thead",
        "tbody", "tr", "td", "th", "form", "label", "input", "button",
        "select", "textarea", "a", "img", "figure", "figcaption",
        "blockquote", "pre", "code", "details", "summary", "dialog"};
    for (const char* s : kStruct) {
        if (t == s) return true;
    }
    return false;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

void collect_text(const Node& node, std::string& out) {
    if (is_skip_text_tag(node.tag)) return;
    if (node.tag == "br") {
        out.push_back('\n');
        return;
    }
    const bool block = is_block_tag(node.tag);
    if (block && !out.empty() && out.back() != '\n') out.push_back('\n');
    if (!node.text.empty()) out += node.text;
    for (const auto& child : node.children) collect_text(*child, out);
    if (block && !out.empty() && out.back() != '\n') out.push_back('\n');
}

const Node* find_first(const Node& node, const std::string& tag) {
    if (node.tag == tag) return &node;
    for (const auto& child : node.children) {
        if (const Node* r = find_first(*child, tag)) return r;
    }
    return nullptr;
}

void collect_by_tag(const Node& node, const std::string& tag,
                    std::vector<const Node*>& out) {
    if (node.tag == tag) out.push_back(&node);
    for (const auto& child : node.children) collect_by_tag(*child, tag, out);
}

std::string node_text(const Node& node) {
    std::string t;
    collect_text(node, t);
    return detail::collapse_whitespace(t);
}

std::string attr_or(const Node& node, const std::string& name,
                    const std::string& def = "") {
    const std::string* v = node.attr(name);
    return v ? *v : def;
}

// Обрезает слишком длинные строки для структуры (не для полного текста).
std::string preview(const std::string& s, std::size_t max_len = 200) {
    if (s.size() <= max_len) return s;
    return s.substr(0, max_len) + "…";
}

nlohmann::json build_tree(const Node& node, int depth, int max_depth) {
    nlohmann::json j = nlohmann::json::object();
    j["tag"] = node.tag;

    const std::string id = attr_or(node, "id");
    const std::string cls = attr_or(node, "class");
    const std::string role = attr_or(node, "role");
    if (!id.empty()) j["id"] = id;
    if (!cls.empty()) j["class"] = cls;
    if (!role.empty()) j["role"] = role;

    if (node.tag == "a" && node.has_attr("href")) j["href"] = attr_or(node, "href");
    if (node.tag == "img") {
        if (node.has_attr("src")) j["src"] = attr_or(node, "src");
        if (node.has_attr("alt")) j["alt"] = attr_or(node, "alt");
    }
    if (node.tag == "input") {
        if (node.has_attr("type")) j["type"] = attr_or(node, "type");
        if (node.has_attr("name")) j["name"] = attr_or(node, "name");
    }

    // Прямой текст узла (без потомков) — это подпись кнопок/ссылок и т.п.
    const std::string direct = detail::collapse_whitespace(node.text);
    if (!direct.empty() && node.tag != "script" && node.tag != "style") {
        j["text"] = preview(direct);
    }

    if (depth < max_depth) {
        nlohmann::json children = nlohmann::json::array();
        for (const auto& child : node.children) {
            if (child->tag == "script" || child->tag == "style" ||
                child->tag == "noscript" || child->tag == "template" ||
                child->tag == "svg" || child->tag == "canvas") {
                continue;
            }
            if (detail::is_void_tag(child->tag)) {
                // void-элементы полезны как листья, если у них есть данные.
                if (child->tag == "img" || child->tag == "input" ||
                    child->tag == "meta" || child->tag == "link") {
                    children.push_back(build_tree(*child, depth + 1, max_depth));
                }
                continue;
            }
            if (is_structural_tag(child->tag) ||
                !child->children.empty() || !child->text.empty()) {
                children.push_back(build_tree(*child, depth + 1, max_depth));
            }
        }
        if (!children.empty()) j["children"] = std::move(children);
    }
    return j;
}

} // namespace

std::string resolve_url(const std::string& base, const std::string& href) {
    const std::string h = detail::collapse_whitespace(href);
    if (h.empty()) return base;
    // Неразрешаемые схемы оставляем как есть.
    if (h.rfind("http://", 0) == 0 || h.rfind("https://", 0) == 0) return h;
    if (h.rfind("mailto:", 0) == 0 || h.rfind("tel:", 0) == 0 ||
        h.rfind("javascript:", 0) == 0 || h.rfind("data:", 0) == 0) {
        return h;
    }

    // Выделяем origin (scheme://host[:port]) базы.
    const std::size_t scheme_pos = base.find("://");
    std::string origin;
    std::string path;
    if (scheme_pos == std::string::npos) {
        // База без схемы (например, локальный HTML) — разрешаем только
        // абсолютные ссылки; относительные оставляем относительно base.
        const std::size_t slash = base.find_last_of('/');
        const std::string dir = (slash == std::string::npos) ? base : base.substr(0, slash + 1);
        if (h[0] == '/') return h;
        return dir + h;
    }
    const std::size_t origin_end = base.find('/', scheme_pos + 3);
    if (origin_end == std::string::npos) {
        origin = base;
        path = "/";
    } else {
        origin = base.substr(0, origin_end);
        path = base.substr(origin_end);
    }

    if (h.rfind("//", 0) == 0) {
        return base.substr(0, scheme_pos) + ":" + h;
    }
    if (h[0] == '#') {
        const std::size_t frag = base.find('#');
        return (frag == std::string::npos ? base : base.substr(0, frag)) + h;
    }
    if (h[0] == '/') return origin + h;

    // Относительный путь: каталог текущего пути.
    const std::size_t q = path.find_first_of("?#");
    std::string clean_path = (q == std::string::npos) ? path : path.substr(0, q);
    const std::size_t slash = clean_path.find_last_of('/');
    const std::string dir = (slash == std::string::npos)
                                ? "/"
                                : clean_path.substr(0, slash + 1);
    return origin + dir + h;
}

std::string extract_text(const std::string& html) {
    const Node root = detail::parse_document(html);
    std::string out;
    collect_text(root, out);
    return detail::collapse_whitespace(out);
}

nlohmann::json ParseResult::summary_json() const {
    nlohmann::json j = nlohmann::json::object();
    j["ok"] = ok;
    if (!id.empty()) j["id"] = id;
    j["url"] = url;
    if (!final_url.empty() && final_url != url) j["final_url"] = final_url;
    if (!title.empty()) j["title"] = title;
    if (!description.empty()) j["description"] = description;
    if (!lang.empty()) j["lang"] = lang;
    j["used_headless"] = used_headless;
    j["text_length"] = static_cast<int>(text.size());
    j["console_count"] = static_cast<int>(console.size());
    if (structure.contains("headings")) {
        j["headings_count"] = static_cast<int>(structure["headings"].size());
    }
    if (structure.contains("links")) {
        j["links_count"] = static_cast<int>(structure["links"].size());
    }
    if (structure.contains("images")) {
        j["images_count"] = static_cast<int>(structure["images"].size());
    }
    if (!error.empty()) j["error"] = error;
    return j;
}

nlohmann::json ParseResult::to_json(bool include_html, bool include_text) const {
    nlohmann::json j = summary_json();
    if (include_text && !text.empty()) j["text"] = text;
    if (include_html && !html.empty()) j["html"] = html;
    if (!structure.empty()) j["structure"] = structure;

    nlohmann::json cmsgs = nlohmann::json::array();
    for (const auto& m : console) {
        nlohmann::json c = nlohmann::json::object();
        c["level"] = m.level;
        c["text"] = m.text;
        if (!m.source.empty()) c["source"] = m.source;
        if (m.line > 0) c["line"] = m.line;
        cmsgs.push_back(std::move(c));
    }
    j["console"] = std::move(cmsgs);
    return j;
}

ParseResult parse_html(const std::string& url, const std::string& html,
                       const ParseOptions& opts) {
    ParseResult r;
    r.url = url;
    r.final_url = url;
    r.used_headless = false;
    r.html = opts.keep_raw_html ? html : std::string();

    if (html.empty()) {
        r.error = "пустой HTML";
        return r;
    }

    const Node root = detail::parse_document(html);

    // <base href> меняет базу для относительных ссылок.
    std::string base = url;
    {
        std::vector<const Node*> bases;
        collect_by_tag(root, "base", bases);
        for (const Node* b : bases) {
            const std::string href = attr_or(*b, "href");
            if (!href.empty()) {
                base = resolve_url(url, href);
                break;
            }
        }
    }
    r.final_url = base;

    const Node* html_node = find_first(root, "html");
    if (html_node) r.lang = attr_or(*html_node, "lang");

    if (const Node* title_node = find_first(root, "title")) {
        r.title = detail::collapse_whitespace(detail::decode_entities(title_node->text));
    }

    nlohmann::json meta = nlohmann::json::object();
    std::vector<const Node*> metas;
    collect_by_tag(root, "meta", metas);
    for (const Node* m : metas) {
        std::string key = attr_or(*m, "name");
        if (key.empty()) key = attr_or(*m, "property");
        if (key.empty()) key = attr_or(*m, "http-equiv");
        const std::string content = attr_or(*m, "content");
        if (!key.empty() && !content.empty()) {
            key = lower_ascii(key);
            meta[key] = content;
        }
    }

    if (meta.contains("description")) r.description = meta["description"].get<std::string>();
    else if (meta.contains("og:description")) r.description = meta["og:description"].get<std::string>();

    std::vector<const Node*> links_nodes;
    collect_by_tag(root, "link", links_nodes);
    for (const Node* l : links_nodes) {
        const std::string rel = lower_ascii(attr_or(*l, "rel"));
        if (rel.find("canonical") != std::string::npos) {
            r.canonical = resolve_url(base, attr_or(*l, "href"));
        }
    }

    // --- Заголовки ---
    nlohmann::json headings = nlohmann::json::array();
    for (int level = 1; level <= 6; ++level) {
        std::vector<const Node*> hs;
        collect_by_tag(root, "h" + std::to_string(level), hs);
        for (const Node* h : hs) {
            const std::string t = node_text(*h);
            if (t.empty()) continue;
            headings.push_back({{"level", level}, {"text", t}});
        }
    }

    // --- Ссылки ---
    nlohmann::json links = nlohmann::json::array();
    std::vector<const Node*> a_nodes;
    collect_by_tag(root, "a", a_nodes);
    for (const Node* a : a_nodes) {
        if (links.size() >= opts.max_links) break;
        const std::string href = attr_or(*a, "href");
        if (href.empty()) continue;
        nlohmann::json lj = nlohmann::json::object();
        lj["href"] = resolve_url(base, href);
        const std::string text = node_text(*a);
        if (!text.empty()) lj["text"] = preview(text, 300);
        if (a->has_attr("rel")) lj["rel"] = attr_or(*a, "rel");
        if (a->has_attr("title")) lj["title"] = attr_or(*a, "title");
        links.push_back(std::move(lj));
    }

    // --- Изображения ---
    nlohmann::json images = nlohmann::json::array();
    std::vector<const Node*> img_nodes;
    collect_by_tag(root, "img", img_nodes);
    for (const Node* img : img_nodes) {
        if (images.size() >= opts.max_images) break;
        std::string src = attr_or(*img, "src");
        if (src.empty()) src = attr_or(*img, "data-src");
        if (src.empty()) src = attr_or(*img, "data-original");
        if (src.empty()) continue;
        nlohmann::json ij = nlohmann::json::object();
        ij["src"] = resolve_url(base, src);
        if (img->has_attr("alt")) ij["alt"] = attr_or(*img, "alt");
        if (img->has_attr("title")) ij["title"] = attr_or(*img, "title");
        if (img->has_attr("width")) ij["width"] = attr_or(*img, "width");
        if (img->has_attr("height")) ij["height"] = attr_or(*img, "height");
        images.push_back(std::move(ij));
    }

    // --- Формы ---
    nlohmann::json forms = nlohmann::json::array();
    std::vector<const Node*> form_nodes;
    collect_by_tag(root, "form", form_nodes);
    for (const Node* f : form_nodes) {
        nlohmann::json fj = nlohmann::json::object();
        fj["action"] = resolve_url(base, attr_or(*f, "action", base));
        fj["method"] = lower_ascii(attr_or(*f, "method", "get"));
        if (f->has_attr("name")) fj["name"] = attr_or(*f, "name");
        nlohmann::json inputs = nlohmann::json::array();
        std::vector<const Node*> fields;
        collect_by_tag(*f, "input", fields);
        collect_by_tag(*f, "textarea", fields);
        collect_by_tag(*f, "select", fields);
        for (const Node* in : fields) {
            nlohmann::json ij = nlohmann::json::object();
            ij["tag"] = in->tag;
            if (in->has_attr("type")) ij["type"] = attr_or(*in, "type");
            if (in->has_attr("name")) ij["name"] = attr_or(*in, "name");
            if (in->has_attr("placeholder")) ij["placeholder"] = attr_or(*in, "placeholder");
            if (in->has_attr("value")) ij["value"] = attr_or(*in, "value");
            inputs.push_back(std::move(ij));
        }
        fj["fields"] = std::move(inputs);
        forms.push_back(std::move(fj));
    }

    // --- Таблицы (до 100 строк, по 50 колонок) ---
    nlohmann::json tables = nlohmann::json::array();
    std::vector<const Node*> table_nodes;
    collect_by_tag(root, "table", table_nodes);
    for (const Node* t : table_nodes) {
        nlohmann::json rows = nlohmann::json::array();
        std::vector<const Node*> trs;
        collect_by_tag(*t, "tr", trs);
        for (const Node* tr : trs) {
            if (rows.size() >= 100) break;
            nlohmann::json row = nlohmann::json::array();
            for (const auto& cell : tr->children) {
                if (cell->tag != "td" && cell->tag != "th") continue;
                if (row.size() >= 50) break;
                row.push_back(preview(node_text(*cell), 500));
            }
            if (!row.empty()) rows.push_back(std::move(row));
        }
        nlohmann::json tj = nlohmann::json::object();
        tj["rows"] = std::move(rows);
        if (t->has_attr("id")) tj["id"] = attr_or(*t, "id");
        tables.push_back(std::move(tj));
    }

    // --- JSON-LD ---
    nlohmann::json json_ld = nlohmann::json::array();
    std::vector<const Node*> scripts;
    collect_by_tag(root, "script", scripts);
    for (const Node* s : scripts) {
        if (lower_ascii(attr_or(*s, "type")) != "application/ld+json") continue;
        try {
            nlohmann::json parsed = nlohmann::json::parse(s->text);
            json_ld.push_back(std::move(parsed));
        } catch (...) {
            // Битый JSON-LD не должен ронять разбор страницы.
        }
    }

    // --- Дерево структуры ---
    const Node* body = find_first(root, "body");
    if (!body) body = &root;
    nlohmann::json tree = build_tree(*body, 0, opts.max_tree_depth);

    r.structure = nlohmann::json::object();
    r.structure["headings"] = std::move(headings);
    r.structure["links"] = std::move(links);
    r.structure["images"] = std::move(images);
    r.structure["meta"] = std::move(meta);
    r.structure["forms"] = std::move(forms);
    r.structure["tables"] = std::move(tables);
    if (!json_ld.empty()) r.structure["json_ld"] = std::move(json_ld);
    r.structure["tree"] = std::move(tree);
    r.structure["final_url"] = base;

    // --- Текст ---
    std::string text;
    collect_text(*body, text);
    r.text = detail::collapse_whitespace(text);
    if (opts.max_text_chars > 0 &&
        r.text.size() > static_cast<std::size_t>(opts.max_text_chars)) {
        r.text.resize(static_cast<std::size_t>(opts.max_text_chars));
        r.text += "…";
    }

    r.ok = true;
    return r;
}

ParseResult parse_url(const std::string& url, const ParseOptions& opts) {
    ParseResult r;
    r.url = url;
    r.final_url = url;
    if (url.empty()) {
        r.error = "URL пуст";
        return r;
    }

    headless_browser::RenderPageResult page;
    std::string err;
    const bool got_dom = headless_browser::render_page(url, opts.render, page, &err);
    r.used_headless = true;
    r.console = page.console;

    if (!got_dom || page.dom.empty()) {
        r.error = err.empty() ? "headless-браузер не вернул DOM" : err;
        return r;
    }

    ParseResult parsed = parse_html(url, page.dom, opts);
    parsed.used_headless = true;
    parsed.console = std::move(page.console);
    if (opts.keep_raw_html) parsed.html = page.dom;
    return parsed;
}

} // namespace site_parser
