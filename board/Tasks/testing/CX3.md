---
id: testing:CX3
source_id: CX3
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 772
rank: 84992
---

# CX3. `cutex_capture_suspends`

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
- **Пункт:** `CX3` — `cutex_capture_suspends`.
- **Критерий:** capture() на занятом → корутина суспендится.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `cutex_extra_fixture.fifo_channel_handoff`.

## Фактическое покрытие

До освобождения владельцем ни один из 128 ожидающих не записал результат.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.

## Router в арене — 2026-12-23

Захват без конкуренции не выделяет router. Проверены отказ арены, уничтожение до redirect, неиспользованный capture и release между попыткой захвата и постановкой в очередь.

Проверки прошли в [трёх профилях](../../../agents/TESTING.md#владение-router-и-отказ-арены--2026-12-23).

## Cutex и reattach — 2026-12-23

Проверены повторный захват до выделения router, возврат памяти до публикации ожидающего для capture и isolate и компиляция разбора cutex_control. [Проверки в трёх профилях](../../../agents/TESTING.md#cutex-и-reattach--2026-12-23).
