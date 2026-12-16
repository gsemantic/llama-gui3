// plugin_json_util.h — безопасная сериализация JSON на границе плагин/хост.
#pragma once

#include <nlohmann/json.hpp>

#include <string>

namespace llama_gui {
namespace plugin {

// dump() с заменой невалидного UTF-8 на U+FFFD. Текст веб-страниц, файлов и
// вывода команд может содержать произвольные байты, а исключение из dump()
// через C-ABI плагина приводит к std::terminate (наблюдалось на
// web_render: страница в cp1251/битая кодировка роняла всё приложение).
inline std::string dump_json_safe(const nlohmann::json& j) {
    return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

}  // namespace plugin
}  // namespace llama_gui
