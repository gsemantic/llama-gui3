// tools.h — базовый набор инструментов tim_coder (по образцу opencode).
//
// Никаких доменов: только файлы, оболочка и поиск. Все пути считаются
// относительно корня проекта (root).
#pragma once

#include "json.h"

#include <string>
#include <vector>

namespace tim {

struct ToolSpec {
    std::string name;
    std::string description;
    std::string parameters_json;  // JSON Schema (объект)
};

struct ToolResult {
    std::string text;
    bool is_error = false;
};

// Спецификации для отправки провайдеру (OpenAI-формат, массив tools).
std::vector<ToolSpec> tool_specs();
std::string build_tools_json();

// Выполнить инструмент. name — имя функции, args — разобранные аргументы.
ToolResult execute_tool(const std::string& name, const Json& args,
                        const std::string& root);

} // namespace tim