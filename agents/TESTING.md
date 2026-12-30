# ACE Framework — Testing Guide and Coverage Plan

Цель: 95-100% покрытия кодовой базы + проверка всех механик и их взаимодействий.

> **Статус:** GCC 16 coverage union от 2026-12-22 покрывает **3232/3333 =
> 96.97%** уникальных исполняемых строк `include/ace/**`. Это замер до изменения
> router_slot и перехода backup на локальный guard. В обычной конфигурации с ASan
> с поддержкой `--wrap` зарегистрированы 755 проверок ACE, в том числе 744 GTest. Остальные
> проверяют обнаружение тестов, запуск с санитайзерами, анализ бенчмарков,
> доступность LSan и контракты сборки. B29/B38/B66/B68
> regressions проходят; successful-I/O tests всё ещё требуют доступного
> `io_uring` и не становятся fallback tests.

## Требования к генерации тестов (agent instructions)

1. **Приоритет исправления проекта над тестами**: если сгенерированные тесты не проходят из-за ошибок в проекте — исправлять исходный код, а не «костылить» тесты. Тесты должны проверять корректное поведение, а не маскировать баги.

2. **Приоритет использования публичного API над "костылями"**: Необходимо использовать публичные интерфейсы объектов, а не их внутренние поля, если это возможно

3. **Обязательные комментарии**:
   - Каждый `TEST_F` / `TEST` должен предваряться комментарием, описывающим **что конкретно проверяет тест**.
   - В теле теста должны быть комментарии в формате ответа на вопрос: **«Почему я это проверяю, и почему я это проверяю именно так?»**.

4. **Актуализация документа**. После работ записать фактические результаты проверок. Обновлять инвентарь, карту фикстур и техническое описание при их изменении.

---

> Таблицы ниже сохраняют исторический инвентарь покрытия. Проверять актуальное поведение по исходникам тестов и последующим результатам проверок.

---

## Оглавление

1. [Интеграция coverage-инструментов](#интеграция-coverage)
2. [Сводка текущего покрытия](#текущее-покрытие)
3. [План по модулям](#план-по-модулям)
   - [3.1 core/tools/*](#31-coretools)
   - [3.2 core/traits/*](#32-coretraitss)
   - [3.3 core/control.h](#33-corecontrolh)
   - [3.4 core/async.h](#34-coreasynch)
   - [3.5 core/runner.h](#35-corerunnerh)
   - [3.6 core/dispatcher.h](#36-coredispatcherh)
   - [3.7 core/signal.h](#37-coresignalh)
   - [3.8 core/compose.h](#38-corecomposeh)
   - [3.9 core/async_handle.h](#39-coreasync_handleh)
   - [3.10 io.h](#310-ioh)
   - [3.11 net.h](#311-neth)
   - [3.12 services/kernelic.h](#312-serviceskernelich)
   - [3.13 services/clock.h](#313-servicesclockh)
   - [3.14 futures/timeout.h](#314-futurestimeouth)
   - [3.15 futures/channel.h](#315-futureschannelh)
   - [3.16 futures/cutex.h](#316-futurescutexh)
   - [3.17 futures/spawn|post|reattach|roaming|polling|get_runner](#317-управление-задачами)
   - [3.18 ace_entry.cpp](#318-ace_entrycpp)
   - [3.19 fs.h](#319-fsh)
   - [3.20 console.h](#320-consoleh)
   - [3.21 futures/backup.h](#321-futuresbackuph)
   - [3.22 core/arena.h (arena_fixture)](#322-corearenah-arena_fixture)
4. [Кросс-механизмы (взаимодействия)](#кросс-механизмы)
5. [Обновление meson.build и discover_tests.py](#обновление-сборки)
6. [Карта fixture-классов (итоговая)](#карта-fixture-классов)
7. [Индексация по структуре тестов](#индексация-по-структуре-тестов)

---

## Интеграция coverage

### Шаг 1: meson_options.txt ✅
```
option('coverage', type: 'boolean', value: false, description: 'Enable gcov coverage')
```

### Шаг 2: meson.build — coverage-режим ✅
В блоке `if tests_enabled` добавлено:
```python
coverage_enabled = get_option('coverage')
if coverage_enabled
    message('Coverage mode: --coverage flags added')
    compile_args += ['--coverage', '-O0', '-g']
    coverage_link_args = ['--coverage']
else
    coverage_link_args = []
endif
```

Передаётся `link_args: coverage_link_args` в `executable(...)`.

### Шаг 3: Сведение gcov JSON ✅

Coverage измеряется отдельно для каждого fixture TU, после чего gcov JSON
сводится по каноническому пути исходного файла и номеру строки. Строка считается
исполняемой, если она присутствует как executable хотя бы в одном TU, и покрытой,
если её execution count положителен хотя бы в одном TU. Такое union-сведение
обязательно для header-only шаблонов: одна template-строка может присутствовать
в нескольких fixture TU, поэтому сложение знаменателей отдельных отчётов даёт
двойной счёт.

### Шаг 4: `discover_tests.py` ✅

Реализованы две явные команды: `discover` лексически извлекает `TEST`/`TEST_F`
из split source files, а `verify` сравнивает source discovery с фактическим
`ace_tests --gtest_list_tests`. Лексер игнорирует комментарии, обычные, символьные
и raw string literals, поддерживает многострочные объявления, исключает disabled
tests, отклоняет parameterized macros и дубликаты. Семь unit tests находятся в
`tests/discover_tests_test.py`.

---

## Текущее покрытие

**Измерение (2026-12-22, после оптимизации):** GCC 16.2.1, ASan, gcov JSON, union уникальных исполняемых строк по 40 fixture TU. Множественные include и template-инстанцирования не учитываются повторно. Все 614 GTest прошли без ошибок и пропусков. Предыдущее измерение до закрытия TODO составляло 3108/3206 = 96.94%; историческое измерение от 2026-08-23 — 2262/2398 = 94.33%.

**Итог: 3232/3333 = 96.97%**

| Модуль | Покрыто / исполняемо | Покрытие |
|--------|-----------------------|----------|
| `console` | 43/43 | 100% |
| `arena` | 197/202 | 97.52% |
| `async` | 155/155 | 100% |
| `async_handle` | 73/84 | 86.90% |
| `compose` | 171/183 | 93.44% |
| `control` | 74/74 | 100% |
| `dispatcher` | 178/183 | 97.27% |
| `runner` | 288/305 | 94.43% |
| `signal` | 10/10 | 100% |
| `id_alloc` | 12/12 | 100% |
| `lifetime` | 11/11 | 100% |
| `omniptr` | 29/29 | 100% |
| `queue` | 120/122 | 98.36% |
| `future` | 9/9 | 100% |
| `promise` | 126/129 | 97.67% |
| `routing` | 79/89 | 88.76% |
| `service` | 53/54 | 98.15% |
| `fs` | 52/52 | 100% |
| `backup` | 43/44 | 97.73% |
| `channel` | 133/135 | 98.52% |
| `cutex` | 73/73 | 100% |
| `get_runner` | 5/5 | 100% |
| `polling` | 5/5 | 100% |
| `post` | 9/9 | 100% |
| `reattach` | 15/15 | 100% |
| `roaming` | 6/6 | 100% |
| `spawn` | 9/9 | 100% |
| `timeout` | 35/36 | 97.22% |
| `io` | 501/521 | 96.16% |
| `net` | 313/316 | 99.05% |
| `clock` | 192/199 | 96.48% |
| `kernelic` | 213/214 | 99.53% |

Осталась 101 непокрытая исполняемая строка. Наибольшее число — `io.h` (20), `runner.h` (17), `compose.h` (12), `async_handle.h` (11), `routing.h` (10). В числе оставшихся путей обработка ошибок/нехватки памяти, отмена отдельных роутеров и специальные ветви scheduler. Отдельная метрика branch coverage не измерялась.

B32/B33 проверяют отмену owning/direct `close_query`, move-assignment и self-move
для `io::link` и net entities. В тесте повторно используется номер закрытого FD.
B30 дополнен проверками владения
pathname/FD при создании запроса, перемещения, discard и отмены. B31
закрыт четырьмя `fs_fixture` проверками path, FD ownership и open после self-move, а также
обычного move assignment; тест open требует доступного `io_uring`.

**Как воспроизвести сбор данных:**
```bash
meson setup build-cov -Dtests=true -Dcoverage=true
ninja -C build-cov ace_tests
meson test -C build-cov
# Сгенерировать gcov JSON для каждого tests/*_fixture.cpp TU и объединить
# executable/covered line numbers по каноническим путям include/ace/**.
```

Зафиксированный до добавления AR19 coverage-прогон не является полностью
успешным: 291/292, падает только B29 regression. Coverage union включает данные всех fixture TU,
в том числе TU с этим запущенным, но упавшим тестом.

### Фактическая проверка конфигураций (зафиксировано до AR19)

| Конфигурация | Зарегистрировано | Результат |
|--------------|------------------|-----------|
| GCC + ASan, `ace_entry=false` | 292 (290 GTests + `discover_tests.unit` + `ace_tests.discovery_consistency`) | 291/292; падает только `yield_fixture.automaton_join_returns_nullopt_when_pending_yield_was_consumed` из B29 |
| GCC 16 + ASan + coverage, `ace_entry=false` | 292 | 291/292; тот же единственный B29 failure |
| GCC 16 + ASan, `ace_entry=true` | 293 (default set + `ace_entry.fallback`) | weak-entry конфигурация добавляет fallback test; полный успешный результат здесь не заявляется |
| Clang 22, weak-entry fallback target | — | Target скомпилирован; проверка `tests/check_entry_fallback.py` завершилась успешно |
| Clang 22, полный `ace_tests` | — | Target успешно собирается с Meson formatter probe; runtime subset блокирован независимым `io_uring` null-ring failure |

### Финальная проверка стабильности

Выполнен прямой GCC/ASan-прогон 289 source GTests с исключением только открытого
некорректного B29:

```text
--gtest_filter=-yield_fixture.automaton_join_returns_nullopt_when_pending_yield_was_consumed
--gtest_shuffle --gtest_random_seed=230823 --gtest_repeat=3
```

GoogleTest автоматически увеличивал seed между итерациями. Исторически один из
трёх прогонов измерял 98 ms в `timer_fixture.do_or_await_test` (B34). После
перехода clock на fresh registration timestamp и внешние `steady_clock`
assertions целевой набор из 15 timer/runner/cancellation tests прошёл 10
shuffled повторов, **150/150**, seeds 82821..82830. Это закрывает
преждевременное завершение B34.
B30/B32/B33 впоследствии проверены отдельно.
B31 закрыт отдельными fs regressions 2026-09-23.

### Regression coverage

Статусы ниже согласованы с `agents/ISSUES.md`; наличие некорректного падающего
теста не считается успешным regression coverage.

| Issue | Regression tests | Статус |
|-------|------------------|--------|
| B15 | `fs_fixture.open_rewrite_truncates_existing_file` | ✅ Реализован и проходит в GCC-прогонах |
| B16 | `yield_fixture.automaton_join_returns_nullopt_when_pending_yield_was_consumed` | ✅ Корректный ready/resume race regression возвращает `nullopt` и отменяет automaton |
| B17 | `io_entity_fixture.read_query_exact_buffer_preserves_canary_and_binary_data` | ✅ Реализован и проходит в GCC-прогонах |
| B18 | `io_entity_fixture.connection_recv_vector_uses_logical_size`, `io_entity_fixture.connection_recv_string_uses_logical_size` | ✅ Реализованы и проходят в GCC-прогонах |
| B19 | `io_entity_fixture.entity_move_assignment_releases_old_and_keeps_incoming` | ✅ Реализован и проходит в GCC-прогонах |
| B20 | `io_entity_fixture.entity_self_move_preserves_ownership` | ✅ Реализован и проходит в GCC-прогонах |
| B21 | `io_entity_fixture.entity_close_awaited_single_ownership`, `entity_close_discarded_single_ownership`, `entity_close_repeated_is_idempotent`, `direct_close_query_discard_remains_non_owning` | ✅ Реализованы и проходят в GCC-прогонах |
| B22 | `base_fixture.udp_bind_transfers_sole_ownership`; supporting coverage `base_fixture.udp_sendto_recv_loop` | ✅ Реализован и проходит в GCC-прогонах |
| B25 | `io_entity_fixture.io_query_lengths_preserve_uint_max_boundary`, `oversize_io_queries_return_eoverflow_without_submission`, `kernelic_rejects_oversize_lengths_without_submission` | ✅ Реализованы и проходят |
| B31 | `fs_fixture.file_self_move_preserves_path`, `file_self_move_preserves_descriptor_ownership`, `file_self_move_still_opens_original_path`, `file_move_assignment_transfers_path` | ✅ Path, FD и move checks; open пропускается при недоступном `io_uring` |
| B38 | `io_entity_fixture.kernelic_init_failure_reports_availability_and_rejects_ring_operations`, `io_query_returns_kernel_init_error_without_submission`, `file_output_reports_kernel_init_error_without_fallback_bytes` | ✅ Deterministic init-failure regressions проходят |
| B41 | `io_buffer_fixture.buffer_move_assign_releases_assembled_destination`, `buffer_move_assign_empty_source_releases_destination`, `buffer_self_move_assign_preserves_state` | ✅ Старое destination storage освобождается, self-move сохраняет данные и metadata |
| B66 | `tests/sanitized_test_runner_test.py`, `ace_tests.discovery_consistency`, `ace_tests.lsan_capability` | ✅ Matrix и LSan capability policy реализованы |
| B68 | `nukes_alignment_fixture.*`, `arena_fixture.nukes_node_allocator_uses_durable_arena_and_preserves_overalignment` | ✅ Three freelists preserve 1/8/16/32/64/128/256-byte node alignment and ACE config uses durable storage |
| B70 | `io_entity_fixture.file_output_reuses_completed_outcast_commands_without_payload_leaks` | ✅ Successful completion очищает payload перед `raw_release()`; full LSan clean |
| B71 | `io_entity_fixture.connection_link_read_preserves_runner_after_migration` | ✅ Status preflight сохраняет thread-local service на current runner; 20/20 host repeats |
| B76 | `base_fixture.kernelic_overflow_buffer_stress`, `context_fixture.do_runner_test` | ✅ 6000 deferred I/O completions без ghost SQE; bounded standalone runner полностью дренирует service work |
| B77 | `runner_fixture.*declined_redirect_retains_source_load`, `dispatcher_fixture.last_task_migration_completes_in_one_run`, `cutex_fixture.cutex_race` | ✅ Source load удерживается до destination publication; regular/polling migration завершается за один run |
| B54 | `io_entity_fixture.connection_link_stalled_read_keeps_runner_responsive_and_cancels`, `connection_link_read_preserves_partial_eof_and_error_results`, `connection_link_read_preserves_runner_after_migration` | ✅ 3/3 проходят на host с доступным io_uring |
| B11 | `cutex_fixture.missing_isolate_release_is_catchable_and_unlocks` | ✅ Пропущенный release после isolate даёт catchable logic_error и освобождает mutex |
| B47 | `queue_fixture.throwing_payload_rolls_back_enqueue`, `slab_allocation_failure_preserves_queue`, `slab_registration_failure_preserves_queue` | ✅ Construction/allocation/registration failures сохраняют очередь и допускают retry |
| B52 | Четыре allocation-failure tests в `io_entity_fixture`, три в `timer_fixture`, два в `clock_initialization_fixture` | ✅ Direct false / awaited -ENOMEM / outcast cleanup; timeout exception, count rollback и retry первого TLS initialization |
| B79 | `dispatcher_fixture.partial_worker_start_failure_preserves_tasks_for_retry` | ✅ Отказ второго worker не запускает задачи, retry выполняет их ровно один раз |


---

## План по модулям

**Легенда**: ✅ — тест написан и проходит, ⬜ — тест не написан

### 3.1 core/tools/*

#### `queue.h` — `queue_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| Q1 | `slab_mempool_alloc_free` | alloc() возвращает ненулевой указатель, free() возвращает в пул, повторный alloc() переиспользует | ✅ |
| Q2 | `slab_mempool_grow` | После 1024 alloc() вызывается grow(), следующие alloc() работают | ✅ |
| Q3 | `slab_mempool_destructor` | ~slab_mempool() освобождает все слабы | ✅ |
| Q4 | `queue_enqueue_dequeue` | enqueue(T&&) + dequeue() возвращает правильное значение, empty() в процессе | ✅ |
| Q5 | `queue_enqueue_const_ref` | enqueue(const T&) работает | ✅ |
| Q6 | `queue_pop` | pop() возвращает узел, unlink без destruct | ✅ |
| Q7 | `queue_remove_node` | remove_node удаляет середину очереди, prev/next корректны | ✅ |
| Q8 | `q_node_remove` | q_node::remove() вызывает owning_queue->remove_node | ✅ |
| Q9 | `queue_move_constructor` | Перемещённая очередь работает | ✅ |
| Q10 | `queue_order` | Множественный enqueue → dequeue сохраняет FIFO порядок | ✅ |
| Q11 | `throwing_payload_rolls_back_enqueue` | Throwing payload constructor возвращает node pool-у, queue остаётся usable | ✅ |
| Q12 | `slab_allocation_failure_preserves_queue` | Отказ slab allocation сохраняет empty queue; следующий enqueue успешен | ✅ |
| Q13 | `slab_registration_failure_preserves_queue` | Отказ ownership registration освобождает temporary slab и допускает retry | ✅ |
| Q14 | `queue_move_preserves_node_removal` | Удаление сохранённых head/middle/tail после move в разных порядках, повторный remove и reuse destination (B45) | ✅ |
| Q15 | `queue_repeated_move_keeps_sources_independent` | Повторные moves, removal у последнего owner, независимость новых payloads source/intermediate (B45) | ✅ |
| Q16 | `queue_move_outlives_source` | Saved node удаляется после уничтожения source; ASan regression на use-after-free (B45) | ✅ |
| Q17 | `queue_move_empty_preserves_reuse` | Пустой move остаётся noexcept; обе очереди пригодны к использованию (B45) | ✅ |
| Q18 | `queue_move_preserves_payload_lifetime_and_pool_reuse` | Payload не перемещается при queue move, разрушается ровно один раз, node возвращается в pool (B45) | ✅ |

#### `omniptr.h` — `omniptr_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| O1 | `default_construction` | omniptr по умолчанию — nullptr, operator bool = false | ✅ |
| O2 | `typed_construction` | Конструирование из T* работает, as<T>() возвращает тот же указатель | ✅ |
| O3 | `void_star_construction` | Конструирование из void* | ✅ |
| O4 | `copy_construction` | Копирование сохраняет указатель | ✅ |
| O5 | `move_construction` | Move оставляет исходный nullptr | ✅ |
| O6 | `implicit_conversion` | operator T*() неявное приведение | ✅ |
| O7 | `const_conversion` | operator const T*() const | ✅ |
| O8 | `void_star_conversion` | operator void*() и operator const void*() | ✅ |
| O9 | `arrow_operator` | operator->() даёт доступ к первому параметру | ✅ |
| O10 | `omniptr_fixture.address_of_operator` | Запись через T** меняет хранимый указатель. Проверены тип результата и адрес объекта. | ✅ |
| O11 | `reset` | reset() обнуляет указатель | ✅ |
| O12 | `equality` | operator== с другим omniptr | ✅ |
| O13 | `omniptr_fixture.wrong_type_cast` | Проверки типов исключают неразрешённый указатель при сохранении явного void* и разрешённых типов. | ✅ |

#### `id_alloc.h` — `id_alloc_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| I1 | `id_alloc_free_cycle` | alloc() → free() → alloc() возвращает тот же ID | ✅ |
| I2 | `id_alloc_unique` | Последовательные alloc() дают уникальные ID | ✅ |
| I3 | `id_alloc_fixture.id_alloc_exhaust` | Фиксированного лимита пула нет. После 4096 выдач проверены повторное использование освобождённых ID и переход к новому ID. | ✅ |
| I4 | `async_id_allocator` | Синглтон + alloc/free работает | ✅ |

#### `lifetime.h` — тесты в `omniptr_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| L1 | `lifetime_track` | track() включает логирование | ✅ |
| L2 | `lifetime_mark` | mark() возвращает переданную строку | ✅ |

---

### 3.2 core/traits/*

#### `future.h` — `future_traits_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| F1 | `is_awaitable_concept` | `static_assert` на типах: task, promise<> | ✅ |
| F2 | `is_future_concept` | `static_assert` на future-типах: timeout, capture_future | ✅ |
| F3 | `is_busy_future_concept` | `static_assert` на busy future (once_suspend) | ✅ |
| F4 | `replace_type` | Замена void на monostate, замена не-void без изменений | ✅ |
| F5 | `unique_tuple` | Удаление дубликатов из tuple | ✅ |
| F6 | `tuple_to_variant` | Конвертация tuple<int,string> → variant<int,string> | ✅ |
| F7 | `at_pack` | Извлечение по индексу из parameter pack | ✅ |
| F8 | `resume_type` | deduction возвращаемого типа из awaitable | ✅ |

#### `promise.h` — `promise_traits_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| P1 | `permanent_tag_action` | `action()` = suspend_never | ✅ |
| P2 | `differed_tag_action` | `action()` = suspend_always | ✅ |
| P3 | `automaton_tag_action` | `initial_result()` возвращает suspend_always: lazy start | ✅ |
| P4 | `return_traits_void` | return_void(), `_return_value` отсутствует | ✅ |
| P5 | `return_traits_typed` | return_value(v), `_return_value` содержит значение | ✅ |
| P6 | `await_transform_future` | timeout определяется как router-based future, не busy future | ✅ |
| P7 | `operator_new_layout` | Prefix block хранит точный immutable размер allocation | ✅ |
| P8 | `operator_new_preserves_frame_canary` | Инициализация prefix metadata не меняет байты frame | ✅ |
| P9 | `observe_preserves_named_coroutine_arguments` | `observe()` сохраняет value/reference arguments named coroutine | ✅ |
| P10 | `observe_preserves_lambda_coroutine_captures` | Lambda-coroutine с живым closure сохраняет value/reference captures | ✅ |
| P11 | `observed_lambda_coroutine_cancels_safely` | Captures сохраняются через suspend, observe и cancel | ✅ |
| P12 | `setup_trace` | Уникальность активных ID, рост новых и повторное использование освобождённых ID | ✅ |

#### `routing.h` — `router_slot_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| R1 | `router_slot_empty` | По умолчанию пуст: operator bool = false | ✅ |
| R2 | `router_slot_assign_move` | operator=(router_t&&) сохраняет router, get() != nullptr | ✅ |
| R3 | `router_slot_assign_copy` | operator=(const router_t&) копирует | ✅ |
| R4 | `router_slot_steal` | operator<< переносит из другого слота, исходный обнуляется | ✅ |
| R5 | `router_slot_release` | release() вызывает виртуальный деструктор, get() = nullptr после | ✅ |
| R6 | `router_slot_reset` | reset() возвращает владельца, уничтожение происходит при его освобождении | ✅ |
| R7 | `router_slot_release_twice` | Двойной release() — без последствий | ✅ |
| R8 | `router.size_contract` | Крупный router с выравниванием 16 байт поддерживает копирование и перемещение, выравнивание 32 байта отклоняется при компиляции. | ✅ |
| R9 | `runner_router_handle_default_cancel` | cancel() по умолчанию — no-op | ✅ |
| R10 | `redirect_not_overridden` | redirect() по умолчанию бросает logic_error | ✅ |

#### `service.h` — `service_fixture` и `signal_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| V1 | `service_fixture.first_touch_and_restart_after_routine_ping` | Первый touch в новом потоке конструирует ровно один локальный экземпляр и планирует одну задачу. Повторный touch до запуска не дублирует её. | ✅ |
| V2 | `service_fixture.first_touch_and_restart_after_routine_ping` | Роль устаревшего detach_set(true) выполняет возврат false из ping. Следующий touch создаёт новую задачу для прежнего экземпляра. | ✅ |
| V3 | `signal_fixture.signal_break_in_service` | Реальный interrupt добавляет одну приостановку между двумя вызовами ping локального сервиса. Проверены последовательные шаги yank_service. | ✅ |
| V4 | `signal_fixture.signal_in_service` | Команда terminate завершает разделяемый сервис даже при true из ping. После сброса сигнала touch запускает его повторно. | ✅ |
| V5 | `signal_fixture.service_signal_idle` | Обработчик e_idle выполняется на обоих опросах. После первого ping следующий yank_service сразу достигает второго ping без дополнительной приостановки. | ✅ |
| V6 | `service_fixture.first_touch_and_restart_after_routine_ping` | После завершения первого поколения inspect возвращает прежний экземпляр и сохраняет runner пустым до нового touch. | ✅ |
| V7 | `service_fixture.inspect_uses_distinct_thread_local_instances` | Существующий тест проверяет, что inspect локального сервиса в вызывающем и дополнительном потоках возвращает разные адреса. | ✅ |
| V8 | `service_fixture.concurrent_touch_and_respawn` | Существующий тест сверяет адреса при одновременном touch восьми потоков. За каждое из трёх поколений выполняется ровно один ping разделяемого экземпляра. | ✅ |
| V9 | `service_fixture.service_promise_ping` | Проверен концепт is_service_promise. Сервис ждёт ответы канала в promise<bool>, продолжает после true и завершает второе ожидание после false. | ✅ |
| V10 | `service_fixture.first_touch_and_restart_after_routine_ping` | Проверен концепт is_service_routine. Синхронный ping возвращает bool и завершает каждое из двух поколений после одного вызова. | ✅ |

---

### 3.3 core/control.h

#### `control_block_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| CB1 | `control_block_init` | Default refcount, frame size и lifecycle status | ✅ |
| CB2 | `unwatch_last` | Последний `untrack()` обнуляет refcount | ✅ |
| CB3 | `watch_unwatch` | `track()`/`untrack()` меняют единый refcount | ✅ |
| CB4 | `is_untracked` | Только нулевой refcount считается untracked | ✅ |
| CB5 | `get_block_from_address` | Frame address преобразуется в preceding control block | ✅ |
| CB6 | `control_block_handle_default` | Default handle idle и не terminal | ✅ |
| CB7 | `handle_cancel_no_router` | Cancel idle handle — безопасный no-op | ✅ |
| CB8 | `handle_copy` | Копия добавляет ссылку, обмен сохраняет счётчики обоих блоков | ✅ |
| CB9 | `handle_done` | Failed lifecycle считается terminal | ✅ |
| CB10 | `handle_finished` | Только `e_finished` означает успех. Без роутера чтение результата возвращает false | ✅ |
| CB11 | `handle_is_idle` | Default handle не ссылается на block | ✅ |
| CB12 | `handle_forward_null` | `forward(nullptr)` отклоняется | ✅ |
| CB13 | `handle_forward_done` | Forward без установленного router отклоняется | ✅ |
| CB14 | `handle_destroy` | Destructor handle освобождает reference | ✅ |

---

### 3.4 core/async.h

Прямой `co_await` передаёт исходное исключение в `catch` родителя через
`await_resume()`. В `base_fixture` четыре теста
`nested_{lazy,eager}_{typed,void}_exception_reaches_parent` проверяют ошибку
до и после приостановки, сохранение типа и данных исключения, продолжение
родителя после `catch` и его успешный результат. Дополнительные
`nested_exception_crosses_multiple_coroutines`,
`nested_exception_preserves_nonstandard_object` и
`nested_exception_consumption_prevents_false_result_on_reawait` покрывают
несколько уровней ожидания, `throw int` и запрет ложного успешного результата
при повторном ожидании потреблённой ошибки. Контракт observer `join()`
остаётся статусным и проверяется существующими spawn-тестами.

`context_fixture.owner_drop_cancels_before_final_release` проверяет видимый
наблюдателю terminal status при уничтожении незавершённого владельца и
отложенное разрушение локальных объектов до освобождения последней ссылки.
`automaton_routes_only_to_current_consumer` меняет родителя automaton после
завершения либо отмены первого ожидания. Тест удерживает старый frame, чтобы
ошибочная передача router прежнему родителю обнаруживалась без обращения к
уже освобождённой памяти. `yield_fixture.yield_after_nested_exception_can_resume`
проверяет возобновление после `co_yield`, которому предшествует пойманное
исключение дочерней задачи. Завершившийся awaiter не должен оставаться
источником последующих readiness checks.

#### Расширение `context_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| A1 | `automaton_no_cancel_in_dtor` | automaton-корутина: нет control_block, ~async() не вызывает cancel | ✅ |
| A2 | `observe_twice` | observe() возвращает control_block_handle, повторный observe() — тот же блок | ✅ |
| A3 | `async_track` | Один ID на живой фрейм при повторном track() и после move, разные ID у одновременно живых фреймов | ✅ |
| A4 | `async_track_dead` | track() возвращает unexpected для мёртвой корутины | ✅ |
| A5 | `async_prefetch` | prefetch() не падает | ✅ |
| A6 | `context_fixture.release_waiters` | Два ожидающих join регистрируются до завершения одной задачи. Двойной вызов release_waiters() будит каждого ровно один раз. До исправления promise_router::redirect первый не просыпался, теперь очередь сохраняет обе регистрации. | ✅ |
| A7 | `context_fixture.release_router` | Повторный release_router() уничтожает установленный router ровно один раз без cancel и снова разрешает возобновление. | ✅ |
| A8 | `context_fixture.async_destructor_with_router` | При разрушении приостановленной задачи журнал router фиксирует cancel перед единственным освобождением. | ✅ |
| A9 | `context_fixture.async_destructor_no_router` | Приостановленная задача без router и внешних наблюдателей освобождает владеющий токен в момент разрушения кадра. | ✅ |
| A10 | `context_fixture.await_ready_done` | Две проверки await_ready() уже завершённой задачи возвращают true без повторного запуска. | ✅ |
| A11 | `context_fixture.await_ready_with_router` | Две проверки await_ready() не будят задачу с активным router. После release_router() задача завершается. | ✅ |
| A12 | `context_fixture.await_ready_resumable` | Первый вызов await_ready() доводит lazy-задачу до busy-приостановки, второй завершает её. Статус проверяется через observe(). | ✅ |
| A13 | `context_fixture.await_suspend_propagates_runner`, `context_fixture.nested_roaming_preserves_parent_flags` | Вложенная корутина получает runner родителя. В обратном направлении передаётся только бит roaming, остальные флаги родителя сохраняются. | ✅ |
| A14 | `context_fixture.await_suspend_steals_router` | Освобождение router через родительскую задачу до уничтожения кадров разблокирует дочернюю. Журнал подтверждает единственного владельца. | ✅ |
| A15 | `context_fixture.await_resume_void` | Проверены тип void и сохранение статуса finished после вызова await_resume() завершённой задачи. | ✅ |
| A16 | `context_fixture.await_resume_typed` | Проверена передача исходного unique_ptr через await_resume() без копирования и смены адреса. | ✅ |
| A17 | `task_wrap_works` | task_wrap() оборачивает async<T> в task | ✅ |
| A18 | `context_fixture.get_current_pool` | До и после run() get_current_pool() возвращает nullptr, внутри задачи совпадает с пулом из runner::get(). | ✅ |
| A19 | `is_exist_false_when_done` | coroutine.done() → is_exist() = false | ✅ |
| A20 | `async_move_leaves_source_null` | После move: source._coroutine = nullptr | ✅ |

---

### 3.5 core/runner.h

Общий протокол `retain_operation()` / `resume_operation()` проверяют два
теста с произвольным router, без channel в реализации тестируемой операции.
`retained_operation_retires_on_owner_after_foreign_publication` сохраняет
router до dequeue владельцем после публикации из другого потока.
`retained_operation_cancel_after_publication_stays_on_owner` проверяет отмену
в промежутке между публикацией и dequeue, однократное освобождение router
на владельце и отсутствие пользовательского продолжения после отмены.

#### `runner_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| RN1 | `runner_fixture.reattach_local_front_and_back` | Две локальные публикации через reattach исполняются в порядке FIFO раньше уже поставленной внешней задачи. Владение узлами переходит runner. | ✅ |
| RN2 | `runner_fixture.reattach_foreign_front_and_back` | Другой runner в отдельном потоке возвращает принятую router задачу владельцу. Более поздняя локальная задача опережает обе внешние публикации. | ✅ |
| RN3 | `runner_fixture.reattach_local_front_and_back` | Локальный reattach_front запускает задачу раньше двух уже готовых локальных задач и внешней публикации. | ✅ |
| RN4 | `runner_fixture.reattach_foreign_front_and_back` | Вызов reattach_front из потока другого runner сохраняет порядок внешней FIFO и не опережает локальную очередь владельца. | ✅ |
| RN5 | `runner_fixture.reattach_idle_context` | Обе версии reattach и reattach_front отклоняют пустой указатель и узел без корутины через runtime_error. Неудачная публикация сохраняет узел у вызывающей стороны. | ✅ |
| RN6 | `runner_fixture.attach_and_attach_front_publish_each_task` | Извне `attach` и `attach_front` сохраняют FIFO. Каждый вызов добавляет единицу к `load()`, каждый завершающий `yank` снимает одну. | ✅ |
| RN7 | `runner_fixture.attach_and_attach_front_publish_each_task` | При локальной постановке два вызова `attach_front` переключают источник на локальную очередь. Маркеры выполняются в порядке 3, 2, 1, затем внешний 4. Счётчик учитывает и выполняющуюся задачу. | ✅ |
| RN8 | `runner_fixture.yank_non_resumable` | Проверено терминальное состояние e_canceled вместо удалённого e_detached. После cancel и yank тело не исполняется, weak_ptr подтверждает освобождение кадра, load обнуляется. | ✅ |
| RN9 | `runner_fixture.yank_with_router` | Принимающий router получает узел через redirect, runner становится свободным. Явное возвращение узла через reattach возобновляет задачу один раз. | ✅ |
| RN10 | `runner_fixture.yank_polling_and_yank_service` | После polling(true) и приостановки обычный yank переводит задачу в режим is_polling. Следующий шаг доступен через yank_service. | ✅ |
| RN11 | `runner_fixture.yank_polling_and_yank_service` | Два отдельных yank_service продолжают и завершают polling-задачу. Повторный вызов на пустой очереди возвращает false, load равен нулю. | ✅ |
| RN12 | `runner_fixture.reattach_local_front_and_back` | Через run() проверен выбор локального источника при двух непустых очередях. Локальные продолжения выполняются раньше внешнего маркера. | ✅ |
| RN13 | `runner_fixture.fetch_task_node_empty` | После пустого опроса внешний attach возвращает задачу в очередь вставки. При пустой локальной очереди yank извлекает и исполняет маркер, сохраняя баланс load. | ✅ |
| RN14 | `runner_fixture.fetch_task_node_empty` | fetch_task_node возвращает пустой omni_node до публикации и при двух последовательных опросах после удаления последнего узла. | ✅ |
| RN15 | `run_returns_false_when_idle` | run() когда нет задач → false | ✅ |
| RN16 | `runner_fixture.run_processes_128` | Из 129 готовых задач первый run исполняет 128, второй завершает оставшуюся, третий возвращает false. Проверен порядок всех маркеров и уточнён лимит в Doxygen runner::run(). | ✅ |
| RN17 | `load_empty` | Новый runner публикует нулевой runnable load | ✅ |
| RN18 | `load_tracks_attach_completion` | Внешний и вложенный локальный attach учитывают каждый узел до завершения. Нагрузка проходит последовательность 1, 2, 1, 0 | ✅ |
| RN19 | `empty_all_pools` | Все три пула пусты → empty() = true | ✅ |
| RN20 | `empty_with_tasks` | Есть задачи в любом пуле → empty() = false | ✅ |
| RN21 | `runner_move` | Move-конструктор переносит задачи | ✅ |
| RN22 | `attach_and_run` | attach(task) + run() выполняет задачу | ✅ (добавлен) |
| RN23 | `suspending_task_run` | Задача с таймаутом обрабатывается раннером | ✅ (добавлен) |
| RN24 | `declined_redirect_retains_source_load` | При отказе redirect сохраняется нагрузка отправителя. Роутер из деструктора не попадает в следующую итерацию | ✅ |
| RN25 | `polling_declined_redirect_retains_source_load` | Та же проверка нагрузки и замены роутера при обработке очереди polling | ✅ |
| RN26 | `wheel_delivers_on_exact_deadline_across_wraps` | Время перед дедлайном и точно на нём, скачок через несколько границ с ненулевой фазой. | ✅ |
| RN27 | `wheel_partial_slot_and_cancellation` | В одном тике в 10 мс зарегистрированы сроки в обратном порядке. Отмена после каскада действует по прежнему указателю. | ✅ |
| RN28 | `wheel_retries_same_deadline_after_budget` | 1025 узлов с единым сроком возвращаются за два опроса с тем же временем. | ✅ |
| RN29 | `wheel_router_can_detach_next_timer` | Уничтожение первого роутера снимает второй таймер из готовой партии. | ✅ |
| RN30 | `wheel_relative_preserves_registration_phase` | Относительный срок после каскада попадает в интервал между двумя измерениями момента регистрации. | ✅ |
| RN31 | `wheel_floor_preserves_negative_phase` | Округление вниз перед эпохой даёт неотрицательный остаток. | ✅ |
| RN32 | `wheel_router_can_register_during_jump` | При продвижении сразу на несколько тиков деструктор роутера регистрирует новый таймер в нужном слоте. | ✅ |
| RN33 | `external_queue_prevents_polling_backoff` | Остаток партии во внешней очереди исключает сон между раундами. | ✅ |
| RN34 | `external_task_interrupts_clock_wait` | Публикация будит раннер, даже если уведомление пришло перед входом в ppoll. | ✅ |
| RN35 | `clock_wake_survives_pending_publication` | Второй отправитель будит часы, когда первый ещё освобождает роутер. | ✅ |
| RN36 | `external_activity_epoch_observes_both_transitions` | Внешний epoch получает уведомления об активации и переходе в простой. | ✅ |
| RN37 | `wheel_cancellation_withdraws_poll_deadline` | Последняя отмена снимает подсказку о сроке сна при следующем опросе. | ✅ |
| RN38 | `wheel_mixed_phases_keep_ties_and_cancellation` | Сортировка сохраняет адрес записи для отмены и порядок равных сроков. | ✅ |
| RN39 | `wheel_mixed_phases_survive_release_limit` | Смешанные фазы, отмена и повторная выдача с тем же временем при лимите 1024. | ✅ |
| RN40 | `wheel_detach_unlinks_before_router_retirement` | Деструктор роутера может продвинуть колесо, не выдавая снимаемый узел повторно. | ✅ |
| RN41 | `wheel_expiry_accounts_before_router_retirement` | Первый деструктор видит соседний таймер, последний видит пустое колесо. Вложенное продвижение не забирает отобранные таймеры. | ✅ |
| RN42 | `wheel_delivery_shares_a_busy_round_with_external_work` | Для 0, 7, 8 и 128 выдач проверяются порядок двух FIFO, интервалы опроса, первые полные ходы и сброс ускорения в новом раунде. | ✅ |
| RN43 | `wheel_delivery_preserves_first_turn_after_external_refill` | Внешняя очередь опустела внутри короткого хода или на его границе. После повторного заполнения первая группа получает полный ход. | ✅ |
| RN44 | `wheel_delivery_restores_rotation_after_local_drain` | Если локальная очередь опустела внутри группы или на границе опроса, новая локальная задача ждёт следующего обычного переключения. | ✅ |
| RN45 | `run_yields_after_lone_deadline_poll` | При пустых очередях задач одного опроса часов хватает для завершения раунда. Явный шаг всё ещё опрашивает сервис. | ✅ |
| RN46 | `deadline_poll_preserves_ready_work` | Задача, опубликованная из сервиса с дедлайном, выполняется в том же раунде. | ✅ |
| RN47 | `external_task_interrupts_coarse_wait` | Две внешние публикации сохраняют уведомление до входа в ядро и порядок заданий. | ✅ |
| RN48 | `coarse_wait_wakes_on_publication` | Ожидание на слове futex получает пробуждение от отправителя или обнаруживает уже записанное уведомление. | ✅ |

---

### 3.6 core/dispatcher.h

`dispatcher_fixture.shutdown_discards_queued_cleanup_before_runner_destruction`
проверяет нормальное завершение процесса с незапущенной задачей на последнем
runner. При разрушении её frame локальный backup планирует cleanup task.
Dispatcher должен обработать освобождение всех очередей до разрушения
отдельных runners, чтобы публикация cleanup не обращалась к уже уничтоженной
очереди. Сценарий выполняется в дочернем процессе и включает обычные static
и thread-local destructors.

#### `dispatcher_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| D1 | `schedule_and_run` | schedule(task) → задача выполняется | ✅ |
| D2 | `dispatcher_fixture.schedule_specific_runner_and_pending_work` | При двух runners все восемь задач явно назначены одному. Проверены его load до запуска и get_runner каждой задачи при свободном втором runner. | ✅ |
| D3 | `reload_increase` | reload() с увеличением _runners_amount | ✅ |
| D4 | `reload_decrease` | reload() с уменьшением (лишние раннеры останавливаются) | ✅ |
| D5 | `dispatcher_fixture.reload_same` | Повторный reload с тем же числом runners возвращает true и сохраняет все три адреса, полученные через get_runner. | ✅ |
| D6 | `empty_after_run` | Все раннеры idle → empty() = true | ✅ |
| D7 | `dispatcher_fixture.schedule_specific_runner_and_pending_work` | empty() переходит из true в false после постановки задач на конкретный runner и возвращается к true после run(). | ✅ |
| D8 | `interrupt_signal` | interrupt() публикует конкретный `interruption_signal` и только его | ✅ |
| D9 | `terminate_signal` | terminate() публикует конкретный `termination_signal` и только его | ✅ |
| D10 | `reset_signal_drains_all_pending_signals` | смешанный набор signals дренируется полностью, повторный reset идемпотентен | ✅ |
| D11 | `balanced_selection_uses_every_runner` | равный load после reload распределяется по всем 2, 3, 4 и 7 раннерам | ✅ |
| D12 | `dispatcher_fixture.worker_round_lifecycle` | Четыре порции задач после пустых run() исполняются на одном рабочем потоке. Сохранение thread_local счётчика исключает пересоздание потока с тем же ID. Проверен наблюдаемый цикл ожидания и пробуждения без измерения времени сна. | ✅ |
| D13 | `dispatcher_fixture.dispatcher_reload_during_run` | Вместо удалённого fetch_config проверен публичный reload. После смены g_config._runners_amount с 1 на 3 и освобождения dispatcher задачи видят три разных runner. | ✅ |
| D14 | `dispatcher_fixture.multi_runner_parallelism` | Четыре задачи одновременно встречаются под condition_variable в четырёх разных потоках, включая поток вызова run(). Ограниченное ожидание выявляет последовательное исполнение. | ✅ |
| D15 | `multiple_schedule_run` | Последовательные schedule+run работают | ✅ (добавлен) |
| D16 | `balanced_selection_scales_to_sixty_four_runners` | полный tie-cycle посещает все 64 runner-а | ✅ |
| D17 | `selection_avoids_explicitly_overloaded_runner` | автоматический selector избегает runner с зарезервированной очередью | ✅ |
| D18 | `concurrent_schedule_producers_preserve_every_task` | 4 external producer-а публикуют 1000 задач без потерь | ✅ |
| D19 | `concurrent_schedule_during_run_executes_before_quiescence` | publication во время активного run видна до quiescence | ✅ |
| D20 | `reload_zero_is_transactional` | zero отклоняется без разрушения прежних runner-ов | ✅ |
| D21 | `reload_busy_is_transactional` | busy reload отклоняется и сохраняет pending work | ✅ |
| D22 | `partial_worker_start_failure_preserves_tasks_for_retry` | Отказ второго worker происходит до исполнения задач; retry завершает каждую один раз | ✅ |
| D23 | `last_task_migration_completes_in_one_run` | Последняя regular/polling task завершает 400 migrations за один run | ✅ |
| D24 | `remote_work_during_timer_waits` | Восемь последовательных ожиданий и 16 внешних публикаций завершаются однократно и без ранних срабатываний. | ✅ |
| D25 | `zero_initial_count_keeps_main_runner` | В отдельном процессе при первом обращении с нулевой настройкой `reload()` отказывает, а основной раннер выполняет задачу ровно один раз. | ✅ |
| D26 | `failed_start_allows_concurrent_retry` | В отдельном процессе после отказа конструктора из-за непредставимого размера вектора четыре отправителя одновременно повторяют инициализацию через `schedule()`. | ✅ |
| D27 | `submissions_between_runs_wait_for_next_run` | В 4096 циклах рабочий раннер не исполняет сразу поставленную после возврата задачу до следующего `run()`. Каждая задача исполняется один раз. | ✅ |

---

### 3.7 core/signal.h

#### `signal_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| S1 | `termination_signal_action` | action() → e_shutdown | ✅ |
| S2 | `interruption_signal_action` | action() → e_break | ✅ |
| S3 | `sig_pipe_push_pop` | push() → pop() возвращает тот же signal_handler | ✅ |
| S4 | `sig_pipe_empty` | Пустой pipe: pop() возвращает null | ✅ |
| S5 | `signal_fixture.signal_in_service` | terminate через общую очередь останавливает сервис после первого ping, оставляет сигнал другим слушателям и допускает повторный запуск после reset_signal. | ✅ |
| S6 | `signal_fixture.signal_break_in_service` | interrupt через общую очередь приостанавливает текущую итерацию. После reset_signal один шаг продолжает её, следующий выполняет новый ping. | ✅ |

---

### 3.8 core/compose.h

`compose_extra_fixture.nested_coroutine_failure_reaches_composition_caller`
проверяет ошибки из тела дочерней корутины для бинарных и вариативных
`and`/`or`, как до, так и после приостановки. Родитель ловит исходную ошибку,
а ожидающие siblings снимают свои регистрации. Проверка
`nested_coroutine_failure_skips_pipe_callable` требует, чтобы pipe не
вызывал следующий функтор после ошибки входной корутины.

#### `compose_extra_fixture` (расширение compose-тестов)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| C1 | `or_await_left_wins` | or: левый завершается первым → index 0 | ✅ |
| C2 | `compose_extra_fixture.or_await_right_wins` | Единственный готовый правый канал даёт индекс 1 и правильное значение при одинаковых типах операндов. | ✅ |
| C3 | `compose_extra_fixture.or_await_void_void` | Гонка двух void-операций возвращает int с индексом победителя в обоих порядках пробуждения. | ✅ |
| C4 | `compose_extra_fixture.or_await_typed_void` | Проверены тип optional<int>, заполненный результат с нулём при победе слева и nullopt при победе void справа. | ✅ |
| C5 | `compose_extra_fixture.or_await_void_typed` | Проверены тип optional<int>, nullopt при победе void слева и заполненный результат с нулём при победе справа. | ✅ |
| C6 | `compose_extra_fixture.or_await_typed_typed` | Для обеих ветвей проверены точный тип variant<int, long>, индекс и значение выигравшего канала. | ✅ |
| C7 | `and_await_both_succeed` | and: оба завершаются → результат void | ✅ |
| C8 | `compose_extra_fixture.and_await_typed_void` | Обе последовательности доставки проверяют ожидание обоих операндов и возврат только левого int. | ✅ |
| C9 | `compose_extra_fixture.and_await_void_typed` | Обе последовательности доставки проверяют ожидание обоих операндов и возврат только правого int. | ✅ |
| C10 | `compose_extra_fixture.and_await_typed_typed` | При завершении правой ветки первой проверены ожидание левой, тип tuple<int, long> и порядок значений в кортеже. | ✅ |
| C11 | `operator_pipe` | pipe: цепочка выполняется | ✅ |
| C12 | `compose_extra_fixture.operator_pipe_void` | После завершения void-отправителя вызывается ровно один раз обработчик без параметров. До открытия канала обработчик не вызывается. | ✅ |
| C13 | `compose_extra_fixture.compose_function` | Прямой вызов ace::core::compose с отложенным чтением передаёт значение вызываемому объекту и возвращает преобразованный результат. | ✅ |
| C14 | `or_await_composed_3` | or(a, b, c) — три future | ✅ (исправлен баг variant emplace в or_await::observer для typed-race) |
| C15 | `compose_extra_fixture.and_await_composed_3` | Три ветки заканчиваются в порядке 3, 1, 2. Продолжение ждёт все три и получает tuple в порядке операндов. | ✅ |
| C16 | `compose_extra_fixture.or_await_cancel_observer` | Проверены состояния обоих observer через control_block_handle на реальных ожиданиях канала. Победитель finished, проигравший done без finished и не забирает новые данные. | ✅ |
| C17 | `compose_extra_fixture.or_await_router_cancel` | Отмена внешней гонки с двумя зарегистрированными observer останавливает обоих без продолжения, после чего оба канала сохраняют новые сообщения. | ✅ |
| C18 | `or_await_two_typed` | or(T, T) — одинаковые типы: проверка что emplace вместо get работает | ✅ (фикс: или в or_ping_automaton_loop_no_value_loss) |

---

### 3.9 core/async_handle.h

#### `spawn_extra_fixture` (расширение spawn-тестов)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| AH1 | `spawn_fixture.join_handler_await_ready` | Обработчик join остаётся неготовым до первого запуска и на промежуточной приостановке задачи. | ✅ |
| AH2 | `spawn_fixture.join_handler_await_ready_done` | После завершения задачи готовы и ранее полученный, и новый обработчики join. | ✅ |
| AH3 | `spawn_fixture.join_handler_await_suspend` | Ожидающий join паркуется до запуска цели, а после её завершения возвращается на runner с результатом true. | ✅ |
| AH4 | `spawn_fixture.join_handler_await_resume` | Регрессия B4 проверяет bool-результат сохранённого обработчика после успешного co_return и отмены void-задачи. | ✅ |
| AH5 | `spawn_and_join` | spawn → done-опрос → задача завершена | ✅ |
| AH6 | `join_after_cancel` | join() на отменённой → false | ✅ |
| AH7 | `handle_done` | done() возвращает true после завершения | ✅ |
| AH8 | `spawn_fixture.handle_cancel` | Двойной cancel остановленной на канале spawn-задачи даёт false через ранее полученный join, освобождает кадр, сохраняет позднее сообщение и не запускает продолжение. | ✅ |
| AH9 | `check_valued_spawn_cancel` | join() на отменённой valued-таске → nullopt (cancel не даёт статусу стать e_finished) | ✅ |
| AH10 | `check_valued_spawn_join_value` | join() на завершённой valued-таске → возвращает правильное значение из co_return | ✅ |
| AH11 | `automaton_join_returns_nullopt_when_pending_yield_was_consumed` | Валидная ready/resume race возвращает nullopt после consumed yield и отменяет automaton (B16/B29) | ✅ |
| AH12 | `cancel_pending_ping_releases_waiter` | Отмена ожидающего ping дважды: однократное уничтожение waiter, без resume и потери следующего/terminal value (B85, `yield_fixture`) | ✅ |
| AH13 | `cancel_pending_join_releases_waiter` | Отмена ожидающего join освобождает waiter, сохраняя automaton и значения; повторная отмена безопасна (B85, `yield_fixture`) | ✅ |

---

### 3.10 io.h

#### `io_buffer_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| B1 | `buffer_expand` | expand(len) выделяет память, возвращает ненулевой указатель | ✅ |
| B2 | `buffer_expand_multiple` | Несколько expand() — корректный суммарный len() | ✅ |
| B3 | `buffer_append_format` | append(fmt, args...) добавляет форматированную строку | ✅ |
| B4 | `buffer_append_and_as_string` | append(string_view) → as<string>() | ✅ |
| B5 | `buffer_append_raw` | append(void*, void*) — копирование байтового диапазона | ✅ |
| B6 | `buffer_append_vector` | append(vector<int>) — копирование POD вектора | ✅ |
| B7 | `buffer_append_array` | append(array<int,N>) — копирование POD массива | ✅ |
| B8 | `buffer_append_span_fixed` | append(span<int,N>) — копирование POD span с фиксированным размером | ✅ |
| B9 | `buffer_prepend_format` | prepend(fmt, args...) добавляет форматированную строку в начало | ✅ |
| B10 | `buffer_prepend_string_view` | prepend(string_view) добавляет в начало | ✅ |
| B11 | `buffer_appendln` | appendln добавляет строку + \n | ✅ |
| B12 | `buffer_assemble` | assemble() → msghdr* с правильным iov_len и данными | ✅ |
| B13 | `buffer_assemble_once` | Повторный assemble() — возвращает тот же msghdr* (effect-once guard) | ✅ |
| B14 | `buffer_disassemble` | disassemble() сбрасывает msg_iov, позволяет reassemble | ✅ |
| B15 | `buffer_shape` | shape(len) обрезает хвостовой чанк до len | ✅ |
| B16 | `buffer_shape_single` | shape на единственном чанке → замена чанка меньшего размера | ✅ |
| B17 | `buffer_clone` | clone() создаёт копию с теми же данными | ✅ |
| B18 | `buffer_clear` | clear() освобождает все чанки, len() = 0 | ✅ |
| B19 | `buffer_move` | Move-конструктор переносит данные, исходный пуст | ✅ |
| B20 | `buffer_as_string` | as<string>() собирает все чанки в строку | ✅ |
| B21 | `buffer_as_bytes` | as<vector<byte>>() возвращает побайтовое представление | ✅ |
| B22 | `buffer_len` | len() возвращает суммарную длину | ✅ (через expand_multiple) |
| B23 | `buffer_formatter` | std::format("{}", buf) работает | ✅ |
| B24 | `buffer_move_assign` | Move-присваивание: данные переносятся, источник очищается | ✅ |
| B25 | `buffer_prepend_raw` | prepend(void*, void*) — prepend байтового диапазона | ✅ |
| B26 | `buffer_append_span_dynamic` | append(span<int>) — копирование POD span с dynamic_extent | ✅ |
| B27 | `buffer_expand_overflow` | `len + control_hdr_len` проверяется до allocation, buffer остаётся пустым | ✅ |
| B28 | `buffer_move_assign_releases_assembled_destination` | Непустой assembled destination освобождает chunks и iovec перед transfer | ✅ |
| B29 | `buffer_move_assign_empty_source_releases_destination` | Пустой source также освобождает прежний destination | ✅ |
| B30 | `buffer_self_move_assign_preserves_state` | Self-move сохраняет payload, assembled metadata и ownership | ✅ |

#### `IoQueryFixture` (не реализована)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| IQ1-IQ12 | Все тесты io::query | ⬜ |

#### `io_any_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| AY1 | `any_default_construction` | any по умолчанию: не падает | ✅ |
| AY2 | `any_construct_int` | any(int) — placement new + корректный deleter | ✅ |
| AY3 | `any_construct_string` | any(string) — placement new для non-trivial типа | ✅ |
| AY4 | `any_release` | release() освобождает память через deleter | ✅ |
| AY5 | `any_move` | Move-конструктор с exchange обнуляет источник | ✅ |
| AY6 | `any_destructor` | Деструктор с данными не падает | ✅ |
| AY7 | `io_any_fixture.any_copy`, `io_any_fixture.any_owns_lvalue_copy`, `io_any_fixture.any_overaligned_lvalue`, `io_any_fixture.any_throwing_copy` | Сам holder остаётся move-only. До исправления is_constructible ошибочно принимал any& и const any&&, а обычные lvalue не компилировались из-за placement new ссылки. Проверены независимое владение копиями mutable и const lvalue, отказ для некопируемого lvalue, alignment 128 и очистка при исключении конструктора. | ✅ |

#### `io_hanged_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| IH1 | `hanged_basic_fail_handler` | basic_fail_handler с отрицательным res бросает runtime_error | ✅ |
| IH2 | `hanged_fail_handler_positive` | Прямой basic_fail_handler бросает и для nonnegative result; условие вызова принадлежит command::on_result | ✅ |
| IH3 | `hanged_command_pool_exists` | command_pool thread_local доступен | ✅ |
| IH4 | `hanged_command_pool_capture` | capture() из пула возвращает команду | ✅ |
| IH5 | `hanged_command_defaults` | Defaults новой команды и очистка payload при on_result перед возвратом в pool | ✅ |

#### `io_entity_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| IE1 | `entity_default_construction` | entity по умолчанию: _fd = -1, _is_closed = true | ✅ |
| IE2 | `entity_param_construction` | entity(fd, false) сохраняет параметры | ✅ |
| IE3 | `entity_move` | Move-конструктор переносит FD, источник инвалидируется | ✅ |
| IE4 | `entity_extract` | extract() возвращает FD и инвалидирует сущность | ✅ |
| IE5 | `entity_close` | close() помечает _is_closed и возвращает close_query | ✅ |
| IE6 | `entity_is_closed` | is_closed() возвращает корректный статус | ✅ |
| IE7 | `entity_guard_no_runner` | guard с невалидным FD не падает | ✅ |
| IE8 | `guard_valid_fd_no_runner` | guard с валидным FD без раннера: schedule pending_close | ✅ |
| IE9 | `guard_already_closed` | guard с _closed=true не закрывает FD повторно | ✅ |
| IE10 | `read_query_exact_buffer_preserves_canary_and_binary_data` | Exact-size raw read не пишет NUL за буфер (B17) | ✅ |
| IE11 | `entity_move_assignment_releases_old_and_keeps_incoming` | Move assignment освобождает старый FD и принимает incoming ownership (B19) | ✅ |
| IE12 | `entity_self_move_preserves_ownership` | Self-move остаётся no-op и не теряет FD (B20) | ✅ |
| IE13 | `entity_close_awaited_single_ownership` | Awaited close передаёт query единственное ownership FD (B21) | ✅ |
| IE14 | `entity_close_discarded_single_ownership` | Discarded close query не создаёт double-close/leak (B21) | ✅ |
| IE15 | `entity_close_repeated_is_idempotent` | Повторный close является no-op (B21) | ✅ |
| IE16 | `direct_close_query_discard_remains_non_owning` | Напрямую созданный close query остаётся non-owning (B21) | ✅ |
| IE17 | `connection_recv_vector_uses_logical_size` | Vector recv ограничен logical size, а не capacity (B18) | ✅ |
| IE18 | `connection_recv_string_uses_logical_size` | String recv ограничен logical size, а не capacity (B18) | ✅ |
| IE19 | `io_query_lengths_preserve_uint_max_boundary` | Query и kernel boundary сохраняют `UINT_MAX` без narrowing (B25) | ✅ |
| IE20 | `oversize_io_queries_return_eoverflow_without_submission` | read/write/send/sendto/recv oversize возвращают `-EOVERFLOW` без SQE (B25) | ✅ |
| IE21 | `kernelic_rejects_oversize_lengths_without_submission` | Direct kernel wrappers отклоняют oversize до liburing/ring access (B25) | ✅ |
| IE22 | `kernelic_init_failure_reports_availability_and_rejects_ring_operations` | Init failure даёт status/error, безопасный submit/ping/registration/destructor (B38) | ✅ |
| IE23 | `io_query_returns_kernel_init_error_without_submission` | Awaited I/O возвращает init errno без router/SQE (B38) | ✅ |
| IE24 | `file_output_reports_kernel_init_error_without_fallback_bytes` | File output сообщает init error и не пишет fallback bytes (B38) | ✅ |
| IE25 | `file_output_reuses_completed_outcast_commands_without_payload_leaks` | Повторные file writes переиспользуют completed commands без payload leaks (B70) | ✅ |
| IE26 | `connection_link_stalled_read_keeps_runner_responsive_and_cancels` | Idle receive не блокирует timer и отменяется через query router (B54) | ✅ Host io_uring |
| IE27 | `connection_link_read_preserves_partial_eof_and_error_results` | Link receive сохраняет partial read, EOF и negative errno (B54) | ✅ Host io_uring |
| IE28 | `connection_link_read_preserves_runner_after_migration` | Completion receive возвращается к runner после двух migration steps (B54/B71) | ✅ Host io_uring; 20/20 repeats |
| IE29 | `direct_submit_returns_false_on_service_allocation_failure` | Direct submit отклонён с -ENOMEM, CQE/callback не обещан | ✅ |
| IE30 | `awaited_io_returns_enomem_on_service_allocation_failure` | Awaited query возвращает -ENOMEM без suspension | ✅ |
| IE31 | `overflow_allocation_failure_preserves_accepted_requests` | Accepted requests завершаются exact-once, rejected request не получает callback, retry успешен | ✅ |
| IE32 | `file_output_reports_allocation_failure_without_fallback_bytes` | Outcast сообщает -ENOMEM, освобождает command, не пишет fallback bytes | ✅ |

#### `IoHangedFixture`, `IoAnyFixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| IH1-IH5, AY1-AY7 | Все тесты io::hanged + io::any | ✅ |

---

### 3.11 net.h

#### `socket_echo_fixture` + сетевые тесты `base_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| N1 | `do_io_socket_echo` | TCP echo | ✅ |
| N2 | `do_io_socket_echo_zc` | TCP zero-copy echo | ✅ |
| N3 | `udp_sendto_recv_loop` | UDP send/receive loop и supporting coverage B22 | ✅ |
| N4 | `udp_bind_transfers_sole_ownership` | Bind потребляет source entity и сохраняет единственное ownership FD (B22) | ✅ |
| N5 | `tcp_sendmsg_recvmsg_echo` | TCP sendmsg/recvmsg echo | ✅ |
| N6 | B54 regressions `connection_link_*` в `io_entity_fixture` | `connection_link::read()` использует cancelable io_uring receive, cancellation и runner routing | ⚠️ Требуется доступный io_uring |

---

### 3.12 services/kernelic.h

#### `KernelicFixture` (не реализована)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| KC1-KC16 | Все тесты | ⬜ |

---

### 3.13 services/clock.h

#### Проверки через `timer_fixture`, `clock_initialization_fixture` и `runner_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| CL1 | `timeout_uses_registration_timestamp` | Блокировка до subscribe не сокращает новый timeout | ✅ |
| CL2 | `timeout_while_release_budget_is_exhausted` | Отстающий release cursor не сокращает новый timeout | ✅ |
| CL3 | `timeout_positive_submillisecond_never_completes_early` | Positive sub-ms округляется вверх | ✅ |
| CL4 | `expire_past_deadline_beats_new_relative_timeout` | Absolute deadline сохраняется до routing | ✅ |
| CL5 | `timer_queue_keeps_compact_records` | Служебные ссылки занимают до трёх указателей на таймер и до трёх указателей на слот | ✅ |
| CL6 | `timer_queue_move_preserves_cancellation` | Перенос пустой и заполненной очереди, повторное использование источника и отмена после его уничтожения | ✅ |
| CL7 | `timer_queue_returns_detached_storage_to_its_owner` | Узел удерживает исходный пул при переносе. Внешнее хранилище можно снова передать очереди после снятия | ✅ |
| RN26–RN32, RN37–RN44 | `runner_fixture` | Колесо с управляемым временем, реальными узлами задач, повторным входом и очередями раннера | ✅ |

---

### 3.14 futures/timeout.h

#### Расширение `timer_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| T1 | `timeout_zero` | timeout(0ms) → почти мгновенное завершение | ✅ |
| T2 | `timeout_negative` | Отрицательный timeout → поведение | ✅ |
| T3 | `expire_past_deadline_beats_new_relative_timeout` | Просроченный absolute expire выигрывает у нового relative timeout | ✅ |
| T4 | `do_expire_on_runner_test` | Future expire просыпается не раньше каждого deadline | ✅ |
| T5 | `timeout_cancel_before_clock` | cancel до того как clock обработал | ✅ |
| T6 | `timeout_cancel_after_clock` | cancel после того как таймер истёк | ✅ |
| T7 | `timeout_router_cancel_reattach` | cancel() возвращает ноду в runner | ✅ |
| T8 | `timeout_multiple_concurrent` | 20 одновременных таймеров → все завершаются | ✅ |
| T9 | `timeout_short` | timeout(10ms) → допустимая погрешность | ✅ (добавлен) |
| T10 | `timeout_uses_registration_timestamp` | Блокировка до регистрации не сокращает timeout | ✅ |
| T11 | `timeout_positive_submillisecond_never_completes_early` | 500 us timeout не становится immediate | ✅ |
| T12 | `timeout_while_release_budget_is_exhausted` | Новый timeout точен при backlog > release budget | ✅ |
| T13 | `service_allocation_failure_rethrows_at_await` | Ошибка запуска clock перехватывается внутри awaiting coroutine, retry успешен | ✅ |
| T14 | `timer_allocation_failure_rolls_back_count_and_allows_retry` | Relative/absolute insertion failure не оставляет timer count и позволяет retry | ✅ |
| T15 | `uncaught_registration_failure_cleans_up_task` | Uncaught registration exception приводит к failure/cleanup frame | ✅ |
| T16 | `immediate_timeouts_yield_without_starting_clock` | Нулевой и отрицательный таймеры уступают ход при принудительном отказе запуска часов. | ✅ |
| T17 | `eager_immediate_timeout_keeps_a_scheduling_turn` | При первом опросе вложенного promise сохраняется уступка после нулевого ожидания. | ✅ |
| T18 | `started_immediate_timeout_keeps_a_scheduling_turn` | Та же уступка сохраняется после ручного awake() вложенной задачи. | ✅ |
| T19 | `timeout_race_reports_each_position` | В гонке четырёх одинаковых типов каждый индекс может выиграть. Проигравшие отменяются. | ✅ |
| T20 | `cancellation_batch_rejects_clock_start_failure` | Ошибка запуска часов отклоняет серию отмены с одним ожиданием, повтор без ошибки проходит. | ✅ |
| T21 | `cancellation_batch_rejects_last_insertion_failure` | При отказе регистрации последнего из 128 таймеров серия отклоняется даже при совпадении всех счётчиков освобождения. | ✅ |

#### `clock_initialization_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| CI1 | `first_allocation_failure_rethrows_and_retries` | First-use TLS clock allocation failure доставляется в co_await; следующий timeout повторяет initialization | ✅ |
| CI2 | `partial_initialization_failure_rethrows_and_retries` | Частично созданный wheel уничтожается; последующий timeout строит полное состояние | ✅ |

---

### 3.15 futures/channel.h

#### `channel_extra_fixture` (расширение)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| CH1 | `push_pull_single` | push → pull возвращает то же значение | ✅ |
| CH2 | `push_full` | push на полный канал → false | ✅ |
| CH3 | `pending_push` | pending_push ждёт освобождения | ✅ |
| CH4 | `pending_push_rvalue` | pending_push владеет временным аргументом | ✅ |
| CH5 | `operator_left_shift` | ch << val → push | ✅ |
| CH6 | `channel_empty` | empty() на пустом/непустом | ✅ |
| CH7 | `pull_suspends` | pull на пустом канале → корутина суспендится | ✅ |
| CH8 | `mpsc_channel` | Несколько producer-ов, один consumer | ✅ |
| CH9 | `channel_mpmc` | 4 producer-а и 4 consumer-а: exact-once delivery и отсутствие stale waiters | ✅ |
| CH10 | `channel_st` | local<T,N> на одном потоке | ✅ |
| CH11 | `channel_bounded` | полный канал отклоняет push, pending_push ожидает | ✅ |
| CH12 | `channel_extra_fixture.channel_dyn` | Две серии по 8192 move-only сообщений проверяют рост динамической шины, FIFO и повторное использование после опустошения. | ✅ |
| CH13 | `channel_router_cancel` | cancel во время ожидания pull | ✅ |
| CH14 | `channel_notify` | notify пробуждает ожидающих | ✅ |
| CH15 | `channel_router_redirect` | redirect сохраняет waiter | ✅ |
| CH16 | `channel_sp_sc` | SPSC режим | ✅ |
| CH17 | `do_dynamic_channel_on_runner_test` | sender-first bidirectional delivery, FIFO progress и пустая waiter queue | ✅ |

#### `nukes_concurrency_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| NQ1 | `mpsc_multi_producer_fifo_and_exact_once` | 4P/1C, 80k значений, exact-once и per-producer FIFO | ✅ |
| NQ2 | `mpmc_multi_producer_consumer_exact_once` | 4P/4C, 80k значений без loss/duplication | ✅ |
| NQ3 | `mpmc_prefilled_fifo` | Строгий FIFO prefilled MPMC | ✅ |
| NQ4 | `mpsc_node_api_reuses_live_storage` | Внешний node ownership и восстановленный payload lifetime | ✅ |
| NQ5 | `dynamic_queue_move_transfers_ownership` | Move переносит queue/dummy/pool и оставляет source inert | ✅ |

---

### 3.16 futures/cutex.h

#### `cutex_extra_fixture` (расширение)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| CX1 | `try_lock_free` | try_lock() на свободном → true | ✅ |
| CX2 | `cutex_extra_fixture.busy_without_waiter` | Повторный try_lock на занятом control возвращает false. | ✅ |
| CX3 | `cutex_extra_fixture.fifo_channel_handoff` | До освобождения владельцем ни один из 128 ожидающих не записал результат. | ✅ |
| CX4 | `cutex_extra_fixture.roaming_with_spawn_and_cutex` | Освобождение владельцем будит ожидающий isolate на его раннере. После release задача возвращается на исходный раннер. | ✅ |
| CX5 | `proxy_double_capture` | Повторный capture() без release() → logic_error | ✅ |
| CX6 | `proxy_double_isolate` | Повторный isolate() до release() вызывает std::logic_error | ✅ |
| CX7 | `proxy_destructor_releases_capture` | Деструктор guard освобождает cutex после capture() | ✅ |
| CX8 | `cutex_extra_fixture.volatile_guard` | Один volatile guard поддерживает capture, isolate и явное освобождение после каждого захвата. | ✅ |
| CX9 | `cutex_extra_fixture.roaming_with_spawn_and_cutex`, `cutex_extra_fixture.nested_isolate_restores_active_runner` | Действующая политика roaming разрешает перенос к владельцу при isolate и восстанавливается после release. | ✅ |
| CX10 | `cutex_extra_fixture.pending_notify` | Первый опрос пустой очереди повторяется после публикации ожидающей задачи на другом раннере. | ✅ |
| CX11 | `cutex_extra_fixture.cancel_in_queue`, `cutex_extra_fixture.cancel_isolate_waiter_and_owner` | Отменённая задача не входит в критическую секцию, а следующая успешно захватывает cutex. | ✅ |
| CX12 | `cutex_extra_fixture.cancel_after_capture`, `cutex_extra_fixture.cancel_isolate_waiter_and_owner`, `cutex_extra_fixture.teardown_keeps_nested_isolate_diagnostic` | Отмена владельца, ожидающего чтения канала, уничтожает guard и позволяет следующему захвату завершиться. | ✅ |
| CX13 | `cutex_extra_fixture.fifo_channel_handoff` | Каждая из 128 задач передаёт владение через деструктор guard без явного release. | ✅ |
| CX14 | `cutex_extra_fixture.fifo_channel_handoff` | 128 последовательно зарегистрированных задач входят в критическую секцию в порядке FIFO. | ✅ |
| CX15 | `cutex_extra_fixture.busy_without_waiter` | При наличии конкуренции до регистрации узла notify возвращает false. | ✅ |
| CX16 | `cutex_extra_fixture.notify_without_runner` | После перенаправления в очередь единственный notify с внешнего потока возвращает задачу исходному раннеру. | ✅ |
| CX17 | `explicit_release_allows_reacquire` | Явный release после capture позволяет повторный захват | ✅ |
#### `cutex_fixture`: regression misuse contract

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| CX18 | `missing_isolate_release_is_catchable_and_unlocks` | Пропущенный release после isolate бросает catchable logic_error при обычном выходе и освобождает mutex | ✅ |

---

### 3.17 Управление задачами

#### `spawn_extra_fixture` (расширение)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| SP1 | `spawn_returns_handle` | co_await spawn(task) → async_handle | ✅ |
| SP2 | `spawn_extra_fixture.reattach_then_spawn_on_specific_runner` | Текущий spawn принимает только дочернюю задачу. Родитель явно переходит на выбранный runner, get_runner ребёнка подтверждает наследование цели, join завершается успешно. | ✅ |
| SP3 | `post_uses_attach_front` | post → задача в начало очереди | ✅ |
| SP4 | `spawn_extra_fixture.reattach_then_spawn_on_specific_runner` | get_runner возвращает исходный runner до reattach и целевой после возобновления на нём. | ✅ |
| SP5 | `spawn_extra_fixture.reattach_then_spawn_on_specific_runner` | После выполнения только исходного runner у цели load равен 1, продолжение ещё не началось. Встроенный роутер публикует узел в redirect. | ✅ |
| SP6 | `roaming_true` | roaming(true) → _flags.roaming = true | ✅ |
| SP7 | `roaming_false` | roaming(false) → _flags.roaming = false | ✅ |
| SP8 | `polling_true` | polling(true) → задача идёт в _service_pool | ✅ |
| SP9 | `polling_false` | polling(false) оставляет suspended task в local pool | ✅ |
| SP10 | `check_valued_spawn_command` | spawn valued-таски (async<int>), join → возвращает значение, spawner и spawnee на одном раннере | ✅ |
| SP11 | `check_valued_post_command` | post valued-тасок + and-композиция (4 таски) → правильный порядок значений, join возвращает std::optional<int> | ✅ |
| SP12 | `check_valued_spawn_cancel` | spawn valued-таски (async<int>), cancel до завершения → join возвращает std::nullopt (статус не e_finished) | ✅ |
| SP13 | `check_valued_spawn_join_value` | spawn быстрой valued-таски (co_return 42), join → возвращает std::optional<int> с правильным значением | ✅ |

### carrier — обёртка для valued-тасок в раннере

`runner::carrier(async<T>*)` (`runner.h:206`) — замена `task_wrap()` для valued-тасок. В отличие от `task_wrap` (один `co_await` с воровством router), `carrier` в цикле вызывает `inner.await_ready()`, ворует router внутренней корутины через `carrier_suspend`, и ждёт пока внутренняя корутина полностью завершится. Это позволяет обрабатывать несколько suspension point'ов.

`carrier_suspend` (`runner.h:221`) — awaitable, который при `await_suspend` переносит router внутренней корутины на promise обёртки (`operator<<`), позволяя `yank()` обработать router на correct-ноде.

---

### 3.18 ace_entry.cpp

#### `entry_fixture` (не реализована — требует отдельной сборки)

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| E1-E3 | Все тесты | ⬜ |

---

### 3.19 fs.h

#### `fs_fixture`

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| FS1 | `fs_fixture.file_open_rdonly` | Чтение возвращает исходные байты, попытка записи даёт -EBADF через outcast. | ✅ |
| FS2 | `fs_fixture.file_open_wronly` | Создание отсутствующего файла, запрет чтения с -EBADF и сохранение обеих записей при повторном открытии на добавление. | ✅ |
| FS3 | `fs_fixture.file_open_rewrite` | Новый файл доступен для чтения и записи, начальное чтение даёт EOF, после записи проверено содержимое. Усечение существующего файла отдельно проверяет FS12. | ✅ |
| FS4 | `file_open_fail` | open() несуществующего файла на чтение → error | ✅ |
| FS5 | `file_write` | write() через file_link | ✅ (в file_write_and_read) |
| FS6 | `file_writeln` | writeln() через file_link | ✅ (в file_write_and_read) |
| FS7 | `file_read` | read() через file_link | ✅ (в file_write_and_read) |
| FS8 | `fs_fixture.file_read_str` | Взамен отсутствующего read_str проверены read(std::string&) и read_buf с as<std::string>(), включая встроенный NUL, неперезаписанный хвост, EOF и две полные порции данных. | ✅ |
| FS9 | `fs_fixture.file_output_action` | Управляемая очередь фиксирует один IORING_OP_WRITEV с двумя iovec для текста и перевода строки. Данные сверены до доставки CQE. | ✅ |
| FS10 | `fs_fixture.file_input_action` | Публичный file_link::read формирует IORING_OP_READ с адресом и размером буфера и offset -1 для общей позиции, возвращает длину короткого чтения. | ✅ |
| FS11 | `file_write_and_read` | Полный цикл write → read → verify | ✅ (добавлен) |
| FS12 | `open_rewrite_truncates_existing_file` | Повторная короткая запись усекает старый хвост (B15) | ✅ |
| FS13 | `file_self_move_preserves_path` | Self-move сохраняет pathname и idle FD state (B31) | ✅ |
| FS14 | `file_self_move_preserves_descriptor_ownership` | Self-move сохраняет sole FD ownership (B31) | ✅ |
| FS15 | `file_move_assignment_transfers_path` | Обычный move assignment переносит pathname (B31) | ✅ |
| FS16 | `file_self_move_still_opens_original_path` | После self-move открывается исходный файл (B31) | ✅ при доступном `io_uring`; иначе SKIP |

---

### 3.20 console.h

#### `console_fixture`

Тесты вывода идут через **короткие алиасы** `ace::println` / `ace::print`
(свободные функции в `ace`, определены в `console.h` под `#ifdef ACE_H` —
доступны, т.к. `tests/environment.h` включает `ace/ace.h` раньше `ace/console.h`).
`ace::println("{}", 42)` ≡ `ace::console::println("{}", 42)` — покрывается тот
же код консоли. Тест `input_link` вызывает `ace::input` с подменой stdin,
проверяет чтение до EOF и восстановление исходного потока.

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| CN1 | `console_fixture.println_format` | Короткий алиас println подставляет строку и число с ведущими нулями, добавляет ровно один перевод строки. | ✅ |
| CN2 | `println_string_view` | println(string_view) через `ace::println` | ✅ |
| CN3 | `println_empty` | println() — пустая строка | ✅ |
| CN4 | `print_format` | print(fmt, args...) без newline через `ace::print` | ✅ |
| CN5 | `print_string_view` | print(string_view) | ✅ |
| CN6 | `console_fixture.stdin_link` | Повторные обращения возвращают один валидный file_link, совпадающий с исходным input_link. | ✅ |
| CN7 | `console_fixture.stdout_link` | Стандартный file_link вывода валиден, отличен от stdin и сохраняет идентичность при перенаправлении. | ✅ |
| CN8 | `console_fixture.input_link` | Проверены установка и восстановление stdin, чтение через ace::input до EOF и независимость вывода. Источник в памяти исключает зависимость от терминала. | ✅ |
| CN9 | `console_fixture.output_link` | Два последовательных перенаправления разделяют байты print и println, установка возвращает выбранный link и сохраняет ввод. | ✅ |

---

### 3.21 futures/backup.h — локальный guard отмены

#### `backup_fixture`

`auto guard = co_await ace::backup(payload)` создаёт неподвижный локальный
объект. Он заимствует control block своей корутины без observer reference.
Деструктор вызывает payload только при `e_canceled`. Отмена и уничтожение
незавершённого владельца устанавливают этот статус, а внешний наблюдатель
может отложить вызов до фактического разрушения frame. Обычный выход из scope,
успешный `co_return` и раскрутка исключения callback не запускают.
`guard.detach()` отключает срабатывание явно.

Payload хранится по конкретному типу и может владеть move-only захватами.
Поддерживаются синхронные функторы и `ace::task`, включая функтор с аргументом
`ace::promise_lifecycle`. Задача очистки планируется отдельно. Для
coroutine callback резервируется wrapper frame, который сохраняет closure до
окончания очистки. Синхронные callbacks срабатывают в порядке, обратном
созданию guards. Несколько асинхронных cleanup tasks завершаются независимо.
Исключение синхронного callback диагностируется, после чего остальные guards
продолжают разрушаться. `insure`, `emergency`, регистрационный стек и их флаги
удалены из текущего API. Критерии BK1–BK20 относились к предыдущей
реализации и доступны в истории Git.

| Тест | Проверяемое поведение |
|------|----------------------|
| `backup_cancel_fires_lifo` | Отмена eager task сохраняет locals до разрушения frame, затем вызывает два синхронных callback в порядке [2,1]. |
| `backup_destroy_incomplete_fires` | Потеря владельца незавершённой задачи устанавливает cancellation и вызывает локальную очистку. |
| `backup_normal_completion_no_fire`, `backup_scope_exit_no_fire`, `backup_discarded_result_no_fire` | Успех, обычный выход из scope и немедленное уничтожение отброшенного результата не вызывают callback. |
| `backup_rejects_nonlocal_storage` | Неподвижный guard отклоняет размещение на обычном стеке вне своего фрейма. |
| `backup_detach_suppresses_callback` | `detach()` отключает выбранный callback, сохраняя остальные. |
| `backup_receives_canceled_status` | Функтор получает точный статус `e_canceled`. |
| `backup_move_only_callback` | Локальное хранение поддерживает move-only capture без type erasure. |
| `observer_separates_backup_from_frame_destruction` | Внешний observer задерживает очистку до последнего освобождения frame. |
| `backup_final_release_on_foreign_thread` | Финальное освобождение observer из другого потока вызывает очистку ровно один раз. |
| `synchronous_backup_has_no_extra_arena_allocation` | Синхронные guards не выделяют память в arena сверх frame родителя. |
| `backup_task_payload_awaited`, `backup_detach_suppresses_task` | Задача очистки может приостановиться после планирования, а `detach()` уничтожает резерв без исполнения. |
| `backup_coroutine_callback_keeps_closure_alive`, `backup_coroutine_callback_receives_status` | Coroutine callback сохраняет move-only closure через suspension и получает cancellation status. |
| `backup_throwing_callback_preserves_remaining_guards` | Исключение одного callback не препятствует разрушению остальных guards. |
| `backup_exception_does_not_fire` | Раскрутка исключения не активирует cancellation-only guard. |
| `backup_in_automaton_cancel`, `backup_cancel_via_spawn_handle` | Отмена на `co_yield` и через spawned handle вызывает очистку при разрушении, `join()` сообщает неуспех. |
| `exhausted_arena_destruction_preserves_sync_backup`, `exhausted_arena_destruction_preserves_async_backup` | Исчерпание arena после создания guard не требует нового frame для синхронной очистки или зарезервированной cleanup task. |

---

### 3.22 core/arena.h — arena_fixture

`ace::core::arena` — единая thread-local арена для coroutine frames, I/O/iovec и
framework containers. Чанки ≤ 4096 обслуживаются `std::pmr::unsynchronized_pool_resource`,
большие — transient-malloc. `allocate_as<T>(count)` поддерживает оба пути и проверяет
переполнение. `arena_allocator<T>` подключает arena к стандартным контейнерам.
Синхронный локальный backup хранит callback в frame родителя без отдельного
выделения в arena. Coroutine callback резервирует собственную cleanup task.
Заголовок чанка хранит владельца, поэтому pooled foreign-free возвращается через
intrusive atomic MPSC stack без node allocation, а transient foreign-free
освобождается сразу с отложенной коррекцией accounting.
Лимит `_max_allocation_size` общий для всех клиентов arena.

Nukes nodes, configured by ACE through `nukes_node_allocator<T>`, instead use
the process-wide new/delete-backed `nukes_node_arena`. Nodes can be returned by
any thread and through static queue teardown, while `arena_allocator<T>` keeps
its thread-local protocol.

| # | Тест | Что проверяет | Статус |
|---|------|--------------|--------|
| AR1 | `small_alloc_served_from_pool` | малая аллокация, выравнивание, accounting и retention пула | ✅ |
| AR2 | `big_alloc_goes_to_malloc` | большая аллокация использует transient и сразу освобождается | ✅ |
| AR3 | `chunk_reuse_after_free` | повторная аллокация переиспользует pooled chunk | ✅ |
| AR4 | `pool_never_returns_to_system` | освобождённые pooled chunks удерживаются до деструктора arena | ✅ |
| AR5 | `arena_is_thread_local` | у каждого треда свой singleton arena | ✅ |
| AR6 | `cross_thread_free_returns_to_owner` | foreign pooled-free возвращается владельцу через intrusive stack | ✅ |
| AR7 | `channel_drain_cadence` | интервал проверки канала при N=2 и после снижения лимита ниже текущей занятости | ✅ |
| AR8 | `limit_zero_drains_every_alloc` | max=0 дренирует канал перед каждой аллокацией | ✅ |
| AR9 | `occupied_zero_drains_every_alloc` | occupied=0 не делит на ноль и дренирует канал | ✅ |
| AR10 | `limit_breach_fallback_malloc` | общий лимит: transient fallback или `bad_alloc` | ✅ |
| AR11 | `destructor_returns_everything` | выход треда освобождает pool/channel/transient storage | ✅ |
| AR12 | `promise_traits_uses_arena` | coroutine frame учитывается в изолированной thread-local arena независимо от порядка тестов | ✅ |
| AR13 | `foreign_transient_free_updates_owner_accounting` | foreign transient-free корректирует owner accounting | ✅ |
| AR14 | `typed_allocation_uses_arena` | typed small/large arrays используют pool/transient пути | ✅ |
| AR15 | `typed_allocation_overflow` | переполнение `count*sizeof(T)` даёт `bad_array_new_length`, размера с заголовком или выравниванием — `bad_alloc` | ✅ |
| AR16 | `arena_allocator_list_storage` | `std::list` nodes выделяются и освобождаются через arena | ✅ |
| AR17 | `iovec_uses_shared_arena` | kernel iovec API меняет статистику того же singleton | ✅ |
| AR18 | `cross_thread_iovec_release` | iovec storage безопасно возвращается owner arena с другого треда | ✅ |
| AR19 | `is_debug_matches_build_configuration` | `is_debug` соответствует наличию `NDEBUG` | ✅ |
| AR20 | `nukes_node_allocator_uses_durable_arena_and_preserves_overalignment` | Nukes node storage remains valid through teardown and preserves 256-byte alignment | ✅ |
| AR21 | `owner_storage_outlives_departed_thread` | pooled/transient chunks удерживают arena после завершения owner thread | ✅ |
| AR22 | `local_returns_reuse_lifetime_references` | При 63, 64, 65 и 129 одновременно занятых блоках локальный возврат обнуляет занятость, а после выхода владельца число системных блоков совпадает с исходным | ✅ |
| AR23 | `failed_pool_allocation_preserves_accounting` | Отказ системного выделения для PMR сохраняет счётчики памяти. Повторный запрос того же размера проходит, а после завершения потока не остаётся лишнего блока | ✅ |
| AR24 | `small_bins_keep_exact_size` | Классы 32, 48 и 64 байта независимо сохраняют последний блок, точно учитывают занятость и освобождают память при выходе потока | ✅ |
| AR25 | `small_burst_reuses_chunks_before_foreign_return` | После 129 возвратов стек выдаёт 128 блоков в обратном порядке. Другой поток освобождает их, владелец сверяет занятость и число системных блоков | ✅ |

> 📝 Замечания по реализации:
> - Счётчик операций инкрементируется только в ветке формулы утилизации (ветки
>   «max==0» и «occupied==0» счётчик не двигают) — нумерация операций не совпадает с
>   фактическим числом операций.
> - `live_system_chunks`/`pool_held_bytes` считают и служебные upstream-аллокации пула
>   libstdc++ (528B при конструировании, 192B на класс) — тесты не контрактят их точные
>   значения, только относительные дельты.
> - `extern_release` выбирается через `std::conditional_t`: debug-вариант содержит
>   атомарный `malloc_count`, release-вариант — только канал и `released_bytes`.

---

## Кросс-механизмы

Тесты взаимодействия нескольких подсистем одновременно.

> Ниже сохранён план взаимодействий. Источником истины для реализованных тестов
> служат отметки в таблице и source discovery; неотмеченные сценарии остаются
> планом, а не заявлением о покрытии.

#### `cross_mechanic_fixture`

| # | Тест | Взаимодействие | Статус |
|---|------|---------------|--------|
| X1 | `cancel_spawned_with_timeout` | spawn → timeout → cancel: проверка что cancel освобождает таймер и корутину | ✅ |
| X2 | `cancel_spawned_with_channel` | spawn → channel.pull → cancel: waiter удаляется из канала | ✅ |
| X3 | `cutex_extra_fixture.cancel_after_capture` | После отмены spawned-задачи join сообщает об отмене, а следующий владелец входит в критическую секцию. | ✅ |
| X4 | `io_submission_fixture.cancel_spawned_with_recv` | В управляемом кольце проверено, что отмена после spawn и RECV адресует ASYNC_CANCEL исходному user_data. Подтверждение и завершение операции разделены, тело не продолжается, кадр освобождён. | ✅ |
| X5 | `dispatcher_fixture.reattach_during_timeout` | Задача сначала ждёт таймер на исходном runner, переносит созданный timeout через reattach и регистрирует его на целевом runner при co_await. Проверены смена потока, место пробуждения и нижняя граница времени. Уже ожидающая таймер корутина сама вызвать reattach не может. | ✅ |
| X6 | `cutex_extra_fixture.roaming_with_spawn_and_cutex` | Проверены runner до isolate, внутри критической секции и после release, исходный roaming и результат join. | ✅ |
| X7 | `spawn_extra_fixture.polling_with_timeout` | Задача переходит в очередь сервисов, затем таймер забирает узел до истечения срока. Проверены единственная готовая задача clock, нижняя граница ожидания и возврат в polling после пробуждения. | ✅ |
| X8 | `io_submission_fixture.or_compose_with_cancel` | Внешняя отмена после регистрации обоих наблюдателей снимает таймер, отменяет конкретный RECV и освобождает задачу без продолжения. | ✅ |
| X9 | `and_compose_with_cancel` | spawn and channel → cancel → оба observer-а отменяются | ✅ |
| X10 | `compose_extra_fixture.pipe_with_channel` | Цепочка operator>> передаёт через канал отложенное значение. Следующий обработчик получает только указатель на канал и читает payload через pull(). Тест размещён рядом с другими проверками operator>>. | ✅ |
| X11 | `spawn_post_interaction` | spawn + post одновременно → порядок выполнения | ✅ |
| X12 | `channel_with_timeout` | timeout or timeout → гонка | ✅ |
| X13 | `cutex_with_timeout` | cutex.capture or timeout → гонка за мьютексом | ✅ |
| X14 | `cutex_extra_fixture.fifo_channel_handoff` | Запись в канал под cutex доставляет ровно один идентификатор за каждую передачу владения. | ✅ |
| X15 | `spawn_extra_fixture.reattach_with_cancel` | После миграции и парковки на канале задача отменяется на целевом runner. Наблюдатель видит отмену, последующая отправка не будит задачу и не теряет значение. | ✅ |
| X16 | `dispatcher_fixture.dispatcher_reload_during_run` | По действующему контракту смена числа runners во время run отклоняется. Задача продолжает работу на прежнем runner, повторный reload после завершения успешно применяет ту же конфигурацию. | ✅ |
| X17 | `multi_runner_cutex_count` | 4 раннера, 4×1000 корутин на cutex → счётчик корректен | ✅ |
| X18 | `channel_extra_fixture.bounded_pending_push_multiple_producers` | Существующий тест на четырёх раннерах с четырьмя отправителями и четырьмя получателями проверяет все 400 сообщений без потерь и повторов. | ✅ |
| X19 | `multi_runner_spawn` | spawn на разных раннерах, все завершаются | ✅ |
| X20 | `interrupt_during_timeout` | interrupt() во время timeout → корутина завершается | ✅ |
| X21 | `terminate_during_run` | terminate() во время run → все раннеры останавливаются | ✅ |
| X22 | `socket_echo_fixture.socket_echo_multi_client` | Два TCP-клиента подключаются до accept на одном loopback listener. Сервер обслуживает их в обратном порядке, каждый клиент получает свой байт. | ✅ |
| X23 | `socket_echo_fixture.socket_echo_with_cancel` | Обе ветки поочерёдно выигрывают на одном TCP-соединении. Согласно контракту or отменяется проигравший наблюдатель. После таймаута и дренирования CQE проверены повторный recv, снятие таймера и точное эхо. | ✅ |
| X24 | `fs_write_read_cycle` | write → read → verify | ✅ |
| X25 | `stress_spawn_cancel` | 100 spawn → cancel всех → нет утечек | ✅ |
| X26 | `channel_clean_after_run` | Каналы пусты после run (no waiter leak) | ✅ (добавлен) |
| X27 | `or_ping_automaton_loop_no_value_loss` | 2 automaton → or-гонка ping в цикле (8 итераций) → проверка что cancel_yield не разрушает автоматон и не теряет co_yield значения | ✅ (добавлен) |
| X29 | `kernelic_overflow_buffer_stress` | 6000 висящих read (>4096 ring) → overflow-буфер kernel_entity без ghost SQE → все завершаются | ✅ (покрывает B8/B9/B76; host repeats 10/10) |
| X30 | `reattach_nullptr_noop` | reattach(nullptr) → await_ready=true, задача не суспендится | ✅ (добавлен) |
| X31 | `base_fixture.reattach_cross_runner_migration` | Возврат памяти роутера на исходном раннере и 32 пары переходов между двумя раннерами с проверкой каждой цели | ✅ (добавлен) |
| X32 | `cancel_spawned_with_channel` (переоткрыт) | spawn → channel.pull → cancel — БЫЛ DISABLED (hang, B7); после фикса channel_router::cancel проходит стабильно | ✅ (переоткрыт) |
| X33 | `do_timer_on_runner_test` / `do_expire_on_runner_test` (переработаны) | Каждый таймер не раньше своего deadline (F6); relative test дополнительно проверяет exact-once ID и reported duration без hard upper bound (B84) | ✅ (переработаны) |

---

## Обновление сборки

### meson_options.txt ✅
Добавлены `coverage`, `test_sanitizers` и `test_leak_detection`. Последние
задают раздельные ASan, ASan+UBSan и TSan build profiles; TSan нельзя сочетать с
другими sanitizers.

### meson.build ✅
В блоке `if tests_enabled` добавлены coverage-флаги, передача `link_args` в
`executable(...)`, ACE test suite и единый sanitizer launcher. Fallback
Google Benchmark dependency получает `tests=disabled`, поэтому его tests не
попадают в `--suite ace` inventory.

### discover_tests.py
Реализован lexer-based source discovery с командами `discover` и `verify`.
`discover` выдаёт полные GTest names из всех переданных split fixture sources,
не принимая упоминания макросов в comments/literals за тесты. `verify` запускает
`ace_tests --gtest_list_tests` и завершает проверку ошибкой при missing или
unexpected names. Дубликаты, malformed declarations и parameterized macros
отклоняются. Семь unit tests проверяют comments/literals, multiline `TEST` и
`TEST_F`, дубликаты, disabled tests, parameterized macros, runtime mismatch и
парсинг disabled runtime names.

---

## Карта fixture-классов (итоговая)

Источник истины — `python3 discover_tests.py discover tests/*_fixture.cpp`.
Каждая строка ниже соответствует одному split source file; counts включают только
активные `TEST`/`TEST_F`, которые source discovery передаёт Meson.

| Fixture source | Fixture | GTests |
|----------------|---------|-------:|
| `tests/arena_fixture.cpp` | `arena_fixture` | 34 |
| `tests/backup_fixture.cpp` | `backup_fixture` | 22 |
| `tests/base_fixture.cpp` | `base_fixture` | 26 |
| `tests/channel_extra_fixture.cpp` | `channel_extra_fixture` | 30 |
| `tests/channel_fixture.cpp` | `channel_fixture` | 5 |
| `tests/clock_initialization_fixture.cpp` | `clock_initialization_fixture` | 2 |
| `tests/compose_extra_fixture.cpp` | `compose_extra_fixture` | 29 |
| `tests/console_fixture.cpp` | `console_fixture` | 9 |
| `tests/context_fixture.cpp` | `context_fixture` | 38 |
| `tests/control_block_fixture.cpp` | `control_block_fixture` | 14 |
| `tests/cross_mechanic_fixture.cpp` | `cross_mechanic_fixture` | 15 |
| `tests/cutex_extra_fixture.cpp` | `cutex_extra_fixture` | 23 |
| `tests/cutex_fixture.cpp` | `cutex_fixture` | 5 |
| `tests/dispatcher_fixture.cpp` | `dispatcher_fixture` | 31 |
| `tests/fs_fixture.cpp` | `fs_fixture` | 20 |
| `tests/future_traits_fixture.cpp` | `future_traits_fixture` | 8 |
| `tests/get_runner_fixture.cpp` | `get_runner_fixture` | 1 |
| `tests/id_alloc_fixture.cpp` | `id_alloc_fixture` | 4 |
| `tests/io_any_fixture.cpp` | `io_any_fixture` | 8 |
| `tests/io_buffer_fixture.cpp` | `io_buffer_fixture` | 41 |
| `tests/io_entity_fixture.cpp` | `io_entity_fixture` | 51 |
| `tests/frame_alignment_fixture.cpp` | `frame_alignment_fixture` | 7 |
| `tests/io_submission_fixture.cpp` | `io_submission_fixture` | 29 |
| `tests/kernel_storage_fixture.cpp` | `kernel_storage_fixture` | 15 |
| `tests/io_hanged_fixture.cpp` | `io_hanged_fixture` | 5 |
| `tests/omniptr_fixture.cpp` | `omniptr_fixture` | 14 |
| `tests/promise_traits_fixture.cpp` | `promise_traits_fixture` | 16 |
| `tests/queue_fixture.cpp` | `queue_fixture` | 25 |
| `tests/router_slot_fixture.cpp` | `router_slot_fixture` | 21 |
| `tests/runner_fixture.cpp` | `runner_fixture` | 64 |
| `tests/service_fixture.cpp` | `service_fixture` | 10 |
| `tests/signal_fixture.cpp` | `signal_fixture` | 7 |
| `tests/socket_echo_fixture.cpp` | `socket_echo_fixture` | 14 |
| `tests/spawn_extra_fixture.cpp` | `spawn_extra_fixture` | 13 |
| `tests/spawn_fixture.cpp` | `spawn_fixture` | 15 |
| `tests/timer_fixture.cpp` | `timer_fixture` | 39 |
| `tests/workload_fixture.cpp` | `workload_fixture` | 4 |
| `tests/yield_fixture.cpp` | `yield_fixture` | 11 |
| `tests/nukes_alignment_fixture.cpp` | `nukes_alignment_fixture` | 6 |
| `tests/nukes_concurrency_fixture.cpp` | `nukes_concurrency_fixture` | 11 |
| `tests/testing_toolkit_fixture.cpp` | `testing_toolkit_fixture` | 2 |
| **Итого: 41 файл** | | **744** |

Порядок выдачи памяти после смешанной нагрузки проверяется без порога
по времени. В `runner_fixture.wheel_mixed_expiry_restores_batch_locality`
2048 задач завершаются группами по 16 разным срокам. Следующая партия
должна получить те же адреса узлов задач и таймеров в исходном порядке.
После снятия всех регистраций проверяются однократная доставка и порядок.
Скорость этой операции измеряет `bm_pair_timer_churn`.

Остальные проверки пула задач покрывают выход потока и уничтожение
первого раннера до завершения миграции, повторную постановку из деструктора,
отказ выделения страницы и повторную попытку, перенос очереди ожидающих,
живое значение при `raw_release` для обоих представлений узла. Параллельные
захваты и возвраты проверяют уникальность выданных адресов. В
`queue_fixture` проверяются возврат двух блоков в перемешанном порядке,
отказ выделения третьего, удержание отсоединённого узла, перенос между
пулами, хранение у вызывающей стороны и выделение из деструктора.

С ASan, поддержкой `--wrap` и `ace_entry=false` Meson регистрирует **755 проверок ACE**.
В дополнение к 744 тестам Google Test в набор входят `router.size_contract`, `timer.wait_contract`,
`kernel.storage_contract`, `buffer.conversion_contract`, `discover_tests.unit`,
`sanitized_test_runner.unit`, `benchmarks.comparison`,
`ace_tests.discovery_consistency`, `testing_toolkit.debug`,
`testing_toolkit.release` и `ace_tests.lsan_capability`. Если под ptrace
недоступен LSan, последняя проверка получает статус SKIP. В автоматическом
режиме остальные проверки в таком окружении выполняются с `detect_leaks=0`.
Профиль TSan содержит 754 проверки. Проверка доступности LSan в него не входит.
Опция `ace_entry=true` добавляет семь проверок запуска приложения.

`timer.wait_contract` собирается при поддержке линкером `--wrap`, иначе в
каждом профиле на одну проверку меньше. Отдельная программа
`tests/timer_wait_contract.cpp` перехватывает только свои вызовы
`timerfd_create`, `timerfd_settime`, `ppoll` и `nanosleep`. Отдельная цепочка
из двух чтений на тестовом кольце проверяет сброс паузы после первого
завершения. Восемь сценариев с таймером проверяют
обычный путь, отказ каждого вызова, `EINTR`, `POLLNVAL` и публикацию до
регистрации ожидания и после последней проверки нагрузки. Во всех случаях
таймеры должны отработать без досрочного завершения. При успешном создании
проверяются повторное использование дескриптора, `FD_CLOEXEC` и закрытие
после пересоздания раннера. Верхняя граница 1024 мкс проверяется по
аргументу `ppoll`, поэтому вытеснение теста планировщиком не даёт ложного
превышения. Девятый прогон устанавливает потоку timer slack 50 мс,
проверяет использование точного ожидания для таймеров на 3 мс,
сверяет настройку после запуска и восстанавливает исходное значение.

### Проверка исправлений ревью (2026-09-21)

До последних двух clock-initialization regressions полный Clang 22
ASan+UBSan host Meson suite прошёл **346/346**, включая I/O и LSan capability;
GCC 16 TSan suite того же inventory прошёл **345/345**. Дополнительно
33 scheduler/allocation/cutex tests прошли десять shuffled повторов, четыре I/O
fault tests — пять host-повторов, десять standalone Nukes tests — пять
ASan+UBSan повторов. Два новых clock-initialization tests прошли **40/40**
executions в целевом прогоне. Итоговый inventory после их добавления — 344 GTests.

Негативная проверка в отдельных копиях headers подтвердила, что регрессии
ловят исходные дефекты: оба source-load tests получают 0 вместо 1, worker-start
regression наблюдает преждевременно начатую задачу, timeout service-failure test
аварийно завершается без exception routing, relative и отдельно absolute count
rollback tests зависают без исправления. Все четыре I/O fault tests без catch в
submit аварийно завершаются с `std::bad_alloc`. Expectations при этих проверках
не изменялись.

Первый полный GCC 16 ASan+UBSan прогон из чистого dependency checkout прошёл
323/346: 23 failures обнаружили обращение к уничтоженному timeout router в
`cancel()` после `detach()`. Исправление сохраняет и очищает node до detach;
существующие cancellation/backup/compose tests покрывают этот lifecycle.
После исправления cancel и lazy TLS clock construction итоговые host suites
прошли полностью: **Clang 22 ASan+UBSan/LSan — 348/348**, **GCC 16 TSan —
347/347**, без sanitizer diagnostics. Запущены команды:

```bash
meson test -C /tmp/ace-review-asan --suite ace --print-errorlogs --num-processes 4
meson test -C /tmp/ace-review-tsan --suite ace --print-errorlogs --num-processes 4
```

Повторная полная GCC 16 ASan+UBSan/LSan проверка из изолированной копии
текущих ACE sources с чистым checkout опубликованного Nukes
`7fe452b2054f97c0ec3d707dfd934b5474fcc1fe` также прошла **348/348**:

```bash
meson test -C /tmp/ace-review-clean-build --suite ace --print-errorlogs --num-processes 4
```

Nukes checkout не имеет локальных изменений и не требует patch. Финальный
focused набор из 39 tests прошёл 20 shuffled повторов (**780 executions**)
на каждом из Clang ASan+UBSan и GCC TSan. Sanitizer diagnostics отсутствуют;
ожидаемое сообщение `Unhandled exception.` относится к regression обычного
uncaught coroutine failure lifecycle.

### Исторические проверки

Проверка B48-B52/B62/B74/N8 (2026-08-30): Clang 22 ASan Meson run завершил
331/353 tests успешно, 21 I/O test ожидаемо упал из-за недоступного `io_uring`
(`-EPERM`/failed operations), `ace_tests.lsan_capability` пропущен под ptrace;
sanitizer diagnostics в scheduler/arena tests нет. Из 322 ACE GTests прошёл
301, а все 21 failure относятся к I/O environment. GCC 16 TSan targeted set
из 38 dispatcher/runner/spawn/signal/arena/emergency tests прошёл 38/38 без race.

Проверка B75 (2026-08-30): Clang 22 ASan direct/channel set прошёл 9/9;
sender-first, MPMC channel и channel cancellation прошли 20 shuffled повторов.
GCC 16 TSan direct Nukes set прошёл 7/7, integration set
channel/dispatcher/signal — 8/8 без sanitizer diagnostics. Полный Clang 22 ASan
Meson suite внутри sandbox: 312/334 успешно, 21 I/O failure из-за запрещённого
`io_uring`, LSan capability пропущен под ptrace; B75/scheduler sanitizer
diagnostics отсутствуют, все 7 новых Nukes tests прошли. Последующий host run с
доступным `io_uring` выявил B76 в overflow SQE path и неполный standalone-runner
test drain. После исправления targeted Meson regressions прошли 2/2,
`do_runner_test` — 50/50 direct repeats, `kernelic_overflow_buffer_stress` —
10/10 direct host repeats. Финальный полный Clang 22 ASan Meson suite прошёл
**334/334**, включая `ace_tests.lsan_capability`, без sanitizer diagnostics.

Проверка B77 (2026-08-30): до исправления `cutex_fixture.cutex_race`
воспроизводил преждевременный возврат `run()` в 6 из 20 диагностических
прогонов. После epoch-validation Clang 22 ASan прошёл 100 in-process повторов
`cutex_race` + `cutex_race_isolate` и 100 отдельных процессов
`cutex_race`; GCC 16 TSan прошёл 20 повторов обоих сценариев без race
diagnostics. Финальный host Clang 22 ASan Meson suite прошёл **334/334**,
включая LSan capability и I/O tests; ещё три полных повтора прошли
**1002/1002**.

Clang 22 + ASan targeted B29/B38/B68 tests прошли 40 shuffled executions.
Host ASan+LSan: `io_entity_fixture` проходит 28/28 одним процессом без leaks;
`connection_link_read_preserves_runner_after_migration` проходит 20/20 повторов.
Исторический single-process ASan+LSan прогон проходил 307/307 при исключении B34
и не сообщал leaks. B34 закрыт direct-registration regressions и 10 shuffled повторами;
на тот момент новый полный ASan+LSan прогон не выполнялся.
Предшествующий host `meson test -C build --suite ace` проходил 312/312: Meson
process isolation не воспроизводил B34, а LSan capability и discovery были green.
GCC 16 ASan+UBSan и TSan clean configurations прошли по 6 targeted launcher,
discovery, B29 и B68 tests. Full `--suite ace` в этом sandbox закономерно имеет
successful-I/O failures с `-EPERM`; B38 crash не воспроизводится.

---

## Индексация по структуре тестов

### Файлы тестовой инфраструктуры

| Файл | Назначение |
|------|-----------|
| `discover_tests.py` | Lexer-based `discover` и source/runtime `verify`; источник Meson registration names |
| `tests/testing_toolkit_contract.cpp` | В debug и release проверяются доступность диагностических методов (B83), выбор базовых классов, запрет копирования и перемещения `slab_mempool`, основные операции с объектами. |
| `tests/environment.h` | Общий `base_fixture` и shared test utilities; конкретные fixtures находятся рядом с тестами в split sources |
| `tests/allocation_failure.h` | RAII current-thread slab allocation/registration и service-start failure injection |
| `tests/main.cpp` | GTest entry point для `ace_tests` |
| `tests/discover_tests_test.py` | Семь unit tests discovery lexer/parser/verification |
| `tests/sanitized_test_runner.py` | Единая runtime sanitizer/LSan capability policy для executable и helper tests |
| `tests/sanitized_test_runner_test.py` | Unit tests launcher environment, strict LSan и ptrace SKIP policy |
| `tests/entry_fallback.cpp` | Минимальный consumer без `co_main` для weak-entry fallback |
| `tests/check_entry_fallback.py` | Проверяет ожидаемый exit code 126 fallback executable |

### Индексация split tests

Тесты и fixture-specific helpers расположены в 41 файле
`tests/*_fixture.cpp`; точные counts приведены в карте выше. Source discovery:

```bash
python3 discover_tests.py discover tests/*_fixture.cpp
```

Команда возвращает 744 уникальных имени GTest. Meson выполняет эту же
команду при setup, регистрирует каждый name отдельным `--gtest_filter`, а
`ace_tests.discovery_consistency` через `verify` подтверждает совпадение списка
source declarations с `ace_tests --gtest_list_tests`.

### Проверка B13 (2026-08-27)

- До production fix `operator_new_layout` получил `_frame_size == 0` вместо
  `273`, а `operator_new_preserves_frame_canary` обнаружил запись в начало
  frame; оба теста детерминированно падали на Clang 22 + ASan.
- После fix шесть целевых checks (пять B13 regressions и `async_prefetch`)
  прошли 6/6 на GCC 16 и Clang 22 с ASan. Весь
  `promise_traits_fixture` прошёл 20 shuffle-повторов на каждом compiler:
  240/240 test executions на compiler.
- ASan+UBSan binaries обоих compiler собраны; в recover-режиме целевые tests
  проходят 6/6 без B13 diagnostics. Clean UBSan run блокирует известный B68 в
  Nukes до входа в GTest.
- `discover_tests.py verify` успешно подтвердил source/runtime inventory 295
  GTests для GCC и Clang.
- Полный GCC/ASan Meson suite: 253/297. Из 44 failures 43 имеют B38
  null-ring stack, один — B29; новых B13 failures нет.

---


### Debug-only instrumentation (B80, 2026-09-22)

| Check | Контракт |
|-------|----------|
| `testing_toolkit_fixture.slab_hook_is_shared_across_types_and_thread_local` | Hook общий для разных slab payloads текущего потока, не действует в другом потоке; RAII restoration |
| `testing_toolkit_fixture.service_hook_is_isolated_per_specialization` | Hook одной CRTP specialization не затрагивает другую; после restoration успешен retry |
| `testing_toolkit.debug` | Все восемь selected bases являются toolkit types; тестовые setters/statistics доступны; штатные allocation/dispatch/timer/NOP работают |
| `testing_toolkit.release` | Все восемь selected bases пустые; test-only API, включая accounting helpers, отсутствует; те же штатные paths работают с `NDEBUG` и `-O0`; compile regression B83 |

GTest target явно задаёт `b_ndebug=false`, независимо от project-level option.
Два standalone contracts имеют противоположные `b_ndebug` и не входят в GTest
source discovery. `nm -C` release binary дополнительно проверяется на отсутствие
storage символов hooks/counters. Внешние translation units и ACE entry library
должны согласовывать NDEBUG; смешивать ABI разных режимов нельзя.


Результаты на host с доступным io_uring (GCC 16.2.1, Clang 22.1.8):

- Clang ASan+UBSan+LSan: **352/352**, project-level `b_ndebug=true`.
- GCC ASan+UBSan+LSan: **352/352**.
- GCC TSan: первый запуск **350/351**, B82 (automaton membership assertion,
  без sanitizer report); повторный полный запуск без параллельных сборок —
  **351/351**. Первый сбой сохранён в ISSUES, не объявлен исправленным.
- 43 теста hooks/queue/clock/dispatcher/I/O прошли 20 shuffled повторов
  под GCC ASan+UBSan+LSan и GCC TSan: **860/860** в каждом режиме,
  `--gtest_random_seed=527` (далее GTest увеличивает seed).
- Исторический расширенный shuffled набор с arena остановился на B81 в обоих
  режимах: `promise_traits_uses_arena` зависел от ранее накопленных foreign
  releases. Та же проверка падала на неизменённом `e09db55` под TSan. B81
  исправлен отдельной задачей ниже; B82 остаётся открытым.
- `nm -C` standalone contracts GCC/Clang: восемь hook/counter symbols в debug,
  ни одного из проверяемых symbols в release при `-O0`.
- Coverage повторно не измерялось; процент в начале документа исторический.

Команды полных suites (после setup с соответствующим compiler/profile):

```bash
meson test -C /tmp/ace-toolkit-clang --suite ace --print-errorlogs --num-processes 4
meson test -C /tmp/ace-toolkit-gcc --suite ace --print-errorlogs --num-processes 4
meson test -C /tmp/ace-toolkit-tsan --suite ace --print-errorlogs --num-processes 4
python3 tests/sanitized_test_runner.py --sanitizers address,undefined \
  --leak-mode enabled --probe-executable /tmp/ace-toolkit-gcc/ace_tests -- \
  /tmp/ace-toolkit-gcc/ace_tests \
  '--gtest_filter=testing_toolkit_fixture.*:clock_initialization_fixture.*:queue_fixture.*:dispatcher_fixture.*:timer_fixture.*failure*:io_any_fixture.*' \
  --gtest_repeat=20 --gtest_shuffle --gtest_random_seed=527 --gtest_break_on_failure
```

TSan shuffle использовал ту же команду с `--sanitizers thread` и binary из
`/tmp/ace-toolkit-tsan`. Логи: `/tmp/ace-toolkit-{clang,gcc,tsan}-tests.log`,
`/tmp/ace-toolkit-tsan-tests-rerun.log`, `/tmp/ace-toolkit-{gcc,tsan}-hooks-shuffle.log`.

### Проверка B81 (2026-09-22)

`arena_fixture.promise_traits_uses_arena` теперь использует `on_fresh_arena`.
Все прежние assertions о росте `in_use_bytes`, pool accounting, отсутствии
transient allocation, выравнивании frame и возврате к baseline сохранены.
Индекс AR12 и fixture map не меняют нумерацию: новых тестов нет.

- `ninja -C build ace_tests` (Clang 22, AddressSanitizer) — успешно.
- `ninja -C build-tsan ace_tests` (GCC 16, ThreadSanitizer) — успешно.
- `--gtest_filter=arena_fixture.*:dispatcher_fixture.* --gtest_shuffle
  --gtest_random_seed=527 --gtest_repeat=20` через
  `tests/sanitized_test_runner.py` — **760/760** в каждой конфигурации, без
  sanitizer diagnostics. Под ptrace LSan недоступен; runner отключил только
  leak detection для ASan-прогона.
- Полные suites и benchmarks в этой задаче не запускались.

### Проверка B41 (2026-09-22)

Три новых `io_buffer_fixture` regressions падали до исправления: два показывали
невозвращённые arena bytes после потери destination storage, третий — пустой
payload и потерянный assembled iovec при self-move. После добавления self-check
и вызова `clear()` перед transfer все 28 тестов fixture прошли 20 shuffled
повторов под Clang 22 AddressSanitizer и GCC 16 ThreadSanitizer: **560/560** в
каждом режиме. Сборки `ninja -C build ace_tests` и `ninja -C build-tsan ace_tests`
прошли. LSan недоступен под ptrace, поэтому ASan correctness-прогон выполнен
штатным sanitizer runner без leak detection.

Обе команды `meson test -C build --suite ace --print-errorlogs --num-processes 4`
и аналогичная для `build-tsan` завершились до запуска тестов (exit 125):
`ace_testing_toolkit_release` не компилируется при `NDEBUG`, см. B83.
Benchmark-сценарии не добавлялись и не запускались.


### Общая CRTP-база toolkit (2026-09-22)

`testing_toolkit_contract.cpp` теперь использует вложенные `debug_tools` всех
восьми toolkits и дополнительно проверяет их наследование от общего
`ace::core::tools::testing_mixin<Toolkit>`. Compile-time regression с удалённым
конструктором проверяет выбор ещё неполного CRTP type без construction;
отдельный assertion проверяет, что release bases разных toolkits различны.
Оба контракта по-прежнему собираются с `-O0`, один с `NDEBUG`, другой без него.
GTest inventory и fixture map не менялись: новых runtime scenarios нет.


После CRTP-рефакторинга выполнены сборки GCC 16.2.1 и Clang 22.1.8 и полные
host suites: **Clang ASan+UBSan+LSan 352/352**, **GCC ASan+UBSan+LSan 352/352**,
**GCC TSan 351/351**. Во всех трёх профилях прошли debug/release contracts.
Проверка `nm -C` для GCC/Clang показала по восемь hook/counter symbols в debug
и ноль в release `-O0`. `git diff --check` прошёл. B81/B82 не изменялись.

Команды (MODE = clang, gcc, tsan):

```bash
meson compile -C /tmp/ace-toolkit-MODE \
  ace_tests ace_testing_toolkit_debug ace_testing_toolkit_release -j 2
meson test -C /tmp/ace-toolkit-MODE --no-rebuild \
  --suite ace --print-errorlogs --num-processes 4
```

Логи текущего шага: `/tmp/ace-crtp-{clang,gcc,tsan}-build.log` и
`/tmp/ace-crtp-{clang,gcc,tsan}-tests.log`. Дополнительно GCC и Clang выполнили
`-std=c++23 -fsyntax-only` contracts с `-DNDEBUG` и без него. Benchmarks
повторно не запускались: менялся только compile-time выбор типа базы.


Переименование CRTP-базы в `testing_mixin` и восьми наследников в `*_testing`
проверено пересборкой `ace_testing_toolkit_debug` / `ace_testing_toolkit_release`
на GCC и Clang. Команда `meson test -C /tmp/ace-toolkit-MODE --no-rebuild
--print-errorlogs testing_toolkit.debug testing_toolkit.release` прошла **2/2**
для каждого compiler (ASan/UBSan/LSan). Имя `testing_toolkit.h` сохранено;
contracts и документация используют новые имена типов. `git diff --check`
прошёл. Полные suites и benchmarks для изменения только имён не повторялись.

### B31: self-move `fs::file` (2026-09-23)

Добавлены четыре `fs_fixture` tests: сохранение path и FD ownership при
self-move, перенос path при обычном move assignment и открытие исходного файла
после self-move. В текущей среде Clang 22 + ASan первые три прошли по 10
shuffled повторов; test открытия
пропущен во всех 10 повторах, поскольку `io_uring` недоступен. Исходный
libstdc++ 16 сам пропускает self-move `std::filesystem::path`, поэтому test path
не падал до исправления; это ограничение проверки явно принято пользователем.
Benchmark не добавлялся и не запускался: move assignment не является горячим
путём.

`ninja -C build ace_tests` завершился успешно. Полный
`meson test -C build --no-rebuild --suite ace --print-errorlogs --num-processes 4`
дал **331 OK, 27 FAIL, 1 SKIP**: 25 ранее существовавших I/O GTests и debug
toolkit contract требуют недоступного здесь `io_uring`; release toolkit contract
не собрался из-за зарегистрированного B83. Все четыре новых test names
зарегистрированы Meson; три path/FD/move tests прошли, а test открытия показан как
OK на уровне Meson, хотя сам GoogleTest выводит SKIP.

### B83: release toolkit compilation (2026-09-25)

Исправлены non-dependent обращения к отсутствующим debug members в arena,
dispatcher, slab и clock. До исправления `testing_toolkit_contract.cpp`
падал при `-DNDEBUG` на Clang 22.1.8 и GCC 16.2.1; debug syntax checks проходили.
После исправления оба режима проходят при `-O0` на обоих компиляторах.
Восемь дополнительных concepts/assertions проверяют отсутствие в release
`note_malloc_allocate`, `note_malloc_deallocate`, `malloc_count`,
`note_pool_allocate`, `note_pool_deallocate`, `note_drain`, `pool_held`, `drains`.
Пустые release-заглушки этих методов нарушили бы проверяемый контракт.

Новых GTests нет: fixture map остаётся **353 GTests в 37 файлах**; обновлён
индекс существующего standalone contract. Сборки `ace_tests`,
`ace_testing_toolkit_debug`, `ace_testing_toolkit_release` прошли в обоих
профилях. `nm -C` показал восемь hook/counter storage symbols в debug и ноль
в release для GCC и Clang, включая не оптимизированные (`-O0`) contracts.

Проверки:

- ASan и TSan: по **710/710** (71 GTest, 10 shuffled repeats, начальный seed
  527) для arena, dispatcher, queue, clock initialization, testing toolkit и
  timer fixtures. ASan использовал штатный runner с `leak-mode=auto`:
  под ptrace LSan отключён с явным сообщением.
- Первые sandbox full suites: ASan **331 OK / 27 FAIL / 1 SKIP**, TSan
  **331 OK / 27 FAIL**. 25 I/O GTests требуют доступного `io_uring`; оба toolkit
  contracts теперь собираются и доходят до проверки availability (exit 5).
  Это ограничение окружения подтверждено успешными повторными host-прогонами.
- Вне песочницы: **Clang ASan+LSan 359/359**, **GCC TSan 358/358**, без ошибок
  и пропусков; оба debug/release contracts, включая настоящий I/O, проходят.
- `git diff --check` прошёл. Benchmarks не добавлялись и не запускались:
  исправлен compile-time lookup, алгоритмы не менялись.

Команды (оба build-каталога используют существующую конфигурацию):

```bash
meson compile -C build ace_tests ace_testing_toolkit_debug ace_testing_toolkit_release -j 2
meson compile -C build-tsan ace_tests ace_testing_toolkit_debug ace_testing_toolkit_release -j 2
python3 tests/sanitized_test_runner.py --sanitizers address --leak-mode auto \
  --probe-executable build/ace_tests -- build/ace_tests \
  '--gtest_filter=arena_fixture.*:dispatcher_fixture.*:queue_fixture.*:clock_initialization_fixture.*:testing_toolkit_fixture.*:timer_fixture.*' \
  --gtest_shuffle --gtest_random_seed=527 --gtest_repeat=10
python3 tests/sanitized_test_runner.py --sanitizers thread --leak-mode auto \
  --probe-executable build-tsan/ace_tests -- build-tsan/ace_tests \
  '--gtest_filter=arena_fixture.*:dispatcher_fixture.*:queue_fixture.*:clock_initialization_fixture.*:testing_toolkit_fixture.*:timer_fixture.*' \
  --gtest_shuffle --gtest_random_seed=527 --gtest_repeat=10
meson test -C build --suite ace --print-errorlogs --num-processes 4
meson test -C build-tsan --suite ace --print-errorlogs --num-processes 4
```

Логи: `/tmp/ace-b83-{clang,tsan}-build.log`,
`/tmp/ace-b83-{asan,tsan}-shuffle.log`,
`/tmp/ace-b83-{clang,tsan}-tests.log` (sandbox) и
`/tmp/ace-b83-host-{clang,tsan}-tests.log` (успешные host suites).

### B45: intrusive queue move ownership (2026-09-25)

Добавлены пять tests Q14–Q18 (имена и сценарии выше); queue fixture теперь
содержит 18 tests, полный discovery — 358 GTests. Проверки используют
`enqueue`, `remove`, `empty`, `dequeue` и pool API, не читают `owning_queue`.
Tracked payload подтверждает отсутствие payload move, однократный destructor
и возврат node в pool. Source-lifetime regression освобождает исходную queue
до удаления сохранённого node. B46 о destructor непустой queue не изменён.

До исправления `queue_move_preserves_node_removal`,
`queue_repeated_move_keeps_sources_independent`,
`queue_move_preserves_payload_lifetime_and_pool_reuse` падали на assertions;
`queue_move_outlives_source` давал ASan heap-use-after-free в `queue::unlink`.
Empty-move boundary проходил и до исправления.

После исправления:

- Сборки `ace_tests` и обоих toolkit contracts прошли под Clang 22.1.8 ASan
  и GCC 16.2.1 TSan; release benchmark target также собрался.
- Полные host suites вне песочницы: **ASan+LSan 364/364**, **TSan 363/363**.
- Queue/timer/clock-initialization filter: **ASan+LSan 720/720** (36 tests,
  20 shuffled repeats, seed 527). Первый TSan прогон при параллельной нагрузке
  дал **719/720**: `timer_fixture.do_timer_on_runner_test` превысил верхний
  допуск (B84). Последовательный повтор тех же параметров прошёл **720/720**.
  Все новые B45 tests прошли в обоих TSan-прогонах; B84 не считается решённым.
- `git diff --check` прошёл. BM26 и измерения описаны в `BENCHMARKS.md`.

Команды:

```bash
meson compile -C build ace_tests ace_testing_toolkit_debug ace_testing_toolkit_release -j 2
meson compile -C build-tsan ace_tests ace_testing_toolkit_debug ace_testing_toolkit_release -j 2
meson compile -C build-bench ace_benchmarks -j 2
python3 tests/sanitized_test_runner.py --sanitizers address --leak-mode auto \
  --probe-executable build/ace_tests -- build/ace_tests \
  '--gtest_filter=queue_fixture.*:timer_fixture.*:clock_initialization_fixture.*' \
  --gtest_shuffle --gtest_random_seed=527 --gtest_repeat=20
python3 tests/sanitized_test_runner.py --sanitizers thread --leak-mode auto \
  --probe-executable build-tsan/ace_tests -- build-tsan/ace_tests \
  '--gtest_filter=queue_fixture.*:timer_fixture.*:clock_initialization_fixture.*' \
  --gtest_shuffle --gtest_random_seed=527 --gtest_repeat=20
meson test -C build --suite ace --print-errorlogs --num-processes 4
meson test -C build-tsan --suite ace --print-errorlogs --num-processes 4
```

Логи: `/tmp/ace-b45-red-{tests,lifetime}.log`,
`/tmp/ace-b45-{clang,tsan}-build.log`, `/tmp/ace-b45-{asan,tsan}-shuffle.log`,
`/tmp/ace-b45-tsan-shuffle-serial.log`, `/tmp/ace-b45-host-{clang,tsan}-tests.log`.

### B84: timeout contract under scheduler delay (2026-09-25)

`timer_fixture.do_timer_on_runner_test` больше не требует пробуждения за
requested + 100 ms: README допускает lateness без hard upper bound.
Вместо этого каждый ID проверяется на диапазон, уникальность и присутствие;
`requested_us` сверяется с исходным `expected[id]`, а нижняя граница elapsed
вычисляется независимо из этого же исходного запроса. Проверки количества
результатов и пустоты runtime сохранены. Meson timeout остаётся 30 секунд.
Fixture map не меняется: 16 timer tests, 358 GTests, 364/363 Meson checks
для ASan/TSan. Обновлён индекс X33.

Контролируемая проверка выполняла существующий TSan test в отдельном процессе:
через 100 ms после строки `[ RUN ]` процесс получал SIGSTOP на 750 ms, затем
SIGCONT. До изменения — upper-bound failures и exit 1; после — тот же тест
прошёл за 850 ms, exit 0. Сигналы направлялись только созданному тестовому
процессу; ожидания и production timers во время эксперимента не подменялись.

Результаты после сборки `meson compile -C build ace_tests -j 2` и аналогичной
команды для `build-tsan`:

- Последовательные ASan+LSan и TSan проверки с filter
  `queue_fixture.*:timer_fixture.*:clock_initialization_fixture.*`, параметрами
  `--gtest_shuffle --gtest_random_seed=527 --gtest_repeat=20` — **720/720** каждая.
  Использован штатный `sanitized_test_runner.py --leak-mode auto` вне песочницы.
- `meson test -C build-tsan --suite ace --print-errorlogs --num-processes 4` —
  **363/363**.
- `meson test -C build --suite ace --print-errorlogs --num-processes 4` — сначала
  **363 OK / 1 FAIL**: assertions `cross_mechanic_fixture.or_ping_automaton_loop_no_value_loss`
  прошли, но LSan нашёл 355 bytes в пяти allocations (B85). Последовательный
  повтор той же команды — **364/364**. На этапе B84 leak оставался открытым:
  отдельные 500 повторов automaton test подтвердили 2059 leaked bytes.
  Последующее исправление B85 и его проверки описаны ниже.
- Read-only review и `git diff --check` — без замечаний.

README и Doxygen timer API проверены: уже описывают scheduler delay и не требуют
изменений. `INDEX.md` уточняет контракт проверки. Benchmarks рассмотрены, но не
добавлялись и не запускались: изменены только test assertions.

Логи: `/tmp/ace-b84-controlled-pause{,-after}.log`,
`/tmp/ace-b84-{clang,tsan}-build.log`, `/tmp/ace-b84-{asan,tsan}-shuffle.log`,
`/tmp/ace-b84-host-{clang,tsan}-tests.log`,
`/tmp/ace-b84-host-clang-tests-rerun.log`, `/tmp/ace-b85-isolated-repeat.log`.


### Проверка B85: ownership отменённого yield waiter (2026-09-25)

Два публичных regression в `yield_fixture` проверяют отмену ожидающего
`ping()` и `join()`. Channel handshake и same-runner `spawn` обеспечивают
регистрацию waiter до отмены без sleeps. Проверяются повторная отмена,
однократное разрушение frame-local probe, отсутствие продолжения отменённой
корутины, сохранение next yield (17) и terminal result (42).

До исправления оба tests падают на `destroyed == 1` (фактически 0), LSan
сообщает 142 bytes в двух allocations: `/tmp/ace-b85-red.log`. После
исправления оба проходят с обязательным LSan: `/tmp/ace-b85-green.log`.
Исходный OR regression до исправления дал 2059 leaked bytes за 500 повторов;
после исправления те же 500 повторов проходят без leak diagnostics:
`/tmp/ace-b85-or-repeat.log`.

Команды проверки:

```bash
meson compile -C build ace_tests ace_testing_toolkit_debug ace_testing_toolkit_release -j 2
meson compile -C build-tsan ace_tests ace_testing_toolkit_debug ace_testing_toolkit_release -j 2
meson compile -C build-bench ace_benchmarks -j 2
python3 tests/sanitized_test_runner.py --sanitizers address --leak-mode enabled --probe-executable build/ace_tests -- build/ace_tests '--gtest_filter=yield_fixture.cancel_pending_*'
python3 tests/sanitized_test_runner.py --sanitizers address --leak-mode enabled --probe-executable build/ace_tests -- build/ace_tests --gtest_filter=cross_mechanic_fixture.or_ping_automaton_loop_no_value_loss --gtest_repeat=500
python3 tests/sanitized_test_runner.py --sanitizers address --leak-mode enabled --probe-executable build/ace_tests -- build/ace_tests '--gtest_filter=yield_fixture.*:spawn_fixture.*:spawn_extra_fixture.*:compose_extra_fixture.*:cross_mechanic_fixture.*:backup_fixture.*' --gtest_shuffle --gtest_random_seed=527 --gtest_repeat=20
python3 tests/sanitized_test_runner.py --sanitizers thread --leak-mode auto --probe-executable build-tsan/ace_tests -- build-tsan/ace_tests '--gtest_filter=yield_fixture.*:spawn_fixture.*:spawn_extra_fixture.*:compose_extra_fixture.*:cross_mechanic_fixture.*:backup_fixture.*' --gtest_shuffle --gtest_random_seed=527 --gtest_repeat=20
meson test -C build --suite ace --print-errorlogs --num-processes 4
meson test -C build-tsan --suite ace --print-errorlogs --num-processes 4
```

Все три сборки успешны. Полные host suites выполнены последовательно вне
песочницы: **Clang ASan+LSan 366/366**, **GCC TSan 365/365**, без sanitizer
ошибок и skipped checks. Логи `/tmp/ace-b85-host-clang-tests.log` и
`/tmp/ace-b85-host-tsan-tests.log`. Связанные 66 tests × 20 shuffled repeats
под ASan+LSan и TSan: **1320/1320** в каждом profile,
`/tmp/ace-b85-asan-shuffle.log` и `/tmp/ace-b85-tsan-shuffle.log`.
Discovery: 360 GTests, `yield_fixture` — 10 tests. Benchmark BM18 и его
ограничения описаны в `agents/BENCHMARKS.md`; coverage заново не измерялся.


### B40/B42/B43/B46/B56 regressions (2026-10-02)

- `context_fixture`: четыре `async_*move_assignment*` regression проверяют
  32 сочетания empty/created/suspended/completed states с observers,
  self-move, exact frame destruction, LIFO backup/insure и пробуждение join waiter.
- `io_buffer_fixture`: четыре новых `buffer_shape_*` проверяют oversized
  lengths, assembled/disassembled state, zero/equal/empty boundaries, links
  и transactional allocation failure с arena accounting.
- `queue_fixture.queue_destructor_*`: два regression проверяют ровно однократное
  destruction и reuse всех slots общего slab, а также move/pop/unlink/remove/dequeue.
- `io_entity_fixture.listener_accept_external_address*`: два loopback/error
  regression инстанцируют исправленный public overload и проверяют peer address,
  изменяемую длину, payload, завершение и закрытие FD. Расширение B56 добавляет
  пять tests: exact-size short output (1/2/7/15 bytes), zero capacity, null
  output с null/ignored length, missing length error и cancellation без клиента.
- `tests/buffer_conversion_contract.cpp`: отдельный consumer executable
  `ace_buffer_conversion_contract`, Meson test `buffer.conversion_contract`.
  Проверяет отрицательные requires для int/vector<int> и реальные положительные
  conversions string/vector<byte>. Потребитель подключает ace/ace.h перед io.h.

На исходной реализации B40 четыре regression дали RED; B42 обе проверки
rejection дали RED; B46 оба destructor regression дали RED; B43 compile-time
assertions отвергли отсутствие ограничений; B56 consumer не компилировался
из-за const socklen_t*. После исправлений целевые прогоны ASan+LSan и TSan
дали по 710/710 (71 test × 10 shuffle repeats, seed 527).

Runtime I/O/LSan проверки запускались вне песочницы;
внутри песочницы исходные 59 targeted tests прошли с сообщением о недоступном
LSan и EPERM для io_uring, поэтому успешное I/O отдельно подтверждено на host.

До расширения B56 full suites: Clang 22.1.8 ASan+LSan **379/379**, GCC 16.2.1
TSan **378/378**. Финальный `buffer.conversion_contract` дополнительно прошёл
1/1 после добавления стандартного aggregate include `ace/ace.h`; в первом
GCC standalone build его отсутствие давало undefined fire_backups при линковке.


### B56: bounded short/null accept output — итог (2026-10-02)

После разрешения расширения B56 все пять дополнительных regression реализованы.
Short/zero-capacity tests до исправления воспроизводили ASan read 16 bytes
за пределами heap allocation; null output — SEGV. Error при отсутствующем
addrlen сохранился; cancellation проверяет pending accept без подключившегося
клиента, отсутствие записи в storage и cleanup descriptor.

`meson compile -C BUILD ace_tests ace_buffer_conversion_contract
ace_testing_toolkit_debug ace_testing_toolkit_release -j 2` и
`meson test -C BUILD --no-rebuild --suite ace --print-errorlogs --num-processes 4`
прошли для `build` (Clang ASan+LSan **384/384**) и `build-tsan`
(GCC TSan **383/383**). Набор `io_entity_fixture.listener_accept_*`
через sanitized_test_runner, seed 527, repeat 10 — по **70/70**.
Все runtime проверки выполнялись с доступным io_uring вне песочницы;
LSan включён для ASan. История B56 доступна в Git.

## B24/B28/B37/B53/B60 regression inventory — 2026-11-01

- `io_entity_fixture.read_buf_scripted_eof_matrix`, `read_buf_scripted_error_after_data`,
  `read_buf_file_eof_matrix`, `recv_buf_eof_matrix`, `recv_buf_error_after_data`:
  empty/short/64/128-byte input, terminal error precedence, real TCP loopback.
  Regular-file matrix проверяется после исправления B86 (offset progression).
- `io_submission_fixture` (6): file/socket rejection error, payload accounting,
  command reuse, no fallback bytes, exact successful retry; direct socket setup
  rejection, awaited allocation/init failures and successful owning socket.
- `kernel_storage_fixture` (3): typed tuple lifetime through move/queue teardown,
  deferred preparation values, actual read/write/nop signatures past ring capacity.
- `kernel.storage_contract`: `tests/check_kernel_storage_contract.py` compiles
  valid current wrappers and exact-size tuple; oversized/overaligned/throwing-copy
  cases must fail with their specific static_assert diagnostic.
- Toolkit debug/release contracts also verify submit rejection hook availability.
- New test statuses/results live in B24/B28/B37/B53/B60 cards; B86 is a separate
  discovered regular-file bug. Real io_uring runs require host access; restricted
  EPERM results must not be reported as successful I/O coverage.

## B86/B87 regression inventory — актуально 2026-11-08

- B86: `io_entity_fixture.file_link_read_advances_position` проверяет bounded
  64/64/EOF reads разных chunks; `read_query_preserves_explicit_and_default_offsets`
  сохраняет positional API и descriptor position; file EOF matrix B24 разблокирован.
- `frame_alignment_fixture` (7): direct alignment16/exact span/frame endpoints,
  overflow до allocation; локальные объекты alignment16 и ссылки на внешние
  объекты alignment64/256/4096 через suspension, observers и cancellation;
  pooled/transient foreign release при живом owner и после его выхода.
- B13 canary проверяет compact allocation control_block+frame без padding/cookie.
- B87 cancellation regressions владеют bus<int> в обычном TEST_F scope;
  корутина принимает ссылки. Alignment UBSan остаётся включён.

Финальный полный прогон 2026-11-01: GCC ASan+UBSan и Clang ASan — **408/408**
на каждой конфигурации без исключений. Общая выборка38 tests ×10 shuffle repeats
с LSan —380/380 на каждом compiler. B87 дополнительно проверен при O3:
7 alignment/lifetime tests ×10 на GCC/Clang с ASan+UBSan. Прежние B86/B87
blockers сняты; решение B87 пересмотрено в следующей записи.

### B87 external ownership — 2026-11-08

После возврата compact allocator и переноса каналов в caller scope:
GCC/Clang **ASan+UBSan 408/408 каждый**, alignment включён. Targeted21tests
×10 shuffle repeats с LSan —210/210 каждый. Число тестов не изменилось;
7 frame tests теперь проверяют ограниченный alignment16 и внешние aligned
объекты, а не поддержку over-aligned locals.

## Регрессии B23/B26/B30/B44/B55 — 2026-11-14

| Fixture | Добавленное покрытие |
|---|---|
| `fs_fixture` | Владение путём до await, открытие после уничтожения source, отмена после успешного completion, освобождение невостребованного FD, discard eager до CQE и ожидание eager после CQE. |
| `io_entity_fixture` | Move и discard bind/connect/listen до отправки, освобождение невостребованного accept FD, байтовые размеры typed send/recv/sendto. |
| `socket_echo_fixture` | Offline IPv4/IPv6 malformed address и ошибки bind/listen. Интеграционные TCP/UDP loopback, оба размера IPv6 accept output, errno от ядра и compile check raw IPv6. |
| `io_buffer_fixture` | Границы checked byte count, точные байты typed append/prepend и пустые диапазоны. |

Реальный open и сетевые интеграции требуют доступного io_uring, для loopback
нужен также соответствующий socket family. Logic tests без io_uring проверяют
валидатор, владение, обработку результата и арифметику.

## Регрессии B88/B89/B90 — 2026-11-14

| Fixture | Добавленное покрытие |
|---|---|
| `io_buffer_fixture` | Typed link write копирует точные байты vector, array и span; пустые диапазоны и отказ allocation не вызывают output. |
| `kernel_storage_fixture` | Продвижение deferred SQE после освобождения места, отмена локально отложенной операции и учёт terminal CQE. |
| `io_submission_fixture` | Оба порядка CQE, отказ отправки отмены, поздний eager waiter, уничтожение eager frame после завершения, владение socket FD и сохранение owning close. |

`kernel_ring_fixture.h` даёт детерминированные SQ/CQ индексы и CQE для
проверки controller и query routing. Интеграционные проверки дополнительно
используют настоящие блокирующие операции и требуют доступного io_uring.

## Регрессии brainstorm

- channel_extra и channel проверяют временный move-only payload, отмену до и
  после уведомления, повторный pull, перестановку публикаций, конкурирующий
  pop/push и reload при пустом списке runnable tasks.
- nukes_concurrency и nukes_alignment проверяют поколения слотов, FIFO,
  exact-once, capacity 1, runtime capacity, alignment и деструкторы.
- service проверяет identity, конкурентный запуск, ошибки, повторный touch и
  привязку к потоку. cross_mechanic учитывает последнее непрочитанное значение
  завершённого automaton отдельно для каждого источника.
- kernel_ring_fixture.h позволяет управлять очередями SQ/CQ. io_submission,
  kernel_storage и socket_echo проверяют отмену, владение FD, фактическое число
  байтов и F_NOTIF. Реальные проверки требуют io_uring и loopback.
- fs, timer, compose_extra, cutex_extra, console, io_any, io_hanged, context,
  promise_traits и runner проверяют результаты операций, время и lifetime.
  arena и io_buffer покрывают период учёта, бинарные данные и независимость clone.

Финальная проверка brainstorm с GCC 16.2.1, Linux, доступными io_uring и loopback.
В двух отдельных каталогах выполнены meson setup с -Dtests=true и
-Dtest_sanitizers=address,undefined или -Dtest_sanitizers=thread, затем
`meson compile -C <build> -j8` и
`meson test -C <build> --suite ace --no-rebuild --print-errorlogs --num-processes 6`.
ASan+UBSan с проверкой LSan прошёл 495/495, TSan прошёл 494/494.
В одном процессе `ace_tests --gtest_shuffle --gtest_random_seed=527 --gtest_repeat=10`
прошёл 4870/4870 под ASan+UBSan. Под TSan
`ace_tests --gtest_shuffle --gtest_repeat=3` прошёл 1461/1461. Пропусков нет.

## BM15 — повторное использование памяти при отправке

В arena_fixture добавлены проверки смены лимита при совпадении класса размера,
возврата из других потоков при завершении владельца, позднего освобождения
из TLS-деструктора и повторного использования после временного перехода на malloc.
В channel_extra_fixture проверяется наблюдаемое завершение немедленного
pending_push и отказ до публикации при нехватке памяти.

В двух каталогах с GCC 16.2.1 после `meson compile -C <build> -j9` выполнены
`meson test -C <build> --suite ace --no-rebuild --num-processes 6 --print-errorlogs`.
ASan+UBSan с проверкой LSan прошёл 500/500, TSan прошёл 499/499.
В каждом профиле `ace_tests --gtest_shuffle --gtest_repeat=3` прошёл
1476/1476, а `ace_tests --gtest_shuffle --gtest_repeat=20 --gtest_filter='arena_fixture.*:channel_extra_fixture.*:channel_fixture.*'`
прошёл 1100/1100. Пропущенных тестов нет.

## Покрытие 108 сценариев на ветке brainstorm

Для 108 сценариев покрытия проверено соответствие действующему API.
Добавлено 89 GTest. Часть критериев проверяется совместно или уже имела
подходящий тест. В том числе X18 проверяют четыре отправителя и четыре
получателя с точной сверкой 400 сообщений. Ограничение R8 проверяет
`tests/check_router_size_contract.py` для копирования и перемещения.
Регрессии B99–B107 покрывают очередь join, владение io::any, допустимые
типы omniptr, жизненный цикл guard при миграции и отмене, сохранение runner при припаркованном cutex waiter и сборку typed/void корутин Clang.

Повторная проверка 2026-12-22 на хосте с io_uring и loopback: GCC 16.2.1, ASan+UBSan с LSan — 590/590, TSan — 589/589. В каждом профиле все 581 GTest прошли пять перемешанных запусков. Clang 22.1.8, ASan+UBSan с LSan — 590/590. Проверка router.size_contract прошла во всех трёх сборках.

Команды для каждого каталога сборки с настройкой `test_sanitizers`
в `address,undefined` или `thread` соответственно.

```sh
meson compile -C "$build" -j8
"$build"/ace_tests --gtest_shuffle --gtest_repeat=5
meson test -C "$build" --suite ace --no-rebuild --print-errorlogs --num-processes 6
```

Дополнительно выполнена отдельная GCC ASan coverage-сборка (`-Dtests=true -Dcoverage=true -Dtest_sanitizers=address`), полный `ace_tests --gtest_shuffle --gtest_random_seed=527` — 581/581. По всем 40 fixture TU собраны `gcov -j` JSON и объединены уникальные строки `include/ace/**`: 3108/3206 = 96.94%. Doxygen завершился без предупреждений. Журналы: `/tmp/ace-108-cov-run.log`, `/tmp/ace-108-coverage-union.json`, `/tmp/ace-108-doxygen/warnings.log`.

## Закрытие T2–T9 — 2026-12-22

Добавлены тринадцать GTest: generator iteration/lifetime и exception; direct automaton attach/attach_front; rule-provided control router и custom rule; runner/pool address invariant; router-slot relocation, lifetime, occupied/self/empty transfer, copy/move, cross-capacity transfer и возврат в исходную память; вложенные router frames с повторной регистрацией и отменой. T8 проверяется существующими `kernel_storage_fixture.deferred_cancellation_removes_request_before_preparation` и `io_submission_fixture.deferred_eager_read_cancel_releases_frame_without_sqe`.

Три полные сборки и проверки на хосте с io_uring/loopback: GCC 16.2.1 ASan+UBSan с LSan 603/603, TSan 602/602; Clang 22.1.8 ASan+UBSan с LSan 603/603. В каждом профиле `ace_tests --gtest_shuffle --gtest_repeat=5` прошёл 2970/2970. Doxygen завершился без предупреждений. Синтаксическая компиляция runner fixture с `-Werror=invalid-offsetof` под GCC и Clang прошла.

Команды: `meson compile -C <build> -j4`, `meson test -C <build> --suite ace --no-rebuild --print-errorlogs`, `<build>/ace_tests --gtest_shuffle --gtest_repeat=5`. Журналы `/tmp/ace-todo-final-{asan,tsan,clang}-suite.log` и соответствующие `-shuffle.log`.

## Глубокое ревью после закрытия TODO — 2026-12-22

Добавлены 16 GTest, покрывающих typed attach/attach_front извне и между runner-ами, rollback carrier, move/self-move и reuse runner, очистку queues, пустые async, переносимые и немобильные operands pipe, move-only результаты, mixed void winner, rollback observers при отказе allocation, последовательные file writes, ошибку assemble и знак fallback errno. Optional entry получил шесть новых проверок normal return, early/delayed failure для обоих вариантов `co_main`.

GCC 16.2.1, ASan+UBSan с LSan и `ace_entry=true`: 626/626. GCC TSan, default entry: 618/618. Clang 22.1.8 ASan+UBSan с LSan: 619/619. Все три профиля прошли по пять shuffled повторов всех 610 GTest, 3050/3050 каждый. Doxygen: 0 предупреждений. Журналы `/tmp/ace-bug-final-{asan-entry,tsan,clang}-suite.log` и соответствующие `-shuffle.log`.

Проверено семь optional-entry сценариев (`ace_entry.*`), в том числе раннее и отложенное исключение для обоих overloads. До исправления оба ранних исключения воспроизводимо возвращали код 0.

## Оптимизация после глубокого ревью — 2026-12-22

Добавлены четыре GTest: вложенный async-результат обычного pipe callable, cleanup временного responder при отмене во время ожидания sender и при ожидании async responder, placement construction router после заполнения сырого storage ненулевыми байтами. Существующие проверки всех шести overloads, rvalue-only callable, immovable future и move-only composition results сохранены. Отдельное включение `ace/core/traits/routing.h` проверено GCC и Clang.

GCC 16.2.1, ASan+UBSan с LSan и `ace_entry=true`: 630/630. GCC TSan, default entry: 622/622. Clang 22.1.8 ASan+UBSan с LSan: 623/623. Во всех трёх профилях `ace_tests --gtest_shuffle --gtest_repeat=5` — 3070/3070; семь проверок optional entry прошли. Doxygen: 0 предупреждений. Журналы `/tmp/ace-opt-final-{asan-entry,tsan,clang}-suite.log` и соответствующие `-shuffle.log`.

Отдельный GCC ASan coverage-прогон — 614/614, seed 527. Union gcov JSON по 40 fixture TU: 3232/3333 = 96.97%. Журналы `/tmp/ace-opt-final-coverage-run.log`, `/tmp/ace-opt-final-coverage-union.json`, `/tmp/ace-opt-final-doxygen/warnings.log`.

## Владение router и отказ арены — 2026-12-23

Инвентарь вырос с 614 до 657 GTests в тех же 40 файлах. Точный список
возвращает `python3 discover_tests.py discover tests/*_fixture.cpp`.

- `router_slot_fixture`, `context_fixture` и `runner_fixture` проверяют размер
  указателя, единственный locals, перенос без конструкторов, повторное
  использование источника, rollback копии, multiple inheritance, завершение
  потока-владельца, вложенную отмену, первый attach и повторный join.
- `arena_fixture` и `backup_fixture` проверяют чередование размеров и очистку
  кэша, жёсткий лимит для крупных блоков, резервирование LIFO-обработчика,
  удаление последней записи insure и отмену при исчерпанной арене.
- `channel_fixture`, `cutex_extra_fixture` и `io_submission_fixture` проверяют
  отказ при повторной регистрации, конкуренцию release с постановкой в очередь,
  отказ до submit, закрытие без запуска задачи и повторное использование fd.
- `timer_fixture` проверяет параметры колеса, крайние значения deadline,
  переполнение без публикации и повторную регистрацию.
- `compose_extra_fixture` проверяет отказ при публикации и внутри операнда.
  `dispatcher_fixture.composed_observers_return_after_explicit_migration`
  запускает 50 циклов бинарных и вариативных AND/OR на трёх раннерах.
  До исправления TSan фиксировал гонки счётчика AND и статуса проигравшего
  наблюдателя OR. После исправления целевой тест прошёл десять повторов.
- `fs_fixture` создаёт уникальные временные файлы для проверок truncate и
  self-move. Общий TearDown мог удалить файл параллельного Meson-процесса.
  Шесть повторов всех 20 файловых тестов с 10 процессами прошли 120/120.

После `meson compile -C <build>` выполнены
`meson test -C <build> --suite ace --no-rebuild --print-errorlogs --num-processes 6`
и `ace_tests --gtest_shuffle --gtest_repeat=5` через sanitized_test_runner.py
на хосте с io_uring. В обоих ASan-профилях доступен LSan. Пропусков нет.

| Профиль | Meson | Перемешанные GTests |
|---|---:|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 673/673 | 3285/3285 |
| GCC 16.2.1, TSan | 665/665 | 3285/3285 |
| Clang 23.1.7, ASan + UBSan + LSan | 666/666 | 3285/3285 |

Doxygen не сообщил предупреждений по исходникам. При чтении Doxyfile
сохраняется предупреждение об устаревшем параметре DOT_MULTI_TARGETS.
Покрытие строк после этой доработки не измерялось.

## Cutex и reattach — 2026-12-23

- `cutex_extra_fixture.unlock_between_ready_and_suspend` проверяет нулевое
  изменение счётчика операций арены, если владелец уже вышел.
  `parked_waiter_retires_router_on_source` проверяет выделение и возврат
  памяти до пробуждения для capture и isolate. На `4d8e3c6` первая проверка
  обнаруживала две лишние операции, вторая — 48 удерживаемых байт.
  `busy_without_waiter` также проверяет компиляцию разбора публичного
  агрегата `cutex_control` на три компонента.
- `runner_fixture.wake_epoch_survives_wait_registration` повторяет 2000
  уведомлений. Первое заведомо предшествует ожиданию, остальные проверяют
  гонку регистрации с публикацией и пробуждение после пауз. Попадание
  в конкретное окно планирования не гарантировано. Компиляция проверяет
  разбор runner на исходные 12 имён.
- `dispatcher_fixture.nested_migration_after_idle` выполняет восемь серий
  по 128 переходов туда и обратно с чередованием исходного runner.
  Проверяются обе точки каждой пары и возврат по 16 уровням вложенности.

Выполнены `meson compile -C <build>`, `meson test -C <build> --suite ace
--no-rebuild --print-errorlogs --num-processes 6` и полный запуск
`ace_tests --gtest_shuffle --gtest_repeat=5` через sanitized_test_runner.py
на хосте с io_uring и loopback. Пропусков и ошибок санитайзеров нет.

| Профиль | Meson | Перемешанные GTests |
|---|---:|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 676/676 | 3300/3300 |
| GCC 16.2.1, TSan | 668/668 | 3300/3300 |
| Clang 23.1.7, ASan + UBSan + LSan | 669/669 | 3300/3300 |

В отдельной проверке внешний наблюдатель `bind_activity_epoch()` после
перемещения runner получил 6000 смен активности за 3000 циклов.
После отвязки повторное использование обоих раннеров не меняло счётчик.

Четыре проверки захвата, парковки, вложенной миграции и пробуждения
дополнительно прошли по 20 перемешанных повторов с `taskset -c 0` и
`taskset -c 0-1` (160/160). Для двух раннеров первая маска выключает
активное ожидание, вторая оставляет его включённым.

## Вложенный router — 2026-12-23

- `arena_fixture.nested_frames_reuse_local_storage` проверяет обратный
  порядок возврата заранее созданных фреймов и отказ на границе лимита
  перед повторным использованием. На `82fd355` два адреса не совпадали.
  Для смешанных размеров проверяются блоки 80, 320, 512 и 528 байт
  с заголовком. `cached_chunk_and_concurrent_foreign_releases` заполняет
  стек с переполнением перед завершением потока и удалённым освобождением.
- `router_slot_fixture.transfer_replaces_and_handles_self` различает
  самоприсваивание через move, передачу пустого slot и замену пустым slot.
  При передаче владелец сохраняется, при замене он освобождается.
- `router.size_contract` проверяет также создание, move-конструктор,
  move-присваивание и уничтожение пустого slot при вычислении константы.
  Вариант с обычным указателем и неконстантным деструктором не проходил
  эту проверку. GCC и Clang принимают исправленный вариант.
- `promise_traits_fixture.unbound_status_access_throws` проверяет исключение
  `std::runtime_error` при чтении и записи без control block.
- Два измерения backup и проверка `arena_allocates_only_for_live_routers`
  выполняются на свежей арене потока. До изоляции после cutex с seed
  97411 первая аллокация обрабатывала 3136 байт отложенных возвратов,
  при воспроизведении — 448 байт. Порядок проверок и точные сравнения
  числа выделений и занятых байтов сохранены.

Выполнены `meson compile`, `meson test --suite ace --no-rebuild
--print-errorlogs --num-processes 6`, затем `ace_tests --gtest_shuffle
--gtest_repeat=5` через sanitized_test_runner.py. На хосте доступны
io_uring, loopback и LSan. Отдельно повторена последовательность TSan
с seed 97411 (662/662). В одном запуске TSan одновременно со сборкой
`cutex_fixture.cutex_race` превысил 30 с. При повторе TSan без сборки
этот тест занял 2,91 с с исходным таймаутом. Итоговые профили прошли
без пропусков.

| Профиль | Meson | Перемешанные GTests |
|---|---:|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 678/678 | 3310/3310 |
| GCC 16.2.1, TSan | 670/670 | 3310/3310 |
| Clang 23.1.7, ASan + UBSan + LSan | 671/671 | 3310/3310 |

## Schedule и владение router — 2026-12-23

- `arena_fixture.cross_thread_free_returns_to_owner` проверяет повторное
  использование одиночного возврата. `owner_storage_outlives_departed_thread`
  проверяет освобождение после выхода владельца.
- `arena_fixture.concurrent_foreign_returns_drain_every_chunk` запускает 16
  потоков по 128 возвратов в восьми раундах. Проверяются одиночная ячейка,
  конкуренция за один стек и одновременное чтение владельцем. После каждого раунда проверяются
  занятые байты, после завершения потоков проверяется число системных блоков.
  В диагностической версии с обработкой только одного бита тест обнаружил
  неучтённые возвраты. При отключении обработки одиночной ячейки в отдельной
  сборке упали и этот тест, и `cross_thread_free_returns_to_owner`.
  Исправленная версия прошла 100 повторов конкурентного теста.
- `context_fixture.join_reuses_queue_with_exhausted_arena` регистрирует
  первого ожидающего и устанавливает второй router до уменьшения лимита.
  При повторном использовании очереди оба join завершаются успешно. В
  диагностической копии, пытавшейся выделять очередь при каждом join,
  завершился только один.
- `router_slot_fixture.transient_router_transfer_and_copy` проверяет
  последний байт данных, стабильность адреса, независимость копии и возврат
  двух transient-блоков. `transient_allocation_failure_preserves_owner`
  проверяет сохранение старого объекта при отказе замены.
- `router.size_contract` сохраняет constexpr-проверки пустого slot, проверяет
  размер указателя, поддерживает 8192 байта данных и отклоняет чрезмерное
  выравнивание в обоих способах установки. Прежняя версия отклоняла объект
  размером 8208 байт при лимите 56. Вложенные регистрация и отмена теперь
  используют router со 128 байтами дополнительных данных.

Выполнены `meson compile`, `meson test --suite ace --no-rebuild
--print-errorlogs --num-processes 6` и пять повторов `ace_tests --gtest_shuffle
--gtest_repeat=5` через `sanitized_test_runner.py` на хосте. Тесты io_uring,
loopback и проверка LSan в профилях ASan не пропускались.

| Профиль | Meson | Перемешанные GTests |
|---|---:|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 680/680 | 3320/3320 |
| GCC 16.2.1, TSan | 672/672 | 3320/3320 |
| Clang 23.1.7, ASan + UBSan + LSan | 673/673 | 3320/3320 |

## Isolate и флаги promise

Проверка 2026-12-23. `context_fixture.rule_selects_promise_router` проверяет
алиасы для lazy, eager, automaton и пользовательского правила, а также
наследование от `promise_router_handle`. Чтение результата через интерфейс
проверяет `base_fixture.promise_router_return_value`.

В `context_fixture.nested_roaming_preserves_parent_flags` дочерняя
`async<int>` меняет roaming на двух приостановках. Родительская `task`
сохраняет собственные значения polling и emergency. Тест проверяет размер
флагов в один байт. В отдельной сборке с копированием всей структуры
обе проверки соседних битов обнаружили ошибку.

Проверки `isolate()` охватывают миграцию и возврат, volatile guard, отмену
и повторный захват. `cutex_fixture.missing_isolate_release_is_catchable_and_unlocks`
также проверяет имя операции в диагностике.

Выполнены `meson compile`, `meson test --suite ace --no-rebuild --print-errorlogs
--num-processes 6` и `ace_tests --gtest_shuffle --gtest_repeat=5` через
`sanitized_test_runner.py` с доступом к io_uring. Пропусков нет.

| Профиль | Meson | Перемешанные GTests |
|---|---:|---:|
| GCC 16.2.1, TSan | 673/673 | 3325/3325 |
| Clang 23.1.7, ASan + UBSan + LSan | 674/674 | 3325/3325 |
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 681/681 | 3325/3325 |

## Компоновка promise и повторный track

Проверка 2026-12-26. В `context_fixture.async_track` два живых фрейма
получают разные ID. Повторный вызов и вызов после перемещения владельца
возвращают исходный ID. В `35d8616` обе проверки равенства падали,
поскольку новое значение затирало предыдущее до возврата в пул.

`context_fixture.rule_selects_promise_router` проверяет пользовательский
роутер с удалённым конструктором по умолчанию. На x86-64 ограничения
размера promise для `task` и `promise<>` составляют 88 и 72 байта.
С заголовками `35d8616` обе проверки не компилируются из-за размеров
104 и 88 байт. Проверка одного байта флагов в
`nested_roaming_preserves_parent_flags` обращается к типу promise.

На GCC 16.2.1 без санитайзеров три запуска `--gtest_shuffle` для
`context_fixture`, `backup_fixture`, `router_slot_fixture` и
`cutex_extra_fixture` прошли по 106 тестов.

Полные сборки выполнены через `meson setup --wrap-mode=nodownload
-Dtests=true` с соответствующим `-Dtest_sanitizers` и `meson compile`.
На хосте с доступом к io_uring и loopback запущены
`meson test --suite ace --no-rebuild --print-errorlogs --num-processes 6`
и `ace_tests --gtest_shuffle --gtest_repeat=5` через
`tests/sanitized_test_runner.py`. Пропусков и диагностик санитайзеров нет.

| Профиль | Meson | Перемешанные GTests |
|---|---:|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 681/681 | 3325/3325 |
| GCC 16.2.1, TSan | 673/673 | 3325/3325 |
| Clang 23.1.7, ASan + UBSan + LSan | 674/674 | 3325/3325 |

## Наблюдатели и время жизни backup

Проверка 2026-12-26 на основе `00853f2`.

- `backup_fixture.observer_separates_backup_from_frame_destruction`
  сопоставляет необработанное исключение, явную отмену и уничтожение
  незавершённого владельца. Проверяет статус во время раскрутки,
  отложенный однократный вызов backup и момент разрушения локального
  объекта при удержании фрейма наблюдателем.
- `context_fixture.rule_selects_promise_router` проверяет, что после
  удаления владельца два наблюдателя используют один пользовательский
  роутер с приватным переопределением и одноразовым результатом. Другой
  фрейм получает независимое состояние. Новые предельные размеры для
  `task` и `promise<>` на x86-64 составляют 72 и 56 байт. На `00853f2`
  обе проверки не компилируются из-за размеров 88 и 72 байта.
- `control_block_fixture.handle_finished` воспроизводил SIGSEGV на
  `00853f2` при попытке чтения результата из завершённого блока без
  роутера. Теперь операция возвращает false и сохраняет значение приёмника.
- `dispatcher_fixture.balanced_selection_uses_every_runner` проверяет
  загрузку на 2, 3, 4 и 7 раннерах с перезагрузкой конфигурации.
  Для каждого размера проверяются все адресаты и разница нагрузок.
- В `runner_fixture` тесты RN24 и RN25 отклоняют две переадресации
  подряд. При первой деструктор устанавливает другой роутер. На
  промежуточной реализации без повторной проверки слота оба теста
  падали при вызове его `redirect()`. В общем пути повторная очистка
  сохранена, прямую передачу использует только встроенный `reattach`.
- RN18 проверяет постановку родителя из внешнего потока и дочерней
  задачи через локальный `attach`. При исчерпании внешней очереди
  первый раунд завершается с одной задачей в локальной очереди.
  Второй раунд выполняет её один раз и обнуляет счётчик.
- `base_fixture.reattach_cross_runner_migration` выполняет 32 пары
  переходов и проверяет 64 результата. SP5 проверяет отдельно, что
  исходный раннер опубликовал один узел и продолжение наследует цель.

В отдельной сборке GCC без санитайзеров семь наборов (backup, context,
control_block, dispatcher, runner, base, spawn_extra) прошли три
перемешанных запуска по 163 теста. Вторую сборку
`dispatcher_fixture` выполнили с `-U__SIZEOF_INT128__` для проверки
ветви с делением по модулю. Все 25 тестов прошли три раза с
`--gtest_shuffle`. Это проверка выбора ветви на GCC x86-64.

Для полных проверок выполнены `meson setup --reconfigure`, `meson compile`,
`meson test --suite ace --no-rebuild --print-errorlogs --num-processes 6`
и `ace_tests --gtest_shuffle --gtest_repeat=5` через
`tests/sanitized_test_runner.py`. На хосте доступны io_uring и loopback.
Ошибок, диагностик санитайзеров и пропусков нет.

| Профиль | Meson | Перемешанные GTests |
|---|---:|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 682/682 | 3330/3330 |
| GCC 16.2.1, TSan | 674/674 | 3330/3330 |
| Clang 23.1.7, ASan + UBSan + LSan | 675/675 | 3330/3330 |

## Локальный backup и прямой проброс исключений

На `ae46ad8` не прошли все девять новых проверок передачи исключений
из `base_fixture` и `compose_extra_fixture`. В итоговой сборке они проходят.
Проверены lazy и eager, void и типизированный результат, исключения до
и после приостановки, повторное ожидание и несколько уровней вложенности.
После `catch` родитель может вернуть результат либо продолжить с `co_yield`.

Отдельные проверки воспроизводили передачу роутера предыдущему потребителю
automaton и зависание при повторном `run()` из деструктора во время остановки.
Теперь роутер получает текущий потребитель, а повторный запуск отклоняется
через `std::logic_error`. Синхронные guards проверены при последнем
освобождении из другого потока и при исчерпанной арене. В проверке отложенной
задачи лимит восстанавливается после разрушения владельца до вызова `run()`.

В `base_fixture.reattach_cross_runner_migration` исходный раннер сначала
выполняется отдельно от целевого. До начала продолжения проверяется, что
память роутера уже вернулась в арену, хотя фрейм задачи ещё жив. Затем
32 пары переходов между работающими раннерами проверяют фактическое
возобновление на нужной стороне.

После `meson setup --reconfigure` для GCC и Clang и сборки Ninja во всех
трёх профилях выполнено `meson test --no-rebuild --suite ace --print-errorlogs -j 6`.
На хосте доступны io_uring и LeakSanitizer. Пропусков и ошибок нет.

| Профиль | Успешные проверки Meson |
|---|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 692/692 |
| Clang 23.1.7, ASan + UBSan + LSan | 685/685 |
| GCC 16.2.1, TSan | 684/684 |

Дополнительно в GCC с ASan, UBSan и LSan выполнено пять перемешанных
прогонов по 117 тестов из восьми наборов (585/585).

```bash
ace_tests --gtest_shuffle --gtest_random_seed=752 --gtest_repeat=5 \
  '--gtest_filter=backup_fixture.*:base_fixture.nested_*:compose_extra_fixture.nested_*:context_fixture.*:yield_fixture.*:runner_fixture.*:channel_fixture.*:dispatcher_fixture.shutdown_discards_queued_cleanup_before_runner_destruction'
```

Процент покрытия заново не измерялся.

## Размер кода async и schedule

В `arena_fixture.nested_frames_reuse_local_storage` сначала заполняются
общий слот и 16 позиций стека блоками по 112 байт без учёта заголовка.
Затем проверяется повторное использование цепочки из 17 блоков по 304 байта.
До изменения порядка вытеснения не совпали 16 адресов из 17. Сохранены
проверки отказа на границе лимита и освобождения всех ссылок при выходе
из потока.

В `control_block_fixture.handle_copy` проверены обмен с пустым дескриптором,
обмен с собой, обмен двух разных блоков и баланс ссылок после разрушения.
В `spawn_extra_fixture.direct_automaton_attachment_paths` перемещённый
источник уничтожается до передачи automaton раннеру. Проверяются обе
очереди и вся последовательность значений.

В `arena_fixture.channel_drain_cadence` дополнительно проверен возврат
блока после снижения лимита ниже оставшейся занятости. Целочисленное
отношение лимита к занятости равно нулю, поэтому проверка канала
должна произойти сразу. В `arena_fixture.typed_allocation_overflow`
проверены ещё две границы. Первая превышает максимальный размер с учётом
заголовка на байт, вторая — максимальный размер с учётом выравнивания
на байт. В обоих случаях ожидаются `std::bad_alloc` и нулевая занятость.

После сборки Ninja во всех трёх профилях выполнено
`meson test --no-rebuild --suite ace --print-errorlogs -j 6`.
На хосте доступны io_uring и LeakSanitizer. Пропусков и ошибок нет.

| Профиль | Успешные проверки Meson |
|---|---:|
| GCC 16.2.1, ASan + UBSan + LSan, ace_entry=true | 692/692 |
| Clang 23.1.7, ASan + UBSan + LSan | 685/685 |
| GCC 16.2.1, TSan | 684/684 |

В профиле GCC с ASan, UBSan и LSan также прошли пять перемешанных
запусков по 199 тестов из одиннадцати наборов (995/995).

```bash
ace_tests --gtest_shuffle --gtest_random_seed=752 --gtest_repeat=5 \
  '--gtest_filter=arena_fixture.*:control_block_fixture.*:spawn_extra_fixture.*:backup_fixture.*:base_fixture.nested_*:compose_extra_fixture.nested_*:context_fixture.*:yield_fixture.*:runner_fixture.*:channel_fixture.*:dispatcher_fixture.*'
```

Процент покрытия заново не измерялся.

## Очистка после перемещения async

`context_fixture.async_move_leaves_source_null` дополнительно проверяет
уничтожение источника до первого возобновления получателя. Единственная
копия токена живёт до освобождения фрейма. В
`context_fixture.empty_async_rejects_observation_and_await` проверяются
тип и сообщение исключения для пустого ожидания. В
`io_buffer_fixture.buffer_prepend_format` проверяется вставка с форматной
строкой и lvalue-аргументом перед уже записанными данными.

После сборки Ninja на Linux выполнено
`meson test --no-rebuild --suite ace --print-errorlogs -j 6`. Пройдены
692/692 в GCC 16.2.1 с ASan, UBSan, LSan и ace_entry, 685/685 в Clang
23.1.7 с ASan, UBSan, LSan и 684/684 в GCC с TSan. Пропусков нет.
В GCC с ASan дополнительно прошли пять перемешанных запусков по 254 теста.

```bash
ace_tests --gtest_shuffle --gtest_random_seed=752 --gtest_repeat=5 \
  '--gtest_filter=arena_fixture.*:io_buffer_fixture.*:spawn_fixture.*:control_block_fixture.*:spawn_extra_fixture.*:backup_fixture.*:base_fixture.nested_*:compose_extra_fixture.nested_*:context_fixture.*:yield_fixture.*:runner_fixture.*:channel_fixture.*:dispatcher_fixture.*'
```

Синтаксис размещения атрибутов также проверен Clang с целевой платформой
`x86_64-pc-windows-msvc`. Сборка всего ACE с MSVC не проводилась.

## Форматирование, публикация в канал и сравнительные измерения

- В `arena_fixture.cpp` две проверки при компиляции исключают совместное
  размещение счётчика удержаний с полями публикации возвратов в одной линии кэша.
- `io_buffer_fixture.format_boundaries_and_clone` проверяет число вызовов
  пользовательского форматтера, вставку с обеих сторон, встроенный NUL,
  длины 0, 1, 127, 128, 129 и 4096 байт, клонирование и сборку. На
  `d2216f0` короткая строка форматировалась дважды, что воспроизвело сбой
  новой проверки.
- `channel_extra_fixture.dynamic_send_completion_outlives_queue` проверяет
  передачу перемещаемых значений и время жизни завершённой операции.
  `channel_extra_fixture.immediate_pending_push_preserves_observer_and_failure`
  проверяет наблюдение за готовой операцией и отказ выделения памяти до
  публикации для обоих вариантов канала.
- Тест Meson `benchmarks.comparison` запускает шесть тестов Python без
  зависимости от Boost. Проверяются пересчёт единиц, исключение агрегатов,
  совпадение конфигураций и объёма работы, ошибки процесса и негодные выборки.
  Отдельный запуск — `python3 -B benchmarks/test_compare.py`.

На Linux команда `meson test --no-rebuild -C <build> --suite ace --print-errorlogs -j 6`
прошла в трёх сборках. GCC 16.2.1 с ASan, UBSan, LSan и ace_entry прошёл
695 из 695, Clang 23.1.7 с ASan, UBSan и LSan — 688 из 688, GCC с TSan —
687 из 687. В GCC с ASan прошли также пять запусков по 285 тестов.

```bash
ace_tests --gtest_shuffle --gtest_random_seed=752 --gtest_repeat=5 \
  '--gtest_filter=arena_fixture.*:io_buffer_fixture.*:spawn_fixture.*:control_block_fixture.*:spawn_extra_fixture.*:backup_fixture.*:base_fixture.nested_*:compose_extra_fixture.nested_*:context_fixture.*:yield_fixture.*:runner_fixture.*:channel_fixture.*:channel_extra_fixture.*:dispatcher_fixture.*'
```

## Точность колеса и передача задачи между раннерами

Прямые проверки RN26–RN32 используют `runner.attach()` и приостановку
реального узла через пользовательский роутер. Сроки передаются в
`wheel.advance(timestamp)` явно, без требования к тому, насколько быстро ОС
выполнит тест. На `a59022f` три первых проверки не прошли. В промежуточных
версиях RN29 обнаружил повторную выдачу отменённого узла, RN32 — повторный
учёт уже пройденных тиков при регистрации из деструктора. В итоговой версии
все семь прошли.

В первом полном прогоне Clang прежний `do_timer_on_runner_parallel_test`
потребовал, чтобы фактическая сумма миллисекунд обязательно превышала
заданную. Обе оказались равны 302500. Четыре раннера теперь проверяются
через успешный `reload()`, 1100 отдельных наблюдений и общую нижнюю
границу 500 мс. `check_timeouts` проверяет уникальность ID, исходный запрос
и фактическую длительность каждого ожидания в микросекундах.

Повтор команды `meson test --no-rebuild -C <build> --suite ace --print-errorlogs -j 6`
прошёл на Linux. GCC 16.2.1 с ASan, UBSan, LSan и ace_entry прошёл
702/702, Clang 23.1.7 с ASan, UBSan и LSan — 695/695, GCC с TSan — 694/694.
Дополнительно на GCC с ASan прошли 5 × 129 перемешанных тестов и 5 × 4
проверки на каждой из двух масок CPU. Маска с одним CPU проверяет поведение
двух раннеров при конкуренции за ядро.

```bash
ace_tests --gtest_shuffle --gtest_random_seed=752 --gtest_repeat=5 \
  '--gtest_filter=runner_fixture.*:dispatcher_fixture.*:timer_fixture.*:clock_initialization_fixture.*:service_fixture.*:queue_fixture.*:base_fixture.reattach*'
for mask in 3 2,3; do
  taskset -c "$mask" ace_tests --gtest_repeat=5 \
    '--gtest_filter=dispatcher_fixture.last_task_migration_completes_in_one_run:dispatcher_fixture.nested_migration_after_idle:runner_fixture.wake_epoch_survives_wait_registration:dispatcher_fixture.reattach_during_timeout'
done
```

### Массовые таймеры и пробуждение раннера

К исходному набору `39d10b0` добавлены 19 тестов GTest, из них девять в
`runner_fixture`, четыре в `dispatcher_fixture` и шесть в `timer_fixture`.
Дополнительно в Meson зарегистрирована отдельная проверка
`timer.wait_contract`. Негативные проверки воспроизводились до исправлений.

- При 129 готовых задачах во внешней очереди раннер сообщал, что остался
  один сервис. После первой порции из 128 задач спать всё ещё рано.
- Снятие последнего таймера оставляло подсказку для сна. При отмене
  деструктор роутера видел свою запись в колесе, а при истечении двух
  таймеров оба деструктора видели непустое колесо. После исправления
  последняя запись снимается до вызова деструктора.
- Раннее исключение нулевых ожиданий из маршрутизации в пробной реализации
  нарушило порядок продолжений у eager и вручную начатой корутины.
  Тесты требуют сохранения уступки без запуска часов.
- На исходных заголовках проверка `timer.wait_contract` останавливается
  в первом сценарии из-за отсутствия вызова системного таймера.
  На новых заголовках обычное ожидание и семь контролируемых ситуаций
  проходят в каждом профиле, в том числе при пяти повторениях отдельной цели.

Тесты T20 и T21 используют код `cancel_batch` из `benchmarks/timers_ace.h`.
Оба теста выявили, что прежняя реализация бенчмарка принимала ошибку
регистрации за успешную отмену. Теперь перед массовой отменой маркер
уступает очередь, и проверка замечает оба отказа. Повтор с тем же
объектом проходит без инъекции ошибки.

D27 на `ec30462` выявил преждевременное исполнение в 5 из 20 повторов с
GCC ASan. После исправления прошли все 20 повторов. В обеих сериях
LSan был выключен. Проверка утечек включена в полные прогоны ниже.
В отдельной диагностической сборке рабочий поток останавливался
между последним уменьшением нагрузки и завершением раунда. На `39d10b0`
и `ec30462` задание, отправленное после возврата, выполнялось до второго
`run()`. При проверке исправления поток продолжал исполнение при закрытии
допуска. Проверены 4096 циклов без дополнительной публикации и 4096 с
публикацией в момент закрытия на каждой из масок 0–11, 2,3 и 3. Все
24 576 циклов сохранили границу вызовов. В библиотеке нет диагностических
точек остановки.

В отдельном процессе Meson два сценария запуска проверяют инициализацию
диспетчера с нулевым числом раннеров и повторный вход четырёх отправителей
после ошибки конструктора. При общем запуске с перемешиванием singleton
мог быть создан ранее, поэтому для начальной инициализации нужны отдельные
процессы. В каждом профиле прошли 12 из 12 запусков следующей команды.

```bash
meson test --no-rebuild -C build-asan dispatcher_fixture.zero_initial_count_keeps_main_runner \
  dispatcher_fixture.failed_start_allows_concurrent_retry --repeat 6 -j 1
```

Выполнены `ninja -C <build>` и
`meson test --no-rebuild -C <build> --suite ace --print-errorlogs -j 6`.
На Linux с доступом к io_uring все профили прошли без пропусков.
Каждый исполняемый файл также прошёл все 704 теста GTest в одном процессе с
`--gtest_shuffle --gtest_random_seed=2612`.

| Компилятор и конфигурация | Meson | Перемешанный запуск |
|---|---:|---:|
| GCC 16.2.1, ASan, UBSan, LSan, `ace_entry=true` | 722/722 | 704/704 |
| Clang 23.1.7, ASan, UBSan, LSan | 715/715 | 704/704 |
| GCC 16.2.1, TSan | 714/714 | 704/704 |

В каждом профиле отдельно запущены два сценария завершения по 36 раз
при четырёх параллельных процессах. Все 72 проверки в каждом из трёх
профилей прошли.

```bash
meson test --no-rebuild -C build-asan --repeat 36 -j 4 \
  dispatcher_fixture.shutdown_discards_queued_cleanup_before_runner_destruction \
  dispatcher_fixture.submissions_between_runs_wait_for_next_run
```

Дополнительно с GCC ASan прошли пять прогонов по 177 перемешанных тестов и
5 × 8 проверок на каждой маске CPU. Первая маска заставляет отправителя и
получателя делить одно ядро. Вторая разрешает два физических ядра.

```bash
meson test -C build-asan --no-rebuild timer.wait_contract --repeat 5 -j 1
ace_tests --gtest_shuffle --gtest_random_seed=1267 --gtest_repeat=5 \
  '--gtest_filter=runner_fixture.*:dispatcher_fixture.*:timer_fixture.*:clock_initialization_fixture.*:service_fixture.*:queue_fixture.*:compose_extra_fixture.*:base_fixture.reattach*'
for mask in 3 2,3; do
  taskset -c "$mask" ace_tests --gtest_repeat=5 \
    '--gtest_filter=dispatcher_fixture.last_task_migration_completes_in_one_run:dispatcher_fixture.nested_migration_after_idle:runner_fixture.wake_epoch_survives_wait_registration:dispatcher_fixture.reattach_during_timeout:dispatcher_fixture.remote_work_during_timer_waits:runner_fixture.clock_wake_survives_pending_publication:runner_fixture.external_task_interrupts_clock_wait:dispatcher_fixture.submissions_between_runs_wait_for_next_run'
done
```

## Повторное использование узлов после перемешанных сроков

В `5e76a27` добавлены 10 проверок в `runner_fixture` и 5 в
`queue_fixture`. В `c99c6aa` воспроизводились четыре нарушения порядка
или принадлежности узлов. Их можно проверить одним фильтром.

```bash
ace_tests --gtest_filter='queue_fixture.full_drain_restores_slab_order:queue_fixture.detached_node_holds_slab_until_returned:queue_fixture.transferred_node_returns_to_original_slab:runner_fixture.wheel_mixed_expiry_restores_batch_locality'
```

Проверка колеса управляет временем через `advance()`. Она выдаёт 2 048
задач за 16 шагов, проверяет повторную выдачу адресов и порядок возврата
всех задач второй партии. На замедленной машине критерии остаются теми же.
Влияние порядка на время измеряется отдельно в `bm_pair_timer_churn`.

В `c444e69` проверка `local_returns_reuse_lifetime_references` трижды
чередует блоки на 112 и 5 000 байт по обе стороны границы пополнения
резерва. В `cached_chunk_and_concurrent_foreign_releases` владелец
возвращает 151 блок локально, два других потока могут вернуть по одному
блоку одновременно с его завершением, а третий блок удерживает арену до
завершения потока. В `late_tls_return_does_not_repopulate_retired_cache`
проверяются 12 сочетаний размера исходного блока, дополнительного
выделения в деструкторе TLS и наличия внешнего держателя. Если арена
в этот момент снова резервирует 64 ссылки, тест обнаруживает оставшиеся
системные блоки после возврата последнего выделения.

Проверки сборки `c444e69` до отдельного исправления отладочных счётчиков PMR

| Профиль | Meson, `--suite ace -j 6` | GTest в одном процессе, seed 2712 |
|---|---:|---:|
| GCC 16.2.1, ASan, UBSan, LSan, `ace_entry=true` | 738/738 | 720/720 |
| Clang 23.1.7, ASan, UBSan, LSan | 731/731 | 720/720 |
| GCC 16.2.1, TSan | 730/730 | 720/720 |

Для каждого профиля дополнительно прошли 72 проверки остановки и следующего
запуска, 12 проверок запуска диспетчера и 5 запусков `timer.wait_contract`.
Каждый профиль также прошёл 5 × 31 тест арены с перемешиванием от seed 2716.
Те же проверки прошли с GCC и Clang в отдельных сборках без санитайзеров.
С GCC ASan прошли 5 × 192 проверки с перемешиванием от seed 2713 и 5 × 8
на каждой из масок CPU 3 и 2,3. Группы и фильтры для двух последних серий
совпадают с командами выше. Каждый из пяти заголовков `async.h`,
`task_nodes.h`, `runner.h`, `clock.h` и `ace.h` также проверен первым
в отдельной единице трансляции с GCC и Clang.

Восемь проверок постановки и повторного запуска задач прошли десять
повторов с начальным seed 2715. Они охватывают локальный приоритет,
внешний FIFO, проверку нагрузки, сохранение заранее установленного роутера
и отказ постановки.

Четыре проверки свойств `slab_mempool<int>` выявляли неявное копирование
в `c99c6aa` и `a8cd27b`. Включая присваивание и создание из rvalue, каждый
путь дублировал указатели на одни и те же блоки памяти. Запрет проверяется
в `tests/testing_toolkit_contract.cpp` с `NDEBUG` и без него. Возможность
перемещать очереди и сохранять привязку узлов к исходному пулу проверяют
`queue_move_outlives_source` и `transferred_node_returns_to_original_slab`.

## Отказ выделения памяти для пула арены

В `19a2d25` добавлен `arena_fixture.failed_pool_allocation_preserves_accounting`.
В свежем потоке он направляет следующий запрос пула в
`std::pmr::null_memory_resource()`. Инъекция срабатывает на настоящем
вызове `allocate()` родительского ресурса, поэтому тест различает учёт
до и после получения памяти. Обычная проверка лимита срабатывает раньше
этого вызова и не воспроизводит дефект.

При прежнем порядке операций и той же инъекции оба компилятора показали
рост `pool_held_bytes` с 528 до 2 456 и `live_system_chunks` с 1 до 2.
После выхода потока оставался один фиктивный блок. Эти значения зависят
от реализации PMR. Тест сравнивает счётчики с исходным снимком, проверяет
повторное выделение 112 байт, освобождение и итог после завершения потока.
`tests/testing_toolkit_contract.cpp` проверяет отсутствие метода инъекции
в арене с `NDEBUG`.

После исправления `meson test --no-rebuild --suite ace -j 6` завершился
с результатами 739/739 в GCC с ASan, UBSan, LSan и `ace_entry=true`,
732/732 в Clang с ASan, UBSan, LSan и 731/731 в GCC с TSan. В каждом
профиле прошли 721 тест GTest в одном процессе с seed 2712 и 5 × 32
теста арены с начальным seed 2716. Оба компилятора также прошли 5 × 32
без санитайзеров. В восьми релизных программах по сравнению с `c444e69`
все байты вне таблицы строк символов ELF совпали.

## Готовые таймеры при непрерывной постановке задач

В `1101de0` проверки RN42–RN44 используют настоящие приостановленные
задачи и явное продвижение колеса. Момент выдачи задаёт сервисная
корутина. Тесты сверяют порядок маркеров и позиции опросов, поэтому
не зависят от скорости машины. На `19a2d25` RN42 обнаруживает прежнее
чередование групп по 16 даже после массовой выдачи таймеров.

Ранний вариант переключения сокращал первый ход после повторного
заполнения внешней очереди. RN43 воспроизвёл это при остатке в одну
и в шесть задач. После исправления RN44 выявил похожий эффект при
исчерпании локальной очереди. В обоих вариантах RN44, с 8 и с 16
таймерами, локальный маркер должен дождаться следующего обычного
переключения после 48 извлечений. Три проверки и
`channel_fixture.do_dynamic_channel_on_runner_test` вместе прошли
100 повторов на CPU 3 с перемешиванием от seed 2718. Вместе с восемью
проверками постановки и возврата задач прошли ещё десять повторов
от seed 2715.

## Компактные узлы таймеров и возврат малых блоков

В `1101de0` отдельный указатель на исходный пул увеличивал узел с 48 до
56 байт. CL5 воспроизвёл рост на GCC и Clang. В `9d7a85e` слот замыкает
список таймеров на собственное служебное звено. Проверки CL5–CL7 и AR24
прошли на обоих компиляторах. Они охватывают перенос пустой и заполненной
очереди, снятие первого, среднего, последнего и единственного узла,
повторную отмену, перенос между пулами, повторное конструирование во
внешнем хранилище и вытеснение блоков трёх малых размеров.
На x86-64 размер `timer_node` равен 48 байтам. После выделения общего
обработчика снятия таймера в `5cbcb4c` проверены 12 вариантов порядка
подключения заголовков, включая `ace/futures/timeout.h` первым на GCC и Clang.

Во всех трёх сборках `meson test --no-rebuild --suite ace -j 6`
завершился без ошибок и пропусков. Столбец последнего запуска показывает
результат отдельного процесса `ace_tests --gtest_shuffle --gtest_random_seed=2712`.

| Сборка для `9d7a85e` и `5cbcb4c` | Meson | Все GTest в одном процессе |
|---|---:|---:|
| GCC 16.2.1, ASan, UBSan, LSan, `ace_entry=true` | 746/746 | 728/728 |
| Clang 23.1.7, ASan, UBSan, LSan | 739/739 | 728/728 |
| GCC 16.2.1, TSan | 738/738 | 728/728 |

В каждом профиле повторены 33 теста арены по пять раз, 72 запуска
на завершение диспетчера, 12 на повторный старт и пять запусков
`timer.wait_contract`. С GCC и ASan также прошли пять перемешанных
запусков 198 связанных проверок и по пять запусков восьми тестов миграции
и пробуждения на CPU 3 и на паре CPU 2, 3. Четыре проверки порядка
возврата и повторной выдачи узлов воспроизвели дефект на `c99c6aa`
и прошли на `9d7a85e`.

## Повторное использование малых блоков и ожидание часов после `75b9cad`

На исходных заголовках `run_yields_after_lone_deadline_poll` за один
раунд исчерпал оба опроса тестового сервиса. В
`small_burst_reuses_chunks_before_foreign_return` порядок выдачи
128 блоков после 129 возвратов отличался от LIFO. Публикация до
блокировки не изменяла тестовое слово ожидания. В промежуточной версии
с futex без проверки slack сценарий `large timer slack` завершился
ошибкой `timed-wait path was not exercised`. После проверки
`PR_GET_TIMERSLACK` раннер при большом slack использует точный таймер.

Расширены проверки завершения владельца при параллельном возврате
блоков, публикации работы из опроса сервиса и прерывания реального
ожидания на futex. Для последнего теста допустимы пробуждение в ядре
и `EAGAIN` при более ранней публикации. Тайм-аут в 2 с служит защитой
от зависания. Он не задаёт целевую задержку.

Локальная копия Nukes использовала `225db68`. Дерево файлов сверено
через `diff -qr` с распакованным `7fe452b` после применения
`subprojects/packagefiles/nukes-brainstorm.patch`. Содержимое совпало
после исключения метаданных Git и Meson.

| Профиль | `meson test --no-rebuild --suite ace -j6` | `ace_tests --gtest_shuffle --gtest_random_seed=2712` |
|---|---:|---:|
| GCC 16.2.1, ASan, UBSan, LSan, `ace_entry=true` | 751/751 | 733/733 |
| Clang 23.1.7, ASan, UBSan, LSan | 744/744 | 733/733 |
| GCC 16.2.1, TSan | 743/743 | 733/733 |

В каждом профиле прошли пять перемешанных запусков 99 проверок с
начальным seed 1207 по фильтру
`arena_fixture.*:runner_fixture.*:dispatcher_fixture.remote_work_during_timer_waits`
и пять повторов `timer.wait_contract` через
`meson test --no-rebuild timer.wait_contract --repeat 5 -j1`.
В `python3 -B benchmarks/test_compare.py`
прошли все 13 тестов.

## Проверка прикладных нагрузок, 2026-12-30

Четыре проверки `tests/workload_fixture.cpp` не требуют Boost. Они проверяют
работу протокола с фрагментами по 3 и 5 байт, переход через границу сегментов,
короткие чтения файла, искажение заголовка и тела, преждевременный EOF,
перестановку всех блоков при разных глубинах, точность гистограммы и отказ
от неполного набора наблюдений. В `benchmarks/test_compare.py` добавлены
проверки пропускной способности, перцентилей и счётчиков всех восьми сценариев.

- `python3 -B benchmarks/test_compare.py` прошёл 15/15.
- GCC 16.2.1 с ASan, UBSan, LSan и `ace_entry=true`, команда
  `meson test --no-rebuild -C /tmp/ace-post75/gcc --suite ace --print-errorlogs -j6`
  прошла 755/755. В том же каталоге `ace_tests --gtest_shuffle --gtest_random_seed=3012`
  через `sanitized_test_runner.py` прошёл 737/737.
- Три новые цели под GCC с ASan, UBSan и LSan прошли по два повтора
  `--benchmark_min_time=1x` для 22, 22 и 14 конфигураций. В release-сборке
  Clang 23.1.7 прошёл один повтор всех 58 конфигураций. JSON проверены
  функцией `compare.observations`.
- Отдельная проверка с заполненным каналом Asio ёмкости 1 воспроизвела
  оставшуюся отправку после `close()`. С `cancel()` перед закрытием
  обработчик получил ошибку и цикл завершился. В диагностических копиях
  `transactions_asio.cpp` исключение до установки проигрывающего таймера
  в каждом из режимов `deadline` привело к ожидаемому отказу от измерения.
  Эти проверки с инъекцией ошибок проводились отдельно от основного набора.
- Doxygen с выводом в отдельный каталог завершился без предупреждений.

## Ожидание последовательных чтений и отправка сегментов, 2026-12-30

- В `timer.wait_contract` два вызова `read_query` работают на управляемом
  кольце. Обёртка `nanosleep` выдаёт первый CQE при достижении 1 024 мкс
  простоя. Следующее чтение начинается в том же раунде. Проверяется
  запрошенная пауза после новых пустых опросов, без порога на реальное
  время. На `a26b940` она оставалась 1 024 мкс, после исправления 1 мкс.
  Использованная libstdc++ реализует `sleep_for` через `nanosleep`.
  Цель собирается с `b_ndebug=false` для доступа к тестовому кольцу.
- `kernel_storage_fixture.scatter_send_respects_zero_copy_request`
  проверяет два iovec, код операции, адрес сообщения, флаг `MSG_NOSIGNAL`,
  короткую запись через границу сегментов, момент возврата результата
  и терминальную ошибку `-EPIPE` для обоих режимов. На исходных заголовках
  при обычной отправке наблюдался `IORING_OP_SENDMSG_ZC` вместо `IORING_OP_SENDMSG`.
- GCC 16.2.1, ASan, UBSan, LSan, `ace_entry=true`.
  `meson test -C /tmp/ace-post75/gcc --no-rebuild --suite ace --print-errorlogs -j6`
  прошёл 756/756. Перемешанный запуск через `sanitized_test_runner.py`
  с `--gtest_shuffle --gtest_random_seed=3012` прошёл 738/738.
  Обе регрессии прошли ещё по пять отдельных запусков на GCC.
  На Clang 23.1.7 с санитайзерами `timer.wait_contract` прошёл 5/5.
  `python3 -B benchmarks/test_compare.py` прошёл 15/15.
- Дополнительная проверка с одним потоком исполнения на раннер и привязкой
  всего процесса к CPU 2,3 прошла пять раз для 1, 2 и 8 раннеров.
  Каждый раннер одновременно выполнял 2 048 последовательных чтений
  по 4 КиБ и 12 ожиданий по 1 мс. Всего проверены 112 640 чтений и
  660 таймеров без раннего срабатывания. На каждом раннере таймер успевал
  сработать во время обработки цепочки чтений.
- В диагностической сборке с явным `MSG_ZEROCOPY` все четыре конфигурации
  TCP с двумя сегментами прошли по два повтора. В release-сборке Clang
  с `--benchmark_min_time=1x --benchmark_repetitions=2` прошли 22
  конфигурации ACE, 22 Asio и 14 Asio с io_uring. JSON повторно
  проверены анализатором `compare.observations`.
- Doxygen с отдельным каталогом вывода завершился без предупреждений.

## 2026-12-30. Обработка завершений при пустой SQ

В `kernel_storage_fixture` добавлены четыре теста. Три проверки
`cooperative_ring_*` используют debug-инициализатор. Они проверяют
запрос обоих флагов, очистку структур при повторе после `-EINVAL`,
сохранение кода второй ошибки и отсутствие повтора при `-EPERM`.
До изменения инициализатора все три упали на отсутствии флагов.
После правки прошли 3/3. При выходе fixture восстанавливает стандартный
инициализатор, как и остальные проверки с `kernel_ring_fixture`.
Реального старого ядра в этом прогоне не было.

`delayed_read_completes_without_new_submissions` использует настоящий
pipe. Второй поток пишет только после отправки чтения в ядро. Владелец
кольца проверяет получение ровно одного результата до `join()`, поскольку
ожидание потока само может выполнить отложенную работу при выходе
из ядра. Новых SQE после чтения нет. Пять отдельных запусков прошли.

- GCC 16.2.1, ASan, UBSan и LSan, `ace_entry=true`.
  `meson test -C <gcc> --no-rebuild --suite ace --print-errorlogs -j6`
  прошёл 760/760 без пропусков. Прогон, начатый до добавления теста pipe,
  выявил несовпадение списка тестов и бинарника. Итоговый прогон выполнен
  после пересборки. В одном процессе через `sanitized_test_runner.py`
  с `--gtest_shuffle --gtest_random_seed=3012` прошли 742/742.
- `python3 -B discover_tests.py discover tests/*_fixture.cpp` вернул
  742 имени, `python3 -B benchmarks/test_compare.py` прошёл 15/15.
  Doxygen не выдал предупреждений.
- `timer.wait_contract` прошёл по пять раз с GCC и Clang.
  `scatter_send_respects_zero_copy_request` с GCC прошёл пять раз.
  В дополнительной проверке на 1, 2 и 8 раннерах каждый раннер
  прочёл 2 048 блоков по 4 КиБ с проверкой данных и обработал
  12 таймеров. Выполнено пять серий. В Clang release при двух
  повторах по одной партии проверены данные 22 конфигураций ACE,
  22 Asio с epoll и 14 Asio с io_uring.
- При одновременной сборке `timer_post` отверг партию с отправкой
  вне окна таймера, хотя Meson вернул успех. Результат отброшен.
  Последовательный повтор `meson test -C build-bench --benchmark
  --no-rebuild -j1 --print-errorlogs` без сборки прошёл 8/8.
  В выводе проверены 245 конфигураций без ошибок и пропусков.

## 2026-12-30. Пустой запуск, пробуждение и режим единственного отправителя

Добавлен `dispatcher_fixture.single_runner_idle_cycles_preserve_external_wakeup`.
Он проверяет запрет вложенного `run()`, несколько пустых запусков
с припаркованным читателем, отказ сменить число раннеров и последующую
публикацию из другого потока. До очередного запуска читатель остаётся
в очереди, а после двух запусков значение доставлено ровно один раз.
Затем проверяется переход к двум раннерам. Этот контракт проходил и до
оптимизации. Её эффект измеряется на `bm_repeated_short_run` и
`bm_channel_cancel_storm`.

В `kernel_storage_fixture` добавлен `cooperative_ring_keeps_supported_flags`
и расширены проверки остальных исходов инициализации. До изменения
`kernelic.h` обе проверки повторной инициализации упали на первом наборе
флагов. Проверены три варианта успешной инициализации, очистка структур
и сохранение ошибки на каждой ступени. Отказы старых ядер имитировались
отладочным инициализатором. Реального прогона на старом ядре не было.

- GCC 16.2.1, ASan, UBSan и LSan, `ace_entry=true`.
  Диспетчер и три проверки инициализации с `--repeat 3` прошли 12/12.
  `meson test -C <gcc> --no-rebuild --suite ace --print-errorlogs -j6`
  прошёл 762/762 без пропусков. В одном процессе через
  `tests/sanitized_test_runner.py` с `--gtest_shuffle --gtest_random_seed=3012`
  прошли 744/744.
- `python3 -B discover_tests.py discover tests/*_fixture.cpp` вернул
  744 имени. `python3 -B benchmarks/test_compare.py` прошёл 15/15.
  Doxygen не выдал предупреждений.
- `timer.wait_contract` прошёл по пять раз с GCC и Clang.
  `scatter_send_respects_zero_copy_request` прошёл пять раз с GCC.
  При совместной нагрузке чтением и таймерами на 1, 2 и 8 раннерах
  выполнено пять серий по 2 048 чтений и 12 таймеров на раннер.
  На Clang release при двух повторах по одной партии проверены данные
  22 конфигураций ACE, 22 Asio с epoll и 14 Asio с io_uring.
- `meson test -C build-bench --benchmark --no-rebuild -j1 --print-errorlogs`
  прошёл 8/8. В выводе всех целей проверено наличие 245 конфигураций
  без `ERROR OCCURRED` и `SKIPPED`.

После ревью дополнено пояснение проверок публикации и повторного запуска
в тесте диспетчера. После пересборки этот тест прошёл ещё 3/3 раза.
