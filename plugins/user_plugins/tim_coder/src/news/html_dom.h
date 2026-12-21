#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace news_rewriter {

// Лёгкое DOM-дерево для селекторного извлечения (без внешних зависимостей).
struct DomNode {
    std::string tag;  // нижний регистр; пусто у синтетического корня
    std::map<std::string, std::string> attrs;
    std::string text;  // прямой текст узла (сущности раскодированы)
    std::vector<std::unique_ptr<DomNode>> children;
    DomNode* parent = nullptr;

    // Значение атрибута или пустая строка.
    const std::string& attr(const std::string& name) const;
    bool has_class(const std::string& name) const;
};

// Разбор HTML. Терпимый к мусору: незакрытые/неизвестные теги не роняют.
struct DomDocument {
    std::unique_ptr<DomNode> root;  // синтетический корень
    static DomDocument parse(const std::string& html);
};

// Нормализация текста: схлопнуть пробелы, обрезать строки, убрать пустые.
std::string normalize_text(const std::string& text);

// Блочный ли тег (для разделения текста переносами).
bool dom_is_block_tag(const std::string& tag);

// Полный текст поддерева (нормализованный, с переносами на блоках).
std::string dom_text(const DomNode& node);
std::size_t dom_text_length(const DomNode& node);

// Подмножество CSS: tag, #id, .class, [attr], [attr=value], потомок (пробел),
// ребёнок (>), группа через запятую.
class CssSelector {
public:
    static bool parse(const std::string& text, CssSelector* out,
                      std::string* error = nullptr);
    bool matches(const DomNode& node) const;
    bool empty() const { return groups_.empty(); }
    const std::string& text() const { return text_; }

private:
    struct Compound {
        std::string tag;
        std::string id;
        std::vector<std::string> classes;
        // value пустой = проверяется только наличие атрибута.
        std::vector<std::pair<std::string, std::string>> attrs;
    };
    struct Part {
        Compound compound;
        char combinator = 0;  // 0 = первый, ' ' = потомок, '>' = ребёнок
    };
    std::vector<std::vector<Part>> groups_;
    std::string text_;
};

// Обходы в document order.
const DomNode* dom_find_first(const DomNode& root, const CssSelector& sel);
std::vector<const DomNode*> dom_find_all(const DomNode& root,
                                        const CssSelector& sel);

} // namespace news_rewriter
