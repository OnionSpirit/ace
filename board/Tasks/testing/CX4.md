---
id: testing:CX4
source_id: CX4
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 773
rank: 86016
---

# CX4. `roaming_with_spawn_and_cutex`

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
- **Пункт:** `CX4` — `roaming_with_spawn_and_cutex`.
- **Критерий:** release() пробуждает ожидающего в isolate() на раннере владельца.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `cutex_extra_fixture.roaming_with_spawn_and_cutex`.

## Фактическое покрытие

Освобождение владельцем будит ожидающий isolate на его раннере. После release задача возвращается на исходный раннер.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.
