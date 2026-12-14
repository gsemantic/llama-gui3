#pragma once

/*
 * model_router.h — разрешение «роль/имя модели → конкретный провайдер»
 * для маршрутизации текстовых вызовов (R1–R2).
 *
 * Реестр живёт в Settings::model_routing() (JSON-профиль). Здесь только
 * чистый разбор: по строке из request_json («fast», «strong», логическое
 * имя модели или её id) вернуть endpoint, id, ключ и параметры.
 *
 * Контракт:
 *   - requested пуст или маршрутизация выключена → found=false, error пуст.
 *     Это обычный путь сессии, а не ошибка.
 *   - запрос был, но не разрешился → error непуст. Молча подставлять
 *     модель сессии нельзя: плагин просил дешёвую, а получил дорогую
 *     (или наоборот), и это невидимо.
 *   - роль важнее логического имени: если имя совпало и с ролью, и с
 *     моделью, побеждает роль.
 */

#include "settings.h"

#include <string>

namespace llama_gui {
namespace core {

struct ModelRouteTarget {
    bool found = false;
    std::string error;
    std::string provider;
    std::string model_name;  // логическое имя из реестра
    std::string model_id;    // id у провайдера
    std::string kind;        // text | image | video | embedding | audio
    std::string endpoint_url;
    std::string api_key;
    int timeout_ms = 60000;
    int context = 0;
    int max_output = 0;
    bool tools = false;
    bool vision = false;
    bool reasoning = false;
    double price_in_per_1m = -1.0;
    double price_out_per_1m = -1.0;
    double price_per_image = -1.0;
};

ModelRouteTarget resolve_model_route(const Settings& settings,
                                     const std::string& requested);

} // namespace core
} // namespace llama_gui
