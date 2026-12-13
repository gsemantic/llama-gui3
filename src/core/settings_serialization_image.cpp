#include "../include/core/settings.h"
#include <nlohmann/json.hpp>

namespace llama_gui {
namespace core {

using json = nlohmann::json;

void Settings::serializeImageSettings(json& j) const {
    j["image"] = {
        {"enabled", image_settings_.enabled},
        {"provider_name", image_settings_.provider_name},
        {"endpoint_url", image_settings_.endpoint_url},
        {"model_id", image_settings_.model_id},
        {"api_key_env", image_settings_.api_key_env},
        {"output_dir", image_settings_.output_dir},
        {"timeout_ms", image_settings_.timeout_ms},
        {"price_per_image", image_settings_.price_per_image},
        {"max_cost_per_session", image_settings_.max_cost_per_session},
        {"require_known_price", image_settings_.require_known_price}
    };
}

void Settings::deserializeImageSettings(const json& j) {
    if (!j.contains("image") || !j["image"].is_object()) {
        return;
    }
    const auto& o = j["image"];
    image_settings_.enabled = o.value("enabled", false);
    image_settings_.provider_name = o.value("provider_name", std::string("Agnes AI"));
    image_settings_.endpoint_url = o.value("endpoint_url", std::string("https://apihub.agnes-ai.com/v1"));
    image_settings_.model_id = o.value("model_id", std::string("agnes-image-2.5-flash"));
    image_settings_.api_key_env = o.value("api_key_env", std::string("CUSTOM_CLOUD_API_KEY_AGNES"));
    image_settings_.output_dir = o.value("output_dir", std::string());
    image_settings_.timeout_ms = o.value("timeout_ms", 180000);
    image_settings_.price_per_image = o.value("price_per_image", -1.0);
    image_settings_.max_cost_per_session = o.value("max_cost_per_session", 0.0);
    image_settings_.require_known_price = o.value("require_known_price", false);
}

} // namespace core
} // namespace llama_gui
