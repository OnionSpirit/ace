---
id: "testing:CX6"
source_id: "CX6"
kind: "coverage"
status: Решено
source_status: "✅"
priority: "Не указан"
source_document: "agents/TESTING.md"
source_line: 775
---

# CX6. `proxy_double_isolate`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.16 futures/cutex.h.
- **Fixture:** `cutex_extra_fixture` (расширение).
- **Пункт:** `CX6` — `proxy_double_isolate`.
- **Критерий:** Повторный isolate() до release() вызывает std::logic_error.
- **Статус в архивном плане:** ✅.

## Brainstorm — утверждённый план и результат

Пользователь утвердил весь план, включая новые баги.

- [x] См. [[../issues/B61]]. Проверять настоящие operator>>, два независимых входа AND, готовую левую ветку OR, нескольких producers и двойной isolate. Покрыто compose_extra, channel_extra и cutex_extra. См. B95.
- [x] Проверка всех 487 GTests с shuffle в одном процессе прошла 10 раз под ASan+UBSan и 3 раза под TSan на хосте с io_uring.
