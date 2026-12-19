# AGENTS.md — llama-gui

## Что это
C++17 GUI/CLI для llama.cpp: CMake, SDL2/OpenGL, ImGui. Плагины-агенты и
инструменты живут в `plugins/user_plugins/` (tim_coder, wp_coder,
news_rewriter) и общаются с хостом только через SDK
`include/plugins/plugin_api.h`.

## Сборка и тесты
- Конфигурация: `cmake -S . -B build`
- Всё: `cmake --build build -j"$(nproc)"` (или `./build.sh [--tests]`)
- Один плагин: `cmake --build build --target tim_coder -j"$(nproc)"`
- Тесты: `ctest --test-dir build --output-on-failure` (или `-R <name>`)
- tim_coder офлайн: `./build/tests/tim_coder_tests`
- Тесты с сетью (`test_tim_coder_host`, live-харнессы) требуют ключей из
  `profiles/.env` и без них SKIP.

## Структура
- `src/`, `include/` — приложение: core, ui, agents, plugins, managers, llm.
- `plugins/user_plugins/<name>/` — самодостаточные плагины; source of truth
  здесь, а `plugins/<name>/` и `plugins/*.so` — деплой-артефакты.
- `tests/` — C++ тесты, `docs/` — планы и разборы, `deps/` и `external/` —
  вендорное (не править).
- Runtime-данные tim_coder (сессии, архив, кэш карты) лежат в data_dir
  (`~/.cache/llama-gui/tim_coder`) и в `/tim_coder/` репозитория; это не
  исходники.

## Правила
- 4 пробела, C++17, комментарии по-русски в духе окружающего кода.
- ABI хоста: новые поля `LlamaHostApi` только В КОНЕЦ структуры, доступ
  через `offsetof`/`size`; на старом хосте плагин деградирует, а не падает.
- Минимальная правка: прочитай файл, поменяй точечно, собери и проверь.
- Не трогай несвязанные изменённые файлы и не удаляй чужую работу.

## Агентам
- Для обзора проекта сначала `repo_map` (локально, из кэша, без сети),
  потом точечные `grep`/`read`; `path`/`query` сужают карту.
- `rag_index` тратит эмбеддинги: зови только когда нужен поиск по смыслу.
- Перед продолжением работы над `repo_map`/схемой проекта читай
  `docs/TIM_CODER_REPOMAP.md`: там состояние, инварианты и следующий план.
