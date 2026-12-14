#pragma once

/*
 * image_config.h — сборка ImageServiceConfig из двух источников: legacy
 * секции [image] и роли `image` единого реестра моделей.
 *
 * Вынесено из plugin_manager, потому что приоритет источников — правило,
 * а не деталь проводки: роль важнее [image] по провайдеру/модели/цене, но
 * каталог вывода, лимит стоимости и мастер-выключатель остаются у [image]
 * (это пользовательские настройки, а не свойство модели).
 */

#include "image_service.h"
#include "model_router.h"
#include "settings.h"

#include <string>

namespace llama_gui {
namespace core {

/* fallback_api_key — ключ из [image].api_key_env; используется, если у
 * провайдера роли не задана своя env-переменная. */
ImageServiceConfig image_config_from_settings(const ImageSettings& image,
                                              const ModelRouteTarget& route,
                                              const std::string& data_dir,
                                              const std::string& fallback_api_key);

} // namespace core
} // namespace llama_gui
