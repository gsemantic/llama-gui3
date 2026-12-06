#pragma once
/*
 * tools.h — реестр инструментов агента.
 *
 * Инструмент = имя + описание + JSON-схема параметров + обработчик. Реестр
 * умеет отдавать список в OpenAI-формате (массив tools для request_json) и
 * находить инструмент по имени.
 */
#include "core/json.h"

#include <functional>
#include <string>
#include <vector>

namespace coder {

struct ToolDef {
    std::string name;
    std::string description;
    Json parameters; // объект-схема (JSON Schema)
    /* Обработчик получает разобранные аргументы, возвращает текст результата
     * (он уйдёт модели как role="tool"). */
    std::function<std::string(const Json&)> handler;
};

class Tools {
public:
    static Tools& instance();

    void register_tool(ToolDef def);
    const ToolDef* find(const std::string& name) const;
    std::vector<std::string> names() const;

    /* Массив tools в OpenAI-формате: [{"type":"function","function":{...}}]. */
    std::string specs_json() const;

private:
    std::vector<ToolDef> tools_;
};

/* Базовый набор: read_file, write_file, edit_file, list_dir, glob, grep, bash. */
void register_builtin_tools();

/* Корень проекта (для относительных путей). Ставится при инициализации. */
void set_project_dir(const std::string& dir);
const std::string& project_dir();

} // namespace coder