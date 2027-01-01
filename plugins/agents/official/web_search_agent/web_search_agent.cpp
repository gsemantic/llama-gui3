/**
 * @file web_search_agent.cpp
 * @brief Агент для HTTP запросов и поиска в интернете
 */

#include "web_search_agent.h"
#include <curl/curl.h>
#include <sstream>
#include <algorithm>
#include <regex>
#include <cstdlib>
#include <fstream>

#ifndef AGENT_PLUGIN_EXPORT
#define AGENT_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

namespace agents {

// ============================================================================
// HTML parsing for search results
// ============================================================================

static std::string html_decode(const std::string& html) {
    std::string result = html;
    // Common HTML entities
    auto replace_all = [](std::string& str, const std::string& from, const std::string& to) {
        size_t pos = 0;
        while ((pos = str.find(from, pos)) != std::string::npos) {
            str.replace(pos, from.length(), to);
            pos += to.length();
        }
    };
    replace_all(result, "&amp;", "&");
    replace_all(result, "&lt;", "<");
    replace_all(result, "&gt;", ">");
    replace_all(result, "&quot;", "\"");
    replace_all(result, "&#39;", "'");
    replace_all(result, "&nbsp;", " ");
    return result;
}

static std::string extract_text_between(const std::string& html,
                                         const std::string& start_tag,
                                         const std::string& end_tag,
                                         size_t from_pos = 0) {
    auto start = html.find(start_tag, from_pos);
    if (start == std::string::npos) return "";
    start += start_tag.length();
    auto end = html.find(end_tag, start);
    if (end == std::string::npos) return "";
    return html_decode(html.substr(start, end - start));
}

static nlohmann::json parse_duckduckgo_html(const std::string& html) {
    nlohmann::json results = nlohmann::json::array();

    // DuckDuckGo HTML: <a class="result__a" href="...">title</a>
    //                  <a class="result__snippet" ...>snippet</a>
    size_t pos = 0;
    while ((pos = html.find("class=\"result__a\"", pos)) != std::string::npos) {
        // Extract URL from href
        auto href_start = html.rfind("href=\"", pos);
        if (href_start == std::string::npos) { ++pos; continue; }
        href_start += 6;
        auto href_end = html.find("\"", href_start);
        if (href_end == std::string::npos) { ++pos; continue; }
        std::string url = html.substr(href_start, href_end - href_start);

        // Extract title text
        auto title_start = html.find(">", pos);
        if (title_start == std::string::npos) { ++pos; continue; }
        title_start++;
        auto title_end = html.find("</a>", title_start);
        if (title_end == std::string::npos) { ++pos; continue; }
        std::string title = html_decode(html.substr(title_start, title_end - title_start));

        // Extract snippet (next result__snippet)
        std::string snippet;
        auto snippet_pos = html.find("result__snippet", pos);
        if (snippet_pos != std::string::npos && snippet_pos < pos + 5000) {
            auto snip_start = html.find(">", snippet_pos);
            if (snip_start != std::string::npos) {
                snip_start++;
                auto snip_end = html.find("</a>", snip_start);
                if (snip_end == std::string::npos) snip_end = html.find("</span>", snip_start);
                if (snip_end != std::string::npos) {
                    snippet = html_decode(html.substr(snip_start, snip_end - snip_start));
                }
            }
        }

        // Clean up URL (DuckDuckGo wraps URLs)
        if (url.find("uddg=") != std::string::npos) {
            auto uddg_start = url.find("uddg=") + 5;
            url = url.substr(uddg_start);
            // URL-decode +
            auto& u = url;
            std::string decoded;
            decoded.reserve(u.size());
            for (size_t i = 0; i < u.size(); ++i) {
                if (u[i] == '+') decoded += ' ';
                else if (u[i] == '%' && i + 2 < u.size()) {
                    char hex[3] = { u[i+1], u[i+2], 0 };
                    decoded += static_cast<char>(strtol(hex, nullptr, 16));
                    i += 2;
                } else {
                    decoded += u[i];
                }
            }
            url = decoded;
        }

        if (!title.empty() && !url.empty()) {
            nlohmann::json item;
            item["title"] = title;
            item["url"] = url;
            item["snippet"] = snippet;
            results.push_back(item);
        }

        pos = title_end + 4;
    }

    return results;
}

static nlohmann::json parse_google_html(const std::string& html) {
    nlohmann::json results = nlohmann::json::array();

    // Google wraps results in <div class="g"> or <h3> tags
    size_t pos = 0;
    while ((pos = html.find("<h3", pos)) != std::string::npos) {
        auto title_start = html.find(">", pos);
        if (title_start == std::string::npos) { ++pos; continue; }
        title_start++;
        auto title_end = html.find("</h3>", title_start);
        if (title_end == std::string::npos) { ++pos; continue; }

        // Extract URL from enclosing <a>
        auto a_tag_start = html.rfind("<a href=", pos);
        std::string url;
        if (a_tag_start != std::string::npos && a_tag_start > pos - 2000) {
            auto href_s = html.find("href=\"", a_tag_start);
            if (href_s != std::string::npos) {
                href_s += 6;
                auto href_e = html.find("\"", href_s);
                if (href_e != std::string::npos) {
                    url = html.substr(href_s, href_e - href_s);
                }
            }
        }

        std::string title = html_decode(html.substr(title_start, title_end - title_start));

        if (!title.empty() && !url.empty() && url.find("http") == 0) {
            nlohmann::json item;
            item["title"] = title;
            item["url"] = url;
            item["snippet"] = "";
            results.push_back(item);
        }

        pos = title_end + 5;
    }

    return results;
}

// ============================================================================
// Вспомогательные функции для CURL
// ============================================================================

static size_t write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t realsize = size * nmemb;
    std::string* buffer = static_cast<std::string*>(userp);
    
    buffer->append(static_cast<char*>(contents), realsize);
    return realsize;
}

// ============================================================================
// WebSearchAgent implementation
// ============================================================================

WebSearchAgent::WebSearchAgent() {
    curl_global_init(CURL_GLOBAL_ALL);
}

WebSearchAgent::~WebSearchAgent() {
    shutdown();
    curl_global_cleanup();
}

const char* WebSearchAgent::name() const {
    return "web_search_agent";
}

const char* WebSearchAgent::description() const {
    return "Web search and HTTP client agent. Supports GET, POST, PUT, DELETE "
           "requests with customizable headers and timeouts.";
}

const char* WebSearchAgent::version() const {
    return "1.0.0";
}


static std::string read_dotenv_value(const std::string& path, const std::string& key) {
    std::ifstream file(path);
    if (!file.is_open()) return "";
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') continue;
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        k.erase(0, k.find_first_not_of(" \t\r\n"));
        k.erase(k.find_last_not_of(" \t\r\n") + 1);
        if (k != key) continue;
        std::string value = line.substr(eq + 1);
        if (value.size() >= 2 &&
            ((value.front() == '"' && value.back() == '"') ||
             (value.front() == '\'' && value.back() == '\''))) {
            value = value.substr(1, value.size() - 2);
        }
        value.erase(0, value.find_first_not_of(" \t\r\n"));
        value.erase(value.find_last_not_of(" \t\r\n") + 1);
        return value;
    }
    return "";
}

static std::string read_dotenv_key_any(const std::string& key) {
    const char* candidates[] = { "profiles/.env", ".env" };
    for (const char* path : candidates) {
        std::string value = read_dotenv_value(path, key);
        if (!value.empty()) return value;
    }
    return "";
}

bool WebSearchAgent::initialize(AgentContext* context) {
    if (!context) {
        return false;
    }
    
    context_ = context;
    initialized_ = true;
    
    // Загрузка настроек
    auto config = context_->get_agent_config(name());
    if (config.contains("default_timeout_ms")) {
        timeout_ms_ = config["default_timeout_ms"].get<int>();
    }
    if (config.contains("user_agent")) {
        user_agent_ = config["user_agent"].get<std::string>();
    }
    if (config.contains("max_redirects")) {
        max_redirects_ = config["max_redirects"].get<int>();
    }
    if (config.contains("default_provider")) {
        default_provider_str_ = config["default_provider"].get<std::string>();
    }
    if (config.contains("max_results")) {
        max_results_ = config["max_results"].get<int>();
    }
    if (config.contains("fallback_enabled")) {
        fallback_enabled_ = config["fallback_enabled"].get<bool>();
    }
    if (config.contains("fallback_chain")) {
        fallback_chain_ = config["fallback_chain"].get<std::vector<std::string>>();
    }
    if (config.contains("google_cse_api_key")) {
        google_cse_api_key_ = config["google_cse_api_key"].get<std::string>();
    }
    if (config.contains("google_cse_cx")) {
        google_cse_cx_ = config["google_cse_cx"].get<std::string>();
    }
    if (config.contains("brave_api_key")) {
        brave_api_key_ = config["brave_api_key"].get<std::string>();
    }
    if (config.contains("bing_api_key")) {
        bing_api_key_ = config["bing_api_key"].get<std::string>();
    }
    if (config.contains("serpapi_api_key")) {
        serpapi_api_key_ = config["serpapi_api_key"].get<std::string>();
    }
    if (config.contains("yandex_api_key")) {
        yandex_api_key_ = config["yandex_api_key"].get<std::string>();
    }
    if (config.contains("yandex_folder_id")) {
        yandex_folder_id_ = config["yandex_folder_id"].get<std::string>();
    }
    if (config.contains("searxng_base_url")) {
        searxng_base_url_ = config["searxng_base_url"].get<std::string>();
    }

    // Переменные окружения имеют приоритет над конфигом
    auto env_or = [](const char* name, std::string& target) {
        if (const char* v = std::getenv(name)) {
            if (v[0] != '\0') target = v;
        }
    };
    env_or("LLAMA_GUI_SEARCH_PROVIDER", default_provider_str_);
    env_or("GOOGLE_CSE_API_KEY", google_cse_api_key_);
    env_or("GOOGLE_CSE_CX", google_cse_cx_);
    env_or("BRAVE_API_KEY", brave_api_key_);
    env_or("BING_API_KEY", bing_api_key_);
    env_or("SERPAPI_API_KEY", serpapi_api_key_);
    env_or("YANDEX_API_KEY", yandex_api_key_);
    env_or("YANDEX_FOLDER_ID", yandex_folder_id_);
    env_or("SEARXNG_URL", searxng_base_url_);

    auto dotenv_or = [&](const char* name, std::string& target) {
        if (!target.empty()) return;
        std::string value = read_dotenv_key_any(name);
        if (!value.empty()) target = value;
    };
    dotenv_or("LLAMA_GUI_SEARCH_PROVIDER", default_provider_str_);
    dotenv_or("GOOGLE_CSE_API_KEY", google_cse_api_key_);
    dotenv_or("GOOGLE_CSE_CX", google_cse_cx_);
    dotenv_or("BRAVE_API_KEY", brave_api_key_);
    dotenv_or("BING_API_KEY", bing_api_key_);
    dotenv_or("SERPAPI_API_KEY", serpapi_api_key_);
    dotenv_or("YANDEX_API_KEY", yandex_api_key_);
    dotenv_or("YANDEX_FOLDER_ID", yandex_folder_id_);
    dotenv_or("SEARXNG_URL", searxng_base_url_);

    if (fallback_chain_.empty()) {
        fallback_chain_ = {"duckduckgo_instant", "yandex", "google_cse", "brave", "serpapi", "searxng"};
    }

    context_->info(name(), "Initialized with timeout=" +
                   std::to_string(timeout_ms_) + "ms, default_provider=" +
                   default_provider_str_);
    
    return true;
}

AgentResult WebSearchAgent::execute(const AgentRequest& request) {
    if (!initialized_) {
        return AgentResult::error("Agent not initialized");
    }
    
    std::string action = request.action();
    
    if (action == "get") {
        return handle_get(request);
    } else if (action == "post") {
        return handle_post(request);
    } else if (action == "put") {
        return handle_put(request);
    } else if (action == "delete") {
        return handle_delete(request);
    } else if (action == "search") {
        return handle_search(request);
    } else if (action == "head") {
        return handle_head(request);
    }
    
    return AgentResult::error("Unknown action: " + action);
}

void WebSearchAgent::shutdown() {
    if (context_) {
        context_->info(name(), "Shutting down");
    }
    initialized_ = false;
    context_ = nullptr;
}

AgentCapability WebSearchAgent::capabilities() const {
    return AgentCapability::HTTP_GET | 
           AgentCapability::HTTP_POST |
           AgentCapability::HTTP_PUT |
           AgentCapability::HTTP_DELETE |
           AgentCapability::WEB_SEARCH;
}

bool WebSearchAgent::is_ready() const {
    return initialized_;
}

// ============================================================================
// HTTP методы
// ============================================================================

AgentResult WebSearchAgent::handle_get(const AgentRequest& request) {
    std::string url = request.get_param<std::string>("url", "");
    
    if (url.empty()) {
        return AgentResult::error("URL is empty");
    }
    
    // Проверка URL через SecurityManager
    if (context_) {
        // auto result = context_->security()->check_url(name(), url);
        // if (!result.allowed) {
        //     return AgentResult::error(result.reason);
        // }
    }
    
    int timeout = request.get_param<int>("timeout_ms", timeout_ms_);
    std::string user_agent = request.get_param<std::string>("user_agent", user_agent_);
    
    // Заголовки
    std::vector<std::string> headers = request.get_param<std::vector<std::string>>("headers", {});
    
    return perform_request("GET", url, "", headers, timeout, user_agent);
}

AgentResult WebSearchAgent::handle_post(const AgentRequest& request) {
    std::string url = request.get_param<std::string>("url", "");
    std::string body = request.get_param<std::string>("body", "");
    
    if (url.empty()) {
        return AgentResult::error("URL is empty");
    }
    
    int timeout = request.get_param<int>("timeout_ms", timeout_ms_);
    std::string content_type = request.get_param<std::string>("content_type", "application/json");
    
    std::vector<std::string> headers;
    headers.push_back("Content-Type: " + content_type);
    
    auto custom_headers = request.get_param<std::vector<std::string>>("headers", {});
    headers.insert(headers.end(), custom_headers.begin(), custom_headers.end());
    
    return perform_request("POST", url, body, headers, timeout, user_agent_);
}

AgentResult WebSearchAgent::handle_put(const AgentRequest& request) {
    std::string url = request.get_param<std::string>("url", "");
    std::string body = request.get_param<std::string>("body", "");
    
    if (url.empty()) {
        return AgentResult::error("URL is empty");
    }
    
    int timeout = request.get_param<int>("timeout_ms", timeout_ms_);
    
    std::vector<std::string> headers;
    headers.push_back("Content-Type: application/json");
    
    return perform_request("PUT", url, body, headers, timeout, user_agent_);
}

AgentResult WebSearchAgent::handle_delete(const AgentRequest& request) {
    std::string url = request.get_param<std::string>("url", "");
    
    if (url.empty()) {
        return AgentResult::error("URL is empty");
    }
    
    int timeout = request.get_param<int>("timeout_ms", timeout_ms_);
    
    return perform_request("DELETE", url, "", {}, timeout, user_agent_);
}

AgentResult WebSearchAgent::handle_head(const AgentRequest& request) {
    std::string url = request.get_param<std::string>("url", "");
    
    if (url.empty()) {
        return AgentResult::error("URL is empty");
    }
    
    int timeout = request.get_param<int>("timeout_ms", timeout_ms_);
    
    return perform_request("HEAD", url, "", {}, timeout, user_agent_);
}

SearchProvider WebSearchAgent::resolve_provider(const std::string& name) const {
    std::string v = name;
    std::transform(v.begin(), v.end(), v.begin(), ::tolower);
    if (v == "duckduckgo" || v == "duckduckgo_html" || v == "ddg") return SearchProvider::DuckDuckGoHtml;
    if (v == "duckduckgo_instant" || v == "ddg_instant") return SearchProvider::DuckDuckGoInstant;
    if (v == "google" || v == "google_html") return SearchProvider::GoogleHtml;
    if (v == "google_cse" || v == "google_api") return SearchProvider::GoogleCse;
    if (v == "brave") return SearchProvider::Brave;
    if (v == "bing") return SearchProvider::Bing;
    if (v == "serpapi" || v == "serp") return SearchProvider::SerpApi;
    if (v == "searxng" || v == "searx") return SearchProvider::Searxng;
    if (v == "yandex") return SearchProvider::Yandex;
    return SearchProvider::DuckDuckGoHtml;
}

std::string WebSearchAgent::provider_to_string(SearchProvider provider) const {
    switch (provider) {
        case SearchProvider::DuckDuckGoHtml: return "duckduckgo_html";
        case SearchProvider::DuckDuckGoInstant: return "duckduckgo_instant";
        case SearchProvider::GoogleHtml: return "google_html";
        case SearchProvider::GoogleCse: return "google_cse";
        case SearchProvider::Brave: return "brave";
        case SearchProvider::Bing: return "bing";
        case SearchProvider::SerpApi: return "serpapi";
        case SearchProvider::Searxng: return "searxng";
        case SearchProvider::Yandex: return "yandex";
    }
    return "unknown";
}

bool WebSearchAgent::provider_requires_key(SearchProvider provider) const {
    switch (provider) {
        case SearchProvider::GoogleCse:
        case SearchProvider::Brave:
        case SearchProvider::Bing:
        case SearchProvider::SerpApi:
        case SearchProvider::Yandex:
            return true;
        default:
            return false;
    }
}

bool WebSearchAgent::provider_has_key(SearchProvider provider) const {
    switch (provider) {
        case SearchProvider::GoogleCse:
            return !google_cse_api_key_.empty() && !google_cse_cx_.empty();
        case SearchProvider::Brave:
            return !brave_api_key_.empty();
        case SearchProvider::Bing:
            return !bing_api_key_.empty();
        case SearchProvider::SerpApi:
            return !serpapi_api_key_.empty();
        case SearchProvider::Yandex:
            return !yandex_api_key_.empty();
        case SearchProvider::Searxng:
            return !searxng_base_url_.empty();
        default:
            return true;
    }
}

std::string WebSearchAgent::build_search_url(SearchProvider provider,
                                            const std::string& encoded_query,
                                            int max_results) const {
    switch (provider) {
        case SearchProvider::DuckDuckGoHtml:
            return "https://html.duckduckgo.com/html/?q=" + encoded_query;
        case SearchProvider::DuckDuckGoInstant:
            return "https://api.duckduckgo.com/?q=" + encoded_query + "&format=json&no_html=1&skip_disambig=1";
        case SearchProvider::GoogleHtml:
            return "https://www.google.com/search?q=" + encoded_query;
        case SearchProvider::GoogleCse:
            return "https://www.googleapis.com/customsearch/v1?key=" + google_cse_api_key_ +
                   "&cx=" + google_cse_cx_ + "&q=" + encoded_query + "&num=" + std::to_string(max_results);
        case SearchProvider::Brave:
            return "https://api.search.brave.com/res/v1/web/search?q=" + encoded_query + "&count=" + std::to_string(max_results);
        case SearchProvider::Bing:
            return "https://api.bing.microsoft.com/v7.0/search?q=" + encoded_query + "&count=" + std::to_string(max_results);
        case SearchProvider::SerpApi:
            return "https://serpapi.com/search.json?engine=google&q=" + encoded_query + "&num=" + std::to_string(max_results) +
                   "&api_key=" + serpapi_api_key_;
        case SearchProvider::Searxng: {
            std::string base = searxng_base_url_;
            if (!base.empty() && base.back() == '/') base.pop_back();
            return base + "/search?q=" + encoded_query + "&format=json&categories=general";
        }
        case SearchProvider::Yandex:
            // Yandex Cloud Search API требует POST/JSON; оставляем как заглушку.
            return "";
    }
    return "";
}

std::vector<std::string> WebSearchAgent::build_search_headers(SearchProvider provider) const {
    std::vector<std::string> headers;
    switch (provider) {
        case SearchProvider::Brave:
            headers.push_back("X-Subscription-Token: " + brave_api_key_);
            headers.push_back("Accept: application/json");
            break;
        case SearchProvider::Bing:
            headers.push_back("Ocp-Apim-Subscription-Key: " + bing_api_key_);
            headers.push_back("Accept: application/json");
            break;
        case SearchProvider::GoogleCse:
        case SearchProvider::SerpApi:
        case SearchProvider::DuckDuckGoInstant:
        case SearchProvider::Searxng:
            headers.push_back("Accept: application/json");
            break;
        default:
            break;
    }
    return headers;
}

nlohmann::json WebSearchAgent::parse_search_response(SearchProvider provider,
                                                    const std::string& body) const {
    nlohmann::json results = nlohmann::json::array();
    try {
        if (provider == SearchProvider::DuckDuckGoHtml) {
            return parse_duckduckgo_html(body);
        }
        if (provider == SearchProvider::GoogleHtml) {
            return parse_google_html(body);
        }

        auto j = nlohmann::json::parse(body);

        if (provider == SearchProvider::DuckDuckGoInstant) {
            if (j.contains("AbstractText") && !j["AbstractText"].get<std::string>().empty()) {
                nlohmann::json item;
                item["title"] = j.value("Heading", "");
                item["url"] = j.value("AbstractURL", "");
                item["snippet"] = j.value("AbstractText", "");
                if (!item["url"].get<std::string>().empty()) results.push_back(item);
            }
            if (j.contains("Results") && j["Results"].is_array()) {
                for (const auto& r : j["Results"]) {
                    nlohmann::json item;
                    item["title"] = r.value("Text", "");
                    item["url"] = r.value("FirstURL", "");
                    item["snippet"] = r.value("Text", "");
                    if (!item["url"].get<std::string>().empty()) results.push_back(item);
                }
            }
            if (j.contains("RelatedTopics") && j["RelatedTopics"].is_array()) {
                for (const auto& r : j["RelatedTopics"]) {
                    if (!r.contains("FirstURL")) continue;
                    nlohmann::json item;
                    item["title"] = r.value("Text", "");
                    item["url"] = r.value("FirstURL", "");
                    item["snippet"] = r.value("Text", "");
                    if (!item["url"].get<std::string>().empty()) results.push_back(item);
                }
            }
            return results;
        }

        if (provider == SearchProvider::GoogleCse) {
            if (j.contains("items") && j["items"].is_array()) {
                for (const auto& r : j["items"]) {
                    nlohmann::json item;
                    item["title"] = r.value("title", "");
                    item["url"] = r.value("link", "");
                    item["snippet"] = r.value("snippet", "");
                    if (!item["url"].get<std::string>().empty()) results.push_back(item);
                }
            }
            return results;
        }

        if (provider == SearchProvider::Brave) {
            if (j.contains("web") && j["web"].contains("results") && j["web"]["results"].is_array()) {
                for (const auto& r : j["web"]["results"]) {
                    nlohmann::json item;
                    item["title"] = r.value("title", "");
                    item["url"] = r.value("url", "");
                    item["snippet"] = r.value("description", "");
                    if (!item["url"].get<std::string>().empty()) results.push_back(item);
                }
            }
            return results;
        }

        if (provider == SearchProvider::Bing) {
            if (j.contains("webPages") && j["webPages"].contains("value") && j["webPages"]["value"].is_array()) {
                for (const auto& r : j["webPages"]["value"]) {
                    nlohmann::json item;
                    item["title"] = r.value("name", "");
                    item["url"] = r.value("url", "");
                    item["snippet"] = r.value("snippet", "");
                    if (!item["url"].get<std::string>().empty()) results.push_back(item);
                }
            }
            return results;
        }

        if (provider == SearchProvider::SerpApi) {
            if (j.contains("organic_results") && j["organic_results"].is_array()) {
                for (const auto& r : j["organic_results"]) {
                    nlohmann::json item;
                    item["title"] = r.value("title", "");
                    item["url"] = r.value("link", "");
                    item["snippet"] = r.value("snippet", "");
                    if (!item["url"].get<std::string>().empty()) results.push_back(item);
                }
            }
            return results;
        }

        if (provider == SearchProvider::Searxng) {
            if (j.contains("results") && j["results"].is_array()) {
                for (const auto& r : j["results"]) {
                    nlohmann::json item;
                    item["title"] = r.value("title", "");
                    item["url"] = r.value("url", "");
                    item["snippet"] = r.value("content", "");
                    if (!item["url"].get<std::string>().empty()) results.push_back(item);
                }
            }
            return results;
        }

        // Yandex: формат ответа зависит от API; пока не реализован.
        return results;
    } catch (...) {
        return results;
    }
}

AgentResult WebSearchAgent::execute_search_provider(SearchProvider provider,
                                                  const std::string& query,
                                                  const std::string& encoded_query,
                                                  int max_results) {
    if (provider_requires_key(provider) && !provider_has_key(provider)) {
        if (provider == SearchProvider::Yandex) {
            return AgentResult::error("Yandex provider is not fully implemented yet");
        }
        if (provider == SearchProvider::Searxng) {
            return AgentResult::error("SearxNG base URL is not configured");
        }
        return AgentResult::error("Missing API key for " + provider_to_string(provider));
    }

    if (provider == SearchProvider::Yandex) {
        return AgentResult::error("Yandex provider is not fully implemented yet");
    }

    std::string url = build_search_url(provider, encoded_query, max_results);
    if (url.empty()) {
        return AgentResult::error("Empty search URL for " + provider_to_string(provider));
    }

    auto headers = build_search_headers(provider);
    auto raw_result = perform_request("GET", url, "", headers, timeout_ms_, user_agent_);

    if (!raw_result.is_ok()) {
        return raw_result;
    }

    int status = raw_result.get<int>("status_code", 0);
    if (status < 200 || status >= 300) {
        return AgentResult::error("HTTP " + std::to_string(status) + " from " + provider_to_string(provider));
    }

    auto body = raw_result.get<std::string>("body", "");
    nlohmann::json parsed = parse_search_response(provider, body);

    return AgentResult(AgentStatus::OK,
                       "Found " + std::to_string(parsed.size()) + " results")
            .with("results", parsed)
            .with("count", (int)parsed.size())
            .with("query", query)
            .with("provider", provider_to_string(provider))
            .with("engine", provider_to_string(provider));
}

AgentResult WebSearchAgent::handle_search(const AgentRequest& request) {
    std::string query = request.query();
    if (query.empty()) {
        return AgentResult::error("Query is empty");
    }

    int max_results = request.get_param<int>("max_results", max_results_);
    if (max_results <= 0) max_results = max_results_;

    // URL-encoding запроса
    std::string encoded_query;
    for (char c : query) {
        if (c == ' ') {
            encoded_query += "+";
        } else if (std::isalnum(c) || c == '-' || c == '_' || c == '.') {
            encoded_query += c;
        } else {
            char hex[4];
            snprintf(hex, sizeof(hex), "%%%02X", static_cast<unsigned char>(c));
            encoded_query += hex;
        }
    }

    std::string requested = request.get_param<std::string>("provider", "");
    if (requested.empty()) {
        requested = request.get_param<std::string>("engine", "");
    }
    if (requested.empty()) {
        requested = default_provider_str_;
    }

    SearchProvider primary = resolve_provider(requested);
    if (context_) {
        context_->info(name(), "Searching with " + provider_to_string(primary) + ": " + query);
    }

    // Основной провайдер
    AgentResult result = execute_search_provider(primary, query, encoded_query, max_results);
    if (result.is_ok()) {
        auto results = result.get<nlohmann::json>("results", nlohmann::json::array());
        if (!results.empty()) {
            return result;
        }
    }

    // Fallback, если включён и результат пустой/ошибка
    if (fallback_enabled_) {
        for (const auto& fb_name : fallback_chain_) {
            SearchProvider fb = resolve_provider(fb_name);
            if (fb == primary) continue;
            if (provider_requires_key(fb) && !provider_has_key(fb)) continue;

            if (context_) {
                context_->info(name(), "Fallback to " + provider_to_string(fb) + ": " + query);
            }
            AgentResult fb_result = execute_search_provider(fb, query, encoded_query, max_results);
            if (fb_result.is_ok()) {
                auto fb_results = fb_result.get<nlohmann::json>("results", nlohmann::json::array());
                if (!fb_results.empty()) {
                    return fb_result;
                }
            }
        }
    }

    // Если ничего не нашли, вернуть последний результат/ошибку
    return result;
}

// ============================================================================
// Выполнение HTTP запроса
// ============================================================================

AgentResult WebSearchAgent::perform_request(const std::string& method,
                                             const std::string& url,
                                             const std::string& body,
                                             const std::vector<std::string>& headers,
                                             int timeout_ms,
                                             const std::string& user_agent) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        return AgentResult::error("Failed to initialize CURL");
    }
    
    std::string response_body;
    std::string response_headers;
    long response_code = 0;
    
    auto start = std::chrono::steady_clock::now();
    
    // Настройка CURL
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response_body);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, timeout_ms);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, max_redirects_);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    
    // Заголовки для ответа
    curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_HEADERDATA, &response_headers);
    
    // Настройка заголовков запроса
    struct curl_slist* header_list = nullptr;
    for (const auto& header : headers) {
        header_list = curl_slist_append(header_list, header.c_str());
    }
    if (header_list) {
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    }
    
    // Метод запроса
    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    } else if (method == "PUT") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "PUT");
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    } else if (method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    } else if (method == "HEAD") {
        curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    }
    
    // Выполнение
    CURLcode res = curl_easy_perform(curl);
    
    auto end = std::chrono::steady_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(
        end - start).count();
    
    // Получение кода ответа
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response_code);
    
    // Очистка
    if (header_list) {
        curl_slist_free_all(header_list);
    }
    curl_easy_cleanup(curl);
    
    if (res != CURLE_OK) {
        return AgentResult::error(std::string("CURL error: ") + curl_easy_strerror(res));
    }
    
    if (context_) {
        context_->debug(name(), method + " " + url + " -> " + 
                       std::to_string(response_code) + " (" + 
                       std::to_string(duration) + "ms)");
    }
    
    nlohmann::json result;
    result["url"] = url;
    result["method"] = method;
    result["status_code"] = static_cast<int>(response_code);
    result["body"] = response_body;
    result["headers"] = response_headers;
    result["duration_ms"] = duration;
    result["success"] = (response_code >= 200 && response_code < 300);
    
    return AgentResult::success(result);
}

} // namespace agents


// ============================================================================
// C-API экспорт (legacy-макросы/типы, которых нет в текущих заголовках)
// ============================================================================

#ifndef AGENT_PLUGIN_API_VERSION
#define AGENT_PLUGIN_API_VERSION "1.0"
#endif

struct PluginExports;
using plugin_create_agent_fn = agents::IAgent* (*)();
using plugin_destroy_agent_fn = void (*)(agents::IAgent*);

struct PluginExports {
    const char* api_version;
    const char* (*get_name)();
    const char* (*get_version)();
    const char* (*get_api_version)();
    plugin_create_agent_fn create_agent;
    plugin_destroy_agent_fn destroy_agent;
    void* reserved1;
    void* reserved2;
};

extern "C" {

AGENT_PLUGIN_EXPORT const char* plugin_get_name() {
    return "web_search_agent";
}

AGENT_PLUGIN_EXPORT const char* plugin_get_version() {
    return "1.0.0";
}

AGENT_PLUGIN_EXPORT const char* plugin_get_api_version() {
    return AGENT_PLUGIN_API_VERSION;
}

AGENT_PLUGIN_EXPORT agents::IAgent* plugin_create_agent() {
    return new agents::WebSearchAgent();
}

AGENT_PLUGIN_EXPORT void plugin_destroy_agent(agents::IAgent* agent) {
    delete agent;
}

AGENT_PLUGIN_EXPORT PluginExports* plugin_get_exports() {
    static PluginExports exports = {
        AGENT_PLUGIN_API_VERSION,
        plugin_get_name,
        plugin_get_version,
        plugin_get_api_version,
        reinterpret_cast<plugin_create_agent_fn>(plugin_create_agent),
        reinterpret_cast<plugin_destroy_agent_fn>(plugin_destroy_agent),
        nullptr,
        nullptr
    };
    return &exports;
}

} // extern "C"
