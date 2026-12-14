#include "../../include/core/model_usage.h"
#include "../test_framework.h"

using namespace llama_gui::core;

void test_records_are_grouped_by_model() {
    ModelUsageLedger ledger;

    ModelUsageRecord fast;
    fast.provider = "Agnes";
    fast.model = "agnes-3.0-flash";
    fast.role = "fast";
    fast.prompt_tokens = 1000;
    fast.completion_tokens = 100;
    fast.seconds = 0.5;
    fast.price_known = true;
    fast.price_in_per_1m = 0.1;
    fast.price_out_per_1m = 0.2;
    fast.cost_usd = 0.0001 + 0.00002;

    ModelUsageRecord strong = fast;
    strong.model = "agnes-3.0-pro";
    strong.role = "strong";
    strong.prompt_tokens = 2000;
    strong.completion_tokens = 200;
    strong.seconds = 1.5;
    strong.price_in_per_1m = 1.0;
    strong.price_out_per_1m = 2.0;
    strong.cost_usd = 0.002 + 0.0004;
    strong.estimated = true;

    ModelUsageRecord second_fast = fast;
    second_fast.prompt_tokens = 500;
    second_fast.completion_tokens = 50;
    second_fast.price_known = false;
    second_fast.cost_usd = 0.0;

    ledger.record(fast);
    ledger.record(strong);
    ledger.record(second_fast);

    const auto records = ledger.snapshot();
    TEST_ASSERT_EQUAL(records.size(), size_t(3));
    /* timestamp заполняется при записи */
    TEST_ASSERT_TRUE(records[0].timestamp > 0);

    const auto summary = ledger.summary_by_model();
    TEST_ASSERT_EQUAL(summary.size(), size_t(2));
    /* Первая — самая дорогая модель. */
    TEST_ASSERT_EQUAL(summary[0].model, std::string("agnes-3.0-pro"));
    TEST_ASSERT_EQUAL(summary[0].calls, 1);
    TEST_ASSERT_TRUE(summary[0].any_estimated);
    TEST_ASSERT_EQUAL(summary[1].model, std::string("agnes-3.0-flash"));
    TEST_ASSERT_EQUAL(summary[1].calls, 2);
    TEST_ASSERT_EQUAL(summary[1].prompt_tokens, 1500);
    TEST_ASSERT_EQUAL(summary[1].completion_tokens, 150);
    TEST_ASSERT_TRUE(summary[1].any_unknown_price);

    TEST_ASSERT_TRUE(ledger.session_cost_usd() == fast.cost_usd + strong.cost_usd);
    TEST_ASSERT_EQUAL(ledger.prompt_tokens(), 3500);
    TEST_ASSERT_EQUAL(ledger.completion_tokens(), 350);
}

void test_unknown_price_is_not_free() {
    ModelUsageLedger ledger;
    ModelUsageRecord r;
    r.provider = "Agnes";
    r.model = "agnes-image-2.0-flash";
    r.prompt_tokens = 10;
    r.completion_tokens = 5;
    r.price_known = false;
    r.cost_usd = 0.0;
    ledger.record(r);

    const auto summary = ledger.summary_by_model();
    TEST_ASSERT_EQUAL(summary.size(), size_t(1));
    TEST_ASSERT_TRUE(summary[0].any_unknown_price);
    TEST_ASSERT_TRUE(summary[0].cost_usd == 0.0);
}

void test_clear() {
    ModelUsageLedger ledger;
    ModelUsageRecord r;
    r.model = "m";
    ledger.record(r);
    ledger.clear();
    TEST_ASSERT_TRUE(ledger.snapshot().empty());
    TEST_ASSERT_TRUE(ledger.summary_by_model().empty());
    TEST_ASSERT_TRUE(ledger.session_cost_usd() == 0.0);
}

int main() {
    REGISTER_TEST(test_records_are_grouped_by_model);
    REGISTER_TEST(test_unknown_price_is_not_free);
    REGISTER_TEST(test_clear);
    return test::TestRunner::instance().run();
}
