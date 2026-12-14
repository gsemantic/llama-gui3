#include "../../include/core/settings_portability.h"
#include "../test_framework.h"

#include <nlohmann/json.hpp>

using namespace llama_gui::core;

namespace {

const char* const kProfile = R"JSON({
  "display": {
    "width": 1900, "height": 1000, "screen_width": 1920, "screen_height": 1080,
    "dpi_scale": 1.0, "auto_resize": true, "margin": 10, "center_window": true,
    "language": "ru", "use_dark_theme": true, "font_size": 14.0
  },
  "server": {"api_url": "http://localhost:8081", "auth_token": "secret-token"},
  "model_loading": {"model_path": "/home/u/model.gguf", "n_gpu_layers": 20},
  "image": {"output_dir": "/home/u/images", "model_id": "img-model"},
  "custom": {
    "model_path": "/home/u/model.gguf",
    "tim_coder.project_root": "/home/u/project",
    "wp_coder.deploy_pass": "hunter2",
    "wp_coder.max_steps": "12",
    "plain_setting": "keep"
  },
  "model_performance": {"/home/u/model.gguf": {"total_generations": 5}},
  "cloud_provider": {
    "provider_name": "Agnes",
    "endpoint_url": "https://apihub.agnes-ai.com/v1",
    "model_id": "agnes-2.5-flash"
  },
  "chat": {"max_tokens": 2048}
})JSON";

}  // namespace

void test_portable_profile_strips_machine_and_secrets() {
    const auto j = nlohmann::json::parse(portable_profile_json(kProfile, false));

    // Геометрия и данные монитора не переносятся, предпочтения остаются.
    TEST_ASSERT_FALSE(j["display"].contains("width"));
    TEST_ASSERT_FALSE(j["display"].contains("screen_width"));
    TEST_ASSERT_FALSE(j["display"].contains("dpi_scale"));
    TEST_ASSERT_FALSE(j["display"].contains("auto_resize"));
    TEST_ASSERT_FALSE(j["display"].contains("margin"));
    TEST_ASSERT_EQUAL(j["display"]["language"].get<std::string>(), std::string("ru"));
    TEST_ASSERT_TRUE(j["display"]["use_dark_theme"].get<bool>());

    // Секрет вычищен, остальное на месте.
    TEST_ASSERT_EQUAL(j["server"]["auth_token"].get<std::string>(), std::string(""));
    TEST_ASSERT_EQUAL(j["server"]["api_url"].get<std::string>(),
                      std::string("http://localhost:8081"));

    // Локальная модель не переносится, её параметры загрузки — да.
    TEST_ASSERT_FALSE(j["model_loading"].contains("model_path"));
    TEST_ASSERT_EQUAL(j["model_loading"]["n_gpu_layers"].get<int>(), 20);

    // Каталог вывода картинок выбирается на месте, модель остаётся.
    TEST_ASSERT_EQUAL(j["image"]["output_dir"].get<std::string>(), std::string(""));
    TEST_ASSERT_EQUAL(j["image"]["model_id"].get<std::string>(), std::string("img-model"));

    // Машинные и секретные custom-настройки убраны, обычные — нет.
    TEST_ASSERT_FALSE(j["custom"].contains("model_path"));
    TEST_ASSERT_FALSE(j["custom"].contains("tim_coder.project_root"));
    TEST_ASSERT_FALSE(j["custom"].contains("wp_coder.deploy_pass"));
    TEST_ASSERT_EQUAL(j["custom"]["wp_coder.max_steps"].get<std::string>(), std::string("12"));
    TEST_ASSERT_EQUAL(j["custom"]["plain_setting"].get<std::string>(), std::string("keep"));

    // Runtime-метрики не настройки.
    TEST_ASSERT_FALSE(j.contains("model_performance"));

    // Настройки провайдера и чата переносятся.
    TEST_ASSERT_EQUAL(j["cloud_provider"]["provider_name"].get<std::string>(),
                      std::string("Agnes"));
    TEST_ASSERT_EQUAL(j["chat"]["max_tokens"].get<int>(), 2048);
}

void test_portable_profile_with_secrets_keeps_them() {
    const auto j = nlohmann::json::parse(portable_profile_json(kProfile, true));
    TEST_ASSERT_EQUAL(j["server"]["auth_token"].get<std::string>(),
                      std::string("secret-token"));
    TEST_ASSERT_EQUAL(j["custom"]["wp_coder.deploy_pass"].get<std::string>(),
                      std::string("hunter2"));
    // Машинные поля вычищаются в любом режиме.
    TEST_ASSERT_FALSE(j["display"].contains("width"));
    TEST_ASSERT_FALSE(j["model_loading"].contains("model_path"));
}

void test_portable_profile_invalid_json_passthrough() {
    TEST_ASSERT_EQUAL(portable_profile_json("{broken", false),
                      std::string("{broken"));
}

int main() {
    REGISTER_TEST(test_portable_profile_strips_machine_and_secrets);
    REGISTER_TEST(test_portable_profile_with_secrets_keeps_them);
    REGISTER_TEST(test_portable_profile_invalid_json_passthrough);
    return test::TestRunner::instance().run();
}
