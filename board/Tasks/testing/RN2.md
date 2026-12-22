---
id: testing:RN2
source_id: RN2
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 425
rank: 112640
---

# RN2. `reattach_different_runner`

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
- **Пункт:** `RN2` — `reattach_different_runner`.
- **Критерий:** reattach на другом раннере → push_node в _insert_pool.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `runner_fixture.reattach_foreign_front_and_back`.

## Фактическое покрытие

Другой runner в отдельном потоке возвращает принятую router задачу владельцу. Более поздняя локальная задача опережает обе внешние публикации.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.

## Cutex и reattach — 2026-12-23

Проверены 2000 уведомлений, чередование быстрого пути и блокировки, публикация до вызова wait_for_work. После перемещения runner внешний наблюдатель получил 6000 изменений epoch. [Проверки в трёх профилях](../../../agents/TESTING.md#cutex-и-reattach--2026-12-23).
