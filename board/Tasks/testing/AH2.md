---
id: testing:AH2
source_id: AH2
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 533
rank: 41984
---

# AH2. `join_handler_await_ready_done`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.9 core/async_handle.h.
- **Fixture:** `spawn_extra_fixture` (расширение spawn-тестов).
- **Пункт:** `AH2` — `join_handler_await_ready_done`.
- **Критерий:** await_ready = true когда done.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `spawn_fixture.join_handler_await_ready_done`.

## Фактическое покрытие

После завершения задачи готовы и ранее полученный, и новый обработчики join.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.
