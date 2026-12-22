---
id: testing:RN8
source_id: RN8
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 431
rank: 118784
---

# RN8. `yank_non_resumable`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.5 core/runner.h.
- **Fixture:** `runner_fixture`.
- **Пункт:** `RN8` — `yank_non_resumable`.
- **Критерий:** yank() задачи с e_detached → release_node, --_tasks_amount.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `runner_fixture.yank_non_resumable`.

## Фактическое покрытие

Проверено терминальное состояние e_canceled вместо удалённого e_detached. После cancel и yank тело не исполняется, weak_ptr подтверждает освобождение кадра, load обнуляется.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.
