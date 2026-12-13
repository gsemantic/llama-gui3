#include "test_framework.h"

#include <filesystem>
#include <string>

#include "config.h"
#include "json.h"
#include "recon.h"

using namespace news_rewriter;

namespace {

const char* kArticleHtml =
    "<html><head><title>Заголовок сайта</title>"
    "<meta property=\"og:title\" content=\"OG-заголовок\">"
    "<meta name=\"author\" content=\"Иван Петров\">"
    "<meta property=\"og:image\" content=\"https://example.com/cover.jpg\">"
    "</head><body><header><nav><a href=\"/\">Главная</a></nav></header>"
    "<article><h1>Большой заголовок статьи</h1>"
    "<p>Первый абзац статьи: это достаточно длинный текст, чтобы эвристика "
    "плотности сочла его прозой и включила в тело материала.</p>"
    "<p>Второй абзац продолжает статью и тоже содержит обычный связный текст "
    "без навигационных ссылок и служебных элементов страницы.</p>"
    "<img src=\"/photo.jpg\" alt=\"фото\">"
    "</article><footer>Подвал сайта</footer></body></html>";

std::string temp_dir() {
    const std::string dir =
        "/tmp/opencode/news_rewriter_recon_test_" +
        std::to_string(static_cast<long long>(
            std::filesystem::hash_value(std::filesystem::temp_directory_path())));
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

static void test_recon_save_load_list() {
    const std::string root = temp_dir();
    const std::string dir = recon_dir(root);

    ReconMeta meta;
    TEST_ASSERT_TRUE(recon_save(dir, "https://example.com/a", "", kArticleHtml,
                                false, &meta));
    TEST_ASSERT_FALSE(meta.id.empty());
    TEST_ASSERT_EQUAL(meta.bytes, static_cast<int>(std::string(kArticleHtml).size()));

    std::string html;
    ReconMeta loaded;
    TEST_ASSERT_TRUE(recon_load(dir, meta.id, &html, &loaded));
    TEST_ASSERT_EQUAL(html, std::string(kArticleHtml));
    TEST_ASSERT_EQUAL(loaded.url, "https://example.com/a");

    // "latest" находит единственный снапшот.
    TEST_ASSERT_TRUE(recon_load(dir, "latest", &html, nullptr));

    const Json list = recon_list(dir);
    TEST_ASSERT_TRUE(list.is_array());
    TEST_ASSERT_EQUAL(list.size(), std::size_t(1));
    TEST_ASSERT_EQUAL(list[std::size_t(0)].get("id").as_string(), meta.id);

    // Неизвестный id не загружается.
    TEST_ASSERT_FALSE(recon_load(dir, "no-such-id", &html, nullptr));
    std::filesystem::remove_all(root);
}

static void test_recon_report_structure() {
    const Json report =
        recon_report(kArticleHtml, "https://example.com/a", SourceExtract{});

    TEST_ASSERT_TRUE(report.get("headings").is_array());
    TEST_ASSERT_TRUE(report.get("headings").size() >= std::size_t(1));
    TEST_ASSERT_EQUAL(report.get("headings")[std::size_t(0)].get("level").as_int(),
                      int64_t(1));

    TEST_ASSERT_EQUAL(report.get("meta").get("og:title").as_string(),
                      "OG-заголовок");
    TEST_ASSERT_EQUAL(report.get("meta").get("author").as_string(), "Иван Петров");

    TEST_ASSERT_TRUE(report.get("candidates").is_array());
    TEST_ASSERT_TRUE(report.get("candidates").size() >= std::size_t(1));
    TEST_ASSERT_TRUE(report.get("text_chars").as_int() > 0);
    TEST_ASSERT_FALSE(report.get("list_detected").as_bool());

    // Кандидаты-контейнеры с готовыми селекторами: среди них есть контейнер
    // статьи (по нему агент и выберет body_selector).
    const Json containers = report.get("container_candidates");
    TEST_ASSERT_TRUE(containers.is_array());
    TEST_ASSERT_TRUE(containers.size() >= std::size_t(1));
    bool has_article = false;
    for (std::size_t i = 0; i < containers.size(); ++i) {
        if (containers[i].get("selector").as_string().find("article") !=
            std::string::npos)
            has_article = true;
    }
    TEST_ASSERT_TRUE(has_article);
}

static void test_recon_search_context() {
    bool found = false;
    Json matches = recon_search(kArticleHtml, "ВТОРОЙ абзац", 40, 10, &found);
    TEST_ASSERT_TRUE(found);
    TEST_ASSERT_EQUAL(matches.size(), std::size_t(1));
    TEST_ASSERT_TRUE(matches[std::size_t(0)].get("snippet").as_string().find(
                         "Второй абзац") != std::string::npos);

    matches = recon_search(kArticleHtml, "нет-такой-строки", 40, 10, &found);
    TEST_ASSERT_FALSE(found);
    TEST_ASSERT_EQUAL(matches.size(), std::size_t(0));
}

static void test_recon_test_extraction_markers_and_verdict() {
    SourceExtract cfg;
    cfg.title_marker = "<h1>";
    cfg.body_marker = "<article>";
    const Json r = recon_test_extraction(kArticleHtml, "https://example.com/a",
                                         cfg, -1);
    TEST_ASSERT_EQUAL(r.get("mode").as_string(), "markers");
    TEST_ASSERT_TRUE(r.get("title").as_string().find("Большой заголовок") !=
                     std::string::npos);
    TEST_ASSERT_TRUE(r.get("body_chars").as_int() > 0);
    TEST_ASSERT_TRUE(r.get("verdict_ok").as_bool());

    // Пустой HTML: вердикт отрицательный с причинами.
    const Json bad = recon_test_extraction("", "", SourceExtract{}, -1);
    TEST_ASSERT_FALSE(bad.get("verdict_ok").as_bool());
    TEST_ASSERT_TRUE(bad.get("verdict_reasons").size() >= std::size_t(1));
}

static void test_recon_diagnose_evidence() {
    std::string html = kArticleHtml;
    const std::size_t pos = html.find("</article>");
    html.replace(pos, 10,
                 "<p>Реклама: купить слона со скидкой, промокод SLON.</p>"
                 "<p>Подписывайтесь на наш telegram!</p></article>");
    const Json d = recon_diagnose(html, "https://example.com/a", SourceExtract{});

    TEST_ASSERT_TRUE(d.get("current").get("body_chars").as_int() > 0);
    TEST_ASSERT_TRUE(d.get("current").get("body").as_string().find("Первый абзац") !=
                     std::string::npos);

    const Json imgs = d.get("image_candidates");
    TEST_ASSERT_TRUE(imgs.is_array());
    bool has_og = false;
    for (std::size_t i = 0; i < imgs.size(); ++i) {
        if (imgs[i].get("reason").as_string() == "og:image") has_og = true;
    }
    TEST_ASSERT_TRUE(has_og);

    TEST_ASSERT_TRUE(d.get("body_quality").get("ad_like").size() >= std::size_t(2));
    TEST_ASSERT_TRUE(d.get("candidates").is_array());
    TEST_ASSERT_TRUE(d.get("suggestions").is_array());

    // Жалоба «короткий рерайт» ловится, когда текста действительно мало.
    const Json tiny = recon_diagnose("<html><body><p>Мало.</p></body></html>",
                                     "https://example.com/t", SourceExtract{});
    bool has_short_hint = false;
    for (std::size_t i = 0; i < tiny.get("suggestions").size(); ++i) {
        if (tiny.get("suggestions")[i].as_string().find("очень мало") !=
            std::string::npos)
            has_short_hint = true;
    }
    TEST_ASSERT_TRUE(has_short_hint);
}

REGISTER_TEST(test_recon_save_load_list);
REGISTER_TEST(test_recon_diagnose_evidence);
REGISTER_TEST(test_recon_report_structure);
REGISTER_TEST(test_recon_search_context);
REGISTER_TEST(test_recon_test_extraction_markers_and_verdict);

} // namespace
