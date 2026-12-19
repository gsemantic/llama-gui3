// inline_prompt.cpp — чистые функции выбора в чате (без ImGui).
#include "ui/inline_prompt.h"

#include <cctype>

namespace llama_gui {
namespace ui {

namespace {

std::string trim_copy(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// «1. текст» / «2) текст» -> номер и текст. 0 — строка не вариант.
// Лёгкая нормализация markdown: «**1. …**», «- 1. …», «> 1) …» тоже
// считаются вариантами — модели оборачивают списки по-разному.
int parse_option_line(const std::string& line, std::string& text) {
    std::string t = trim_copy(line);
    while (!t.empty() && (t.front() == '*' || t.front() == '_')) {
        t.erase(0, 1);
        t = trim_copy(t);
    }
    while (!t.empty() && (t.back() == '*' || t.back() == '_')) t.pop_back();
    t = trim_copy(t);

    size_t i = 0;
    while (i < t.size() && i < 3 &&
           std::isdigit(static_cast<unsigned char>(t[i]))) {
        ++i;
    }
    if (i == 0 || i >= t.size()) return 0;
    if (t[i] != '.' && t[i] != ')') return 0;
    text = trim_copy(t.substr(i + 1));
    while (!text.empty() && (text.back() == '*' || text.back() == '_')) {
        text.pop_back();
    }
    text = trim_copy(text);
    if (text.empty()) return 0;
    return std::stoi(t.substr(0, i));
}

} // namespace

PromptChoices split_prompt_choices(const std::string& message) {
    PromptChoices out;
    std::vector<std::string> options;
    std::string intro;
    int expected = 1;

    size_t pos = 0;
    while (pos <= message.size()) {
        const size_t nl = message.find('\n', pos);
        const std::string line =
            message.substr(pos, nl == std::string::npos ? std::string::npos
                                                       : nl - pos);
        pos = (nl == std::string::npos) ? message.size() + 1 : nl + 1;

        std::string text;
        const int number = parse_option_line(line, text);
        if (number == expected) {
            options.push_back(text);
            ++expected;
            continue;
        }
        intro += line;
        intro += '\n';
    }

    if (options.size() >= 2) {
        out.options = std::move(options);
        out.intro = trim_copy(intro);
    } else {
        // Не выбор, а обычный вопрос: показываем текст как есть.
        out.intro = message;
    }
    return out;
}

std::string resolve_prompt_answer(const std::string& typed,
                                  const std::vector<std::string>& options) {
    const std::string t = trim_copy(typed);
    if (t.empty() || options.empty()) return typed;

    size_t i = 0;
    while (i < t.size() && i < 3 &&
           std::isdigit(static_cast<unsigned char>(t[i]))) {
        ++i;
    }
    if (i == 0) return typed;
    for (size_t j = i; j < t.size(); ++j) {
        if (t[j] != '.' && t[j] != ')' && t[j] != ' ') return typed;
    }
    const int n = std::stoi(t.substr(0, i));
    if (n >= 1 && n <= static_cast<int>(options.size())) {
        return options[static_cast<size_t>(n - 1)];
    }
    return typed;
}

} // namespace ui
} // namespace llama_gui
