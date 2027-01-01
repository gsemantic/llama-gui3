// news_tools.cpp — предметные инструменты агента News Rewriter.
//
// Живут рядом с копией ядра tim_coder (src/agent_core), но реализуются здесь:
// им нужны ConfigStore, Worker и host API плагина. Это единственное место,
// где агент МЕНЯЕТ состояние плагина, поэтому все изменения проходят через
// ConfigStore::patch (та же нормализация, что у форм UI).
#include "news_tools.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include "agent_bridge.h"
#include "config_store.h"
#include "dotenv.h"
#include "extractor.h"
#include "fetcher.h"
#include "nr_json.h"
#include "recon.h"
#include "rewriter.h"
#include "sink.h"
#include "worker.h"

namespace news_rewriter {
namespace {

Json args_object(const std::string& raw) {
    bool ok = false;
    std::string err;
    Json j = Json::parse(raw, &ok, &err);
    return (ok && j.is_object()) ? j : Json::object();
}

std::string arg_string(const Json& a, const char* key,
                       const std::string& def = {}) {
    return a.get(key).as_string(def);
}

int64_t arg_int(const Json& a, const char* key, int64_t def = 0) {
    return a.get(key).as_int(def);
}

bool arg_bool(const Json& a, const char* key, bool def = false) {
    return a.get(key).as_bool(def);
}

NewsToolReply ok(std::string text) { return {true, false, std::move(text)}; }
NewsToolReply fail(std::string text) { return {true, true, std::move(text)}; }

ConfigStore* store_or_null() { return agent_bridge::config_store(); }

// Синхронизирует конфигурацию воркера с ConfigStore: инструменты агента
// (sources/settings/extraction) меняют только ConfigStore, а фоновый воркер
// держит свой снимок config_. Без этого изменения (в т.ч. включение источника)
// не попадают в обход, и воркер продолжает работать по старым данным.
static void sync_worker_config(ConfigStore* store) {
    Worker* w = agent_bridge::worker();
    if (w && store) w->set_config(store->get());
}

// Секреты (пароли приложений, API-ключи) модели не показываем: она может
// менять их через settings_set, но не должна видеть значения в контексте.
// Одна функция на чтение и на ответ об изменении: иначе один из путей
// однажды забудет маскировку.
void redact_secrets(Json& cfg) {
    Json sink = cfg.get("sink");
    if (!sink.is_object()) return;
    Json params = sink.get("params");
    if (!params.is_object()) return;
    bool redacted = false;
    for (const char* key : {"app_password", "api_key", "password"}) {
        if (params.contains(key) && !params.get(key).as_string().empty()) {
            params[key] = "***";
            redacted = true;
        }
    }
    if (redacted) {
        sink["params"] = params;
        cfg["sink"] = sink;
    }
}

// Лог для Sink-ов: в консоль хоста, если он есть, иначе в stderr.
LogFn host_log() {
    return [](const std::string& msg) {
        LlamaPluginHost* host = agent_bridge::host();
        const LlamaHostApi* api = agent_bridge::api();
        if (host && api && api->log) {
            api->log(host, LLAMA_LOG_INFO, msg.c_str());
        } else {
            std::fprintf(stderr, "%s\n", msg.c_str());
        }
    };
}

// --- settings_get ---------------------------------------------------------

NewsToolReply tool_settings_get(const Json& a) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    Json cfg = store->as_json();
    redact_secrets(cfg);

    const std::string section = arg_string(a, "section");
    if (section.empty()) return ok(cfg.dump());
    if (!cfg.contains(section)) {
        std::string available;
        for (const std::string& k : cfg.keys()) {
            if (!available.empty()) available += ", ";
            available += k;
        }
        return fail("error: unknown section '" + section +
                    "'; available: " + available);
    }
    return ok(cfg.get(section).dump());
}

// --- settings_set ---------------------------------------------------------

NewsToolReply tool_settings_set(const Json& a) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Json& patch = a.get("patch");
    if (!patch.is_object()) {
        return fail("error: 'patch' must be an object, e.g. "
                    "{\"patch\":{\"rewrite\":{\"language\":\"ru\"}}}");
    }
    std::string error;
    std::vector<std::string> changed;
    if (!store->patch(patch, &error, &changed)) {
        return fail("error: " + (error.empty() ? "patch rejected" : error));
    }
    sync_worker_config(store);

    Json r = Json::object();
    r["ok"] = true;
    Json keys = Json::array();
    Json summary = Json::object();
    const Json after = store->as_json();
    for (const std::string& k : changed) {
        keys.push(k);
        summary[k] = after.get(k);
    }
    redact_secrets(summary);
    r["changed"] = keys;
    r["config"] = summary;
    if (changed.empty()) r["note"] = "no values changed";
    return ok(r.dump());
}

// --- sources --------------------------------------------------------------

bool valid_source_type(const std::string& t) {
    return t == "rss" || t == "atom" || t == "page" || t == "article";
}

Json source_object(const Json& in) {
    Json s = Json::object();
    s["url"] = arg_string(in, "url");
    std::string type = arg_string(in, "type", "page");
    if (type.empty()) type = "page";
    s["type"] = type;
    s["enabled"] = arg_bool(in, "enabled", true);
    s["preview"] = arg_bool(in, "preview", false);
    const int64_t hl = arg_int(in, "headless_enabled", -1);
    if (hl >= 0) s["headless_enabled"] = hl;
    const std::string ua = arg_string(in, "user_agent");
    if (!ua.empty()) s["user_agent"] = ua;
    const std::string eh = arg_string(in, "extra_headers");
    if (!eh.empty()) s["extra_headers"] = eh;
    const std::string pr = arg_string(in, "proxy");
    if (!pr.empty()) s["proxy"] = pr;
    Json ex = Json::object();
    const Json& ein = in.get("extract");
    ex["title_marker"] = arg_string(ein, "title_marker");
    ex["body_marker"] = arg_string(ein, "body_marker");
    s["extract"] = ex;
    return s;
}

Json sources_with_index(const Json& sources) {
    Json out = Json::array();
    if (!sources.is_array()) return out;
    for (std::size_t i = 0; i < sources.size(); ++i) {
        Json s = sources[i];
        if (s.is_object()) s["index"] = static_cast<int64_t>(i);
        out.push(s);
    }
    return out;
}

NewsToolReply tool_sources(const Json& a) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");

    const Json cfg = store->as_json();
    const Json sources = cfg.get("sources");
    const std::string action = arg_string(a, "action", "list");

    if (action == "list") return ok(sources_with_index(sources).dump());

    if (action == "add") {
        const std::string url = arg_string(a, "url");
        if (url.empty()) return fail("error: 'url' is required for add");
        const std::string type = arg_string(a, "type", "page");
        if (!valid_source_type(type)) {
            return fail("error: type must be rss|atom|page|article");
        }
        Json next = Json::array();
        if (sources.is_array()) {
            for (std::size_t i = 0; i < sources.size(); ++i) next.push(sources[i]);
        }
        next.push(source_object(a));
        Json patch = Json::object();
        patch["sources"] = next;
        std::string error;
        if (!store->patch(patch, &error)) return fail("error: " + error);
        sync_worker_config(store);
        return ok("ok: source added; sources now: " +
                  std::to_string(next.size()) + "\n" +
                  sources_with_index(next).dump());
    }

    if (action == "update" || action == "remove") {
        if (!sources.is_array() || sources.empty()) {
            return fail("error: there are no sources");
        }
        int64_t index = arg_int(a, "index", -1);
        if (index < 0) {
            const std::string url = arg_string(a, "url");
            if (!url.empty()) {
                for (std::size_t i = 0; i < sources.size(); ++i) {
                    if (sources[i].get("url").as_string() == url) {
                        index = static_cast<int64_t>(i);
                        break;
                    }
                }
            }
        }
        if (index < 0 || index >= static_cast<int64_t>(sources.size())) {
            return fail("error: source not found; pass 'index' (0-based) or an "
                        "existing 'url'");
        }

        Json next = Json::array();
        for (std::size_t i = 0; i < sources.size(); ++i) {
            if (static_cast<int64_t>(i) != index) {
                next.push(sources[i]);
                continue;
            }
            if (action == "remove") continue;

            Json s = sources[i];
            if (a.contains("url")) s["url"] = arg_string(a, "url");
            if (a.contains("type")) {
                const std::string type = arg_string(a, "type");
                if (!valid_source_type(type)) {
                    return fail("error: type must be rss|atom|page|article");
                }
                s["type"] = type;
            }
            if (a.contains("enabled")) s["enabled"] = arg_bool(a, "enabled", true);
            if (a.contains("preview")) s["preview"] = arg_bool(a, "preview", false);
            if (a.contains("headless_enabled")) {
                const int64_t hl = arg_int(a, "headless_enabled", -1);
                if (hl >= 0) s["headless_enabled"] = hl;
                else if (s.contains("headless_enabled")) {
                    Json cleaned = Json::object();
                    for (const std::string& k : s.keys()) {
                        if (k != "headless_enabled") cleaned[k] = s.get(k);
                    }
                    s = cleaned;
                }
            }
            if (a.contains("user_agent")) {
                const std::string ua = arg_string(a, "user_agent");
                if (ua.empty() && s.contains("user_agent")) {
                    Json cleaned = Json::object();
                    for (const std::string& k : s.keys()) {
                        if (k != "user_agent") cleaned[k] = s.get(k);
                    }
                    s = cleaned;
                } else if (!ua.empty()) {
                    s["user_agent"] = ua;
                }
            }
            if (a.contains("extra_headers")) {
                const std::string eh = arg_string(a, "extra_headers");
                if (eh.empty() && s.contains("extra_headers")) {
                    Json cleaned = Json::object();
                    for (const std::string& k : s.keys()) {
                        if (k != "extra_headers") cleaned[k] = s.get(k);
                    }
                    s = cleaned;
                } else if (!eh.empty()) {
                    s["extra_headers"] = eh;
                }
            }
            if (a.contains("proxy")) {
                const std::string pr = arg_string(a, "proxy");
                if (pr.empty() && s.contains("proxy")) {
                    Json cleaned = Json::object();
                    for (const std::string& k : s.keys()) {
                        if (k != "proxy") cleaned[k] = s.get(k);
                    }
                    s = cleaned;
                } else if (!pr.empty()) {
                    s["proxy"] = pr;
                }
            }
            if (a.contains("extract")) {
                Json ex = s.get("extract");
                if (!ex.is_object()) ex = Json::object();
                const Json& ein = a.get("extract");
                if (ein.contains("title_marker"))
                    ex["title_marker"] = arg_string(ein, "title_marker");
                if (ein.contains("body_marker"))
                    ex["body_marker"] = arg_string(ein, "body_marker");
                s["extract"] = ex;
            }
            next.push(s);
        }

        Json patch = Json::object();
        patch["sources"] = next;
        std::string error;
        if (!store->patch(patch, &error)) return fail("error: " + error);
        sync_worker_config(store);
        return ok("ok: source " + std::string(action == "remove" ? "removed" : "updated") +
                  "; sources now: " + std::to_string(next.size()) + "\n" +
                  sources_with_index(next).dump());
    }

    return fail("error: unknown action '" + action +
                "'; use list|add|update|remove");
}

// --- crawl ----------------------------------------------------------------

NewsToolReply tool_crawl(const Json& a) {
    Worker* worker = agent_bridge::worker();
    if (!worker) return fail("error: worker is not initialized");

    const std::string action = arg_string(a, "action", "status");
    if (action == "run") {
        if (ConfigStore* store = store_or_null()) {
            worker->set_config(store->get());
        }
        worker->post(Command{CmdType::RunNow});
        return ok("ok: обход поставлен в очередь");
    }
    if (action == "reload") {
        if (ConfigStore* store = store_or_null()) {
            worker->set_config(store->get());
        }
        const Config c = worker->get_config();
        Json r = Json::object();
        r["ok"] = true;
        r["reloaded"] = true;
        r["schedule_minutes"] = c.schedule_minutes;
        r["max_items_per_source"] = c.max_items_per_source;
        r["max_age_hours"] = c.max_age_hours;
        Json srcs = Json::array();
        for (const auto& s : c.sources) {
            Json j = Json::object();
            j["url"] = s.url;
            j["type"] = s.type;
            j["enabled"] = s.enabled;
            srcs.push(j);
        }
        r["sources"] = srcs;
        return ok(r.dump());
    }
    if (action == "stop") {
        worker->post(Command{CmdType::Stop});
        return ok("ok: запрошена остановка обхода");
    }
    if (action != "status") {
        return fail("error: unknown action '" + action + "'; use run|stop|status");
    }

    const WorkerState st = worker->snapshot();
    Json r = Json::object();
    r["ok"] = true;
    r["worker_active"] = st.worker_active;
    r["running"] = st.running;
    r["scheduled"] = st.scheduled;
    r["next_run_in_seconds"] = st.next_run_in_seconds;
    r["pending_tasks"] = st.pending_tasks;
    r["done_count"] = st.done_count;
    r["error_count"] = st.error_count;
    r["last_message"] = st.last_message;
    r["proposal_active"] = st.proposal_active;
    Json articles = Json::array();
    const std::size_t kMaxArticles = 20;
    for (std::size_t i = 0; i < st.articles.size() && i < kMaxArticles; ++i) {
        const auto& av = st.articles[i];
        Json j = Json::object();
        j["url"] = av.url;
        j["source"] = av.source;
        j["title"] = av.title;
        j["status"] = task_status_name(av.status);
        if (!av.error.empty()) j["error"] = av.error;
        articles.push(j);
    }
    r["articles"] = articles;

    // Эффективный конфиг воркера + проверка синхронизации с ConfigStore.
    // tim_helper может сразу увидеть, что воркер работает по устаревшему
    // снимку (например, источник только что включили, но воркер его не видит).
    const Config wcfg = worker->get_config();
    Json wsrcs = Json::array();
    for (const auto& s : wcfg.sources) {
        Json j = Json::object();
        j["url"] = s.url;
        j["enabled"] = s.enabled;
        wsrcs.push(j);
    }
    r["worker_sources"] = wsrcs;
    r["worker_schedule_minutes"] = wcfg.schedule_minutes;

    bool in_sync = true;
    if (ConfigStore* store = store_or_null()) {
        const Json scfg = store->as_json();
        const Json ssrcs = scfg.get("sources");
        if (ssrcs.is_array() && ssrcs.size() == wsrcs.size()) {
            for (std::size_t i = 0; i < ssrcs.size(); ++i) {
                if (ssrcs[i].get("url").as_string() !=
                        wsrcs[i].get("url").as_string() ||
                    ssrcs[i].get("enabled").as_bool(true) !=
                        wsrcs[i].get("enabled").as_bool(true)) {
                    in_sync = false;
                    break;
                }
            }
        } else {
            in_sync = false;
        }
        if (scfg.get("schedule_minutes").as_int(0) != wcfg.schedule_minutes)
            in_sync = false;
    }
    r["config_in_sync"] = in_sync;
    return ok(r.dump());
}

// --- recon ----------------------------------------------------------------

std::string snapshot_dir() { return recon_dir(agent_bridge::agent_root()); }

NewsToolReply tool_worker_log(const Json& a) {
    Worker* worker = agent_bridge::worker();
    if (!worker) return fail("error: worker is not initialized");
    std::size_t n = static_cast<std::size_t>(arg_int(a, "limit", 50));
    if (n == 0) n = 50;
    const std::string pattern = arg_string(a, "pattern");
    const std::string source = arg_string(a, "source");

    // Берём больше строк, чтобы после фильтрации осталось достаточно.
    std::size_t fetch = pattern.empty() && source.empty() ? n : 200;
    if (fetch < n) fetch = n;
    std::vector<std::string> logs = worker->recent_logs(fetch);

    // Фильтрация по подстроке (регистронезависимо).
    auto contains_ci = [](const std::string& hay, const std::string& needle) {
        if (needle.empty()) return true;
        std::string h = hay, nd = needle;
        std::transform(h.begin(), h.end(), h.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        std::transform(nd.begin(), nd.end(), nd.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        return h.find(nd) != std::string::npos;
    };

    std::vector<std::string> filtered;
    for (const auto& l : logs) {
        if (!contains_ci(l, pattern)) continue;
        if (!source.empty() && !contains_ci(l, source)) continue;
        filtered.push_back(l);
    }
    if (filtered.size() > n) {
        // Оставляем последние n после фильтрации.
        filtered.erase(filtered.begin(), filtered.end() - n);
    }

    Json r = Json::object();
    r["ok"] = true;
    r["count"] = static_cast<int>(filtered.size());
    r["total_fetched"] = static_cast<int>(logs.size());
    Json arr = Json::array();
    for (const auto& l : filtered) arr.push(l);
    r["logs"] = arr;
    return ok(r.dump());
}

NewsToolReply tool_page_fetch(const Json& a) {
    const std::string url = arg_string(a, "url");
    if (url.empty()) return fail("error: 'url' is required");
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");

    Config cfg = store->get();
    NetworkConfig net = cfg.network;
    if (arg_bool(a, "render", false)) net.headless_enabled = true;

    Fetcher fetcher;
    if (!fetcher.init()) {
        return fail("error: HTTP client is unavailable (libcurl not found)");
    }
    const FetchResult r = fetcher.fetch(url, "page", net);
    if (!r.ok) {
        return fail("error: fetch failed: " +
                    (r.error.empty() ? std::string("unknown error") : r.error));
    }

    ReconMeta meta;
    if (!recon_save(snapshot_dir(), url, r.final_url, r.html, r.used_headless,
                    &meta)) {
        return fail("error: cannot save page snapshot to " + snapshot_dir());
    }

    Json out = Json::object();
    out["ok"] = true;
    out["snapshot_id"] = meta.id;
    out["url"] = meta.url;
    out["final_url"] = meta.final_url;
    out["bytes"] = meta.bytes;
    out["http_status"] = r.http_status;
    out["headless"] = r.used_headless;
    out["headless_attempted"] = r.headless_attempted;
    if (r.headless_attempted && !r.headless_error.empty())
        out["headless_error"] = r.headless_error;
    out["thin_content"] = headless_browser::is_thin_content(r.html);
    out["hint"] = "call page_report with this snapshot_id to see structure";
    return ok(out.dump());
}

// --- source_probe ---------------------------------------------------------

// Один адрес → что это: лента, страница-список или отдельная статья.
// Сеть делает Fetcher (тот же, что у обхода), разбор структуры — recon.
NewsToolReply tool_source_probe(const Json& a) {
    const std::string url = arg_string(a, "url");
    if (url.empty()) return fail("error: 'url' is required");

    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Config cfg = store->get();
    NetworkConfig net = cfg.network;
    if (arg_bool(a, "render", false)) net.headless_enabled = true;

    Fetcher fetcher;
    if (!fetcher.init()) {
        return fail("error: HTTP client is unavailable (libcurl not found)");
    }

    const auto short_text = [](const std::string& s, std::size_t n) {
        return s.size() <= n ? s : s.substr(0, n) + "…";
    };

    Json out = Json::object();
    out["url"] = url;

    // 1) Пробуем как ленту: Fetcher сам разберёт RSS/Atom или найдёт
    // <link rel=alternate> в HTML-странице.
    const FetchResult feed = fetcher.fetch(url, "rss", net);
    if (feed.ok && !feed.items.empty()) {
        out["kind"] = "feed";
        out["suggested_type"] = "rss";
        out["final_url"] = feed.final_url;
        out["items_total"] = static_cast<int64_t>(feed.items.size());
        Json sample = Json::array();
        const std::size_t limit = std::min<std::size_t>(feed.items.size(), 10);
        for (std::size_t i = 0; i < limit; ++i) {
            Json it = Json::object();
            it["title"] = short_text(feed.items[i].title, 160);
            it["link"] = feed.items[i].link;
            if (!feed.items[i].pub_date.empty())
                it["pub_date"] = feed.items[i].pub_date;
            sample.push(it);
        }
        out["items"] = sample;
        out["hint"] = "это лента: sources add с type=rss";
        return ok(out.dump());
    }

    // 2) Не лента: забираем как обычную страницу и смотрим структуру.
    const FetchResult page = fetcher.fetch(url, "page", net);
    if (!page.ok) {
        return fail("error: fetch failed: " +
                    (page.error.empty() ? std::string("unknown error")
                                        : page.error));
    }
    ReconMeta meta;
    if (!recon_save(snapshot_dir(), url, page.final_url, page.html,
                    page.used_headless, &meta)) {
        return fail("error: cannot save page snapshot to " + snapshot_dir());
    }
    const std::string final_url =
        page.final_url.empty() ? url : page.final_url;
    const Json report = recon_report(page.html, final_url, SourceExtract{});
    const bool listing = report.get("list_detected").as_bool(false);

    out["kind"] = listing ? "listing" : "article";
    out["suggested_type"] = listing ? "page" : "article";
    out["snapshot_id"] = meta.id;
    out["final_url"] = final_url;
    out["list_detected"] = listing;
    out["title"] = report.get("title").as_string("");
    out["headless"] = page.used_headless;
    out["headless_attempted"] = page.headless_attempted;
    if (page.headless_attempted && !page.headless_error.empty())
        out["headless_error"] = page.headless_error;
    out["thin_content"] = headless_browser::is_thin_content(page.html);
    out["items_total"] = report.get("items_total").as_int(0);

    const Json& cands = report.get("candidates");
    if (cands.is_array()) {
        Json brief = Json::array();
        for (std::size_t i = 0; i < cands.size() && i < 5; ++i) {
            Json c = Json::object();
            c["strategy"] = cands[i].get("strategy");
            c["title"] = cands[i].get("title");
            c["body_chars"] = cands[i].get("body_chars");
            c["image"] = cands[i].get("image");
            brief.push(c);
        }
        out["candidates"] = brief;
    }
    out["hint"] = listing
        ? "это страница-список/анонсов: sources add с type=page"
        : "это отдельная статья: sources add с type=article; схему проверь extraction_test";
    return ok(out.dump());
}

bool load_snapshot(const std::string& id, std::string* html, ReconMeta* meta,
                   NewsToolReply* error) {
    if (!recon_load(snapshot_dir(), id, html, meta)) {
        if (error)
            *error = fail("error: snapshot not found (id='" + id +
                          "'); call page_fetch first");
        return false;
    }
    return true;
}

SourceExtract extract_from_args(const Json& a,
                                const std::vector<SourceConfig>& sources) {
    SourceExtract ex;
    const int64_t index = arg_int(a, "source_index", -1);
    if (index >= 0 && index < static_cast<int64_t>(sources.size()))
        ex = sources[static_cast<std::size_t>(index)].extract;
    if (a.contains("title_marker"))
        ex.title_marker = arg_string(a, "title_marker");
    if (a.contains("body_marker"))
        ex.body_marker = arg_string(a, "body_marker");
    auto override_str = [&a](const char* key, std::string& field) {
        if (a.contains(key)) field = arg_string(a, key);
    };
    override_str("title_selector", ex.title_selector);
    override_str("body_selector", ex.body_selector);
    override_str("body_end_selector", ex.body_end_selector);
    override_str("image_selector", ex.image_selector);
    override_str("author_selector", ex.author_selector);
    override_str("date_selector", ex.date_selector);
    override_str("remove_selectors", ex.remove_selectors);
    return ex;
}

NewsToolReply tool_page_report(const Json& a) {
    std::string html;
    ReconMeta meta;
    NewsToolReply err;
    if (!load_snapshot(arg_string(a, "snapshot_id"), &html, &meta, &err)) return err;

    ConfigStore* store = store_or_null();
    const Config cfg = store ? store->get() : default_config();
    const SourceExtract ex = extract_from_args(a, cfg.sources);

    Json report =
        recon_report(html, meta.final_url.empty() ? meta.url : meta.final_url, ex);
    report["snapshot_id"] = meta.id;
    report["headless"] = meta.headless;
    report["thin_content"] = headless_browser::is_thin_content(html);
    return ok(report.dump());
}

NewsToolReply tool_page_search(const Json& a) {
    std::string html;
    ReconMeta meta;
    NewsToolReply err;
    if (!load_snapshot(arg_string(a, "snapshot_id"), &html, &meta, &err)) return err;

    const std::string pattern = arg_string(a, "pattern");
    if (pattern.empty()) return fail("error: 'pattern' is required");
    bool found = false;
    const Json matches = recon_search(
        html, pattern, static_cast<int>(arg_int(a, "context", 120)),
        static_cast<int>(arg_int(a, "limit", 20)), &found);

    Json out = Json::object();
    out["snapshot_id"] = meta.id;
    out["pattern"] = pattern;
    out["found"] = found;
    out["matches"] = matches;
    return ok(out.dump());
}

NewsToolReply tool_extraction_test(const Json& a) {
    std::string html;
    ReconMeta meta;
    NewsToolReply err;
    if (!load_snapshot(arg_string(a, "snapshot_id"), &html, &meta, &err)) return err;

    ConfigStore* store = store_or_null();
    const Config cfg = store ? store->get() : default_config();
    const SourceExtract ex = extract_from_args(a, cfg.sources);
    const int strategy = static_cast<int>(arg_int(a, "strategy", -1));

    Json res = recon_test_extraction(
        html, meta.final_url.empty() ? meta.url : meta.final_url, ex, strategy);
    res["snapshot_id"] = meta.id;
    return ok(res.dump());
}

NewsToolReply tool_extraction_save(const Json& a) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");

    Json cfg = store->as_json();
    Json sources = cfg.get("sources");
    if (!sources.is_array() || sources.empty())
        return fail("error: there are no sources");

    int64_t index = arg_int(a, "index", -1);
    if (index < 0) {
        const std::string url = arg_string(a, "url");
        if (!url.empty()) {
            for (std::size_t i = 0; i < sources.size(); ++i) {
                if (sources[i].get("url").as_string() == url) {
                    index = static_cast<int64_t>(i);
                    break;
                }
            }
        }
    }
    if (index < 0 || index >= static_cast<int64_t>(sources.size())) {
        return fail("error: source not found; pass 'index' (0-based) or 'url'");
    }

    Json s = sources[static_cast<std::size_t>(index)];
    Json ex = s.get("extract");
    if (!ex.is_object()) ex = Json::object();
    if (a.contains("title_marker")) ex["title_marker"] = a.get("title_marker");
    if (a.contains("body_marker")) ex["body_marker"] = a.get("body_marker");
    if (a.contains("strategy")) ex["strategy"] = arg_int(a, "strategy", -1);
    for (const char* key : {"title_selector", "body_selector",
                            "body_end_selector", "image_selector",
                            "author_selector", "date_selector",
                            "remove_selectors"}) {
        if (a.contains(key)) ex[key] = a.get(key);
    }
    s["extract"] = ex;
    if (a.contains("preview")) s["preview"] = arg_bool(a, "preview", false);
    if (a.contains("enabled")) s["enabled"] = arg_bool(a, "enabled", true);
    sources[static_cast<std::size_t>(index)] = s;

    Json patch = Json::object();
    patch["sources"] = sources;
    std::string error;
    if (!store->patch(patch, &error))
        return fail("error: " + (error.empty() ? "patch rejected" : error));
    sync_worker_config(store);

    Json out = Json::object();
    out["ok"] = true;
    out["source"] = s;
    out["note"] = "схема сохранена в источнике; следующий обход использует её";
    return ok(out.dump());
}

// --- diagnose -------------------------------------------------------------

// Диагностика по жалобе словами («неверная обложка», «короткий рерайт»,
// «тащит рекламу»): собирает доказательства текущей схемой и НЕ меняет
// настройки. Исправления агент предлагает и применяет только после согласия.
NewsToolReply tool_diagnose(const Json& a) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Config cfg = store->get();

    const int64_t source_index = arg_int(a, "source_index", -1);
    if (source_index >= static_cast<int64_t>(cfg.sources.size()))
        return fail("error: source_index out of range; call sources list");
    std::string url = arg_string(a, "url");
    SourceExtract ex;
    if (source_index >= 0) {
        ex = cfg.sources[static_cast<std::size_t>(source_index)].extract;
        if (url.empty())
            url = cfg.sources[static_cast<std::size_t>(source_index)].url;
    }
    if (a.contains("title_marker")) ex.title_marker = arg_string(a, "title_marker");
    if (a.contains("body_marker")) ex.body_marker = arg_string(a, "body_marker");
    if (a.contains("strategy")) ex.strategy = static_cast<int>(arg_int(a, "strategy", -1));

    std::string snapshot_id = arg_string(a, "snapshot_id");
    if (snapshot_id.empty()) {
        if (url.empty())
            return fail("error: укажи source_index, url или snapshot_id");
        Json fetch_args = Json::object();
        fetch_args["url"] = url;
        fetch_args["render"] = arg_bool(a, "render", false);
        const NewsToolReply fr = tool_page_fetch(fetch_args);
        if (fr.is_error) return fr;
        bool pok = false;
        std::string perr;
        const Json fj = Json::parse(fr.text, &pok, &perr);
        if (!pok) return fail("error: internal: page_fetch returned invalid JSON");
        snapshot_id = fj.get("snapshot_id").as_string();
    }

    std::string html;
    ReconMeta meta;
    NewsToolReply err;
    if (!load_snapshot(snapshot_id, &html, &meta, &err)) return err;
    const std::string page_url = meta.final_url.empty() ? meta.url : meta.final_url;

    Json out = recon_diagnose(html, page_url, ex);
    out["snapshot_id"] = meta.id;
    if (source_index >= 0) out["source_index"] = source_index;
    if (!url.empty()) out["source_url"] = url;

    // Настройки рерайта, которые влияют на «короткий рерайт» и мусор в тексте.
    const RewriteConfig& rw = cfg.rewrite;
    Json rjs = Json::object();
    rjs["language"] = rw.language;
    rjs["tone"] = rw.tone;
    rjs["max_words"] = rw.max_words;
    rjs["max_input_chars"] = rw.max_input_chars;
    rjs["seo_enabled"] = rw.seo.enabled;
    out["rewrite_settings"] = rjs;

    Json sugg = out.get("suggestions");
    if (!sugg.is_array()) sugg = Json::array();
    const int64_t body_chars = out.get("current").get("body_chars").as_int(0);
    if (rw.max_words <= 0) {
        sugg.push("max_words=0 (без ограничения): модель вправе писать коротко; "
                  "предложи целевой объём (например 400)");
    } else if (rw.max_words < 200) {
        sugg.push("max_words=" + std::to_string(rw.max_words) +
                  " мал для новости: предложи увеличить");
    }
    if (rw.max_input_chars > 0 && body_chars > rw.max_input_chars) {
        sugg.push("тело статьи (" + std::to_string(body_chars) +
                  " символов) длиннее max_input_chars (" +
                  std::to_string(rw.max_input_chars) +
                  ") — хвост обрезается перед LLM");
    }
    if (rw.prompt_template.find("реклам") == std::string::npos &&
        rw.prompt_template.find("Реклам") == std::string::npos) {
        sugg.push("в prompt_template нет правила убирать рекламу и служебные "
                  "вставки из результата");
    }
    // Подсказка про headless: если контент пустой/тонкий, а headless выключен.
    // Мeta.thin заполняется в recon_save при html.size() < 200 — это консервативная
    // оценка; точное значение проверяем по самому html.
    if (!cfg.network.headless_enabled && (meta.thin || html.size() < 200)) {
        std::string hl_sugg = "страница вернула пустой/очень короткий ответ (" +
                  std::to_string(html.size()) + " байт) — вероятно, сайт "
                  "блокирует HTTP-запросы. Варианты обхода для этого источника:\n"
                  "- sources update index={index} headless_enabled=1 — "
                  "рендер через headless-браузер (исполняет JS)\n"
                  "- sources update index={index} user_agent=\"<строка>\" — "
                  "другой User-Agent (напр. от мобильного браузера)\n"
                  "- sources update index={index} extra_headers=\"Cookie: …\" — "
                  "добавить куки/реферер\n"
                  "Либо глобально: settings_set "
                  "{\"network\":{\"headless_enabled\":true}}";
        if (source_index >= 0) {
            const std::string idx_str = std::to_string(source_index);
            for (std::size_t p = hl_sugg.find("{index}"); p != std::string::npos;
                 p = hl_sugg.find("{index}", p + idx_str.size())) {
                hl_sugg.replace(p, 7, idx_str);
            }
        } else {
            for (std::size_t p = hl_sugg.find("{index}"); p != std::string::npos;
                 p = hl_sugg.find("{index}", p + 5)) {
                hl_sugg.replace(p, 7, "<N>");
            }
        }
        sugg.push(hl_sugg);
    }
    out["suggestions"] = sugg;
    out["how_to_apply"] =
        "Обсуди с пользователем; после явного согласия примени исправления "
        "(settings_set для rewrite/sink/network, extraction_save для "
        "strategy/маркеров, sources update для per-source network/headless) "
        "и повтори diagnose для проверки.";
    return ok(out.dump());
}

// --- rewrite preview / sink check -----------------------------------------

std::string cap_text(const std::string& s, std::size_t n) {
    if (s.size() <= n) return s;
    return s.substr(0, n) + "…";
}

// Прогон рерайта для снапшота без записи в приёмник. LLM зовётся тем же
// блокирующим путём хоста, что и в worker: инструменты агента выполняются
// после завершения потока ответа, поэтому вложенный вызов не конкурирует
// со стримингом самого агента.
NewsToolReply tool_rewrite_preview(const Json& a) {
    std::string html;
    ReconMeta meta;
    NewsToolReply err;
    if (!load_snapshot(arg_string(a, "snapshot_id"), &html, &meta, &err)) return err;

    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Config cfg = store->get();

    const SourceExtract ex = extract_from_args(a, cfg.sources);
    const std::string url = meta.final_url.empty() ? meta.url : meta.final_url;
    const ExtractedArticle art =
        extract_page_by_strategy(html, url, ex, ex.strategy);
    if (art.body.empty()) {
        return fail("error: не удалось извлечь текст статьи из снапшота " +
                    meta.id + " (попробуй extraction_test с другой схемой)");
    }

    LlamaPluginHost* host = agent_bridge::host();
    const LlamaHostApi* api = agent_bridge::api();
    if (!host || !api || !api->llm_complete)
        return fail("error: LLM недоступен в хосте");
    if (api->llm_is_connected && api->llm_is_connected(host) != 1)
        return fail("error: LLM не подключён (нет активного сервера/облака)");

    Article src;
    src.url = url;
    src.title_original = art.title;
    src.body_original = art.body;
    src.language = cfg.rewrite.language;

    const LlmFn llm = [host, api](const std::string& system,
                                  const std::string& user,
                                  std::string& response,
                                  std::string& error) -> bool {
        char* out = nullptr;
        const int rc = api->llm_complete_ex
            ? api->llm_complete_ex(host, system.c_str(), user.c_str(), &out)
            : api->llm_complete(host, (system + "\n\n" + user).c_str(), &out);
        if (rc != 1 || !out) {
            if (out) {
                error = out;
                api->free_string(host, out);
            } else {
                error = "LLM вернул ошибку (код " + std::to_string(rc) + ")";
            }
            return false;
        }
        response = out;
        api->free_string(host, out);
        return true;
    };

    const RewriteResult rr = rewrite_article(
        src, cfg.rewrite, build_role_prompt(cfg.rewrite), llm);

    Json out = Json::object();
    out["ok"] = rr.ok;
    out["snapshot_id"] = meta.id;
    out["source_title"] = cap_text(art.title, 200);
    out["source_chars"] = static_cast<int64_t>(art.body.size());
    if (!rr.ok) {
        out["error"] = rr.error;
        return ok(out.dump());
    }
    out["title"] = rr.title;
    out["body"] = cap_text(rr.body, 4000);
    out["body_chars"] = static_cast<int64_t>(rr.body.size());
    out["note"] = "предпросмотр рерайта: в приёмник ничего не сохранено, SEO не запускалось";
    return ok(out.dump());
}

// Проверка активного приёмника теми же путями, что и реальная публикация.
NewsToolReply tool_sink_check(const Json&) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Config cfg = store->get();
    const SinkConfig& sink = cfg.sink;

    Json out = Json::object();
    out["sink_type"] = sink.type;

    if (sink.type == "wordpress") {
        const std::string site_url = sink.params.get("site_url").as_string();
        if (site_url.empty())
            return fail("error: sink.params.site_url не задан");
        std::string user = sink.params.get("username").as_string();
        std::string pass = sink.params.get("app_password").as_string();
        const std::string env_path = agent_bridge::data_root() + "/.env";
        if (user.empty()) user = dotenv_read(env_path, kNewsRewriterWpUser);
        if (pass.empty()) pass = dotenv_read(env_path, kNewsRewriterWpPass);
        if (user.empty() || pass.empty()) {
            return fail("error: нет учётных данных WP: задай username/"
                        "app_password в профиле или .env (" + env_path + ")");
        }
        const std::string res =
            wordpress_check_connection(site_url, user, pass);
        const bool good = res.rfind("OK", 0) == 0;
        out["ok"] = good;
        out["site_url"] = site_url;
        out["result"] = res;
        return {true, !good, out.dump()};
    }

    if (sink.type == "http") {
        const std::string url = sink.params.get("url").as_string();
        if (url.empty()) return fail("error: sink.params.url не задан");
        out["ok"] = true;
        out["url"] = url;
        out["note"] = "HTTP-приёмник настроен; реальная отправка не выполнялась";
        return ok(out.dump());
    }

    // local_file: проверяем, что каталог существует или создаётся.
    std::string dir = sink.output_dir;
    if (dir.empty()) dir = agent_bridge::data_root() + "/articles";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    out["ok"] = !ec;
    out["dir"] = dir;
    if (ec) out["error"] = ec.message();
    return {true, ec ? true : false, out.dump()};
}

// Быстрый перебор User-Agent для обхода антибот-защиты.
// Берёт URL, пробует несколько популярных UA-строк и возвращает,
// какие дали контент, а какие — пустой/тонкий ответ.
// render=true пробует каждый UA через headless-браузер.
// tor=true пробует через Tor SOCKS5 (127.0.0.1:9050).

namespace {

// Проверка, запущен ли Tor (пытается TCP-connect к 127.0.0.1:9050).
bool tor_is_running() {
    const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return false;
    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(9050);
    addr.sin_addr.s_addr = ::inet_addr("127.0.0.1");
    const int rc = ::connect(sock, reinterpret_cast<struct sockaddr*>(&addr),
                             sizeof(addr));
    ::close(sock);
    return rc == 0;
}

// Определяет, как запускать Tor в этой системе. Пробует распространённые
// команды, возвращает первую рабочую (или пустую строку).
// Результат кешируется в файл, чтобы не перебирать при каждом вызове.
std::string detect_tor_command() {
    // Сначала проверяем кеш.
    const std::string cache_path = agent_bridge::agent_root() + "/tor_cmd.txt";
    {
        FILE* f = std::fopen(cache_path.c_str(), "r");
        if (f) {
            char buf[256] = {};
            if (std::fgets(buf, sizeof(buf), f)) {
                std::fclose(f);
                std::string cmd(buf);
                while (!cmd.empty() && (cmd.back() == '\n' || cmd.back() == '\r'))
                    cmd.pop_back();
                if (!cmd.empty()) return cmd;
            }
            std::fclose(f);
        }
    }

    // Пробуем детектить init-систему. `/proc/1/comm` — самый надёжный признак.
    auto init_name = []() -> std::string {
        FILE* f = std::fopen("/proc/1/comm", "r");
        if (!f) return "";
        char buf[64] = {};
        if (std::fgets(buf, sizeof(buf), f)) {
            std::fclose(f);
            for (char& c : buf) { if (c == '\n') { c = 0; break; } }
            return buf;
        }
        std::fclose(f);
        return "";
    };

    // Какая команда какой init-системе соответствует.
    struct TorCandidate {
        const char* init_indicator;  // подстрока из /proc/1/comm
        const char* bin_check;       // проверка `which bin_check`
        const char* start_cmd;       // команда запуска (без sudo — добавим ниже)
    };
    static const TorCandidate kCandidates[] = {
        {"systemd",   "systemctl", "systemctl start tor"},
        {"openrc",    "rc-service","rc-service tor start"},
        {"runit",     "sv",        "sv start tor"},
        {nullptr,     "systemctl", "systemctl start tor"}, // fallback: systemd
        {nullptr,     "rc-service","rc-service tor start"},
        {nullptr,     "sv",        "sv start tor"},
        {nullptr,     "tor",       ""},  // tor напрямую — команда пустая
    };

    const std::string init = init_name();
    std::string found_cmd;
    bool found_tor_bin = false; // для fallback «просто tor»

    for (const auto& cand : kCandidates) {
        // Если есть указание на init — проверяем совпадение.
        if (cand.init_indicator &&
            init.find(cand.init_indicator) == std::string::npos) {
            continue;
        }
        // Проверяем, есть ли бинарник.
        if (cand.bin_check && *cand.bin_check) {
            const std::string which = "which " + std::string(cand.bin_check) +
                                      " 2>/dev/null";
            FILE* w = popen(which.c_str(), "r");
            if (!w) continue;
            char wbuf[256] = {};
            const bool has_bin = std::fgets(wbuf, sizeof(wbuf), w) != nullptr;
            pclose(w);
            if (!has_bin) continue;
        }
        // Если команда не пустая — нашли.
        if (*cand.start_cmd) {
            found_cmd = cand.start_cmd;
            break;
        }
        // Пустая команда = просто `tor` (напрямую). Проверяем, есть ли `tor`.
        if (cand.bin_check && std::string(cand.bin_check) == "tor") {
            found_tor_bin = true;
        }
    }

    if (found_cmd.empty() && found_tor_bin) {
        // tor напрямую: запускаем в фоне и запоминаем как "tor".
        // Команда запуска — просто "tor", без sudo (если не root).
        found_cmd = "tor";
    }

    // Кешируем результат, чтобы не перебирать при каждом вызове.
    if (!found_cmd.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(agent_bridge::agent_root(), ec);
        FILE* f = std::fopen(cache_path.c_str(), "w");
        if (f) {
            std::fputs(found_cmd.c_str(), f);
            std::fclose(f);
        }
    }
    return found_cmd;
}

// Диалог с пользователем через host API: показывает окно с сообщением
// и полем ввода (password=1 скрывает ввод). Пустая строка = отмена.
std::string user_dialog(const char* title, const std::string& message,
                        bool password) {
    LlamaPluginHost* host = agent_bridge::host();
    const LlamaHostApi* api = agent_bridge::api();
    if (!host || !api) return "";
    if (offsetof(LlamaHostApi, dialog_input) > (size_t)api->size) return "";
    if (!api->dialog_input) return "";

    struct DialogState {
        std::mutex mtx;
        std::condition_variable cv;
        std::string text;
        bool done = false;
    };
    auto state = std::make_shared<DialogState>();
    auto* holder = new std::shared_ptr<DialogState>(state);

    api->dialog_input(host, title, message.c_str(), "",
                      password ? 1 : 0,
                      [](void* ud, const char* text) {
                          auto* h = static_cast<std::shared_ptr<DialogState>*>(ud);
                          {
                              std::lock_guard<std::mutex> lk((*h)->mtx);
                              (*h)->text = text ? text : "";
                              (*h)->done = true;
                          }
                          (*h)->cv.notify_one();
                          delete h;
                      }, holder);

    std::unique_lock<std::mutex> lk(state->mtx);
    state->cv.wait_for(lk, std::chrono::minutes(3),
                       [&] { return state->done; });
    return state->text;
}

} // namespace
NewsToolReply tool_test_ua(const Json& a) {
    const std::string url = arg_string(a, "url");
    if (url.empty()) return fail("error: 'url' is required");
    const bool use_headless = arg_bool(a, "render", false);
    const bool use_tor = arg_bool(a, "tor", false);
    const int64_t start_index = arg_int(a, "index", 0);

    // Режим Tor: проверяем, запущен ли, при необходимости включаем.
    if (use_tor) {
        if (!tor_is_running()) {
            // Определяем, как запускать Tor в этой системе (init-система).
            std::string cmd_to_run = detect_tor_command();

            // Если команда не найдена — сообщаем и просим пользователя.
            if (cmd_to_run.empty()) {
                const std::string manual = user_dialog(
                    "Tor не найден",
                    "Не удалось определить способ запуска Tor "
                    "(ни systemctl, ни rc-service, ни sv, ни tor не найдены).\n"
                    "Если знаешь команду — введи её (например: "
                    "\"systemctl start tor\"), иначе оставь пустым для отмены:",
                    false);
                if (manual.empty()) {
                    return ok(R"({"ok":false,"tor":"no_start_command","hint":""
                        "Команда запуска Tor не определена. Запусти Tor вручную "
                        "и повтори test_ua tor=true"})");
                }
                cmd_to_run = manual;
                // Сохраняем введённую команду в кеш, чтобы использовать в следующий раз.
                const std::string cache_path = agent_bridge::agent_root() + "/tor_cmd.txt";
                std::error_code ec;
                std::filesystem::create_directories(agent_bridge::agent_root(), ec);
                FILE* cf = std::fopen(cache_path.c_str(), "w");
                if (cf) { std::fputs(cmd_to_run.c_str(), cf); std::fclose(cf); }
            }

            // Диалог: сообщаем, какую команду нашли, и просим подтвердить.
            const std::string prompt =
                "Найдена команда запуска Tor:\n  " + cmd_to_run +
                "\n\nTor SOCKS5 (127.0.0.1:9050) не отвечает.\n"
                "Запустить Tor?";
            const std::string answer = user_dialog("Запуск Tor", prompt, false);
            std::string ans = answer;
            while (!ans.empty() && (ans.back() == '\r' || ans.back() == '\n' ||
                                     ans.back() == ' '))
                ans.pop_back();
            std::transform(ans.begin(), ans.end(), ans.begin(),
                           [](unsigned char c) { return std::tolower(c); });
            if (ans.empty() ||
                (ans != "y" && ans != "yes" && ans != "да" && ans != "д")) {
                return ok(R"({"ok":false,"tor":"cancelled","hint":""
                    "Tor не запущен. Запусти вручную и повтори test_ua tor=true""
                    "})");
            }

            // Для команд, запускаемых без sudo (например голый "tor"),
            // не запрашиваем пароль; для сервисных — запрашиваем.
            // Пользователь мог ввести команду с "sudo " — учитываем это.
            std::string run_cmd = cmd_to_run;
            if (run_cmd.rfind("sudo ", 0) == 0) run_cmd = run_cmd.substr(5);
            const bool needs_sudo =
                run_cmd.rfind("systemctl", 0) == 0 ||
                run_cmd.rfind("rc-service", 0) == 0 ||
                run_cmd.rfind("sv", 0) == 0;

            std::string sudo_pw;
            if (needs_sudo) {
                sudo_pw = user_dialog(
                    "Пароль sudo",
                    "Требуется sudo для: " + run_cmd + "\n"
                    "Введи пароль:",
                    true);
                if (sudo_pw.empty()) {
                    Json e = Json::object();
                    e["ok"] = false;
                    e["tor"] = "no_password";
                    e["hint"] = "Пароль не введён. Запусти Tor вручную: sudo " +
                                 run_cmd;
                    return ok(e.dump());
                }
            }

            // Запускаем Tor. Для сервисных команд — sudo -S, для прямой
            // команды (tor) — в фоне через nohup, иначе popen будет
            // ждать вечно.
            int rc = 0;
            if (needs_sudo) {
                const std::string full = "sudo -S sh -c '" + run_cmd + "'";
                FILE* pipe = popen(full.c_str(), "w");
                if (!pipe) {
                    Json e = Json::object();
                    e["ok"] = false;
                    e["tor"] = "start_failed";
                    e["hint"] = "Не удалось запустить Tor. Запусти вручную: sudo " +
                                 run_cmd;
                    return ok(e.dump());
                }
                fwrite(sudo_pw.c_str(), 1, sudo_pw.size(), pipe);
                fwrite("\n", 1, 1, pipe);
                rc = pclose(pipe);
            } else {
                // Прямой запуск "tor" в фоне (nohup + &), не блокируя агента.
                const std::string full = "nohup " + run_cmd +
                                         " >/dev/null 2>&1 &";
                rc = system(full.c_str());
            }
            if (rc != 0) {
                Json e = Json::object();
                e["ok"] = false;
                e["tor"] = "start_failed";
                e["hint"] = "Tor не запустился. Запусти вручную команду выше "
                            "и повтори test_ua tor=true";
                return ok(e.dump());
            }

            // Ждём немного, пока Tor поднимется.
            for (int attempt = 0; attempt < 10; ++attempt) {
                if (tor_is_running()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
            }
            if (!tor_is_running()) {
                Json e = Json::object();
                e["ok"] = false;
                e["tor"] = "not_ready";
                e["start_command"] = cmd_to_run;
                e["hint"] = "Tor запущен, но ещё не принял соединение. "
                            "Попробуй test_ua tor=true ещё раз через несколько секунд";
                return ok(e.dump());
            }
        }
        // Tor работает — делаем фетч через SOCKS5.
        ConfigStore* store = store_or_null();
        if (!store) return fail("error: config store is not initialized");
        Config cfg = store->get();
        NetworkConfig net = cfg.network;
        net.proxy = "socks5://127.0.0.1:9050";
        if (use_headless) net.headless_enabled = true;

        Fetcher fetcher;
        if (!fetcher.init())
            return fail("error: HTTP client unavailable");
        const FetchResult r = fetcher.fetch(url, "page", net);

        Json out = Json::object();
        out["tor"] = true;
        out["url"] = url;
        out["ok"] = r.ok;
        out["http_status"] = r.http_status;
        out["bytes"] = static_cast<int64_t>(r.html.size());
        out["thin_content"] = headless_browser::is_thin_content(r.html);
        out["headless"] = r.used_headless;
        out["headless_attempted"] = r.headless_attempted;
        if (!r.headless_error.empty())
            out["headless_error"] = r.headless_error;
        if (!r.ok) out["error"] = r.error;

        const bool has_content = r.ok && r.html.size() >= 200 &&
                                !headless_browser::is_thin_content(r.html);
        if (has_content) {
            out["hint"] = "Tor сработал. Сохрани per-source: "
                          "sources update index={N} "
                          "proxy=\"socks5://127.0.0.1:9050\"";
        } else {
            out["hint"] = "Tor не помог — сайт блокирует и Tor-ноды.";
        }
        return ok(out.dump());
    }

    // Обычный режим (без Tor): перебор User-Agent.
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Config cfg = store->get();

    // Набор User-Agent строк. Пробуем ПО ОДНОМУ за вызов, останавливаемся
    // при первом успехе — чтобы не банили за перебор.
    static const char* kTestUAs[] = {
        "Mozilla/5.0 (compatible; Googlebot/2.1; +http://www.google.com/bot.html)",
        "Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/131.0.6778 Mobile Safari/537.36",
        "Mozilla/5.0 (iPhone; CPU iPhone OS 17_0 like Mac OS X) "
        "AppleWebKit/605.1.15 (KHTML, like Gecko) Version/17.0 Mobile/15E148 Safari/604.1",
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
        "(KHTML, like Gecko) Chrome/120.0.0.0 Safari/537.36",
        nullptr, // место для UA из профиля (последний — baseline)
    };
    static const int kUaCount = 5;

    Fetcher fetcher;
    if (!fetcher.init())
        return fail("error: HTTP client unavailable");

    Json results = Json::array();
    int best_idx = -1;

    // Начинаем с start_index, идём по кругу.
    for (int i = static_cast<int>(start_index); i < kUaCount; ++i) {
        NetworkConfig net = cfg.network;
        if (use_headless) net.headless_enabled = true;
        // kTestUAs[4] = nullptr → оставляем UA из профиля (baseline).
        const char* ua_str = (i < 4) ? kTestUAs[i] : nullptr;
        if (ua_str) net.user_agent = ua_str;

        // Имя UA для отчёта.
        std::string label;
        switch (i) {
            case 0: label = "Googlebot"; break;
            case 1: label = "Android Chrome Mobile"; break;
            case 2: label = "iPhone Safari Mobile"; break;
            case 3: label = "Desktop Chrome Win"; break;
            case 4: label = "(profile)"; break;
        }

        const FetchResult r = fetcher.fetch(url, "page", net);
        Json entry = Json::object();
        entry["index"] = i;
        entry["label"] = label;
        entry["user_agent"] = net.user_agent.substr(0, 100);
        entry["ok"] = r.ok;
        entry["http_status"] = r.http_status;
        entry["bytes"] = static_cast<int64_t>(r.html.size());
        entry["thin_content"] = headless_browser::is_thin_content(r.html);
        entry["headless"] = r.used_headless;
        entry["headless_attempted"] = r.headless_attempted;
        if (!r.headless_error.empty())
            entry["headless_error"] = r.headless_error;
        if (!r.ok)
            entry["error"] = r.error;

        const bool has_content = r.ok && r.html.size() >= 200 &&
                                 !headless_browser::is_thin_content(r.html);
        entry["has_content"] = has_content;

        results.push(entry);

        if (has_content && best_idx < 0) {
            best_idx = i;
            break;  // Нашли рабочий — стоп, чтобы не банили перебором.
        }
    }

    Json out = Json::object();
    out["url"] = url;
    out["results"] = results;
    out["next_index"] = (best_idx >= 0) ? -1 : static_cast<int64_t>(kUaCount);

    if (best_idx >= 0) {
        const Json& best = results[static_cast<std::size_t>(best_idx)];
        out["best"] = best.get("label").as_string();
        out["best_user_agent"] = best.get("user_agent").as_string();
        out["hint"] = "Найден рабочий User-Agent. Сохрани per-source: "
                      "sources update index={N} user_agent=\"...\"";
    } else {
        out["best"] = "none";
        if (start_index == 0) {
            out["hint"] = "Ни один UA не сработал. Попробуй test_ua с "
                          "render=true (headless + разные UA). Либо "
                          "нужны Cookie/Referer или Tor-прокси "
                          "(sources update index={N} proxy=\"socks5://127.0.0.1:9050\")";
        } else {
            out["hint"] = "Все варианты перебраны. Нужны Cookie, "
                          "Referer или Tor-прокси.";
        }
    }
    return ok(out.dump());
}

// Готовая статья без источника (копирайт): пишем её в активный приёмник.
// confirm=false только показывает, что произойдёт: публикация без согласия
// пользователя запрещена правилами агента.
NewsToolReply tool_publish_article(const Json& a) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Config cfg = store->get();

    std::string title = arg_string(a, "title");
    std::string body = arg_string(a, "body");
    std::string image = arg_string(a, "image");

    // snapshot_id: извлекаем title+body+image из снапшота. Это предпочтительный
    // способ — тело статьи может быть слишком большим для JSON-аргументов тула.
    const std::string sid = arg_string(a, "snapshot_id");
    if (!sid.empty()) {
        std::string html;
        ReconMeta meta;
        NewsToolReply err;
        if (!load_snapshot(sid, &html, &meta, &err)) return err;
        const std::string page_url = meta.final_url.empty() ? meta.url : meta.final_url;
        // Берём схему извлечения: из переданных параметров или глобальную.
        SourceExtract ex;
        if (a.contains("title_marker")) ex.title_marker = arg_string(a, "title_marker");
        if (a.contains("body_marker"))  ex.body_marker  = arg_string(a, "body_marker");
        const ExtractedArticle art = extract_page_by_strategy(html, page_url, ex, ex.strategy);
        if (title.empty()) title = art.title;
        if (body.empty())  body  = art.body;
        if (image.empty()) image = art.image;
    }

    if (title.empty()) return fail("error: 'title' is required (или snapshot_id)");
    if (body.empty())  return fail("error: 'body' is required (или snapshot_id)");
    const bool confirm = arg_bool(a, "confirm", true);  // true = писать сразу

    Article art;
    const std::string url = arg_string(a, "url");
    art.url = url.empty() ? "manual://" + sha256_hex(title).substr(0, 16) : url;
    art.id = sha256_hex(art.url);
    art.source = "agent";
    art.fetched_at = iso8601_now();
    art.title_original = title;
    art.title_rewritten = title;
    art.body_original = body;
    art.body_rewritten = body;
    art.language = cfg.rewrite.language;
    /* Локальный путь в source_image попал бы под resolve_url() и превратился
     * бы в «URL» от manual://…; картинку передаём приёмнику через
     * featured_image, а в Article храним только настоящий URL. */
    if (image.find("://") != std::string::npos) art.source_image = image;
    art.seo_focus_keyword = arg_string(a, "focus_keyword");
    art.seo_meta_description = arg_string(a, "meta_description");
    art.seo_title = arg_string(a, "seo_title");
    art.content_hash = sha256_hex(title + "\n" + body);

    Storage storage;
    SinkConfig sink_cfg = cfg.sink;
    const std::string data_root = agent_bridge::data_root();
    sink_cfg.data_dir =
        std::filesystem::path(data_root).parent_path().string();
    sink_cfg.params["taxonomy_auto_assign"] = cfg.rewrite.taxonomy.auto_assign;
    sink_cfg.params["internal_related_max"] = cfg.links.internal_related_max;
    if (!image.empty()) sink_cfg.params["featured_image"] = image;
    const std::string status = arg_string(a, "status");
    if (!status.empty()) sink_cfg.params["status"] = status;

    Json out = Json::object();
    out["ok"] = true;
    out["sink_type"] = sink_cfg.type;
    out["title"] = title;
    out["url"] = art.url;
    if (!image.empty()) out["image"] = image;
    out["status"] = sink_cfg.params.get("status").as_string("draft");

    if (!confirm) {
        out["preview"] = true;
        out["note"] =
            "ничего не записано; передай confirm=true после согласия пользователя";
        return ok(out.dump());
    }

    /* Каталоги создаются только на реальной записи: preview не должен
     * оставлять следов на диске. */
    const std::string storage_root =
        cfg.sink.output_dir.empty() ? data_root : cfg.sink.output_dir;
    if (!storage.init_root(storage_root)) {
        return fail("error: cannot initialize storage at " + storage_root);
    }
    out["storage_root"] = storage_root;
    out["local_article_path"] = storage.article_json_path(art);

    std::unique_ptr<Sink> sink =
        SinkRegistry::instance().create(sink_cfg, storage, host_log());
    if (!sink) return fail("error: unknown sink type: " + sink_cfg.type);

    if (!arg_bool(a, "force", false)) {
        // Как в worker: сначала реальное состояние приёмника, потом
        // локальный индекс. Иначе ручная статья задвоится на сайте.
        const Presence p = sink->presence(art);
        if (p == Presence::Present) {
            out["skipped"] = "already_in_sink";
            return ok(out.dump());
        }
        if (storage.is_duplicate(art)) {
            if (p == Presence::Absent) {
                storage.forget(art);
            } else {
                out["skipped"] = "duplicate";
                out["note"] =
                    "такая статья уже есть в индексе; force=true переиздаст";
                return ok(out.dump());
            }
        }
    }

    if (!sink->write(art)) {
        return fail("error: sink write failed (see host log)");
    }
    storage.mark_written(art);
    out["written"] = true;
    return ok(out.dump());
}

} // namespace

std::string news_tools_specs_json() {
    Json arr = Json::array();
    auto add = [&arr](const char* name, const char* description,
                      const char* parameters_json) {
        bool ok = false;
        std::string err;
        Json params = Json::parse(parameters_json, &ok, &err);
        Json e = Json::object();
        e["name"] = name;
        e["description"] = description;
        e["parameters"] = ok ? params : Json::object();
        arr.push(e);
    };

    add("settings_get",
        "Прочитать текущую конфигурацию плагина News Rewriter (или одну "
        "секцию). Всегда вызывай перед изменением, чтобы не выдумывать "
        "текущие значения.",
        R"({"type":"object","properties":{"section":{"type":"string","description":"sources|rewrite|sink|network|links|schedule_minutes|max_items_per_source|max_age_hours|max_retries"}}})");

    add("settings_set",
        "Частично изменить настройки плагина. patch сливается с текущим "
        "конфигом: вложенные объекты объединяются, массивы заменяются "
        "целиком. Пример: {\"patch\":{\"rewrite\":{\"language\":\"ru\","
        "\"tone\":\"деловой\",\"max_words\":400}}}.",
        R"({"type":"object","properties":{"patch":{"type":"object","description":"Часть конфигурации в форме config_to_json"}},"required":["patch"]})");

    add("sources",
        "Управление источниками обхода. action=list возвращает список с "
        "индексами; add добавляет {url,type,enabled,preview,extract}; update "
        "меняет поля источника по index или url; remove удаляет.",
        R"({"type":"object","properties":{"action":{"type":"string","enum":["list","add","update","remove"]},"index":{"type":"integer","description":"0-based индекс из list"},"url":{"type":"string"},"type":{"type":"string","enum":["rss","atom","page","article"]},"enabled":{"type":"boolean"},"preview":{"type":"boolean","description":"Показывать предпросмотр извлечения перед рерайтом"},"extract":{"type":"object","properties":{"title_marker":{"type":"string"},"body_marker":{"type":"string"}},"description":"Маркеры извлечения для type=page/article"}},"required":["action"]})");

    add("crawl",
        "Управление фоновым обходом: run запускает, stop останавливает, "
        "status возвращает состояние воркера и последние задачи, reload "
        "перезагружает конфиг воркера из ConfigStore.",
        R"({"type":"object","properties":{"action":{"type":"string","enum":["run","stop","status","reload"]}},"required":["action"]})");

    add("worker_log",
        "Последние сообщения фонового воркера (лог обхода): что он делал, "
        "почему пропустил источник/статью, ошибки sink/LLM. Используй для "
        "диагностики почему статья не появилась.",
        R"({"type":"object","properties":{"limit":{"type":"integer"},"pattern":{"type":"string"},"source":{"type":"string"}}})");

    add("page_fetch",
        "Загрузить страницу-источник и сохранить снапшот для разведки. "
        "Обычный HTTP; render=true принудительно рендерит через headless "
        "Chromium (для SPA/динамических сайтов). Возвращает snapshot_id, "
        "headless (true если контент получен через Chromium), "
        "headless_attempted (true если Chromium пробовался, но не дал "
        "контента) и headless_error (причина отказа headless).",
        R"({"type":"object","properties":{"url":{"type":"string"},"render":{"type":"boolean","description":"Принудительный headless-рендер, исполняет JS"}},"required":["url"]})");

    add("source_probe",
        "Определить, что находится по адресу: лента (RSS/Atom, в т.ч. найденная "
        "в HTML), страница-список/анонсов или отдельная статья. Возвращает "
        "kind, suggested_type, snapshot_id для HTML, число и примеры элементов "
        "ленты. Используй перед sources add, чтобы не угадывать type.",
        R"({"type":"object","properties":{"url":{"type":"string"},"render":{"type":"boolean","description":"headless-рендер для динамических страниц"}},"required":["url"]})");

    add("page_report",
        "Разобрать снапшот: заголовок, meta/og, headings, кандидаты извлечения "
        "текста/фото/автора, container_candidates (готовые CSS-селекторы "
        "контейнеров с метриками), признаки списка новостей, длины. HTML не "
        "возвращается — только компактный отчёт.",
        R"({"type":"object","properties":{"snapshot_id":{"type":"string","description":"id из page_fetch; пусто = последний"},"source_index":{"type":"integer","description":"взять схему источника"},"title_marker":{"type":"string"},"body_marker":{"type":"string"},"title_selector":{"type":"string","description":"CSS: напр. h1.entry-title"},"body_selector":{"type":"string","description":"CSS-контейнер текста, напр. div.article__body"},"body_end_selector":{"type":"string","description":"CSS-узел, где закончить тело"},"image_selector":{"type":"string","description":"CSS обложки; для meta[property=og:image] берётся content"},"author_selector":{"type":"string"},"date_selector":{"type":"string","description":"узел с datetime или текстом даты"},"remove_selectors":{"type":"string","description":"CSS через запятую: выбросить рекламу/виджеты из тела"}}})");

    add("page_search",
        "Найти подстроку в сохранённом DOM снапшота (регистронезависимо) и "
        "вернуть фрагменты с контекстом. Используй, когда отчёт не объясняет "
        "структуру: классы контейнеров, itemprop, id.",
        R"({"type":"object","properties":{"snapshot_id":{"type":"string"},"pattern":{"type":"string"},"context":{"type":"integer","description":"символов контекста, по умолчанию 120"},"limit":{"type":"integer","description":"максимум фрагментов, по умолчанию 20"}},"required":["pattern"]})");

    add("extraction_test",
        "Проверить схему извлечения на снапшоте: strategy из page_report или "
        "свои title_marker/body_marker. Возвращает извлечённые title/body/"
        "image/author, длину тела, превью и вердикт с причинами.",
        R"({"type":"object","properties":{"snapshot_id":{"type":"string"},"strategy":{"type":"integer","description":"id стратегии из page_report"},"title_marker":{"type":"string"},"body_marker":{"type":"string"},"source_index":{"type":"integer"}}})");

    add("extraction_save",
        "Сохранить проверенную схему извлечения в источник (по index или url): "
        "маркеры title/body и опционально preview/enabled. Вызывай только "
        "после успешного extraction_test.",
        R"({"type":"object","properties":{"index":{"type":"integer"},"url":{"type":"string"},"title_marker":{"type":"string"},"body_marker":{"type":"string"},"strategy":{"type":"integer","description":"id варианта из page_report или extraction_test; -1 = авто"},"title_selector":{"type":"string"},"body_selector":{"type":"string"},"body_end_selector":{"type":"string"},"image_selector":{"type":"string"},"author_selector":{"type":"string"},"date_selector":{"type":"string"},"remove_selectors":{"type":"string"},"preview":{"type":"boolean"},"enabled":{"type":"boolean"}}})");

    add("diagnose",
        "Диагностика источника по жалобе словами: что извлекается текущей "
        "схемой (полный текст), кандидаты обложки с причинами, рекламные/"
        "служебные строки, сравнение стратегий, настройки рерайта и подсказки. "
        "Ничего не меняет: сначала покажи пользователю причины и предложи "
        "исправления, применяй только после согласия.",
        R"({"type":"object","properties":{"source_index":{"type":"integer","description":"индекс из sources list"},"url":{"type":"string","description":"если не задан source_index"},"snapshot_id":{"type":"string","description":"разобрать готовый снапшот"},"render":{"type":"boolean","description":"headless-рендер при загрузке"},"title_marker":{"type":"string"},"body_marker":{"type":"string"},"strategy":{"type":"integer"}}})");

    add("rewrite_preview",
        "Прогнать рерайт для снапшота БЕЗ сохранения: извлекает статью, "
        "вызывает LLM с текущими настройками рерайта и возвращает "
        "переписанные title/body (превью). Тратит токены модели.",
        R"({"type":"object","properties":{"snapshot_id":{"type":"string"},"source_index":{"type":"integer"},"title_marker":{"type":"string"},"body_marker":{"type":"string"}}})");

    add("sink_check",
        "Проверить активный приёмник: WordPress (REST /users/me с application "
        "password), HTTP (задан ли URL) или local_file (каталог записи).",
        R"({"type":"object","properties":{}})");

    add("test_ua",
        "Быстрый перебор User-Agent строк для URL, который блокирует "
        "антибот. Пробует Googlebot, мобильные браузеры (Android/iOS), "
        "Desktop Chrome — по одному за вызов (index управляет шагом).\n"
        "tor=true — пробует через Tor SOCKS5 (127.0.0.1:9050). Если Tor "
        "не запущен — сам определит init-систему (systemctl / rc-service / "
        "sv / tor), спросит подтверждение и запустит (sudo-пароль через "
        "диалог); найденную команду закеширует в agent/tor_cmd.txt.\n"
        "render=true — пробует каждый UA ещё и через headless Chromium.",
        R"z({"type":"object","properties":{"url":{"type":"string"},"index":{"type":"integer","description":"с какого UA начать 0=Googlebot 1=Android 2=iOS 3=Desktop 4=profile"},"render":{"type":"boolean","description":"пробовать через headless-браузер"},"tor":{"type":"boolean","description":"пробовать через Tor SOCKS5"}},"required":["url"]})z");

    add("publish_article",
        "Опубликовать ГОТОВУЮ статью без источника (копирайт) в активный "
        "приёмник. ВАЖНО: не передавай тело статьи в аргументе body — "
        "длинный текст (кавычки, переносы) ломает JSON. Вместо этого "
        "используй snapshot_id: страница, из которой извлекутся title+body+image "
        "(по текущей схеме источника).\n"
        "confirm=true (по умолчанию) — пишет сразу. Для отмены передачи "
        "передай confirm=false (покажет план без записи). "
        "image может быть URL или локальным путём (WordPress-приёмник читает "
        "локальный файл). status по умолчанию из профиля (обычно draft).",
        R"json({"type":"object","properties":{)json"
        R"json("title":{"type":"string","description":"заголовок; если не указан — извлекается из snapshot_id"},)json"
        R"json("body":{"type":"string","description":"текст статьи (НЕ используй — передавай snapshot_id вместо body)"},)json"
        R"json("snapshot_id":{"type":"string","description":"снапшот page_fetch — из него извлекутся title+body+image по текущим настройкам"},)json"
        R"json("image":{"type":"string","description":"URL или локальный путь иллюстрации"},)json"
        R"json("url":{"type":"string","description":"канонический URL статьи, необязательно"},)json"
        R"json("status":{"type":"string","description":"draft|publish|pending|private"},)json"
        R"json("focus_keyword":{"type":"string"},"meta_description":{"type":"string"},"seo_title":{"type":"string"},)json"
        R"json("confirm":{"type":"boolean","description":"true (по умолч.) = пишет сразу; false = только план"},)json"
        R"json("force":{"type":"boolean","description":"переиздать, даже если индекс считает дубликатом"}})json");

    return arr.dump();
}

NewsToolReply execute_news_tool(const std::string& name,
                                const std::string& args_json) {
    const Json a = args_object(args_json);
    if (name == "settings_get") return tool_settings_get(a);
    if (name == "settings_set") return tool_settings_set(a);
    if (name == "sources") return tool_sources(a);
    if (name == "crawl") return tool_crawl(a);
    if (name == "worker_log") return tool_worker_log(a);
    if (name == "page_fetch") return tool_page_fetch(a);
    if (name == "source_probe") return tool_source_probe(a);
    if (name == "page_report") return tool_page_report(a);
    if (name == "page_search") return tool_page_search(a);
    if (name == "extraction_test") return tool_extraction_test(a);
    if (name == "extraction_save") return tool_extraction_save(a);
    if (name == "diagnose") return tool_diagnose(a);
    if (name == "rewrite_preview") return tool_rewrite_preview(a);
    if (name == "sink_check") return tool_sink_check(a);
    if (name == "test_ua") return tool_test_ua(a);
    if (name == "publish_article") return tool_publish_article(a);
    return {};
}

} // namespace news_rewriter
