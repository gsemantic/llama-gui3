// tools.h — базовый набор инструментов tim_coder (по образцу opencode).
//
// Никаких доменов: только файлы, оболочка и поиск. Все пути считаются
// относительно корня проекта (root).
#pragma once

#include "json.h"

#include <functional>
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

// --- Мост к RAG хоста (заполняется plugin_main при init) ---
extern std::function<std::string(const std::string& scope,
                                const std::string& query, int k,
                                const std::string& path_filter)>
    rag_search_ex;
extern std::function<std::string(const std::string& scope,
                                const std::string& path,
                                const std::string& opts_json)>
    rag_index_document_ex;
extern std::function<std::string(const std::string& scope)> rag_scope_info;
extern std::function<int(const std::string& scope)> rag_scope_clear;
extern std::function<bool(const std::string& path)> rag_process_document;

// Каталог данных хоста (заполняется plugin_main при init).
extern std::string data_dir;

// История диалога (память между запросами) — общая для плагина.
extern Json g_history;

// Сохранить/загрузить историю диалога в локальный файл (session_state.json).
void save_history();
void load_history();

} // namespace tim