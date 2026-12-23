#include "../include/ui/settings_dialog_batch.h"
#include "../include/ui/localization_manager.h"
#include "../external/imgui/imgui.h"
#include <iostream>
#include <sstream>
#include "../include/ui/input_text_context_menu.h"

namespace llama_gui {
namespace ui {

BatchDialog::BatchDialog(Settings& settings)
    : settings_(settings) {}

BatchDialog::~BatchDialog() = default;

void BatchDialog::HelpMarker(const std::string& desc) {
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void BatchDialog::render_batch_sizes_section() {
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("batch.sizes"));
    ImGui::Separator();

    auto& batch = settings_.batch();

    // Batch size
    {
        int size = batch.batch_size;
        if (ImGui::SliderInt(TR("batch.batch_size"), &size, 1, 8192)) {
            batch.batch_size = size;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.batch_size.help"));
    }

    // Ubatch size
    {
        int size = batch.ubatch_size;
        if (ImGui::SliderInt(TR("batch.ubatch_size"), &size, 1, 2048)) {
            batch.ubatch_size = size;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.ubatch_size.help"));
    }

    ImGui::Separator();

    // Context size
    {
        int ctx = batch.ctx_size;
        if (ImGui::SliderInt(TR("batch.ctx_size"), &ctx, 128, 131072)) {
            batch.ctx_size = ctx;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.ctx_size.help"));
    }

    // Draft context size
    {
        int ctx_draft = batch.ctx_size_draft;
        if (ImGui::SliderInt(TR("batch.ctx_draft"), &ctx_draft, 0, 16384)) {
            batch.ctx_size_draft = ctx_draft;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.ctx_draft.help"));
    }

    ImGui::Separator();

    // Continuous batching
    {
        bool cont = batch.cont_batching;
        if (ImGui::Checkbox(TR("batch.cont_batching"), &cont)) {
            batch.cont_batching = cont;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.cont_batching.help"));
    }

    // No perf
    {
        bool no_perf = batch.no_perf;
        if (ImGui::Checkbox(TR("batch.no_perf"), &no_perf)) {
            batch.no_perf = no_perf;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.no_perf.help"));
    }
}

void BatchDialog::render_threading_section() {
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("batch.threading"));
    ImGui::Separator();

    auto& batch = settings_.batch();

    // Threads
    {
        int threads = batch.threads;
        if (ImGui::SliderInt(TR("batch.threads"), &threads, -1, 64)) {
            batch.threads = threads;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.threads.help"));
    }

    // Threads batch
    {
        int threads_batch = batch.threads_batch;
        if (ImGui::SliderInt(TR("batch.threads_batch"), &threads_batch, -1, 64)) {
            batch.threads_batch = threads_batch;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.threads_batch.help"));
    }

    ImGui::Separator();

    // Show if separate batch threads are used
    if (batch.uses_separate_batch_threads()) {
        ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "%s", TR("batch.separate_configured"));
    }
}

void BatchDialog::render_cpu_affinity_section() {
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("batch.cpu_affinity"));
    ImGui::Separator();

    auto& batch = settings_.batch();

    ImGui::Text(TR("batch.main_thread_affinity"));
    ImGui::Separator();

    // CPU Mask
    {
        char buf[256];
        strncpy(buf, batch.cpu_mask.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("batch.cpu_mask"), buf, sizeof(buf))) {
            batch.cpu_mask = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("batch.cpu_mask.help"));
    }

    // CPU Range
    {
        char buf[256];
        strncpy(buf, batch.cpu_range.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("batch.cpu_range"), buf, sizeof(buf))) {
            batch.cpu_range = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("batch.cpu_range.help"));
    }

    // CPU Strict
    {
        bool strict = batch.cpu_strict;
        if (ImGui::Checkbox(TR("batch.cpu_strict"), &strict)) {
            batch.cpu_strict = strict;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.cpu_strict.help"));
    }

    ImGui::Separator();

    // Priority
    {
        int prio = batch.priority;
        if (ImGui::SliderInt(TR("batch.priority"), &prio, -20, 20)) {
            batch.priority = prio;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.priority.help"));
    }

    // Poll level
    {
        int poll = batch.poll_level;
        if (ImGui::SliderInt(TR("batch.poll_level"), &poll, 0, 100)) {
            batch.poll_level = poll;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("batch.poll_level.help"));
    }

    ImGui::Separator();

    // Batch CPU Affinity (collapsible)
    if (ImGui::CollapsingHeader(TR("batch.batch_cpu_affinity"))) {
        ImGui::Indent();

        // CPU Mask Batch
        {
            char buf[256];
            strncpy(buf, batch.cpu_mask_batch.c_str(), sizeof(buf) - 1);
            buf[sizeof(buf) - 1] = '\0';

            if (ImGui::InputText(TR("batch.cpu_mask_batch"), buf, sizeof(buf))) {
                batch.cpu_mask_batch = buf;
                modified_ = true;
            }
            InputTextContextMenu();
        }

        // CPU Range Batch
        {
            char buf[256];
            strncpy(buf, batch.cpu_range_batch.c_str(), sizeof(buf) - 1);
            buf[sizeof(buf) - 1] = '\0';

            if (ImGui::InputText(TR("batch.cpu_range_batch"), buf, sizeof(buf))) {
                batch.cpu_range_batch = buf;
                modified_ = true;
            }
            InputTextContextMenu();
        }

        // CPU Strict Batch
        {
            bool strict = batch.cpu_strict_batch;
            if (ImGui::Checkbox(TR("batch.cpu_strict_batch"), &strict)) {
                batch.cpu_strict_batch = strict;
                modified_ = true;
            }
        }

        // Priority Batch
        {
            int prio = batch.priority_batch;
            if (ImGui::SliderInt(TR("batch.priority_batch"), &prio, -20, 20)) {
                batch.priority_batch = prio;
                modified_ = true;
            }
        }

        // Poll Batch
        {
            int poll = batch.poll_batch;
            if (ImGui::SliderInt(TR("batch.poll_batch"), &poll, 0, 100)) {
                batch.poll_batch = poll;
                modified_ = true;
            }
        }

        ImGui::Unindent();
    }

    // Show if batch CPU affinity is configured
    if (batch.uses_batch_cpu_affinity()) {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(0.0f, 1.0f, 0.0f, 1.0f), "%s", TR("batch.separate_cpu_configured"));
    }
}

void BatchDialog::render() {
    // =========================================================================
    // Batch Sizes Section
    // =========================================================================
    render_batch_sizes_section();

    ImGui::Separator();

    // =========================================================================
    // Threading Section
    // =========================================================================
    render_threading_section();

    ImGui::Separator();

    // =========================================================================
    // CPU Affinity Section
    // =========================================================================
    render_cpu_affinity_section();

    // =========================================================================
    // Summary
    // =========================================================================
    ImGui::Separator();
    ImGui::Text(TR("batch.summary"));

    auto& batch = settings_.batch();

    ImGui::BulletText("%s: %d (%s: %d)",
        TR("batch.batch_size"), batch.batch_size,
        TR("batch.ubatch_size"), batch.ubatch_size);
    ImGui::BulletText("%s: %d (%s: %d)",
        TR("batch.ctx_size"), batch.ctx_size,
        TR("batch.ctx_draft"), batch.ctx_size_draft);
    ImGui::BulletText("%s: %d (%s: %s)",
        TR("batch.threads"), batch.get_effective_threads(),
        TR("batch.threads_batch"),
        batch.uses_separate_batch_threads() ?
            std::to_string(batch.get_effective_batch_threads()).c_str() : TRF("batch.same", "same"));

    if (batch.uses_batch_cpu_affinity()) {
        ImGui::BulletText("%s: %s",
            TR("batch.cpu_affinity"),
            TRF("batch.separate_batch_config", "Separate batch configuration"));
    } else if (!batch.cpu_mask.empty() || !batch.cpu_range.empty()) {
        ImGui::BulletText("%s: %s%s",
            TR("batch.cpu_affinity"),
            !batch.cpu_mask.empty() ? batch.cpu_mask.c_str() : "",
            !batch.cpu_range.empty() ? batch.cpu_range.c_str() : "");
    }

    ImGui::BulletText("%s: %d (%s: %d)",
        TR("batch.priority"), batch.priority,
        TR("batch.priority_batch"), batch.priority_batch);
}

} // namespace ui
} // namespace llama_gui
