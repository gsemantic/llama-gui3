#include "../include/ui/settings_dialog_gpu.h"
#include "../include/ui/localization_manager.h"
#include "../external/imgui/imgui.h"
#include <iostream>
#include <sstream>
#include "../include/ui/input_text_context_menu.h"

namespace llama_gui {
namespace ui {

GPUSettingsDialog::GPUSettingsDialog(Settings& settings)
    : settings_(settings) {
    // Инициализация буфера tensor split
    const auto& gpu = settings_.gpu();
    strncpy(tensor_split_buf_, gpu.tensor_split.c_str(), sizeof(tensor_split_buf_) - 1);
    tensor_split_buf_[sizeof(tensor_split_buf_) - 1] = '\0';
}

GPUSettingsDialog::~GPUSettingsDialog() = default;

void GPUSettingsDialog::HelpMarker(const std::string& desc) {
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void GPUSettingsDialog::render() {
    auto& gpu = settings_.gpu();

    // =========================================================================
    // GPU Offload Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("gpu.offload"));
    ImGui::Separator();

    // GPU layers slider
    {
        int n_gpu_layers = gpu.n_gpu_layers;
        if (ImGui::SliderInt(TR("gpu.gpu_layers"), &n_gpu_layers, 0, 256)) {
            gpu.n_gpu_layers = n_gpu_layers;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.n_gpu_layers.help"));
    }

    // GPU layers draft
    {
        int n_gpu_layers_draft = gpu.n_gpu_layers_draft;
        if (ImGui::SliderInt(TR("gpu.draft_gpu_layers"), &n_gpu_layers_draft, -1, 256)) {
            gpu.n_gpu_layers_draft = n_gpu_layers_draft;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.draft_gpu_layers.help"));
    }

    ImGui::Separator();

    // Split mode selector
    ImGui::Text(TR("gpu.split_mode"));
    ImGui::SameLine();

    const char* split_modes[] = { TR("gpu.split_mode.none"), TR("gpu.split_mode.layer"), TR("gpu.split_mode.row") };
    int current_split_mode = 0;

    switch (gpu.split_mode) {
        case llama_gui::core::GPUSettings::SplitMode::None:   current_split_mode = 0; break;
        case llama_gui::core::GPUSettings::SplitMode::Layer:  current_split_mode = 1; break;
        case llama_gui::core::GPUSettings::SplitMode::Row:    current_split_mode = 2; break;
    }

    if (ImGui::Combo("##split_mode", &current_split_mode, split_modes, 3)) {
        switch (current_split_mode) {
            case 0: gpu.set_split_mode("none"); break;
            case 1: gpu.set_split_mode("layer"); break;
            case 2: gpu.set_split_mode("row"); break;
        }
        modified_ = true;
    }
    ImGui::SameLine();
    HelpMarker(TR("gpu.split_mode.help"));

    ImGui::Separator();

    // Main GPU
    {
        int main_gpu = gpu.main_gpu;
        if (ImGui::SliderInt(TR("gpu.main_gpu"), &main_gpu, 0, 16)) {
            gpu.main_gpu = main_gpu;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.main_gpu.help"));
    }

    // Tensor split
    {
        if (ImGui::InputText(TR("gpu.tensor_split"), tensor_split_buf_, sizeof(tensor_split_buf_))) {
            gpu.tensor_split = tensor_split_buf_;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("gpu.tensor_split.help"));
    }

    // =========================================================================
    // Memory Section
    // =========================================================================
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("gpu.memory_options"));
    ImGui::Separator();

    // Mlock (перемещено из chat_settings в gpu_settings)
    {
        bool mlock = gpu.mlock;
        if (ImGui::Checkbox(TR("gpu.lock_memory"), &mlock)) {
            gpu.mlock = mlock;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.mlock.help"));
    }

    // No mmap
    {
        bool no_mmap = gpu.no_mmap;
        if (ImGui::Checkbox(TR("gpu.disable_mmap"), &no_mmap)) {
            gpu.no_mmap = no_mmap;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.no_mmap.help"));
    }

    ImGui::Separator();

    // No op offload
    {
        bool no_op_offload = gpu.no_op_offload;
        if (ImGui::Checkbox(TR("gpu.no_op_offload"), &no_op_offload)) {
            gpu.no_op_offload = no_op_offload;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.no_op_offload.help"));
    }

    // No KV offload
    {
        bool no_kv_offload = gpu.no_kv_offload;
        if (ImGui::Checkbox(TR("gpu.no_kv_offload"), &no_kv_offload)) {
            gpu.no_kv_offload = no_kv_offload;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.no_kv_offload.help"));
    }

    // No warmup
    {
        bool no_warmup = gpu.no_warmup;
        if (ImGui::Checkbox(TR("gpu.no_warmup"), &no_warmup)) {
            gpu.no_warmup = no_warmup;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.no_warmup.help"));
    }

    // =========================================================================
    // Optimization Section
    // =========================================================================
    ImGui::Separator();
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("gpu.optimization"));
    ImGui::Separator();

    // Flash Attention
    ImGui::Text(TR("gpu.flash_attn"));
    ImGui::SameLine();

    const char* fa_modes[] = { TR("gpu.flash_attn_auto"), TR("gpu.flash_attn_enabled"), TR("gpu.flash_attn_disabled") };
    int current_fa = static_cast<int>(gpu.flash_attn);

    if (ImGui::Combo("##flash_attn", &current_fa, fa_modes, 3)) {
        gpu.flash_attn = static_cast<llama_gui::core::GPUSettings::FlashAttention>(current_fa);
        modified_ = true;
    }
    ImGui::SameLine();
    HelpMarker(TR("gpu.flash_attn.help"));

    ImGui::Separator();

    // Defrag threshold
    {
        float defrag_thold = gpu.defrag_thold;
        if (ImGui::SliderFloat(TR("gpu.defrag_thold"), &defrag_thold, 0.0f, 1.0f, "%.2f")) {
            gpu.defrag_thold = defrag_thold;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("gpu.defrag_thold.help"));
    }

    // =========================================================================
    // Device Info
    // =========================================================================
    ImGui::Separator();
    if (ImGui::CollapsingHeader(TR("gpu.device_info"))) {
        ImGui::Indent();

        // TODO: Запрос информации об устройствах
        ImGui::Text(TR("gpu.available_gpus"));
        ImGui::BulletText(TR("gpu.device_info.help"));

        ImGui::Separator();
        ImGui::Text(TR("gpu.memory_usage"));
        ImGui::BulletText(TR("gpu.vram"));
        ImGui::BulletText(TR("gpu.ram"));

        ImGui::Unindent();
    }
}

} // namespace ui
} // namespace llama_gui
