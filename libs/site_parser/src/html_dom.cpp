#include "html_dom.h"

#include <cctype>
#include <cstdlib>
#include <unordered_map>

namespace site_parser {
namespace detail {

const std::string* Node::attr(const std::string& name) const {
    for (const auto& kv : attrs) {
        if (kv.first == name) return &kv.second;
    }
    return nullptr;
}

namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool starts_with_ci(const std::string& s, std::size_t pos, const std::string& what) {
    if (pos + what.size() > s.size()) return false;
    for (std::size_t i = 0; i < what.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[pos + i])) !=
            std::tolower(static_cast<unsigned char>(what[i]))) return false;
    }
    return true;
}

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

// Читает имя тега/атрибута.
std::string read_name(const std::string& s, std::size_t& i) {
    const std::size_t start = i;
    while (i < s.size()) {
        const char c = s[i];
        if (is_space(c) || c == '>' || c == '/' || c == '=') break;
        ++i;
    }
    return s.substr(start, i - start);
}

struct OpenTag {
    std::string name;
    std::vector<std::pair<std::string, std::string>> attrs;
    bool self_closing = false;
    std::size_t end = 0;  // позиция после '>'
};

// Разбирает открывающий тег начиная с '<'. false — если '>' не найден.
bool parse_open_tag(const std::string& html, std::size_t start, OpenTag& out) {
    std::size_t i = start + 1;
    out.name = lower_ascii(read_name(html, i));
    while (i < html.size()) {
        while (i < html.size() && is_space(html[i])) ++i;
        if (i >= html.size()) return false;
        if (html[i] == '>') {
            out.end = i + 1;
            return true;
        }
        if (html[i] == '/') {
            // Самозакрывающийся тег: <br/> / <img ... />
            if (i + 1 < html.size() && html[i + 1] == '>') {
                out.self_closing = true;
                out.end = i + 2;
                return true;
            }
            ++i;
            continue;
        }
        std::string name = lower_ascii(read_name(html, i));
        if (name.empty()) {
            // Неожиданный символ — пропускаем, чтобы не зациклиться.
            ++i;
            continue;
        }
        while (i < html.size() && is_space(html[i])) ++i;
        std::string value;
        if (i < html.size() && html[i] == '=') {
            ++i;
            while (i < html.size() && is_space(html[i])) ++i;
            if (i < html.size() && (html[i] == '"' || html[i] == '\'')) {
                const char quote = html[i++];
                const std::size_t vstart = i;
                while (i < html.size() && html[i] != quote) ++i;
                value = html.substr(vstart, i - vstart);
                if (i < html.size()) ++i;  // закрывающая кавычка
            } else {
                const std::size_t vstart = i;
                while (i < html.size() && !is_space(html[i]) && html[i] != '>') ++i;
                value = html.substr(vstart, i - vstart);
            }
        }
        out.attrs.emplace_back(std::move(name), decode_entities(value));
    }
    return false;
}

const std::unordered_map<std::string, std::string>& named_entities() {
    static const std::unordered_map<std::string, std::string> m = {
        {"amp", "&"},   {"lt", "<"},    {"gt", ">"},     {"quot", "\""},
        {"apos", "'"},  {"nbsp", " "},  {"copy", "\xC2\xA9"},
        {"reg", "\xC2\xAE"}, {"hellip", "\xE2\x80\xA6"},
        {"mdash", "\xE2\x80\x94"}, {"ndash", "\xE2\x80\x93"},
        {"laquo", "\xC2\xAB"}, {"raquo", "\xC2\xBB"},
        {"lsquo", "\xE2\x80\x98"}, {"rsquo", "\xE2\x80\x99"},
        {"ldquo", "\xE2\x80\x9C"}, {"rdquo", "\xE2\x80\x9D"},
        {"middot", "\xC2\xB7"}, {"bull", "\xE2\x80\xA2"},
        {"euro", "\xE2\x82\xAC"}, {"pound", "\xC2\xA3"},
        {"yen", "\xC2\xA5"}, {"times", "\xC3\x97"},
        {"deg", "\xC2\xB0"}, {"plusmn", "\xC2\xB1"},
    };
    return m;
}

} // namespace

std::string decode_entities(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out.push_back(s[i]);
            continue;
        }
        const std::size_t semi = s.find(';', i + 1);
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back('&');
            continue;
        }
        const std::string ent = s.substr(i + 1, semi - i - 1);
        if (!ent.empty() && ent[0] == '#') {
            unsigned long cp = 0;
            char* endp = nullptr;
            if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')) {
                cp = std::strtoul(ent.c_str() + 2, &endp, 16);
            } else {
                cp = std::strtoul(ent.c_str() + 1, &endp, 10);
            }
            if (endp && *endp == '\0' && cp > 0) {
                // UTF-8 кодирование кодовой точки.
                if (cp <= 0x7F) {
                    out.push_back(static_cast<char>(cp));
                } else if (cp <= 0x7FF) {
                    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else if (cp <= 0xFFFF) {
                    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else if (cp <= 0x10FFFF) {
                    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                i = semi;
                continue;
            }
            out.push_back('&');
            continue;
        }
        auto it = named_entities().find(ent);
        if (it != named_entities().end()) {
            out += it->second;
            i = semi;
        } else {
            out.push_back('&');
        }
    }
    return out;
}

std::string collapse_whitespace(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool pending_space = false;
    for (unsigned char c : s) {
        if (is_space(static_cast<char>(c))) {
            if (!out.empty()) pending_space = true;
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

Node parse_document(const std::string& html) {
    Node root;
    root.tag = "#document";

    std::vector<Node*> stack;
    stack.push_back(&root);

    // Теги, которые неявно закрывают открытый <p>.
    auto is_block = [](const std::string& t) {
        return t == "address" || t == "article" || t == "aside" ||
               t == "blockquote" || t == "div" || t == "dl" ||
               t == "fieldset" || t == "footer" || t == "form" ||
               t == "h1" || t == "h2" || t == "h3" || t == "h4" ||
               t == "h5" || t == "h6" || t == "header" || t == "hr" ||
               t == "main" || t == "nav" || t == "ol" || t == "p" ||
               t == "pre" || t == "section" || t == "table" || t == "ul";
    };
    auto pop_until = [&](const std::string& tag) {
        for (std::size_t k = stack.size(); k > 1; --k) {
            if (stack[k - 1]->tag == tag) {
                stack.resize(k - 1);
                return;
            }
        }
    };

    std::size_t i = 0;
    while (i < html.size()) {
        if (html[i] != '<') {
            const std::size_t lt = html.find('<', i);
            const std::string chunk = html.substr(
                i, lt == std::string::npos ? std::string::npos : lt - i);
            if (!chunk.empty()) stack.back()->text += decode_entities(chunk);
            i = (lt == std::string::npos) ? html.size() : lt;
            continue;
        }

        // Комментарии и <!DOCTYPE ...>.
        if (starts_with_ci(html, i, "<!--")) {
            const std::size_t end = html.find("-->", i + 4);
            i = (end == std::string::npos) ? html.size() : end + 3;
            continue;
        }
        if (i + 1 < html.size() && (html[i + 1] == '!' || html[i + 1] == '?')) {
            const std::size_t end = html.find('>', i + 2);
            i = (end == std::string::npos) ? html.size() : end + 1;
            continue;
        }

        if (i + 1 < html.size() && html[i + 1] == '/') {
            std::size_t j = i + 2;
            const std::string tag = lower_ascii(read_name(html, j));
            const std::size_t end = html.find('>', j);
            i = (end == std::string::npos) ? html.size() : end + 1;
            if (!tag.empty()) pop_until(tag);
            continue;
        }

        OpenTag ot;
        if (!parse_open_tag(html, i, ot)) {
            // Незакрытый '<' — это просто текст.
            stack.back()->text.push_back('<');
            ++i;
            continue;
        }
        i = ot.end;

        // Неявные закрытия.
        if (!stack.empty()) {
            const std::string& top = stack.back()->tag;
            if (top == "p" && is_block(ot.name)) stack.pop_back();
            else if (top == "li" && ot.name == "li") stack.pop_back();
            else if ((top == "td" || top == "th") &&
                     (ot.name == "td" || ot.name == "th" || ot.name == "tr"))
                stack.pop_back();
            else if (top == "tr" && ot.name == "tr") stack.pop_back();
        }

        auto node = std::make_unique<Node>();
        node->tag = ot.name;
        node->attrs = std::move(ot.attrs);
        Node* raw = node.get();
        stack.back()->children.push_back(std::move(node));

        if (is_void_tag(ot.name) || ot.self_closing) continue;

        if (is_raw_text_tag(ot.name)) {
            // Внутри script/style/title/textarea '<' — не тег. Ищем закрывающий.
            const std::string close = "</" + ot.name;
            std::size_t p = i;
            while (p < html.size() && !starts_with_ci(html, p, close)) ++p;
            raw->text = html.substr(i, p - i);
            if (p < html.size()) {
                const std::size_t gt = html.find('>', p);
                i = (gt == std::string::npos) ? html.size() : gt + 1;
            } else {
                i = html.size();
            }
            continue;
        }
        stack.push_back(raw);
    }
    return root;
}

} // namespace detail
} // namespace site_parser
