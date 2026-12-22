---
id: "benchmark:BM8"
source_id: "BM8"
kind: "benchmark"
status: "Решено"
source_status: "Реализованная benchmark-сценарий"
priority: "Не указан"
source_document: "agents/BENCHMARKS.md"
source_line: 77
---

# BM8. bm_spawn_join

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Сценарий:** `bm_spawn_join`.
- **Что измеряет:** Задержка цикла spawn + join..
- **Статус в архивном инвентаре:** реализованная benchmark-сценарий.

## Контроль после B87 — 2026-11-01

- `bm_spawn_join` median CPU: 2.292198 → 2.390378ms (+4.28%).

ABBA ×5 repeats,10 samples каждой версии, без benchmark errors. GCC16 release,
тот же host и sources; полный protocol, нагрузки, ограничения и сырые paths
в `agents/BENCHMARKS.md`, раздел «B87: стоимость выравнивания frame».

## Compact allocator — 2026-11-08

ABBA×5, GCC16 release, все samples без errors. Padded →compact CPU medians:

| Сценарий | Padded ms | Compact ms | Изменение |
|---|---:|---:|---:|
| `bm_spawn_join` | 2.420347 | 2.289945 | -5.39% |

Полный protocol, ограничения и paths: agents/BENCHMARKS.md, раздел B87 от08.11.

## Повтор после расширения покрытия — 2026-12-22

Baseline `56481dc`, текущие исправления B99–B107. Медиана wall time и диапазон пяти повторов; условия и команды в [общем отчёте](../../../agents/BENCHMARKS.md#повтор-после-расширения-покрытия). Все варианты завершились без ошибок.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_spawn_join` | ms | 2.739 [2.738–2.741] | 2.723 [2.719–2.761] | -0.6% |

## Финальный повтор после оптимизации — 2026-12-22

Baseline `5949f7f`, итоговая оптимизированная версия. CPU 0–7, GCC 16.2.1, release; медиана wall time и диапазон пяти повторов. Все варианты завершились без ошибок. Условия и контрольные измерения в [BENCHMARKS.md](../../../agents/BENCHMARKS.md#оптимизация-pipe-router-slot-и-io-poll--2026-12-22).

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_spawn_join` | ms | 2.81 [2.799–2.814] | 2.877 [2.85–2.892] | +2.4% |

Контрольный повтор в обратном порядке.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_spawn_join` | ms | 2.853 [2.826–2.893] | 2.88 [2.861–2.966] | +1.0% |
