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
        json jr = {{"name", r.name}, {"model", r.model}};
        if (!r.agent.behavior.empty() || r.agent.read_only ||
            !r.agent.tool_groups.empty() || !r.agent.delegate_to.empty() ||
            !r.agent.escalate_to.empty()) {
            json ja;
            ja["behavior"] = r.agent.behavior;
            ja["read_only"] = r.agent.read_only;
            if (!r.agent.tool_groups.empty())
                ja["tool_groups"] = r.agent.tool_groups;
            if (!r.agent.delegate_to.empty()) {
                json arr = json::array();
                for (const auto& d : r.agent.delegate_to) arr.push_back(d);
                ja["delegate_to"] = std::move(arr);
            }
            if (!r.agent.escalate_to.empty())
                ja["escalate_to"] = r.agent.escalate_to;
            if (!r.agent.confirm.empty())
                ja["confirm"] = r.agent.confirm;
            if (r.agent.max_steps > 0) ja["max_steps"] = r.agent.max_steps;
            if (r.agent.max_depth > 0) ja["max_depth"] = r.agent.max_depth;
            if (r.agent.max_delegations_per_turn != 4)
                ja["max_delegations_per_turn"] = r.agent.max_delegations_per_turn;
            if (!r.agent.presets.empty()) {
                json presets = json::array();
                for (const auto& p : r.agent.presets) {
                    json jp;
                    jp["name"] = p.name;
                    if (!p.reasoning.empty()) jp["reasoning"] = p.reasoning;
                    if (p.temperature > 0) jp["temperature"] = p.temperature;
                    if (p.max_tokens > 0) jp["max_tokens"] = p.max_tokens;
                    if (p.max_steps > 0) jp["max_steps"] = p.max_steps;
                    if (!p.tool_groups.empty())
                        jp["tool_groups"] = p.tool_groups;
                    if (!p.skills_mode.empty())
                        jp["skills_mode"] = p.skills_mode;
                    if (p.read_only) jp["read_only"] = true;
                    presets.push_back(std::move(jp));
                }
                ja["presets"] = std::move(presets);
            }
            jr["agent"] = std::move(ja);
        }
        roles.push_back(std::move(jr));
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
            if (item.contains("agent") && item["agent"].is_object()) {
                const auto& a = item["agent"];
                r.agent.behavior = a.value("behavior", "");
                r.agent.read_only = a.value("read_only", false);
                r.agent.tool_groups = a.value("tool_groups", "");
                r.agent.confirm = a.value("confirm", "");
                r.agent.escalate_to = a.value("escalate_to", "");
                r.agent.max_steps = a.value("max_steps", 0);
                r.agent.max_depth = a.value("max_depth", 1);
                r.agent.max_delegations_per_turn =
                    a.value("max_delegations_per_turn", 4);
                if (a.contains("delegate_to") && a["delegate_to"].is_array()) {
                    for (const auto& d : a["delegate_to"])
                        r.agent.delegate_to.push_back(d.get<std::string>());
                }
                if (a.contains("presets") && a["presets"].is_array()) {
                    for (const auto& p : a["presets"]) {
                        if (!p.is_object()) continue;
                        AgentPreset preset;
                        preset.name = p.value("name", "");
                        preset.reasoning = p.value("reasoning", "");
                        preset.temperature = p.value("temperature", -1.0);
                        preset.max_tokens = p.value("max_tokens", 0);
                        preset.max_steps = p.value("max_steps", 0);
                        preset.tool_groups = p.value("tool_groups", "");
                        preset.skills_mode = p.value("skills_mode", "");
                        preset.read_only = p.value("read_only", false);
                        if (!preset.name.empty())
                            r.agent.presets.push_back(std::move(preset));
                    }
                }
            }
            if (!r.name.empty() && !r.model.empty()) {
                routing_settings_.roles.push_back(std::move(r));
            }
        }
    }
    normalize_model_routing_settings();
}

void Settings::normalize_model_routing_settings() {
    auto& r = routing_settings_;
    if (r.default_role.empty()) r.default_role = "session";

    // Убираем роли без имени/модели и дубликаты имён.
    std::vector<RoutingRole> unique_roles;
    std::vector<std::string> seen;
    for (auto& role : r.roles) {
        if (role.name.empty() || role.model.empty()) continue;
        if (std::find(seen.begin(), seen.end(), role.name) != seen.end())
            continue;
        seen.push_back(role.name);
        unique_roles.push_back(std::move(role));
    }
    r.roles = std::move(unique_roles);

    auto valid_behavior = [](const std::string& b) {
        return b.empty() || b == "orchestrator" || b == "worker" ||
               b == "reviewer" || b == "planner" || b == "auditor";
    };
    auto valid_confirm = [](const std::string& c) {
        return c.empty() || c == "always" || c == "session" || c == "auto";
    };
    auto valid_skills_mode = [](const std::string& m) {
        return m.empty() || m == "full" || m == "index" || m == "off";
    };

    std::vector<std::string> role_names;
    for (const auto& role : r.roles) role_names.push_back(role.name);

    for (auto& role : r.roles) {
        auto& a = role.agent;
        if (!valid_behavior(a.behavior)) a.behavior.clear();
        if (!valid_confirm(a.confirm)) a.confirm = "always";
        if (a.max_depth < 1) a.max_depth = 1;
        if (a.max_depth > 10) a.max_depth = 10;
        if (a.max_delegations_per_turn < 0) a.max_delegations_per_turn = 0;
        if (a.max_delegations_per_turn > 20) a.max_delegations_per_turn = 20;
        if (a.max_steps < 0) a.max_steps = 0;
        if (a.max_steps > 200) a.max_steps = 200;
        // Убираем ссылки на несуществующие роли.
        std::vector<std::string> delegates;
        for (const auto& d : a.delegate_to) {
            if (std::find(role_names.begin(), role_names.end(), d) !=
                    role_names.end() &&
                d != role.name &&
                std::find(delegates.begin(), delegates.end(), d) ==
                    delegates.end())
                delegates.push_back(d);
        }
        a.delegate_to = std::move(delegates);
        if (!a.escalate_to.empty() &&
            std::find(role_names.begin(), role_names.end(), a.escalate_to) ==
                role_names.end())
            a.escalate_to.clear();
        // Оркестратор без делегирования — обычный агент.
        if (a.behavior != "orchestrator") a.delegate_to.clear();

        // Пресеты: уникальные имена, валидные значения.
        std::vector<AgentPreset> unique_presets;
        std::vector<std::string> preset_names;
        for (auto& p : a.presets) {
            if (p.name.empty()) continue;
            if (std::find(preset_names.begin(), preset_names.end(), p.name) !=
                preset_names.end())
                continue;
            if (p.temperature < 0) p.temperature = -1.0;
            if (p.max_tokens < 0) p.max_tokens = 0;
            if (p.max_steps < 0) p.max_steps = 0;
            if (!valid_skills_mode(p.skills_mode)) p.skills_mode.clear();
            preset_names.push_back(p.name);
            unique_presets.push_back(std::move(p));
        }
        a.presets = std::move(unique_presets);
    }

    // default_role должен указывать на существующую роль/модель.
    bool default_ok = false;
    for (const auto& role : r.roles)
        if (role.name == r.default_role) { default_ok = true; break; }
    if (!default_ok) {
        for (const auto& model : r.models)
            if (model.name == r.default_role) { default_ok = true; break; }
    }
    if (!default_ok && !r.roles.empty()) r.default_role = r.roles.front().name;
}

} // namespace core
} // namespace llama_gui
