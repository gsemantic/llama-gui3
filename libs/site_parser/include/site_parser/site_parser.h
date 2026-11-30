#pragma once

/**
 * @file site_parser.h
 * @brief Парсер веб-сайтов: структура + содержание + консоль headless-браузера.
 *
 * Единый источник правды для разбора страниц. Используется:
 *   - основным приложением (напрямую через site_parser::parse_url / Store);
 *   - встроенным агентом site_parser_agent;
 *   - плагинами через host-API site_parse / site_get / site_list.
 *
 * Страница загружается общим headless-браузером (libs/headless_browser),
 * поэтому парсер видит DOM после исполнения JavaScript и умеет отдавать
 * сообщения консоли (console.log/warn/error), прочитанные из stderr Chromium.
 */

#include <cstddef>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include <headless_browser/headless_browser.h>

namespace site_parser {

struct ParseOptions {
    ParseOptions();

    // Параметры запуска Chromium: user-agent, таймауты, размер окна.
    headless_browser::RenderOptions render;

    // Размер дерева структуры (глубина вложенности) и лимиты извлечения.
    int max_tree_depth = 10;
    int max_text_chars = 0;          // 0 = без ограничения
    std::size_t max_links = 5000;
    std::size_t max_images = 2000;

    // Оставить ли сырой HTML в результате. По умолчанию false: он тяжёлый,
    // а потребителям нужны structure/content/console.
    bool keep_raw_html = false;
};

struct ParseResult {
    bool ok = false;
    std::string url;         // запрошенный URL
    std::string final_url;   // URL после разрешения относительных ссылок (base)
    std::string id;          // ключ в Store (выдаётся при put)
    std::string title;
    std::string description;
    std::string lang;
    std::string canonical;
    std::string text;        // видимый текст страницы
    std::string html;        // сырой HTML (если keep_raw_html)
    std::string error;
    bool used_headless = false;

    std::vector<headless_browser::ConsoleMessage> console;

    // Структура страницы: headings/links/images/meta/forms/tables/json_ld/tree.
    nlohmann::json structure = nlohmann::json::object();

    // JSON-представление результата для агентов и плагинов.
    // include_html=false по умолчанию: HTML — самый большой и редко нужный
    // кусок. include_text=false позволяет получить только структуру.
    nlohmann::json to_json(bool include_html = false,
                           bool include_text = true) const;

    // Краткая сводка (без текста и структуры) — для списков и чата.
    nlohmann::json summary_json() const;
};

// Разбирает уже загруженный HTML. Сетевой доступ не нужен — удобно для
// тестов и для страниц, скачанных другими средствами.
ParseResult parse_html(const std::string& url, const std::string& html,
                       const ParseOptions& opts = ParseOptions{});

// Загружает URL через headless-браузер (обязательно: JS-страницы иначе
// отдают пустую оболочку), читает консоль и разбирает DOM.
ParseResult parse_url(const std::string& url,
                      const ParseOptions& opts = ParseOptions{});

// Извлекает видимый текст из HTML (экспортировано для тестов и плагинов,
// которым не нужен полный ParseResult).
std::string extract_text(const std::string& html);

/**
 * @brief Общее потокобезопасное хранилище результатов разбора.
 *
 * Один экземпляр на процесс. Результаты доступны приложению, всем агентам
 * и плагинам: агент/плагин разбирает страницу, получает id, а остальные
 * читают её по id или по URL.
 *
 * Ключи:
 *   - id вида "sp-<n>-<short>" — уникальный;
 *   - URL — указывает на последний разбор этого URL.
 * Хранятся последние `capacity` страниц (LRU по порядку добавления).
 */
class Store {
public:
    static Store& instance();

    // Сохраняет результат, присваивает id и возвращает его.
    std::string put(ParseResult& result);

    // Ищет по id или URL. Возвращает JSON-объект или null.
    nlohmann::json get(const std::string& key) const;

    // Список последних результатов (краткие сводки), новые первыми.
    nlohmann::json list(int limit = 50) const;

    // Последний разобранный результат или null.
    nlohmann::json latest() const;

    bool remove(const std::string& key);

    // Полная очистка (например, из UI).
    void clear();

    std::size_t size() const;
    std::size_t capacity() const { return capacity_; }
    void set_capacity(std::size_t n);

private:
    Store() = default;

    mutable std::mutex mutex_;
    std::unordered_map<std::string, nlohmann::json> by_id_;
    std::unordered_map<std::string, std::string> url_to_id_;
    std::vector<std::string> order_;  // старые → новые
    std::string latest_id_;
    std::size_t capacity_ = 100;
    unsigned long long counter_ = 0;

    void evict_locked();
};

// Разрешает относительный URL относительно базового (для href/src).
std::string resolve_url(const std::string& base, const std::string& href);

} // namespace site_parser
