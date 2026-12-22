---
id: testing:AY7
source_id: AY7
kind: coverage
status: Решено
source_status: ⬜ (удалён)
priority: Не указан
source_document: agents/TESTING.md
source_line: 601
rank: 46080
---

# AY7. `any_copy`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.10 io.h.
- **Fixture:** `io_any_fixture`.
- **Пункт:** `AY7` — `any_copy`.
- **Критерий:** Копирование запрещено (shallow-copy → double-free).
- **Статус в архивном плане:** ⬜ (удалён).

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `io_any_fixture.any_copy, io_any_fixture.any_owns_lvalue_copy, io_any_fixture.any_overaligned_lvalue, io_any_fixture.any_throwing_copy`.

## Фактическое покрытие

Сам holder остаётся move-only. До исправления is_constructible ошибочно принимал any& и const any&&, а обычные lvalue не компилировались из-за placement new ссылки. Проверены независимое владение копиями mutable и const lvalue, отказ для некопируемого lvalue, alignment 128 и очистка при исключении конструктора.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.
