#include "test_framework.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "sink.h"
#include "translit.h"
#include "dotenv.h"
#include "storage.h"
#include "test_server.h"

using namespace news_rewriter;
using namespace news_rewriter_test;

namespace {

// Локальная копия base64 (должна совпадать с sink_wordpress.cpp) для проверки
// заголовка Authorization.
std::string base64_encode(const std::string& in) {
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    std::size_t i = 0;
    while (i + 2 < in.size()) {
        const uint32_t n = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8) |
                           uint8_t(in[i + 2]);
        out += tbl[(n >> 18) & 0x3F];
        out += tbl[(n >> 12) & 0x3F];
        out += tbl[(n >> 6) & 0x3F];
        out += tbl[n & 0x3F];
        i += 3;
    }
    const std::size_t rem = in.size() - i;
    if (rem == 1) {
        const uint32_t n = uint8_t(in[i]) << 16;
        out += tbl[(n >> 18) & 0x3F];
        out += tbl[(n >> 12) & 0x3F];
        out += "==";
    } else if (rem == 2) {
        const uint32_t n = (uint8_t(in[i]) << 16) | (uint8_t(in[i + 1]) << 8);
        out += tbl[(n >> 18) & 0x3F];
        out += tbl[(n >> 12) & 0x3F];
        out += tbl[(n >> 6) & 0x3F];
        out += "=";
    }
    return out;
}

Article make_article() {
    Article a;
    a.id = "abc123";
    a.url = "https://example.com/news/1";
    a.source = "example.com";
    a.fetched_at = "2026-08-08T12:00:00Z";
    a.title_original = "Заголовок";
    a.body_original = "Текст новости.";
    a.title_rewritten = "Новый заголовок";
    a.body_rewritten = "Новый текст.\n\nВторой абзац с <тегом> & амперсандом.";
    a.language = "ru";
    a.content_hash = "hash";
    return a;
}

SinkConfig make_config(const std::string& site_url,
                       const std::string& user = "publisher",
                       const std::string& pass = "secretapppass") {
    SinkConfig cfg;
    cfg.type = "wordpress";
    cfg.params = Json::object();
    cfg.params["site_url"] = site_url;
    cfg.params["username"] = user;
    cfg.params["app_password"] = pass;
    cfg.params["status"] = "draft";
    return cfg;
}

std::string post_path(const std::string& base) {
    return base + "/wp-json/wp/v2/posts";
}

} // namespace

// 7.1 + 7.2: успешное создание (201) с Basic-авторизацией и HTML-контентом.
static void test_wp_sink_created_201() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    TEST_ASSERT_TRUE(sink != nullptr);
    TEST_ASSERT_EQUAL(std::string(sink->name()), "wordpress");
    TEST_ASSERT_TRUE(sink->write(make_article()));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("POST /wp-json/wp/v2/posts") != std::string::npos);
    TEST_ASSERT(req.find("Content-Type: application/json") != std::string::npos);

    const std::string expected_auth =
        "Authorization: Basic " + base64_encode("publisher:secretapppass");
    TEST_ASSERT(req.find(expected_auth) != std::string::npos);

    // JSON-тело содержит title и HTML-контент.
    TEST_ASSERT(req.find("\"title\":\"Новый заголовок\"") != std::string::npos);
    TEST_ASSERT(req.find("<p>Новый текст.</p>") != std::string::npos);
    // Экранирование спецсимволов: сырые < и & не должны попасть как есть.
    TEST_ASSERT(req.find("<тегом>") == std::string::npos);
    TEST_ASSERT(req.find(" & амперсандом") == std::string::npos);
}

// Подзаголовок Markdown («## …»), склеенный с соседним текстом одиночным \n
// (не в начале блока), должен превратиться в <h3>, а не остаться литералом
// «##» внутри абзаца.
static void test_wp_sink_heading_glued_midblock_becomes_h3() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.body_rewritten =
        "Первый абзац рассказа.\n"
        "## Подзаголовок раздела\n"
        "Продолжение текста после подзаголовка.";
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("<h3>Подзаголовок раздела</h3>") != std::string::npos);
    TEST_ASSERT(req.find("##") == std::string::npos);
}

REGISTER_TEST(test_wp_sink_heading_glued_midblock_becomes_h3);

// Подзаголовок, приклеенный ВНУТРЬ строки абзаца («…дня. ## Как кризис…»),
// вырезается из абзаца и становится отдельным <h3> (кейс поста про АИ-95).
static void test_wp_sink_heading_inline_midparagraph_becomes_h3() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.body_rewritten =
        "Рекомендовано пользоваться приложением как наиболее точным по "
        "данным на первую половину дня. ## Как топливный кризис повлиял "
        "на настроения\nВодители начали создавать ироничный контент.";
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    // Абзац заканчивается до решёток, заголовок — отдельный h3.
    TEST_ASSERT(req.find("половину дня.</p>") != std::string::npos);
    TEST_ASSERT(req.find("<h3>Как топливный кризис повлиял на настроения</h3>")
                != std::string::npos);
    TEST_ASSERT(req.find("<p>Водители начали") != std::string::npos);
    TEST_ASSERT(req.find("##") == std::string::npos);
}

REGISTER_TEST(test_wp_sink_heading_inline_midparagraph_becomes_h3);

// Slug: при пустом SEO-slug ярлык строится на месте из focus_keyword
// (транслит), а не из host_hash.
static void test_wp_sink_slug_from_focus_keyword_when_seo_slug_empty() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.seo_slug.clear();
    a.seo_focus_keyword = "дефицит аи-95";
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    const std::string expected = "\"slug\":\"" + make_slug("дефицит аи-95") + "\"";
    TEST_ASSERT(req.find(expected) != std::string::npos);
    TEST_ASSERT(req.find("zebra_tv_ru") == std::string::npos ||
                req.find(expected) < req.find("zebra_tv_ru"));
}

REGISTER_TEST(test_wp_sink_slug_from_focus_keyword_when_seo_slug_empty);

// Заголовок в начале блока со склеенным абзацем: склейки нет — заголовок
// рендерится отдельно (первый блок по правилу лида → жирный <p>), абзац —
// своим <p>; решётки не остаются в тексте.
static void test_wp_sink_heading_start_keeps_paragraph_out_of_h3() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.body_rewritten =
        "## Заголовок раздела\nАбзац после заголовка с деталями.";
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    // Первый блок — лид: жирный абзац, не h3.
    TEST_ASSERT(req.find("<p><strong>Заголовок раздела</strong></p>")
                != std::string::npos);
    // Абзац рендерится отдельным <p>, без <br>-склейки с заголовком.
    TEST_ASSERT(req.find("<p>Абзац после заголовка") != std::string::npos);
    TEST_ASSERT(req.find("Заголовок раздела<br>") == std::string::npos);
    TEST_ASSERT(req.find("##") == std::string::npos);
}

REGISTER_TEST(test_wp_sink_heading_start_keeps_paragraph_out_of_h3);

// 7.1: 401 (неверный пароль/пользователь) → неуспех, без бесконечных ретраев.
static void test_wp_sink_unauthorized_401() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(401, "{\"code\":\"rest_forbidden\"}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    TEST_ASSERT_FALSE(sink->write(make_article()));
    TEST_ASSERT_EQUAL(srv.request_count(), 1);   // без ретраев по умолчанию
}

// 7.1: 403 (нет прав edit_posts) и 400 (невалидное тело) → неуспех.
static void test_wp_sink_forbidden_and_bad_request() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(403, "{\"code\":\"rest_forbidden\"}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    TEST_ASSERT_FALSE(sink->write(make_article()));

    srv.stop();
    TEST_ASSERT_TRUE(srv.start(400, "{\"code\":\"rest_invalid\"}"));
    Storage storage2;
    const auto sink2 = make_wordpress_sink(
        make_config(srv.base_url()), storage2, nullptr);
    TEST_ASSERT_FALSE(sink2->write(make_article()));
}

// 7.1: сеть нестабильна (503) → ретраи по max_retries, затем неуспех.
static void test_wp_sink_retries_on_failure() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(503, "try later"));

    SinkConfig cfg = make_config(srv.base_url());
    cfg.params["max_retries"] = 2;
    cfg.params["retry_delay_ms"] = 0;

    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_FALSE(sink->write(make_article()));
    TEST_ASSERT_EQUAL(srv.request_count(), 3);   // 1 + 2 ретрая
}

// Пропуск при пустом рерайте (worker помечает Error, а не шлёт пустоту).
static void test_wp_sink_empty_rewrite() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":1}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.title_rewritten.clear();
    TEST_ASSERT_FALSE(sink->write(a));
    TEST_ASSERT_EQUAL(srv.request_count(), 0);   // запрос не ушёл
}

// Валидация обязательных параметров (site_url/username/app_password).
static void test_wp_sink_missing_config() {
    Storage storage;
    SinkConfig cfg = make_config("");   // пустой site_url
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_FALSE(sink->write(make_article()));
}

REGISTER_TEST(test_wp_sink_created_201);
REGISTER_TEST(test_wp_sink_unauthorized_401);
REGISTER_TEST(test_wp_sink_forbidden_and_bad_request);
REGISTER_TEST(test_wp_sink_retries_on_failure);
REGISTER_TEST(test_wp_sink_empty_rewrite);
REGISTER_TEST(test_wp_sink_missing_config);

// Произвольный тип записи (custom post type): endpoint строится по slug.
static void test_wp_sink_custom_post_type() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":55}"));

    SinkConfig cfg = make_config(srv.base_url());
    cfg.params["post_type"] = "product";
    Json pcats = Json::array(); pcats.push(static_cast<int64_t>(7));
    cfg.params["categories"] = pcats;
    Json ptags = Json::array(); ptags.push(static_cast<int64_t>(9));
    cfg.params["tags"] = ptags;

    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_TRUE(sink->write(make_article()));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("POST /wp-json/wp/v2/product") != std::string::npos);
    // Категории/теги шлются для произвольного типа (если CPT их поддерживает).
    TEST_ASSERT(req.find("\"categories\"") != std::string::npos);
    TEST_ASSERT(req.find("\"tags\"") != std::string::npos);
}

// Стандартные «страницы» (pages) не принимают категории/теги → не шлём их.
static void test_wp_sink_pages_skips_taxonomy() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":77}"));

    SinkConfig cfg = make_config(srv.base_url());
    cfg.params["post_type"] = "pages";
    Json pcats = Json::array(); pcats.push(static_cast<int64_t>(3));
    cfg.params["categories"] = pcats;
    Json ptags = Json::array(); ptags.push(static_cast<int64_t>(4));
    cfg.params["tags"] = ptags;

    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_TRUE(sink->write(make_article()));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("POST /wp-json/wp/v2/pages") != std::string::npos);
    TEST_ASSERT(req.find("\"categories\"") == std::string::npos);
    TEST_ASSERT(req.find("\"tags\"") == std::string::npos);
}

REGISTER_TEST(test_wp_sink_custom_post_type);
REGISTER_TEST(test_wp_sink_pages_skips_taxonomy);

// Динамическая таксономия (categories_ru/tags_ru) из статьи резолвится в WP и
// проставляется в создаваемом посте. Тестовый сервер не различает GET/POST на
// одном пути, поэтому поиск и создание оба возвращают {"id":N} — этого
// достаточно, чтобы эмулировать «термин создан и получил id».
static void test_wp_sink_assigns_dynamic_taxonomy() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));
    srv.add_route("/wp-json/wp/v2/categories", "{\"id\":11}");
    srv.add_route("/wp-json/wp/v2/tags", "{\"id\":22}");

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.categories_ru = {"Мир > Европа"};
    a.tags_ru = {"Евросоюз", "саммит"};
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("\"categories\":[11]") != std::string::npos);
    TEST_ASSERT(req.find("\"tags\":[22]") != std::string::npos);
}

// При taxonomy_auto_assign=false динамическая таксономия не шлётся в WP.
static void test_wp_sink_skips_dynamic_taxonomy_when_disabled() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    SinkConfig cfg = make_config(srv.base_url());
    cfg.params["taxonomy_auto_assign"] = false;
    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    Article a = make_article();
    a.categories_ru = {"Мир > Европа"};
    a.tags_ru = {"Евросоюз"};
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    // В теле поста не должно быть проставленной таксономии (в URL-ах поиска
    // кавычек нет — проверяем именно поле JSON-тела).
    TEST_ASSERT(req.find("\"categories\":") == std::string::npos);
    TEST_ASSERT(req.find("\"tags\":") == std::string::npos);
}

REGISTER_TEST(test_wp_sink_assigns_dynamic_taxonomy);
REGISTER_TEST(test_wp_sink_skips_dynamic_taxonomy_when_disabled);

// При успешной заливке картинки в медиабиблиотеку WP она отдаётся через поле
// featured_media, а в текст НЕ дублируется инлайн-<img>. В теле поста при этом
// обязана быть ссылка на источник.
static void test_wp_sink_success_uses_featured_media_and_source_link() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    // Абсолютный URL картинки (на локальном сервере, чтобы не лезть в сеть).
    const std::string img = srv.base_url() + "/img.jpg";
    a.source_image = img;
    TEST_ASSERT_TRUE(sink->write(a));

    // last_request накапливает ВСЕ запросы, поэтому тело поста тоже внутри.
    const std::string req = srv.last_request();
    // картинка отдаётся через featured_media, а не инлайн-<img>.
    TEST_ASSERT(req.find("\"featured_media\"") != std::string::npos);
    TEST_ASSERT(req.find("<img") == std::string::npos);
    // ссылка на источник в конце контента.
    TEST_ASSERT(req.find("Источник: <a href=") != std::string::npos);
    TEST_ASSERT(req.find("example.com</a>") != std::string::npos);
}

// При сбое заливки картинки в медиатеку (исходник недоступен) плагин
// откатывается на инлайн-<img> в теле поста, чтобы пост не остался без фото.
// Ссылка на источник при этом тоже присутствует.
static void test_wp_sink_fallback_inline_image_on_upload_failure() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    // Исходник картинки недоступен — заливка в медиатеку WP упадёт, ожидаем
    // инлайн-вставку в теле поста.
    a.source_image = "http://127.0.0.1:1/unreachable.jpg";
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    // hero-картинка встроена в контент как запасной вариант.
    TEST_ASSERT(req.find("<img") != std::string::npos);
    TEST_ASSERT(req.find("unreachable.jpg") != std::string::npos);
    // ссылка на источник в конце контента.
    TEST_ASSERT(req.find("Источник: <a href=") != std::string::npos);
    TEST_ASSERT(req.find("example.com</a>") != std::string::npos);
}

// Дата публикации оригинала попадает в тело опубликованного поста.
static void test_wp_sink_includes_original_date() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.published_at = 1755000000;   // 2025-08-12T12:00:00Z
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("Дата оригинала: 2025-08-12T12:00:00Z") !=
                std::string::npos);
}

REGISTER_TEST(test_wp_sink_success_uses_featured_media_and_source_link);
REGISTER_TEST(test_wp_sink_fallback_inline_image_on_upload_failure);
REGISTER_TEST(test_wp_sink_includes_original_date);

// Учётные данные берутся из params профиля (приоритет); .env — общий
// fallback для старых конфигураций без creds в профиле.
static void test_wp_sink_credentials_params_priority() {
    const std::string dir = "./nr_wp_env_test";
    Storage storage;
    TEST_ASSERT_TRUE(storage.init(dir));
    const std::string env_path = storage.root() + "/.env";
    dotenv_write(env_path, kNewsRewriterWpUser, "envuser");
    dotenv_write(env_path, kNewsRewriterWpPass, "envpass");

    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":9}"));

    // В params — creds профиля; sink должен использовать именно их.
    SinkConfig cfg = make_config(srv.base_url(), "paramsuser", "paramspass");
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_TRUE(sink->write(make_article()));

    const std::string req = srv.last_request();
    const std::string expected = "Authorization: Basic " +
                                 base64_encode("paramsuser:paramspass");
    TEST_ASSERT(req.find(expected) != std::string::npos);
    TEST_ASSERT(req.find(base64_encode("envuser:envpass")) ==
                 std::string::npos);
}

// Пустые creds в профиле → fallback к .env.
static void test_wp_sink_credentials_env_fallback() {
    const std::string dir = "./nr_wp_env_test";
    Storage storage;
    TEST_ASSERT_TRUE(storage.init(dir));
    const std::string env_path = storage.root() + "/.env";
    dotenv_write(env_path, kNewsRewriterWpUser, "envuser");
    dotenv_write(env_path, kNewsRewriterWpPass, "envpass");

    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":10}"));

    SinkConfig cfg = make_config(srv.base_url(), "", "");
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_TRUE(sink->write(make_article()));

    const std::string req = srv.last_request();
    const std::string expected = "Authorization: Basic " +
                                 base64_encode("envuser:envpass");
    TEST_ASSERT(req.find(expected) != std::string::npos);
}

REGISTER_TEST(test_wp_sink_credentials_params_priority);
REGISTER_TEST(test_wp_sink_credentials_env_fallback);

// Phase 5/7: при наличии SEO-полей плагин шлёт namespace-ключи nr_seo_* и
// оптимизированный slug в WordPress (без зависимости от Yoast/RankMath).
static void test_wp_sink_seo_meta_nr_keys_and_slug() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);

    Article a = make_article();
    a.seo_focus_keyword = "ключевая фраза";
    a.seo_meta_description = "Мета-описание статьи про ключевую фразу.";
    a.seo_title = "SEO заголовок про ключевую фразу";
    a.seo_slug = "klyuchevaya-fraza";

    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("\"nr_seo_keyword\":\"ключевая фраза\"") != std::string::npos);
    TEST_ASSERT(req.find("\"nr_seo_description\":\"Мета-описание статьи про ключевую фразу.\"")
                != std::string::npos);
    TEST_ASSERT(req.find("\"nr_seo_title\":\"SEO заголовок про ключевую фразу\"")
                != std::string::npos);
    TEST_ASSERT(req.find("\"slug\":\"klyuchevaya-fraza\"") != std::string::npos);
}

REGISTER_TEST(test_wp_sink_seo_meta_nr_keys_and_slug);

// Внешние ссылки оригинала: по умолчанию публикуется только ОДНА ссылка на
// первоисточник (помечена nofollow/noindex), а не весь список «Источники».
static void test_wp_sink_primary_source_only() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    Storage storage;
    const auto sink = make_wordpress_sink(
        make_config(srv.base_url()), storage, nullptr);
    Article a = make_article();
    a.external_links = {
        {"https://t.me/channel", "Телеграм-канал", false},
        {"https://www.spvo.ru/activity/meropr/2026/4993.html",
         "провела проверку", true},
        {"https://other.example/page", "Случайный сайт", false},
    };
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    // Блока со всеми ссылками больше нет.
    TEST_ASSERT(req.find("Источники:") == std::string::npos);
    TEST_ASSERT(req.find("t.me") == std::string::npos);
    TEST_ASSERT(req.find("other.example") == std::string::npos);
    // Первоисточник — одна строка после статьи. Кавычки внутри JSON-значения
    // приходят на провод экранированными (\").
    TEST_ASSERT(req.find("Первоисточник: <a href=\\\"https://www.spvo.ru/"
                         "activity/meropr/2026/4993.html\\\"")
                != std::string::npos);
    TEST_ASSERT(req.find("spvo.ru</a>") != std::string::npos);
}

REGISTER_TEST(test_wp_sink_primary_source_only);

// external_links_mode=all возвращает прежний блок «Источники» со списком.
static void test_wp_sink_external_links_mode_all() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));

    SinkConfig cfg = make_config(srv.base_url());
    cfg.params["external_links_mode"] = "all";
    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    Article a = make_article();
    a.external_links = {
        {"https://a.example/1", "Первый источник", true},
        {"https://b.example/2", "Второй сайт", false},
    };
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("Источники:</strong>") != std::string::npos);
    TEST_ASSERT(req.find("b.example/2") != std::string::npos);
}

REGISTER_TEST(test_wp_sink_external_links_mode_all);

// Внутренняя перелинковка: если в тексте упоминается тема похожей записи
// (по словам заголовка), ссылка встраивается прямо в текст, а не в блок
// «Читайте также».
static void test_wp_sink_inline_internal_link() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));
    // GET-поиск похожих по тегу; POST-создание остаётся на fallback (201).
    srv.add_route_method(
        "GET", "/wp-json/wp/v2/posts",
        "[{\"title\":{\"rendered\":\"Скорая помощь получила новые "
        "автомобили\"},\"link\":\"https://site.example/skoraya/\"}]");

    SinkConfig cfg = make_config(srv.base_url());
    Json tags = Json::array(); tags.push(static_cast<int64_t>(7));
    cfg.params["tags"] = tags;
    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);

    Article a = make_article();
    a.link_internal_related = true;
    a.body_rewritten =
        "Водитель скорой помощи рассказал о новой смене.\n\n"
        "Второй абзац без упоминаний.";
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("<a href=\\\"https://site.example/skoraya/\\\" "
                         "target=\\\"_blank\\\" rel=\\\"noopener\\\">скорой "
                         "помощи</a>") != std::string::npos);
    // Блок не добавляется, когда ссылка встроена в текст.
    TEST_ASSERT(req.find("Читайте также") == std::string::npos);
}

REGISTER_TEST(test_wp_sink_inline_internal_link);

// Если упоминания темы похожей записи в тексте нет — запись уходит в блок
// «Читайте также» (фолбэк прежнего поведения).
static void test_wp_sink_related_fallback_block() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));
    srv.add_route_method(
        "GET", "/wp-json/wp/v2/posts",
        "[{\"title\":{\"rendered\":\"Скорая помощь получила новые "
        "автомобили\"},\"link\":\"https://site.example/skoraya/\"}]");

    SinkConfig cfg = make_config(srv.base_url());
    Json tags = Json::array(); tags.push(static_cast<int64_t>(7));
    cfg.params["tags"] = tags;
    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);

    Article a = make_article();
    a.link_internal_related = true;
    a.body_rewritten = "Текст совсем о другом: о городском парке и фонтанах.";
    TEST_ASSERT_TRUE(sink->write(a));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("Читайте также:") != std::string::npos);
    TEST_ASSERT(req.find("<li><a href=\\\"https://site.example/skoraya/\\\"")
                != std::string::npos);
}

REGISTER_TEST(test_wp_sink_related_fallback_block);

// Проверка подключения: 200 + имя пользователя.
static void test_wp_check_connection_ok() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(200, "{\"name\":\"Test User\"}"));
    const std::string res = wordpress_check_connection(
        srv.base_url(), "u", "p");
    TEST_ASSERT(res.rfind("OK", 0) == 0);
    TEST_ASSERT(res.find("Test User") != std::string::npos);
}

// Проверка подключения: 401 → ошибка авторизации.
static void test_wp_check_connection_unauthorized() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(401, "{\"code\":\"rest_forbidden\"}"));
    const std::string res = wordpress_check_connection(
        srv.base_url(), "u", "bad");
    TEST_ASSERT(res.find("ошибка авторизации") != std::string::npos);
}

// Проверка подключения: не заданы параметры.
static void test_wp_check_connection_missing() {
    const std::string res = wordpress_check_connection("", "", "");
    TEST_ASSERT(res.find("не заданы") != std::string::npos);
}

REGISTER_TEST(test_wp_check_connection_ok);
REGISTER_TEST(test_wp_check_connection_unauthorized);
REGISTER_TEST(test_wp_check_connection_missing);

// Локальный файл картинки (например сгенерированная иллюстрация):
// upload_media читает байты с диска, а не скачивает URL.
static void test_wp_sink_uploads_local_image_file() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));
    srv.add_route_method(
        "POST", "/wp-json/wp/v2/media",
        "{\"id\":77,\"source_url\":\"https://example.com/media/pic.png\"}",
        "application/json", 201);
    srv.add_route_method("POST", "/wp-json/wp/v2/posts", "{\"id\":123}",
                         "application/json", 201);

    const std::string png =
        std::string("\x89PNG\r\n\x1a\n", 8) + "LOCAL-IMAGE-BYTES";
    const std::string path =
        (std::filesystem::temp_directory_path() /
         "wp_sink_local_image.png").string();
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(png.data(), static_cast<std::streamsize>(png.size()));
    }

    SinkConfig cfg = make_config(srv.base_url());
    cfg.params["featured_image"] = path;
    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_TRUE(sink->write(make_article()));

    const std::string req = srv.last_request();
    TEST_ASSERT(req.find("POST /wp-json/wp/v2/media") != std::string::npos);
    TEST_ASSERT(req.find("Content-Type: image/png") != std::string::npos);
    TEST_ASSERT(req.find("LOCAL-IMAGE-BYTES") != std::string::npos);
    TEST_ASSERT(req.find("filename=\"wp_sink_local_image.png\"") !=
                std::string::npos);

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

REGISTER_TEST(test_wp_sink_uploads_local_image_file);

// Явно заданная обложка не залилась → пост не создаётся (иначе агент
// рапортует успех, а на сайте нет иллюстрации).
static void test_wp_sink_stops_when_featured_image_upload_fails() {
    MiniHttpServer srv;
    TEST_ASSERT_TRUE(srv.start(201, "{\"id\":123}"));
    srv.add_route_method(
        "POST", "/wp-json/wp/v2/media",
        "{\"code\":\"rest_upload_unknown_error\",\"message\":\"no write\"}",
        "application/json", 500);

    const std::string png = std::string("\x89PNG\r\n\x1a\n", 8) + "BAD-IMAGE";
    const std::string path =
        (std::filesystem::temp_directory_path() /
         "wp_sink_bad_image.png").string();
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out.write(png.data(), static_cast<std::streamsize>(png.size()));
    }

    SinkConfig cfg = make_config(srv.base_url());
    cfg.params["featured_image"] = path;
    Storage storage;
    const auto sink = make_wordpress_sink(cfg, storage, nullptr);
    TEST_ASSERT_FALSE(sink->write(make_article()));
    TEST_ASSERT(srv.last_request().find("POST /wp-json/wp/v2/posts") ==
                std::string::npos);

    std::error_code ec;
    std::filesystem::remove(path, ec);
}

REGISTER_TEST(test_wp_sink_stops_when_featured_image_upload_fails);
