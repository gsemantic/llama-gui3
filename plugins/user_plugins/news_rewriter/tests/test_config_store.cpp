#include "test_framework.h"

#include <string>
#include <vector>

#include "config.h"
#include "config_store.h"

using namespace news_rewriter;

namespace {

static void test_deep_merge_objects_and_replace_arrays() {
    bool ok = false;
    std::string err;
    const Json base = Json::parse(
        R"({"a":{"x":1,"y":2},"arr":[1,2],"s":"old"})", &ok, &err);
    TEST_ASSERT_TRUE(ok);
    const Json patch = Json::parse(
        R"({"a":{"y":3},"arr":[9],"s":"new"})", &ok, &err);
    TEST_ASSERT_TRUE(ok);

    const Json merged = json_deep_merge(base, patch);
    TEST_ASSERT_EQUAL(merged.get("a").get("x").as_int(), int64_t(1));
    TEST_ASSERT_EQUAL(merged.get("a").get("y").as_int(), int64_t(3));
    TEST_ASSERT_EQUAL(merged.get("arr").size(), std::size_t(1));
    TEST_ASSERT_EQUAL(merged.get("arr")[std::size_t(0)].as_int(), int64_t(9));
    TEST_ASSERT_EQUAL(merged.get("s").as_string(), "new");
}

static void test_patch_updates_config_and_persists() {
    Config persisted = default_config();
    int persist_calls = 0;
    ConfigStore store([&](const Config& cfg) {
        persisted = cfg;
        ++persist_calls;
    });

    const Json patch = Json::parse(
        R"({"rewrite":{"language":"en","tone":"business","max_words":400}})",
        nullptr, nullptr);
    std::vector<std::string> changed;
    std::string error;
    TEST_ASSERT_TRUE(store.patch(patch, &error, &changed));

    const Config cfg = store.get();
    TEST_ASSERT_EQUAL(cfg.rewrite.language, "en");
    TEST_ASSERT_EQUAL(cfg.rewrite.tone, "business");
    TEST_ASSERT_EQUAL(cfg.rewrite.max_words, 400);
    TEST_ASSERT_EQUAL(persist_calls, 1);
    TEST_ASSERT_EQUAL(persisted.rewrite.language, "en");
    TEST_ASSERT_EQUAL(changed.size(), std::size_t(1));
    TEST_ASSERT_EQUAL(changed[0], "rewrite");
}

static void test_patch_normalizes_like_config_from_json() {
    ConfigStore store;
    // internal_related_max нормализуется к 1..2 так же, как в config_from_json.
    const Json patch = Json::parse(
        R"({"links":{"internal_related_max":99}})", nullptr, nullptr);
    TEST_ASSERT_TRUE(store.patch(patch));
    TEST_ASSERT_EQUAL(store.get().links.internal_related_max, 2);
}

static void test_patch_replaces_sources_array() {
    ConfigStore store;
    const Json patch = Json::parse(
        R"({"sources":[{"url":"https://a.example/rss","type":"rss"}]})",
        nullptr, nullptr);
    TEST_ASSERT_TRUE(store.patch(patch));
    const Config cfg = store.get();
    TEST_ASSERT_EQUAL(cfg.sources.size(), std::size_t(1));
    TEST_ASSERT_EQUAL(cfg.sources[0].url, "https://a.example/rss");
    TEST_ASSERT_EQUAL(cfg.sources[0].type, "rss");
}

static void test_patch_rejects_non_object() {
    ConfigStore store;
    std::string error;
    const Json patch = Json::parse("[1,2,3]", nullptr, nullptr);
    TEST_ASSERT_FALSE(store.patch(patch, &error));
    TEST_ASSERT_FALSE(error.empty());
}

static void test_patch_rejects_unknown_section_and_wrong_type() {
    ConfigStore store;
    std::string error;

    const Json unknown = Json::parse(R"({"rewites":{"language":"en"}})",
                                     nullptr, nullptr);
    TEST_ASSERT_FALSE(store.patch(unknown, &error));
    TEST_ASSERT_TRUE(error.find("unknown") != std::string::npos);

    error.clear();
    const Json wrong = Json::parse(R"({"sources":"not-an-array"})",
                                   nullptr, nullptr);
    TEST_ASSERT_FALSE(store.patch(wrong, &error));
    TEST_ASSERT_TRUE(error.find("wrong type") != std::string::npos);

    // Конфиг не изменился после отказов.
    TEST_ASSERT_EQUAL(store.get().sources.size(), std::size_t(1));
    TEST_ASSERT_EQUAL(store.get().rewrite.language, "ru");
}

static void test_set_persists_full_config() {
    int calls = 0;
    ConfigStore store([&](const Config&) { ++calls; });
    Config cfg = default_config();
    cfg.schedule_minutes = 7;
    store.set(cfg);
    TEST_ASSERT_EQUAL(calls, 1);
    TEST_ASSERT_EQUAL(store.get().schedule_minutes, 7);
}

REGISTER_TEST(test_deep_merge_objects_and_replace_arrays);
REGISTER_TEST(test_patch_updates_config_and_persists);
REGISTER_TEST(test_patch_normalizes_like_config_from_json);
REGISTER_TEST(test_patch_replaces_sources_array);
REGISTER_TEST(test_patch_rejects_non_object);
REGISTER_TEST(test_patch_rejects_unknown_section_and_wrong_type);
REGISTER_TEST(test_set_persists_full_config);

} // namespace
