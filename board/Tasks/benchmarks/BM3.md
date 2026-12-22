---
id: "benchmark:BM3"
source_id: "BM3"
kind: "benchmark"
status: "Решено"
source_status: "Реализованная benchmark-сценарий"
priority: "Не указан"
source_document: "agents/BENCHMARKS.md"
source_line: 72
---

# BM3. bm_timer_parallel

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Сценарий:** `bm_timer_parallel`.
- **Что измеряет:** Масштабируемость clock: 100k таймеров на 4 runner-ах..
- **Статус в архивном инвентаре:** реализованная benchmark-сценарий.

## Повтор после расширения покрытия — 2026-12-22

Baseline `56481dc`, текущие исправления B99–B107. Медиана wall time и диапазон пяти повторов; условия и команды в [общем отчёте](../../../agents/BENCHMARKS.md#повтор-после-расширения-покрытия). Все варианты завершились без ошибок.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_timer_parallel` | ms | 572.4 [571.7–582] | 572.3 [572–783.3] | -0.0% |
