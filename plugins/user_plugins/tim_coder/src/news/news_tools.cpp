// news_tools.cpp — предметные инструменты агента News Rewriter.
//
// Живут рядом с копией ядра tim_coder (src/agent_core), но реализуются здесь:
// им нужны ConfigStore, Worker и host API плагина. Это единственное место,
// где агент МЕНЯЕТ состояние плагина, поэтому все изменения проходят через
// ConfigStore::patch (та же нормализация, что у форм UI).
#include "news_tools.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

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
        worker->post(Command{CmdType::RunNow});
        return ok("ok: обход поставлен в очередь");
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
    return ok(r.dump());
}

// --- recon ----------------------------------------------------------------

std::string snapshot_dir() { return recon_dir(agent_bridge::agent_root()); }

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
    out["suggestions"] = sugg;
    out["how_to_apply"] =
        "Обсуди с пользователем; после явного согласия примени исправления "
        "(settings_set для rewrite/sink/network, extraction_save для "
        "strategy/маркеров) и повтори diagnose для проверки.";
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

// Готовая статья без источника (копирайт): пишем её в активный приёмник.
// confirm=false только показывает, что произойдёт: публикация без согласия
// пользователя запрещена правилами агента.
NewsToolReply tool_publish_article(const Json& a) {
    ConfigStore* store = store_or_null();
    if (!store) return fail("error: config store is not initialized");
    const Config cfg = store->get();

    const std::string title = arg_string(a, "title");
    const std::string body = arg_string(a, "body");
    if (title.empty()) return fail("error: 'title' is required");
    if (body.empty()) return fail("error: 'body' is required");
    const bool confirm = arg_bool(a, "confirm", false);

    Article art;
    const std::string image = arg_string(a, "image");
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
        "status возвращает состояние воркера и последние задачи.",
        R"({"type":"object","properties":{"action":{"type":"string","enum":["run","stop","status"]}},"required":["action"]})");

    add("page_fetch",
        "Загрузить страницу-источник и сохранить снапшот для разведки. "
        "Обычный HTTP; render=true принудительно рендерит через headless "
        "Chromium (для SPA/динамических сайтов). Возвращает snapshot_id.",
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

    add("publish_article",
        "Опубликовать ГОТОВУЮ статью без источника (копирайт) в активный "
        "приёмник. confirm=false (по умолчанию) только показывает план и "
        "ничего не пишет; confirm=true пишет после согласия пользователя. "
        "image может быть URL или локальным путём (WordPress-приёмник читает "
        "локальный файл). status по умолчанию из профиля (обычно draft).",
        R"({"type":"object","properties":{"title":{"type":"string"},"body":{"type":"string","description":"текст или лёгкий markdown"},"image":{"type":"string","description":"URL или локальный путь иллюстрации"},"url":{"type":"string","description":"канонический URL статьи, необязательно"},"status":{"type":"string","description":"draft|publish|pending|private"},"focus_keyword":{"type":"string"},"meta_description":{"type":"string"},"seo_title":{"type":"string"},"confirm":{"type":"boolean","description":"true = реально записать в приёмник"},"force":{"type":"boolean","description":"переиздать, даже если индекс считает дубликатом"}},"required":["title","body"]})");

    return arr.dump();
}

NewsToolReply execute_news_tool(const std::string& name,
                                const std::string& args_json) {
    const Json a = args_object(args_json);
    if (name == "settings_get") return tool_settings_get(a);
    if (name == "settings_set") return tool_settings_set(a);
    if (name == "sources") return tool_sources(a);
    if (name == "crawl") return tool_crawl(a);
    if (name == "page_fetch") return tool_page_fetch(a);
    if (name == "source_probe") return tool_source_probe(a);
    if (name == "page_report") return tool_page_report(a);
    if (name == "page_search") return tool_page_search(a);
    if (name == "extraction_test") return tool_extraction_test(a);
    if (name == "extraction_save") return tool_extraction_save(a);
    if (name == "diagnose") return tool_diagnose(a);
    if (name == "rewrite_preview") return tool_rewrite_preview(a);
    if (name == "sink_check") return tool_sink_check(a);
    if (name == "publish_article") return tool_publish_article(a);
    return {};
}

} // namespace news_rewriter
