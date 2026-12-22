---
id: testing:CN6
source_id: CN6
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 876
rank: 72704
---

# CN6. `stdin_link`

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
- **Пункт:** `CN6` — `stdin_link`.
- **Критерий:** stdin_link() возвращает валидный link.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `console_fixture.stdin_link`.

## Фактическое покрытие

Повторные обращения возвращают один валидный file_link, совпадающий с исходным input_link.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.
