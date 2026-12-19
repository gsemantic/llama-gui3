#include "../../include/core/base64.h"
#include "../../include/core/image_service.h"
#include "../../include/core/image_usage.h"
#include "../../include/core/net_utils.h"
#include "../../include/core/settings.h"
#include "../../include/core/sha256.h"
#include "../test_framework.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

using namespace llama_gui::core;

namespace fs = std::filesystem;

namespace {

/* 3x2 PNG, сгенерирован заранее: валидная сигнатура и IHDR с размерами.
 * Тест не рисует картинку, ему важно, что разбор идёт по содержимому. */
const char* const kPngB64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAIAAAASFvFNAAAAEElEQVR4nGP4z8AAQQxwFgBB0gX7"
    "h/C5SAAAAABJRU5ErkJggg==";

std::string png_bytes() {
    std::string out;
    TEST_ASSERT_TRUE(base64_decode(kPngB64, out));
    return out;
}

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("llama_gui_image_test_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

ImageServiceConfig base_config(const TempDir& dir) {
    ImageServiceConfig c;
    c.enabled = true;
    c.provider_name = "Fake";
    c.endpoint_url = "https://example.invalid/v1";
    c.model_id = "fake-image";
    c.api_key = "secret";
    c.output_dir = dir.path.string();
    c.timeout_ms = 1000;
    return c;
}

ImageHttpResponse response(long status, const std::string& body) {
    ImageHttpResponse r;
    r.ok = true;
    r.status = status;
    r.body = body;
    return r;
}

std::string b64_response() {
    return std::string(R"({"data":[{"b64_json":")") + kPngB64 + R"("}]})";
}

ImageRequest simple_request(const std::string& prompt = "a red dot") {
    ImageRequest r;
    r.prompt = prompt;
    r.size = "3x2";
    return r;
}

std::string write_png(const TempDir& dir, const std::string& name = "ref.png") {
    const fs::path path = dir.path / name;
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    const std::string bytes = png_bytes();
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    return path.string();
}

ImageRequest reference_request(ImageReference::Source source,
                               const std::string& value) {
    ImageRequest r = simple_request();
    r.reference.source = source;
    if (source == ImageReference::Source::path) {
        r.reference.path = value;
    } else {
        r.reference.url = value;
    }
    return r;
}

}  // namespace

void test_sha256_vectors() {
    TEST_ASSERT_EQUAL(sha256_hex(""),
                      std::string("e3b0c44298fc1c149afbf4c8996fb924"
                                  "27ae41e4649b934ca495991b7852b855"));
    TEST_ASSERT_EQUAL(sha256_hex("abc"),
                      std::string("ba7816bf8f01cfea414140de5dae2223"
                                  "b00361a396177a9cb410ff61f20015ad"));
}

void test_parse_request_json() {
    ImageRequest r;
    std::string error;
    TEST_ASSERT_TRUE(ImageService::parse_request_json(
        R"({"prompt":"cat","size":"512x512","n":1})", r, error));
    TEST_ASSERT_EQUAL(r.prompt, std::string("cat"));
    TEST_ASSERT_EQUAL(r.size, std::string("512x512"));

    TEST_ASSERT_FALSE(ImageService::parse_request_json(R"({"size":"1x1"})", r, error));
    TEST_ASSERT_TRUE(error.find("prompt") != std::string::npos);

    TEST_ASSERT_FALSE(ImageService::parse_request_json("not json", r, error));
    TEST_ASSERT_FALSE(ImageService::parse_request_json(R"({"prompt":"  "})", r, error));
}

void test_images_endpoint() {
    TEST_ASSERT_EQUAL(ImageService::images_endpoint("https://x/v1/"),
                      std::string("https://x/v1/images/generations"));
    TEST_ASSERT_EQUAL(ImageService::images_endpoint("https://x/v1"),
                      std::string("https://x/v1/images/generations"));
    TEST_ASSERT_EQUAL(
        ImageService::images_endpoint("https://x/v1/images/generations"),
        std::string("https://x/v1/images/generations"));
    /* Профиль мог хранить полный chat-endpoint: хвост снимается, иначе
     * получилось бы .../chat/completions/images/generations. */
    TEST_ASSERT_EQUAL(
        ImageService::images_endpoint("https://x/v1/chat/completions"),
        std::string("https://x/v1/images/generations"));
}

void test_cloudflare_native_json_image() {
    TempDir dir;
    auto config = base_config(dir);
    config.provider_name = "cloudflare";
    config.endpoint_url =
        "https://api.cloudflare.com/client/v4/accounts/acct123/ai/v1";
    config.model_id = "@cf/black-forest-labs/flux-1-schnell";

    ImageHttpRequest captured;
    ImageService service(
        config,
        [&captured](const ImageHttpRequest& req, const std::atomic<bool>*) {
            captured = req;
            return response(200, std::string(R"({"result":{"image":")") +
                                     kPngB64 + R"("},"success":true})");
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_EQUAL(
        captured.url,
        std::string("https://api.cloudflare.com/client/v4/accounts/acct123/"
                    "ai/run/@cf/black-forest-labs/flux-1-schnell"));
    TEST_ASSERT_TRUE(captured.post);
    TEST_ASSERT_TRUE(captured.body.find("\"prompt\"") != std::string::npos);
    // OpenAI-поля в нативный Cloudflare-запрос не попадают.
    TEST_ASSERT_TRUE(captured.body.find("response_format") == std::string::npos);
    TEST_ASSERT_TRUE(captured.body.find("\"model\"") == std::string::npos);
    TEST_ASSERT_EQUAL(result.files.size(), std::size_t(1));
    TEST_ASSERT_EQUAL(result.files[0].media_type, std::string("image/png"));
}

void test_cloudflare_native_binary_image() {
    TempDir dir;
    auto config = base_config(dir);
    config.provider_name = "cloudflare";
    config.endpoint_url =
        "https://api.cloudflare.com/client/v4/accounts/acct123/ai/v1";
    config.model_id = "@cf/stabilityai/stable-diffusion-xl-base-1.0";

    ImageService service(config,
                         [](const ImageHttpRequest&, const std::atomic<bool>*) {
                             return response(200, png_bytes());
                         });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_EQUAL(result.files.size(), std::size_t(1));
    TEST_ASSERT_EQUAL(result.files[0].media_type, std::string("image/png"));
}

void test_cloudflare_native_rejects_reference() {
    TempDir dir;
    auto config = base_config(dir);
    config.provider_name = "cloudflare";
    config.endpoint_url =
        "https://api.cloudflare.com/client/v4/accounts/acct123/ai/v1";
    config.model_id = "@cf/black-forest-labs/flux-1-schnell";

    int calls = 0;
    ImageService service(config,
                         [&calls](const ImageHttpRequest&,
                                  const std::atomic<bool>*) {
                             ++calls;
                             return response(200, png_bytes());
                         });
    const ImageResult result = service.generate(
        reference_request(ImageReference::Source::path, write_png(dir)));
    TEST_ASSERT_FALSE(result.ok);
    TEST_ASSERT_EQUAL(result.code, std::string("bad_request"));
    TEST_ASSERT_EQUAL(calls, 0);
}

void test_normalize_api_base_url() {
    TEST_ASSERT_EQUAL(normalize_api_base_url(" https://x/v1/chat/completions "),
                      std::string("https://x/v1"));
    TEST_ASSERT_EQUAL(normalize_api_base_url("https://x/v1/"),
                      std::string("https://x/v1"));
    TEST_ASSERT_EQUAL(normalize_api_base_url("https://x/v1"),
                      std::string("https://x/v1"));
    TEST_ASSERT_EQUAL(normalize_api_base_url("https://x/v1/images/generations"),
                      std::string("https://x/v1/images/generations"));
}

void test_disabled_makes_no_request() {
    TempDir dir;
    auto config = base_config(dir);
    config.enabled = false;
    int calls = 0;
    ImageService service(config, [&calls](const ImageHttpRequest&, const std::atomic<bool>*) {
        ++calls;
        return response(200, b64_response());
    });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_FALSE(result.ok);
    TEST_ASSERT_EQUAL(result.code, std::string("disabled"));
    TEST_ASSERT_EQUAL(calls, 0);
}

void test_generates_b64_image_with_metadata() {
    TempDir dir;
    auto config = base_config(dir);
    config.price_per_image = 0.02;
    std::string seen_url;
    std::string seen_auth;
    std::string seen_body;

    ImageService service(config,
        [&](const ImageHttpRequest& req, const std::atomic<bool>*) {
            seen_url = req.url;
            seen_auth = req.authorization;
            seen_body = req.body;
            return response(200, b64_response());
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_EQUAL(seen_url, std::string("https://example.invalid/v1/images/generations"));
    TEST_ASSERT_EQUAL(seen_auth, std::string("Bearer secret"));
    TEST_ASSERT_TRUE(seen_body.find("\"model\":\"fake-image\"") != std::string::npos);
    TEST_ASSERT_TRUE(seen_body.find("\"prompt\":\"a red dot\"") != std::string::npos);
    TEST_ASSERT_TRUE(seen_body.find("\"response_format\":\"b64_json\"") !=
                     std::string::npos);
    TEST_ASSERT_TRUE(seen_body.find("\"image\"") == std::string::npos);

    TEST_ASSERT_EQUAL(result.files.size(), size_t(1));
    TEST_ASSERT_EQUAL(result.files[0].media_type, std::string("image/png"));
    TEST_ASSERT_EQUAL(result.files[0].width, 3);
    TEST_ASSERT_EQUAL(result.files[0].height, 2);
    TEST_ASSERT_TRUE(fs::exists(result.files[0].path));
    TEST_ASSERT_TRUE(fs::exists(result.files[0].path + ".json"));

    TEST_ASSERT_TRUE(result.cost_usd.has_value());
    TEST_ASSERT_TRUE(*result.cost_usd == 0.02);
    TEST_ASSERT_EQUAL(result.price_source, std::string("override"));
    TEST_ASSERT_TRUE(service.session_cost_usd() == 0.02);
}

void test_downloads_url_without_leaking_key() {
    TempDir dir;
    auto config = base_config(dir);
    bool saw_get = false;

    ImageService service(config,
        [&](const ImageHttpRequest& req, const std::atomic<bool>*) {
            if (req.post) {
                TEST_ASSERT_EQUAL(req.authorization, std::string("Bearer secret"));
                return response(200,
                    R"({"data":[{"url":"https://cdn.example/image.png"}]})");
            }
            saw_get = true;
            TEST_ASSERT_EQUAL(req.authorization, std::string());
            TEST_ASSERT_EQUAL(req.url, std::string("https://cdn.example/image.png"));
            return response(200, png_bytes());
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_TRUE(saw_get);
    TEST_ASSERT_EQUAL(result.files.size(), size_t(1));
}

/* Agnes отдаёт {"url":"...","b64_json":""}: пустой base64 не должен
 * считаться изображением и перекрывать рабочую ссылку. */
void test_empty_b64_falls_back_to_url() {
    TempDir dir;
    ImageService service(base_config(dir),
        [](const ImageHttpRequest& req, const std::atomic<bool>*) {
            if (req.post) {
                return response(
                    200,
                    R"({"data":[{"url":"https://cdn.example/i.png","b64_json":"","revised_prompt":""}],"created":1})");
            }
            return response(200, png_bytes());
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_EQUAL(result.files.size(), size_t(1));
    TEST_ASSERT_EQUAL(result.files[0].media_type, std::string("image/png"));
}

/* Журнал пишет только реальные вызовы провайдера: кэш-попадание денег не
 * стоит и записи не добавляет. Неизвестная цена — запись с price_known=false,
 * а не нулевая стоимость. */
void test_usage_ledger_records_paid_calls_only() {
    TempDir dir;
    ImageUsageLedger ledger;
    auto config = base_config(dir);
    config.price_per_image = 0.02;
    int calls = 0;
    ImageService service(config,
        [&calls](const ImageHttpRequest&, const std::atomic<bool>*) {
            ++calls;
            return response(200, b64_response());
        }, {}, &ledger);

    TEST_ASSERT_TRUE(service.generate(simple_request()).ok);
    auto records = ledger.snapshot();
    TEST_ASSERT_EQUAL(records.size(), size_t(1));
    TEST_ASSERT_EQUAL(records[0].count, 1);
    TEST_ASSERT_TRUE(records[0].price_known);
    TEST_ASSERT_TRUE(records[0].total_cost == 0.02);
    TEST_ASSERT_EQUAL(records[0].price_source, std::string("override"));
    TEST_ASSERT_TRUE(ledger.session_cost_usd() == service.session_cost_usd());

    TEST_ASSERT_TRUE(service.generate(simple_request()).ok);
    TEST_ASSERT_EQUAL(calls, 1);
    TEST_ASSERT_EQUAL(ledger.snapshot().size(), size_t(1));

    ImageService unknown(base_config(dir),
        [](const ImageHttpRequest&, const std::atomic<bool>*) {
            return response(200, b64_response());
        }, {}, &ledger);
    TEST_ASSERT_TRUE(unknown.generate(simple_request("another prompt")).ok);
    records = ledger.snapshot();
    TEST_ASSERT_EQUAL(records.size(), size_t(2));
    TEST_ASSERT_FALSE(records[1].price_known);
    TEST_ASSERT_TRUE(records[1].total_cost == 0.0);
}

void test_dedupes_without_request() {
    TempDir dir;
    auto config = base_config(dir);
    config.price_per_image = 0.02;

    ImageService first(config,
        [](const ImageHttpRequest&, const std::atomic<bool>*) {
            return response(200, b64_response());
        });
    TEST_ASSERT_TRUE(first.generate(simple_request()).ok);

    int calls = 0;
    ImageService second(config,
        [&calls](const ImageHttpRequest&, const std::atomic<bool>*) {
            ++calls;
            return response(200, b64_response());
        });
    const ImageResult cached = second.generate(simple_request());
    TEST_ASSERT_TRUE(cached.ok);
    TEST_ASSERT_EQUAL(calls, 0);
    TEST_ASSERT_TRUE(cached.cost_usd.has_value());
    TEST_ASSERT_TRUE(*cached.cost_usd == 0.0);
    TEST_ASSERT_EQUAL(cached.price_source, std::string("cached"));
    TEST_ASSERT_TRUE(second.session_cost_usd() == 0.0);
}

void test_force_regenerates() {
    TempDir dir;
    auto config = base_config(dir);
    config.price_per_image = 0.02;
    ImageService service(config,
        [](const ImageHttpRequest&, const std::atomic<bool>*) {
            return response(200, b64_response());
        });
    TEST_ASSERT_TRUE(service.generate(simple_request()).ok);

    ImageRequest again = simple_request();
    again.force = true;
    int calls = 0;
    ImageService other(config,
        [&calls](const ImageHttpRequest&, const std::atomic<bool>*) {
            ++calls;
            return response(200, b64_response());
        });
    TEST_ASSERT_TRUE(other.generate(again).ok);
    TEST_ASSERT_EQUAL(calls, 1);
}

void test_catalog_price_when_no_override() {
    TempDir dir;
    auto config = base_config(dir);
    ImageService service(config,
        [](const ImageHttpRequest&, const std::atomic<bool>*) {
            return response(200, b64_response());
        },
        [](const std::string& endpoint, const std::string& model)
            -> std::optional<double> {
            TEST_ASSERT_EQUAL(endpoint, std::string("https://example.invalid/v1"));
            TEST_ASSERT_EQUAL(model, std::string("fake-image"));
            return 0.5;
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_TRUE(result.cost_usd.has_value());
    TEST_ASSERT_TRUE(*result.cost_usd == 0.5);
    TEST_ASSERT_EQUAL(result.price_source, std::string("catalog"));
}

void test_unknown_price_is_null_not_zero() {
    TempDir dir;
    ImageService service(base_config(dir),
        [](const ImageHttpRequest&, const std::atomic<bool>*) {
            return response(200, b64_response());
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_FALSE(result.cost_usd.has_value());
    TEST_ASSERT_EQUAL(result.price_source, std::string("unknown"));
}

void test_require_known_price_refuses() {
    TempDir dir;
    auto config = base_config(dir);
    config.require_known_price = true;
    int calls = 0;
    ImageService service(config,
        [&calls](const ImageHttpRequest&, const std::atomic<bool>*) {
            ++calls;
            return response(200, b64_response());
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_FALSE(result.ok);
    TEST_ASSERT_EQUAL(result.code, std::string("unknown_price"));
    TEST_ASSERT_EQUAL(calls, 0);
}

void test_session_budget() {
    TempDir dir;
    auto config = base_config(dir);
    config.price_per_image = 0.02;
    config.max_cost_per_session = 0.03;
    ImageService service(config,
        [](const ImageHttpRequest&, const std::atomic<bool>*) {
            return response(200, b64_response());
        });

    TEST_ASSERT_TRUE(service.generate(simple_request("one")).ok);
    const ImageResult second = service.generate(simple_request("two"));
    TEST_ASSERT_FALSE(second.ok);
    TEST_ASSERT_EQUAL(second.code, std::string("quota"));
}

void test_provider_status_mapping() {
    TempDir dir;
    auto config = base_config(dir);
    const auto run = [&](long status) {
        ImageService service(config,
            [status](const ImageHttpRequest&, const std::atomic<bool>*) {
                return response(status, R"({"error":{"message":"nope"}})");
            });
        return service.generate(simple_request());
    };

    TEST_ASSERT_EQUAL(run(401).code, std::string("denied"));
    TEST_ASSERT_EQUAL(run(429).code, std::string("quota"));
    TEST_ASSERT_EQUAL(run(500).code, std::string("provider_error"));
    TEST_ASSERT_TRUE(run(500).error.find("nope") != std::string::npos);
}

void test_unsupported_payload_is_error() {
    TempDir dir;
    std::string text_b64;
    text_b64 = "aGVsbG8=";  // "hello"
    ImageService service(base_config(dir),
        [&text_b64](const ImageHttpRequest&, const std::atomic<bool>*) {
            return response(200, std::string(R"({"data":[{"b64_json":")") +
                                     text_b64 + R"("}]})");
        });

    const ImageResult result = service.generate(simple_request());
    TEST_ASSERT_FALSE(result.ok);
    TEST_ASSERT_EQUAL(result.code, std::string("provider_error"));
    TEST_ASSERT_TRUE(fs::directory_iterator(dir.path) == fs::directory_iterator());
}

void test_cancel_before_start() {
    TempDir dir;
    int calls = 0;
    ImageService service(base_config(dir),
        [&calls](const ImageHttpRequest&, const std::atomic<bool>*) {
            ++calls;
            return response(200, b64_response());
        });
    std::atomic<bool> cancel{true};
    const ImageResult result = service.generate(simple_request(), &cancel);
    TEST_ASSERT_FALSE(result.ok);
    TEST_ASSERT_EQUAL(result.code, std::string("cancelled"));
    TEST_ASSERT_EQUAL(calls, 0);
}

void test_path_confinement() {
    TempDir dir;
    TEST_ASSERT_TRUE(ImageService::is_within_directory(
        dir.path.string(), (dir.path / "image.png").string()));
    TEST_ASSERT_FALSE(ImageService::is_within_directory(
        dir.path.string(), (dir.path / ".." / "escape.png").string()));
    TEST_ASSERT_FALSE(ImageService::is_within_directory(
        dir.path.string(), "/etc/passwd"));
}

void test_settings_roundtrip() {
    Settings s;
    auto& image = s.image();
    image.enabled = true;
    image.provider_name = "Agnes AI";
    image.endpoint_url = "https://apihub.agnes-ai.com/v1";
    image.model_id = "agnes-image-2.5-flash";
    image.api_key_env = "CUSTOM_CLOUD_API_KEY_AGNES";
    image.output_dir = "/tmp/images";
    image.timeout_ms = 12345;
    image.price_per_image = 0.0123;
    image.max_cost_per_session = 1.5;
    image.require_known_price = true;

    Settings restored;
    TEST_ASSERT_TRUE(restored.deserialize_from_json(s.serialize_to_json()));
    TEST_ASSERT_TRUE(restored.image().enabled);
    TEST_ASSERT_EQUAL(restored.image().model_id,
                      std::string("agnes-image-2.5-flash"));
    TEST_ASSERT_EQUAL(restored.image().output_dir, std::string("/tmp/images"));
    TEST_ASSERT_EQUAL(restored.image().timeout_ms, 12345);
    TEST_ASSERT_TRUE(restored.image().price_per_image == 0.0123);
    TEST_ASSERT_TRUE(restored.image().max_cost_per_session == 1.5);
    TEST_ASSERT_TRUE(restored.image().require_known_price);
}

void test_settings_ini_roundtrip() {
    TempDir dir;
    const fs::path ini = dir.path / "settings.ini";

    Settings s;
    s.image().enabled = true;
    s.image().model_id = "agnes-image-2.0-flash";
    s.image().output_dir = (dir.path / "out").string();
    s.image().price_per_image = 0.0075;
    s.image().max_cost_per_session = 2.0;
    TEST_ASSERT_TRUE(s.save_to_ini(ini.string()));

    Settings restored;
    TEST_ASSERT_TRUE(restored.load_from_ini(ini.string()));
    TEST_ASSERT_TRUE(restored.image().enabled);
    TEST_ASSERT_EQUAL(restored.image().model_id,
                      std::string("agnes-image-2.0-flash"));
    TEST_ASSERT_TRUE(restored.image().price_per_image == 0.0075);
    TEST_ASSERT_TRUE(restored.image().max_cost_per_session == 2.0);
}

void test_parse_reference_fields() {
    ImageRequest r;
    std::string error;
    TEST_ASSERT_TRUE(ImageService::parse_request_json(
        R"({"prompt":"cat","reference_url":"https://x/i.png"})", r, error));
    TEST_ASSERT_TRUE(r.reference.source == ImageReference::Source::url);
    TEST_ASSERT_EQUAL(r.reference.url, std::string("https://x/i.png"));

    TEST_ASSERT_TRUE(ImageService::parse_request_json(
        R"({"prompt":"cat","reference_path":"/tmp/i.png"})", r, error));
    TEST_ASSERT_TRUE(r.reference.source == ImageReference::Source::path);
    TEST_ASSERT_EQUAL(r.reference.path, std::string("/tmp/i.png"));

    TEST_ASSERT_FALSE(ImageService::parse_request_json(
        R"({"prompt":"cat","reference_url":"https://x/i.png","reference_path":"/tmp/i.png"})",
        r, error));
    TEST_ASSERT_FALSE(ImageService::parse_request_json(
        R"({"prompt":"cat","reference_url":""})", r, error));
    TEST_ASSERT_FALSE(ImageService::parse_request_json(
        R"({"prompt":"cat","reference_path":""})", r, error));
    TEST_ASSERT_FALSE(ImageService::parse_request_json(
        R"({"prompt":"cat","reference_url":123})", r, error));
}

void test_reference_path_is_sent_as_data_url() {
    TempDir dir;
    const std::string ref = write_png(dir);
    auto config = base_config(dir);
    config.price_per_image = 0.02;
    std::string seen_body;

    ImageService service(config,
        [&seen_body](const ImageHttpRequest& req, const std::atomic<bool>*) {
            TEST_ASSERT_TRUE(req.post);
            seen_body = req.body;
            return response(200, b64_response());
        });

    const ImageResult result =
        service.generate(reference_request(ImageReference::Source::path, ref));
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_EQUAL(result.mode, std::string("edit"));
    TEST_ASSERT_FALSE(result.reference_sha256.empty());
    TEST_ASSERT_TRUE(seen_body.find("\"image\":\"data:image/png;base64,") !=
                     std::string::npos);

    std::ifstream meta_in(result.files[0].path + ".json");
    const std::string meta((std::istreambuf_iterator<char>(meta_in)),
                           std::istreambuf_iterator<char>());
    TEST_ASSERT_TRUE(meta.find("edit") != std::string::npos);
    TEST_ASSERT_TRUE(meta.find("reference_sha256") != std::string::npos);
    TEST_ASSERT_TRUE(meta.find("reference_source") != std::string::npos);
}

void test_reference_url_is_downloaded_without_auth() {
    TempDir dir;
    std::string seen_body;
    int gets = 0;

    ImageService service(base_config(dir),
        [&](const ImageHttpRequest& req, const std::atomic<bool>*) {
            if (!req.post) {
                ++gets;
                TEST_ASSERT_EQUAL(req.authorization, std::string());
                TEST_ASSERT_EQUAL(req.url,
                                  std::string("https://cdn.example/ref.png"));
                return response(200, png_bytes());
            }
            seen_body = req.body;
            return response(200, b64_response());
        });

    const ImageResult result = service.generate(reference_request(
        ImageReference::Source::url, "https://cdn.example/ref.png"));
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_EQUAL(gets, 1);
    TEST_ASSERT_TRUE(seen_body.find("data:image/png;base64,") !=
                     std::string::npos);
}

void test_data_url_reference_needs_no_download() {
    TempDir dir;
    int gets = 0;
    int posts = 0;
    ImageService service(base_config(dir),
        [&](const ImageHttpRequest& req, const std::atomic<bool>*) {
            if (req.post) {
                ++posts;
            } else {
                ++gets;
            }
            return response(200, b64_response());
        });

    const ImageResult result = service.generate(reference_request(
        ImageReference::Source::url,
        std::string("data:image/png;base64,") + kPngB64));
    TEST_ASSERT_TRUE(result.ok);
    TEST_ASSERT_EQUAL(gets, 0);
    TEST_ASSERT_EQUAL(posts, 1);
}

void test_bad_reference_makes_no_provider_call() {
    TempDir dir;
    int posts = 0;
    ImageService service(base_config(dir),
        [&posts](const ImageHttpRequest& req, const std::atomic<bool>*) {
            if (req.post) ++posts;
            return response(404, "nope");
        });

    const ImageResult result = service.generate(reference_request(
        ImageReference::Source::url, "https://cdn.example/missing.png"));
    TEST_ASSERT_FALSE(result.ok);
    TEST_ASSERT_EQUAL(result.code, std::string("bad_reference"));
    TEST_ASSERT_EQUAL(posts, 0);
}

void test_reference_changes_file_stem() {
    ImageRequest a = simple_request();
    a.reference.bytes = png_bytes();
    ImageRequest b = simple_request();
    b.reference.bytes = png_bytes() + "x";
    ImageRequest none = simple_request();

    TEST_ASSERT_TRUE(ImageService::file_stem(a, "m") !=
                     ImageService::file_stem(b, "m"));
    TEST_ASSERT_TRUE(ImageService::file_stem(a, "m") !=
                     ImageService::file_stem(none, "m"));
    TEST_ASSERT_EQUAL(ImageService::file_stem(a, "m"),
                      ImageService::file_stem(a, "m"));
}

/* 4xx провайдера на запрос с референсом не должен превращаться в повторную
 * генерацию без него: это была бы та самая подмена. */
void test_provider_error_with_reference_does_not_fallback() {
    TempDir dir;
    int posts = 0;
    ImageService service(base_config(dir),
        [&posts](const ImageHttpRequest& req, const std::atomic<bool>*) {
            if (req.post) {
                ++posts;
                return response(400, R"({"error":{"message":"bad image"}})");
            }
            return response(200, png_bytes());
        });

    const ImageResult result = service.generate(reference_request(
        ImageReference::Source::url, "https://cdn.example/ref.png"));
    TEST_ASSERT_FALSE(result.ok);
    TEST_ASSERT_EQUAL(posts, 1);
}

int main() {
    REGISTER_TEST(test_sha256_vectors);
    REGISTER_TEST(test_parse_request_json);
    REGISTER_TEST(test_images_endpoint);
    REGISTER_TEST(test_cloudflare_native_json_image);
    REGISTER_TEST(test_cloudflare_native_binary_image);
    REGISTER_TEST(test_cloudflare_native_rejects_reference);
    REGISTER_TEST(test_normalize_api_base_url);
    REGISTER_TEST(test_disabled_makes_no_request);
    REGISTER_TEST(test_generates_b64_image_with_metadata);
    REGISTER_TEST(test_downloads_url_without_leaking_key);
    REGISTER_TEST(test_empty_b64_falls_back_to_url);
    REGISTER_TEST(test_usage_ledger_records_paid_calls_only);
    REGISTER_TEST(test_dedupes_without_request);
    REGISTER_TEST(test_force_regenerates);
    REGISTER_TEST(test_catalog_price_when_no_override);
    REGISTER_TEST(test_unknown_price_is_null_not_zero);
    REGISTER_TEST(test_require_known_price_refuses);
    REGISTER_TEST(test_session_budget);
    REGISTER_TEST(test_provider_status_mapping);
    REGISTER_TEST(test_unsupported_payload_is_error);
    REGISTER_TEST(test_cancel_before_start);
    REGISTER_TEST(test_path_confinement);
    REGISTER_TEST(test_settings_roundtrip);
    REGISTER_TEST(test_settings_ini_roundtrip);
    REGISTER_TEST(test_parse_reference_fields);
    REGISTER_TEST(test_reference_path_is_sent_as_data_url);
    REGISTER_TEST(test_reference_url_is_downloaded_without_auth);
    REGISTER_TEST(test_data_url_reference_needs_no_download);
    REGISTER_TEST(test_bad_reference_makes_no_provider_call);
    REGISTER_TEST(test_reference_changes_file_stem);
    REGISTER_TEST(test_provider_error_with_reference_does_not_fallback);
    return test::TestRunner::instance().run();
}
