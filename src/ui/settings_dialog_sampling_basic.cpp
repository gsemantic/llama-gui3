#include "../include/ui/settings_dialog_sampling_basic.h"
#include "../include/ui/localization_manager.h"
#include "../external/imgui/imgui.h"
#include <iostream>
#include <sstream>

namespace llama_gui {
namespace ui {

SamplingBasicDialog::SamplingBasicDialog(Settings& settings)
    : settings_(settings) {}

SamplingBasicDialog::~SamplingBasicDialog() = default;

void SamplingBasicDialog::HelpMarker(const std::string& desc) {
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void SamplingBasicDialog::render() {
    auto& sampling = settings_.sampling();

    // =========================================================================
    // Basic Sampling Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_basic.title"));
    ImGui::Separator();

    // Temperature
    {
        float temp = sampling.temperature;
        if (ImGui::SliderFloat(TR("sampling.basic.temp"), &temp, 0.0f, 2.0f, "%.2f")) {
            sampling.temperature = temp;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.temperature.help"));
    }

    // Top-K
    {
        int top_k = sampling.top_k;
        if (ImGui::SliderInt(TR("sampling.basic.top_k"), &top_k, 0, 200)) {
            sampling.top_k = top_k;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.top_k.help"));
    }

    // Top-P (Nucleus)
    {
        float top_p = sampling.top_p;
        if (ImGui::SliderFloat(TR("sampling.basic.top_p"), &top_p, 0.0f, 1.0f, "%.3f")) {
            sampling.top_p = top_p;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.top_p.help"));
    }

    // Min-P
    {
        float min_p = sampling.min_p;
        if (ImGui::SliderFloat(TR("sampling.basic.min_p"), &min_p, 0.0f, 1.0f, "%.3f")) {
            sampling.min_p = min_p;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.min_p.help"));
    }

    ImGui::Separator();

    // =========================================================================
    // Advanced Sampling Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_basic.advanced_title"));
    ImGui::Separator();

    // Typical Sampling
    {
        float typical_p = sampling.typical_p;
        if (ImGui::SliderFloat(TR("sampling.basic.typical_p"), &typical_p, 0.0f, 1.0f, "%.3f")) {
            sampling.typical_p = typical_p;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.typical_p.help"));
    }

    // Tail-Free Sampling (TFS)
    {
        float tfs_z = sampling.tfs_z;
        if (ImGui::SliderFloat(TR("sampling.basic.tfs_z"), &tfs_z, 0.0f, 1.0f, "%.3f")) {
            sampling.tfs_z = tfs_z;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.tfs_z.help"));
    }

    ImGui::Separator();

    // =========================================================================
    // Mirostat Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_basic.mirostat_title"));
    ImGui::Separator();

    // Mirostat Mode
    ImGui::Text(TR("sampling.basic.mirostat_mode"));
    ImGui::SameLine();

    const char* mirostat_modes[] = { TR("sampling_basic.mirostat_disabled"), TR("sampling_basic.mirostat_v1"), TR("sampling_basic.mirostat_v2") };
    int current_mirostat_mode = sampling.mirostat_mode;

    if (ImGui::Combo("##mirostat_mode", &current_mirostat_mode, mirostat_modes, 3)) {
        sampling.mirostat_mode = current_mirostat_mode;
        modified_ = true;
    }
    ImGui::SameLine();
    HelpMarker(TR("sampling_basic.mirostat.help"));

    // Mirostat parameters (only enabled if mode > 0)
    if (sampling.mirostat_mode > 0) {
        ImGui::Indent();

        // Mirostat Tau (target entropy)
        {
            float tau = sampling.mirostat_tau;
            if (ImGui::SliderFloat(TR("sampling.basic.mirostat_tau"), &tau, 0.0f, 10.0f, "%.2f")) {
                sampling.mirostat_tau = tau;
                modified_ = true;
            }
            ImGui::SameLine();
            HelpMarker(TR("sampling_basic.mirostat_tau.help"));
        }

        // Mirostat Eta (learning rate)
        {
            float eta = sampling.mirostat_eta;
            if (ImGui::SliderFloat(TR("sampling.basic.mirostat_eta"), &eta, 0.0f, 1.0f, "%.3f")) {
                sampling.mirostat_eta = eta;
                modified_ = true;
            }
            ImGui::SameLine();
            HelpMarker(TR("sampling_basic.mirostat_eta.help"));
        }

        ImGui::Unindent();
    }

    // =========================================================================
    // Preset Quick Select
    // =========================================================================
    ImGui::Separator();
    if (ImGui::CollapsingHeader(TR("sampling_basic.presets_title"))) {
        ImGui::Indent();

        if (ImGui::Button(TR("sampling.basic.preset_creative"))) {
            sampling.temperature = 1.0f;
            sampling.top_p = 0.95f;
            sampling.top_k = 50;
            sampling.mirostat_mode = 0;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.preset_creative.help"));

        if (ImGui::Button(TR("sampling.basic.preset_balanced"))) {
            sampling.temperature = 0.8f;
            sampling.top_p = 0.9f;
            sampling.top_k = 40;
            sampling.mirostat_mode = 0;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.preset_balanced.help"));

        if (ImGui::Button(TR("sampling.basic.preset_precise"))) {
            sampling.temperature = 0.2f;
            sampling.top_p = 0.5f;
            sampling.top_k = 20;
            sampling.mirostat_mode = 0;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.preset_precise.help"));

        if (ImGui::Button(TR("sampling.basic.preset_mirostat"))) {
            sampling.temperature = 0.8f;
            sampling.mirostat_mode = 2;
            sampling.mirostat_tau = 5.0f;
            sampling.mirostat_eta = 0.1f;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_basic.preset_mirostat.help"));

        ImGui::Unindent();
    }

    // =========================================================================
    // Current Settings Display
    // =========================================================================
    ImGui::Separator();
    ImGui::Text(TR("sampling_basic.current_config"));
    ImGui::BulletText("%s: %.3f", TR("sampling.basic.temp"), sampling.temperature);
    ImGui::BulletText("%s: %d", TR("sampling.basic.top_k"), sampling.top_k);
    ImGui::BulletText("%s: %.3f", TR("sampling.basic.top_p"), sampling.top_p);
    ImGui::BulletText("%s: %.3f", TR("sampling.basic.min_p"), sampling.min_p);
    ImGui::BulletText("%s: %.3f", TR("sampling.basic.typical_p"), sampling.typical_p);
    ImGui::BulletText("%s: %.3f", TR("sampling.basic.tfs_z"), sampling.tfs_z);

    if (sampling.mirostat_mode > 0) {
        ImGui::BulletText("Mirostat: %s %d (Tau=%.2f, Eta=%.3f)",
                          TR("sampling.basic.mirostat_mode"),
                          sampling.mirostat_mode, sampling.mirostat_tau, sampling.mirostat_eta);
    } else {
        ImGui::BulletText("Mirostat: %s", TR("sampling_basic.mirostat_disabled_short"));
    }
}

} // namespace ui
} // namespace llama_gui
