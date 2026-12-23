#include "dialog_manager.h"
#include "../external/imgui/imgui.h"
#include "../include/ui/localization_manager.h"

namespace llama_gui {
namespace ui {

void DialogManager::renderHelpDialog(Dialog& dialog) {
#ifdef USE_IMGUI
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("dialog.help.title"));
        ImGui::Separator();
        ImGui::Text("Version: 1.0.0");
        ImGui::Text("Build: Development");
        ImGui::Separator();
        ImGui::Text("This application provides a modern chat interface");
        ImGui::Text("for interacting with language models.");
        ImGui::Separator();
        ImGui::Text(TR("dialog.about.features"));
        ImGui::BulletText(TR("dialog.help.feature_conversations"));
        ImGui::BulletText(TR("dialog.help.feature_models"));
        ImGui::BulletText(TR("dialog.help.feature_export"));
        ImGui::BulletText(TR("dialog.help.feature_customize"));

        if (ImGui::Button(TR("button.ok"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderAboutDialog(Dialog& dialog) {
#ifdef USE_IMGUI
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Llama GUI");
        ImGui::Separator();
        ImGui::Text("Version: 1.0.0");
        ImGui::Text("Build: Development");
        ImGui::Text("Framework: Dear ImGui + C++17");
        ImGui::Separator();
        ImGui::Text("A modern chat interface for language models.");
        ImGui::Text("Built with performance and usability in mind.");
        ImGui::Separator();

        if (ImGui::Button(TR("button.ok"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderKeyboardShortcutsDialog(Dialog& dialog) {
#ifdef USE_IMGUI
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("dialog.shortcuts.title"));
        ImGui::Separator();

        // Список горячих клавиш
        ImGui::Text(TR("dialog.shortcuts.file_ops"));
        ImGui::BulletText(TR("dialog.shortcuts.ctrl_n"));
        ImGui::BulletText(TR("dialog.shortcuts.ctrl_o"));
        ImGui::BulletText(TR("dialog.shortcuts.ctrl_s"));
        ImGui::BulletText(TR("dialog.shortcuts.alt_f4"));

        ImGui::Text(TR("dialog.shortcuts.edit_ops"));
        ImGui::BulletText(TR("dialog.shortcuts.ctrl_comma"));

        ImGui::Text(TR("dialog.shortcuts.chat_ops"));
        ImGui::BulletText(TR("dialog.shortcuts.enter_send"));
        ImGui::BulletText(TR("dialog.shortcuts.shift_enter"));
        ImGui::BulletText(TR("dialog.shortcuts.escape_clear"));

        if (ImGui::Button(TR("button.ok"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderServerStatusDialog(Dialog& dialog) {
#ifdef USE_IMGUI
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("dialog.server_status.title"));
        ImGui::Separator();
        ImGui::TextWrapped(dialog.message.c_str());

        if (!dialog.details.empty()) {
            ImGui::Separator();
            ImGui::Text(TR("dialog.server_status.details"));
            ImGui::TextWrapped(dialog.details.c_str());
        }

        if (ImGui::Button(TR("button.ok"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderConfirmationDialog(Dialog& dialog) {
#ifdef USE_IMGUI
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped(dialog.message.c_str());
        ImGui::Separator();

        float button_width = 100.0f;
        float total_width = button_width * dialog.buttons.size() + 20.0f * (dialog.buttons.size() - 1);
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - total_width) * 0.5f);

        for (const auto& button : dialog.buttons) {
            if (ImGui::Button(button.text.c_str(), ImVec2(button_width, 0))) {
                dialog.visible = false;
                ImGui::CloseCurrentPopup();

                // Выполняем callback если есть
                if (button.callback) {
                    button.callback();
                }
            }
            if (&button != &dialog.buttons.back()) {
                ImGui::SameLine();
            }
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderInfoDialog(Dialog& dialog) {
#ifdef USE_IMGUI
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped(dialog.message.c_str());

        if (!dialog.details.empty()) {
            ImGui::Separator();
            ImGui::TextWrapped(dialog.details.c_str());
        }

        if (ImGui::Button(TR("button.ok"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderErrorDialog(Dialog& dialog) {
#ifdef USE_IMGUI
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "%s", TR("general.error"));
        ImGui::TextWrapped(dialog.message.c_str());

        if (!dialog.details.empty()) {
            ImGui::Separator();
            ImGui::Text(TR("dialog.server_status.details"));
            ImGui::TextWrapped(dialog.details.c_str());
        }

        if (ImGui::Button(TR("button.ok"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderFileDialog(Dialog& dialog) {
#ifdef USE_IMGUI
    // Простая реализация диалога файлов (в реальном проекте нужна более сложная логика)
        if (!dialog.popup_opened) {
            ImGui::OpenPopup(dialog.title.c_str());
            dialog.popup_opened = true;
        }
        if (ImGui::BeginPopupModal(dialog.title.c_str(), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("dialog.file.title"));
        ImGui::Text(TR("dialog.file.placeholder"));
        ImGui::Text(TR("dialog.file.would_show"));
        ImGui::BulletText(TR("dialog.file.file_browser"));
        ImGui::BulletText(TR("dialog.file.filter_options"));
        ImGui::BulletText(TR("dialog.file.path_navigation"));

        if (ImGui::Button(TR("button.ok"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("button.cancel"))) {
            dialog.visible = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }
#endif
}

void DialogManager::renderDocumentationDialog(Dialog& dialog) {
#ifdef USE_IMGUI
    if (ImGui::Begin(dialog.title.c_str(), &dialog.visible, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped(TRF("dialog.documentation.placeholder", "Documentation dialog - TODO: Implement"));
        if (ImGui::Button(TR("button.close"))) {
            dialog.visible = false;
        }
    }
    ImGui::End();
#endif
}

void DialogManager::renderAboutDevsDialog(Dialog& dialog) {
#ifdef USE_IMGUI
    if (ImGui::Begin(dialog.title.c_str(), &dialog.visible, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TRF("dialog.about_devs.title", "Llama GUI - About Developers"));
        ImGui::TextWrapped(TRF("dialog.about_devs.team", "Developed by the Llama GUI team"));
        if (ImGui::Button(TR("button.close"))) {
            dialog.visible = false;
        }
    }
    ImGui::End();
#endif
}

void DialogManager::renderAuditLogDialog(Dialog& dialog) {
#ifdef USE_IMGUI
    if (ImGui::Begin(dialog.title.c_str(), &dialog.visible, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped(TRF("dialog.audit_log.placeholder", "Audit Log dialog - TODO: Implement"));
        if (ImGui::Button(TR("button.close"))) {
            dialog.visible = false;
        }
    }
    ImGui::End();
#endif
}

void DialogManager::renderConsoleDialog(Dialog& dialog) {
#ifdef USE_IMGUI
    if (ImGui::Begin(dialog.title.c_str(), &dialog.visible, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped(TRF("dialog.console.placeholder", "Console dialog - TODO: Implement"));
        if (ImGui::Button(TR("button.close"))) {
            dialog.visible = false;
        }
    }
    ImGui::End();
#endif
}

void DialogManager::renderCheckUpdatesDialog(Dialog& dialog) {
#ifdef USE_IMGUI
    if (ImGui::Begin(dialog.title.c_str(), &dialog.visible, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped(TRF("dialog.check_updates.placeholder", "Check Updates dialog - TODO: Implement"));
        if (ImGui::Button(TR("button.close"))) {
            dialog.visible = false;
        }
    }
    ImGui::End();
#endif
}

void DialogManager::renderMetricsDialog(Dialog& dialog) {
#ifdef USE_IMGUI
    if (ImGui::Begin(dialog.title.c_str(), &dialog.visible, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TRF("dialog.metrics.placeholder", "Metrics dialog - TODO: Implement"));
        if (ImGui::Button(TR("button.close"))) {
            dialog.visible = false;
        }
    }
    ImGui::End();
#endif
}

} // namespace ui
} // namespace llama_gui
