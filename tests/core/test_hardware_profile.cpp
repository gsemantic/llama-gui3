#include "../../include/core/hardware_profile.h"
#include "../test_framework.h"

#include <string>

using namespace llama_gui::core;

namespace {

HardwareRecommendation make_recommendation() {
    HardwareRecommendation rec;
    rec.n_gpu_layers = 20;
    rec.split_mode = "row";
    rec.main_gpu = 1;
    rec.tensor_split = "8000,4000";
    rec.no_kv_offload = true;
    rec.cpu_moe = false;
    rec.n_cpu_moe = 3;
    rec.flash_attn = true;
    rec.mlock = true;
    rec.no_mmap = false;
    rec.threads = 8;
    rec.threads_batch = 16;
    rec.ctx_size = 8192;
    rec.cache_type_k = "q8_0";
    rec.cache_type_v = "q8_0";
    return rec;
}

const HardwareDiffEntry* find_entry(const std::vector<HardwareDiffEntry>& entries,
                                    const std::string& label) {
    for (const auto& entry : entries) {
        if (entry.label == label) {
            return &entry;
        }
    }
    return nullptr;
}

} // namespace

void test_diff_marks_changes() {
    Settings settings;

    const auto diff =
        diff_hardware_recommendation(make_recommendation(), settings);

    const HardwareDiffEntry* layers = find_entry(diff, "GPU layers");
    TEST_ASSERT_TRUE(layers != nullptr);
    TEST_ASSERT_TRUE(layers->applies);
    TEST_ASSERT_EQUAL(layers->current, std::string("0"));
    TEST_ASSERT_EQUAL(layers->recommended, std::string("20"));

    const HardwareDiffEntry* threads = find_entry(diff, "Generation threads");
    TEST_ASSERT_TRUE(threads != nullptr);
    TEST_ASSERT_TRUE(threads->applies);
    TEST_ASSERT_EQUAL(threads->current, std::string("auto"));

    const HardwareDiffEntry* moe = find_entry(diff, "MoE experts on CPU");
    TEST_ASSERT_TRUE(moe != nullptr);
    TEST_ASSERT_TRUE(moe->applies);
    TEST_ASSERT_EQUAL(moe->recommended, std::string("3 layers"));

    const HardwareDiffEntry* flash = find_entry(diff, "Flash Attention");
    TEST_ASSERT_TRUE(flash != nullptr);
    TEST_ASSERT_TRUE(flash->applies);
    TEST_ASSERT_EQUAL(flash->recommended, std::string("on"));
}

void test_apply_updates_settings() {
    Settings settings;
    apply_hardware_recommendation(make_recommendation(), settings);

    TEST_ASSERT_EQUAL(settings.gpu().n_gpu_layers, 20);
    TEST_ASSERT_EQUAL(settings.gpu().get_split_mode_string(), std::string("row"));
    TEST_ASSERT_EQUAL(settings.gpu().main_gpu, 1);
    TEST_ASSERT_EQUAL(settings.gpu().tensor_split, std::string("8000,4000"));
    TEST_ASSERT_TRUE(settings.gpu().no_kv_offload);
    TEST_ASSERT_EQUAL(settings.gpu().n_cpu_moe, 3);
    TEST_ASSERT_FALSE(settings.gpu().cpu_moe);
    TEST_ASSERT_TRUE(settings.gpu().flash_attn ==
                     GPUSettings::FlashAttention::Enabled);
    TEST_ASSERT_TRUE(settings.gpu().mlock);

    TEST_ASSERT_EQUAL(settings.batch().threads, 8);
    TEST_ASSERT_EQUAL(settings.batch().threads_batch, 16);
    TEST_ASSERT_EQUAL(settings.batch().ctx_size, 8192);
    // Контекст синхронизирован с чатом: иначе sync_ctx_size откатил бы его.
    TEST_ASSERT_EQUAL(settings.chat().n_ctx, 8192);
    TEST_ASSERT_TRUE(settings.cache().cache_type_k == CacheSettings::CacheType::Q8_0);
    TEST_ASSERT_TRUE(settings.cache().cache_type_v == CacheSettings::CacheType::Q8_0);
}

void test_apply_clears_diff() {
    Settings settings;
    apply_hardware_recommendation(make_recommendation(), settings);

    const auto diff =
        diff_hardware_recommendation(make_recommendation(), settings);
    for (const auto& entry : diff) {
        TEST_ASSERT_FALSE(entry.applies);
    }
}

// Дымовая проверка: проба текущей машины не падает, пустой путь модели
// даёт невалидный профиль модели, а не исключение.
void test_build_plan_smoke() {
    Settings settings;
    const HardwarePlan plan = build_hardware_plan(settings, false);

    TEST_ASSERT_TRUE(plan.system.cpu.logical_cores >= 1);
    TEST_ASSERT_TRUE(plan.system.cpu.physical_cores >= 1);
    TEST_ASSERT_FALSE(plan.model.valid());
}

int main() {
    REGISTER_TEST(test_diff_marks_changes);
    REGISTER_TEST(test_apply_updates_settings);
    REGISTER_TEST(test_apply_clears_diff);
    REGISTER_TEST(test_build_plan_smoke);
    return test::TestRunner::instance().run();
}
