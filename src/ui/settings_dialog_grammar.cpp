#include "../include/ui/settings_dialog_grammar.h"
#include "../include/ui/localization_manager.h"
#include "../external/imgui/imgui.h"
#include <iostream>
#include "../include/ui/input_text_context_menu.h"

namespace llama_gui {
namespace ui {

GrammarDialog::GrammarDialog(Settings& settings)
    : settings_(settings) {
    temp_schema_buf_[0] = '\0';
}

GrammarDialog::~GrammarDialog() = default;

void GrammarDialog::HelpMarker(const std::string& desc) {
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void GrammarDialog::render() {
    auto& grammar = settings_.grammar();

    // =========================================================================
    // Grammar Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("grammar.title"));
    ImGui::Separator();

    // Grammar rules (inline)
    {
        char buf[1024];
        strncpy(buf, grammar.grammar.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputTextMultiline(TR("grammar.grammar_rules"), buf, sizeof(buf),
                                       ImVec2(-FLT_MIN, 100))) {
            grammar.grammar = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("grammar.grammar_rules.help"));
    }

    // Grammar file
    {
        char buf[512];
        strncpy(buf, grammar.grammar_file.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("performance.grammar_file"), buf, sizeof(buf))) {
            grammar.grammar_file = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("grammar.grammar_file.help"));

        if (ImGui::Button("Browse##grammar_file")) {
            // TODO: Open file dialog
        }
    }

    ImGui::Separator();

    // =========================================================================
    // JSON Schema Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("grammar.json_schema_title"));
    ImGui::Separator();

    ImGui::Text(TR("grammar.json_schema_desc"));
    ImGui::Separator();

    // JSON Schema (inline)
    {
        char buf[4096];
        strncpy(buf, grammar.json_schema.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputTextMultiline("JSON Schema##json_schema", buf, sizeof(buf),
                                       ImVec2(-FLT_MIN, 150))) {
            grammar.json_schema = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TRF("grammar.json_schema.inline_help", "JSON Schema (inline)"));
    }

    // JSON Schema file
    {
        char buf[512];
        strncpy(buf, grammar.json_schema_file.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("grammar.json_schema_file"), buf, sizeof(buf))) {
            grammar.json_schema_file = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("grammar.json_schema_file.help"));

        if (ImGui::Button("Browse##json_schema_file")) {
            // TODO: Open file dialog
        }
    }

    // Preset schemas
    ImGui::Separator();
    if (ImGui::CollapsingHeader(TR("grammar.preset_schemas"))) {
        ImGui::Indent();

        if (ImGui::Button(TR("grammar.preset_object"))) {
            grammar.json_schema = R"({"type": "object", "properties": {"name": {"type": "string"}, "age": {"type": "number"}}})";
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("grammar.preset_simple_object.help"));

        if (ImGui::Button(TR("grammar.preset_array"))) {
            grammar.json_schema = R"({"type": "array", "items": {"type": "string"}})";
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("grammar.preset_array_str.help"));

        if (ImGui::Button(TR("grammar.preset_question"))) {
            grammar.json_schema = R"({"type": "object", "properties": {"answer": {"type": "string"}, "confidence": {"type": "number"}}})";
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("grammar.preset_qa.help"));

        ImGui::Unindent();
    }

    ImGui::Separator();

    // =========================================================================
    // Chat Template Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("grammar.chat_template_title"));
    ImGui::Separator();

    // Chat template
    {
        char buf[2048];
        strncpy(buf, grammar.chat_template.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputTextMultiline("Chat Template##chat_tpl", buf, sizeof(buf),
                                       ImVec2(-FLT_MIN, 100))) {
            grammar.chat_template = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("grammar.chat_template.help"));
    }

    // Chat template file
    {
        char buf[512];
        strncpy(buf, grammar.chat_template_file.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("grammar.chat_template_file"), buf, sizeof(buf))) {
            grammar.chat_template_file = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("grammar.chat_template_file.help"));
    }

    // Chat template kwargs
    {
        char buf[512];
        strncpy(buf, grammar.chat_template_kwargs.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("grammar.template_kwargs"), buf, sizeof(buf))) {
            grammar.chat_template_kwargs = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("grammar.template_kwargs.help"));
    }

    ImGui::Separator();

    // Use Jinja
    {
        bool use_jinja = grammar.use_jinja;
        if (ImGui::Checkbox(TR("grammar.use_jinja"), &use_jinja)) {
            grammar.use_jinja = use_jinja;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("grammar.use_jinja.help"));
    }

    // No prefill assistant
    {
        bool no_prefill = grammar.no_prefill_assistant;
        if (ImGui::Checkbox(TR("grammar.no_prefill"), &no_prefill)) {
            grammar.no_prefill_assistant = no_prefill;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("grammar.no_prefill.help"));
    }

    // System prompt file
    {
        char buf[512];
        strncpy(buf, grammar.system_prompt_file.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputText(TR("grammar.system_prompt_file"), buf, sizeof(buf))) {
            grammar.system_prompt_file = buf;
            modified_ = true;
        }
        InputTextContextMenu();
        ImGui::SameLine();
        HelpMarker(TR("grammar.system_prompt_file.help"));
    }

    // Default system prompt
    {
        char buf[1024];
        strncpy(buf, grammar.default_system_prompt.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';

        if (ImGui::InputTextMultiline("Default System Prompt##default_sys", buf, sizeof(buf),
                                       ImVec2(-FLT_MIN, 60))) {
            grammar.default_system_prompt = buf;
            modified_ = true;
        }
        InputTextContextMenu();
    }

    ImGui::Separator();

    // =========================================================================
    // Reasoning Section
    // =========================================================================
    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("grammar.reasoning"));
    ImGui::Separator();

    ImGui::Text(TR("grammar.reasoning_desc"));
    ImGui::Separator();

    // Reasoning format
    ImGui::Text(TR("grammar.reasoning_format"));
    ImGui::SameLine();

    const char* reasoning_modes[] = { TR("grammar.reasoning_none"), "Deepseek" };
    int current_mode = (grammar.reasoning_format == llama_gui::core::GrammarSettings::ReasoningFormat::Deepseek) ? 1 : 0;

    if (ImGui::Combo("##reasoning_format", &current_mode, reasoning_modes, 2)) {
        if (current_mode == 0) {
            grammar.set_reasoning_format("none");
        } else {
            grammar.set_reasoning_format("deepseek");
        }
        modified_ = true;
    }
    ImGui::SameLine();
    HelpMarker(TR("grammar.reasoning_format.help"));

    // Reasoning budget
    {
        int budget = grammar.reasoning_budget;
        if (ImGui::SliderInt(TR("grammar.reasoning_budget"), &budget, -1, 16384)) {
            grammar.reasoning_budget = budget;
            modified_ = true;
        }
        ImGui::SameLine();
        HelpMarker(TR("grammar.reasoning_budget.help"));
    }

    // =========================================================================
    // Summary
    // =========================================================================
    ImGui::Separator();
    ImGui::Text(TR("grammar.summary"));

    ImGui::BulletText("%s: %s",
        TR("grammar.title"),
        grammar.has_grammar() ? TR("grammar.grammar_configured") : TR("grammar.grammar_not_set"));
    ImGui::BulletText("%s: %s",
        TR("grammar.json_schema_title"),
        grammar.has_json_schema() ? TR("grammar.grammar_configured") : TR("grammar.grammar_not_set"));
    ImGui::BulletText("%s: %s",
        TR("grammar.chat_template_title"),
        grammar.has_chat_template() ? TR("grammar.grammar_configured") : TR("grammar.grammar_not_set"));
    ImGui::BulletText("%s: %s",
        TR("grammar.system_prompt_file"),
        grammar.has_system_prompt() ? TR("grammar.grammar_configured") : TRF("grammar.default", "Default"));

    if (grammar.uses_reasoning()) {
        ImGui::BulletText("%s: %s (budget=%d)",
                          TR("grammar.reasoning"),
                          grammar.get_reasoning_format_string().c_str(),
                          grammar.reasoning_budget);
    } else {
        ImGui::BulletText("%s: %s", TR("grammar.reasoning"), TR("grammar.reasoning_disabled"));
    }
}

} // namespace ui
} // namespace llama_gui
