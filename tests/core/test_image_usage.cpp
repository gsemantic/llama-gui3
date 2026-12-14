#include "../../include/core/image_usage.h"
#include "../test_framework.h"

using namespace llama_gui::core;

void test_records_and_totals() {
    ImageUsageLedger ledger;

    ImageUsageRecord paid;
    paid.timestamp = 1;
    paid.provider = "Agnes AI";
    paid.model = "agnes-image-2.0-flash";
    paid.count = 1;
    paid.price_known = true;
    paid.unit_price = 0.02;
    paid.total_cost = 0.02;
    paid.price_source = "override";

    ImageUsageRecord unknown;
    unknown.timestamp = 2;
    unknown.provider = "Agnes AI";
    unknown.model = "agnes-image-2.5-flash";
    unknown.count = 2;
    unknown.price_known = false;
    unknown.price_source = "unknown";

    ledger.record(paid);
    ledger.record(unknown);

    TEST_ASSERT_EQUAL(ledger.snapshot().size(), size_t(2));
    TEST_ASSERT_TRUE(ledger.session_cost_usd() == 0.02);
    TEST_ASSERT_EQUAL(ledger.images_generated(), 3);
    TEST_ASSERT_EQUAL(ledger.unknown_price_calls(), 1);

    ledger.clear();
    TEST_ASSERT_TRUE(ledger.snapshot().empty());
    TEST_ASSERT_TRUE(ledger.session_cost_usd() == 0.0);
    TEST_ASSERT_EQUAL(ledger.images_generated(), 0);
}

int main() {
    REGISTER_TEST(test_records_and_totals);
    return test::TestRunner::instance().run();
}
