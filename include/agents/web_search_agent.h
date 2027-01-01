#pragma once

/**
 * @file web_search_agent.h
 * @brief Агент для HTTP запросов и поиска в интернете
 */

#include <agents/agents.h>
#include <string>
#include <vector>
#include <chrono>

// CURL будет объявлен в curl.h который включается в .cpp файле

namespace agents {

/**
 * @brief Агент для работы с HTTP и поиска в интернете
 * 
 * Поддерживаемые действия:
 * - get - HTTP GET запрос
 * - post - HTTP POST запрос
 * - put - HTTP PUT запрос
 * - delete - HTTP DELETE запрос
 * - head - HTTP HEAD запрос
 * - search - поиск через поисковую систему
 */
enum class SearchProvider {
    DuckDuckGoHtml,
    DuckDuckGoInstant,
    GoogleHtml,
    GoogleCse,
    Brave,
    Bing,
    SerpApi,
    Searxng,
    Yandex
};

class WebSearchAgent : public IAgent {
public:
    WebSearchAgent();
    ~WebSearchAgent() override;

    const char* name() const override;
    const char* description() const override;
    const char* version() const override;

    bool initialize(AgentContext* context) override;
    AgentResult execute(const AgentRequest& request) override;
    void shutdown() override;
    AgentCapability capabilities() const override;
    bool is_ready() const override;

private:
    // Обработчики HTTP методов
    AgentResult handle_get(const AgentRequest& request);
    AgentResult handle_post(const AgentRequest& request);
    AgentResult handle_put(const AgentRequest& request);
    AgentResult handle_delete(const AgentRequest& request);
    AgentResult handle_head(const AgentRequest& request);
    AgentResult handle_search(const AgentRequest& request);

    /**
     * @brief Выполнение HTTP запроса
     */
    AgentResult perform_request(const std::string& method,
                                 const std::string& url,
                                 const std::string& body,
                                 const std::vector<std::string>& headers,
                                 int timeout_ms,
                                 const std::string& user_agent);

    // Поиск
    SearchProvider resolve_provider(const std::string& name) const;
    std::string provider_to_string(SearchProvider provider) const;
    bool provider_requires_key(SearchProvider provider) const;
    bool provider_has_key(SearchProvider provider) const;
    std::string build_search_url(SearchProvider provider,
                                const std::string& encoded_query,
                                int max_results) const;
    std::vector<std::string> build_search_headers(SearchProvider provider) const;
    nlohmann::json parse_search_response(SearchProvider provider,
                                         const std::string& body) const;
    AgentResult execute_search_provider(SearchProvider provider,
                                       const std::string& query,
                                       const std::string& encoded_query,
                                       int max_results);

    AgentContext* context_ = nullptr;
    bool initialized_ = false;

    // Настройки по умолчанию
    int timeout_ms_ = 30000;
    int max_redirects_ = 5;
    std::string user_agent_ = "llama-gui-agent/1.0";

    // Поисковые настройки
    std::string default_provider_str_ = "duckduckgo_html";
    int max_results_ = 10;
    bool fallback_enabled_ = true;
    std::vector<std::string> fallback_chain_;

    // Ключи и endpoint'ы
    std::string google_cse_api_key_;
    std::string google_cse_cx_;
    std::string brave_api_key_;
    std::string bing_api_key_;
    std::string serpapi_api_key_;
    std::string yandex_api_key_;
    std::string yandex_folder_id_;
    std::string searxng_base_url_;
};

} // namespace agents
