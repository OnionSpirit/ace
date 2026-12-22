---
id: testing:CN9
source_id: CN9
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 879
rank: 75776
---

# CN9. `output_link`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.20 console.h.
- **Fixture:** `console_fixture`.
- **Пункт:** `CN9` — `output_link`.
- **Критерий:** output_link() для stdout.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `console_fixture.output_link`.

## Фактическое покрытие

Два последовательных перенаправления разделяют байты print и println, установка возвращает выбранный link и сохраняет ввод.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.
