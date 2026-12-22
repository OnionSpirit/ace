---
id: "benchmark:BM1"
source_id: "BM1"
kind: "benchmark"
status: "Решено"
source_status: "Реализованная benchmark-сценарий"
priority: "Не указан"
source_document: "agents/BENCHMARKS.md"
source_line: 70
---

# BM1. bm_cutex_race_capture

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Сценарий:** `bm_cutex_race_capture`.
- **Что измеряет:** Пропускная способность cutex capture/release, 8 runner-ов x 100k..
- **Статус в архивном инвентаре:** реализованная benchmark-сценарий.

## Повтор после расширения покрытия — 2026-12-22

Baseline `56481dc`, текущие исправления B99–B107. Медиана wall time и диапазон пяти повторов; условия и команды в [общем отчёте](../../../agents/BENCHMARKS.md#повтор-после-расширения-покрытия). Все варианты завершились без ошибок.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 527.7 [518.8–592.1] | 539.1 [525.5–558.9] | +2.2% |
