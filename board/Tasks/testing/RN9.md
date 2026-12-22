---
id: testing:RN9
source_id: RN9
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 432
rank: 119808
---

# RN9. `yank_with_router`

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
- **Пункт:** `RN9` — `yank_with_router`.
- **Критерий:** yank() задачи с router → redirect(node).
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `runner_fixture.yank_with_router`.

## Фактическое покрытие

Принимающий router получает узел через redirect, runner становится свободным. Явное возвращение узла через reattach возобновляет задачу один раз.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.

## Router в арене — 2026-12-23

Первый attach сохраняет уже установленный router. Проверена регистрация вручную запущенной задачи до повторного resume.

Проверки прошли в [трёх профилях](../../../agents/TESTING.md#владение-router-и-отказ-арены--2026-12-23).
