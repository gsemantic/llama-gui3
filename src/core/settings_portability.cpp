#include "../include/core/settings_portability.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>

namespace llama_gui {
namespace core {

namespace {

using json = nlohmann::json;

/* Машинные поля: они принадлежат конкретному компьютеру и при переносе
 * должны взяться заново (экран определяется при старте, модель у каждого
 * своя, метрики — runtime). Оставляем в профиле только то, что описывает
 * предпочтения и поведение. */
void strip_machine_fields(json& j) {
    if (!j.is_object()) return;

    if (j.contains("display") && j["display"].is_object()) {
        for (const char* key : {"width", "height", "window_maximized",
                                "window_x", "window_y", "screen_width",
                                "screen_height", "dpi_scale", "auto_resize",
                                "center_window", "margin"}) {
            j["display"].erase(key);
        }
    }

    /* Путь к локальной модели не переносится: сами модели огромны и у
     * каждого свои. */
    if (j.contains("model_loading") && j["model_loading"].is_object()) {
        j["model_loading"].erase("model_path");
    }

    if (j.contains("custom") && j["custom"].is_object()) {
        j["custom"].erase("model_path");
        /* Корень проекта у другой машины другой. */
        j["custom"].erase("tim_coder.project_root");
    }

    /* Runtime-статистика не настройка. */
    j.erase("model_performance");

    if (j.contains("image") && j["image"].is_object()) {
        /* Каталог вывода выбирается на месте. */
        j["image"]["output_dir"] = "";
    }
}

/* Секретные поля внутри JSON настроек (или профиля). */
void strip_secret_fields(json& j) {
    if (j.contains("server") && j["server"].is_object()) {
        j["server"]["auth_token"] = "";
    }
    // Legacy: ключ openrouter мог остаться в старых профилях
    if (j.contains("openrouter") && j["openrouter"].is_object()) {
        j["openrouter"].erase("api_key");
    }
    // Ключи доступа встроенного llama-server
    if (j.contains("server_runtime") && j["server_runtime"].is_object()) {
        j["server_runtime"]["api_keys"] = json::array();
    }
}

/* Секреты в custom-настройках: плагины хранят пароли обычными строками
 * (wp_coder.deploy_pass, app_password...). Без этого «экспорт без секретов»
 * выносил бы их в файл. */
void strip_custom_secrets(json& j) {
    if (!j.contains("custom") || !j["custom"].is_object()) return;
    auto& custom = j["custom"];
    for (auto it = custom.begin(); it != custom.end();) {
        std::string key = it.key();
        std::transform(key.begin(), key.end(), key.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        const bool secret = key.find("password") != std::string::npos ||
                            key.find("secret") != std::string::npos ||
                            key.find("token") != std::string::npos ||
                            key.find("api_key") != std::string::npos ||
                            key.find("pass") != std::string::npos;
        if (secret) {
            it = custom.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace

std::string portable_profile_json(const std::string& profile_json,
                                  bool include_secrets) {
    json j;
    try {
        j = json::parse(profile_json);
    } catch (const std::exception&) {
        return profile_json;
    }

    strip_machine_fields(j);
    if (!include_secrets) {
        strip_secret_fields(j);
        strip_custom_secrets(j);
    }
    return j.dump();
}

} // namespace core
} // namespace llama_gui
