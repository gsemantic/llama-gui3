# Передача сессии: железо, MoE и профили

**Дата:** 2026-12-20
**Ветка:** `main`, последний коммит `24a77ea` (hardware: server capabilities, portable probe and autotune run)
**Состояние:** H0–H8 плана выполнены; shared VRAM у iGPU учтён в текущей
сессии (см. §3); правки этой сессии ещё не закоммичены.

---

## 1. Что сделано

План и статусы: `docs/HARDWARE_PROFILE_PLAN.md`.

| Слой | Файлы |
|---|---|
| Снимок системы | `include/core/system_probe.h`, `src/core/system_probe.cpp` |
| GGUF-инспектор и MoE-профиль | `include/core/gguf_inspector.h`, `src/core/gguf_inspector.cpp` |
| Планировщик | `include/core/hardware_planner.h`, `src/core/hardware_planner.cpp` |
| Профиль, diff/apply, JSON/отчёт | `include/core/hardware_profile.h`, `src/core/hardware_profile.cpp` |
| Автоподбор | `include/core/autotuner.h`, `src/core/autotuner.cpp` |
| Агент-доктор | `include/agents/hardware_doctor_agent.h`, `src/agents/hardware_doctor_agent.cpp` |
| UI | вкладка Hardware в `AdvancedSettingsDialog` |
| Возможности llama-server | `include/core/server_capabilities.h`, `src/core/server_capabilities.cpp` |

Тесты:

```
ctest --test-dir build --output-on-failure -j4   # 53/53
```

## 2. Незакоммиченные изменения

На момент передачи:

- `bench_types.h`, `llama_bench_runner.*`: `BenchCapabilities` по
  `llama-bench --help` и адаптация флагов (`--cpu-moe` ↔ `-ncmoe`),
  сохранение `start_time` при разборе результата;
- `hardware_planner.*`: поле `mlock_feasible` (RAM и RLIMIT позволяют mlock);
- `autotuner.cpp`: mlock-кандидат генерируется только при `mlock_feasible`;
- `advanced_settings_dialog.cpp`: `-fa` из плана и 2 повторения автоподбора;
- тесты: `test_bench_capabilities` (новый), mlock-кандидат,
  `mlock_feasible` в планировщике;
- `docs/HARDWARE_PROFILE_PLAN.md`, этот файл.

Предыдущие шаги уже закоммичены: `24a77ea` (capability detection,
платформенный слой, автоподбор, `test_server_command`) и `3c42302`
(shared VRAM у iGPU).

## 3. Машина (факты)

| | |
|---|---|
| CPU | AMD A9-9420, 2 физических ядра / 2 потока, до 3.0 ГГц |
| RAM | 7.2 GiB всего, ~4.3 GiB доступно, swap 3 GiB |
| GPU | Radeon R5 iGPU (Vulkan), ~4.2 GiB **shared** VRAM; дискретной GPU нет |
| Диск | SSD 238 GB, свободно ~160 GB |

Важно: у iGPU «VRAM» делит RAM с системой. `SystemProbe` помечает такие
устройства (`shared_memory`), и планировщик считает VRAM и RAM одним
бюджетом, а mlock решает по полному footprint модели. Дефект из прошлой
передачи закрыт (см. §6).

## 4. Какие модели гонять

### Уже есть

- `/home/alex/projects/gguf/gemma-3-1b-it-UD-Q8_K_XL.gguf` — dense 1B,
  хороший baseline «обычная модель».
- `/home/alex/projects/gguf/granite-3.1-3b-a800m-instruct-Q4_K_M.gguf` —
  MoE 3B total / 800M active, 40 экспертов top-8, 1.88 GiB, эксперты 90.7%
  весов. Именно она гонялась в замерах (§5).
- `granite-embedding-107m-multilingual-Q4_K_M.gguf` — эмбеддинги, не для
  генерации.

### MoE-модели под эту машину

Критерий: влезть в ~4 GiB RAM и не убить 2 ядра. Генерация упирается в
**активные** параметры, память — в **полные**.

1. **OLMoE-1B-7B-0924** (AllenAI, Apache 2.0) — 7B всего, 1.3B активных,
   64 эксперта top-8. Лучший баланс «настоящий MoE и влезает».
   - Квант: **Q3_K_M** (~3.5 GB) или Q4_K_M (~4.2 GB). При 4.3 GiB
     доступной RAM начинать с Q3_K_M.
   - GGUF: community-кванты, например `bartowski/OLMoE-1B-7B-0924-GGUF`
     (точное имя репозитория проверить на Hugging Face).
2. **Granite-3.1-3B-A800M-Instruct** (IBM, Apache 2.0) — 3B всего,
   800M активных. **Q4_K_M (~2 GB)**, если OLMoE окажется слишком
   медленным на двух ядрах.
   - GGUF: `ibm-granite/granite-3.1-3b-a800m-instruct` или
     community-квант (`bartowski/...`, `lmstudio-community/...`).

Пример скачивания (заменить имя репозитория на найденное):

```sh
hf download bartowski/OLMoE-1B-7B-0924-GGUF \
  --include "*Q3_K_M.gguf" \
  --local-dir /home/alex/projects/gguf
```

Почему не другие современные MoE:

| Модель | Размер | Почему нет |
|---|---|---|
| Qwen3-30B-A3B | Q4 ~17–18 GB | не влезает; SSD-стриминг на 2 ядрах бессмыслен |
| gpt-oss-20b | MXFP4 ~12 GB | не влезает в 7 GiB RAM |
| DeepSeek-V2-Lite | 16B / 2.4B активных, Q4 ~10 GB | не влезает |
| Mixtral 8x7B | Q4 ~26 GB | не влезает |
| Qwen1.5-MoE-A2.7B | 14B, Q4 ~8 GB | старая и всё равно не влезает |

## 5. Как прогнать

Короткий прямой замер (уже сделан для Granite MoE):

```sh
llama-bench -m /home/alex/projects/gguf/granite-3.1-3b-a800m-instruct-Q4_K_M.gguf \
  -p 128 -n 32 -t 2 -ngl 0,99 -r 1
```

Результат на этой машине:

| ngl | pp128 t/s | tg32 t/s |
|---|---|---|
| 0 (CPU) | 28.27 | 6.02 |
| 99 (Vulkan iGPU) | 33.53 | 11.07 |

То есть даже на shared VRAM оффлоад на iGPU даёт ~1.8× по генерации;
отсюда `prefer_gpu = true` по умолчанию осмыслен, но бюджеты памяти
обязательно считаются одним пулом.

Затем в GUI: **Settings → Advanced → GPU & Hardware → Hardware**:

1. Probe & Plan;
2. Autotune run → Run autotune (фоновый llama-bench, история в
   `~/.cache/llama-gui/autotune_history.jsonl`);
3. сравнить кандидатов по Gen TPS и применить лучший.

MoE-specific: сравнить `n_cpu_moe = 0`, `n_cpu_moe = N`, `cpu_moe = true`
(это и есть перебор «сколько экспертов на CPU»).

Реальный прогон автоподбора на Granite MoE (`ngl=32`, `-p 128 -n 32`)
подтвердил перебор и вскрыл два дефекта:

- baseline 11.44 tg32 t/s, `moe=cpu` 5.34 (эксперты на CPU вдвое
  медленнее), `kv=q8_0` 10.75 (экономит память, не время);
- повторный прогон под фоновой нагрузкой (игра под Wine) дал
  9.50 / 3.43 / 9.03 — разброс ±15%, поэтому сравнивать кандидатов можно
  только на тихой машине; автоподбор теперь делает 2 повторения;
- `--cpu-moe` в этой сборке llama-bench отсутствует, а `mlock=on`
  «побеждал» шумом при `RLIMIT_MEMLOCK` 8 MiB. Исправлено
  `BenchCapabilities` и гейтом `mlock_feasible`.

## 6. Следующие шаги

1. ~~Закоммитить текущие правки~~ — сделано (`24a77ea`, `3c42302`).
2. ~~Учесть shared VRAM у iGPU в планировщике~~ — сделано:
   `GpuInfo::shared_memory`, `SystemProfile::has_shared_gpu()`,
   `SystemProbe::mark_shared_memory()`; планировщик ограничивает VRAM
   остатком RAM и считает mlock по полному footprint.
3. Калибровка резервов: первые замеры есть (§5 и автоподбор выше).
   Запас 1536 MiB при 1.88 GiB модели + 256 MiB KV оказался достаточным;
   дальше уточнять по истории автоподбора на тихой машине.
4. Проверить Win32/macOS-ветки на реальной ОС или VM. Wine — только
   дымовой тест после кросс-сборки mingw-w64.

## 7. Команды для продолжения

```sh
cd /home/alex/projects/llama-gui
cmake --build build -j2
ctest --test-dir build --output-on-failure -j2
```
