Modes: news
# publishing
Description: Как настроить приёмник статей и проверить его перед публикацией

## Секция sink

```json
{"type": "wordpress|http|local_file", "params": {...}, "output_dir": "..."}
```

Меняй через `settings_set`, например:

```json
{"patch": {"sink": {"type": "wordpress", "params": {"site_url": "https://site"}}}}
```

## WordPress

- `site_url`, `username`, `app_password` (секрет; можно не задавать в профиле, а
  держать в `.env` плагина: `NEWS_REWRITER_WP_USERNAME` / `NEWS_REWRITER_WP_APP_PASSWORD`).
- `status` — `draft` по умолчанию (не публикуй без явной просьбы), `categories`/
  `tags` — числовые id, `author` — id, `featured_image` — URL обложки.
- Проверка: `sink_check` (дёргает `/wp-json/wp/v2/users/me` с Basic-auth).
- Локальный сайт по HTTP: WordPress отключает application passwords без HTTPS,
  пока окружение не помечено как local (`WP_ENVIRONMENT_TYPE='local'` в
  `wp-config.php`).

## HTTP-приёмник

`params.url` (обязателен), `params.api_key` (→ `Authorization: Bearer`),
`params.timeout_seconds`. `sink_check` проверяет только наличие URL.

## Локальные файлы

`output_dir` (пусто = каталог данных приложения). `sink_check` проверяет, что
каталог существует или создаётся.

## Готовая статья без источника

`publish_article {"title","body","image"?,"confirm":false}` сначала показывает
предпросмотр; запись в приёмник — только `confirm=true` после согласия.
`body` можно давать лёгким markdown. Картинка `image` может быть URL или
локальным путём (локальный путь поддерживается WordPress-приёмником).
