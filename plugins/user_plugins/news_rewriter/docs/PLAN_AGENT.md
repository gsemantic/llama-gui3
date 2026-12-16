# План: News Rewriter как агент-режим чата

Дополняет `PLAN.md` и `ARCHITECTURE.md`. Здесь — подключение news_rewriter
к основному чату в стиле `tim_coder` и «интеллектуальная разведка» структуры
страниц.

Статус: **фазы 1–4 реализованы** (агент-режим, настройки/источники/обход,
разведка страниц с сохранением стратегии извлечения, предпросмотр рерайта,
проверка приёмника, мини-форма в чате и навыки).

## Решения пользователя

- Агент-режим живёт **рядом** с существующим окном; формы и окно удаляются
  только после полировки.
- Ядро агента — **копия** tim_coder. Оригинальный `plugins/user_plugins/tim_coder`
  не изменяется ни на строку.
- Ручной режим предпросмотра сохраняется (это не окно форм, а отдельный диалог
  «Предпросмотр извлечения» с кнопками «Одобрить/Пересчитать»).

## Фазы

### Фаза 1. Каркас агента и управление настройками (этот этап)

Файлы:

```
src/agent_core/            копия tim_coder (namespace tim сохраняется)
  json.*, llm.*, skills.*, toolcall_text.*, compaction.*, agent.*, tools.*
src/agent_bridge.h/.cpp    мост: ConfigStore, Worker, Host для инструментов
src/news_tools.h/.cpp      предметные инструменты news_rewriter
src/recon.h/.cpp           снапшоты страниц + отчёт/поиск/пробное извлечение (core)
src/config_store.h/.cpp    единый потокобезопасный конфиг (в core)
skills/rewrite_params.md   как менять параметры рерайта
skills/sources.md          типы источников и лимиты
skills/workflows.md        сквозные сценарии: вход/выход из чата, копирайт, иллюстрация
```

Сохранённая схема извлечения живёт в `SourceExtract::strategy` (id варианта из
`extract_page_candidates`) и/или в маркерах `title_marker`/`body_marker`;
worker применяет её и в обычном обходе (`extract_page_by_strategy`).

Регистрация в `plugin_main.cpp`:

- `LlamaPluginAgentMode` с `name="news_rewriter"`, `display_name="News Rewriter"`,
  `on_message`/`on_message_ex`, `on_stop`, `is_busy`, `render_extras`;
- `on_message` выполняет цикл `tim::Agent` в потоке отправки чата (как tim_coder);
- события в чат: `\x01` статус, `\x02` инструмент, `\x03` ошибка;
- история диалога хранится в `<data_dir>/news_rewriter/agent/session_state.json`
  (пути копии переименованы с `tim_coder` на `news_rewriter/agent`).

Инструменты фазы 1:

| Инструмент | Аргументы | Действие |
|---|---|---|
| `settings_get` | `section?` | JSON текущего конфига (или секции) |
| `settings_set` | `patch` (объект) | Глубокое слияние с конфигом, нормализация `config_from_json`, сохранение профиля, `ReloadConfig` воркеру |
| `sources` | `action: list/add/update/remove`, `url?`, `type?`, `index?`, `extract?`, `preview?`, `enabled?` | Управление источниками |
| `crawl` | `action: run/stop/status` | Управление воркером |

Критерии готовности:

- в селекторе режимов чата появляется «News Rewriter»;
- просьба «поставь язык en, тон деловой, 400 слов» меняет конфиг, и окно
  показывает новые значения;
- правка формы и правка агентом не расходятся (один `ConfigStore` + профиль);
- «стоп» в чате прерывает ход; повторная отправка продолжает диалог;
- `news_rewriter_tests` зелёные, добавлены тесты `ConfigStore`.

### Фаза 2. Интеллектуальная разведка

Инструменты:

| Инструмент | Аргументы | Действие |
|---|---|---|
| `page_fetch` | `url`, `render?` | HTTP; при тонком контенте/флаге — headless. Снапшот в `<data_dir>/news_rewriter/recon/`, сводка + `snapshot_id` |
| `source_probe` | `url`, `render?` | Что по адресу: лента (RSS/Atom, в т.ч. найденная в HTML), список/анонсы или статья; `suggested_type` для `sources add` |
| `page_report` | `snapshot_id?` | Метаданные, JSON-LD, headings, кандидаты extractor'а, признаки списка, ошибки консоли |
| `page_search` | `snapshot_id`, `pattern`, `context?` | Поиск по сохранённому DOM с контекстом |
| `extraction_test` | `snapshot_id`, `strategy?` или `title_marker`/`body_marker` | Пробное извлечение + метрики + вердикт |
| `extraction_save` | `source_index`/`url`, `title_marker`, `body_marker`, `strategy?` | Запись схемы в источник и в память по хосту |

Поток разведки: сбор (site_parse/headless + extractor) → кандидаты с
объяснением → решение модели → детерминированная проверка инвариантов →
сохранение. Модель никогда не сохраняет схему без успешного `extraction_test`.

Селекторная схема (`html_dom.*` + поля `*_selector` в `SourceExtract`):
собственный терпимый DOM-парсер, подмножество CSS (tag/#id/.class/[attr],
потомок, `>`, группы), `body_end_selector` и `remove_selectors`, плюс
`container_candidates` в отчёте — готовые селекторы контейнеров с метриками
текста/ссылок/абзацев.

Динамические сайты: `site_parse` хоста (если есть) либо
`headless_browser::render_dom`; в отчёт попадают `used_headless`,
`visible_letter_count`, сообщения консоли.

Критерий: в чате «настрой источник https://…» → агент сам подбирает
маркеры, проверяет, сохраняет; следующий обход извлекает ту же статью.

### Фаза 3. Диагностика и управление конвейером

`diagnose` (жалоба словами → доказательства: полный извлечённый текст,
кандидаты обложки, рекламные строки, сравнение стратегий, настройки рерайта,
подсказки; ничего не меняет), `rewrite_preview` (рерайт без записи),
`sink_check` (WP/HTTP/local), `publish_article` (готовая статья без
источника в приёмник; `confirm=false` — только предпросмотр), расширение
`crawl` (статус статей, счётчики).
Исправления агент применяет через `settings_set`/`extraction_save` только
после согласия пользователя и затем повторяет диагностику.

### Фаза 4. UX и полировка

Мини-форма главных параметров в `render_extras`, одобрение preview из чата,
навыки `recon.md`/`publishing.md`/`workflows.md`, документация, живые тесты.

Генерация изображений: `generate_image {prompt, size?, caption?, image?}` в наборе
инструментов агента (способность хоста `image_generate_start/wait/cancel`,
для правки по референсу — `image_edit_start`; модель — секция `[image]` в
settings.ini или роль `image` реестра моделей).
Картинка показывается в чате через `agent_mode_push_image`, ожидание
прерывается кнопкой Стоп (`tim::is_cancelled`).

## Изоляция от tim_coder

- Копирование, а не правка: `plugins/user_plugins/tim_coder` остаётся
  неизменным.
- В копии переименованы пути хранилища (`tim_coder` → `news_rewriter/agent`),
  убраны `bash`/`write`/`edit` (у news_rewriter нет permission `execution`),
  системный промпт заменён на промпт новостного агента.
- Компакция и архив сохраняются (работают в RAG-скоупе плагина).
- **Символы копии скрываются** (`-fvisibility=hidden`): иначе одинаковые
  `tim::`-символы двух плагинов интерпонируются через динамический линкер, и
  выгрузка `tim_coder` роняет процесс в статике. Найдено интеграционным
  `test_plugin_loader`; экспортируются только `ll_plugin_*`.

## Риски

| Риск | Решение |
|---|---|
| HTML забивает контекст | снапшоты на диске + компактный отчёт + `page_search` |
| Галлюцинации маркеров | обязательный `extraction_test` и инварианты (длина, link density, title≠body) |
| Гонки UI/агент/воркер | `ConfigStore` под mutex; ImGui только в render-потоке |
| Store site_parser вытесняется (100, FIFO) | DOM копируется в каталог плагина |
| Старый хост без site_parse/llm_chat_stream | проверка `offsetof`, деградация на headless_browser и текстовые вызовы |
| Модель без native tool calls | текстовый fallback из tim_coder (по настройке) |
