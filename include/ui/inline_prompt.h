#pragma once

#include <string>
#include <vector>

namespace llama_gui {
namespace ui {

/* Разбор вопроса агента для выбора прямо в чате.
 *
 * Модель формулирует варианты обычным нумерованным списком:
 *
 *   Какой вариант выбрать?
 *   1. Исправить парсер
 *   2. Добавить тест
 *
 * Строки «1. …», «2) …» считаются вариантами (нумерация строго
 * 1,2,3…), остальной текст остаётся объяснением. Меньше двух вариантов
 * — это просто вопрос, а не выбор: options пуст, intro = весь текст. */
struct PromptChoices {
    std::string intro;               // текст без строк-вариантов
    std::vector<std::string> options; // тексты вариантов без номеров
};

PromptChoices split_prompt_choices(const std::string& message);

/* Что вернуть агенту за введённый текст. «2», «2.», «2)» превращаются
 * в текст второго варианта; любой другой ввод уходит как есть. */
std::string resolve_prompt_answer(const std::string& typed,
                                  const std::vector<std::string>& options);

} // namespace ui
} // namespace llama_gui
