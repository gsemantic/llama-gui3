#include "html_dom.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <stack>

namespace news_rewriter {
namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

bool is_void_tag(const std::string& t) {
    static const char* kVoid[] = {"area", "base", "br", "col", "embed", "hr",
                                  "img", "input", "link", "meta", "param",
                                  "source", "track", "wbr"};
    for (const char* v : kVoid) {
        if (t == v) return true;
    }
    return false;
}

bool is_raw_text_tag(const std::string& t) {
    return t == "script" || t == "style" || t == "textarea" || t == "title" ||
           t == "noscript";
}

void append_utf8(std::string& out, unsigned int cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string decode_entities(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out += s[i];
            continue;
        }
        const std::size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out += s[i];
            continue;
        }
        const std::string ent = s.substr(i + 1, semi - i - 1);
        bool handled = true;
        if (ent == "amp") out += '&';
        else if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "quot") out += '"';
        else if (ent == "apos") out += '\'';
        else if (ent == "nbsp") out += ' ';
        else if (!ent.empty() && ent[0] == '#') {
            unsigned int cp = 0;
            try {
                if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X'))
                    cp = static_cast<unsigned int>(std::stoul(ent.substr(2), nullptr, 16));
                else
                    cp = static_cast<unsigned int>(std::stoul(ent.substr(1)));
            } catch (...) {
                handled = false;
            }
            if (handled && cp > 0) append_utf8(out, cp);
        } else {
            handled = false;
        }
        if (!handled) {
            out += s[i];
            continue;
        }
        i = semi;
    }
    return out;
}

// Текст добавляется отдельным узлом-ребёнком (tag=""), чтобы сохранить
// порядок относительно вложенных элементов: <p>a<b>x</b>c</p> иначе потерял
// бы позицию "c" (единственное строковое поле узла склеило бы "a" и "c").
void add_text(DomNode* node, const std::string& text) {
    if (text.empty()) return;
    auto t = std::make_unique<DomNode>();
    t->text = text;
    t->parent = node;
    node->children.push_back(std::move(t));
}

// Атрибуты тега в диапазоне [pos, end).
void parse_attrs(const std::string& html, std::size_t pos, std::size_t end,
                 DomNode* node) {
    while (pos < end) {
        while (pos < end && std::isspace(static_cast<unsigned char>(html[pos]))) ++pos;
        if (pos >= end) break;
        if (html[pos] == '/') {
            ++pos;
            continue;
        }
        const std::size_t name_start = pos;
        while (pos < end && !std::isspace(static_cast<unsigned char>(html[pos])) &&
               html[pos] != '=' && html[pos] != '>' && html[pos] != '/') {
            ++pos;
        }
        if (pos == name_start) {
            ++pos;
            continue;
        }
        const std::string name =
            lower_ascii(html.substr(name_start, pos - name_start));
        while (pos < end && std::isspace(static_cast<unsigned char>(html[pos]))) ++pos;
        std::string value;
        if (pos < end && html[pos] == '=') {
            ++pos;
            while (pos < end && std::isspace(static_cast<unsigned char>(html[pos]))) ++pos;
            if (pos < end && (html[pos] == '"' || html[pos] == '\'')) {
                const char quote = html[pos++];
                const std::size_t vs = pos;
                while (pos < end && html[pos] != quote) ++pos;
                value = html.substr(vs, pos - vs);
                if (pos < end) ++pos;
            } else {
                const std::size_t vs = pos;
                while (pos < end && !std::isspace(static_cast<unsigned char>(html[pos])) &&
                       html[pos] != '>') {
                    ++pos;
                }
                value = html.substr(vs, pos - vs);
            }
        }
        node->attrs[name] = decode_entities(value);
    }
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
}

} // namespace

const std::string& DomNode::attr(const std::string& name) const {
    static const std::string kEmpty;
    const auto it = attrs.find(name);
    return it == attrs.end() ? kEmpty : it->second;
}

bool DomNode::has_class(const std::string& name) const {
    const std::string& cls = attr("class");
    std::size_t pos = 0;
    while (pos < cls.size()) {
        while (pos < cls.size() &&
               std::isspace(static_cast<unsigned char>(cls[pos]))) {
            ++pos;
        }
        const std::size_t start = pos;
        while (pos < cls.size() &&
               !std::isspace(static_cast<unsigned char>(cls[pos]))) {
            ++pos;
        }
        if (pos > start && cls.compare(start, pos - start, name) == 0)
            return true;
    }
    return false;
}

DomDocument DomDocument::parse(const std::string& html) {
    DomDocument doc;
    doc.root = std::make_unique<DomNode>();

    const std::string lower = lower_ascii(html);
    std::vector<DomNode*> stack;
    stack.push_back(doc.root.get());
    std::size_t pos = 0;
    std::size_t nodes = 0;

    while (pos < html.size()) {
        const std::size_t lt = html.find('<', pos);
        if (lt == std::string::npos) {
            add_text(stack.back(), decode_entities(html.substr(pos)));
            break;
        }
        if (lt > pos) add_text(stack.back(), decode_entities(html.substr(pos, lt - pos)));
        pos = lt;

        if (html.compare(pos, 4, "<!--") == 0) {
            const std::size_t e = html.find("-->", pos + 4);
            pos = (e == std::string::npos) ? html.size() : e + 3;
            continue;
        }
        if (html.compare(pos, 2, "<!") == 0 || html.compare(pos, 2, "<?") == 0) {
            const std::size_t e = html.find('>', pos + 2);
            pos = (e == std::string::npos) ? html.size() : e + 1;
            continue;
        }
        if (html.compare(pos, 2, "</") == 0) {
            const std::size_t e = html.find('>', pos + 2);
            const std::size_t end = (e == std::string::npos) ? html.size() : e;
            const std::string name =
                lower_ascii(trim(html.substr(pos + 2, end - (pos + 2))));
            pos = (e == std::string::npos) ? html.size() : e + 1;
            for (std::size_t i = stack.size(); i-- > 0;) {
                if (stack[i]->tag == name) {
                    stack.resize(i);
                    break;
                }
            }
            continue;
        }

        const std::size_t gt = html.find('>', pos + 1);
        if (gt == std::string::npos) {
            add_text(stack.back(), decode_entities(html.substr(pos)));
            break;
        }
        std::size_t name_end = pos + 1;
        while (name_end < gt &&
               !std::isspace(static_cast<unsigned char>(html[name_end])) &&
               html[name_end] != '/' && html[name_end] != '>') {
            ++name_end;
        }
        const std::string name =
            lower_ascii(html.substr(pos + 1, name_end - pos - 1));
        if (name.empty()) {
            pos = gt + 1;
            continue;
        }

        auto node = std::make_unique<DomNode>();
        node->tag = name;
        node->parent = stack.back();
        parse_attrs(html, name_end, gt, node.get());
        DomNode* raw = node.get();
        stack.back()->children.push_back(std::move(node));
        ++nodes;

        const bool self_closing = gt > pos && html[gt - 1] == '/';
        pos = gt + 1;

        if (self_closing || is_void_tag(name)) continue;

        // Ограничения от патологического HTML: глубина и число узлов.
        if (stack.size() < 512 && nodes < 300000) {
            stack.push_back(raw);
        }

        if (is_raw_text_tag(name)) {
            const std::string close = "</" + name;
            const std::size_t e = lower.find(close, pos);
            const std::size_t end = (e == std::string::npos) ? html.size() : e;
            const std::string body = html.substr(pos, end - pos);
            add_text(raw, (name == "script" || name == "style")
                           ? body
                           : decode_entities(body));
            pos = end;
        }
    }
    return doc;
}

std::string normalize_text(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    std::size_t pos = 0;
    while (pos <= text.size()) {
        const std::size_t nl = text.find('\n', pos);
        const std::size_t end = (nl == std::string::npos) ? text.size() : nl;
        // Схлопываем пробелы внутри строки.
        std::string line;
        line.reserve(end - pos);
        bool space = false;
        for (std::size_t i = pos; i < end; ++i) {
            const char c = text[i];
            if (std::isspace(static_cast<unsigned char>(c))) {
                space = true;
                continue;
            }
            if (space && !line.empty()) line += ' ';
            space = false;
            line += c;
        }
        if (!line.empty()) {
            out += line;
            out += '\n';
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

bool dom_is_block_tag(const std::string& tag) {
    static const char* kBlock[] = {
        "address", "article", "aside", "blockquote", "br", "details", "div",
        "dl", "dt", "dd", "fieldset", "figcaption", "figure", "footer", "form",
        "h1", "h2", "h3", "h4", "h5", "h6", "header", "hr", "li", "main", "nav",
        "ol", "p", "pre", "section", "table", "tbody", "td", "tfoot", "th",
        "thead", "tr", "ul"};
    for (const char* t : kBlock) {
        if (tag == t) return true;
    }
    return false;
}

namespace {

void collect_text(const DomNode& n, std::string& out) {
    if (n.tag == "script" || n.tag == "style" || n.tag == "noscript") return;
    const bool block = dom_is_block_tag(n.tag);
    if (block && !out.empty() && out.back() != '\n') out += '\n';
    out += n.text;
    for (const auto& c : n.children) collect_text(*c, out);
    if (block && !out.empty() && out.back() != '\n') out += '\n';
}

} // namespace

std::string dom_text(const DomNode& node) {
    std::string out;
    collect_text(node, out);
    return normalize_text(out);
}

std::size_t dom_text_length(const DomNode& node) {
    return dom_text(node).size();
}

namespace {

bool match_compound(const DomNode& n, const std::string& tag,
                    const std::string& id,
                    const std::vector<std::string>& classes,
                    const std::vector<std::pair<std::string, std::string>>& attrs) {
    if (!tag.empty() && n.tag != tag) return false;
    if (!id.empty() && n.attr("id") != id) return false;
    for (const std::string& c : classes) {
        if (!n.has_class(c)) return false;
    }
    for (const auto& kv : attrs) {
        const std::string& v = n.attr(kv.first);
        if (v.empty()) return false;
        if (!kv.second.empty() && v != kv.second) return false;
    }
    return true;
}

} // namespace

bool CssSelector::parse(const std::string& text, CssSelector* out,
                        std::string* error) {
    CssSelector sel;
    sel.text_ = text;

    // Группы через запятую (запятые внутри [attr] не считаются).
    std::vector<std::string> groups;
    std::string cur;
    int bracket = 0;
    for (char c : text) {
        if (c == '[') ++bracket;
        else if (c == ']' && bracket > 0) --bracket;
        if (c == ',' && bracket == 0) {
            groups.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    groups.push_back(cur);

    for (const std::string& raw_group : groups) {
        const std::string group = trim(raw_group);
        if (group.empty()) {
            if (error) *error = "empty selector group";
            return false;
        }
        std::vector<Part> parts;
        std::size_t i = 0;
        char pending = ' ';
        while (i < group.size()) {
            while (i < group.size() &&
                   std::isspace(static_cast<unsigned char>(group[i]))) {
                ++i;
            }
            if (i >= group.size()) break;
            if (group[i] == '>') {
                pending = '>';
                ++i;
                continue;
            }
            Compound c;
            while (i < group.size() &&
                   !std::isspace(static_cast<unsigned char>(group[i])) &&
                   group[i] != '>') {
                if (group[i] == '#' || group[i] == '.') {
                    const char kind = group[i++];
                    const std::size_t start = i;
                    while (i < group.size() && is_ident_char(group[i])) ++i;
                    const std::string v = group.substr(start, i - start);
                    if (v.empty()) {
                        if (error) *error = "empty id/class in selector";
                        return false;
                    }
                    if (kind == '#') c.id = v;
                    else c.classes.push_back(v);
                } else if (group[i] == '[') {
                    const std::size_t e = group.find(']', i);
                    if (e == std::string::npos) {
                        if (error) *error = "unclosed [attr] in selector";
                        return false;
                    }
                    std::string inner = trim(group.substr(i + 1, e - i - 1));
                    i = e + 1;
                    std::string name = inner;
                    std::string value;
                    const std::size_t eq = inner.find('=');
                    if (eq != std::string::npos) {
                        name = trim(inner.substr(0, eq));
                        value = trim(inner.substr(eq + 1));
                        if (value.size() >= 2 &&
                            (value.front() == '"' || value.front() == '\'')) {
                            value = value.substr(1, value.size() - 2);
                        }
                    }
                    if (name.empty()) {
                        if (error) *error = "empty attribute name in selector";
                        return false;
                    }
                    c.attrs.emplace_back(lower_ascii(name), value);
                } else {
                    const std::size_t start = i;
                    while (i < group.size() &&
                           !std::isspace(static_cast<unsigned char>(group[i])) &&
                           group[i] != '>' && group[i] != '.' && group[i] != '#' &&
                           group[i] != '[') {
                        ++i;
                    }
                    c.tag = lower_ascii(group.substr(start, i - start));
                }
            }
            Part p;
            p.compound = std::move(c);
            p.combinator = parts.empty() ? 0 : pending;
            parts.push_back(std::move(p));
            pending = ' ';
        }
        if (parts.empty()) {
            if (error) *error = "empty selector";
            return false;
        }
        sel.groups_.push_back(std::move(parts));
    }

    if (out) *out = std::move(sel);
    return true;
}

bool CssSelector::matches(const DomNode& node) const {
    for (const auto& group : groups_) {
        if (group.empty()) continue;
        std::size_t i = group.size() - 1;
        const Compound& last = group[i].compound;
        if (!match_compound(node, last.tag, last.id, last.classes, last.attrs)) {
            continue;
        }
        const DomNode* cur = &node;
        bool ok = true;
        while (i > 0) {
            const char comb = group[i].combinator;
            --i;
            const Compound& want = group[i].compound;
            if (comb == '>') {
                cur = cur->parent;
                if (!cur || !match_compound(*cur, want.tag, want.id, want.classes,
                                            want.attrs)) {
                    ok = false;
                    break;
                }
            } else {
                const DomNode* p = cur->parent;
                while (p && !match_compound(*p, want.tag, want.id, want.classes,
                                            want.attrs)) {
                    p = p->parent;
                }
                if (!p) {
                    ok = false;
                    break;
                }
                cur = p;
            }
        }
        if (ok) return true;
    }
    return false;
}

const DomNode* dom_find_first(const DomNode& root, const CssSelector& sel) {
    if (sel.matches(root)) return &root;
    for (const auto& c : root.children) {
        const DomNode* r = dom_find_first(*c, sel);
        if (r) return r;
    }
    return nullptr;
}

namespace {

void find_all_impl(const DomNode& root, const CssSelector& sel,
                   std::vector<const DomNode*>* out) {
    if (sel.matches(root)) out->push_back(&root);
    for (const auto& c : root.children) find_all_impl(*c, sel, out);
}

} // namespace

std::vector<const DomNode*> dom_find_all(const DomNode& root,
                                        const CssSelector& sel) {
    std::vector<const DomNode*> out;
    find_all_impl(root, sel, &out);
    return out;
}

} // namespace news_rewriter
