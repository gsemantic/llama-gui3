#include "../include/ui/settings_dialog_sampling_advanced.h"
#include "../include/ui/localization_manager.h"
#include "../external/imgui/imgui.h"
#include <iostream>
#include <sstream>
#include "../include/ui/input_text_context_menu.h"

namespace llama_gui {
namespace ui {

SamplingAdvancedDialog::SamplingAdvancedDialog(Settings& settings)
    : settings_(settings) {
    new_dry_breaker_[0] = '\0';
}

SamplingAdvancedDialog::~SamplingAdvancedDialog() = default;

void SamplingAdvancedDialog::HelpMarker(const std::string& desc) {
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void SamplingAdvancedDialog::render() {
    auto& sampling = settings_.sampling();

    // =========================================================================
    // DRY Sampling Section (Don't Repeat Yourself)
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_advanced.dry_title"));
    ImGui::Separator();

    // DRY Multiplier
    {
        float mult = sampling.dry_multiplier;
        if (ImGui::SliderFloat(TR("sampling.dry_mult"), &mult, 0.0f, 10.0f, "%.3f")) {
            sampling.dry_multiplier = mult;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.dry_multiplier.help"));
    }

    // DRY Base
    {
        float base = sampling.dry_base;
        if (ImGui::SliderFloat(TR("sampling.dry_base"), &base, 1.0f, 10.0f, "%.2f")) {
            sampling.dry_base = base;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.dry_base.help"));
    }

    // DRY Allowed Length
    {
        int len = sampling.dry_allowed_length;
        if (ImGui::SliderInt(TR("sampling.dry_len"), &len, 1, 10)) {
            sampling.dry_allowed_length = len;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.dry_allowed_length.help"));
    }

    // DRY Penalty Last N
    {
        int last_n = sampling.dry_penalty_last_n;
        if (ImGui::SliderInt(TR("sampling.dry_last_n"), &last_n, -1, 512)) {
            sampling.dry_penalty_last_n = last_n;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.dry_penalty_last_n.help"));
    }

    // DRY Sequence Breakers
    ImGui::Separator();
    ImGui::Text(TR("sampling.dry_breakers"));
    ImGui::SameLine();
    HelpMarker(TR("sampling_advanced.dry_breakers.help"));

    auto& breakers = sampling.dry_sequence_breakers;
    for (size_t i = 0; i < breakers.size(); ++i) {
        ImGui::PushID(static_cast<int>(i));

        char buf[64];
        strncpy(buf, breakers[i].c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        ImGui::SetNextItemWidth(150);
        if (ImGui::InputText("##dry_breaker", buf, sizeof(buf))) {
            breakers[i] = buf;
            modified_ = true;
        }
        InputTextContextMenu();

        ImGui::SameLine();
        if (ImGui::SmallButton(TR("sampling_advanced.rem_breaker"))) {
            breakers.erase(breakers.begin() + i);
            modified_ = true;
            ImGui::PopID();
            break;
        }

        ImGui::PopID();
    }

    // Add new breaker
    ImGui::SetNextItemWidth(150);
    ImGui::InputText("##new_breaker", new_dry_breaker_, sizeof(new_dry_breaker_));
    InputTextContextMenu();

    ImGui::SameLine();
    if (ImGui::Button(TR("sampling_advanced.add_breaker"))) {
        if (new_dry_breaker_[0] != '\0') {
            breakers.push_back(new_dry_breaker_);
            modified_ = true;
            new_dry_breaker_[0] = '\0';
        }
    }

    // Default breakers preset
    ImGui::SameLine();
    if (ImGui::Button(TR("sampling_advanced.reset_defaults"))) {
        breakers = {"\n", ":", "\"", "*"};
        modified_ = true;
    }

    // =========================================================================
    // XTC Sampling Section (Exclusion-based)
    // =========================================================================
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_advanced.xtc_title"));
    ImGui::Separator();

    // XTC Probability
    {
        float prob = sampling.xtc_probability;
        if (ImGui::SliderFloat(TR("sampling.xtc_prob"), &prob, 0.0f, 1.0f, "%.2f")) {
            sampling.xtc_probability = prob;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.xtc_probability.help"));
    }

    // XTC Threshold
    {
        float thresh = sampling.xtc_threshold;
        if (ImGui::SliderFloat(TR("sampling.xtc_thresh"), &thresh, 0.0f, 1.0f, "%.3f")) {
            sampling.xtc_threshold = thresh;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.xtc_threshold.help"));
    }

    // =========================================================================
    // Dynamic Temperature Section
    // =========================================================================
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_advanced.dynatemp_title"));
    ImGui::Separator();

    // Dynatemp Range
    {
        float range = sampling.dynatemp_range;
        if (ImGui::SliderFloat(TR("sampling.dynatemp_range"), &range, 0.0f, 2.0f, "%.3f")) {
            sampling.dynatemp_range = range;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.dynatemp_range.help"));
    }

    // Dynatemp Exponent
    {
        float exp = sampling.dynatemp_exp;
        if (ImGui::SliderFloat(TR("sampling.dynatemp_exp"), &exp, 0.1f, 5.0f, "%.2f")) {
            sampling.dynatemp_exp = exp;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.dynatemp_exp.help"));
    }

    // =========================================================================
    // Penalties Section
    // =========================================================================
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_advanced.penalties_title"));
    ImGui::Separator();

    // Repeat Penalty
    {
        float penalty = sampling.repeat_penalty;
        if (ImGui::SliderFloat(TR("sampling.repeat_penalty_label"), &penalty, 0.0f, 5.0f, "%.3f")) {
            sampling.repeat_penalty = penalty;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.repeat_penalty.help"));
    }

    // Presence Penalty
    {
        float penalty = sampling.presence_penalty;
        if (ImGui::SliderFloat(TR("sampling.presence_penalty_label"), &penalty, -2.0f, 2.0f, "%.3f")) {
            sampling.presence_penalty = penalty;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.presence_penalty.help"));
    }

    // Frequency Penalty
    {
        float penalty = sampling.frequency_penalty;
        if (ImGui::SliderFloat(TR("sampling.frequency_penalty_label"), &penalty, -2.0f, 2.0f, "%.3f")) {
            sampling.frequency_penalty = penalty;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.frequency_penalty.help"));
    }

    ImGui::Separator();

    // Repeat Last N
    {
        int last_n = sampling.repeat_last_n;
        if (ImGui::SliderInt(TR("sampling.repeat_last_n"), &last_n, 0, 512)) {
            sampling.repeat_last_n = last_n;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.repeat_last_n.help"));
    }

    // Penalize Newline
    {
        bool penalize_nl = sampling.penalize_nl;
        if (ImGui::Checkbox(TR("sampling.penalize_nl"), &penalize_nl)) {
            sampling.penalize_nl = penalize_nl;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.penalize_nl.help"));
    }

    // Ignore EOS
    {
        bool ignore_eos = sampling.ignore_eos;
        if (ImGui::Checkbox(TR("sampling.ignore_eos"), &ignore_eos)) {
            sampling.ignore_eos = ignore_eos;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.ignore_eos.help"));
    }

    // =========================================================================
    // Sampler Order Section
    // =========================================================================
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("sampling_advanced.sampler_order_title"));
    ImGui::Separator();

    // Enable custom sampler order
    {
        bool use_custom = sampling.use_custom_sampler_order;
        if (ImGui::Checkbox(TR("sampling.custom_order"), &use_custom)) {
            sampling.use_custom_sampler_order = use_custom;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.custom_order.help"));
    }

    if (sampling.use_custom_sampler_order) {
        ImGui::Indent();

        char buf[64];
        strncpy(buf, sampling.samplers_order.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("sampling.sampler_seq"), buf, sizeof(buf))) {
            sampling.samplers_order = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("sampling_advanced.sampler_seq.help"));

        // Preset buttons
        if (ImGui::Button(TR("sampling.preset_default"))) {
            sampling.samplers_order = "edskypmxt";
            modified_ = true;
        }
        ImGui::SameLine();

        if (ImGui::Button(TR("sampling.preset_topk_first"))) {
            sampling.samplers_order = "edkypmxts";
            modified_ = true;
        }
        ImGui::SameLine();

        if (ImGui::Button(TR("sampling.preset_topp_first"))) {
            sampling.samplers_order = "edpkymxts";
            modified_ = true;
        }

        ImGui::Unindent();
    }

    // =========================================================================
    // Current Configuration Summary
    // =========================================================================
    ImGui::Separator();
    ImGui::Text(TR("sampling_advanced.active_config"));

    ImGui::BulletText("DRY: %s=%.3f, %s=%.2f, %s=%d",
                      TR("sampling.dry_mult"), sampling.dry_multiplier,
                      TR("sampling.dry_base"), sampling.dry_base,
                      TR("sampling.dry_len"), sampling.dry_allowed_length);

    if (sampling.dry_multiplier > 0) {
        ImGui::BulletText("  Breakers: ");
        ImGui::SameLine();
        std::string breakers_str;
        for (size_t i = 0; i < sampling.dry_sequence_breakers.size(); ++i) {
            if (i > 0) breakers_str += ", ";
            breakers_str += "\"" + sampling.dry_sequence_breakers[i] + "\"";
        }
        ImGui::Text("%s", breakers_str.c_str());
    }

    ImGui::BulletText("XTC: %s=%.2f, %s=%.3f",
                      TR("sampling.xtc_prob"), sampling.xtc_probability,
                      TR("sampling.xtc_thresh"), sampling.xtc_threshold);

    ImGui::BulletText("Dynatemp: %s=%.3f, %s=%.2f",
                      TR("sampling.dynatemp_range"), sampling.dynatemp_range,
                      TR("sampling.dynatemp_exp"), sampling.dynatemp_exp);

    ImGui::BulletText("Penalties: %s=%.3f, %s=%.3f, %s=%.3f, %s=%d",
                      TR("sampling.repeat_penalty_label"), sampling.repeat_penalty,
                      TR("sampling.presence_penalty_label"), sampling.presence_penalty,
                      TR("sampling.frequency_penalty_label"), sampling.frequency_penalty,
                      TR("sampling.repeat_last_n"), sampling.repeat_last_n);

    if (sampling.use_custom_sampler_order) {
        ImGui::BulletText("%s: %s", TR("sampling.sampler_seq"), sampling.samplers_order.c_str());
    }
}

} // namespace ui
} // namespace llama_gui
