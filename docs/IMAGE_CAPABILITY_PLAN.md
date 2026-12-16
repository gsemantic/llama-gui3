# План: image-возможность хоста (v1)

**Дата:** 2026-12-13
**Статус:** P1–P3, инструмент tim_coder и UI-настройки выполнены 2026-12-13; осталось отображение стоимости и реальный прогон
**Связанные решения:** wp_coder не трогаем; кодинг живёт в tim_coder;
межплагинное взаимодействие не делаем, пока без него можно обойтись.

---

## 1. Цель

Дать **хосту** возможность генерировать изображения по текстовому промпту и
отдавать результат плагинам и встроенным агентам через единый ABI:

- одна новая возможность `image_generate_start/wait/cancel` в
  `LlamaHostApi` (append-only);
- файлы сохраняются в каталог данных с настраиваемым пользователем местом;
- цена берётся из models.dev, если там есть, иначе из ручного override;
- в v1 нет редактирования изображений, нет image-to-image, нет
  плагин-плагин вызовов.

## 2. Не-цели v1

- Никакой ротации текстовых моделей и «переключения хоста на диффузию».
  Диффузионная модель не участвует в чате: её вызывает инструмент.
- Нет межплагинного реестра сервисов, нет `plugin A -> plugin B`.
- Нет inpainting, img2img, upscale, галереи, истории генераций в UI
  (только файлы и метаданные).
- Нет стриминга прогресса: `wait` возвращает результат целиком; отмена —
  через `cancel`.
- wp_coder не правится. tim_coder (или любой другой плагин) сможет
  пользоваться возможностью, когда захочет.

## 3. Архитектура

```
плагин / встроенный агент
        │  image_generate_start/wait/cancel(request_json)
        ▼
LlamaHostApi  (include/plugins/plugin_api.h, append-only)
        ▼
src/plugins/plugin_manager.cpp  ──►  image_service (новый core-модуль)
                                        ├─ HTTP-клиент провайдера
                                        ├─ выбор цены (override → models.dev → unknown)
                                        ├─ запись файла в output_dir (атомарно)
                                        └─ журнал вызовов и стоимости
```

### 3.1. ABI

- Новые поля добавляются **в конец** `LlamaHostApi`, как `llm_chat_stream`,
  `model_info`, RAG v2 и site parser. Асинхронная форма повторяет RAG:
  `image_generate_start` / `image_generate_wait` / `image_generate_cancel`.
- Наличие проверяется через
  `api->size >= offsetof(LlamaHostApi, image_generate_start) + sizeof(...)`.
- `LLAMA_PLUGIN_API_VERSION` **не поднимаем**: проверка версии в
  `plugin_manager.cpp` строгая (равенство строк), bump выключил бы все
  существующие плагины. Правило уже записано в `plugin_api.h`.
- Возвращаемая строка — malloc'd JSON, освобождается `free_string`.
- Вызов предназначен для рабочего потока плагина, не для UI-потока.
  Таймаут задаётся настройкой и параметром `wait`.

### 3.2. Размещение

- `include/plugins/plugin_api.h` — объявление поля и контракт.
- `src/plugins/plugin_manager.cpp` — `host_image_generate_start/wait/cancel`,
  подключение в `LlamaHostApi` рядом с остальными указателями.
- `src/core/image_service.{h,cpp}` (новый) — вся логика, независимая от
  плагинов: HTTP, цена, файлы, журнал. Юнит-тестируется без ABI.
- `include/core/image_service.h` — публичный интерфейс сервиса.

## 4. Контракт `image_generate_start/wait/cancel`

```c
void* (*image_generate_start)(LlamaPluginHost* host, const char* request_json);
char* (*image_generate_wait)(LlamaPluginHost* host, void* handle, int timeout_ms);
void  (*image_generate_cancel)(LlamaPluginHost* host, void* handle);
```

- `start` возвращает непрозрачный хендл или `nullptr` (причина — в JSON,
  который отдаст `wait`, либо в логе хоста).
- `wait(timeout_ms)` ждёт завершения и возвращает JSON; при завершении
  освобождает хендл. `timeout_ms <= 0` — ждать бесконечно.
- `cancel` ставит флаг отмены; HTTP-передача прерывается, хендл
  освобождается после `wait`.
- Семантика и владение хендлом — как у `rag_index_start/wait/cancel`.

### Запрос

```json
{
  "prompt": "рыжий кот в космическом шлеме, цифровая живопись",
  "negative_prompt": "",
  "size": "1024x1024",
  "n": 1,
  "model": "",
  "force": false
}
```

- `prompt` обязателен, непустой после trim.
- `model` пустой = модель из настроек. В v1 список моделей не вводится:
  неизвестный id отклоняется с `bad_model`.
- `size` пустой = размер по умолчанию.
- `n` в v1 = 1; больше — `bad_request` (иначе неясен бюджет).
- `force` = сгенерировать заново даже при наличии файла с тем же хешем.
- **Endpoint и ключ плагин задать не может.** Они берутся только из
  настроек хоста: это защищает от SSRF и подмены провайдера.

### Ответ

```json
{
  "ok": true,
  "files": [
    {"path": "/home/user/.cache/llama-gui/images/ab12cd34.png",
     "media_type": "image/png", "bytes": 123456, "width": 1024, "height": 1024}
  ],
  "model": "agnes-image-2.5-flash",
  "provider": "Agnes AI",
  "cost_usd": null,
  "price_source": "unknown"
}
```

При заданном `price_per_image` поле `cost_usd` будет числом, а
`price_source` — `override`.

Ошибка:

```json
{"ok": false, "code": "disabled", "error": "image generation is disabled"}
```

Коды: `disabled`, `bad_request`, `bad_model`, `denied`, `quota`,
`provider_error`, `timeout`, `io_error`, `unknown_price` (только при
`require_known_price = true`).

`price_source`: `override` | `catalog` | `unknown`.
`cost_usd` при неизвестной цене — `null`, а не `0`.

## 5. Настройки

Секция `[image]` в `settings.ini` (структура — по образцу `CloudProviderSettings`):

```ini
[image]
enabled = false
provider_name = Agnes AI
endpoint_url = https://apihub.agnes-ai.com/v1
model_id = agnes-image-2.5-flash
api_key_env = CUSTOM_CLOUD_API_KEY_AGNES
output_dir =              ; пусто = <data_dir>/images
timeout_ms = 180000
price_per_image = -1      ; <0 = из models.dev, >=0 = ручной override
max_cost_per_session = 0  ; 0 = без лимита
require_known_price = false
```

- Провайдер v1: **Agnes AI** (`https://apihub.agnes-ai.com/v1`), модель
  `agnes-image-2.5-flash`, ключ `CUSTOM_CLOUD_API_KEY_AGNES` уже лежит в
  `profiles/.env` (файл не в git) и используется текстовыми моделями.
  Endpoint `/v1/images/generations` OpenAI-совместимый: провайдер отвечает
  на POST (проверено запросом с несуществующей моделью).
- `data_dir` — тот же, что отдаёт `path_data_dir`:
  `XDG_CACHE_HOME/llama-gui` или `~/.cache/llama-gui`
  (`src/ui/main_window.cpp:1524`).
- `output_dir` пользователь может задать любой; сервис канонизирует путь,
  создаёт каталог и пишет **только внутрь него**.
- Ключ читается по имени переменной окружения, как в
  `EnvManager::cloud_provider_api_key_name`; в settings.ini ключ не хранится.
- `enabled = false` по умолчанию: возможность не тратит деньги, пока её не
  включат.

## 6. Цена

Порядок разрешения:

1. `price_per_image >= 0` → `override`.
2. `ModelCatalog::lookup_price(endpoint_url, model_id)` → `catalog`.
   Важно: текущая проекция models.dev хранит только токенные цены
   (`include/core/model_catalog.h:158`), а у image-моделей цены за
   изображение может не быть вовсе. Если каталог ничего не вернул —
   переходим к п. 3, а не подставляем ноль. У Agnes image-моделей в кэше
   models.dev нет вовсе (там только четыре текстовые), поэтому для них цена
   будет `unknown`, пока не задан `price_per_image`.
3. `unknown` → `cost_usd: null`, в UI «цена неизвестна».

Дополнительно (фаза 3): журнал вызовов в хосте
`{timestamp, model, provider, count, unit_price, total, source}` и показ
итога за сессию. Токенная арифметика к изображениям не применяется.

## 7. Хранение

- Имя файла: `<sha256(prompt|model|size)>.<ext>`; при существующем файле и
  `force=false` провайдер не вызывается, возвращается существующий путь.
- Рядом — sidecar `<name>.json`: prompt, model, provider, size, цена,
  источник цены, timestamp, request id (если провайдер вернул).
- Ответ провайдера бывает `b64_json` или `url`. URL-результат **скачивается**
  и сохраняется: ссылка провайдера не должна остаться единственной копией.
- Ограничения: максимальный размер 20 МБ, проверка MIME по сигнатуре
  (использовать `src/core/image_mime`), запись через временный файл и
  `rename` (не оставлять битые файлы при обрыве).
- Поддерживаемые форматы v1: PNG, JPEG, WebP.

## 8. Вывод в UI

Минимально необходимое, чтобы «вывести» изображение:

- Новое append-only поле ABI:
  `void (*agent_mode_push_image)(LlamaPluginHost* host, const char* path,
  const char* caption);`
- Хост загружает текстуру из файла (кэш по пути и mtime) и добавляет в чат
  сообщение с картинкой и подписью.
- Отдельного поля в `ChatMessage` (`include/core/llama_interface.h:55`)
  нет. Вместо этого реплика хранится обычным `core::Message` с ролью
  `agent-image`, а её content — JSON `{"path","caption"}`. Причина:
  `role` и `content` уже переживают сохранение диалога, а новое поле
  потребовало бы правки рукописного JSON-парсера истории. Роль, как и
  соседние `agent-status`/`agent-tool`/`agent-error`, несёт смысл реплики.
- При сборке истории для модели и подсчёте занятого контекста
  `agent-image` пропускается: это артефакт для человека, а не ход
  диалога, и путь к файлу не должен уезжать в промпт.
- Превью рисует хост: `ChatImageCache` (OpenGL-текстура по пути, кэш по
  mtime) + `stb_image` (вендорен в `external/stb`, public domain).
  WebP stb_image не умеет — для него показывается путь текстом.
- В окне плагина (tim_coder) картинка может не рисоваться в v1: плагин
  получает путь и волен показать его текстом; чат хоста показывает превью.
- Если текстуру грузит хост, плагинам не нужен доступ к рендереру.

## 9. Безопасность и деньги

- `enabled=false` по умолчанию; без ключа провайдера — `disabled`.
- ABI доступен всем плагинам, поэтому каждый вызов логируется.
- `max_cost_per_session` (0 = без лимита) и `require_known_price`:
  при неизвестной цене вызов можно запретить настройкой.
- Путь: `std::filesystem::weakly_canonical(output_dir)` и проверка, что
  итоговый файл остаётся внутри него; отказ симлинкам, ведущим наружу.
- Плагин не задаёт endpoint, ключ и output_dir через запрос.
- Таймаут и ограничение размера ответа защищают от зависания.

## 10. Тесты

Юнит-тесты сервиса (без сети, с локальным fake HTTP-сервером):

1. Разбор запроса: обязательный prompt, `n > 1`, неизвестная модель.
2. Разбор ответа провайдера: `b64_json`, `url`, ошибка, таймаут.
3. Декодирование base64 и скачивание URL; проверка MIME по сигнатуре.
4. Имя файла и дедупликация; `force=true` перегенерирует.
5. Атомарная запись: при обрыве не остаётся битого файла.
6. Цена: override > catalog > unknown; `null` вместо нуля.
7. Путь: запись только внутрь output_dir, symlink наружу отклоняется.
8. ABI: старый хост без поля → плагин видит отсутствие по offsetof;
   новый хост отдаёт валидный JSON.
9. Ошибки провайдера мапятся в коды, а не в пустой ответ.

Ручная проверка: реальный провайдер, файл на диске, превью в чате,
стоимость в журнале.

## 11. Этапы

| Этап | Содержание | Готово, когда |
|---|---|---|
| P1 | `[image]` настройки, `ImageService`, HTTP, файлы, цены | юнит-тесты 1–7, 9 зелёные |
| P2 | ABI `image_generate_start/wait/cancel` + подключение в plugin_manager | тест 8; плагин получает JSON, отмена работает |
| P3 | `agent_mode_push_image`, роль `agent-image`, рендер превью | картинка видна в чате |
| P4 | Журнал стоимости, лимиты, UI настроек | итог за сессию и лимит работают |
| P5 | Ручной прогон с реальным провайдером, документация | критерии приёмки ниже |

## 12. Критерии приёмки v1

- Плагин через ABI генерирует изображение по промпту; ответ содержит
  абсолютный путь к существующему файлу.
- Файл лежит в настроенном каталоге (по умолчанию `<data_dir>/images`),
  размер и MIME проверены, рядом sidecar с метаданными.
- Повторный запрос с тем же промптом не тратит деньги (`force=false`).
- Цена: override или каталог; при отсутствии обеих — явно «неизвестна»,
  не ноль.
- В чате хоста видно превью сгенерированного изображения.
- Старые плагины, собранные под API 1.0.0, продолжают работать.
- Выключенная возможность не делает ни одного сетевого вызова.

## 13. Принятые решения (2026-12-13)

1. Провайдер: **Agnes AI**, `https://apihub.agnes-ai.com/v1`, модель
   `agnes-image-2.5-flash`, ключ `CUSTOM_CLOUD_API_KEY_AGNES`
   (`profiles/.env`, не в git). Путь `/v1/images/generations`
   OpenAI-совместимый.
2. Отдельная настройка каталога данных не нужна: достаточно
   `image.output_dir`.
3. Превью — только в чате хоста.
4. Подтверждение на каждый вызов не нужно: достаточно
   `max_cost_per_session`.
5. Асинхронность: ABI-вызов идёт в рабочем потоке плагина и UI не
   блокирует. Для отмены и параллельной работы используем форму
   `start/wait/cancel` по образцу RAG; блокирующий `image_generate` не
   добавляем.

Открытых вопросов по объёму v1 не осталось.

## 14. Журнал выполнения

| Дата | Этап | Сделано |
|---|---|---|
| 2026-12-13 | P1 | `ImageSettings` (секция `[image]` в settings.ini и блок `image` в JSON-профиле), `include/core/sha256.h`, `include/core/image_service.h` + `src/core/image_service.cpp`: инъектируемый HTTP-транспорт (libcurl по умолчанию), OpenAI-совместимый `/images/generations`, разбор `b64_json` и `url`, атомарная запись файла и sidecar, дедупликация по хешу запроса, цена `override → catalog → unknown` (`null`, не ноль), лимит стоимости сессии, отмена через флаг. 18 юнит-тестов (`tests/core/test_image_service.cpp`), сеть подменена фейковым транспортом. Сборка `llama-gui-core` проходит. |
| 2026-12-13 | P2 | Три append-only поля `image_generate_start/wait/cancel` в `LlamaHostApi` (версия API не поднята, контракт и проверка `offsetof` описаны в `plugin_api.h`). `include/plugins/plugin_image_job.h` + `src/plugins/plugin_image_job.cpp`: job с потоком, `wait` с таймаутом освобождает хендл, `cancel` ставит флаг; генерации сериализованы мьютексом, чтобы стоимость сессии и конфиг не гонялись. `plugin_manager.cpp`: конфиг из `[image]`, ключ из `.env` по `api_key_env`, `data_dir` по умолчанию, один `ImageService` на процесс. Проверено: `test_image_job` 3/3, `test_llm_stream_bridge` 19/19 (append-only цепочка обновлена), `test_plugin_loader` OK (поля ABI заполнены), `test_image_service` 18/18, `llama-gui-core` собирается. |
| 2026-12-13 | P3 | Четвёртое append-only поле `agent_mode_push_image` в `LlamaHostApi`; `enqueue_pending_image` в очереди UI-потока; реплика хранится как `Message("agent-image", {"path","caption"})` — без правки формата истории; `agent-image` пропускается при сборке сообщений модели и подсчёте контекста. Рендер: `ChatImageCache` (OpenGL-текстуры, кэш по mtime) + `stb_image` (вендорен `external/stb/stb_image.h`), масштаб под ширину ленты, фолбэк текстом для WebP/отсутствующего файла. Проверено: `test_chat_image_message` 3/3, `test_llm_stream_bridge` 19/19 (хвост ABI обновлён), `test_plugin_loader` OK, `test_image_job` 3/3, `llama-gui-core` собирается. |
| 2026-12-13 | P3b | tim_coder получил инструмент `generate_image {prompt, size?, caption?}`: зовёт `image_generate_start/wait/cancel`, ждёт кусками по 250 мс, по кнопке Стоп отменяет, результат показывает через `agent_mode_push_image`; текст ответа содержит путь, модель и цену (или «unknown»). `tim::is_cancelled` связан с `g_cancel`. Проверено: `tim_coder_tests` 90/90 (фейковый ABI, старый хост без поля, отсутствие сети), `test_plugin_loader` OK. |
| 2026-12-13 | P4a | UI настроек: секция «Генерация изображений» на вкладке Server рядом с облачным провайдером (`src/ui/settings_dialog_image.cpp`). Включение, провайдер, endpoint, модель (подсказка про бесплатную `agnes-image-2.0-flash`), имя env-переменной ключа с индикатором «ключ найден/не найден», каталог вывода с выбором через `FileDialogManager` (колбэк прокинут из `MainWindow`), таймаут, цена, лимит сессии, `require_known_price`. Любая правка помечает настройки изменёнными, сохранение пишет `[image]` и в профиль, и в settings.ini. `llama-gui-core` собирается. |
| 2026-12-13 | fix | Первый реальный вызов Agnes: ответ `{"data":[{"url":"...png","b64_json":""}]}`. Код видел ключ `b64_json`, декодировал пустую строку и падал на «not a supported image», игнорируя рабочую ссылку. Теперь пустой base64 пропускается и используется `url`; ссылка скачивается хостом без API-ключа. Сырой ответ проверен curl'ом: PNG 1024×1024. Добавлен регрессионный тест `test_empty_b64_falls_back_to_url`; `test_image_service` 19/19. |
| 2026-12-14 | fix | Скачивание URL от Agnes: GCS отвечает 403 «client does not have permission» даже на анонимный curl без всякого ключа (проверены свежий и старый URL), то есть дело в правах на объект, а не в лишнем заголовке. Рабочий обход: `response_format: "b64_json"` в запросе генерации — Agnes возвращает изображение в ответе (проверено: base64 → валидный PNG 1024×1024). `build_request_body` теперь всегда просит b64_json; ветка URL осталась фолбэком. `test_image_service` 19/19, `llama-gui-core` собирается. |

| 2026-12-14 | catalog/filter | Проекция models.dev расширена: `modalities` (input/output), `image_input`/`image_output` и полный `cost` сохраняются в кэш и в ABI-JSON `model_info`; кэш получил `projection_version = 2`, и у старого кэша etag не читается, иначе refresh вернул бы 304 и новые поля не появились бы никогда. Селектор чата (`CloudServicesDialog`) больше не показывает image/video/embedding-модели: эвристика по токенам имени + `image_output` из каталога + модель из `[image]`; в поле Model выводится предупреждение, если такая модель всё же выбрана. `test_model_catalog` 12/12, `llama-gui-core` собирается. |

| 2026-12-14 | P4b | Журнал вызовов: `include/core/image_usage.h` + `src/core/image_usage.cpp` — потокобезопасный `ImageUsageLedger` (запись, снимок, стоимость сессии, число изображений, вызовы с неизвестной ценой, очистка). `ImageService` получил необязательный указатель на журнал и пишет туда КАЖДЫЙ реальный вызов провайдера (кэш-попадания не пишутся, неизвестная цена помечена `price_known=false`, а не нулём). Хост передаёт боевой синглтон; в секции «Генерация изображений» показаны расход, лимит, счётчики и последние 10 вызовов, есть очистка журнала (лимит при этом не сбрасывается). `test_image_usage` 1/1, `test_image_service` 20/20, `llama-gui-core` собирается. |
| 2026-12-16 | P0 (edit) | Пробы Agnes для image-to-image: поле `image` в `/images/generations` принимает http(s) URL и data-URL (PNG/JPEG). Референс реально используется: «шахматный» PNG 64×64 вернулся теми же квадрантами в 1024×1024; фото по URL и его data-URL дали средний цвет, совпадающий с исходником. Невалидный URL → 400 `invalid_request` «media URL could not be downloaded» (не игнорируется). Data-URL до ~2 МБ JSON (PNG 1,5 МБ) принят. `/images/edits` для image-модели отвергнут: 400 «Use /v1/images/generations». Подробный план правки — `docs/IMAGE_EDIT_PLAN.md`. |

## 15. Ограничения Agnes (проверено запросами)

| Параметр | Поведение |
|---|---|
| `size` | Подсказка, а не точный размер. Выход нормализуется примерно к 1 МП с сохранением пропорций: любой квадрат → 1024×1024, `1280x720` → 1312×736, `720x1280` → 736×1312. |
| `n` | Только 1; `n=2` → `invalid_request: n must be 1`. |
| `response_format` | `b64_json` работает и предпочтителен: URL на GCS анонимно не читается (403). |
| `negative_prompt` | Не поддерживается → `invalid_request`. В хосте он склеивается с `prompt`. |
| `style`, `quality` | Не поддерживаются → `invalid_request`. |
| `seed` | Принимается без ошибки (влияние на результат не проверялось). |
| `model`, `prompt` | Работают; image-модели перечислены в `GET /v1/models`. |
| `image` (референс) | Поддерживается в `/images/generations`: http(s) URL (провайдер скачивает сам) и data-URL (PNG, JPEG проверены). Референс реально участвует в генерации (проверено «шахматным» тестом). Невалидный URL → 400 `invalid_request` «media URL could not be downloaded». Ограничение размера не найдено до ~2 МБ JSON (PNG 1,5 МБ). |
| `/images/edits` | Для `agnes-image-2.0-flash` не работает: 400 «Model … is an image model. Use /v1/images/generations.» |
