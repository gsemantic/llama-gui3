#include "ast_parser.h"
#include <fstream>
#include <sstream>
#include <iostream>
#include <algorithm>
#include <cctype>
#include <set>
#include <unordered_map>
#include <cstring>
#include <climits>
#include <functional>

// Include tree-sitter API only in implementation
#include <tree_sitter/api.h>

// Tree-sitter language extern declarations.
// Базовые языки (c/cpp/python/rust) всегда линкуются из deps/tree-sitter-*-src.
// Web-языки (php/js/css/html) объявлены слабо: если грамматика не собрана
// (нет исходников в deps/tree-sitter-<lang>-src), символ равен nullptr и язык
// просто не регистрируется — RAG для него использует text-fallback. Позже
// достаточно положить исходники грамматики в deps/, пересобрать, и AST-чанкинг
// включится автоматически (см. CMakeLists.txt, TS_LANGUAGES).
extern "C" {
    const TSLanguage *tree_sitter_c(void);
    const TSLanguage *tree_sitter_cpp(void);
    const TSLanguage *tree_sitter_python(void);
    const TSLanguage *tree_sitter_rust(void);

    // Web/WordPress stack — weak, могут отсутствовать в рантайме.
    const TSLanguage *tree_sitter_php(void)      __attribute__((weak));
    const TSLanguage *tree_sitter_javascript(void) __attribute__((weak));
    const TSLanguage *tree_sitter_css(void)      __attribute__((weak));
    const TSLanguage *tree_sitter_html(void)     __attribute__((weak));
}

namespace llama_gui {
namespace core {

// Language to tree-sitter grammar mapping (лениво, с фильтрацией null-символов).
static const std::unordered_map<std::string, const TSLanguage* (*)()>& grammars() {
    static std::unordered_map<std::string, const TSLanguage* (*)()> m;
    static bool inited = false;
    if (!inited) {
        inited = true;
        auto add = [&](const char* name, const TSLanguage* (*fn)(void)) {
            if (fn) m[name] = fn;
        };
        add("c", tree_sitter_c);
        add("cpp", tree_sitter_cpp);
        add("python", tree_sitter_python);
        add("rust", tree_sitter_rust);
        add("php", tree_sitter_php);
        add("javascript", tree_sitter_javascript);
        add("css", tree_sitter_css);
        add("html", tree_sitter_html);
    }
    return m;
}

// Node type names for code elements (only top-level definitions with bodies)
static const std::vector<std::string> function_types = {
    "function_definition",   // C/C++/Python: has body
    "function_item",         // Rust: has body
    "method_definition",     // Python: has body
    "method_declaration"     // C++: can be declaration only
};

static const std::vector<std::string> class_types = {
    "class_definition", "class_specifier", "class_declaration",
    "struct_specifier", "struct_declaration",
    "interface_declaration", "impl_item", "trait_item"
};

static const std::vector<std::string> namespace_types = {
    "namespace_definition", "namespace_declaration",
    "mod_item"
};

static const std::vector<std::string> enum_types = {
    "enum_declaration", "enum_definition", "enum_specifier"
};

static const std::vector<std::string> typedef_types = {
    "type_definition", "type_alias", "typedef_declaration",
    "alias_declaration"
};

static const std::vector<std::string> macro_types = {
    "macro_definition", "macro_declaration"
};

// Node types to SKIP (noise, not useful as separate chunks)
static const std::vector<std::string> skip_types = {
    "storage_class_specifier",   // static, extern, inline, etc.
    "function_declarator",       // function signature without body
    "parameter_list",            // (param1, param2)
    "parameter_declaration",     // int x
    "compound_statement",        // { ... }
    "expression_statement",      // single expression
    "return_statement",          // return expr
    "break_statement",           // break
    "continue_statement",        // continue
    "comment",                   // comments
    "type_identifier",           // type names
    "field_identifier",          // field names
    "number_literal",            // numbers
    "string_literal",            // strings
    "true", "false", "null", "nullptr", "this", "self"
};

static bool is_skip_type(const std::string& node_type) {
    for (const auto& t : skip_types) {
        if (node_type == t) return true;
    }
    return false;
}

static bool is_code_node(const std::string& node_type) {
    // Skip noise types
    if (is_skip_type(node_type)) return false;

    for (const auto& t : function_types) {
        if (node_type.find(t) != std::string::npos) return true;
    }
    for (const auto& t : class_types) {
        if (node_type.find(t) != std::string::npos) return true;
    }
    for (const auto& t : namespace_types) {
        if (node_type.find(t) != std::string::npos) return true;
    }
    for (const auto& t : enum_types) {
        if (node_type.find(t) != std::string::npos) return true;
    }
    for (const auto& t : typedef_types) {
        if (node_type.find(t) != std::string::npos) return true;
    }
    for (const auto& t : macro_types) {
        if (node_type.find(t) != std::string::npos) return true;
    }
    // Python decorated definitions
    if (node_type == "decorated_definition") return true;

    /* R0.4: HTML и CSS. У этих грамматик нет функций и классов, зато
     * есть элементы и правила — и без этой ветки AST для них возвращал
     * пустой список, а `parse_code` молча уходил в эвристику (для CSS —
     * в цикл по `class`/`def`, то есть в мусор).
     *
     * `element` через find() покрывает и `script_element`, и
     * `style_element` — это всё элементы, и все должны попасть в чанки.
     * `text` сюда НЕ попадает: содержимое элемента уже лежит в его
     * `content` (см. get_node_source), отдельный чанк из текста дублировал
     * бы его. */
    if (node_type == "element") return true;
    if (node_type == "script_element" || node_type == "style_element") return true;

    if (node_type == "rule_set") return true;
    if (node_type == "media_statement" || node_type == "supports_statement") return true;
    if (node_type == "keyframes_statement") return true;

    return false;
}

struct AstParser::Impl {
    TSParser* parser = nullptr;

    Impl() {
        parser = ts_parser_new();
    }

    ~Impl() {
        if (parser) {
            ts_parser_delete(parser);
        }
    }
};

AstParser::AstParser() : impl_(std::make_unique<Impl>()) {}
AstParser::~AstParser() = default;

bool AstParser::is_available(const std::string& language) {
    return grammars().find(language) != grammars().end();
}

std::vector<std::string> AstParser::supported_languages() {
    std::vector<std::string> langs;
    for (const auto& [lang, _] : grammars()) {
        langs.push_back(lang);
    }
    return langs;
}

AstNode AstParser::parse_file(const std::string& file_path, const std::string& language) {
    std::ifstream file(file_path);
    if (!file.is_open()) {
        std::cerr << "[AST] Could not open file: " << file_path << std::endl;
        return {};
    }

    std::stringstream buffer;
    buffer << file.rdbuf();
    return parse_source(buffer.str(), language);
}

// Helper functions for AST extraction
static std::string get_node_source(TSNode node, const std::string& source) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (start < source.length() && end <= source.length()) {
        return source.substr(start, end - start);
    }
    return "";
}

static std::string get_node_name(TSNode node, const std::string& source) {
    const char* node_type = ts_node_type(node);
    std::string node_type_str(node_type);

    /* R0.4: HTML/CSS. У этих грамматик нет поля `name`, поэтому
     * стандартные ветки ниже не срабатывают и чанк получал пустой
     * symbol_name — то есть в индексе RAG был кусок разметки без имени,
     * по которому нельзя ни искать, ни ссылаться.
     *
     * HTML: element → start_tag → tag_name (само имя тега, без < >). */
    if (node_type_str == "element") {
        const uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode child = ts_node_child(node, i);
            if (strcmp(ts_node_type(child), "start_tag") != 0) continue;
            const uint32_t m = ts_node_child_count(child);
            for (uint32_t j = 0; j < m; ++j) {
                TSNode tag = ts_node_child(child, j);
                if (strcmp(ts_node_type(tag), "tag_name") == 0) {
                    return get_node_source(tag, source);
                }
            }
        }
        return "";
    }

    /* CSS: rule_set → первый ребёнок-селектор ("body", ".card",
     * "#id"). selectors — контейнер, его содержимое и есть селектор. */
    if (node_type_str == "rule_set" || node_type_str == "media_statement" ||
        node_type_str == "supports_statement") {
        const uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode child = ts_node_child(node, i);
            const char* ct = ts_node_type(child);
            /* У at-правил первый ребёнок — at-keyword/запрос, у rule_set —
             * selectors. Берём первый непустой нетривиальный узел. */
            if (strcmp(ct, "block") == 0) continue;
            if (ts_node_child_count(child) == 0 && strcmp(ct, "{") == 0) continue;
            std::string text = get_node_source(child, source);
            if (!text.empty()) return text;
        }
        return "";
    }

    if (node_type_str == "keyframes_statement") {
        const uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode child = ts_node_child(node, i);
            if (strcmp(ts_node_type(child), "keyframes_name") == 0) {
                return get_node_source(child, source);
            }
        }
        return "";
    }

    // Try to find a "name" child node
    TSNode name_node = ts_node_child_by_field_name(node, "name", 4);
    if (!ts_node_is_null(name_node)) {
        return get_node_source(name_node, source);
    }

    // For function_definition, look inside function_declarator for identifier
    if (node_type_str.find("function_definition") != std::string::npos) {
        uint32_t child_count = ts_node_child_count(node);
        for (uint32_t i = 0; i < child_count; ++i) {
            TSNode child = ts_node_child(node, i);
            const char* child_type = ts_node_type(child);
            std::string child_type_str(child_type);
            if (child_type_str == "function_declarator") {
                uint32_t sub_count = ts_node_child_count(child);
                for (uint32_t j = 0; j < sub_count; ++j) {
                    TSNode sub = ts_node_child(child, j);
                    const char* sub_type = ts_node_type(sub);
                    std::string sub_type_str(sub_type);
                    if (sub_type_str == "identifier" || sub_type_str == "field_identifier") {
                        return get_node_source(sub, source);
                    }
                }
            }
        }
    }

    // For function/method declarators, try to find the identifier
    if (node_type_str.find("function") != std::string::npos ||
        node_type_str.find("method") != std::string::npos ||
        node_type_str.find("impl_item") != std::string::npos) {
        uint32_t child_count = ts_node_child_count(node);
        for (uint32_t i = 0; i < child_count; ++i) {
            TSNode child = ts_node_child(node, i);
            const char* child_type = ts_node_type(child);
            std::string child_type_str(child_type);
            if (child_type_str == "identifier" || child_type_str == "field_identifier" ||
                child_type_str == "type_identifier") {
                return get_node_source(child, source);
            }
        }
    }

    // For enum/typedef, try to find type name
    for (const auto& et : enum_types) {
        if (node_type_str.find(et) != std::string::npos) {
            TSNode name = ts_node_child_by_field_name(node, "name", 4);
            if (!ts_node_is_null(name)) {
                return get_node_source(name, source);
            }
            // Try type_identifier child
            uint32_t child_count = ts_node_child_count(node);
            for (uint32_t i = 0; i < child_count; ++i) {
                TSNode child = ts_node_child(node, i);
                const char* child_type = ts_node_type(child);
                if (strcmp(child_type, "type_identifier") == 0) {
                    return get_node_source(child, source);
                }
            }
        }
    }

    return "";
}

static std::string get_parent_name(TSNode node, const std::string& source) {
    TSNode current = ts_node_parent(node);
    while (!ts_node_is_null(current)) {
        const char* parent_type = ts_node_type(current);
        std::string parent_type_str(parent_type);

        /* R0.4: HTML/CSS. Родитель для элемента — имя охватывающего
         * элемента ( `<div>` для `<p>` ), для CSS-правила — селектор
         * охватывающего at-правила ( @media для .a ). Без этого
         * `parent_symbol` в чанке пустой, и вложенный элемент в индексе
         * выглядит как самостоятельный — то есть теряется ровно та
         * структура, ради которой AST и нужен. */
        if (parent_type_str == "element" || parent_type_str == "script_element" ||
            parent_type_str == "style_element") {
            std::string name = get_node_name(current, source);
            if (!name.empty()) return name;
        }
        if (parent_type_str == "rule_set" || parent_type_str == "media_statement" ||
            parent_type_str == "supports_statement" || parent_type_str == "keyframes_statement") {
            std::string name = get_node_name(current, source);
            if (!name.empty()) return name;
        }

        for (const auto& ct : class_types) {
            if (parent_type_str.find(ct) != std::string::npos) {
                return get_node_name(current, source);
            }
        }
        for (const auto& nt : namespace_types) {
            if (parent_type_str.find(nt) != std::string::npos) {
                std::string ns_name = get_node_name(current, source);
                if (!ns_name.empty()) return ns_name;
            }
        }
        current = ts_node_parent(current);
    }
    return "";
}

// --- Ссылки файла (call/include) ---
//
// Собираются в том же обходе дерева, что и символы: второй проход стоил бы
// повторного разбора ради того же TSNode. Словарь маленький и закрытый:
// call (имя вызываемого) и include (#include путь). Импорты не дублируются:
// их для графа файлов и так достаёт текстовый сканер плагина.
static const size_t kMaxAstRefs = 200;

static bool is_call_like(const std::string& t) {
    // call_expression (C/C++/Rust/JS), call (Python), function_call_expression
    // и member_call_expression (PHP), method_invocation (Java)...
    return t.find("call") != std::string::npos ||
           t == "method_invocation" || t == "macro_invocation" ||
           t == "invocation_expression";
}

// Последний компонент имени: a::b / a.b / a->b -> b.
static std::string last_ident_component(const std::string& text) {
    size_t end = text.size();
    while (end > 0 && std::isspace((unsigned char)text[end - 1])) --end;
    size_t start = end;
    while (start > 0) {
        const char c = text[start - 1];
        if (std::isalnum((unsigned char)c) || c == '_') --start;
        else break;
    }
    return text.substr(start, end - start);
}

// Имя типа из текста: foo<int>() -> foo, ns::Base -> Base, obj.method -> method.
static std::string type_ref_name(const std::string& text) {
    std::string t = text;
    // Шаблонные аргументы, скобки и индекс: имя до них.
    const size_t cut = t.find_first_of("<([");
    if (cut != std::string::npos) t.resize(cut);
    return last_ident_component(t);
}

// Короткое имя цели вызова: a::b::foo<int>() -> foo, obj.method -> method.
static std::string call_ref_name(TSNode node, const std::string& source) {
    TSNode target = ts_node_child_by_field_name(node, "function", 8);
    if (ts_node_is_null(target))
        target = ts_node_child_by_field_name(node, "name", 4);
    if (ts_node_is_null(target))
        target = ts_node_child_by_field_name(node, "macro", 5);
    if (ts_node_is_null(target)) {
        const uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode ch = ts_node_child(node, i);
            const std::string ct(ts_node_type(ch));
            if (ct == "identifier" || ct == "field_identifier" ||
                ct == "attribute" || ct == "scoped_identifier" ||
                ct == "qualified_identifier") {
                target = ch;
                break;
            }
        }
    }
    if (ts_node_is_null(target)) return "";
    return type_ref_name(get_node_source(target, source));
}

static void add_ast_ref(std::vector<AstRef>& refs, std::set<std::string>& seen,
                        const char* kind, const std::string& name, int line) {
    if (name.empty() || line <= 0 || refs.size() >= kMaxAstRefs) return;
    const std::string key = std::string(kind) + "\x1f" + name + "\x1f" +
                            std::to_string(line);
    if (!seen.insert(key).second) return;
    refs.push_back({kind, name, line});
}

// Наследование: C++ base_class_clause и Python superclasses.
// kind=inherit отвечает на «кто наследует этот класс» через impact.
static void collect_inherit_refs(TSNode node, const std::string& source,
                                 std::vector<AstRef>& refs,
                                 std::set<std::string>& seen) {
    const std::string t(ts_node_type(node));
    auto add = [&](TSNode n) {
        add_ast_ref(refs, seen, "inherit", type_ref_name(get_node_source(n, source)),
                    static_cast<int>(ts_node_start_point(n).row) + 1);
    };
    if (t == "base_class_clause") {
        // C++: : public ns::Base, virtual Other<T> ...
        const uint32_t n = ts_node_child_count(node);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode ch = ts_node_child(node, i);
            if (!ts_node_is_named(ch)) continue;
            const std::string ct(ts_node_type(ch));
            if (ct == "access_specifier" || ct == "virtual" ||
                ct == "attribute_declaration")
                continue;
            add(ch);
        }
        return;
    }
    if (t == "class_definition") {
        // Python: class Child(Base, mixin.Mixin, metaclass=Meta).
        TSNode sup = ts_node_child_by_field_name(node, "superclasses", 12);
        if (ts_node_is_null(sup)) return;
        const uint32_t n = ts_node_child_count(sup);
        for (uint32_t i = 0; i < n; ++i) {
            TSNode ch = ts_node_child(sup, i);
            if (!ts_node_is_named(ch)) continue;
            const std::string ct(ts_node_type(ch));
            // metaclass= и распаковка — не базовые классы.
            if (ct == "keyword_argument" || ct == "list_splat" ||
                ct == "dictionary_splat" || ct == "comment")
                continue;
            add(ch);
        }
    }
}

static void collect_ast_refs(TSNode node, const std::string& source,
                             std::vector<AstRef>& refs,
                             std::set<std::string>& seen) {
    const std::string t(ts_node_type(node));
    const int line = static_cast<int>(ts_node_start_point(node).row) + 1;
    if (is_call_like(t)) {
        add_ast_ref(refs, seen, "call", call_ref_name(node, source), line);
    } else if (t == "preproc_include") {
        TSNode path = ts_node_child_by_field_name(node, "path", 4);
        if (!ts_node_is_null(path)) {
            std::string text = get_node_source(path, source);
            if (!text.empty() && (text.front() == '"' || text.front() == '<'))
                text.erase(0, 1);
            if (!text.empty() && (text.back() == '"' || text.back() == '>'))
                text.pop_back();
            add_ast_ref(refs, seen, "include", text, line);
        }
    }
    collect_inherit_refs(node, source, refs, seen);
}

static void extract_nodes_recursive(TSNode node, AstNode& parent, const std::string& source,
                                    std::vector<AstRef>& refs, std::set<std::string>& seen,
                                    int depth = 0) {
    if (depth > 50) return;

    uint32_t child_count = ts_node_child_count(node);
    const char* node_type_cstr = ts_node_type(node);
    std::string node_type(node_type_cstr);

    collect_ast_refs(node, source, refs, seen);

    if (is_code_node(node_type)) {
        AstNode ast_node;
        ast_node.type = node_type;
        ast_node.name = get_node_name(node, source);
        ast_node.parent_name = get_parent_name(node, source);
        ast_node.start_line = static_cast<int>(ts_node_start_point(node).row) + 1;
        ast_node.end_line = static_cast<int>(ts_node_end_point(node).row) + 1;
        ast_node.start_column = static_cast<int>(ts_node_start_point(node).column);
        ast_node.end_column = static_cast<int>(ts_node_end_point(node).column);
        ast_node.content = get_node_source(node, source);

        // For decorated_definition, look for the actual definition inside
        if (node_type == "decorated_definition") {
            for (uint32_t i = 0; i < child_count; ++i) {
                TSNode child = ts_node_child(node, i);
                const char* child_type = ts_node_type(child);
                std::string child_type_str(child_type);
                if (child_type_str.find("definition") != std::string::npos ||
                    child_type_str.find("declaration") != std::string::npos) {
                    ast_node.name = get_node_name(child, source);
                    break;
                }
            }
        }

        for (uint32_t i = 0; i < child_count; ++i) {
            TSNode child = ts_node_child(node, i);
            extract_nodes_recursive(child, ast_node, source, refs, seen, depth + 1);
        }

        parent.children.push_back(std::move(ast_node));
    } else {
        for (uint32_t i = 0; i < child_count; ++i) {
            TSNode child = ts_node_child(node, i);
            extract_nodes_recursive(child, parent, source, refs, seen, depth + 1);
        }
    }
}

AstNode AstParser::parse_source(const std::string& source, const std::string& language,
                                bool collect_refs) {
    AstNode root;
    root.type = "program";
    root.content = source;

    auto it = grammars().find(language);
    if (it == grammars().end()) {
        std::cerr << "[AST] No tree-sitter grammar for language: " << language << std::endl;
        return root;
    }

    /* set_language возвращает false, если язык грамматики несовместим с
     * рантаймом (например, грамматика собрана с LANGUAGE_VERSION 15, а
     * tree-sitter 0.22.6 понимает до 14). Раньше результат не проверялся,
     * и ts_parser_parse_string возвращал nullptr — а вызов
     * ts_tree_root_node(nullptr) в parse_source падал с SIGSEGV.
     * Теперь это внятный отказ и text-fallback у вызывающего. */
    if (!ts_parser_set_language(impl_->parser, it->second())) {
        std::cerr << "[AST] tree-sitter runtime rejected grammar for language: "
                  << language << " (language version mismatch)" << std::endl;
        return root;
    }

    TSTree* tree = ts_parser_parse_string(
        impl_->parser,
        nullptr,
        source.c_str(),
        static_cast<uint32_t>(source.length())
    );

    if (!tree) {
        std::cerr << "[AST] Failed to parse source code" << std::endl;
        return root;
    }

    TSNode ts_root = ts_tree_root_node(tree);
    std::set<std::string> seen;
    std::vector<AstRef> unused_refs;
    std::vector<AstRef>& refs = collect_refs ? root.refs : unused_refs;
    extract_nodes_recursive(ts_root, root, source, refs, seen);
    ts_tree_delete(tree);

    return root;
}

std::vector<AstNode> AstParser::extract_top_level_nodes(const AstNode& root) const {
    return root.children;
}

std::vector<AstNode> AstParser::extract_markup_blocks(const AstNode& root) const {
    std::vector<AstNode> out;

    /* Обёртки, которые не являются смысловыми блоками: содержимое
     * документа живёт внутри них. Список закрытый и совпадает с
     * html-грамматикой; чужой язык сюда не попадёт (метод зовут только
     * для html, см. DocumentParser::parse_code_ast). */
    static const char* kWrappers[] = {"html", "head", "body"};

    /* Рекурсивное разворачивание: `<html>` → `<head>`/`<body>` → их дети.
     * Сравнение по ИМЕНИ, а не по типу: у html-грамматики и `<html>`,
     * и `<h1>` имеют тип "element". */
    std::function<void(const AstNode&)> visit = [&](const AstNode& node) {
        for (const auto& child : node.children) {
            bool is_wrapper = false;
            for (const char* w : kWrappers) {
                if (child.name == w) { is_wrapper = true; break; }
            }
            if (!is_wrapper) {
                out.push_back(child);
                continue;
            }
            if (child.children.empty()) {
                /* Пустая обёртка (<body></body>): сама обёртка полезнее
                 * пустоты — иначе документ исчез бы из индекса. */
                out.push_back(child);
            } else {
                visit(child);
            }
        }
    };
    visit(root);

    /* Совсем пустой документ: лучше один чанк с обёрткой, чем ничего. */
    if (out.empty() && !root.children.empty()) out = root.children;
    return out;
}

AstNode AstParser::extract_preamble(const AstNode& root, const std::string& source, const std::string& language) const {
    AstNode preamble;
    preamble.type = "preamble";
    preamble.name = language + "_imports";

    // Find the line of the first code node
    int first_code_line = INT_MAX;
    for (const auto& child : root.children) {
        if (child.start_line > 0 && child.start_line < first_code_line) {
            first_code_line = child.start_line;
        }
    }

    if (first_code_line == INT_MAX || first_code_line <= 1) {
        return preamble; // Empty preamble
    }

    // Extract everything before the first code node
    std::istringstream iss(source);
    std::string line;
    int line_num = 1;
    std::string preamble_content;

    while (std::getline(iss, line) && line_num < first_code_line) {
        // Skip empty lines at the start
        if (!preamble_content.empty() || !line.empty()) {
            preamble_content += line + "\n";
        }
        line_num++;
    }

    // Trim trailing whitespace
    while (!preamble_content.empty() && (preamble_content.back() == '\n' || preamble_content.back() == '\r')) {
        preamble_content.pop_back();
    }

    preamble.content = preamble_content;
    preamble.start_line = 1;
    preamble.end_line = first_code_line - 1;

    return preamble;
}

// Helper: find balanced block boundaries in source code
static std::pair<int, int> find_block_end(const std::string& content, int start_pos) {
    int brace_count = 0;
    bool in_string = false;
    char string_char = 0;
    bool in_comment = false;
    bool in_line_comment = false;

    for (size_t i = start_pos; i < content.size(); ++i) {
        char c = content[i];
        char prev = (i > 0) ? content[i-1] : 0;

        if (in_line_comment) {
            if (c == '\n') in_line_comment = false;
            continue;
        }
        if (in_comment) {
            if (c == '/' && prev == '*') in_comment = false;
            continue;
        }
        if (in_string) {
            if (c == string_char && prev != '\\') in_string = false;
            continue;
        }

        if (c == '/' && i + 1 < content.size()) {
            if (content[i+1] == '/') { in_line_comment = true; continue; }
            if (content[i+1] == '*') { in_comment = true; i++; continue; }
        }
        if (c == '"' || c == '\'' || c == '`') {
            in_string = true;
            string_char = c;
            continue;
        }

        if (c == '{') brace_count++;
        else if (c == '}') {
            brace_count--;
            if (brace_count == 0) {
                return {static_cast<int>(i), 0};
            }
        }
    }
    return {-1, 0};
}

// Helper: split content by logical code blocks (functions, if/else, loops)
static std::vector<std::pair<int, int>> find_code_blocks(const std::string& content, int start_line) {
    std::vector<std::pair<int, int>> blocks;
    std::istringstream iss(content);
    std::string line;
    int line_num = start_line;
    int block_start = -1;
    int brace_depth = 0;

    while (std::getline(iss, line)) {
        // Track brace depth
        for (char c : line) {
            if (c == '{') brace_depth++;
            else if (c == '}') {
                brace_depth--;
                if (brace_depth == 0 && block_start >= 0) {
                    // End of a top-level block
                    blocks.push_back({block_start, line_num});
                    block_start = -1;
                }
            }
        }

        // Detect start of a new block (function, if, for, while, etc.)
        if (brace_depth == 0) {
            std::string trimmed = line;
            trimmed.erase(0, trimmed.find_first_not_of(" \t"));
            
            bool is_block_start = false;
            // Check for common block starters
            if (trimmed.find("if ") == 0 || trimmed.find("if(") == 0 ||
                trimmed.find("else") == 0 ||
                trimmed.find("for ") == 0 || trimmed.find("for(") == 0 ||
                trimmed.find("while ") == 0 || trimmed.find("while(") == 0 ||
                trimmed.find("switch ") == 0 || trimmed.find("switch(") == 0 ||
                trimmed.find("try") == 0 || trimmed.find("catch") == 0 ||
                trimmed.find("do ") == 0 || trimmed.find("do{") == 0 ||
                (trimmed.find('{') != std::string::npos && brace_depth == 1)) {
                is_block_start = true;
            }

            // Also check for function-like patterns (type name(...) {)
            if (!is_block_start && trimmed.find('{') != std::string::npos) {
                size_t paren = trimmed.find('(');
                if (paren != std::string::npos && paren < trimmed.find('{')) {
                    is_block_start = true;
                }
            }

            if (is_block_start && block_start < 0) {
                block_start = line_num;
            }
        }

        line_num++;
    }

    // Handle unterminated block
    if (block_start >= 0) {
        blocks.push_back({block_start, line_num - 1});
    }

    return blocks;
}

std::vector<AstNode> AstParser::split_large_node(const AstNode& node, int max_tokens, int max_depth) const {
    std::vector<AstNode> result;

    int node_tokens = node.estimate_tokens();
    if (node_tokens <= max_tokens || max_depth <= 0) {
        result.push_back(node);
        return result;
    }

    if (!node.children.empty()) {
        // First try to recursively split each child
        bool any_child_split = false;
        for (const auto& child : node.children) {
            auto child_chunks = split_large_node(child, max_tokens, max_depth - 1);
            if (child_chunks.size() > 1) any_child_split = true;
            for (auto& chunk : child_chunks) {
                if (chunk.parent_name.empty()) {
                    chunk.parent_name = node.name;
                }
                result.push_back(std::move(chunk));
            }
        }

        // If any child was split, we're done
        if (any_child_split) {
            return result;
        }

        // If all children fit in one chunk, group them
        if (result.size() == 1 && result[0].estimate_tokens() <= max_tokens) {
            return result;
        }

        // Otherwise, group children into chunks by token budget
        result.clear();
        AstNode current_chunk;
        current_chunk.type = node.type + "_part";
        current_chunk.parent_name = node.name;
        current_chunk.start_line = node.start_line;

        for (const auto& child : node.children) {
            int child_tokens = child.estimate_tokens();
            int current_tokens = current_chunk.estimate_tokens();

            if (current_tokens + child_tokens > max_tokens && !current_chunk.content.empty()) {
                current_chunk.end_line = child.start_line - 1;
                result.push_back(std::move(current_chunk));
                current_chunk = AstNode();
                current_chunk.type = node.type + "_part";
                current_chunk.parent_name = node.name;
                current_chunk.start_line = child.start_line;
            }

            current_chunk.children.push_back(child);
            current_chunk.content += child.content + "\n";
            current_chunk.name = node.name;
        }

        if (!current_chunk.content.empty()) {
            current_chunk.end_line = node.end_line;
            result.push_back(std::move(current_chunk));
        }

        // Recursively split any resulting chunks that are still too large
        std::vector<AstNode> final_result;
        for (auto& chunk : result) {
            if (chunk.estimate_tokens() > max_tokens) {
                auto sub_chunks = split_large_node(chunk, max_tokens, max_depth - 1);
                final_result.insert(final_result.end(), sub_chunks.begin(), sub_chunks.end());
            } else {
                final_result.push_back(std::move(chunk));
            }
        }
        return final_result;

    } else {
        // No children - try to split by logical code blocks first
        auto blocks = find_code_blocks(node.content, node.start_line);
        
        if (blocks.size() > 1) {
            // Split by detected blocks
            std::istringstream iss(node.content);
            std::string line;
            std::string all_content = node.content;
            int line_num = node.start_line;

            for (const auto& [block_start, block_end] : blocks) {
                std::string block_content;
                int current_line = node.start_line;
                std::istringstream line_iss(all_content);

                while (std::getline(line_iss, line)) {
                    if (current_line >= block_start && current_line <= block_end) {
                        block_content += line + "\n";
                    }
                    current_line++;
                    if (current_line > block_end) break;
                }

                if (!block_content.empty()) {
                    // Trim trailing newlines
                    while (!block_content.empty() && block_content.back() == '\n') {
                        block_content.pop_back();
                    }

                    AstNode chunk;
                    chunk.type = node.type + "_block";
                    chunk.name = node.name;
                    chunk.parent_name = node.parent_name;
                    chunk.start_line = block_start;
                    chunk.end_line = block_end;
                    chunk.content = block_content;

                    // Recursively split if still too large
                    if (chunk.estimate_tokens() > max_tokens) {
                        auto sub_chunks = split_large_node(chunk, max_tokens, max_depth - 1);
                        result.insert(result.end(), sub_chunks.begin(), sub_chunks.end());
                    } else {
                        result.push_back(std::move(chunk));
                    }
                }
            }

            if (!result.empty()) {
                return result;
            }
        }

        // Fallback: split by lines. Одна гигантская строка без переводов не
        // делится по getline — её дополнительно режем по символьному бюджету.
        const int max_chunk_chars = std::max(1, max_tokens * 4); // ~4 симв/токен (ASCII)

        std::istringstream iss(node.content);
        std::string line;
        std::string current_chunk;
        int line_count = 0;
        int chunk_start_line = node.start_line;

        auto emit_chunk = [&](int end_line) {
            while (!current_chunk.empty() && current_chunk.back() == '\n') {
                current_chunk.pop_back();
            }
            if (current_chunk.empty()) return;
            AstNode chunk;
            chunk.type = node.type + "_part";
            chunk.name = node.name;
            chunk.parent_name = node.parent_name;
            chunk.start_line = chunk_start_line;
            chunk.end_line = end_line;
            chunk.content = current_chunk;
            result.push_back(std::move(chunk));
            current_chunk.clear();
        };

        while (std::getline(iss, line)) {
            const std::string line_with_nl = line + "\n";

            // Длинная строка без переносов: режем по символам.
            if (static_cast<int>(line_with_nl.size()) >= max_chunk_chars) {
                emit_chunk(chunk_start_line + line_count - 1);
                chunk_start_line += line_count;
                line_count = 0;

                size_t pos = 0;
                while (pos < line_with_nl.size()) {
                    const size_t len = std::min(static_cast<size_t>(max_chunk_chars),
                                                line_with_nl.size() - pos);
                    AstNode piece;
                    piece.type = node.type + "_part";
                    piece.name = node.name;
                    piece.parent_name = node.parent_name;
                    piece.start_line = chunk_start_line;
                    piece.end_line = chunk_start_line;
                    piece.content = line_with_nl.substr(pos, len);
                    result.push_back(std::move(piece));
                    pos += len;
                }
                chunk_start_line++;
                continue;
            }

            // Накапливаем строки, не выходя за токен-бюджет чанка.
            if (!current_chunk.empty() &&
                static_cast<int>(current_chunk.size() + line_with_nl.size()) > max_chunk_chars) {
                emit_chunk(chunk_start_line + line_count - 1);
                chunk_start_line += line_count;
                line_count = 0;
            }

            current_chunk += line_with_nl;
            line_count++;

            // Split at ~50 lines or when we hit a blank line after code
            bool split_here = (line_count >= 50) ||
                              (line_count > 10 && line.empty() && !current_chunk.empty());

            if (split_here) {
                emit_chunk(chunk_start_line + line_count - 1);
                chunk_start_line += line_count;
                line_count = 0;
            }
        }

        if (!current_chunk.empty()) {
            emit_chunk(node.end_line);
        }

        // Recursively split any chunks that are still too large
        std::vector<AstNode> final_result;
        for (auto& chunk : result) {
            if (chunk.estimate_tokens() > max_tokens) {
                auto sub_chunks = split_large_node(chunk, max_tokens, max_depth - 1);
                final_result.insert(final_result.end(), sub_chunks.begin(), sub_chunks.end());
            } else {
                final_result.push_back(std::move(chunk));
            }
        }
        return final_result;
    }

    return result;
}

std::vector<std::string> AstParser::nodes_to_chunks(const std::vector<AstNode>& nodes, const std::string& file_path) const {
    std::vector<std::string> chunks;

    for (size_t i = 0; i < nodes.size(); ++i) {
        const auto& node = nodes[i];
        // Format: [[start:end:name:parent:file_path]]content
        std::string prefix = "[[" + std::to_string(node.start_line) + ":" +
                            std::to_string(node.end_line) + ":" +
                            node.name + ":" + node.parent_name;
        if (!file_path.empty()) {
            prefix += ":" + file_path;
        }
        prefix += "]]";
        chunks.push_back(prefix + node.content);
    }

    return chunks;
}

int AstNode::estimate_tokens() const {
    if (content.empty()) return 0;
    int ascii = 0, non_ascii = 0;
    for (size_t i = 0; i < content.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(content[i]);
        if (c < 128) ascii++;
        else if (c >= 0xC0) non_ascii++;
    }
    return std::max(1, (ascii / 4) + (non_ascii / 2));
}

} // namespace core
} // namespace llama_gui
