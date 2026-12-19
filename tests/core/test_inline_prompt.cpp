// inline_prompt_test.cpp — разбор вопроса агента для выбора в чате.
// Чистые функции без ImGui: нумерованные строки становятся вариантами,
// остальной текст остаётся объяснением.
#include "../../include/ui/inline_prompt.h"
#include "../test_framework.h"

using namespace llama_gui::ui;

void test_numbered_options_become_choices() {
    PromptChoices c = split_prompt_choices(
        "Какой вариант выбрать?\n"
        "1. Исправить парсер\n"
        "2) Добавить тест\n"
        "Можно также написать свой вариант.");

    TEST_ASSERT(c.options.size() == 2);
    TEST_ASSERT_EQUAL(c.options[0], std::string("Исправить парсер"));
    TEST_ASSERT_EQUAL(c.options[1], std::string("Добавить тест"));
    TEST_ASSERT(c.intro.find("Какой вариант выбрать?") != std::string::npos);
    TEST_ASSERT(c.intro.find("1.") == std::string::npos);
    TEST_ASSERT(c.intro.find("2)") == std::string::npos);
    TEST_ASSERT(c.intro.find("свой вариант") != std::string::npos);
}

void test_markdown_wrapped_options() {
    PromptChoices c = split_prompt_choices(
        "Выбери:\n**1. Первый**\n**2. Второй**");
    TEST_ASSERT(c.options.size() == 2);
    TEST_ASSERT_EQUAL(c.options[0], std::string("Первый"));
    TEST_ASSERT_EQUAL(c.options[1], std::string("Второй"));
}

void test_single_option_is_just_a_question() {
    PromptChoices c = split_prompt_choices(
        "Что делать?\n1. Только один вариант");
    TEST_ASSERT(c.options.empty());
    TEST_ASSERT_EQUAL(c.intro, std::string("Что делать?\n1. Только один вариант"));
}

void test_broken_numbering_is_not_a_choice() {
    // Нумерация 1, 3: это не список вариантов, а обычный текст.
    PromptChoices c = split_prompt_choices(
        "1. Первый\n3. Третий");
    TEST_ASSERT(c.options.empty());
}

void test_plain_question() {
    PromptChoices c = split_prompt_choices("Какой файл открыть?");
    TEST_ASSERT(c.options.empty());
    TEST_ASSERT_EQUAL(c.intro, std::string("Какой файл открыть?"));
}

void test_resolve_answer_by_number() {
    const std::vector<std::string> options = {"Исправить парсер",
                                             "Добавить тест"};
    TEST_ASSERT_EQUAL(resolve_prompt_answer("2", options),
                      std::string("Добавить тест"));
    TEST_ASSERT_EQUAL(resolve_prompt_answer(" 1. ", options),
                      std::string("Исправить парсер"));
    TEST_ASSERT_EQUAL(resolve_prompt_answer("2)", options),
                      std::string("Добавить тест"));
}

void test_resolve_free_form_and_out_of_range() {
    const std::vector<std::string> options = {"a", "b"};
    TEST_ASSERT_EQUAL(resolve_prompt_answer("сделай по-своему", options),
                      std::string("сделай по-своему"));
    TEST_ASSERT_EQUAL(resolve_prompt_answer("9", options), std::string("9"));
    // Без вариантов номер не во что превращать.
    TEST_ASSERT_EQUAL(resolve_prompt_answer("2", {}), std::string("2"));
}

int main() {
    REGISTER_TEST(test_numbered_options_become_choices);
    REGISTER_TEST(test_markdown_wrapped_options);
    REGISTER_TEST(test_single_option_is_just_a_question);
    REGISTER_TEST(test_broken_numbering_is_not_a_choice);
    REGISTER_TEST(test_plain_question);
    REGISTER_TEST(test_resolve_answer_by_number);
    REGISTER_TEST(test_resolve_free_form_and_out_of_range);

    return test::TestRunner::instance().run();
}
