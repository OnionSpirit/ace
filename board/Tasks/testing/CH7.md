---
id: testing:CH7
source_id: CH7
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 740
rank: 70656
---

# CH7. `pull_suspends`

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
- **Пункт:** `CH7` — `pull_suspends`.
- **Критерий:** pull на пустом канале → корутина суспендится.
- **Статус в архивном плане:** ⬜.

## Brainstorm — утверждённый план и результат

Пользователь утвердил весь план, включая новые баги.

- [x] См. [[../issues/N7]]. Устранить polling и массовое пробуждение при отмене. Две очереди waiter-ов, адресная отмена O(1), перепроверка готовности и удержание runner до dequeue. channel_extra проверяет гонки, отмену, reuse и отсутствие лишнего пробуждения. Цена на горячем пути отражена в BM15.
- [x] Проверка всех 487 GTests с shuffle в одном процессе прошла 10 раз под ASan+UBSan и 3 раза под TSan на хосте с io_uring.
