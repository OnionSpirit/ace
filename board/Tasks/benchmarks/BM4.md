---
id: "benchmark:BM4"
source_id: "BM4"
kind: "benchmark"
status: "Решено"
source_status: "Реализованная benchmark-сценарий"
priority: "Не указан"
source_document: "agents/BENCHMARKS.md"
source_line: 73
---

# BM4. bm_spawn_cancel

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Сценарий:** `bm_spawn_cancel`.
- **Что измеряет:** Массовый spawn и немедленный cancel..
- **Статус в архивном инвентаре:** реализованная benchmark-сценарий.

## Контроль после B87 — 2026-11-01

- `bm_spawn_cancel` median CPU: 0.006057 → 0.006451ms (+6.50%).

ABBA ×5 repeats,10 samples каждой версии, без benchmark errors. GCC16 release,
тот же host и sources; полный protocol, нагрузки, ограничения и сырые paths
в `agents/BENCHMARKS.md`, раздел «B87: стоимость выравнивания frame».

## Compact allocator — 2026-11-08

ABBA×5, GCC16 release, все samples без errors. Padded →compact CPU medians:

| Сценарий | Padded ms | Compact ms | Изменение |
|---|---:|---:|---:|
| `bm_spawn_cancel` | 0.006559 | 0.005962 | -9.10% |

Полный protocol, ограничения и paths: agents/BENCHMARKS.md, раздел B87 от08.11.

## Повтор после расширения покрытия — 2026-12-22

Baseline `56481dc`, текущие исправления B99–B107. Медиана wall time и диапазон пяти повторов; условия и команды в [общем отчёте](../../../agents/BENCHMARKS.md#повтор-после-расширения-покрытия). Все варианты завершились без ошибок.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_spawn_cancel` | ms | 0.009398 [0.009363–0.009407] | 0.00955 [0.009534–0.009573] | +1.6% |

## Финальный повтор после оптимизации — 2026-12-22

Baseline `5949f7f`, итоговая оптимизированная версия. CPU 0–7, GCC 16.2.1, release; медиана wall time и диапазон пяти повторов. Все варианты завершились без ошибок. Условия и контрольные измерения в [BENCHMARKS.md](../../../agents/BENCHMARKS.md#оптимизация-pipe-router-slot-и-io-poll--2026-12-22).

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_spawn_cancel` | ms | 0.01001 [0.009943–0.01002] | 0.009746 [0.009599–0.009897] | -2.6% |

Контрольный повтор в обратном порядке.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_spawn_cancel` | ms | 0.009453 [0.009384–0.009805] | 0.009045 [0.008971–0.009189] | -4.3% |
