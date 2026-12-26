---
id: testing:SP5
source_id: SP5
kind: coverage
status: Решено
source_status: ⬜
priority: Не указан
source_document: agents/TESTING.md
source_line: 805
rank: 124928
---

# SP5. `reattach_router_redirect`

```dispatch
label: Выполнить следующую фазу
intent: take-task
tool: codex
repo: ace
prompt: "{{vault}}/{{file}}"
```

## Архивная запись

- **Раздел:** 3.17 Управление задачами.
- **Fixture:** `spawn_extra_fixture` (расширение).
- **Пункт:** `SP5` — `reattach_router_redirect`.
- **Критерий:** reattach_router::redirect обновляет _runner + reattach.
- **Статус в архивном плане:** ⬜.

## Утверждённый план и выполнение

Пользователь утвердил пакет из 108 сценариев и исправление выявленных дефектов.

- [x] Сверить архивный критерий с действующим контрактом ACE.
- [x] Проверить поведение в `spawn_extra_fixture.reattach_then_spawn_on_specific_runner`.

## Фактическое покрытие

После выполнения только исходного runner у цели load равен 1, продолжение ещё не началось. Router меняет цель, а публикацию узла выполняет runner после redirect.

## Результаты проверки

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.

## Cutex и reattach — 2026-12-23

Проверен возврат с целевого runner после простоя и быстрых переходов с обеих сторон на глубине 16. Для двух раннеров проверены маски с одним и двумя CPU. [Проверки в трёх профилях](../../../agents/TESTING.md#cutex-и-reattach--2026-12-23).

## Прямая передача reattach — 2026-12-26

Встроенный reattach_router сам публикует уже проверенный узел. Проверены единственная публикация до запуска назначения и наследование раннера дочерней задачей.
[Проверки](../../../agents/TESTING.md#наблюдатели-и-время-жизни-backup).
