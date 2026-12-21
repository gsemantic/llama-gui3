Modes: news
# tuning
Description: Как исправлять жалобы на качество: диагностика → согласие → правка настроек → повторный тест

## Жалобы → что смотреть в diagnose

| Жалоба пользователя | Поле diagnose | Что обычно менять |
|---|---|---|
| «неверная обложка» | `image_candidates` (og:image, twitter:image, первое фото, текущая) | `extraction_save` strategy источника; `sink.params.featured_image` |
| «рерайт слишком короткий» | `current.body_chars`, `rewrite_settings.max_words`, `max_input_chars` | `max_words`, `max_input_chars`, `prompt_template` |
| «тащит рекламный мусор» | `body_quality.ad_like`, `lines_with_url` | strategy/маркеры источника; правило в `prompt_template` |
| «извлекается не та статья» | `current`, `candidates`, `list_detected` | `extraction_save` (strategy или маркеры) |
| «пустая страница» | `current.body_chars`, `thin_content` в page_fetch | headless-настройки `network.*` |

## Процедура

1. `sources list` → выбери источник → `diagnose {"source_index": N}`.
2. Сформулируй 1–3 причины с числами («тело 350 символов, max_words=0»).
3. Предложи МИНИМАЛЬНЫЙ патч:
   - настройки: `settings_set {"patch": {...}}`;
   - схема источника: `extraction_save {"index": N, "strategy": X}`.
4. Задай один вопрос-согласие и дождись ответа пользователя.
5. После «да» примени патч и повтори `diagnose` (и `rewrite_preview`, если можно).
6. Покажи «было → стало». Если не помогло — верни прежние значения и предложи другой вариант.

## Правила

- Перед изменением покажи текущее значение.
- Не смешивай несколько несвязанных правок в одном патче.
- `prompt_template` правь точечно, сохраняя плейсхолдеры
  `{title}`, `{body}`, `{language}`, `{tone}`, `{max_words}`.
- Для проверки качества не запускай публикацию: хватит `rewrite_preview`.
- Изменения настроек сразу видит и окно плагина, и агент (общий ConfigStore).
