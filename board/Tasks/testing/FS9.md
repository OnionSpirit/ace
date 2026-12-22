---
id: testing:FS9
source_id: FS9
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 847
rank: 100352
---

# FS9. `file_output_action`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.19 fs.h.
- **Fixture:** `fs_fixture`.
- **Пункт:** `FS9` — `file_output_action`.
- **Критерий:** output_action использует kernel_controller::writev.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `fs_fixture.file_output_action`.

## Фактическое покрытие

Управляемая очередь фиксирует один IORING_OP_WRITEV с двумя iovec для текста и перевода строки. Данные сверены до доставки CQE.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.
