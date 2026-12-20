# План: распределение нагрузки по железу и подбор профиля

**Дата:** 2026-12-20
**Статус:** H0–H8 выполнены; остались калибровка и проверка UI/других ОС

---

## 1. Цель

Научить llama-gui использовать железо машины осознанно:

- все потоки CPU (физические ядра для генерации, логические для батча,
  affinity/NUMA при необходимости);
- корректное распределение между CPU и GPU, если GPU есть;
- для MoE-моделей: эксперты в RAM (или на SSD через mmap), внимание и
  KV-cache в VRAM, `mlock` только когда RAM действительно хватает;
- подбор и проверка профиля: облачная модель или набор правил смотрит на
  систему пользователя, предлагает настройки, объясняет их и проверяет
  бенчмарком;
- если железа не хватает — понятные рекомендации пользователю, что
  поменять в системе, а не молчаливый OOM или подкачка.

## 2. Не-цели

- Не реализовывать собственный inference-движок и не форкать llama.cpp.
- Не управлять системой пользователя автоматически (swap, лимиты,
  драйверы) — только диагностика и рекомендации.
- Не давать агенту сырой shell: только типизированные операции.
- Не переносить машинные параметры в экспортируемый профиль.

## 3. Что уже есть

### 3.1 Настройки

Заголовки `include/core/settings_*.h` уже описывают почти всё нужное:

| Файл | Что есть |
|---|---|
| `settings_batch.h` | `threads`, `threads_batch`, `cpu_mask`, `cpu_range`, `cpu_strict`, `priority`, `poll_level`, affinity для батча, `cont_batching` |
| `settings_gpu.h` | `n_gpu_layers`, `n_gpu_layers_draft`, `split_mode`, `tensor_split`, `main_gpu`, `no_op_offload`, `no_kv_offload`, `no_warmup`, `flash_attn`, `defrag_thold`, `mlock`, `no_mmap` |
| `settings_tensor_override.h` | пары «шаблон тензора → тип буфера» (`-ot/--override-tensor`) |
| `settings_server_runtime.h` | `threads_http`, `n_parallel`, `slot_save_path`, `metrics_enabled`, embeddings/reranking |
| `settings_cache.h` | типы KV-cache, `cache_reuse`, `slot_save_path`, слоты |
| `settings_model_loading.h` | `device`, `device_draft`, `no_mmproj_offload`, `list_devices` |

### 3.2 Что уходит в llama-server (после H1)

Собирается в `src/core/server_manager.cpp` (`build_model_args`,
`build_gpu_args`, `build_batch_args`, `build_cache_args`,
`build_server_args`, `build_advanced_args`).

**Передаётся:** `--alias`, LoRA, `--mmproj`, `--no-mmproj-offload`,
`--device`; `-ngl`, `--tensor-split`, `--split-mode`, `--main-gpu`,
`-nkvo`, `--no-op-offload`, `--no-warmup`, `-fa on|off`,
`--defrag-thold`; `-b`, `-ub`, `-c`, `-t`, `-tb`, `-C`, `-Cr`,
`--cpu-strict`, `--prio`, `--poll` и batch-варианты, `--no-cont-batching`,
`--no-perf`; `-ctk/-ctv`, `--no-cache-prompt`, `--cache-reuse`,
`--slot-save-path`, `--swa-full`, `--no-context-shift`, `--no-slots`,
`--slot-prompt-similarity`; `--threads-http`, `-np`, `--metrics`,
`--embeddings`, `--reranking`; `--mlock`, `--no-mmap`, `-ot`; sampling,
`--rope-scale`, `--api-key`, SSL, `--log-verbosity`.

**Исправлено в H1:**

1. `server_runtime.threads_http` больше не уходит как `--threads`
   (раньше это путало HTTP-потоки с генерационными и всегда печатало
   `--threads -1`); теперь это `--threads-http`, а генерационные потоки
   берутся из `[batch]`.
2. `[batch].threads/threads_batch`, CPU affinity, приоритет и poll
   доходят до сервера.
3. Дубли `[cache]`/`[server_runtime]` дают ровно один флаг: приоритет у
   `[cache]`, пустое значение откатывается на `[server_runtime]`.
4. `--batch-size` передаётся всегда (как `--ctx-size`), без сравнения с
   чужим дефолтом `512`.
5. Деструктор `ServerManager` больше не зовёт `fuser -k` по порту, если
   менеджер ничего не запускал (иначе тест или невинный объект убил бы
   чужой сервер на том же порту).

**Осталось не передаётся:** draft-модель (`-md`, `-ngld`, `-devd`, кэш и
потоки draft), источники модели (`--model-url`, `--hf-repo`, `--hf-file`,
`--hf-token`, `--check-tensors`, `--override-kv`, `--list-devices`),
часть server runtime (`--api-prefix`, `--path`, `--no-webui`,
`--offline`, `-to`, `--api-key-file`, детали логирования), легаси
`[chat].threads/n_gpu_layers` и неиспользуемые дубли
`[server_runtime].cache_type_k/v`.

### 3.3 Модель и GGUF

`ChatTemplateManager::extract_from_gguf` (`src/core/chat_template_manager.cpp:117`)
уже разбирает заголовок GGUF и KV-пары. Это фундамент для инспектора
модели без её загрузки: число экспертов и слоёв, размеры тензоров по
классам, квантование, обучающий контекст.

### 3.4 Бенчмарк и статистика

- `src/bench/` + `docs/LLAMA_BENCH_README.md`: prompt/gen TPS, TTFT,
  сравнение профилей, история, экспорт.
- `include/core/model_performance_stats.h`: скользящее среднее TPS по
  модели, сохраняется между сессиями.
- `include/bench/bench_types.h`: в результатах есть `gpu_memory_mb` и
  `cpu_memory_mb` (сейчас пустые).

### 3.5 Профили, агенты, облачные модели

- `ProfileManager` (`include/core/profile_manager.h`): CRUD JSON-профилей,
  импорт/экспорт; `settings_portability.cpp` вычищает машинные поля.
- Агенты (`src/agents/`, `AgentRegistry`), `TerminalAgent` с песочницей.
- Облачная маршрутизация моделей: роли/провайдеры
  (`docs/MODEL_ROUTING_PLAN.md`, R1–R11 выполнены).
- Плагины: `settings_get`/`settings_set` в `LlamaHostApi`
  (`include/plugins/plugin_api.h:188-189`).

## 4. Разрывы

1. **Нет сбора состояния железа.** Ни CPU/RAM/GPU/NUMA, ни
   `RLIMIT_MEMLOCK`, ни свободного диска.
2. **Нет MoE-осведомлённости.** Ни в GGUF-ридере, ни в настройках, ни в
   профилях; `n_cpu_moe`/`cpu_moe`/`direct_io` отсутствуют.
3. **Настройки не доходят до сервера** (см. 3.2) — UI обещает больше, чем
   умеет рантайм.
4. **Нет связки «железо → профиль → проверка»**: ни рекомендаций, ни
   автотюнинга, ни агента-доктора.

## 5. Архитектура

```
SystemProbe ─┐
             ├─> HardwarePlanner ─> ProfileCandidate ─> llama-server
ModelProbe  ─┘         │                    │
                       │                    └─> BenchmarkRunner (/metrics, llama-bench)
                       └─> AdvisorAgent (облачная модель через model_routing)
                                └─> объяснение + предупреждения + запись профиля по подтверждению
```

### 5.1 SystemProbe (host-сервис)

`include/core/system_probe.h` + `src/core/system_probe.cpp`:

- CPU: физические/логические ядра, топология, NUMA-узлы
  (`/proc/cpuinfo`, `/sys/devices/system/cpu/*/topology`), фолбэк
  `std::thread::hardware_concurrency`;
- RAM: total/available/swap (`/proc/meminfo`);
- `RLIMIT_MEMLOCK` (`getrlimit`), признак «mlock разрешён»;
- диски: `statvfs`, признак SSD/HDD (`/sys/block/*/queue/rotational`);
- GPU: в первую очередь `llama-server --list-devices` (если бинарник
  поддерживает; список устройств тогда совпадает с бэкендами сборки),
  фолбэк `nvidia-smi`/`rocm-smi`/sysfs.

Проба кэшируется в data_dir (`hardware.json`), обновляется по кнопке и
при смене состава устройств. В экспортируемый профиль не попадает.

### 5.2 ModelProbe (GGUF)

Расширение существующего ридера в отдельный модуль
`include/core/gguf_inspector.h`:

- `n_layer`, `n_expert`, `n_expert_used`, `n_embd`, `n_head`, контекст;
- список тензоров с размерами и разбиением на классы: embeddings,
  attention, shared FFN, routed experts, output;
- суммарный размер файла и оценка размера экспертного слоя;
- определение MoE: `expert_count > 0` или имена тензоров `*_exps.*`.

Результат кэшируется по `(path, size, mtime)`.

### 5.3 HardwarePlanner (чистая функция правил)

`include/core/hardware_planner.h`:

```
вход: SystemProfile, ModelProfile, цель (чат / код / длинный контекст), предпочтения
выход: HardwareRecommendation {
  gpu:   n_gpu_layers, split_mode, main_gpu, tensor_split,
         n_cpu_moe / cpu_moe, tensor_overrides,
         no_kv_offload, mlock, no_mmap, direct_io
  batch: threads, threads_batch, cpu_mask, priority
  cache: cache_type_k/v, ctx_size
  warnings: [...]
}
```

Правила (первая версия, без магии):

- `budget_ram = available_ram − reserve` (1–2 ГБ на приложение и ОС);
- `kv_bytes ≈ 2 · n_layer · n_kv_heads · head_dim · ctx · bytes_per_elem`;
- если `model_size + kv + overhead ≤ budget_ram` → `mlock = true`,
  `mmap` можно оставить;
- иначе → `mlock = false`, `mmap = true` (эксперты читаются с SSD по
  требованию), уменьшить `ctx` или KV до q8_0;
- `ngl` подбирается по свободной VRAM: внимание + KV + сколько слоёв
  влезает, остальное — `n_cpu_moe`;
- `threads = physical_cores`, `threads_batch = logical_cores`;
- предупреждения: «модель больше RAM», «`ulimit -l` мал для mlock»,
  «мало свободного диска», «GPU есть, но `-nkvo` выключит KV из VRAM».

### 5.4 Проверка возможностей бинарника

llama-server не вендорится и обновляется отдельно от GUI, поэтому флаги
могут отличаться. Перед планированием один раз парсить
`llama-server --help` (кэш по `(path, mtime)`), получать набор
поддерживаемых опций и деградировать: неподдерживаемую настройку не
передавать, а показать в UI как «не поддерживается этой сборкой».
Тот же принцип, что у хоста с append-only ABI плагинов.
Реализовано: `ServerCapabilities` (`include/core/server_capabilities.h`)
разбирает вывод помощи, а `ServerManager` пропускает только известные
бинарнику флаги.

### 5.5 AdvisorAgent (облачная модель)

Отдельный плагин-агент (`plugins/user_plugins/` или встроенный агент) с
облачной моделью через существующий `model_routing`:

- инструменты: `system_probe()`, `model_probe(path)`, `profile_read()`,
  `profile_write(candidate)` (только после подтверждения),
  `bench_run(candidate)` (опционально);
- на вход не уходят секреты и содержимое чатов — только отчёт о железе;
- модель объясняет выбор, а не исполняет команды;
- запись профиля: валидация схемы, резервная копия, diff в диалоге.

Технически нужен append-only host-API (новые поля `LlamaHostApi` в конец,
доступ через `offsetof`/`size`) либо host-встроенный агент с прямым
доступом к сервисам. Предпочтение: сервисы в хосте, агент — тонкий.
В H7 выбран второй путь: ABI плагинов не менялся.

### 5.6 Автоподбор (замкнутый контур)

- Кандидаты: 3–5 конфигураций (`ngl` ±, `threads` физические/логические,
  `n_cpu_moe` 0/N/все, `mlock` вкл/выкл, KV f16/q8_0).
- Короткий прогон через `BenchmarkRunner` или `/metrics` llama-server
  (`--metrics` уже есть в настройках).
- Скоринг: gen TPS (основной), TTFT, штраф за ошибки/OOM.
- Результат пишется в `bench_results/history.json` и
  `ModelPerformanceManager`, лучший кандидат предлагается в профиль.
- Ограничение по времени и аварийное завершение.

## 6. MoE, mLock и SSD: что реально умеет llama.cpp

Чтобы не обещать невозможного:

- **Раскладка экспертов по бэкендам** делается штатно: `-ot` с regex
  (например, `blk\.\d+\.ffn_(up|down|gate)_exps\.weight=CPU`),
  `--cpu-moe`, `--n-cpu-moe N` (точный набор зависит от версии
  llama-server — проверить `--help`).
- **«Подгружать экспертов с SSD»** = `mmap` (по умолчанию) без `mlock`:
  страницы экспертов приходят с диска по требованию через page cache.
  `--no-mmap` читает модель в RAM целиком и при нехватке RAM приводит
  к OOM/подкачке.
- **Динамического кэша «активные эксперты в VRAM»** в mainline
  llama.cpp нет: эксперт считается на том бэкенде, куда назначен его
  тензор. Для «горячего» кэша нужен форк/кастомный рантайм — вне рамок
  этого плана.
- **`mlock` блокирует модель целиком** (mapping), а не выбранные
  тензоры; он также требует достаточного `RLIMIT_MEMLOCK`
  (`ulimit -l`, часто 64 КБ–8 МБ). Поэтому: `mlock` только если модель
  с KV гарантированно влезает в RAM; иначе он превращает стриминг
  экспертов в OOM.
- **KV-cache** держать в VRAM, пока есть место: `-nkvo` включать только
  при реальной нехватке VRAM.
- **`--direct-io`** не использовать для повторных обращений к экспертам;
  он полезен для одноразовой загрузки (в текущей сборке llama-server
  такого флага нет — это решает capability detection).

Практическая матрица:

| Ситуация | mlock | mmap | Эксперты | Ожидание |
|---|---|---|---|---|
| модель + KV влезают в RAM | да | да/нет | RAM | быстро, без диска |
| не влезают в RAM, но hot-set в page cache | нет | да | CPU | терпимо, зависит от RAM |
| модель ≫ RAM | нет | да | CPU | SSD-bound; меньше квант/контекст |
| мало VRAM | нет | да | `-ot`/`n_cpu_moe` | внимание+KV на GPU |
| RAM хватает, mlock запрещён | нет | да | RAM | показать `ulimit -l` и как поднять |

## 7. Этапы

| Этап | Содержание | Статус |
|---|---|---|
| H0 | Карта «поле настройки → флаг сервера», тест на собранную команду | done |
| H1 | Проксировать все настройки в llama-server; исправить `--threads`/`--threads-http` | done |
| H2 | `SystemProbe`: CPU, RAM, swap, mlock-limit, диски, GPU | done |
| H3 | `GGUF inspector`: MoE, размеры тензоров по классам, кэш | done |
| H4 | `HardwarePlanner`: правила, предупреждения, табличные тесты | done |
| H5 | Профили и UI: кандидат, diff, применение, «почему так» | done |
| H6 | MoE-политики: `n_cpu_moe`/`cpu_moe`/`-ot`/`direct_io`, mlock-гейт | done |
| H7 | Агент-доктор: host-API, агент, подтверждение записи | done |
| H8 | Автоподбор по бенчмарку/метрикам, запись лучшего профиля | done |

### H0. Карта флагов и тест

- Инвентаризация всех полей `Settings` против `server_manager.cpp`.
- Чистый `build_server_command(settings)` (или тестируемая часть) с
  фикстурами: каждое непустое поле даёт ровно один флаг, дефолт не даёт
  ничего.
- Регрессия: `threads_http = 8` даёт `--threads-http 8` и не даёт
  `--threads 8`.

### H1. Полная трансляция

Добавить: `-t`, `-tb`, `--cpu-mask`, `--cpu-range`, `--prio`, `--poll`,
`--split-mode`, `-mg`, `-nkvo`, `--no-op-offload`, `-fa`,
`--no-warmup`, `--defrag-thold`, `-ot`, `-np`, `--slot-save-path`,
`--cont-batching`, `--threads-http`, `-dev`, `--no-mmproj-offload`.
Убрать дубли источников (оставить `[batch]`/`[gpu]`/`[cache]`).

### H2. SystemProbe

Парсеры принимают текст/данные, а не читают файлы сами, чтобы тесты
работали на фикстурах. GPU — через `--list-devices`, если доступно.

### H3. GGUF inspector

Вынести общий разбор GGUF из `ChatTemplateManager` в отдельный модуль,
чтобы шаблон чата и профиль модели читались одним кодом.

### H4. Planner

Чистые функции, без UI и файлов. Табличные тесты на сценарии из §6.

### H5. UI

Экран «Железо и профиль»: отчёт о системе, текущий профиль, предложение,
пояснения, кнопки «Перепроверить», «Применить», «Прогнать бенчмарк».

### H6. MoE

Поля в `GPUSettings`, генерация `-ot`-шаблонов, проверка `n_cpu_moe`
на поддержку бинарником, предупреждения о mlock/mmap.

### H7. Агент

Host-API + агент. Запись профиля только с подтверждением и резервной
копией. Никаких shell-команд от модели.

### H8. Автоподбор

Ограниченный перебор кандидатов, скоринг, сохранение результата.

## 8. Форматы данных

`hardware.json` в data_dir (не экспортируется):

```json
{
  "schema_version": 1,
  "probed_at": "2026-12-20T08:00:00Z",
  "cpu": {"model": "...", "physical_cores": 8, "logical_cores": 16,
          "numa_nodes": 1, "max_mhz": 5200},
  "memory": {"total_mb": 32000, "available_mb": 20000,
             "swap_total_mb": 8000, "swap_free_mb": 6000,
             "memlock_limit_kb": 64, "memlock_unlimited": false},
  "gpus": [{"backend": "CUDA0", "name": "...",
            "vram_total_mb": 8188, "vram_free_mb": 7000}],
  "disks": [{"path": "/", "free_gb": 200, "rotational": false}]
}
```

Кандидат профиля (фрагмент):

```json
{
  "gpu": {
    "n_gpu_layers": 99, "split_mode": "layer", "main_gpu": 0,
    "no_kv_offload": false, "n_cpu_moe": 8, "cpu_moe": false,
    "tensor_overrides": [{"pattern": "blk\\.\\d+\\.ffn_(up|down|gate)_exps\\.weight",
                          "buffer_type": "CPU"}],
    "mlock": true, "no_mmap": false
  },
  "batch": {"threads": 8, "threads_batch": 16, "cpu_mask": "", "priority": 0},
  "cache": {"cache_type_k": "q8_0", "cache_type_v": "q8_0"}
}
```

## 9. Тестирование

- `test_server_command` — сборка команды из фикстур, регрессия на
  `--threads-http`.
- `test_system_probe` — парсеры `/proc/cpuinfo`, `/proc/meminfo`,
  topology/sysfs, вывода `--list-devices`/`nvidia-smi`.
- `test_gguf_inspector` — синтетический GGUF с MoE-метаданными.
- `test_hardware_planner` — таблица сценариев (мало RAM, много VRAM,
  MoE влезает/не влезает, нет GPU, mlock запрещён).
- `test_profile_roundtrip` — новые поля сериализуются, машинные данные
  не попадают в экспорт.
- Интеграционный (SKIP без модели): старт сервера и проверка флагов в
  логе.

## 10. Риски и открытые вопросы

- **Дрейф флагов llama-server** → capability detection по `--help` и
  мягкая деградация.
- **GPU-проба без линковки llama.cpp** → предпочитать `--list-devices`;
  вендорные утилиты могут расходиться с бэкендами сборки.
- **Оценки памяти приблизительны** → показывать диапазон и предлагать
  измерение бенчмарком.
- **mlock может уморить другие приложения** → никогда не включать
  молча, предупреждать.
- **Агент может записать плохой профиль** → схема-валидация, backup,
  diff, подтверждение.
- **Windows/macOS** → абстракция платформы; Linux проверен, ветки
  Win32/sysctl написаны, но не собраны без соответствующего тулчейна.
- **Дубли источников настроек** → закрывать вместе с
  `docs/CONFIG_PROFILE_PLAN.md`.
- Открыто: нужен ли в перспективе in-process llama.cpp (заголовки
  `deps/include/llama.h` есть, но проект не линкуется с llama.cpp)?
  Если да, динамический кэш экспертов станет возможен в самом GUI.

## 11. Сделано и следующий шаг

H0 + H1 сделаны: `tests/core/test_server_command.cpp` (10 проверок)
фиксирует сборку команды — потоки из `[batch]`, отдельный `--threads-http`,
GPU-флаги, `-ot`, однократность дублей кэша, `mlock/mmap`. Прогон:
`ctest --test-dir build -R ServerCommand`.

H2 сделан: `include/core/system_probe.h` + `src/core/system_probe.cpp` —
CPU (физические/логические ядра, NUMA, частота), RAM/swap/`RLIMIT_MEMLOCK`,
диски (`statvfs` + SSD/HDD по sysfs), GPU (`llama-server --list-devices`,
фолбэк `nvidia-smi`), JSON-кэш в `~/.cache/llama-gui/hardware.json`.
Парсеры чистые, тест `tests/core/test_system_probe.cpp` (13 проверок)
гоняет их на фикстурах и делает дымовую пробу текущей машины.

H3 сделан: `include/core/gguf_inspector.h` + `src/core/gguf_inspector.cpp` —
общий ридер заголовка/метаданных/оглавления тензоров (массивы не
материализуются), `ModelProfile` с MoE-полями и группировкой байт по
классам (эксперты/внимание/эмбеддинги), кэш по `(path, size, mtime)`.
`ChatTemplateManager::extract_from_gguf` переведён на тот же ридер.
Тест `tests/core/test_gguf_inspector.cpp` (6 проверок) строит
синтетический GGUF и проверяет метаданные, размеры тензоров, MoE-профиль,
фолбэки без метаданных и битый файл.

H4 сделан: `include/core/hardware_planner.h` + `src/core/hardware_planner.cpp`
— чистые правила `(SystemProfile, ModelProfile, PlanOptions) →
HardwareRecommendation`: контекст и KV (f16 → q8_0 при нехватке VRAM),
KV на GPU, неэкспертные веса, эксперты (`n_cpu_moe`/`cpu_moe`),
`tensor_split` для нескольких GPU, `mlock` только при достаточной RAM и
`RLIMIT_MEMLOCK`, предупреждения о SSD/HDD/диске. Тест
`tests/core/test_hardware_planner.cpp` (12 проверок) покрывает сценарии
из §6.

H6 (backend) сделан: в `GPUSettings` добавлены `cpu_moe` и `n_cpu_moe`,
они сериализуются в JSON/INI и уходят в llama-server как `--cpu-moe` /
`--n-cpu-moe` (взаимоисключающе). `--direct-io` в текущей сборке сервера
отсутствует, его добавит capability detection. UI для этих полей — H5.

H5 сделан: `include/core/hardware_profile.h` +
`src/core/hardware_profile.cpp` собирают план (`build_hardware_plan`),
кэшируют снимок системы в `hardware.json`, строят diff «сейчас →
рекомендуется» и переносят рекомендацию в `Settings` (GPU, batch,
контекст с синхронизацией `[chat].n_ctx`, типы KV). В
`AdvancedSettingsDialog` появилась вкладка **Hardware** (группа
GPU & Hardware): проба по кнопке, загрузка кэша, отчёт о системе и
модели, таблица изменений, предупреждения/пояснения, кнопка применения.
Тест `tests/core/test_hardware_profile.cpp` (4 проверки): diff, применение,
пустой diff после применения, дымовая проба. UI проверен сборкой
`llama-gui-core`, без визуального прогона.

H7 сделан: `HardwareDoctorAgent` (`include/agents/hardware_doctor_agent.h`,
`src/agents/hardware_doctor_agent.cpp`) с действиями `probe`, `inspect`,
`plan`, `explain`, `apply`. Агент не имеет shell: только типизированные
операции с железом и настройками. `apply` требует `confirm=true`,
сохраняет backup профиля в data_dir и пишет текущий профиль.
`explain` идёт по цепочке «роль `strong` из реестра маршрутизации →
основное облачное подключение → локальный хост-колбэк LLM». Агент
зарегистрирован в `MainWindow` и получает `Settings*`; ABI плагинов не
менялся. Тест `tests/core/test_hardware_doctor_agent.cpp` (8 проверок):
метаданные, probe/plan, ошибки inspect, explain без LLM и с локальным
колбэком, запрет apply без confirm, backup и согласованное применение,
неизвестное действие.

H8 сделан: `include/core/autotuner.h` + `src/core/autotuner.cpp` —
генерация 3–5 кандидатов из плана (baseline, логические ядра, все слои на
GPU, эксперты на CPU, mlock наоборот, KV q8_0), скоринг (gen TPS
основной, prompt TPS и TTFT поправками), выбор лучшего, применение
кандидата, исполнитель `run_autotune` с внешней функцией измерения и
остановкой после N неудач подряд, JSONL-история и запись лучшего в
`ModelPerformanceManager`. Тест `tests/core/test_autotuner.cpp` (9
проверок) прогоняет всё с фейковым измерителем.

Реальный прогон тоже подключён: в Hardware-вкладке кнопка **Run
autotune** запускает `llama-bench` в фоновом потоке через
`LlamaBenchRunner`, результаты скорируются, пишутся в
`~/.cache/llama-gui/autotune_history.jsonl` и показываются таблицей;
лучший кандидат применяется в профиль. `BenchTestParams` получил
`mlock`, `cpu_moe`, `n_cpu_moe`, `no_kv_offload`, `override_tensor`, а
runner исправлен под текущий CLI llama-bench (`-fa on|off`, `-lm`
вместо `-mmp`, `-nkvo 1`, `-ncmoe`).

Capability detection сделан: `ServerCapabilities::parse_help` разбирает
`llama-server --help`, `ServerManager` не передаёт неподдерживаемые
флаги и учитывает семантику `-fa` (значение или простой флаг).

Платформенный слой `SystemProbe`: Linux-путь прежний; для macOS/Win32
добавлены ветки (sysctl / Win32) и generic POSIX-фолбэк (`sysconf`) для
остальных Unix. Linux проверен сборкой и тестами, Windows/macOS-ветки на
этой машине собрать нечем (нет mingw/clang-cl); Wine поможет только
после появления Windows-сборки.

Осталось:
- калибровка: без модели и замеров на этой машине калибровать нечего;
  история автоподбора уже пишется, по ней можно уточнять резервы;
- визуальный прогон Hardware-вкладки и автоподбора на машине с моделью;
- проверка Windows/macOS-веток на реальной ОС или через Wine после
  кросс-сборки.

### Shared VRAM у iGPU (сделано)

`GpuInfo` получил `shared_memory`, `SystemProfile::has_shared_gpu()`, а
`SystemProbe::mark_shared_memory()` помечает такие устройства: на Linux по
sysfs сравнивается отчёт `--list-devices` с выделенной VRAM
(`mem_info_vram_total`), Metal считается unified memory всегда, без sysfs
работает эвристика «VRAM сопоставима с RAM». Планировщик теперь:

- ограничивает бюджет VRAM остатком RAM (`available − reserve`), а не
  суммирует их;
- считает footprint для mlock как веса + KV целиком, потому что «VRAM» iGPU
  живёт в той же системной памяти;
- предупреждает в отчёте, что бюджеты не суммируются.

Тест `test_shared_gpu_memory_budget` фиксирует: iGPU на 8 GiB RAM с 4 GiB
«VRAM» не получает mlock, а та же машина с дискретной GPU получает.

### Первые замеры на MoE (Granite 3.1 3B A800M, Q4_K_M)

Машина из §3, `llama-bench -p 128 -n 32 -t 2 -r 1`:

| ngl | pp128 t/s | tg32 t/s |
|---|---|---|
| 0 (CPU) | 28.27 | 6.02 |
| 99 (Vulkan iGPU) | 33.53 | 11.07 |

Вывод: на shared VRAM оффлоад всё же полезен (генерация ~1.8×), хотя
память общая. Профиль модели: 32 слоя, 40 экспертов top-8, 1.88 GiB,
эксперты — 90.7% весов; это хороший пример для проверки MoE-политик.

Осталось:
- прогнать автоподбор в GUI на этой модели и сверить историю с замерами;
- визуальный прогон Hardware-вкладки;
- проверка Windows/macOS-веток на реальной ОС или через Wine после
  кросс-сборки.

### Реальный прогон автоподбора (Granite MoE)

`make_autotune_plan` + `LlamaBenchRunner` на этой машине (`ngl=32`,
`-p 128 -n 32`):

| кандидат | tg32 t/s, тихая машина | tg32 t/s, под нагрузкой |
|---|---|---|
| baseline (KV f16) | 11.44 | 9.50 |
| moe=cpu (все эксперты на CPU) | 5.34 | 3.43 |
| mlock=on | 11.47 | кандидат убран |
| kv=q8_0 | 10.75 | 9.03 |

Выводы:
- эксперты на CPU вдвое медленнее: для этой MoE их выгоднее держать в
  (shared) VRAM/iGPU, а не переносить в RAM;
- `kv=q8_0` стабильно не быстрее f16: он экономит память, а не время;
- разброс между запусками до ±15% (в фоне шла игра под Wine), поэтому
  сравнивать кандидатов можно только на тихой машине; автоподбор теперь
  делает 2 повторения по умолчанию.

По ходу реального прогона исправлено:
- `LlamaBenchRunner` терял `start_time` при разборе вывода — длительность
  считалась от эпохи (57 лет);
- `--cpu-moe` отсутствует в этой сборке llama-bench → `BenchCapabilities`
  разбирает `--help` и заменяет флаг эквивалентом `-ncmoe = число слоёв`;
- mlock-кандидат генерировался, даже когда RAM/RLIMIT_MEMLOCK не позволяют
  блокировку → теперь только при `mlock_feasible`;
- автоподбор не передавал `-fa`, хотя план рекомендовал Flash Attention.
