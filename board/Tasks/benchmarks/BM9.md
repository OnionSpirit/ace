---
id: "benchmark:BM9"
source_id: "BM9"
kind: "benchmark"
status: "Решено"
source_status: "Реализованная benchmark-сценарий"
priority: "Не указан"
source_document: "agents/BENCHMARKS.md"
source_line: 78
---

# BM9. bm_timeout_short

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Сценарий:** `bm_timeout_short`.
- **Что измеряет:** Пропускная способность clock: 20k таймеров по 1 ms..
- **Статус в архивном инвентаре:** реализованная benchmark-сценарий.

## Повтор после расширения покрытия — 2026-12-22

Baseline `56481dc`, текущие исправления B99–B107. Медиана wall time и диапазон пяти повторов; условия и команды в [общем отчёте](../../../agents/BENCHMARKS.md#повтор-после-расширения-покрытия). Все варианты завершились без ошибок.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_timeout_short` | ms | 10.32 [10.19–10.47] | 10.4 [10.33–10.59] | +0.8% |
