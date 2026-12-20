#include "../../include/core/autotuner.h"

#include "../../include/core/model_performance_stats.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

namespace llama_gui {
namespace core {

namespace {

AutotuneCandidate candidate_from_recommendation(
    const HardwareRecommendation& rec, const std::string& label) {
    AutotuneCandidate candidate;
    candidate.label = label;
    candidate.n_gpu_layers = rec.n_gpu_layers;
    candidate.threads = rec.threads;
    candidate.threads_batch = rec.threads_batch;
    candidate.n_cpu_moe = rec.n_cpu_moe;
    candidate.cpu_moe = rec.cpu_moe;
    candidate.mlock = rec.mlock;
    candidate.cache_type_k = rec.cache_type_k;
    candidate.cache_type_v = rec.cache_type_v;
    return candidate;
}

bool same_configuration(const AutotuneCandidate& a, const AutotuneCandidate& b) {
    return a.n_gpu_layers == b.n_gpu_layers && a.threads == b.threads &&
           a.threads_batch == b.threads_batch && a.n_cpu_moe == b.n_cpu_moe &&
           a.cpu_moe == b.cpu_moe && a.mlock == b.mlock &&
           a.cache_type_k == b.cache_type_k &&
           a.cache_type_v == b.cache_type_v;
}

void add_unique(std::vector<AutotuneCandidate>& candidates,
                const AutotuneCandidate& candidate, int max_candidates) {
    if (static_cast<int>(candidates.size()) >= max_candidates) {
        return;
    }
    for (const auto& existing : candidates) {
        if (same_configuration(existing, candidate)) {
            return;
        }
    }
    candidates.push_back(candidate);
}

} // namespace

AutotunePlan make_autotune_plan(const HardwarePlan& plan, int max_candidates) {
    AutotunePlan tune;
    tune.baseline = plan.recommendation;

    const int limit = std::max(max_candidates, 1);
    std::vector<AutotuneCandidate>& candidates = tune.candidates;

    const AutotuneCandidate baseline =
        candidate_from_recommendation(plan.recommendation, "baseline");
    add_unique(candidates, baseline, limit);

    // 1) Все логические ядра на генерацию (SMT иногда помогает на MoE).
    if (plan.system.suggested_batch_threads() != plan.system.suggested_threads()) {
        AutotuneCandidate candidate = baseline;
        candidate.label = "threads=logical";
        candidate.threads = plan.system.suggested_batch_threads();
        candidate.threads_batch = candidate.threads;
        add_unique(candidates, candidate, limit);
    }

    // 2) Все слои на GPU, если baseline оставил что-то в RAM.
    if (plan.system.has_gpu() && plan.model.n_layer > 0 &&
        baseline.n_gpu_layers < plan.model.n_layer) {
        AutotuneCandidate candidate = baseline;
        candidate.label = "gpu-layers=all";
        candidate.n_gpu_layers = plan.model.n_layer;
        add_unique(candidates, candidate, limit);
    }

    // 3) MoE: все эксперты на CPU против текущей раскладки.
    if (plan.model.is_moe() && !baseline.cpu_moe) {
        AutotuneCandidate candidate = baseline;
        candidate.label = "moe=cpu";
        candidate.cpu_moe = true;
        candidate.n_cpu_moe = 0;
        add_unique(candidates, candidate, limit);
    }

    // 4) mlock наоборот: проверяем, не вредит ли блокировка страниц.
    // Если RAM или RLIMIT_MEMLOCK не позволяют блокировку, кандидат
    // бессмыслен, а его «победа» по шуму подтолкнула бы к опасному mlock.
    if (baseline.mlock || plan.recommendation.mlock_feasible) {
        AutotuneCandidate candidate = baseline;
        candidate.label = baseline.mlock ? "mlock=off" : "mlock=on";
        candidate.mlock = !baseline.mlock;
        add_unique(candidates, candidate, limit);
    }

    // 5) KV q8_0: вдвое меньше памяти под контекст.
    if (baseline.cache_type_k == "f16") {
        AutotuneCandidate candidate = baseline;
        candidate.label = "kv=q8_0";
        candidate.cache_type_k = "q8_0";
        candidate.cache_type_v = "q8_0";
        add_unique(candidates, candidate, limit);
    }

    return tune;
}

double score_autotune_measurement(const AutotuneMeasurement& measurement) {
    if (!measurement.success || measurement.gen_tps <= 0.0) {
        return 0.0;
    }
    // Генерация важнее всего; промпт и задержка первого токена — поправки.
    double score = measurement.gen_tps;
    if (measurement.prompt_tps > 0.0) {
        score += 0.05 * measurement.prompt_tps;
    }
    if (measurement.ttft_ms > 0.0) {
        score -= 0.002 * measurement.ttft_ms;
    }
    return std::max(score, 0.0);
}

int best_autotune_result(const std::vector<AutotuneResult>& results) {
    int best = -1;
    double best_score = 0.0;
    for (size_t i = 0; i < results.size(); ++i) {
        if (!results[i].measurement.success) {
            continue;
        }
        if (best < 0 || results[i].score > best_score) {
            best = static_cast<int>(i);
            best_score = results[i].score;
        }
    }
    return best;
}

void apply_autotune_candidate(const AutotuneCandidate& candidate,
                              Settings& settings) {
    auto& gpu = settings.gpu();
    gpu.n_gpu_layers = candidate.n_gpu_layers;
    gpu.cpu_moe = candidate.cpu_moe;
    gpu.n_cpu_moe = candidate.n_cpu_moe;
    gpu.mlock = candidate.mlock;

    auto& batch = settings.batch();
    batch.threads = candidate.threads;
    batch.threads_batch = candidate.threads_batch;

    auto& cache = settings.cache();
    cache.cache_type_k = CacheSettings::cache_type_from_string(candidate.cache_type_k);
    cache.cache_type_v = CacheSettings::cache_type_from_string(candidate.cache_type_v);
}

std::vector<AutotuneResult> run_autotune(
    const AutotunePlan& plan,
    const std::function<AutotuneMeasurement(const AutotuneCandidate&)>& runCandidate,
    int stop_after_failures) {
    std::vector<AutotuneResult> results;
    if (!runCandidate) {
        return results;
    }

    int consecutive_failures = 0;
    for (const auto& candidate : plan.candidates) {
        AutotuneResult result;
        result.candidate = candidate;
        result.measurement = runCandidate(candidate);
        result.score = score_autotune_measurement(result.measurement);
        results.push_back(result);

        if (!result.measurement.success) {
            ++consecutive_failures;
            if (stop_after_failures > 0 &&
                consecutive_failures >= stop_after_failures) {
                break;
            }
        } else {
            consecutive_failures = 0;
        }
    }
    return results;
}

std::string autotune_result_json(const AutotuneResult& result, bool best) {
    nlohmann::json j;
    const auto now = std::chrono::system_clock::now();
    j["time"] = std::chrono::duration_cast<std::chrono::seconds>(
                    now.time_since_epoch()).count();
    j["label"] = result.candidate.label;
    j["best"] = best;
    j["score"] = result.score;

    j["measurement"] = {
        {"gen_tps", result.measurement.gen_tps},
        {"prompt_tps", result.measurement.prompt_tps},
        {"ttft_ms", result.measurement.ttft_ms},
        {"tokens_generated", result.measurement.tokens_generated},
        {"duration_ms", result.measurement.duration_ms},
        {"success", result.measurement.success},
        {"error", result.measurement.error},
    };

    j["candidate"] = {
        {"n_gpu_layers", result.candidate.n_gpu_layers},
        {"threads", result.candidate.threads},
        {"threads_batch", result.candidate.threads_batch},
        {"n_cpu_moe", result.candidate.n_cpu_moe},
        {"cpu_moe", result.candidate.cpu_moe},
        {"mlock", result.candidate.mlock},
        {"cache_type_k", result.candidate.cache_type_k},
        {"cache_type_v", result.candidate.cache_type_v},
    };

    return j.dump();
}

bool append_autotune_history(const std::string& path, const AutotuneResult& result,
                             bool best) {
    std::error_code ec;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
    std::ofstream file(path, std::ios::app);
    if (!file.is_open()) {
        return false;
    }
    file << autotune_result_json(result, best) << "\n";
    return file.good();
}

void record_autotune_best(ModelPerformanceManager& stats,
                          const std::string& model_path,
                          const std::vector<AutotuneResult>& results) {
    const int best = best_autotune_result(results);
    if (best < 0) {
        return;
    }
    const auto& measurement = results[best].measurement;
    stats.record_generation(model_path, measurement.gen_tps,
                            measurement.duration_ms,
                            static_cast<size_t>(measurement.tokens_generated),
                            0, 0);
}

} // namespace core
} // namespace llama_gui
