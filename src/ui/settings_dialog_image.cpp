#include "../include/ui/settings_dialog.h"
#include "../include/ui/input_text_context_menu.h"
#include "../include/core/env_manager.h"
#include "../external/imgui/imgui.h"

#include <cstring>
#include <string>

namespace llama_gui {
namespace ui {

/*
 * Секция [image] в быстрых настройках (вкладка Server рядом с облачным
 * провайдером). Здесь только редактирование Settings::ImageSettings:
 * решение «можно ли звать провайдера» принимает ImageService, а не UI.
 */
void SettingsDialog::render_image_settings() {
    auto& image = settings_.image();
    bool changed = false;
    char buf[512];

    ImGui::Text("Генерация изображений");
    ImGui::SameLine();
    HelpMarker(
        "Возможность хоста: плагины зовут её через image_generate_*.\n"
        "Ключ API хранится в profiles/.env под именем переменной ниже.\n"
        "Пустой каталог вывода = <каталог данных приложения>/images.");

    ImGui::Separator();

    changed |= ImGui::Checkbox("Включить генерацию изображений##image_enabled",
                               &image.enabled);

    const auto text_field = [&](const char* label, std::string& value) {
        std::strncpy(buf, value.c_str(), sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        if (ImGui::InputText(label, buf, sizeof(buf))) {
            value = buf;
            changed = true;
        }
        InputTextContextMenu();
    };

    text_field("Провайдер##image_provider", image.provider_name);
    text_field("Endpoint (база API)##image_endpoint", image.endpoint_url);
    text_field("Модель##image_model", image.model_id);
    ImGui::SameLine();
    HelpMarker("У Agnes: agnes-image-2.0-flash — бесплатная (с ограничениями), "
               "agnes-image-2.5-flash и старше — по цене провайдера.");
    text_field("Переменная окружения с ключом##image_key_env", image.api_key_env);

    const std::string key =
        core::EnvManager::read_key(image.api_key_env,
                                   settings_.get_profiles_directory());
    if (key.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.0f, 1.0f),
                           "%s: ключ не найден в .env",
                           image.api_key_env.c_str());
    } else {
        ImGui::TextColored(ImVec4(0.0f, 0.8f, 0.0f, 1.0f),
                           "%s: ключ найден", image.api_key_env.c_str());
    }

    text_field("Каталог вывода##image_output_dir", image.output_dir);
    ImGui::SameLine();
    if (ImGui::Button("...##image_output_browse")) {
        if (directory_browse_callback_) {
            directory_browse_callback_([this](const std::string& path) {
                if (path.empty()) return;
                settings_.image().output_dir = path;
                settings_modified_ = true;
            });
        }
    }
    if (image.output_dir.empty()) {
        ImGui::TextDisabled("Пусто: <каталог данных>/images");
    }

    if (ImGui::InputInt("Таймаут, мс##image_timeout", &image.timeout_ms)) {
        if (image.timeout_ms < 1000) image.timeout_ms = 1000;
        changed = true;
    }

    if (ImGui::InputDouble("Цена за изображение, USD (-1 = из каталога)##image_price",
                           &image.price_per_image, 0.001, 0.01, "%.4f")) {
        if (image.price_per_image < -1.0) image.price_per_image = -1.0;
        changed = true;
    }
    ImGui::SameLine();
    HelpMarker("models.dev хранит только токенные цены; отдельной цены за "
               "изображение у image-моделей может не быть. При -1 и отсутствии "
               "цены в каталоге стоимость честно показывается как unknown.");

    if (ImGui::InputDouble("Лимит за сессию, USD (0 = без лимита)##image_budget",
                           &image.max_cost_per_session, 0.01, 0.1, "%.2f")) {
        if (image.max_cost_per_session < 0.0) image.max_cost_per_session = 0.0;
        changed = true;
    }

    changed |= ImGui::Checkbox(
        "Запрещать вызов при неизвестной цене##image_require_price",
        &image.require_known_price);

    if (changed) settings_modified_ = true;
    ImGui::Separator();
}

} // namespace ui
} // namespace llama_gui
