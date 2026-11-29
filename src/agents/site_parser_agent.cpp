/**
 * @file site_parser_agent.cpp
 * @brief Агент-парсер сайтов: структура/содержание/консоль через headless-браузер.
 */

#include "agents/site_parser_agent.h"

#include <headless_browser/headless_browser.h>
#include <site_parser/site_parser.h>

#include <nlohmann/json.hpp>

namespace agents {

namespace {

nlohmann::json console_to_json(
    const std::vector<headless_browser::ConsoleMessage>& console) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& m : console) {
        nlohmann::json c = nlohmann::json::object();
        c["level"] = m.level;
        c["text"] = m.text;
        if (!m.source.empty()) c["source"] = m.source;
        if (m.line > 0) c["line"] = m.line;
        arr.push_back(std::move(c));
    }
    return arr;
}

} // namespace

SiteParserAgent::SiteParserAgent() = default;
SiteParserAgent::~SiteParserAgent() = default;

const char* SiteParserAgent::name() const {
    return "site_parser_agent";
}

const char* SiteParserAgent::description() const {
    return "Parses websites via the shared headless browser: extracts visible "
           "content, page structure (headings, links, images, forms, tables, "
           "JSON-LD, DOM outline) and the browser console log. Results are "
           "stored in a process-wide store and can be read by the app, other "
           "agents and plugins.";
}

const char* SiteParserAgent::version() const {
    return "1.0.0";
}

bool SiteParserAgent::initialize(AgentContext* context) {
    if (!context) return false;
    context_ = context;
    initialized_ = true;

    const auto config = context_->get_agent_config(name());
    if (config.contains("browser_path") && config["browser_path"].is_string()) {
        browser_path_ = config["browser_path"].get<std::string>();
    }
    if (config.contains("user_agent") && config["user_agent"].is_string()) {
        user_agent_ = config["user_agent"].get<std::string>();
    }
    if (config.contains("timeout_ms") && config["timeout_ms"].is_number()) {
        timeout_ms_ = config["timeout_ms"].get<int>();
    }
    if (config.contains("virtual_time_budget_ms") &&
        config["virtual_time_budget_ms"].is_number()) {
        virtual_time_budget_ms_ = config["virtual_time_budget_ms"].get<int>();
    }
    if (config.contains("max_tree_depth") && config["max_tree_depth"].is_number()) {
        max_tree_depth_ = config["max_tree_depth"].get<int>();
    }
    if (config.contains("max_text_chars") && config["max_text_chars"].is_number()) {
        max_text_chars_ = config["max_text_chars"].get<int>();
    }

    context_->info(name(), "Initialized (browser_path=" + browser_path_ + ")");
    return true;
}

AgentResult SiteParserAgent::execute(const AgentRequest& request) {
    if (!initialized_) return AgentResult::error("Agent not initialized");

    const std::string action = request.action();
    if (action == "parse")     return handle_parse(request);
    if (action == "get")       return handle_get(request);
    if (action == "list")      return handle_list(request);
    if (action == "latest")    return handle_latest(request);
    if (action == "content")   return handle_content(request);
    if (action == "structure") return handle_structure(request);
    if (action == "console")   return handle_console(request);
    if (action == "available") return handle_available(request);
    if (action == "clear")     return handle_clear(request);

    return AgentResult::error(
        "Unknown action: " + action +
        ". Use: parse, get, list, latest, content, structure, console, "
        "available, clear");
}

void SiteParserAgent::shutdown() {
    if (context_) context_->info(name(), "Shutting down");
    initialized_ = false;
    context_ = nullptr;
}

AgentCapability SiteParserAgent::capabilities() const {
    return AgentCapability::WEB_RENDER | AgentCapability::HTTP_GET |
           AgentCapability::LONG_RUNNING | AgentCapability::LARGE_OUTPUT |
           AgentCapability::TEXT_EXTRACTION;
}

bool SiteParserAgent::is_ready() const {
    return initialized_;
}

site_parser::ParseOptions SiteParserAgent::build_options(
    const AgentRequest& request) const {
    site_parser::ParseOptions opts;
    opts.render.browser_path =
        request.get_param<std::string>("browser_path", browser_path_);
    opts.render.user_agent =
        request.get_param<std::string>("user_agent", user_agent_);
    opts.render.timeout_ms = request.get_param<int>("timeout_ms", timeout_ms_);
    opts.render.virtual_time_budget_ms = request.get_param<int>(
        "virtual_time_budget_ms", virtual_time_budget_ms_);
    if (request.has_param("window_width")) {
        opts.render.window_width =
            request.get_param<int>("window_width", opts.render.window_width);
    }
    if (request.has_param("window_height")) {
        opts.render.window_height =
            request.get_param<int>("window_height", opts.render.window_height);
    }
    opts.max_tree_depth =
        request.get_param<int>("max_tree_depth", max_tree_depth_);
    opts.max_text_chars =
        request.get_param<int>("max_text_chars", max_text_chars_);
    opts.keep_raw_html = request.get_param<bool>("keep_html", false);
    return opts;
}

AgentResult SiteParserAgent::handle_parse(const AgentRequest& request) {
    const std::string url = request.get_param<std::string>("url", "");
    if (url.empty()) return AgentResult::error("URL is empty");

    const auto opts = build_options(request);
    site_parser::ParseResult parsed = site_parser::parse_url(url, opts);
    if (!parsed.ok) {
        return AgentResult::error("Parse failed: " + parsed.error);
    }

    const std::string id = site_parser::Store::instance().put(parsed);

    nlohmann::json out = parsed.summary_json();
    out["id"] = id;
    out["stored"] = true;

    const bool include_text = request.get_param<bool>("include_text", false);
    const bool include_structure = request.get_param<bool>("include_structure", false);
    const bool include_console = request.get_param<bool>("include_console", false);
    if (include_text) out["text"] = parsed.text;
    if (include_structure) out["structure"] = parsed.structure;
    if (include_console) out["console"] = console_to_json(parsed.console);

    if (context_) {
        context_->info(name(), "Parsed " + url + " -> " + id +
                                   " (text=" + std::to_string(parsed.text.size()) +
                                   ", console=" + std::to_string(parsed.console.size()) + ")");
        // Дублируем краткую сводку в состояние агентов — это второй,
        // «дешёвый» путь для тех, кто не знает про Store.
        context_->set_state("site_parser/last", out);
        context_->set_state("site_parser/last_id", nlohmann::json(id));
    }
    return AgentResult::success(out);
}

namespace {

// Загружает результат из Store по key (или последний) и проверяет, что он есть.
bool load_stored(const AgentRequest& request, nlohmann::json& out,
                 std::string& error) {
    std::string key = request.get_param<std::string>("key", "");
    if (key.empty()) key = request.get_param<std::string>("id", "");
    if (key.empty()) key = request.get_param<std::string>("url", "");

    auto& store = site_parser::Store::instance();
    if (key.empty()) {
        out = store.latest();
    } else {
        out = store.get(key);
    }
    if (out.is_null() || !out.is_object()) {
        error = key.empty() ? "No parsed pages stored yet"
                            : "Not found: " + key;
        return false;
    }
    return true;
}

} // namespace

AgentResult SiteParserAgent::handle_get(const AgentRequest& request) {
    nlohmann::json full;
    std::string error;
    if (!load_stored(request, full, error)) return AgentResult::error(error);

    const bool include_text = request.get_param<bool>("include_text", true);
    const bool include_structure = request.get_param<bool>("include_structure", false);
    const bool include_console = request.get_param<bool>("include_console", true);
    const bool include_html = request.get_param<bool>("include_html", false);

    nlohmann::json out = nlohmann::json::object();
    for (const char* k : {"ok", "id", "url", "final_url", "title", "description",
                          "lang", "created_at_ms", "used_headless",
                          "text_length", "console_count", "headings_count",
                          "links_count", "images_count", "error"}) {
        if (full.contains(k)) out[k] = full[k];
    }
    if (include_text && full.contains("text")) out["text"] = full["text"];
    if (include_structure && full.contains("structure")) {
        out["structure"] = full["structure"];
    }
    if (include_console && full.contains("console")) out["console"] = full["console"];
    if (include_html && full.contains("html")) out["html"] = full["html"];
    return AgentResult::success(out);
}

AgentResult SiteParserAgent::handle_list(const AgentRequest& request) {
    const int limit = request.get_param<int>("limit", 50);
    auto arr = site_parser::Store::instance().list(limit);
    nlohmann::json out;
    out["count"] = static_cast<int>(arr.size());
    out["items"] = std::move(arr);
    return AgentResult::success(out);
}

AgentResult SiteParserAgent::handle_latest(const AgentRequest& request) {
    auto latest = site_parser::Store::instance().latest();
    if (latest.is_null()) return AgentResult::not_found("No parsed pages stored yet");
    return AgentResult::success(latest);
}

AgentResult SiteParserAgent::handle_content(const AgentRequest& request) {
    nlohmann::json full;
    std::string error;
    if (!load_stored(request, full, error)) return AgentResult::error(error);

    nlohmann::json out;
    out["id"] = full.value("id", "");
    out["url"] = full.value("url", "");
    out["title"] = full.value("title", "");
    out["text"] = full.value("text", "");
    out["text_length"] = static_cast<int>(out["text"].get<std::string>().size());
    return AgentResult::success(out);
}

AgentResult SiteParserAgent::handle_structure(const AgentRequest& request) {
    nlohmann::json full;
    std::string error;
    if (!load_stored(request, full, error)) return AgentResult::error(error);

    nlohmann::json out;
    out["id"] = full.value("id", "");
    out["url"] = full.value("url", "");
    out["title"] = full.value("title", "");
    out["structure"] = full.value("structure", nlohmann::json::object());
    return AgentResult::success(out);
}

AgentResult SiteParserAgent::handle_console(const AgentRequest& request) {
    nlohmann::json full;
    std::string error;
    if (!load_stored(request, full, error)) return AgentResult::error(error);

    nlohmann::json msgs = full.value("console", nlohmann::json::array());
    int errors = 0;
    int warnings = 0;
    for (const auto& m : msgs) {
        const std::string level = m.value("level", "");
        if (level == "ERROR") ++errors;
        else if (level == "WARNING") ++warnings;
    }

    nlohmann::json out;
    out["id"] = full.value("id", "");
    out["url"] = full.value("url", "");
    out["count"] = static_cast<int>(msgs.size());
    out["errors"] = errors;
    out["warnings"] = warnings;
    out["messages"] = std::move(msgs);

    const bool include_raw = request.get_param<bool>("include_raw", false);
    if (include_raw && full.contains("console_raw")) {
        out["raw"] = full["console_raw"];
    }
    return AgentResult::success(out);
}

AgentResult SiteParserAgent::handle_available(const AgentRequest& request) {
    headless_browser::RenderOptions opts;
    opts.browser_path =
        request.get_param<std::string>("browser_path", browser_path_);
    nlohmann::json out;
    out["browser_path"] = opts.browser_path;
    out["available"] = headless_browser::available(opts);
    return AgentResult::success(out);
}

AgentResult SiteParserAgent::handle_clear(const AgentRequest& request) {
    auto& store = site_parser::Store::instance();
    const std::size_t before = store.size();
    store.clear();
    nlohmann::json out;
    out["cleared"] = static_cast<int>(before);
    return AgentResult::success(out);
}

} // namespace agents
