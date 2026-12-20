#include "../../include/core/hardware_profile.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <sstream>

namespace llama_gui {
namespace core {

namespace {

std::string format_auto_int(int value) {
    return value == -1 ? "auto" : std::to_string(value);
}

std::string format_moe(int cpu_moe, int n_cpu_moe) {
    if (cpu_moe) {
        return "all";
    }
    return n_cpu_moe > 0 ? std::to_string(n_cpu_moe) + " layers" : "none";
}

std::string flash_attn_to_string(GPUSettings::FlashAttention value) {
    switch (value) {
        case GPUSettings::FlashAttention::Enabled:  return "on";
        case GPUSettings::FlashAttention::Disabled: return "off";
        default:                                    return "auto";
    }
}

nlohmann::json model_to_json(const ModelProfile& model) {
    return {
        {"path", model.path},
        {"name", model.name},
        {"architecture", model.architecture},
        {"n_layer", model.n_layer},
        {"n_expert", model.n_expert},
        {"n_expert_used", model.n_expert_used},
        {"n_embd", model.n_embd},
        {"n_head", model.n_head},
        {"n_head_kv", model.n_head_kv},
        {"n_ctx_train", model.n_ctx_train},
        {"file_mb", model.file_size / (1024 * 1024)},
        {"tensor_mb", model.tensor_bytes / (1024 * 1024)},
        {"expert_mb", model.expert_bytes / (1024 * 1024)},
        {"attention_mb", model.attention_bytes / (1024 * 1024)},
        {"embedding_mb", model.embedding_bytes / (1024 * 1024)},
        {"expert_share", model.expert_share()},
        {"is_moe", model.is_moe()},
    };
}

nlohmann::json recommendation_to_json(const HardwareRecommendation& rec) {
    return {
        {"n_gpu_layers", rec.n_gpu_layers},
        {"split_mode", rec.split_mode},
        {"main_gpu", rec.main_gpu},
        {"tensor_split", rec.tensor_split},
        {"no_kv_offload", rec.no_kv_offload},
        {"n_cpu_moe", rec.n_cpu_moe},
        {"cpu_moe", rec.cpu_moe},
        {"flash_attn", rec.flash_attn},
        {"mlock", rec.mlock},
        {"no_mmap", rec.no_mmap},
        {"threads", rec.threads},
        {"threads_batch", rec.threads_batch},
        {"ctx_size", rec.ctx_size},
        {"cache_type_k", rec.cache_type_k},
        {"cache_type_v", rec.cache_type_v},
        {"weights_vram_mb", rec.weights_vram_mb},
        {"weights_ram_mb", rec.weights_ram_mb},
        {"kv_vram_mb", rec.kv_vram_mb},
        {"kv_ram_mb", rec.kv_ram_mb},
        {"warnings", rec.warnings},
        {"notes", rec.notes},
    };
}

} // namespace

std::string hardware_profile_path() {
    return (std::filesystem::path(SystemProbe::default_cache_dir()) /
            "hardware.json").string();
}

HardwarePlan build_hardware_plan(const Settings& settings, bool save_cache) {
    HardwarePlan plan;

    const std::string model_path = settings.get_model_path();
    const std::string server_path = settings.server_runtime().server_binary_path;

    plan.system = SystemProbe::probe(model_path, server_path);
    plan.model = model_path.empty() ? ModelProfile{} : inspect_model(model_path);
    plan.recommendation = plan_hardware(plan.system, plan.model);

    // Кэшируем только систему: профиль модели привязан к файлу и проверяется
    // по size+mtime внутри inspect_model.
    if (save_cache) {
        SystemProbe::save(hardware_profile_path(), plan.system);
    }
    return plan;
}

bool load_hardware_profile(SystemProfile& system) {
    return SystemProbe::load(hardware_profile_path(), system);
}

std::vector<HardwareDiffEntry> diff_hardware_recommendation(
    const HardwareRecommendation& recommendation, const Settings& settings) {
    std::vector<HardwareDiffEntry> entries;

    auto add = [&](const std::string& label, const std::string& current,
                   const std::string& recommended) {
        HardwareDiffEntry entry;
        entry.label = label;
        entry.current = current;
        entry.recommended = recommended;
        entry.applies = current != recommended;
        entries.push_back(std::move(entry));
    };

    const auto& gpu = settings.gpu();
    const auto& batch = settings.batch();
    const auto& cache = settings.cache();

    add("GPU layers", std::to_string(gpu.n_gpu_layers),
        std::to_string(recommendation.n_gpu_layers));
    add("Split mode", gpu.get_split_mode_string(), recommendation.split_mode);
    add("Main GPU", std::to_string(gpu.main_gpu),
        std::to_string(recommendation.main_gpu));

    if (!recommendation.tensor_split.empty()) {
        add("Tensor split", gpu.tensor_split.empty() ? "auto" : gpu.tensor_split,
            recommendation.tensor_split);
    }

    add("KV cache in VRAM", gpu.no_kv_offload ? "no" : "yes",
        recommendation.no_kv_offload ? "no" : "yes");
    add("MoE experts on CPU", format_moe(gpu.cpu_moe, gpu.n_cpu_moe),
        format_moe(recommendation.cpu_moe, recommendation.n_cpu_moe));

    // Flash Attention только включаем: "auto" и "off" не трогаем.
    if (recommendation.flash_attn) {
        add("Flash Attention", flash_attn_to_string(gpu.flash_attn), "on");
    }

    add("Memory lock (mlock)", gpu.mlock ? "on" : "off",
        recommendation.mlock ? "on" : "off");
    add("Memory mapping", gpu.no_mmap ? "no-mmap" : "mmap",
        recommendation.no_mmap ? "no-mmap" : "mmap");

    add("Generation threads", format_auto_int(batch.threads),
        std::to_string(recommendation.threads));
    add("Batch threads", format_auto_int(batch.threads_batch),
        std::to_string(recommendation.threads_batch));

    std::string current_ctx = std::to_string(batch.ctx_size);
    if (settings.chat().n_ctx != batch.ctx_size) {
        current_ctx += " / chat " + std::to_string(settings.chat().n_ctx);
    }
    add("Context size", current_ctx, std::to_string(recommendation.ctx_size));

    add("KV cache type K", CacheSettings::cache_type_to_string(cache.cache_type_k),
        recommendation.cache_type_k);
    add("KV cache type V", CacheSettings::cache_type_to_string(cache.cache_type_v),
        recommendation.cache_type_v);

    return entries;
}

void apply_hardware_recommendation(const HardwareRecommendation& recommendation,
                                   Settings& settings) {
    auto& gpu = settings.gpu();
    gpu.n_gpu_layers = recommendation.n_gpu_layers;
    gpu.set_split_mode(recommendation.split_mode);
    gpu.main_gpu = recommendation.main_gpu;
    if (!recommendation.tensor_split.empty()) {
        gpu.tensor_split = recommendation.tensor_split;
    }
    gpu.no_kv_offload = recommendation.no_kv_offload;
    gpu.cpu_moe = recommendation.cpu_moe;
    gpu.n_cpu_moe = recommendation.n_cpu_moe;
    if (recommendation.flash_attn) {
        gpu.flash_attn = GPUSettings::FlashAttention::Enabled;
    }
    gpu.mlock = recommendation.mlock;
    gpu.no_mmap = recommendation.no_mmap;

    auto& batch = settings.batch();
    batch.threads = recommendation.threads;
    batch.threads_batch = recommendation.threads_batch;
    batch.ctx_size = recommendation.ctx_size;

    // Держим [chat].n_ctx и [batch].ctx_size согласованными: sync_ctx_size
    // отдаёт приоритет [chat], и рассинхрон молча пережил бы применение.
    settings.chat().n_ctx = recommendation.ctx_size;

    auto& cache = settings.cache();
    cache.cache_type_k = CacheSettings::cache_type_from_string(recommendation.cache_type_k);
    cache.cache_type_v = CacheSettings::cache_type_from_string(recommendation.cache_type_v);
}

std::string model_profile_json(const ModelProfile& model) {
    return model_to_json(model).dump(2);
}

std::string hardware_plan_json(const HardwarePlan& plan, const Settings& settings) {
    nlohmann::json j;

    // Система уже умеет в JSON; модель и рекомендация собираются здесь, чтобы
    // инспектор и планировщик не зависели от nlohmann в своих заголовках.
    try {
        j["system"] = nlohmann::json::parse(SystemProbe::to_json(plan.system));
    } catch (const std::exception&) {
        j["system"] = nlohmann::json::object();
    }
    j["model"] = model_to_json(plan.model);
    j["recommendation"] = recommendation_to_json(plan.recommendation);

    j["diff"] = nlohmann::json::array();
    for (const auto& entry :
         diff_hardware_recommendation(plan.recommendation, settings)) {
        j["diff"].push_back({
            {"label", entry.label},
            {"current", entry.current},
            {"recommended", entry.recommended},
            {"applies", entry.applies},
        });
    }

    return j.dump(2);
}

std::string hardware_plan_report(const HardwarePlan& plan, const Settings& settings) {
    std::ostringstream out;
    const auto& system = plan.system;

    out << "System\n";
    out << "- CPU: " << (system.cpu.model.empty() ? "unknown" : system.cpu.model)
        << " (" << system.cpu.physical_cores << " physical / "
        << system.cpu.logical_cores << " logical, NUMA "
        << system.cpu.numa_nodes << ", " << system.cpu.max_mhz << " MHz)\n";
    out << "- RAM: " << system.memory.available_mb << " MiB available of "
        << system.memory.total_mb << " MiB, swap "
        << system.memory.swap_free_mb << "/" << system.memory.swap_total_mb
        << " MiB\n";
    out << "- Memlock limit: "
        << (system.memory.memlock_unlimited
                ? "unlimited"
                : std::to_string(system.memory.memlock_limit_kb) + " KiB")
        << "\n";
    for (const auto& gpu : system.gpus) {
        out << "- GPU " << gpu.backend << ": " << gpu.name << " ("
            << gpu.vram_free_mb << " / " << gpu.vram_total_mb
            << " MiB free"
            << (gpu.shared_memory ? ", shared with RAM" : "") << ")\n";
    }
    if (system.gpus.empty()) {
        out << "- GPU: none\n";
    }
    for (const auto& disk : system.disks) {
        out << "- Disk " << disk.path << ": " << disk.free_gb << " / "
            << disk.total_gb << " GiB free"
            << (disk.rotational ? " (HDD)" : " (SSD)") << "\n";
    }

    out << "\nModel\n";
    if (plan.model.valid()) {
        out << "- " << (plan.model.name.empty() ? plan.model.path : plan.model.name)
            << " (" << (plan.model.architecture.empty() ? "unknown"
                                                        : plan.model.architecture)
            << ")\n";
        out << "- Layers " << plan.model.n_layer << ", experts "
            << plan.model.n_expert << " (used " << plan.model.n_expert_used
            << "), heads " << plan.model.n_head << " (KV "
            << plan.model.n_head_kv << ")\n";
        out << "- Weights " << (plan.model.tensor_bytes / (1024 * 1024))
            << " MiB, experts " << (plan.model.expert_bytes / (1024 * 1024))
            << " MiB (" << static_cast<int>(plan.model.expert_share() * 100)
            << "%)\n";
    } else {
        out << "- not set or unreadable\n";
    }

    out << "\nRecommendation\n";
    for (const auto& entry :
         diff_hardware_recommendation(plan.recommendation, settings)) {
        out << "- " << entry.label << ": " << entry.current << " -> "
            << entry.recommended << (entry.applies ? " (change)" : "") << "\n";
    }

    if (!plan.recommendation.warnings.empty()) {
        out << "\nWarnings\n";
        for (const auto& warning : plan.recommendation.warnings) {
            out << "! " << warning << "\n";
        }
    }
    if (!plan.recommendation.notes.empty()) {
        out << "\nNotes\n";
        for (const auto& note : plan.recommendation.notes) {
            out << "- " << note << "\n";
        }
    }

    return out.str();
}

} // namespace core
} // namespace llama_gui
