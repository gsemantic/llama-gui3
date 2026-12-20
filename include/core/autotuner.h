#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "core/hardware_planner.h"
#include "core/hardware_profile.h"
#include "core/settings.h"

namespace llama_gui {
namespace core {

class ModelPerformanceManager;

/**
 * @brief Один кандидат на перебор.
 *
 * Только те поля, где перебор реально что-то меняет: потоки, GPU-слои,
 * MoE-раскладка, mlock и тип KV-cache.
 */
struct AutotuneCandidate {
    std::string label;
    int n_gpu_layers = 0;
    int threads = 1;
    int threads_batch = 1;
    int n_cpu_moe = 0;
    bool cpu_moe = false;
    bool mlock = false;
    std::string cache_type_k = "f16";
    std::string cache_type_v = "f16";
};

/**
 * @brief Измерение одного кандидата (llama-bench или /metrics).
 */
struct AutotuneMeasurement {
    double gen_tps = 0.0;     ///< Генерация, токенов/с
    double prompt_tps = 0.0;  ///< Промпт, токенов/с
    double ttft_ms = 0.0;     ///< Время до первого токена
    int tokens_generated = 0;
    double duration_ms = 0.0;
    bool success = false;
    std::string error;
};

struct AutotuneResult {
    AutotuneCandidate candidate;
    AutotuneMeasurement measurement;
    double score = 0.0;
};

struct AutotunePlan {
    std::vector<AutotuneCandidate> candidates;
    HardwareRecommendation baseline;
};

/**
 * @brief Построить план перебора из рекомендации по железу.
 *
 * Первый кандидат — baseline. Дальше (если влезают в max_candidates):
 * все логические ядра, все слои на GPU, все эксперты на CPU, mlock наоборот,
 * KV q8_0. Дубликаты и одинаковые конфигурации отбрасываются.
 */
AutotunePlan make_autotune_plan(const HardwarePlan& plan, int max_candidates = 5);

/**
 * @brief Оценка измерения: gen TPS основной, prompt TPS и TTFT поправками.
 *
 * Неуспешное измерение получает 0.
 */
double score_autotune_measurement(const AutotuneMeasurement& measurement);

/// Индекс лучшего результата или -1, если успешных нет.
int best_autotune_result(const std::vector<AutotuneResult>& results);

/// Перенести поля кандидата в настройки (контекст и устройство не трогает).
void apply_autotune_candidate(const AutotuneCandidate& candidate, Settings& settings);

/**
 * @brief Прогнать план.
 * @param plan план перебора
 * @param runCandidate измерение одного кандидата; может блокировать
 * @param stop_after_failures прервать после N неудач подряд (0 = не прерывать)
 */
std::vector<AutotuneResult> run_autotune(
    const AutotunePlan& plan,
    const std::function<AutotuneMeasurement(const AutotuneCandidate&)>& runCandidate,
    int stop_after_failures = 2);

/// Одна строка JSONL для истории автоподбора.
std::string autotune_result_json(const AutotuneResult& result, bool best);

/// Дописать результат в history.jsonl (создаёт файл и каталоги).
bool append_autotune_history(const std::string& path, const AutotuneResult& result,
                             bool best);

/// Записать лучшее измерение в статистику моделей.
void record_autotune_best(ModelPerformanceManager& stats,
                          const std::string& model_path,
                          const std::vector<AutotuneResult>& results);

} // namespace core
} // namespace llama_gui
