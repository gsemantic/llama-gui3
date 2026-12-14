#include "../include/core/settings.h"
#include <nlohmann/json.hpp>

namespace llama_gui {
namespace core {

using json = nlohmann::json;

void Settings::serializeModelRoutingSettings(json& j) const {
    json routing;
    routing["enabled"] = routing_settings_.enabled;
    routing["default_role"] = routing_settings_.default_role;

    json providers = json::array();
    for (const auto& p : routing_settings_.providers) {
        providers.push_back({
            {"name", p.name},
            {"endpoint_url", p.endpoint_url},
            {"api_key_env", p.api_key_env},
            {"timeout_ms", p.timeout_ms}
        });
    }
    routing["providers"] = std::move(providers);

    json models = json::array();
    for (const auto& m : routing_settings_.models) {
        models.push_back({
            {"name", m.name},
            {"provider", m.provider},
            {"model_id", m.model_id},
            {"kind", m.kind},
            {"context", m.context},
            {"max_output", m.max_output},
            {"tools", m.tools},
            {"vision", m.vision},
            {"reasoning", m.reasoning},
            {"price_in_per_1m", m.price_in_per_1m},
            {"price_out_per_1m", m.price_out_per_1m},
            {"price_per_image", m.price_per_image}
        });
    }
    routing["models"] = std::move(models);

    json roles = json::array();
    for (const auto& r : routing_settings_.roles) {
        roles.push_back({{"name", r.name}, {"model", r.model}});
    }
    routing["roles"] = std::move(roles);

    j["model_routing"] = std::move(routing);
}

void Settings::deserializeModelRoutingSettings(const json& j) {
    if (!j.contains("model_routing") || !j["model_routing"].is_object()) {
        return;
    }
    const auto& o = j["model_routing"];
    routing_settings_.enabled = o.value("enabled", false);
    routing_settings_.default_role = o.value("default_role", std::string("session"));

    routing_settings_.providers.clear();
    if (o.contains("providers") && o["providers"].is_array()) {
        for (const auto& item : o["providers"]) {
            if (!item.is_object()) continue;
            RoutingProvider p;
            p.name = item.value("name", "");
            p.endpoint_url = item.value("endpoint_url", "");
            p.api_key_env = item.value("api_key_env", "");
            p.timeout_ms = item.value("timeout_ms", 60000);
            if (!p.name.empty()) routing_settings_.providers.push_back(std::move(p));
        }
    }

    routing_settings_.models.clear();
    if (o.contains("models") && o["models"].is_array()) {
        for (const auto& item : o["models"]) {
            if (!item.is_object()) continue;
            RoutingModel m;
            m.name = item.value("name", "");
            m.provider = item.value("provider", "");
            m.model_id = item.value("model_id", "");
            m.kind = item.value("kind", std::string("text"));
            m.context = item.value("context", 0);
            m.max_output = item.value("max_output", 0);
            m.tools = item.value("tools", false);
            m.vision = item.value("vision", false);
            m.reasoning = item.value("reasoning", false);
            m.price_in_per_1m = item.value("price_in_per_1m", -1.0);
            m.price_out_per_1m = item.value("price_out_per_1m", -1.0);
            m.price_per_image = item.value("price_per_image", -1.0);
            if (!m.name.empty()) routing_settings_.models.push_back(std::move(m));
        }
    }

    routing_settings_.roles.clear();
    if (o.contains("roles") && o["roles"].is_array()) {
        for (const auto& item : o["roles"]) {
            if (!item.is_object()) continue;
            RoutingRole r;
            r.name = item.value("name", "");
            r.model = item.value("model", "");
            if (!r.name.empty() && !r.model.empty()) {
                routing_settings_.roles.push_back(std::move(r));
            }
        }
    }
}

} // namespace core
} // namespace llama_gui
