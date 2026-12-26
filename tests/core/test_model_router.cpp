#include "../../include/core/env_manager.h"
#include "../../include/core/model_router.h"
#include "../../include/core/settings.h"
#include "../test_framework.h"

#include <chrono>
#include <filesystem>
#include <string>

using namespace llama_gui::core;

namespace fs = std::filesystem;

namespace {

struct TempDir {
    fs::path path;
    TempDir() {
        const auto stamp =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("llama_gui_router_test_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

ModelRoutingSettings routing_fixture() {
    ModelRoutingSettings r;
    r.enabled = true;
    r.default_role = "session";
    r.providers.push_back(
        RoutingProvider{"Agnes", "https://apihub.agnes-ai.com/v1", "TEST_AGNES_KEY", 45000});
    r.providers.push_back(
        RoutingProvider{"Local", "http://localhost:8081/v1", "", 5000});

    RoutingModel fast;
    fast.name = "fast";
    fast.provider = "Agnes";
    fast.model_id = "agnes-3.0-flash";
    fast.context = 512000;
    fast.max_output = 8192;
    fast.tools = true;
    r.models.push_back(fast);

    RoutingModel strong;
    strong.name = "strong";
    strong.provider = "Agnes";
    strong.model_id = "agnes-3.0-pro";
    strong.context = 1000000;
    strong.max_output = 16384;
    strong.tools = true;
    strong.vision = true;
    strong.reasoning = true;
    strong.price_in_per_1m = 0.45;
    strong.price_out_per_1m = 0.9;
    r.models.push_back(strong);

    RoutingModel image;
    image.name = "agnes-image";
    image.provider = "Agnes";
    image.model_id = "agnes-image-2.0-flash";
    image.kind = "image";
    image.price_per_image = 0.0;
    r.models.push_back(image);

    r.roles.push_back(RoutingRole{"session", "strong"});
    r.roles.push_back(RoutingRole{"fast", "fast"});
    r.roles.push_back(RoutingRole{"compaction", "fast"});
    r.roles.push_back(RoutingRole{"image", "agnes-image"});
    return r;
}

}  // namespace

void test_settings_roundtrip() {
    Settings s;
    s.model_routing() = routing_fixture();

    Settings restored;
    TEST_ASSERT_TRUE(restored.deserialize_from_json(s.serialize_to_json()));
    const auto& r = restored.model_routing();
    TEST_ASSERT_TRUE(r.enabled);
    TEST_ASSERT_EQUAL(r.default_role, std::string("session"));
    TEST_ASSERT_EQUAL(r.providers.size(), size_t(2));
    TEST_ASSERT_EQUAL(r.providers[0].name, std::string("Agnes"));
    TEST_ASSERT_EQUAL(r.providers[0].api_key_env, std::string("TEST_AGNES_KEY"));
    TEST_ASSERT_EQUAL(r.providers[0].timeout_ms, 45000);
    TEST_ASSERT_EQUAL(r.models.size(), size_t(3));
    TEST_ASSERT_TRUE(r.models[1].vision);
    TEST_ASSERT_TRUE(r.models[1].price_out_per_1m == 0.9);
    TEST_ASSERT_EQUAL(r.models[2].kind, std::string("image"));
    TEST_ASSERT_TRUE(r.models[2].price_per_image == 0.0);
    TEST_ASSERT_EQUAL(r.roles.size(), size_t(4));
    TEST_ASSERT_EQUAL(r.roles[1].name, std::string("fast"));
    TEST_ASSERT_EQUAL(r.roles[1].model, std::string("fast"));
}

void test_empty_or_disabled_is_not_a_route() {
    Settings s;
    s.model_routing() = routing_fixture();

    const auto empty = resolve_model_route(s, "");
    TEST_ASSERT_FALSE(empty.found);
    TEST_ASSERT_TRUE(empty.error.empty());

    s.model_routing().enabled = false;
    const auto disabled = resolve_model_route(s, "fast");
    TEST_ASSERT_FALSE(disabled.found);
    /* Выключенный роутинг — не ошибка: работает обычная модель сессии. */
    TEST_ASSERT_TRUE(disabled.error.empty());
}

void test_resolves_role_and_model() {
    Settings s;
    s.model_routing() = routing_fixture();

    const auto fast = resolve_model_route(s, "fast");
    TEST_ASSERT_TRUE(fast.found);
    TEST_ASSERT_TRUE(fast.error.empty());
    TEST_ASSERT_EQUAL(fast.provider, std::string("Agnes"));
    TEST_ASSERT_EQUAL(fast.model_name, std::string("fast"));
    TEST_ASSERT_EQUAL(fast.model_id, std::string("agnes-3.0-flash"));
    TEST_ASSERT_EQUAL(fast.endpoint_url,
                      std::string("https://apihub.agnes-ai.com/v1"));
    TEST_ASSERT_EQUAL(fast.timeout_ms, 45000);
    TEST_ASSERT_EQUAL(fast.context, 512000);
    TEST_ASSERT_TRUE(fast.tools);

    const auto session = resolve_model_route(s, "session");
    TEST_ASSERT_TRUE(session.found);
    TEST_ASSERT_EQUAL(session.model_id, std::string("agnes-3.0-pro"));
    TEST_ASSERT_TRUE(session.vision);
    TEST_ASSERT_TRUE(session.reasoning);
    TEST_ASSERT_TRUE(session.price_in_per_1m == 0.45);

    /* Логическое имя напрямую и литеральный id провайдера. */
    TEST_ASSERT_EQUAL(resolve_model_route(s, "strong").model_id,
                      std::string("agnes-3.0-pro"));
    TEST_ASSERT_EQUAL(resolve_model_route(s, "agnes-3.0-flash").model_id,
                      std::string("agnes-3.0-flash"));

    /* Роль image ведёт в image-модель с ценой за изображение. */
    const auto image = resolve_model_route(s, "image");
    TEST_ASSERT_TRUE(image.found);
    TEST_ASSERT_EQUAL(image.kind, std::string("image"));
    TEST_ASSERT_EQUAL(image.model_id, std::string("agnes-image-2.0-flash"));
    TEST_ASSERT_TRUE(image.price_per_image == 0.0);
}

void test_role_wins_over_model_name() {
    Settings s;
    s.model_routing() = routing_fixture();
    /* Одно и то же имя у роли и у модели: роль важнее. */
    s.model_routing().roles.push_back(RoutingRole{"dup", "strong"});
    RoutingModel m;
    m.name = "dup";
    m.provider = "Agnes";
    m.model_id = "agnes-3.0-flash";
    s.model_routing().models.push_back(m);

    const auto target = resolve_model_route(s, "dup");
    TEST_ASSERT_TRUE(target.found);
    TEST_ASSERT_EQUAL(target.model_id, std::string("agnes-3.0-pro"));
}

void test_unknown_and_broken_registry_errors() {
    Settings s;
    s.model_routing() = routing_fixture();

    const auto unknown = resolve_model_route(s, "nope");
    TEST_ASSERT_FALSE(unknown.found);
    TEST_ASSERT_TRUE(unknown.error.find("unknown model or role") != std::string::npos);

    s.model_routing().models[0].provider = "Missing";
    const auto missing = resolve_model_route(s, "fast");
    TEST_ASSERT_FALSE(missing.found);
    TEST_ASSERT_TRUE(missing.error.find("unknown provider") != std::string::npos);

    s.model_routing() = routing_fixture();
    s.model_routing().providers[0].endpoint_url.clear();
    const auto no_endpoint = resolve_model_route(s, "fast");
    TEST_ASSERT_FALSE(no_endpoint.found);
    TEST_ASSERT_TRUE(no_endpoint.error.find("no endpoint") != std::string::npos);
}

void test_key_resolution() {
    TempDir dir;
    Settings s;
    s.set_profiles_directory(dir.path.string());
    s.model_routing() = routing_fixture();

    /* Ключа ещё нет: маршрут разрешается, ключ пуст. */
    TEST_ASSERT_TRUE(resolve_model_route(s, "fast").api_key.empty());

    EnvManager::write_key("TEST_AGNES_KEY", "secret-value", dir.path.string());
    const auto with_key = resolve_model_route(s, "fast");
    TEST_ASSERT_EQUAL(with_key.api_key, std::string("secret-value"));
}

void test_role_agent_profile_roundtrip() {
    Settings s;
    s.model_routing() = routing_fixture();
    auto& fast = s.model_routing().roles[1];
    fast.agent.behavior = "worker";
    fast.agent.read_only = false;
    fast.agent.tool_groups = "full";
    fast.agent.delegate_to = {};
    fast.agent.escalate_to = "session";
    fast.agent.confirm = "always";
    fast.agent.max_steps = 20;
    fast.agent.max_depth = 1;
    fast.agent.max_delegations_per_turn = 4;
    AgentPreset p;
    p.name = "fast-coder";
    p.reasoning = "low";
    p.temperature = 0.2;
    p.max_tokens = 4096;
    p.max_steps = 12;
    p.tool_groups = "fs.read,fs.write,exec,todo";
    p.skills_mode = "index";
    p.read_only = false;
    fast.agent.presets.push_back(p);

    Settings restored;
    TEST_ASSERT_TRUE(restored.deserialize_from_json(s.serialize_to_json()));
    const auto& r = restored.model_routing().roles[1];
    TEST_ASSERT_EQUAL(r.name, std::string("fast"));
    TEST_ASSERT_EQUAL(r.agent.behavior, std::string("worker"));
    TEST_ASSERT_EQUAL(r.agent.escalate_to, std::string("session"));
    TEST_ASSERT_EQUAL(r.agent.max_steps, 20);
    TEST_ASSERT_EQUAL(r.agent.presets.size(), size_t(1));
    TEST_ASSERT_EQUAL(r.agent.presets[0].name, std::string("fast-coder"));
    TEST_ASSERT_EQUAL(r.agent.presets[0].reasoning, std::string("low"));
    TEST_ASSERT_TRUE(r.agent.presets[0].temperature == 0.2);
    TEST_ASSERT_EQUAL(r.agent.presets[0].max_tokens, 4096);
    TEST_ASSERT_EQUAL(r.agent.presets[0].max_steps, 12);
    TEST_ASSERT_EQUAL(r.agent.presets[0].skills_mode, std::string("index"));
}

void test_role_normalization() {
    Settings s;
    s.model_routing() = routing_fixture();
    // Добавляем роль с невалидным профилем и битыми ссылками.
    RoutingRole bad;
    bad.name = "bad";
    bad.model = "fast";
    bad.agent.behavior = "nope";
    bad.agent.confirm = "maybe";
    bad.agent.escalate_to = "missing";
    bad.agent.delegate_to = {"missing", "fast"};
    bad.agent.max_depth = 0;
    bad.agent.max_delegations_per_turn = -5;
    AgentPreset p1; p1.name = "dup"; p1.skills_mode = "bogus";
    AgentPreset p2; p2.name = "dup";
    bad.agent.presets = {p1, p2};
    s.model_routing().roles.push_back(bad);
    // default_role указывает на несуществующую запись.
    s.model_routing().default_role = "nope";

    s.normalize_model_routing_settings();

    const auto& roles = s.model_routing().roles;
    // Роль bad нормализована, а не удалена.
    bool found = false;
    for (const auto& r : roles) {
        if (r.name != "bad") continue;
        found = true;
        TEST_ASSERT_TRUE(r.agent.behavior.empty());
        TEST_ASSERT_EQUAL(r.agent.confirm, std::string("always"));
        TEST_ASSERT_TRUE(r.agent.escalate_to.empty());
        // delegate_to очищен: behavior != orchestrator.
        TEST_ASSERT_TRUE(r.agent.delegate_to.empty());
        TEST_ASSERT_EQUAL(r.agent.max_depth, 1);
        TEST_ASSERT_EQUAL(r.agent.max_delegations_per_turn, 0);
        TEST_ASSERT_EQUAL(r.agent.presets.size(), size_t(1));
        TEST_ASSERT_TRUE(r.agent.presets[0].skills_mode.empty());
    }
    TEST_ASSERT_TRUE(found);
    // default_role откатился на первую роль.
    TEST_ASSERT_EQUAL(s.model_routing().default_role, roles.front().name);
}

int main() {
    REGISTER_TEST(test_settings_roundtrip);
    REGISTER_TEST(test_role_agent_profile_roundtrip);
    REGISTER_TEST(test_role_normalization);
    REGISTER_TEST(test_empty_or_disabled_is_not_a_route);
    REGISTER_TEST(test_resolves_role_and_model);
    REGISTER_TEST(test_role_wins_over_model_name);
    REGISTER_TEST(test_unknown_and_broken_registry_errors);
    REGISTER_TEST(test_key_resolution);
    return test::TestRunner::instance().run();
}
