#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/gguf_inspector.h"
#include "core/system_probe.h"

namespace llama_gui {
namespace core {

/**
 * @brief Пожелания пользователя для планировщика.
 */
struct PlanOptions {
    int requested_ctx = 4096;    ///< Желаемый контекст (0 = 4096)
    bool prefer_gpu = true;      ///< Использовать GPU, если он есть
    bool allow_mlock = true;     ///< Разрешить mlock, когда RAM хватает
    uint64_t reserve_ram_mb = 1536;   ///< Запас под приложение и ОС
    uint64_t reserve_vram_mb = 512;   ///< Запас под драйвер и вычисления
};

/**
 * @brief Рекомендация по раскладке модели и потокам.
 *
 * Чистый результат правил: в Settings и в llama-server его переносит слой UI.
 */
struct HardwareRecommendation {
    // GPU
    int n_gpu_layers = 0;
    std::string split_mode = "layer";
    int main_gpu = 0;
    std::string tensor_split;
    bool no_kv_offload = false;
    int n_cpu_moe = 0;   ///< Сколько MoE-слоёв оставить на CPU (--n-cpu-moe)
    bool cpu_moe = false; ///< Все эксперты на CPU (--cpu-moe)
    bool flash_attn = false;
    bool mlock = false;
    bool no_mmap = false;
    bool mlock_feasible = false; ///< RAM и RLIMIT_MEMLOCK позволяют mlock

    // CPU
    int threads = 1;
    int threads_batch = 1;

    // Контекст и KV
    int ctx_size = 4096;
    std::string cache_type_k = "f16";
    std::string cache_type_v = "f16";

    // Оценки, MiB
    uint64_t weights_vram_mb = 0;
    uint64_t weights_ram_mb = 0;
    uint64_t kv_vram_mb = 0;
    uint64_t kv_ram_mb = 0;

    std::vector<std::string> warnings;
    std::vector<std::string> notes;
};

/**
 * @brief Оценка KV-cache в MiB.
 *
 * 2 (K+V) * слои * KV-головы * head_dim * ctx * байт на элемент.
 * Без модели/контекста возвращает 0.
 */
uint64_t estimate_kv_mb(const ModelProfile& model, int ctx,
                       const std::string& cache_type);

/**
 * @brief Подобрать настройки под железо и модель.
 *
 * Правила детерминированные: сначала KV в VRAM, затем неэкспертные веса,
 * затем эксперты, в конце решение об mlock/mmap.
 */
HardwareRecommendation plan_hardware(
    const SystemProfile& system,
    const ModelProfile& model,
    const PlanOptions& options = PlanOptions());

} // namespace core
} // namespace llama_gui
