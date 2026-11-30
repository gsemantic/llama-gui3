#pragma once

/**
 * @file site_parser_agent.h
 * @brief Агент-парсер сайтов: структура + содержание + консоль страницы.
 *
 * Загружает страницу общим headless-браузером (Chromium), извлекает
 * видимый текст, заголовки, ссылки, изображения, формы, таблицы,
 * JSON-LD и дерево структуры, а также сообщения консоли браузера.
 *
 * Результат сохраняется в общее хранилище site_parser::Store и доступен
 * приложению, другим агентам и плагинам (host-API site_get/site_list).
 *
 * Действия:
 *   parse      — разобрать URL и сохранить результат (возвращает id)
 *   get        — получить сохранённый результат по id или URL
 *   list       — список последних разобранных страниц
 *   latest     — последний результат
 *   content    — только видимый текст
 *   structure  — только структура (заголовки/ссылки/дерево/…)
 *   console    — только сообщения консоли браузера
 *   available  — доступен ли headless-браузер
 *   clear      — очистить хранилище результатов
 */

#include <agents/agents.h>
#include <site_parser/site_parser.h>
#include <string>

namespace agents {

class SiteParserAgent : public IAgent {
public:
    SiteParserAgent();
    ~SiteParserAgent() override;

    const char* name() const override;
    const char* description() const override;
    const char* version() const override;

    bool initialize(AgentContext* context) override;
    AgentResult execute(const AgentRequest& request) override;
    void shutdown() override;
    AgentCapability capabilities() const override;
    bool is_ready() const override;

private:
    AgentResult handle_parse(const AgentRequest& request);
    AgentResult handle_get(const AgentRequest& request);
    AgentResult handle_list(const AgentRequest& request);
    AgentResult handle_latest(const AgentRequest& request);
    AgentResult handle_content(const AgentRequest& request);
    AgentResult handle_structure(const AgentRequest& request);
    AgentResult handle_console(const AgentRequest& request);
    AgentResult handle_available(const AgentRequest& request);
    AgentResult handle_clear(const AgentRequest& request);

    // Строит опции разбора из параметров запроса.
    site_parser::ParseOptions build_options(const AgentRequest& request) const;

    AgentContext* context_ = nullptr;
    bool initialized_ = false;

    std::string browser_path_ = "chromium";
    std::string user_agent_;
    int timeout_ms_ = 30000;
    int virtual_time_budget_ms_ = 0;  // 0 = обычная загрузка (см. ParseOptions)
    int max_tree_depth_ = 10;
    int max_text_chars_ = 0;
};

} // namespace agents
