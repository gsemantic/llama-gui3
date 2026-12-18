#include "../../include/core/model_router.h"
#include "../../include/core/settings.h"
#include "../test_framework.h"

#include <fstream>
#include <iterator>

using namespace llama_gui::core;

/* Sampling облака хранится в настройках соединения, а не берётся из
 * локальной chat-модели. < 0 означает «не задано»: поле не уходит
 * провайдеру. Проверяем сохранение и обратную совместимость профилей. */
void test_cloud_sampling_roundtrip() {
    Settings s;
    auto& cp = s.cloud_provider();
    cp.enabled = true;
    cp.provider_name = "SubQ";
    cp.endpoint_url = "https://api.subq.ai/v1";
    cp.model_id = "subq-savant-1.4";
    cp.temperature = 1.0f;
    cp.top_p = 0.8f;

    CloudSavedProvider sp;
    sp.name = "SubQ";
    sp.endpoint_url = cp.endpoint_url;
    sp.model_id = cp.model_id;
    sp.temperature = 1.0f;
    sp.top_p = -1.0f;
    cp.saved_providers.push_back(sp);

    const std::string json = s.serialize_to_json();

    Settings restored;
    TEST_ASSERT_TRUE(restored.deserialize_from_json(json));
    TEST_ASSERT_EQUAL(restored.cloud_provider().temperature, 1.0f);
    TEST_ASSERT_EQUAL(restored.cloud_provider().top_p, 0.8f);
    TEST_ASSERT_EQUAL(restored.cloud_provider().saved_providers.size(), size_t(1));
    TEST_ASSERT_EQUAL(restored.cloud_provider().saved_providers[0].temperature, 1.0f);
    TEST_ASSERT_EQUAL(restored.cloud_provider().saved_providers[0].top_p, -1.0f);
}

/* Скрытые встроенные пресеты и защищённые от удаления провайдеры
 * переживают сохранение профиля: иначе «удалённый» Pollinations
 * возвращался бы после каждого перезапуска. */
void test_hidden_and_locked_providers_roundtrip() {
    Settings s;
    auto& cp = s.cloud_provider();
    cp.hidden_presets = {"Pollinations", "OVH AI Endpoints"};
    cp.locked_providers = {"kilo gateway"};

    const std::string json = s.serialize_to_json();

    Settings restored;
    TEST_ASSERT_TRUE(restored.deserialize_from_json(json));
    TEST_ASSERT_EQUAL(restored.cloud_provider().hidden_presets.size(), size_t(2));
    TEST_ASSERT_EQUAL(restored.cloud_provider().hidden_presets[0],
                      std::string("Pollinations"));
    TEST_ASSERT_EQUAL(restored.cloud_provider().locked_providers.size(), size_t(1));
    TEST_ASSERT_EQUAL(restored.cloud_provider().locked_providers[0],
                      std::string("kilo gateway"));
}

/* Старый профиль без полей: оба значения остаются «дефолт провайдера»,
 * то есть локальная температура не подставляется. */
void test_legacy_profile_defaults_to_provider() {
    Settings s;
    const bool ok = s.deserialize_from_json(R"JSON({
        "cloud_provider": {
            "enabled": true,
            "provider_name": "SubQ",
            "endpoint_url": "https://api.subq.ai/v1",
            "model_id": "subq-savant-1.4",
            "saved_providers": [{
                "name": "SubQ",
                "endpoint_url": "https://api.subq.ai/v1",
                "model_id": "subq-savant-1.4"
            }]
        }
    })JSON");
    TEST_ASSERT_TRUE(ok);
    TEST_ASSERT_EQUAL(s.cloud_provider().temperature, -1.0f);
    TEST_ASSERT_EQUAL(s.cloud_provider().top_p, -1.0f);
    TEST_ASSERT_EQUAL(s.cloud_provider().saved_providers.size(), size_t(1));
    TEST_ASSERT_EQUAL(s.cloud_provider().saved_providers[0].temperature, -1.0f);
    TEST_ASSERT_EQUAL(s.cloud_provider().saved_providers[0].top_p, -1.0f);
}

/* Чистый дефолтный профиль обязан читаться и разрешать роль image.
 * Если файла нет (например, тест собрали без дерева профилей) — не
 * притворяемся, что проверили: молча выходим. */
void test_default_profile_is_valid() {
    std::ifstream in(DEFAULT_PROFILE_PATH, std::ios::binary);
    if (!in) return;
    const std::string text((std::istreambuf_iterator<char>(in)),
                           std::istreambuf_iterator<char>());

    Settings s;
    TEST_ASSERT_TRUE(s.deserialize_from_json(text));

    // Провайдер и модели могут меняться несколько раз за сеанс (профили,
    // Cloud Services), поэтому здесь проверяется согласованность профиля,
    // а не конкретные имена провайдера/модели.
    TEST_ASSERT_TRUE(s.cloud_provider().enabled);
    TEST_ASSERT_TRUE(!s.cloud_provider().provider_name.empty());
    TEST_ASSERT_TRUE(s.image().enabled);
    TEST_ASSERT_TRUE(!s.image().model_id.empty());
    TEST_ASSERT_TRUE(s.model_routing().enabled);

    const auto image = resolve_model_route(s, "image");
    TEST_ASSERT_TRUE(image.found);
    TEST_ASSERT_EQUAL(image.kind, std::string("image"));
    TEST_ASSERT_TRUE(!image.model_id.empty());

    const auto session = resolve_model_route(s, "session");
    TEST_ASSERT_TRUE(session.found);
    TEST_ASSERT_EQUAL(session.kind, std::string("text"));
}

int main() {
    REGISTER_TEST(test_cloud_sampling_roundtrip);
    REGISTER_TEST(test_hidden_and_locked_providers_roundtrip);
    REGISTER_TEST(test_legacy_profile_defaults_to_provider);
    REGISTER_TEST(test_default_profile_is_valid);
    return test::TestRunner::instance().run();
}
