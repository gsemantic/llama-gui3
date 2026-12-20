# Передача сессии: железо, MoE и профили

**Дата:** 2026-12-20
**Ветка:** `main`, последний коммит `1ba12b2` (hardware: probe, MoE-aware planner, autotuner and doctor agent)
**Состояние:** H0–H8 плана выполнены; часть правок ещё не закоммичена.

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

- capability detection: `server_capabilities.*`, правки `server_manager.*`;
- платформенный слой `system_probe.cpp` (Linux проверен; Win32/macOS ветки не собраны);
- реальный прогон автоподбора: `bench_types.h`, `llama_bench_runner.cpp`,
  `bench_common.h`, `advanced_settings_dialog.*`;
- тест `tests/core/test_server_command.cpp`;
- `docs/HARDWARE_PROFILE_PLAN.md`.

Перед коммитом: визуально прогнать Hardware-вкладку и Run autotune.

## 3. Машина (факты)

| | |
|---|---|
| CPU | AMD A9-9420, 2 физических ядра / 2 потока, до 3.0 ГГц |
| RAM | 7.2 GiB всего, ~4.3 GiB доступно, swap 3 GiB |
| GPU | Radeon R5 iGPU (Vulkan), ~4.2 GiB **shared** VRAM; дискретной GPU нет |
| Диск | SSD 238 GB, свободно ~160 GB |

Важно: у iGPU «VRAM» делит RAM с системой. Планировщик этого пока не
знает и может одновременно рекомендовать GPU-оффлоад и `mlock`,
переоценив доступную память. Это открытый дефект.

## 4. Какие модели гонять

### Уже есть

- `/home/alex/projects/gguf/gemma-3-1b-it-UD-Q8_K_XL.gguf` — dense 1B,
  хороший baseline «обычная модель».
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

Короткий прямой замер:

```sh
llama-bench -m /home/alex/projects/gguf/OLMoE-...gguf \
  -p 128 -n 32 -t 2 -ngl 0 -r 1
```

Для iGPU можно сравнить `-ngl 0` и `-ngl 99` (Vulkan): на shared memory
выигрыш неочевиден.

Затем в GUI: **Settings → Advanced → GPU & Hardware → Hardware**:

1. Probe & Plan;
2. Autotune run → Run autotune (фоновый llama-bench, история в
   `~/.cache/llama-gui/autotune_history.jsonl`);
3. сравнить кандидатов по Gen TPS и применить лучший.

MoE-specific: сравнить `n_cpu_moe = 0`, `n_cpu_moe = N`, `cpu_moe = true`
(это и есть перебор «сколько экспертов на CPU»).

## 6. Следующие шаги

1. Закоммитить текущие правки после визуальной проверки UI.
2. Учесть shared VRAM у iGPU в планировщике (не суммировать VRAM и RAM
   как независимые бюджеты).
3. Калибровка резервов по истории автоподбора после нескольких прогонов.
4. Проверить Win32/macOS-ветки на реальной ОС или VM. Wine — только
   дымовой тест после кросс-сборки mingw-w64.

## 7. Команды для продолжения

```sh
cd /home/alex/projects/llama-gui
cmake --build build -j2
ctest --test-dir build --output-on-failure -j2
```
