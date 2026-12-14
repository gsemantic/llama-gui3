#include "../include/core/model_router.h"

#include "../include/core/env_manager.h"

namespace llama_gui {
namespace core {

ModelRouteTarget resolve_model_route(const Settings& settings,
                                     const std::string& requested) {
    ModelRouteTarget out;
    if (requested.empty()) return out;

    const ModelRoutingSettings& routing = settings.model_routing();
    if (!routing.enabled) return out;

    /* 1. Роль. */
    std::string model_name = requested;
    for (const auto& role : routing.roles) {
        if (role.name == requested) {
            model_name = role.model;
            break;
        }
    }

    /* 2. Логическое имя модели, затем литеральный id (на случай, если
     * плагин знает id провайдера, но не имя в реестре). */
    const RoutingModel* model = nullptr;
    for (const auto& m : routing.models) {
        if (m.name == model_name) {
            model = &m;
            break;
        }
    }
    if (!model) {
        for (const auto& m : routing.models) {
            if (m.model_id == requested) {
                model = &m;
                break;
            }
        }
    }
    if (!model) {
        out.error = "unknown model or role: " + requested;
        return out;
    }

    const RoutingProvider* provider = nullptr;
    for (const auto& p : routing.providers) {
        if (p.name == model->provider) {
            provider = &p;
            break;
        }
    }
    if (!provider) {
        out.error = "model '" + model->name + "' references unknown provider '" +
                    model->provider + "'";
        return out;
    }
    if (provider->endpoint_url.empty()) {
        out.error = "provider '" + provider->name + "' has no endpoint";
        return out;
    }

    out.found = true;
    out.provider = provider->name;
    out.model_name = model->name;
    out.model_id = model->model_id;
    out.kind = model->kind;
    out.endpoint_url = provider->endpoint_url;
    out.timeout_ms = provider->timeout_ms;
    out.context = model->context;
    out.max_output = model->max_output;
    out.tools = model->tools;
    out.vision = model->vision;
    out.reasoning = model->reasoning;
    out.price_in_per_1m = model->price_in_per_1m;
    out.price_out_per_1m = model->price_out_per_1m;
    out.price_per_image = model->price_per_image;
    if (!provider->api_key_env.empty()) {
        out.api_key = EnvManager::read_key(provider->api_key_env,
                                           settings.get_profiles_directory());
    }
    return out;
}

} // namespace core
} // namespace llama_gui
