#include "../include/ui/settings_dialog.h"
#include "../include/ui/input_text_context_menu.h"
#include "../external/imgui/imgui.h"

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

bool model_exists(const core::ModelRoutingSettings& routing,
                  const std::string& name) {
    for (const auto& m : routing.models) {
        if (m.name == name) return true;
    }
    return false;
}

/* Одно предупреждение на вид сущности: список дубликатов целиком был бы
 * шумом, а молчание оставило бы «почему роль ушла не туда» без ответа. */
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

/*
 * Минимальный редактор реестра model_routing. Списки маленькие, поэтому
 * каждая запись рисуется полями подряд, а не отдельным окном. Удаление
 * прерывает проход: индексы после erase сдвигаются.
 */
void SettingsDialog::render_routing_settings() {
    auto& routing = settings_.model_routing();
    bool changed = false;
    char buf[512];

    ImGui::Text("Маршрутизация моделей");
    ImGui::SameLine();
    HelpMarker(
        "Плагин просит роль (fast, strong...) в request_json, а хост выбирает\n"
        "провайдера и модель по этому реестру. Ключи API хранятся в profiles/.env\n"
        "под именем переменной, указанным у провайдера.");

    ImGui::Separator();

    changed |= ImGui::Checkbox("Включить маршрутизацию##routing_enabled",
                               &routing.enabled);
    if (!routing.enabled) {
        ImGui::TextDisabled(
            "Выключено: поле Model role в плагинах игнорируется, работает "
            "модель сессии.");
    }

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

    // --- Провайдеры ---------------------------------------------------
    ImGui::SeparatorText("Провайдеры");
    if (ImGui::Button("+ Провайдер##add_provider")) {
        core::RoutingProvider provider;
        provider.name = "Provider " + std::to_string(routing.providers.size() + 1);
        routing.providers.push_back(std::move(provider));
        changed = true;
    }

    std::vector<std::string> provider_names;
    for (std::size_t i = 0; i < routing.providers.size(); ++i) {
        auto& provider = routing.providers[i];
        provider_names.push_back(provider.name);
        ImGui::PushID("providers");
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();
        changed |= text_field("Имя##p_name", provider.name);
        changed |= text_field("Endpoint##p_url", provider.endpoint_url);
        changed |= text_field("Ключ: имя env-переменной##p_key",
                              provider.api_key_env);
        if (ImGui::InputInt("Таймаут, мс##p_timeout", &provider.timeout_ms)) {
            if (provider.timeout_ms < 1000) provider.timeout_ms = 1000;
            changed = true;
        }
        if (ImGui::SmallButton("Удалить##p_delete")) {
            routing.providers.erase(routing.providers.begin() +
                                    static_cast<std::ptrdiff_t>(i));
            ImGui::PopID();
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
        ImGui::PopID();
    }
    warn_duplicates(provider_names, "провайдера");

    // --- Модели -------------------------------------------------------
    ImGui::SeparatorText("Модели");
    if (ImGui::Button("+ Модель##add_model")) {
        core::RoutingModel model;
        model.name = "model-" + std::to_string(routing.models.size() + 1);
        if (!routing.providers.empty()) model.provider = routing.providers[0].name;
        routing.models.push_back(std::move(model));
        changed = true;
    }

    std::vector<std::string> model_names;
    for (std::size_t i = 0; i < routing.models.size(); ++i) {
        auto& model = routing.models[i];
        model_names.push_back(model.name);
        ImGui::PushID("models");
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();
        changed |= text_field("Имя##m_name", model.name);
        changed |= text_field("Id у провайдера##m_id", model.model_id);

        if (ImGui::BeginCombo("Провайдер##m_provider",
                              model.provider.empty() ? "(не выбран)"
                                                     : model.provider.c_str())) {
            for (const auto& provider : routing.providers) {
                const bool selected = provider.name == model.provider;
                if (ImGui::Selectable(provider.name.c_str(), selected)) {
                    model.provider = provider.name;
                    changed = true;
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (!model.provider.empty() && !provider_exists(routing, model.provider)) {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f),
                               "Провайдер не найден: %s", model.provider.c_str());
        }

        static const char* const kKinds[] = {"text", "image", "video",
                                             "embedding", "audio"};
        int kind_index = 0;
        for (int k = 0; k < IM_ARRAYSIZE(kKinds); ++k) {
            if (model.kind == kKinds[k]) {
                kind_index = k;
                break;
            }
        }
        if (ImGui::Combo("Вид##m_kind", &kind_index, kKinds,
                         IM_ARRAYSIZE(kKinds))) {
            model.kind = kKinds[kind_index];
            changed = true;
        }

        if (ImGui::InputInt("Контекст##m_context", &model.context)) changed = true;
        if (ImGui::InputInt("Максимум вывода##m_max_output", &model.max_output)) {
            changed = true;
        }
        changed |= ImGui::Checkbox("Tools##m_tools", &model.tools);
        ImGui::SameLine();
        changed |= ImGui::Checkbox("Vision##m_vision", &model.vision);
        ImGui::SameLine();
        changed |= ImGui::Checkbox("Reasoning##m_reasoning", &model.reasoning);

        if (ImGui::InputDouble("Цена входа / 1M##m_price_in",
                               &model.price_in_per_1m, 0.01, 0.1, "%.4f")) {
            if (model.price_in_per_1m < -1.0) model.price_in_per_1m = -1.0;
            changed = true;
        }
        if (ImGui::InputDouble("Цена выхода / 1M##m_price_out",
                               &model.price_out_per_1m, 0.01, 0.1, "%.4f")) {
            if (model.price_out_per_1m < -1.0) model.price_out_per_1m = -1.0;
            changed = true;
        }
        if (ImGui::InputDouble("Цена за изображение##m_price_image",
                               &model.price_per_image, 0.01, 0.1, "%.4f")) {
            if (model.price_per_image < -1.0) model.price_per_image = -1.0;
            changed = true;
        }
        ImGui::TextDisabled(
            "-1 = взять из models.dev (если там есть), 0 = явно бесплатно");

        if (ImGui::SmallButton("Удалить##m_delete")) {
            routing.models.erase(routing.models.begin() +
                                 static_cast<std::ptrdiff_t>(i));
            ImGui::PopID();
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
        ImGui::PopID();
    }
    warn_duplicates(model_names, "модели");

    // --- Роли ---------------------------------------------------------
    ImGui::SeparatorText("Роли");
    if (ImGui::Button("+ Роль##add_role")) {
        core::RoutingRole role;
        role.name = "role-" + std::to_string(routing.roles.size() + 1);
        if (!routing.models.empty()) role.model = routing.models[0].name;
        routing.roles.push_back(std::move(role));
        changed = true;
    }

    std::vector<std::string> role_names;
    for (std::size_t i = 0; i < routing.roles.size(); ++i) {
        auto& role = routing.roles[i];
        role_names.push_back(role.name);
        ImGui::PushID("roles");
        ImGui::PushID(static_cast<int>(i));
        ImGui::Separator();
        changed |= text_field("Имя##r_name", role.name);

        if (ImGui::BeginCombo("Модель##r_model",
                              role.model.empty() ? "(не выбрана)"
                                                 : role.model.c_str())) {
            for (const auto& model : routing.models) {
                const bool selected = model.name == role.model;
                if (ImGui::Selectable(model.name.c_str(), selected)) {
                    role.model = model.name;
                    changed = true;
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        if (!role.model.empty() && !model_exists(routing, role.model)) {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.0f, 1.0f),
                               "Модель не найдена: %s", role.model.c_str());
        }

        if (ImGui::SmallButton("Удалить##r_delete")) {
            routing.roles.erase(routing.roles.begin() +
                                static_cast<std::ptrdiff_t>(i));
            ImGui::PopID();
            ImGui::PopID();
            break;
        }
        ImGui::PopID();
        ImGui::PopID();
    }
    warn_duplicates(role_names, "роли");

    if (changed) settings_modified_ = true;
    ImGui::Separator();
}

} // namespace ui
} // namespace llama_gui
