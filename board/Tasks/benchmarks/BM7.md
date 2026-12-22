---
id: "benchmark:BM7"
source_id: "BM7"
kind: "benchmark"
status: "Решено"
source_status: "Реализованная benchmark-сценарий"
priority: "Не указан"
source_document: "agents/BENCHMARKS.md"
source_line: 76
---

# BM7. bm_channel_push_pull

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Сценарий:** `bm_channel_push_pull`.
- **Что измеряет:** Push/pull цикл dynamic bus, 100k сообщений..
- **Статус в архивном инвентаре:** реализованная benchmark-сценарий.

## Повтор после расширения покрытия — 2026-12-22

Baseline `56481dc`, текущие исправления B99–B107. Медиана wall time и диапазон пяти повторов; условия и команды в [общем отчёте](../../../agents/BENCHMARKS.md#повтор-после-расширения-покрытия). Все варианты завершились без ошибок.

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_channel_push_pull` | ms | 4.944 [4.418–4.991] | 4.6 [4.423–4.905] | -7.0% |
