#pragma once

// Внутренний минимальный DOM для site_parser. Не публичный API.
// Достаточно для структуры/содержимого: корректно переживает script/style,
// комментарии и «грязный» HTML; не претендует на полноту HTML5.

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace site_parser {
namespace detail {

struct Node {
    std::string tag;  // в нижнем регистре; "#document" для корня
    std::vector<std::pair<std::string, std::string>> attrs;
    std::string text;  // текст внутри (для script/style/title/textarea — сырой)
    std::vector<std::unique_ptr<Node>> children;

    const std::string* attr(const std::string& name) const;
    bool has_attr(const std::string& name) const { return attr(name) != nullptr; }
};

// Парсит HTML в дерево. Возвращает корневой узел "#document".
Node parse_document(const std::string& html);

// Декодирует HTML-сущности (&amp; &lt; &#123; &nbsp; и частые именованные).
std::string decode_entities(const std::string& s);

// Схлопывает пробелы (включая \n и \t) в одиночные, обрезает края.
std::string collapse_whitespace(const std::string& s);

inline bool is_void_tag(const std::string& t) {
    return t == "area" || t == "base" || t == "br" || t == "col" ||
           t == "embed" || t == "hr" || t == "img" || t == "input" ||
           t == "link" || t == "meta" || t == "param" || t == "source" ||
           t == "track" || t == "wbr";
}

inline bool is_raw_text_tag(const std::string& t) {
    return t == "script" || t == "style" || t == "textarea" || t == "title";
}

} // namespace detail
} // namespace site_parser
