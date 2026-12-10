// tools.h — базовый набор инструментов tim_coder (по образцу opencode).
//
// Никаких доменов: только файлы, оболочка и поиск. Все пути считаются
// относительно корня проекта (root).
#pragma once

#include "json.h"
#include "plugins/plugin_api.h"

#include <functional>
#include <string>
#include <vector>
#include <mutex>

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

// Запросить пароль sudo у пользователя через host dialog_input (блокирующий).
// Возвращает пароль или "" при отмене/недоступности.
std::string ask_sudo_password(const std::string& command);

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

// Текущая сессия (имя лог-файла без расширения). Нужна архиву, чтобы
// локаторы и очистка были привязаны к сессии, а не ко всему плагину.
extern std::string session_id;

// Запросить у хоста новый лог-файл сессии (кнопка/инструмент «New
// session»). Реализация ставится plugin_main: сам tools.cpp логгером не
// владеет.
extern std::function<void()> request_new_session;

// Хост и API (заполняются plugin_main при init) — для dialog_input и т.п.
extern LlamaPluginHost* g_host;
extern const LlamaHostApi* g_api;

// История диалога (память между запросами) — общая для плагина.
extern Json g_history;
extern std::mutex g_history_mtx;

// Сохранить/загрузить историю диалога в локальный файл (session_state.json).
void save_history();
void load_history();

} // namespace tim