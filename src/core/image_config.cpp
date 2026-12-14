#include "../include/core/image_config.h"

namespace llama_gui {
namespace core {

ImageServiceConfig image_config_from_settings(const ImageSettings& image,
                                              const ModelRouteTarget& route,
                                              const std::string& data_dir,
                                              const std::string& fallback_api_key) {
    ImageServiceConfig config;
    config.enabled = image.enabled;
    config.provider_name = image.provider_name;
    config.endpoint_url = image.endpoint_url;
    config.model_id = image.model_id;
    config.api_key = fallback_api_key;
    config.data_dir = data_dir;
    config.output_dir = image.output_dir;
    config.timeout_ms = image.timeout_ms;
    config.price_per_image = image.price_per_image;
    config.max_cost_per_session = image.max_cost_per_session;
    config.require_known_price = image.require_known_price;

    if (!route.found) return config;

    /* Роль `image` перекрывает провайдера, endpoint, модель, ключ и цену
     * за изображение. Таймаут тоже её: у разных провайдеров он разный.
     * Каталог вывода и лимит остаются пользовательскими. */
    config.provider_name = route.provider;
    config.endpoint_url = route.endpoint_url;
    config.model_id = route.model_id;
    if (!route.api_key.empty()) config.api_key = route.api_key;
    if (route.timeout_ms > 0) config.timeout_ms = route.timeout_ms;
    if (route.price_per_image >= 0.0) config.price_per_image = route.price_per_image;
    return config;
}

} // namespace core
} // namespace llama_gui
