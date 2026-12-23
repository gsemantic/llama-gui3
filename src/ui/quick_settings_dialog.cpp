#include "../include/ui/quick_settings_dialog.h"
#include "../include/ui/localization_manager.h"
#include "../external/imgui/imgui.h"
#include <iostream>
#include "../include/ui/input_text_context_menu.h"

namespace llama_gui {
namespace ui {

QuickSettingsDialog::QuickSettingsDialog(Settings& settings)
    : settings_(settings) {
    current_profile_name_[0] = '\0';
}

QuickSettingsDialog::~QuickSettingsDialog() = default;

void QuickSettingsDialog::HelpMarker(const std::string& desc) {
    ImGui::TextDisabled("(?)");
    if (ImGui::IsItemHovered()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 35.0f);
        ImGui::TextUnformatted(desc.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void QuickSettingsDialog::render() {
    if (!show_dialog_) return;

    // Используем стабильный ID для попапа, чтобы OpenPopup и BeginPopupModal
    // всегда ссылались на одно и то же окно, независимо от языка.
    ImGui::OpenPopup("Quick Settings");

    if (ImGui::BeginPopupModal("Quick Settings", &show_dialog_, ImGuiWindowFlags_AlwaysAutoResize)) {
        
        // Заголовок
        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "%s", TR("settings.quick"));
        ImGui::TextDisabled("%s", TR("settings.frequently_used"));
        ImGui::Separator();

        if (ImGui::BeginTabBar("QuickSettingsTabs")) {
            
            // =========================================================================
            // Server Tab
            // =========================================================================
            if (ImGui::BeginTabItem(TR("settings.tab.server"))) {
                render_server_tab();
                ImGui::EndTabItem();
            }

            // =========================================================================
            // Chat Tab
            // =========================================================================
            if (ImGui::BeginTabItem(TR("settings.tab.chat"))) {
                render_chat_tab();
                ImGui::EndTabItem();
            }

            // =========================================================================
            // Models Tab
            // =========================================================================
            if (ImGui::BeginTabItem(TR("settings.tab.models"))) {
                render_models_tab();
                ImGui::EndTabItem();
            }

            // =========================================================================
            // UI Tab
            // =========================================================================
            if (ImGui::BeginTabItem(TR("settings.tab.ui"))) {
                render_ui_tab();
                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }

        ImGui::Separator();

        // Кнопки управления
        if (ImGui::Button(TR("button.save"))) {
            save_settings();
            if (theme_applied_callback_) {
                theme_applied_callback_();
            }
            hide();
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("button.apply"))) {
            apply_settings();
            if (theme_applied_callback_) {
                theme_applied_callback_();
            }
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

        ImGui::EndPopup();
    }
}

void QuickSettingsDialog::render_server_tab() {
    ImGui::Text("%s", TR("quick.server_config"));
    ImGui::Separator();

    auto& server = settings_.server();

    char host_buf[256];
    strncpy(host_buf, server.host.c_str(), sizeof(host_buf) - 1);
    host_buf[sizeof(host_buf) - 1] = '\0';

    if (ImGui::InputText(TR("quick.host"), host_buf, sizeof(host_buf))) {
        server.host = host_buf;
        settings_modified_ = true;
    }
    InputTextContextMenu();

    int port = server.port;
    if (ImGui::InputInt(TR("server.port"), &port)) {
        server.port = port;
        settings_modified_ = true;
    }

    ImGui::Separator();

    // API URL (read-only)
    std::string api_url = "http://" + server.host + ":" + std::to_string(server.port);
    ImGui::Text(TR("quick.api_url"), api_url.c_str());

    ImGui::Separator();

    // Кнопки управления сервером
    ImGui::Text("%s", TR("quick.server_control"));
    if (ImGui::Button(TR("quick.start_server"))) {
        std::cout << "QuickSettings: Start Server requested" << std::endl;
        if (start_server_callback_) start_server_callback_();
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("quick.stop_server"))) {
        std::cout << "QuickSettings: Stop Server requested" << std::endl;
        if (stop_server_callback_) stop_server_callback_();
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("quick.restart"))) {
        std::cout << "QuickSettings: Restart Server requested" << std::endl;
        if (restart_server_callback_) restart_server_callback_();
    }

    // Статус сервера
    ImGui::Separator();
    ImGui::Text("%s", TR("quick.server_status"));
    ImGui::SameLine();
    ImGui::TextColored(ImVec4(0.8f, 0.8f, 0.2f, 1.0f), "%s", TR("server.stopped")); // Заглушка
}

void QuickSettingsDialog::render_chat_tab() {
    ImGui::Text("%s", TR("quick.chat_config"));
    ImGui::Separator();

    auto& chat = settings_.chat();

    // System Prompt (используется в Normal mode — напрямую в облако без агента)
    ImGui::Text("%s", TR("system_prompt.title"));
    static char system_prompt_buf[1024];
    static bool sp_initialized = false;
    if (!sp_initialized) {
        std::string val = chat.default_system_prompt.empty()
            ? "You are a helpful assistant."
            : chat.default_system_prompt;
        strncpy(system_prompt_buf, val.c_str(), sizeof(system_prompt_buf) - 1);
        system_prompt_buf[sizeof(system_prompt_buf) - 1] = '\0';
        sp_initialized = true;
    }

    if (ImGui::InputTextMultiline("##system_prompt", system_prompt_buf, sizeof(system_prompt_buf),
                                   ImVec2(-FLT_MIN, 80.0f))) {
        chat.default_system_prompt = system_prompt_buf;
        settings_modified_ = true;
    }
    InputTextContextMenu();
    ImGui::TextDisabled("Промпт для прямого облачного режима (без WP Agent). По умолчанию: 'You are a helpful assistant.'");

    ImGui::Separator();

    // Generation Parameters
    ImGui::Text("%s", TR("quick.generation_params"));
    
    if (ImGui::InputInt(TR("chat_config.temperature"), &chat.max_tokens)) {
        settings_modified_ = true;
    }
    HelpMarker("Maximum number of tokens to generate");

    float temp = chat.temperature;
    if (ImGui::SliderFloat(TR("chat_config.temperature"), &temp, 0.0f, 2.0f, "%.2f")) {
        chat.temperature = temp;
        settings_modified_ = true;
    }
    HelpMarker("Higher values = more random, lower values = more deterministic");

    float top_p = chat.top_p;
    if (ImGui::SliderFloat(TR("chat_config.top_p"), &top_p, 0.0f, 1.0f, "%.2f")) {
        chat.top_p = top_p;
        settings_modified_ = true;
    }
    HelpMarker("Nucleus sampling: consider top tokens with cumulative probability <= P");

    int top_k = chat.top_k;
    if (ImGui::SliderInt("Top K", &top_k, 1, 100)) {
        chat.top_k = top_k;
        settings_modified_ = true;
    }
    HelpMarker("Consider only top K tokens");

    float repeat_penalty = chat.repeat_penalty;
    if (ImGui::SliderFloat(TR("chat_config.repeat_penalty"), &repeat_penalty, 1.0f, 2.0f, "%.2f")) {
        chat.repeat_penalty = repeat_penalty;
        settings_modified_ = true;
    }
    HelpMarker("Penalty for repeating tokens");

    ImGui::Separator();

    // CPU Threads
    if (ImGui::InputInt(TR("batch.threads"), &chat.threads)) {
        settings_modified_ = true;
    }
    HelpMarker("Number of CPU threads to use");

    // Context Size
    int n_ctx = chat.n_ctx;
    if (ImGui::InputInt(TR("context.size"), &n_ctx)) {
        chat.n_ctx = n_ctx;
        settings_modified_ = true;
    }
    HelpMarker("Context window size (n_ctx)");

    // GPU Layers
    if (ImGui::InputInt(TR("gpu.gpu_layers"), &chat.n_gpu_layers)) {
        settings_modified_ = true;
    }
    HelpMarker("Number of layers to offload to GPU");
}

void QuickSettingsDialog::render_models_tab() {
    ImGui::Text("%s", TR("quick.model_config"));
    ImGui::Separator();

    // Model path
    std::string model_path = settings_.get_model_path();
    static char model_path_buf[512];
    strncpy(model_path_buf, model_path.c_str(), sizeof(model_path_buf) - 1);
    model_path_buf[sizeof(model_path_buf) - 1] = '\0';

    if (ImGui::InputText(TR("quick.model_path"), model_path_buf, sizeof(model_path_buf))) {
        settings_.set_model_path(model_path_buf);
        settings_modified_ = true;
    }
    InputTextContextMenu();
    ImGui::SameLine();
    if (ImGui::Button(TR("button.browse"))) {
        if (browse_callback_) {
            browse_callback_([this](const std::string& path) {
                if (!path.empty()) {
                    strncpy(model_path_buf, path.c_str(), sizeof(model_path_buf) - 1);
                    model_path_buf[sizeof(model_path_buf) - 1] = '\0';
                    settings_.set_model_path(path);
                    settings_modified_ = true;
                }
            });
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(TR("quick.restart")) && model_changed_callback_) {
        model_changed_callback_();
    }

    ImGui::Separator();

    // Model directory
    ImGui::Text("%s", TR("quick.model_directory"));
    if (ImGui::Button(TR("quick.set_model_dir"))) {
        // TODO: Open directory dialog
        std::cout << "QuickSettings: Set model directory" << std::endl;
    }

    ImGui::Separator();

    // Embedding model
    std::string emb_model_path = settings_.get_embedding_model_path();
    static char emb_model_buf[512];
    strncpy(emb_model_buf, emb_model_path.c_str(), sizeof(emb_model_buf) - 1);
    emb_model_buf[sizeof(emb_model_buf) - 1] = '\0';

    if (ImGui::InputText(TR("quick.embedding_model"), emb_model_buf, sizeof(emb_model_buf))) {
        settings_.set_embedding_model_path(emb_model_buf);
        settings_modified_ = true;
    }
    InputTextContextMenu();
}

void QuickSettingsDialog::render_ui_tab() {
    ImGui::Text("%s", TR("quick.ui_settings"));
    ImGui::Separator();

    auto& display = settings_.display();

    // Theme
    const char* themes[] = {
        TRF("settings.ui.theme.dark", "Dark"),
        TRF("settings.ui.theme.light", "Light"),
        TRF("settings.ui.theme.auto", "Auto"),
        TRF("settings.ui.theme.bluebottle", "Blue Bottle")
    };
    int current_theme;
    switch (settings_.get_theme()) {
        case llama_gui::core::ThemeType::BlueBottle: current_theme = 3; break;
        case llama_gui::core::ThemeType::Light:      current_theme = 1; break;
        case llama_gui::core::ThemeType::Auto:        current_theme = 2; break;
        case llama_gui::core::ThemeType::Custom:
        case llama_gui::core::ThemeType::Dark:
        default:                                       current_theme = 0; break;
    }

    if (ImGui::Combo(TR("quick.theme"), &current_theme, themes, 4)) {
        settings_.set_theme(static_cast<llama_gui::core::ThemeType>(current_theme));
        settings_modified_ = true;
    }

    // Font size
    float font_size = display.font_size;
    if (ImGui::SliderFloat(TR("quick.font_size"), &font_size, 10.0f, 24.0f, "%.1f")) {
        display.font_size = font_size;
        settings_modified_ = true;
    }

    ImGui::Separator();

    // Window size
    ImGui::Text("%s", TR("quick.window_size"));
    int width = display.window_width;
    int height = display.window_height;
    
    if (ImGui::InputInt(TR("settings.ui.window.width"), &width)) {
        display.window_width = width;
        settings_modified_ = true;
    }
    ImGui::SameLine();
    if (ImGui::InputInt(TR("settings.ui.window.height"), &height)) {
        display.window_height = height;
        settings_modified_ = true;
    }

    if (ImGui::Checkbox(TR("quick.maximized"), &display.window_maximized)) {
        settings_modified_ = true;
    }

    ImGui::Separator();

    // Performance
    if (ImGui::Checkbox(TR("quick.vsync"), &settings_.performance().enable_vsync)) {
        settings_modified_ = true;
    }
    HelpMarker("Enable vertical sync");

    int target_fps = settings_.performance().target_fps;
    if (ImGui::SliderInt(TR("quick.fps_limit"), &target_fps, 15, 144)) {
        settings_.performance().target_fps = target_fps;
        settings_modified_ = true;
    }
}

void QuickSettingsDialog::save_settings() {
    std::cout << "QuickSettingsDialog: Saving settings" << std::endl;

    // Use settings_.save_profile directly (old API — still works)
    std::string profile = settings_.get_current_profile_name();
    if (!profile.empty()) {
        if (settings_.save_profile(profile)) {
            status_message_ = "Settings saved to: " + profile;
        } else {
            status_message_ = "Failed to save";
        }
    } else {
        status_message_ = "No profile loaded";
    }
}

void QuickSettingsDialog::apply_settings() {
    std::cout << "QuickSettingsDialog: Applying settings" << std::endl;
    save_settings();
    status_message_ = "Settings applied and saved";
}

void QuickSettingsDialog::reset_settings() {
    std::cout << "QuickSettingsDialog: Resetting settings" << std::endl;
    settings_.reset_to_defaults();
    status_message_ = "Settings reset to defaults";
}

void QuickSettingsDialog::cancel_settings() {
    hide();
}

} // namespace ui
} // namespace llama_gui
