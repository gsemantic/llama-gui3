/*
 * test_markdown_renderer.cpp — регрессия на падение generic-токенизации.
 *
 * Code-блок с неизвестным языком (например, ```text из вывода инструмента)
 * уходит в base_tokenize с keywords == nullptr. Прежний is_keyword()
 * разыменовывал kws[0] без проверки: любая строка со словом роняла GUI в
 * tokenize → render_code_block. Здесь проверяется, что generic-разбор
 * возвращает токены и не падает.
 */

#include "../../include/ui/markdown_renderer.h"

#include <cstdint>

#include "../test_framework.h"

using namespace llama_gui::ui;

void test_generic_code_block_tokenizes_words_without_keywords() {
    MarkdownRenderer& r = MarkdownRenderer::instance();

    const std::string line = "read_file -> calculator.py";
    const auto tokens = r.tokenize_for_test(line, "text");
    TEST_ASSERT_TRUE(!tokens.empty());

    /* Каждый токен обязан лежать внутри строки: рендерер делает
     * line.substr(tok.start, tok.end - tok.start), и выход за границу —
     * это чтение чужой памяти. */
    for (const HighlightToken& t : tokens) {
        TEST_ASSERT_TRUE(t.start <= t.end);
        TEST_ASSERT_TRUE(t.end <= line.size());
    }

    /* Пустой язык — тот же generic-путь. */
    const auto empty_lang = r.tokenize_for_test("value = 42", "");
    TEST_ASSERT_TRUE(!empty_lang.empty());
}

void test_unknown_language_falls_back_to_generic() {
    MarkdownRenderer& r = MarkdownRenderer::instance();
    const auto tokens = r.tokenize_for_test("some generic text 123", "no-such-lang");
    TEST_ASSERT_TRUE(!tokens.empty());
}

void test_cyrillic_in_code_block_is_not_split_into_bytes() {
    MarkdownRenderer& r = MarkdownRenderer::instance();
    const std::string line = "[permission] bash: разрешено";
    const auto tokens = r.tokenize_for_test(line, "text");
    TEST_ASSERT_TRUE(!tokens.empty());

    const auto is_boundary = [&line](size_t p) {
        return p == 0 || p == line.size() ||
               (static_cast<unsigned char>(line[p]) & 0xC0) != 0x80;
    };
    for (const HighlightToken& t : tokens) {
        TEST_ASSERT_TRUE(is_boundary(t.start));
        TEST_ASSERT_TRUE(is_boundary(t.end));
    }
}

/* Рендеринг кода внутри BeginGroup()/EndGroup(): render_code_block()
 * завершался SetCursorPosX() без последующего айтема. ImGui в этом
 * случае считает, что границы группы расширяются вручную, и роняет
 * процесс ассертом в EndGroup(). Проверяем оба «плохих» случая —
 * незакрытый fence (стриминг) и fence, закрытый в той же строке. */
static void render_markdown_in_group(const std::string& text) {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(800.0f, 600.0f);
    io.DeltaTime = 1.0f / 60.0f;
    unsigned char* pixels = nullptr;
    int w = 0, h = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    io.Fonts->SetTexID((ImTextureID)(intptr_t)1);

    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(800.0f, 600.0f));
    ImGui::Begin("markdown-test", nullptr, ImGuiWindowFlags_NoTitleBar);
    ImGui::BeginGroup();
    MarkdownRenderer::instance().render_with_thinking(text, ImVec4(0, 1, 0, 1));
    ImGui::EndGroup();
    ImGui::End();
    ImGui::Render();
    ImGui::DestroyContext();
}

void test_render_code_block_does_not_extend_group_boundaries() {
    /* Сам факт возврата из EndGroup() — уже успех: до исправления эти
     * входные данные приводили к IM_ASSERT и SIGABRT. */
    render_markdown_in_group("```text\nhello");
    render_markdown_in_group("```text\nhello```");
    render_markdown_in_group("```text\nhello\n```");
}

void test_code_fence_parser_consumes_closing_fence() {
    MarkdownRenderer& r = MarkdownRenderer::instance();
    const auto blocks = r.parse_blocks_for_test("```text\nhello\n```\ntail");
    TEST_ASSERT_EQUAL(blocks.size(), static_cast<size_t>(2));
    TEST_ASSERT_TRUE(blocks[0].kind == MarkdownRenderer::BlockInfoForTest::Code);
    TEST_ASSERT_TRUE(blocks[0].content == "hello");
    TEST_ASSERT_TRUE(blocks[0].lang == "text");
    /* Раньше end_pos указывал на последний backtick fence, и в тексте
     * оставался лишний символ ` — отдельный Text-блок. */
    TEST_ASSERT_TRUE(blocks[1].kind == MarkdownRenderer::BlockInfoForTest::Text);
    TEST_ASSERT_TRUE(blocks[1].content == "tail");
}

void test_empty_code_block_is_parsed() {
    MarkdownRenderer& r = MarkdownRenderer::instance();
    const auto blocks = r.parse_blocks_for_test("```\n```");
    TEST_ASSERT_EQUAL(blocks.size(), static_cast<size_t>(1));
    TEST_ASSERT_TRUE(blocks[0].kind == MarkdownRenderer::BlockInfoForTest::Code);
    TEST_ASSERT_TRUE(blocks[0].content.empty());
}

void test_unclosed_think_tag_does_not_hang() {
    MarkdownRenderer& r = MarkdownRenderer::instance();
    /* При стриминге тег может прийти без закрытия. Раньше scan
     * специальных блоков возвращал pos, и цикл разбора не завершался. */
    const auto blocks = r.parse_blocks_for_test("[THINKING]partial");
    TEST_ASSERT_TRUE(!blocks.empty());
    TEST_ASSERT_TRUE(blocks[0].kind == MarkdownRenderer::BlockInfoForTest::Text);
    TEST_ASSERT_TRUE(blocks[0].content == "[THINKING]partial");
}

int main() {
    REGISTER_TEST(test_generic_code_block_tokenizes_words_without_keywords);
    REGISTER_TEST(test_unknown_language_falls_back_to_generic);
    REGISTER_TEST(test_cyrillic_in_code_block_is_not_split_into_bytes);
    REGISTER_TEST(test_render_code_block_does_not_extend_group_boundaries);
    REGISTER_TEST(test_code_fence_parser_consumes_closing_fence);
    REGISTER_TEST(test_empty_code_block_is_parsed);
    REGISTER_TEST(test_unclosed_think_tag_does_not_hang);
    return test::TestRunner::instance().run();
}
