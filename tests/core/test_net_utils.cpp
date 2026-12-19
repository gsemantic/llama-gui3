// Cloudflare Workers AI: у провайдера две разные базы под одним хостом.
// Инференс OpenAI-совместим только под /ai/v1, каталог моделей — /ai/models/search.
#include "../../include/core/net_utils.h"
#include "../test_framework.h"

#include <string>

using namespace llama_gui::core;

namespace {

const char* const kRunEndpoint =
    "https://api.cloudflare.com/client/v4/accounts/c252a7fb/ai/run/@cf";
const char* const kAccountPrefix =
    "https://api.cloudflare.com/client/v4/accounts/c252a7fb";

void test_detects_cloudflare_host() {
    TEST_ASSERT_TRUE(is_cloudflare_ai_url(kRunEndpoint));
    TEST_ASSERT_TRUE(is_cloudflare_ai_url(
        "https://API.cloudflare.com/client/v4/accounts/x/ai/v1"));
    TEST_ASSERT_FALSE(is_cloudflare_ai_url("https://openrouter.ai/api/v1"));
    TEST_ASSERT_FALSE(is_cloudflare_ai_url(""));
}

void test_extracts_account_id() {
    TEST_ASSERT_EQUAL(cloudflare_account_id(kRunEndpoint),
                      std::string("c252a7fb"));
    TEST_ASSERT_EQUAL(cloudflare_account_id(
                          "https://api.cloudflare.com/client/v4/accounts/abc/ai/v1"),
                      std::string("abc"));
    TEST_ASSERT_EQUAL(cloudflare_account_id(
                          "https://api.cloudflare.com/client/v4/accounts/abc?x=1"),
                      std::string("abc"));
    TEST_ASSERT_EQUAL(cloudflare_account_id("https://openrouter.ai/api/v1"),
                      std::string());
}

void test_chat_base_is_ai_v1() {
    const std::string expected = std::string(kAccountPrefix) + "/ai/v1";
    TEST_ASSERT_EQUAL(cloudflare_api_base(kRunEndpoint), expected);
    TEST_ASSERT_EQUAL(cloudflare_api_base(std::string(kAccountPrefix) + "/ai/v1"),
                      expected);
    TEST_ASSERT_EQUAL(
        cloudflare_api_base(std::string(kAccountPrefix) + "/ai/v1/chat/completions"),
        expected);
    TEST_ASSERT_EQUAL(cloudflare_api_base(std::string(kAccountPrefix) + "/ai"),
                      expected);
    // Не Cloudflare и Cloudflare без account id не переписываются.
    TEST_ASSERT_EQUAL(cloudflare_api_base("https://openrouter.ai/api/v1"),
                      std::string("https://openrouter.ai/api/v1"));
    TEST_ASSERT_EQUAL(cloudflare_api_base("https://api.cloudflare.com/client/v4"),
                      std::string("https://api.cloudflare.com/client/v4"));
}

void test_models_url_uses_search() {
    TEST_ASSERT_EQUAL(
        cloudflare_models_url(kRunEndpoint, 1000, 1),
        std::string(kAccountPrefix) +
            "/ai/models/search?per_page=1000&page=1");
    TEST_ASSERT_EQUAL(cloudflare_models_url("https://openrouter.ai/api/v1"),
                      std::string("https://openrouter.ai/api/v1"));
}

void test_native_run_url() {
    TEST_ASSERT_EQUAL(
        cloudflare_run_url(std::string(kAccountPrefix) + "/ai/v1",
                           "@cf/black-forest-labs/flux-1-schnell"),
        std::string(kAccountPrefix) +
            "/ai/run/@cf/black-forest-labs/flux-1-schnell");
    // Ведущий слэш в id модели не даёт двойного слэша.
    TEST_ASSERT_EQUAL(
        cloudflare_run_url(std::string(kAccountPrefix) + "/ai/run/@cf",
                           "/@cf/leonardo/phoenix-1.0"),
        std::string(kAccountPrefix) + "/ai/run/@cf/leonardo/phoenix-1.0");
    TEST_ASSERT_EQUAL(cloudflare_run_url("https://openrouter.ai/api/v1", "m"),
                      std::string("https://openrouter.ai/api/v1"));
}

void test_profile_endpoint_is_canonical() {
    const std::string expected = std::string(kAccountPrefix) + "/ai/v1";
    TEST_ASSERT_EQUAL(
        normalize_provider_endpoint(std::string(kRunEndpoint) + "/chat/completions"),
        expected);
    TEST_ASSERT_EQUAL(normalize_provider_endpoint(std::string(kAccountPrefix) + "/ai/v1/"),
                      expected);
    TEST_ASSERT_EQUAL(
        normalize_provider_endpoint("https://openrouter.ai/api/v1/chat/completions"),
        std::string("https://openrouter.ai/api/v1"));
}

}  // namespace

int main() {
    REGISTER_TEST(test_detects_cloudflare_host);
    REGISTER_TEST(test_extracts_account_id);
    REGISTER_TEST(test_chat_base_is_ai_v1);
    REGISTER_TEST(test_models_url_uses_search);
    REGISTER_TEST(test_native_run_url);
    REGISTER_TEST(test_profile_endpoint_is_canonical);
    return test::TestRunner::instance().run();
}
