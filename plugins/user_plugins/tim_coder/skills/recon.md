Modes: news
# recon
Description: Как определять структуру страницы-источника и сохранять схему извлечения

## Порядок

1. `page_fetch {"url": "..."}`. Если `thin_content=true` (пустая JS-оболочка) или
   сайт динамический — повтори с `"render": true` (headless Chromium).
2. `page_report {"snapshot_id": "..."}`:
   - `list_detected=true` — это страница-список/категория: схему статьи к ней
     не сохраняй, разбирай как листинг;
   - `candidates` — варианты извлечения со `strategy`, `title`, `body_chars`,
     `image`, `author`. Сравни их между собой, а не бери первый вслепую;
   - `container_candidates` — готовые CSS-селекторы контейнеров с метриками
     (`text_chars`, `link_density`, `paragraphs`, `preview`). Это лучший
     источник `body_selector`: выбирай узел с большим текстом, низкой долей
     ссылок и достаточным числом абзацев.
3. Если структура непонятна — `page_search` по реальному HTML: `article`,
   `articleBody`, `content`, `entry`, `post-body`, `news-body`, `class="...`.
4. Проверь схему:
   - `extraction_test {"strategy": N}` для варианта из отчёта, или
   - `extraction_test {"body_selector": "div.article__body", "title_selector": "h1"}`,
   - при необходимости `body_end_selector` (комментарии) и
     `remove_selectors` (реклама, «читайте также»).
   Хороший результат: заголовок не пуст, тело ≥ 200 символов, тело не похоже на
   меню/футер, заголовок ≠ тело.
5. Сохрани ТОЛЬКО после успешной проверки:
   `extraction_save {"index": N, "body_selector": "...", "title_selector": "..."}`
   или `extraction_save {"index": N, "strategy": N}`.

## Правила

- Селекторы приоритетнее маркеров; маркеры оставляй для простых случаев.
- Не выдумывай селекторы: они должны находиться на реальном DOM (проверяй
  `page_search` или `container_candidates`).
- `body_marker` берёт текст до КОНЦА документа: для сложных страниц используй
  селекторы, а не маркеры.
- Ничего не сохраняй, если `extraction_test` дал `verdict_ok=false`: сначала
  исправь схему.
- Если браузера нет в PATH, `page_fetch` всё равно отдаст HTTP-версию: скажи
  пользователю, что для динамического сайта нужен chromium.
