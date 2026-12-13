#pragma once

/*
 * chat_image_message.h — формат сообщения чата со сгенерированным
 * изображением.
 *
 * Реплика хранится обычным core::Message с ролью "agent-image", а её
 * content — этот JSON {"path":"...","caption":"..."}. Так сделано нарочно:
 * у Message уже есть role и content, которые переживают сохранение и
 * загрузку диалога, а добавление нового поля потребовало бы правки
 * рукописного JSON-парсера истории. Роль agent-image, как и соседние
 * agent-status/agent-tool/agent-error, несёт смысл реплики.
 *
 * В историю для модели такие сообщения не попадают: это артефакт для
 * человека, а не ход диалога.
 */

#include <nlohmann/json.hpp>

#include <string>

namespace llama_gui {
namespace ui {
namespace chat_image_message {

inline std::string encode(const std::string& path, const std::string& caption) {
    nlohmann::json j;
    j["path"] = path;
    j["caption"] = caption;
    return j.dump();
}

/* false — строка не наша или битая; path/caption тогда не трогаются. */
inline bool decode(const std::string& content, std::string& path,
                   std::string& caption) {
    const nlohmann::json j = nlohmann::json::parse(content, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    if (!j.contains("path") || !j["path"].is_string()) return false;
    const std::string parsed_path = j["path"].get<std::string>();
    if (parsed_path.empty()) return false;
    path = parsed_path;
    caption = j.value("caption", std::string());
    return true;
}

} // namespace chat_image_message
} // namespace ui
} // namespace llama_gui
