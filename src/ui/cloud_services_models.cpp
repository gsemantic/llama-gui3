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
#include "../include/core/env_manager.h"
#include "../include/core/model_catalog.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>

namespace llama_gui {
namespace ui {

namespace {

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

    /* Вкладка следует за провайдером из «Подключения»: пользователь только
     * что выбрал SubQ и ждёт модели SubQ, а не Agnes из прошлой сессии. */
    const std::string connection_provider = provider_name_buf_;
    if (connection_provider != last_connection_provider_) {
        last_connection_provider_ = connection_provider;
        registry_provider_ = connection_provider;
        registry_selected_ = -1;
    }

    ImGui::SetNextItemWidth(260.0f);
    if (ImGui::BeginCombo("Провайдер реестра##registry_provider",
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
    ImGui::RadioButton("Текст##registry_text", &registry_mode_, 0);
    ImGui::SameLine();
    ImGui::RadioButton("Изображения##registry_image", &registry_mode_, 1);
    ImGui::SameLine();
    ImGui::TextDisabled("(настройки выбранной модели — справа)");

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

    if (ImGui::CollapsingHeader("Провайдеры и ключи##registry_providers")) {
        render_registry_providers();
    }

    ImGui::BeginChild("##registry_list", ImVec2(260.0f, 360.0f),
                      ImGuiChildFlags_Borders);
    if (ImGui::Button("+ Модель##registry_add") && !registry_provider_.empty()) {
        if (!provider_exists(routing_edit_, registry_provider_)) {
            core::RoutingProvider provider;
            provider.name = registry_provider_;
            provider.endpoint_url = endpoint_url_buf_;
            provider.api_key_env = core::EnvManager::cloud_provider_api_key_name(
                registry_provider_, endpoint_url_buf_);
            provider.timeout_ms = timeout_ms_ > 0 ? timeout_ms_ : 60000;
            routing_edit_.providers.push_back(std::move(provider));
        }
        core::RoutingModel model;
        const std::string base = registry_mode_ == 1 ? "image-" : "model-";
        int n = static_cast<int>(routing_edit_.models.size()) + 1;
        std::string name = base + std::to_string(n);
        while (model_name_exists(routing_edit_, name)) {
            name = base + std::to_string(++n);
        }
        model.name = name;
        model.provider = registry_provider_;
        model.kind = registry_mode_ == 1 ? "image" : "text";
        routing_edit_.models.push_back(std::move(model));
        registry_selected_ = static_cast<int>(routing_edit_.models.size()) - 1;
        changed = true;
    }
    ImGui::Separator();

    if (visible.empty()) {
        ImGui::TextDisabled("Нет настроенных моделей этого вида");
    }
    for (int idx : visible) {
        const auto& model = routing_edit_.models[idx];
        ImGui::PushID(idx);
        const std::string label = model.name + "##registry_entry";
        if (ImGui::Selectable(label.c_str(), registry_selected_ == idx)) {
            registry_selected_ = idx;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s / %s", model.provider.c_str(),
                              model.model_id.c_str());
        }
        ImGui::PopID();
    }

    /* Модели, загруженные из провайдера, но ещё не заведённые в реестр.
     * Показываются только когда реестр смотрит на ТО ЖЕ подключение, чей
     * список загружен: иначе чужая модель выдавалась бы за эту. */
    if (models_loaded_ && registry_provider_ == connection_provider) {
        auto& catalog = core::ModelCatalog::instance();
        catalog.ensure_loaded();
        for (const auto& id : model_list_) {
            if (registry_has_model_id(routing_edit_, registry_provider_, id)) {
                continue;
            }
            const auto info = catalog.lookup(endpoint_url_buf_, id);
            const bool is_image = core::looks_like_image_model(id) ||
                                  (info.found && info.image_output);
            if ((registry_mode_ == 1) != is_image) continue;
            if (registry_mode_ == 0 && !is_chat_model_id(id)) continue;

            ImGui::PushID(("fetched_" + id).c_str());
            const std::string label = id + "  (из провайдера)##fetched";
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
        ImGui::CollapsingHeader("Сервис изображений##registry_image_service",
                                ImGuiTreeNodeFlags_DefaultOpen)) {
        render_image_service_settings();
    }

    if (ImGui::CollapsingHeader("Роли##registry_roles")) {
        render_registry_roles();
    }

    if (changed) settings_modified_ = true;
}

void CloudServicesDialog::render_registry_providers() {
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
    if (ImGui::Button("+ Провайдер##registry_add_provider")) {
        core::RoutingProvider provider;
        provider.name =
            "Provider " + std::to_string(routing_edit_.providers.size() + 1);
        routing_edit_.providers.push_back(std::move(provider));
        changed = true;
    }

    std::vector<std::string> names;
    for (std::size_t i = 0; i < routing_edit_.providers.size(); ++i) {
        auto& provider = routing_edit_.providers[i];
        names.push_back(provider.name);
        ImGui::PushID("registry_providers");
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();

        int references = 0;
        for (const auto& model : routing_edit_.models) {
            if (model.provider == provider.name) ++references;
        }

        /* Кнопка сверху и рядом с именем: внизу длинной карточки её не
         * видно, а удаление провайдера с моделями оставляло бы висячие
         * ссылки. */
        ImGui::Text("Провайдер %d", static_cast<int>(i) + 1);
        ImGui::SameLine();
        ImGui::BeginDisabled(references > 0);
        if (ImGui::SmallButton("Удалить##rp_delete")) {
            if (registry_provider_ == provider.name) registry_provider_ = "";
            routing_edit_.providers.erase(
                routing_edit_.providers.begin() + static_cast<std::ptrdiff_t>(i));
            ImGui::EndDisabled();
            ImGui::PopID();
            ImGui::PopID();
            break;
        }
        ImGui::EndDisabled();
        if (references > 0 &&
            ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(
                "Провайдера используют %d модел(ей): сначала удалите или "
                "переназначьте их",
                references);
        }

        changed |= text_field("Имя##rp_name", provider.name);
        changed |= text_field("Endpoint##rp_url", provider.endpoint_url);
        changed |= text_field("Ключ: env-переменная##rp_key",
                              provider.api_key_env);
        if (ImGui::InputInt("Таймаут, мс##rp_timeout", &provider.timeout_ms)) {
            if (provider.timeout_ms < 1000) provider.timeout_ms = 1000;
            changed = true;
        }
        ImGui::PopID();
        ImGui::PopID();
    }
    warn_duplicates(names, "провайдера");
    if (changed) settings_modified_ = true;
}

void CloudServicesDialog::render_registry_model_details() {
    if (registry_selected_ < 0 ||
        registry_selected_ >= static_cast<int>(routing_edit_.models.size())) {
        ImGui::TextDisabled("Выберите модель слева");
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

    if (ImGui::BeginCombo("Провайдер##rm_provider",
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
        if (ImGui::InputDouble("Цена за изображение##rm_price_image",
                               &model.price_per_image, 0.01, 0.1, "%.4f")) {
            if (model.price_per_image < -1.0) model.price_per_image = -1.0;
            changed = true;
        }
        ImGui::TextDisabled(
            "-1 = из models.dev / секции [image], 0 = явно бесплатно");
    } else {
        if (ImGui::InputInt("Контекст##rm_context", &model.context)) changed = true;
        if (ImGui::InputInt("Максимум вывода##rm_max_output",
                            &model.max_output)) {
            changed = true;
        }
        changed |= ImGui::Checkbox("Tools##rm_tools", &model.tools);
        ImGui::SameLine();
        changed |= ImGui::Checkbox("Vision##rm_vision", &model.vision);
        ImGui::SameLine();
        changed |= ImGui::Checkbox("Reasoning##rm_reasoning", &model.reasoning);

        if (ImGui::InputDouble("Цена входа / 1M##rm_price_in",
                               &model.price_in_per_1m, 0.01, 0.1, "%.4f")) {
            if (model.price_in_per_1m < -1.0) model.price_in_per_1m = -1.0;
            changed = true;
        }
        if (ImGui::InputDouble("Цена выхода / 1M##rm_price_out",
                               &model.price_out_per_1m, 0.01, 0.1, "%.4f")) {
            if (model.price_out_per_1m < -1.0) model.price_out_per_1m = -1.0;
            changed = true;
        }
        ImGui::TextDisabled("-1 = из models.dev, 0 = явно бесплатно");
    }

    ImGui::SeparatorText("Роли, использующие модель");
    bool any_role = false;
    for (const auto& role : routing_edit_.roles) {
        if (role.model != model.name) continue;
        any_role = true;
        ImGui::BulletText("%s", role.name.c_str());
    }
    if (!any_role) ImGui::TextDisabled("Нет ролей");

    ImGui::Separator();
    if (ImGui::Button("Удалить модель##rm_delete")) {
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
    changed |= ImGui::Checkbox("Включить генерацию##img_enabled",
                               &image_edit_.enabled);
    changed |= text_field("Каталог вывода##img_out", image_edit_.output_dir);
    ImGui::SameLine();
    if (ImGui::Button("...##img_browse") && directory_browse_callback_) {
        directory_browse_callback_([this](const std::string& path) {
            if (path.empty()) return;
            image_edit_.output_dir = path;
            settings_modified_ = true;
        });
    }
    if (image_edit_.output_dir.empty()) {
        ImGui::TextDisabled("Пусто: <каталог данных>/images");
    }
    if (ImGui::InputInt("Таймаут, мс##img_timeout", &image_edit_.timeout_ms)) {
        if (image_edit_.timeout_ms < 1000) image_edit_.timeout_ms = 1000;
        changed = true;
    }
    if (ImGui::InputDouble("Цена по умолчанию##img_price",
                           &image_edit_.price_per_image, 0.01, 0.1, "%.4f")) {
        if (image_edit_.price_per_image < -1.0) {
            image_edit_.price_per_image = -1.0;
        }
        changed = true;
    }
    if (ImGui::InputDouble("Лимит за сессию##img_budget",
                           &image_edit_.max_cost_per_session, 0.01, 0.1,
                           "%.2f")) {
        if (image_edit_.max_cost_per_session < 0.0) {
            image_edit_.max_cost_per_session = 0.0;
        }
        changed = true;
    }
    changed |= ImGui::Checkbox("Запрещать при неизвестной цене##img_req",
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
    if (ImGui::Button("+ Роль##registry_add_role")) {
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

    std::vector<std::string> names;
    for (std::size_t i = 0; i < routing_edit_.roles.size(); ++i) {
        auto& role = routing_edit_.roles[i];
        names.push_back(role.name);
        ImGui::PushID("registry_roles");
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();
        changed |= text_field("Имя##rr_name", role.name);

        if (ImGui::BeginCombo("Модель##rr_model",
                              role.model.empty() ? "(не выбрана)"
                                                 : role.model.c_str())) {
            for (const auto& model : routing_edit_.models) {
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
        }

        if (ImGui::SmallButton("Удалить##rr_delete")) {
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

} // namespace ui
} // namespace llama_gui
