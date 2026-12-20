#pragma once

#include <set>
#include <string>

namespace llama_gui {
namespace core {

/**
 * @brief Набор опций, которые реально понимает бинарник llama-server.
 *
 * Версия llama-server живёт отдельно от GUI, поэтому флаги нельзя
 * передавать вслепую: неизвестный флаг заставляет сервер завершиться.
 * Набор определяется по выводу `llama-server --help`; если помощь
 * недоступна, поддерживается всё (прежнее поведение).
 */
class ServerCapabilities {
public:
    /// Поддерживается ли длинная опция (например, "--n-cpu-moe").
    bool supports(const std::string& flag) const;

    /// Принимает ли -fa значение on|off|auto (новые сборки) или это флаг.
    bool flash_attn_takes_value() const;

    /// Разбор вывода `llama-server --help`.
    static ServerCapabilities parse_help(const std::string& help_text);

    /// Ничего не знаем: поддерживать всё (деградация, а не падение).
    static ServerCapabilities all();

    const std::set<std::string>& flags() const { return flags_; }

private:
    std::set<std::string> flags_;
    bool flash_attn_takes_value_ = false;
};

} // namespace core
} // namespace llama_gui
