#include "../../include/core/server_manager.h"
#include "../../include/core/settings.h"
#include "../test_framework.h"

#include <string>

using namespace llama_gui::core;

namespace llama_gui {
namespace core {

/**
 * Друг ServerManager: доступ к приватным builders команды без раскрытия их
 * в публичный API. Тестируется именно сборка argv, а не запуск процесса.
 */
struct ServerCommandTestAccess {
    static std::string model(const ServerManager& m) { return m.build_model_args(); }
    static std::string gpu(const ServerManager& m) { return m.build_gpu_args(); }
    static std::string batch(const ServerManager& m) { return m.build_batch_args(); }
    static std::string cache(const ServerManager& m) { return m.build_cache_args(); }
    static std::string server(const ServerManager& m) { return m.build_server_args(); }
    static std::string advanced(const ServerManager& m) { return m.build_advanced_args(); }

    // Подменить набор возможностей без запуска сервера.
    static void set_capabilities(ServerManager& m, const ServerCapabilities& caps) {
        m.capabilities_ = caps;
        m.capabilities_detected_ = true;
    }
};

} // namespace core
} // namespace llama_gui

namespace {

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

int count_occurrences(const std::string& haystack, const std::string& needle) {
    int count = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + needle.size())) {
        ++count;
    }
    return count;
}

} // namespace

// Потоки генерации берутся из [batch], а threads_http уходит отдельным
// флагом. Раньше threads_http подставлялся в --threads.
void test_threads_come_from_batch_and_http_has_own_flag() {
    Settings s;
    s.batch().threads = 8;
    s.batch().threads_batch = 16;
    s.batch().cpu_mask = "0xff";
    s.batch().priority = 1;
    s.batch().poll_level = 60;
    s.server_runtime().threads_http = 6;

    ServerManager m(s);
    const std::string batch = ServerCommandTestAccess::batch(m);
    const std::string server = ServerCommandTestAccess::server(m);

    TEST_ASSERT_TRUE(contains(batch, " --threads 8"));
    TEST_ASSERT_TRUE(contains(batch, " --threads-batch 16"));
    TEST_ASSERT_TRUE(contains(batch, " --cpu-mask 0xff"));
    TEST_ASSERT_TRUE(contains(batch, " --prio 1"));
    TEST_ASSERT_TRUE(contains(batch, " --poll 60"));

    TEST_ASSERT_TRUE(contains(server, " --threads-http 6"));
    TEST_ASSERT_FALSE(contains(server, " --threads 6"));
    TEST_ASSERT_FALSE(contains(batch, " --threads 6"));
}

// Дефолты не должны порождать флаги потоков: -1 означает "решает llama.cpp".
void test_defaults_do_not_emit_thread_flags() {
    Settings s;
    ServerManager m(s);

    const std::string batch = ServerCommandTestAccess::batch(m);
    const std::string server = ServerCommandTestAccess::server(m);

    TEST_ASSERT_FALSE(contains(batch, " --threads "));
    TEST_ASSERT_FALSE(contains(batch, " --threads-batch "));
    TEST_ASSERT_FALSE(contains(server, " --threads-http"));
}

// GPU-настройки, которые раньше жили только в профиле.
void test_gpu_settings_are_passed() {
    Settings s;
    s.gpu().split_mode = GPUSettings::SplitMode::Row;
    s.gpu().main_gpu = 1;
    s.gpu().no_kv_offload = true;
    s.gpu().no_op_offload = true;
    s.gpu().no_warmup = true;
    s.gpu().flash_attn = GPUSettings::FlashAttention::Disabled;
    s.gpu().defrag_thold = 0.25f;

    ServerManager m(s);
    const std::string gpu = ServerCommandTestAccess::gpu(m);

    TEST_ASSERT_TRUE(contains(gpu, " --split-mode row"));
    TEST_ASSERT_TRUE(contains(gpu, " --main-gpu 1"));
    TEST_ASSERT_TRUE(contains(gpu, " --no-kv-offload"));
    TEST_ASSERT_TRUE(contains(gpu, " --no-op-offload"));
    TEST_ASSERT_TRUE(contains(gpu, " --no-warmup"));
    TEST_ASSERT_TRUE(contains(gpu, " --flash-attn off"));
    TEST_ASSERT_TRUE(contains(gpu, " --defrag-thold 0.25"));
}

// MoE-раскладка: --cpu-moe и --n-cpu-moe взаимоисключающие.
void test_moe_placement_flags() {
    Settings s;
    s.gpu().n_cpu_moe = 8;
    ServerManager m(s);

    std::string gpu = ServerCommandTestAccess::gpu(m);
    TEST_ASSERT_TRUE(contains(gpu, " --n-cpu-moe 8"));
    TEST_ASSERT_FALSE(contains(gpu, " --cpu-moe"));

    // --cpu-moe сильнее: второй флаг не должен появиться.
    s.gpu().cpu_moe = true;
    gpu = ServerCommandTestAccess::gpu(m);
    TEST_ASSERT_TRUE(contains(gpu, " --cpu-moe"));
    TEST_ASSERT_FALSE(contains(gpu, " --n-cpu-moe"));
}

// MoE-поля должны переживать сохранение/загрузку профиля.
void test_moe_settings_json_roundtrip() {
    Settings s;
    s.gpu().cpu_moe = true;
    s.gpu().n_cpu_moe = 4;

    Settings loaded;
    TEST_ASSERT_TRUE(loaded.deserialize_from_json(s.serialize_to_json()));
    TEST_ASSERT_TRUE(loaded.gpu().cpu_moe);
    TEST_ASSERT_EQUAL(loaded.gpu().n_cpu_moe, 4);
}

// Дефолтные GPU-значения не засоряют команду.
void test_gpu_defaults_are_omitted() {
    Settings s;
    ServerManager m(s);
    const std::string gpu = ServerCommandTestAccess::gpu(m);

    TEST_ASSERT_FALSE(contains(gpu, " --split-mode"));
    TEST_ASSERT_FALSE(contains(gpu, " --main-gpu"));
    TEST_ASSERT_FALSE(contains(gpu, " --flash-attn"));
}

// -ot: шаблон и буфер доходят до сервера как есть.
void test_tensor_override_is_passed() {
    Settings s;
    s.tensor_override().add_override(
        "blk\\.\\d+\\.ffn_(up|down|gate)_exps\\.weight", "CPU");

    ServerManager m(s);
    const std::string advanced = ServerCommandTestAccess::advanced(m);

    TEST_ASSERT_TRUE(contains(
        advanced,
        " -ot blk\\.\\d+\\.ffn_(up|down|gate)_exps\\.weight=CPU"));
}

// Дубли [cache] и [server_runtime] не должны давать два одинаковых флага.
void test_cache_settings_are_passed_once() {
    Settings s;
    s.cache().cache_reuse = 256;
    s.cache().slot_save_path = "/tmp/kv";
    s.cache().swa_full = true;
    s.cache().no_context_shift = true;
    s.cache().cache_prompt = false;
    s.cache().slots_endpoint_enabled = false;
    s.server_runtime().cache_reuse = 512;
    s.server_runtime().slot_save_path = "/tmp/other";

    ServerManager m(s);
    const std::string cache = ServerCommandTestAccess::cache(m);

    TEST_ASSERT_TRUE(contains(cache, " --cache-reuse 256"));
    TEST_ASSERT_FALSE(contains(cache, " --cache-reuse 512"));
    TEST_ASSERT_TRUE(contains(cache, " --slot-save-path /tmp/kv"));
    TEST_ASSERT_FALSE(contains(cache, " --slot-save-path /tmp/other"));
    TEST_ASSERT_EQUAL(count_occurrences(cache, " --slot-save-path"), 1);
    TEST_ASSERT_TRUE(contains(cache, " --swa-full"));
    TEST_ASSERT_TRUE(contains(cache, " --no-context-shift"));
    TEST_ASSERT_TRUE(contains(cache, " --no-cache-prompt"));
    TEST_ASSERT_TRUE(contains(cache, " --no-slots"));
}

// Пустой [cache] откатывается на значения из [server_runtime].
void test_cache_falls_back_to_server_runtime() {
    Settings s;
    s.server_runtime().cache_reuse = 128;
    s.server_runtime().slot_save_path = "/tmp/runtime-kv";

    ServerManager m(s);
    const std::string cache = ServerCommandTestAccess::cache(m);

    TEST_ASSERT_TRUE(contains(cache, " --cache-reuse 128"));
    TEST_ASSERT_TRUE(contains(cache, " --slot-save-path /tmp/runtime-kv"));
}

// Неизвестный флаг серверу не передаётся: иначе он не стартует.
void test_unsupported_flags_are_omitted() {
    Settings s;
    s.gpu().n_cpu_moe = 4;
    s.gpu().flash_attn = GPUSettings::FlashAttention::Enabled;
    s.batch().threads = 8;

    ServerManager m(s);
    // Помощь знает только потоки и flash-attn как простой флаг.
    ServerCommandTestAccess::set_capabilities(
        m, ServerCapabilities::parse_help("--threads N\n-fa, --flash-attn\n"));

    const std::string gpu = ServerCommandTestAccess::gpu(m);
    TEST_ASSERT_FALSE(contains(gpu, " --n-cpu-moe"));
    TEST_ASSERT_TRUE(contains(gpu, " --flash-attn"));
    TEST_ASSERT_FALSE(contains(gpu, " --flash-attn on"));

    const std::string batch = ServerCommandTestAccess::batch(m);
    TEST_ASSERT_TRUE(contains(batch, " --threads 8"));
}

// Новая сборка принимает у -fa значение on|off, старая — нет.
void test_flash_attn_value_semantics() {
    Settings s;
    s.gpu().flash_attn = GPUSettings::FlashAttention::Disabled;
    ServerManager m(s);
    ServerCommandTestAccess::set_capabilities(
        m, ServerCapabilities::parse_help("--flash-attn [on|off|auto]\n"));

    TEST_ASSERT_TRUE(contains(ServerCommandTestAccess::gpu(m),
                              " --flash-attn off"));
}

// mlock/mmap остаются в advanced-группе.
void test_mlock_and_mmap_are_passed() {
    Settings s;
    s.gpu().mlock = true;
    s.gpu().no_mmap = true;

    ServerManager m(s);
    const std::string advanced = ServerCommandTestAccess::advanced(m);

    TEST_ASSERT_TRUE(contains(advanced, " --mlock"));
    TEST_ASSERT_TRUE(contains(advanced, " --no-mmap"));
}

// Серверные флаги: параллельные слоты, метрики и режимы работы.
void test_server_runtime_flags_are_passed() {
    Settings s;
    s.server_runtime().n_parallel = 2;
    s.server_runtime().metrics_enabled = true;
    s.server_runtime().embeddings_mode = true;
    s.server_runtime().reranking_mode = true;

    ServerManager m(s);
    const std::string server = ServerCommandTestAccess::server(m);

    TEST_ASSERT_TRUE(contains(server, " --parallel 2"));
    TEST_ASSERT_TRUE(contains(server, " --metrics"));
    TEST_ASSERT_TRUE(contains(server, " --embeddings"));
    TEST_ASSERT_TRUE(contains(server, " --reranking"));
}

// Устройство и мультимодальный проектор.
void test_model_device_and_mmproj_offload() {
    Settings s;
    s.model_loading().device = "CUDA0";
    s.model_loading().no_mmproj_offload = true;

    ServerManager m(s);
    const std::string model = ServerCommandTestAccess::model(m);

    TEST_ASSERT_TRUE(contains(model, " --device CUDA0"));
    TEST_ASSERT_TRUE(contains(model, " --no-mmproj-offload"));
}

int main() {
    REGISTER_TEST(test_threads_come_from_batch_and_http_has_own_flag);
    REGISTER_TEST(test_defaults_do_not_emit_thread_flags);
    REGISTER_TEST(test_gpu_settings_are_passed);
    REGISTER_TEST(test_moe_placement_flags);
    REGISTER_TEST(test_moe_settings_json_roundtrip);
    REGISTER_TEST(test_gpu_defaults_are_omitted);
    REGISTER_TEST(test_tensor_override_is_passed);
    REGISTER_TEST(test_cache_settings_are_passed_once);
    REGISTER_TEST(test_cache_falls_back_to_server_runtime);
    REGISTER_TEST(test_unsupported_flags_are_omitted);
    REGISTER_TEST(test_flash_attn_value_semantics);
    REGISTER_TEST(test_mlock_and_mmap_are_passed);
    REGISTER_TEST(test_server_runtime_flags_are_passed);
    REGISTER_TEST(test_model_device_and_mmproj_offload);
    return test::TestRunner::instance().run();
}
