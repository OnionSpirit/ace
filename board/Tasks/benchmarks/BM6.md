---
id: "benchmark:BM6"
source_id: "BM6"
kind: "benchmark"
status: "Решено"
source_status: "Реализованная benchmark-сценарий"
priority: "Не указан"
source_document: "agents/BENCHMARKS.md"
source_line: 75
---

# BM6. bm_multi_runner_cutex

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Сценарий:** `bm_multi_runner_cutex`.
- **Что измеряет:** Целостность счётчика под cutex на 4 runner-ах..
- **Статус в архивном инвентаре:** реализованная benchmark-сценарий.

## Повтор после расширения покрытия — 2026-12-22

Baseline `56481dc`, текущие исправления B99–B107. Медиана wall time и диапазон пяти повторов; условия и команды в [общем отчёте](../../../agents/BENCHMARKS.md#повтор-после-расширения-покрытия). Все варианты завершились без ошибок.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_multi_runner_cutex` | ms | 2.684 [2.641–2.882] | 2.833 [2.677–2.901] | +5.5% |
