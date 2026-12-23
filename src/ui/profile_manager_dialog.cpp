#include "../include/ui/profile_manager_dialog.h"
#include "../external/imgui/imgui.h"
#include "../include/ui/localization_manager.h"
#include <cstring>
#include <ctime>
#include <sstream>
#include <iomanip>
#include "../include/ui/input_text_context_menu.h"

namespace llama_gui {
namespace ui {

ProfileManagerDialog::ProfileManagerDialog(llama_gui::core::ConfigManager& config)
    : config_manager_(config) {
}

void ProfileManagerDialog::showCreateDialog() {
    show_create_dialog_ = true;
    std::memset(new_profile_name_, 0, sizeof(new_profile_name_));
    request_focus_create_dialog_ = true;
}

void ProfileManagerDialog::setProfileLoadCallback(std::function<void(const std::string&)> callback) {
    profile_load_callback_ = std::move(callback);
}

void ProfileManagerDialog::render() {
    if (!is_open_) {
        // Сбрасываем флаг при закрытии окна для следующей инициализации
        initialized_ = false;
        return;
    }

    if (!ImGui::Begin(TR("window.profile_manager"), &is_open_)) {
        ImGui::End();
        return;
    }

    // === ВАЖНО: Инициализация при первом открытии окна ===
    // При первом открытии окна инициализируем selected_profile_ текущим активным профилем
    if (!initialized_) {
        std::string current_profile = config_manager_.getCurrentProfileName();
        if (!current_profile.empty()) {
            selected_profile_ = current_profile;
        } else {
            // Если нет текущего профиля, выбираем первый из списка
            auto profiles = config_manager_.listProfiles();
            if (!profiles.empty()) {
                selected_profile_ = profiles[0];
            }
        }
        std::strncpy(profile_name_buffer_, selected_profile_.c_str(), sizeof(profile_name_buffer_) - 1);
        initialized_ = true;
    }

    // === Список профилей ===
    renderProfileList();

    ImGui::Separator();

    // === Кнопки действий ===
    renderActionButtons();

    // === Перенос настроек (экспорт/импорт снимка) ===
    renderTransferSection();

    ImGui::Separator();

    // === Информация о текущем профиле ===
    std::string current_profile = config_manager_.getCurrentProfileName();
    ImGui::Text(TR("profile.current"), current_profile.empty() ? "(default)" : current_profile.c_str());

    // === Статус сообщение ===
    renderStatusMessage();

    // === Диалоги ===
    // Вызываем OpenPopup НЕПОСРЕДСТВЕННО ПЕРЕД каждым BeginPopupModal - это критично!
    renderDeleteConfirmDialog();
    renderCreateDialog();
    renderRenameDialog();
    renderExportDialog();
    renderImportDialog();

    ImGui::End();
}

void ProfileManagerDialog::renderProfileList() {
    ImGui::Text(TR("profile.available"));

    auto profiles = config_manager_.listProfiles();
    std::string current = config_manager_.getCurrentProfileName();

    // Если current пустой, но selected_profile_ установлен - используем его как "текущий"
    if (current.empty() && !selected_profile_.empty()) {
        current = selected_profile_;
    }

    // Список с выделением
    for (size_t i = 0; i < profiles.size(); ++i) {
        const auto& profile = profiles[i];
        bool is_selected = (profile == selected_profile_);
        bool is_current = (profile == current);

        // Формируем строку с индикатором текущего профиля
        std::string display_name = profile;
        if (is_current) {
            display_name += " (текущий)";
        }

        // Выделяем текущий профиль цветом и жирным шрифтом
        if (is_current) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 1.0f, 0.0f, 1.0f));
        }

        if (ImGui::Selectable(display_name.c_str(), is_selected)) {
            selected_profile_ = profile;
            std::strncpy(profile_name_buffer_, profile.c_str(), sizeof(profile_name_buffer_) - 1);
        }

        if (is_current) {
            ImGui::PopStyleColor();
        }

        // Контекстное меню по правой кнопке
        if (ImGui::BeginPopupContextItem()) {
            if (ImGui::MenuItem(TR("profile.rename_ctx"))) {
                show_rename_dialog_ = true;
                request_focus_rename_dialog_ = true;
                std::strncpy(profile_name_buffer_, profile.c_str(), sizeof(profile_name_buffer_) - 1);
            }
            if (ImGui::MenuItem(TR("profile.delete_ctx"), nullptr, false, !is_current)) {
                selected_profile_ = profile;
                show_delete_confirm_ = true;
            }
            ImGui::EndPopup();
        }
    }

    if (profiles.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
        ImGui::Text(TR("profile.no_saved"));
        ImGui::PopStyleColor();
    }
}

void ProfileManagerDialog::renderActionButtons() {
    ImGui::Text(TR("profile.actions"));
    
    float button_width = (ImGui::GetContentRegionAvail().x - 10) / 3;
    
    // Кнопка загрузки
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.6f, 0.2f, 1.0f));
    if (ImGui::Button(TR("profile.load"), ImVec2(button_width, 0))) {
        if (!selected_profile_.empty()) {
            std::string current = config_manager_.getCurrentProfileName();
            
            // Если выбран уже текущий профиль - перезагрузка не нужна
            if (selected_profile_ == current) {
                showStatusMessage("Профиль уже активен: " + selected_profile_);
            } else if (config_manager_.loadProfile(selected_profile_)) {
                showStatusMessage("Профиль загружен: " + selected_profile_);
                // Вызываем callback для перезагрузки сервера
                if (profile_load_callback_) {
                    profile_load_callback_(selected_profile_);
                }
            } else {
                showStatusMessage("Ошибка загрузки профиля");
            }
        }
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    
    // Кнопка сохранения
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.4f, 0.8f, 1.0f));
    if (ImGui::Button(TR("profile.save_to"), ImVec2(button_width, 0))) {
        if (!selected_profile_.empty()) {
            if (config_manager_.saveProfile(selected_profile_)) {
                showStatusMessage("Профиль сохранён: " + selected_profile_);
            } else {
                showStatusMessage("Ошибка сохранения профиля");
            }
        }
    }
    ImGui::PopStyleColor();
    ImGui::SameLine();
    
    // Кнопка удаления
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.2f, 0.2f, 1.0f));
    bool can_delete = !selected_profile_.empty();
    ImGui::BeginDisabled(!can_delete);
    if (ImGui::Button(TR("profile.delete"), ImVec2(button_width, 0))) {
        if (!selected_profile_.empty()) {
            show_delete_confirm_ = true;
        }
    }
    ImGui::EndDisabled();
    ImGui::PopStyleColor();
    
    ImGui::Separator();
    
    // Кнопка создания нового
    if (ImGui::Button(TR("profile.create_new"), ImVec2(-1, 0))) {
        show_create_dialog_ = true;
        std::memset(new_profile_name_, 0, sizeof(new_profile_name_));
    }
    
    // Кнопка сохранения текущего
    ImGui::Separator();
    if (ImGui::Button(TR("profile.save_current"), ImVec2(-1, 0))) {
        std::string current = config_manager_.getCurrentProfileName();
        if (current.empty()) {
            show_create_dialog_ = true;
        } else {
            if (config_manager_.saveProfile(current)) {
                showStatusMessage("Настройки сохранены в профиль: " + current);
            }
        }
    }
}

void ProfileManagerDialog::renderCreateDialog() {
    if (!show_create_dialog_) return;

    // Вызываем OpenPopup непосредственно перед BeginPopupModal - это критично!
    ImGui::OpenPopup(TR("profile.create_dialog_title"));

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal(TR("profile.create_dialog_title"), &show_create_dialog_,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("profile.create_name_prompt"));
        ImGui::Separator();

        ImGui::SetNextItemWidth(250);
        ImGui::InputText("##name", new_profile_name_, sizeof(new_profile_name_));
        InputTextContextMenu();
        
        // Устанавливаем фокус только один раз при открытии диалога
        if (request_focus_create_dialog_) {
            ImGui::SetKeyboardFocusHere(0);
            request_focus_create_dialog_ = false;
        }

        ImGui::Separator();

        if (ImGui::Button(TR("profile.btn_create"), ImVec2(100, 0))) {
            std::string name(new_profile_name_);
            if (!name.empty()) {
                if (config_manager_.saveProfile(name)) {
                    showStatusMessage("Профиль создан: " + name);
                    selected_profile_ = name;
                    show_create_dialog_ = false;
                    std::memset(new_profile_name_, 0, sizeof(new_profile_name_));
                } else {
                    showStatusMessage("Ошибка создания профиля");
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("profile.btn_cancel"), ImVec2(100, 0))) {
            show_create_dialog_ = false;
            std::memset(new_profile_name_, 0, sizeof(new_profile_name_));
        }

        ImGui::EndPopup();
    }
}

void ProfileManagerDialog::renderDeleteConfirmDialog() {
    if (!show_delete_confirm_) return;

    // Вызываем OpenPopup непосредственно перед BeginPopupModal - это критично!
    ImGui::OpenPopup(TR("profile.delete_confirm_title"));

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal(TR("profile.delete_confirm_title"), &show_delete_confirm_,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("profile.delete_confirm_msg"), selected_profile_.c_str());

        ImGui::Separator();

        if (ImGui::Button(TR("profile.btn_delete"), ImVec2(100, 0))) {
            std::string profile_to_delete = selected_profile_;
            std::string profiles_dir = config_manager_.getProfilesDirectory();
            std::string path = profiles_dir + "/" + profile_to_delete + ".json";

            std::error_code ec;
            bool removed = std::filesystem::remove(path, ec);

            if (removed) {
                showStatusMessage("Профиль удалён: " + profile_to_delete);
                selected_profile_.clear();
            } else {
                std::string error_msg = "Ошибка удаления: " + ec.message();
                showStatusMessage(error_msg);
            }
            show_delete_confirm_ = false;
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("profile.btn_cancel"), ImVec2(100, 0))) {
            show_delete_confirm_ = false;
        }

        ImGui::EndPopup();
    }
}

void ProfileManagerDialog::renderRenameDialog() {
    if (!show_rename_dialog_) return;

    // Вызываем OpenPopup непосредственно перед BeginPopupModal - это критично!
    ImGui::OpenPopup(TR("profile.rename_dialog_title"));

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal(TR("profile.rename_dialog_title"), &show_rename_dialog_,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("profile.rename_name_prompt"));
        ImGui::Separator();

        ImGui::SetNextItemWidth(250);
        ImGui::InputText("##name", profile_name_buffer_, sizeof(profile_name_buffer_));
        InputTextContextMenu();

        // Устанавливаем фокус только один раз при открытии диалога
        if (request_focus_rename_dialog_) {
            ImGui::SetKeyboardFocusHere(0);
            request_focus_rename_dialog_ = false;
        }

        ImGui::Separator();

        if (ImGui::Button(TR("profile.btn_rename"), ImVec2(100, 0))) {
            std::string new_name(profile_name_buffer_);
            if (!new_name.empty() && new_name != selected_profile_) {
                // Копируем файл профиля
                std::string profiles_dir = config_manager_.getProfilesDirectory();
                std::string old_path = profiles_dir + "/" + selected_profile_ + ".json";
                std::string new_path = profiles_dir + "/" + new_name + ".json";

                try {
                    std::filesystem::copy_file(old_path, new_path,
                                               std::filesystem::copy_options::overwrite_existing);
                    std::filesystem::remove(old_path);

                    showStatusMessage("Профиль переименован: " + new_name);
                    selected_profile_ = new_name;
                    show_rename_dialog_ = false;
                } catch (const std::exception& e) {
                    showStatusMessage("Ошибка переименования: " + std::string(e.what()));
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("profile.btn_cancel"), ImVec2(100, 0))) {
            show_rename_dialog_ = false;
        }

        ImGui::EndPopup();
    }
}

void ProfileManagerDialog::renderTransferSection() {
    ImGui::Separator();
    ImGui::Text(TR("profile.transfer_title"));

    float transfer_width = (ImGui::GetContentRegionAvail().x - 10) / 2;

    if (ImGui::Button(TR("profile.export"), ImVec2(transfer_width, 0))) {
        export_include_secrets_ = false;
        show_export_dialog_ = true;
    }
    ImGui::SetItemTooltip("Сохранить настройки и все профили\nв единый JSON-файл для другой машины");

    ImGui::SameLine();

    if (ImGui::Button(TR("profile.import"), ImVec2(-1, 0))) {
        std::string selected_path;
        if (file_dialog_helper_.open_file_dialog_sync("Импорт настроек", selected_path, "json")) {
            import_info_ = core::SettingsSnapshot::inspect_file(selected_path);
            if (!import_info_.valid) {
                showStatusMessage(import_info_.error);
            } else {
                import_file_path_ = selected_path;
                import_include_secrets_ = import_info_.secrets_count > 0;
                show_import_confirm_requested_ = true;
            }
        }
    }
    ImGui::SetItemTooltip("Загрузить настройки и профили из файла снимка");
}

void ProfileManagerDialog::renderExportDialog() {
    if (!show_export_dialog_) return;

    // Вызываем OpenPopup непосредственно перед BeginPopupModal - это критично!
    ImGui::OpenPopup(TR("profile.export_dialog_title"));

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal(TR("profile.export_dialog_title"), &show_export_dialog_,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(TR("profile.export_included"));
        ImGui::BulletText(TR("profile.export_current"));
        ImGui::BulletText(TR("profile.export_profiles"),
                          config_manager_.listProfiles().size());
        ImGui::BulletText(
            "без геометрии окна, путей к локальным моделям и runtime-метрик");
        ImGui::Separator();

        bool secrets = export_include_secrets_;
        if (ImGui::Checkbox(TR("profile.export_include_secrets"), &secrets)) {
            export_include_secrets_ = secrets;
        }
        ImGui::SetItemTooltip("API-ключи облаков (profiles/.env)\nи токен доступа к llama-серверу");
        if (export_include_secrets_) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.6f, 0.0f, 1.0f));
            ImGui::TextWrapped("! Файл будет содержать секреты.\n"
                               "Не передавайте его по открытым каналам.");
            ImGui::PopStyleColor();
        } else {
            ImGui::TextDisabled("%s", TR("profile.export_secrets_hint"));
        }

        ImGui::Separator();

        if (ImGui::Button(TR("profile.export_choose_save"), ImVec2(200, 0))) {
            // Имя файла по умолчанию: llama-gui-settings-YYYYMMDD_HHMM.json
            std::time_t t = std::time(nullptr);
            std::tm tm_local{};
            localtime_r(&t, &tm_local);
            std::stringstream ss;
            ss << "llama-gui-settings-" << std::put_time(&tm_local, "%Y%m%d_%H%M") << ".json";

            std::string selected_path;
            if (file_dialog_helper_.save_file_dialog_sync("Экспорт настроек", ss.str(),
                                                           selected_path, "json")) {
                std::string error;
                if (core::SettingsSnapshot::export_to_file(config_manager_, selected_path,
                                                            export_include_secrets_, error)) {
                    showStatusMessage("Снимок сохранён: " + selected_path +
                                      (export_include_secrets_ ? " (с секретами)" : " (без секретов)"));
                    show_export_dialog_ = false;
                } else {
                    showStatusMessage(error);
                }
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("profile.btn_cancel"), ImVec2(100, 0))) {
            show_export_dialog_ = false;
        }

        ImGui::EndPopup();
    }
}

void ProfileManagerDialog::renderImportDialog() {
    if (!show_import_confirm_requested_) return;

    // Вызываем OpenPopup непосредственно перед BeginPopupModal - это критично!
    ImGui::OpenPopup(TR("profile.import_dialog_title"));

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal(TR("profile.import_dialog_title"), &show_import_confirm_requested_,
                                ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextWrapped("%s", import_file_path_.c_str());
        ImGui::Separator();

        ImGui::Text(TR("profile.import_created"),
                    import_info_.created_utc.empty() ? "(unknown)" : import_info_.created_utc.c_str());
        ImGui::Text(TR("profile.import_version"),
                    import_info_.app_version.empty() ? "(unknown)" : import_info_.app_version.c_str());
        ImGui::Text(TR("profile.import_profiles"), import_info_.profile_names.size());
        for (const auto& name : import_info_.profile_names) {
            ImGui::BulletText("%s%s", name.c_str(),
                              name == import_info_.active_profile ? TRF("profile.active_suffix", "  (active)") : "");
        }

        ImGui::Separator();

        bool has_secrets = import_info_.secrets_count > 0;
        bool secrets = import_include_secrets_;
        if (!has_secrets) ImGui::BeginDisabled();
        if (ImGui::Checkbox(TR("profile.import_include_secrets"), &secrets)) {
            import_include_secrets_ = secrets;
        }
        if (!has_secrets) {
            ImGui::EndDisabled();
            import_include_secrets_ = false;
        }
        if (has_secrets) {
            ImGui::SameLine();
            ImGui::TextDisabled("(%zu)", import_info_.secrets_count);
        }
        if (!import_include_secrets_) {
            ImGui::TextDisabled("%s", TR("profile.import_secrets_hint"));
        }

        ImGui::Separator();

        if (ImGui::Button(TR("profile.btn_import"), ImVec2(140, 0))) {
            std::string error;
            int count = core::SettingsSnapshot::import_from_file(
                import_file_path_, config_manager_, import_include_secrets_, error);
            if (count < 0) {
                showStatusMessage(error);
            } else {
                showStatusMessage("Импортировано профилей: " + std::to_string(count) +
                                  (import_include_secrets_ && has_secrets
                                       ? " (секреты перенесены)"
                                       : ""));
                // Обновляем выбор на активный профиль снимка
                if (!import_info_.active_profile.empty()) {
                    selected_profile_ = import_info_.active_profile;
                    std::strncpy(profile_name_buffer_, selected_profile_.c_str(),
                                 sizeof(profile_name_buffer_) - 1);
                    // Перезагружаем макет/сессию как при обычной загрузке профиля
                    if (profile_load_callback_) {
                        profile_load_callback_(selected_profile_);
                    }
                }
                show_import_confirm_requested_ = false;
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("profile.btn_cancel"), ImVec2(100, 0))) {
            show_import_confirm_requested_ = false;
        }

        ImGui::EndPopup();
    }
}

void ProfileManagerDialog::showStatusMessage(const std::string& message) {
    status_message_ = message;
    status_timer_ = 5.0f; // Показывать 5 секунд
}

void ProfileManagerDialog::renderStatusMessage() {
    if (status_timer_ > 0.0f && !status_message_.empty()) {
        ImGui::Separator();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 1.0f, 0.0f, 1.0f));
        ImGui::Text("%s", status_message_.c_str());
        ImGui::PopStyleColor();
        
        status_timer_ -= ImGui::GetIO().DeltaTime;
        if (status_timer_ <= 0.0f) {
            status_message_.clear();
        }
    }
}

} // namespace ui
} // namespace llama_gui
