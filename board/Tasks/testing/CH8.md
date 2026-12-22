---
id: "testing:CH8"
source_id: "CH8"
kind: "coverage"
status: Решено
source_status: "✅"
priority: "Не указан"
source_document: "agents/TESTING.md"
source_line: 741
---

# CH8. `mpsc_channel`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.15 futures/channel.h.
- **Fixture:** `channel_extra_fixture` (расширение).
- **Пункт:** `CH8` — `mpsc_channel`.
- **Критерий:** Несколько producer-ов, один consumer.
- **Статус в архивном плане:** ✅.

## Brainstorm — утверждённый план и результат

Пользователь утвердил весь план, включая новые баги.

- [x] См. [[../issues/B61]]. Проверять настоящие operator>>, два независимых входа AND, готовую левую ветку OR, нескольких producers и двойной isolate. Покрыто compose_extra, channel_extra и cutex_extra. См. B95.
- [x] Проверка всех 487 GTests с shuffle в одном процессе прошла 10 раз под ASan+UBSan и 3 раза под TSan на хосте с io_uring.
