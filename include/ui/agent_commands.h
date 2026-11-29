#pragma once

/**
 * @file agent_commands.h
 * @brief Команды для вызова агентов через CommandManager
 */

#include <agents/agents.h>
#include <string>
#include <vector>
#include <functional>
#include "../../include/core/settings.h"

namespace llama_gui {
namespace ui {
namespace core {
using Settings = llama_gui::core::Settings;
} // namespace core

/**
 * @brief Результат выполнения команды агента
 */
struct AgentCommandResult {
    bool success;
    std::string message;
    std::string agent_name;
    std::string action;
    nlohmann::json data;
};

/**
 * @brief Менеджер команд агентов
 * 
 * Обрабатывает команды вида:
 * - /agent <name> <action> [params]
 * - /rag <query>
 * - /search <query>
 * - /summarize [text]
 * - /file <action> <path>
 * - /code <language> <prompt>
 * - /agents <command>
 */
class AgentCommands {
public:
    AgentCommands();
    ~AgentCommands();

    /**
     * @brief Инициализация менеджера команд
     * @param registry Реестр агентов
     * @param context Контекст агентов
     * @param settings Настройки приложения
     * @return true если успешно
     */
    bool initialize(agents::AgentRegistry* registry, agents::AgentContext* context, core::Settings* settings);

    /**
     * @brief Обработка команды
     * @param command Полная строка команды
     * @return Результат выполнения
     */
    AgentCommandResult execute(const std::string& command);

    /**
     * @brief Обработка команды /agent
     */
    AgentCommandResult handle_agent_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /rag
     */
    AgentCommandResult handle_rag_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /search
     */
    AgentCommandResult handle_search_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /summarize
     */
    AgentCommandResult handle_summarize_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /file
     */
    AgentCommandResult handle_file_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /code
     */
    AgentCommandResult handle_code_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /edit
     */
    AgentCommandResult handle_edit_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /glob
     */
    AgentCommandResult handle_glob_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /grep
     */
    AgentCommandResult handle_grep_command(const std::vector<std::string>& args);

    AgentCommandResult handle_todo_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /question
     */
    AgentCommandResult handle_question_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /terminal
     */
    AgentCommandResult handle_terminal_command(const std::vector<std::string>& args);

    AgentCommandResult handle_agents_command(const std::vector<std::string>& args);

    AgentCommandResult handle_connect_command(const std::vector<std::string>& args);

    /**
     * @brief Обработка команды /site (парсер сайтов)
     *
     * /site parse <url>   — разобрать страницу (headless-браузер)
     * /site get <id|url>  — получить сохранённый результат
     * /site latest        — последний результат
     * /site list          — список разобранных страниц
     * /site content <key> — видимый текст
     * /site structure <key> — структура страницы
     * /site console <key> — консоль браузера
     */
    AgentCommandResult handle_site_command(const std::vector<std::string>& args);

    /**
     * @brief Разбор строки команды на аргументы
     */
    static std::vector<std::string> parse_arguments(const std::string& command);

    /**
     * @brief Разбор параметров из строки
     */
    static nlohmann::json parse_params(const std::vector<std::string>& args);

    /**
     * @brief Установка колбэка на результат команды
     */
    void set_on_result(std::function<void(const AgentCommandResult&)> callback);

private:
    /**
     * @brief Форматирование результата для отображения
     */
    std::string format_result(const AgentCommandResult& result) const;

    /**
     * @brief Проверка доступности агента
     */
    bool is_agent_available(const std::string& name) const;

    agents::AgentRegistry* registry_ = nullptr;
    agents::AgentContext* context_ = nullptr;
    core::Settings* settings_ = nullptr;
    
    std::function<void(const AgentCommandResult&)> on_result_;
};

} // namespace ui
} // namespace llama_gui
