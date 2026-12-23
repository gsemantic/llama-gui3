#include "../include/ui/advanced_settings_dialog.h"
#include "../include/core/autotuner.h"
#include "../include/core/system_probe.h"
#include "../include/bench/bench_common.h"
#include "../include/bench/llama_bench_runner.h"
#include "../include/ui/localization_manager.h"
#include "../external/imgui/imgui.h"
#include <chrono>
#include <filesystem>
#include <iostream>
#include "../include/ui/input_text_context_menu.h"

namespace llama_gui {
namespace ui {

AdvancedSettingsDialog::AdvancedSettingsDialog(Settings& settings)
    : settings_(settings) {}

AdvancedSettingsDialog::~AdvancedSettingsDialog() {
    autotune_cancel_ = true;
    if (autotune_thread_.joinable()) {
        autotune_thread_.join();
    }
}

void AdvancedSettingsDialog::HelpMarker(const std::string& desc) {
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void AdvancedSettingsDialog::render() {
    if (!show_dialog_) return;

    // Рендерим контент внутри SettingsDialog (без собственного popup)
    // Вертикальная панель с группами слева, контент справа
    ImGui::BeginChild("GroupsPanel", ImVec2(200, -ImGui::GetFrameHeightWithSpacing() * 4), true);

    ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.4f, 1.0f), "%s", TRF("settings.section.categories", "Categories"));
    ImGui::Separator();

    // GPU & Hardware
    if (ImGui::Selectable(TR("settings.category.gpu_hardware"), gpu_hardware_expanded_)) {
        gpu_hardware_expanded_ = true;
        sampling_generation_expanded_ = false;
        model_server_expanded_ = false;
        system_expanded_ = false;
    }

    // Sampling & Generation
    if (ImGui::Selectable(TR("settings.category.sampling_generation"), sampling_generation_expanded_)) {
        gpu_hardware_expanded_ = false;
        sampling_generation_expanded_ = true;
        model_server_expanded_ = false;
        system_expanded_ = false;
    }

    // Model & Server
    if (ImGui::Selectable(TR("settings.category.model_server"), model_server_expanded_)) {
        gpu_hardware_expanded_ = false;
        sampling_generation_expanded_ = false;
        model_server_expanded_ = true;
        system_expanded_ = false;
    }

    // System
    if (ImGui::Selectable(TR("settings.category.system"), system_expanded_)) {
        gpu_hardware_expanded_ = false;
        sampling_generation_expanded_ = false;
        model_server_expanded_ = false;
        system_expanded_ = true;
    }

    ImGui::EndChild();

    ImGui::SameLine();

    // Контент в зависимости от выбранной группы
    ImGui::BeginChild("ContentPanel", ImVec2(0, -ImGui::GetFrameHeightWithSpacing() * 4), true);

    if (gpu_hardware_expanded_) {
        render_gpu_hardware_group();
    } else if (sampling_generation_expanded_) {
        render_sampling_generation_group();
    } else if (model_server_expanded_) {
        render_model_server_group();
    } else if (system_expanded_) {
        render_system_group();
    }

    ImGui::EndChild();

    // Кнопки управления
    ImGui::Separator();
    if (ImGui::Button(TR("button.save"))) {
        save_settings();
        hide();
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("button.apply"))) {
        apply_settings();
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("button.reset"))) {
        reset_settings();
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("button.cancel"))) {
        cancel_settings();
    }

    // Статус
    if (!status_message_.empty()) {
        ImGui::SameLine();
        ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%s", status_message_.c_str());
    }
}

void AdvancedSettingsDialog::render_gpu_hardware_group() {
    ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.4f, 1.0f), "%s", TR("settings.category.gpu_hardware"));
    ImGui::Separator();

    if (ImGui::BeginTabBar("GPUHardwareTabs")) {

        if (ImGui::BeginTabItem(TR("settings.tab.gpu"), nullptr)) {
            current_tab_ = SettingsTab::GPU;
            render_gpu_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.cache"), nullptr)) {
            current_tab_ = SettingsTab::Cache;
            render_cache_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.hardware"), nullptr)) {
            current_tab_ = SettingsTab::Hardware;
            render_hardware_tab();
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }
}

void AdvancedSettingsDialog::render_sampling_generation_group() {
    ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.4f, 1.0f), "%s", TR("settings.category.sampling_generation"));
    ImGui::Separator();

    if (ImGui::BeginTabBar("SamplingGenerationTabs")) {

        if (ImGui::BeginTabItem(TR("settings.tab.sampling"), nullptr)) {
            current_tab_ = SettingsTab::SamplingBasic;
            render_sampling_basic_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.sampling_advanced"), nullptr)) {
            current_tab_ = SettingsTab::SamplingAdvanced;
            render_sampling_advanced_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.context"), nullptr)) {
            current_tab_ = SettingsTab::Context;
            render_context_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.rope"), nullptr)) {
            current_tab_ = SettingsTab::RoPE;
            render_rope_tab();
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }
}

void AdvancedSettingsDialog::render_model_server_group() {
    ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.4f, 1.0f), "%s", TR("settings.category.model_server"));
    ImGui::Separator();

    if (ImGui::BeginTabBar("ModelServerTabs")) {

        if (ImGui::BeginTabItem(TR("settings.tab.model_loading"), nullptr)) {
            current_tab_ = SettingsTab::ModelLoading;
            render_model_loading_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.batch"), nullptr)) {
            current_tab_ = SettingsTab::Batch;
            render_batch_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.server_runtime"), nullptr)) {
            current_tab_ = SettingsTab::ServerRuntime;
            render_server_runtime_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.grammar"), nullptr)) {
            current_tab_ = SettingsTab::Grammar;
            render_grammar_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.control_vectors"), nullptr)) {
            current_tab_ = SettingsTab::ControlVectors;
            render_control_vectors_tab();
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }
}

void AdvancedSettingsDialog::render_system_group() {
    ImGui::TextColored(ImVec4(1.0f, 0.9f, 0.4f, 1.0f), "%s", TR("settings.category.system"));
    ImGui::Separator();

    if (ImGui::BeginTabBar("SystemTabs")) {

        if (ImGui::BeginTabItem(TR("settings.tab.logging"), nullptr)) {
            current_tab_ = SettingsTab::Logging;
            render_logging_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.performance"), nullptr)) {
            current_tab_ = SettingsTab::Performance;
            render_performance_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.advanced"), nullptr)) {
            current_tab_ = SettingsTab::Advanced;
            render_advanced_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.output"), nullptr)) {
            current_tab_ = SettingsTab::Output;
            render_output_tab();
            ImGui::EndTabItem();
        }

        if (ImGui::BeginTabItem(TR("settings.tab.tensor_override"), nullptr)) {
            current_tab_ = SettingsTab::TensorOverride;
            render_tensor_override_tab();
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }
}

// =========================================================================
// Заглушки для вкладок (будут заполнены из существующих диалогов)
// =========================================================================

void AdvancedSettingsDialog::render_gpu_tab() {
    ImGui::Text("%s", TRF("settings.section.gpu", "GPU Settings"));
    ImGui::TextDisabled("%s", TRF("settings.gpu.desc", "GPU configuration moved from main settings"));
    
    auto& gpu = settings_.gpu();
    
    if (ImGui::InputInt(TR("gpu.gpu_layers"), &gpu.n_gpu_layers)) {
        settings_modified_ = true;
    }
    HelpMarker(TRF("settings.gpu.gpu_layers.help", "Number of layers to offload to GPU"));
}

void AdvancedSettingsDialog::render_cache_tab() {
    ImGui::Text("%s", TRF("settings.section.cache", "Cache Settings"));
    ImGui::TextDisabled("%s", TRF("settings.cache.desc", "KV cache configuration"));
    
    auto& cache = settings_.cache();
    
    ImGui::Text("Cache type K: %d", static_cast<int>(cache.cache_type_k));
    HelpMarker(TRF("settings.cache.cache_type_k.help", "Cache type for K tensors"));
    
    ImGui::Text("Cache type V: %d", static_cast<int>(cache.cache_type_v));
    HelpMarker(TRF("settings.cache.cache_type_v.help", "Cache type for V tensors"));
}

void AdvancedSettingsDialog::render_hardware_tab() {
    ImGui::Text("%s", TRF("settings.section.hardware_profile", "Hardware & Profile"));
    ImGui::TextDisabled("%s", TRF("settings.hardware.desc", "Probe this machine, inspect the model and propose llama-server settings."));
    ImGui::Spacing();

    if (ImGui::Button(TRF("settings.hardware.probe_and_plan", "Probe && Plan"))) {
        hardware_plan_ = llama_gui::core::build_hardware_plan(settings_);
        hardware_plan_ready_ = true;
        hardware_status_ = hardware_plan_.model.valid()
            ? TRF("settings.hardware.status.plan_ready", "Plan ready")
            : TRF("settings.hardware.status.model_not_set", "System probed, but the model is not set or not readable");
    }
    ImGui::SameLine();
    if (ImGui::Button(TRF("settings.hardware.load_cached_probe", "Load cached probe"))) {
        if (llama_gui::core::load_hardware_profile(hardware_plan_.system)) {
            hardware_plan_.recommendation =
                llama_gui::core::plan_hardware(hardware_plan_.system, hardware_plan_.model);
            hardware_plan_ready_ = true;
            hardware_status_ = TRF("settings.hardware.status.cached_probe_loaded", "Cached system probe loaded");
        } else {
            hardware_status_ = TRF("settings.hardware.status.no_cached_probe", "No cached probe found");
        }
    }
    if (!hardware_status_.empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", hardware_status_.c_str());
    }

    if (!hardware_plan_ready_) {
        return;
    }

    const auto& system = hardware_plan_.system;
    const auto& model = hardware_plan_.model;
    const auto& recommendation = hardware_plan_.recommendation;

    if (ImGui::CollapsingHeader(TRF("settings.hardware.system_info", "System"), ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::BulletText("CPU: %s",
                          system.cpu.model.empty() ? TRF("general.unknown", "unknown") : system.cpu.model.c_str());
        ImGui::BulletText(TRF("settings.hardware.cores_info", "Cores: %d physical / %d logical, NUMA nodes: %d"),
                          system.cpu.physical_cores, system.cpu.logical_cores,
                          system.cpu.numa_nodes);

        std::string memory = "RAM: " + std::to_string(system.memory.available_mb) +
            " MiB available of " + std::to_string(system.memory.total_mb) + " MiB";
        if (system.memory.swap_total_mb > 0) {
            memory += ", swap " + std::to_string(system.memory.swap_free_mb) +
                "/" + std::to_string(system.memory.swap_total_mb) + " MiB";
        }
        ImGui::BulletText("%s", memory.c_str());

        const std::string memlock = system.memory.memlock_unlimited
            ? "Memlock limit: unlimited"
            : "Memlock limit: " + std::to_string(system.memory.memlock_limit_kb) + " KiB";
        ImGui::BulletText("%s", memlock.c_str());

        for (const auto& gpu : system.gpus) {
            const std::string text = "GPU " + gpu.backend + ": " + gpu.name + " (" +
                std::to_string(gpu.vram_free_mb) + " / " +
                std::to_string(gpu.vram_total_mb) + " MiB free" +
                (gpu.shared_memory ? ", shared with RAM" : "") + ")";
            ImGui::BulletText("%s", text.c_str());
        }
        if (system.gpus.empty()) {
            ImGui::BulletText("GPU: none");
        }
        for (const auto& disk : system.disks) {
            const std::string text = "Disk " + disk.path + ": " +
                std::to_string(disk.free_gb) + " / " + std::to_string(disk.total_gb) +
                " GiB free" + (disk.rotational ? " (HDD)" : " (SSD)");
            ImGui::BulletText("%s", text.c_str());
        }
    }

    if (model.valid() && ImGui::CollapsingHeader(TRF("settings.hardware.model_info", "Model"), ImGuiTreeNodeFlags_DefaultOpen)) {
        ImGui::BulletText("Name: %s",
                          model.name.empty() ? model.path.c_str() : model.name.c_str());
        ImGui::BulletText("Architecture: %s",
                          model.architecture.empty() ? "unknown" : model.architecture.c_str());
        ImGui::BulletText("Layers: %d, experts: %d (used %d), heads: %d (KV %d)",
                          model.n_layer, model.n_expert, model.n_expert_used,
                          model.n_head, model.n_head_kv);
        const std::string weights = "Weights: " +
            std::to_string(model.tensor_bytes / (1024 * 1024)) + " MiB, experts " +
            std::to_string(model.expert_bytes / (1024 * 1024)) + " MiB";
        ImGui::BulletText("%s", weights.c_str());
    }

    if (ImGui::CollapsingHeader(TRF("settings.hardware.recommendation", "Recommendation"), ImGuiTreeNodeFlags_DefaultOpen)) {
        const auto diff =
            llama_gui::core::diff_hardware_recommendation(recommendation, settings_);
        int changes = 0;
        for (const auto& entry : diff) {
            if (entry.applies) {
                ++changes;
            }
        }
        ImGui::TextDisabled(TRF("settings.hardware.changes_suggested", "%d change(s) suggested"), changes);

        if (ImGui::BeginTable("HardwareDiff", 3,
                              ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                              ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn(TRF("settings.hardware.col_setting", "Setting"));
            ImGui::TableSetupColumn(TRF("settings.hardware.col_now", "Now"));
            ImGui::TableSetupColumn(TRF("settings.hardware.col_recommended", "Recommended"));
            ImGui::TableHeadersRow();

            for (const auto& entry : diff) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(entry.label.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(entry.current.c_str());
                ImGui::TableNextColumn();
                if (entry.applies) {
                    ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%s",
                                       entry.recommended.c_str());
                } else {
                    ImGui::TextDisabled("%s", entry.recommended.c_str());
                }
            }
            ImGui::EndTable();
        }

        ImGui::Spacing();
        for (const auto& warning : recommendation.warnings) {
            ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "! %s", warning.c_str());
        }
        for (const auto& note : recommendation.notes) {
            ImGui::TextDisabled("- %s", note.c_str());
        }

        ImGui::Spacing();
        if (ImGui::Button(TRF("settings.hardware.apply_recommendation", "Apply recommendation"))) {
            llama_gui::core::apply_hardware_recommendation(recommendation, settings_);
            settings_modified_ = true;
            hardware_status_ = TRF("settings.hardware.status.recommendation_applied", "Recommendation applied to the settings");
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", TRF("settings.hardware.saved_with_profile", "Saved with the profile by Save/Apply."));
    }

    if (ImGui::CollapsingHeader(TRF("settings.hardware.autotune_candidates", "Autotune candidates"))) {
        const auto tune = llama_gui::core::make_autotune_plan(hardware_plan_);
        ImGui::TextDisabled(
            TRF("settings.hardware.autotune_candidates_desc", "Configurations to measure with llama-bench; the best one is applied "
            "to the profile."));
        for (const auto& candidate : tune.candidates) {
            std::string moe = "GPU";
            if (candidate.cpu_moe) {
                moe = "all CPU";
            } else if (candidate.n_cpu_moe > 0) {
                moe = std::to_string(candidate.n_cpu_moe) + " layers CPU";
            }
            const std::string text = candidate.label + ": ngl=" +
                std::to_string(candidate.n_gpu_layers) + ", threads=" +
                std::to_string(candidate.threads) + "/" +
                std::to_string(candidate.threads_batch) + ", MoE=" + moe +
                ", mlock=" + (candidate.mlock ? "on" : "off") + ", KV=" +
                candidate.cache_type_k;
            ImGui::BulletText("%s", text.c_str());
        }
    }

    render_autotune_section();
}

void AdvancedSettingsDialog::render_autotune_section() {
    join_autotune_thread();

    if (!ImGui::CollapsingHeader(TRF("settings.hardware.autotune_run", "Autotune run"))) {
        return;
    }

    if (!autotune_running_) {
        if (ImGui::Button(TRF("settings.hardware.run_autotune", "Run autotune"))) {
            start_autotune();
        }
    } else {
        if (ImGui::Button(TRF("settings.hardware.cancel_autotune", "Cancel autotune"))) {
            stop_autotune();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", TRF("settings.hardware.autotune_running", "llama-bench is running in the background..."));
    }

    std::lock_guard<std::mutex> lock(autotune_mutex_);
    if (autotune_results_.empty()) {
        return;
    }

    const int best = llama_gui::core::best_autotune_result(autotune_results_);
    if (ImGui::BeginTable("AutotuneResults", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                          ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(TRF("settings.hardware.autotune_col_candidate", "Candidate"));
        ImGui::TableSetupColumn(TRF("settings.hardware.autotune_col_gen_tps", "Gen TPS"));
        ImGui::TableSetupColumn(TRF("settings.hardware.autotune_col_prompt_tps", "Prompt TPS"));
        ImGui::TableSetupColumn(TRF("settings.hardware.autotune_col_ttft", "TTFT, ms"));
        ImGui::TableSetupColumn(TRF("settings.hardware.autotune_col_score", "Score"));
        ImGui::TableHeadersRow();

        for (size_t i = 0; i < autotune_results_.size(); ++i) {
            const auto& result = autotune_results_[i];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            if (static_cast<int>(i) == best) {
                ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.4f, 1.0f), "%s (best)",
                                   result.candidate.label.c_str());
            } else if (!result.measurement.success) {
                ImGui::TextDisabled("%s (failed)", result.candidate.label.c_str());
            } else {
                ImGui::TextUnformatted(result.candidate.label.c_str());
            }
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", result.measurement.gen_tps);
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", result.measurement.prompt_tps);
            ImGui::TableNextColumn();
            ImGui::Text("%.0f", result.measurement.ttft_ms);
            ImGui::TableNextColumn();
            ImGui::Text("%.1f", result.score);
        }
        ImGui::EndTable();
    }

    if (best >= 0 && !autotune_running_) {
        if (ImGui::Button(TRF("settings.hardware.apply_best_candidate", "Apply best candidate"))) {
            llama_gui::core::apply_autotune_candidate(
                autotune_results_[best].candidate, settings_);
            settings_modified_ = true;
            hardware_status_ = TRF("settings.hardware.status.best_applied", "Best autotune candidate applied");
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", TRF("settings.hardware.saved_with_profile", "Saved with the profile by Save/Apply."));
    }
}

void AdvancedSettingsDialog::start_autotune() {
    if (autotune_running_) {
        return;
    }

    if (!hardware_plan_ready_) {
        hardware_plan_ = llama_gui::core::build_hardware_plan(settings_);
        hardware_plan_ready_ = true;
    }

    const std::string model_path = settings_.get_model_path();
    if (model_path.empty()) {
        hardware_status_ = TRF("settings.hardware.status.set_model_first", "Set a model path before autotuning");
        return;
    }
    const std::string bench_path =
        llama_gui::bench::BenchCommon::findLlamaBenchExecutable();
    if (bench_path.empty()) {
        hardware_status_ = TRF("settings.hardware.status.bench_not_found", "llama-bench not found");
        return;
    }

    join_autotune_thread();
    {
        std::lock_guard<std::mutex> lock(autotune_mutex_);
        autotune_results_.clear();
    }
    autotune_cancel_ = false;
    autotune_running_ = true;

    const llama_gui::core::AutotunePlan plan =
        llama_gui::core::make_autotune_plan(hardware_plan_);
    const int n_layers = hardware_plan_.model.n_layer;
    const int batch_size = settings_.batch().batch_size;
    const std::string history_path =
        (std::filesystem::path(llama_gui::core::SystemProbe::default_cache_dir()) /
         "autotune_history.jsonl").string();

    autotune_thread_ = std::thread(
        [this, plan, bench_path, model_path, batch_size, n_layers, history_path]() {
            llama_gui::bench::LlamaBenchRunner runner(bench_path);
            // Набор флагов у llama-bench зависит от сборки: неизвестный флаг
            // завершает прогон ошибкой, поэтому кандидат деградирует.
            const llama_gui::bench::BenchCapabilities caps =
                runner.getCapabilities();

            for (const auto& candidate : plan.candidates) {
                if (autotune_cancel_) {
                    break;
                }

                // Короткий прогон: важно соотношение кандидатов, а не абсолют.
                // 2 повторения: один прогон на этой машине шумит на ±15%.
                llama_gui::bench::BenchTestParams params;
                params.model_path = model_path;
                params.n_prompt = 128;
                params.n_gen = 32;
                params.batch_size = batch_size;
                params.ubatch_size = 256;
                params.threads = candidate.threads;
                params.n_gpu_layers = candidate.n_gpu_layers;
                params.cache_type_k = candidate.cache_type_k;
                params.cache_type_v = candidate.cache_type_v;
                params.repetitions = 2;
                params.mlock = candidate.mlock;
                params.cpu_moe = candidate.cpu_moe;
                params.n_cpu_moe = candidate.n_cpu_moe;
                // Неподдерживаемые этой сборкой флаги заменяются эквивалентом.
                caps.adapt(params, n_layers);
                params.flash_attn = plan.baseline.flash_attn;

                llama_gui::core::AutotuneResult result;
                result.candidate = candidate;

                if (!runner.startTest(params)) {
                    result.measurement.error = "failed to start llama-bench";
                } else {
                    while (runner.isRunning() && !autotune_cancel_) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(200));
                    }
                    if (autotune_cancel_) {
                        runner.cancel();
                        break;
                    }
                    const auto bench_result = runner.getResult();
                    result.measurement.success =
                        bench_result.status == llama_gui::bench::BenchStatus::Completed;
                    result.measurement.gen_tps = bench_result.gen_tokens_per_sec;
                    result.measurement.prompt_tps = bench_result.prompt_tokens_per_sec;
                    result.measurement.ttft_ms = bench_result.ttft_ms;
                    result.measurement.tokens_generated = params.n_gen;
                    result.measurement.duration_ms =
                        bench_result.duration_seconds * 1000.0;
                    result.measurement.error = bench_result.error_message;
                }
                result.score =
                    llama_gui::core::score_autotune_measurement(result.measurement);

                {
                    std::lock_guard<std::mutex> lock(autotune_mutex_);
                    autotune_results_.push_back(result);
                }
                llama_gui::core::append_autotune_history(history_path, result, false);
            }

            // Лучший кандидат помечается в истории отдельной строкой.
            std::vector<llama_gui::core::AutotuneResult> snapshot;
            {
                std::lock_guard<std::mutex> lock(autotune_mutex_);
                snapshot = autotune_results_;
            }
            const int best = llama_gui::core::best_autotune_result(snapshot);
            if (best >= 0) {
                llama_gui::core::append_autotune_history(
                    history_path, snapshot[best], true);
            }

            autotune_running_ = false;
        });
}

void AdvancedSettingsDialog::stop_autotune() {
    autotune_cancel_ = true;
}

void AdvancedSettingsDialog::join_autotune_thread() {
    if (autotune_thread_.joinable() && !autotune_running_) {
        autotune_thread_.join();
    }
}

void AdvancedSettingsDialog::render_sampling_basic_tab() {
    ImGui::Text("%s", TRF("settings.section.sampling_basic", "Basic Sampling Settings"));
    
    auto& sampling = settings_.sampling();
    
    float temp = sampling.temperature;
    if (ImGui::SliderFloat(TR("sampling.basic.temp"), &temp, 0.0f, 2.0f, "%.2f")) {
        sampling.temperature = temp;
        settings_modified_ = true;
    }
}

void AdvancedSettingsDialog::render_sampling_advanced_tab() {
    ImGui::Text("%s", TRF("settings.section.sampling_advanced", "Advanced Sampling Settings"));
    ImGui::TextDisabled("%s", TRF("settings.sampling_advanced.desc", "Mirostat, penalty factors, etc."));
}

void AdvancedSettingsDialog::render_context_tab() {
    ImGui::Text("%s", TRF("settings.section.context", "Context Settings"));
    
    auto& chat = settings_.chat();
    
    if (ImGui::InputInt(TR("context.size"), &chat.n_ctx)) {
        settings_modified_ = true;
    }
}

void AdvancedSettingsDialog::render_rope_tab() {
    ImGui::Text("%s", TRF("settings.section.rope", "RoPE Settings"));
    ImGui::TextDisabled("%s", TRF("settings.rope.desc", "Rotary Positional Embeddings configuration"));
    
    auto& rope = settings_.rope();
    
    if (ImGui::InputFloat(TR("rope.scale"), &rope.rope_scale)) {
        settings_modified_ = true;
    }
    HelpMarker(TRF("settings.rope.scale.help", "RoPE scaling factor"));
    
    if (ImGui::InputFloat(TR("rope.freq_base"), &rope.rope_freq_base)) {
        settings_modified_ = true;
    }
    HelpMarker(TRF("settings.rope.freq_base.help", "RoPE base frequency (0 = from model)"));
    
    if (ImGui::InputFloat(TR("rope.freq_scale"), &rope.rope_freq_scale)) {
        settings_modified_ = true;
    }
    HelpMarker(TRF("settings.rope.freq_scale.help", "RoPE frequency scaling factor"));
}

void AdvancedSettingsDialog::render_model_loading_tab() {
    ImGui::Text("%s", TRF("settings.section.model_loading", "Model Loading Settings"));
    ImGui::TextDisabled("%s", TRF("settings.model_loading.desc", "Model path and adapters configuration"));
    
    auto& model_loading = settings_.model_loading();
    
    static char model_path_buf[512];
    strncpy(model_path_buf, model_loading.model_path.c_str(), sizeof(model_path_buf) - 1);
    model_path_buf[sizeof(model_path_buf) - 1] = '\0';
    
    if (ImGui::InputText(TR("model.path"), model_path_buf, sizeof(model_path_buf))) {
        model_loading.model_path = model_path_buf;
        settings_modified_ = true;
    }
    InputTextContextMenu();
}

void AdvancedSettingsDialog::render_batch_tab() {
    ImGui::Text("%s", TRF("settings.section.batch", "Batch Processing Settings"));
    
    auto& batch = settings_.batch();
    
    if (ImGui::InputInt(TR("batch.batch_size"), &batch.batch_size)) {
        settings_modified_ = true;
    }
    HelpMarker(TRF("settings.batch.batch_size.help", "Batch size for processing"));
    
    if (ImGui::InputInt(TR("batch.ubatch_size"), &batch.ubatch_size)) {
        settings_modified_ = true;
    }
}

void AdvancedSettingsDialog::render_server_runtime_tab() {
    ImGui::Text("%s", TRF("settings.section.server_runtime", "Server Runtime Settings"));
    ImGui::TextDisabled("%s", TRF("settings.server_runtime.desc", "Server network and runtime configuration"));

    auto& server_runtime = settings_.server_runtime();

    static char host_buf[256];
    strncpy(host_buf, server_runtime.host.c_str(), sizeof(host_buf) - 1);
    host_buf[sizeof(host_buf) - 1] = '\0';

    if (ImGui::InputText(TR("server.host"), host_buf, sizeof(host_buf))) {
        server_runtime.host = host_buf;
        settings_modified_ = true;
    }
    InputTextContextMenu();

    if (ImGui::InputInt(TR("server.port"), &server_runtime.port)) {
        settings_modified_ = true;
    }

    if (ImGui::InputInt(TR("server.http_threads"), &server_runtime.threads_http)) {
        settings_modified_ = true;
    }
    HelpMarker(TRF("settings.server_runtime.http_threads.help", "Number of HTTP threads (-1 = default)"));

    // =========================================================================
    // KV-Cache Persistence Section
    // =========================================================================
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TRF("settings.kv_cache.title", "KV-Cache Persistence"));
    ImGui::Separator();

    // Slot save path
    {
        static char path_buf[512];
        strncpy(path_buf, server_runtime.slot_save_path.c_str(), sizeof(path_buf) - 1);
        path_buf[sizeof(path_buf) - 1] = '\0';

        if (ImGui::InputText(TRF("settings.kv_cache.slot_save_path", "Slot Save Path"), path_buf, sizeof(path_buf))) {
            server_runtime.slot_save_path = path_buf;
            settings_modified_ = true;
        }
        InputTextContextMenu();
        HelpMarker(TRF("settings.kv_cache.slot_save_path.tooltip", "Directory path for saving KV-cache slots (--slot-save-path)"));
    }

    // Parallel slots
    {
        int n_parallel = server_runtime.n_parallel;
        if (ImGui::SliderInt(TRF("settings.kv_cache.parallel_slots", "Parallel Slots"), &n_parallel, 1, 16)) {
            server_runtime.n_parallel = n_parallel;
            settings_modified_ = true;
        }
        HelpMarker(TRF("settings.kv_cache.parallel_slots.tooltip", "Number of parallel processing slots (-np, --parallel)"));
    }

    // K-Cache type
    {
        const char* cache_types[] = {"f32", "f16", "bf16", "q8_0", "q4_0", "q4_1", "iq4_nl"};
        int current_k_idx = 0;
        
        for (int i = 0; i < IM_ARRAYSIZE(cache_types); i++) {
            if (server_runtime.cache_type_k == cache_types[i]) {
                current_k_idx = i;
                break;
            }
        }

        if (ImGui::Combo(TRF("settings.kv_cache.k_cache_type", "K-Cache Type"), &current_k_idx, cache_types, IM_ARRAYSIZE(cache_types))) {
            server_runtime.cache_type_k = cache_types[current_k_idx];
            settings_modified_ = true;
        }
        HelpMarker(TRF("settings.kv_cache.k_cache_type.tooltip", "Data type for K cache (-ctk, --cache-type-k). q8_0 recommended."));
    }

    // V-Cache type
    {
        const char* cache_types[] = {"f32", "f16", "bf16", "q8_0", "q4_0", "q4_1", "iq4_nl"};
        int current_v_idx = 0;
        
        for (int i = 0; i < IM_ARRAYSIZE(cache_types); i++) {
            if (server_runtime.cache_type_v == cache_types[i]) {
                current_v_idx = i;
                break;
            }
        }

        if (ImGui::Combo(TRF("settings.kv_cache.v_cache_type", "V-Cache Type"), &current_v_idx, cache_types, IM_ARRAYSIZE(cache_types))) {
            server_runtime.cache_type_v = cache_types[current_v_idx];
            settings_modified_ = true;
        }
        HelpMarker(TRF("settings.kv_cache.v_cache_type.tooltip", "Data type for V cache (-ctv, --cache-type-v). q8_0 recommended."));
    }

    // Cache reuse
    {
        int cache_reuse = server_runtime.cache_reuse;
        if (ImGui::SliderInt(TRF("settings.kv_cache.cache_reuse", "Cache Reuse (min tokens)"), &cache_reuse, 0, 4096)) {
            server_runtime.cache_reuse = cache_reuse;
            settings_modified_ = true;
        }
        HelpMarker(TRF("settings.kv_cache.cache_reuse.tooltip", "Minimum chunk size for KV-cache reuse (--cache-reuse). 0 = disabled."));
    }

    // Info box
    ImGui::Separator();
    ImGui::TextColored(ImVec4(0.0f, 1.0f, 1.0f, 1.0f), "%s", TRF("settings.kv_cache.info.title", "KV-Cache Info:"));
    
    float model_size_b = 7.0f;
    int ctx_size = 4096;
    float quant_factor = 1.0f;
    if (server_runtime.cache_type_k == "q8_0" || server_runtime.cache_type_v == "q8_0") {
        quant_factor = 0.5f;
    } else if (server_runtime.cache_type_k == "q4_0" || server_runtime.cache_type_v == "q4_0") {
        quant_factor = 0.25f;
    }
    
    size_t estimated_size_mb = static_cast<size_t>(
        (model_size_b * 4.0f * quant_factor * ctx_size) / (1024.0f * 1024.0f)
    );
    
    ImGui::BulletText(TRF("settings.kv_cache.info.estimated_size", "Estimated KV-cache size (7B, ctx=4096): ~%zu MB per slot"), estimated_size_mb);
    ImGui::BulletText(TRF("settings.kv_cache.info.total_size", "Total for %d slots: ~%zu MB"), server_runtime.n_parallel, estimated_size_mb * server_runtime.n_parallel);
    ImGui::BulletText(TRF("settings.kv_cache.info.cache_types", "Cache types: K=%s, V=%s"), server_runtime.cache_type_k.c_str(), server_runtime.cache_type_v.c_str());
}

void AdvancedSettingsDialog::render_grammar_tab() {
    ImGui::Text("%s", TRF("settings.section.grammar", "Grammar Settings"));

    auto& grammar = settings_.grammar();

    static char grammar_buf[512];
    strncpy(grammar_buf, grammar.grammar_file.c_str(), sizeof(grammar_buf) - 1);
    grammar_buf[sizeof(grammar_buf) - 1] = '\0';

    if (ImGui::InputText(TR("performance.grammar_file"), grammar_buf, sizeof(grammar_buf))) {
        grammar.grammar_file = grammar_buf;
        settings_modified_ = true;
    }
    InputTextContextMenu();

    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TRF("settings.grammar.reasoning_format_title", "Reasoning Format"));
    ImGui::Text("%s", TR("grammar.reasoning_desc"));

    // Reasoning format
    const char* reasoning_modes[] = { TRF("settings.grammar.reasoning_none", "None (disabled)"), "Deepseek" };
    int current_mode = (grammar.reasoning_format == llama_gui::core::GrammarSettings::ReasoningFormat::Deepseek) ? 1 : 0;

    if (ImGui::Combo(TR("grammar.reasoning_format"), &current_mode, reasoning_modes, 2)) {
        if (current_mode == 0) {
            grammar.set_reasoning_format("none");
        } else {
            grammar.set_reasoning_format("deepseek");
        }
        settings_modified_ = true;
    }
    ImGui::SameLine();
    HelpMarker(TRF("settings.grammar.reasoning_help", "Disable reasoning to prevent model from generating thinking tokens. This significantly speeds up generation for DeepSeek-R1 models."));

    // Reasoning budget
    {
        int budget = grammar.reasoning_budget;
        if (ImGui::SliderInt(TR("grammar.reasoning_budget"), &budget, -1, 16384)) {
            grammar.reasoning_budget = budget;
            settings_modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TRF("settings.grammar.reasoning_budget_help", "Maximum tokens for reasoning (-1 = unlimited). Only used when reasoning format is enabled."));
    }

    // Display current status
    ImGui::Separator();
    if (grammar.uses_reasoning()) {
        ImGui::BulletText("%s (%s, %s=%d)",
                          TRF("settings.grammar.reasoning_enabled", "Reasoning: ENABLED"),
                          grammar.get_reasoning_format_string().c_str(),
                          TRF("settings.grammar.reasoning_budget_label", "budget"),
                          grammar.reasoning_budget);
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f), "%s", TRF("settings.grammar.reasoning_warning", "Warning: Reasoning mode will significantly increase generation time!"));
    } else {
        ImGui::BulletText("%s", TRF("settings.grammar.reasoning_disabled", "Reasoning: DISABLED (fast generation)"));
    }
}

void AdvancedSettingsDialog::render_control_vectors_tab() {
    ImGui::Text("%s", TRF("settings.section.control_vectors", "Control Vectors Settings"));
    ImGui::TextDisabled("%s", TRF("settings.control_vectors.desc", "Control vectors for steering model behavior"));
}

void AdvancedSettingsDialog::render_logging_tab() {
    ImGui::Text("%s", TRF("settings.section.logging", "Logging Settings"));
    
    auto& perf = settings_.performance();
    
    if (ImGui::Checkbox(TR("performance.enable_logging"), &perf.enable_logging)) {
        settings_modified_ = true;
    }
    
    if (ImGui::Checkbox(TR("performance.log_to_file"), &perf.log_to_file)) {
        settings_modified_ = true;
    }
}

void AdvancedSettingsDialog::render_performance_tab() {
    ImGui::Text("%s", TRF("settings.section.performance", "Performance Settings"));
    
    auto& perf = settings_.performance();
    
    if (ImGui::Checkbox(TR("performance.enable_vsync"), &perf.enable_vsync)) {
        settings_modified_ = true;
    }
    
    if (ImGui::SliderInt(TR("performance.target_fps"), &perf.target_fps, 15, 144)) {
        settings_modified_ = true;
    }
    
    if (ImGui::Checkbox(TR("settings.ui.performance_overlay"), &perf.show_performance_overlay)) {
        settings_modified_ = true;
    }
}

void AdvancedSettingsDialog::render_advanced_tab() {
    ImGui::Text("%s", TRF("settings.section.advanced", "Advanced Settings"));
    ImGui::TextDisabled("%s", TRF("settings.advanced.desc", "Low-level llama.cpp parameters"));
}

void AdvancedSettingsDialog::render_output_tab() {
    ImGui::Text("%s", TRF("settings.section.output", "Output Settings"));
    
    auto& output = settings_.output();
    
    if (ImGui::InputInt(TR("context.max_predict"), &output.n_predict)) {
        settings_modified_ = true;
    }
    HelpMarker(TRF("settings.output.max_tokens.help", "Maximum number of tokens to predict"));
}

void AdvancedSettingsDialog::render_tensor_override_tab() {
    ImGui::Text("%s", TRF("settings.section.tensor_override", "Tensor Override Settings"));
    ImGui::TextDisabled("%s", TRF("settings.tensor_override.desc", "Override tensor split across GPUs"));
}

void AdvancedSettingsDialog::save_settings() {
    std::cout << "AdvancedSettingsDialog: Saving settings" << std::endl;
    
    if (!settings_.get_current_profile_name().empty()) {
        if (settings_.save_profile(settings_.get_current_profile_name())) {
            status_message_ = TRF("settings.status.saved", "Settings saved");
        } else {
            status_message_ = TRF("settings.status.failed_to_save", "Failed to save");
        }
    }
}

void AdvancedSettingsDialog::apply_settings() {
    std::cout << "AdvancedSettingsDialog: Applying settings" << std::endl;
    status_message_ = TRF("settings.status.applied", "Settings applied");
}

void AdvancedSettingsDialog::reset_settings() {
    std::cout << "AdvancedSettingsDialog: Resetting settings" << std::endl;
    settings_.reset_to_defaults();
    status_message_ = TRF("settings.status.reset", "Settings reset to defaults");
}

void AdvancedSettingsDialog::cancel_settings() {
    hide();
}

} // namespace ui
} // namespace llama_gui
