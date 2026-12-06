# tim_coder

Экспериментальный минимальный AI-кодер для llama-gui. Самодостаточный плагин:
линкуется только с SDK `include/plugins/plugin_api.h`, не зависит от `wp_coder`
и его модулей.

## Идея

Это «потомок» агента opencode в терминале: тот же базовый набор инструментов и
механизм навыков, но без доменов (WordPress/Python/DevOps/C++) и без лишних
слоёв. Задача — чистый, понятный и рабочий агент-цикл, который со временем
можно обучать и расширять.

## Что внутри

```
plugin.json          манифест (capabilities: agent/code_generation/ui_window)
src/plugin_main.cpp  5 экспортов ABI + регистрация agent_mode "tim_coder"
src/agent.cpp        агент-цикл: LLM <-> инструменты до финального ответа
src/llm.{h,cpp}      потоковый LLM через llm_chat_stream (C-ABI), разбор tool_calls
src/tools.{h,cpp}    bash / read / write / edit / list / glob / grep
src/skills.{h,cpp}   загрузка markdown-навыков и подмешивание в системный промпт
src/json.{h,cpp}     крошечный самодостаточный JSON (разбор + сериализация)
skills/*.md          навыки (coding, debugging), можно добавлять свои
tests/live_harness.cpp  сквозная проверка с реальной сетью
```

## Инструменты

| Инструмент | Назначение |
|---|---|
| `bash` | выполнить shell-команду, вернуть stdout/stderr и код выхода |
| `read` | прочитать файл с номерами строк (`offset`, `limit`) |
| `write` | перезаписать файл целиком |
| `edit` | точная замена строки (`replace_all`) |
| `list` | список записей каталога |
| `glob` | поиск файлов по шаблону (`fnmatch`, напр. `*.cpp`) |
| `grep` | поиск подстроки в файлах (`include` — glob) |

Все пути считаются относительно `tim_coder.project_root` (по умолчанию `.`).
Команда `bash` тоже выполняется в `project_root` (внутри оболочки делается
`cd` в корень проекта).

## Навыки

Навык — markdown-файл: первая строка `# Имя`, строка `Description: ...`,
дальше тело. Все навыки из каталога (`tim_coder.skills_dir`, по умолчанию
`plugins/tim_coder/skills`) подмешиваются в системный промпт.

## Сборка

```sh
cmake -S . -B build
cmake --build build --target tim_coder -j"$(nproc)"
```

Результат:

- `build/plugins/libtim_coder.so`
- `build/plugins/tim_coder.json`
- runtime-копии: `plugins/libtim_coder.so`, `plugins/tim_coder.json`,
  `plugins/tim_coder/skills/`

## Настройки

Через `settings_get` хоста:

- `tim_coder.project_root` — корень проекта (по умолчанию `.`);
- `tim_coder.skills_dir` — каталог навыков (по умолчанию
  `plugins/tim_coder/skills`);
- `tim_coder.textual_tool_calls` — `1` включает текстовый fallback вызовов
  (по умолчанию выключен; аналог — env `TIM_CODER_TEXTUAL_TOOL_CALLS=1`).

## Live-харнесс

```sh
cmake --build build --target tim_coder_live_harness -j"$(nproc)"
./build/tests/tim_coder_live_harness [endpoint] [model] [plugin.so]
```

Харнесс поднимает фейковый хост, подключает настоящий стриминговый LLM
(kilocode, OpenAI-совместимый), вызывает `agent_mode.on_message()` и проверяет,
что агент реально воспользовался инструментами и вернул содержимое `a.txt`.

Ключ читается из `$KILO_KEY` или `profiles/.env`
(`CUSTOM_CLOUD_API_KEY_KILO_GATEWAY`) и никогда не печатается.

Модель по умолчанию — `nvidia/nemotron-3-ultra-550b-a55b:free` (free, умеет
нативные tool calls). Некоторые «tool-call» free-модели склонны зацикливаться
на вызовах; агент это ловит: при повторе одной и той же пачки вызовов или на
последнем шаге инструменты отключаются и запрашивается итоговый ответ.

### Тест на реальном хосте

`tests/core/test_tim_coder_host.cpp` (цель `test_tim_coder_host`) поднимает
настоящие `PluginManager` + `Settings` + `OpenRouterClient`, грузит
`libtim_coder.so` и вызывает агента через реальный `llm_chat_stream`. Это
проверяет, что `tools` доходят до провайдера и приходят **нативные**
`tool_calls` (а не фейковый хост харнесса):

```sh
cmake --build build --target test_tim_coder_host -j"$(nproc)"
./build/tests/test_tim_coder_host            # дефолтная задача (list+read a.txt)
./build/tests/test_tim_coder_host "твой запрос"
```

Требует ключ `CUSTOM_CLOUD_API_KEY_AGNES` в `profiles/.env` (или SKIP).

## Совместимость с моделями

Агент использует **нативный** вызов инструментов (`tool_calls`) — это основной
и единственный путь по умолчанию.

Текстовый разбор (на случай моделей/провайдеров, которые пишут вызов прямо в
текст ответа) **выключен**. Быстро включить, не пересобирая плагин:

- настройкой `tim_coder.textual_tool_calls=1`, либо
- переменной окружения `TIM_CODER_TEXTUAL_TOOL_CALLS=1`.

Поддерживаемые форматы при включении:

```
<tool_call><function=grep><parameter=path>.</parameter></function></tool_call>
<tool_call>{"name":"read","arguments":{"path":"a.txt"}}</tool_call>
<function=bash><parameter=command>ls</parameter></function>
```

Разметка вырезается из ответа пользователю; аргументы нормализуются (числа
остаются числами).

Если fallback выключен, а модель всё же прислала вызов текстом, агент не
показывает сырую разметку, а возвращает короткую подсказку (включить fallback
или сменить модель).

## Защита от вырожденного цикла

- при повторении идентичной пачки вызовов подряд инструменты отключаются,
  модели добавляется просьба дать итог;
- на последнем шаге то же самое;
- если модель зовёт инструменты при отключённых tools — цикл завершается.

## Ограничения

- Инструменты имеют доступ к файловой системе и shell в пределах процесса;
  это осознанный выбор для кодинг-агента. Права плагина:
  `filesystem_read`, `filesystem_write`, `execution`, `llm_access`, `chat_access`.
- Провайдер/модель должны поддерживать нативные `tool_calls`.
