// test_site_parser.cpp — парсер сайтов: структура/содержание/консоль.
//
// Проверяет чистые функции без сети и без браузера:
//   - parse_html извлекает title/meta/canonical/lang;
//   - заголовки, ссылки (с разрешением относительных URL), изображения
//     (включая data-src), формы, таблицы и JSON-LD;
//   - видимый текст не содержит script/style;
//   - дерево структуры отражает вложенность;
//   - Store: put/get по id и URL, list/latest/remove/clear;
//   - console: разбор строки лога Chromium (формат "INFO:CONSOLE").
//
// Запуск настоящего headless-браузера в тесте не требуется: render_page
// тестируется отдельно как интеграционный сценарий.

#include "../../libs/site_parser/include/site_parser/site_parser.h"
#include "../test_framework.h"

#include <headless_browser/headless_browser.h>

#include <functional>

using namespace site_parser;

namespace {

const char* kHtml = R"HTML(<!doctype html>
<html lang="ru">
<head>
  <title>Тест &amp; сайт</title>
  <meta name="description" content="Описание страницы">
  <meta property="og:title" content="OG заголовок">
  <link rel="canonical" href="/canonical-page">
  <script>console.log("не должно попасть в текст");</script>
  <script type="application/ld+json">{"@type":"Article","name":"A"}</script>
  <style>.x{color:red}</style>
</head>
<body>
  <header><nav><a href="/about">О нас</a></nav></header>
  <main>
    <h1>Главный заголовок</h1>
    <h2>Подзаголовок</h2>
    <p>Видимый <b>текст</b> страницы.</p>
    <ul><li>Пункт один</li><li>Пункт два</li></ul>
    <img data-original="pic.png" alt="Картинка">
    <form action="/search" method="post">
      <input name="q" placeholder="Поиск">
      <textarea name="body"></textarea>
    </form>
    <table>
      <tr><th>A</th><th>B</th></tr>
      <tr><td>1</td><td>2</td></tr>
    </table>
  </main>
  <footer>Подвал</footer>
</body>
</html>)HTML";

void test_parse_html_extracts_content_and_structure() {
    ParseResult r = parse_html("https://example.com/dir/page.html", kHtml);
    TEST_ASSERT_TRUE(r.ok);
    TEST_ASSERT_EQUAL(r.title, std::string("Тест & сайт"));
    TEST_ASSERT_EQUAL(r.description, std::string("Описание страницы"));
    TEST_ASSERT_EQUAL(r.lang, std::string("ru"));
    TEST_ASSERT_EQUAL(r.canonical, std::string("https://example.com/canonical-page"));

    const auto& s = r.structure;
    TEST_ASSERT_TRUE(s.contains("headings"));
    TEST_ASSERT_EQUAL(s["headings"].size(), 2u);
    TEST_ASSERT_EQUAL(s["headings"][0]["text"].get<std::string>(),
                      std::string("Главный заголовок"));

    TEST_ASSERT_EQUAL(s["links"].size(), 1u);
    TEST_ASSERT_EQUAL(s["links"][0]["href"].get<std::string>(),
                      std::string("https://example.com/about"));

    TEST_ASSERT_EQUAL(s["images"].size(), 1u);
    TEST_ASSERT_EQUAL(s["images"][0]["src"].get<std::string>(),
                      std::string("https://example.com/dir/pic.png"));

    TEST_ASSERT_EQUAL(s["forms"].size(), 1u);
    TEST_ASSERT_EQUAL(s["forms"][0]["fields"].size(), 2u);

    TEST_ASSERT_EQUAL(s["tables"].size(), 1u);
    TEST_ASSERT_EQUAL(s["tables"][0]["rows"].size(), 2u);
    TEST_ASSERT_EQUAL(s["tables"][0]["rows"][1][0].get<std::string>(), std::string("1"));

    TEST_ASSERT_TRUE(s.contains("json_ld"));
    TEST_ASSERT_EQUAL(s["json_ld"].size(), 1u);
    TEST_ASSERT_EQUAL(s["json_ld"][0]["@type"].get<std::string>(), std::string("Article"));
}

void test_visible_text_excludes_scripts_and_styles() {
    const std::string text = extract_text(kHtml);
    TEST_ASSERT_TRUE(text.find("Главный заголовок") != std::string::npos);
    TEST_ASSERT_TRUE(text.find("Видимый текст страницы") != std::string::npos ||
                    text.find("Видимый") != std::string::npos);
    TEST_ASSERT_TRUE(text.find("console.log") == std::string::npos);
    TEST_ASSERT_TRUE(text.find("color:red") == std::string::npos);
}

void test_tree_contains_nesting() {
    ParseResult r = parse_html("https://example.com/", kHtml);
    const auto tree = r.structure["tree"];
    TEST_ASSERT_TRUE(tree.is_object());
    TEST_ASSERT_EQUAL(tree["tag"].get<std::string>(), std::string("body"));

    // Ищем main в дереве — дочерние элементы должны быть вложены.
    bool found_main = false;
    std::function<void(const nlohmann::json&)> walk = [&](const nlohmann::json& n) {
        if (n.value("tag", "") == "main") found_main = true;
        if (n.contains("children")) {
            for (const auto& c : n["children"]) walk(c);
        }
    };
    walk(tree);
    TEST_ASSERT_TRUE(found_main);
}

void test_resolve_url() {
    TEST_ASSERT_EQUAL(resolve_url("https://example.com/a/b.html", "/x"),
                      std::string("https://example.com/x"));
    TEST_ASSERT_EQUAL(resolve_url("https://example.com/a/b.html", "c.html"),
                      std::string("https://example.com/a/c.html"));
    TEST_ASSERT_EQUAL(resolve_url("https://example.com/a/b.html", "//cdn/x.js"),
                      std::string("https://cdn/x.js"));
    TEST_ASSERT_EQUAL(resolve_url("https://example.com/a/b.html",
                                  "https://other.org/z"),
                      std::string("https://other.org/z"));
}

void test_store_put_get_list_and_remove() {
    Store& store = Store::instance();
    store.clear();

    ParseResult r = parse_html("https://store.example/page", kHtml);
    const std::string id = store.put(r);
    TEST_ASSERT_TRUE(!id.empty());
    TEST_ASSERT_TRUE(r.id == id);

    TEST_ASSERT_TRUE(!store.get(id).is_null());
    TEST_ASSERT_TRUE(!store.get("https://store.example/page").is_null());
    TEST_ASSERT_TRUE(store.get("missing").is_null());

    auto list = store.list(10);
    TEST_ASSERT_EQUAL(list.size(), 1u);
    TEST_ASSERT_EQUAL(store.latest()["id"].get<std::string>(), id);

    TEST_ASSERT_TRUE(store.remove(id));
    TEST_ASSERT_TRUE(store.get(id).is_null());
    TEST_ASSERT_EQUAL(store.size(), 0u);
}

void test_console_log_parsing() {
    const std::string log =
        "[1:1:1129/031121.265841:INFO:CONSOLE:12] \"hello \\\"world\\\"\", "
        "source: https://example.com/app.js (12)\n"
        "[2:2:1129/031122.000000:WARNING:CONSOLE:7] \"careful\", "
        "source: https://example.com/a.js (7)\n";

    std::vector<headless_browser::ConsoleMessage> msgs;
    headless_browser::parse_console_log(log, msgs);
    TEST_ASSERT_EQUAL(msgs.size(), 2u);
    TEST_ASSERT_EQUAL(msgs[0].level, std::string("INFO"));
    TEST_ASSERT_EQUAL(msgs[0].text, std::string("hello \"world\""));
    TEST_ASSERT_EQUAL(msgs[0].source, std::string("https://example.com/app.js"));
    TEST_ASSERT_EQUAL(msgs[0].line, 12);
    TEST_ASSERT_EQUAL(msgs[1].level, std::string("WARNING"));
    TEST_ASSERT_EQUAL(msgs[1].text, std::string("careful"));
}

} // namespace

int main() {
    REGISTER_TEST(test_parse_html_extracts_content_and_structure);
    REGISTER_TEST(test_visible_text_excludes_scripts_and_styles);
    REGISTER_TEST(test_tree_contains_nesting);
    REGISTER_TEST(test_resolve_url);
    REGISTER_TEST(test_store_put_get_list_and_remove);
    REGISTER_TEST(test_console_log_parsing);
    return test::TestRunner::instance().run();
}
