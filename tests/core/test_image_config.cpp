#include "../../include/core/image_config.h"
#include "../test_framework.h"

using namespace llama_gui::core;

namespace {

ImageSettings legacy_settings() {
    ImageSettings image;
    image.enabled = true;
    image.provider_name = "Legacy";
    image.endpoint_url = "https://legacy.example/v1";
    image.model_id = "legacy-image";
    image.output_dir = "/tmp/out";
    image.timeout_ms = 1000;
    image.price_per_image = 0.5;
    image.max_cost_per_session = 2.0;
    image.require_known_price = true;
    return image;
}

}  // namespace

void test_legacy_when_no_route() {
    const ImageServiceConfig config = image_config_from_settings(
        legacy_settings(), ModelRouteTarget{}, "/data", "legacy-key");

    TEST_ASSERT_TRUE(config.enabled);
    TEST_ASSERT_EQUAL(config.provider_name, std::string("Legacy"));
    TEST_ASSERT_EQUAL(config.endpoint_url, std::string("https://legacy.example/v1"));
    TEST_ASSERT_EQUAL(config.model_id, std::string("legacy-image"));
    TEST_ASSERT_EQUAL(config.api_key, std::string("legacy-key"));
    TEST_ASSERT_EQUAL(config.data_dir, std::string("/data"));
    TEST_ASSERT_EQUAL(config.output_dir, std::string("/tmp/out"));
    TEST_ASSERT_EQUAL(config.timeout_ms, 1000);
    TEST_ASSERT_TRUE(config.price_per_image == 0.5);
    TEST_ASSERT_TRUE(config.max_cost_per_session == 2.0);
    TEST_ASSERT_TRUE(config.require_known_price);
}

/* Роль image перекрывает провайдера, endpoint, модель, ключ, таймаут и цену,
 * но НЕ каталог вывода и лимит сессии: это настройки пользователя. */
void test_role_overrides_model_fields() {
    ModelRouteTarget route;
    route.found = true;
    route.provider = "Agnes";
    route.model_name = "agnes-image";
    route.model_id = "agnes-image-2.0-flash";
    route.kind = "image";
    route.endpoint_url = "https://apihub.agnes-ai.com/v1";
    route.api_key = "route-key";
    route.timeout_ms = 45000;
    route.price_per_image = 0.0;

    const ImageServiceConfig config = image_config_from_settings(
        legacy_settings(), route, "/data", "legacy-key");

    TEST_ASSERT_EQUAL(config.provider_name, std::string("Agnes"));
    TEST_ASSERT_EQUAL(config.endpoint_url,
                      std::string("https://apihub.agnes-ai.com/v1"));
    TEST_ASSERT_EQUAL(config.model_id, std::string("agnes-image-2.0-flash"));
    TEST_ASSERT_EQUAL(config.api_key, std::string("route-key"));
    TEST_ASSERT_EQUAL(config.timeout_ms, 45000);
    TEST_ASSERT_TRUE(config.price_per_image == 0.0);

    TEST_ASSERT_EQUAL(config.output_dir, std::string("/tmp/out"));
    TEST_ASSERT_TRUE(config.max_cost_per_session == 2.0);
    TEST_ASSERT_TRUE(config.require_known_price);
}

/* Пустые/неизвестные поля маршрута не затирают legacy-значения. */
void test_route_keeps_fallbacks() {
    ModelRouteTarget route;
    route.found = true;
    route.provider = "Agnes";
    route.model_id = "some-image";
    route.kind = "image";
    route.endpoint_url = "https://apihub.agnes-ai.com/v1";
    route.timeout_ms = 0;
    route.price_per_image = -1.0;
    route.api_key.clear();

    const ImageServiceConfig config = image_config_from_settings(
        legacy_settings(), route, "/data", "legacy-key");

    TEST_ASSERT_EQUAL(config.api_key, std::string("legacy-key"));
    TEST_ASSERT_EQUAL(config.timeout_ms, 1000);
    TEST_ASSERT_TRUE(config.price_per_image == 0.5);
}

int main() {
    REGISTER_TEST(test_legacy_when_no_route);
    REGISTER_TEST(test_role_overrides_model_fields);
    REGISTER_TEST(test_route_keeps_fallbacks);
    return test::TestRunner::instance().run();
}
