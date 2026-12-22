---
id: testing:CX9
source_id: CX9
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 778
rank: 88064
---

# CX9. `nested_isolate_restores_active_runner`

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
- **Пункт:** `CX9` — `nested_isolate_restores_active_runner`.
- **Критерий:** При конкуренции isolate() разрешает миграцию к владельцу.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `cutex_extra_fixture.roaming_with_spawn_and_cutex, cutex_extra_fixture.nested_isolate_restores_active_runner`.

## Фактическое покрытие

Действующая политика roaming разрешает перенос к владельцу при isolate и восстанавливается после release.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.

## Isolate и флаги promise

Проверены миграция, возврат на исходный раннер и восстановление roaming в обычной и вложенной корутинах. [Проверки](../../../agents/TESTING.md#isolate-и-флаги-promise).
