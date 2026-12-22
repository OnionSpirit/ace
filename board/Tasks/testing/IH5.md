---
id: "testing:IH5"
source_id: "IH5"
kind: "coverage"
status: Решено
source_status: "✅"
priority: "Не указан"
source_document: "agents/TESTING.md"
source_line: 611
---

# IH5. `hanged_command_defaults`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.10 io.h.
- **Fixture:** `io_hanged_fixture`.
- **Пункт:** `IH5` — `hanged_command_defaults`.
- **Критерий:** Captured command безопасно возвращается в pool; очистка payload этим тестом не проверяется.
- **Статус в архивном плане:** ✅.

## Brainstorm — утверждённый план и результат

Пользователь утвердил весь план, включая новые баги.

- [x] См. [[../issues/B65]]. Заменить пустые проверки на счётчики lifetime, capture байтов console, defaults и очистку команды, обязательный захват ресурсов и metadata. Проверки в io_any, io_hanged, console, context, promise_traits, queue и runner.
- [x] Проверка всех 487 GTests с shuffle в одном процессе прошла 10 раз под ASan+UBSan и 3 раза под TSan на хосте с io_uring.
