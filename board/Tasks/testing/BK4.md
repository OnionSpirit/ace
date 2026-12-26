---
id: "testing:BK4"
source_id: "BK4"
kind: "coverage"
status: "Решено"
source_status: "✅"
priority: "Не указан"
source_document: "agents/TESTING.md"
source_line: 899
---

# BK4. `backup_fire_scheduled_not_inline`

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
- **Пункт:** `BK4` — `backup_fire_scheduled_not_inline`.
- **Критерий:** fire НЕ инлайновый: маркер драйвера (100) до коллбека (1) в канале.
- **Статус в архивном плане:** ✅.

## Локальный backup

Синхронный callback теперь выполняется в деструкторе. Только асинхронный payload передаётся планировщику, что проверяют backup_task_payload_awaited и backup_coroutine_callback_keeps_closure_alive.
[Проверки в трёх сборках](../../../agents/TESTING.md#локальный-backup-и-прямой-проброс-исключений).
