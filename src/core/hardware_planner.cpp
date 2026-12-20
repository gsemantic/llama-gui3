#include "../../include/core/hardware_planner.h"

#include <algorithm>
#include <cmath>

namespace llama_gui {
namespace core {

namespace {

constexpr uint64_t kMb = 1024ull * 1024ull;
constexpr uint64_t kComputeReserveMb = 256; // буферы вычислений на GPU

uint64_t bytes_to_mb(uint64_t bytes) {
    return (bytes + kMb - 1) / kMb;
}

// Байт на элемент KV-cache с учётом квантования (блок 32).
double cache_bytes_per_element(const std::string& type) {
    if (type == "f32") return 4.0;
    if (type == "q8_0") return 34.0 / 32.0;
    if (type == "q5_0") return 22.0 / 32.0;
    if (type == "q5_1") return 24.0 / 32.0;
    if (type == "q4_1") return 20.0 / 32.0;
    if (type == "q4_0") return 18.0 / 32.0;
    return 2.0; // f16/bf16
}

} // namespace

uint64_t estimate_kv_mb(const ModelProfile& model, int ctx,
                       const std::string& cache_type) {
    if (ctx <= 0 || model.n_layer <= 0 || model.n_embd <= 0 ||
        model.n_head <= 0) {
        return 0;
    }
    const int head_dim = model.n_embd / model.n_head;
    const int kv_heads = model.n_head_kv > 0 ? model.n_head_kv : model.n_head;
    const double bytes = 2.0 * model.n_layer * kv_heads * head_dim * ctx *
                         cache_bytes_per_element(cache_type);
    return static_cast<uint64_t>(
        std::ceil(bytes / static_cast<double>(kMb)));
}

HardwareRecommendation plan_hardware(const SystemProfile& system,
                                     const ModelProfile& model,
                                     const PlanOptions& options) {
    HardwareRecommendation rec;

    // --- Потоки ---
    rec.threads = system.suggested_threads();
    rec.threads_batch = system.suggested_batch_threads();
    rec.notes.push_back(
        "Потоки: генерация " + std::to_string(rec.threads) +
        " (физические ядра), батч " + std::to_string(rec.threads_batch) + ".");

    // --- Контекст ---
    int ctx = options.requested_ctx > 0 ? options.requested_ctx : 4096;
    if (model.n_ctx_train > 0 && ctx > model.n_ctx_train) {
        rec.warnings.push_back(
            "Запрошенный контекст " + std::to_string(ctx) +
            " больше обучающего " + std::to_string(model.n_ctx_train) +
            ": ограничен.");
        ctx = model.n_ctx_train;
    }
    rec.ctx_size = ctx;

    // --- Размеры модели ---
    const uint64_t weights_mb =
        std::max<uint64_t>(bytes_to_mb(model.file_size), 1);
    const uint64_t expert_mb = std::min(bytes_to_mb(model.expert_bytes), weights_mb);
    const uint64_t non_expert_mb = weights_mb - expert_mb;
    const int layers = std::max(model.n_layer, 1);

    // KV сначала f16; при нехватке памяти понизим до q8_0.
    uint64_t kv_mb = estimate_kv_mb(model, ctx, "f16");

    // --- Бюджет VRAM ---
    const bool shared_gpu = system.has_shared_gpu();
    uint64_t vram_budget = 0;
    if (options.prefer_gpu && system.has_gpu()) {
        const uint64_t free_vram = system.free_vram_mb();
        vram_budget = free_vram > options.reserve_vram_mb
            ? free_vram - options.reserve_vram_mb
            : 0;
        if (shared_gpu) {
            // У iGPU «VRAM» берётся из системной RAM: это один пул, а не
            // два независимых бюджета.
            const uint64_t ram_budget =
                system.memory.usable_mb(options.reserve_ram_mb);
            vram_budget = std::min(vram_budget, ram_budget);
            rec.warnings.push_back(
                "GPU с общей памятью (iGPU): VRAM входит в системную RAM, "
                "бюджеты не суммируются.");
        }
    }

    if (vram_budget == 0) {
        rec.weights_ram_mb = weights_mb;
        rec.kv_ram_mb = kv_mb;
        if (!system.has_gpu()) {
            rec.warnings.push_back("GPU не найден: генерация только на CPU.");
        } else {
            rec.warnings.push_back("Свободной VRAM нет: всё остаётся в RAM.");
        }
    } else {
        // Несколько GPU: делим пропорционально свободной памяти.
        if (system.gpus.size() > 1) {
            std::string split;
            size_t best = 0;
            for (size_t i = 0; i < system.gpus.size(); ++i) {
                if (i > 0) {
                    split += ",";
                }
                split += std::to_string(
                    std::max<uint64_t>(system.gpus[i].vram_free_mb, 1));
                if (system.gpus[i].vram_free_mb >
                    system.gpus[best].vram_free_mb) {
                    best = i;
                }
            }
            rec.tensor_split = split;
            rec.main_gpu = static_cast<int>(best);
        }

        uint64_t vram_left = vram_budget;

        // 1) KV-cache в VRAM: он даёт больше всего и должен лежать на GPU.
        if (kv_mb + kComputeReserveMb <= vram_left) {
            rec.kv_vram_mb = kv_mb;
            vram_left -= kv_mb;
        } else {
            const uint64_t kv_q8 = estimate_kv_mb(model, ctx, "q8_0");
            if (kv_q8 + kComputeReserveMb <= vram_left) {
                rec.cache_type_k = "q8_0";
                rec.cache_type_v = "q8_0";
                rec.flash_attn = true;
                rec.kv_vram_mb = kv_q8;
                vram_left -= kv_q8;
                rec.notes.push_back(
                    "KV-cache в q8_0 (нужен Flash Attention), чтобы "
                    "поместиться в VRAM.");
            } else {
                rec.no_kv_offload = true;
                rec.kv_ram_mb = kv_mb;
                rec.warnings.push_back(
                    "VRAM не хватает под KV-cache: он останется в RAM.");
            }
        }

        // 2) Веса.
        if (model.is_moe()) {
            // Внимание и общие части слоёв отправляем на GPU целиком.
            if (non_expert_mb <= vram_left) {
                rec.n_gpu_layers = layers;
                rec.weights_vram_mb = non_expert_mb;
                vram_left -= non_expert_mb;
            } else {
                const uint64_t per_layer_non_expert =
                    (non_expert_mb + layers - 1) / layers;
                rec.n_gpu_layers = static_cast<int>(std::min<uint64_t>(
                    layers, vram_left / std::max<uint64_t>(per_layer_non_expert, 1)));
                rec.weights_vram_mb = per_layer_non_expert * rec.n_gpu_layers;
                vram_left = vram_left > rec.weights_vram_mb
                    ? vram_left - rec.weights_vram_mb : 0;
                rec.warnings.push_back(
                    "VRAM не хватает на все неэкспертные веса: часть слоёв "
                    "останется в RAM.");
            }

            // 3) Эксперты: остаток VRAM отдаём им.
            if (expert_mb > 0) {
                if (expert_mb <= vram_left) {
                    rec.weights_vram_mb += expert_mb;
                } else {
                    const uint64_t per_layer_expert =
                        (expert_mb + layers - 1) / layers;
                    const uint64_t expert_layers = std::min<uint64_t>(
                        layers, vram_left / std::max<uint64_t>(per_layer_expert, 1));
                    if (expert_layers == 0) {
                        rec.cpu_moe = true;
                        rec.notes.push_back(
                            "Эксперты MoE целиком в RAM/на диске: VRAM отдана "
                            "вниманию и KV.");
                    } else {
                        rec.n_cpu_moe = static_cast<int>(layers - expert_layers);
                        rec.weights_vram_mb += per_layer_expert * expert_layers;
                        rec.notes.push_back(
                            "Эксперты: в VRAM " + std::to_string(expert_layers) +
                            " слоёв, в CPU " + std::to_string(rec.n_cpu_moe) + ".");
                    }
                }
            }
        } else {
            // Плотная модель: слоёв на GPU столько, сколько влезает.
            const uint64_t per_layer = (weights_mb + layers - 1) / layers;
            rec.n_gpu_layers = static_cast<int>(std::min<uint64_t>(
                layers, vram_left / std::max<uint64_t>(per_layer, 1)));
            rec.weights_vram_mb = per_layer * rec.n_gpu_layers;
            if (rec.n_gpu_layers == 0) {
                rec.warnings.push_back(
                    "VRAM не хватает даже на один слой: генерация на CPU.");
            }
        }

        rec.weights_ram_mb = weights_mb > rec.weights_vram_mb
            ? weights_mb - rec.weights_vram_mb : 0;
    }

    // --- mlock / mmap ---
    uint64_t footprint_mb = rec.weights_ram_mb + rec.kv_ram_mb;
    if (shared_gpu) {
        // «VRAM» iGPU тоже живёт в системной RAM: для mlock важен весь
        // footprint модели и KV, а не только часть, оставшаяся на CPU.
        footprint_mb = weights_mb + kv_mb;
    }
    const uint64_t usable_ram = system.memory.available_mb > 0
        ? system.memory.available_mb : system.memory.total_mb;
    const bool ram_known = usable_ram > 0;

    const bool fits_ram = ram_known &&
        footprint_mb + options.reserve_ram_mb <= usable_ram;
    const bool memlock_ok = system.memory.memlock_unlimited ||
        (rec.weights_ram_mb > 0 &&
         system.memory.memlock_limit_kb >= rec.weights_ram_mb * 1024);
    rec.mlock_feasible = fits_ram && memlock_ok;

    if (options.allow_mlock && rec.weights_ram_mb > 0 && fits_ram && memlock_ok) {
        rec.mlock = true;
        rec.notes.push_back(
            "mlock включён: веса в RAM не будут вытеснены в подкачку.");
    } else {
        rec.mlock = false;
        rec.no_mmap = false;
        if (rec.weights_ram_mb > 0 && options.allow_mlock && !memlock_ok) {
            rec.warnings.push_back(
                "mlock недоступен: RLIMIT_MEMLOCK = " +
                std::to_string(system.memory.memlock_limit_kb) +
                " КБ; поднимите `ulimit -l`.");
        }
        if (ram_known && !fits_ram && rec.weights_ram_mb > 0) {
            rec.warnings.push_back(
                "Модель не помещается в RAM: эксперты будут читаться с диска "
                "через mmap.");
            if (!system.disks.empty() && system.disks[0].rotational) {
                rec.warnings.push_back(
                    "Диск HDD: стриминг экспертов будет медленным.");
            }
            if (!system.disks.empty() &&
                system.disks[0].free_gb * 1024 < weights_mb + 1024) {
                rec.warnings.push_back(
                    "Свободного места на диске меньше размера модели.");
            }
        }
    }

    // Flash Attention полезен при квантованном KV и для MoE.
    if (rec.cache_type_k != "f16" || model.is_moe()) {
        rec.flash_attn = true;
    }

    return rec;
}

} // namespace core
} // namespace llama_gui
