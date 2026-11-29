# Парсер сайтов (структура + содержание + консоль)

Парсер загружает страницу **общим headless-браузером** (`libs/headless_browser`,
Chromium), извлекает структуру и видимый текст, читает **консоль браузера**
(`console.log/warn/error`) и сохраняет результат в общее хранилище. Один разбор
доступен приложению, встроенным агентам и всем плагинам.

> Не путать с «серверным режимом (без GUI)» приложения (`--headless` в
> `src/main.cpp`) — см. [HEADLESS_MODES.md](HEADLESS_MODES.md).

## Архитектура

```
libs/headless_browser   — запуск Chromium, --dump-dom + захват stderr/консоли
        ↑
libs/site_parser        — HTML → структура + текст, общий Store, разрешение URL
        ↑
src/agents/site_parser_agent.cpp   — агент site_parser_agent
src/plugins/plugin_manager.cpp     — host-API site_parse/site_get/site_list/...
src/ui/agent_commands.cpp          — чат-команда /site
```

* **Один запуск браузера** даёт и DOM, и консоль: `headless_browser::render_page`
  захватывает stdout (`--dump-dom`) и stderr (`--enable-logging=stderr`), из
  stderr разбираются строки `LEVEL:CONSOLE`.
* **Одно хранилище** `site_parser::Store` (синглтон процесса) с ключами `id`
  (`sp-<n>-<ts>`) и `url` (последний разбор URL). Ёмкость по умолчанию 100,
  вытеснение — самые старые.

## Результат разбора

`site_parser::ParseResult::to_json()` отдаёт:

| Поле | Смысл |
|------|-------|
| `ok` | разбор удался |
| `id` | ключ в Store (после `Store::put`) |
| `url`, `final_url` | запрошенный URL и база для относительных ссылок (`<base>`) |
| `title`, `description`, `lang`, `canonical` | основные метаданные |
| `text` | видимый текст (без `script`/`style`/`noscript`) |
| `structure.headings` | `[{level, text}]` для h1…h6 |
| `structure.links` | `[{href, text, rel?, title?}]`, `href` уже абсолютный |
| `structure.images` | `[{src, alt?, title?, width?, height?}]` (`data-src`/`data-original` тоже) |
| `structure.meta` | объект `name/property → content` |
| `structure.forms` | `[{action, method, name?, fields:[{tag,type,name,placeholder,value}]}]` |
| `structure.tables` | `[{id?, rows:[[cell,…],…]}]` (до 100×50) |
| `structure.json_ld` | распарсенные `application/ld+json` |
| `structure.tree` | дерево DOM: `{tag,id?,class?,role?,href?,src?,alt?,text?,children?}` |
| `console` | `[{level, text, source?, line?}]` |
| `html` | сырой HTML, только при `keep_html=true` |

## Приложение (C++)

```cpp
#include <site_parser/site_parser.h>

site_parser::ParseOptions opts;
opts.render.browser_path = "chromium";
opts.render.timeout_ms = 30000;

auto r = site_parser::parse_url("https://example.com", opts);
if (!r.ok) { /* r.error */ }

std::string id = site_parser::Store::instance().put(r);
// позже, из любого места процесса:
auto saved = site_parser::Store::instance().get(id);   // или get(url)
auto latest = site_parser::Store::instance().latest();
auto list   = site_parser::Store::instance().list(50);
```

Параметры: `render.{browser_path,user_agent,timeout_ms,virtual_time_budget_ms,
window_width,window_height}`, `max_tree_depth`, `max_text_chars`,
`max_links`, `max_images`, `keep_raw_html`.

## Агент `site_parser_agent`

| Действие | Параметры | Результат |
|----------|-----------|-----------|
| `parse` | `url` + те же опции, `include_text`, `include_structure`, `include_console`, `keep_html` | сводка + `id` (Store) |
| `get` | `key` (id или URL; пусто = последний), `include_text` (по умолчанию true), `include_structure`, `include_console`, `include_html` | сохранённый результат |
| `list` | `limit` | `{count, items}` |
| `latest` | — | последний результат |
| `content` | `key` | только `text` |
| `structure` | `key` | только `structure` |
| `console` | `key` | `{count, errors, warnings, messages}` |
| `available` | `browser_path` | доступен ли Chromium |
| `clear` | — | очистить Store |

Примеры из чата:

```
/site parse https://example.com --text --structure
/site get https://example.com
/site console
/site list 20
/agent site_parser_agent parse url=https://example.com include_console=true
```

## Плагины (host-API)

Поля добавлены **в конец** `LlamaHostApi` (append-only). Наличие проверяется
через `offsetof(LlamaHostApi, site_parse)`:

```c
char* site_parse(host, url, opts_json);   // разобрать + сохранить, вернуть {id,...}
char* site_get(host, key, opts_json);     // прочитать по id/URL
char* site_list(host, limit);             // список сводок
char* site_latest(host);                  // последний
int   site_parser_clear(host);            // очистить Store
```

`opts_json` для `site_parse`:

```json
{"browser_path":"chromium","timeout_ms":30000,"virtual_time_budget_ms":15000,
 "max_tree_depth":10,"max_text_chars":0,"keep_html":false,
 "include_text":false,"include_structure":false,"include_console":true}
```

для `site_get`:

```json
{"include_text":true,"include_structure":false,
 "include_console":true,"include_html":false}
```

Строки освобождаются `free_string`, как у остальных `char*`.

Плагин-парсер (например, будущий `siteparser`) может разбирать страницы и
складывать их в свой RAG-скоуп `plugin:siteparser:<domain>` по контракту
[RAG_PLUGIN_PARSER_CONTRACT.md](RAG_PLUGIN_PARSER_CONTRACT.md).

## Консоль браузера

`parse_url` всегда включает `--enable-logging=stderr`. Chromium пишет
сообщения консоли в stderr в виде:

```
[PID:TID:MMDD/HHMMSS.ffffff:INFO:CONSOLE:LINE] "текст", source: URL (LINE)
```

`headless_browser::parse_console_log` разбирает эти строки в
`ConsoleMessage{level, text, source, line}`. Ошибки `console.error` дают
`level="ERROR"`, предупреждения — `"WARNING"`. Уровень из Chromium часто
`INFO` для `console.warn`; ориентируйтесь на `severity()`/текст, если важна
строгость.

## Сборка

`libs/site_parser` подключается к `agent_core`, `ui`, `plugin_core` и
`llama-gui-core`. Тест — `test_site_parser` (без сети и браузера).
