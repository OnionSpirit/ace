---
id: testing:CH4
source_id: CH4
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 737
rank: 69632
---

# CH4. `pending_push_rvalue`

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
- **Пункт:** `CH4` — `pending_push_rvalue`.
- **Критерий:** pending_push(T&&).
- **Статус в архивном плане:** ⬜.

## Brainstorm — утверждённый план и результат

Пользователь утвердил весь план, включая новые баги.

- [x] См. [[../issues/B57]]. Удерживать payload по значению в pending_push до commit. При отказе dynamic allocation выбрасывается bad_alloc. channel_extra и base проверяют временный объект, full, повторное ожидание и отмену.
- [x] Проверка всех 487 GTests с shuffle в одном процессе прошла 10 раз под ASan+UBSan и 3 раза под TSan на хосте с io_uring.
