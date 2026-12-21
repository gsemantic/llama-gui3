#include "extractor.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdlib>
#include <set>
#include <string>
#include <vector>

#include "common.h"  // parse_feed_time — для разбора <time datetime> и ISO-дат
#include "html_dom.h"

namespace news_rewriter {

// Вспомогательные функции, используемые как внутри анонимного namespace, так и
// публичной extract_external_links; определены позже в этом файле.
std::string get_attr(const std::string& tag, const std::string& attr);
std::string resolve_page_url(const std::string& href, const std::string& base);
bool is_article_href(const std::string& href);

namespace {

// Автор оригинала: мета-тег <meta name="author"/property="…author…"> либо
// явная подпись в тексте («作者：Имя», «Автор: Имя», «By Имя»). Возвращает
// пустую строку, если не найдено. Используется, чтобы выводить автора
// оригинала в переписанной статье.
std::string extract_author(const std::string& html) {
    // 1) Мета-тег author.
    std::size_t p = 0;
    while ((p = html.find("<meta", p)) != std::string::npos) {
        const std::size_t gt = html.find('>', p);
        if (gt == std::string::npos) break;
        const std::string tag = html.substr(p, gt - p + 1);
        std::string low = tag;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low.find("author") != std::string::npos) {
            const std::string c = get_attr(tag, "content");
            if (!c.empty()) return c;
        }
        p = gt + 1;
    }
    // 2) Подпись в тексте: маркер (作者 / автор / Автор / by) + разделитель + имя.
    // Ищем маркер напрямую в html, БЕЗ приведения к регистру: корректная свёртка
    // регистра для кириллицы/китайского требует локали, которой в рантайме нет
    // (std::tolower в C-локали не трогает не-ASCII), поэтому перебираем
    // распространённые написания маркера для ASCII (автор/Автор, by/By/BY).
    static const char* kMarkers[] = {
        "作者", "автор", "Автор", "АВТОР", "by ", "By ", "BY "
    };
    for (const char* m : kMarkers) {
        const std::size_t mlen = std::string(m).size();
        std::size_t pos = 0;
        while ((pos = html.find(m, pos)) != std::string::npos) {
            // Граница слова: начало текста, пробел, табуляция или '>'.
            if (pos > 0) {
                const char pc = html[pos - 1];
                if (!(pc == ' ' || pc == '\t' || pc == '>' || pc == '\n' || pc == '\r'))
                    { pos += mlen; continue; }
            }
            std::size_t i = pos + mlen;
            while (i < html.size()) {
                const unsigned char c0 = static_cast<unsigned char>(html[i]);
                if (c0 == ' ' || c0 == '\t' || c0 == ':' ||
                    c0 == '\n' || c0 == '\r') { ++i; continue; }
                // полноширинное двоеточие «：» (UTF-8, 3 байта)
                if (html.compare(i, 3, "：") == 0) { i += 3; continue; }
                break;
            }
            std::size_t j = i;
            while (j < html.size() && html[j] != '<' && html[j] != '\n' &&
                    html[j] != '\r' && html[j] != '\t') {
                // Стоп по «来源»/«source» или паре пробелов (конец подписи).
                if (html[j] == ' ' &&
                    (j + 1 >= html.size() || html[j + 1] == ' ')) break;
                ++j;
            }
            std::string name = html.substr(i, j - i);
            const std::size_t src = name.find("来源");
            if (src != std::string::npos) name = name.substr(0, src);
            const std::size_t b = name.find_first_not_of(" \t");
            const std::size_t e = name.find_last_not_of(" \t");
            if (b != std::string::npos) name = name.substr(b, e - b + 1);
            if (!name.empty() && name.find("来源") == std::string::npos) return name;
            pos = i;
        }
    }
    return "";
}

// ---------------------------------------------------------------------------
// Извлечение заголовка/тела страницы
// ---------------------------------------------------------------------------

// Блочные теги: после них текст начинается с новой строки.
bool is_block_tag(const std::string& name) {
    static const char* kBlocks[] = {
        "p", "div", "br", "li", "ul", "ol", "tr", "table", "h1", "h2",
        "h3", "h4", "h5", "h6", "blockquote", "pre", "section", "article",
        "header", "footer", "nav", "aside", "hr", "form", "figure", "figcaption",
    };
    for (const char* b : kBlocks) {
        if (name == b) return true;
    }
    return false;
}

// Теги, содержимое которых полностью выбрасывается (не текст новости).
bool is_skip_content_tag(const std::string& name) {
    static const char* kSkip[] = {
        "script", "style", "head", "noscript", "iframe", "template", "svg",
    };
    for (const char* s : kSkip) {
        if (name == s) return true;
    }
    return false;
}

// Имя тега в нижнем регистре, без атрибутов: "<div class=x>" → "div".
std::string tag_name(const std::string& html, std::size_t i, std::size_t* end) {
    std::size_t j = i + 1;
    if (j < html.size() && (html[j] == '/' || html[j] == '!')) ++j;
    std::string name;
    while (j < html.size()) {
        const unsigned char c = static_cast<unsigned char>(html[j]);
        if (std::isalnum(c) || c == '-' || c == '_') {
            name += static_cast<char>(std::tolower(c));
            ++j;
        } else {
            break;
        }
    }
    *end = j;
    return name;
}

// Поиск закрывающего тега "</name ...>"; возвращает индекс за '>'.
std::size_t find_close_tag(const std::string& html, std::size_t from,
                           const std::string& name) {
    const std::string close = "</" + name;
    std::size_t pos = from;
    while ((pos = html.find(close, pos)) != std::string::npos) {
        const std::size_t gt = html.find('>', pos + close.size());
        if (gt == std::string::npos) return std::string::npos;
        // после "</name" допустимы пробелы/атрибуты до '>'
        std::size_t k = pos + close.size();
        bool ok = true;
        while (k < gt) {
            if (!std::isspace(static_cast<unsigned char>(html[k]))) {
                ok = false;
                break;
            }
            ++k;
        }
        if (ok) return gt + 1;
        pos = gt + 1;
    }
    return std::string::npos;
}

// Декодирует сущность (без '&' и ';'); возвращает пустую строку, если незнакома.
std::string decode_entity(const std::string& ent) {
    static const struct { const char* name; const char* utf8; } kNamed[] = {
        {"amp", "\x26"},          // &
        {"lt", "\x3C"},           // <
        {"gt", "\x3E"},           // >
        {"quot", "\x22"},         // "
        {"apos", "\x27"},         // '
        {"nbsp", " "},            // неразрывный пробел
        {"mdash", "\xE2\x80\x94"}, // —
        {"ndash", "\xE2\x80\x93"}, // –
        {"hellip", "\xE2\x80\xA6"},// …
        {"laquo", "\xC2\xAB"},    // «
        {"raquo", "\xC2\xBB"},    // »
        {"ldquo", "\xE2\x80\x9C"},// “
        {"rdquo", "\xE2\x80\x9D"},// ”
        {"lsquo", "\xE2\x80\x98"},// ‘
        {"rsquo", "\xE2\x80\x99"},// ’
        {"middot", "\xC2\xB7"},   // ·
        {"sect", "\xC2\xA7"},     // §
        {"aelig", "\xC3\xA6"},    // æ
        {"times", "\xC3\x97"},    // ×
        {"copy", "\xC2\xA9"},     // ©
        {"reg", "\xC2\xAE"},      // ®
        {"deg", "\xC2\xB0"},      // °
    };
    for (const auto& e : kNamed) {
        if (ent == e.name) return e.utf8;
    }
    if (ent.size() > 1 && ent[0] == '#') {
        const bool hex = ent.size() > 2 && (ent[1] == 'x' || ent[1] == 'X');
        const char* p = ent.c_str() + (hex ? 2 : 1);
        char* end = nullptr;
        const unsigned long code = std::strtoul(p, &end, hex ? 16 : 10);
        if (end && *end == '\0' && code > 0) {
            std::string out;
            if (code < 0x80) {
                out += static_cast<char>(code);
            } else if (code < 0x800) {
                out += static_cast<char>(0xC0 | (code >> 6));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else if (code < 0x10000) {
                out += static_cast<char>(0xE0 | (code >> 12));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            } else {
                out += static_cast<char>(0xF0 | (code >> 18));
                out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
                out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
                out += static_cast<char>(0x80 | (code & 0x3F));
            }
            return out;
        }
    }
    return "";
}

// Признак языка без пробелов (китайский/японский/корейский/тайский): в таких
// языках word_count по пробелам всегда равен 1, поэтому требовать «несколько
// слов» нельзя — иначе весь текст новости отбрасывается как «шум».
static bool has_nospace_script(const std::string& s) {
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        unsigned int cp = b0;
        int adv = 1;
        if ((b0 & 0xE0) == 0xC0) { adv = 2; cp = b0 & 0x1F; }
        else if ((b0 & 0xF0) == 0xE0) { adv = 3; cp = b0 & 0x0F; }
        else if ((b0 & 0xF8) == 0xF0) { adv = 4; cp = b0 & 0x07; }
        if (adv > 1) {
            cp = 0;
            for (int k = 1; k < adv; ++k) {
                const unsigned char bk = static_cast<unsigned char>(s[i + k]);
                cp = (cp << 6) | (bk & 0x3F);
            }
        }
        if ((cp >= 0x3000 && cp <= 0x30FF) ||   // CJK-символы/пунктуация, кана
            (cp >= 0x3400 && cp <= 0x4DBF) ||   // CJK Ext A
            (cp >= 0x4E00 && cp <= 0x9FFF) ||   // CJK Unified Ideographs
            (cp >= 0xAC00 && cp <= 0xD7AF) ||   // Hangul Syllables
            (cp >= 0x0E00 && cp <= 0x0E7F))     // Thai
            return true;
        i += adv;
    }
    return false;
}

// Число «букв» (ASCII-альфанумерика + все UTF-8 кодпоинты) в строке.
std::size_t letter_count(const std::string& s) {
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (std::isalnum(c)) {
            ++count;
            ++i;
        } else if (c >= 0xC0) {  // лидирующий байт UTF-8 → один «символ»
            ++count;
            ++i;
            while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i;
        } else {
            ++i;
        }
    }
    return count;
}

// Число «слов» (токенов, содержащих хотя бы одну букву).
std::size_t word_count(const std::string& s) {
    std::size_t count = 0;
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        if (std::isspace(static_cast<unsigned char>(s[i]))) {
            ++i;
            continue;
        }
        // токен от i до пробела
        const std::size_t start = i;
        while (i < n && !std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        const std::string tok = s.substr(start, i - start);
        if (letter_count(tok) > 0) ++count;
    }
    return count;
}

// Нормализация строк текста: трим, схлопывание пробелов, отсев пустых строк
// и коротких «навигационных» строк (меню, кнопки, подписи).
std::string normalize_lines(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    std::string line;
    auto flush = [&]() {
        // трим
        const std::size_t b = line.find_first_not_of(" \t\r");
        const std::size_t e = line.find_last_not_of(" \t\r");
        line = (b == std::string::npos) ? std::string() : line.substr(b, e - b + 1);
        // схлопывание внутренних пробелов
        std::string clean;
        clean.reserve(line.size());
        bool prev_space = false;
        for (char c : line) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                prev_space = true;
            } else {
                if (prev_space && !clean.empty()) clean += ' ';
                clean += c;
                prev_space = false;
            }
        }
        // Отсев шума: слишком короткие однословные строки (меню/подписи).
        // Для языков без пробелов (китайский/японский/корейский/тайский)
        // word_count всегда равен 1, поэтому требование «несколько слов»
        // отключаем — иначе весь текст новости отбрасывался бы и рерайтер
        // получал пустой ввод (и «сочинял» статью вместо переписывания).
        const bool substantial = letter_count(clean) >= 6;
        const bool multiword = word_count(clean) >= 2;
        if (substantial && (multiword || has_nospace_script(clean))) {
            if (!out.empty()) out += '\n';
            out += clean;
        }
        line.clear();
    };

    for (char c : in) {
        if (c == '\n') {
            flush();
        } else {
            line += c;
        }
    }
    flush();
    return out;
}

// Контейнеры, содержимое которых — не текст статьи (меню, шапка, подвал, сайдбар).
bool is_noise_container(const std::string& name) {
    static const char* kNoise[] = {"nav", "header", "footer", "aside", "form"};
    for (const char* s : kNoise) {
        if (name == s) return true;
    }
    return false;
}

// Заголовочные теги h1..h6: заголовок статьи извлекается отдельно.
bool is_heading_tag(const std::string& name) {
    return name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6';
}

// Число «символов» без пробелов (UTF-8-aware: многобайтовая последовательность
// считается одним символом — иначе для кириллицы density занижалась бы вдвое).
std::size_t nonspace_count(const std::string& s) {
    std::size_t c = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char ch = static_cast<unsigned char>(s[i]);
        if (std::isspace(ch)) {
            ++i;
            continue;
        }
        ++c;
        if (ch >= 0xC0) {
            ++i;
            while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i;
        } else {
            ++i;
        }
    }
    return c;
}

// Плотность текста: доля «букв» среди всех непустых символов (0..1).
// Низкая плотность — характерный признак мусора (счётчики, даты, символьные строки).
double text_density(const std::string& text) {
    const std::size_t ch = nonspace_count(text);
    if (ch == 0) return 0.0;
    return static_cast<double>(letter_count(text)) / static_cast<double>(ch);
}

// Значение атрибута get_attr() определено ниже на уровне namespace news_rewriter.

// URL из <meta property="..."> / <meta name="..."> с content="...".
// Ищем тег <meta> (og:image/twitter:image задаются именно им, не <img>).
std::string meta_image_url(const std::string& html, const std::string& prop) {
    const char* opens[] = {"<meta", "<META"};
    for (const char* open : opens) {
        std::size_t pos = 0;
        while ((pos = html.find(open, pos)) != std::string::npos) {
            const std::size_t gt = html.find('>', pos);
            if (gt == std::string::npos) break;
            const std::string tag = html.substr(pos, gt - pos + 1);
            const std::string p = get_attr(tag, "property");
            const std::string n = get_attr(tag, "name");
            if (p == prop || n == prop) {
                const std::string c = get_attr(tag, "content");
                if (!c.empty()) return c;
            }
            pos = gt + 1;
        }
    }
    return "";
}

// Первый <img>: предпочитаем src, иначе data-src/data-lazy-src (lazy-load).
// Пропускаем data: URI.
std::string first_img_src(const std::string& html) {
    std::size_t pos = 0;
    while ((pos = html.find("<img", pos)) != std::string::npos) {
        const std::size_t gt = html.find('>', pos);
        if (gt == std::string::npos) break;
        const std::string tag = html.substr(pos, gt - pos + 1);
        std::string src = get_attr(tag, "src");
        if (src.empty()) src = get_attr(tag, "data-src");
        if (src.empty()) src = get_attr(tag, "data-lazy-src");
        if (!src.empty()) {
            if (src.find("data:") == 0) { pos = gt + 1; continue; }
            return src;
        }
        pos = gt + 1;
    }
    return "";
}

// Заглавное изображение: og:image → twitter:image → первый <img>.
// Истинно для заведомо «не фото статьи» картинок: логотипы, иконки, превью,
// анимация. Используется и в first_content_image, и в extract_image_url, чтобы
// вместо отсутствующей иллюстрации не подставлялась «заглушка» (сайт-логотип
// из og:image / шапочный баннер). Пример: news.sciencenet.cn, где og:image —
// это logo100.jpg, а настоящей иллюстрации в статье нет.
static bool is_junk_image(const std::string& src, const std::string& tag) {
    if (src.empty() || src.find("data:") == 0) return true;
    std::string low = src;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::size_t q = low.find_first_of("?#");
    std::string path = (q == std::string::npos) ? low : low.substr(0, q);
    if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".gif") == 0) return true;
    static const char* kBad[] = {
        "logo", "icon", "placeholder", "blank", "1x1", "pixel", "spacer",
        "sprite", "banner", "advert", "watermark", "wm_", "preview",
        "social", "teaser", "tracking", "default", "og-images"
    };
    for (const char* k : kBad) {
        if (low.find(k) != std::string::npos) return true;
    }
    if (!tag.empty()) {
        const long w = std::strtol(get_attr(tag, "width").c_str(), nullptr, 10);
        const long h = std::strtol(get_attr(tag, "height").c_str(), nullptr, 10);
        if (w > 0 && h > 0 && w <= 300 && h <= 300) return true;
    }
    return false;
}

std::string extract_image_url(const std::string& html) {
    std::string u = meta_image_url(html, "og:image");
    if (is_junk_image(u, "")) u = "";
    if (u.empty()) {
        u = meta_image_url(html, "twitter:image");
        if (is_junk_image(u, "")) u = "";
    }
    if (u.empty()) {
        // Первый <img> в документе, не являющийся логотипом/иконкой/превью.
        std::size_t pos = 0;
        while ((pos = html.find("<img", pos)) != std::string::npos) {
            const std::size_t gt = html.find('>', pos);
            if (gt == std::string::npos) break;
            const std::string tag = html.substr(pos, gt - pos + 1);
            std::string src = get_attr(tag, "src");
            if (src.empty()) src = get_attr(tag, "data-src");
            if (src.empty()) src = get_attr(tag, "data-lazy-src");
            if (!is_junk_image(src, tag)) { u = src; break; }
            pos = gt + 1;
        }
    }
    return u;
}

// --- helpers для разбора страниц-списков (page mode) ----------------------

// resolve_page_url() определён ниже на уровне namespace news_rewriter.

// Первый <img> в диапазоне [from, to) HTML: предпочитаем src, иначе
// data-src/data-lazy-src (lazy-load). Пропускаем data: URI.
std::string first_img_in_range(const std::string& html, std::size_t from,
                               std::size_t to) {
    std::size_t pos = from;
    while ((pos = html.find("<img", pos)) != std::string::npos && pos < to) {
        std::size_t gt = html.find('>', pos);
        if (gt == std::string::npos || gt >= to) break;
        const std::string tag = html.substr(pos, gt - pos + 1);
        std::string src = get_attr(tag, "src");
        if (src.empty()) src = get_attr(tag, "data-src");
        if (src.empty()) src = get_attr(tag, "data-lazy-src");
        if (!src.empty()) {
            if (src.find("data:") == 0) { pos = gt + 1; continue; }
            return src;
        }
        pos = gt + 1;
    }
    return "";
}

// Текст первого заголовка h1..h3 внутри блока HTML (без вложенных тегов).
std::string first_heading_text(const std::string& html) {
    static const char* kH[] = {"h1", "h2", "h3"};
    for (const char* h : kH) {
        const std::string open = std::string("<") + h;
        std::size_t p = html.find(open);
        while (p != std::string::npos) {
            const std::size_t gt = html.find('>', p);
            if (gt == std::string::npos) break;
            const std::size_t close = html.find("</" + std::string(h), gt);
            if (close == std::string::npos) break;
            const std::string t =
                html_to_text(html.substr(gt + 1, close - (gt + 1)));
            if (!t.empty()) return t;
            p = html.find(open, close);
        }
    }
    return "";
}

// Текст первой ссылки <a>...</a> в блоке HTML.
std::string first_anchor_text(const std::string& html) {
    std::size_t p = html.find("<a ");
    if (p == std::string::npos) p = html.find("<a>");
    if (p == std::string::npos) return "";
    const std::size_t gt = html.find('>', p);
    if (gt == std::string::npos) return "";
    const std::size_t close = html.find("</a", gt);
    if (close == std::string::npos) return "";
    return html_to_text(html.substr(gt + 1, close - (gt + 1)));
}

// href первой ссылки <a> в блоке HTML.
std::string first_anchor_href(const std::string& html) {
    std::size_t p = html.find("<a ");
    if (p == std::string::npos) return "";
    const std::size_t gt = html.find('>', p);
    if (gt == std::string::npos) return "";
    return get_attr(html.substr(p, gt - p + 1), "href");
}

// --- разбор даты публикации (для фильтра «свежесть» в page-режиме) ----------

// Месяц по названию (рус + англ). Возвращает 1..12 или 0.
int month_from_name_ruen(const std::string& raw) {
    std::string s;
    s.reserve(raw.size());
    for (char c : raw) {
        if (c >= 'A' && c <= 'Z') s += static_cast<char>(c + ('a' - 'A'));
        else s += c;
    }
    static const char* en[12] = {"jan", "feb", "mar", "apr", "may", "jun",
                                 "jul", "aug", "sep", "oct", "nov", "dec"};
    for (int i = 0; i < 12; ++i) {
        if (s.size() >= 3 && s[0] == en[i][0] && s[1] == en[i][1] &&
            s[2] == en[i][2]) {
            return i + 1;
        }
    }
    static const char* ru[12][2] = {
        {"января", "янв"}, {"февраля", "фев"}, {"марта", "мар"}, {"апреля", "апр"},
        {"мая", "май"}, {"июня", "июн"}, {"июля", "июл"}, {"августа", "авг"},
        {"сентября", "сен"}, {"октября", "окт"}, {"ноября", "ноя"}, {"декабря", "дек"}
    };
    for (int i = 0; i < 12; ++i) {
        if (s == ru[i][0] || s == ru[i][1]) return i + 1;
    }
    return 0;
}

bool is_year(const std::string& s) {
    if (s.size() != 4) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    const int y = std::atoi(s.c_str());
    return y >= 1900 && y <= 2999;
}

bool is_digits(const std::string& s) {
    if (s.empty()) return false;
    for (char c : s) if (c < '0' || c > '9') return false;
    return true;
}

int digits_to_int(const std::string& s) {
    int v = 0;
    for (char c : s) {
        v = v * 10 + (c - '0');
        if (v > 100000) break;
    }
    return v;
}

std::string two_digit(int n) {
    std::string s;
    if (n < 10) s += '0';
    s += std::to_string(n);
    return s;
}

// Токенизация текста: буквы/цифры и внутренние . - : / , остаются в токене,
// остальная пунктуация — разделитель. Краевая пунктуация (.,;,) отсекается.
std::vector<std::string> date_tokens(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        if (!cur.empty()) { out.push_back(cur); cur.clear(); }
    };
    for (char c : text) {
        const unsigned char uc = static_cast<unsigned char>(c);
        // uc >= 0x80 — любой не-ASCII байт UTF-8 (лидирующий и продолжение),
        // чтобы названия месяцев на русском не терялись при токенизации.
        const bool keep = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') ||
                          (uc >= '0' && uc <= '9') || uc >= 0x80 ||
                          uc == '.' || uc == '-' || uc == ':' || uc == '/' ||
                          uc == ',';
        if (keep) cur += c;
        else flush();
    }
    flush();
    for (auto& tk : out) {
        while (!tk.empty() && (tk.back() == ',' || tk.back() == '.' || tk.back() == ';'))
            tk.pop_back();
        while (!tk.empty() && (tk.front() == ',' || tk.front() == '.' || tk.front() == ';'))
            tk.erase(0, 1);
    }
    return out;
}

// Разбор текстовой даты (без <time datetime>). Поддерживает:
//  - ISO: YYYY-MM-DD[...] (передаётся в parse_feed_time)
//  - точечную: DD.MM.YYYY / DD.MM.YY
//  - «число месяц год» и «месяц число, год» (рус/англ названия месяцев)
// Возвращает секунды UTC (0 если не распознано).
std::int64_t parse_text_date(const std::string& text) {
    std::vector<std::string> toks = date_tokens(text);
    for (std::size_t i = 0; i + 2 < toks.size(); ++i) {
        const std::string& a = toks[i];
        const std::string& b = toks[i + 1];
        const std::string& c = toks[i + 2];
        int y = -1, m = -1, d = -1;

        // ISO YYYY-MM-DD (возможно с временем в том же токене).
        if (a.size() >= 10 && a[4] == '-' && is_digits(a.substr(0, 4))) {
            std::string iso = a;
            if (iso.find('T') == std::string::npos) iso += "T00:00:00";
            const std::int64_t t = parse_feed_time(iso);
            if (t > 0) return t;
        }

        // Точечная дата DD.MM.YYYY / DD.MM.YY.
        if (y < 0 && a.find('.') != std::string::npos) {
            std::vector<std::string> parts;
            std::string cur;
            for (char ch : a) {
                if (ch == '.') { parts.push_back(cur); cur.clear(); }
                else cur += ch;
            }
            parts.push_back(cur);
            if (parts.size() == 3 && is_digits(parts[0]) && is_digits(parts[1]) &&
                is_digits(parts[2])) {
                d = digits_to_int(parts[0]);
                m = digits_to_int(parts[1]);
                const int yy = digits_to_int(parts[2]);
                y = (parts[2].size() == 2) ? 2000 + yy : yy;
            }
        }

        // «число месяц год» (13 августа 2026 / 13 aug 2026).
        if (y < 0 && is_digits(a) && month_from_name_ruen(b) && is_year(c)) {
            d = digits_to_int(a);
            m = month_from_name_ruen(b);
            y = digits_to_int(c);
        }
        // «месяц число, год» (Aug 13, 2026).
        if (y < 0 && month_from_name_ruen(a) && is_digits(b) && is_year(c)) {
            m = month_from_name_ruen(a);
            d = digits_to_int(b);
            y = digits_to_int(c);
        }

        int hh = 0, mm = 0;
        if (y > 0 && m > 0 && d > 0 && i + 3 < toks.size()) {
            const std::string& e = toks[i + 3];
            const std::size_t colon = e.find(':');
            if (colon != std::string::npos && is_digits(e.substr(0, colon))) {
                hh = digits_to_int(e.substr(0, colon));
                const std::size_t c2 = e.find(':', colon + 1);
                if (c2 != std::string::npos) {
                    mm = digits_to_int(e.substr(colon + 1, c2 - colon - 1));
                } else {
                    mm = digits_to_int(e.substr(colon + 1));
                }
            }
        }

        if (y > 0 && m > 0 && d > 0) {
            const std::string iso = std::to_string(y) + "-" + two_digit(m) + "-" +
                                    two_digit(d) + "T" + two_digit(hh) + ":" +
                                    two_digit(mm) + ":00";
            return parse_feed_time(iso);
        }
    }
    return 0;
}

// Дата публикации из блока HTML: сначала <time datetime="...">, затем попытка
// распознать текстовую дату в тексте блока. Возвращает 0, если неизвестно.
std::int64_t extract_published_at(const std::string& block) {
    std::size_t p = block.find("<time");
    while (p != std::string::npos) {
        const std::size_t gt = block.find('>', p);
        if (gt == std::string::npos) break;
        const std::string tag = block.substr(p, gt - p + 1);
        const std::string dt = get_attr(tag, "datetime");
        if (!dt.empty()) {
            std::string norm = dt;
            if (norm.find('T') == std::string::npos && norm.size() >= 10 &&
                norm[4] == '-') {
                norm += "T00:00:00";  // только дата → полночь UTC
            }
            const std::int64_t t = parse_feed_time(norm);
            if (t > 0) return t;
        }
        p = gt + 1;
    }
    return parse_text_date(html_to_text(block));
}

// Поля одной статьи из блока HTML (напр. внутри <article>): заголовок,
// ссылка, изображение, дата публикации и текст-сниппет.
ExtractedArticle item_fields_from_block(const std::string& block,
                                        const std::string& base) {
    ExtractedArticle it;
    it.body = html_to_text(block);
    it.title = first_heading_text(block);
    if (it.title.empty()) it.title = first_anchor_text(block);
    it.url = first_anchor_href(block);
    if (!it.url.empty()) it.url = resolve_page_url(it.url, base);
    it.image = first_img_src(block);
    if (!it.image.empty() && it.image.find("data:") != 0)
        it.image = resolve_url(it.image, base);
    it.published_at = extract_published_at(block);
    return it;
}

// is_article_href() и extract_external_links() определены ниже на уровне
// namespace news_rewriter (их нужно видеть извне анонимного namespace).

// forward declarations (определены ниже в этом namespace)
bool has_noise_class(const std::string& tag);
std::size_t find_tag_open(const std::string& html, std::size_t pos,
                          const std::string& tag);

// Хост URL без ведущего «www.».
std::string host_no_www(const std::string& url) {
    std::string h = host_of(url);
    if (h.size() >= 4 && h.compare(0, 4, "www.") == 0) h.erase(0, 4);
    return h;
}

// Тот же сайт, что и база (без учёта www). Ссылки на чужие домены (источник в
// тексте статьи, партнёрские блоки) не считаются элементами листинга — иначе
// page-режим уходит краулить другой ресурс вместо указанного источника.
bool same_site_url(const std::string& url, const std::string& base) {
    return host_no_www(url) == host_no_www(base);
}

// Поиск блоков статей по тегу <article> (основной путь для современных сайтов).
std::vector<ExtractedArticle> detect_article_tags(const std::string& html,
                                                  const std::string& base) {
    std::vector<ExtractedArticle> items;
    std::size_t p = 0;
    while ((p = find_tag_open(html, p, "article")) != std::string::npos) {
        const std::size_t gt = html.find('>', p);
        if (gt == std::string::npos) break;
        const std::string open_tag = html.substr(p, gt - p + 1);
        // «Постоянная правая информация» часто лежит в <article class="...sidebar/widget/...">.
        if (has_noise_class(open_tag)) { p = gt + 1; continue; }
        const std::size_t close = find_close_tag(html, gt + 1, "article");
        const std::size_t end = (close == std::string::npos) ? html.size() : close;
        const std::string block = html.substr(gt + 1, end - (gt + 1));
        ExtractedArticle it = item_fields_from_block(block, base);
        const bool foreign =
            !it.url.empty() && !same_site_url(it.url, base);
        if (!foreign && (!it.body.empty() || !it.title.empty()))
            items.push_back(std::move(it));
        p = (close == std::string::npos) ? html.size() : close;
    }
    return items;
}

// Запасной путь: повторяющиеся ссылки на новости (заголовок + ссылка). Для
// каждой — сниппет = текст ссылки, изображение ищем в сегменте до следующей
// ссылки.
std::vector<ExtractedArticle> detect_anchor_items(const std::string& html,
                                                 const std::string& base) {
    struct Anchor { std::string href; std::string text; std::size_t pos; };
    std::vector<Anchor> anchors;
    std::size_t p = 0;
    while ((p = html.find("<a ", p)) != std::string::npos) {
        const std::size_t gt = html.find('>', p);
        if (gt == std::string::npos) break;
        const std::string tag = html.substr(p, gt - p + 1);
        const std::string href = get_attr(tag, "href");
        const std::size_t close = html.find("</a", gt);
        const std::size_t end = (close == std::string::npos) ? html.size() : close;
        const std::string text =
            html_to_text(html.substr(gt + 1, end - (gt + 1)));
        if (is_article_href(href) && letter_count(text) >= 15) {
            const std::string abs = resolve_page_url(href, base);
            // Чужие хосты не элементы листинга (см. same_site_url).
            if (same_site_url(abs, base)) {
                Anchor a;
                a.href = abs;
                a.text = text;
                a.pos = p;
                anchors.push_back(std::move(a));
            }
        }
        p = gt + 1;
    }
    std::vector<ExtractedArticle> items;
    for (std::size_t i = 0; i < anchors.size(); ++i) {
        const std::size_t from = anchors[i].pos;
        const std::size_t to = (i + 1 < anchors.size()) ? anchors[i + 1].pos
                                                        : html.size();
        ExtractedArticle it;
        it.title = anchors[i].text;
        it.url = anchors[i].href;
        it.body = anchors[i].text;
        it.image = first_img_in_range(html, from, to);
        if (!it.image.empty() && it.image.find("data:") != 0)
            it.image = resolve_url(it.image, base);
        it.published_at = extract_published_at(html.substr(from, to - from));
        items.push_back(std::move(it));
    }
    return items;
}

// Подстроки в class/id/role, по которым контейнер считается «не статьёй»
// (сайдбар, реклама, промо, «постоянная правая информация» и т.п.).
//
// ВАЖНО: сюда НЕ входят универсальные классы-«обёртки» вёрстки (widget, card,
// col, panel и т.п.) — на многих сайтах (в т.ч. библиотечные порталы на CMS)
// основной текст статьи лежит именно ВНУТРИ такого контейнера, и жёсткое
// исключение по имени класса вырезало бы саму статью (регрессия libkolch.ru:
// <div class="widget widget-text"> + браузерный баннер как единственный
// выживший текст). «Меню» таких обёрток отсеиваются ниже по плотности ссылок
// (link density) в extract_body — это общий признак, не зависящий от имён.
bool has_noise_class(const std::string& tag) {
    static const char* kBad[] = {
        "sidebar", "side-bar", "side_bar", "banner", "promo",
        "advert", "ad-", "-ad", "sponsor", "rightcol", "right-col",
        "rightcolumn", "rail", "popular", "most-read",
        "recommended", "related", "teaser",
        // Баннеры согласия на cookies / приватность / подписка / модалки:
        // часто единственный «связный» кусок текста на странице, который иначе
        // выигрывает у реальной новости в эвристике плотности.
        "cookie", "consent", "cky", "cmplz", "gdpr", "privacy",
        "policy", "terms", "subscribe", "newsletter", "modal", "overlay",
        "dialog", "popup"
    };
    // Контейнеры основного контента никогда не считаем шумом, даже если в
    // составном class случайно встречается слово из kBad (пример:
    // «content__main_with-aside» содержит «aside», но это главная колонка с
    // новостями, а не сайдбар). Без этой защиты полностью вырезается лента.
    static const char* kKeep[] = {
        "content", "article", "post", "news", "entry", "story"
    };
    const std::string cls = get_attr(tag, "class") + " " + get_attr(tag, "id") +
                            " " + get_attr(tag, "role");
    if (cls.empty()) return false;
    for (const char* k : kKeep) {
        if (cls.find(k) != std::string::npos) return false;
    }
    for (const char* b : kBad) {
        if (cls.find(b) != std::string::npos) return true;
    }
    return false;
}

// Подстроки в class/id/role, по которым контейнер считается «лентой/каталогом
// новостей» (не основной статьёй). Такие блоки содержат много коротких новостей
// и по плотности текста часто «побеждают» саму статью, превращаясь в дайджест.
// Проверка отдельная (не зависит от has_noise_class/kKeep): классы вроде
// «news-catalog» содержат подстроку «news» и иначе защищаются как контент.
bool is_listing_class(const std::string& tag) {
    static const char* kListing[] = {
        "catalog", "news-catalog", "additional-news", "news-list",
        "news-feed", "newsfeed", "more-news", "other-news", "related-news",
        "latest-news", "top-news", "popular-news", "feed", "listing",
        "tab-news", "archive-list", "news-archive"
    };
    const std::string cls = get_attr(tag, "class") + " " + get_attr(tag, "id") +
                            " " + get_attr(tag, "role");
    if (cls.empty()) return false;
    for (const char* k : kListing) {
        if (cls.find(k) != std::string::npos) return true;
    }
    return false;
}

// Находит открывающий тег <tag с учётом границы имени (за <tag идёт пробел,
// '>', '/' или перевод строки), начиная с pos. Возвращает позицию '<' или npos.
std::size_t find_tag_open(const std::string& html, std::size_t pos,
                          const std::string& tag) {
    const std::string pat = "<" + tag;
    std::size_t p = pos;
    while ((p = html.find(pat, p)) != std::string::npos) {
        const char c = (p + pat.size() < html.size()) ? html[p + pat.size()] : '>';
        if (c == ' ' || c == '>' || c == '/' || c == '\t' || c == '\n') return p;
        p += pat.size();
    }
    return std::string::npos;
}

// Удаляет поддерево тега tag, начиная с открывающего '<' на open_pos, с учётом
// вложенности одноимённых тегов. Изменяет html, возвращает новую позицию.
std::size_t erase_tag_subtree(std::string& html, std::size_t open_pos,
                              const std::string& tag) {
    const std::size_t gt = html.find('>', open_pos);
    if (gt == std::string::npos) return open_pos + 1;
    const std::string close = "</" + tag;
    int depth = 1;
    std::size_t p = gt + 1;
    while (p < html.size()) {
        const std::size_t no = find_tag_open(html, p, tag);
        const std::size_t nc = html.find(close, p);
        if (nc == std::string::npos) break;
        if (no != std::string::npos && no < nc) {
            ++depth;
            p = no + 1;
        } else {
            --depth;
            p = nc + close.size();
            if (depth == 0) break;
        }
    }
    html.erase(open_pos, p - open_pos);
    return open_pos;
}

// Вырезает из HTML «не-статьи»: сайдбары/виджеты/рекламу/навигацию. Удаляет
// целиком контейнеры aside/nav/footer/header/form и div/section с «шумным»
// class/id. Возвращает очищенный HTML, из которого дальше ищутся статьи.
std::string strip_non_article_regions(const std::string& html) {
    std::string out = html;
    for (const char* t : {"aside", "nav", "footer", "header", "form"}) {
        std::size_t p = 0;
        while ((p = find_tag_open(out, p, t)) != std::string::npos) {
            p = erase_tag_subtree(out, p, t);
        }
    }
    for (const char* t : {"div", "section"}) {
        std::size_t p = 0;
        while ((p = find_tag_open(out, p, t)) != std::string::npos) {
            const std::size_t gt = out.find('>', p);
            if (gt == std::string::npos) break;
            const std::string tag = out.substr(p, gt - p + 1);
            if (has_noise_class(tag)) {
                p = erase_tag_subtree(out, p, t);
            } else {
                p = gt + 1;
            }
        }
    }
    return out;
}

// Вырезает блоки-ленты/каталоги новостей (news-catalog, additional-news и пр.),
// чтобы их плотный список новостей не «побеждал» саму статью в эвристике
// плотности (иначе в теле оказывается дайджест). НЕ применяется при поиске
// списка статей на странице-листинге — там такие блоки как раз содержат сами
// новости, поэтому strip_non_article_regions их не трогает.
std::string strip_listing_regions(const std::string& html) {
    std::string out = html;
    for (const char* t : {"div", "section", "ul", "li"}) {
        std::size_t p = 0;
        while ((p = find_tag_open(out, p, t)) != std::string::npos) {
            const std::size_t gt = out.find('>', p);
            if (gt == std::string::npos) break;
            const std::string tag = out.substr(p, gt - p + 1);
            if (is_listing_class(tag)) {
                p = erase_tag_subtree(out, p, t);
            } else {
                p = gt + 1;
            }
        }
    }
    return out;
}

// --- разбор входного материала (plaintext): автор в отдельном абзаце -------

// Трим краёв (без схлопывания внутренних пробелов/переводов строк).
std::string trim_only(const std::string& s) {
    const std::size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const std::size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Первый code point строки (UTF-8).
unsigned int first_cp_of(const std::string& s) {
    if (s.empty()) return 0;
    const unsigned char b0 = static_cast<unsigned char>(s[0]);
    if (b0 < 0x80) return b0;
    unsigned int cp = 0;
    int adv = 1;
    if ((b0 & 0xE0) == 0xC0) { adv = 2; cp = b0 & 0x1F; }
    else if ((b0 & 0xF0) == 0xE0) { adv = 3; cp = b0 & 0x0F; }
    else if ((b0 & 0xF8) == 0xF0) { adv = 4; cp = b0 & 0x07; }
    else return b0;
    for (int k = 1; k < adv; ++k) {
        const unsigned char bk = static_cast<unsigned char>(s[k]);
        cp = (cp << 6) | (bk & 0x3F);
    }
    return cp;
}

// Заглавный ли code point (кириллица/латиница/Han/кана/хангыль).
bool is_title_case_cp(unsigned int cp) {
    if (cp >= 0x0410 && cp <= 0x042F) return true;   // заглавная кириллица
    if (cp >= 'A' && cp <= 'Z') return true;          // латиница A–Z
    if ((cp >= 0x3400 && cp <= 0x4DBF) ||             // CJK Ext A
        (cp >= 0x4E00 && cp <= 0x9FFF) ||             // CJK Unified
        (cp >= 0x3040 && cp <= 0x30FF) ||             // кана
        (cp >= 0xAC00 && cp <= 0xD7AF)) return true;  // хангыль
    return false;
}

// Посимвольное (code-point) сравнение с игнором регистра для кириллицы/латиницы.
bool cp_equal_ci(unsigned int a, unsigned int b) {
    if (a == b) return true;
    if (a >= 'A' && a <= 'Z' && b == a + 32) return true;
    if (b >= 'A' && b <= 'Z' && a == b + 32) return true;
    if (a >= 0x0410 && a <= 0x042F && b == a + 0x20) return true;
    if (b >= 0x0410 && b <= 0x042F && a == b + 0x20) return true;
    return false;
}

// Строка → вектор code points (UTF-8).
std::vector<unsigned int> utf8_codepoints(const std::string& s) {
    std::vector<unsigned int> out;
    std::size_t i = 0;
    const std::size_t n = s.size();
    while (i < n) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        unsigned int cp = 0;
        int adv = 1;
        if (b0 < 0x80) { cp = b0; adv = 1; }
        else if ((b0 & 0xE0) == 0xC0) { adv = 2; cp = b0 & 0x1F; }
        else if ((b0 & 0xF0) == 0xE0) { adv = 3; cp = b0 & 0x0F; }
        else if ((b0 & 0xF8) == 0xF0) { adv = 4; cp = b0 & 0x07; }
        else { cp = b0; adv = 1; }
        for (int k = 1; k < adv; ++k) {
            const unsigned char bk = static_cast<unsigned char>(s[i + k]);
            cp = (cp << 6) | (bk & 0x3F);
        }
        i += adv;
        out.push_back(cp);
    }
    return out;
}

// Байтовая длина первых `n` code points строки (для сдвига позиции).
std::size_t byte_len_of_cps(const std::string& s, std::size_t n) {
    std::size_t i = 0, count = 0;
    const std::size_t len = s.size();
    while (i < len && count < n) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        int adv = 1;
        if (b0 < 0x80) adv = 1;
        else if ((b0 & 0xE0) == 0xC0) adv = 2;
        else if ((b0 & 0xF0) == 0xE0) adv = 3;
        else if ((b0 & 0xF8) == 0xF0) adv = 4;
        i += adv;
        ++count;
    }
    return i;
}

// 0 — не маркер; 1 — маркер + имя (name заполнено); 2 — только маркер
// (имя в следующем абзаце). p — уже схлопнутый/отримленный текст абзаца.
int classify_author_marker(const std::string& p, std::string& name) {
    name.clear();
    const std::string s = trim_only(p);
    if (s.empty()) return 0;
    const std::vector<unsigned int> cps = utf8_codepoints(s);

    // Маркеры отсортированы по убыванию длины (сначала составные).
    static const char* kMarkers[] = {
        "автор оригинала", "автор статьи", "автор", "by", "author", "作者"
    };
    for (const char* m : kMarkers) {
        const std::vector<unsigned int> mk = utf8_codepoints(m);
        if (cps.size() < mk.size()) continue;
        bool ok = true;
        for (std::size_t i = 0; i < mk.size(); ++i) {
            if (!cp_equal_ci(cps[i], mk[i])) { ok = false; break; }
        }
        if (!ok) continue;
        // Граница после маркера: конец, ':', полноширинное '：', пробел/таб.
        if (cps.size() > mk.size()) {
            const unsigned int nx = cps[mk.size()];
            if (!(nx == ':' || nx == 0xFF1A || nx == ' ' || nx == '\t' ||
                  nx == '\n' || nx == '\r'))
                continue;
        }
        // Сдвиг за маркер (по байтам) и пропуск разделителей.
        std::size_t pos = byte_len_of_cps(s, mk.size());
        while (pos < s.size()) {
            const unsigned char c = static_cast<unsigned char>(s[pos]);
            if (c == ' ' || c == '\t' || c == ':' || c == '\n' || c == '\r') {
                ++pos;
                continue;
            }
            if (s.compare(pos, 3, "：") == 0) { pos += 3; continue; }
            break;
        }
        std::string nm = trim_only(s.substr(pos));
        const std::size_t src = nm.find("来源");  // кит. «источник» в склейке
        if (src != std::string::npos) nm = trim_only(nm.substr(0, src));
        if (!nm.empty()) { name = nm; return 1; }
        return 2;  // маркер без имени — имя в следующем абзаце
    }
    return 0;
}

// Походит ли абзац (без маркера) на строку-имя автора: 1–3 слова, каждое с
// заглавной буквы (ФИО/инициалы), последний символ — не пунктуация предложения.
bool looks_like_name_paragraph(const std::string& p, std::string& name) {
    name.clear();
    const std::string s = trim_only(p);
    const std::size_t len = s.size();
    if (len < 2 || len > 60) return false;

    // Токенизация по пробелам.
    std::vector<std::string> toks;
    std::string cur;
    for (char c : s) {
        if (c == ' ' || c == '\t') {
            if (!cur.empty()) { toks.push_back(cur); cur.clear(); }
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) toks.push_back(cur);
    if (toks.empty() || toks.size() > 3) return false;

    // Последний символ не должен быть знаком конца предложения.
    const unsigned char last = static_cast<unsigned char>(s.back());
    if (last == '.' || last == '!' || last == '?' || last == ';' ||
        last == ':' || last == ',' || last == 0xE2)  // 0xE2 — начало '…'
        return false;

    bool has_long = false;
    for (const std::string& t : toks) {
        if (t.size() >= 2) has_long = true;
        if (t.find_first_of("0123456789") != std::string::npos) return false;
        // каждое слово должно начинаться с заглавной буквы (иначе это обычное
        // предложение, где заглавная только первая буква).
        if (!is_title_case_cp(first_cp_of(t))) return false;
    }
    if (!has_long) return false;
    name = s;
    return true;
}

// Сборка тела: выбрасываем строки с индексами из drop, склеиваем переводами
// строк и схлопываем 3+ пустых строки в 2.
std::string rebuild_body_skipping(const std::vector<std::string>& lines,
                                  const std::vector<char>& drop) {
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (drop[i]) continue;
        out += lines[i];
        out += '\n';
    }
    std::string col;
    col.reserve(out.size());
    int blank = 0;
    for (char c : out) {
        if (c == '\n') {
            ++blank;
            if (blank <= 2) col += c;
        } else {
            blank = 0;
            col += c;
        }
    }
    // трим краевых переводов
    const std::size_t b = col.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    const std::size_t e = col.find_last_not_of(" \t\r\n");
    return col.substr(b, e - b + 1);
}

} // namespace

// --- helpers на уровне namespace news_rewriter (видны снаружи анонимного ns) ---

// Значение атрибута внутри тега (attr="..." или attr='...').
std::string get_attr(const std::string& tag, const std::string& attr) {
    const std::string key = attr + "=";
    std::size_t p = 0;
    while ((p = tag.find(key, p)) != std::string::npos) {
        std::size_t v = p + key.size();
        while (v < tag.size() && (tag[v] == ' ' || tag[v] == '\t')) ++v;
        if (v < tag.size() && (tag[v] == '"' || tag[v] == '\'')) {
            const char quote = tag[v++];
            const std::size_t e = tag.find(quote, v);
            if (e != std::string::npos) return tag.substr(v, e - v);
        }
        p += key.size();
    }
    return "";
}

// Резолв относительного href в абсолютный URL по базовому адресу страницы.
std::string resolve_page_url(const std::string& href, const std::string& base) {
    if (href.empty() || base.empty()) return href;
    if (href.find("://") != std::string::npos) return href;        // уже абсолютный
    if (href.size() >= 2 && href[0] == '/' && href[1] == '/') {    // //host/path
        const std::size_t scheme = base.find("://");
        if (scheme == std::string::npos) return href;
        return base.substr(0, scheme + 3) + href.substr(2);
    }
    const std::size_t scheme = base.find("://");
    if (scheme == std::string::npos) return href;
    const std::size_t host_end = base.find('/', scheme + 3);
    const std::string origin = host_end == std::string::npos
                                    ? base : base.substr(0, host_end);
    if (!href.empty() && href[0] == '/') return origin + href;     // /path
    const std::size_t last_slash = base.rfind('/');
    const std::string dir = last_slash != std::string::npos
                                 ? base.substr(0, last_slash + 1) : origin + "/";
    return dir + href;
}

// Похоже ли href на ссылку на отдельную статью (отсекаем навигацию/ассеты).
bool is_article_href(const std::string& href) {
    if (href.empty()) return false;
    if (href.compare(0, 11, "javascript:") == 0) return false;
    if (href.compare(0, 7, "mailto:") == 0) return false;
    if (href.compare(0, 4, "tel:") == 0) return false;
    if (href[0] == '#') return false;
    const std::size_t q = href.find('?');
    const std::string path = (q == std::string::npos) ? href : href.substr(0, q);
    const std::size_t dot = path.find_last_of('.');
    if (dot != std::string::npos) {
        const std::string ext = path.substr(dot + 1);
        if (ext == "css" || ext == "js" || ext == "json" || ext == "xml" ||
            ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "gif" ||
            ext == "webp" || ext == "svg" || ext == "ico" || ext == "pdf") {
            return false;
        }
    }
    return true;
}

std::vector<ExternalLink> extract_external_links(const std::string& html,
                                                 const std::string& base_url) {
    std::vector<ExternalLink> out;
    std::set<std::string> seen;
    const std::string base_host = host_of(base_url);

    std::size_t pos = 0;
    while ((pos = html.find("<a ", pos)) != std::string::npos) {
        const std::size_t gt = html.find('>', pos);
        if (gt == std::string::npos) break;
        const std::string tag = html.substr(pos, gt - pos + 1);
        const std::string raw_href = get_attr(tag, "href");
        pos = gt + 1;  // продолжаем поиск со следующего символа

        // Служебные/якорные ссылки отсекаем сразу.
        if (raw_href.empty() || raw_href[0] == '#' ||
            raw_href.compare(0, 11, "javascript:") == 0 ||
            raw_href.compare(0, 7, "mailto:") == 0 ||
            raw_href.compare(0, 4, "tel:") == 0) {
            continue;
        }

        const std::string href = resolve_page_url(raw_href, base_url);
        // Только внешние (чужой хост относительно источника).
        if (host_of(href) == base_host) continue;
        // Ассеты (картинки/скрипты/файлы) не несут смысловой ссылки.
        if (!is_article_href(href)) continue;

        // Видимый текст якоря: до закрывающего </a>.
        std::string text;
        const std::size_t close = html.find("</a", pos);
        if (close != std::string::npos) {
            text = html_to_text(html.substr(pos, close - pos));
        }
        // Лёгкая очистка краёв пробелов.
        const std::size_t b = text.find_first_not_of(" \t\r\n");
        std::string norm = (b == std::string::npos)
                                ? std::string()
                                : text.substr(b, text.find_last_not_of(" \t\r\n") - b + 1);
        if (norm.empty()) {
            // Нет текста (напр. ссылка-картинка) — берём хост как подпись.
            norm = host_of(href);
        }
        if (norm.size() > 200) norm = norm.substr(0, 200);

        // Ссылка на источник: rel="nofollow" и/или обёртка <noindex> — так
        // сайты обычно размечают ссылки на первоисточник/чужие материалы.
        bool source_ref =
            get_attr(tag, "rel").find("nofollow") != std::string::npos;
        if (!source_ref) {
            const std::size_t no_open = html.rfind("<noindex", pos);
            const std::size_t no_close = html.rfind("</noindex", pos);
            source_ref = no_open != std::string::npos &&
                         (no_close == std::string::npos || no_open > no_close);
        }

        // Дедуп по URL (сохраняем первое вхождение с непустым текстом).
        if (!seen.insert(href).second) continue;
        out.push_back({href, norm, source_ref});
    }
    return out;
}

bool extract_author_from_text(const std::string& text, std::string& author,
                              std::string& body) {
    author.clear();
    body = text;

    // Нормализация переводов строк (\r\n / \r → \n).
    std::string norm;
    norm.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') continue;  // \r съедаем
            norm += '\n';
        } else {
            norm += c;
        }
    }

    // Разбивка на строки.
    std::vector<std::string> lines;
    {
        std::string cur;
        for (char c : norm) {
            if (c == '\n') { lines.push_back(cur); cur.clear(); }
            else cur += c;
        }
        lines.push_back(cur);
    }

    // Группировка в абзацы: непустые строки подряд → один абзац (схлопывание
    // внутренних пробелов внутри строки уже есть в trim_only).
    struct Para { std::size_t first; std::size_t last; std::string text; int nlines; };
    std::vector<Para> paras;
    {
        std::size_t i = 0;
        const std::size_t n = lines.size();
        while (i < n) {
            while (i < n && trim_only(lines[i]).empty()) ++i;
            if (i >= n) break;
            const std::size_t first = i;
            int nlines = 0;
            std::string joined;
            while (i < n && !trim_only(lines[i]).empty()) {
                if (!joined.empty()) joined += ' ';
                joined += trim_only(lines[i]);
                ++i;
                ++nlines;
            }
            Para p;
            p.first = first;
            p.last = i - 1;
            p.text = joined;
            p.nlines = nlines;
            paras.push_back(p);
        }
    }

    if (paras.empty()) return false;

    // 1) Маркер в любом абзаце (требование: автор в отдельном абзаце).
    for (std::size_t k = 0; k < paras.size(); ++k) {
        std::string nm;
        const int r = classify_author_marker(paras[k].text, nm);
        if (r == 1) {
            author = nm;
            std::vector<char> drop(lines.size(), 0);
            for (std::size_t li = paras[k].first; li <= paras[k].last; ++li)
                drop[li] = 1;
            body = rebuild_body_skipping(lines, drop);
            return true;
        }
        if (r == 2 && k + 1 < paras.size()) {
            // Имя — в следующем абзаце.
            const std::string nm2 = trim_only(paras[k + 1].text);
            if (!nm2.empty()) {
                author = nm2;
                std::vector<char> drop(lines.size(), 0);
                for (std::size_t li = paras[k].first; li <= paras[k].last; ++li)
                    drop[li] = 1;
                for (std::size_t li = paras[k + 1].first;
                     li <= paras[k + 1].last; ++li)
                    drop[li] = 1;
                body = rebuild_body_skipping(lines, drop);
                return true;
            }
        }
    }

    // 2) Без маркера: последний абзац, состоящий из одной строки, похож на имя.
    const Para& last = paras.back();
    if (last.nlines == 1) {
        std::string nm;
        if (looks_like_name_paragraph(last.text, nm)) {
            author = nm;
            std::vector<char> drop(lines.size(), 0);
            for (std::size_t li = last.first; li <= last.last; ++li)
                drop[li] = 1;
            body = rebuild_body_skipping(lines, drop);
            return true;
        }
    }

    return false;
}

std::string html_to_text(const std::string& html) {
    std::string out;
    out.reserve(html.size());
    const std::size_t n = html.size();
    std::size_t i = 0;

    while (i < n) {
        const char c = html[i];

        if (c == '<') {
            // комментарий
            if (html.compare(i, 4, "<!--") == 0) {
                const std::size_t end = html.find("-->", i + 4);
                i = (end == std::string::npos) ? n : end + 3;
                continue;
            }
            // закрывающий тег
            if (i + 1 < n && html[i + 1] == '/') {
                const std::size_t gt = html.find('>', i);
                i = (gt == std::string::npos) ? n : gt + 1;
                continue;
            }
            std::size_t name_end = 0;
            const std::string name = tag_name(html, i, &name_end);
            const std::size_t gt = html.find('>', i);
            if (gt == std::string::npos) break;

            if (is_skip_content_tag(name)) {
                // выбросить всё содержимое до закрывающего тега
                const std::size_t close = find_close_tag(html, gt + 1, name);
                i = (close == std::string::npos) ? n : close;
                continue;
            }
            if (is_block_tag(name)) {
                if (!out.empty() && out.back() != '\n') out += '\n';
            }
            i = gt + 1;
            (void)name_end;
            continue;
        }

        if (c == '&') {
            const std::size_t semi = html.find(';', i);
            if (semi != std::string::npos && semi - i <= 12) {
                const std::string dec = decode_entity(html.substr(i + 1, semi - i - 1));
                if (!dec.empty()) {
                    out += dec;
                    i = semi + 1;
                    continue;
                }
            }
            out += c;
            ++i;
            continue;
        }

        out += c;
        ++i;
    }

    return normalize_lines(out);
}

ExtractedArticle extract_from_description(const std::string& desc) {
    ExtractedArticle result;
    result.body = html_to_text(desc);
    result.image = extract_image_url(desc);
    return result;
}

// Проверка на целое слово-токен (а не подстроку): keyword должен быть
// отделён от соседей границами (начало/конец строки либо символ, не являющийся
// буквой/цифрой). CSS-классы используют и дефис '-', и подчёркивание '_' как
// разделители токенов (BEM: block__element--modifier), поэтому оба считаем
// границами. Иначе, например, "cover" в "...image-cover__image" не
// распознавался бы как обложка (за ним стоит '_'), и в качестве главного фото
// статьи возвращалась бы обложка, а настоящая иллюстрация из глубины текста —
// терялась. "discover" по-прежнему не совпадает с "cover" (буква 's' слева).
bool token_contains(const std::string& haystack, const char* keyword) {
    const std::size_t n = haystack.size();
    std::size_t k = 0;
    while (keyword[k]) ++k;
    if (k == 0 || n < k) return false;
    for (std::size_t i = 0; (i = haystack.find(keyword, i)) != std::string::npos; ) {
        const bool prev_ok = (i == 0) ||
            !std::isalnum(static_cast<unsigned char>(haystack[i - 1]));
        const std::size_t after = i + k;
        const bool next_ok = (after >= n) ||
            !std::isalnum(static_cast<unsigned char>(haystack[after]));
        if (prev_ok && next_ok) return true;
        i += k;  // продолжаем поиск после найденного вхождения
    }
    return false;
}

// Признаки «обложки»/декоративной картинки по class/id/role тега <img>:
// обложка статьи с наложением заголовка (Дзен: content--zen-image-cover),
// постер, hero, lead-картинка, баннер, лого и т.п. Такие изображения не
// являются фото материала и не должны попадать в тело/превью статьи как её
// главное фото. Проверка — по class/id/role (а не по URL), потому что обложка
// и реальное фото на одном сайте часто лежат на одном и том же CDN и
// отличаются только обёрткой (напр. zen-image-cover vs article-image-item).
bool is_cover_like_image_tag(const std::string& tag) {
    static const char* kCover[] = {
        "cover", "poster", "hero", "head-img", "head_image",
        "lead-image", "lead_image", "banner", "teaser", "preview",
        "watermark", "logo", "icon", "sprite", "avatar", "placeholder",
        "spacer", "thumb", "thumbnail", "overlay"
    };
    const std::string cls = get_attr(tag, "class") + " " + get_attr(tag, "id") +
                            " " + get_attr(tag, "role");
    if (cls.empty()) return false;
    for (const char* k : kCover) {
        if (token_contains(cls, k)) return true;
    }
    return false;
}

// Первое содержательное фото в HTML (в диапазоне [from, to), по умолчанию —
// весь html). Пропускает обложки/hero (is_cover_like_image_tag), логотипы и
// служебные картинки (kSkip, проверяются по всему тегу <img>, включая class/
// alt), а также картинки с явно заданными маленькими размерами (логотипы/
// иконки/превью), предпочитая src → data-src → data-lazy-src.
std::string first_content_image(const std::string& html,
                                std::size_t from,
                                std::size_t to) {
    // Декоративные/служебные картинки, которые не являются фото статьи.
    static const char* kSkip[] = {
        "logo", "icon", "og-images", "og_image", "preview", "social",
        "teaser", "watermark", "wm_", "spacer", "sprite", "placeholder",
        "banner", "advert", "pixel", "blank", "1x1", "tracking"
    };
    std::size_t pos = from;
    while ((pos = html.find("<img", pos)) != std::string::npos && pos < to) {
        const std::size_t gt = html.find('>', pos);
        if (gt == std::string::npos || gt >= to) break;
        const std::string tag = html.substr(pos, gt - pos + 1);
        // Обложка/hero/постер — не фото статьи, берём следующее изображение.
        // Иначе на Дзене в качестве главного фото попадает обложка с надписями
        // поверх изображения, а не настоящее фото из текста.
        if (is_cover_like_image_tag(tag)) { pos = gt + 1; continue; }
        // Явно маленькие картинки (логотипы/иконки/превью, напр. ширина≤300 и
        // высота≤300) — не фото статьи. Пример: news.sciencenet.cn, где
        // <img src="/images/news.jpg" width="231" height="84"> — общий логотип
        // в шапке, а настоящая иллюстрация — крупная картинка в теле статьи.
        const std::string w = get_attr(tag, "width");
        const std::string h = get_attr(tag, "height");
        if (!w.empty() && !h.empty()) {
            bool okw = false, okh = false;
            const long wi = std::strtol(w.c_str(), nullptr, 10);
            const long hi = std::strtol(h.c_str(), nullptr, 10);
            if (wi > 0) okw = true;
            if (hi > 0) okh = true;
            if (okw && okh && wi <= 300 && hi <= 300) { pos = gt + 1; continue; }
        }
        std::string src = get_attr(tag, "src");
        if (src.empty()) src = get_attr(tag, "data-src");
        if (src.empty()) src = get_attr(tag, "data-lazy-src");
        if (!src.empty() && src.find("data:") != 0) {
            // GIF почти всегда — анимированная картинка или UI-иконка
            // (комментарии, спиннеры, «палочки»), а не фото статьи. Пропускаем,
            // чтобы вместо отсутствующей иллюстрации не подставлялась
            // «заглушка» (пример: news.sciencenet.cn, где /images/newcomm.gif —
            // иконка комментариев, хотя в статье иллюстрации нет вообще).
            const std::size_t q = src.find_first_of("?#");
            std::string path = (q == std::string::npos) ? src : src.substr(0, q);
            for (char& c : path) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".gif") == 0) {
                pos = gt + 1;
                continue;
            }
            std::string low = tag;
            for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            bool skip = false;
            for (const char* k : kSkip) {
                if (low.find(k) != std::string::npos) { skip = true; break; }
            }
            if (!skip) return src;
        }
        pos = gt + 1;
    }
    return "";
}



namespace {

// Результат извлечения тела: текст и диапазон [start, end) в исходном HTML,
// соответствующий выбранному региону «прозы». Используется, чтобы брать
// заголовок из ТОГО ЖЕ региона, что и тело (иначе первый <h1> страницы может
// принадлежать другому блоку/секции и «разъезжаться» с телом).
struct BodyResult {
    std::string text;
    std::size_t start = 0;   // начало выбранного региона в html
    std::size_t end = 0;     // конец выбранного региона в html
};

// Первый заголовок h1..h3 внутри диапазона [from, to) HTML (без вложенных тегов).
std::string first_heading_in_range(const std::string& html, std::size_t from,
                                   std::size_t to) {
    static const char* kH[] = {"h1", "h2", "h3"};
    for (const char* h : kH) {
        const std::string open = std::string("<") + h;
        std::size_t p = html.find(open, from);
        while (p != std::string::npos && p < to) {
            const std::size_t gt = html.find('>', p);
            if (gt == std::string::npos) break;
            const std::size_t close = html.find("</" + std::string(h), gt);
            if (close == std::string::npos) break;
            const std::string t =
                html_to_text(html.substr(gt + 1, close - (gt + 1)));
            if (!t.empty()) return t;
            p = html.find(open, close);
        }
    }
    return "";
}

// Заголовок страницы: <h1> (заголовок статьи) или <title> (fallback). Без
// привязки к региону тела — запасной вариант.
std::string extract_title_legacy(const std::string& html) {
    // <h1>
    const std::size_t h_open = html.find("<h1");
    if (h_open != std::string::npos) {
        const std::size_t h_gt = html.find('>', h_open);
        const std::size_t h_close = html.find("</h1", h_gt);
        if (h_gt != std::string::npos && h_close != std::string::npos) {
            const std::string h = html_to_text(html.substr(h_gt + 1, h_close - h_gt - 1));
            if (!h.empty()) return h;
        }
    }
    // <title>
    const std::size_t t_open = html.find("<title");
    if (t_open != std::string::npos) {
        const std::size_t t_gt = html.find('>', t_open);
        const std::size_t t_close = html.find("</title", t_gt);
        if (t_gt != std::string::npos && t_close != std::string::npos) {
            const std::string t = html_to_text(html.substr(t_gt + 1, t_close - t_gt - 1));
            if (!t.empty()) return t;
        }
    }
    return "";
}

// Заголовок страницы, привязанный к региону тела [region_start, region_end):
// берём первый заголовок h1..h3 внутри (или чуть выше — <h1> часто прямо перед
// первым абзацем) выбранного региона «прозы». Если в регионе заголовка нет —
// запасной вариант extract_title_legacy (первый <h1>/<title> страницы).
std::string extract_title(const std::string& html, std::size_t region_start,
                          std::size_t region_end) {
    if (region_end > region_start) {
        // h1 статьи обычно сразу перед первым абзацем — ищем с небольшим
        // запасом выше начала региона тела.
        const std::size_t from = region_start > 4096 ? region_start - 4096 : 0;
        const std::string t = first_heading_in_range(html, from, region_end);
        if (!t.empty()) return t;
    }
    return extract_title_legacy(html);
}

// Тело страницы: эвристика по плотности текста. HTML разбивается на блоки по
// блочным тегам; блоки внутри nav/header/footer/aside/form и заголовки h1..h6
// исключаются как заведомо не-статья. Среди оставшихся блоков «прозой»
// считаются те, что содержат достаточно слов/букв, высокую плотность текста
// и НЕПЛОТНУЮ долю ссылок (link density): меню/ленты/«похожие материалы» — это
// почти всегда списки ссылок, и они отсеиваются по объёму «прокликиваемого»
// текста независимо от имён классов (так извлекается статья из обёрток
// «widget/card» на библиотечных CMS, регрессия libkolch.ru). Берётся самый
// длинный связный набор таких блоков — это и есть текст статьи. Возвращает
// также диапазон [start, end) в исходном HTML для выбранного региона, чтобы
// заголовок можно было взять из того же места (см. extract_title).

// Порог доли текста, находящегося внутри ссылок: блок с большей долей
// считается меню/лентой и не может быть частью статьи.
constexpr double kMaxLinkDensity = 0.55;

// Число «букв» текста, заключённого в <a>...</a> в данном фрагменте HTML.
// Используется для расчёта link density блока (меню/ленты ссылок не статья).
std::size_t link_letters_in(const std::string& html) {
    std::size_t total = 0;
    std::size_t p = 0;
    while ((p = find_tag_open(html, p, "a")) != std::string::npos) {
        const std::size_t gt = html.find('>', p);
        if (gt == std::string::npos) break;
        const std::size_t close = html.find("</a", gt);
        if (close == std::string::npos) break;
        total += letter_count(html_to_text(html.substr(gt + 1, close - gt - 1)));
        p = close;
    }
    return total;
}

BodyResult extract_body(const std::string& html) {
    enum class BlockKind { kEmpty, kCandidate, kOther };

    struct Block {
        std::string html;
        bool noise;    // внутри nav/header/footer/aside/form
        bool heading;  // внутри h1..h6
    };

    // -- разбор HTML на блоки по блочным тегам --------------------------------
    std::vector<Block> blocks;
    std::vector<std::size_t> block_start;  // позиция в html, с которой начат блок
    const std::size_t n = html.size();
    std::size_t i = 0;
    std::size_t cur_start = 0;
    Block cur;
    std::size_t noise_depth = 0;        // nav/header/footer/aside/form
    std::size_t noise_class_depth = 0;  // div/section с «шумным» классом
    // стек: для каждого открытого div/section — был ли у него «шумный» класс.
    std::vector<bool> noise_class_stack;
    bool heading_flag = false;

    auto flush = [&]() {
        block_start.push_back(cur_start);
        blocks.push_back(cur);
        cur = Block{};
        cur_start = i;  // следующий блок начнётся с текущей позиции
    };

    while (i < n) {
        if (html[i] == '<') {
            if (html.compare(i, 4, "<!--") == 0) {
                const std::size_t end = html.find("-->", i + 4);
                i = (end == std::string::npos) ? n : end + 3;
                continue;
            }
            if (i + 1 < n && html[i + 1] == '/') {
                std::size_t name_end = 0;
                const std::string name = tag_name(html, i, &name_end);
                if (is_noise_container(name) && noise_depth > 0) --noise_depth;
                if ((name == "div" || name == "section") && !noise_class_stack.empty()) {
                    if (noise_class_stack.back()) --noise_class_depth;
                    noise_class_stack.pop_back();
                }
                const std::size_t gt = html.find('>', i);
                if (gt == std::string::npos) break;
                cur.html += " ";
                i = gt + 1;
                continue;
            }
            std::size_t name_end = 0;
            const std::string name = tag_name(html, i, &name_end);
            const std::size_t gt = html.find('>', i);
            if (gt == std::string::npos) break;

            if (is_skip_content_tag(name)) {
                const std::size_t close = find_close_tag(html, gt + 1, name);
                i = (close == std::string::npos) ? n : close;
                continue;
            }
            if (is_block_tag(name)) {
                flush();
                if (is_noise_container(name)) ++noise_depth;
                if (name == "div" || name == "section") {
                    const bool is_nc = has_noise_class(html.substr(i, gt - i + 1));
                    noise_class_stack.push_back(is_nc);
                    if (is_nc) ++noise_class_depth;
                }
                if (is_heading_tag(name)) heading_flag = true;
                // флаги фиксируются при создании блока, чтобы закрывающий
                // тег (например, </nav>) не «снял» их с уже идущего текста.
                cur.noise = (noise_depth > 0 || noise_class_depth > 0);
                cur.heading = heading_flag;
                heading_flag = false;
            }
            i = gt + 1;
            (void)name_end;
            continue;
        }
        cur.html += html[i];
        ++i;
    }
    flush();

    // -- оценка каждого блока --------------------------------------------------
    struct Scored {
        std::string text;
        std::size_t letters = 0;
        std::size_t link_letters = 0;
        std::size_t words = 0;
        double density = 0.0;
        double link_density = 0.0;
        BlockKind kind = BlockKind::kOther;
    };
    std::vector<Scored> scored(blocks.size());
    for (std::size_t b = 0; b < blocks.size(); ++b) {
        const Block& blk = blocks[b];
        Scored& s = scored[b];
        s.text = html_to_text(blk.html);
        s.letters = letter_count(s.text);
        // Блоки покрывают НЕПРЕРЫВНЫЕ регионы исходного HTML ([block_start[b],
        // block_start[b+1])): теги из блока распарсером не сохраняются (в blk.html
        // только текст), поэтому долю ссылок считаем по сырому фрагменту.
        const std::size_t rstart = block_start[b];
        const std::size_t rend =
            (b + 1 < block_start.size()) ? block_start[b + 1] : html.size();
        s.link_letters = link_letters_in(html.substr(rstart, rend - rstart));
        s.words = word_count(s.text);
        s.density = text_density(s.text);
        s.link_density =
            s.letters ? static_cast<double>(s.link_letters) /
                            static_cast<double>(s.letters)
                      : 0.0;
        if (blk.noise || blk.heading) {
            s.kind = BlockKind::kOther;      // заведомо не-статья
        } else if (s.text.empty()) {
            s.kind = BlockKind::kEmpty;      // пустышка не рвёт связку абзацев
        } else if (s.letters >= 15 && s.density >= 0.5 &&
                   (s.words >= 2 || has_nospace_script(s.text)) &&
                   s.link_density <= kMaxLinkDensity) {
            s.kind = BlockKind::kCandidate;  // «проза» — кандидат в статью
            // Для языков без пробелов (китайский/японский/корейский/тайский)
            // word_count всегда равен 1, поэтому требование «несколько слов»
            // отключаем — иначе китайские абзацы отбрасывались бы как «шум»,
            // и в теле вместо статьи оказывался список похожих материалов.
            // link_density отсекает меню и ленты «ещё/похожие» — они почти
            // всегда состоят из ссылок, независимо от имён классов-обёрток.
        } else {
            s.kind = BlockKind::kOther;      // навигация/мусор — рвёт связку
        }
    }

    // -- выбор самого длинного связного набора «прозы» -------------------------
    std::size_t best_start = 0, best_end = 0, best_len = 0, best_letters = 0;
    std::size_t k = 0;
    while (k < scored.size()) {
        if (scored[k].kind == BlockKind::kOther) {
            ++k;
            continue;
        }
        const std::size_t start = k;
        std::size_t letters_sum = 0, len = 0;
        while (k < scored.size() && scored[k].kind != BlockKind::kOther) {
            if (scored[k].kind == BlockKind::kCandidate) {
                letters_sum += scored[k].letters;
                ++len;
            }
            ++k;
        }
        if (len > best_len || (len == best_len && letters_sum > best_letters)) {
            best_start = start;
            best_end = k;
            best_len = len;
            best_letters = letters_sum;
        }
    }

    // -- сборка результата ------------------------------------------------------
    BodyResult out;
    if (best_len > 0) {
        for (std::size_t b = best_start; b < best_end; ++b) {
            if (scored[b].kind != BlockKind::kCandidate) continue;
            if (!out.text.empty()) out.text += '\n';
            out.text += scored[b].text;
        }
        out.start = block_start[best_start];
        out.end = (best_end < block_start.size()) ? block_start[best_end] : n;
        return out;
    }

    // нет ни одного подходящего блока — fallback: самый длинный блок текста.
    std::size_t best_i = 0, best_l = 0;
    for (std::size_t b = 0; b < scored.size(); ++b) {
        if (scored[b].letters > best_l) {
            best_l = scored[b].letters;
            best_i = b;
        }
    }
    if (best_l > 0) {
        out.text = scored[best_i].text;
        out.start = block_start[best_i];
        out.end = (best_i + 1 < block_start.size()) ? block_start[best_i + 1] : n;
    }
    return out;
}

} // namespace

namespace {

bool has_selector_scheme(const SourceExtract& cfg) {
    return !cfg.title_selector.empty() || !cfg.body_selector.empty() ||
           !cfg.image_selector.empty() || !cfg.author_selector.empty() ||
           !cfg.date_selector.empty();
}

std::vector<std::string> split_selector_list(const std::string& text) {
    std::vector<std::string> out;
    std::string tok;
    for (char c : text) {
        if (c == ',') {
            const std::string t = tok;
            if (!t.empty()) out.push_back(t);
            tok.clear();
        } else if (!std::isspace(static_cast<unsigned char>(c)) || !tok.empty()) {
            tok += c;
        }
    }
    if (!tok.empty()) out.push_back(tok);
    return out;
}

const DomNode* find_selector(const DomNode& root, const std::string& text) {
    if (text.empty()) return nullptr;
    CssSelector sel;
    std::string err;
    if (!CssSelector::parse(text, &sel, &err)) return nullptr;
    return dom_find_first(root, sel);
}

std::string node_image_url(const DomNode& n, const std::string& base) {
    std::string v;
    if (n.tag == "meta") {
        v = n.attr("content");
    } else if (n.tag == "link") {
        v = n.attr("href");
    } else {
        v = n.attr("src");
        if (v.empty()) v = n.attr("data-src");
        if (v.empty()) v = n.attr("data-original");
        if (v.empty()) v = n.attr("href");
    }
    if (v.empty() || v.find("data:") == 0) return v;
    return resolve_url(v, base);
}

void collect_selector_body(const DomNode& n, bool is_root,
                           const CssSelector* end_sel,
                           const std::vector<CssSelector>& removes,
                           bool& stopped, std::string& out) {
    if (stopped) return;
    if (!is_root && end_sel && end_sel->matches(n)) {
        stopped = true;
        return;
    }
    for (const CssSelector& r : removes) {
        if (r.matches(n)) return;
    }
    const bool block = dom_is_block_tag(n.tag);
    if (block && !out.empty() && out.back() != '\n') out += '\n';
    out += n.text;
    for (const auto& c : n.children) {
        collect_selector_body(*c, false, end_sel, removes, stopped, out);
    }
    if (block && !out.empty() && out.back() != '\n') out += '\n';
}

// Извлечение по селекторной схеме. Недостающие поля добираются эвристикой,
// чтобы частичная схема не давала пустую статью.
ExtractedArticle extract_by_selectors(const std::string& html,
                                      const std::string& base_url,
                                      const SourceExtract& cfg) {
    ExtractedArticle result;
    DomDocument doc = DomDocument::parse(html);

    if (const DomNode* n = find_selector(*doc.root, cfg.title_selector))
        result.title = dom_text(*n);
    if (const DomNode* n = find_selector(*doc.root, cfg.image_selector))
        result.image = node_image_url(*n, base_url);
    if (const DomNode* n = find_selector(*doc.root, cfg.author_selector))
        result.author = dom_text(*n);
    if (const DomNode* n = find_selector(*doc.root, cfg.date_selector)) {
        std::string v = n->attr("datetime");
        if (v.empty()) v = dom_text(*n);
        result.published_at = parse_feed_time(v);
    }

    if (!cfg.body_selector.empty()) {
        if (const DomNode* body = find_selector(*doc.root, cfg.body_selector)) {
            CssSelector end_sel;
            bool has_end = false;
            if (!cfg.body_end_selector.empty()) {
                std::string err;
                has_end = CssSelector::parse(cfg.body_end_selector, &end_sel, &err);
            }
            std::vector<CssSelector> removes;
            for (const std::string& part : split_selector_list(cfg.remove_selectors)) {
                CssSelector sel;
                std::string err;
                if (CssSelector::parse(part, &sel, &err)) removes.push_back(std::move(sel));
            }
            std::string text;
            bool stopped = false;
            collect_selector_body(*body, true, has_end ? &end_sel : nullptr,
                                  removes, stopped, text);
            result.body = normalize_text(text);
        }
    }

    if (result.body.empty() || result.title.empty()) {
        const std::string cleaned =
            strip_listing_regions(strip_non_article_regions(html));
        const BodyResult body_res = extract_body(cleaned);
        if (result.body.empty()) result.body = body_res.text;
        if (result.title.empty())
            result.title = extract_title(cleaned, body_res.start, body_res.end);
    }
    if (result.image.empty()) {
        const std::string cleaned =
            strip_listing_regions(strip_non_article_regions(html));
        result.image = first_content_image(cleaned);
        if (result.image.empty()) result.image = extract_image_url(html);
        if (!result.image.empty() && result.image.find("data:") != 0)
            result.image = resolve_url(result.image, base_url);
    }
    if (result.author.empty()) result.author = extract_author(html);
    return result;
}

} // namespace

ExtractedArticle extract_page(const std::string& html, const std::string& base_url,
                            const SourceExtract& cfg) {
    ExtractedArticle result;

    // План 0: селекторная схема (точная, задаётся агентом или в UI).
    if (has_selector_scheme(cfg)) {
        return extract_by_selectors(html, base_url, cfg);
    }

    // План A: заданы маркеры — берём текст между ними.
    if (!cfg.body_marker.empty() || !cfg.title_marker.empty()) {
        if (!cfg.body_marker.empty()) {
            const std::size_t start = html.find(cfg.body_marker);
            if (start != std::string::npos) {
                const std::string rest = html.substr(start + cfg.body_marker.size());
                result.body = html_to_text(rest);
            }
        }
        if (!cfg.title_marker.empty()) {
            const std::size_t start = html.find(cfg.title_marker);
            if (start != std::string::npos) {
                const std::string rest = html.substr(start + cfg.title_marker.size());
                // до первого закрывающего тега или перевода строки
                std::size_t end = rest.find("</");
                const std::size_t nl = rest.find('\n');
                if (nl != std::string::npos && (end == std::string::npos || nl < end)) {
                    end = nl;
                }
                result.title = html_to_text(
                    rest.substr(0, end == std::string::npos ? std::string::npos : end));
            }
        }
        return result;
    }

    // План B: эвристика. Тело/заголовок извлекаем из очищенного HTML (без
    // сайдбаров/виджетов И блоков-каталогов новостей), иначе плотный блок
    // «списка новостей» выигрывает у самой статьи и попадает в тело как дайджест.
    const std::string cleaned =
        strip_listing_regions(strip_non_article_regions(html));
    const BodyResult body_res = extract_body(cleaned);
    result.body = body_res.text;
    result.title = extract_title(cleaned, body_res.start, body_res.end);
    // Картинка: ищем первое содержательное фото в теле статьи. Окно поиска
    // начинаем чуть раньше прозы (body_res.start - запас), чтобы захватить
    // лид-картинку перед первым абзацем, но НЕ захватываем шапку сайта
    // (логотип/баннер в самом верху документа). og:image / twitter:image и
    // поиск по всему документу — только запасные варианты.
    const std::size_t img_from = body_res.start > 8192 ? body_res.start - 8192 : 0;
    std::string img = first_content_image(cleaned, img_from);
    if (img.empty()) img = first_content_image(cleaned);
    if (img.empty()) img = extract_image_url(html);
    if (!img.empty() && img.find("data:") != 0) img = resolve_url(img, base_url);
    result.image = img;
    result.author = extract_author(html);
    return result;
}

ExtractedArticle extract_page_by_strategy(const std::string& html,
                                          const std::string& base_url,
                                          const SourceExtract& cfg,
                                          int strategy) {
    if (strategy < 0) return extract_page(html, base_url, cfg);
    const std::vector<ExtractionProposal> cands =
        extract_page_candidates(html, base_url, cfg);
    if (cands.empty()) return extract_page(html, base_url, cfg);
    for (const ExtractionProposal& c : cands) {
        if (c.strategy == strategy) return c.article;
    }
    const std::size_t idx = static_cast<std::size_t>(strategy) < cands.size()
                                ? static_cast<std::size_t>(strategy)
                                : cands.size() - 1;
    return cands[idx].article;
}

std::vector<ExtractedArticle> extract_page_items(const std::string& html,
                                                const std::string& base_url,
                                                const SourceExtract& cfg) {
    // Маркеры/селекторы заданы — это одна конкретная статья, возвращаем как есть.
    if (has_selector_scheme(cfg) || !cfg.body_marker.empty() ||
        !cfg.title_marker.empty()) {
        std::vector<ExtractedArticle> v;
        v.push_back(extract_page(html, base_url, cfg));
        return v;
    }

    // Убираем «постоянную» информацию (сайдбары/виджеты/рекламу), чтобы она не
    // попала в выдачу как отдельная статья, затем ищем блоки новостей.
    const std::string cleaned = strip_non_article_regions(html);

    // Список/категория: сначала по тегам <article> (основной путь).
    std::vector<ExtractedArticle> items = detect_article_tags(cleaned, base_url);
    if (items.size() >= 2) return items;

    // Запасной путь: повторяющиеся ссылки на новости.
    std::vector<ExtractedArticle> anchors = detect_anchor_items(cleaned, base_url);
    if (anchors.size() >= 2) return anchors;

    // Не список — вся страница как одна статья (поведение extract_page).
    std::vector<ExtractedArticle> single;
    single.push_back(extract_page(cleaned, base_url, cfg));
    return single;
}

std::vector<ExtractionProposal> extract_page_candidates(
        const std::string& html,
        const std::string& base_url,
        const SourceExtract& cfg) {
    std::vector<ExtractionProposal> out;

    // Маркеры/селекторы заданы — детерминированное извлечение, ровно один вариант.
    if (has_selector_scheme(cfg) || !cfg.body_marker.empty() ||
        !cfg.title_marker.empty()) {
        ExtractionProposal p;
        p.article = extract_page(html, base_url, cfg);
        p.strategy = 0;
        p.strategy_name = has_selector_scheme(cfg) ? "селекторы" : "маркеры";
        p.score = static_cast<double>(letter_count(p.article.body));
        out.push_back(std::move(p));
        return out;
    }

    const std::string cleaned =
        strip_listing_regions(strip_non_article_regions(html));

    // Стратегия 0: полный авто (заголовок из h1/<title>, тело по density,
    // обложка — первое содержательное фото из тела статьи).
    {
        ExtractionProposal p;
        const BodyResult body_res0 = extract_body(cleaned);
        p.article.body = body_res0.text;
        p.article.title = extract_title(cleaned, body_res0.start, body_res0.end);
        const std::size_t img_from0 =
            body_res0.start > 8192 ? body_res0.start - 8192 : 0;
        p.article.image = first_content_image(cleaned, img_from0);
        if (p.article.image.empty()) p.article.image = first_content_image(cleaned);
        if (p.article.image.empty()) p.article.image = extract_image_url(html);
        p.strategy = 0;
        p.strategy_name = "авто (density + фото из тела)";
        p.score = static_cast<double>(letter_count(p.article.body));
        out.push_back(std::move(p));
    }
    // Стратегия 1: тот же текст, но обложка — og:image / twitter:image (герой-
    // картинка сайта, часто несущая наложение заголовка/логотипа, которое
    // first_content_image намеренно пропускает).
    {
        ExtractionProposal p = out.front();
        p.article.image = extract_image_url(html);
        p.strategy = 1;
        p.strategy_name = "авто + обложка og:image";
        out.push_back(std::move(p));
    }
    // Стратегия 2: заголовок из <title> страницы + текст по density. Полезно,
    // когда h1 на странице — не заголовок статьи, а служебный (хлебные крошки).
    {
        ExtractionProposal p = out.front();
        std::size_t t_open = html.find("<title");
        if (t_open != std::string::npos) {
            const std::size_t t_gt = html.find('>', t_open);
            const std::size_t t_close = html.find("</title", t_gt);
            if (t_gt != std::string::npos && t_close != std::string::npos) {
                const std::string t =
                    html_to_text(html.substr(t_gt + 1, t_close - t_gt - 1));
                if (!t.empty()) p.article.title = t;
            }
        }
        p.strategy = 2;
        p.strategy_name = "заголовок <title> + текст (density)";
        out.push_back(std::move(p));
    }

    // Относительные ссылки на фото (частый случай: "/upload/...") резолвим в
    // абсолютные по базе страницы-источника, чтобы не дописывать домен вручную.
    for (auto& p : out) {
        if (!p.article.image.empty() && p.article.image.find("data:") != 0)
            p.article.image = resolve_url(p.article.image, base_url);
    }

    // Лучшие по «объёму» текста — первыми (чаще всего это и есть статья).
    std::stable_sort(out.begin(), out.end(),
                    [](const ExtractionProposal& a, const ExtractionProposal& b) {
                        return a.score > b.score;
                    });

    // Дедуп по (заголовок+тело), чтобы не предлагать одинаковые варианты.
    std::vector<ExtractionProposal> uniq;
    std::set<std::string> seen;
    for (auto& p : out) {
        const std::string key = p.article.title + "\n" + p.article.body;
        if (seen.insert(key).second) uniq.push_back(std::move(p));
    }
    return uniq;
}

} // namespace news_rewriter
