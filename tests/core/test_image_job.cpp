#include "plugins/plugin_image_job.h"

#include "../test_framework.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>

using namespace llama_gui;
using namespace llama_gui::core;

namespace fs = std::filesystem;

namespace {

const char* const kPngB64 =
    "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAIAAAASFvFNAAAAEElEQVR4nGP4z8AAQQxwFgBB0gX7"
    "h/C5SAAAAABJRU5ErkJggg==";

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("llama_gui_image_job_test_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

ImageServiceConfig config_for(const TempDir& dir) {
    ImageServiceConfig c;
    c.enabled = true;
    c.provider_name = "Fake";
    c.endpoint_url = "https://example.invalid/v1";
    c.model_id = "fake-image";
    c.api_key = "secret";
    c.output_dir = dir.path.string();
    c.timeout_ms = 5000;
    c.price_per_image = 0.01;
    return c;
}

ImageRequest request_for() {
    ImageRequest r;
    r.prompt = "a red dot";
    r.size = "3x2";
    return r;
}

ImageHttpResponse png_response() {
    ImageHttpResponse r;
    r.ok = true;
    r.status = 200;
    r.body = std::string(R"({"data":[{"b64_json":")") + kPngB64 + R"("}]})";
    return r;
}

}  // namespace

void test_start_wait_success() {
    TempDir dir;
    const ImageServiceConfig config = config_for(dir);
    ImageService service(config,
        [](const ImageHttpRequest&, const std::atomic<bool>*) {
            return png_response();
        });
    std::mutex service_mutex;

    plugin::ImageJob* job =
        plugin::image_start(service, service_mutex, config, request_for());
    TEST_ASSERT_TRUE(job != nullptr);

    char* out = plugin::image_wait(job, 5000);
    TEST_ASSERT_TRUE(out != nullptr);
    const std::string json(out);
    std::free(out);
    TEST_ASSERT_TRUE(json.find("\"ok\":true") != std::string::npos);
    TEST_ASSERT_TRUE(json.find("\"price_source\":\"override\"") != std::string::npos);
}

void test_timeout_then_cancel() {
    TempDir dir;
    const ImageServiceConfig config = config_for(dir);
    ImageService service(config,
        [](const ImageHttpRequest&, const std::atomic<bool>* cancel) {
            while (cancel && !cancel->load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            ImageHttpResponse r;
            r.ok = false;
            r.error = "aborted";
            return r;
        });
    std::mutex service_mutex;

    plugin::ImageJob* job =
        plugin::image_start(service, service_mutex, config, request_for());
    TEST_ASSERT_TRUE(job != nullptr);

    char* first = plugin::image_wait(job, 20);
    TEST_ASSERT_TRUE(first != nullptr);
    const std::string first_json(first);
    std::free(first);
    TEST_ASSERT_TRUE(first_json.find("\"code\":\"timeout\"") != std::string::npos);

    plugin::image_cancel(job);
    char* second = plugin::image_wait(job, 5000);
    TEST_ASSERT_TRUE(second != nullptr);
    const std::string second_json(second);
    std::free(second);
    TEST_ASSERT_TRUE(second_json.find("\"code\":\"cancelled\"") != std::string::npos);
}

void test_wait_without_job() {
    char* out = plugin::image_wait(nullptr, 0);
    TEST_ASSERT_TRUE(out != nullptr);
    const std::string json(out);
    std::free(out);
    TEST_ASSERT_TRUE(json.find("\"code\":\"bad_request\"") != std::string::npos);
}

int main() {
    REGISTER_TEST(test_start_wait_success);
    REGISTER_TEST(test_timeout_then_cancel);
    REGISTER_TEST(test_wait_without_job);
    return test::TestRunner::instance().run();
}
