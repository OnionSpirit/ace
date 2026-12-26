---
id: "testing:BK3"
source_id: "BK3"
kind: "coverage"
status: "Решено"
source_status: "✅"
priority: "Не указан"
source_document: "agents/TESTING.md"
source_line: 898
---

# BK3. `backup_destroy_incomplete_fires`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.21 futures/backup.h — backup / insure / emergency (добавлен).
- **Fixture:** `backup_fixture` (добавлен).
- **Пункт:** `BK3` — `backup_destroy_incomplete_fires`.
- **Критерий:** eager promise в main (без runner): ~async() → fire через `ace::schedule` fallback.
- **Статус в архивном плане:** ✅.

## Router в арене — 2026-12-23

Первый backup резервирует задачу исполнения. Проверены отмена и уничтожение при исчерпанной арене, LIFO и асинхронные записи.

Проверки прошли в [трёх профилях](../../../agents/TESTING.md#владение-router-и-отказ-арены--2026-12-23).

## Наблюдатели и время жизни backup

При уничтожении незавершённого владельца cleanup планируется один раз, даже если локальный guard пока жив в удерживаемом фрейме.
[Проверки](../../../agents/TESTING.md#наблюдатели-и-время-жизни-backup).

## Локальный backup

Предыдущий результат относится к стеку регистрации. Теперь потеря владельца выставляет отмену. Внешний наблюдатель задерживает вызов до фактического разрушения фрейма, в том числе в другом потоке.
[Проверки в трёх сборках](../../../agents/TESTING.md#локальный-backup-и-прямой-проброс-исключений).
