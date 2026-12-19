# Система плагинов llama-gui

## Обзор

Система плагинов позволяет расширять функциональность llama-gui без изменения кода приложения. Плагины — это разделяемые библиотеки (`.so`/`.dll`/`.dylib`), которые:

- разрабатываются **полностью независимо** — подключают только SDK-заголовок `include/plugins/plugin_api.h`;
- получают доступ к возможностям приложения через таблицу функций хоста `LlamaHostApi`;
- рисуют свои окна через Dear ImGui (символы резолвятся из исполняемого файла приложения);
- органично встраиваются в UI приложения: меню, команды, хоткеи, окна, диалоги, настройки.

```
┌─────────────────────────────────────────────┐
│              llama-gui (приложение)          │
│                                             │
│  PluginManager ──► загружает .so из plugins/│
│       │                                     │
│       ▼                                     │
│  LlamaHostApi (таблица функций хоста)       │
│   ├── меню / команды / хоткеи               │
│   ├── окна / диалоги                        │
│   ├── настройки / состояние                 │
│   ├── чат / LLM                             │
│   ├── RAG                                   │
│   └── пути                                  │
│       │                                     │
│       ▼                                     │
│  Плагин (my_plugin.so)                     │
│   ├── ll_plugin_init / render / shutdown    │
│   └── Dear ImGui (из exe)                   │
└─────────────────────────────────────────────┘
```

## Как это работает

1. При запуске `MainWindow::initializePlugins()` заполняет `PluginSubsystems` (срезы подсистем приложения) и вызывает `PluginManager::initialize()`.
2. `PluginManager` ищет директорию плагинов (заданная, `plugins/` в cwd, `plugins/` рядом с exe) и сканирует `*.so`/`*.dll`.
3. Каждая библиотека загружается через `dlopen`. Проверяется экспорт обязательных функций и совпадение версии API (`ll_plugin_api_version`).
4. Вызывается `ll_plugin_init(host, api)`: плагин регистрирует команды, меню, окна.
5. Каждый кадр приложение вызывает `ll_plugin_render()` — плагин рисует окна.
6. При выходе `PluginManager::shutdown()` вызывает `ll_plugin_shutdown()` и выгружает библиотеку, предварительно удалив команды плагина.

## Версионирование API

- `LLAMA_PLUGIN_API_VERSION` — текущая версия (`"1.0.0"`).
- Хост сравнивает версию плагина с версией хоста и отказывается загружать несовместимые плагины.
- Плагин, возвращающий другую версию, не будет загружен (лог в stderr).

## Структура плагина

### Обязательные экспортируемые функции

```c
/* Версия API, с которой совместим плагин */
LLAMA_PLUGIN_EXPORT const char* ll_plugin_api_version(void);

/* Статическая информация о плагине */
LLAMA_PLUGIN_EXPORT const LlamaPluginInfo* ll_plugin_info(void);

/* Инициализация: регистрация команд, меню, окон. 0 = успех. */
LLAMA_PLUGIN_EXPORT int ll_plugin_init(LlamaPluginHost* host, const LlamaHostApi* api);
```

### Опциональные функции

```c
/* Вызывается каждый кадр внутри активного ImGui-контекста */
LLAMA_PLUGIN_EXPORT void ll_plugin_render(void);

/* Освобождение ресурсов перед выгрузкой */
LLAMA_PLUGIN_EXPORT void ll_plugin_shutdown(void);
```

### Пример

```c
#include "plugins/plugin_api.h"
#include "imgui.h"

static LlamaPluginHost* g_host = nullptr;
static const LlamaHostApi* g_api = nullptr;

extern "C" {

LLAMA_PLUGIN_EXPORT const char* ll_plugin_api_version(void) {
    return LLAMA_PLUGIN_API_VERSION;
}

LLAMA_PLUGIN_EXPORT const LlamaPluginInfo* ll_plugin_info(void) {
    static const LlamaPluginInfo info = {
        "my_plugin", "1.0.0",
        "Пример: меню, окно, команды, диалоги, чат, RAG",
        "llama-gui"
    };
    return &info;
}

LLAMA_PLUGIN_EXPORT int ll_plugin_init(LlamaPluginHost* host, const LlamaHostApi* api) {
    g_host = host;
    g_api = api;

    // Команда + хоткей
    api->command_register(host, "my_plugin_open_window",
                          cmd_open_window, nullptr,
                          "Open My Plugin window", "Ctrl+Shift+H");

    // Меню
    LlamaPluginMenu* menu = api->menu_add(host, "My Plugin");
    api->menu_add_item(host, menu, "Open Window",
                       "my_plugin_open_window", "Ctrl+Shift+H");

    // Окно (рисуется в ll_plugin_render)
    g_window = api->window_register(host, "my_plugin", "My Plugin");
    return 0;
}

LLAMA_PLUGIN_EXPORT void ll_plugin_render(void) {
    if (!g_api->window_is_visible(g_host, g_window)) return;
    ImGui::Begin("Hello Plugin");
    ImGui::Text("Привет из плагина!");
    ImGui::End();
}

} // extern "C"
```

## Таблица функций хоста `LlamaHostApi`

Все строки, возвращаемые как `char*` (`settings_get`, `state_get`, `rag_search`, `rag_build_prompt`, `llm_complete`), выделяются хостом и **обязательно** освобождаются плагином через `free_string()`. Массивы `float` — через `free_float_array()`.

| Группа | Функции | Описание |
|---|---|---|
| Логирование | `log` | Вывод в stderr с префиксом `[Plugin:<имя>]` |
| Терминал | `terminal_log_read` | Хвост stdout/stderr процесса хоста (append-only, проверять `offsetof`) |
| Меню | `menu_add`, `menu_add_item`, `menu_add_separator` | Построение меню приложения |
| Команды | `command_register`, `command_execute` | Команды + горячие клавиши |
| Окна | `window_register`, `window_set_visible`, `window_is_visible` | Видимость управляется WindowManager приложения |
| Диалоги | `dialog_info`, `dialog_warning`, `dialog_error`, `dialog_confirmation` | Модальные диалоги |
| Настройки | `settings_get`, `settings_set` | Persist в settings.ini, значения — JSON-строки |
| Состояние | `state_get`, `state_set` | In-memory хранилище плагинов |
| Чат / LLM | `chat_send_message`, `chat_add_message`, `llm_is_connected`, `llm_complete`, `llm_chat_messages`, `llm_chat_stream` | Отправка сообщений, блокирующее и потоковое завершение |
| Символы | `llm_ast_symbols` | Символы файла через tree-sitter хоста |
| RAG: источник | `rag_embedding_info` | Локальные ли эмбеддинги (политика free/paid), JSON |
| RAG | `rag_search`, `rag_process_document`, `rag_embedding`, `rag_index_count`, `rag_build_prompt` | Гибридный поиск, индексация, эмбеддинги (скоуп `app`, легаси) |
| RAG v2 | `rag_search_ex`, `rag_index_document_ex`, `rag_scope_info`, `rag_scope_remove_document`, `rag_scope_clear`, `rag_scope_flush`, `rag_index_cancel` | Скоупы: изолированный индекс на плагин (append-only, проверять `offsetof`) |
| Пути | `path_config_dir`, `path_data_dir`, `path_plugins_dir` | Директории приложения |
| Освобождение | `free_string`, `free_float_array` | Освобождение памяти хоста |

### Чат / LLM

- `chat_send_message(message)` — отправляет сообщение так, как если бы его ввёл пользователь (проходит полный конвейер `send_message`, включая проверку загрузки модели).
- `chat_add_message(role, content)` — добавляет сообщение напрямую в историю без запуска конвейера. `role`: `"user"` или `"assistant"`.
- `llm_complete(prompt, &out)` — **блокирующий** вызов; возвращает 1 при успехе и заполняет `*out` строкой (освободить через `free_string`). Если локальный сервер недоступен, хост автоматически отправляет запрос подключённому облачному провайдеру (настройки `cloud_provider` + API-ключ из `.env`), а при неудаче возвращает 0.
- `llm_chat_messages(system_prompt, messages_json)` — **блокирующий** multi-turn вызов. `messages_json` — массив `[{"role":"system"|"user"|"assistant","content":"..."}]`. Возвращает malloc'd JSON (освободить через `free_string`): `{"ok":1,"content":"...","finish_reason":"stop","prompt_tokens":N,"completion_tokens":N}` либо `{"ok":0,"error":"..."}`. `nullptr` — только на нечитаемых аргументах; обрыв сети приходит как `ok:0`, чтобы плагин мог отличить его от пустого ответа.
- `llm_chat_stream(system_prompt, messages_json, request_json, user_data, on_delta, on_tool_delta, on_done)` — тот же запрос, но **дельты приходят по мере поступления**: `on_delta(user_data, text, kind)`, где `kind` — `LLAMA_STREAM_DELTA_TEXT` или `LLAMA_STREAM_DELTA_REASONING`; `on_tool_delta(user_data, call_id, tool_name, json_fragment)` — куски аргументов нативного вызова инструмента. `on_done(user_data, result_json)` вызывается **ровно один раз** и отдаёт тот же JSON, что и `llm_chat_messages`. Возвращает 1, если поток запущен, и 0, если отклонён на аргументах (тогда `on_done` не зовётся). `request_json` — необязательные параметры генерации: `{"max_tokens":N,"temperature":x,"top_p":x,"top_k":N,"stop":["..."]}`; отсутствующее поле означает «как у `llm_chat_messages`».

  Обрыв потока до закрывающего `finish_reason` приходит как `ok:0`, а не как успешный пустой ответ: иначе агент закрыл бы задачу там, где модель просто не дописала ответ.

  **Стриминг нельзя отменить**: API отмены у хоста нет. Плагин может перестать читать дельты, но генерация продолжится.

  **Колбэки живут дольше вызова.** Они приходят из потока хоста, поэтому после возврата 1 хост будет звать код плагина ещё какое-то время. Плагин обязан дождаться `on_done` **до** возврата из `ll_plugin_shutdown`: хост выгружает библиотеку (`dlclose`) сразу после вызова, а колбэк в выгруженный код — это вызов по освобождённой памяти, без сообщения об ошибке. Для агента это значит, что `stop()` обязан дождаться потока, а не просто поставить флаг отмены.

### Символы: `llm_ast_symbols`

- `llm_ast_symbols(path, language)` — символы **одного файла** через tree-sitter, malloc'd JSON (освободить через `free_string`):
  `{"ok":1,"ast":true,"language":"cpp","symbols":[{"kind":"function","name":"foo","parent":"","line":10,"end_line":42}]}`
  `kind` — из закрытого словаря: `function`, `class`, `method`, `namespace`, `enum`, `typedef`, `macro`, `block`, `unknown`.
- `language` может быть пустым — тогда ход определяется по расширению. Непустой `language` приоритетнее (файл может прийти без расширения).
- **Список файлов не принимается.** Обход дерева — дело вызывающего: у него свои правила пропуска каталогов и лимиты, а второй обход внутри хоста разошёлся бы с первым.

```c
char* raw = g_api->llm_ast_symbols(g_host, path, NULL);
json result = json::parse(raw);
g_api->free_string(g_host, raw);
if (!result["ok"]) { /* отказ: файл не тот, язык не определён */ }
else if (!result["ast"]) {
    /* Грамматики нет (в llama-gui web-грамматики слабые и могут не быть
       собраны). Это НЕ ошибка: символов не будет, и у вызывающего должен
       быть запасной путь. Причина — в result["reason"]. */
}
else { /* result["symbols"] — массив */ }
```

Поле `ast` проверять **обязательно**. Грамматики для `c/cpp/python/rust` линкуются всегда, а для `php/js/css/html` — слабым символом, и если исходников нет, язык молча выпадает из разбора. Без проверки `ast` плагин решит, что файл разобран и символов нет, и потеряет обзор проекта для этих языков без единого сообщения.

### Эмбеддинги: `rag_embedding_info`

- `rag_embedding_info()` — откуда берутся эмбеддинги RAG: `{"ok":true,"local":true,"model":"...","server_url":""}` (malloc'd JSON, освободить через `free_string`).
- `local=true`, если задана локальная модель эмбеддингов (`rag.embedding_model_path`) или сервер пуст/loopback (`localhost`, `127.0.0.1`, `::1`). Внешний сервер = `local:false`.
- Настройки `rag.*` принадлежат хосту: `settings_get` отдаёт только custom-настройки, поэтому плагин не может прочитать их сам.
- Неизвестность (`ok:false`, старое поле отсутствует) плагин обязан трактовать консервативно — как платного провайдера, а не как бесплатного: ошибочная индексация стоит денег.

### Терминал: `terminal_log_read`

- `terminal_log_read(max_chars)` — хвост stdout/stderr процесса хоста (malloc'd строка, освободить через `free_string`; `max_chars <= 0` — значение по умолчанию).
- Хост перехватывает оба потока прозрачно: вывод по-прежнему виден в терминале (tee), а копия хранится в кольцевом буфере ограниченного размера. Старые строки вытесняются.
- Зачем: плагин-агент работает внутри GUI-процесса и не видит терминал. Через этот вызов он читает логи запуска, ошибки сервера и сообщения плагинов так же, как человек в консоли.
- Поле в конце `LlamaHostApi` (append-only): старый хост оставляет указатель нулевым, новый плагин проверяет `offsetof(LlamaHostApi, terminal_log_read) + sizeof` против `api->size`.

### Отмена потока: `llm_chat_cancel`

- `llm_chat_cancel(handle)` — прервать **один** поток `llm_chat_stream`. `handle` — тот самый `user_data`, который плагин передал в `llm_chat_stream`: это ключ, а не новый непрозрачный тип, потому что второй источник идентификаторов разошёлся бы с первым и отмена отменяла бы не тот поток.
- Отмена обрывает передачу; локальный сервер теряет клиента и освобождает слот генерации. Без этого «Стоп» останавливал бы только чтение, а модель продолжала бы печатать впустую и жечь токены за счёт пользователя.
- `handle` не соответствует живому потоку (поток уже закрылся, или передан чужой `user_data`) — ничего не происходит, и это **не ошибка**: гонка «отмена пришла после закрытия» нормальна. Об отказе потока плагин узнаёт через `llm_chat_stream`, и отмена его не подменяет.
- Существует **не** `llm_chat_messages_cancel`: блокирующий вызов отменить нечем, и второй лишний заглушечный интерфейс означал бы, что отмена есть. На блокирующем пути «прервать» означает «перестать ждать», и это различие названо прямо.

### Проверка наличия поля: `offsetof`

Структура `LlamaHostApi` растёт **только в конец**, и поле `size` в начале структуры позволяет плагину узнать, что хост новее. Плагин обязан проверять это **до** вызова, а не после:

```c
if (g_api->size >= offsetof(LlamaHostApi, llm_chat_stream) +
                  sizeof(g_api->llm_chat_stream) &&
    g_api->llm_chat_stream != nullptr) {
    /* поле есть и валидно */
}
```

Поле, вставленное в середину структуры, сдвигает всё после себя: собранный ранее `.so` читал бы вместо строки мусор и падал — без единого сообщения об ошибке. Поэтому новые поля добавляются только в конец, и каждое сопровождается такой проверкой на стороне плагина.

### RAG

- `rag_search(query, k, path_filter)` — возвращает JSON-массив чанков:
  `[{"content", "document_id", "chunk_index", "file_path", "symbol_name", "start_line", "end_line"}]`.
- `rag_process_document(path)` — индексирует документ (1 = успех).
- `rag_embedding(text, vec, max_dim, &dim)` — вектор эмбеддинга текста.
- `rag_index_count()` — количество внешних чанков в индексе.
- `rag_build_prompt(query, k, path_filter)` — собирает промпт с контекстом RAG.

Эти функции работают в **скоупе `app`** — общем профиле пользователя. Они
остаются: плагин, собранный под ABI 1.0.0, обязан работать на новом хосте
без изменений. Всё, что умеет больше, — ниже.

### RAG v2: скоупы

Скоуп — **изолированный индекс**: имя, свой индекс, свои чанки, свои квоты,
свой каталог на диске (`<cache>/rag_scopes/plugin_<name>[_<suffix>]/`). Плагин
не выбирает ни путь, ни чужой индекс: **имя скоупа строит хост** из
идентичности плагина (`plugin:<name>` или `plugin:<name>:<suffix>`), а плагин
передаёт либо пустую строку (свой скоуп), либо полное имя — которое хост
сверяет с именем плагина.

```c
/* Поля добавлены в КОНЕЦ LlamaHostApi: у старого хоста их нет. */
if (g_api->size >= offsetof(LlamaHostApi, rag_search_ex) +
                  sizeof(g_api->rag_search_ex) &&
    g_api->rag_search_ex != nullptr) {
    char* raw = g_api->rag_search_ex(g_host, "plugin:wp_coder", query, 5, "");
    /* raw — malloc'd JSON, освободить free_string */
    g_api->free_string(g_host, raw);
}
```

| Функция | Возвращает |
|---|---|
| `rag_search_ex(scope, query, k, path_filter)` | `{"ok":true,"scope":"...","chunks":[{content, document_id, chunk_index, file_path, symbol_name, start_line, end_line}]}` |
| `rag_index_document_ex(scope, path, opts_json)` | `{"ok":true,"scope":"...","chunks":N,"documents":M,"truncated":false,"reason":""}` |
| `rag_scope_info(scope)` | `{"ok":true,"scope":"...","documents":N,"chunks":N,"bytes":N,"embeddings":bool,"model":"...","ready":bool,"reason":"..."}` |
| `rag_scope_remove_document(scope, path)` | `{"ok":true,"scope":"...","removed":bool}` |
| `rag_scope_clear(scope)` | `1` при успехе, `0` при отказе |
| `rag_scope_flush(scope)` | `1`, если индекс записан на диск |
| `rag_index_cancel(handle)` | `void`; до R4 отменять нечего |

**Отказ — это `{"ok":false,"code":"...","error":"..."}`, а не пустая строка.**
Код, который проверяет `raw[0] == '\0'`, не отличит «ничего не найдено» от
«RAG выключен» — а это разные ответы и разные действия плагина.

| `code` | Что значит | Что делать плагину |
|---|---|---|
| `disabled` | RAG выключен пользователем (`settings.rag().enable_rag=false`) | не индексировать, сказать пользователю |
| `unavailable` | реестр скоупов не настроен (нет модели эмбеддингов или RAG не запущен) | работать без RAG, не повторять в цикле |
| `bad_scope` | скоуп не принадлежит плагину или имя невалидно | исправить имя; это ошибка плагина |
| `bad_request` | пустой запрос/путь, `k <= 0` | исправить аргументы |
| `quota`, `bad_index` | исчерпана квота / индекс повреждён (R4) | сообщить причину |

`opts_json` в `rag_index_document_ex` — `{"max_bytes":N,"max_chunks":N,
"deadline_ms":N,"reindex":true}`, все поля необязательны. До R4 он
принимается и игнорируется: плагин, написанный под R4, не получит
`bad_request` от более старого хоста.

**Утечек и «правдоподобного мусора» нет.** При отсутствии эмбеддингов
`chunks` пуст, `ready:false`, а `reason` называет причину — вектор-пустышка
в индекс не попадает (R0.1). Удаление документа идемпотентно: `removed:false`
означает «этого документа в индексе и не было», а не ошибку.

**Легаси и v2 — разные индексы.** `rag_search` ищет в профиле пользователя,
`rag_search_ex` — в скоупе плагина. Переключение на v2 (R5) — это не «то же
самое, но с суффиксом»: после него плагин перестаёт видеть документы,
проиндексированные через легаси-путь, и наоборот.

## Манифест plugin.json

Каждый плагин может содержать файл `plugin.json` рядом с библиотекой (`<имя>.json`, `<имя>.plugin.json` или `plugin.json` в той же папке). Хост читает его при загрузке:

- проверяет согласованность `name` и `api_version` с данными из `ll_plugin_info` (при расхождении — предупреждение);
- сохраняет метаданные (`name`, `version`, `description`, `author`, `api_version`, `permissions`, `capabilities`) в `PluginInfo::manifest` — доступны через `PluginManager::list_plugins()`.

**Пермиссии на текущем этапе информационные и не применяются** — загрузка плагина не блокируется отсутствием пермиссии. Схема манифеста: `plugins/plugin.schema.json`. Право `rag_write` (R2.5) пока тоже информационное: применение начнётся в R3 (легаси-функции — предупреждение, `_ex` — отказ).

```json
{
  "name": "my_plugin",
  "version": "1.0.0",
  "description": "Пример плагина",
  "author": "llama-gui",
  "api_version": "1.0.0",
  "permissions": ["rag_access", "chat_access"],
  "capabilities": ["demo", "ui"]
}
```

## Сборка плагина

Шаблон `CMakeLists.txt` для плагина:

```cmake
cmake_minimum_required(VERSION 3.14)
project(my_plugin CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(PROJECT_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)

add_library(my_plugin SHARED my_plugin.cpp)

target_include_directories(my_plugin PRIVATE
    ${PROJECT_ROOT}/include
    ${PROJECT_ROOT}/external/imgui
    ${PROJECT_ROOT}/external/imgui/backends
)

# Куда положить .so (приложение ищет плагины в build/plugins/)
set_target_properties(my_plugin PROPERTIES
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/plugins"
)
```

Требования:

- Плагин подключает только `include/plugins/plugin_api.h` и `imgui.h`. **Не подключайте** внутренние заголовки приложения (`include/ui/*.h`, `include/core/*.h`) — это нарушает изоляцию.
- ImGui-символы резолвятся из исполняемого файла (флаг `-rdynamic` в корневом CMakeLists), поэтому библиотеки ImGui линковать не нужно.
- `.so` кладётся в `build/plugins/` (или другую директорию, заданную в `PluginSubsystems.plugins_dir`).

## Установка плагина

1. Собрать плагин как `.so`.
2. Положить в директорию плагинов (`plugins/` рядом с exe или cwd).
3. Запустить приложение — плагин загрузится автоматически (см. лог `[PluginManager] Loaded plugin: ...`).

## Добавление нового плагина в репозиторий

1. Создать `plugins/examples/<имя>/` с `CMakeLists.txt`, `<имя>.cpp`, `plugin.json`.
2. Добавить `add_subdirectory(<имя>)` в `plugins/examples/CMakeLists.txt`.
3. Собрать: плагин появится в `build/plugins/lib<имя>.so`.

## Тестирование

```bash
# Интеграционный тест загрузки/выгрузки плагина через реальный PluginManager
./build/tests/test_plugin_loader

# Весь набор тестов
cmake --build build && ctest --test-dir build --output-on-failure
```

## Примечания и ограничения

- `llm_complete` — блокирующий вызов, не используйте его в колбэках отрисовки ImGui (риск зависания UI).
- Плагин, возвращающий несовместимую версию API, не загружается.
- Старая agent-система перемещена в `plugins/agents/` и не собирается по умолчанию (см. `BUILD_AGENT_PLUGINS`).

## Ключевые файлы

| Файл | Назначение |
|---|---|
| `include/plugins/plugin_api.h` | SDK плагина (C ABI, таблица хоста) |
| `include/plugins/plugin_manager.h` | Хост: `PluginManager`, `PluginSubsystems`, `PluginInfo` |
| `src/plugins/plugin_manager.cpp` | Реализация хоста, таблица API, загрузка/выгрузка |
| `src/ui/main_window.cpp` | Интеграция: `initializePlugins()`, `render_plugins()` |
| `plugins/user_plugins/tim_coder/` | Реальный плагин с окном и агентским режимом |
| `tests/core/test_plugin_loader.cpp` | Интеграционный тест загрузки плагина |
