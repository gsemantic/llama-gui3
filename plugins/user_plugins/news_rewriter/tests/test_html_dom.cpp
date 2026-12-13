#include "test_framework.h"

#include <string>

#include "html_dom.h"

using namespace news_rewriter;

namespace {

const char* kHtml =
    "<!doctype html><html><head><title>A &amp; B</title></head><body>"
    "<div id=\"main\" class=\"content wide\">"
    "<article class=\"post\">"
    "<h1 class=\"title\">Заголовок</h1>"
    "<div class=\"body\"><p>Первый <b>абзац</b>.</p><p>Второй.</p></div>"
    "<img src=\"/a.jpg\" alt=\"x\">"
    "<script>if (a < b) { document.write(\"<div>\"); }</script>"
    "</article>"
    "<aside class=\"side\"><p>Меню</p></aside>"
    "</div>"
    "<div class=\"content\"><p>Другой блок</p></div>"
    "</body></html>";

std::size_t count(const DomNode& root, const char* sel_text) {
    CssSelector sel;
    std::string err;
    TEST_ASSERT_TRUE(CssSelector::parse(sel_text, &sel, &err));
    return dom_find_all(root, sel).size();
}

const DomNode* first(const DomNode& root, const char* sel_text) {
    CssSelector sel;
    std::string err;
    TEST_ASSERT_TRUE(CssSelector::parse(sel_text, &sel, &err));
    return dom_find_first(root, sel);
}

static void test_dom_parse_attrs_entities_and_raw_text() {
    DomDocument doc = DomDocument::parse(kHtml);
    TEST_ASSERT_TRUE(doc.root != nullptr);

    const DomNode* title = first(*doc.root, "title");
    TEST_ASSERT_TRUE(title != nullptr);
    TEST_ASSERT_EQUAL(dom_text(*title), "A & B");

    const DomNode* img = first(*doc.root, "img");
    TEST_ASSERT_TRUE(img != nullptr);
    TEST_ASSERT_EQUAL(img->attr("src"), "/a.jpg");
    TEST_ASSERT_EQUAL(img->attr("alt"), "x");

    const DomNode* main = first(*doc.root, "#main");
    TEST_ASSERT_TRUE(main != nullptr);
    TEST_ASSERT_TRUE(main->has_class("content"));
    TEST_ASSERT_TRUE(main->has_class("wide"));
    TEST_ASSERT_FALSE(main->has_class("wid"));

    // Содержимое script не считается текстом и теги внутри него не парсятся.
    const std::string text = dom_text(*first(*doc.root, "article"));
    TEST_ASSERT_TRUE(text.find("Первый абзац.") != std::string::npos);
    TEST_ASSERT_TRUE(text.find("Второй.") != std::string::npos);
    TEST_ASSERT_TRUE(text.find("document.write") == std::string::npos);
}

static void test_dom_tolerates_unclosed_tags() {
    DomDocument doc = DomDocument::parse("<div><p>один<div>два");
    const std::string text = dom_text(*doc.root);
    TEST_ASSERT_TRUE(text.find("один") != std::string::npos);
    TEST_ASSERT_TRUE(text.find("два") != std::string::npos);
}

static void test_css_selector_matching() {
    DomDocument doc = DomDocument::parse(kHtml);

    TEST_ASSERT_EQUAL(count(*doc.root, "h1"), std::size_t(1));
    TEST_ASSERT_EQUAL(count(*doc.root, ".title"), std::size_t(1));
    TEST_ASSERT_EQUAL(count(*doc.root, "#main .post h1"), std::size_t(1));
    TEST_ASSERT_EQUAL(count(*doc.root, "div.content > p"), std::size_t(1));
    TEST_ASSERT_EQUAL(count(*doc.root, "div.content p"), std::size_t(4));
    TEST_ASSERT_EQUAL(count(*doc.root, "[alt]"), std::size_t(1));
    TEST_ASSERT_EQUAL(count(*doc.root, "[src=\"/a.jpg\"]"), std::size_t(1));
    TEST_ASSERT_EQUAL(count(*doc.root, "aside, h1"), std::size_t(2));
    TEST_ASSERT_EQUAL(count(*doc.root, "article > .body > p"), std::size_t(2));

    const DomNode* p = first(*doc.root, "div.body p");
    TEST_ASSERT_TRUE(p != nullptr);
    TEST_ASSERT_EQUAL(dom_text(*p), "Первый абзац.");
}

static void test_css_selector_rejects_bad_syntax() {
    CssSelector sel;
    std::string err;
    TEST_ASSERT_FALSE(CssSelector::parse("", &sel, &err));
    TEST_ASSERT_FALSE(CssSelector::parse("div[", &sel, &err));
    TEST_ASSERT_FALSE(CssSelector::parse("div.", &sel, &err));
    TEST_ASSERT_TRUE(CssSelector::parse("div.body[data-x=\"1\"] > p", &sel, &err));
}

static void test_normalize_text() {
    TEST_ASSERT_EQUAL(normalize_text("  a   b \n\n c\t d  "), "a b\nc d");
    TEST_ASSERT_EQUAL(normalize_text(""), "");
}

REGISTER_TEST(test_dom_parse_attrs_entities_and_raw_text);
REGISTER_TEST(test_dom_tolerates_unclosed_tags);
REGISTER_TEST(test_css_selector_matching);
REGISTER_TEST(test_css_selector_rejects_bad_syntax);
REGISTER_TEST(test_normalize_text);

} // namespace
