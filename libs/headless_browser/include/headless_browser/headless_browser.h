#pragma once

#include <string>
#include <vector>

namespace headless_browser {

// Настройки запуска headless-браузера (Chromium). Одно и то же АПИ используется
// и основным приложением, и плагинами — чтобы не дублировать код рендеринга.
//
// ВАЖНО: это «headless-браузер» (рендеринг веб-страниц через Chromium). Не
// путать с «серверным режимом (без GUI)» самого приложения llama-gui
// (флаг --headless в src/main.cpp) — это совсем другая функция.
struct RenderOptions {
    std::string user_agent;                 // пусто = дефолтный User-Agent Chromium
    std::string browser_path = "chromium"; // исполняемый файл (имя в PATH или путь)
    int timeout_ms = 30000;                 // предельное время работы браузера (wall-clock)
    int virtual_time_budget_ms = 15000;     // бюджет виртуального времени для JS (0 = выключить)
    int window_width = 1280;                // ширина окна (для скриншота)
    int window_height = 2400;               // высота окна (для скриншота)
    int max_output_bytes = 32 * 1024 * 1024;// защита от переполнения вывода рендера
};

// Одна запись из консоли браузера (console.log/warn/error и т.п.).
struct ConsoleMessage {
    std::string level;   // "INFO", "WARNING", "ERROR", "DEBUG" (по возможности)
    std::string text;    // текст сообщения (без кавычек и экранирования)
    std::string source;  // URL/файл, где вызван console.* (может быть пустым)
    int line = 0;        // строка в источнике (0 — неизвестна)

    // Уровень как числовой приоритет: 0=debug, 1=info, 2=warning, 3=error.
    int severity() const;
};

// Полный результат одного запуска рендера: DOM + консоль страницы.
struct RenderPageResult {
    std::string dom;                       // сериализованный DOM (UTF-8)
    std::vector<ConsoleMessage> console;   // сообщения консоли страницы
    std::string console_raw;               // неразобранный stderr (для отладки)
};

// Доступен ли браузер (исполняемый файл найден в PATH/пути).
bool available(const RenderOptions& opts);

// Рендерит страницу в headless-браузере и возвращает сериализованный DOM в
// UTF-8 (опция Chromium --dump-dom). Пустая строка + error при сбое.
// Вывод ограничен opts.max_output_bytes (лишнее отсекается, процесс убивается).
std::string render_dom(const std::string& url, const RenderOptions& opts,
                        std::string* error = nullptr);

// Как render_dom, но дополнительно захватывает stderr браузера и разбирает
// из него сообщения консоли страницы (console.log/warn/error). Это тот же
// запуск Chromium (--dump-dom + --enable-logging=stderr), поэтому DOM и
// консоль относятся к одной и той же загрузке страницы.
//
// Возвращает true, если DOM получен. Даже при частичном сбое уже собранные
// сообщения консоли остаются в out_result.console.
bool render_page(const std::string& url, const RenderOptions& opts,
                 RenderPageResult& out_result, std::string* error = nullptr);

// Разбирает строку stderr Chromium и добавляет найденные сообщения консоли.
// Вынесено отдельно, чтобы контракт разбора можно было проверить без
// запуска браузера (формат лога Chromium стабилен, но недокументирован).
void parse_console_log(const std::string& stderr_text,
                       std::vector<ConsoleMessage>& out);

// Делает скриншот страницы (PNG) по пути out_path. true при успехе.
bool screenshot(const std::string& url, const std::string& out_path,
                const RenderOptions& opts, std::string* error = nullptr);

// Число «видимых» букв в HTML: без содержимого <script>/<style> и самих тегов.
// Латиница + любые не-ASCII байты (в UTF-8 — кириллица/прочее). Используется,
// чтобы отличить пустую JS-оболочку (единицы букв) от реальной страницы.
std::size_t visible_letter_count(const std::string& html);

// Истина, если HTML похож на пустую JS-оболочку (почти нет видимого текста) —
// признак SPA (напр. VK.ru), которому нужен headless-рендер. По умолчанию
// порог 200 видимых букв; оценка намеренно грубая.
bool is_thin_content(const std::string& html, std::size_t threshold = 200);

} // namespace headless_browser
