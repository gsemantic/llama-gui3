#include "../../include/core/hardware_planner.h"
#include "../test_framework.h"

#include <string>

using namespace llama_gui::core;

namespace {

SystemProfile make_system(uint64_t total_mb, uint64_t available_mb,
                          uint64_t memlock_kb, bool memlock_unlimited,
                          uint64_t vram_mb) {
    SystemProfile system;
    system.cpu.model = "Test CPU";
    system.cpu.physical_cores = 8;
    system.cpu.logical_cores = 16;
    system.cpu.numa_nodes = 1;
    system.cpu.max_mhz = 3200;

    system.memory.total_mb = total_mb;
    system.memory.available_mb = available_mb;
    system.memory.memlock_limit_kb = memlock_kb;
    system.memory.memlock_unlimited = memlock_unlimited;

    if (vram_mb > 0) {
        system.gpus.push_back({"CUDA0", "Test GPU", vram_mb, vram_mb});
    }
    system.disks.push_back({"/", 2000, 1000, false});
    return system;
}

ModelProfile make_model(int layers, int experts, uint64_t file_mb,
                        uint64_t expert_mb) {
    ModelProfile model;
    model.path = "test.gguf";
    model.name = "Test Model";
    model.architecture = "llama";
    model.n_layer = layers;
    model.n_expert = experts;
    model.n_expert_used = experts > 0 ? 2 : 0;
    model.n_embd = 128;
    model.n_head = 4;
    model.n_head_kv = 2;
    model.n_ctx_train = 8192;
    model.file_size = file_mb * 1024 * 1024;
    model.tensor_bytes = model.file_size;
    model.expert_bytes = expert_mb * 1024 * 1024;
    return model;
}

bool has_warning(const HardwareRecommendation& rec, const std::string& needle) {
    for (const auto& warning : rec.warnings) {
        if (warning.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace

// Потоки: генерация на физических ядрах, батч на логических.
void test_threads() {
    const SystemProfile system =
        make_system(32768, 16384, 0, true, 0);
    HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 100, 0));

    TEST_ASSERT_EQUAL(rec.threads, 8);
    TEST_ASSERT_EQUAL(rec.threads_batch, 16);

    // Без SMT физические == логические, но если физических нет — берём логические.
    SystemProfile no_smt = system;
    no_smt.cpu.physical_cores = 0;
    rec = plan_hardware(no_smt, make_model(4, 0, 100, 0));
    TEST_ASSERT_EQUAL(rec.threads, 16);
}

// Плотная модель полностью влезает в VRAM: все слои на GPU, mlock не нужен.
void test_dense_model_fits_vram() {
    const SystemProfile system =
        make_system(32768, 16384, 0, true, 8192);
    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 4096, 0));

    TEST_ASSERT_EQUAL(rec.n_gpu_layers, 4);
    TEST_ASSERT_EQUAL(rec.weights_vram_mb, static_cast<uint64_t>(4096));
    TEST_ASSERT_EQUAL(rec.weights_ram_mb, static_cast<uint64_t>(0));
    TEST_ASSERT_EQUAL(rec.kv_vram_mb, static_cast<uint64_t>(4));
    TEST_ASSERT_EQUAL(rec.kv_ram_mb, static_cast<uint64_t>(0));
    TEST_ASSERT_FALSE(rec.no_kv_offload);
    TEST_ASSERT_FALSE(rec.mlock);
}

// VRAM мало: на GPU уходит только часть слоёв.
void test_dense_model_partial_offload() {
    const SystemProfile system =
        make_system(32768, 16384, 0, true, 2048);
    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 4096, 0));

    TEST_ASSERT_EQUAL(rec.n_gpu_layers, 1);
    TEST_ASSERT_EQUAL(rec.weights_vram_mb, static_cast<uint64_t>(1024));
    TEST_ASSERT_EQUAL(rec.weights_ram_mb, static_cast<uint64_t>(3072));
}

// RAM хватает и mlock разрешён.
void test_mlock_when_ram_fits() {
    const SystemProfile system =
        make_system(32768, 16384, 0, true, 0);
    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 4096, 0));

    TEST_ASSERT_TRUE(rec.mlock);
    TEST_ASSERT_TRUE(rec.mlock_feasible);
    TEST_ASSERT_FALSE(rec.no_mmap);
    TEST_ASSERT_TRUE(has_warning(rec, "GPU не найден"));
}

// mlock запрещён лимитом RLIMIT_MEMLOCK.
void test_mlock_denied_by_rlimit() {
    const SystemProfile system =
        make_system(32768, 16384, 64, false, 0);
    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 4096, 0));

    TEST_ASSERT_FALSE(rec.mlock);
    TEST_ASSERT_FALSE(rec.mlock_feasible);
    TEST_ASSERT_TRUE(has_warning(rec, "RLIMIT_MEMLOCK"));
}

// Модель больше RAM: mlock нельзя, ожидается стриминг с диска.
void test_ram_shortage_warns_about_streaming() {
    SystemProfile system = make_system(8192, 2048, 0, true, 0);
    system.disks[0].rotational = true;
    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 16384, 0));

    TEST_ASSERT_FALSE(rec.mlock);
    TEST_ASSERT_TRUE(has_warning(rec, "не помещается в RAM"));
    TEST_ASSERT_TRUE(has_warning(rec, "HDD"));
}

// MoE: неэкспертные веса в VRAM, эксперты делятся между VRAM и CPU.
void test_moe_experts_split() {
    const SystemProfile system =
        make_system(32768, 16384, 0, true, 16384);
    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 8, 20480, 16384));

    TEST_ASSERT_EQUAL(rec.n_gpu_layers, 4);
    TEST_ASSERT_FALSE(rec.cpu_moe);
    TEST_ASSERT_EQUAL(rec.n_cpu_moe, 2);
    TEST_ASSERT_EQUAL(rec.weights_vram_mb, static_cast<uint64_t>(12288));
    TEST_ASSERT_EQUAL(rec.weights_ram_mb, static_cast<uint64_t>(8192));
    TEST_ASSERT_TRUE(rec.flash_attn);
}

// MoE: VRAM не хватает даже на экспертов одного слоя — все эксперты на CPU.
void test_moe_all_experts_on_cpu() {
    const SystemProfile system =
        make_system(32768, 16384, 0, true, 2048);
    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 8, 20480, 16384));

    TEST_ASSERT_TRUE(rec.cpu_moe);
    TEST_ASSERT_EQUAL(rec.n_cpu_moe, 0);
    TEST_ASSERT_EQUAL(rec.weights_vram_mb, static_cast<uint64_t>(1024));
}

// Контекст больше обучающего ограничивается.
void test_context_clamped_to_training() {
    PlanOptions options;
    options.requested_ctx = 32768;
    const HardwareRecommendation rec = plan_hardware(
        make_system(32768, 16384, 0, true, 0),
        make_model(4, 0, 4096, 0), options);

    TEST_ASSERT_EQUAL(rec.ctx_size, 8192);
    TEST_ASSERT_TRUE(has_warning(rec, "больше обучающего"));
}

// Оценка KV: GQA-модель 32 слоя, 4096 эмбеддингов, 32 головы, 8 KV.
void test_kv_estimate() {
    ModelProfile model = make_model(32, 0, 4096, 0);
    model.n_embd = 4096;
    model.n_head = 32;
    model.n_head_kv = 8;

    TEST_ASSERT_EQUAL(estimate_kv_mb(model, 4096, "f16"),
                      static_cast<uint64_t>(512));
    TEST_ASSERT_EQUAL(estimate_kv_mb(model, 4096, "q8_0"),
                      static_cast<uint64_t>(272));
    TEST_ASSERT_EQUAL(estimate_kv_mb(model, 4096, "q4_0"),
                      static_cast<uint64_t>(144));
    TEST_ASSERT_EQUAL(estimate_kv_mb(model, 0, "f16"),
                      static_cast<uint64_t>(0));
}

// Несколько GPU: tensor_split по свободной VRAM, main_gpu — самый свободный.
void test_multi_gpu_split() {
    SystemProfile system = make_system(32768, 16384, 0, true, 8192);
    system.gpus.push_back({"Vulkan1", "Second GPU", 4096, 4096});

    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 4096, 0));

    TEST_ASSERT_EQUAL(rec.tensor_split, std::string("8192,4096"));
    TEST_ASSERT_EQUAL(rec.main_gpu, 0);
}

// Пользователь запретил GPU: всё в RAM, даже если GPU есть.
void test_gpu_disabled_by_options() {
    PlanOptions options;
    options.prefer_gpu = false;
    const HardwareRecommendation rec = plan_hardware(
        make_system(32768, 16384, 0, true, 8192),
        make_model(4, 0, 4096, 0), options);

    TEST_ASSERT_EQUAL(rec.n_gpu_layers, 0);
    TEST_ASSERT_EQUAL(rec.weights_ram_mb, static_cast<uint64_t>(4096));
}

// GPU с общей памятью (iGPU): VRAM и RAM — один пул. Бюджет VRAM не может
// превышать остаток RAM, а mlock решается по всему footprint модели.
void test_shared_gpu_memory_budget() {
    SystemProfile system = make_system(8192, 4096, 0, true, 4096);
    system.gpus[0].shared_memory = true;

    const HardwareRecommendation rec =
        plan_hardware(system, make_model(4, 0, 4096, 0));

    // vram_budget = min(4096 - 512, 4096 - 1536) = 2560 MiB.
    TEST_ASSERT_EQUAL(rec.n_gpu_layers, 2);
    TEST_ASSERT_EQUAL(rec.weights_vram_mb, static_cast<uint64_t>(2048));
    TEST_ASSERT_EQUAL(rec.weights_ram_mb, static_cast<uint64_t>(2048));
    // Даже «VRAM»-часть живёт в RAM: 4096 MiB весов не влезают в 4096 доступных.
    TEST_ASSERT_FALSE(rec.mlock);
    TEST_ASSERT_FALSE(rec.mlock_feasible);
    TEST_ASSERT_TRUE(has_warning(rec, "общей памятью"));

    // Для сравнения: та же машина с дискретной GPU mlock разрешает.
    SystemProfile discrete = make_system(8192, 4096, 0, true, 4096);
    const HardwareRecommendation drec =
        plan_hardware(discrete, make_model(4, 0, 4096, 0));
    TEST_ASSERT_TRUE(drec.mlock);
}

int main() {
    REGISTER_TEST(test_threads);
    REGISTER_TEST(test_dense_model_fits_vram);
    REGISTER_TEST(test_dense_model_partial_offload);
    REGISTER_TEST(test_mlock_when_ram_fits);
    REGISTER_TEST(test_mlock_denied_by_rlimit);
    REGISTER_TEST(test_ram_shortage_warns_about_streaming);
    REGISTER_TEST(test_moe_experts_split);
    REGISTER_TEST(test_moe_all_experts_on_cpu);
    REGISTER_TEST(test_context_clamped_to_training);
    REGISTER_TEST(test_kv_estimate);
    REGISTER_TEST(test_multi_gpu_split);
    REGISTER_TEST(test_gpu_disabled_by_options);
    REGISTER_TEST(test_shared_gpu_memory_budget);
    return test::TestRunner::instance().run();
}
