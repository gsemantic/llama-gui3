#include "../../include/core/server_capabilities.h"

#include <cctype>

namespace llama_gui {
namespace core {

namespace {

bool is_flag_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-';
}

} // namespace

bool ServerCapabilities::supports(const std::string& flag) const {
    // Пустой набор = помощь недоступна: не отнимаем у пользователя
    // настройки, которые, возможно, поддерживаются.
    if (flags_.empty()) {
        return true;
    }
    return flags_.count(flag) > 0;
}

bool ServerCapabilities::flash_attn_takes_value() const {
    if (flags_.empty()) {
        return true; // неизвестно: сохраняем текущий формат -fa on|off
    }
    return flash_attn_takes_value_;
}

ServerCapabilities ServerCapabilities::parse_help(const std::string& help_text) {
    ServerCapabilities caps;

    size_t pos = 0;
    while ((pos = help_text.find("--", pos)) != std::string::npos) {
        size_t end = pos + 2;
        while (end < help_text.size() && is_flag_char(help_text[end])) {
            ++end;
        }
        if (end > pos + 2) {
            caps.flags_.insert(help_text.substr(pos, end - pos));
        }
        pos = end > pos ? end : pos + 2;
    }

    // -fa значение имеет, если в его строке помощи перечислены on и off.
    const size_t fa = help_text.find("--flash-attn");
    if (fa == std::string::npos) {
        caps.flash_attn_takes_value_ = true; // строки нет: набор и так пуст
        return caps;
    }
    const size_t line_end = help_text.find('\n', fa);
    const std::string line = help_text.substr(
        fa, line_end == std::string::npos ? std::string::npos : line_end - fa);
    caps.flash_attn_takes_value_ =
        line.find("on") != std::string::npos && line.find("off") != std::string::npos;

    return caps;
}

ServerCapabilities ServerCapabilities::all() {
    ServerCapabilities caps;
    caps.flash_attn_takes_value_ = true;
    return caps;
}

} // namespace core
} // namespace llama_gui
