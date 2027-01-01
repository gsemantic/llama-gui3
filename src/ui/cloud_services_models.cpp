/*
 * cloud_services_models.cpp — вкладка «Модели» окна облачных сервисов.
 *
 * Один реестр для текстовых и image-моделей: переключатель вида сверху,
 * список слева, детали ТОЛЬКО выбранной записи справа. Провайдеры и роли —
 * сворачиваемые секции, потому что это настройки реестра, а не модели.
 *
 * Правки идут в рабочие копии CloudServicesDialog (routing_edit_,
 * image_edit_) и применяются к Settings по Apply/Save. Поэтому Cancel и
 * закрытие окна ничего не портят.
 */

#include "../include/ui/cloud_services_dialog.h"
#include "../include/ui/input_text_context_menu.h"
#include "../include/ui/localization_manager.h"
#include "../include/core/env_manager.h"
#include "../include/core/model_catalog.h"
#include "../include/core/net_utils.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace llama_gui {
namespace ui {

namespace {

std::string trim_copy(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) return "";
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool provider_exists(const core::ModelRoutingSettings& routing,
                     const std::string& name) {
    for (const auto& p : routing.providers) {
        if (p.name == name) return true;
    }
    return false;
}

bool model_name_exists(const core::ModelRoutingSettings& routing,
                       const std::string& name) {
    for (const auto& m : routing.models) {
        if (m.name == name) return true;
    }
    return false;
}

bool registry_has_model_id(const core::ModelRoutingSettings& routing,
                           const std::string& provider,
                           const std::string& model_id) {
    for (const auto& m : routing.models) {
        if (m.provider == provider && m.model_id == model_id) return true;
    }
    return false;
}

bool role_name_exists(const core::ModelRoutingSettings& routing,
                      const std::string& name) {
    for (const auto& r : routing.roles) {
        if (r.name == name) return true;
    }
    return false;
}

void warn_duplicates(const std::vector<std::string>& names, const char* what) {
    for (std::size_t i = 0; i < names.size(); ++i) {
        for (std::size_t j = i + 1; j < names.size(); ++j) {
            if (!names[i].empty() && names[i] == names[j]) {
                ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f),
                                   "Дубликат %s: %s", what, names[i].c_str());
                return;
            }
        }
    }
}

}  // namespace

void CloudServicesDialog::render_model_registry() {
    bool changed = false;

    /* Полный результат проверки для tooltip: в широкий столбец он всё
     * равно может не влезть, а подробности терять не хочется. */
    const auto check_details = [this](const std::string& id) -> std::string {
        std::lock_guard<std::mutex> lk(model_check_mutex_);
        const auto it = model_check_map_.find(id);
        if (it == model_check_map_.end()) return {};
        const ModelCheckResult& r = it->second;
        switch (r.state) {
            case ModelCheckResult::Checking:
                return "проверка...";
            case ModelCheckResult::Ok:
                return "OK, " + std::to_string(r.latency_ms) + " ms" +
                       (r.anonymous_ok ? " (без ключа)" : "");
            case ModelCheckResult::Fail: {
                std::string text = "FAIL";
                if (r.http_code != 0) {
                    text += " HTTP " + std::to_string(r.http_code);
                }
                if (!r.error.empty()) text += ": " + r.error;
                return text;
            }
            default:
                return {};
        }
    };

    /* Короткая метка результата проверки доступности рядом с моделью. */
    const auto check_badge = [this](const std::string& id) -> std::string {
        std::lock_guard<std::mutex> lk(model_check_mutex_);
        const auto it = model_check_map_.find(id);
        if (it == model_check_map_.end()) return {};
        switch (it->second.state) {
            case ModelCheckResult::Checking:
                return "  [checking...]";
            case ModelCheckResult::Ok:
                return "  [OK " + std::to_string(it->second.latency_ms) + " ms]";
            case ModelCheckResult::Fail: {
                std::string err = it->second.error;
                if (err.size() > 40) err = err.substr(0, 40);
                return "  [FAIL: " + err + "]";
            }
            default:
                return {};
        }
    };

    /* Вкладка следует за провайдером из «Подключения»: пользователь только
     * что выбрал SubQ и ждёт модели SubQ, а не Agnes из прошлой сессии. */
    const std::string connection_provider = provider_name_buf_;
    if (connection_provider != last_connection_provider_) {
        last_connection_provider_ = connection_provider;
        registry_provider_ = connection_provider;
        registry_selected_ = -1;
    }

    if (ImGui::Checkbox(TR("cloud.registry.enabled"),
                        &routing_edit_.enabled)) {
        changed = true;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "Роли и реестр моделей (включая роль image) работают только\n"
            "при включённой маршрутизации.");
    }

    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::BeginCombo(TR("cloud.registry.provider_combo"),
                          registry_provider_.empty()
                              ? "(не выбран)"
                              : registry_provider_.c_str())) {
        for (const auto& provider : routing_edit_.providers) {
            const bool selected = provider.name == registry_provider_;
            if (ImGui::Selectable(provider.name.c_str(), selected)) {
                registry_provider_ = provider.name;
                registry_selected_ = -1;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        if (!connection_provider.empty() &&
            !provider_exists(routing_edit_, connection_provider)) {
            const std::string label =
                connection_provider + "  (текущее подключение)";
            const bool selected = connection_provider == registry_provider_;
            if (ImGui::Selectable(label.c_str(), selected)) {
                registry_provider_ = connection_provider;
                registry_selected_ = -1;
            }
        }
        ImGui::EndCombo();
    }

    ImGui::SameLine();
    ImGui::RadioButton(TR("cloud.registry.text"), &registry_mode_, 0);
    ImGui::SameLine();
    ImGui::RadioButton(TR("cloud.registry.image"), &registry_mode_, 1);
    ImGui::SameLine();
    ImGui::TextDisabled("%s", TR("cloud.registry.hint_right"));

    /* Список моделей провайдера загружается в «Подключении», но нужен
     * именно здесь: без него вкладка «Изображения» выглядит пустой. */
    const bool models_for_this_provider =
        models_loaded_ && registry_provider_ == connection_provider;
    if (!connection_provider.empty() &&
        registry_provider_ == connection_provider) {
        ImGui::SameLine();
        ImGui::BeginDisabled(models_loading_);
        if (ImGui::SmallButton(models_loaded_
                                  ? "Обновить список##registry_load"
                                  : "Загрузить список##registry_load")) {
            fetch_models();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Загрузить модели провайдера из «Подключения».\n"
                "После этого они появятся слева для добавления в реестр.");
        }
    }
    if (models_for_this_provider) {
        int image_count = 0;
        int chat_count = 0;
        for (const auto& id : model_list_) {
            if (model_is_image(id)) {
                ++image_count;
            } else if (is_chat_model_id(id)) {
                ++chat_count;
            }
        }
        ImGui::TextDisabled(
            "Загружено от провайдера: %d (текст %d, изображения %d). "
            "Строки «(из провайдера)» слева добавляются кликом.",
            static_cast<int>(model_list_.size()), chat_count, image_count);
    } else {
        ImGui::TextDisabled(
            "Список моделей провайдера не загружен: нажмите «Загрузить "
            "список».");
    }

    std::vector<int> visible;
    for (int i = 0; i < static_cast<int>(routing_edit_.models.size()); ++i) {
        const auto& model = routing_edit_.models[i];
        if (model.provider != registry_provider_) continue;
        const bool is_image = model.kind == "image";
        if ((registry_mode_ == 1) == is_image) visible.push_back(i);
    }
    if (registry_selected_ >= 0 &&
        std::find(visible.begin(), visible.end(), registry_selected_) == visible.end()) {
        registry_selected_ = visible.empty() ? -1 : visible.front();
    }

    ImGui::Separator();

    if (registry_mode_ == 1) {
        render_image_route_status();
        ImGui::Separator();
    }

    if (ImGui::CollapsingHeader(TR("cloud.registry.providers_header"))) {
        render_registry_providers();
    }

    /* Ширина списка тянется за правую границу (ImGuiChildFlags_ResizeX):
     * длинные id и результаты проверки не помещаются в фиксированные 260px.
     * Размер сохраняется в imgui.ini, правый столбец занимает остаток. */
    ImGui::BeginChild("##registry_list", ImVec2(260.0f, 360.0f),
                      ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
    if (ImGui::Button(TR("cloud.registry.add_model"))) {
        add_model_kind_ = registry_mode_;
        add_model_provider_ = -1;
        for (int i = 0; i < static_cast<int>(routing_edit_.providers.size()); ++i) {
            if (routing_edit_.providers[i].name == registry_provider_) {
                add_model_provider_ = i;
                break;
            }
        }
        if (add_model_provider_ < 0 && !routing_edit_.providers.empty()) {
            add_model_provider_ = 0;
        }
        add_model_id_buf_[0] = '\0';
        add_model_name_buf_[0] = '\0';
        add_model_assign_image_role_ = true;
        add_model_enable_image_ = true;
        add_model_error_.clear();
        show_add_model_popup_ = true;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "Диалог добавления модели: вид (текст/изображение), провайдер,\n"
            "id модели и логическое имя.");
    }
    if (registry_mode_ == 1) {
        ImGui::BeginDisabled(checking_);
        if (ImGui::SmallButton(checking_
                                  ? TR("general.loading")
                                  : TR("cloud.check_image.title"))) {
            show_image_check_confirm_ = true;
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Реальный запрос генерации по каждой image-модели.\n"
                "Платно: провайдер создаст по одному изображению.");
        }
    }
    ImGui::Separator();

    if (visible.empty()) {
        ImGui::TextDisabled("%s", TR("cloud.registry.no_models"));
    }
    for (int idx : visible) {
        const auto& model = routing_edit_.models[idx];
        ImGui::PushID(idx);
        const std::string label =
            model.name + check_badge(model.model_id) + "##registry_entry";
        if (ImGui::Selectable(label.c_str(), registry_selected_ == idx)) {
            registry_selected_ = idx;
        }
        if (ImGui::IsItemHovered()) {
            const std::string details = check_details(model.model_id);
            if (details.empty()) {
                ImGui::SetTooltip("%s / %s", model.provider.c_str(),
                                  model.model_id.c_str());
            } else {
                ImGui::SetTooltip("%s / %s\n%s", model.provider.c_str(),
                                  model.model_id.c_str(), details.c_str());
            }
        }
        ImGui::PopID();
    }

    /* Модели, загруженные из провайдера, но ещё не заведённые в реестр.
     * Показываются только когда реестр смотрит на ТО ЖЕ подключение, чей
     * список загружен: иначе чужая модель выдавалась бы за эту. */
    if (models_loaded_ && registry_provider_ == connection_provider) {
        core::ModelCatalog::instance().ensure_loaded();
        for (const auto& id : model_list_) {
            if (registry_has_model_id(routing_edit_, registry_provider_, id)) {
                continue;
            }
            const bool is_image = model_is_image(id);
            if ((registry_mode_ == 1) != is_image) continue;
            if (registry_mode_ == 0 && !is_chat_model_id(id)) continue;

            ImGui::PushID(("fetched_" + id).c_str());
            std::string label = id;
            const auto task = model_task_map_.find(id);
            if (task != model_task_map_.end() && !task->second.empty()) {
                label += "  [" + task->second + "]";
            }
            label += check_badge(id);
            label += "  (из провайдера)##fetched";
            if (ImGui::Selectable(label.c_str(), false)) {
                if (!provider_exists(routing_edit_, registry_provider_)) {
                    core::RoutingProvider provider;
                    provider.name = registry_provider_;
                    provider.endpoint_url = endpoint_url_buf_;
                    provider.api_key_env =
                        core::EnvManager::cloud_provider_api_key_name(
                            registry_provider_, endpoint_url_buf_);
                    provider.timeout_ms = timeout_ms_ > 0 ? timeout_ms_ : 60000;
                    routing_edit_.providers.push_back(std::move(provider));
                }
                core::RoutingModel model;
                std::string name = id;
                int n = 2;
                while (model_name_exists(routing_edit_, name)) {
                    name = id + "-" + std::to_string(n++);
                }
                model.name = name;
                model.provider = registry_provider_;
                model.model_id = id;
                model.kind = is_image ? "image" : "text";
                model.tools = !is_image;
                const auto ctx = model_context_map_.find(id);
                if (ctx != model_context_map_.end()) model.context = ctx->second;
                routing_edit_.models.push_back(std::move(model));
                registry_selected_ =
                    static_cast<int>(routing_edit_.models.size()) - 1;
                changed = true;
            }
            if (ImGui::IsItemHovered()) {
                const std::string details = check_details(id);
                if (details.empty()) {
                    ImGui::SetTooltip("%s", id.c_str());
                } else {
                    ImGui::SetTooltip("%s\n%s", id.c_str(), details.c_str());
                }
            }
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("##registry_details", ImVec2(0, 360.0f),
                      ImGuiChildFlags_Borders);
    render_registry_model_details();
    ImGui::EndChild();

    ImGui::Separator();
    /* Сервисные настройки изображений (каталог, лимит, таймаут) не
     * принадлежат выбранной модели, поэтому живут отдельно от деталей. */
    if (registry_mode_ == 1 &&
        ImGui::CollapsingHeader(TR("cloud.registry.image_service"),
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        render_image_service_settings();
    }

    if (ImGui::CollapsingHeader(TR("cloud.registry.roles"))) {
        render_registry_roles();
    }

    render_registry_dialogs();

    if (changed) settings_modified_ = true;
}

void CloudServicesDialog::render_registry_providers() {
    if (ImGui::Button(TR("cloud.registry.add_provider"))) {
        provider_dialog_index_ = -1;
        provider_dialog_name_[0] = '\0';
        provider_dialog_endpoint_[0] = '\0';
        provider_dialog_key_[0] = '\0';
        provider_dialog_timeout_ms_ = 60000;
        provider_dialog_preset_ = -1;
        provider_dialog_show_key_ = false;
        provider_dialog_old_key_env_.clear();
        provider_dialog_error_.clear();
        show_provider_popup_ = true;
    }
    ImGui::SameLine();
    ImGui::TextDisabled("%s", TR("cloud.registry.provider_hint"));

    /* Мост из вкладки «Подключение»: провайдер, с которым уже работают,
     * не нужно вводить заново. */
    const std::string connection_name = provider_name_buf_;
    if (!connection_name.empty() && endpoint_url_buf_[0] != '\0' &&
        !provider_exists(routing_edit_, connection_name)) {
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("cloud.registry.from_connection"))) {
            core::RoutingProvider provider;
            provider.name = connection_name;
            provider.endpoint_url = endpoint_url_buf_;
            provider.api_key_env = core::EnvManager::cloud_provider_api_key_name(
                connection_name, endpoint_url_buf_);
            provider.timeout_ms = timeout_ms_ > 0 ? timeout_ms_ : 60000;
            routing_edit_.providers.push_back(std::move(provider));
            registry_provider_ = connection_name;
            settings_modified_ = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Добавить провайдера «%s» с endpoint из вкладки «Подключение».",
                connection_name.c_str());
        }
    }

    /* Локальный llama-server в том же реестре. Без этого роль нельзя было
     * назначить локальной модели — казалось, что роли существуют только
     * для облака. Endpoint берётся из настроек сервера, поэтому повторный
     * клик обновляет его, если порт поменяли. */
    {
        const std::string local_provider_name = "Local llama-server";
        ImGui::SameLine();
        if (ImGui::SmallButton(TR("cloud.registry.local_model"))) {
            auto provider_it = std::find_if(
                routing_edit_.providers.begin(), routing_edit_.providers.end(),
                [&](const core::RoutingProvider& p) {
                    return p.name == local_provider_name;
                });
            if (provider_it == routing_edit_.providers.end()) {
                core::RoutingProvider provider;
                provider.name = local_provider_name;
                provider.endpoint_url = settings_.get_server_url() + "/v1";
                provider.timeout_ms = 600000;
                routing_edit_.providers.push_back(std::move(provider));
            } else {
                provider_it->endpoint_url = settings_.get_server_url() + "/v1";
            }

            bool has_local_model = false;
            for (const auto& m : routing_edit_.models) {
                if (m.provider == local_provider_name && m.model_id == "local") {
                    has_local_model = true;
                    break;
                }
            }
            if (!has_local_model) {
                core::RoutingModel model;
                model.name = "local";
                int n = 2;
                while (model_name_exists(routing_edit_, model.name)) {
                    model.name = "local-" + std::to_string(n++);
                }
                model.provider = local_provider_name;
                /* llama-server отдаёт загруженную модель независимо от
                 * поля model в запросе. */
                model.model_id = "local";
                model.kind = "text";
                model.tools = true;
                routing_edit_.models.push_back(std::move(model));
            }
            registry_provider_ = local_provider_name;
            settings_modified_ = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Добавить в реестр текущий локальный llama-server (%s/v1)\n"
                "и модель «local», чтобы назначить её роли.",
                settings_.get_server_url().c_str());
        }
    }
    ImGui::Separator();

    if (routing_edit_.providers.empty()) {
        ImGui::TextDisabled("%s", TR("cloud.registry.no_providers"));
        return;
    }

    for (int i = 0; i < static_cast<int>(routing_edit_.providers.size()); ++i) {
        auto& provider = routing_edit_.providers[i];
        ImGui::PushID(i);

        int references = 0;
        for (const auto& model : routing_edit_.models) {
            if (model.provider == provider.name) ++references;
        }

        if (ImGui::Selectable(provider.name.c_str(),
                              registry_provider_ == provider.name,
                              ImGuiSelectableFlags_None, ImVec2(160.0f, 0.0f))) {
            registry_provider_ = provider.name;
            registry_selected_ = -1;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", provider.endpoint_url.empty()
                                      ? "(нет endpoint)"
                                      : provider.endpoint_url.c_str());

        ImGui::SameLine();
        if (ImGui::SmallButton(TR("cloud.registry.edit_provider"))) {
            provider_dialog_index_ = i;
            std::strncpy(provider_dialog_name_, provider.name.c_str(),
                         sizeof(provider_dialog_name_) - 1);
            provider_dialog_name_[sizeof(provider_dialog_name_) - 1] = '\0';
            std::strncpy(provider_dialog_endpoint_, provider.endpoint_url.c_str(),
                         sizeof(provider_dialog_endpoint_) - 1);
            provider_dialog_endpoint_[sizeof(provider_dialog_endpoint_) - 1] = '\0';
            const std::string key = core::EnvManager::read_key(
                provider.api_key_env, settings_.get_profiles_directory());
            std::strncpy(provider_dialog_key_, key.c_str(),
                         sizeof(provider_dialog_key_) - 1);
            provider_dialog_key_[sizeof(provider_dialog_key_) - 1] = '\0';
            provider_dialog_timeout_ms_ =
                provider.timeout_ms > 0 ? provider.timeout_ms : 60000;
            provider_dialog_preset_ = -1;
            provider_dialog_show_key_ = false;
            provider_dialog_old_key_env_ = provider.api_key_env;
            provider_dialog_error_.clear();
            show_provider_popup_ = true;
        }

        ImGui::SameLine();
        ImGui::BeginDisabled(references > 0);
        if (ImGui::SmallButton(TR("cloud.registry.delete_provider"))) {
            delete_registry_provider_index_ = i;
            show_delete_registry_provider_popup_ = true;
        }
        ImGui::EndDisabled();
        if (references > 0 &&
            ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Провайдера используют %d модел(ей): сначала удалите или "
                "переназначьте их",
                references);
        }

        ImGui::PopID();
    }
}

void CloudServicesDialog::render_registry_model_details() {
    if (registry_selected_ < 0 ||
        registry_selected_ >= static_cast<int>(routing_edit_.models.size())) {
        ImGui::TextDisabled("%s", TR("cloud.registry.select_model"));
        return;
    }

    auto& model = routing_edit_.models[registry_selected_];
    char buf[512];
    const auto text_field = [&](const char* label, std::string& value) -> bool {
        std::strncpy(buf, value.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        if (ImGui::InputText(label, buf, sizeof(buf))) {
            value = buf;
            return true;
        }
        InputTextContextMenu();
        return false;
    };

    bool changed = false;
    ImGui::Text("%s", model.name.c_str());
    ImGui::Separator();

    changed |= text_field("Имя##rm_name", model.name);
    changed |= text_field("Id у провайдера##rm_model_id", model.model_id);

    if (ImGui::BeginCombo(TR("cloud.registry.provider_combo_item"),
                          model.provider.empty() ? "(не выбран)"
                                                 : model.provider.c_str())) {
        for (const auto& provider : routing_edit_.providers) {
            const bool selected = provider.name == model.provider;
            if (ImGui::Selectable(provider.name.c_str(), selected)) {
                model.provider = provider.name;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (!model.provider.empty() &&
        !provider_exists(routing_edit_, model.provider)) {
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f),
                           "Провайдер не найден: %s", model.provider.c_str());
    }

    if (model.kind == "image") {
        if (ImGui::InputDouble(TR("cloud.registry.price_per_image"),
                               &model.price_per_image, 0.01, 0.1, "%.4f")) {
            if (model.price_per_image < -1.0) model.price_per_image = -1.0;
            changed = true;
        }
        ImGui::TextDisabled(
            "-1 = из models.dev / секции [image], 0 = явно бесплатно");

        ImGui::Separator();
        bool is_image_role = false;
        for (const auto& role : routing_edit_.roles) {
            if (role.name == "image" && role.model == model.name) {
                is_image_role = true;
                break;
            }
        }
        if (is_image_role) {
            ImGui::TextColored(
                ImVec4(0.2f, 1.0f, 0.2f, 1.0f),
                "Эта модель назначена ролью image: она генерирует изображения.");
        } else if (ImGui::Button(
                       "Использовать для генерации изображений##rm_make_image")) {
            bool assigned = false;
            for (auto& role : routing_edit_.roles) {
                if (role.name == "image") {
                    role.model = model.name;
                    assigned = true;
                    break;
                }
            }
            if (!assigned) {
                core::RoutingRole role;
                role.name = "image";
                role.model = model.name;
                routing_edit_.roles.push_back(std::move(role));
            }
            routing_edit_.enabled = true;
            image_edit_.enabled = true;
            changed = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Создаёт (или переназначает) роль image на эту модель,\n"
                "включает маршрутизацию и генерацию изображений.");
        }
    } else {
        if (ImGui::InputInt(TR("cloud.registry.context"), &model.context)) changed = true;
        if (ImGui::InputInt(TR("cloud.registry.max_output"),
                            &model.max_output)) {
            changed = true;
        }
        changed |= ImGui::Checkbox(TR("cloud.registry.tools"), &model.tools);
        ImGui::SameLine();
        changed |= ImGui::Checkbox(TR("cloud.registry.vision"), &model.vision);
        ImGui::SameLine();
        changed |= ImGui::Checkbox(TR("cloud.registry.reasoning"), &model.reasoning);

        if (ImGui::InputDouble(TR("cloud.registry.price_in"),
                               &model.price_in_per_1m, 0.01, 0.1, "%.4f")) {
            if (model.price_in_per_1m < -1.0) model.price_in_per_1m = -1.0;
            changed = true;
        }
        if (ImGui::InputDouble(TR("cloud.registry.price_out"),
                               &model.price_out_per_1m, 0.01, 0.1, "%.4f")) {
            if (model.price_out_per_1m < -1.0) model.price_out_per_1m = -1.0;
            changed = true;
        }
        ImGui::TextDisabled("%s", TR("cloud.registry.price_hint"));
    }

    ImGui::SeparatorText(TR("cloud.registry.roles_using"));
    bool any_role = false;
    for (const auto& role : routing_edit_.roles) {
        if (role.model != model.name) continue;
        any_role = true;
        ImGui::BulletText("%s", role.name.c_str());
    }
    if (!any_role) ImGui::TextDisabled("%s", TR("cloud.registry.no_roles"));

    ImGui::Separator();
    if (ImGui::Button(TR("cloud.registry.delete_model"))) {
        routing_edit_.models.erase(routing_edit_.models.begin() +
                                   registry_selected_);
        registry_selected_ = -1;
        changed = true;
    }

    if (changed) settings_modified_ = true;
}

void CloudServicesDialog::render_image_service_settings() {
    char buf[512];
    const auto text_field = [&](const char* label, std::string& value) -> bool {
        std::strncpy(buf, value.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        if (ImGui::InputText(label, buf, sizeof(buf))) {
            value = buf;
            return true;
        }
        InputTextContextMenu();
        return false;
    };

    bool changed = false;
    ImGui::TextDisabled(
        "Провайдер/модель/цена берутся из роли image, если она задана.");
    changed |= ImGui::Checkbox(TR("cloud.registry.enable_gen"),
                               &image_edit_.enabled);
    changed |= text_field(TR("cloud.registry.output_dir"), image_edit_.output_dir);
    ImGui::SameLine();
    if (ImGui::Button(TR("cloud.registry.browse")) && directory_browse_callback_) {
        directory_browse_callback_([this](const std::string& path) {
            if (path.empty()) return;
            image_edit_.output_dir = path;
            settings_modified_ = true;
        });
    }
    if (image_edit_.output_dir.empty()) {
        ImGui::TextDisabled("%s", TR("cloud.registry.empty_dir_hint"));
    }
    if (ImGui::InputInt(TR("cloud.registry.timeout_ms"), &image_edit_.timeout_ms)) {
        if (image_edit_.timeout_ms < 1000) image_edit_.timeout_ms = 1000;
        changed = true;
    }
    if (ImGui::InputDouble(TR("cloud.registry.default_price"),
                           &image_edit_.price_per_image, 0.01, 0.1, "%.4f")) {
        if (image_edit_.price_per_image < -1.0) {
            image_edit_.price_per_image = -1.0;
        }
        changed = true;
    }
    if (ImGui::InputDouble(TR("cloud.registry.session_budget"),
                           &image_edit_.max_cost_per_session, 0.01, 0.1,
                           "%.2f")) {
        if (image_edit_.max_cost_per_session < 0.0) {
            image_edit_.max_cost_per_session = 0.0;
        }
        changed = true;
    }
    changed |= ImGui::Checkbox(TR("cloud.registry.require_known_price"),
                               &image_edit_.require_known_price);

    if (changed) settings_modified_ = true;
}

void CloudServicesDialog::render_registry_roles() {
    char buf[512];
    const auto text_field = [&](const char* label, std::string& value) -> bool {
        std::strncpy(buf, value.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        if (ImGui::InputText(label, buf, sizeof(buf))) {
            value = buf;
            return true;
        }
        InputTextContextMenu();
        return false;
    };

    bool changed = false;
    if (ImGui::Button(TR("cloud.registry.add_role"))) {
        core::RoutingRole role;
        int n = static_cast<int>(routing_edit_.roles.size()) + 1;
        std::string name = "role-" + std::to_string(n);
        while (role_name_exists(routing_edit_, name)) {
            name = "role-" + std::to_string(++n);
        }
        role.name = name;
        if (!routing_edit_.models.empty()) {
            role.model = routing_edit_.models[0].name;
        }
        routing_edit_.roles.push_back(std::move(role));
        changed = true;
    }

    /* Какая роль обслуживает запросы без явной модели (default_role).
     * Поле давно сериализуется и читается хостом, но выбрать его в UI
     * было негде. */
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f);
    const std::string default_role =
        routing_edit_.default_role.empty() ? "session" : routing_edit_.default_role;
    if (ImGui::BeginCombo(TR("cloud.registry.default_role"),
                          default_role.c_str())) {
        for (const auto& role : routing_edit_.roles) {
            const bool selected = role.name == routing_edit_.default_role;
            if (ImGui::Selectable(role.name.c_str(), selected)) {
                routing_edit_.default_role = role.name;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }

    /* Роли применяются только к облачным моделям; при снятой галочке
     * «Enable cloud provider» хост игнорирует роли с удалённым endpoint'ом
     * и отвечает локальной моделью. Без этой подсказки выбор роли
     * выглядит «не работающим». */
    if (!settings_.cloud_provider().enabled) {
        ImGui::TextColored(
            ImVec4(1.0f, 0.8f, 0.2f, 1.0f),
            "Облачный провайдер выключен («Enable cloud provider»): роли с "
            "удалённым endpoint'ом\nне применяются, запросы идут на локальную "
            "модель. Loopback (localhost) работает всегда.");
    }

    std::vector<std::string> names;
    for (std::size_t i = 0; i < routing_edit_.roles.size(); ++i) {
        auto& role = routing_edit_.roles[i];
        names.push_back(role.name);
        ImGui::PushID("registry_roles");
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();
        changed |= text_field("Имя##rr_name", role.name);

        if (ImGui::BeginCombo(TR("cloud.registry.model_combo"),
                              role.model.empty() ? "(не выбрана)"
                                                 : role.model.c_str())) {
            const bool role_is_image = role.name == "image";
            for (const auto& model : routing_edit_.models) {
                /* Роль image управляет генерацией картинок: текстовую
                 * модель туда ставить бессмысленно, а выбрать её в общем
                 * списке было слишком легко. */
                if (role_is_image && model.kind != "image") continue;
                const bool selected = model.name == role.model;
                const std::string label = model.name + " [" + model.kind + "]";
                if (ImGui::Selectable(label.c_str(), selected)) {
                    role.model = model.name;
                    changed = true;
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (!role.model.empty() &&
            !model_name_exists(routing_edit_, role.model)) {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f),
                               "Модель не найдена: %s", role.model.c_str());
        } else if (role.name == "image" && !role.model.empty()) {
            for (const auto& model : routing_edit_.models) {
                if (model.name == role.model && model.kind != "image") {
                    ImGui::TextColored(
                        ImVec4(1.0f, 0.5f, 0.0f, 1.0f),
                        "Для роли image нужна модель вида image, а «%s» — %s.",
                        model.name.c_str(), model.kind.c_str());
                    break;
                }
            }
        }

        if (ImGui::CollapsingHeader("Agent profile##rr_agent")) {
            // Поведение роли.
            static const char* behaviors[] = {
                "(нет)", "orchestrator", "worker", "reviewer", "planner", "auditor"};
            int bidx = 0;
            for (int i = 1; i < 6; ++i) {
                if (role.agent.behavior == behaviors[i]) { bidx = i; break; }
            }
            if (ImGui::Combo("Behavior##rr_bh", &bidx, behaviors, 6)) {
                role.agent.behavior = (bidx == 0) ? "" : behaviors[bidx];
                changed = true;
            }
            // Read-only.
            bool ro = role.agent.read_only;
            if (ImGui::Checkbox("Read-only##rr_ro", &ro)) {
                role.agent.read_only = ro;
                changed = true;
            }
            // Группы инструментов.
            changed |= text_field("Tool groups##rr_tg", role.agent.tool_groups);
            // Delegate to (через запятую).
            std::string dto = "";
            for (size_t i = 0; i < role.agent.delegate_to.size(); ++i) {
                if (i) dto += ",";
                dto += role.agent.delegate_to[i];
            }
            if (text_field("Delegate to (comma)##rr_dto", dto)) {
                role.agent.delegate_to.clear();
                size_t pos = 0;
                while (pos < dto.size()) {
                    size_t comma = dto.find(',', pos);
                    std::string item = dto.substr(
                        pos, comma == std::string::npos ? std::string::npos
                                                        : comma - pos);
                    // trim
                    size_t b = item.find_first_not_of(" \t");
                    size_t e = item.find_last_not_of(" \t");
                    if (b != std::string::npos)
                        item = item.substr(b, e - b + 1);
                    else
                        item.clear();
                    if (!item.empty()) role.agent.delegate_to.push_back(item);
                    if (comma == std::string::npos) break;
                    pos = comma + 1;
                }
                changed = true;
            }
            // Escalate to.
            changed |= text_field("Escalate to##rr_esc", role.agent.escalate_to);
            // Confirm.
            static const char* confirms[] = {"always", "session", "auto"};
            int cidx = 0;
            for (int i = 0; i < 3; ++i) {
                if (role.agent.confirm == confirms[i]) { cidx = i; break; }
            }
            if (role.agent.confirm.empty()) cidx = 0;
            if (ImGui::Combo("Confirm##rr_cf", &cidx, confirms, 3)) {
                role.agent.confirm = confirms[cidx];
                changed = true;
            }
            // Числовые лимиты.
            int ms = role.agent.max_steps;
            if (ImGui::InputInt("Max steps##rr_ms", &ms)) {
                if (ms < 0) ms = 0;
                if (ms > 200) ms = 200;
                role.agent.max_steps = ms;
                changed = true;
            }
            int md = role.agent.max_depth;
            if (ImGui::InputInt("Max depth##rr_md", &md)) {
                if (md < 1) md = 1;
                if (md > 10) md = 10;
                role.agent.max_depth = md;
                changed = true;
            }
            int mdpt = role.agent.max_delegations_per_turn;
            if (ImGui::InputInt("Max delegations/turn##rr_mdpt", &mdpt)) {
                if (mdpt < 0) mdpt = 0;
                if (mdpt > 20) mdpt = 20;
                role.agent.max_delegations_per_turn = mdpt;
                changed = true;
            }
            ImGui::TextDisabled(
                "Presets редактируются в JSON профиля (model_routing.roles[].agent.presets).");

            ImGui::Separator();
            ImGui::Text("Presets");
            if (ImGui::SmallButton("Add preset##rr_preset_add")) {
                core::AgentPreset pr;
                std::string base = "preset-" + std::to_string(role.agent.presets.size() + 1);
                std::string name = base;
                int n = 2;
                auto name_exists = [&](const std::string& cand) {
                    for (const auto& pp : role.agent.presets)
                        if (pp.name == cand) return true;
                    return false;
                };
                while (name_exists(name)) {
                    name = base + "-" + std::to_string(n++);
                }
                pr.name = name;
                role.agent.presets.push_back(std::move(pr));
                changed = true;
            }
            for (size_t pi = 0; pi < role.agent.presets.size();) {
                auto& pr = role.agent.presets[pi];
                ImGui::PushID(static_cast<int>(pi));
                ImGui::Separator();
                changed |= text_field("Name##rr_pn", pr.name);

                static const char* reasoning_opts[] = {"", "off", "low", "medium", "high"};
                int ridx = 0;
                for (int i = 0; i < 5; ++i) {
                    if (pr.reasoning == reasoning_opts[i]) { ridx = i; break; }
                }
                if (ImGui::Combo("Reasoning##rr_pr", &ridx, reasoning_opts, 5)) {
                    pr.reasoning = reasoning_opts[ridx];
                    changed = true;
                }

                double temp = pr.temperature;
                if (ImGui::InputDouble("Temperature##rr_pt", &temp, 0.01, 0.1, "%.3f")) {
                    if (temp < 0) temp = -1.0;
                    pr.temperature = temp;
                    changed = true;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("<= 0: не менять (дефолт модели)");
                }

                int mt = pr.max_tokens;
                if (ImGui::InputInt("Max tokens##rr_pmt", &mt)) {
                    if (mt < 0) mt = 0;
                    pr.max_tokens = mt;
                    changed = true;
                }
                int ms = pr.max_steps;
                if (ImGui::InputInt("Max steps##rr_pms", &ms)) {
                    if (ms < 0) ms = 0;
                    pr.max_steps = ms;
                    changed = true;
                }

                changed |= text_field("Tool groups##rr_ptg", pr.tool_groups);

                static const char* skills_opts[] = {"", "full", "index", "off"};
                int sidx = 0;
                for (int i = 0; i < 4; ++i) {
                    if (pr.skills_mode == skills_opts[i]) { sidx = i; break; }
                }
                if (ImGui::Combo("Skills mode##rr_psm", &sidx, skills_opts, 4)) {
                    pr.skills_mode = skills_opts[sidx];
                    changed = true;
                }

                bool ro = pr.read_only;
                if (ImGui::Checkbox("Read-only##rr_pro", &ro)) {
                    pr.read_only = ro;
                    changed = true;
                }

                if (ImGui::SmallButton("Delete preset##rr_pdel")) {
                    role.agent.presets.erase(role.agent.presets.begin() +
                                            static_cast<std::ptrdiff_t>(pi));
                    changed = true;
                    ImGui::PopID();
                    continue;
                }
                ImGui::PopID();
                ++pi;
            }

        }

        if (ImGui::SmallButton(TR("cloud.registry.delete_role"))) {
            routing_edit_.roles.erase(
                routing_edit_.roles.begin() + static_cast<std::ptrdiff_t>(i));
            ImGui::PopID();
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
        ImGui::PopID();
    }
    warn_duplicates(names, "роли");
    if (changed) settings_modified_ = true;
}

void CloudServicesDialog::render_image_route_status() {
    const core::RoutingModel* image_model = nullptr;
    std::string role_model_name;
    for (const auto& role : routing_edit_.roles) {
        if (role.name != "image") continue;
        role_model_name = role.model;
        for (const auto& model : routing_edit_.models) {
            if (model.name == role.model) {
                image_model = &model;
                break;
            }
        }
        break;
    }

    if (image_model && image_model->kind == "image") {
        ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.2f, 1.0f),
                           "Роль image: %s → %s", image_model->name.c_str(),
                           image_model->model_id.c_str());
        for (const auto& provider : routing_edit_.providers) {
            if (provider.name != image_model->provider) continue;
            const std::string endpoint =
                core::normalize_api_base_url(provider.endpoint_url);
            ImGui::TextDisabled(TR("cloud.registry.endpoint_format"),
                                endpoint.c_str());
            ImGui::SameLine();
            const std::string key = core::EnvManager::read_key(
                provider.api_key_env, settings_.get_profiles_directory());
            if (key.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f),
                                   "(ключ %s не задан)",
                                   provider.api_key_env.c_str());
            } else {
                ImGui::TextDisabled(TR("cloud.registry.key_set"),
                                    provider.api_key_env.c_str());
            }
            break;
        }
    } else if (!role_model_name.empty()) {
        ImGui::TextColored(
            ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
            "Роль image указывает на «%s», но это не image-модель.",
            role_model_name.c_str());
    } else {
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
                           "Роль image не задана: используется секция [image].");
    }

    ImGui::SameLine();
    if (ImGui::Checkbox(TR("cloud.registry.gen_enabled"),
                        &image_edit_.enabled)) {
        settings_modified_ = true;
    }
    if (!routing_edit_.enabled) {
        ImGui::TextColored(
            ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
            "Маршрутизация выключена: роль image не применяется.");
    } else {
        ImGui::TextDisabled(
            "Выберите image-модель слева и нажмите «Использовать для "
            "генерации изображений».");
    }
}

void CloudServicesDialog::render_registry_dialogs() {
    // ---------------------------------------------------------------- провайдер
    if (show_provider_popup_) {
        ImGui::OpenPopup(TR("cloud.registry.provider_combo"));
        show_provider_popup_ = false;
    }
    if (ImGui::BeginPopupModal(TR("cloud.registry.provider_combo"), nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        const bool editing =
            provider_dialog_index_ >= 0 &&
            provider_dialog_index_ <
                static_cast<int>(routing_edit_.providers.size());
        ImGui::TextUnformatted(editing ? TR("cloud.add_provider.title_edit") : TR("cloud.add_provider.title_new"));
        ImGui::TextDisabled(
            "Endpoint и API-ключ. Ключ сохраняется в profiles/.env.");
        ImGui::Separator();

        const auto& presets = get_presets();
        ImGui::Text(TR("cloud.add_provider.preset"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(320.0f);
        const char* preset_preview = TR("cloud.add_provider.preset_placeholder");
        if (provider_dialog_preset_ >= 0 &&
            provider_dialog_preset_ < static_cast<int>(presets.size())) {
            preset_preview = presets[provider_dialog_preset_].name;
        }
        if (ImGui::BeginCombo("##reg_provider_preset", preset_preview)) {
            for (int i = 0; i < static_cast<int>(presets.size()); ++i) {
                if (std::string(presets[i].name) == "Custom") continue;
                if (ImGui::Selectable(presets[i].name,
                                      provider_dialog_preset_ == i)) {
                    provider_dialog_preset_ = i;
                    std::strncpy(provider_dialog_name_, presets[i].name,
                                 sizeof(provider_dialog_name_) - 1);
                    provider_dialog_name_[sizeof(provider_dialog_name_) - 1] = '\0';
                    std::strncpy(provider_dialog_endpoint_, presets[i].endpoint,
                                 sizeof(provider_dialog_endpoint_) - 1);
                    provider_dialog_endpoint_[sizeof(provider_dialog_endpoint_) - 1] =
                        '\0';
                }
            }
            ImGui::EndCombo();
        }

        ImGui::Text(TR("cloud.add_provider.name"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##reg_provider_name", provider_dialog_name_,
                         sizeof(provider_dialog_name_));
        InputTextContextMenu();

        ImGui::Text(TR("cloud.add_provider.endpoint"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##reg_provider_endpoint", provider_dialog_endpoint_,
                         sizeof(provider_dialog_endpoint_));
        InputTextContextMenu();

        ImGui::Text(TR("cloud.add_provider.api_key"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(270.0f);
        ImGui::InputText(
            "##reg_provider_key", provider_dialog_key_,
            sizeof(provider_dialog_key_),
            provider_dialog_show_key_ ? ImGuiInputTextFlags_None
                                      : ImGuiInputTextFlags_Password);
        InputTextContextMenu();
        ImGui::SameLine();
        if (ImGui::SmallButton(provider_dialog_show_key_ ? "Скрыть"
                                                        : "Показать")) {
            provider_dialog_show_key_ = !provider_dialog_show_key_;
        }

        ImGui::Text(TR("cloud.add_provider.timeout"));
        ImGui::SameLine(140);
        ImGui::SetNextItemWidth(160.0f);
        if (ImGui::InputInt("##reg_provider_timeout",
                            &provider_dialog_timeout_ms_, 1000, 5000)) {
            if (provider_dialog_timeout_ms_ < 1000) {
                provider_dialog_timeout_ms_ = 1000;
            }
        }

        if (!provider_dialog_error_.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s",
                               provider_dialog_error_.c_str());
        }

        ImGui::Separator();
        if (ImGui::Button(TR("cloud.add_provider.btn_save"), ImVec2(120.0f, 0.0f))) {
            const std::string name = trim_copy(provider_dialog_name_);
            const std::string endpoint =
                core::normalize_provider_endpoint(provider_dialog_endpoint_);
            bool duplicate = false;
            for (int i = 0;
                 i < static_cast<int>(routing_edit_.providers.size()); ++i) {
                if (i == provider_dialog_index_) continue;
                if (routing_edit_.providers[i].name == name) duplicate = true;
            }
            if (name.empty()) {
                provider_dialog_error_ = "Введите имя провайдера.";
            } else if (endpoint.empty()) {
                provider_dialog_error_ = "Введите endpoint.";
            } else if (duplicate) {
                provider_dialog_error_ = "Провайдер с таким именем уже есть.";
            } else {
                const std::string new_env =
                    core::EnvManager::cloud_provider_api_key_name(name, endpoint);
                const std::string old_env = provider_dialog_old_key_env_;
                std::string key_to_store = provider_dialog_key_;
                if (key_to_store.empty() && !old_env.empty()) {
                    key_to_store = core::EnvManager::read_key(
                        old_env, settings_.get_profiles_directory());
                }
                if (!key_to_store.empty()) {
                    core::EnvManager::write_key(
                        new_env, key_to_store,
                        settings_.get_profiles_directory());
                }
                if (!old_env.empty() && old_env != new_env) {
                    core::EnvManager::remove_key(
                        old_env, settings_.get_profiles_directory());
                }

                core::RoutingProvider provider;
                provider.name = name;
                provider.endpoint_url = endpoint;
                provider.api_key_env = new_env;
                provider.timeout_ms = provider_dialog_timeout_ms_ > 0
                                          ? provider_dialog_timeout_ms_
                                          : 60000;
                if (editing) {
                    routing_edit_.providers[provider_dialog_index_] = provider;
                } else {
                    routing_edit_.providers.push_back(provider);
                }
                registry_provider_ = name;
                settings_modified_ = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("cloud.add_provider.btn_cancel"), ImVec2(120.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // -------------------------------------------------------- удаление провайдера
    if (show_delete_registry_provider_popup_) {
        ImGui::OpenPopup(TR("cloud.registry.delete_provider_popup"));
        show_delete_registry_provider_popup_ = false;
    }
    if (ImGui::BeginPopupModal(TR("cloud.registry.delete_provider_popup"),
                               nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const bool valid =
            delete_registry_provider_index_ >= 0 &&
            delete_registry_provider_index_ <
                static_cast<int>(routing_edit_.providers.size());
        if (valid) {
            const core::RoutingProvider provider =
                routing_edit_.providers[delete_registry_provider_index_];
            int references = 0;
            for (const auto& model : routing_edit_.models) {
                if (model.provider == provider.name) ++references;
            }
            ImGui::Text(TR("cloud.registry.delete_provider_msg"), provider.name.c_str());
            ImGui::TextDisabled("%s", provider.endpoint_url.c_str());
            if (references > 0) {
                ImGui::TextColored(
                    ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
                    "Его используют %d модел(ей): сначала удалите или "
                    "переназначьте их.",
                    references);
            }
            ImGui::Separator();
            ImGui::BeginDisabled(references > 0);
            if (ImGui::Button(TR("cloud.registry.btn_delete"), ImVec2(120.0f, 0.0f))) {
                if (registry_provider_ == provider.name) {
                    registry_provider_.clear();
                    registry_selected_ = -1;
                }
                routing_edit_.providers.erase(
                    routing_edit_.providers.begin() +
                    delete_registry_provider_index_);
                delete_registry_provider_index_ = -1;
                settings_modified_ = true;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
        } else {
            ImGui::TextDisabled("%s", TR("cloud.registry.already_deleted"));
        }
        if (ImGui::Button(TR("cloud.add_provider.btn_cancel"), ImVec2(120.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // -------------------------------------------------------------- новая модель
    if (show_add_model_popup_) {
        ImGui::OpenPopup(TR("cloud.add_model.title"));
        show_add_model_popup_ = false;
    }
    if (ImGui::BeginPopupModal(TR("cloud.add_model.title"), nullptr,
                               ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(TR("cloud.add_model.title"));
        ImGui::TextDisabled(
            "Модель принадлежит провайдеру; роли ссылаются на неё по имени.");
        ImGui::Separator();

        ImGui::RadioButton(TR("cloud.add_model.text"), &add_model_kind_, 0);
        ImGui::SameLine();
        ImGui::RadioButton(TR("cloud.add_model.image"),
                           &add_model_kind_, 1);

        ImGui::Text(TR("cloud.add_model.provider"));
        ImGui::SameLine(160);
        ImGui::SetNextItemWidth(320.0f);
        const char* provider_preview = "(не выбран)";
        if (add_model_provider_ >= 0 &&
            add_model_provider_ <
                static_cast<int>(routing_edit_.providers.size())) {
            provider_preview =
                routing_edit_.providers[add_model_provider_].name.c_str();
        }
        if (ImGui::BeginCombo("##add_model_provider", provider_preview)) {
            for (int i = 0;
                 i < static_cast<int>(routing_edit_.providers.size()); ++i) {
                const bool selected = add_model_provider_ == i;
                if (ImGui::Selectable(routing_edit_.providers[i].name.c_str(),
                                      selected)) {
                    add_model_provider_ = i;
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (routing_edit_.providers.empty()) {
            ImGui::TextColored(
                ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
                "Сначала добавьте провайдера в разделе «Провайдеры и ключи».");
        }

        ImGui::Text(TR("cloud.add_model.model_id"));
        ImGui::SameLine(160);
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##add_model_id", add_model_id_buf_,
                         sizeof(add_model_id_buf_));
        InputTextContextMenu();
        int matching_loaded = 0;
        for (const auto& id : model_list_) {
            /* Список уже загруженного провайдера, но только того вида,
             * который сейчас добавляем: image-модель не должна
             * предлагаться для текста и наоборот. */
            if (add_model_kind_ == 1 ? model_is_image(id)
                                     : is_chat_model_id(id)) {
                ++matching_loaded;
            }
        }
        if (model_list_.empty()) {
            ImGui::TextDisabled(
                "Список пуст: загрузите модели провайдера в «Подключении» "
                "или кнопкой «Загрузить список» на вкладке «Модели».");
        } else if (matching_loaded == 0) {
            ImGui::TextDisabled(
                "Среди загруженных моделей нет подходящих для вида «%s».",
                add_model_kind_ == 1 ? "изображение" : "текст");
        } else {
            ImGui::Text(TR("cloud.add_model.from_list"), matching_loaded);
            ImGui::SameLine(160);
            ImGui::SetNextItemWidth(320.0f);
            if (ImGui::BeginCombo("##add_model_id_pick",
                                  "Выберите из загруженных...")) {
                for (const auto& id : model_list_) {
                    if (add_model_kind_ == 1) {
                        if (!model_is_image(id)) continue;
                    } else if (!is_chat_model_id(id)) {
                        continue;
                    }
                    std::string label = id;
                    const auto task = model_task_map_.find(id);
                    if (task != model_task_map_.end() && !task->second.empty()) {
                        label += "  [" + task->second + "]";
                    }
                    if (ImGui::Selectable(label.c_str(), false)) {
                        std::strncpy(add_model_id_buf_, id.c_str(),
                                     sizeof(add_model_id_buf_) - 1);
                        add_model_id_buf_[sizeof(add_model_id_buf_) - 1] = '\0';
                        if (add_model_name_buf_[0] == '\0') {
                            std::strncpy(add_model_name_buf_, id.c_str(),
                                         sizeof(add_model_name_buf_) - 1);
                            add_model_name_buf_[sizeof(add_model_name_buf_) - 1] =
                                '\0';
                        }
                    }
                }
                ImGui::EndCombo();
            }
        }

        ImGui::Text(TR("cloud.add_model.logical_name"));
        ImGui::SameLine(160);
        ImGui::SetNextItemWidth(320.0f);
        ImGui::InputText("##add_model_name", add_model_name_buf_,
                         sizeof(add_model_name_buf_));
        InputTextContextMenu();
        ImGui::TextDisabled("Пусто = id модели. На имя ссылаются роли.");

        if (add_model_kind_ == 1) {
            ImGui::Separator();
            ImGui::Checkbox("Назначить ролью image##add_model_image_role",
                            &add_model_assign_image_role_);
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Роль image выбирает модель для генерации изображений.");
            }
            ImGui::Checkbox("Включить генерацию изображений##add_model_image_enable",
                            &add_model_enable_image_);
            if (!routing_edit_.enabled && add_model_assign_image_role_) {
                ImGui::TextColored(
                    ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
                    "Маршрутизация выключена: при назначении роли она "
                    "включится автоматически.");
            }
        }

        if (!add_model_error_.empty()) {
            ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.35f, 1.0f), "%s",
                               add_model_error_.c_str());
        }

        ImGui::Separator();
        if (ImGui::Button(TR("cloud.add_model.btn_add"), ImVec2(120.0f, 0.0f))) {
            const std::string id = trim_copy(add_model_id_buf_);
            if (add_model_provider_ < 0 ||
                add_model_provider_ >=
                    static_cast<int>(routing_edit_.providers.size())) {
                add_model_error_ = "Выберите провайдера.";
            } else if (id.empty()) {
                add_model_error_ = "Введите id модели.";
            } else {
                core::RoutingModel model;
                model.provider =
                    routing_edit_.providers[add_model_provider_].name;
                model.model_id = id;
                model.kind = add_model_kind_ == 1 ? "image" : "text";
                model.tools = add_model_kind_ == 0;

                std::string name = trim_copy(add_model_name_buf_);
                if (name.empty()) name = id;
                int n = 2;
                while (model_name_exists(routing_edit_, name)) {
                    name = id + "-" + std::to_string(n++);
                }
                model.name = name;
                const auto ctx = model_context_map_.find(id);
                if (ctx != model_context_map_.end()) {
                    model.context = ctx->second;
                }

                routing_edit_.models.push_back(std::move(model));
                registry_selected_ =
                    static_cast<int>(routing_edit_.models.size()) - 1;
                registry_provider_ =
                    routing_edit_.models[registry_selected_].provider;
                registry_mode_ = add_model_kind_;

                if (add_model_kind_ == 1 && add_model_assign_image_role_) {
                    const std::string& new_name =
                        routing_edit_.models[registry_selected_].name;
                    bool assigned = false;
                    for (auto& role : routing_edit_.roles) {
                        if (role.name == "image") {
                            role.model = new_name;
                            assigned = true;
                            break;
                        }
                    }
                    if (!assigned) {
                        core::RoutingRole role;
                        role.name = "image";
                        role.model = new_name;
                        routing_edit_.roles.push_back(std::move(role));
                    }
                    routing_edit_.enabled = true;
                    if (add_model_enable_image_) image_edit_.enabled = true;
                }
                settings_modified_ = true;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("cloud.add_provider.btn_cancel"), ImVec2(120.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // ------------------------------------------ проверка image-моделей
    if (show_image_check_confirm_) {
        ImGui::OpenPopup(TR("cloud.check_image.title"));
        show_image_check_confirm_ = false;
    }
    if (ImGui::BeginPopupModal("Проверка image-моделей##registry_check_image",
                               nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(
            "Будет выполнен реальный запрос генерации по каждой image-модели "
            "провайдера.");
        ImGui::TextColored(
            ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
            "Каждый запрос создаёт изображение и тарифицируется провайдером.");
        ImGui::TextDisabled(
            "Это единственный способ проверить модель целиком: endpoint, "
            "ключ и приём параметров.\nРезультат появится в списке слева.");
        ImGui::Separator();
        if (ImGui::Button("Проверить", ImVec2(120.0f, 0.0f))) {
            start_image_model_checks();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(TR("cloud.add_provider.btn_cancel"), ImVec2(120.0f, 0.0f))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace ui
} // namespace llama_gui
