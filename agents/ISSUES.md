# ACE Framework - Issues and Technical Debt

Дата актуализации: 2026-09-25.

Этот файл хранит техническую историю известных багов, TODO, нестабильностей
и ограничений ACE. Идентификаторы B/T сохранены для сопоставления с кодом,
тестами и Git. Старые записи описывают состояние на указанную дату; поздние
исправления и пересмотренные решения приведены ниже.

## Использование технической истории

Перед исправлением сопоставить описание с текущей реализацией и тестами.
При исправлении сообщить пользователю причину, решение, регресс-тест и результаты
проверок. Долговременные ограничения дополнять здесь или в `INDEX.md`.
Методика тестирования и измерений находится в `TESTING.md` и `BENCHMARKS.md`.
Отдельные описания выполненных задач удалены; их история доступна в Git.

## Архив записей

### B85. LSan leak после успешного automaton OR regression

- **Статус:** Решено (2026-09-25); отдельный план утверждён пользователем.
- **Приоритет:** Высокий.
- **Файлы:** `include/ace/core/async.h`, `include/ace/core/runner.h`,
  `include/ace/core/async_handle.h`, `tests/yield_fixture.cpp`,
  `tests/cross_mechanic_fixture.cpp`,
  `or_ping_automaton_loop_no_value_loss`; allocation stack проходит через
  `include/ace/core/arena.h` (`nukes_node_arena::allocate`) и Nukes dynamic nodes.
- **Симптом:** GTest assertions проходят, но после teardown LeakSanitizer
  сообщает 355 bytes в пяти allocations (213 direct + 142 indirect).
  Полный Clang ASan+LSan suite: 363 OK / 1 FAIL. Одновременно выполнялся
  полный TSan suite, прошедший 363/363.
- **Причина:** `promise_router::cancel_yield()` сбрасывал owning waiter node
  без возврата runner-у. Связь с membership failure B82 не доказана:
  здесь membership assertion прошёл, сбой обнаружен только LSan.
- **Проверка:** `/tmp/ace-b84-host-clang-tests.log`; повторить ASan+LSan
  `cross_mechanic_fixture.or_ping_automaton_loop_no_value_loss`, затем полный
  suite без параллельной нагрузки. Не отключать leak detection для обхода.
- **Объём:** отдельный утверждённый план B85: yield-waiter cancellation,
  публичные lifetime regressions, sanitizer-проверки и BM18.
- **Расследование по разрешению пользователя:** отдельные 500 повторов
  существующего теста без параллельной нагрузки проходят assertions, но LSan
  подтверждает 2059 bytes в 29 allocations (`/tmp/ace-b85-isolated-repeat.log`).
  Последовательный повтор полного ASan+LSan suite прошёл 364/364; это не
  отменяет воспроизведённый leak. Найден путь потери ownership:
  `async_handle.h` ping/join router cancellation вызывает `cancel_yield()`,
  а `async.h` сбрасывает `_yield_waiter` без возврата suspended node runner-у.
  OR observer allocation stack соответствует потерянным узлам. Два новых
  regression через публичный API детерминированно воспроизвели
  неосвобождённые coroutine frames и 142 leaked bytes в двух allocations.
- **Решение:** `cancel_yield()` очищает регистрацию и возвращает сохранённый
  node через `runner::reattach()`; определение перенесено в `runner.h`.
  Повторная отмена не публикует node повторно, next yield не потребляется,
  automaton не отменяется.
- **Регресс-тесты:** `yield_fixture.cancel_pending_ping_releases_waiter` и
  `cancel_pending_join_releases_waiter`: destroyed exactly once, no resume,
  повторная отмена, сохранение yield и terminal value.
- **Проверка после исправления:** 500/500 повторов исходного OR regression с
  обязательным LSan без утечек; связанные 66 tests × 20 shuffle repeats —
  1320/1320 под ASan+LSan и 1320/1320 под TSan. Полные host suites:
  ASan+LSan 366/366, TSan 365/365. Логи `/tmp/ace-b85-*.log`.
  BM18 обычного ping: median CPU 5.509 → 5.549 ms (+0.7%, в пределах
  межсерийного разброса); детали и ограничения в `agents/BENCHMARKS.md`.

### B84. Timer tolerance test единично превышает верхнюю границу под TSan

- **Статус:** Решено 2026-09-25; исправлен контракт теста, production timers не менялись.
- **Приоритет:** Средний.
- **Файл:** `tests/timer_fixture.cpp:208`, `do_timer_on_runner_test`.
- **Симптом:** в 18-м shuffled повторе (seed 544) elapsed 707971 us для
  requested 450000 us превысил предел requested + 100000 us. Остальные 719
  проверок набора прошли; полный TSan suite — 363/363. Сообщения о data race нет.
- **Условия и гипотеза:** одновременно выполнялись другие sanitizer suites;
  влияние CPU scheduling/load возможно, но причина и связь с B45 не установлены.
  Лог: `/tmp/ace-b45-tsan-shuffle.log`.
- **Проверка:** повторить исходный filter queue/timer/clock initialization с
  `--gtest_shuffle --gtest_random_seed=527 --gtest_repeat=20` без параллельной
  нагрузки, при необходимости сравнить baseline. Не ослаблять временной допуск
  без установления причины и отдельного согласования.
- **Объём:** после расследования пользователь отдельно утвердил исправление
  `do_timer_on_runner_test`, без изменения production timers.
- **Дополнительное расследование:** пользователь разрешил исследование B84.
  Последовательный повтор исходного TSan filter прошёл 720/720. Управляемая
  остановка только тестового процесса на 750 ms после старта таймеров
  детерминированно воспроизводит failure верхней границы (elapsed около 850 ms),
  без сообщений sanitizer: `/tmp/ace-b84-controlled-pause.log`.
  README явно не гарантирует hard upper bound при scheduler load; это
  подтверждает несоответствие assertion контракту, но не устанавливает точную
  причину исходного 707971 us выброса.
- **Решение:** убрана не гарантированная контрактом верхняя граница 100 ms;
  нижняя граница теперь вычисляется из исходной duration по ID. Добавлены
  проверки соответствия reported duration, отсутствия повторных и пропущенных
  ID. Существующий 30-секундный Meson process timeout сохранён.
- **Проверка:** прежний тест падал с SIGSTOP 750 ms; изменённый проходит тот же
  эксперимент (850 ms, exit 0). ASan+LSan и TSan shuffled filter — по 720/720;
  полный TSan — 363/363, повторный полный ASan+LSan — 364/364. Первый полный
  ASan+LSan дал 363/364 из-за отдельно зарегистрированного leak B85.
  Подробности и логи в `agents/TESTING.md`.

### B81. Arena frame-accounting test зависит от предыдущих dispatcher tests

- **Статус:** Решено 2026-09-22.
- **Приоритет:** Средний.
- **Файл:** `tests/arena_fixture.cpp`, `promise_traits_uses_arena`.
- **Симптом:** shuffled запуск после dispatcher tests сравнивает 352 bytes
  после allocation с 1168 bytes до allocation и падает на `EXPECT_GT`.
- **Причина:** baseline snapshot берётся на общем owner arena с отложенными
  foreign releases; следующая allocation может сначала списать эти releases.
  Проверка требовала изолированной arena, как остальные accounting tests.
- **Решение:** `promise_traits_uses_arena` выполняет все прежние assertions в
  `on_fresh_arena`; его baseline больше не включает освобождения предыдущих тестов.
- **Регресс-тест:** `arena_fixture.promise_traits_uses_arena` в перемешанном
  наборе с `dispatcher_fixture.*`.
- **Проверка до исправления:** воспроизведено на неизменённом ACE `e09db55` под GCC TSan:
  `--gtest_filter=arena_fixture.*:dispatcher_fixture.* --gtest_shuffle
  --gtest_random_seed=527 --gtest_repeat=20`; прежняя версия также падала
  под ASan/UBSan и TSan.
- **Проверка после исправления:** тот же набор из 38 тестов прошёл 20 shuffled
  повторов (760/760) с Clang 22 AddressSanitizer и GCC 16 ThreadSanitizer.
  Test expectations сохранены. Под ptrace LSan недоступен, поэтому ASan-прогон
  выполнен через штатный `sanitized_test_runner.py` без leak detection.

### B82. Нестабильное membership assertion в automaton OR regression

- **Статус:** Исследуется; связь с B80 не установлена.
- **Приоритет:** Средний.
- **Файл:** `tests/cross_mechanic_fixture.cpp`,
  `or_ping_automaton_loop_no_value_loss` / `race_automaton_pings`.
- **Симптом:** полный GCC TSan suite один раз получил восемь значений,
  не покрывающих ожидаемое множество; `expected.empty()` == false.
  Санитайзер не сообщил data race. В этот момент параллельно шли другие сборки.
- **Проверка:** `/tmp/ace-toolkit-tsan-tests.log`; отдельные 100 повторов
  текущей версии и 1000 повторов baseline `e09db55` прошли. Повторный полный
  TSan suite без параллельных сборок прошёл 351/351. Причина не установлена;
  единичный сбой не считается устранённым.
- **Объём:** по решению пользователя оставлено отдельной задачей; дальнейшее
  расследование и исправление не выполнялись.

### B83. Release toolkit contract не компилируется при `NDEBUG`

- **Статус:** Решено 2026-09-25.
- **Приоритет:** Высокий.
- **Файлы:** `include/ace/core/arena.h`, `include/ace/core/dispatcher.h`,
  `include/ace/core/tools/queue.h`, `include/ace/services/clock.h`;
  `tests/testing_toolkit_contract.cpp` обнаруживает ошибку.
- **Симптом:** сборка `ace_testing_toolkit_release` с `-DNDEBUG` завершается
  ошибками `no member named` / `not declared in this scope` для debug-only
  hooks и counters. Полный Meson suite не доходит до запуска тестов.
- **Причина:** обращения к полям отсутствующего в release `debug_tools`
  остаются некорректными при проверке тела `if constexpr (is_debug)`;
  Clang 22 и GCC 16 воспроизводят ошибку.
- **Проверка до исправления:** `meson test -C build --suite ace --print-errorlogs
  --num-processes 4` и аналогичная команда для `build-tsan` останавливаются
  на compile target `ace_testing_toolkit_release` (exit 125).
- **Решение:** обращения к optional members сделаны template-dependent внутри
  generic lambdas по существующему образцу kernel controller. Release bases
  остаются пустыми, accounting helpers отсутствуют; debug hooks/counters,
  порядок операций и arena cross-thread release protocol сохранены.
- **Регресс-тест:** `tests/testing_toolkit_contract.cpp` собирается в debug и
  release при `-O0`; дополнен восемью concepts/assertions для отсутствия
  accounting helpers в release. До исправления release compilation падала
  на Clang 22 и GCC 16; после исправления оба режима проходят.
- **Проверка после исправления:** Clang ASan+LSan — 359/359, GCC TSan — 358/358
  вне песочницы с доступным `io_uring`; связанные 71 GTests прошли по 10 shuffle
  повторов под ASan и TSan. `nm -C` для обоих compiler profiles: восемь
  hook/counter storage symbols в debug, ноль в release `-O0`. Подробности и
  первоначальные ограничения sandbox-прогонов — в `agents/TESTING.md`.

### B80. Test-only hooks и диагностические counters присутствовали в release

- **Статус:** Решено 2026-09-22.
- **Приоритет:** Средний.
- **Файлы:** `core/dispatcher.h`, `core/traits/service.h`, `core/tools/queue.h`,
  `core/arena.h`, `services/clock.h`, `services/kernelic.h` под `include/ace/`.
- **Симптом:** fault-injection setters/TLS callbacks доступны при NDEBUG;
  `nukes_node_arena` выполняет diagnostic atomic RMW на каждом allocate/free,
  `arena` сохраняет статистический API и global counter в release.
- **Решение:** восемь named toolkits наследуют общий CRTP
  `core::tools::testing_mixin<derived_t>` из `core/tools/testing_toolkit.h`.
  Его закрытый consteval `select_tools()` выбирает тип через глобальный
  is_debug, а публичный `debug_tools` используется в наследовании владельцев.
  `std::type_identity` позволяет выбрать неполный CRTP type без construction;
  release получает пустой тип.
  Поля и методы перенесены в toolkit, обращения к ним compile-time conditional.
  Production ownership/cadence/error state сохранён. Debug hook scoping не
  меняется: slab общий per-thread, service отдельный per-specialization/thread.
- **Проверка:** debug/release standalone contracts, два GTests scope/isolation,
  существующие fault-injection/arena regressions, полные sanitizer suites и
  повторные allocator/scheduler benchmarks; результаты — в TESTING/BENCHMARKS.

### B11. `cutex::proxy::~proxy()` бросает из `noexcept`-деструктора

- **Статус:** Решено; контракт проверен 2026-09-21.
- **Приоритет:** Низкий.
- **Файл:** `include/ace/futures/cutex.h` (`cutex::proxy::~proxy`).
- **Исходный симптом:** при `isolate()`-захвате без ручного `release()` деструктор
  бросал `std::logic_error` из неявного `noexcept`, вызывая `std::terminate()`.
- **Решение:** деструктор явно объявлен `noexcept(false)`, сначала освобождает
  cutex, затем сообщает о пропущенном ручном `release()`. Этот существующий
  контракт сохранён и закреплён регресс-тестом; release после `isolate()` обязателен.
- **Ограничение:** ошибка misuse при раскрутке другого исключения по-прежнему
  может вызвать `std::terminate`; тест подтверждает catchable diagnostic при
  обычном выходе из scope, а не разрешает пропускать release при unwinding.
- **Проверка:** `cutex_fixture.missing_isolate_release_is_catchable_and_unlocks`
  перехватывает `std::logic_error` внутри корутины и повторно захватывает mutex.
  Прошёл в полном Clang 22 ASan+UBSan/LSan suite и десяти shuffled повторах.

### B13. Lambda-coroutine повреждает захваты при `observe()`

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файлы:** coroutine frame/control block в `include/ace/core/async.h` и
  `include/ace/core/traits/promise.h`; текущие нарушения также находились в
  `tests/`, `benchmarks/` и прежних README examples.
- **Симптом:** `observe()` до `schedule()`/`spawn()` у coroutine lambda может
  повредить захваченные ссылки; ASan сообщает heap-use-after-free или
  stack-use-after-scope. Проблема также затрагивает task payload в
  `backup`/`insure`.
- **Подтверждённая корневая причина:**
  `promise_traits::operator new()` выделяет `[control_block][coroutine frame]`,
  конструирует `control_block` по адресу `ptr`, но записывает `_frame_size` через
  `static_cast<control_block*>(mem_ptr)`, где `mem_ptr = ptr +
  control_block_size`. Таким образом запись попадает в начало coroutine frame, а
  не в prefix block. Последующая инициализация promise может замаскировать
  повреждение; layout coroutine lambda делает его наблюдаемым на захватах.
- **Ложноположительный прежний тест:**
  `promise_traits_fixture.operator_new_layout` проверял, что `_frame_size` в
  настоящем prefix block равен нулю после eager completion. Именно ноль там и
  оставался из-за ошибочной записи в frame, поэтому тест проходил при наличии
  дефекта и не защищал заявленный layout.
- **Решение:** `promise_traits::operator new()` теперь записывает `_frame_size`
  через указатель на сконструированный prefix block. Значение содержит точный
  полный размер `[control_block][coroutine frame]`, остаётся immutable до
  деаллокации и не используется как старый disown marker. `prefetch()` обходит
  allocation byte offsets с шагом cache line вместо арифметики
  `control_block*`. Intrusive layout и refcount lifecycle уточнены в Doxygen.
- **Регресс-тесты:** `promise_traits_fixture.operator_new_layout` проверяет
  точный ненулевой размер; `operator_new_preserves_frame_canary` падает при
  записи metadata в frame; `observe_preserves_named_coroutine_arguments`,
  `observe_preserves_lambda_coroutine_captures` и
  `observed_lambda_coroutine_cancels_safely` проверяют named baseline и
  lambda-coroutines с value/reference captures при completion и cancellation.
- **API/documentation:** blanket-запрет coroutine lambdas снят из `README.md`,
  `agents/INDEX.md` и `AGENTS.md`. Остаётся стандартное lifetime-требование C++:
  capturing closure обязан жить до completion/cancellation возвращённой
  корутины; немедленный вызов временного capturing closure не получает
  дополнительного lifetime от ACE.
- **Проверка:** pre-fix exact-size и canary regressions падали на Clang 22 +
  ASan. После исправления пять B13 regressions и `async_prefetch` прошли 6/6 на
  GCC 16 и Clang 22 с ASan; весь `promise_traits_fixture` прошёл 20 shuffle
  iterations на каждом compiler. ASan+UBSan recover-прогоны также дали 6/6,
  но clean UBSan остаётся заблокирован dependency issue B68. Полный GCC/ASan
  suite дал 253/297: 43 известных B38 null-ring failures и один B29 failure,
  без B13 regressions.

### B14. Повторный полный suite сохраняет глобальное состояние

- **Статус:** Открыто.
- **Приоритет:** Средний.
- **Область:** timer, trace и dispatcher state между повторениями одного процесса.
- **Симптом:** отдельные процессы Meson и shuffle-прогоны стабильны, но repeated
  suite в одном процессе всё ещё может выявлять зависимости от состояния
  предыдущего повторения.
- **Проверка решения:** несколько последовательных полных прогонов в одном
  процессе с фиксированными и случайными seed без зависимости от порядка.

### B23. IPv6 aliases используют IPv4 storage и размеры

- **Статус:** Открыто, исправление отложено.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/net.h`.
- **Симптом:** aliases для `AF_INET6` существуют, но address storage, parsing и
  длины во всех сетевых состояниях используют `sockaddr_in`, `in_addr` и
  `sizeof(sockaddr_in)`; IPv6 API передают ядру несовместимые адреса.
- **Корневая причина:** тип адреса и его размер не зависят от socket domain.
- **Предлагаемое решение:** ввести domain-specific address traits и storage для
  `sockaddr_in6`, корректную цель `inet_pton()`, длины и typed aliases, сохранив
  move-consuming state machine.
- **Проверка решения:** TCP- и UDP-тесты IPv6 loopback, тест invalid address;
  benchmark нужен только если преобразование адресов попадёт в горячий путь.

### B24. `read_buf()` может потерять накопленные данные при EOF

- **Статус:** Открыто, исправление отложено.
- **Приоритет:** Средний.
- **Файлы и символы:** `include/ace/io.h` (`io::link::read_buf()`),
  `include/ace/net.h` (`transport_entity::recv_buf()`).
- **Симптом:** после одного или нескольких полных чанков завершающее чтение с
  результатом `0` возвращает `std::unexpected` вместо накопленного буфера.
- **Корневая причина:** обе почти одинаковые реализации проверяют terminal
  result `bytes_read < 1` и завершают корутину до возврата уже собранных чанков.
- **Предлагаемое решение:** хранить состояние накопления отдельно и трактовать
  EOF с учётом уже прочитанных данных, явно зафиксировав контракт пустого EOF.
- **Проверка решения:** одинаковые regressions для file/link и TCP transport:
  пустой EOF, один неполный chunk, ровно один полный chunk + EOF, несколько
  полных chunks + EOF и terminal error после накопленных данных. Зафиксировать,
  когда partial data возвращается как value, а когда ошибка имеет приоритет.

### B26. Ошибки `bind`/`listen` потребляют исходную entity

- **Статус:** Открыто, исправление отложено; требуется решение по API.
- **Приоритет:** Средний.
- **Файл:** `include/ace/net.h`.
- **Симптом:** неуспешные bind/listen queries уже потребили исходную entity и
  возвращают invalid next-state entity, поэтому retry/recovery невозможны, а
  состояние владения FD неочевидно.
- **Корневая причина:** move-consuming переход выполняется до известного
  результата системной операции, а failure result не возвращает владельца.
- **Предлагаемое решение:** выбрать явный failure result, сохраняющий или
  восстанавливающий entity, либо документировать terminal consumption как
  контракт; изменение требует отдельного API-решения.
- **Проверка решения:** тесты ownership после bind/listen failure, retry согласно
  выбранному контракту и отсутствие double-close.

### B27. Out-of-class definitions `cutex` нарушают ODR и блокируют Clang 22

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файлы:** `include/ace/futures/cutex.h`,
  `tests/cross_mechanic_fixture.cpp`, `tests/cutex_extra_fixture.cpp`,
  `tests/future_traits_fixture.cpp`.
- **Симптом:** header-only заголовок содержит пять не-`inline` определений
  `try_lock`, `notify`, `pending_notify`, `capture` и `release`; split tests
  обходят duplicate symbols через GCC/Itanium `.weak` asm, который Clang 22
  отвергает с `changed binding to STB_GLOBAL`.
- **Корневая причина:** ODR-нарушение маскируется compiler- и ABI-specific asm.
- **Решение:** пять определений помечены `inline`, а `.weak` asm удалён из трёх
  test fixtures. Header-only реализация теперь использует стандартный ODR-safe
  механизм weak/COMDAT emission.
- **Проверка решения:** Clang 22 собрал все четыре затронутых fixture TU;
  `ld -r` объединил их без `STB_GLOBAL` conflict. Полная сборка `ace_tests`
  дошла до независимой ошибки B35 в `spawn_fixture.cpp`.

### B35. Clang не собирает диагностику tuple через `std::format`

- **Статус:** Решено.
- **Приоритет:** Средний.
- **Файл:** `tests/spawn_fixture.cpp:184`.
- **Симптом:** Clang 22 с libstdc++ 16 останавливает сборку на передаче
  `std::tuple<std::optional<int>, ...>` в `ace::println()`; libstdc++ не имеет
  применимого `std::formatter` для tuple.
- **Корневая причина:** диагностический вызов использует `std::format` для типа,
  для которого стандартный C++23 не предоставляет formatter. Это не связано с
  runtime API `spawn` и не относится к исправлению B27.
- **Решение:** Meson выполняет compile-time feature probe для обоих tuple типов и
  передаёт результат через `ACE_TEST_HAS_TUPLE_FORMATTER`. Тестовые `#if` теперь
  зависят от capability-макроса, а не от номера Clang; при отсутствии formatter
  пропускается только необязательная диагностика.
- **Проверка решения:** Clang 22 + libstdc++ 16 корректно получают probe result
  `false`; `ninja -C build ace_tests` успешно компилирует и линкует target.
  Runtime-запуск связанных тестов отдельно выявил независимый `io_uring` null-ring
  failure в окружении, поэтому он не используется как проверка B35.

### B28. Meson принимает argument syntax за compiler identity

- **Статус:** Открыто.
- **Приоритет:** Средний.
- **Файл:** `meson.build:110-132,244-252`.
- **Симптом:** test и benchmark sections сравнивают результат
  `compiler.get_argument_syntax()` с `clang`; Clang возвращает gcc-compatible
  syntax, поэтому clang branch недостижим и его flags не применяются.
- **Корневая причина:** синтаксис аргументов используется как идентификатор
  компилятора.
- **Дополнительное подтверждение 2026-08-27:** свежий setup с Clang 22.1.8
  вывел `Arguments for gcc compiler` и применил GCC-набор, включая
  `-fno-sanitize-address-use-after-scope`; Clang-ветка с `-flto` осталась
  недостижимой.
- **Предлагаемое решение:** сохранить compiler object и выбирать ветку через
  `compiler.get_id()`, используя argument syntax только там, где действительно
  различается формат flags.
- **Проверка решения:** сверить setup logs и фактические test/benchmark compile
  flags в отдельных GCC- и Clang-конфигурациях.

### B29. Некорректный regression блокирует проверку B16

- **Статус:** Решено 2026-08-28.
- **Приоритет:** Высокий.
- **Файл:** `tests/yield_fixture.cpp:227-243`.
- **Симптом:**
  `yield_fixture.automaton_join_returns_nullopt_when_pending_yield_was_consumed`
  детерминированно падает 10/10 и оставляет GCC full suite на 291/292.
- **Корневая причина:** тест вызывает `await_resume()` после `await_ready() ==
  false`, не вызывая `await_suspend()`; ожидание pending initial yield также
  противоречит lazy `automaton::initial_suspend`.
- **Решение:** regression теперь наблюдает lazy automaton, через публичный
  `awake()` доводит его до pending yield и выполняет два валидных ready/resume
  pairs: competing `ping()` забирает observed value до `join().await_resume()`.
  Последний обязан вернуть `nullopt` и отменить automaton.
- **Проверка:** Clang 22 + ASan — пять shuffled repeats целевого набора; GCC 16
  ASan+UBSan и TSan clean configurations проходят без diagnostics.

### B30. Transition queries удерживают ссылки на перемещаемые source entities

- **Статус:** Открыто.
- **Приоритет:** Средний/высокий.
- **Файлы и символы:** `include/ace/fs.h` (`fs::file::open_query`,
  `fs::file::open()`); `include/ace/net.h` (bind/connect query types и
  соответствующие transition methods).
- **Симптом:** transition queries сохраняют ссылки или указатели на source entity
  и её storage, тогда как `IMPORT_IO_ENTITY_ENV` теперь публично предоставляет
  default derived moves. Например, `file::open_query` хранит `file&` и указатель
  `_path.c_str()`, а net bind/connect queries хранят ссылки на entity и указатели
  на address storage. Перемещение source после создания outstanding query может
  инвалидировать storage или заставить query потребить moved-from entity; в
  результате возможны возврат валидного FD, помеченного закрытым, либо утечка FD.
- **Предлагаемое решение:** query должен владеть потребляемой entity и стабильным
  address/path storage; альтернатива допустима только как enforceable API-запрет
  перемещения entity, пока существует query.
- **Проверка решения:** fs- и net-тесты создают query, затем перемещают source до
  await и проверяют корректное ownership, результат перехода и строго однократное
  закрытие FD.

### B31. Self-move assignment `fs::file` может изменить path

- **Статус:** Решено 2026-09-23.
- **Приоритет:** Низкий.
- **Файлы и символы:** `include/ace/fs.h` (`fs::file::operator=(file&&)`);
  `include/ace/io.h` (`io::entity::operator=(entity&&)`).
- **Причина:** default derived move assignment продолжал self-move `_path`
  после того, как base move assignment досрочно возвращался как no-op.
  Поведение зависело от реализации `std::filesystem::path::operator=(path&&)`.
- **Решение:** явный `fs::file::operator=(file&&)` завершает self-move без
  изменений, а при обычном move assignment передаёт base ownership и path.
- **Регресс-тесты:** `fs_fixture.file_self_move_preserves_path`,
  `file_self_move_preserves_descriptor_ownership`,
  `file_self_move_still_opens_original_path`, `file_move_assignment_transfers_path`.
  FD ownership проверяется через публичный base API без `io_uring`.
- **Ограничение проверки:** libstdc++ 16 сам защищает self-move `path`, поэтому
  path-test проходил и до исправления. В текущем окружении `io_uring` недоступен;
  тест открытия пропускается. Исправление устраняет вызов self-move path на
  уровне `fs::file` независимо от реализации стандартной библиотеки.
  Три path/move/FD tests прошли по 10 shuffled повторов под Clang 22 + ASan.
  Полный suite: 331 OK, 27 FAIL, 1 SKIP; 25 I/O GTests и debug toolkit
  contract требуют `io_uring`, release toolkit contract блокирует B83.

### B32. Не покрыта отмена owning и direct `close_query`

- **Статус:** Открыто.
- **Приоритет:** Низкий.
- **Файлы и символы:** `include/ace/io.h` (`io::entity::close()`,
  `io::close_query`); `tests/io_entity_fixture.cpp` (close-query coverage).
- **Симптом:** тесты различают entity-owned и напрямую созданный `close_query` при
  await/discard, но не проверяют cancellation задач, приостановленных на этих
  двух путях. Регрессия может нарушить намеренный контракт N4, привести к
  unintended close, повторному закрытию или незавершённому lifetime query.
- **Предлагаемое решение:** добавить отдельные cancellation tests для задачи,
  suspended на entity-owned query, и задачи с напрямую созданным query, не меняя
  различие ownership из N4.
- **Проверка решения:** отменить обе suspended задачи и проверить завершение их
  lifetime, строго однократное закрытие owning FD и отсутствие закрытия direct
  non-owning FD.

### B33. Move-assignment coverage не проверяет `io::link` и net entities

- **Статус:** Открыто.
- **Приоритет:** Низкий.
- **Файлы и символы:** `include/ace/io.h` (`io::link` move assignment, payload и
  guard); `include/ace/net.h` (net entity move assignments, address metadata и
  base delegation); `tests/io_entity_fixture.cpp` (move-assignment coverage).
- **Симптом:** move-assignment tests покрывают только `test_io_entity`, но не
  прямые move/self-move paths `io::link` с payload/guard и net entities с
  metadata/base delegation. Регрессии могут оставить guard привязанным к source,
  потерять адресные данные или нарушить ownership FD.
- **Предлагаемое решение:** добавить прямые move-assignment и self-move tests для
  `io::link` и репрезентативных net entities без изменения production-кода до
  выявления конкретного дефекта.
- **Проверка решения:** проверить освобождение прежнего destination FD, строго
  однократное закрытие принятого FD, сохранение payload/address metadata,
  корректную привязку guard и no-op self-move.

### B34. Нижняя граница timer-теста нестабильна относительно scheduler timing

- **Статус:** Решено 2026-08-27.
- **Приоритет:** Средний.
- **Файлы и символы:** `tests/timer_fixture.cpp`
  (`timer_fixture.do_or_await_test`); `include/ace/services/clock.h`.
- **Симптом:** в трёхкратном shuffled GCC/ASan-прогоне без блокирующего B29 тест
  один раз измерил 98 ms при `EXPECT_GE(..., 100 ms)`; остальные итерации прошли.
  Причиной мог быть устаревший cached timestamp: clock обновлял его лишь каждый
  16-й вызов, а тест наблюдал преждевременное завершение.
- **Решение:** relative timer читает fresh monotonic timestamp непосредственно
  при регистрации, округляет абсолютный deadline вверх до tick и сразу
  вставляется в wheel. Timer tests измеряют фактическое время внешним
  `steady_clock` и не допускают completion раньше deadline.
- **Проверка решения:** целевой набор timer/runner/cancellation прошёл 10
  shuffled повторов, 150/150, seeds 82821..82830.

### B37. Fire-and-forget write fallback теряет command и moved buffer

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файлы и символы:** `include/ace/fs.h` (`file_link::output_action()`),
  `include/ace/net.h` (`connection_link::output_action()`),
  `include/ace/io.h` (`io::outcast::_command_pool`).
- **Симптом:** оба output path сначала захватывают `outcast::command` и перемещают
  в него исходный `io::buffer`. Если `kernel_controller::writev()` или
  `sendmsg()` возвращает `false`, команда не возвращается через `raw_release()`, а
  blocking fallback вызывает `assemble()` у уже moved-from `buff`. Это теряет
  слот freelist, удерживает payload в недоступной команде и может выполнить
  пустую или некорректную fallback-запись.
- **Причина:** неуспешный submit не принимает ownership observer-а, однако
  fallback-пути, в отличие от `guard::dispatch_close()`, не восстанавливают
  ownership команды и данных.
- **Предлагаемое решение:** при неуспешном submit вернуть command в pool и
  выполнять fallback над буфером, ownership которого явно восстановлен, либо
  выполнять blocking fallback непосредственно из `cmd->_buffer` до возврата
  команды. Зафиксировать единый ownership-контракт helper-ом только при
  согласовании отдельного рефакторинга.
- **Проверка решения:** принудительно заставить submission buffer reject request,
  проверить точные bytes для file/socket fallback, возврат command slot и
  отсутствие удержанного buffer; отдельно проверить успешный async path без
  двойного `raw_release()`.
- **Связь с B38:** init-failure path теперь отдельно возвращает command в pool и
  очищает payload до `raw_release()`; это не исправляет основной сценарий B37 при
  отказе submit после успешной инициализации ring.

### B38. Ошибка инициализации `io_uring` игнорируется и приводит к null-ring crash

- **Статус:** Решено 2026-08-27.
- **Приоритет:** Критический.
- **Файлы и символы:** `include/ace/services/kernelic.h`
  (`kernel_controller::available()`, `initialization_error()`, constructor,
  `submit()`, `ping()`, registration APIs, destructor); `include/ace/io.h`
  (query await path); `include/ace/fs.h`, `include/ace/net.h` (outcast writes);
  `tests/io_entity_fixture.cpp`.
- **Симптом:** конструктор игнорирует отрицательный результат
  `io_uring_queue_init_params()`. После этого первый submit вызывает
  `io_uring_get_sqe()` над неинициализированным ring и падает в
  `io_uring_load_sq_head()` на null address. Свежий
  `context_fixture.do_runner_test` воспроизвёл ASan SEGV через
  `console::println()` -> `file_link::output_action()` -> `writev()`.
- **Причина:** у controller не было состояния `initialized/error`, а destructor,
  submit, ping и registration APIs предполагали успешную инициализацию.
- **Решение:** controller сохраняет thread-local точный init result. Публичные
  `available()` и `initialization_error()` создают controller current thread и
  предоставляют non-throwing status. При failure `submit()` возвращает `false`,
  registration APIs и I/O query возвращают сохранённый negative errno, `ping()`
  не обращается к ring, а destructor освобождает только успешно созданный ring.
  Outcast console/file/socket path очищает command payload, возвращает node в pool
  и сообщает error handler, не переходя к blocking fallback.
- **Регресс-тесты:**
  `io_entity_fixture.kernelic_init_failure_reports_availability_and_rejects_ring_operations`,
  `io_query_returns_kernel_init_error_without_submission` и
  `file_output_reports_kernel_init_error_without_fallback_bytes` используют
  deterministic injected `-EPERM` и проверяют status API, direct APIs, query,
  destructor safety и outcast cleanup. `base_fixture.kernel_controller_nop`
  проверяет successful CQE path при доступном ring, иначе exact negative init
  error without submission.
- **Проверка:** Clang 22 + ASan targeted B38 tests проходят; host-прогон с
  доступным `io_uring` подтверждает 28/28 `io_entity_fixture`, включая 20/20
  повторов migration path. Полный ASan+LSan binary не сообщает leaks; 307/307
  tests проходят при исключении отдельно зарегистрированного flaky B34.

### B39. Coroutine allocation-failure protocol внутренне противоречив

- **Статус:** Решено 2026-08-30: throwing allocation, overflow check, null hook удалён.
- **Приоритет:** Высокий.
- **Файлы и символы:** `include/ace/core/traits/promise.h`
  (`promise_traits::operator new()`), `include/ace/core/async.h`
  (`get_return_object_on_allocation_failure()`, raw-handle constructor).
- **Симптом:** coroutine `operator new(size_t) noexcept` вызывает throwing
  `arena::allocate()`, поэтому allocation failure завершает процесс через
  `std::terminate`. Одновременно объявлен стандартный allocation-failure hook,
  возвращающий `async(nullptr)`, но raw-handle constructor без проверки вызывает
  `_coroutine.promise()` у null handle.
- **Требуемый контракт:** выбрать один согласованный путь: либо allocation
  exception распространяется согласно C++ coroutine protocol, либо non-throwing
  allocation возвращает null и создаёт безопасный пустой `async`. Нельзя
  сохранять одновременно недостижимый fallback и null dereference.
- **Предлагаемое решение:** согласовать exception/noexcept API с arena, затем
  удалить несовместимый hook либо сделать всю null-return цепочку безопасной.
  Учесть переполнение `mem_size + control_block_size` до allocation.
- **Проверка решения:** controlled arena limit/failing allocator без гигантских
  выделений; lazy/eager/automaton paths; наблюдение, move и destruction результата;
  отсутствие terminate, double free и обращения к null promise. Обновить Doxygen
  `@throws` или empty-result contract.

### B40. Move-assignment `async` теряет уже принадлежащую destination корутину

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/async.h` (`async::operator=(async&&)`).
- **Симптом:** assignment без освобождения перезаписывает destination handle и
  обнуляет source. Незавершённый старый frame, router, waiters, backups и
  control-block refs destination становятся недоступными. Self-move также
  обнуляет единственный handle.
- **Пробел теста:** `context_fixture.async_move_leaves_source_null` проверяет
  только move construction; assignment в непустую destination и self-move
  отсутствуют.
- **Предлагаемое решение:** до transfer выполнить тот же согласованный lifecycle,
  что destructor, либо реализовать move-and-swap с корректным release; self-move
  должен быть явным no-op. Не вызывать coroutine callbacks дважды.
- **Проверка решения:** empty/non-empty destination, completed/suspended/observed
  source и destination, backups/insure, waiters, self-move; точные destructor
  counters и arena/control-block accounting под ASan/LSan.

### B41. Move-assignment `io::buffer` теряет destination chunks и ломает self-move

- **Статус:** Решено 2026-09-22.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/io.h` (`io::buffer::operator=(buffer&&)`).
- **Симптом:** assignment перезаписывает `_hdr` и три указателя destination без
  `clear()`, теряя chunks и assembled iovec. При `buffer = std::move(buffer)`
  поля сначала копируются сами в себя, затем обнуляются, поэтому payload
  становится недоступным и не освобождается.
- **Пробел теста:** `io_buffer_fixture.buffer_move_assign` использует пустую
  destination и не проверяет release старого payload, assembled state либо
  self-move; тест проходит на текущем дефекте.
- **Решение:** self-move теперь явный no-op; перед передачей состояния source
  destination освобождает прежние chunks и собранный iovec через `clear()`.
  `noexcept` сохранён, Doxygen описывает invalidation старых указателей.
- **Регресс-тесты:** `buffer_move_assign_releases_assembled_destination`,
  `buffer_move_assign_empty_source_releases_destination` и
  `buffer_self_move_assign_preserves_state` проверяют payload, metadata и
  arena accounting в изолированном потоке. Все три падали до исправления.
- **Проверка решения:** 28 тестов `io_buffer_fixture` прошли 20 shuffled
  повторов под Clang 22 ASan и GCC 16 TSan (560/560 в каждом режиме).
  LSan недоступен под ptrace; полные Meson suites не запустились из-за B83.

### B42. `io::buffer::shape()` допускает OOB-read и invalidates assembled metadata

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/io.h` (`io::buffer::shape()`).
- **Симптом:** метод документирован как shrink, но не проверяет `len <=` длины
  tail chunk и копирует `len + control_hdr_len` bytes. Больший `len` читает за
  старым chunk. Вызов после `assemble()` заменяет и освобождает tail, оставляя
  `_hdr.msg_iov` со ссылкой на освобождённый payload.
- **Предлагаемое решение:** определить ошибочный input contract (checked return,
  exception либо assert для internal precondition), запретить modification в
  assembled state так же, как `expand/append`, либо безопасно disassemble и
  rebuild metadata. Сохранить `_total_len`, links и arena ownership при failure.
- **Проверка решения:** oversize, equal size, zero, single/multiple chunks,
  before/after assemble и allocation failure; canary/ASan test обязан падать на
  текущей реализации. Обновить Doxygen с preconditions/error semantics.

### B43. Primary template `io::buffer::as<T>()` принимает неподдерживаемые типы

- **Статус:** Открыто.
- **Приоритет:** Средний.
- **Файл:** `include/ace/io.h` (`buffer::as<T>()`).
- **Симптом:** `static_assert("No ...")` всегда истинна, поскольку string literal
  преобразуется в `true`. Любой неподдерживаемый default-constructible `T`
  компилируется и молча возвращает пустое значение вместо диагностики.
- **Предлагаемое решение:** использовать dependent-false assertion либо
  constraint/удалённый primary overload, сохранив только явно поддержанные
  conversions. Текст Doxygen не должен обещать default value как fallback, если
  это не осознанный публичный контракт.
- **Проверка решения:** compile-fail/`requires` checks для unsupported type и
  положительные checks для `std::string` и `std::vector<std::byte>`.

### B44. Byte-size multiplication в buffer/net overloads не проверяет overflow

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файлы и символы:** `include/ace/io.h` (`buffer::emplace` для vector/span),
  `include/ace/net.h` (typed send/recv/sendto overloads).
- **Симптом:** `element_count * sizeof(T)` вычисляется как `size_t` без checked
  multiplication. При wraparound выделяется/передаётся малая длина, после чего
  `memcpy` либо kernel operation использует контракт, не соответствующий
  исходному диапазону. Это отдельная проблема от B25: здесь ошибка возникает до
  сужения на системной границе.
- **Предлагаемое решение:** единый checked byte-count helper либо локальные
  guards до allocation/submission; failure не должен менять buffer/entity.
- **Проверка решения:** synthetic spans/counts у границы `SIZE_MAX / sizeof(T)`
  без реального огромного allocation, типы разных размеров, zero length и все
  overload families. Зафиксировать exception/error contract в Doxygen.

### B45. Move-конструктор intrusive `queue` оставляет nodes привязанными к source

- **Статус:** Решено 2026-09-25.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/tools/queue.h` (`queue(queue&&)`,
  `q_node::owning_queue`, `q_node::remove()`).
- **Симптом:** head/tail переходят в destination, но `owning_queue` каждого узла
  продолжает указывать на moved-from queue. Последующий `node->remove()` изменяет
  пустой source через links destination и может повредить обе очереди.
- **Пробел теста:** `queue_fixture.queue_move_constructor` извлекает элементы
  только через destination и не вызывает self-ejection сохранённого node.
- **Решение:** по утверждённому плану move-конструктор обновляет back-pointers
  всех nodes за O(N), сохраняя O(1) `remove()`, noexcept, адреса nodes/payload,
  общий pool и пустой reusable source. Новых allocation и owner abstractions нет.
- **Регресс-тесты:** пять `queue_fixture` tests Q14–Q18 в `TESTING.md` проверяют
  head/middle/tail removal, repeated moves, source lifetime, empty move,
  независимость source/destination, exact-once destruction и pool reuse.
  До исправления три теста падали на assertions, `queue_move_outlives_source`
  давал ASan heap-use-after-free; empty boundary проходил и раньше.
- **Проверка:** Clang ASan+LSan 364/364, GCC TSan 363/363; связанные 36 tests
  прошли 20 shuffled повторов под ASan+LSan и в последовательном TSan-прогоне
  (по 720/720). Первый TSan repeat имел один сторонний timer failure B84,
  зарегистрированный отдельно и не объявленный исправленным.
- **Benchmark:** BM26 сравнивает одинаковую нагрузку до/после исправления;
  линейная стоимость подтверждена (64 nodes ~36.7 ns/move, 1024 ~913 ns,
  16384 ~16.35 us). Baseline содержал B83; полный протокол в `BENCHMARKS.md`.

### B46. Уничтожение непустой `queue<T>` не разрушает живые `T`

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/tools/queue.h` (`queue`, `slab_mempool`).
- **Симптом:** у `queue` нет destructor, дренирующего nodes. `T` создаётся
  placement-new, но `delete[]` slabs вызывает только destructor `q_node`, который
  не разрушает объект в raw storage. Оставшиеся timer/service payloads пропускают
  destructors и могут удерживать ресурсы.
- **Пробел теста:** `slab_mempool_destructor` возвращает узлы или использует
  payload без наблюдаемого destructor counter.
- **Предлагаемое решение:** определить ownership между queue и pool и обеспечить
  разрушение каждого constructed payload ровно один раз до освобождения slab.
  Учесть, что несколько queue могут разделять один pool.
- **Проверка решения:** tracked non-trivial type, непустые несколько очередей,
  unlink/pop/dequeue/move/destruction permutations; точные construct/destruct
  counts под ASan/LSan.

### B47. `slab_mempool` маскирует allocation failure и затем разыменовывает null

- **Статус:** Решено; fault-injection coverage добавлено 2026-09-21.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/tools/queue.h` (`grow()`, `alloc()`, enqueue APIs).
- **Исходный симптом:** `grow()` поглощал exception, после чего `alloc()`
  разыменовывал пустой free list. Отказ `slabs.push_back()` после успешного
  выделения терял slab; `noexcept enqueue` также завершал процесс при throwing
  payload constructor.
- **Решение:** `unique_ptr` владеет новым slab до регистрации в vector;
  `alloc()` и `enqueue()` распространяют ошибку, а enqueue возвращает node при
  ошибке construction. Pool создаётся пустым; allocation начинается в `alloc()`,
  чтобы отказ не происходил при TLS initialization. Test-only current-thread
  hook инъецирует ошибку перед allocation и перед ownership registration.
- **Регрессии:** `queue_fixture.throwing_payload_rolls_back_enqueue`,
  `slab_allocation_failure_preserves_queue` и
  `slab_registration_failure_preserves_queue` проверяют исключение, пустую
  согласованную очередь и успешный retry. B52 отдельно проверяет отказ роста
  timer/I/O pools после исчерпания доступных nodes.
- **Проверка:** полный Clang 22 ASan+UBSan host suite с LSan и десять shuffled
  повторов allocation/scheduler набора прошли без leaks и sanitizer diagnostics.

### B48. `dispatcher::worker_state::_pending` образует data race

- **Статус:** Решено 2026-08-30: atomic runnable load/activity epochs заменили `_pending`;
  acquire quiescence публикует результаты завершённых tasks вызывающему `run()`.
- **Приоритет:** Критический.
- **Файл:** `include/ace/core/dispatcher.h` (`worker_state`, `worker_round()`,
  `worker_tf()`, `run()`).
- **Симптом:** worker threads пишут обычный `bool _pending`, а main thread
  одновременно читает его в polling loop без mutex/atomic/happens-before. Это UB;
  `run()` может преждевременно завершиться, бесконечно ждать или читать устаревшее
  состояние.
- **Предлагаемое решение:** определить протокол публикации idle/activity с
  подходящими atomic memory orders либо другим synchronization primitive.
  Простая замена типа недостаточна без доказательства terminal condition при
  concurrent reattach/schedule.
- **Проверка решения:** TSAN, многопоточная подача задач во время `run()`, задачи,
  которые мигрируют/порождают новые задачи на границе idle, тысячи shuffled
  повторов; run возвращается только после доказанной quiescence.

### B49. `reload()` меняет конфигурацию нетранзакционно и принимает ноль runner-ов

- **Статус:** Решено 2026-08-30: validate/prepare/commit, zero/busy rejection сохраняет state.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/dispatcher.h` (`fetch_config()`, `reload()`,
  `round_robin()`, `schedule()`, `run()`).
- **Симптом:** `_runners_amount` обновляется до проверки `empty()`. Если reload
  занятого dispatcher возвращает `false`, размер vectors остаётся старым, а
  amount уже новый. Значение 0 очищает vectors; затем single/round-robin paths
  получают OOB или modulo zero, а `run()` резервирует `workers_amount - 1`.
- **Требуемый контракт:** конфигурация либо полностью принята, либо состояние
  dispatcher не меняется. Минимум один runner должен быть валидирован до commit.
- **Предлагаемое решение:** прочитать candidate отдельно, валидировать range и
  idle condition, подготовить новое состояние с exception safety, затем commit.
  Решить, возвращается ли structured error либо `false`.
- **Проверка решения:** zero, one, increase/decrease, same value, reload при
  pending/running work, allocation failure; после отклонения старый dispatcher
  продолжает корректно schedule/run. Обновить config/API Doxygen.

### B50. Полностью переработать weighted scheduler как O(1) load-aware balancer

- **Статус:** Решено 2026-08-30: O(1) power-of-two choices по atomic runnable load.
- **Приоритет:** Критический для multi-runner производительности и correctness.
- **Файлы и символы:** `include/ace/core/dispatcher.h` (`schedule()`,
  `_aggregate_velocity`, `_runner_selector`), `include/ace/core/runner.h`
  (`_tasks_amount`, `_quants`, `velocity()`, `upgrade_velocity()`),
  `include/ace/core/tools/moving_average.h`; новые tests/benchmarks.
- **Текущие дефекты:** selection проходит все runners, то есть O(N). Вес
  `1 - velocity/aggregate` не нормализован: сумма привлекательностей равна
  `N - 1`, а random value берётся из `[0,1]`, поэтому ранние элементы получают
  несоразмерную долю, поздние могут почти не выбираться. Статические `mt19937` и
  distribution совместно используются без synchronization. `_tasks_amount` и
  `_quants` читаются scheduler-ом одновременно с записью worker-а без безопасной
  публикации, поэтому сам load signal имеет data races.
- **Цель задачи:** заменить текущий алгоритм целиком. Scheduler обязан выбирать
  runner на основании актуальной наблюдаемой нагрузки runner-ов. Текущий
  `velocity` можно переопределить или заменить: допустимы queue depth, runnable
  work, service/polling weight, throughput/latency EWMA и их O(1)-комбинация.
  Метрика должна быть размерностно осмысленной, устойчива к idle/zero values и
  публиковаться thread-safe без глобального contention.
- **Требование сложности:** hot-path `publish/update load`, `select runner` и
  `schedule/attach metadata` должны стремиться к worst-case либо доказанной
  expected/amortized O(1), независимо от числа runners. Нельзя заменять текущий
  scan на sorting, heap/Fenwick O(log N) или периодический O(N) rebuild в hot
  path. O(N) initialization/reload допустим только как явно вынесенная cold-path
  стоимость O(1) на runner; исполнитель обязан приложить таблицу complexity всех
  операций и обосновать каждое отклонение от O(1).
- **Допустимое направление:** bounded-choice/bucketed либо иная approximate
  weighted схема с константным числом samples и O(1) обновлением. Exact global
  weighted distribution не является самоцелью, если она конфликтует с O(1):
  важнее доказуемо направлять работу от перегруженных runner-ов к менее
  загруженным и не допускать starvation. Конкретный дизайн должен быть утверждён
  отдельно, без добавления новой abstraction заранее.
- **Correctness-тесты:** deterministic injectable randomness/selector;
  одинаковая нагрузка без систематического index bias; один и несколько явно
  перегруженных runner-ов; быстро меняющаяся нагрузка; idle/zero metric; 1/2/4/64+
  runners; concurrent external `schedule()`; отсутствие starvation и bounded
  convergence после смены нагрузки. Тест должен наблюдать фактические runner IDs
  и load, а не только общее число завершённых задач.
- **Benchmarks и критерии:** добавить отдельные сценарии selection-only и
  end-to-end schedule/run для 1, 2, 4, 8, 16, 64+ runners; balanced/skewed/bursty
  load; несколько producer threads. Фиксировать selections/sec, ns/schedule,
  p50/p95/p99 queue wait, throughput, max/mean load imbalance, starvation count
  и scaling относительно N. Сравнение выполнять по N5 в одном окружении и
  доказать отсутствие линейного роста selection cost. Обновить
  `agents/BENCHMARKS.md`, `agents/TESTING.md`, `agents/INDEX.md` и Doxygen.

### B51. `reset_signal()` извлекает не более одного сигнала

- **Статус:** Решено 2026-08-30: drain до первого неуспешного `pop`.
- **Приоритет:** Средний/высокий.
- **Файл:** `include/ace/core/dispatcher.h` (`ace::reset_signal()`).
- **Симптом:** условие `while (not pop(sgl) and not empty())` прекращает цикл при
  успешном первом `pop`; накопившиеся signals остаются в глобальном pipe и могут
  влиять на следующий test/run. Это возможный конкретный источник B14.
- **Пробел тестов:** `interrupt_signal` и `terminate_signal` кладут ровно один
  signal, вызывают reset и завершаются `SUCCEED()` без проверки pipe state.
- **Предлагаемое решение:** дренировать до документированного empty result,
  не инвертируя семантику `pop`; учесть concurrent producers и определить,
  гарантирует ли reset snapshot-drain или quiescent drain.
- **Проверка решения:** смесь нескольких break/shutdown signals, повторный reset,
  empty pipe, следующий `run()` без stale action; repeated/shuffled suite.

### B52. `noexcept` публичных scheduler/container APIs не соответствует операциям

- **Статус:** Решено 2026-09-21 после дополнения исправления от 2026-08-30.
- **Приоритет:** Высокий.
- **Файлы и символы:** `include/ace/core/dispatcher.h` (`reload`, `schedule`,
  `run`), `include/ace/core/traits/service.h` (`respawn`, `touch`),
  `include/ace/core/tools/queue.h`, `include/ace/services/kernelic.h` (`submit`),
  `include/ace/futures/timeout.h` (`timeout_router::redirect`),
  `include/ace/services/clock.h`, `include/ace/io.h`, `include/ace/fs.h`,
  `include/ace/net.h`.
- **Симптом:** allocation, payload construction и создание threads выполнялись
  через `noexcept` boundaries. После частичного снятия `noexcept` I/O submit
  всё ещё мог завершить процесс при отказе `touch()`/overflow enqueue, а timeout
  registration бросала вне coroutine exception boundary. Timer count
  увеличивался до успешной вставки.
- **Решение:** scheduler/container paths передают исключения вызывающему;
  direct I/O submit сохраняет bool API и при allocation failure возвращает
  `false` с observer error `-ENOMEM`, не публикуя запрос и не вызывая callback.
  Awaited query возвращает `-ENOMEM` без suspension. Fire-and-forget command
  завершается локально через обычный cleanup и fail handler. Accepted requests
  сохраняют CQE и accounting при отказе следующего overflow allocation.
  Timeout router сохраняет exception и возвращает waiter runner-у;
  `await_resume()` перебрасывает его внутри корутины. Необработанная ошибка
  использует обычный `e_failed` lifecycle. Timer count меняется только после
  успешной вставки; slab pools инициализируются без выделения памяти.
  Wheel хранится в function-local TLS service instance: C++ повторяет
  initialization после ошибки, не предоставляя частично сконструированный
  namespace-scope TLS object. Timeout cancel очищает node до `detach()`,
  который может уничтожить router при немедленном reattach.
  Отказ worker startup и retry отдельно закрыты B79.
- **Регрессии:** четыре allocation-failure tests в `io_entity_fixture`
  проверяют direct bool, awaited errno, сохранение принятых overflow requests и
  outcast cleanup без fallback bytes. В `timer_fixture`
  `service_allocation_failure_rethrows_at_await`,
  `timer_allocation_failure_rolls_back_count_and_allows_retry` и
  `uncaught_registration_failure_cleans_up_task` проверяют service/relative/
  absolute failure, retry и уничтожение frame без phantom timers.
  Два `clock_initialization_fixture` tests проверяют первый allocation и
  partial construction на свежем потоке с последующим успешным timeout.
  Существующие cancellation/backup/compose tests обнаружили обращение к router
  после уничтожающего `detach()` под GCC UBSan.
- **Проверка:** итоговый Clang 22 ASan+UBSan/LSan host suite — 348/348,
  GCC 16 TSan — 347/347 после TLS/cancel исправлений. Четыре I/O fault tests
  ранее прошли пять shuffled host-повторов, scheduler/allocation/cutex набор —
  десять; два новых clock-initialization tests — 40 executions. Негативные
  варианты без catch/count rollback воспроизводят abort/hang (см. TESTING).
  Compile-time assertions уже проверяют throwing queue API.

### B53. `socket::setup_query()` скрывает отказ submission

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/net.h` (`ace::net::socket::setup_query()`).
- **Симптом:** метод вызывает `kernel_controller::socket(...)`, игнорирует его
  bool-result и всегда возвращает `true`. При отказе controller query сообщает,
  что suspension установлена, хотя CQE не будет; coroutine может зависнуть.
- **Уточнение 2026-09-21:** B52 добавил проверку `_submission_error` в общем
  query boundary: init/allocation failure больше не приводит к suspension.
  Сам `socket::setup_query()` всё ещё игнорирует bool; отдельная socket
  submission-failure регрессия остаётся необходимой.
- **Предлагаемое решение:** вернуть фактический submit result и согласовать с
  общим `io::query::await_suspend/await_resume` contract: немедленный отказ
  должен давать определённую ошибку, а не sentinel `INT_MIN` или ложный success.
- **Проверка решения:** принудительно заполненный/rejecting submission buffer и
  failed controller init, отсутствие suspension/hang, корректная invalid socket
  entity/error; успешный socket creation без регрессии.

### B55. Address overloads неверно используют `string_view` и игнорируют `inet_pton`

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/net.h` (string-address overloads `bind`, `connect`,
  `accept` у net entities).
- **Симптом:** `inet_pton(domain_v, addr.data(), ...)` требует NUL-terminated
  string, чего `std::string_view` не гарантирует. Return 0 (invalid text) и -1
  (unsupported family/error) игнорируются; transition продолжает работу с
  нулевым или прежним address storage и потребляет entity.
- **Предлагаемое решение:** обеспечить bounded NUL-terminated representation или
  использовать parser с length; валидировать return и передавать parse failure до
  consuming transition. Согласовать с B23 domain-specific storage.
- **Проверка решения:** substring view с мусором сразу после view, non-terminated
  array, invalid IPv4/IPv6, embedded NUL, valid endpoints; parse failure не
  выполняет kernel operation и соблюдает выбранный B26 ownership contract.

### B56. Public `listener_entity::accept` overload не компилируется при instantiation

- **Статус:** Открыто.
- **Приоритет:** Средний.
- **Файл:** `include/ace/net.h` (`listener_entity::accept(sockaddr*, const
  socklen_t*, int)`, `accept_query` constructor).
- **Симптом:** public overload принимает `const socklen_t*`, но передаёт его
  constructor-у, ожидающему writable `socklen_t*`; kernel accept изменяет длину.
  Template body не диагностируется, пока overload не инстанцирован, поэтому
  текущая сборка проходит.
- **Предлагаемое решение:** публично принимать корректный in/out pointer либо
  изменить API на безопасную owned result structure; не использовать const-cast.
- **Проверка решения:** отдельный consumer compile-test инстанцирует overload;
  runtime loopback проверяет обновлённые address и addrlen, short buffer и error.
  Обновить Doxygen direction `[in,out]`.

### B57. `channel::pending_push()` повторно перемещает один payload в retry-loop

- **Статус:** Открыто; статически подтверждено, runtime зависит от контракта
  внешней queue.
- **Приоритет:** Высокий для move-only payloads.
- **Файл:** `include/ace/futures/channel.h` (оба `pending_push` overload).
- **Симптом:** каждая неуспешная итерация вызывает
  `_container.push(std::forward<data_t>(data))`. Если failed bounded push имеет
  право переместить аргумент до сообщения overflow, следующая попытка отправляет
  moved-from value. Rvalue-reference overload также удерживает reference через
  suspension, что требует явного lifetime contract.
- **Предлагаемое решение:** проверить контракт nukes queue; хранить payload во
  владеющем coroutine frame и перемещать ровно на успешной commit-операции либо
  использовать API, гарантирующий отсутствие consume при failure. Удалить
  дублирующий overload, если он создаёт dangling-reference риск.
- **Проверка решения:** bounded-full channel с move-only tracked payload,
  несколькими suspend/retry, producer cancellation и destruction source после
  вызова; доставляется исходное значение ровно один раз, counters согласованы.

### B58. `service_traits::touch()` и `inspect()` возвращают разные instances

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/traits/service.h` (`touch_impl()`, `inspect()`,
  shared detached accessors).
- **Симптом:** обе функции объявляют собственный function-local static
  `derived_t instance`. В thread-local mode `touch` использует thread-local
  instance, а `inspect` — отдельный process-static; в shared mode также создаются
  два разных объекта. Instance fields и `_shared_detached` читаются/пишутся не у
  того объекта, который выполняет `ping()`.
- **Причина маскировки:** clock/kernel services в основном используют static или
  thread-local данные, поэтому текущие тесты не наблюдают identity/state split;
  отдельного service_traits fixture нет.
- **Предлагаемое решение:** единый storage accessor для каждого spawn mode,
  используемый touch/inspect/detach accessors; сохранить ровно одну instance на
  thread либо process согласно контракту.
- **Проверка решения:** test derived service с нестатическими identity/counters,
  адреса touch/inspect, несколько threads, detach/respawn и destruction order.

### B59. Shared service может быть запущен повторно конкурентными `touch()`

- **Статус:** Открыто.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/traits/service.h` (`touch_impl`, `respawn`,
  `_shared_detached`).
- **Симптом:** shared mode выполняет check-then-act: несколько threads читают
  `detached == true`, каждый вызывает `schedule(service(...))`, затем записывает
  false. Один shared instance получает несколько eternal service coroutines.
- **Предлагаемое решение:** атомарно claim-ить право respawn через CAS или
  эквивалентный state machine (`detached/spawning/running/stopping`), публикуя
  state до schedule и откатывая его при failure. Согласовать memory orders и B52.
- **Проверка решения:** barrier-start десятков concurrent touch calls, ровно один
  service loop/runner attachment, повторный spawn только после detach, injected
  scheduling failure, TSAN.

### B60. Type-erased storage `kernel_entity::_params` не проверяет size/alignment

- **Статус:** Открыто; защитный инвариант отсутствует.
- **Приоритет:** Средний.
- **Файл:** `include/ace/services/kernelic.h` (`kernel_entity`, constructor,
  `action_templ`).
- **Симптом:** tuple параметров placement-new размещается в фиксированном
  `uintptr_t _params[8]`, но нет `static_assert(sizeof(tuple) <= sizeof(_params))`
  и проверки alignment. Новый/изменённый io_uring wrapper может тихо записать за
  storage; тип также копируется без явного destruction contract.
- **Предлагаемое решение:** зафиксировать compile-time size/alignment/triviality
  constraints либо заменить storage на корректный type-erasure с destroy/move.
  Не расширять buffer наугад без инвентаризации всех signatures.
- **Проверка решения:** compile-time checks всех текущих submit instantiations,
  deliberately oversized/non-trivial tuple diagnostic, deferred enqueue/move/
  apply/destruction под sanitizers.

### B61. Compose/channel/cutex tests не проверяют заявленные операции

- **Статус:** Открыто; тестовый аудит 2026-08-27.
- **Приоритет:** Высокий.
- **Файлы:** `tests/compose_extra_fixture.cpp`,
  `tests/channel_extra_fixture.cpp`, `tests/cutex_extra_fixture.cpp`.
- **Ложноположительные сценарии:** `operator_pipe` вообще не использует
  `operator>>`; `or_await_left_wins` принимает победу любой ветки при 10 ms против
  2000 ms; `and_await_both_succeed` использует одинаковые timers и marker после
  await не доказывает ожидание обеих веток; `mpsc_channel` имеет одного producer
  и проверяет только сумму; `proxy_double_isolate` дважды вызывает `release()`, а не
  `isolate()`. Все эти тесты проходят в свежей GCC/ASan-сборке.
- **Предлагаемое решение:** заменить каждый сценарием через фактический публичный
  API и наблюдаемое различающее поведение. Не переименовывать тест под текущую
  слабую проверку, если заявленная возможность должна поддерживаться.
- **Проверка решения:** regressions должны быть mutation-sensitive: удаление
  tested operator/второй branch/одного producer/второго isolate обязано приводить к
  failure. Для async ordering использовать barrier/channels, а не только wall
  clock; обновить fixture map и статусы в `agents/TESTING.md`.

### B62. Tests roaming/polling/multi-runner/interrupt не наблюдают семантику

- **Статус:** Решено 2026-08-30: tests наблюдают flags, pools, runner IDs и active interrupt.
- **Приоритет:** Высокий.
- **Файлы:** `tests/spawn_extra_fixture.cpp`,
  `tests/cross_mechanic_fixture.cpp`, `tests/dispatcher_fixture.cpp`.
- **Ложноположительные сценарии:** `roaming_true/false` и `polling_true` проверяют
  только marker completion, не flag, routing или service pool;
  `multi_runner_spawn` считает результаты, но не доказывает использование разных
  runner-ов; `interrupt_during_timeout` вызывает interrupt уже после завершения
  `ace::run()`; signal tests завершаются `SUCCEED()` после push/reset.
- **Предлагаемое решение:** публиковать runner identity и наблюдаемые lifecycle
  transitions через public futures/handles; вводить barrier, чтобы interrupt
  происходил во время suspended timeout; проверять содержимое/эффект signals и
  отсутствие stale state. Не читать private fields ради удобства теста, если
  observable public path существует.
- **Проверка решения:** каждый true/false mode даёт различимый результат;
  multi-runner test видит минимум два runner ID; interrupt отменяет/прерывает
  именно активное ожидание; repeated/shuffled прогон не зависит от B14.

### B63. Filesystem и socket echo tests могут пройти без единой успешной операции

- **Статус:** Открыто; тестовый аудит 2026-08-27.
- **Приоритет:** Критический для интеграционного покрытия.
- **Файлы:** `tests/fs_fixture.cpp`, `tests/socket_echo_fixture.cpp`.
- **Ложноположительные сценарии:** fs helpers молча выходят при open/read failure,
  а tests проверяют только `ace::empty()`; записанные bytes и прочитанный content
  не сравниваются. Socket helpers делают `co_return` при любом
  socket/bind/listen/connect/accept failure; send/recv payload только печатается,
  tests снова проверяют empty. ZC client сравнивает положительный byte count с
  `EXIT_SUCCESS == 0`. Фиксированные ports 8000/8001/9000/9001 создают collisions.
  `flexing.txt` и `test_write_read.txt` не очищаются fixture-ом.
- **Предлагаемое решение:** helpers должны всегда публиковать structured outcome
  со stage/error/byte-count/payload; любое неожиданное системное отклонение —
  явный failure, а unsupported environment — явный skip только по заранее
  определённой причине. Использовать unique temporary paths и ephemeral/derived
  ports, cleanup в RAII/TearDown.
- **Проверка решения:** exact file contents/size и exact пять framed messages в
  обе стороны; partial send/recv и errors; тесты демонстративно падают при
  invalid path/port/disabled listener. Нужна граница сообщений: TCP не сохраняет
  send boundaries, поэтому нельзя считать один `recv_buf` одним message без
  framing/EOF protocol.

### B64. Timer tests публиковали requested values вместо фактического времени

- **Статус:** Частично решено 2026-08-27.
- **Приоритет:** Высокий.
- **Файл:** `tests/timer_fixture.cpp`.
- **Исходные ложноположительные сценарии:** `do_timer_on_runner_test` отправлял
  в channel исходную duration, поэтому tolerance проверял вход теста;
  `do_expire_on_runner_test` отправлял заданный deadline, а не wake timestamp;
  `timeout_short` допускал elapsed >= 0 для timeout 10 ms. Parallel test создавал
  100000 timers в correctness suite, имел слабую sum-проверку и одновременно
  служил benchmark.
- **Решение:** runner timer/expire tests теперь измеряют `steady_clock`
  непосредственно вокруг await, сопоставляют уникальный timer ID с
  requested/observed timestamps и проверяют нижнюю границу. В B84 (2026-09-25)
  у relative test убрана не гарантированная scheduler-ом верхняя граница;
  добавлены exact-once ID и проверка reported duration по исходному запросу.
  Absolute expire сравнивает wake timestamp с deadline. Correctness-нагрузка
  уменьшена до 1100 timers, тяжёлая 100k-нагрузка оставлена BM3.
- **Уточнение параллельного сценария.** После исправления точности все 1100
  замеров могли совпасть с запросами при отсечении дробной миллисекунды.
  Требование строго большего суммарного времени ошибочно отвергало такую
  доставку. Проверяются все идентификаторы и нижняя граница каждого срока
  в микросекундах. Суммарная задержка не может скрыть ранний выход.
- **Проверка решения:** zero/sub-ms/boundary wheel slots, concurrent timers,
  multi-runner и базовый cancel; статистически устойчивые допуски без принятия
  мгновенного completion; 10 shuffled повторов по B34.
- **Осталось:** отдельные negative-duration и cancel-before/after-clock boundary
  regressions T2/T5-T7; базовая cancellation остаётся покрыта
  `cross_mechanic_fixture.cancel_spawned_with_timeout`.

### B65. Ownership/console/outcast tests используют `SUCCEED` вместо наблюдаемых инвариантов

- **Статус:** Открыто; тестовый аудит 2026-08-27.
- **Приоритет:** Высокий.
- **Файлы:** `tests/io_any_fixture.cpp`, `tests/console_fixture.cpp`,
  `tests/io_hanged_fixture.cpp`, `tests/context_fixture.cpp`,
  `tests/promise_traits_fixture.cpp`, `tests/queue_fixture.cpp`.
- **Ложноположительные сценарии:** все `io_any` lifecycle tests не считают
  move/destruction/deleter; console tests проверяют только отсутствие exception,
  не bytes/newline/format; outcast capture tests проходят даже при `capture ==
  false`, а `hanged_command_defaults` вопреки `agents/TESTING.md` намеренно не
  проверяет defaults; `kernel_register_files` выполняет assertions только
  внутри успешной ветки
  `pipe()` и молча проходит при failure; layout/buffer/queue gaps описаны в
  B41/B45/B46. Layout gap B13 закрыт exact-size и canary regressions.
- **Предлагаемое решение:** tracked payloads/canaries/counters, deterministic
  stdout sink/capture без реального kernel console, обязательный ASSERT на
  resource acquisition, точные command reset/retain semantics. Разделить
  standalone runner tests от console/io_uring, чтобы B38 не скрывал их смысл.
- **Проверка решения:** tests должны падать при пропуске deleter, double move,
  stale command field, неверном newline и нулевом frame-size metadata; включить
  LSan-capable job либо эквивалентное arena/pool accounting.

### B66. Sanitizer/test-discovery configuration не даёт надёжной общей проверки

- **Статус:** Решено 2026-08-27.
- **Приоритет:** Высокий.
- **Файлы:** `meson.build`, `discover_tests.py`, `agents/TESTING.md`.
- **Симптом:** test target всегда принудительно включает только ASan и задаёт
  `detect_leaks=0` для discovered GTests, поэтому queue/buffer ownership leaks не
  обнаруживаются. UBSan/TSan jobs отсутствуют. `ace_tests.discovery_consistency`
  не получает это env и в свежих GCC/Clang build-dir падает до сравнения списка:
  LeakSanitizer не может работать в текущем ptrace environment. При ручном
  `ASAN_OPTIONS=detect_leaks=0` verify проходит; актуально он подтверждает 304
  GTest, а Meson регистрирует 306 тестов. При одновременно включённых tests+benchmarks могут
  дополнительно регистрироваться tests fallback-проекта Google Benchmark, что
  искажает ACE count.
- **Решение:** `test_sanitizers` создаёт отдельные ASan, ASan+UBSan и TSan
  profiles, не позволяя смешать TSan с другими runtimes. Единый
  `tests/sanitized_test_runner.py` оборачивает GTests, discovery и entry helper,
  задаёт strict sanitizer options и probe-ит LSan. `enabled` requires leak-capable
  environment; `auto` отдаёт Meson SKIP (77) для отдельного capability test
  under ptrace, но продолжает correctness checks с `detect_leaks=0` только там.
  ACE registrations имеют suite `ace`; fallback Google Benchmark получает
  `tests=disabled`.
- **Проверка:** Clang 22 ASan: discovery OK и LSan capability SKIP under ptrace.
  GCC 16 ASan+UBSan и TSan clean directories: targeted B29/B68, launcher и
  discovery 6/6. Full suite remains environment-limited only by successful I/O.

### B67. Пользовательская и агентская документация противоречит текущему коду

- **Статус:** Решено 2026-09-21.
- **Приоритет:** Средний.
- **Файлы:** `README.md`, `agents/INDEX.md`, `agents/TESTING.md`,
  `agents/ISSUES.md`, Doxygen изменённых scheduler/I/O/timer/container APIs.
- **Расхождения:** README называл lazy `automaton<T>` eager, а Nukes new/delete
  backend — process-lifetime pool. INDEX и TESTING расходились по inventory,
  карте fixtures и результатам проверок; несколько описаний тестов не
  соответствовали фактическим assertions. B11/B47 описывали прежнюю реализацию,
  а B52/B77 были закрыты до проверки оставшихся failure paths.
- **Решение:** coroutine table/diagram и allocator contract исправлены по коду;
  карты fixtures и test names сверены с source discovery, результаты sanitizer
  прогонов отделены от исторических записей. README/INDEX/Doxygen описывают
  allocation error contract, timer registration и transactional worker startup.
  B11/B47/B52/B77 актуализированы вместе с проверяющими их regressions.
- **Проверка:** ручная сверка с кодом и test assertions; source discovery
  подтверждает inventory, полный Meson run включает runtime discovery
  consistency. Coverage percentage сохранён с датой исходного измерения;
  новый coverage run не заявляется.

### B68. Nukes freelists размещают over-aligned nodes в обычном `malloc` storage

- **Статус:** Решено 2026-08-27; исправления опубликованы в закреплённом Nukes
  commit `7fe452b2054f97c0ec3d707dfd934b5474fcc1fe` без локального patch.
- **Приоритет:** Критический.
- **Файлы и граница ACE:**
  `subprojects/nukes/include/nukes/dynamic/{mpmc,spmc,regular}_freelist.h`,
  `nukes/details/node_types.h`, `nukes/details/constants.h`; ACE инстанцирует эти
  контейнеры в `include/ace/futures/channel.h`, runner/signal/arena/id allocator.
- **Симптом:** `dyn_node<T>::_data` получает alignment
  `bit_ceil(sizeof(T))`, из-за чего вложенный node ACE достигает alignment 128.
  Freelist выделяет его через `malloc(sizeof(node_t))`, который гарантирует лишь
  fundamental/max alignment, и выполняет placement-new по потенциально
  misaligned адресу. Комбинированный GCC ASan+UBSan остановился до GTest на
  `mpmc_freelist::capture()` для глобального `ace::bus<int>` с сообщением
  `store to misaligned address ... requires 128 byte alignment`.
- **Решение:** `word_alignment<T>` derives from real `alignof(T)` rather than
  `bit_ceil(sizeof(T))`. New internal `node_allocation.h` uses matched aligned
  new/delete above `max_align_t`; all MPMC/SPMC/regular initial and growth
  allocations and teardown paths use it. Teardown preserves the existing
  freelist protocol in which `release()` has already destroyed a returned payload.
- **Регрессии и проверка:** `nukes_alignment_fixture` validates recovered node
  and payload addresses for alignments 1/8/16/32/64/128/256 across all three
  freelists and capture/release/capture. Clang 22 ASan target repeats pass; clean
  GCC 16 ASan+UBSan and TSan targeted suites pass without B68 diagnostics.

### B69. `mpmc_freelist` move operations leave source ownership intact

- **Статус:** Открыто; обнаружено при B68 move-path audit 2026-08-27.
- **Приоритет:** Высокий.
- **Файл:** `subprojects/nukes/include/nukes/dynamic/mpmc_freelist.h`.
- **Симптом:** move constructor and move assignment copy `_head`, `_tail` and
  `_dummy_ptr` but do not clear the source. Destruction of both objects can
  release the same node chain twice.
- **Требуемое решение:** transfer ownership transactionally, release an existing
  destination chain in assignment, and null all source pointers. Add a focused
  ASan regression for nonempty move construction/assignment.
- **Проверка решения:** repeated move construction and assignment of nonempty
  MPMC freelists under ASan/UBSan and TSan; no double free/leak and source empty.

### B70. Завершённый outcast command удерживал payload после возврата в pool

- **Статус:** Решено 2026-08-27.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/io.h` (`io::outcast::command::on_result()`).
- **Симптом:** successful fire-and-forget writes возвращали command через
  `raw_release()` с живым `io::buffer`. Следующий move-assignment перетирал pointers
  старого payload, а последний cached payload переживал teardown без destructor;
  полный LSan-прогон показывал многочисленные leaks из console/timer output.
- **Решение:** completion очищает buffer до `raw_release()`, сохраняя intended
  lifetime самого command и освобождая принадлежащие buffer arena chunks.
- **Регресс-тест:**
  `io_entity_fixture.file_output_reuses_completed_outcast_commands_without_payload_leaks`;
  полный host ASan+LSan-прогон не сообщает leaks, Meson suite проходит 312/312.
- **Связь с B37:** исправлен successful completion lifecycle. Reject/fallback
  ownership после успешной инициализации ring остаётся отдельной открытой B37.

### B71. Kernel availability preflight запускал thread-local service на чужом runner

- **Статус:** Решено 2026-08-27.
- **Приоритет:** Критический.
- **Файлы:** `include/ace/services/kernelic.h`
  (`kernel_controller::available()`, `initialization_error()`),
  `tests/io_entity_fixture.cpp`.
- **Симптом:** B38 preflight вызывал `touch(nullptr)`. После migration запрос
  создавался на worker thread, но round-robin мог поставить polling service на
  другой runner/thread с другим thread-local ring. CQE не обрабатывался,
  coroutine и последующий close оставались suspended; LSan показывал два task
  node leaks.
- **Решение:** status methods передают в `touch()` текущий runner pool. Service
  опрашивает тот же thread-local ring, на котором выполняется preflight/submit.
- **Регресс-тест:**
  `io_entity_fixture.connection_link_read_preserves_runner_after_migration`
  проходит 20/20 host repeats; весь `io_entity_fixture` проходит 28/28 одним
  ASan+LSan-процессом без leaks; Meson suite проходит 312/312.

### B72. Thread-local arena не переживает teardown статической Nukes queue

- **Статус:** Решено 2026-08-27.
- **Приоритет:** Критический.
- **Файлы:** `include/ace/core/arena.h`, `include/ace/core/dispatcher.h`,
  `subprojects/nukes/include/nukes/details/node_allocation.h`,
  `tests/arena_fixture.cpp`, `tests/nukes_alignment_fixture.cpp`.
- **Симптом:** настройка `node_allocation` через `arena_allocator<T>` помещала
  storage статических ACE queue в thread-local `arena`. При shutdown TLS arena
  разрушалась до статической queue, и её destructor обращался к уже освобождённой
  node storage; Clang ASan сообщал use-after-free.
- **Решение:** ACE однократно настраивает singleton `node_allocation` шаблоном
  `nukes_node_allocator<T>`. Он использует независимый от thread lifetime
  process-wide new/delete backend `nukes_node_arena`; прежний `arena_allocator<T>` остаётся
  thread-local allocator для coroutine, I/O и backup storage.
- **Регрессии и проверка:** `nukes_alignment_fixture` проверяет отсутствие legacy
  `sync`, destruction payload для `release`/`raw_release`.
  `arena_fixture.nukes_node_allocator_uses_durable_arena_and_preserves_overalignment`
  проверяет lifetime и alignment 256. Clang 22 ASan shuffled repeats проходят
  без прежнего teardown UAF.

### B74. Coroutine frame переживал thread-local arena внешнего producer-а

- **Статус:** Решено 2026-08-30.
- **Приоритет:** Критический.
- **Файлы:** `include/ace/core/arena.h`, `include/ace/core/runner.h`,
  `tests/arena_fixture.cpp`, `tests/dispatcher_fixture.cpp`.
- **Симптом:** внешний thread создавал и передавал task в `schedule()`, завершался
  до `run()`, а TLS arena освобождала frame, оставшийся в dispatcher queue; ASan
  фиксировал heap-use-after-free. Дополнительно `attach()` ошибочно публиковал
  external work в single-thread local `reg_queue`, теряя задачи.
- **Решение:** каждый arena chunk удерживает owner-storage reference; thread exit
  только retires owner, а последний foreign release дренирует и уничтожает pool.
  `attach/attach_front` выбирают local fast path только по фактическому
  `current_runner_ptr`, иначе используют MPSC insertion queue. Foreign arena
  release переведён на allocation-free intrusive stack; небезопасные переходы
  Nukes insertion freelist сериализованы, при этом async destructor выполняется
  вне lock для re-entrant backup scheduling.
- **Регрессии:** `arena_fixture.owner_storage_outlives_departed_thread` и
  `dispatcher_fixture.concurrent_schedule_producers_preserve_every_task` под
  ASan и TSAN.

### B75. Dynamic Nukes queues небезопасно переиспользуют nodes при конкурентном доступе

- **Статус:** Решено 2026-08-30.
- **Приоритет:** Высокий.
- **Файлы:** `subprojects/nukes/include/nukes/dynamic/{mpsc,mpmc}_queue.h`,
  `{spmc,mpmc}_freelist.h`; потребители `include/ace/futures/channel.h` и
  `include/ace/core/signal.h`.
- **Симптом:** TSAN фиксирует одновременную инициализацию freelist node и запись
  queue dummy/next по одному адресу при штатных MPSC/MPMC producer-consumer
  сценариях. Отдельно sender-first bidirectional channel может оставить stale
  waiter, поэтому dispatcher regressions больше не используют channel как
  побочный collector.
- **Решение:** исправления опубликованы в Nukes; `subprojects/nukes.wrap`
  закрепляет commit `7fe452b2054f97c0ec3d707dfd934b5474fcc1fe` без локального
  patch. Commit включает обязательный `dynamic/serialized_freelist.h`.
  Tail handoff использует `acq_rel`;
  freelist metadata сериализована коротким per-instance gate с destruction и
  reconstruction payload вне gate; MPMC/roaming consumers сериализуют только
  head/reclamation. Move обнуляет source.
  Глобальной блокировки и общего contention между queue instances нет.
- **Интеграция:** channel связывает publication data и waiter коротким локальным
  gate и выполняет post-registration recheck. Router возвращает ownership result,
  поэтому runner безопасно освобождает in-place router до immediate reattach;
  cancel reattaches собственный node последним. Signal pipe использует исправленную
  MPMC queue без отдельной сериализации. Runner переключает task source после
  фактических 16 pulls, а не после первого, сохраняя sender-first FIFO progress.
- **Проверка:** пять текущих direct concurrency tests покрывают MPSC 4P/1C,
  MPMC 4P/4C, exact-once, FIFO, node reuse, move и teardown. Вместе с пятью
  alignment/lifetime tests прошли 50 executions под ASan+UBSan 2026-09-21;
  полный host suite также прошёл. Исторические GCC 16 TSan direct/integration
  и Clang 22 ASan channel runs описаны в `agents/TESTING.md`.
  BM25 фиксирует baseline/current в `agents/BENCHMARKS.md`.

### B76. Overflow path резервировал и отправлял неприготовленные SQE

- **Статус:** Решено 2026-08-30.
- **Приоритет:** Критический.
- **Файлы:** `include/ace/services/kernelic.h`, `tests/base_fixture.cpp`,
  `tests/context_fixture.cpp`.
- **Симптом:** host full suite завершал только 4096 из 6000 pipe reads в
  `base_fixture.kernelic_overflow_buffer_stress`; CQE второй волны повторно
  указывали на уже завершённые observers. Отдельно `context_fixture.do_runner_test`
  ошибочно ожидал, что один bounded `runner::run()` полностью дренирует
  асинхронный console service.
- **Корневая причина:** `submit()` вызывал `io_uring_get_sqe()` до проверки
  `_queries < max_entries`. После потребления первой SQ kernel снова возвращал
  slots, но overflow branch буферизовал запросы, оставляя зарезервированные SQE
  неприготовленными; следующий `io_uring_submit()` отправлял их со stale
  `user_data`. Standalone runner test не учитывал документированный лимит 128
  pulls на один вызов.
- **Решение:** SQE запрашивается только внутри доступной capacity branch;
  operation готовится до установки observer `user_data`, overflow не изменяет
  SQ tail до `kernel_entity::apply()`. Standalone runner regression выполняет
  bounded calls до полного drain.
- **Проверка:** `kernelic_overflow_buffer_stress` завершает все 6000 запросов и
  `do_runner_test` оставляет runner пустым; targeted host repeats прошли 10/10 и
  50/50 соответственно.

### B77. `run()` принимал несогласованный multi-runner empty snapshot

- **Статус:** Решено 2026-09-21: epoch-validation дополнен непрерывным
  runnable accounting при immediate reattach.
- **Приоритет:** Критический.
- **Файлы:** `include/ace/core/dispatcher.h`, `include/ace/core/runner.h`
  (`yank`, `yank_service`), `include/ace/futures/reattach.h`,
  `tests/cutex_fixture.cpp`, `tests/base_fixture.cpp`.
- **Симптом:** `cutex_fixture.cutex_race` нестабильно возвращался из первого
  `ace::run()` при `ace::empty() == false` и незавершённом счётчике. После
  уничтожения fixture оставшиеся racers обращались к освобождённому `cutex`,
  что ASan диагностировал как heap-use-after-free.
- **Корневая причина:** `empty()` сканирует runners последовательно. Во время
  cross-runner handoff scan мог сначала увидеть destination пустым, затем задача
  публиковалась в него, source обнулялся, и поздняя часть scan видела source уже
  пустым. `_activity_epoch` фиксировал переход, но `run()` не сравнивал epoch
  после завершения O(N) scan.
- **Частичное решение 2026-08-30:** empty snapshot принимается только при одинаковом activity epoch
  до и после scan; при изменении epoch scan повторяется. Проверка остаётся в
  cold quiescence path и не добавляет операций в `schedule()`/runner hot path.
- **Историческая проверка:** `cutex_fixture.cutex_race` воспроизводил преждевременный возврат
  в 6 из 20 диагностических прогонов до исправления. После исправления Clang 22
  ASan прошёл 100 in-process повторов обоих cutex race-сценариев и 100 отдельных
  процессов `cutex_race`; GCC 16 TSan прошёл 20 повторов обоих сценариев без
  race diagnostics; полный host Clang 22 ASan Meson suite прошёл 334/334,
  затем три повторных полных прохода — 1002/1002.
- **Оставшаяся причина:** при `redirect() == false` runner сначала вызывает
  `release_runnable()`, затем очищает router и вызывает `reattach()`. Когда
  мигрирует последняя runnable-задача, между release и acquire на destination
  все loads действительно равны нулю. Dispatcher может выполнить весь scan
  внутри этого окна с неизменившимся epoch и вернуть управление до завершения
  задачи. Та же последовательность присутствует в `yank_service()`.
- **Проверка ревью 2026-09-21:** существующий ASan-бинарник с
  `--gtest_filter=base_fixture.reattach_cross_runner_migration
  --gtest_repeat=1000 --gtest_brief=1` в повторном прогоне дал 916 успешных и
  84 неуспешных повторения: 0–1 результатов вместо двух, иногда
  `ace::empty() == false` после `run()`. Существующий, более старый чем HEAD,
  benchmark-бинарник с `--benchmark_filter=^bm_reattach_migration$
  --benchmark_min_time=0.01s --benchmark_repetitions=3` сообщил
  `Dispatcher not empty after reattach test` во всех трёх повторах.
  Бинарники не пересобирались; benchmark не является подтверждением сборки
  HEAD или измерением исправления. LSan был недоступен под ptrace; TSan-бинарник
  не запустился из-за отсутствующей `libgtest.so.1.17.0`.
- **Решение:** в `yank()` и `yank_service()` source вызывает
  `release_runnable()` после публикации через reattach, сохраняя непрерывный
  load до destination acquire. Epoch-validation остаётся обязательной для
  согласованного multi-runner snapshot.
- **Регрессии:** `runner_fixture.declined_redirect_retains_source_load` и
  `polling_declined_redirect_retains_source_load` детерминированно наблюдают
  публичный source load до publication. В
  `dispatcher_fixture.last_task_migration_completes_in_one_run` последняя
  regular/polling task завершает 400 migrations за один `ace::run()`.
- **Проверка:** полный Clang 22 ASan+UBSan/LSan host suite и десять shuffled
  повторов scheduler/allocation/cutex набора прошли без diagnostics.

### B78. Обязательные входы сборки отсутствовали в Git

- **Статус:** Решено; отсутствовавшие файлы сохранены в commit `39de353`,
  dependency delivery обновлён 2026-09-21.
- **Приоритет:** Высокий (P1).
- **Файлы:** `subprojects/nukes.wrap`, `meson.build`,
  `tests/nukes_alignment_fixture.cpp`, `tests/nukes_concurrency_fixture.cpp`,
  `tests/service_fixture.cpp`, `tests/sanitized_test_runner.py`,
  `tests/sanitized_test_runner_test.py`.
- **Симптом:** wrap требовал отсутствующий в Git dependency patch, а Meson
  ссылался на пять untracked test/tooling files. Локальное дерево скрывало
  отсутствие обязательных входов; чистый checkout не воспроизводил сборку.
- **Решение:** с разрешения пользователя отсутствовавшие файлы добавлены в Git
  и сохранены в `39de353`. Исправленный Nukes, включая недостающий header,
  опубликован в отдельном репозитории и закреплён на
  `7fe452b2054f97c0ec3d707dfd934b5474fcc1fe`; старый patch и `diff_files`
  удалены. Generated files, dependency checkouts, caches и посторонние patches
  не добавляются.
- **Проверка:** source/runtime discovery и обе Python infrastructure unit suites
  входят в успешный полный host Meson run. Изолированные текущие ACE sources
  с чистым checkout опубликованного Nukes без patch прошли GCC 16
  ASan+UBSan/LSan Meson suite 348/348. Новые fixture/helper files видимы Git;
  сборка не зависит от прежнего локального dependency дерева.

### B79. Ошибка создания workers разрушает TLS services начавших работу задач

- **Статус:** Решено 2026-09-21.
- **Приоритет:** Средний (P2).
- **Файл:** `include/ace/core/dispatcher.h` (`run`, `ensure_workers`,
  `worker_tf`, `stop_workers`).
- **Симптом:** первый worker мог начать timer/I/O-задачу, пока создавались
  остальные. Отказ следующего `std::jthread` останавливал уже созданные threads
  и уничтожал TLS services незавершённых задач; retry не восстанавливал их state.
- **Причина:** `_run_active` устанавливался до `ensure_workers()` и сразу
  допускал workers к исполнению; rollback не имел отдельного startup barrier.
- **Решение:** `_run_active` резервирует единственный вызов `run()`, а отдельный
  `_execution_enabled` открывается только после успешного создания всех workers.
  При отказе workers завершаются, не начав задач, очередь остаётся для retry.
- **Регрессия:**
  `dispatcher_fixture.partial_worker_start_failure_preserves_tasks_for_retry`
  инъецирует `std::system_error` перед вторым worker, проверяет нулевой счётчик
  начатых timer-задач после отказа и exact-once completion после retry.
- **Проверка:** полный Clang 22 ASan+UBSan/LSan host suite и десять shuffled
  повторов scheduler/allocation/cutex набора прошли без diagnostics.

### B73. Cached timestamp мог преждевременно завершать relative и absolute timers

- **Статус:** Решено 2026-08-28.
- **Приоритет:** Высокий.
- **Файлы:** `include/ace/services/clock.h`, `include/ace/futures/timeout.h`,
  `tests/timer_fixture.cpp`.
- **Симптом:** `cached_now()` обновлялся только каждый 16-й вызов. Relative timer
  мог вычисляться от timestamp, взятого до длительной coroutine работы, а
  `expire` превращал absolute deadline в relative duration при construction.
  Дополнительно вычисление deadline от отстающего `_release_bound` смешивало
  логический cursor wheel с наблюдаемым monotonic временем.
- **Решение:** relative timer один раз читает `steady_clock` при регистрации,
  вычисляет округлённый вверх absolute deadline и сразу вставляется в wheel.
  `clock::ping()` читает fresh timestamp для продвижения wheel. Absolute timers
  сохраняют исходный deadline, положительные sub-ms durations округляются вверх
  до 1 ms, а `_release_bound` остаётся только логическим cursor wheel. Pending
  arming, epoch state и дополнительный slot requeue полностью удалены.
- **Уточнение точности.** Сохранён свежий timestamp регистрации. Теперь
  округляется только длительность, а фаза хранится в записи таймера.
  Открытый слот проверяется уже при достижении дедлайна. Тесты
  `runner_fixture.wheel_*` проверяют выдачу в срок, отмену и повторную
  регистрацию из деструктора роутера, в том числе при скачке через каскад.
- **Проверка больших партий.** При активных часах и пустой локальной
  очереди раннер мог засыпать между раундами, хотя во внешней очереди
  уже лежали задачи. Теперь `is_polling()` проверяет обе очереди,
  а последний снятый таймер сбрасывает подсказку о сроке сна при опросе.
  Это воспроизводят `external_queue_prevents_polling_backoff` и
  `wheel_cancellation_withdraws_poll_deadline`. Смешанные дробные сроки,
  отмену после сортировки и равные фазы проверяет
  `wheel_mixed_phases_keep_ties_and_cancellation`. Лимит в 1024 выдачи
  и вторую проверку с той же отметкой времени покрывает
  `wheel_mixed_phases_survive_release_limit`.
- **Повторный вход при отмене.** Раньше `detach()` возвращал задачу
  раннеру до снятия таймера. Деструктор роутера видел в колесе эту же
  запись и мог повторно выбрать её для выдачи. Теперь к моменту
  уничтожения роутера запись уже снята, счётчик уменьшен. Проверка
  `wheel_detach_unlinks_before_router_retirement` воспроизводит
  прежнее состояние и проверяет повторный вызов `advance()`.
- **Повторный вход при срабатывании.** Раньше `advance()` вычитал число
  срабатываний после выдачи всей партии. Деструктор последнего роутера
  видел непустое колесо. Теперь каждое срабатывание проходит через тот же
  `detach()`, что и отмена. В `wheel_expiry_accounts_before_router_retirement`
  колесо при двух выдачах переходило через состояния `false, false` по
  `empty()`. После исправления результат равен `false, true`.
- **Регрессии и проверка:** `timeout_uses_registration_timestamp`,
  `timeout_while_release_budget_is_exhausted`,
  `timeout_positive_submillisecond_never_completes_early`,
  `expire_past_deadline_beats_new_relative_timeout`, усиленные timer/expire tests;
  22/22 targeted и 150/150 shuffled repetitions прошли.

### B36. `is_debug` имел инвертированную семантику

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файлы и символы:** `include/ace/core/tools/macro.h` (`is_debug`),
  `include/ace/core/arena.h` (все compile-time условия по флагу).
- **Симптом:** `is_debug` был `true` при определённом `NDEBUG`, то есть в
  release-сборке, а debug-сборка получала `false`. Условия в `arena.h` были
  построены вокруг этой инверсии и не соответствовали имени публичного флага.
- **Решение:** `is_debug` теперь определяется как `true` только при отсутствии
  `NDEBUG`; все arena-условия используют прямую семантику флага. Benchmark
  target явно получает `b_ndebug=true`, поскольку `debug=false` и `-O3` сами по
  себе не определяют `NDEBUG`.
- **Регресс-тест:** `arena_fixture.is_debug_matches_build_configuration`,
  compile-time guard в `benchmarks/environment.h`, debug-сборка и отдельная
  компиляция с `-DNDEBUG` со статической проверкой `is_debug == false`.

## TODO в исходном коде

Записи T1–T9 сохранены как исторический снимок технического долга.
Поздние решения приведены ниже; наличие старой записи не является
разрешением на реализацию.

| ID | Файл | TODO |
|----|------|------|
| T1 | `include/ace/futures/channel.h` | Решено B75: channel cancel сохраняет node-wise drain, чтобы гарантированно reattach собственный in-place router последним. |
| T2 | `include/ace/core/async.h:55` | Перенести yield operation в generator. |
| T3 | `include/ace/core/dispatcher.h:295` | Вернуть отложенную логику после появления spawn groups. |
| T4 | `include/ace/core/traits/promise.h:73` | Перенести promise routers в rules. |
| T5 | `include/ace/core/runner.h:89` | Найти способ сохранить важную валидацию без предупреждения компилятора. |
| T6 | `include/ace/core/runner.h:193` | Добавить поддержку automaton. |
| T7 | `include/ace/core/runner.h:203` | Добавить поддержку automaton во втором пути attach/carrier. |
| T8 | `include/ace/io.h:321` | Улучшить cancel с удалением из локальной submission queue. |
| T9 | `include/ace/core/traits/routing.h:228` | Заменить `memcpy` на копирование только указателя. |

## Открытые технические нюансы

### N2. Arena utilization counter не считает все операции

- **Статус:** Открыто.
- **Приоритет:** Низкий.
- **Файл:** `include/ace/core/arena.h`.
- **Нюанс:** счётчик cadence увеличивается только в ветке формулы утилизации;
  ветки `max == 0` и `occupied == 0` его не меняют. Нумерация не соответствует
  фактическому числу alloc/dealloc операций.
- **Проверка решения:** тест cadence для всех трёх веток с явно заданным числом
  операций.

### N3. Debug arena stats включают служебные аллокации PMR

- **Статус:** Открыто, требуется решение о контракте.
- **Приоритет:** Низкий.
- **Файл:** `include/ace/core/arena.h`.
- **Нюанс:** `live_system_chunks` и `pool_held_bytes` учитывают upstream storage
  `std::pmr::unsynchronized_pool_resource`, включая служебные блоки libstdc++.
  Текущие тесты проверяют относительные дельты, но точный публичный смысл метрик
  не зафиксирован.
- **Проверка решения:** документированный контракт stats и независимые от версии
  стандартной библиотеки тесты.

### N5. Benchmark baseline и current измерены при несопоставимой нагрузке

- **Статус:** Открыто, исследуется.
- **Приоритет:** Средний.
- **Область:** результаты производительности в `agents/BENCHMARKS.md` и файлы
  `/tmp/opencode/ace-benchmark-current.json`,
  `/tmp/opencode/ace-benchmark-current-targeted.json`.
- **Нюанс:** baseline и current запускались при различающейся высокой фоновой
  нагрузке. Особенно заметно отличие BM1 `cutex_race_capture`: медиана real time
  изменилась с 296.678 ms до 1317.024 ms, или в 4.44x. Эти данные не позволяют
  отделить изменение реализации от влияния окружения.
- **Предлагаемое решение:** повторно измерить baseline и current в одном спокойном
  окружении, зафиксировав CPU governor/frequency, compiler, build configuration и
  CPU affinity; выполнить несколько повторений и исследовать распределение, а не
  отдельное значение медианы.
- **Ограничение:** не изменять код на основании текущих несопоставимых данных.
- **Проверка решения:** сопоставимые повторные прогоны baseline/current при
  зафиксированном окружении и анализ распределения результатов всех шести
  сценариев, особенно BM1.

### N6. Конвертация и clone `io::buffer` выполняют лишние allocation/move

- **Статус:** Открыто; оптимизация допустима только после B41-B44.
- **Приоритет:** Средний.
- **Файл:** `include/ace/io.h` (`buffer::as<std::string>()`,
  `as<std::vector<std::byte>>()`, `clone()`).
- **Наблюдение:** обе conversions знают `_total_len`, но не делают `reserve`.
  Byte-vector строится по одному `push_back` на byte вместо range copy каждого
  chunk. `clone()` возвращает `std::forward<buffer>(cl)`, что принудительно
  превращает local в xvalue и мешает гарантированному NRVO-style return path.
- **Предлагаемое решение:** после correctness fixes зарезервировать точный итоговый
  размер, копировать contiguous chunk ranges и возвращать named local обычным
  `return cl`. Проверить, можно ли безопасно дать caller-allocated/range API,
  только если текущих overloads недостаточно; новую abstraction заранее не
  добавлять.
- **Correctness-проверка:** empty/single/many chunks, binary NUL bytes,
  prepend/shape/assembled source, exact equality и независимость clone.
- **Benchmark:** добавить отдельные `as_string`, `as_bytes`, `clone` сценарии для
  64 B, 4 KiB, 1 MiB и разного числа chunks при одинаковом total size. Фиксировать
  bytes/sec, allocations, copied bytes и peak memory; несколько прогонов по N5.
  Приёмка — отсутствие новых allocations сверх необходимой destination storage
  и отсутствие regression на single chunk.

### N7. Channel backpressure и cancellation создают polling/thundering herd

- **Статус:** Открыто; сначала исправить B57 и подтвердить семантику.
- **Приоритет:** Средний.
- **Файл:** `include/ace/futures/channel.h`; benchmark BM15.
- **Наблюдение:** full `pending_push` кооперативно повторяет push после `suspend`,
  не регистрируя отдельного producer waiter, поэтому latency/CPU зависят от
  общего polling scheduler. `channel_router::cancel()` дренирует и reattach-ит
  всех consumers, поскольку waiter nodes не имеют адресного cancel/ejection;
  одиночная отмена создаёт O(N) wakeups и cross-runner traffic.
- **Предлагаемое направление:** после фиксации ownership payload оценить отдельные
  producer/consumer waiter queues с адресной O(1) регистрацией/ejection и
  wake-one по освобождению slot. Lifetime node и cancel race должны быть доказаны
  до оптимизации; не переносить проблему в busy spin.
- **Correctness-проверка:** bounded MPSC/MPMC, FIFO согласно выбранному контракту,
  cancel одного waiter не будит/не теряет остальных, close/destruction, runner
  migration и exact-once delivery.
- **Benchmark:** расширить BM15 размерами capacity 1/16/1024, 1..N producers и
  consumers, cancel storms. Фиксировать throughput, suspend/resume и reattach
  counts, CPU time, p95/p99 wait и масштабирование N; сравнивать по N5.

### N8. `dispatcher::run()` пересоздаёт threads и использует фиксированный polling cadence

- **Статус:** Решено 2026-08-30: persistent workers, atomic wake и bounded adaptive backoff.
- **Приоритет:** Средний.
- **Файл:** `include/ace/core/dispatcher.h` (`run()`, `worker_tf()`,
  `worker_round()`).
- **Наблюдение:** каждый `run()` и каждая внешняя do/while-итерация создаёт новый
  vector `std::jthread`, запускает N-1 threads и уничтожает их после polling
  convergence. Worker busy-poll-ит до 1 ms, затем использует фиксированные 1 us
  или 1 ms sleeps. Для коротких повторных workloads thread lifecycle может
  доминировать, а sleeps задают latency floor.
- **Предлагаемое направление:** сначала измерить доли thread startup, useful work,
  spin и sleep. Рассмотреть persistent workers/condition or atomic wait/adaptive
  backoff только с явным dispatcher lifetime/shutdown/reload contract. Нельзя
  сохранять workers дольше owner arena/storage (критическое ограничение проекта).
- **Benchmark:** repeated 0/1/10/100 short tasks при 1/2/4/8/16 runners, burst-idle
  циклы и polling services. Фиксировать wall/CPU time, thread creations,
  wake-to-run p50/p99, idle CPU и throughput. Baseline/current — в одинаковом
  окружении по N5; оптимизация не должна ухудшать timer/cancellation latency или
  завершение runner threads перед owner storage.

## Зафиксированные технические нюансы

### N4. Ownership напрямую созданного и entity-owned `close_query` различается

- **Статус:** Зафиксировано как намеренный контракт API; открытого дефекта нет.
- **Приоритет:** Информационный.
- **Файл:** `include/ace/io.h`.
- **Нюанс:** напрямую созданный `close_query(fd)` остаётся non-owning и при
  уничтожении без await не закрывает FD; `entity::close()` передаёт sole
  ownership возвращаемому query, поэтому discarded query обязан закрыть FD.
- **Причина:** public query не должен неявно отнимать ownership у вызывающего, а
  entity-owned path должен сохранять единственного владельца после потребления
  entity.
- **Поддержание контракта:** сохранять явные Doxygen и тесты обоих путей.
- **Проверка:** `io_entity_fixture.direct_close_query_discard_remains_non_owning`,
  `io_entity_fixture.entity_close_awaited_single_ownership` и
  `io_entity_fixture.entity_close_discarded_single_ownership`.

## Решённые баги

### B25. I/O lengths сужались из `size_t` в `unsigned`

- **Статус:** Решено.
- **Файлы:** `include/ace/io.h`, `include/ace/net.h`,
  `include/ace/services/kernelic.h`.
- **Причина:** read/write queries и kernelic wrappers принимали `unsigned`, а
  liburing также неявно приводил публичные `size_t` send/recv lengths к полю
  SQE типа `__u32`.
- **Решение:** API query и kernelic wrappers используют `size_t`; единый предел
  `kernel_controller::max_io_length == UINT_MAX` проверяется до liburing.
  Oversize query завершает normal await-path с `-EOVERFLOW`, не создавая SQE;
  direct kernelic wrapper возвращает `false`.
- **Тесты:** `io_entity_fixture.io_query_lengths_preserve_uint_max_boundary`,
  `oversize_io_queries_return_eoverflow_without_submission` и
  `kernelic_rejects_oversize_lengths_without_submission`.

### B54. `connection_link` блокировал runner системным `recv()`

- **Статус:** Решено.
- **Файл:** `include/ace/net.h` (`connection_link::input_action()`).
- **Причина:** high-level link не мог видеть nested `transport_entity::recv_query`
  и выполнял `::recv()` на runner thread.
- **Решение:** общий namespace-level `net::recv_query` используется и transport,
  и `connection_link`; nested spelling сохраняется через type alias. Read теперь
  проходит через io_uring query-router и поддерживает cancellation.
- **Тесты:** `io_entity_fixture.connection_link_stalled_read_keeps_runner_responsive_and_cancels`,
  `connection_link_read_preserves_partial_eof_and_error_results` и
  `connection_link_read_preserves_runner_after_migration`.
- **Benchmark:** `bm_connection_link_idle_cancel` измеряет cancellation idle
  connections при нагрузках 1, 10 и 100.

### B1. `or_await_composed<3+>`: ошибка преобразования `void` в `bool`

- **Статус:** Решено.
- **Файл:** `include/ace/core/compose.h`.
- **Причина:** выражение `_waiter and _waiter->_data` обращалось к `void`-данным
  `ace::task` и попадало в перегруженный future-комбинатор.
- **Решение:** условие использует явные `_waiter.operator bool()` и
  `_waiter->_data.is_exist()`.
- **Тест:** `cross_mechanic_fixture.or_await_composed_3`.

### B2. `and_await_composed`: подозрение на потерю cancel observer-задач

- **Статус:** Решено, дефект не подтвердился.
- **Файл:** `include/ace/core/compose.h`.
- **Результат исследования:** отмена observer-задач уже работала; изменение
  реализации не потребовалось.
- **Тест:** `cross_mechanic_fixture.and_compose_with_cancel`.

### B3. `omniptr::operator&()`: нарушение const-correctness

- **Статус:** Решено.
- **Файл:** `include/ace/core/tools/omniptr.h`.
- **Причина:** `const`-метод возвращал изменяемый `T**` и снимал квалификатор.
- **Решение:** у `operator&()` удалён `const`.
- **Тестовый долг:** регресс-тест `omniptr_fixture.address_of_operator` ещё не
  реализован; он остаётся в `agents/TESTING.md`.

### B4. `async_handle::join()` возвращал `false` для успешной void-корутины

- **Статус:** Решено.
- **Файлы:** `include/ace/core/traits/promise.h`,
  `include/ace/core/async_handle.h`.
- **Причина:** `promise_return_traits<void>::return_void()` не устанавливал
  `e_finished`, тогда как `join()` проверял именно этот статус.
- **Решение:** void-return path устанавливает `e_finished`.

### B5. Move-конструктор `queue` не очищал источник

- **Статус:** Решено.
- **Файл:** `include/ace/core/tools/queue.h`.
- **Причина:** после move исходные `head` и `tail` продолжали ссылаться на узлы.
- **Решение:** указатели источника обнуляются.
- **Тест:** `queue_fixture.queue_move_constructor`.

### B6. `cached_now()` нарушал точность таймеров

- **Статус:** Решено повторно 2026-08-28; см. B73.
- **Файл:** `include/ace/services/clock.h`.
- **Решение:** call-count cache удалён. Clock читает fresh monotonic timestamp
  при регистрации timer и при каждом `ping()`; deadline следует контракту B73.
- **Проверка:** timer/compose tests проверяют фактическое внешнее время; targeted
  suite 22/22 и shuffled repeats 150/150 прошли.

### B7. `channel_router::cancel()` зацикливался

- **Статус:** Решено.
- **Файл:** `include/ace/futures/channel.h`.
- **Причина:** цикл повторно reattach-ил одну ноду, не вызывая следующий
  `pop_node()`.
- **Решение:** на каждой итерации извлекается следующая нода.
- **Тест:** `cross_mechanic_fixture.cancel_spawned_with_channel` переоткрыт и
  стабилен.

### B8. `kernel_controller::submit()` разыменовывал null SQE

- **Статус:** Решено.
- **Файл:** `include/ace/services/kernelic.h`.
- **Причина:** при заполненном ring `io_uring_get_sqe()` возвращал `nullptr`, но
  код безусловно передавал его в `io_uring_sqe_set_data()` и удерживал SQE для
  отложенного применения.
- **Решение:** overflow-запрос буферизуется без SQE; `kernel_entity::apply()`
  получает свежий SQE непосредственно перед применением.
- **Тест:** `base_fixture.kernelic_overflow_buffer_stress` с 6000 запросами.

### B9. `kernel_controller::ping()` терял overflow-запросы

- **Статус:** Решено.
- **Файл:** `include/ace/services/kernelic.h`.
- **Причина:** unsigned underflow в `max_entries - _queries` позволял выкачать
  больше запросов, чем вмещал ring; неуспешный `apply()` терял запрос.
- **Решение:** знаковая граница, результат `apply()` проверяется, запрос при
  нехватке SQE возвращается в очередь.
- **Тест:** `base_fixture.kernelic_overflow_buffer_stress`.

### B10. `ping_handler::await_resume()` игнорировал `yield_value()`

- **Статус:** Решено.
- **Файл:** `include/ace/core/async_handle.h`.
- **Причина:** результат `[[nodiscard]] yield_value()` игнорировался, поэтому при
  гонке возвращалось default-значение вместо `std::nullopt`.
- **Решение:** неуспешное чтение возвращает `std::nullopt`.

### B12. Meson передавал нерабочий `--gtest_filter`

- **Статус:** Решено.
- **Приоритет исходной проблемы:** Критический.
- **Файл:** `meson.build`.
- **Причина:** аргумент содержал пробел и кавычки после `=`, поэтому каждый из 234
  запусков успешно выполнял ноль тестов.
- **Решение:** используется `--gtest_filter=@0@` без пробела и кавычек.

### B15. `fs::file::open_rewrite()` не усекал существующий файл

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/fs.h`.
- **Симптом:** повторная запись более короткого содержимого оставляла старый
  хвост файла.
- **Корневая причина:** `fs::file::open_rewrite()` открывал файл без `O_TRUNC`.
- **Решение:** в flags открытия добавлен `O_TRUNC`.
- **Проверка:** `fs_fixture.open_rewrite_truncates_existing_file`.

### B16. Valued automaton join мог вернуть неинициализированное значение

- **Статус:** Решено в production-коде; edge regression заблокирован B29.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/core/async_handle.h`.
- **Симптом:** если pending yield был потреблён между проверкой готовности и
  чтением, valued `automaton_join_handler` мог вернуть default или
  неинициализированное значение.
- **Корневая причина:** результат `yield_value()` типа `bool` игнорировался.
- **Решение:** неуспешное чтение yield возвращает `std::nullopt`, после попытки
  чтения active automaton отменяется.
- **Проверка:** стандартные join tests проходят; специальный edge regression из
  B29 некорректен и успешным не считается до замены.

### B17. `io::read_query` писал NUL за пределами точного буфера

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/io.h`.
- **Симптом:** exact-size read выполнял one-byte OOB write, а raw/binary input
  получал неоговорённый терминатор.
- **Корневая причина:** `await_resume()` записывал `NUL` в `buf[_res]`.
- **Решение:** запись терминатора удалена; query возвращает raw bytes без
  изменения данных за фактически прочитанным диапазоном.
- **Проверка:**
  `io_entity_fixture.read_query_exact_buffer_preserves_canary_and_binary_data`.

### B18. `transport::recv(vector/string)` писал в spare capacity

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/net.h`.
- **Симптом:** recv overloads разрешали ядру записывать за logical size объекта,
  используя зарезервированную, но логически отсутствующую область.
- **Корневая причина:** длина вычислялась через `capacity()`.
- **Решение:** vector path передаёт `size() * sizeof(T)`, string path передаёт
  `size()`.
- **Проверка:** `io_entity_fixture.connection_recv_vector_uses_logical_size` и
  `io_entity_fixture.connection_recv_string_uses_logical_size`.

### B19. Move assignment сетевых и I/O entities терял ownership FD

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файлы:** `include/ace/io.h`, `include/ace/net.h`.
- **Симптом:** move assignment мог утечь или потерять destination FD, а guard
  после перемещения мог остаться связан с полями другого объекта.
- **Корневая причина:** прежний destination owner не освобождался, а default/base
  move paths не сохраняли корректную привязку guard.
- **Решение:** старый destination FD освобождается до принятия нового ownership,
  guard привязывается к полям destination, net move paths используют корректный
  base ownership transfer.
- **Проверка:**
  `io_entity_fixture.entity_move_assignment_releases_old_and_keeps_incoming`.

### B20. Self-move assignment инвалидировал единственного владельца FD

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файлы:** `include/ace/io.h`, `include/ace/net.h`.
- **Симптом:** `entity = std::move(entity)` мог закрыть или сбросить собственный
  descriptor.
- **Корневая причина:** move assignment не проверял self-assignment перед
  освобождением destination ownership.
- **Решение:** self-move является no-op.
- **Проверка:** `io_entity_fixture.entity_self_move_preserves_ownership`.

### B21. `entity::close()` не передавал FD возвращаемому query

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/io.h`.
- **Симптом:** entity сохранял FD после `close()`, поэтому discarded/canceled
  queries могли приводить к double-close либо leak; повторный close не был явно
  идемпотентен.
- **Корневая причина:** ownership оставался одновременно связан с entity и
  асинхронным close path.
- **Решение:** `entity::close()` передаёт FD owning query и сразу инвалидирует
  entity; повторный close является no-op, а напрямую созданный `close_query`
  остаётся non-owning согласно N4.
- **Проверка:** `io_entity_fixture.entity_close_awaited_single_ownership`,
  `io_entity_fixture.entity_close_discarded_single_ownership`,
  `io_entity_fixture.entity_close_repeated_is_idempotent` и
  `io_entity_fixture.direct_close_query_discard_remains_non_owning`.

### B22. UDP bind и net move paths нарушали единственное ownership

- **Статус:** Решено.
- **Приоритет:** Высокий.
- **Файл:** `include/ace/net.h`.
- **Симптом:** UDP bind создавал result из raw FD, не потребляя source; listener
  сохранял self-referential pointer на длину адреса, который устаревал после
  move; отдельные net move paths обходили ownership базового класса.
- **Корневая причина:** state transitions копировали descriptor/address metadata
  вместо согласованного consuming move, а query ссылался на movable member.
- **Решение:** bind и net transitions потребляют source через base moves;
  listener использует address-length member напрямую без stale self-reference.
- **Проверка:** `base_fixture.udp_bind_transfers_sole_ownership` и существующее
  UDP echo coverage `base_fixture.udp_sendto_recv_loop`.

## История flaky-тестов

Все перечисленные нестабильности имеют статус `Решено`. На 2026-08-07 выполнен
21 успешный shuffle-прогон с seed 10..30; полный набор 237/237 проходил без сбоев.

| ID | Тест | Причина и решение |
|----|------|-------------------|
| F1 | `compose_extra_fixture.or_await_left_wins` | Устаревшее время B6; clock исправлен, интервалы разведены. |
| F2 | `cross_mechanic_fixture.interrupt_during_timeout` | Задержка timer service из-за B6; clock исправлен. |
| F3 | `cross_mechanic_fixture.spawn_post_interaction` | Недетерминированные ранние timer events из-за B6; clock исправлен. |
| F4 | `cross_mechanic_fixture.cancel_spawned_with_channel` | Бесконечный cancel-loop B7; тест переоткрыт. |
| F5 | `runner_fixture.suspending_task_run` | Standalone runner не давал 1 ms timer истечь; pump дополнен `sleep_for(2ms)`. |
| F6 | timer/expire ordering tests | Таймеры соседних длительностей могут попасть в один слот; тест проверяет доставку каждого таймера, а не ложную монотонность. |

## История исправлений B40/B42/B43/B46 — 2026-10-02

- B40: move-assignment async освобождает предыдущую coroutine через существующий
  destructor lifecycle; self-move сохраняет ownership. Четыре context regression
  покрывают lifetime matrix, observers, backups/insure и join waiter.
- B42: shape проверяет assembled state (`logic_error`) и превышение tail length
  (`out_of_range`) до allocation/mutation; четыре regression проверяют rejection,
  boundaries, disassemble и allocation failure.
- B43: primary as<T>() удалён; поддержанные explicit specializations сохранены.
  Новый consumer contract проверяет отказ неподдерживаемых типов и содержимое
  поддерживаемых conversions.
- B46: queue destructor разрушает оставшиеся payloads и возвращает nodes в общий
  pool. Два regression проверяют точные counts, pool reuse и ownership transfers.
- B56: constness public accept overload исправлена. Дополнительно, после
  согласования с пользователем, accept_query сохраняет исходную capacity и
  ограничивает чтение caller storage; null и zero-capacity output безопасны.
  Short/zero cases воспроизвели ASan heap-buffer-overflow, null — SEGV.

## B86: file_link explicit offset — 2026-11-01

При исследовании B24 обнаружено повторное чтение обычных файлов с offset=0.
Исправление и последующие проверки описаны ниже.

## B87: over-aligned coroutine frame — 2026-11-01

GCC ASan+UBSan выявляет frame alignment64 при фактическом alignment16 в двух
automaton cancellation regressions; исходные headers/tests воспроизводят сбой.
Последующие решения и ограничения приведены ниже.

## Реализация B24/B28/B37/B53/B60 — 2026-11-01

- B28: compiler identity через get_id, LTO только через b_lto; GCC/Clang targets собраны.
- B37: rejected fire-and-forget write освобождает payload/command, unspecified errno → -EIO.
- B53: setup_query сохраняет фактический bool controller; добавлены direct/awaited regressions.
- B60: bounded typed tuple relocation/destruction, compile contracts и BM27; deep review без findings.
- B24: buffer EOF исправлен и подтверждён scripted/TCP; regular-file проверка на момент этого прогона блокировалась новым B86.
- GCC full suite имеет два baseline alignment failures B87; новые14 tests ×10 проходят на GCC/Clang.

## Итог B24/B28/B37/B53/B60 с разрешёнными B86/B87 — 2026-11-01

Пользователь включил B86/B87 в работу; ограничения предыдущей записи сняты.
B86 использует текущую позицию file descriptor без изменения low-level default0.
B87 сохраняет raw arena pointer перед control_block и выравнивает frame base
по size-derived alignment, оставляя точный prefetch span и протокол arena.
Проверены typed locals64/256/4096; внутренние offsets compiler frame остаются
ответственностью compiler ABI (универсальная гарантия scalar alignas не заявляется).
Полные GCC ASan+UBSan / Clang ASan suites:408/408 каждый, без исключений;
38 targeted tests ×10 на каждом compiler, LSan enabled. Regular-file matrix
B24 проходит. Независимое финальное deep review без замечаний.
Результаты измерений и команды находятся в `BENCHMARKS.md`.

## B87: пересмотр решения — 2026-11-08

По запросу пользователя over-aligned каналы двух cancellation regressions
вынесены из coroutine frame в обычный caller scope. Возвращён компактный
allocator control_block+frame без padding/cookie; alignment UBSan включён.
Контракт ограничивает объекты внутри frame alignment16; external references
требуют lifetime до завершения/отмены всех users. Произвольные over-aligned
locals не поддерживаются. Предыдущие гарантии и измерения padded реализации
остаются историей; результаты пересмотра приведены в `TESTING.md` и `BENCHMARKS.md`.

## B23/B26/B30/B44/B55 — 2026-11-14

Переходы bind/connect/listen владеют FD с момента создания корректного запроса.
Bind и connect копируют входной sockaddr. Ошибка ядра возвращает invalid
entity с исходным errno и освобождает FD. Open хранит собственный pathname;
успешно открытый или принятый FD закрывается, если отмена помешала передаче
результата. Адресные перегрузки различают IPv4 и IPv6, а ошибочный bounded
string_view возвращает EINVAL до отправки и сохраняет исходный объект.
Типизированные buffer и network overloads проверяют byte count перед
умножением. Покрытие и результаты приведены в `TESTING.md`.

### B88. Типизированные `io::link::write` формируют неверный диапазон

`write(vector/array)` передаёт число байт вместо указателя конца, а
`write(span)` прибавляет размер в байтах к указателю на элементы.

### B89. Отложенная отмена при заполненном io_uring

Условие дренирования deferred queue использует счётчик исходных и отложенных
запросов. На полностью занятом кольце отмена может зависнуть в этой очереди.

### B90. CQE обычных I/O queries при отмене

Legacy query_router использует общий observer для операции и её отмены.
Возможны преждевременное освобождение observer и потеря FD фабрики socket.

## Реализация B88/B89/B90 — 2026-11-14

Typed link write использует buffer::append и пропускает пустой диапазон.
Дренирование I/O FIFO зависит от свободных SQE, а не числа операций,
ожидающих terminal CQE. Отложенная отмена освобождает аргументы до подготовки
SQE. Обычные awaited I/O queries используют отдельные completion и cancel
acknowledgement, удерживают frame до завершения и освобождают невыданный
socket FD. Тесты на реальном io_uring и сравнение BM21/BM27 требуют доступа
к ядру. Результаты проверок приведены в `TESTING.md`.

### B91. Публикация слотов bounded MPSC и MPMC

В Nukes `bounded/{mpsc,mpmc}_queue.h` резервирование позиции не гарантировало готовность payload. Конкурентный читатель мог получить старые данные. Проверка охватывает задержанную публикацию, повторное использование, capacity 1, деструкторы и выравнивание.

### B92. Передача move-only payload в bounded SPSC

В Nukes `bounded/spsc_queue.h` копирование исключало move-only значения, отсутствовал const empty(). Проверка через однопозиционную очередь и bridge.

### B93. В Git отсутствовали исходники тестовых целей Meson

Сборка tests=true из исходного дерева теряла три fixture, два C++ контракта и Python-проверку kernel storage. Воспроизведение через чистую конфигурацию Meson и discovery.

### B94. Zero-copy send теряет число отправленных байтов

В `include/ace/services/kernelic.h` уведомление освобождения памяти подменяло результат отправки. Проверка через реальные TCP echo и последовательность MORE/NOTIF на управляемом кольце.

### B95. Ошибка поиска compose для operator>>

В `include/ace/core/compose.h` неквалифицированный вызов из глобального оператора не находил compose при инстанцировании. Проверка через operator_pipe.

### B96. Doxygen пропускает документацию clock

В `services/clock.h` конфликт имени alias с командой Mermaid поглощал остаток файла. В kernelic.h генератор ошибочно разрешал friend как конструктор. Проверка через Doxyfile и HTML clock.

### B97. Поздний возврат памяти после завершения TLS-владельца

В include/ace/core/arena.h ранее созданный TLS-объект может удерживать блок после retire(). При возврате последней ссылки продолжение работы с ареной небезопасно. В опытной версии BM15 такой блок оставался в кэше навсегда.

### B98. Самостоятельное включение arena.h

В include/ace/core/arena.h вызов std::exchange зависел от транзитивного включения utility. При компиляции только с arena.h GCC 16.2.1 сообщал об отсутствии std::exchange.

### B99. Повторный `join` теряет ранее зарегистрированных ожидающих

В `include/ace/core/async.h` метод `promise_router::redirect()` каждый раз создавал новую очередь. При двух ожидающих на одной задаче `release_waiters()` возвращал на runner только последнего.

### B100. Шаблонный конструктор `io::any` обходит запрет копирования и не принимает обычные lvalue

В `include/ace/io.h` шаблонный конструктор `io::any` участвовал в разрешении перегрузок для самого контейнера. Для обычного lvalue он пытался создать в выделенной памяти объект ссылочного типа.

### B101. Обход ограничений типов и запись через несовместимый указатель в `omniptr`

В `include/ace/core/tools/omniptr.h` конструктор из `void*` принимал посторонние типизированные указатели. Через `operator&()` код записывал `T*` в объект типа `void*`, нарушая правила доступа к объекту через указатель.

### B102. `cutex::proxy::release()` теряет исходный runner и режим roaming после `isolate()`

В `include/ace/futures/cutex.h` метод `isolate()` копировал исходный runner и режим roaming до их записи в `capture_future::await_suspend()`. При конкуренции задача после освобождения cutex могла остаться на runner владельца.

### B103. Объявленный в документации `volatile ace::guard` не поддерживает операции захвата и освобождения

В `include/ace/futures/cutex.h` документация предлагала объявлять `volatile ace::guard`, но вызовы `capture()`, `isolate()` и `release()` для него не компилировались.

### B104. `cutex_control::notify()` теряет runner ожидающей задачи при внешнем пробуждении

В `include/ace/futures/cutex.h` метод `notify()` при разрешённом roaming подменял runner ожидающей задачи значением `runner::get()` даже вне активного runner. Передача пустого адреса в `reattach_front()` приводила к исключению.

### B105. Диагностика пропущенного release при отмене isolate

При уничтожении приостановленной корутины деструктор guard в `include/ace/futures/cutex.h` бросал исключение из-за недостижимого ручного release. GCC сообщал об ошибке через `unhandled_exception()` при штатной отмене.

### B106. Reload уничтожает runner с припаркованным cutex waiter

В `include/ace/core/dispatcher.h` смена числа runner-ов допускалась при пустых очередях, хотя cutex waiter в `include/ace/futures/cutex.h` сохранял адрес прежнего runner. Освобождение cutex извне после reload приводило к use-after-free. Регрессия `cutex_extra_fixture.reload_preserves_waiting_runner`.

### B107. Clang инстанцирует async<void> внутри собственного определения

В `include/ace/core/async.h` тип `_carrier` разрешал `async<std::void_t<returnT>>::coroutine_t` до завершения определения `async<void>`. Clang 22.1.8 прерывал сборку. Проверка — сборка и существующие тесты `promise_traits_fixture` для void и typed coroutine.

## Глубокое ревью после закрытия T2–T9 — 2026-12-22

Пользователь явно разрешил исправление найденных дефектов без отдельных описаний задач. Независимые проверки охватывали scheduler, coroutine lifetime, I/O, synchronization и composition.

- В `runner.h` typed carrier наследовал текущий либо пустой runner вместо запрошенного runner; при отказе выделения carrier после capture терялся node. Теперь outer и inner привязаны к целевому runner, захваченный node возвращается при исключении. Пустая/завершённая задача отклоняется до доступа к promise.
- Move runner сохранял адрес исходного runner у queued tasks, self-move мог уничтожить очередь, а moved-from MPSC оставался без dummy. Теперь queued promises перепривязаны, destination очищается, исходный runner получает валидную пустую insertion queue. Обычный destructor освобождает nodes локальной, service и insertion queues. Внешние регистрации требуют завершения, move и teardown — внешней синхронизации.
- Пустой и moved-from async при `observe()` или `co_await` обращался через пустой coroutine handle. Теперь возвращается `std::invalid_argument`, `is_resumable()` сообщает false.
- В code composition исключение после публикации части observers оставляло задачи со ссылками на уничтожаемый parent frame. Исправлен rollback всех зарегистрированных observer handles. Pipe удерживает movable rvalue-операнды и сохраняет категории callable и прежние шаблонные overloads. Несколько одинаковых result types в variadic OR больше не создают недопустимый variant; void winner выбирает monostate. Результаты всех AND/OR перемещаются и поддерживают move-only payload. Немобильные временные operands заимствуются в пределах полной expression.
- `file_link::write` передавал offset 0 вместо текущей позиции descriptor. Blocking fallback file/socket сообщал положительный errno в negative-errno API. Сборка iovec могла бросить после перемещения payload в захваченную command; теперь она предшествует захвату. Диагностика close передаёт `-res` в strerror.
- Необработанное исключение `co_main` маскировалось успешным exit 0. Это воспроизведено в обоих вариантах entry. Weak wrapper и helper принимают результат только от успешно завершённой задачи, failure возвращает EXIT_FAILURE.

## Повторное ревью T9 и B52 — 2026-12-23

Решение T9 передаёт владение router арене.
Прежний указатель на inline storage мог пережить исходный slot. Передача
владения сохраняет адрес объекта и позволяет сразу использовать источник.
Убрано второе, неиспользуемое состояние `promise_type::_locals`.

При проверке B52 с жёстким лимитом арены
выявлены ошибки на границах noexcept и при отмене. Исправлены отложенная
регистрация channel и join, публикация I/O и закрытие неотправленного fd,
резервирование backup, захват cutex и доставка ошибок из наблюдателей
compose. Явный reattach в AND/OR теперь отделяет посещение целевой очереди
от завершения на исходном раннере. Для таймеров проверяются параметры
колеса и представимость deadline. Условия воспроизведения и проверки
приведены в [TESTING.md](TESTING.md#владение-router-и-отказ-арены--2026-12-23).

## Повторная проверка B102 и T9 — 2026-12-23

После перехода на аренный `router_slot`
ожидающий cutex удерживал router до пробуждения. При миграции по
`isolate()` освобождение могло попасть на
другой поток. Теперь регистрирующий runner возвращает память в арену
до постановки узла в очередь. Возврат на исходный runner при release
и восстановление roaming сохранены. Для коротких переходов между
раннерами сокращено число уведомлений о работе. Сравнение версий
приведено в [BENCHMARKS.md](BENCHMARKS.md#cutex-и-reattach--2026-12-23).

## Вложенные router и измерения арены — 2026-12-23

При проверке T9 сопоставлены адреса функций
и инструкции BM8. Вложенная передача не использует счётчик ссылок.
Данные сравнения раскладки, пула фреймов и проверок статуса находятся
в [BENCHMARKS.md](BENCHMARKS.md#вложенный-router--2026-12-23).

В TSan с `--gtest_shuffle --gtest_random_seed=97411` после cutex
воспроизведено падение `backup_fixture.no_backup_has_no_extra_arena_allocation`.
При первой аллокации арена обрабатывала отложенные межпоточные возвраты.
Сравнение с предыдущим снимком учитывало чужие операции. Две проверки
backup и измерение выделений router теперь начинают с отдельной арены
потока. Ожидаемые значения счётчиков сохранены.

## Schedule и владение router — 2026-12-23

В BM11 возвраты фреймов от всех
раннеров проходили через одну атомарную голову. Раздельные стеки сократили
число повторов CAS. [Замеры](BENCHMARKS.md#schedule-и-владение-router--2026-12-23)
отделяют эффект этой оптимизации от разброса исходных серий.

Для T9 проверено, что прежний `new` уже
вызывал аренный оператор выделения. Владелец router теперь создаётся через
`make_unique` с тем же аренным оператором. Удалено ограничение размера,
оставлено ограничение выравнивания. Для очереди join сохранено аренное
`allocate_shared`. Тест A6 проверяет повторный join при исчерпанной арене.

### B108. Потеря исключения при прямом ожидании корутины

В `ae46ad8` ошибка из тела дочерней корутины приводила к печати
`Unhandled exception.` и чтению хранилища результата без успешного
`co_return`. У родителя не срабатывал `catch`. Поведение до и после
приостановки, границы отмены и результаты проверок описаны в
[TESTING.md](TESTING.md#локальный-backup-и-прямой-проброс-исключений) и
[BENCHMARKS.md](BENCHMARKS.md#локальный-backup-и-прямой-проброс-исключений).

### B109. Рабочий поток забирал задачу между вызовами `run()`

При остановке в `shutdown_discards_queued_cleanup_before_runner_destruction`
иногда отсутствовала отметка освобождения владельца. Отдельная проверка
подтвердила гонку на `39d10b0` и `ec30462`. В `core/runner.h` нагрузка
могла обнулиться внутри раунда с оставшимся лимитом выборок. Диспетчер
в `core/dispatcher.h` уже вернулся из `run()`, а рабочий поток ещё мог
исполнить новую задачу в том же раунде. При завершении программы такая
задача успевала штатно завершиться до уничтожения очереди.

Исправлено повторной проверкой допуска на входе и подтверждением выхода
рабочих потоков из раунда перед возвратом. Если во время закрытия пришла
работа, диспетчер возобновляет исполнение. Проверку границы через публичный
API выполняет `dispatcher_fixture.submissions_between_runs_wait_for_next_run`.

### B110. Отмена могла скрыть отказ регистрации в `timer_churn`

Маркер из внешней очереди мог опередить продолжение, которому предстояло
получить исключение от часов. Отмена разрушала фрейм и увеличивала счётчик
освобождений. Совпадение счётчиков допускало измерение незарегистрированного
таймера. В `ec30462` маркер один раз уступает локальную очередь до замера
фазы отмены. Отказы запуска сервиса и последней вставки проверяют
`cancellation_batch_rejects_clock_start_failure` и
`cancellation_batch_rejects_last_insertion_failure`.
