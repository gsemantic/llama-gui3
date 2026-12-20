#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/hardware_planner.h"
#include "core/settings.h"

namespace llama_gui {
namespace core {

/**
 * @brief Одна строка таблицы «сейчас → рекомендуется».
 */
struct HardwareDiffEntry {
    std::string label;
    std::string current;
    std::string recommended;
    bool applies = false;  ///< true, если значения различаются
};

/**
 * @brief Снимок: система + модель + рекомендация.
 */
struct HardwarePlan {
    SystemProfile system;
    ModelProfile model;
    HardwareRecommendation recommendation;
};

/**
 * @brief Собрать план для текущего профиля.
 *
 * Делает пробу железа, инспекцию модели и прогон правил. Снимок системы
 * (не модели) кэшируется в data_dir/hardware.json, если save_cache.
 */
HardwarePlan build_hardware_plan(const Settings& settings, bool save_cache = true);

/// Загрузить последний снимок системы из hardware.json.
bool load_hardware_profile(SystemProfile& system);

/// Путь к кэшу снимка системы.
std::string hardware_profile_path();

/// Разница между текущими настройками и рекомендацией (для UI).
std::vector<HardwareDiffEntry> diff_hardware_recommendation(
    const HardwareRecommendation& recommendation, const Settings& settings);

/// Перенести рекомендацию в настройки (GPU, batch, context, KV-cache).
void apply_hardware_recommendation(const HardwareRecommendation& recommendation,
                                   Settings& settings);

/// План одной JSON-структурой (система, модель, рекомендация, diff).
std::string hardware_plan_json(const HardwarePlan& plan, const Settings& settings);

/// План человекочитаемым текстом (для промпта агента и логов).
std::string hardware_plan_report(const HardwarePlan& plan, const Settings& settings);

/// Профиль модели одной JSON-структурой.
std::string model_profile_json(const ModelProfile& model);

} // namespace core
} // namespace llama_gui
