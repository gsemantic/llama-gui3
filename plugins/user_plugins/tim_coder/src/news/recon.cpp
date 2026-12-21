// recon.cpp — снапшоты страниц и отчёт для агентской разведки структуры.
//
// Здесь нет хоста и сети: файлы + чистые преобразования HTML через extractor.
// Загрузку страницы делает инструмент page_fetch (news_tools.cpp), а этот
// модуль отвечает за то, чтобы разведка была повторяемой и тестируемой.
#include "recon.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "common.h"
#include "extractor.h"
#include "html_dom.h"

namespace fs = std::filesystem;

namespace news_rewriter {
namespace {

constexpr int kReconKeep = 40;

// Приведение к нижнему регистру без изменения длины строки: ASCII через
// tolower, кириллица (UTF-8, 2 байта) — точечно. Длина важна: смещения
// найденных фрагментов должны совпадать с исходным HTML.
std::string lower_text(std::string s) {
    for (std::size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            s[i] = static_cast<char>(std::tolower(c));
            ++i;
            continue;
        }
        // Кириллица: U+0410..U+041F (D0 90..9F) -> а..п (D0 B0..BF),
        // U+0420..U+042F (D0 A0..AF) -> р..я (D1 80..8F), Ё (D0 81) -> ё (D1 91).
        if (c == 0xD0 && i + 1 < s.size()) {
            const unsigned char n = static_cast<unsigned char>(s[i + 1]);
            if (n >= 0x90 && n <= 0x9F) {
                s[i + 1] = static_cast<char>(n + 0x20);
                i += 2;
                continue;
            }
            if (n >= 0xA0 && n <= 0xAF) {
                s[i] = static_cast<char>(0xD1);
                s[i + 1] = static_cast<char>(n - 0x20);
                i += 2;
                continue;
            }
            if (n == 0x81) {
                s[i] = static_cast<char>(0xD1);
                s[i + 1] = static_cast<char>(0x91);
                i += 2;
                continue;
            }
        }
        ++i;
    }
    return s;
}

std::size_t find_ci(const std::string& hay, const std::string& needle,
                    std::size_t pos = 0) {
    if (needle.empty()) return std::string::npos;
    const std::string h = lower_text(hay);
    const std::string n = lower_text(needle);
    return h.find(n, pos);
}

std::string clip(const std::string& s, std::size_t n) {
    if (s.size() <= n) return s;
    return s.substr(0, n) + "…";
}

std::string collapse_ws(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool space = false;
    for (char c : s) {
        const bool is_space = std::isspace(static_cast<unsigned char>(c)) != 0;
        if (is_space) {
            space = true;
            continue;
        }
        if (space && !out.empty()) out += ' ';
        space = false;
        out += c;
    }
    return out;
}

std::string read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool write_file(const std::string& path, const std::string& data) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << data;
    return static_cast<bool>(f);
}

// Значение атрибута тега: name="v" | name='v' | name=v.
std::string attr_value(const std::string& tag, const std::string& name) {
    std::size_t pos = 0;
    while (true) {
        const std::size_t at = find_ci(tag, name, pos);
        if (at == std::string::npos) return "";
        const std::size_t before = at == 0 ? 0 : at - 1;
        const bool left_ok =
            at == 0 || (!std::isalnum(static_cast<unsigned char>(tag[before])) &&
                        tag[before] != '-' && tag[before] != '_');
        std::size_t p = at + name.size();
        while (p < tag.size() && std::isspace(static_cast<unsigned char>(tag[p]))) ++p;
        if (left_ok && p < tag.size() && tag[p] == '=') {
            ++p;
            while (p < tag.size() && std::isspace(static_cast<unsigned char>(tag[p]))) ++p;
            if (p >= tag.size()) return "";
            const char quote = tag[p];
            if (quote == '"' || quote == '\'') {
                const std::size_t end = tag.find(quote, p + 1);
                if (end == std::string::npos) return tag.substr(p + 1);
                return tag.substr(p + 1, end - p - 1);
            }
            std::size_t end = p;
            while (end < tag.size() &&
                   !std::isspace(static_cast<unsigned char>(tag[end]))) {
                ++end;
            }
            return tag.substr(p, end - p);
        }
        pos = at + name.size();
    }
}

Json collect_meta(const std::string& html) {
    Json out = Json::object();
    // HTML в нижнем регистре считается ОДИН раз: find_ci на каждом шаге
    // пересоздавал бы копию всей страницы (O(n²) на мегабайтных DOM).
    const std::string lower = lower_text(html);
    std::size_t pos = 0;
    int count = 0;
    while (count < 40) {
        const std::size_t start = lower.find("<meta", pos);
        if (start == std::string::npos) break;
        const std::size_t end = html.find('>', start);
        if (end == std::string::npos) break;
        const std::string tag = html.substr(start, end - start + 1);
        std::string key = attr_value(tag, "property");
        if (key.empty()) key = attr_value(tag, "name");
        if (key.empty()) key = attr_value(tag, "http-equiv");
        const std::string content = attr_value(tag, "content");
        if (!key.empty() && !content.empty()) {
            out[lower_text(key)] = clip(content, 500);
            ++count;
        }
        pos = end + 1;
    }
    return out;
}

Json collect_headings(const std::string& html) {
    Json arr = Json::array();
    const std::string lower = lower_text(html);
    for (int level = 1; level <= 6 && arr.size() < 40; ++level) {
        const std::string open = "<h" + std::to_string(level);
        const std::string close = "</h" + std::to_string(level);
        std::size_t pos = 0;
        while (arr.size() < 40) {
            const std::size_t s = lower.find(open, pos);
            if (s == std::string::npos) break;
            const std::size_t after = s + open.size();
            if (after < html.size() && html[after] != '>' &&
                !std::isspace(static_cast<unsigned char>(html[after]))) {
                pos = after;
                continue;
            }
            const std::size_t gt = html.find('>', after);
            if (gt == std::string::npos) break;
            std::size_t e = lower.find(close, gt + 1);
            if (e == std::string::npos) e = html.size();
            const std::string text =
                collapse_ws(html_to_text(html.substr(gt + 1, e - gt - 1)));
            if (!text.empty()) {
                Json h = Json::object();
                h["level"] = level;
                h["text"] = clip(text, 160);
                arr.push(h);
            }
            pos = e + close.size();
        }
    }
    return arr;
}

Json article_summary(const ExtractedArticle& a) {
    Json o = Json::object();
    o["title"] = clip(a.title, 200);
    o["body_chars"] = static_cast<int64_t>(a.body.size());
    o["image"] = a.image;
    if (!a.author.empty()) o["author"] = a.author;
    if (a.published_at > 0) o["published_at"] = a.published_at;
    o["preview"] = clip(collapse_ws(a.body), 400);
    return o;
}

std::string make_id(const std::string& url) {
    static std::atomic<int> seq{0};
    const int n = seq.fetch_add(1);
    std::time_t t = std::time(nullptr);
    std::tm tm{};
    localtime_r(&t, &tm);
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    const std::string h = sha256_hex(url + "|" + stamp + "|" + std::to_string(n));
    return std::string(stamp) + "-" + h.substr(0, 8);
}

bool parse_meta_file(const std::string& path, ReconMeta* meta) {
    const std::string text = read_file(path);
    if (text.empty()) return false;
    bool ok = false;
    std::string err;
    const Json j = Json::parse(text, &ok, &err);
    if (!ok || !j.is_object()) return false;
    meta->id = j.get("id").as_string();
    meta->url = j.get("url").as_string();
    meta->final_url = j.get("final_url").as_string();
    meta->fetched_at = j.get("fetched_at").as_string();
    meta->bytes = static_cast<int>(j.get("bytes").as_int(0));
    meta->headless = j.get("headless").as_bool(false);
    meta->thin = j.get("thin").as_bool(false);
    meta->title = j.get("title").as_string();
    return true;
}

void prune_dir(const std::string& dir) {
    std::error_code ec;
    std::vector<std::string> ids;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file()) continue;
        if (e.path().extension() == ".html")
            ids.push_back(e.path().stem().string());
    }
    if (static_cast<int>(ids.size()) <= kReconKeep) return;
    std::sort(ids.begin(), ids.end());
    const int remove = static_cast<int>(ids.size()) - kReconKeep;
    for (int i = 0; i < remove; ++i) {
        fs::remove(fs::path(dir) / (ids[i] + ".html"), ec);
        fs::remove(fs::path(dir) / (ids[i] + ".json"), ec);
    }
}

std::string latest_id(const std::string& dir) {
    std::error_code ec;
    std::string best;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file() || e.path().extension() != ".html") continue;
        const std::string id = e.path().stem().string();
        if (id > best) best = id;
    }
    return best;
}

} // namespace

std::string recon_dir(const std::string& agent_root) {
    return (fs::path(agent_root) / "recon").string();
}

bool recon_save(const std::string& dir, const std::string& url,
                const std::string& final_url, const std::string& html,
                bool headless, ReconMeta* out_meta) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) return false;

    ReconMeta meta;
    meta.id = make_id(url);
    meta.url = url;
    meta.final_url = final_url.empty() ? url : final_url;
    meta.fetched_at = iso8601_now();
    meta.bytes = static_cast<int>(html.size());
    meta.headless = headless;
    meta.thin = html.size() < 200;  // точная оценка — у вызывающего (headless_browser)
    meta.title = "";

    const std::string html_path = (fs::path(dir) / (meta.id + ".html")).string();
    if (!write_file(html_path, html)) return false;

    Json j = Json::object();
    j["id"] = meta.id;
    j["url"] = meta.url;
    j["final_url"] = meta.final_url;
    j["fetched_at"] = meta.fetched_at;
    j["bytes"] = meta.bytes;
    j["headless"] = meta.headless;
    j["thin"] = meta.thin;
    j["title"] = meta.title;
    if (!write_file((fs::path(dir) / (meta.id + ".json")).string(), j.dump()))
        return false;

    prune_dir(dir);
    if (out_meta) *out_meta = meta;
    return true;
}

bool recon_load(const std::string& dir, const std::string& id, std::string* html,
                ReconMeta* meta) {
    std::string want = id;
    if (want.empty() || want == "latest") want = latest_id(dir);
    if (want.empty()) return false;

    const std::string html_path = (fs::path(dir) / (want + ".html")).string();
    const std::string text = read_file(html_path);
    if (text.empty()) return false;
    if (html) *html = text;
    if (meta) {
        *meta = ReconMeta{};
        meta->id = want;
        parse_meta_file((fs::path(dir) / (want + ".json")).string(), meta);
    }
    return true;
}

Json recon_list(const std::string& dir, int limit) {
    Json arr = Json::array();
    std::error_code ec;
    std::vector<std::string> ids;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.is_regular_file() && e.path().extension() == ".html")
            ids.push_back(e.path().stem().string());
    }
    std::sort(ids.begin(), ids.end(), std::greater<std::string>());
    const int cap = limit > 0 ? limit : 20;
    for (const std::string& id : ids) {
        if (static_cast<int>(arr.size()) >= cap) break;
        ReconMeta m;
        parse_meta_file((fs::path(dir) / (id + ".json")).string(), &m);
        Json o = Json::object();
        o["id"] = id;
        o["url"] = m.url;
        o["bytes"] = m.bytes;
        o["headless"] = m.headless;
        o["title"] = m.title;
        o["fetched_at"] = m.fetched_at;
        arr.push(o);
    }
    return arr;
}

namespace {

struct DomMetrics {
    std::size_t text = 0;
    std::size_t link = 0;
    int paragraphs = 0;
};

void compute_dom_metrics(const DomNode& n,
                         std::map<const DomNode*, DomMetrics>* out) {
    DomMetrics m;
    m.text = n.text.size();
    m.paragraphs = n.tag == "p" ? 1 : 0;
    for (const auto& c : n.children) {
        compute_dom_metrics(*c, out);
        const DomMetrics cm = out->at(c.get());
        m.text += cm.text;
        m.link += cm.link;
        m.paragraphs += cm.paragraphs;
    }
    if (n.tag == "a") m.link = m.text;
    (*out)[&n] = m;
}

bool candidate_tag_ok(const std::string& tag) {
    if (tag.empty()) return false;
    static const char* kSkip[] = {
        "html", "head", "script", "style", "noscript", "svg", "canvas",
        "template", "nav", "header", "footer", "aside", "form", "button",
        "select", "option", "a", "meta", "link"};
    for (const char* t : kSkip) {
        if (tag == t) return false;
    }
    return true;
}

bool selector_token_ok(const std::string& t) {
    if (t.empty()) return false;
    for (char c : t) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_')
            return false;
    }
    return true;
}

std::string selector_for(const DomNode& n) {
    std::string sel = n.tag;
    const std::string& id = n.attr("id");
    if (!id.empty() && selector_token_ok(id)) sel += "#" + id;
    std::istringstream cls(n.attr("class"));
    std::string tok;
    int added = 0;
    while (cls >> tok && added < 3) {
        if (!selector_token_ok(tok)) continue;
        sel += "." + tok;
        ++added;
    }
    return sel;
}

} // namespace

Json recon_container_candidates(const std::string& html, int limit) {
    const int cap = limit > 0 ? limit : 15;
    DomDocument doc = DomDocument::parse(html);
    std::map<const DomNode*, DomMetrics> metrics;
    compute_dom_metrics(*doc.root, &metrics);

    struct Cand {
        double score = 0.0;
        std::string selector;
        std::string tag;
        std::size_t text = 0;
        double density = 0.0;
        int paragraphs = 0;
        const DomNode* node = nullptr;
    };
    std::vector<Cand> cands;
    std::vector<const DomNode*> stack;
    stack.push_back(doc.root.get());
    while (!stack.empty()) {
        const DomNode* n = stack.back();
        stack.pop_back();
        for (const auto& c : n->children) stack.push_back(c.get());
        if (!candidate_tag_ok(n->tag)) continue;
        const DomMetrics m = metrics[n];
        if (m.text < 200) continue;
        const double density = m.text
            ? static_cast<double>(m.link) / static_cast<double>(m.text) : 0.0;
        if (density > 0.5) continue;
        Cand c;
        c.score = static_cast<double>(m.text) * (1.0 - density);
        c.selector = selector_for(*n);
        c.tag = n->tag;
        c.text = m.text;
        c.density = density;
        c.paragraphs = m.paragraphs;
        c.node = n;
        cands.push_back(std::move(c));
    }
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        return a.score > b.score;
    });

    Json out = Json::array();
    std::set<std::string> seen;
    for (const Cand& c : cands) {
        if (!seen.insert(c.selector).second) continue;
        Json o = Json::object();
        o["selector"] = c.selector;
        o["tag"] = c.tag;
        o["text_chars"] = static_cast<int64_t>(c.text);
        o["link_density"] = c.density;
        o["paragraphs"] = c.paragraphs;
        o["preview"] = clip(collapse_ws(dom_text(*c.node)), 200);
        out.push(o);
        if (static_cast<int>(out.size()) >= cap) break;
    }
    return out;
}

Json recon_report(const std::string& html, const std::string& url,
                  const SourceExtract& cfg) {
    Json out = Json::object();
    out["url"] = url;
    out["html_chars"] = static_cast<int64_t>(html.size());
    const std::string text = html_to_text(html);
    out["text_chars"] = static_cast<int64_t>(text.size());
    out["title"] = clip(extract_page(html, url, cfg).title, 200);

    Json meta = collect_meta(html);
    out["meta"] = meta;
    out["headings"] = collect_headings(html);

    Json items_json = Json::array();
    const std::vector<ExtractedArticle> items = extract_page_items(html, url, cfg);
    int with_url = 0;
    for (std::size_t i = 0; i < items.size() && i < 10; ++i) {
        Json o = Json::object();
        o["title"] = clip(items[i].title, 160);
        o["url"] = items[i].url;
        if (!items[i].image.empty()) o["image"] = items[i].image;
        if (!items[i].url.empty()) ++with_url;
        items_json.push(o);
    }
    out["list_items"] = items_json;
    out["list_detected"] = with_url >= 2;
    out["items_total"] = static_cast<int64_t>(items.size());

    Json cands = Json::array();
    const std::vector<ExtractionProposal> proposals =
        extract_page_candidates(html, url, cfg);
    for (const ExtractionProposal& p : proposals) {
        Json o = article_summary(p.article);
        o["strategy"] = p.strategy;
        o["strategy_name"] = p.strategy_name;
        o["score"] = p.score;
        cands.push(o);
    }
    out["candidates"] = cands;
    out["external_links"] =
        static_cast<int64_t>(extract_external_links(html, url).size());
    // Контейнеры DOM с готовыми селекторами: из них выбирается body_selector.
    out["container_candidates"] = recon_container_candidates(html);
    return out;
}

Json recon_search(const std::string& html, const std::string& pattern,
                  int context, int limit, bool* found) {
    if (found) *found = false;
    Json arr = Json::array();
    if (pattern.empty()) return arr;
    context = std::max(0, std::min(context, 500));
    limit = std::max(1, std::min(limit, 50));

    // Поиск регистронезависимый; lower_text сохраняет длину и смещения
    // (для не-ASCII байтов tolower в C-locale возвращает тот же байт).
    const std::string lower_html = lower_text(html);
    const std::string lower_pattern = lower_text(pattern);
    std::size_t pos = 0;
    std::size_t total = 0;
    while (static_cast<int>(arr.size()) < limit) {
        const std::size_t at = lower_html.find(lower_pattern, pos);
        if (at == std::string::npos) break;
        const std::size_t from = at > static_cast<std::size_t>(context)
                                     ? at - static_cast<std::size_t>(context) : 0;
        const std::size_t to = std::min(
            html.size(), at + pattern.size() + static_cast<std::size_t>(context));
        Json o = Json::object();
        o["offset"] = static_cast<int64_t>(at);
        o["snippet"] = clip(collapse_ws(html.substr(from, to - from)), 800);
        arr.push(o);
        total += o["snippet"].as_string().size();
        pos = at + pattern.size();
        if (total > 8000) break;
    }
    if (found) *found = arr.size() > 0;
    return arr;
}

Json recon_test_extraction(const std::string& html, const std::string& url,
                           const SourceExtract& cfg, int strategy) {
    ExtractedArticle art;
    std::string mode = "heuristic";
    if (strategy >= 0) {
        const std::vector<ExtractionProposal> cands =
            extract_page_candidates(html, url, cfg);
        if (!cands.empty()) {
            const ExtractionProposal* chosen = nullptr;
            for (const auto& c : cands) {
                if (c.strategy == strategy) {
                    chosen = &c;
                    break;
                }
            }
            if (!chosen) {
                const std::size_t idx = std::min<std::size_t>(
                    static_cast<std::size_t>(strategy), cands.size() - 1);
                chosen = &cands[idx];
            }
            art = chosen->article;
            mode = "strategy:" + chosen->strategy_name;
        } else {
            art = extract_page(html, url, cfg);
        }
    } else {
        if (!cfg.title_marker.empty() || !cfg.body_marker.empty()) mode = "markers";
        art = extract_page(html, url, cfg);
    }

    Json out = article_summary(art);
    out["mode"] = mode;
    out["strategy"] = strategy;

    Json reasons = Json::array();
    bool ok = true;
    if (art.body.size() < 200) {
        ok = false;
        reasons.push("body too short (<200 chars)");
    }
    if (art.title.empty()) {
        ok = false;
        reasons.push("empty title");
    }
    if (!art.title.empty() && art.title == art.body) {
        ok = false;
        reasons.push("title equals body");
    }
    out["verdict_ok"] = ok;
    out["verdict_reasons"] = reasons;
    return out;
}

Json recon_diagnose(const std::string& html, const std::string& url,
                    const SourceExtract& cfg) {
    Json out = Json::object();
    out["url"] = url;

    // 1) Что даёт ТЕКУЩАЯ схема источника: текст отдаём почти целиком
    // (модель должна увидеть рекламный мусор своими глазами, а не по счётчику).
    const ExtractedArticle cur = extract_page_by_strategy(html, url, cfg, cfg.strategy);
    Json current = article_summary(cur);
    current["body"] = clip(cur.body, 6000);
    current["strategy"] = cfg.strategy;
    out["current"] = current;

    // 2) Кандидаты обложки с причинами: модель выбирает осознанно, а не по
    // первому попавшемуся URL.
    Json images = Json::array();
    auto add_image = [&images](const std::string& u, const char* why) {
        if (u.empty()) return;
        for (std::size_t i = 0; i < images.size(); ++i) {
            if (images[i].get("url").as_string() == u) return;
        }
        Json o = Json::object();
        o["url"] = u;
        o["reason"] = why;
        images.push(o);
    };
    const Json report = recon_report(html, url, cfg);
    const Json meta = report.get("meta");
    add_image(meta.get("og:image").as_string(), "og:image");
    add_image(meta.get("twitter:image").as_string(), "twitter:image");
    add_image(first_content_image(html), "первое содержательное фото в HTML");
    add_image(extract_page(html, url, cfg).image, "extract_page (текущая эвристика)");
    out["image_candidates"] = images;

    // 3) Качество тела: рекламные/служебные строки и строки со ссылками.
    struct AdMark {
        const char* needle;
        const char* why;
    };
    static const AdMark kAds[] = {
        {"реклам", "признак рекламы"},
        {"erid", "маркировка рекламы"},
        {"на правах рекламы", "дисклеймер рекламы"},
        {"подпис", "призыв подписаться"},
        {"читайте также", "блок похожих материалов"},
        {"смотрите также", "блок похожих материалов"},
        {"купить", "торговый призыв"},
        {"скидк", "торговый призыв"},
        {"промокод", "торговый призыв"},
        {"партн", "партнёрский материал"},
        {"telegram", "ссылка на соцсеть"},
        {"t.me/", "ссылка на соцсеть"},
        {"vk.com/", "ссылка на соцсеть"},
        {"поделиться", "кнопки соцсетей"},
    };
    int lines = 0;
    int lines_with_url = 0;
    Json ad_like = Json::array();
    {
        std::istringstream in(cur.body);
        std::string line;
        while (std::getline(in, line)) {
            const std::string t = collapse_ws(line);
            if (t.empty()) continue;
            ++lines;
            const bool has_url = t.find("http") != std::string::npos ||
                                 t.find("www.") != std::string::npos;
            if (has_url) ++lines_with_url;
            if (ad_like.size() >= 20) continue;
            const std::string low = lower_text(t);
            for (const AdMark& m : kAds) {
                if (low.find(m.needle) != std::string::npos) {
                    Json o = Json::object();
                    o["text"] = clip(t, 200);
                    o["why"] = m.why;
                    ad_like.push(o);
                    break;
                }
            }
        }
    }
    Json quality = Json::object();
    quality["lines"] = lines;
    quality["lines_with_url"] = lines_with_url;
    quality["ad_like"] = ad_like;
    out["body_quality"] = quality;

    // 4) Сравнение всех стратегий извлечения.
    Json cands = Json::array();
    const std::vector<ExtractionProposal> proposals =
        extract_page_candidates(html, url, cfg);
    for (const ExtractionProposal& p : proposals) {
        Json o = Json::object();
        o["strategy"] = p.strategy;
        o["strategy_name"] = p.strategy_name;
        o["title"] = clip(p.article.title, 160);
        o["body_chars"] = static_cast<int64_t>(p.article.body.size());
        o["image"] = p.article.image;
        o["score"] = p.score;
        cands.push(o);
    }
    out["candidates"] = cands;

    // 5) Детерминированные подсказки (агент обсудит их с пользователем и
    // применит только то, на что тот согласится).
    Json suggestions = Json::array();
    if (cur.title.empty()) suggestions.push("заголовок не извлекается: проверь title_marker или другую стратегию");
    if (cur.body.size() < 500) suggestions.push("текста очень мало: вероятно, неверная структура страницы или JS-сайт (нужен headless)");
    if (cur.image.empty()) suggestions.push("обложка не найдена: выбери strategy, которая её даёт, или задай featured_image");
    if (ad_like.size() > 0) suggestions.push("в теле " + std::to_string(ad_like.size()) + " рекламных/служебных строк: смени стратегию или сузь body_marker");
    std::size_t best_idx = 0;
    for (std::size_t i = 1; i < proposals.size(); ++i) {
        if (proposals[i].article.body.size() > proposals[best_idx].article.body.size())
            best_idx = i;
    }
    if (!proposals.empty() &&
        proposals[best_idx].article.body.size() > cur.body.size() * 13 / 10) {
        suggestions.push("стратегия " +
                         std::to_string(proposals[best_idx].strategy) + " (" +
                         proposals[best_idx].strategy_name + ") даёт заметно больше текста: " +
                         std::to_string(proposals[best_idx].article.body.size()) +
                         " против " + std::to_string(cur.body.size()));
    }
    if (cfg.strategy < 0) suggestions.push("для источника не зафиксирована схема: после выбора сохрани её extraction_save (strategy)");
    out["suggestions"] = suggestions;
    return out;
}

} // namespace news_rewriter
