# ACE Framework - Benchmarking Guide

> Этот документ хранит инвентарь сценариев, методику и результаты измерений. Отдельные описания выполненных задач удалены; их история доступна в Git.

Названия сценариев в таблицах приведены к текущим идентификаторам. Исторические результаты BM2 относятся к той же нагрузке с миграцией ожидающего.

## Когда нужен бенчмарк

Добавлять или изменять бенчмарк, если задача затрагивает производительность
горячего пути, алгоритмическую сложность, аллокации, contention, планирование,
таймеры, I/O либо масштабирование по runner-ам. Для простой функциональной
ветки без ожидаемого влияния на производительность новый бенчмарк не нужен.

Бенчмарк не заменяет correctness-тест. Нагрузочные тесты, проверяющие инварианты,
остаются в `tests/`; Google Benchmark измеряет только производительность.

## Сборка и запуск

```bash
meson setup build-bench -Dbenchmarks=true
ninja -C build-bench ace_benchmarks ace_pairs ace_probes ace_timers ace_workloads
meson test --benchmark --no-rebuild -C build-bench
```

Для существующего build-каталога:

```bash
meson setup build-bench --reconfigure -Dbenchmarks=true
ninja -C build-bench ace_benchmarks ace_pairs ace_probes ace_timers ace_workloads
meson test --benchmark --no-rebuild -C build-bench
```

Бенчмарки используют Google Benchmark. Опция `-Dbenchmarks=true` добавляет
wrap-зависимость `google-benchmark` и цели `ace_benchmarks`, `ace_pairs`,
`ace_probes`, `ace_timers`, `ace_workloads`. Каждая собирается как
release-путь: `debug=false`, `optimization=3` и `b_ndebug=true`; поэтому
`is_debug == false`. `benchmarks/environment.h` содержит compile-time проверку
этого контракта.

## Правила реализации

1. Сначала зафиксировать измеряемый контракт: операция, объём, число runner-ов,
   состояние allocator/runtime и ожидаемая единица результата.
2. Изолировать измеряемую работу от setup/teardown, если подготовка не является
   частью исследуемого пути.
3. Сохранять корректностные проверки результата, но не превращать benchmark в
   единственную защиту инварианта.
4. Для конкурентных сценариев явно задавать число runner-ов и сбрасывать runtime
   между итерациями через общие helpers.
5. Не подгонять объём под желаемый результат. Выбирать нагрузку, которая даёт
   устойчивое измерение и не делает обычный прогон чрезмерно долгим.
6. При оптимизации сравнивать baseline и изменённую версию в одинаковом окружении;
   записывать команду, compiler/build type, CPU и статистически значимые результаты.
7. Не заявлять улучшение по одному шумному прогону. Использовать повторения и
   смотреть распределение, а не только лучшее значение.
8. После добавления или изменения сценария обновить инвентарь ниже и связанные
   сведения в `agents/INDEX.md`.

## Структура

| Файл | Назначение |
|------|-----------|
| `benchmarks/main.cpp` | Google Benchmark entry point. |
| `benchmarks/environment.h` | 4 helpers: `configure_runners`, `reset_runners`, `fetch_into`, `fetch`. |
| `benchmarks/benchmarks.cpp` | 111 конфигураций исходного набора BM1–BM29. |
| `benchmarks/paired.h`, `paired_{ace,asio}.cpp` | Общие размеры, проверки и обе реализации вложенных вызовов, запуска, каналов, таймеров и pipe. |
| `benchmarks/warm_{ace,asio}.cpp` | Постановка и исполнение на постоянных рабочих потоках. |
| `benchmarks/echo.h`, `echo_{ace,asio}.cpp` | Общий протокол локального эха, адаптеры сокетов и проверка байтов. |
| `benchmarks/probes.cpp` | `bm_clone_prepared`, `bm_pending_send`, `bm_schedule_submit/1,4,8,16,64`, `bm_reattach_hops` и `bm_timer_lateness/1,128`. |
| `benchmarks/timers.h`, `timers_{ace,asio}.cpp` | 7 партий с одинаковой задержкой, 6 с разбросом сроков и 6 с отменой всех таймеров. Верхняя граница составляет 1 048 576 ожиданий. Каждое ожидание проверяется по ID. |
| `benchmarks/timer_post.h`, `timers_{ace,asio}.cpp` | Время от внешней публикации до входа в корутину при активном таймере. |
| `benchmarks/io_{ace,asio}.cpp`, `rpc.h`, `storage.h`, `workloads.h` | 10 конфигураций TCP с проверкой каждой записи и 4 варианта чтения файла по смещению. |
| `benchmarks/flow.h`, `flow_{ace,asio}.cpp` | 2 ёмкости конвейера и 2 варианта агрегации ответов. |
| `benchmarks/transactions.h`, `transactions_{ace,asio}.cpp` | 2 степени конкуренции за счета и 2 исхода запроса с дедлайном. |
| `benchmarks/latency.h` | Гистограмма времени каждой завершённой операции и проверка числа наблюдений. |
| `benchmarks/compare.py`, `test_compare.py` | Парные процессы, проверка симметрии объёма работы, отчёт и тесты анализатора. |

Полный список новых пар, команды и результаты приведены в
[сопоставлении с Boost.Asio](../benchmarks/README.md). При включении
`benchmarks` все четыре дополнительные цели ACE входят в обычный пул Meson.
Он содержит 183 конфигурации ACE. При `-Dasio_benchmarks=true` Meson
также запускает 62 конфигурации Asio. Вариант Asio с io_uring проверяется
отдельно.
Сравнивайте размер `ace_benchmarks` без изменения состава сценариев.

## Инвентарь

| # | Бенчмарк | Что измеряет |
|---|----------|-------------|
| BM1 | `bm_cutex_race_capture` | Пропускная способность cutex capture/release, 8 runner-ов x 100k. |
| BM2 | `bm_cutex_race_isolate` | Cutex с rescheduling и миграцией waiter-ов. |
| BM3 | `bm_timer_parallel` | Масштабируемость clock: 100k таймеров на 4 runner-ах. |
| BM4 | `bm_spawn_cancel` | Массовый spawn и немедленный cancel. |
| BM5 | `bm_timer_ordering` | Доставка таймеров 0..501 ms. |
| BM6 | `bm_multi_runner_cutex` | Целостность счётчика под cutex на 4 runner-ах. |
| BM7 | `bm_channel_push_pull` | Push/pull цикл dynamic bus, 100k сообщений. |
| BM8 | `bm_spawn_join`, `bm_nested_router` | Цикл spawn + join и передача одного router при глубине 0, 3 и 16. |
| BM9 | `bm_timeout_short` | Пропускная способность clock: 20k таймеров по 1 ms. |
| BM10 | `bm_compose_and`, `bm_compose_or` | Накладные расходы AND/OR-композиций. |
| BM11 | `bm_schedule_throughput` | Attach/yank/release цикл диспетчера, 200k задач. |
| BM12 | `bm_io_buffer_append` | Сборка scatter-gather buffer через append + assemble. |
| BM13 | `bm_io_buffer_clone` | Подготовка восьми форматированных фрагментов, глубокая копия и разрушение обоих буферов. |
| BM14 | `bm_pipe_io_roundtrip` | Полный write/read roundtrip через io_uring pipe. |
| BM15 | `bm_channel_pending_push`, `bm_bounded_channel`, `bm_channel_cancel_storm` | Backpressure, задержки отправки и отмена ожидающих задач. |
| BM16 | `bm_reattach_migration` | Cross-runner reattach, 20k переходов. |
| BM17 | `bm_spawn_fire_forget` | Массовый spawn без join, 50k задач. |
| BM18 | `bm_automaton_ping` | Потребление 50k `co_yield` через `ping()`. |
| BM19 | `bm_expire_absolute` | 5k таймеров с абсолютными deadline. |
| BM20 | `bm_compose_variadic` | Variadic AND/OR из трёх и более futures. |
| BM21 | `bm_connection_link_idle_cancel` | Responsiveness и cancellation для 1/10/100 idle `connection_link` reads. |
| BM22 | `bm_nukes_node_release` | Reuse-path capture/release в local Nukes node pool. |
| BM23 | `bm_legacy_weighted_selection` | Изолированный baseline прежней weighted-selection формулы для 2/4/8/16/64 runners. |
| BM24 | `bm_repeated_short_run` | Повторные schedule/run циклы с 0/1/10/100 задачами и 1/2/4/8/16 runners. |
| BM25 | `bm_dynamic_mpsc_queue`, `bm_dynamic_mpmc_queue` | Direct concurrent queue/reclamation throughput: MPSC 1P/1C и 4P/1C, MPMC 1P/1C и 4P/4C по 16384 сообщений на producer. |
| BM27 | `bm_kernel_deferred_submission` | 6000 pending NOPs, one runner, overflow queue relocation and exact-once completion. |
| BM26 | `bm_intrusive_queue_move` | Move construction intrusive queue для 0/1/64/1024/16384 nodes; 256 moves за timed iteration, allocation и FIFO cleanup вне измерения. |
| BM28 | `bm_io_buffer_append_typed`, `bm_net_typed_query_construction` | Типизированный append и создание send/recv/sendto для динамического span из 16/64 элементов. |
| BM29 | `bm_buffer_materialize` | Материализация строки, вектора байтов и clone. |

## B60: deferred parameter storage (BM27)

`bm_kernel_deferred_submission` schedules 6000 NOP operations before the first
service ping (4096 ring entries), one runner. Setup allocates observer storage
outside timing; each iteration measures scheduling, deferred enqueue/moves,
submission and completion. Every observer must receive exactly one zero result.
Baseline and result use the same scenario and GCC release options; measurements
and environment are recorded below under BM27 and issue B60 in `ISSUES.md`.

## B75: dynamic Nukes queue reclamation (2026-08-30)

Baseline и result измерены release-сборкой GCC 16.2.1 (`-O3`, `NDEBUG`) на одном
host (12 logical CPU, L3 32 MiB), пятью повторами с медианами и
`--benchmark_min_time=0.05s`. BM25 исключает создание worker threads из timed
interval, но включает concurrent transfer и join; checksum превращает loss или
duplication в benchmark error, а `UseRealTime()` делает throughput производным
от wall time всего transfer. JSON: `/tmp/ace-b75-baseline-direct.json`,
`/tmp/ace-b75-baseline-mpsc.json`, `/tmp/ace-b75-baseline-mpmc11.json`,
`/tmp/ace-b75-baseline-mpmc44.json` и `/tmp/ace-b75-current-direct.json`.

| Сценарий | Baseline median real | Current median real | Изменение |
|----------|---------------------:|--------------------:|----------:|
| MPSC 1P/1C | 0.979 ms | 0.436 ms | -55.5% |
| MPSC 4P/1C | 4/5 повторов завершились loss/duplication; единственный успешный 5.57 ms | 3.63 ms, 5/5 корректно | correctness восстановлен; успешный sample -34.8% |
| MPMC 1P/1C | 0.668 ms | 0.471 ms | -29.5% |
| MPMC 4P/4C | 6.85 ms | 5.58 ms | -18.5% |

Интеграционный контроль тем же способом: BM7 `bm_channel_push_pull` улучшился
с 3.94 до 2.95 ms (-25.1%), BM15 `bm_channel_pending_push` — с 1.405 до
1.31 ms (-6.7%). BM11 после корректировки source quota дал 13.1/23.9/31.8/35.1
ms для 1/4/16/64 runners; это сопоставимо с финальным B50/N8 диапазоном при иной
системной нагрузке и не показывает возврата линейного O(N) selection path.

## B50/N8: load-aware selection и persistent workers (2026-08-30)

Baseline и current измерены одной release-сборкой GCC 16.2.1 (`-O3`, `NDEBUG`),
на одном host (12 logical CPU, L3 32 MiB), по пять повторов с медианами и
`--benchmark_min_time=0.05s`. JSON: `/tmp/ace-b50-n8-baseline.json` и
`/tmp/ace-b50-n8-current-final.json`. Baseline load average был 0.42/0.26/0.43,
current — 2.55/2.40/2.03, поэтому небольшие различия следует считать шумом.

BM11, 200k задач, median baseline → current:

| Runners | Real, ms | CPU, ms | Real change |
|--------:|---------:|--------:|------------:|
| 1 | 13.1 → 12.6 | 12.0 → 12.6 | -3.8% |
| 2 | 17.3 → 14.0 | 15.7 → 13.4 | -19.1% |
| 4 | 26.5 → 22.6 | 19.3 → 21.7 | -14.7% |
| 8 | 33.8 → 26.2 | 20.0 → 25.5 | -22.5% |
| 16 | 43.2 → 29.7 | 20.1 → 25.5 | -31.3% |
| 64 | 75.3 → 33.6 | 22.0 → 27.0 | -55.4% |

BM24 показывает устранение thread-startup/1 ms floor. Median real time для
пустого `run()`: 1053 → 0.007 us (1 runner), 2080 → 0.066 us (2),
3411 → 0.228 us (4), 6302 → 0.733 us (8), 11877 → 1.74 us (16).
Для 100 задач: 2058 → 5.11 us, 3087 → 11.5 us, 4756 → 13.3 us,
7599 → 18.7 us и 14581 → 25.6 us соответственно.

BM23 также уточнил исходный диагноз: при согласованных положительных velocity
прежний accumulator обычно пересекает threshold на втором runner-е
(`selected_runners=2` для всех N), поэтому фактический normal path не рос
линейно. Однако формула оставалась индексно смещённой, data-racy и имела O(N)
fallback при несогласованных метриках. Новый power-of-two-choices path всегда
читает ровно две load-метрики и выполняет O(1) selection/update.

## Происхождение нагрузочных сценариев

Сценарии BM1-BM6 были выделены из медленных correctness-тестов. Исходные тесты
находятся в отдельных fixture-файлах под `tests/`, а объёмы benchmark-версий
подобраны так, чтобы одна итерация обычно занимала около 0.1-0.5 s.

| Исходный тест | Нагрузка | Бенчмарк |
|---------------|----------|----------|
| `tests/timer_fixture.cpp`: `timer_fixture.do_timer_on_runner_parallel_test` | 1100 таймеров на 4 runner-ах; тяжёлый вариант оставлен benchmark-у | `bm_timer_parallel` (BM3, 100k) |
| `tests/cutex_fixture.cpp`: `cutex_fixture.cutex_race` | 800k capture/release операций | `bm_cutex_race_capture` (BM1) |
| `tests/cutex_fixture.cpp`: `cutex_fixture.cutex_race_isolate` | 80 000 операций isolate/release в тесте, 800 000 в BM2 | `bm_cutex_race_isolate` (BM2) |
| `tests/cross_mechanic_fixture.cpp`: `cross_mechanic_fixture.multi_runner_cutex_count` | 16k операций на 4 runner-ах | `bm_multi_runner_cutex` (BM6) |
| `tests/cross_mechanic_fixture.cpp`: `cross_mechanic_fixture.stress_spawn_cancel` | 100 spawn/cancel/join циклов | `bm_spawn_cancel` (BM4) |
| `tests/timer_fixture.cpp`: timer/expire runner tests | 15 длительностей 0..501 ms | `bm_timer_ordering` (BM5) |

## Интерпретация результатов

- Для timer ordering проверять доставку всех deadline, а не монотонность времени:
  соседние длительности могут попасть в один слот time wheel.
- Для многопоточных сценариев учитывать миграции, прогрев allocator-а и состояние
  dispatcher-а между итерациями.
- Для I/O отдельно фиксировать kernel, версию liburing и характеристики устройства.
- Обнаруженный функциональный дефект заносить в `agents/ISSUES.md`; benchmark не
  должен скрывать ошибку или менять ожидаемый контракт ради стабильного числа.

## Direct registration clock: baseline и результат 2026-08-28

Изменение B73 затронуло timer hot path, но существующие BM3/BM5/BM9/BM19 уже
изолируют bulk relative timers, диапазон wheel slots, короткие timers и absolute
deadlines. Новый сценарий не добавлялся. До и после изменения использовалась
release-сборка GCC 16.2.1 (`-O3`, `NDEBUG`), по пять последовательных повторов
каждого сценария с `--benchmark_report_aggregates_only=true`. CPU: 12 logical
threads, L3 32 MiB. Измерения выполнялись при разном load average, поэтому малые
различия real time нельзя трактовать как точную регрессию.

Медианы исходного call-count cache → промежуточного pending-epoch варианта →
финального direct-registration варианта:

| Бенчмарк | Real, ms | CPU, ms | Pending → direct |
|----------|---------:|--------:|------------------|
| BM3 `bm_timer_parallel` | 474.62 → 483 → 477 | 24.80 → 72.1 → 59.0 | Real -1.2%, CPU -18.2% |
| BM5 `bm_timer_ordering` | 503 → 511 → 509 | 29.4 → 31.3 → 45.2 | Real -0.4%; fresh polling reads увеличивают CPU длинного sparse-сценария |
| BM9 `bm_timeout_short` | 7.05 → 10.4 → 9.23 | 4.93 → 5.79 → 5.15 | Real -11.3%, CPU -11.1% |
| BM19 `bm_expire_absolute` | 21.0 → 21.0 → 21.0 | 4.44 → 5.40 → 4.99 | Real без изменения, CPU -7.6% |

Отдельный контрольный прототип менял только тело `cached_now()` на безусловный
`steady_clock::now()`. Он действительно был быстрее pending-epoch решения в
основных relative-сценариях: BM3 475/46.0 ms, BM5 503/44.6 ms и BM9 8.20/4.59 ms
(real/CPU); BM19 дал 26.0/5.33 ms. Однако этот прототип не проходил correctness:
таймеры 256-501 ms завершались примерно на 1.2 ms раньше, 500 us timeout — за
8 us, а отложенный absolute `expire` выбирал неверную ветвь. Поэтому финальный
вариант сохраняет прямые clock reads, но также исправляет deadline calculation.

Финальная схема устраняет двойное enqueue/dequeue и обязательный следующий
epoch: relative timer читает `steady_clock` при регистрации и сразу помещается в
wheel; `ping()` также получает fresh timestamp. Это возвращает большую часть
регрессии промежуточного решения, но строгий deadline contract всё ещё дороже
неточного call-count cache, особенно по CPU в BM3/BM5. Измеренный отдельным
100M-call циклом `steady_clock::now()` стоил около 17.7 ns на этом host.

## Проверка и результаты 2026-08-23

- Все 21 сценария успешно собраны и прошли smoke-прогон командой
  `./build/ace_benchmarks --benchmark_min_time=0.001s`; отказов benchmark-сценариев
  не было.
- Полный трёхкратный прогон сохранён в
  `/tmp/opencode/ace-benchmark-current.json`. Он пересекался по времени с
  ASan shuffle-прогоном и выполнялся при load average 5.50, поэтому его результаты
  несопоставимы с baseline.
- Отдельный целевой трёхкратный прогон шести baseline-сценариев сохранён в
  `/tmp/opencode/ace-benchmark-current-targeted.json`; load average составлял
  8.60.

Медианы real time, baseline -> current:

| Бенчмарк | Baseline, ms | Current, ms | Отношение |
|----------|-------------:|------------:|----------:|
| `automaton_ping` | 10.331 | 11.685 | 1.13x |
| `channel_push_pull` | 6.023 | 6.814 | 1.13x |
| `cutex_race_capture` | 296.678 | 1317.024 | 4.44x |
| `pipe_io_roundtrip` | 64.224 | 76.279 | 1.19x |
| `spawn_join` | 5.374 | 6.424 | 1.20x |
| `timer_ordering` | 505.911 | 505.265 | 1.00x |

Из-за различающейся и высокой фоновой нагрузки выводов об изменении
производительности делать нельзя. Текущие числа фиксируют только результат
прогонов; ни один benchmark-сценарий не завершился с ошибкой.

## B54 baseline protocol (2026-08-27)

`BM21` создаёт 1, 10 или 100 `socketpair` peers без данных, запускает reads,
проверяет доставку 1 ms timer и отменяет все reads. Для baseline используется
отдельный worktree от pre-fix commit и ограниченный по времени запуск: blocking
`::recv` не должен завершать idle phase. Изменённый путь должен завершить все
cancellation handles; latency/throughput допустимо сравнивать только в одном
доступном `io_uring` environment. В текущем container runtime-прогон блокирует
B38 до выполнения benchmark-кода.

## B13 smoke-проверка 2026-08-27

Исправление B13 восстанавливает ненулевой frame-size metadata, используемый
существующим runner prefetch path. Новый benchmark-сценарий не добавлялся:
BM11 уже измеряет attach/yank/release и вызывает `async::prefetch()`.

Clang 22 release-target успешно собрался, затем
`bm_schedule_throughput` прошёл один smoke iteration с
`--benchmark_min_time=0.01s`: 43.3 ms real, 40.9 ms CPU,
4.88422M items/s при load average 2.73. Это только smoke result без baseline;
вывод о регрессии или улучшении не делается.

## Проверка исправлений B52/B77/B79 (2026-09-21)

Использованы существующие BM9, BM11, BM16, BM24 и BM25; новые сценарии не
понадобились. Baseline: ACE `39de353` и Nukes `04e7cf0` с недостающим
`serialized_freelist.h` из прежнего dependency patch. Result: текущие
исправления и чистый опубликованный Nukes
`7fe452b2054f97c0ec3d707dfd934b5474fcc1fe`, без локального patch.
Оба бинарника собраны GCC 16.2.1, Google Benchmark 1.8.4, `-O3`, `NDEBUG`,
без sanitizers на одном host: 12 logical CPU, L3 32 MiB. Во время измерений
сборки и test suites не выполнялись; частота CPU не фиксировалась.

Выполнены четыре последовательные серии baseline/result/result/baseline,
каждая с `--benchmark_min_time=0.05s --benchmark_repetitions=5`.
Таблица показывает медиану десяти измерений каждой версии; для BM25 — wall
clock, для остальных — CPU time Google Benchmark.

| Сценарий | Baseline | Result | Разница времени |
|----------|----------|--------|-----------------|
| BM9, 20k таймеров по 1 ms | 3.251 ms | 3.248 ms | −0.1% |
| BM11, 200k tasks, 1 runner | 12.50 ms | 12.61 ms | +0.9% |
| BM11, 200k tasks, 4 runners | 21.80 ms | 20.35 ms | −6.7% |
| BM11, 200k tasks, 16 runners | 23.76 ms | 23.92 ms | +0.6% |
| BM24, 1 task, 1 runner | 0.06594 µs | 0.06564 µs | −0.5% |
| BM24, 1 task, 4 runners | 0.6314 µs | 0.6250 µs | −1.0% |
| BM25, MPSC 1P/1C | 0.4235 ms | 0.4304 ms | +1.6% |
| BM25, MPSC 4P/1C | 3.428 ms | 3.418 ms | −0.3% |
| BM25, MPMC 1P/1C | 0.4677 ms | 0.4657 ms | −0.4% |
| BM25, MPMC 4P/4C | 5.651 ms | 5.672 ms | +0.4% |

Заметного устойчивого замедления в этих нагрузках не обнаружено. Разница
BM11/4 не доказывает ускорение: медианы двух baseline-серий менялись
22.84 → 20.62 ms при result 20.38 → 20.33 ms. Для throughput concurrent
scheduler CPU time не заменяет wall-clock latency. BM16 после исправления
прошёл пять повторов без ошибки quiescence: медиана 9.61 ms wall / 9.24 ms CPU
на 20k циклов миграции. Свежесобранный baseline BM16 дал ошибки корректности
во всех пяти повторах (четыре `Dispatcher not empty after reattach test`, один
`Could not gather two distinct runners`), поэтому сравнение скорости миграции
с ним не приводится. Benchmark не заменяет correctness regressions B77.

Команда сравнения (выполняется отдельно для каждого бинарника):

```bash
./ace_benchmarks \
  '--benchmark_filter=^(bm_schedule_throughput/(1|4|16)|bm_repeated_short_run/(1|4)/1|bm_timeout_short|bm_dynamic_m(pmc|psc)_queue/.*)$' \
  --benchmark_min_time=0.05s --benchmark_repetitions=5 \
  --benchmark_out=results.json --benchmark_out_format=json
./ace_benchmarks --benchmark_filter='^bm_reattach_migration$' \
  --benchmark_min_time=0.05s --benchmark_repetitions=5
```

## B80: исключение test-only instrumentation из release (2026-09-22)

Использованы существующие BM9, BM11, BM24 и BM25, без добавления сценариев.
Baseline — чистый ACE `e09db55`; result — B80. Nukes одинаковый в обеих
версиях: `7fe452b2054f97c0ec3d707dfd934b5474fcc1fe`.
GCC 16.2.1, Google Benchmark 1.8.4, `-O3`, `NDEBUG`, без sanitizers;
один host, 12 logical CPU, L3 32 MiB. Параллельные сборки и тесты завершены
до измерений. Частота и CPU affinity вручную не фиксировались.

Четыре последовательные серии baseline/result/result/baseline по пять
повторов: `--benchmark_min_time=0.05s --benchmark_repetitions=5`.
Таблица показывает медиану десяти измерений каждой версии; для BM25 — wall
clock, для остальных — CPU time Google Benchmark.

| Сценарий | Baseline | Result | Разница времени |
|----------|----------|--------|-----------------|
| BM9, 20k таймеров по 1 ms | 3.498 ms | 3.348 ms | −4.3% |
| BM11, 200k tasks, 1 runner | 12.531 ms | 12.468 ms | −0.5% |
| BM11, 200k tasks, 4 runners | 20.226 ms | 21.138 ms | +4.5% |
| BM11, 200k tasks, 16 runners | 23.560 ms | 23.736 ms | +0.8% |
| BM24, 1 task, 1 runner | 0.063 us | 0.064 us | +0.5% |
| BM24, 1 task, 4 runners | 0.625 us | 0.637 us | +2.0% |
| BM25, MPSC 1P/1C | 0.443 ms | 0.440 ms | −0.7% |
| BM25, MPSC 4P/1C | 3.548 ms | 3.315 ms | −6.6% |
| BM25, MPMC 1P/1C | 0.471 ms | 0.478 ms | +1.5% |
| BM25, MPMC 4P/4C | 5.833 ms | 5.749 ms | −1.4% |

Все повторы завершились без benchmark errors. Устойчивое изменение скорости
не установлено: например, BM11/4 дал медианы отдельных серий
20.10/20.17/21.96/20.65 ms. Проценты вычислены до округления значений таблицы.
Отсутствие диагностических atomic RMW в release подтверждается кодом и
проверкой символов, а не заявлением об ускорении на основании шумных чисел.

JSON: `/tmp/ace-toolkit-perf-{1-baseline,2-current,3-current,4-baseline}.json`.
Команда для каждого binary:

```bash
./ace_benchmarks \
  '--benchmark_filter=^(bm_schedule_throughput/(1|4|16)|bm_repeated_short_run/(1|4)/1|bm_timeout_short|bm_dynamic_m(pmc|psc)_queue/.*)$' \
  --benchmark_min_time=0.05s --benchmark_repetitions=5 \
  --benchmark_out=results.json --benchmark_out_format=json
```

### Перенос выбора toolkit в CRTP (2026-09-22)

Общий `core::tools::testing_mixin<Toolkit>` заменяет восемь повторяющихся
consteval selectors и namespace aliases на унаследованный `debug_tools`.
Этот шаг меняет только compile-time выбор базы, не добавляет state и не меняет
тела runtime hooks или allocation/scheduler paths. Новые benchmarks и повторные
измерения не требуются; числа раздела B80 относятся к предшествующему изменению,
а не к новому замеру CRTP-версии. Debug/release contracts проверяют выбранные
типы и отсутствие instrumentation в release.

### B83: восстановление release compilation (2026-09-25)

Обращения к optional toolkit members перенесены в generic lambdas с зависимыми
именами. Исправление сохраняет algorithms, allocation/release protocol,
счётчики debug и отсутствие instrumentation в release. Новые benchmark-сценарии
и замеры не нужны: меняется корректность compile-time lookup. Проверки GCC/Clang
при `-O0` и отсутствие hook/counter storage symbols в release описаны в
`TESTING.md`; выводов об изменении производительности не делаем.

### B45: move intrusive queue (2026-09-25)

Добавлен BM26 `bm_intrusive_queue_move`: один поток, без запуска ACE runners,
0/1/64/1024/16384 заранее созданных nodes. Одна timed iteration выполняет 128
round trips (256 move constructions); allocation и финальное FIFO-drain находятся
вне timed loop. `DoNotOptimize` и `ClobberMemory` сохраняют наблюдаемость moves.
Проверка FIFO не заменяет regressions self-removal в `queue_fixture`.

Baseline — рабочее дерево с B83 до изменения move-конструктора B45; текущая
версия отличается от него только перепривязкой owners и Doxygen. Benchmark
source одинаковый. GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Google Benchmark 1.8.4
(release), без sanitizers; AMD Ryzen 5 7500F, 12 logical CPU, L3 32 MiB.
Affinity/frequency вручную не фиксировались. Сборки и тесты были завершены до
замеров. Четыре последовательные серии baseline/current/current/baseline по
пять повторов, `--benchmark_min_time=0.05s --benchmark_repetitions=5`.

Медианы десяти CPU-time измерений каждой версии; время iteration делится на
256, чтобы получить ns на один move. `items_per_second` уже считает moves.

| Nodes | Baseline, ns/move | B45, ns/move |
|------:|-----------------:|------------:|
| 0 | 1.86 | 2.00 |
| 1 | 1.86 | 1.78 |
| 64 | 1.86 | 36.74 |
| 1024 | 1.86 | 912.82 |
| 16384 | 1.86 | 16352.53 |

Все повторы завершились без benchmark errors. Рост стоимости непустого move
соответствует согласованному переходу O(1) → O(N); baseline не исправлял
`owning_queue`. Малые различия 0/1 node не трактуются как устойчивое ускорение.
Стоимость `q_node::remove()` не менялась, остаётся O(1). Эти измерения не являются
оценкой end-to-end timer performance: в `cascade_slot` выражение `auto&& timers =
std::move(...)` привязывает ссылку и не вызывает move-конструктор очереди.

Для каждого binary выполнена команда:

```bash
LD_LIBRARY_PATH=/home/ivanm/code/cxx/ace/build-bench/subprojects/benchmark-1.8.4 \
  BINARY --benchmark_filter='^bm_intrusive_queue_move/' \
  --benchmark_min_time=0.05s --benchmark_repetitions=5 \
  --benchmark_out=OUTPUT.json --benchmark_out_format=json
```

Baseline binary: `/tmp/ace-b45-baseline/ace_benchmarks`; current binary:
`build-bench/ace_benchmarks`. Данные: `/tmp/ace-b45-perf-{1-baseline,2-current,3-current,4-baseline}.json`.

## B85: контроль automaton ping после исправления cancellation (2026-09-25)

Существующий BM18 `bm_automaton_ping`: один runner, 5000 automatons ×
10 yields + terminal value = 55000 потреблённых значений за iteration.
Новый benchmark не добавлен. Baseline — бинарник после B83/B45, до B85,
сохранённый в `/tmp/ace-b85-baseline/ace_benchmarks`; B84 меняет только тест.
Current собран `meson compile -C build-bench ace_benchmarks -j 2`.
Оба GCC 16.2.1 release (`-O3`, `NDEBUG`), Google Benchmark 1.8.4 release,
AMD Ryzen 5 7500F, 12 logical CPU, L3 32 MiB. Запуски на одном host после
завершения sanitizer tests и сборок; load average 0.92/0.99/0.84.

Четыре последовательные серии baseline/current/current/baseline, каждая
с `--benchmark_filter='^bm_automaton_ping$' --benchmark_min_time=0.05s
--benchmark_repetitions=5`. Для сохранённого бинарника задан
`LD_LIBRARY_PATH=/home/ivanm/code/cxx/ace/build-bench/subprojects/benchmark-1.8.4`.
JSON и логи: `/tmp/ace-b85-perf-{1-baseline,2-current,3-current,4-baseline}.{json,log}`.

| Серия | Median CPU, ms | Median real, ms |
|-------|---------------:|----------------:|
| Baseline 1 | 5.421 | 5.436 |
| Current 2 | 5.553 | 5.570 |
| Current 3 | 5.545 | 5.561 |
| Baseline 4 | 5.551 | 5.571 |

Объединённые 10 samples каждого варианта: median CPU 5.509 → 5.549 ms
(+0.7%), real 5.528 → 5.566 ms (+0.7%). Различие меньше разброса между
baseline-сериями; устойчивое замедление обычного ping не выявлено. BM18 не
измеряет стоимость отмены ожидающего waiter: этот путь проверен correctness
regressions и LSan, а его необходимая работа теперь включает возврат узла
runner-у вместо потери ownership. Вывод о производительности cancellation
из этих измерений не делается.

## Контроль после B40/B42/B43/B46 — 2026-10-02

Сценарии не менялись. Baseline собран из всех `include/` заголовков commit
`8206dab` в `/tmp/ace-five-baseline`, current — `build-bench/ace_benchmarks`.
Оба бинарника: GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Google Benchmark 1.8.4;
12 logical CPU, L3 32 MiB; ручной pinning/frequency отсутствуют. Измерения
выполнены после завершения builds/tests: baseline/current/current/baseline,
по пять repeats, `--benchmark_min_time=0.05s`. Первая пробная серия, которая
могла пересечься с проверками, заменена полным повтором без фоновых builds/tests.

Команда для каждого бинарника:
`--benchmark_filter=^(bm_io_buffer_append|bm_intrusive_queue_move/(0|64|1024))$
--benchmark_min_time=0.05s --benchmark_repetitions=5 --benchmark_out=OUTPUT.json
--benchmark_out_format=json`. Для baseline задан
`LD_LIBRARY_PATH=/home/ivanm/code/cxx/ace/build-bench/subprojects/benchmark-1.8.4`.
Сырые результаты: `/tmp/ace-five-perf-{1-baseline,2-current,3-current,4-baseline}.json`.

Медианы десяти CPU samples каждой версии:

| Сценарий | Baseline | Current | Изменение |
|---|---:|---:|---:|
| Buffer append, ms/iteration | 12.770 | 12.937 | +1.31% |
| Queue move 0 nodes, ns/256 moves | 510.066 | 506.568 | -0.69% |
| Queue move 64 nodes, ns/256 moves | 9387.484 | 10007.252 | +6.60% |
| Queue move 1024 nodes, ns/256 moves | 232813.292 | 233777.279 | +0.41% |

В 64-node microbenchmark наблюдается рост примерно на 2.42 ns/move;
медианы двух current-серий 10854.965 и 9942.761 ns/256 moves показывают
заметный разброс. Это не end-to-end оценка timers/scheduler. Все сценарии
завершились без errors. Новые performance targets не добавлялись: B43/B56
меняют compile-time контракт; B42 добавляет проверки до прежнего allocation
path. B40/B46 выполняют обязательный cleanup вместо потери ресурсов;
сравнивать цену полного cleanup с прежней утечкой как оптимизацию некорректно.
Сложность destruction непустой queue теперь O(N); enqueue/remove не изменены.

### Расширение B56: short/null accept output (2026-10-02)

Дополнительный benchmark не добавлен: исправление сохраняет scalar capacity
и ограничивает уже существовавшее копирование sockaddr_in (максимум 16 bytes),
без новых allocations, locks и syscalls. Производительность accept отдельно
не измерялась; memory safety, результат и отмена проверяются correctness tests.
Ранее приведённые BM12/BM26 measurements не оценивают accept path.

## BM27 проверка B60 — 2026-11-01

GCC16.2.1 release, AMD Ryzen5 7500F,1 runner,6000 NOPs, ABBA ×5 repeats.
Все20 samples без errors. CPU median baseline0.356201ms/current0.355119ms
(-0.30%, меньше межсерийного разброса; ускорение не заявляется).
История полного протокола BM27 доступна в Git.

## B87: стоимость выравнивания frame — 2026-11-01

Baseline — бинарник после B24/B28/B37/B53/B60, до B87; current — окончательное
исправление B87. Одинаковые sources benchmark, GCC16.2.1 C++23 -O3 -DNDEBUG,
Google Benchmark1.8.4, liburing, без sanitizers; AMD Ryzen5 7500F,12 logical CPUs,
L3 32MiB, Linux7.2.11-arch1-1. Pinning/frequency не фиксировались. Все builds/tests
завершены до измерений; loadavg от0.52/1.06/0.57 до0.59/1.06/0.57.
Порядок baseline/current/current/baseline, по5 repeats; всего10 CPU samples
каждой версии на сценарий. Все140 samples завершены без benchmark errors.

Команда для `/tmp/ace-five-20261101/b87-{baseline,current}-bench`:
```
--benchmark_filter=^(bm_schedule_throughput/(1|4|16)|bm_spawn_cancel|bm_spawn_join|bm_automaton_ping|bm_kernel_deferred_submission)$
--benchmark_min_time=0.05s --benchmark_repetitions=5
--benchmark_out=OUTPUT.json --benchmark_out_format=json
```

BM11 —200000 tasks и1/4/16 runners; BM4 —100 spawn/cancel;
BM8 —20000 spawn/join; BM18 —5000 automatons ×10 yields; BM27 —6000 NOPs,
ring4096. Остальные сценарии используют один runner. Измеряется весь заданный
сценарий, а не цена единичной allocation.

| Сценарий | Baseline median CPU ms | Current median CPU ms | Изменение |
|---|---:|---:|---:|
| `bm_spawn_cancel` | 0.006057 | 0.006451 | +6.50% |
| `bm_spawn_join` | 2.292198 | 2.390378 | +4.28% |
| `bm_schedule_throughput/1` | 12.404065 | 18.444557 | +48.70% |
| `bm_schedule_throughput/4` | 20.024154 | 24.828872 | +23.99% |
| `bm_schedule_throughput/16` | 24.944103 | 27.795466 | +11.43% |
| `bm_automaton_ping` | 5.582999 | 6.042460 | +8.23% |
| `bm_kernel_deferred_submission` | 0.358646 | 0.359870 | +0.34% |

Замедление BM11 воспроизводится в обеих current-сериях: для1 runner медианы
baseline12.430/12.370ms, current18.491/18.398ms. Это существенная регрессия
производительности, не шум. Дополнительный pointer/slack увеличивает raw
allocation и может менять pool class; отдельно вклад allocation, cache и
alignment arithmetic не измерялся, поэтому причинный процент не приписывается
одному механизму. Исправление корректности B87 **не нейтрально по производительности**.
BM27 +0.34% меньше межсерийного разброса; устойчивого изменения там не выявлено.

JSON/logs: `/tmp/ace-five-20261101/b87-perf-{1-baseline,2-current,3-current,4-baseline}.{json,log}`.
Ограничения: результаты относятся к этому CPU/compiler/load и перечисленным
scenarios; память и все пользовательские workloads отдельно не профилировались.

## B87: external ownership и compact allocator — 2026-11-08

Baseline — padded B87 include snapshot перед пересмотром; current — compact
control_block+frame и external ownership каналов. Одинаковые benchmark sources,
GCC16.2.1 -std=c++23 -O3 -DNDEBUG, Google Benchmark1.8.4, liburing, без sanitizers;
Ryzen5 7500F,12 logical CPU, Linux7.2.11-arch1-1. Pinning/frequency не фиксировались.
После завершения builds/tests выполнено ABBA ×5 repeats (10 samples каждой версии,
140 samples суммарно), без benchmark errors. Loadavg3.19/2.01/1.29 →2.85/1.97/1.29.

Нагрузки: BM4 100 spawn/cancel, BM8 20000 spawn/join, BM11 200000tasks при1/4/16
runners, BM18 5000automatons ×10yields, BM27 6000NOP/ring4096. Остальные —1runner.

Команда обоих `/tmp/ace-b87-external/{baseline,current}-bench`:
`--benchmark_filter=^(bm_schedule_throughput/(1|4|16)|bm_spawn_cancel|bm_spawn_join|bm_automaton_ping|bm_kernel_deferred_submission)$ --benchmark_min_time=0.05s --benchmark_repetitions=5 --benchmark_out=OUTPUT.json --benchmark_out_format=json`.

| Сценарий | Padded B87 CPU median ms | Compact CPU median ms | Изменение |
|---|---:|---:|---:|
| `bm_spawn_cancel` | 0.006559 | 0.005962 | -9.10% |
| `bm_spawn_join` | 2.420347 | 2.289945 | -5.39% |
| `bm_schedule_throughput/1` | 19.094238 | 12.243707 | -35.88% |
| `bm_schedule_throughput/4` | 25.412118 | 21.359391 | -15.95% |
| `bm_schedule_throughput/16` | 29.464167 | 26.338009 | -10.61% |
| `bm_automaton_ping` | 6.458728 | 5.556450 | -13.97% |
| `bm_kernel_deferred_submission` | 0.345737 | 0.343638 | -0.61% |

Показан результат относительно padded B87, не новое прямое сравнение с версией
до01.11. Цена allocation по структуре восстановлена: frame+16 без slack/cookie;
проверка metadata overflow сохранена. Реальные timings зависят от нагрузки host.
Сырые JSON/logs: `/tmp/ace-b87-external/perf-{1-baseline,2-current,3-current,4-baseline}.{json,log}`.

## BM28: checked typed byte counts (B44)

`bm_io_buffer_append_typed` и `bm_net_typed_query_construction` измеряют
типизированный append и создание send/recv/sendto соответственно. Динамический
span содержит 16 или 64 элемента `uint32_t`. Один поток, без runners и
submission, GCC 16.2.1 release. Для одинаковой нагрузки baseline и B44
разница CPU-медиан укладывается в межсерийный разброс. История параметров
и 80 измерений BM28 доступна в Git.

## Проверка B89/B90 — 2026-11-14

Для очереди используется существующий BM27 с 6000 NOP на одном runner,
для отмены — BM21 с 1/10/100 ожидающими чтениями. Реальный io_uring в
текущей среде возвращает EPERM. Benchmark-runner сообщает ошибки этих
сценариев, поэтому сопоставимых результатов времени здесь нет.

### BM29. bm_buffer_materialize

В `benchmarks/benchmarks.cpp` сравниваются string, byte vector и clone для 64, 4096 и 1048576 байтов в 1, 16 или 64 фрагментах. Проверки корректности вынесены в io_buffer_fixture.

## Сравнение brainstorm — N5, N6, N7

Исходный ACE 36fad19 с Nukes 7fe452b и рабочий ACE с Nukes 225db68.
В обеих сборках одинаковый benchmarks.cpp. GCC 16.2.1, C++23, -O3 -DNDEBUG,
Google Benchmark 1.8.4, без санитайзеров. Ryzen 5 7500F, шесть ядер, 12 потоков,
taskset -c 0-7, governor powersave, динамическая частота. Запуски последовательные
без параллельной сборки и тестов. Пять повторов на вариант, минимум 0,05 с.
BM1 использует восемь runner-ов, остальные async-сценарии ниже один.
Измерения чувствительны к планированию, частоте и активности ядра. Диапазон
в квадратных скобках даёт минимум и максимум, центральная оценка — медиана.
Отношения приведены как новое время / исходное. Меньшее значение лучше.

| Сценарий | До, мс | После, мс | Отношение |
|---|---:|---:|---:|
| `bm_cutex_race_capture` | 574.803 [536.237–655.140] | 556.800 [541.057–560.069] | 0.969 |
| `bm_timer_ordering` | 504.354 [503.513–504.655] | 504.422 [503.466–504.602] | 1.000 |
| `bm_channel_push_pull` | 4.764 [4.753–6.218] | 4.947 [4.876–4.965] | 1.038 |
| `bm_spawn_join` | 3.648 [3.352–3.653] | 3.297 [3.284–3.657] | 0.904 |
| `bm_pipe_io_roundtrip` | 312.403 [307.556–313.210] | 53.493 [53.467–53.612] | 0.171 |
| `bm_channel_pending_push` | 2.377 [2.366–2.382] | 1.814 [1.812–1.817] | 0.763 |
| `bm_automaton_ping` | 8.020 [7.970–8.409] | 7.696 [7.657–7.721] | 0.960 |
| `bm_connection_link_idle_cancel/1` | 3.070 [3.053–3.106] | 3.059 [3.032–3.091] | 0.996 |
| `bm_connection_link_idle_cancel/10` | 3.223 [3.189–3.306] | 3.142 [3.113–3.155] | 0.975 |
| `bm_connection_link_idle_cancel/100` | 3.587 [3.520–3.615] | 3.570 [3.478–3.612] | 0.995 |
| `bm_kernel_deferred_submission` | 0.562 [0.513–0.572] | 0.550 [0.502–0.563] | 0.979 |

BM14 проверяет результаты всех 20 000 обменов через pipe. Разница wall time
в I/O включает ожидание ядра. Сравнение BM21 и BM27 относится к текущей
исходной точке, которая уже содержит изменения B89/B90.

### BM15 — нагрузка на ограниченный канал

8192 сообщения, число пар делит общий объём. Сумма проверяется. Время CPU
дано в мкс, скорость в миллионах сообщений/с. Для каждой итерации берётся
одна отправка из 16 со смещением выборки, сортировка исключена. Приведены
медианы средних по итерациям p95 и p99 времени pending_push в нс.
В парных столбцах слева исходное значение, справа результат brainstorm.
Счётчики получены отдельно на копии заголовков с GCC -O2 -DNDEBUG.
Suspensions учитывает возврат из awake с возможностью продолжения, после
каждой приостановки задача возобновлена. Reattach включает первый attach.

| Слоты / пары | CPU, мкс | Млн/с | p95 | p99 | Приостановки до и после | Reattach | Повторы push |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 / 1 | 969.63 → 1145.56 | 8.45 → 7.15 | 164.93 → 198.20 | 174.11 → 208.03 | 16382 | 8193 → 16384 | 16382 → 0 |
| 1 / 4 | 1009.39 → 1158.89 | 8.12 → 7.07 | 658.26 → 746.72 | 698.39 → 811.97 | 16376 | 8196 → 16384 | 16376 → 0 |
| 1 / 16 | 998.65 → 1174.12 | 8.20 → 6.98 | 2278.84 → 2636.61 | 2766.14 → 3233.73 | 16352 | 8208 → 16384 | 16352 → 0 |
| 16 / 1 | 529.64 → 612.81 | 15.47 → 13.37 | 206.82 → 311.48 | 219.47 → 352.81 | 1022 | 513 → 1024 | 1022 → 0 |
| 16 / 4 | 540.33 → 612.33 | 15.16 → 13.38 | 3300.52 → 3815.28 | 3446.45 → 3957.90 | 1016 | 516 → 1024 | 1016 → 0 |
| 16 / 16 | 534.53 → 612.80 | 15.33 → 13.37 | 99.47 → 90.18 | 15969.50 → 18394.73 | 992 | 528 → 1024 | 992 → 0 |
| 1024 / 1 | 498.43 → 574.90 | 16.44 → 14.25 | 89.50 → 90.08 | 4277.06 → 11066.41 | 14 | 9 → 16 | 14 → 0 |
| 1024 / 4 | 498.87 → 680.84 | 16.42 → 12.03 | 90.00 → 90.00 | 106.71 → 103.59 | 8 | 12 → 16 | 8 → 0 |
| 1024 / 16 | 500.12 → 601.90 | 16.38 → 13.61 | 80.21 → 81.98 | 90.07 → 90.52 | 0 | 32 → 32 | 0 → 0 |

Переход от повторных попыток к ожиданию свободного слота увеличил число
reattach. На одном runner парковка и синхронизация слотов имеют измеримую
стоимость. Этот сценарий не измеряет масштабирование между ядрами.

Отмена всех получателей после их входа в pull, включая spawn и join.

| Получатели | До, нс | После, нс |
|---|---:|---:|
| 1 | 282.463 [281.947–282.986] | 232.228 [232.035–233.288] |
| 16 | 1990.472 [1989.487–1999.804] | 2007.592 [2007.040–2010.740] |
| 128 | 15614.750 [15601.254–15696.146] | 16086.017 [16075.967–16098.197] |

### BM29 — стоимость преобразования

Источник собран до замера. За операцию копируется указанный объём payload.
Скорость в МиБ/с рассчитана по CPU time. Счётчики new и arena получены отдельно
с GCC -O2 -DNDEBUG после подготовки источника. Peak учитывает прирост живых
байтов C++ new, включая aligned new, без прямого malloc, метаданных и ранее
выделенной памяти PMR. Это не RSS. Для clone дополнительно указаны запросы
arena с управляющими префиксами. Байтам payload соответствует сумма длин
диапазонов, внутренние переносы аллокатора не инструментировались.

| Операция / байты / части | Время, нс | МиБ/с | new | Peak, байт | Запросы arena / байты после |
|---|---:|---:|---:|---:|---:|
| text / 64 / 1 | 11.75 → 10.93 | 5210.53 → 5600.45 | 1 → 1 | 65 → 65 | 0 / 0 |
| text / 64 / 16 | 105.59 → 67.49 | 579.79 → 907.04 | 3 → 1 | 182 → 65 | 0 / 0 |
| text / 64 / 64 | 180.69 → 183.07 | 338.72 → 334.35 | 3 → 1 | 182 → 65 | 0 / 0 |
| text / 4096 / 1 | 77.73 → 74.01 | 50399.49 → 52937.13 | 1 → 1 | 4097 → 4097 | 0 / 0 |
| text / 4096 / 16 | 203.45 → 127.14 | 19260.06 → 30816.22 | 5 → 1 | 6146 → 4097 | 0 / 0 |
| text / 4096 / 64 | 373.85 → 310.76 | 10479.24 → 12610.11 | 7 → 1 | 6146 → 4097 | 0 / 0 |
| text / 1048576 / 1 | 22688.85 → 22386.62 | 44253.73 → 44851.91 | 1 → 1 | 1048577 → 1048577 | 0 / 0 |
| text / 1048576 / 16 | 44197.63 → 22773.54 | 22721.95 → 44106.86 | 5 → 1 | 1572866 → 1048577 | 0 / 0 |
| text / 1048576 / 64 | 45850.22 → 23674.10 | 21898.62 → 42416.17 | 7 → 1 | 1572866 → 1048577 | 0 / 0 |
| bytes / 64 / 1 | 102.02 → 12.57 | 599.96 → 4870.67 | 7 → 1 | 96 → 64 | 0 / 0 |
| bytes / 64 / 16 | 114.28 → 71.86 | 535.77 → 851.89 | 7 → 1 | 96 → 64 | 0 / 0 |
| bytes / 64 / 64 | 218.86 → 154.43 | 279.72 → 396.42 | 7 → 1 | 96 → 64 | 0 / 0 |
| bytes / 4096 / 1 | 3043.75 → 78.91 | 1287.49 → 49653.20 | 13 → 1 | 6144 → 4096 | 0 / 0 |
| bytes / 4096 / 16 | 3144.71 → 119.91 | 1246.06 → 32699.48 | 13 → 1 | 6144 → 4096 | 0 / 0 |
| bytes / 4096 / 64 | 3137.23 → 293.16 | 1249.14 → 13390.17 | 13 → 1 | 6144 → 4096 | 0 / 0 |
| bytes / 1048576 / 1 | 762652.82 → 22461.29 | 1316.46 → 44743.47 | 21 → 1 | 1572864 → 1048576 | 0 / 0 |
| bytes / 1048576 / 16 | 762094.62 → 22768.20 | 1317.73 → 44162.53 | 21 → 1 | 1572864 → 1048576 | 0 / 0 |
| bytes / 1048576 / 64 | 762364.14 → 23637.00 | 1316.94 → 42502.44 | 21 → 1 | 1572864 → 1048576 | 0 / 0 |
| clone / 64 / 1 | 39.74 → 29.65 | 1540.06 → 2065.18 | 0 → 0 | 0 → 0 | 1 / 88 |
| clone / 64 / 16 | 474.39 → 415.73 | 129.04 → 147.22 | 1 → 1 | 1928 → 1928 | 16 / 448 |
| clone / 64 / 64 | 1906.55 → 1783.41 | 32.10 → 34.31 | 0 → 0 | 0 → 0 | 64 / 1600 |
| clone / 4096 / 1 | 84.22 → 79.07 | 46521.05 → 49567.84 | 0 → 0 | 0 → 0 | 1 / 4120 |
| clone / 4096 / 16 | 486.27 → 432.75 | 8055.61 → 9053.22 | 0 → 0 | 0 → 0 | 16 / 4480 |
| clone / 4096 / 64 | 1754.50 → 1702.44 | 2233.14 → 2301.96 | 1 → 1 | 13456 → 13456 | 64 / 5632 |
| clone / 1048576 / 1 | 22387.19 → 22056.38 | 44851.15 → 45532.93 | 0 → 0 | 0 → 0 | 1 / 1048600 |
| clone / 1048576 / 16 | 23642.40 → 23539.89 | 42471.27 → 42652.07 | 0 → 0 | 0 → 0 | 16 / 1048960 |
| clone / 1048576 / 64 | 28441.62 → 28193.57 | 35320.25 → 35619.87 | 0 → 0 | 0 → 0 | 64 / 1050112 |

В BM1 диапазоны перекрываются. Прежняя разница в 4,44 раза не воспроизвелась.
В BM15 одиночная отмена ускорилась, отмена 128 задач заняла на 3% больше.
На ограниченном канале скорость снизилась на 12–27% в зависимости от ёмкости
и числа пар. Сохраняем адресную отмену и публикацию по поколениям, поскольку
исходный вариант допускал чтение до завершения записи. На динамическом канале
медиана pending_push уменьшилась на 24%, обычный push/pull занял на 4% больше.
В BM29 для одного фрагмента роста медианы не обнаружено. При 1 МиБ в 64 частях
материализация вектора потребовала одно выделение вместо 21.

Повторить для каждого бинарника с одинаковым исходником benchmarks.cpp можно
следующей командой.

```bash
taskset -c 0-7 ./ace_benchmarks \
  --benchmark_filter='^bm_(connection_link_idle_cancel|kernel_deferred_submission$|automaton_ping$|channel_push_pull$|cutex_race_capture$|pipe_io_roundtrip$|spawn_join$|timer_ordering$|buffer_materialize|bounded_channel|channel_cancel_storm|channel_pending_push$)' \
  --benchmark_min_time=0.05s --benchmark_repetitions=5 --benchmark_out=results.json
```

## BM15 — повторное измерение после оптимизации

Сравнивались три бинарника с одинаковым benchmarks.cpp на GCC 16.2.1, C++23,
-O3 -DNDEBUG, Google Benchmark 1.8.4, Ryzen 5 7500F, governor powersave.
A — ACE 36fad19 с Nukes 7fe452b, B — ACE 018897a с Nukes 225db68,
C — оптимизация BM15 поверх B с тем же Nukes. Для A использовались новые
сценарии, собранные с исходными заголовками. Все измерения последовательные.
Результаты A служат только ориентиром для скорости из-за ошибок исходной очереди.

Для снижения влияния положения в серии использован порядок ABC, BCA, CAB
на CPU 2 с тремя повторами на запуск. Один runner, 8192 сообщения за итерацию.
Таблица показывает медианы девяти измерений скорости в млн сообщений/с
по CPU time. Последние столбцы — медианы счётчиков времени ожидания отправки
в нс по той же выборке, что в BM15 выше. Положительная разница означает рост скорости.

| Слоты / пары | A | B | C | C к A | C к B | p95 B → C | p99 B → C |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 / 1 | 8.59 | 7.13 | 8.74 | +1.7% | +22.6% | 196 → 161 | 208 → 171 |
| 1 / 4 | 8.44 | 7.07 | 8.55 | +1.2% | +20.9% | 742 → 622 | 813 → 665 |
| 1 / 16 | 8.32 | 6.90 | 8.42 | +1.2% | +22.0% | 2680 → 2218 | 3486 → 2823 |
| 16 / 1 | 15.39 | 13.41 | 21.24 | +38.0% | +58.4% | 310 → 272 | 349 → 306 |
| 16 / 4 | 15.24 | 13.39 | 21.16 | +38.9% | +58.0% | 3828 → 2453 | 3956 → 2606 |
| 16 / 16 | 15.27 | 13.39 | 21.05 | +37.8% | +57.2% | 91 → 70 | 18358 → 11704 |
| 1024 / 1 | 16.47 | 14.30 | 23.22 | +41.0% | +62.3% | 90 → 60 | 11070 → 11040 |
| 1024 / 4 | 16.38 | 14.28 | 23.16 | +41.4% | +62.2% | 90 → 60 | 101 → 88 |
| 1024 / 16 | 16.34 | 14.24 | 22.97 | +40.6% | +61.4% | 85 → 60 | 90 → 80 |

Повтор исходного протокола с разрешёнными CPU 0–7, порядок ABC, пять повторов.

| Слоты / пары | A | B | C | C к A | C к B | p95 B → C | p99 B → C |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 / 1 | 8.82 | 7.20 | 7.61 | -13.8% | +5.6% | 195 → 175 | 206 → 182 |
| 1 / 4 | 8.56 | 7.04 | 7.24 | -15.4% | +2.9% | 748 → 693 | 819 → 765 |
| 1 / 16 | 8.32 | 7.01 | 7.15 | -14.1% | +2.0% | 2626 → 2532 | 3352 → 3113 |
| 16 / 1 | 15.20 | 13.04 | 21.22 | +39.6% | +62.8% | 312 → 274 | 352 → 309 |
| 16 / 4 | 15.05 | 13.25 | 21.18 | +40.8% | +59.9% | 3873 → 2476 | 3988 → 2593 |
| 16 / 16 | 15.02 | 13.34 | 21.16 | +40.8% | +58.6% | 91 → 69 | 18417 → 11631 |
| 1024 / 1 | 16.13 | 14.00 | 21.50 | +33.3% | +53.6% | 93 → 61 | 11082 → 11038 |
| 1024 / 4 | 16.10 | 14.11 | 21.56 | +33.9% | +52.8% | 91 → 60 | 106 → 85 |
| 1024 / 16 | 16.09 | 14.04 | 21.61 | +34.3% | +53.9% | 92 → 60 | 97 → 80 |

В расширенном прогоне на одном слоте C отстал от A на 13,8–15,4%.
Для проверки повторили серии ABC, BCA, CAB на тех же CPU 0–7 с тремя
повторами на запуск. Один слот с одной парой остался медленнее A на 9%.

| Слоты / пары | A | B | C | C к A | C к B | p95 B → C | p99 B → C |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1 / 1 | 8.62 | 7.07 | 7.85 | -9.0% | +11.0% | 198 → 173 | 209 → 181 |
| 1 / 4 | 8.47 | 7.11 | 8.68 | +2.5% | +22.1% | 752 → 619 | 839 → 654 |
| 1 / 16 | 8.33 | 6.64 | 8.33 | +0.1% | +25.6% | 2798 → 2233 | 3573 → 2806 |
| 16 / 1 | 15.49 | 13.42 | 21.33 | +37.7% | +58.9% | 300 → 271 | 337 → 307 |
| 16 / 4 | 15.37 | 13.41 | 21.32 | +38.7% | +59.0% | 3798 → 2431 | 3938 → 2588 |
| 16 / 16 | 15.37 | 13.20 | 21.13 | +37.5% | +60.1% | 95 → 70 | 18652 → 11665 |
| 1024 / 1 | 16.51 | 14.29 | 23.35 | +41.4% | +63.3% | 91 → 60 | 11062 → 11011 |
| 1024 / 4 | 16.48 | 14.28 | 23.34 | +41.6% | +63.4% | 90 → 60 | 99 → 79 |
| 1024 / 16 | 16.41 | 14.25 | 23.31 | +42.1% | +63.6% | 83 → 60 | 90 → 80 |

### Дополнительная проверка канала с одним слотом

Для отделения влияния порядка запуска использованы все шесть перестановок
ABC по три повтора на версию, то есть 18 измерений на строку для каждой
версии. Приведены медианы и полные диапазоны без исключения выбросов.

CPU 2, млн сообщений/с.

| Пары | A | B | C | C к A | C к B |
|---|---:|---:|---:|---:|---:|
| 1 | 8.68 [8.41–8.72] | 7.08 [6.75–7.21] | 8.73 [7.95–9.07] | +0.6% | +23.4% |
| 4 | 8.50 [8.40–8.53] | 7.00 [6.70–7.13] | 8.65 [7.80–8.84] | +1.7% | +23.6% |
| 16 | 8.39 [8.17–8.47] | 6.95 [6.85–7.03] | 8.43 [7.72–8.68] | +0.4% | +21.3% |

CPU 0–7, млн сообщений/с.

| Пары | A | B | C | C к A | C к B |
|---|---:|---:|---:|---:|---:|
| 1 | 8.72 [3.33–8.76] | 7.12 [6.89–7.19] | 8.86 [7.98–9.18] | +1.6% | +24.5% |
| 4 | 8.52 [5.49–8.56] | 6.98 [6.62–7.16] | 8.52 [7.85–9.00] | +0.1% | +22.1% |
| 16 | 8.41 [8.31–8.46] | 6.97 [6.63–7.01] | 8.48 [7.49–8.61] | +0.8% | +21.7% |

В этих измерениях медиана для одного слота вернулась к уровню A.
Относительно B рост составил 21,3–24,5%. Это оценка центральной тенденции.
Отдельные запуски всё ещё показывают отставание от A. При 16 и 1024 слотах
медианы выше A во всех трёх сериях. Все варианты BM15 используют один runner.
Эти данные не позволяют судить о скорости передачи между ядрами.

### Контрольные сценарии на CPU 0–7

Медианы wall time. Диапазон в скобках даёт минимум и максимум пяти повторов.
Для очередей с несколькими runner-ами wall time включает ожидание планировщика.

| Сценарий | Единицы | A | B | C | Время C к B |
|---|---|---:|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 548.648 [535.850–588.469] | 558.835 [543.788–639.511] | 520.089 [507.384–566.601] | -6.9% |
| `bm_timer_ordering` | ms | 503.639 [503.278–504.519] | 504.000 [503.505–504.398] | 503.570 [503.363–504.702] | -0.1% |
| `bm_channel_push_pull` | ms | 4.785 [4.783–4.787] | 5.002 [4.907–5.035] | 4.909 [4.848–4.912] | -1.9% |
| `bm_spawn_join` | ms | 3.612 [3.244–3.614] | 3.263 [3.248–3.375] | 2.800 [2.736–3.041] | -14.2% |
| `bm_schedule_throughput/1` | ms | 16.160 [16.144–16.169] | 16.172 [16.119–16.289] | 16.147 [16.120–16.181] | -0.2% |
| `bm_schedule_throughput/4` | ms | 26.505 [26.008–26.740] | 27.378 [26.822–27.872] | 25.859 [25.512–26.154] | -5.5% |
| `bm_io_buffer_append` | ms | 17.961 [17.899–18.017] | 17.769 [17.721–17.795] | 17.577 [17.546–17.658] | -1.1% |
| `bm_io_buffer_clone` | ms | 21.777 [21.706–22.261] | 23.196 [23.061–23.219] | 21.722 [21.671–21.816] | -6.4% |
| `bm_pipe_io_roundtrip` | ms | 310.571 [306.615–314.798] | 54.801 [54.430–55.073] | 51.249 [51.041–51.787] | -6.5% |
| `bm_channel_pending_push` | ms | 1.834 [1.819–1.901] | 1.803 [1.802–1.816] | 1.300 [1.296–1.312] | -27.9% |
| `bm_automaton_ping` | ms | 7.929 [7.860–7.970] | 7.922 [7.905–7.990] | 7.950 [7.854–8.307] | +0.3% |
| `bm_connection_link_idle_cancel/1` | ms | 3.078 [3.053–3.122] | 3.118 [3.055–3.208] | 3.149 [3.049–3.150] | +1.0% |
| `bm_connection_link_idle_cancel/10` | ms | 3.152 [3.099–3.168] | 3.272 [3.173–3.318] | 3.269 [3.217–3.318] | -0.1% |
| `bm_connection_link_idle_cancel/100` | ms | 3.596 [3.546–3.648] | 3.640 [3.452–3.687] | 3.673 [3.502–3.754] | +0.9% |
| `bm_kernel_deferred_submission` | ms | 0.508 [0.482–0.541] | 0.493 [0.488–0.497] | 0.481 [0.474–0.529] | -2.4% |
| `bm_buffer_materialize<conversion::text>/64/1` | ns | 12.024 [11.863–12.051] | 11.116 [11.056–11.400] | 10.495 [10.418–10.769] | -5.6% |
| `bm_buffer_materialize<conversion::text>/64/16` | ns | 103.535 [99.573–110.830] | 67.863 [65.006–68.163] | 65.953 [63.660–71.287] | -2.8% |
| `bm_buffer_materialize<conversion::text>/64/64` | ns | 184.101 [183.758–185.335] | 183.590 [182.730–183.858] | 176.004 [175.805–176.861] | -4.1% |
| `bm_buffer_materialize<conversion::text>/4096/1` | ns | 80.031 [76.404–81.332] | 76.552 [76.439–76.911] | 77.372 [75.887–78.911] | +1.1% |
| `bm_buffer_materialize<conversion::text>/4096/16` | ns | 213.387 [211.340–216.860] | 126.119 [111.382–140.668] | 133.000 [128.325–133.532] | +5.5% |
| `bm_buffer_materialize<conversion::text>/4096/64` | ns | 414.332 [393.016–414.818] | 303.167 [266.277–406.643] | 306.709 [269.927–313.420] | +1.2% |
| `bm_buffer_materialize<conversion::text>/1048576/1` | ns | 22442.916 [22402.479–22485.112] | 22584.706 [22497.599–23015.583] | 22468.741 [22440.276–22503.487] | -0.5% |
| `bm_buffer_materialize<conversion::text>/1048576/16` | ns | 44128.650 [44070.240–44138.659] | 23220.050 [23082.002–23291.867] | 23488.843 [23459.497–23618.867] | +1.2% |
| `bm_buffer_materialize<conversion::text>/1048576/64` | ns | 45439.111 [45395.579–45449.800] | 23842.101 [23747.317–24018.464] | 24230.162 [23525.794–24411.281] | +1.6% |
| `bm_buffer_materialize<conversion::bytes>/64/1` | ns | 102.793 [102.681–102.874] | 12.570 [12.567–12.636] | 12.573 [12.566–12.589] | +0.0% |
| `bm_buffer_materialize<conversion::bytes>/64/16` | ns | 114.033 [113.959–114.166] | 71.847 [71.602–71.865] | 71.564 [71.454–71.587] | -0.4% |
| `bm_buffer_materialize<conversion::bytes>/64/64` | ns | 219.925 [219.835–221.588] | 155.196 [153.995–155.257] | 156.923 [156.598–158.988] | +1.1% |
| `bm_buffer_materialize<conversion::bytes>/4096/1` | ns | 3041.138 [3033.912–3063.429] | 80.803 [79.400–81.753] | 78.366 [77.957–79.949] | -3.0% |
| `bm_buffer_materialize<conversion::bytes>/4096/16` | ns | 3151.379 [3146.813–3156.052] | 116.150 [115.742–148.613] | 118.629 [115.908–120.287] | +2.1% |
| `bm_buffer_materialize<conversion::bytes>/4096/64` | ns | 3180.510 [3176.188–3222.827] | 278.791 [255.102–367.825] | 286.641 [258.135–293.331] | +2.8% |
| `bm_buffer_materialize<conversion::bytes>/1048576/1` | ns | 762392.966 [761575.913–762690.319] | 22589.754 [22509.455–22646.435] | 22450.544 [22412.656–22477.035] | -0.6% |
| `bm_buffer_materialize<conversion::bytes>/1048576/16` | ns | 760150.992 [759845.195–760153.584] | 23303.389 [23235.933–23344.713] | 23493.975 [23453.722–23684.503] | +0.8% |
| `bm_buffer_materialize<conversion::bytes>/1048576/64` | ns | 760946.585 [760884.389–761070.977] | 23887.844 [23833.776–24022.329] | 23592.427 [23563.569–23717.906] | -1.2% |
| `bm_buffer_materialize<conversion::clone>/64/1` | ns | 39.054 [38.944–39.070] | 29.620 [29.583–29.655] | 13.114 [13.111–13.116] | -55.7% |
| `bm_buffer_materialize<conversion::clone>/64/16` | ns | 423.631 [423.369–423.875] | 413.997 [413.784–422.665] | 409.629 [409.466–410.134] | -1.1% |
| `bm_buffer_materialize<conversion::clone>/64/64` | ns | 1859.585 [1855.746–1866.075] | 1786.864 [1784.883–1789.245] | 1811.173 [1808.356–1813.457] | +1.4% |
| `bm_buffer_materialize<conversion::clone>/4096/1` | ns | 83.024 [82.376–84.728] | 80.797 [80.680–81.130] | 78.628 [78.276–78.914] | -2.7% |
| `bm_buffer_materialize<conversion::clone>/4096/16` | ns | 451.425 [451.312–451.682] | 434.394 [434.137–434.771] | 430.765 [430.677–430.892] | -0.8% |
| `bm_buffer_materialize<conversion::clone>/4096/64` | ns | 1696.415 [1691.649–1698.295] | 1693.949 [1692.419–1695.537] | 1769.473 [1767.748–1779.479] | +4.5% |
| `bm_buffer_materialize<conversion::clone>/1048576/1` | ns | 22186.545 [22150.181–22234.092] | 22181.747 [22129.517–22224.018] | 22236.886 [22209.128–22246.241] | +0.2% |
| `bm_buffer_materialize<conversion::clone>/1048576/16` | ns | 23617.708 [23564.779–23661.390] | 23833.207 [23766.266–23840.484] | 23447.914 [23392.148–23516.966] | -1.6% |
| `bm_buffer_materialize<conversion::clone>/1048576/64` | ns | 29337.164 [29291.835–29370.912] | 25975.263 [25939.500–26010.672] | 26197.603 [26076.188–26538.265] | +0.9% |
| `bm_channel_cancel_storm/1` | ns | 281.771 [281.582–282.168] | 231.557 [229.787–232.918] | 213.287 [212.909–214.209] | -7.9% |
| `bm_channel_cancel_storm/16` | ns | 1994.484 [1986.037–2024.301] | 2023.613 [2018.725–2042.213] | 2046.529 [2040.196–2051.112] | +1.1% |
| `bm_channel_cancel_storm/128` | ns | 15621.013 [15616.178–15624.679] | 16195.095 [16142.162–16208.659] | 15981.755 [15944.073–15993.483] | -1.3% |

### Воспроизведение

Для каждого бинарника использовались следующие команды. В первой серии CPU
фиксировался на 2, затем диапазон был расширен до 0–7. Для проверки одного
слота фильтр первой команды заменялся на `^bm_bounded_channel<1>/`.
Для каждого запуска нужен отдельный файл JSON.

```bash
taskset -c 2 ./ace_benchmarks --benchmark_filter='^bm_(bounded_channel|channel_cancel_storm|channel_pending_push$|channel_push_pull$)' --benchmark_min_time=0.05s --benchmark_repetitions=3 --benchmark_out=results.json
taskset -c 0-7 ./ace_benchmarks --benchmark_filter='^bm_(bounded_channel|channel_cancel_storm|channel_pending_push$|channel_push_pull$|spawn_join$|io_buffer_clone$|io_buffer_append$|automaton_ping$|schedule_throughput/[14]$|buffer_materialize|connection_link_idle_cancel|kernel_deferred_submission$|cutex_race_capture$|pipe_io_roundtrip$|timer_ordering$)' --benchmark_min_time=0.05s --benchmark_repetitions=5 --benchmark_out=results.json
```

## Повтор после расширения покрытия

22 декабря 2026, ветка `brainstorm`: baseline `56481dc` собран из `git archive HEAD`, текущая рабочая версия содержит B99–B107. GCC 16.2.1, C++23, release target `-O3 -DNDEBUG`, Google Benchmark 1.8.4, одно окружение AMD Ryzen 5 7500F, CPU 0–7, governor powersave. Зафиксированы исходная версия, затем изменённая, каждая по 108 вариантов × 5 повторов. Все 1080 измерений завершились без ошибок. После этого 11 вариантов повторены в обратном порядке, ещё 110 измерений.

```sh
# Для каждого из двух release-бинарников
taskset -c 0-7 ./ace_benchmarks --benchmark_min_time=0.05s --benchmark_repetitions=5 --benchmark_out=results.json
```

Для многопоточной нагрузки `real_time` учитывает работу всех runner-ов. В первой серии 98 из 108 вариантов имеют изменение медианы в пределах ±10%; медиана изменений составляет +0,49%. Контрольный повтор показывает, что большинство более крупных изменений зависят от порядка прогона и шума планирования. Условия CPU scaling сохранялись одинаковыми.

BM2 выполняет 800 000 isolate/release операций на восьми runner-ах. B102 исправляет возврат на исходный runner после contended isolate, прежде пропускавшийся из-за `reattach{nullptr}`. Исправленная версия выполняет дополнительные межпоточные возвраты, поэтому старый и новый прогоны различаются фактической маршрутизацией. Рост wall time воспроизводится в обоих порядках. Вклад отдельных изменений B102 и B106 не выделялся.

### Контрольные сценарии

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_isolate` | ms | 65.49 [64.17–71.12] | 294 [285.2–297.6] | +348.9% |
| `bm_compose_and` | ms | 2.141 [2.129–2.165] | 1.786 [1.771–1.825] | -16.6% |
| `bm_compose_or` | ms | 1.871 [1.863–1.874] | 1.582 [1.58–1.584] | -15.4% |
| `bm_compose_variadic` | ms | 3.372 [3.018–3.449] | 2.812 [2.806–3.128] | -16.6% |
| `bm_repeated_short_run/2/10` | us | 1.558 [1.513–1.649] | 1.721 [1.63–1.846] | +10.5% |
| `bm_repeated_short_run/8/100` | us | 23.12 [21.92–25.21] | 25.41 [23.13–25.86] | +9.9% |
| `bm_repeated_short_run/16/100` | us | 23.86 [21.39–24.93] | 28.06 [24.57–28.89] | +17.6% |
| `bm_buffer_materialize<conversion::text>/4096/16` | ns | 113.2 [112.5–113.7] | 131.8 [131.7–132.5] | +16.5% |
| `bm_buffer_materialize<conversion::bytes>/64/16` | ns | 71.6 [70.62–71.61] | 63 [61.21–67.91] | -12.0% |
| `bm_buffer_materialize<conversion::bytes>/4096/16` | ns | 106.4 [106.1–106.7] | 125.8 [124.2–127] | +18.3% |
| `bm_buffer_materialize<conversion::clone>/64/1` | ns | 21.11 [21.08–21.19] | 13.49 [13.04–13.6] | -36.1% |

### Те же сценарии в обратном порядке

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_isolate` | ms | 68.94 [66.01–74.84] | 289.8 [283–320.2] | +320.4% |
| `bm_compose_and` | ms | 1.757 [1.756–1.764] | 1.807 [1.801–1.812] | +2.9% |
| `bm_compose_or` | ms | 1.613 [1.605–1.615] | 1.626 [1.622–1.634] | +0.8% |
| `bm_compose_variadic` | ms | 2.864 [2.833–2.871] | 2.89 [2.888–2.892] | +0.9% |
| `bm_repeated_short_run/2/10` | us | 1.554 [1.493–1.686] | 1.618 [1.565–1.852] | +4.1% |
| `bm_repeated_short_run/8/100` | us | 25.84 [23.06–26.09] | 25.8 [24.41–26.02] | -0.2% |
| `bm_repeated_short_run/16/100` | us | 24.69 [24.17–27.92] | 25.75 [24.34–26.96] | +4.3% |
| `bm_buffer_materialize<conversion::text>/4096/16` | ns | 156.1 [135.8–158.1] | 142 [141.8–143.4] | -9.1% |
| `bm_buffer_materialize<conversion::bytes>/64/16` | ns | 71.31 [69.53–71.33] | 62.43 [61.26–66.93] | -12.5% |
| `bm_buffer_materialize<conversion::bytes>/4096/16` | ns | 133.5 [131.8–155.4] | 132.7 [132.5–133.2] | -0.6% |
| `bm_buffer_materialize<conversion::clone>/64/1` | ns | 13.35 [13.14–13.35] | 13.39 [13.38–13.39] | +0.3% |

Артефакты текущей сессии: `/tmp/ace-108-baseline.json`, `/tmp/ace-108-final.json`, `/tmp/ace-108-baseline-reverse.json`, `/tmp/ace-108-final-reverse.json`. Для повторного запуска дополнительной серии использовался фильтр:

```sh
^(bm_cutex_race_isolate|bm_repeated_short_run/(16/100|2/10|8/100)|bm_buffer_materialize<conversion::(bytes|text)>/4096/16|bm_buffer_materialize<conversion::clone>/64/1|bm_buffer_materialize<conversion::bytes>/64/16|bm_compose_(and|or|variadic))$
```

## Повтор после T2–T9 — 2026-12-22

Baseline `849f932` и версия с переносом control router в rules и pointer forwarding. GCC 16.2.1, C++23, release `-O3 -DNDEBUG`, Google Benchmark 1.8.4, AMD Ryzen 5 7500F, CPU 0–7, governor powersave. 17 вариантов × 5 повторов на каждом бинарнике, без ошибок. Медианы wall time на итерацию; сначала baseline, затем TODO-версия. Сценарий migration показал +10,9%; контрольные прогоны входят в последующее ревью оптимизаций.

| Сценарий | Ед. | До | После | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 551.5 | 537 | -2.6% |
| `bm_cutex_race_isolate` | ms | 284.8 | 279.4 | -1.9% |
| `bm_spawn_cancel` | ms | 0.008515 | 0.009038 | +6.1% |
| `bm_multi_runner_cutex` | ms | 2.53 | 2.385 | -5.7% |
| `bm_channel_push_pull` | ms | 4.405 | 4.551 | +3.3% |
| `bm_spawn_join` | ms | 2.765 | 2.703 | -2.3% |
| `bm_compose_and` | ms | 1.779 | 1.791 | +0.7% |
| `bm_compose_or` | ms | 1.599 | 1.65 | +3.2% |
| `bm_schedule_throughput/1` | ms | 16.23 | 17.49 | +7.8% |
| `bm_schedule_throughput/4` | ms | 26.87 | 27.15 | +1.1% |
| `bm_pipe_io_roundtrip` | ms | 52.55 | 52.64 | +0.2% |
| `bm_channel_pending_push` | ms | 1.316 | 1.392 | +5.8% |
| `bm_reattach_migration` | ms | 9.431 | 10.46 | +10.9% |
| `bm_spawn_fire_forget` | ms | 6.38 | 6.445 | +1.0% |
| `bm_automaton_ping` | ms | 7.594 | 7.736 | +1.9% |
| `bm_compose_variadic` | ms | 2.874 | 2.921 | +1.6% |
| `bm_kernel_deferred_submission` | ms | 0.5032 | 0.5051 | +0.4% |

Артефакты `/tmp/ace-todo-benchmark-before.json` и `/tmp/ace-todo-benchmark-after.json`. Параметры `--benchmark_min_time=0.05s --benchmark_repetitions=5`.

## Повтор после глубокого ревью корректности — 2026-12-22

Baseline `bbc89e1` и версия с исправлениями runner, composition, I/O и entry. GCC 16.2.1, release C++23 `-O3 -DNDEBUG`, Google Benchmark 1.8.4, AMD Ryzen 5 7500F, CPU 0–7, governor powersave. 17 вариантов × 5 повторов на каждом бинарнике, без ошибок. Медианы wall time; все изменения укладываются в ±10%, наибольшая разница — spawn join (+9,5%), далее проверяется на этапе оптимизации. Одна серия не даёт основания оценивать устойчивую регрессию.

| Сценарий | Ед. | До | После | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 531.6 | 547.6 | +3.0% |
| `bm_cutex_race_isolate` | ms | 284.4 | 290.6 | +2.2% |
| `bm_spawn_cancel` | ms | 0.00891 | 0.009393 | +5.4% |
| `bm_multi_runner_cutex` | ms | 2.332 | 2.44 | +4.6% |
| `bm_channel_push_pull` | ms | 4.609 | 4.623 | +0.3% |
| `bm_spawn_join` | ms | 2.664 | 2.918 | +9.5% |
| `bm_compose_and` | ms | 1.829 | 1.849 | +1.1% |
| `bm_compose_or` | ms | 1.655 | 1.671 | +1.0% |
| `bm_schedule_throughput/1` | ms | 17.02 | 17.26 | +1.4% |
| `bm_schedule_throughput/4` | ms | 26.86 | 26.32 | -2.0% |
| `bm_pipe_io_roundtrip` | ms | 52.31 | 53.37 | +2.0% |
| `bm_channel_pending_push` | ms | 1.401 | 1.381 | -1.4% |
| `bm_reattach_migration` | ms | 10.92 | 11.06 | +1.3% |
| `bm_spawn_fire_forget` | ms | 6.46 | 6.44 | -0.3% |
| `bm_automaton_ping` | ms | 7.67 | 7.627 | -0.6% |
| `bm_compose_variadic` | ms | 2.93 | 2.926 | -0.1% |
| `bm_kernel_deferred_submission` | ms | 0.4893 | 0.4947 | +1.1% |

Артефакты `/tmp/ace-bug-benchmark-before.json`, `/tmp/ace-bug-benchmark-after.json`.

## Оптимизация pipe, router slot и I/O poll — 2026-12-22

Baseline `5949f7f`. Pipe теперь использует один eager frame вместо двух. Пустой `router_slot` больше не обнуляет 56 байт сырого storage, сохраняет полную вместимость и две инициализированные pointer metadata. GCC `-O3` codegen для конструктора содержит только записи указателей вместо дополнительных 56 байт. I/O poll больше не обнуляет 32 KiB массива CQE-указателей; исходный benchmark binary содержал `memset(..., 0, 0x8000)` перед `io_uring_peek_batch_cqe`.

Отдельный release-замер pipe: GCC 16.2.1, `-std=c++23 -O3 -DNDEBUG`, CPU 2 (Ryzen 5 7500F), один runner; 2 000 000 операций на итерацию, один warmup и семь повторов на вариант в каждом порядке. Ready future возвращал 1, sync callable либо async function-pointer responder возвращал 2; сумма проверена точно (`2 * count`). Время — ns на операцию. Измеряется совокупный эффект изменений; распределение вклада raw-slot и one-frame pipe отдельно не измерялось.

| Вариант | Порядок | До, ns (диапазон) | После, ns (диапазон) | Δ |
|---|---|---:|---:|---:|
| Sync callable | До → после | 77.68 (77.57–78.01) | 23.57 (23.49–23.76) | -69.7% |
| Coroutine responder | До → после | 130.88 (130.33–131.15) | 75.94 (75.52–76.20) | -42.0% |
| Sync callable | После → до | 77.55 (77.32–78.17) | 23.13 (23.06–23.52) | -70.2% |
| Coroutine responder | После → до | 131.80 (130.37–197.90) | 76.26 (75.80–76.77) | -42.1% |

Исходный микробенчмарк текущей сессии `/tmp/ace-opt-pipe.cpp`, отдельные бинарники `/tmp/ace-opt-pipe-{before,after}`, сырые журналы `/tmp/ace-opt-pipe-{before,after}-{forward,reverse}.log`. Пример измеряемой операции:

```cpp
struct ready_int : ace::core::traits::future_traits<ready_int> {
    IMPORT_FUTURE_ENV(ready_int)
    bool await_ready() override { return true; }
    bool await_suspend(auto) { return false; }
    int await_resume() const { return 1; }
};
ace::async<int> async_increment(int value) { co_return value + 1; }
ace::task pipe_load(std::uint64_t count, std::uint64_t& sum, bool asynchronous) {
    for (std::uint64_t i = 0; i < count; ++i) {
        if (asynchronous) sum += co_await (ready_int{} >> async_increment);
        else sum += co_await (ready_int{} >> [](int value) { return value + 1; });
    }
}
```

### Полный макробенчмарк после оптимизации

Тот же baseline `5949f7f`, GCC 16.2.1, C++23, release `-O3 -DNDEBUG`, Google Benchmark 1.8.4, Ryzen 5 7500F, CPU 0–7, governor powersave. В каждой версии выполнены 108 вариантов по пять повторов; все 1080 измерений без ошибок. Затем 15 вариантов в обратном порядке, ещё 150 измерений. Медианы wall time, диапазон по пяти измерениям.

```sh
taskset -c 0-7 ./ace_benchmarks --benchmark_min_time=0.05s --benchmark_repetitions=5 --benchmark_out=results.json
```

В полной серии 103 из 108 вариантов укладываются в ±10% изменения медианы, медиана всех изменений +0,38%. Reverse повтор не подтвердил первоначальные замедления cutex capture (+12,5%, затем −0,6%) и direct Nukes MPMC 4P/4C (+37,0%, затем −1,5%). Короткий repeated_short_run/8/10 меняет знак (−28,8%, затем +10,3%). Pipe I/O roundtrip воспроизводимо ускорен (−25,6% и −25,8%). Spawn join в обратном порядке +1,0%, устойчивое замедление дополнительно не установлено. Помимо микробенчмарка composition pipe и BM14 (pipe I/O roundtrip), устойчивое ускорение по этой серии не установлено.

### Контрольные варианты — исходный порядок

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 575.6 [520.3–641.9] | 647.8 [582–703.1] | +12.5% |
| `bm_spawn_cancel` | ms | 0.01001 [0.009943–0.01002] | 0.009746 [0.009599–0.009897] | -2.6% |
| `bm_spawn_join` | ms | 2.81 [2.799–2.814] | 2.877 [2.85–2.892] | +2.4% |
| `bm_schedule_throughput/1` | ms | 17.44 [17.32–17.52] | 17.28 [17.21–17.54] | -0.9% |
| `bm_schedule_throughput/4` | ms | 27.08 [26.7–28.06] | 29.13 [28.21–29.57] | +7.6% |
| `bm_pipe_io_roundtrip` | ms | 53.15 [53.04–53.48] | 39.55 [39.21–39.86] | -25.6% |
| `bm_reattach_migration` | ms | 13.27 [12.11–14.44] | 12.16 [11.25–12.77] | -8.3% |
| `bm_connection_link_idle_cancel/1` | ms | 3.071 [3.048–3.092] | 3.101 [3.042–3.117] | +1.0% |
| `bm_connection_link_idle_cancel/10` | ms | 3.182 [3.137–3.184] | 3.347 [3.297–3.361] | +5.2% |
| `bm_connection_link_idle_cancel/100` | ms | 3.606 [3.577–3.727] | 3.772 [3.746–3.825] | +4.6% |
| `bm_repeated_short_run/8/10` | us | 5.238 [3.412–5.853] | 3.732 [3.559–4.959] | -28.8% |
| `bm_dynamic_mpmc_queue/4/4/real_time` | ms | 5.965 [3.718–7.968] | 8.171 [8.079–8.36] | +37.0% |
| `bm_kernel_deferred_submission` | ms | 0.4882 [0.4874–0.4889] | 0.4977 [0.4964–0.4991] | +1.9% |
| `bm_buffer_materialize<conversion::text>/4096/16` | ns | 118 [117.6–119] | 128.9 [125.5–132.7] | +9.3% |
| `bm_buffer_materialize<conversion::bytes>/64/16` | ns | 75.75 [73.76–76.18] | 67.1 [64.91–68.52] | -11.4% |

### Контрольные варианты — обратный порядок

| Сценарий | Ед. | До, диапазон | После, диапазон | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 636.7 [609.7–683.9] | 633.1 [601.7–663.6] | -0.6% |
| `bm_spawn_cancel` | ms | 0.009453 [0.009384–0.009805] | 0.009045 [0.008971–0.009189] | -4.3% |
| `bm_spawn_join` | ms | 2.853 [2.826–2.893] | 2.88 [2.861–2.966] | +1.0% |
| `bm_schedule_throughput/1` | ms | 17.45 [17.31–17.58] | 17.13 [17.02–17.25] | -1.8% |
| `bm_schedule_throughput/4` | ms | 29.38 [28.9–29.89] | 27.68 [26.34–29.11] | -5.8% |
| `bm_pipe_io_roundtrip` | ms | 53.58 [53.49–66.4] | 39.77 [39.7–51.07] | -25.8% |
| `bm_reattach_migration` | ms | 12.76 [12.29–12.86] | 13.13 [12.33–13.72] | +2.9% |
| `bm_connection_link_idle_cancel/1` | ms | 3.098 [3.081–3.129] | 3.107 [3.063–3.118] | +0.3% |
| `bm_connection_link_idle_cancel/10` | ms | 3.197 [3.152–3.295] | 3.35 [3.303–3.404] | +4.8% |
| `bm_connection_link_idle_cancel/100` | ms | 3.724 [3.553–3.944] | 3.817 [3.791–3.851] | +2.5% |
| `bm_repeated_short_run/8/10` | us | 4.125 [3.551–5.109] | 4.551 [3.443–6.381] | +10.3% |
| `bm_dynamic_mpmc_queue/4/4/real_time` | ms | 8.251 [8.195–8.293] | 8.131 [7.905–8.456] | -1.5% |
| `bm_kernel_deferred_submission` | ms | 0.4978 [0.4971–0.4989] | 0.4991 [0.4953–0.5003] | +0.3% |
| `bm_buffer_materialize<conversion::text>/4096/16` | ns | 131.9 [131–132.4] | 126.3 [124.5–126.9] | -4.3% |
| `bm_buffer_materialize<conversion::bytes>/64/16` | ns | 63.63 [62.53–67.3] | 67.39 [64.63–70.76] | +5.9% |

Артефакты `/tmp/ace-opt-benchmark-before.json`, `/tmp/ace-opt-benchmark-after.json`, `/tmp/ace-opt-benchmark-before-reverse.json`, `/tmp/ace-opt-benchmark-after-reverse.json`. Дополнительная серия использовала фильтр:

```sh
^(bm_dynamic_mpmc_queue/4/4/real_time|bm_cutex_race_capture|bm_repeated_short_run/8/10|bm_pipe_io_roundtrip|bm_buffer_materialize<conversion::bytes>/64/16|bm_spawn_join|bm_spawn_cancel|bm_schedule_throughput/[14]|bm_reattach_migration|bm_kernel_deferred_submission|bm_connection_link_idle_cancel/(1|10|100)|bm_buffer_materialize<conversion::text>/4096/16)$
```

## Router в арене — 2026-12-23

Сравнение с `4471425` на AMD Ryzen 5 7500F, 6 ядер, 12 логических CPU
(0–11), GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Google Benchmark 1.8.4.
Оба бинарника собирались из одного файла benchmarks.cpp с одинаковыми
настройками. Для baseline использованы заголовки из git по указанному хешу.
BM7 считает сумму 100000 сообщений в int64_t и сигнализирует о неполной
доставке через SkipWithError. Прежняя проверка переполняла int.

Новый BM8 `bm_nested_router` создаёт цепочку lazy tasks глубины 0, 3 или 16
и одну точку ожидания. Проверяет остановку, снятие router и возобновление.
Время включает создание и уничтожение всей цепочки. Дополнительных
аллокаций router при передаче вверх нет, что отдельно проверяет
`router_slot_fixture.arena_allocates_only_for_live_routers`.

Выполнены две серии в порядке до → после и после → до. Параметры каждой
серии `--benchmark_min_time=0.05s --benchmark_repetitions=5`. В таблице
медиана wall time по 10 отсчётам на версию и полный диапазон. Отрицательная
дельта означает меньшее время. Последняя колонка сравнивает медианы каждой
пары отдельно. Диапазон отражает разброс, статистическая значимость не
оценивалась.

BM1 и BM2 выполняют по 100000 операций на каждом из восьми раннеров,
BM6 — по 1000 на четырёх. BM11 запускает 200000 задач с указанным числом
раннеров, BM16 — 20000 переходов между двумя. Остальные сценарии используют
один раннер либо прямой вызов. BM8 spawn/join, BM9, BM14 и BM15 pending_push
выполняют по 20000 операций, BM10 — 5000 композиций, BM20 — 3000 пар
вариативных композиций. Для bounded channel передано 8192 сообщения,
в скобках указана ёмкость, после косой черты — число пар. Для cancel storm
показано число отмен. BM18 потребляет 5000 автоматов по 10 значений.

| Сценарий | Ед. | До, медиана [мин–макс] | После, медиана [мин–макс] | Δ | Δ в двух сериях |
|---|---|---:|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 522.7 [513.2–559.3] | 590.9 [573.2–601.9] | +13.0% | +12.7% / +13.7% |
| `bm_cutex_race_isolate` | ms | 284 [274.6–297.4] | 367.4 [363.4–381.2] | +29.4% | +28.8% / +30.7% |
| `bm_multi_runner_cutex` | ms | 2.456 [2.285–2.648] | 2.83 [2.75–2.914] | +15.2% | +13.2% / +18.7% |
| `bm_channel_push_pull` | ms | 4.564 [4.506–4.605] | 4.6 [4.515–4.629] | +0.8% | -0.1% / +1.5% |
| `bm_spawn_join` | ms | 2.771 [2.745–2.807] | 2.85 [2.82–2.861] | +2.8% | +3.2% / +2.5% |
| `bm_nested_router/0` | ns | 42.92 [42.56–43.7] | 46.54 [45.28–47.32] | +8.4% | +7.0% / +9.8% |
| `bm_nested_router/3` | ns | 247.6 [246.2–250.7] | 230 [227.3–232.2] | -7.1% | -6.8% / -8.7% |
| `bm_nested_router/16` | ns | 1241 [1215–1258] | 1093 [1080–1116] | -11.9% | -9.9% / -13.3% |
| `bm_timeout_short` | ms | 10.24 [10.18–10.31] | 10.71 [10.52–11.11] | +4.5% | +4.3% / +4.7% |
| `bm_compose_and` | ms | 1.809 [1.758–2.707] | 1.625 [1.615–1.641] | -10.2% | -7.7% / -16.5% |
| `bm_compose_or` | ms | 1.599 [1.563–2.105] | 1.605 [1.597–1.608] | +0.4% | +2.4% / -4.3% |
| `bm_schedule_throughput/1` | ms | 16.83 [16.7–18.79] | 15.16 [15.09–15.36] | -9.9% | -9.9% / -9.4% |
| `bm_schedule_throughput/2` | ms | 18.03 [17.7–18.88] | 17.91 [17.66–18.09] | -0.7% | +0.6% / -2.3% |
| `bm_schedule_throughput/4` | ms | 27 [25.59–34.48] | 23.4 [23.05–23.81] | -13.3% | -9.7% / -20.9% |
| `bm_schedule_throughput/8` | ms | 34.8 [32.41–37.83] | 27.41 [27.2–28.48] | -21.2% | -17.0% / -25.8% |
| `bm_schedule_throughput/16` | ms | 36.37 [34.8–40.5] | 31.62 [30.97–34.27] | -13.1% | -11.7% / -17.6% |
| `bm_schedule_throughput/64` | ms | 40.41 [39.09–41.36] | 35.07 [34.74–36.3] | -13.2% | -14.1% / -12.2% |
| `bm_pipe_io_roundtrip` | ms | 40.16 [39.62–60.63] | 39.72 [39.34–57.11] | -1.1% | +0.5% / -2.1% |
| `bm_channel_pending_push` | ms | 1.336 [1.318–1.339] | 1.286 [1.269–1.319] | -3.8% | -3.3% / -4.8% |
| `bm_reattach_migration` | ms | 11.6 [10.15–12.01] | 14.47 [13.04–14.96] | +24.7% | +17.3% / +25.5% |
| `bm_automaton_ping` | ms | 7.544 [7.512–7.63] | 7.496 [7.412–7.621] | -0.6% | -0.1% / -1.2% |
| `bm_compose_variadic` | ms | 2.813 [2.775–2.866] | 2.823 [2.759–2.919] | +0.4% | +1.9% / -1.1% |
| `bm_bounded_channel<1>/1` | ns | 8.837e+05 [8.62e+05–8.935e+05] | 9.997e+05 [9.973e+05–1.016e+06] | +13.1% | +12.8% / +13.3% |
| `bm_bounded_channel<1>/4` | ns | 9.002e+05 [8.937e+05–9.073e+05] | 9.911e+05 [9.868e+05–9.985e+05] | +10.1% | +9.5% / +10.6% |
| `bm_bounded_channel<1>/16` | ns | 9.259e+05 [9.11e+05–9.357e+05] | 1.004e+06 [9.89e+05–1.01e+06] | +8.5% | +8.2% / +7.6% |
| `bm_bounded_channel<16>/1` | ns | 3.763e+05 [3.731e+05–3.813e+05] | 3.56e+05 [3.522e+05–3.601e+05] | -5.4% | -5.7% / -5.2% |
| `bm_bounded_channel<16>/4` | ns | 3.752e+05 [3.744e+05–3.921e+05] | 3.6e+05 [3.573e+05–3.626e+05] | -4.1% | -4.1% / -4.5% |
| `bm_bounded_channel<16>/16` | ns | 3.794e+05 [3.77e+05–3.822e+05] | 3.591e+05 [3.581e+05–3.706e+05] | -5.4% | -4.6% / -5.8% |
| `bm_bounded_channel<1024>/1` | ns | 3.475e+05 [3.431e+05–4.237e+05] | 3.019e+05 [3.013e+05–3.036e+05] | -13.1% | -14.8% / -12.9% |
| `bm_bounded_channel<1024>/4` | ns | 3.485e+05 [3.458e+05–3.823e+05] | 3.043e+05 [3.021e+05–3.129e+05] | -12.7% | -13.5% / -11.9% |
| `bm_bounded_channel<1024>/16` | ns | 3.477e+05 [3.46e+05–3.496e+05] | 3.045e+05 [3.006e+05–3.069e+05] | -12.4% | -13.2% / -11.8% |
| `bm_channel_cancel_storm/1` | ns | 214.7 [211.5–216.4] | 219.7 [214.6–222.9] | +2.3% | +4.8% / +0.1% |
| `bm_channel_cancel_storm/16` | ns | 2027 [2009–2045] | 2346 [2307–2376] | +15.7% | +14.8% / +16.4% |
| `bm_channel_cancel_storm/128` | ns | 1.58e+04 [1.572e+04–1.595e+04] | 1.834e+04 [1.808e+04–1.85e+04] | +16.0% | +16.8% / +15.0% |

При глубине 3 и 16 время уменьшилось в обеих сериях. На глубине 0
дополнительное выделение для router сопровождается ростом времени на 8,4%.
Для AND исчезла внутренняя регистрация join, время уменьшилось на 10,2%.
Обратная сторона изменений видна на конкурентном cutex (capture +13,0%,
isolate +29,4%), миграции (+24,7%), канале ёмкости 1 (+8,5…13,1%) и отмене
128 ожиданий (+16,0%). В этом сравнении одновременно изменились размещение
router, размеры promise и синхронизация. Оно не отделяет стоимость конкретной
операции от остальных изменений.

Все 34 варианта сравнения прошли без ошибок. Дополнительный запуск
`./build-bench/ace_benchmarks --benchmark_min_time=0.005s` проверил все
111 вариантов без ошибок и пропусков. Одиночный запуск не используется
для выводов о скорости.

## Cutex и reattach — 2026-12-23

Сравнили три реализации на одном хосте. Колонка A соответствует
`4471425` с inline router, B — `4d8e3c6` с аренным router, C — исправлению
с тем же аренным `router_slot`. Во всех сборках использован один исходник
benchmarks из B, включая BM8. AMD Ryzen 5 7500F, CPU 0–11, масштабирование
частоты включено, GCC 16.2.1, C++23, Google Benchmark 1.8.4. Цель
`ace_benchmarks` собиралась с `-O3 -DNDEBUG` во всех трёх вариантах. Сборку и тесты во время измерений не запускали.

BM1 и BM2 выполняют 8 × 100000 захватов, BM6 — 4 × 1000.
В BM16 два раннера, 20000 пар вызовов reattach, всего 40000 вызовов.
BM8 измеряет 20000 spawn/join и отдельно глубины вложенности 0, 3, 16.
BM11 планирует 200000 задач на 1, 4 и 8 раннерах. Параметры BM24
задают число раннеров и задач в одном вызове run.

Для диагностики меняли по одному участку кода в отдельных сборках.
Медианы трёх повторов указывают на следующие причины. Разности между
вариантами не складываются в независимые оценки стоимости операций.

- Возврат только inline router в B дал 335,5 мс для isolate и 11,0 мс
  для reattach. Выделение router на каждом переходе объясняет заметную
  часть замедления миграции. Для isolate остались затраты на очередь.
- В B временный router cutex сохранялся до пробуждения. После миграции
  возврат памяти проходил через механизм межпоточного освобождения арены.
  Удаление router до публикации дало 339,0 мс для isolate. После исключения
  внешнего atomic_flag на пути guard получили 276,0 мс. Очередь сама
  сериализует извлечение. Низкоуровневый cutex_control сохранил свой gate.
- Короткое активное ожидание с безусловными уведомлениями давало 13,0 мс
  для reattach. Прототип с регистрацией спящих потоков и проверкой
  необходимости уведомления дал 9,64 мс. В C сохранено увеличение epoch
  при каждой смене активности. Перед блокировкой выполняется до 80 проверок
  epoch, поэтому короткий простой может потребовать больше времени CPU.
  Энергопотребление не измерялось.

Для подбора границы сравнили 0, 16, 32 и 80 проверок до сна. В этих
промежуточных сборках состояние ожидания ещё располагалось рядом с
указателем на epoch. Две серии по семь повторов с обратным порядком
дали следующие медианы. Дополнительно проверили вариант с 80 проверками
и отключением активного ожидания, когда раннеров больше доступных CPU.

| Сценарий | B | 0 | 16 | 32 | 80 | 80 с учётом CPU |
|---|---:|---:|---:|---:|---:|---:|
| BM16, мс | 13,85 | 17,02 | 16,38 | 8,52 | 8,44 | 8,52 |
| BM24, 16/1, мкс | 4,05 | 4,16 | 3,93 | 3,56 | 3,36 | 4,08 |
| BM24, 16/10, мкс | 11,06 | 10,65 | 10,46 | 10,71 | 11,91 | 10,79 |
| BM24, 16/100, мкс | 31,76 | 31,66 | 32,37 | 31,92 | 33,23 | 31,53 |

После переноса состояния ожидания на место пустого маркера в runner
проверили BM2 повторно. При 32 проверках медиана isolate составила 294,5 мс
против исходных 281,1 мс. В отдельной серии с лимитами 32, 48, 64 и 80
получили соответственно 294,3, 291,3, 288,8 и 279,3 мс против 282,5 мс
с inline router. Поэтому для C выбран лимит 80 с отключением активного
ожидания при числе раннеров выше числа доступных CPU. Маска запрашивается
один раз при создании набора раннеров. В ветке без активного ожидания
сохраняются регистрация и повторное чтение epoch.

Итоговые серии A → B → C и C → B → A выполнены с
`--benchmark_min_time=0.05s --benchmark_repetitions=5`. Показаны медиана
wall time и диапазон десяти отсчётов. Отрицательная дельта означает
сокращение времени. Последняя колонка сравнивает B и C в каждой серии.

| Сценарий | Ед. | A | B | C | C к B | C к A | C к B по сериям |
|---|---|---:|---:|---:|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 519.2 [506.7–529.6] | 585.9 [580.4–592.8] | 502.2 [495.3–517.7] | -14.3% | -3.3% | -14.9% / -14.2% |
| `bm_cutex_race_isolate` | ms | 283.4 [270–289.2] | 367.6 [353.7–373] | 276.6 [264.4–286.1] | -24.7% | -2.4% | -24.2% / -25.0% |
| `bm_multi_runner_cutex` | ms | 2.422 [2.342–2.594] | 2.691 [2.61–2.942] | 2.595 [2.449–2.823] | -3.6% | +7.2% | -8.0% / +0.5% |
| `bm_spawn_join` | ms | 2.839 [2.795–2.965] | 2.862 [2.818–2.899] | 2.748 [2.729–2.779] | -4.0% | -3.2% | -3.0% / -4.2% |
| `bm_nested_router/0` | ns | 42.79 [41.41–43.46] | 45.84 [44.95–46.4] | 46.71 [45.56–49.04] | +1.9% | +9.2% | +2.6% / +3.5% |
| `bm_nested_router/3` | ns | 253.2 [242.6–263.8] | 229.7 [228.6–233] | 238.9 [234.8–243] | +4.0% | -5.6% | +2.9% / +4.0% |
| `bm_nested_router/16` | ns | 1241 [1229–1252] | 1112 [1095–1133] | 1139 [1120–1162] | +2.5% | -8.2% | +3.9% / +0.1% |
| `bm_schedule_throughput/1` | ms | 16.72 [16.61–16.97] | 15.18 [15.02–15.35] | 15.04 [14.93–15.1] | -0.9% | -10.0% | -2.0% / -0.2% |
| `bm_schedule_throughput/4` | ms | 26.67 [25.66–27.21] | 23.15 [22.46–23.88] | 23.27 [22.63–23.66] | +0.5% | -12.7% | -0.5% / +1.7% |
| `bm_schedule_throughput/8` | ms | 32.31 [31.16–34.64] | 30.92 [29.02–31.57] | 28.19 [26.82–29.53] | -8.8% | -12.8% | -10.0% / -6.7% |
| `bm_reattach_migration` | ms | 11.18 [10.67–11.56] | 13.32 [12.22–14.28] | 8.121 [7.333–8.424] | -39.0% | -27.4% | -39.8% / -37.5% |
| `bm_repeated_short_run/2/10` | us | 1.607 [1.408–1.802] | 1.547 [1.428–1.723] | 1.505 [1.495–1.538] | -2.8% | -6.4% | -8.9% / +3.4% |
| `bm_repeated_short_run/8/100` | us | 23.36 [21.9–25.33] | 23.35 [21.36–23.93] | 21.53 [19.98–23.76] | -7.8% | -7.8% | -2.9% / -9.0% |
| `bm_repeated_short_run/16/100` | us | 31.93 [30.57–32.57] | 30.85 [29.65–31.98] | 30.47 [29.04–31.4] | -1.2% | -4.6% | -1.1% / -1.6% |

В обеих сериях время isolate сократилось относительно B примерно на четверть.
Медиана на 2,4% ниже A, диапазоны пересекаются. Для миграции сокращение
составило 39,0% относительно B и 27,4% относительно A. В BM24 при 16
раннерах на 12 логических CPU и 100 задачах замедление с фиксированным
лимитом 80 исчезло.

Ограничения сравнения видны в контрольных сценариях. Короткий BM6
быстрее B по общей медиане, но в двух сериях знак изменения разный,
а относительно A время выше на 7,2%. В BM8 при глубинах 0, 3 и 16
получили рост на 1,9–4,0% относительно B. Относительно A без вложенности
сохранилась цена выделения в арене (+9,2%), а на глубине 16 время
уменьшилось на 8,2%. Код router_slot в C не менялся.

Отдельно выполнен `./build-bench/ace_benchmarks --benchmark_min_time=0.005s`.
Все 111 вариантов завершились без ошибок и пропусков. Одиночный прогон
использован только для проверки работоспособности.

## Вложенный router — 2026-12-23

В исходном сравнении BM8 время на `82fd355` выросло на 1,9–4,0%
относительно `4d8e3c6`. При повторении с привязкой к CPU 3 получили
45,57 → 49,03 нс без вложенности, 232,2 → 244,6 нс на глубине 3
и 1130 → 1180 нс на глубине 16. BM8 создаёт и уничтожает всю цепочку,
дважды вызывает awake и снимает router. Планировщик и cutex здесь не
запускаются. На этом пути нет регистрации join, поле `_waiters` пусто
и операций со счётчиком ссылок shared_ptr нет.

Между этими сборками исходники BM8, async, arena и routing совпадают.
В objdump совпали инструкции создания и возобновления nested_wait,
BM8, propagate и arena::allocate после нормализации адресов.
Проверили чувствительность к размещению кода, перелинковав один объект
из `82fd355` с выравниванием секции .text в 16 байт и добавив перед ней
0, 16, 32 или 48 байт. При двух порядках запуска по четыре повтора медианы
составили 47,4–50,6, 241,8–256,6 и 1122–1265 нс соответственно. Изменение
раскладки объясняет разброс такого масштаба. Выделить точную долю
замедления от размещения кода и изменения частоты процессора нельзя.

В диагностических сборках использовали четыре повтора по 0,1 с.
Обычный указатель внутри slot сам по себе почти не изменил время
(на глубине 16 получили 1161 нс против 1158 нс). Замена публичного
`_waiters` на указатель в отдельном эксперименте дала 1178 нс и не вошла
в решение. У арены раньше был один общий слот для всех блоков крупнее
64 байт. Остальные фреймы при сворачивании цепочки вытеснялись в PMR.
С ограниченным стеком освобождённых блоков получили 873 нс.
Вынесение создания исключения из status позволило GCC встроить горячие
проверки. Число мест вызова status в коде BM8 снизилось с 6 до 0, в
nested_wait actor с 3 до 0, в await_ready для task с 4 до 0. Это подсчёт
инструкций в бинарнике, число исполнений зависит от глубины.

Итоговые сборки используют один исходник BM8, GCC 16.2.1, C++23,
`-O3 -DNDEBUG`, Google Benchmark 1.8.4 на Ryzen 5 7500F с включённым
масштабированием частоты. A — `4471425` с inline router, B — `4d8e3c6`,
C — `82fd355`, D — исправленная версия. Вложенность измерена с
`taskset -c 3`, `--benchmark_min_time=0.1s --benchmark_repetitions=7`.
Порядок A → B → C → D и D → C → B → A. Приведены медиана wall time
и диапазон 14 отсчётов в нс. Отрицательная дельта означает меньшее время.

| BM8 | A | B | C | D | D к B | D к C | D к C по сериям |
|---|---:|---:|---:|---:|---:|---:|---:|
| `bm_nested_router/0` | 42.73 [42.44–44.12] | 46.65 [45.84–48.38] | 49.25 [48.19–50.26] | 41.86 [40.47–42.73] | -10.3% | -15.0% | -15.2% / -14.8% |
| `bm_nested_router/3` | 249.7 [243.7–253.8] | 241.2 [232.8–252.8] | 246.1 [240.1–256] | 164.7 [158.5–203.4] | -31.7% | -33.1% | -29.7% / -35.4% |
| `bm_nested_router/16` | 1267 [1239–1313] | 1144 [1112–1179] | 1175 [1146–1203] | 760.2 [748.8–809.3] | -33.6% | -35.3% | -34.9% / -36.4% |

Итоговые медианы ниже всех трёх исходных версий на каждой глубине.
На глубине 0 разница с A мала и диапазоны частично перекрываются.
На глубинах 3 и 16 относительно C время сократилось на треть.
Цена дополнительного удержания в локальном стеке ограничена 8 КиБ на
арену плюс метаданные. Занятые пользователем байты и проверка лимита
не включают свободные блоки.

Контрольные замеры C → D и D → C, CPU 0–11, по пять повторов с
`--benchmark_min_time=0.1s`. Нагрузки BM1, BM2, BM6, BM8, BM11, BM16
и BM24 те же, что в [сравнении cutex и reattach](#cutex-и-reattach--2026-12-23).

| Сценарий | Ед. | C | D | D к C | D к C по сериям |
|---|---|---:|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 544.9 [529.3–600.9] | 541.4 [518.4–595.9] | -0.7% | +3.5% / -2.7% |
| `bm_cutex_race_isolate` | ms | 283.1 [256.8–290.5] | 283.7 [279.2–290.4] | +0.2% | +0.6% / -0.5% |
| `bm_multi_runner_cutex` | ms | 2.522 [2.431–2.632] | 2.544 [2.503–2.783] | +0.9% | +1.3% / +1.1% |
| `bm_spawn_join` | ms | 2.815 [2.765–2.911] | 2.905 [2.749–3.054] | +3.2% | +7.8% / -1.8% |
| `bm_schedule_throughput/1` | ms | 15.18 [14.95–15.58] | 14.86 [14.76–15.75] | -2.1% | -2.4% / -2.0% |
| `bm_schedule_throughput/4` | ms | 25.62 [25.19–26.82] | 26.11 [24.88–26.71] | +1.9% | -2.9% / +4.2% |
| `bm_schedule_throughput/8` | ms | 31.86 [29–32.22] | 31.99 [30.11–32.7] | +0.4% | -1.1% / +4.6% |
| `bm_reattach_migration` | ms | 8.713 [8.061–9.264] | 7.765 [6.751–8.749] | -10.9% | -20.5% / -0.4% |
| `bm_repeated_short_run/2/10` | us | 1.506 [1.481–1.536] | 1.367 [1.328–1.408] | -9.2% | -7.0% / -10.8% |
| `bm_repeated_short_run/8/100` | us | 24.7 [22.61–30.82] | 23.1 [22.32–23.65] | -6.5% | -16.4% / -0.2% |
| `bm_repeated_short_run/16/100` | us | 32.79 [32.12–35.76] | 32.3 [30.97–32.97] | -1.5% | -2.2% / -0.0% |

Время cutex.isolate изменилось на +0,2%, в двух сериях знак изменения разный.
Для reattach оба порядка дали сокращение времени, величина выигрыша
различается. Промежуточный запуск, который совпал с пересборкой, остановлен
и исключён из данных. Для сравнения использованы только полные серии после
сборок и тестов. Отдельный запуск `--benchmark_min_time=0.005s` проверил
111 вариантов без ошибок и пропусков. Его времена в таблицы не вошли.

Для четырёх контрольных сценариев с наибольшим ростом повторили сравнение
в порядке D → C и C → D по девять раз при тех же настройках. Время
multi_runner_cutex изменилось с 2,646 до 2,580 мс (−2,5%), spawn_join
с 2,777 до 2,781 мс (+0,1%). При планировании 200000 задач на четырёх
раннерах получили 25,82 → 26,33 мс (+2,0%), на восьми — 30,67 → 30,98 мс
(+1,0%). В дополнительном сравнении планирование заняло больше времени
в обоих порядках. В первых сериях направление менялось. Диапазоны
перекрываются, статистическая значимость не оценивалась.

## Schedule и владение router — 2026-12-23

В BM11 вызывающий поток сначала создаёт и ставит в очередь 200000
`trivial_task`, затем вызывает `run()`. Задачи завершаются без ожидания.
Они не устанавливают router и не создают очередь join. Освобождённые
воркерами фреймы возвращаются арене вызывающего потока. Следующая
итерация включает обработку этих возвратов при первой аллокации.

Повтор исходного сравнения `82fd355` → `208bbff` на CPU 0–11 дал
24,73 → 24,18 мс на четырёх раннерах (−2,2%) и 28,49 → 28,91 мс
на восьми (+1,5%). Две серии по семь повторов с обратным порядком второй
серии на восьми раннерах дали +7,9% и −2,3%. Устойчиво воспроизвести
прежние +2% и +1% не удалось. Приписать эти малые изменения конкретному
коммиту по таким замерам нельзя.

В экспериментальном варианте с `unique_ptr` для очереди join размер
task promise уменьшился со 104 до 96 байт. Контрольное выделение пустой
корутины в отладочной сборке по-прежнему занимало 160 байт с заголовком
и округлением. Очередь и router ожидания заняли по одному блоку одинакового
размера, что привело к вытеснениям из кеша. Вариант с одним блоком в каждом
малом классе и раздельными стеками возврата дал 3,047 мс для spawn/join
против 2,701 мс в `208bbff`.

Проверили обе формы владения с двумя кешируемыми блоками на малый класс,
одинаковым аренным `unique_ptr` слота и вынесенной инициализацией арены.
Сравнение на CPU 3 с двумя порядками по пять повторов, по 0,1 с.
На 20000 spawn/join получили 2,428 мс с `shared_ptr` и 2,696 мс с
`unique_ptr` (+14,6% и +9,4% в отдельных сериях). При вложенности 3
в этом эксперименте `unique_ptr` дал 149,8 нс против 161 нс, при глубине 16
разница зависела от порядка запуска. В итоговой версии для очереди сохранены
`allocate_shared` и прежний кеш с одним блоком на малый класс. Размер task
promise остался 104 байта, slot занимает 8 байт. Вложенная передача slot
не затрагивает очередь и не меняет счётчики ссылок.

Времена промежуточного варианта, в котором GCC оставил обращение к
`arena::get_instance()` отдельным вызовом, выросли на 8,4% и 5,0%
для глубин 3 и 16. В итоговой версии GCC встроил чтение TLS, конструктор
владельца вынесен из горячего пути. Вклад каждого из изменений в отдельности
не измерялся.

Для диагностики в отдельной копии BM11 измерены число попыток CAS при
возврате pooled-блоков и время обработки возвратов в начале следующей
итерации. В обеих версиях добавлена одна пара allocate/deallocate на 8 байт
перед постановкой задач, чтобы отделить стоимость обработки входящих блоков.
Счётчики попыток локальны для потока и суммируются после каждого прохода
runner. Эти сборки не использовались для итоговых замеров.

Два порядка запуска по четыре повтора с минимальным временем 0,1 с.
Медианы отдельных итераций после первой на каждом числе раннеров.
Для сравнения взяты версия `208bbff` с одним стеком (U)
и итоговая с одиночной ячейкой и восемью стеками (D).

| Раннеры | Версия | Чужие возвраты | Попытки CAS | Обработка возвратов, мс | Постановка, мс | run, мс |
|---:|---|---:|---:|---:|---:|---:|
| 4 | U | 150000 | 159301 | 10.726 | 11.143 | 6.286 |
| 4 | D | 150000 | 150000 | 2.271 | 8.958 | 5.533 |
| 8 | U | 175000 | 263170 | 14.264 | 13.898 | 7.004 |
| 8 | D | 175000 | 175000 | 2.670 | 11.791 | 4.887 |

В промежуточной версии все возвраты шли через восемь стеков. При десяти
парах запусков с чередованием версий и двумя повторами по 0,1 с на CPU 0–11
время cutex isolate выросло с 277,7 до 286,9 мс (+3,3%), reattach с 8,575
до 9,037 мс (+5,4%). При ограничении reattach ядрами 0 и 1 знак изменился.
Для одиночного возврата между двумя обработками добавлена ячейка `_single`.
Она не требует установки и сброса бита или обращения к другой кеш-линии.
Пока она занята, отправители используют восемь стеков. Номер стека
присваивается при создании арены отправителя по кругу. Владелец забирает
одиночный блок и снимает только списки с выставленным битом в маске.
В release-сборке размер объекта arena вырос с 320 до 896 байт (+576 байт
на поток с активной ареной). Заголовок блока остаётся 16-байтным.

Итоговые серии используют неизменённый исходник Google Benchmark 1.8.4,
GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Ryzen 5 7500F, масштабирование частоты
включено. Сборки и тесты завершены до замеров. Указаны медиана wall time
и диапазон [мин–макс], последняя колонка сравнивает порядки запуска.
Дельты показывают изменение времени относительно `208bbff`.

Для BM11 использованы `taskset -c 0-11`, `--benchmark_min_time=0.1s`,
`--benchmark_repetitions=7`, порядок `82fd355` → `208bbff` → итог
и обратный, всего по 14 отсчётов на вариант.

| BM11 | Ед. | 82fd355 | 208bbff | Итог | Δ | Δ по сериям |
|---|---|---:|---:|---:|---:|---:|
| `bm_schedule_throughput/1` | ms | 14.77 [14.64–15.14] | 14.74 [14.37–15.85] | 14.74 [14.59–15.32] | -0.0% | +0.6% / -2.1% |
| `bm_schedule_throughput/2` | ms | 17.42 [16.99–18.02] | 16.1 [15.91–16.48] | 16.02 [15.74–16.52] | -0.5% | -0.8% / -0.4% |
| `bm_schedule_throughput/4` | ms | 25.11 [22.87–25.65] | 24.64 [23.28–26.47] | 17.14 [16.85–17.56] | -30.5% | -27.2% / -33.9% |
| `bm_schedule_throughput/8` | ms | 30.97 [28.58–32.18] | 31.1 [26.48–32.69] | 19.05 [18.44–20.79] | -38.7% | -31.0% / -39.6% |
| `bm_schedule_throughput/16` | ms | 38.65 [35.28–40.85] | 33.31 [29.65–35.51] | 25.89 [24.33–26.82] | -22.3% | -16.6% / -24.6% |
| `bm_schedule_throughput/64` | ms | 44.21 [42.43–46.92] | 37.46 [34.7–39.16] | 30.03 [28.58–31.61] | -19.8% | -14.2% / -21.5% |

Вложенный router измерен на CPU 3 с теми же семью повторами по 0,1 с.
Остальные контрольные сценарии выполнялись на CPU 0–11 по пять повторов
с тем же минимальным временем. Для каждой группы порядок `208bbff` → итог
и обратный.

| Сценарий | Ед. | 208bbff | Итог | Δ | Δ по сериям |
|---|---|---:|---:|---:|---:|
| `bm_nested_router/0` | ns | 41.41 [40.52–44.01] | 34.58 [33.85–44.47] | -16.5% | -16.8% / -10.4% |
| `bm_nested_router/3` | ns | 166 [159.8–171.9] | 147.7 [142.6–151.9] | -11.0% | -12.5% / -10.3% |
| `bm_nested_router/16` | ns | 732.5 [696.5–762.1] | 709.6 [695.5–848.6] | -3.1% | -5.3% / -1.0% |
| `bm_cutex_race_capture` | ms | 546.4 [531.8–565.1] | 541.1 [523.4–557.3] | -1.0% | -1.4% / -0.3% |
| `bm_cutex_race_isolate` | ms | 277.6 [271.1–291.5] | 278.3 [275.1–285.3] | +0.3% | +1.2% / -0.0% |
| `bm_multi_runner_cutex` | ms | 2.485 [2.394–2.685] | 2.552 [2.527–2.697] | +2.7% | +3.8% / +4.8% |
| `bm_spawn_join` | ms | 2.727 [2.709–2.778] | 2.582 [2.564–2.657] | -5.3% | -5.1% / -5.4% |
| `bm_reattach_migration` | ms | 8.407 [7.877–9.256] | 8.909 [8.605–9.725] | +6.0% | +7.3% / +3.8% |
| `bm_repeated_short_run/2/10` | us | 1.455 [1.423–1.481] | 1.457 [1.342–1.544] | +0.2% | +5.8% / -3.9% |
| `bm_repeated_short_run/8/100` | us | 23.74 [22.98–24.66] | 22.71 [21.16–27.97] | -4.4% | -3.9% / -6.6% |
| `bm_repeated_short_run/16/100` | us | 33.26 [32.24–33.74] | 32.49 [31.53–33.52] | -2.3% | -3.1% / +0.6% |

Отдельный прогон всех 111 вариантов с `--benchmark_min_time=0.005s`
завершился без ошибок и пропусков. Его времена не входят в сравнение.

Для семи контрольных сценариев после добавления одиночной ячейки
выполнено ещё десять пар запусков `208bbff` и итоговой версии. Первой
в каждой следующей паре запускалась другая версия. В каждом запуске
два повтора по 0,1 с минимум. Для вложенного router использован CPU 3,
для остальных CPU 0–11. Дельта рассчитана по медианам 20 отсчётов,
последняя колонка сравнивает медианы внутри каждой пары.

| Сценарий | Ед. | 208bbff | Итог | Δ | Пар со снижением времени |
|---|---|---:|---:|---:|---:|
| `bm_nested_router/16` | ns | 739.4 [716.5–836.2] | 710.2 [683.8–776] | -3.9% | 8/10 |
| `bm_cutex_race_capture` | ms | 547.3 [531.4–615.1] | 564.7 [531.9–783.5] | +3.2% | 1/10 |
| `bm_cutex_race_isolate` | ms | 277.8 [269–283.1] | 279.6 [267.1–288.9] | +0.6% | 1/10 |
| `bm_schedule_throughput/2` | ms | 16.27 [16.04–16.93] | 16.34 [16.07–17.32] | +0.4% | 2/10 |
| `bm_reattach_migration` | ms | 8.263 [7.548–8.628] | 8.616 [8.12–9.286] | +4.3% | 2/10 |
| `bm_repeated_short_run/2/10` | us | 1.371 [1.326–1.451] | 1.422 [1.332–1.51] | +3.7% | 2/10 |
| `bm_multi_runner_cutex` | ms | 2.454 [2.387–2.779] | 2.472 [2.408–2.633] | +0.7% | 3/10 |

На четырёх и восьми раннерах `schedule` ускорился относительно обеих
базовых версий в обоих порядках. На двух раннерах знак дельты поменялся
между сериями. Рост времени reattach повторился в восьми из десяти пар.
У короткого запуска на двух раннерах медиана выросла на 51 нс. Для
cutex capture в основной серии получено −1,0%, в дополнительных парах
+3,2%. Причина этих различий не установлена. Дельты описывают этот хост
и нагрузку, статистическая значимость не оценивалась.

## Isolate и флаги promise

Сравнение с `ae5f22c` от 2026-12-23. BM2 переименован в
`bm_cutex_race_isolate`. Нагрузка осталась прежней, восемь раннеров
по 100 000 захватов с явным освобождением. Базовый бинарник запускался
с прежним именем сценария. В GCC и Clang на x86-64 семь флагов заняли
один байт. Из-за выравнивания размер `mandatory_locals` остался 56 байт,
`task::promise_type` — 104 байта.

Ryzen 5 7500F, GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Google Benchmark 1.8.4.
Два порядка запуска, по пять повторов с `--benchmark_min_time=0.1s`.
Для nested router использован `taskset -c 3`, для остальных `taskset -c 0-11`.
Указано реальное время, медиана десяти отсчётов и диапазон [мин–макс].
Последняя колонка сравнивает медианы в прямом и обратном порядке.

| Сценарий | Ед. | ae5f22c | После | Δ | Δ по сериям |
|---|---|---:|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 512 [497–537.9] | 525.4 [512.9–635.8] | +2.6% | +2.7% / +2.8% |
| `bm_cutex_race_isolate` | ms | 271.2 [261.6–285] | 287.5 [274.7–296.9] | +6.0% | +4.8% / +4.1% |
| `bm_spawn_join` | ms | 2.62 [2.6–2.636] | 2.551 [2.536–2.57] | -2.6% | -2.0% / -3.1% |
| `bm_schedule_throughput/4` | ms | 17.22 [17.03–17.45] | 17.91 [17.55–18.07] | +4.0% | +4.0% / +4.0% |
| `bm_schedule_throughput/8` | ms | 18.57 [18.18–18.67] | 18.71 [18.45–19.21] | +0.7% | +1.7% / +0.1% |
| `bm_reattach_migration` | ms | 8.833 [8.559–9.272] | 8.716 [8.455–8.979] | -1.3% | -0.7% / +0.6% |
| `bm_nested_router/0` | ns | 34.25 [33.9–34.42] | 33.8 [33.72–33.94] | -1.3% | -1.0% / -1.5% |
| `bm_nested_router/3` | ns | 141.2 [140.5–143.7] | 143.1 [141.9–146.6] | +1.3% | +3.0% / -0.2% |
| `bm_nested_router/16` | ns | 684.4 [672–697.6] | 682.1 [668.5–706.1] | -0.3% | +1.5% / +0.0% |

Отдельный прогон всех 111 вариантов с `--benchmark_min_time=0.005s`
завершился без ошибок и пропусков. Его времена в таблицу не включены.

Для четырёх сценариев выполнено ещё шесть пар запусков на CPU 0–11.
В каждой паре первым стартовал другой вариант, по три повтора на запуск.
Показаны медианы 18 отсчётов, диапазоны и число пар с ростом времени.

| Сценарий | Ед. | ae5f22c | После | Δ | Пар с ростом |
|---|---|---:|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 503 [493.7–581.2] | 519.2 [508.4–541.1] | +3.2% | 6/6 |
| `bm_cutex_race_isolate` | ms | 274.7 [265.1–281.1] | 276.6 [264.9–286.9] | +0.7% | 4/6 |
| `bm_schedule_throughput/4` | ms | 17.02 [16.72–17.29] | 17.63 [17.4–17.81] | +3.6% | 6/6 |
| `bm_schedule_throughput/8` | ms | 18.18 [17.97–18.66] | 18.4 [18.17–18.72] | +1.2% | 6/6 |

Рост времени capture и schedule повторился во всех шести парах. У isolate
разница сократилась с +6,0% в основной серии до +0,7% в дополнительной.
Результаты относятся к этому хосту и сборке. Влияние переименования и
упаковки флагов по отдельности не измерялось.

## Компоновка promise и стоимость schedule

2026-12-26. База до упаковки флагов — `ae5f22c`, исходное состояние
ветки — `35d8616`. Предыдущие абсолютные времена не смешивались
с новыми замерами. BM1 захватывает cutex 8 × 100000 раз. При каждом
освобождении создаётся eager `promise<>`. BM11 создаёт и планирует
200000 пустых `task`, затем выполняет их до опустошения очередей.
Оба сценария включают создание и разрушение фреймов. BM11 не устанавливает
роутеры ожидания и не создаёт очередей join.

В диагностической серии с двумя порядками по три повтора замена только
битовых полей на отдельные `bool` в `35d8616` изменила медиану BM1 с
404,8 до 397,0 мс, BM11/4 с 13,21 до 13,29 мс, BM11/8 с 14,97 до 14,85 мс.
Вариант с прямым хранением только встроенного `promise_router`, без
остальных оптимизаций, дал 382,8, 12,38 и 13,67 мс соответственно.
В этой серии прежняя просадка BM11/4 относительно `ae5f22c` не повторилась.
Изолировать одну причину исторической разницы для schedule не удалось.

В машинном коде GCC для `nested_wait` в `35d8616` начальное значение
`emergency` требовало маски и сдвига. В итоговой компоновке оно занимает
первый бит, инициализируется весь байт, а признак наличия ID остаётся
отдельным полем. GCC записывает оба байта одной инструкцией. Операция
без `insure` пропускает запись в битовые поля. Пустой `router_slot`
пропускает запись нулевого указателя при повторном `release()`.
Для вложенного ожидания достаточно одной проверки привязки родителя.

Размеры в байтах одинаковы в контрольных сборках GCC 16.2.1 и
Clang 23.1.7 на x86-64. Две экономии по 8 байт дали прямое хранение
встроенного роутера и размещение флагов рядом с признаком трассировки.

| Тип | 35d8616 | После |
|---|---:|---:|
| `task::promise_type` | 104 | 88 |
| `async<int>::promise_type` | 120 | 104 |
| `promise<>::promise_type` | 88 | 72 |
| `promise<int>::promise_type` | 96 | 80 |
| `automaton<int>::promise_type` | 128 | 112 |
| Пустая task с control block, без заголовка арены, отладочная сборка | 144 | 128 |
| Та же task с заголовком арены и округлением | 160 | 144 |

### Сопоставимые замеры

Ryzen 5 7500F, GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Google Benchmark 1.8.4.
Для вложенного router использован `taskset -c 3`, для остальных строк
`taskset -c 0-11`. Порядок запуска `ae5f22c` → `35d8616` → итог, затем
обратный. На каждом запуске `--benchmark_min_time=0.1s` и пять повторов.
В BM2 старое имя `sync` сопоставлено с `isolate` при одинаковой нагрузке.

Показана медиана реального времени десяти отсчётов и диапазон
[минимум–максимум]. Отрицательная разница означает уменьшение времени.
В скобках указано число серий, в которых медиана итоговой версии ниже
медианы соответствующей базы, и общее число серий.

| Сценарий | Ед. | ae5f22c | 35d8616 | Итог | Δ к ae5f22c | Δ к 35d8616 |
|---|---|---:|---:|---:|---:|---:|
| `bm_cutex_race_capture` | мс | 406.5 [397.6–411.5] | 409.1 [402–436.9] | 396.2 [380.8–406.3] | -2.5% (2/2) | -3.2% (2/2) |
| `bm_cutex_race_isolate` | мс | 215.9 [207.9–219.4] | 215.9 [210.1–223.4] | 213.1 [205.6–216.3] | -1.3% (2/2) | -1.3% (2/2) |
| `bm_multi_runner_cutex` | мс | 1.908 [1.834–1.987] | 1.977 [1.882–2.255] | 1.901 [1.806–2.012] | -0.3% (1/2) | -3.8% (2/2) |
| `bm_spawn_join` | мс | 1.939 [1.913–1.965] | 1.85 [1.834–1.943] | 1.86 [1.837–1.904] | -4.1% (2/2) | +0.6% (1/2) |
| `bm_schedule_throughput/1` | мс | 10.72 [10.66–10.97] | 11.4 [10.64–13.68] | 10.16 [10.1–10.31] | -5.2% (2/2) | -10.9% (2/2) |
| `bm_schedule_throughput/2` | мс | 11.92 [11.8–12.13] | 11.98 [11.87–12.28] | 11.41 [11.31–11.64] | -4.3% (2/2) | -4.8% (2/2) |
| `bm_schedule_throughput/4` | мс | 13.46 [12.86–13.66] | 13.47 [13.2–13.59] | 12.96 [12.41–13.22] | -3.7% (2/2) | -3.7% (2/2) |
| `bm_schedule_throughput/8` | мс | 14.84 [14.49–15.23] | 14.73 [14.52–15.31] | 14.49 [14.22–15.78] | -2.4% (2/2) | -1.7% (1/2) |
| `bm_schedule_throughput/16` | мс | 19.59 [18.67–20.52] | 19.78 [19.16–22.22] | 18.86 [18.35–20.1] | -3.7% (2/2) | -4.6% (2/2) |
| `bm_schedule_throughput/64` | мс | 24.24 [22.55–24.46] | 23.5 [22.33–25.17] | 22.52 [21.76–23.74] | -7.1% (2/2) | -4.2% (2/2) |
| `bm_reattach_migration` | мс | 6.741 [6.164–7.04] | 6.317 [6.008–6.733] | 6.673 [5.866–7.045] | -1.0% (1/2) | +5.6% (0/2) |
| `bm_repeated_short_run/2/10` | мкс | 1.08 [1.045–1.188] | 1.05 [0.9882–1.101] | 1.042 [0.9787–1.078] | -3.5% (2/2) | -0.7% (1/2) |
| `bm_repeated_short_run/8/100` | мкс | 15.7 [14.31–19.02] | 14.92 [14.31–15.54] | 14.36 [13.43–15.5] | -8.6% (2/2) | -3.7% (2/2) |
| `bm_repeated_short_run/16/100` | мкс | 22.17 [21.28–28.24] | 21.63 [20.95–22.01] | 20.97 [20.48–21.79] | -5.4% (2/2) | -3.0% (2/2) |
| `bm_nested_router/0` | нс | 24.58 [24.31–24.95] | 24.6 [24.54–24.95] | 23.23 [22.77–23.92] | -5.5% (2/2) | -5.6% (2/2) |
| `bm_nested_router/3` | нс | 103.9 [102–108.3] | 107.1 [105.6–112.2] | 94.53 [94.19–95.46] | -9.0% (2/2) | -11.7% (2/2) |
| `bm_nested_router/16` | нс | 484.9 [478.1–497.9] | 508.7 [498.6–513.3] | 468.1 [449.8–480] | -3.5% (2/2) | -8.0% (2/2) |

### Шесть порядков запуска

Контрольная серия на CPU 0–11 использовала все шесть перестановок
трёх сборок, каждый раз по три повтора с `--benchmark_min_time=0.1s`.
Для каждой медианы использованы все 18 отсчётов, включая выбросы.

| Сценарий | Ед. | ae5f22c | 35d8616 | Итог | Δ к ae5f22c | Δ к 35d8616 |
|---|---|---:|---:|---:|---:|---:|
| `bm_cutex_race_capture` | мс | 406.9 [399.2–420.2] | 415.6 [404–464.8] | 393.7 [385.1–473.2] | -3.2% (6/6) | -5.3% (6/6) |
| `bm_cutex_race_isolate` | мс | 212 [206–218.4] | 216.6 [210.7–221.2] | 214.8 [210.5–221] | +1.3% (1/6) | -0.9% (4/6) |
| `bm_schedule_throughput/4` | мс | 13.31 [12.93–13.55] | 13.28 [12.83–13.56] | 12.69 [12.34–12.99] | -4.7% (6/6) | -4.4% (6/6) |
| `bm_schedule_throughput/8` | мс | 14.75 [14.21–15.26] | 14.74 [14.32–15.28] | 14.26 [13.9–14.6] | -3.4% (6/6) | -3.3% (6/6) |
| `bm_reattach_migration` | мс | 6.724 [6.305–7.96] | 6.618 [6.248–6.996] | 6.713 [5.714–7.204] | -0.2% (2/6) | +1.4% (3/6) |

Отдельный прогон всех 111 вариантов с `--benchmark_min_time=0.005s`
завершился без ошибок и пропусков. Времена этого запуска не использованы
для сравнения производительности.

### Вклад создания и постановки задач

В отдельной диагностической сборке BM11 вызовы `steady_clock::now()`
до и после цикла `schedule(trivial_task())` и после `ace::run()`
разделили время по этапам. CPU 0–11, прямой и обратный порядок, пять
повторов по 0,1 с на запуск. В таблице приведены независимые медианы
в миллисекундах за 200000 задач. В репозитории сценарий BM11 сохранён
без инструментирования.

| Раннеры | Этап | ae5f22c | 35d8616 | Итог |
|---:|---|---:|---:|---:|
| 4 | Создание и постановка | 8,679 | 8,727 | 7,982 |
| 4 | Выполнение | 4,815 | 4,631 | 4,643 |
| 8 | Создание и постановка | 10,461 | 10,571 | 9,949 |
| 8 | Выполнение | 4,416 | 4,260 | 4,345 |

По сравнению с `35d8616` создание и постановка заняли на 8,5% и 5,9%
меньше времени. Медиана самого `run()` выросла на 0,012 и 0,085 мс.
Первый этап включает обработку возвратов в арену от предыдущей итерации.
Этот замер не позволяет приписать всю экономию только конструктору promise.

### Проверка разброса

В дополнительных сериях также запускались все шесть перестановок
по три повтора с `--benchmark_min_time=0.1s`. Первые две строки получены
с маской CPU 2,3 (разные физические ядра), третья на CPU 3, остальные
две на CPU 0–11. Маска процесса ограничивает доступные CPU без жёсткого
назначения конкретного потока каждому ядру.

| Сценарий | Ед. | ae5f22c | 35d8616 | Итог | Δ к ae5f22c | Δ к 35d8616 |
|---|---|---:|---:|---:|---:|---:|
| `bm_spawn_join` | мс | 1.893 [1.874–2.145] | 1.858 [1.828–1.881] | 1.904 [1.814–2.094] | +0.6% (2/6) | +2.5% (2/6) |
| `bm_reattach_migration` | мс | 7.205 [7.08–16.26] | 7.71 [6.885–15.46] | 7.578 [7.071–21.9] | +5.2% (3/6) | -1.7% (4/6) |
| `bm_spawn_join` | мс | 1.859 [1.847–1.921] | 1.797 [1.774–2.025] | 1.792 [1.777–1.848] | -3.6% (6/6) | -0.2% (2/6) |
| `bm_reattach_migration` | мс | 6.771 [6.516–7.227] | 6.62 [6.12–7.381] | 6.437 [6.134–7.568] | -4.9% (5/6) | -2.8% (5/6) |
| `bm_cutex_race_isolate` | мс | 213.6 [209.7–220.9] | 218.2 [209.8–226.1] | 214.6 [208.9–220.6] | +0.5% (2/6) | -1.7% (5/6) |

Время capture и schedule на 4 и 8 раннерах уменьшилось относительно
обеих баз во всех шести порядках. У reattach разница относительно
`35d8616` меняла знак от +5,6% в основной серии до −2,8% в отдельной
серии на тех же CPU. У spawn/join разница зависела от маски CPU.
У isolate относительно `ae5f22c` получены −1,3%, +1,3% и +0,5%.
Устойчивого направления для этих трёх сравнений не установлено.
Все результаты относятся к этому хосту, статистическая значимость
не оценивалась.

## Общая таблица операций promise

2026-12-26. Исходная версия `00853f2` уже содержала первую оптимизацию
флагов и встроенного роутера. Перед дальнейшими изменениями сравнили
её с `35d8616` в двух порядках запуска по три повтора. На CPU 0–11
при `--benchmark_min_time=0.07s` медиана capture снизилась с 413,0
до 398,5 мс, schedule/4 с 13,52 до 12,72 мс, schedule/8 с 14,75 до
14,12 мс. Прежняя просадка на старте работы не воспроизвелась.

### Что влияет на стоимость

- Встроенный `promise_router` хранил в каждом фрейме адрес корутины
  и указатель на таблицу виртуальных методов. Адрес восстанавливается
  из 16-байтного префикса, а операции одинаковы для всех экземпляров
  одного типа. Новая таблица занимает 64 байта на специализацию на x86-64.
  Размер префикса не изменился. У пользовательского роутера сохранено
  хранилище во фрейме и обращение через виртуальный интерфейс.
- Для второго кандидата балансировщик использует старшие 64 бита
  произведения вместо деления на переменное число. Вращение первого
  кандидата, сравнение загрузки и явное назначение раннера сохранены.
- В BM1 каждый из 800000 вызовов `guard.release()` создаёт eager
  `promise<>`. В BM11 каждая из 200000 задач создаёт lazy promise.
  Уменьшение размера фрейма относится к обоим сценариям. Дополнительная
  проверка занятости cutex перед CAS в прототипе дала 396,1 мс вместо
  393,0 мс без неё. Изменения в протокол захвата не вносились.

В контрольной отладочной сборке GCC 16.2.1 и Clang 23.1.7 дали одинаковые
размеры в байтах. Стек backup по-прежнему резервируется при первой
регистрации и занимает в promise один указатель.

| Тип | 00853f2 | После |
|---|---:|---:|
| `task::promise_type` | 88 | 72 |
| `async<int>::promise_type` | 104 | 88 |
| `promise<>::promise_type` | 72 | 56 |
| `promise<int>::promise_type` | 80 | 64 |
| `automaton<int>::promise_type` | 112 | 96 |
| Пустая task с префиксом | 128 | 112 |
| Пустая task с префиксом, заголовком арены и округлением | 144 | 128 |
| `backup_storage` | 8 | 8 |
| `std::exception_ptr` для сравнения | 8 | 8 |
| `promise_flags` | 1 | 1 |

Замена указателя на ленивое хранилище значением `std::exception_ptr`
не уменьшила бы promise на этих сборках. Порядок разрушения локальных
объектов и запуска backup проверен в [тестах времени жизни](TESTING.md#наблюдатели-и-время-жизни-backup).

### Раздельная проверка изменений

Короткая серия на CPU 0–11, два порядка по три повтора,
`--benchmark_min_time=0.07s`. Указаны медианы времени в мс. Варианты
собраны на базе `00853f2`. В столбцах schedule учитываются и постановка
200000 задач, и их выполнение. Вариант «Таблица» убирает встроенный
роутер из каждого фрейма. Вариант «Выбор» меняет вычисление смещения
второго кандидата.

| Вариант | capture | isolate | schedule/4 | schedule/8 |
|---|---:|---:|---:|---:|
| Исходный | 398,5 | 214,0 | 12,72 | 14,12 |
| Таблица | 400,5 | 208,8 | 12,46 | 14,02 |
| Выбор | 401,8 | 209,3 | 12,61 | 13,79 |
| Оба изменения | 393,0 | 209,4 | 12,02 | 13,16 |

В BM1 всего восемь начальных постановок задач. Разброс capture между
вариантами не позволяет приписать изменение времени одной из этих
оптимизаций. Для BM11 оба варианта отдельно сократили медиану времени
в этой серии.

### Контроль условий запуска

В первой широкой серии относительно `00853f2` получили +22,1% на
четырёх и +23,2% на восьми раннерах. У одного экземпляра исполняемого
файла результат отличался от побайтово идентичных копий. Разница
воспроизвелась и для жёсткой ссылки на него. Проверены SHA-256,
динамические библиотеки, аргументы процесса и маска CPU. После повторной
линковки по прежнему пути SHA-256 осталась той же.

| Исполняемый файл | schedule/4, мс | schedule/8, мс |
|---|---:|---:|
| Первый файл, жёсткая ссылка, две медианы | 16,0 и 17,0 | 18,9 и 18,2 |
| Повторная линковка, две медианы | 11,9 и 12,2 | 13,4 и 13,4 |
| Независимая копия | 12,1 | 13,1 |

Каждая медиана получена при трёх повторах с `--benchmark_min_time=0.07s`.
Причина различия на уровне хоста не установлена. Порядок обхода арены
и протокол возврата памяти не менялись. В итоговых сериях для каждого
варианта использовалась свежая копия исполняемого файла на одной tmpfs
и одна библиотека Google Benchmark.

### Передача узла при reattach

До изменения миграции отдельный прогон BM16 на CPU 0–11 дал 7,338 мс
против 7,083 мс у `00853f2` (+3,6%, шесть серий по пять повторов с
`--benchmark_min_time=0.25s`). На других масках знак разницы менялся.
BM16 выполняет 20000 пар переходов между двумя раннерами.

После выбора назначения встроенный роутер возвращал false. В результате
каждый переход проходил через общий путь отказа `redirect`, с повторной
проверкой задачи, чтением адреса раннера и проверкой слота. Это лишняя
работа и в исходной версии. Вклад одной только смены размера фрейма
в колебания времени отдельно не установлен.

Пропуск второй проверки слота для произвольного отказа нарушил RN24 и
RN25. Пользовательский деструктор может заполнить слот при очистке.
В итоговой реализации только встроенный `reattach_router` сразу
передаёт проверенный узел через `publish_counted`. Предварительная
загрузка счётчика целевого раннера в отдельном эксперименте на CPU 0–11
увеличила медиану относительно `00853f2` на 17,1% и не используется.

Два порядка запуска по пять повторов с `--benchmark_min_time=0.12s`,
медиана BM16 в мс. Средний столбец с прототипом включает таблицу операций
promise и новый выбор второго раннера.

| CPU | 00853f2 | Прототип до изменения reattach | Прямая передача | Δ к 00853f2 |
|---|---:|---:|---:|---:|
| 0–11 | 6,384 | 7,027 | 5,375 | −15,8% |
| 2, 3 | 7,698 | 7,397 | 5,891 | −23,5% |

### Первичная постановка задачи

После ускорения миграции в BM8 оставалось увеличение времени spawn/join
относительно `00853f2`. В отдельных сериях по 30 повторов оно составило
1,8% на CPU 3 и 1,8% на CPU 2. Один вызов BM8 создаёт 20000 задач.
В `runner::attach` уже проверены исходная задача и адрес назначения.
Передача готового узла в `reattach_impl` повторяла проверку и читала
раннер из фрейма. В итоговом варианте `attach` учитывает задачу и
публикует узел через тот же `publish_counted`, что и миграция.

Варианты сравнивались в двух порядках с `--benchmark_min_time=0.1s`.
Для spawn/join использовали CPU 3 и пять повторов, для schedule —
CPU 0–11 и три повтора. Все медианы в мс.

| Вариант | spawn/join | schedule/1 | schedule/4 | schedule/8 |
|---|---:|---:|---:|---:|
| `00853f2` | 1,788 | 10,27 | 13,08 | 14,86 |
| До изменения attach | 1,806 | 9,912 | 12,00 | 13,84 |
| Прямая публикация | 1,768 | 9,418 | 11,80 | 13,04 |
| Убрана повторная запись раннера для void | 1,812 | 9,507 | 12,17 | 13,64 |
| Оба изменения | 1,778 | 9,374 | 12,10 | 14,22 |

Убрали только повторную проверку. Отдельная специализация записи раннера
не дала устойчивой выгоды. Проверки пустой задачи, отказа создания
carrier и сохранения уже установленного роутера оставлены в тестах.

### Сравнение трёх сборок

Ryzen 5 7500F, GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Google Benchmark 1.8.4.
Параметр `--benchmark_min_time=0.1s`, по пять повторов в прямом и обратном
порядках. Для spawn/join, вложенных роутеров и automaton использовали
`taskset -c 3`, для многопоточных сценариев `taskset -c 0-11`.
В `ae5f22c` сценарий isolate назывался sync. Указана медиана real time
по всем повторам и диапазон в квадратных скобках. В скобках после
изменения времени указано, в скольких сериях итоговая медиана ниже
соответствующей базы. Отрицательная разница означает ускорение.

| Сценарий | Ед. | ae5f22c | 00853f2 | Итог | Δ к ae5f22c | Δ к 00853f2 |
|---|---|---:|---:|---:|---:|---:|
| `bm_cutex_race_capture` | мс | 411.2 [409.1–495.8] | 394 [384.4–405.9] | 386.6 [378.7–401.2] | -6.0% (2/2) | -1.9% (2/2) |
| `bm_cutex_race_isolate` | мс | 213.8 [207.9–218.3] | 213.4 [201.4–221.3] | 205.6 [201–209.8] | -3.8% (2/2) | -3.7% (2/2) |
| `bm_multi_runner_cutex` | мс | 1.889 [1.803–2.009] | 1.842 [1.783–1.986] | 1.8 [1.758–1.843] | -4.7% (2/2) | -2.3% (1/2) |
| `bm_schedule_throughput/1` | мс | 10.69 [10.62–11.03] | 10.04 [9.944–10.17] | 9.28 [9.252–9.486] | -13.2% (2/2) | -7.6% (2/2) |
| `bm_schedule_throughput/2` | мс | 11.87 [11.66–12.16] | 11.24 [11.05–11.86] | 10.46 [10.22–10.54] | -11.9% (2/2) | -7.0% (2/2) |
| `bm_schedule_throughput/4` | мс | 13.32 [12.88–13.83] | 12.59 [12.33–13.04] | 11.74 [11.6–11.96] | -11.8% (2/2) | -6.8% (2/2) |
| `bm_schedule_throughput/8` | мс | 14.72 [14.28–15.24] | 14.38 [14.01–15.23] | 13.07 [12.86–13.25] | -11.2% (2/2) | -9.1% (2/2) |
| `bm_schedule_throughput/16` | мс | 20.02 [19.07–21.48] | 19.04 [18.16–19.66] | 17.23 [16.81–18.63] | -13.9% (2/2) | -9.5% (2/2) |
| `bm_schedule_throughput/64` | мс | 24.29 [22.36–24.85] | 22.03 [21.55–22.82] | 22.08 [21.47–23.05] | -9.1% (2/2) | +0.2% (0/2) |
| `bm_reattach_migration` | мс | 6.604 [6.151–6.723] | 6.357 [5.876–6.776] | 5.331 [5.145–5.74] | -19.3% (2/2) | -16.1% (2/2) |
| `bm_repeated_short_run/2/10` | мкс | 1.004 [0.97–1.023] | 1.024 [0.9777–1.134] | 0.9568 [0.9019–1.006] | -4.7% (1/2) | -6.6% (2/2) |
| `bm_repeated_short_run/8/100` | мкс | 14.73 [13.29–15.49] | 14.48 [13.2–16.04] | 13.24 [12.94–14.36] | -10.1% (2/2) | -8.6% (2/2) |
| `bm_repeated_short_run/16/100` | мкс | 21.85 [21.39–22.35] | 20.87 [20.35–21.05] | 19.77 [19.6–20.33] | -9.5% (2/2) | -5.3% (2/2) |
| `bm_spawn_join` | мс | 1.822 [1.795–1.956] | 1.767 [1.748–1.789] | 1.77 [1.751–1.848] | -2.9% (2/2) | +0.2% (1/2) |
| `bm_nested_router/0` | нс | 24.55 [24.4–24.63] | 24.17 [23.97–24.85] | 23.24 [22.64–23.92] | -5.3% (2/2) | -3.9% (2/2) |
| `bm_nested_router/3` | нс | 105.3 [104.5–109.3] | 96.95 [94.41–109.1] | 94.63 [93.27–95.32] | -10.1% (2/2) | -2.4% (2/2) |
| `bm_nested_router/16` | нс | 546.2 [520.2–567] | 507.3 [486.3–564.4] | 482.9 [469.4–500.5] | -11.6% (2/2) | -4.8% (1/2) |
| `bm_automaton_ping` | мс | 4.959 [4.931–5.192] | 4.891 [4.873–5.049] | 4.891 [4.877–4.911] | -1.4% (2/2) | 0.0% (2/2) |

### Повтор со сменой порядка

Все шесть перестановок трёх версий, по три повтора,
`--benchmark_min_time=0.1s`. Первая группа использует CPU 0–11, вторая
CPU 3. Для третьей группы оставлены только два коротких многопоточных
сценария на CPU 0–11. Последняя строка показывает отдельный запуск
reattach на CPU 2 и 3, двух разных физических ядрах.

| Сценарий | Ед. | ae5f22c | 00853f2 | Итог | Δ к ae5f22c | Δ к 00853f2 |
|---|---|---:|---:|---:|---:|---:|
| `bm_cutex_race_capture` | мс | 411.8 [393.3–439.5] | 394.1 [379.3–410] | 390.2 [379.9–407.4] | -5.2% (6/6) | -1.0% (4/6) |
| `bm_cutex_race_isolate` | мс | 213.7 [208.5–217.9] | 212.5 [206.4–220.4] | 203.5 [193.3–208.6] | -4.8% (6/6) | -4.2% (6/6) |
| `bm_schedule_throughput/4` | мс | 13.32 [12.98–13.86] | 12.68 [12.34–13.26] | 11.85 [11.6–12.5] | -11.0% (6/6) | -6.5% (6/6) |
| `bm_schedule_throughput/8` | мс | 14.74 [14.12–15.3] | 14.18 [13.78–14.75] | 13.13 [12.69–15.12] | -10.9% (6/6) | -7.5% (5/6) |
| `bm_reattach_migration` | мс | 6.467 [6.163–6.909] | 6.757 [6.35–7.83] | 5.735 [5.217–6.988] | -11.3% (5/6) | -15.1% (5/6) |
| `bm_spawn_join` | мс | 1.822 [1.803–2.293] | 1.784 [1.752–1.836] | 1.772 [1.758–2.481] | -2.7% (4/6) | -0.7% (4/6) |
| `bm_nested_router/0` | нс | 24.69 [24.36–42.32] | 24.64 [23.78–36.92] | 23.23 [22.67–25.71] | -5.9% (6/6) | -5.7% (5/6) |
| `bm_nested_router/3` | нс | 105.5 [104–106.6] | 95.55 [94.37–98] | 94.41 [93.48–102.2] | -10.5% (6/6) | -1.2% (5/6) |
| `bm_nested_router/16` | нс | 534.7 [512.5–771.7] | 501.2 [474.9–532.6] | 482.2 [463.6–494] | -9.8% (6/6) | -3.8% (5/6) |
| `bm_automaton_ping` | мс | 4.996 [4.97–5.134] | 4.897 [4.863–5.184] | 4.849 [4.794–4.945] | -3.0% (6/6) | -1.0% (5/6) |
| `bm_multi_runner_cutex` | мс | 1.939 [1.837–2.164] | 1.864 [1.794–1.977] | 1.883 [1.776–1.967] | -2.9% (4/6) | +1.0% (2/6) |
| `bm_reattach_migration` | мс | 6.695 [6.391–7.066] | 6.548 [5.937–7.09] | 5.5 [5.092–6.091] | -17.8% (6/6) | -16.0% (6/6) |
| `bm_reattach_migration` | мс | 7.136 [6.82–8.835] | 7.407 [6.971–9.374] | 6.01 [5.822–6.626] | -15.8% (6/6) | -18.9% (6/6) |

### Изолированные парные повторы

На каждую версию по 30 замеров за три прямых и три обратных запуска.
Указаны медианы и диапазоны real time в мс. Последний столбец показывает
число пар серий с меньшей медианой итоговой сборки.

| Сценарий | CPU | min time, с | 00853f2 | Итог | Δ | Быстрее |
|---|---|---:|---:|---:|---:|---:|
| `bm_cutex_race_capture` | 0–11 | 0,1 | 392 [384.5–453.9] | 390.1 [376.1–401.5] | -0.5% | 4/6 |
| `bm_schedule_throughput/64` | 0–11 | 0,15 | 22.33 [21.58–24.02] | 21.82 [20.95–24.47] | -2.3% | 5/6 |
| `bm_reattach_migration` | 0–11 | 0,25 | 6.618 [6.092–7.006] | 5.839 [5.412–6.919] | -11.8% | 6/6 |
| `bm_spawn_join` | 3 | 0,15 | 1.775 [1.752–1.824] | 1.769 [1.755–1.798] | -0.3% | 4/6 |
| `bm_spawn_join` | 2 | 0,15 | 1.79 [1.769–1.946] | 1.793 [1.778–1.828] | +0.2% | 1/6 |

В основной серии время schedule/4 и /8 уменьшилось относительно
`00853f2` на 6,8% и 9,1%, в шести порядках запуска на 6,5% и 7,5%.
На 64 раннерах +0,2% в основной серии сменились на −2,3% в отдельной.
Для capture все три медианы ниже на 0,5–1,9%, но во всех сериях есть
пересечение диапазонов. В шести порядках относительно `ae5f22c`
capture быстрее на 5,2%. Для короткого BM6 разница к `00853f2` меняет
знак от −2,3% до +1,0%. Для spawn/join после изменения attach разброс
разницы между сериями составил от −0,7% до +0,2%. Эти результаты
относятся к данной машине. Статистическая значимость не оценивалась.

Полный запуск `taskset -c 0-11 ./build-bench/ace_benchmarks --benchmark_min_time=0.005s`
завершил все 111 сценариев без ошибок и пропусков. Этот запуск проверяет
работоспособность. Сравнения времени выше получены из отдельных серий
с `--benchmark_repetitions` и выгрузкой `--benchmark_out_format=json`.

## Локальный backup и прямой проброс исключений

26 декабря 2026 г. Базовый бинарный файл сохранён до правок на `ae46ad8`.
Обе сборки используют один и тот же код бенчмарков, GCC 16.2.1, C++23,
`-O3 -DNDEBUG`, Google Benchmark 1.8.4 и Ryzen 5 7500F (6 ядер, 12 потоков).
Полный запуск `taskset -c 0-11 ./build-bench/ace_benchmarks --benchmark_min_time=0.005s`
завершил 111 сценариев без ошибок и пропусков. Для измерения времени
отдельно запускались две группы в порядке база, итог, итог, база с
`--benchmark_min_time=0.1s --benchmark_repetitions=5`. В таблице приведены
медиана и диапазон real time по десяти значениям каждой сборки.
Отрицательное изменение соответствует меньшему времени выполнения.

- На CPU 0–11 выполнялись cutex (8 × 100000 захватов или 4 × 1000 для BM6),
  schedule (200000 задач на указанное число раннеров), reattach (20000 пар переходов
  между двумя раннерами) и короткие запуски (раннеры/задачи).
- На CPU 3 выполнялись остальные 14 сценариев с одним потоком. Для вложенного
  роутера указана глубина, для отмены чтения канала — число ожидающих.

| Сценарий | Ед. | ae46ad8 | Итог | Δ |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 413.31 [406.58–420.9] | 405.92 [399.98–414.28] | -1.79% |
| `bm_cutex_race_isolate` | ms | 204.79 [197.09–212.29] | 199.64 [197.52–203.87] | -2.51% |
| `bm_multi_runner_cutex` | ms | 1.9342 [1.826–2.6606] | 1.836 [1.7948–1.8957] | -5.08% |
| `bm_schedule_throughput/1` | ms | 9.591 [9.4399–11.356] | 9.1557 [9.0833–9.2433] | -4.54% |
| `bm_schedule_throughput/2` | ms | 10.455 [10.261–12.773] | 10.39 [10.252–10.552] | -0.61% |
| `bm_schedule_throughput/4` | ms | 11.871 [11.589–12.08] | 11.818 [11.535–11.903] | -0.45% |
| `bm_schedule_throughput/8` | ms | 13.254 [12.956–13.493] | 12.461 [12.231–12.643] | -5.98% |
| `bm_schedule_throughput/16` | ms | 17.89 [17.261–18.461] | 16.785 [16.004–17.875] | -6.18% |
| `bm_schedule_throughput/64` | ms | 22.516 [21.821–23.738] | 21.655 [21.139–22.87] | -3.83% |
| `bm_reattach_migration` | ms | 6.1049 [5.5883–6.5046] | 6.147 [5.4876–6.9861] | +0.69% |
| `bm_repeated_short_run/2/10` | us | 0.92878 [0.91507–0.96397] | 0.92055 [0.89105–0.94532] | -0.89% |
| `bm_repeated_short_run/8/100` | us | 13.965 [13.22–14.762] | 12.855 [12.241–13.393] | -7.95% |
| `bm_repeated_short_run/16/100` | us | 20.418 [19.928–20.696] | 19.761 [19.528–20.354] | -3.22% |
| `bm_spawn_cancel` | ms | 0.0055806 [0.0055589–0.0055953] | 0.0047641 [0.004742–0.0049918] | -14.63% |
| `bm_channel_push_pull` | ms | 3.146 [3.0538–3.1912] | 3.1163 [3.0553–3.2343] | -0.95% |
| `bm_spawn_join` | ms | 1.7982 [1.7886–1.8168] | 1.5949 [1.5771–1.6274] | -11.31% |
| `bm_nested_router/0` | ns | 23.422 [23.21–24.094] | 22.57 [22.176–22.682] | -3.64% |
| `bm_nested_router/3` | ns | 138.11 [136.75–138.81] | 136.33 [135.59–136.72] | -1.28% |
| `bm_nested_router/16` | ns | 722.02 [689.13–739.92] | 673.35 [666.08–683.35] | -6.74% |
| `bm_compose_and` | ms | 1.0381 [1.0295–1.0671] | 0.91427 [0.89964–0.9292] | -11.93% |
| `bm_compose_or` | ms | 1.0491 [1.033–1.0608] | 0.91756 [0.91173–0.92443] | -12.53% |
| `bm_channel_pending_push` | ms | 0.87589 [0.8597–0.88898] | 0.8396 [0.82892–0.84876] | -4.14% |
| `bm_automaton_ping` | ms | 4.8265 [4.7915–4.8421] | 4.5144 [4.4328–4.5491] | -6.47% |
| `bm_compose_variadic` | ms | 1.9264 [1.8808–1.9882] | 1.6411 [1.6019–1.6883] | -14.81% |
| `bm_channel_cancel_storm/1` | ns | 144.72 [144.27–145.57] | 134.24 [131–134.91] | -7.24% |
| `bm_channel_cancel_storm/16` | ns | 1573.5 [1548.2–1598.5] | 1454.7 [1396.3–1667.6] | -7.55% |
| `bm_channel_cancel_storm/128` | ns | 12355 [12332–12593] | 11467 [11348–11645] | -7.19% |

### Повторная серия

В первой группе дополнительно измерены schedule и reattach на CPU 0–11,
во второй — канал и роутер на CPU 3. Последняя строка показывает отдельный
прогон миграции с ограничением на два физических ядра (CPU 2 и 3).
Порядок — итог, база, база, итог. У каждой сборки десять значений
с `--benchmark_min_time=0.15s --benchmark_repetitions=5`.
Эти наблюдения не объединялись с основной серией.

| Сценарий | Ед. | ae46ad8 | Итог | Δ |
|---|---|---:|---:|---:|
| `bm_schedule_throughput/2` | ms | 10.478 [10.4–11.329] | 10.499 [10.407–10.747] | +0.20% |
| `bm_schedule_throughput/4` | ms | 11.583 [11.399–11.675] | 11.593 [11.406–11.745] | +0.08% |
| `bm_schedule_throughput/8` | ms | 13.187 [12.875–13.35] | 12.438 [12.234–12.61] | -5.68% |
| `bm_schedule_throughput/64` | ms | 23.077 [22.045–23.602] | 21.982 [20.976–22.813] | -4.75% |
| `bm_reattach_migration` | ms | 5.806 [5.6072–6.0991] | 5.8024 [5.1801–6.5536] | -0.06% |
| `bm_channel_push_pull` | ms | 3.1725 [3.1399–3.2279] | 3.1553 [3.1057–3.2275] | -0.54% |
| `bm_nested_router/0` | ns | 23.494 [23.259–24.306] | 22.14 [22.01–22.36] | -5.76% |
| `bm_nested_router/3` | ns | 99.689 [93.819–105.27] | 87.876 [86.45–88.664] | -11.85% |
| `bm_nested_router/16` | ns | 489 [476.98–497.62] | 442.3 [431.14–449.46] | -9.55% |
| `bm_reattach_migration` | ms | 7.8139 [6.7047–10.909] | 6.8943 [5.7109–9.5934] | -11.77% |

В основной серии медиана снизилась в 26 из 27 сценариев. Для reattach
изменение +0,69% сменилось на −0,06% при обратном порядке запусков.
На двух ядрах разброс ещё больше. Стабильной разницы для reattach и
schedule на двух и четырёх раннерах эти замеры не показывают. На восьми
раннерах время schedule снизилось на 5,98% и 5,68%. Результаты относятся
к данной машине. Статистическая значимость не оценивалась.

### Изменения в коде и размерах

Первый вариант общего опроса сохранял лишние вызовы при каждом уровне
вложенности. После встраивания общей проверки готовности и отделения
обработки ошибки от успешного завершения вызовы на глубине 16 ускорились
относительно первого варианта. При публикации void-задачи раннер теперь
меняет местами дескрипторы с пустым узлом пула. Инициализация выбора
раннера вынесена из часто выполняемой части. Для канала встроена проверка
готовности чтения, ветви с пробуждением ожидающего отмечены как редкие.
Условия готовности канала и синхронизация не изменены.

В промежуточной сборке передача между раннерами оказалась медленнее на
5,42% и 19,61% в двух сериях. Теперь встроенный роутер миграции снимается
со слота до публикации. Исходный поток сохраняет владельца в локальной
переменной и возвращает память в арену при выходе из `migrate()`.
Таким образом, получателю не нужно ждать освобождения роутера.
Его деструктор не зависит от фрейма. Перенос этого порядка на роутеры
с произвольным деструктором недопустим. Вариант с увеличением счётчика
назначения перед синхронным освобождением был медленнее в пробных сериях.

На x86-64 с GCC и Clang размер `ace::task` изменился с 40 до 16 байт,
`ace::insert_pool_t::node_t` с 48 до 24 байт. Размеры promise для lazy
void/int (72/88), eager void/int (56/64) и `automaton<int>` (96) не изменились.
Фрейм пустой задачи вместе с префиксом по-прежнему занимает 112 байт.
Размер исполняемого файла всех бенчмарков вырос с 879696 до 989976 байт
(+12.5%). Для отдельных приложений размер кода не измерялся.

## Размер кода async и schedule

26 декабря 2026 г. Базовый бинарный файл сохранён до правок на `3b2d36b`.
Обе сборки используют один и тот же код бенчмарков, GCC 16.2.1, C++23,
`-O3 -DNDEBUG`, Google Benchmark 1.8.4 и Ryzen 5 7500F (6 ядер, 12 потоков).
Полный запуск `taskset -c 0-11 ./build-bench/ace_benchmarks --benchmark_min_time=0.005s`
завершил 111 сценариев без ошибок и пропусков. Для измерения времени
отдельно запускались две группы в порядке база, итог, итог, база с
`--benchmark_min_time=0.1s --benchmark_repetitions=5`. В таблице приведены
медиана и диапазон real time по десяти значениям каждой сборки.
Отрицательное изменение соответствует меньшему времени выполнения.

- На CPU 0–11 выполнялись cutex (8 × 100000 захватов или 4 × 1000 для BM6),
  schedule (200000 задач на указанное число раннеров), reattach (20000 пар переходов
  между двумя раннерами) и короткие запуски (раннеры/задачи).
- На CPU 3 выполнялись остальные 14 сценариев с одним потоком. Для вложенного
  роутера указана глубина, для отмены чтения канала — число ожидающих.

| Сценарий | Ед. | 3b2d36b | Итог | Δ |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 417.64 [402.59–643.32] | 425.13 [412.65–480.08] | +1.79% |
| `bm_cutex_race_isolate` | ms | 203.22 [199.42–209.19] | 205.86 [199.15–210.27] | +1.30% |
| `bm_multi_runner_cutex` | ms | 1.8902 [1.7605–1.9903] | 1.8765 [1.8133–1.9743] | -0.72% |
| `bm_schedule_throughput/1` | ms | 9.1773 [8.936–9.481] | 9.5126 [9.3924–9.6522] | +3.65% |
| `bm_schedule_throughput/2` | ms | 10.549 [10.331–10.803] | 10.593 [10.462–10.889] | +0.41% |
| `bm_schedule_throughput/4` | ms | 11.883 [11.273–11.998] | 11.933 [11.501–12.06] | +0.42% |
| `bm_schedule_throughput/8` | ms | 12.648 [12.414–12.836] | 12.81 [12.553–13.33] | +1.28% |
| `bm_schedule_throughput/16` | ms | 17.474 [16.796–18.055] | 17.47 [17.023–19.255] | -0.02% |
| `bm_schedule_throughput/64` | ms | 22.861 [22.003–25.924] | 21.999 [21.653–22.572] | -3.77% |
| `bm_reattach_migration` | ms | 7.3079 [5.0478–8.8919] | 5.6361 [5.3248–6.2124] | -22.88% |
| `bm_repeated_short_run/2/10` | us | 0.91411 [0.89245–0.95239] | 0.92751 [0.91228–0.94989] | +1.47% |
| `bm_repeated_short_run/8/100` | us | 13.41 [12.825–15.944] | 13.652 [12.943–14.316] | +1.81% |
| `bm_repeated_short_run/16/100` | us | 19.926 [19.395–20.467] | 20.492 [19.936–21.279] | +2.84% |
| `bm_spawn_cancel` | ms | 0.0048523 [0.0047347–0.0049338] | 0.0047227 [0.0046934–0.0049366] | -2.67% |
| `bm_channel_push_pull` | ms | 3.1129 [3.041–3.1599] | 3.1605 [3.1182–3.3013] | +1.53% |
| `bm_spawn_join` | ms | 1.6318 [1.5878–1.6593] | 1.6727 [1.6606–1.7457] | +2.50% |
| `bm_nested_router/0` | ns | 22.502 [22.041–23.117] | 24.727 [24.28–25.105] | +9.89% |
| `bm_nested_router/3` | ns | 137.86 [135.92–138.68] | 97.327 [94.23–98.229] | -29.40% |
| `bm_nested_router/16` | ns | 663.01 [656.47–695.69] | 428.36 [419.88–432.56] | -35.39% |
| `bm_compose_and` | ms | 0.92651 [0.91858–1.0274] | 0.82018 [0.81282–0.83506] | -11.48% |
| `bm_compose_or` | ms | 0.92428 [0.92009–0.93831] | 0.87834 [0.87353–0.88562] | -4.97% |
| `bm_channel_pending_push` | ms | 0.84636 [0.84343–0.85227] | 0.87327 [0.85302–0.93208] | +3.18% |
| `bm_automaton_ping` | ms | 4.4903 [4.45–4.52] | 4.6308 [4.5871–4.8885] | +3.13% |
| `bm_compose_variadic` | ms | 1.7498 [1.7202–1.771] | 1.3985 [1.3956–1.4011] | -20.08% |
| `bm_channel_cancel_storm/1` | ns | 135.19 [133.93–137.28] | 128.52 [127.38–129.12] | -4.94% |
| `bm_channel_cancel_storm/16` | ns | 1405.5 [1391.4–1412.7] | 1183.7 [1179.8–1202.6] | -15.78% |
| `bm_channel_cancel_storm/128` | ns | 11233 [11162–11563] | 11512 [11268–11681] | +2.49% |

### Повторная серия

В первой группе дополнительно измерены schedule и reattach на CPU 0–11,
во второй — все 14 однопоточных сценариев на CPU 3. Последняя строка показывает отдельный
прогон миграции с ограничением на два физических ядра (CPU 2 и 3).
Порядок — итог, база, база, итог. У каждой сборки десять значений
с `--benchmark_min_time=0.15s --benchmark_repetitions=5`.
Эти наблюдения не объединялись с основной серией.

| Сценарий | Ед. | 3b2d36b | Итог | Δ |
|---|---|---:|---:|---:|
| `bm_schedule_throughput/1` | ms | 9.2434 [9.0644–9.4181] | 9.3073 [9.1855–9.4912] | +0.69% |
| `bm_schedule_throughput/2` | ms | 10.586 [10.463–10.803] | 10.507 [10.475–10.636] | -0.74% |
| `bm_schedule_throughput/4` | ms | 11.681 [11.34–12.055] | 11.72 [11.439–12.691] | +0.33% |
| `bm_schedule_throughput/8` | ms | 12.571 [12.405–12.72] | 12.716 [12.501–13.112] | +1.15% |
| `bm_schedule_throughput/16` | ms | 16.903 [16.704–17.918] | 17.585 [15.867–18.267] | +4.04% |
| `bm_schedule_throughput/64` | ms | 22.562 [22.099–23.827] | 22.137 [21.681–23.231] | -1.88% |
| `bm_reattach_migration` | ms | 5.9123 [5.2739–6.4948] | 5.6429 [5.268–6.2876] | -4.56% |
| `bm_spawn_cancel` | ms | 0.0048348 [0.0047271–0.0055751] | 0.0048432 [0.0048138–0.0051592] | +0.17% |
| `bm_channel_push_pull` | ms | 3.1144 [3.0958–3.2584] | 3.0588 [3.0136–3.1159] | -1.79% |
| `bm_spawn_join` | ms | 1.6407 [1.6287–1.7021] | 1.6944 [1.6762–1.719] | +3.27% |
| `bm_nested_router/0` | ns | 23.162 [22.58–23.543] | 24.568 [24.113–25.28] | +6.07% |
| `bm_nested_router/3` | ns | 141.24 [137.75–153.02] | 91.679 [89.783–93.741] | -35.09% |
| `bm_nested_router/16` | ns | 678.68 [656.51–694.19] | 407.65 [389.5–420.06] | -39.93% |
| `bm_compose_and` | ms | 0.91185 [0.90097–0.94524] | 0.82822 [0.8194–0.84519] | -9.17% |
| `bm_compose_or` | ms | 0.91556 [0.90748–0.9728] | 0.87704 [0.86319–0.88959] | -4.21% |
| `bm_channel_pending_push` | ms | 0.84055 [0.83149–0.86493] | 0.85836 [0.85002–0.85961] | +2.12% |
| `bm_automaton_ping` | ms | 4.4967 [4.4412–4.5272] | 4.6115 [4.603–4.6366] | +2.55% |
| `bm_compose_variadic` | ms | 1.7008 [1.6747–1.794] | 1.4229 [1.4109–1.5016] | -16.34% |
| `bm_channel_cancel_storm/1` | ns | 134.93 [132.91–135.86] | 128.76 [126.43–129.66] | -4.57% |
| `bm_channel_cancel_storm/16` | ns | 1429.2 [1393.5–1455.6] | 1191.5 [1173.6–1269.8] | -16.63% |
| `bm_channel_cancel_storm/128` | ns | 11298 [11167–11485] | 11374 [11283–12559] | +0.67% |
| `bm_reattach_migration` | ms | 7.8018 [6.073–9.0664] | 7.7676 [6.6781–9.6873] | -0.44% |

### Откуда взялись лишние байты

Размеры исполняемого файла `ace_benchmarks` и его секций в байтах получены
через `stat -c %s` и `size -A`. Набор сценариев и флаги сборки одинаковы,
дополнительная обработка исполняемых файлов не применялась.

| Вариант | Файл | `.text` | `.eh_frame` | `.gcc_except_table` |
|---|---:|---:|---:|---:|
| До изменения backup, `ae46ad8` | 879696 | 449619 | 47172 | 13855 |
| После изменения backup, `3b2d36b` | 989976 | 559086 | 48076 | 15424 |
| Без принудительного встраивания только `~async` | 899752 | 470255 | 46884 | 14660 |
| Без принудительного встраивания только `schedule` | 965872 | 534180 | 47924 | 14344 |
| Без обоих указаний | 867864 | 439759 | 46620 | 13668 |
| Итог с изменениями арены и перемещения дескриптора | 867552 | 439919 | 46692 | 13728 |

Из 110280 дополнительных байт на секцию машинного кода пришлось 109467.
Деструктор с отменой и освобождением фрейма и функция публикации задач
принудительно встраивались во множество вызывающих функций. Снятие каждого
указания по отдельности уменьшило файл на 90224 и 24104 байта. Эти эффекты
не складываются, поскольку компилятор заново принимает решения о встраивании.
Обе функции остались inline по правилам C++. Состав `promise` не менялся.

В пробной сборке с изменением только двух указаний выросло время коротких
цепочек корутин. В итоговой версии повторное использование локального блока
отделено от получения нового блока и регистрации ссылки на владельца. Проверка
лимита выполняется до обращения к кэшу. Вычисление интервала проверки канала
вынесено из пути с нулевым лимитом.
При смене нагрузки кэш мог постоянно хранить 16 блоков старого размера.
После заполнения стека арена возвращала в PMR каждый следующий вытесненный
блок. В регрессионном тесте из 17 блоков новой цепочки повторно использовался
только один. Теперь арена вытесняет самый старый блок за O(1), а выдаёт
последний сохранённый. Ёмкость и предельный размер блоков остались прежними.
Для индекса начала кольца добавлено одно поле `std::size_t` в арену потока.
Конструктор перемещения `async_handle` передаёт ссылку через обмен с пустым
дескриптором без увеличения и немедленного уменьшения счётчика.

Итоговый файл меньше на 122424 байта
(12,37%) относительно `3b2d36b` и на 12144 байта (1,38%) относительно
`ae46ad8`. Размер отдельных пользовательских приложений не измерялся.

### Вложенный роутер в отдельном процессе

Дополнительно запущены только три глубины `bm_nested_router` на CPU 3
в порядке база, итог, итог, база с пятью повторами по 0,1 с. Каждая
сборка начинает с пустой арены. В общей группе до роутера уже выполнялись
`spawn_cancel`, `channel_push_pull` и `spawn_join`. Поэтому разница в общей
группе учитывает также смену размеров запрашиваемых блоков.

| Сценарий | Ед. | 3b2d36b | Итог | Δ |
|---|---|---:|---:|---:|
| `bm_nested_router/0` | ns | 21.834 [21.625–23.441] | 23.721 [23.234–24.614] | +8.64% |
| `bm_nested_router/3` | ns | 86.767 [85.677–87.938] | 90.472 [88.93–92.001] | +4.27% |
| `bm_nested_router/16` | ns | 394.29 [385.01–412.07] | 408.6 [401.21–441.32] | +3.63% |

### Как читать результаты

Для `schedule` на четырёх раннерах медиана времени выросла на 0,42% и
0,33%, на восьми — на 1,28% и 1,15%. Диапазоны времени в каждой паре
перекрываются. На 16 раннерах в основной серии разница составила −0,02%,
в повторной +4,04%. У миграции большой разброс, поэтому по этим замерам нельзя
обещать конкретный процент выигрыша. У `cutex.capture` и `cutex.isolate`
в основной серии получены +1,79% и +1,30%.

В общей группе на глубинах 3 и 16 время уменьшилось на 29–40%. В отдельном
процессе на тех же глубинах оно увеличилось на 4,27% и 3,63%. Выигрыш
при смене нагрузки связан с вытеснением старых блоков. На глубине 0
дополнительные 1,4–2,2 нс наблюдаются во всех сериях. В обеих общих
сериях также выросло время `spawn_join` (2,50–3,27%), `automaton_ping`
(2,55–3,13%) и `channel_pending_push` (2,12–3,18%). Для отмены 16
ожидающих время сократилось на 15,78–16,63%, для 128 выросло на 0,67–2,49%.
Таким образом, уменьшение файла достигнуто с измеримыми потерями в части
коротких операций.

### Проверка локального кэша с лимитом

В отдельной программе на Google Benchmark с теми же флагами сборки
один поток удерживал выделение в 112 байт, чтобы занятость оставалась
ненулевой. В каждой итерации он выделял ещё 112 байт, передавал указатель
в `benchmark::DoNotOptimize` и возвращал блок в ту же арену. Число
раннеров в конфигурации равно одному. На CPU 3 выполнена серия база,
итог, итог, база с пятью повторами по 0,1 с. Показаны медиана и диапазон
real time в наносекундах за пару операций.

| Лимит в байтах | 3b2d36b | Итог | Δ |
|---:|---:|---:|---:|
| 0 | 2,831 [2,799–2,889] | 2,638 [2,611–2,682] | −6,82% |
| 512 | 6,965 [6,958–7,057] | 7,013 [6,984–7,093] | +0,69% |
| 1048576 | 6,964 [6,959–7,026] | 7,042 [6,990–7,117] | +1,12% |

В обоих режимах с лимитом диапазоны пересекаются. Этот замер проверяет
повторное использование локального блока. Он не измеряет конкуренцию
при возврате памяти из других потоков.

## Стоимость завершения async на чистой арене

Сравнивались три исполняемых файла одного набора сценариев Google
Benchmark 1.8.4. Сборка GCC 16.2.1, C++23, `-O3 -DNDEBUG`, Ryzen 5 7500F.
Размеры получены через `stat -c %s` и `size -A`, без strip или смены флагов.

| Версия | Исполняемый файл, байт | .text, байт |
|---|---:|---:|
| До уменьшения размера, `3b2d36b` | 989976 | 559086 |
| Перед оптимизацией, `2fe94af` | 867552 | 439919 |
| Итог | 867304 | 439109 |

В `spawn_join_tasks` на каждой итерации оставались два вызова деструктора
уже перемещённых задач. В `nested_wait` отдельный вызов требовался на каждом
уровне. Теперь деструктор встраивает проверку дескриптора, а непустой
владелец выполняет очистку через общую функцию. Чтобы не дублировать
машинный код, диагностике пустого ожидания и двум проходам форматирования
`buffer::emplace` оставлено по одному телу на соответствующую операцию
или специализацию. Вариант только с разделением деструктора занимал
884016 байт.

Выделение `runner::signal_activity()` в отдельную функцию сохранило
порядок атомарных операций и проверок ожидающих. В промежуточной сборке
без этого изменения GCC встроил уведомление в путь миграции. Тогда
`reattach_migration` занимал на 18,28% и 24,57% больше времени в двух
сериях. В итоговой сборке `.text` уменьшилась ещё на 784 байта. Влияние
расположения машинного кода зависит от компилятора и конкретной сборки.

Для изолированной проверки каждый процесс на CPU 3 запускал только
`^bm_nested_router/(0|3|16)$` или только `^bm_spawn_join$` (20000 задач).
Первая серия по 0,1 с шла в порядке 3b2d36b, 2fe94af, итог и обратно,
вторая по 0,15 с — итог, 2fe94af, 3b2d36b и обратно. По пять повторов
за процесс. Указана медиана real time по десяти наблюдениям со стороны
каждой сборки и диапазон. Отрицательная разница означает меньшее время.

| Серия | Сценарий | Ед. | 3b2d36b | 2fe94af | Итог | Δ к 2fe94af | Δ к 3b2d36b |
|---|---|---|---:|---:|---:|---:|---:|
| 1 | `bm_nested_router/0` | ns | 21.785 [21.578–22.64] | 23.399 [22.894–23.751] | 21.347 [21.249–23.009] | -8.77% | -2.01% |
| 1 | `bm_nested_router/3` | ns | 87.171 [86.768–87.795] | 88.095 [87.406–90.617] | 85.519 [85.281–88.089] | -2.92% | -1.89% |
| 1 | `bm_nested_router/16` | ns | 398.57 [393.61–404.31] | 391.28 [389.12–410.18] | 386.46 [380.78–394.87] | -1.23% | -3.04% |
| 1 | `bm_spawn_join` | ms | 1.6204 [1.6016–1.788] | 1.6484 [1.6257–2.3772] | 1.5875 [1.5758–1.6409] | -3.69% | -2.03% |
| 2 | `bm_nested_router/0` | ns | 21.502 [21.378–21.688] | 22.996 [22.912–23.204] | 21.374 [21.33–21.476] | -7.06% | -0.60% |
| 2 | `bm_nested_router/3` | ns | 86.052 [85.542–86.375] | 87.677 [87.419–88.253] | 85.489 [85.263–85.868] | -2.50% | -0.65% |
| 2 | `bm_nested_router/16` | ns | 389.72 [384.63–396.45] | 388.56 [386.56–398.32] | 396.44 [384.64–408.22] | +2.03% | +1.72% |
| 2 | `bm_spawn_join` | ms | 1.6257 [1.6089–1.6384] | 1.6375 [1.6261–1.6462] | 1.5939 [1.59–1.6072] | -2.66% | -1.95% |

Для глубины 16 направление изменения в сериях различалось. Дополнительно
запущен только `^bm_nested_router/16$` на CPU 3 во всех шести перестановках
трёх версий. Каждый процесс стартовал с чистой ареной и выполнял пять
повторов по 0,15 с. Медианы по 30 наблюдениям составили 389,277 нс
для 3b2d36b, 390,388 нс для 2fe94af и 385,380 нс для итога (−1,28%
к 2fe94af). По медианам отдельных процессов итог опередил 2fe94af в
пяти из шести перестановок. Диапазоны пересекаются. Изменение на
глубине 16 меньше разброса внутри серий.

Полный прогон на CPU 0–11 с `--benchmark_min_time=0.005s` завершил
111 сценариев без ошибок и пропусков. Для сравнения ниже — по десять
наблюдений на каждую сборку в порядке база, итог, итог, база по 0,1 с.
Многопоточная группа выполнялась на CPU 0–11, однопоточная на CPU 3. В группе роутеру предшествовали другие нагрузки.
Отдельный контроль в обратном порядке по 0,12 с выполнен для части строк.

| Сценарий | Ед. | 2fe94af | Итог | Δ | Δ в контроле |
|---|---|---:|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 404.87 [397.93–412.55] | 395.01 [389.26–405.35] | -2.44% | — |
| `bm_cutex_race_isolate` | ms | 204.74 [201.9–208.52] | 198.86 [192.38–205.93] | -2.87% | — |
| `bm_multi_runner_cutex` | ms | 1.8819 [1.81–2.2203] | 1.9296 [1.8114–1.9962] | +2.53% | -1.57% |
| `bm_schedule_throughput/1` | ms | 9.1902 [9.117–9.2706] | 9.213 [9.1589–9.333] | +0.25% | -0.07% |
| `bm_schedule_throughput/2` | ms | 10.332 [10.25–10.421] | 10.237 [10.139–10.775] | -0.92% | — |
| `bm_schedule_throughput/4` | ms | 11.729 [11.61–11.881] | 11.657 [11.46–11.81] | -0.61% | -0.55% |
| `bm_schedule_throughput/8` | ms | 12.165 [12.036–12.328] | 12.175 [12.099–12.3] | +0.08% | +0.11% |
| `bm_schedule_throughput/16` | ms | 15.308 [15.087–15.843] | 15.657 [15.1–16.164] | +2.28% | +1.57% |
| `bm_schedule_throughput/64` | ms | 20.08 [19.609–20.521] | 20.282 [19.69–21.546] | +1.01% | +1.27% |
| `bm_reattach_migration` | ms | 5.8166 [5.3989–6.5329] | 5.2062 [5.015–6.5311] | -10.49% | -7.45% |
| `bm_repeated_short_run/2/10` | us | 0.90484 [0.89754–0.93457] | 0.88826 [0.87777–0.92563] | -1.83% | — |
| `bm_repeated_short_run/8/100` | us | 13.115 [12.256–14.055] | 12.788 [11.374–13.561] | -2.50% | — |
| `bm_repeated_short_run/16/100` | us | 18.769 [18.322–18.957] | 18.988 [18.634–19.311] | +1.16% | -0.36% |
| `bm_spawn_cancel` | ms | 0.0047277 [0.0046666–0.0048794] | 0.0044938 [0.0044788–0.0046386] | -4.95% | — |
| `bm_channel_push_pull` | ms | 3.1782 [3.0959–3.3229] | 3.1378 [3.1233–3.1518] | -1.27% | -0.50% |
| `bm_spawn_join` | ms | 1.6753 [1.6266–1.7318] | 1.6044 [1.5975–1.6128] | -4.24% | — |
| `bm_nested_router/0` | ns | 23.869 [23.718–24.027] | 22.225 [22.177–22.282] | -6.88% | — |
| `bm_nested_router/3` | ns | 88.897 [88.178–94.778] | 86.515 [86.154–86.657] | -2.68% | — |
| `bm_nested_router/16` | ns | 390.36 [387.19–395.08] | 384.89 [382.79–388.35] | -1.40% | — |
| `bm_compose_and` | ms | 0.81282 [0.81109–0.81578] | 0.79009 [0.77677–0.81495] | -2.80% | — |
| `bm_compose_or` | ms | 0.81207 [0.80285–0.82922] | 0.80344 [0.79802–0.81016] | -1.06% | — |
| `bm_channel_pending_push` | ms | 0.84639 [0.83326–0.88549] | 0.86487 [0.84957–0.89227] | +2.18% | +1.09% |
| `bm_automaton_ping` | ms | 4.6116 [4.5845–4.6214] | 4.4424 [4.4142–4.4776] | -3.67% | — |
| `bm_compose_variadic` | ms | 1.4365 [1.4187–1.4407] | 1.3833 [1.3652–1.3996] | -3.71% | — |
| `bm_channel_cancel_storm/1` | ns | 131.93 [129.98–139.56] | 125.65 [124.49–126.83] | -4.76% | -0.95% |
| `bm_channel_cancel_storm/16` | ns | 1185.5 [1183.3–1271.2] | 1186.9 [1176.3–1193.7] | +0.12% | -3.71% |
| `bm_channel_cancel_storm/128` | ns | 11469 [11408–11603] | 10960 [10880–11169] | -4.44% | -4.30% |
| `bm_io_buffer_append` | ms | 13.284 [13.224–13.339] | 13.992 [13.399–14.849] | +5.33% | -1.39% |
| `bm_io_buffer_clone` | ms | 15.995 [15.439–16.579] | 17.755 [17.076–20.082] | +11.00% | +0.79% |

На CPU 2 и 3 отдельный контроль миграции по 0,15 с в обратном порядке
дал 6,8949 мс для 2fe94af и 6,2603 мс для итога (−9,20%). Разброс
велик. Для двух операций с буфером в столбце контроля указана серия
вместе с каналами. Отдельная серия в обратном порядке только для
форматирования дала −3,50% для append и −0,19% для clone. Оба сценария
форматируют по восемь частей на сообщение, поэтому время clone включает
подготовку исходного буфера.

Для форматирования буфера и очереди канала дополнительно выполнены восемь
процессов на CPU 3 в порядке A B B A B A A B. A — 2fe94af, B — итог.
По пять повторов по 0,16 с, по 20 наблюдений на сборку.

| Сценарий | Ед. | 2fe94af | Итог | Δ |
|---|---|---:|---:|---:|
| `bm_io_buffer_append` | ms | 13.497 [13.252–14.68] | 13.169 [13.11–13.472] | -2.43% |
| `bm_io_buffer_clone` | ms | 15.849 [15.472–16.587] | 16.362 [16.035–16.551] | +3.24% |
| `bm_channel_pending_push` | ms | 0.84596 [0.83802–0.86625] | 0.86448 [0.85092–0.88629] | +2.19% |

### Сопоставление с master

В `origin/master` (`af93f48`) нет сценария `bm_nested_router`. Поэтому
дополнительно собран отдельный исполняемый файл только с функциями
`spawn_join_child`, `spawn_join_tasks`, `bm_spawn_join`, `nested_wait`,
`bm_nested_router` и типом `routing_wait` из текущего `benchmarks/benchmarks.cpp`.
Один и тот же исходник и зависимости собраны поочерёдно с заголовками
`master` и `brainstorm`. Изолированные процессы на CPU 3 запускали отдельно
все три глубины и отдельно цикл spawn/join. Порядок — master, итог,
итог, master. По пять повторов по 0,12 с. Эти времена сравнимы только
между собой. Размер отдельного бинарника двух сценариев — 309496 байт
с заголовками master и 341984 байта с заголовками brainstorm. Это сравнение
учитывает все изменения ветки. Размер штатной сборки до и после правки
приведён в первой таблице.

| Сценарий | Ед. | master | Итог | Δ |
|---|---|---:|---:|---:|
| `bm_nested_router/0` | ns | 42.553 [42.052–44.119] | 20.796 [20.58–21.068] | -51.13% |
| `bm_nested_router/3` | ns | 173.04 [170.91–174.12] | 85.058 [82.703–87.672] | -50.84% |
| `bm_nested_router/16` | ns | 813.3 [803.51–815.99] | 389.61 [385.24–392.96] | -52.09% |
| `bm_spawn_join` | ms | 4.5032 [4.4204–4.5437] | 1.5559 [1.5516–1.65] | -65.45% |

## Стоимость подготовки буфера, публикации в канал и возврата памяти

База A — `d2216f0`, B — `7ccd0fc` с отделённым счётчиком удержаний арены,
буфером для коротких строк и общей фабрикой завершённых отправок. Исходные
111 конфигураций и параметры компиляции сохранены. GCC 16.2.1, C++23, -O3,
NDEBUG, Google Benchmark 1.8.4, Linux 7.3.8, Ryzen 5 7500F, шесть ядер,
12 логических CPU, governor performance. На 16 и 64 раннерах потоки конкурируют
за процессор. Сравнивается `real_time` итерации из JSON. В таблицах указаны
медианы и [min–max], отрицательная дельта означает меньшее время.

Размер `ace_benchmarks` уменьшился с 867304 до 861472 байт (−5832).
Секция `.text` по `size -A` уменьшилась с 439109 до 438197 байт (−912).
В release на этой машине `sizeof(arena)` вырос с 896 до 960 байт на поток,
заголовок блока сохранил размер 16 байт. Пары и диагностические тесты собраны
отдельными программами. Суммарный размер всех исполняемых файлов с новыми
тестами и размеры произвольных пользовательских приложений здесь не сравниваются.

### Основной замер

Каждый набор запущен в отдельных процессах A, B, B, A с параметрами
`--benchmark_min_time=0.1s --benchmark_repetitions=5 --benchmark_out_format=json`
и отдельным `--benchmark_out` для каждого запуска. Десять наблюдений на
версию. Первая группа на CPU 0–11, вторая на CPU 3.

```bash
taskset -c 0-11 ./ace_benchmarks --benchmark_filter='^bm_(schedule_throughput/(1|4|8|16|64)|reattach_migration|cutex_race_capture|cutex_race_isolate)$' --benchmark_min_time=0.1s --benchmark_repetitions=5 --benchmark_out=multi.json
taskset -c 3 ./ace_benchmarks --benchmark_filter='^bm_(io_buffer_(append|clone)|channel_(pending_push|push_pull)|spawn_join|nested_router/(0|3|16))$' --benchmark_min_time=0.1s --benchmark_repetitions=5 --benchmark_out=local.json
```

| Сценарий | Ед. | d2216f0 | Итог | Δ времени |
|---|---|---:|---:|---:|
| `bm_cutex_race_capture` | ms | 410.22 [402.21–478.59] | 389.32 [378.61–396.79] | -5.09% |
| `bm_cutex_race_isolate` | ms | 203.68 [197.67–211.98] | 202.74 [197.41–213.19] | -0.46% |
| `bm_schedule_throughput/1` | ms | 9.2594 [9.1646–9.3704] | 9.2128 [9.1731–9.3321] | -0.50% |
| `bm_schedule_throughput/4` | ms | 11.662 [11.52–11.943] | 10.83 [10.692–10.946] | -7.14% |
| `bm_schedule_throughput/8` | ms | 12.486 [12.325–12.89] | 11.23 [11.037–11.316] | -10.06% |
| `bm_schedule_throughput/16` | ms | 16.564 [15.896–17.418] | 14.138 [13.544–15.114] | -14.64% |
| `bm_schedule_throughput/64` | ms | 21.35 [20.736–21.874] | 18.023 [17.1–18.649] | -15.58% |
| `bm_reattach_migration` | ms | 5.0487 [4.8926–5.4875] | 5.9028 [5.5036–6.291] | +16.92% |
| `bm_channel_push_pull` | ms | 3.1215 [3.0634–3.1898] | 3.1793 [3.0883–3.2575] | +1.85% |
| `bm_spawn_join` | ms | 1.5805 [1.57–1.7323] | 1.6308 [1.5782–1.6669] | +3.18% |
| `bm_nested_router/0` | ns | 22.282 [22.25–22.396] | 22.046 [21.974–22.434] | -1.06% |
| `bm_nested_router/3` | ns | 86.807 [86.633–87.264] | 87.053 [86.186–90.303] | +0.28% |
| `bm_nested_router/16` | ns | 388.32 [384.04–422.01] | 398.22 [393.4–401.58] | +2.55% |
| `bm_io_buffer_append` | ms | 13.239 [13.168–13.377] | 8.2498 [8.0683–8.4585] | -37.69% |
| `bm_io_buffer_clone` | ms | 16.509 [16.318–17.379] | 11.235 [11.109–11.859] | -31.94% |
| `bm_channel_pending_push` | ms | 0.87114 [0.84918–0.88995] | 0.845 [0.84102–0.85122] | -3.00% |

### Контроль со сменой порядка

B, A, A, B, по пять повторов с минимумом 0,12 с. Сначала
`schedule_throughput/16,64` с миграцией, отдельно буфер с каналом.
Последние пять строк измерены ещё одной группой на CPU 3.

| Сценарий | Ед. | d2216f0 | Итог | Δ времени |
|---|---|---:|---:|---:|
| `bm_schedule_throughput/16` | ms | 16.1 [15.589–17.486] | 13.901 [13.487–14.401] | -13.66% |
| `bm_schedule_throughput/64` | ms | 21.167 [20.263–21.563] | 18.446 [17.018–19.425] | -12.85% |
| `bm_reattach_migration` | ms | 5.2919 [4.8578–5.6434] | 6.0586 [5.493–6.253] | +14.49% |
| `bm_io_buffer_clone` | ms | 16.282 [16.033–16.428] | 10.987 [10.95–11.107] | -32.52% |
| `bm_channel_pending_push` | ms | 0.86335 [0.84716–0.91909] | 0.83908 [0.83019–0.8583] | -2.81% |
| `bm_channel_push_pull` | ms | 3.1754 [3.1155–3.296] | 3.1903 [3.135–3.4049] | +0.47% |
| `bm_spawn_join` | ms | 1.5792 [1.5686–1.5868] | 1.6006 [1.5827–1.7526] | +1.35% |
| `bm_nested_router/0` | ns | 22.186 [22.098–22.525] | 22.687 [21.999–23.511] | +2.26% |
| `bm_nested_router/3` | ns | 87.602 [86.587–87.896] | 86.727 [86.275–87.476] | -1.00% |
| `bm_nested_router/16` | ns | 395.02 [389.91–399.84] | 383.13 [381.95–390.95] | -3.01% |

Отдельно в процессах ABBA BAAB с пятью повторами в каждом измерены
только отправка с чтением (CPU 3, 0,12 с) и только миграция (CPU 0–11,
0,15 с). По 20 наблюдений на версию.

| Сценарий | Ед. | d2216f0 | Итог | Δ времени |
|---|---|---:|---:|---:|
| `bm_channel_pending_push` | ms | 0.8703 [0.84481–0.91011] | 0.86735 [0.83185–0.92065] | -0.34% |
| `bm_reattach_migration` | ms | 5.2814 [4.8275–6.1632] | 5.7483 [5.2971–6.7492] | +8.84% |

### Почему изменилось время

- `bm_io_buffer_clone` создаёт и уничтожает 20000 буферов по восемь
  форматируемых частей вместе с их копиями. Подсчёт длины раньше заново
  вызывал форматтер. До 128 байт включительно теперь достаточно одного
  прохода с временной памятью на стеке. Более длинные сообщения сохраняют
  второй проход. Реализация `clone()` прежняя. Ускорение всего сценария
  не распространяется на копирование заранее собранной цепочки.
- В `bm_channel_pending_push` очередь не ограничена. Здесь оплачиваются
  20000 готовых операций, рост очереди и чтение. Вынесение создания готовой
  операции из шаблона канала убирает дублирование кода, сохраняя независимые
  кадры. Аллокация по-прежнему предшествует публикации. В смешанных сериях
  время уменьшилось примерно на 3%, в отдельной серии эффект близок к нулю.
  Начальная разница с `2fe94af` сменила знак при повторе ещё до правок
  (−0,65% вместо +2,19%). Точной причины исторического отклонения установить
  не удалось. Для ожидания свободного места используйте `bm_bounded_channel`.
- `bm_schedule_throughput` включает постановку и исполнение 200000 задач,
  освобождение кадров и обработку возвратов прошлой партии. Потоки постоянно
  меняли счётчик удержаний в линии кэша с полями выбора канала возврата.
  В экспериментальной паре с одним отличием в выравнивании этого счётчика
  медианы уменьшились с 17,133 до 14,466 мс на 16 и с 22,027 до 18,441 мс
  на 64 раннерах (по шесть наблюдений, 0,07 с). Порядок атомарных операций
  сохранён. При отключённом лимите расчёт предела арены пропускается сразу.
- У `reattach_migration` есть побочная просадка. Она меньше в отдельной
  серии, но сохраняется. Плотная упаковка локальных счётчиков и вынесение
  дренирования возвратов из горячего пути не дали устойчивого исправления.
  Причина не доказана. У `spawn_join` также наблюдался небольшой рост.
  Изменения знака у вложенного роутера зависят от серии.

Для связи с предыдущим отчётом контроль B относительно `2fe94af` (BAAB,
0,09 с, пять повторений) дал −31,50% для clone, +1,53% для pending_push,
−11,77% и −12,35% для schedule на 16 и 64 раннерах. Исходный рост на
64 раннерах также не воспроизвёлся однозначно при повторении старой пары
`2fe94af` → `d2216f0` (−0,30%).

### Разделение этапов

Один и тот же `probes.cpp` собран с обоими наборами заголовков. ABBA, пять
повторов, 0,1 с. `clone_prepared` копирует и уничтожает одну цепочку из
восьми частей. `pending_send` отправляет 20000 значений и исключает чтение
из измеряемого времени. `schedule_submit` ставит 200000 задач, включая
возврат памяти от предыдущей партии, с выполнением задач за пределами
таймера. После каждой партии проверяются все результаты.

| Сценарий | Ед. | d2216f0 | Итог | Δ времени |
|---|---|---:|---:|---:|
| `bm_clone_prepared` | ns | 145.86 [145.41–146.93] | 151.01 [148.93–161.62] | +3.53% |
| `bm_pending_send` | ns | 2.9602e+05 [2.9516e+05–2.9696e+05] | 3.0093e+05 [2.9996e+05–3.0255e+05] | +1.66% |
| `bm_schedule_submit/16` | ns | 1.1909e+07 [1.1471e+07–1.23e+07] | 1.1815e+07 [1.1378e+07–1.2441e+07] | -0.79% |
| `bm_schedule_submit/64` | ns | 1.5183e+07 [1.4768e+07–1.544e+07] | 1.4381e+07 [1.348e+07–1.4953e+07] | -5.29% |

Контроль ABBA BAAB по пять повторов с минимумом 0,15 с на CPU 3
подтвердил небольшой рост стоимости двух изолированных операций.

| Сценарий | Ед. | d2216f0 | Итог | Δ времени |
|---|---|---:|---:|---:|
| `bm_clone_prepared` | ns | 146.99 [145.73–156.9] | 149.85 [149–158.41] | +1.94% |
| `bm_pending_send` | ns | 2.9643e+05 [2.9586e+05–3.0633e+05] | 3.0303e+05 [3.0056e+05–3.0556e+05] | +2.23% |

Все 111 исходных конфигураций, 7 диагностических и 20 парных ACE прошли
проверочный запуск. Сравнение с 20 конфигурациями Boost.Asio и повтор трёх
I/O-сценариев при одинаковом бэкенде приведены в
[отдельном отчёте](../benchmarks/README.md).

## Передача задач и точные сроки внутри слота

### Условия и воспроизведение

Сравниваются заголовки A из `a59022f` и B из `708af45`. В серии
`previous` A — более ранняя версия `d2216f0`. В серии `asio` A — новый
ACE, B — Boost.Asio 1.38.2 из Boost 1.92. Для `warm` и `late` один
исходник новых проб собран с обоими наборами заголовков ACE. Для
`pair_timer` исходники парных сценариев и размер партии неизменны.

Ryzen 5 7500F, шесть ядер и 12 логических CPU, Linux 7.3.8, governor
performance, GCC 16.2.1, C++23, -O3, NDEBUG, Google Benchmark 1.8.4.
Время — медиана и [min–max] по полным наблюдениям `real_time` из JSON,
без агрегатов. Отрицательная дельта означает меньшее время B.
Основной порядок ABBA, пять повторов на процесс и минимум 0,1 с. Маска
0–11 для миграций, групп `controls` и `timers`. Один CPU 3 для серий
`late`, `timer`, `asio`, `single`. Исключения приведены ниже.

- `migration` — ABBA BAAB с минимумом 0,15 с, по 20 наблюдений на сборку.
- `previous` — BAAB с минимумом 0,12 с. `pinned` — ABBA на CPU 2,3.
- `asio` — BAAB с минимумом 0,15 с. Партия из 128 ожиданий по 1 мс.
- `timers` — ABBA с минимумом 0,02 с, два повтора на процесс.

Примеры команд для одного процесса. Для каждого запуска используйте
отдельный выходной файл. Одинаковые настройки и привязка CPU нужны
на обеих сторонах сравнения.

```bash
taskset -c 0-11 ./ace_benchmarks --benchmark_filter='^bm_reattach_migration$' --benchmark_min_time=0.15s --benchmark_repetitions=5 --benchmark_out=hops.json
taskset -c 0-11 ./ace_probes --benchmark_filter='^bm_reattach_hops/real_time$' --benchmark_min_time=0.1s --benchmark_repetitions=5 --benchmark_out=warm.json
taskset -c 3 ./ace_probes --benchmark_filter='^bm_timer_lateness/(1|128)/real_time$' --benchmark_min_time=0.1s --benchmark_repetitions=5 --benchmark_out=late.json
taskset -c 3 ./ace_pairs --benchmark_filter='^bm_pair_timer/real_time$' --benchmark_min_time=0.1s --benchmark_repetitions=5 --benchmark_out=timers.json
```

### Основные результаты

| Серия | Сценарий | Ед. | A | B | Δ B/A |
|---|---|---|---:|---:|---:|
| migration | `reattach_migration` | ms | 5.8216 [5.4429–6.1092] | 4.8892 [4.7610–4.9829] | -16.01% |
| previous | `reattach_migration` | ms | 5.5830 [5.3017–5.9648] | 5.0464 [4.8055–5.1815] | -9.61% |
| pinned | `reattach_migration` | ms | 7.1735 [5.7851–8.7737] | 7.2117 [5.3949–8.8017] | +0.53% |
| warm | `reattach_hops` | ms | 10.3061 [8.8337–11.4550] | 7.3348 [6.8549–7.9483] | -28.83% |
| late | `timer_lateness/1` | ms | 3.0645 [2.9959–3.1661] | 1.0346 [1.0292–1.0434] | -66.24% |
| late | `timer_lateness/128` | ms | 3.0510 [3.0197–3.0958] | 1.0613 [1.0606–1.0661] | -65.22% |
| timer | `pair_timer` | ms | 3.0808 [3.0250–3.2125] | 1.0578 [1.0547–1.0650] | -65.67% |
| asio | `pair_timer` | ms | 1.0557 [1.0547–1.0629] | 1.0465 [1.0367–1.0934] | -0.87% |

### Что меняет стоимость миграции

Между `d2216f0` и `a59022f` исполняемый код миграции не менялся.
Выделить одну причину исторической разницы в машинном коде не удалось.
Обнаружен механизм, чувствительный к моменту пробуждения. Отправитель
резервирует нагрузку назначения до публикации узла в MPSC. Получатель
может увидеть работу и прочитать ещё пустую очередь. Ранее он сразу
вызывал `yield()`. В пробных сборках перестановка уведомлений и их
перенос за публикацию не дали устойчивого выигрыша. Короткий повтор чтения
помог без изменения порядка атомарных операций. После семи быстрых
повторов диспетчер уступает CPU до появления работы. Если раннеров больше,
чем доступных логических CPU, он уступает сразу.

В дополнительных сборках считали пустые проходы и вызовы `yield()` в
цикле диспетчера отдельными счётчиками потока. Каждая версия прошла два
процесса по 20 повторов BM16 с `--benchmark_min_time=1x`, по одной партии
на повтор. Порядок версий — старая, базовая, новая, новая, базовая, старая.
В среднем на 40000 переходов получено следующее число событий.

| Версия | Пустые проходы | Вызовы `yield()` после промаха |
|---|---:|---:|
| `d2216f0` | 2763,0 | 2763,0 |
| `a59022f` | 3004,5 | 3004,5 |
| `708af45` | 11013,6 | 41,7 |

Повторные чтения заменили большую часть уступок процессора. Сами счётчики
влияют на длительность гонки публикации. Они не входят в библиотеку,
числа времени получены из штатных сборок.

`bm_reattach_migration` включает настройку двух раннеров и 20000 пар
переходов. Новый `bm_reattach_hops` предварительно запускает потоки,
проверяет разные адреса раннеров и ID потоков. После прогрева проверяет
назначение каждого из 40000 переходов через `get_runner` и завершение
партии. Стоимость этих дополнительных проверок входит в результат.
Сравнивать следует версии внутри каждого сценария. При закреплении на
CPU 2,3 диапазоны широки и выигрыш не подтверждён.

### Почему 1 мс занимала около 3 мс

Старая регистрация округляла момент начала вверх. При старте в
`k + φ` мс, где 0 < φ < 1, ожидание 1 мс попадало на `k + 2`.
Стрелка сначала обрабатывала старый слот. Слот дедлайна становился
доступен только на `k + 3`. Затем задержка опроса могла достигать
1024 мкс. Стоимость поиска слота не определяет точность пробуждения.

Теперь положительная длительность округляется до миллисекунд, а фаза
регистрации сохраняется. Открытый слот проверяется по точному времени,
каскад использует актуальное положение стрелки. Подготовленные таймеры
возвращаются после согласования логического времени с положением стрелки.
Сон ограничен абсолютным временем следующей проверки. Позднее пробуждение
под нагрузкой по-прежнему возможно.

`bm_timer_lateness` собирает наблюдения от момента перед `co_await` до
возврата в задачу. Из интервала вычитается 1 мс. Пропущенная, повторная
или досрочная доставка делает запуск ошибочным. Ниже показаны медиана
средних опозданий, наибольшее опоздание среди всех наблюдений и медиана
CPU time партии на одном потоке. Число итераций калибруется, поэтому
максимумы относятся только к этим запускам.

| Сценарий | Версия | Среднее опоздание, мкс | Максимум, мкс | CPU на партию, мкс |
|---|---|---:|---:|---:|
| `timer_lateness/1` | a59022f | 2064.09 | 4204.88 | 124.00 |
| `timer_lateness/1` | ACE | 34.33 | 417.78 | 128.93 |
| `timer_lateness/128` | a59022f | 2030.01 | 3116.05 | 140.33 |
| `timer_lateness/128` | ACE | 50.98 | 435.86 | 141.90 |

Сравнение с Asio показывает близкие времена на CPU 3 при пересечении
диапазонов. Время CPU партии ACE слегка выросло. Отдельная серия на
CPU 0–11 вместе со всеми парными сценариями приведена в
[сравнении с Asio](../benchmarks/README.md).

### Контрольные сценарии

| Серия | Сценарий | Ед. | A | B | Δ B/A |
|---|---|---|---:|---:|---:|
| controls | `cutex_race_capture` | ms | 474.9953 [413.0561–496.0058] | 398.0225 [395.3118–444.6223] | -16.20% |
| controls | `cutex_race_isolate` | ms | 233.5047 [218.8075–256.1235] | 211.6069 [201.2489–214.4287] | -9.38% |
| controls | `schedule_throughput/1` | ms | 10.3707 [10.1668–11.5444] | 9.3985 [9.2574–9.7951] | -9.37% |
| controls | `schedule_throughput/4` | ms | 11.8579 [11.6337–14.0567] | 11.1563 [10.8414–11.9686] | -5.92% |
| controls | `schedule_throughput/8` | ms | 13.4218 [11.8050–16.0617] | 11.8224 [11.3414–12.3020] | -11.92% |
| controls | `schedule_throughput/16` | ms | 17.8161 [15.9265–20.0391] | 17.1076 [15.2620–19.0090] | -3.98% |
| controls | `schedule_throughput/64` | ms | 22.3015 [20.4271–30.2751] | 20.0199 [19.5342–20.5956] | -10.23% |
| controls | `reattach_migration` | ms | 6.1922 [5.6363–7.1167] | 4.9707 [4.8491–5.2230] | -19.73% |
| single | `channel_push_pull` | ms | 3.3788 [3.2989–3.9996] | 3.3414 [3.2684–3.7961] | -1.11% |
| single | `spawn_join` | ms | 1.7123 [1.6923–1.7364] | 1.6704 [1.6461–1.7212] | -2.45% |
| single | `nested_router/0` | ns | 22.5475 [22.4327–22.8081] | 22.9739 [22.5232–24.5167] | +1.89% |
| single | `nested_router/3` | ns | 88.5063 [86.7495–91.0430] | 89.5847 [88.1426–94.7196] | +1.22% |
| single | `nested_router/16` | ns | 404.6430 [397.6848–411.6897] | 398.6069 [390.0838–420.2383] | -1.49% |
| single | `io_buffer_append` | ms | 8.2915 [8.1706–8.3855] | 8.4044 [8.1935–8.8813] | +1.36% |
| single | `io_buffer_clone` | ms | 11.4994 [10.9974–12.7232] | 11.3076 [11.0221–12.0053] | -1.67% |
| single | `channel_pending_push` | ms | 0.9322 [0.8772–0.9785] | 0.9060 [0.8854–0.9368] | -2.82% |
| timers | `timer_parallel` | ms | 589.2427 [568.2237–614.1274] | 527.1479 [523.1152–546.8345] | -10.54% |
| timers | `timer_ordering` | ms | 504.2295 [503.7806–504.4584] | 501.0839 [501.0645–502.0790] | -0.62% |
| timers | `expire_absolute` | ms | 20.9890 [20.9699–21.0047] | 19.8579 [19.6805–19.9968] | -5.39% |

`timer_parallel` проверяет 100000 таймеров на четырёх раннерах.
`timer_ordering` включает заданную задержку 501 мс. `expire_absolute`
задаёт сроки относительно кешированного `current_time()`. Это разные
нагрузки. У коротких вложенных вызовов /0 и /3 и у append время немного
выросло при пересекающихся диапазонах. В группе `controls` был значительный
разброс, особенно на 64 раннерах. Эти цифры не изолируют эффект отдельных
изменений.

### Код и память

Размер прежнего `ace_benchmarks` с теми же 111 конфигурациями снизился
с 861472 до 861328 байт. Секция `.text` по `size -A` выросла с 438197
до 438444 байт (+247). `ace_pairs` с теми же 20 конфигурациями уменьшился
с 492288 до 491976 байт. Три новые конфигурации добавлены в отдельный
`ace_probes`. На этом этапе у ACE была 141 конфигурация.

Память на таймер увеличилась. На этой сборке `sizeof(timer_record)`
изменился с 16 до 24 байт, узла с 40 до 48 байт, колеса с 80 до 88 байт.
Дополнительный старший уровень покрывает неполный диапазон старших битов
без заворачивания отдалённых сроков в текущий круг. Стандартное колесо
теперь использует 8 уровней вместо 7 по 256 слотов размером 24 байта.

Итоговый запуск `meson test --benchmark --no-rebuild -C build-bench -j 1`
прошёл по всем четырём целям. В логах проверены число результатов,
отсутствие пропусков и диагностик ошибок. Отдельно повторены 20 пар с
обычным бэкендом Asio и три пары I/O с одинаковым бэкендом io_uring.

## Таймеры на больших партиях и пробуждение раннера

### Почему росло время

До `7b0bb2d` наличие задач во входной очереди не исключало перехода
в режим ожидания сервисов. На одном раннере с часами и длинной очередью
диспетчер делал паузы до 1 024 мкс, хотя в очереди оставалась работа.
Это особенно заметно при отмене. В отдельной диагностической сборке на
262 144 активных ожиданиях прежний диспетчер входил в процедуру ожидания
при непустой входной очереди 2 048 раз за партию. В новой версии
таких входов не было. Счётчик учитывает и уступки CPU, и засыпание.

Вторая причина была в повторных обходах колеса. При добавлении таймера
даже в будущий слот сбрасывались ближайшая проверка и признак порядка
открытого слота. В диагностической сборке на 65 536 запросах по 1 мс
медиана числа посещений записей открытого слота снизилась с 5 686 175
до 137 774 за партию. Число входов в ожидание при непустой очереди
сократилось с 40 до нуля.

В той же проверке у `timer_churn/262144` измерили расстояние между
узлами соседних по порядку регистрации задач. При отдельном запуске
99,991% пар находились в пределах 4 096 байт. После группы с одинаковыми
задержками таких пар было 99,990%, а после перемешанных сроков всего
0,212%. Разница согласуется с влиянием порядка освобождения задач
на повторное выделение памяти. Промахи процессорного кэша напрямую
не измерялись.

Показаны медианы трёх повторов по одной партии на CPU 3 с отдельным
прогревом. Все итоговые замеры времени выполнены без этих счётчиков.

Когда остаются одни часы, раннер прерывает повторные опросы и ждёт на
одном `timerfd` до следующего срока. Внешняя публикация может разбудить
его до срока. Для измерения этого эффекта у `timer_post` отдельно
учитывается время до начала исполнения внешней задачи. Длительность всей
партии мало меняется из-за заданной паузы в 10 мс.

При проверке повторных запусков обнаружилась гонка B109. Теперь перед
возвратом из `run()` диспетчер закрывает доступ рабочим потокам и проверяет
окончание выборки задач. При открытии нового раунда он будит только
раннеры с опубликованной нагрузкой. В серии `short` проверяются все
20 сочетаний числа раннеров и размера партии. В предварительном сравнении
вариант с удержанием допуска во время активного ожидания увеличил
медиану `repeated_short_run/2/1` с 0,24 до 0,44 мкс. В итоговой реализации
допуск снимается до ожидания.

При переносе настройки аллокатора из горячего пути проверены разные
варианты инициализации. В одном из ранних вариантов с `ACE_COLD` на
`reload()` медиана `schedule_submit/1` выросла в двух сериях примерно
на 9,5% и 9,1%. В итоговой версии настройка выполняется внутри конструктора
диспетчера до создания первого узла Nukes. Результаты предварительных
сборок не входят в итоговые таблицы.

### Стоимость передачи задачи между раннерами

После исправления B109 в `a0dbb84` три серии BM16 на CPU 0–11 дали
рост медианы на 4,4–5,6% относительно `39d10b0`. У прогретого теста
передач разница меняла знак. Проверили порядок чтения флага допуска
и нагрузки, размещение полей и уведомления. Одна лишь перестановка
проверок не дала устойчивого выигрыша. В `a023e99` оставили исходный
порядок атомарных операций и разделили поля.

Передача единственной активной задачи меняет счётчик активности
несколько раз за переход. Когда флаг допуска и вектор раннеров лежат в
той же линии кэша, запись в счётчик затрагивает и их копии у других ядер.
Маркер `ACE_CACHE_LINE(1)` сам по себе не задаёт выравнивание. Теперь
`_activity_epoch` выровнен через `alignas(ACE_CACHE_LINE_SIZE)`, а флаг
допуска расположен рядом с вектором раннеров.

В двух поисковых сериях на CPU 0–11 каждый вариант запускался четырьмя
процессами с прямым и обратным порядком. В первой серии каждый процесс
выполнил пять повторов с минимумом 0,13 с, во второй четыре с минимумом
0,11 с. Показаны медианы времени партии в миллисекундах. Сопоставимые
программы для выбранного варианта побайтно совпали с итоговой сборкой.
Независимые замеры итоговой версии приведены ниже.

| Серия | Проверка | N | `39d10b0` | `a0dbb84` | `a023e99` |
|---|---|---:|---:|---:|---:|
| Первая | `reattach_migration` | 20 | 5,569 | 5,522 | 4,987 |
| Первая | `reattach_hops` | 20 | 6,847 | 6,648 | 6,241 |
| Вторая | `reattach_migration` | 16 | 5,763 | 5,649 | 5,294 |
| Вторая | `reattach_hops` | 16 | 7,349 | 7,030 | 5,979 |

### Методика

Заголовки A взяты из `39d10b0`, B из `a023e99`. Для новой цели
`ace_timers` один исходник собран с обоими наборами заголовков.
Остальные программы сравниваются при
неизменном составе сценариев. Все прогоны выполнены последовательно на
Ryzen 5 7500F, 6 ядер, 12 логических CPU, Linux 7.3.8, governor
`performance`, timer slack 50 мкс, GCC 16.2.1, C++23, `-O3 -DNDEBUG`,
Google Benchmark 1.8.4. Сравнение с Boost.Asio и трактовка счётчиков
приведены в [описании парных нагрузок](../benchmarks/README.md).

В каждой таблице приведены медиана и [min–max] по N наблюдениям на версию.
Для времени партии используется `real_time` исходных повторов из JSON.
Отрицательное изменение соответствует меньшему времени B. Диапазон
повторов зависит от работы ОС и других процессов, особенно при 16 и
64 раннерах на 12 логических CPU.

Машина использовалась и другими процессами. По снимкам Google Benchmark
минутная нагрузка хоста в основной серии таймеров GCC была в диапазоне
4,8–10,7, в серии Clang 3,7–7,7. Для исходных пар с epoll диапазон был
6,9–16,6 и для сравнения с io_uring 12,4–14,2. Это значение для всего
хоста, включая процессы в непрерываемом ожидании.

| Серия | Программа | Маска CPU | Порядок процессов | Повторов в процессе | Минимум, с |
|---|---|---|---|---:|---:|
| migration | `ace_benchmarks` | 0–11 | ABBA BAAB | 6 | 0,16 |
| warm | `ace_probes` | 0–11 | ABBA BAAB | 6 | 0,16 |
| late | `ace_probes` | 3 | ABBA | 5 | 0,12 |
| submit | `ace_probes` | 0–11 | ABBA | 5 | 0,12 |
| cores | `ace_benchmarks` | 2,3 | ABBA | 5 | 0,12 |
| hot | `ace_benchmarks` | 0–11 | ABBA | 5 | 0,12 |
| serial | `ace_benchmarks` | 3 | ABBA | 5 | 0,12 |
| timing | `ace_benchmarks` | 0–11 | ABBA | 3 | 0,025 |
| timer128 | `ace_pairs` | 3 | ABBA BAAB | 5 | 0,12 |
| initial | `ace_timers` | 3 | ABBA | 4 | 0,06 |
| beforepost | `ace_timers` | 2,3 | ABBA | 4 | 0,06 |
| beforelarge, beforecancel | `ace_timers` | 3 | ABBA | 2 | 0,015 |
| pinone | `ace_probes` | 3 | BAAB ABBA | 4 | 0,11 |
| more | `ace_probes` | 0–11 | BAAB ABBA | 4 | 0,11 |
| replay | `ace_benchmarks` | 0–11 | BAAB ABBA | 3 | 0,09 |
| migrateagain | `ace_benchmarks` | 0–11 | BAAB ABBA | 6 | 0,16 |
| coreagain | `ace_benchmarks` | 2,3 | BAAB ABBA | 6 | 0,16 |
| warmagain | `ace_probes` | 0–11 | BAAB ABBA | 6 | 0,16 |
| pushagain | `ace_probes` | 0–11 | BAAB ABBA | 5 | 0,10 |
| serialagain | `ace_benchmarks` | 3 | BAAB ABBA | 5 | 0,10 |
| short | `ace_benchmarks` | 0–11 | ABBA BAAB | 4 | 0,08 |
| smallcancel | `ace_timers` | 3 | BAAB ABBA | 6 | 0,10 |
| solo | `ace_probes` | 1 | ABBA BAAB | 6 | 0,10 |
| channel | `ace_benchmarks` | 3 | BAAB ABBA | 6 | 0,10 |
| twocore | `ace_benchmarks` | 2,3 | ABBA BAAB | 6 | 0,13 |
| twowarm | `ace_probes` | 2,3 | BAAB ABBA | 6 | 0,13 |
| altcore | `ace_benchmarks` | 4,5 | BAAB ABBA | 6 | 0,13 |
| altwarm | `ace_probes` | 4,5 | ABBA BAAB | 6 | 0,13 |
| othercore | `ace_benchmarks` | 0,1 | ABBA BAAB | 6 | 0,13 |
| otherwarm | `ace_probes` | 0,1 | BAAB ABBA | 6 | 0,13 |
| repeatshort | `ace_benchmarks` | 0–11 | BAAB ABBA | 5 | 0,10 |

Пример одного процесса из серии `beforecancel`. В каждом процессе
выполняются все шесть размеров, в порядке регистрации. Для каждого
запуска нужен отдельный файл.

```sh
taskset -c 3 ./ace_timers --benchmark_filter='^bm_pair_timer_churn/' \
  --benchmark_min_time=0.015s --benchmark_repetitions=2 \
  --benchmark_out=cancel-a1.json --benchmark_out_format=json
```

### Размер и полнота прогона

Размеры даны в байтах. Сравнение использует размер файла и секции
`.text` из `size -A` при одинаковом составе каждой программы.
Для исходных трёх программ сценарии не менялись. В `ace_timers` обе
версии исполняют один и тот же новый набор.

| Компилятор | Цель | Сценариев | Файл A | Файл B | Разница | `.text` A | `.text` B |
|---|---|---:|---:|---:|---:|---:|---:|
| GCC 16.2.1 | `ace_benchmarks` | 111 | 861 328 | 854 152 | −7 176 | 438 444 | 433 257 |
| GCC 16.2.1 | `ace_pairs` | 20 | 491 976 | 482 704 | −9 272 | 254 167 | 246 055 |
| GCC 16.2.1 | `ace_probes` | 10 | 404 992 | 400 064 | −4 928 | 202 621 | 202 333 |
| GCC 16.2.1 | `ace_timers` | 20 | 180 032 | 178 600 | −1 432 | 83 326 | 81 918 |
| Clang 23.1.7 | `ace_benchmarks` | 111 | 744 968 | 735 904 | −9 064 | 362 062 | 348 846 |
| Clang 23.1.7 | `ace_pairs` | 20 | 268 144 | 268 088 | −56 | 107 870 | 107 262 |
| Clang 23.1.7 | `ace_probes` | 10 | 341 544 | 341 336 | −208 | 147 982 | 147 310 |
| Clang 23.1.7 | `ace_timers` | 20 | 150 464 | 150 128 | −336 | 58 910 | 58 734 |

У `timeout` относительный интервал и абсолютный срок занимают одно поле.
На этой сборке объект уменьшился с 40 до 32 байт. Размер `runner` остался
равным 384 байтам. Выравнивание увеличило размер единственного объекта
диспетчера с 384 до 448 байт. Эта память относится к `.bss` и не входит
в размер файла. Сумма `text + data + bss` из `size` также уменьшилась
во всех восьми сравнениях. Для однородной гонки таймеров индекс наблюдателя
передаётся в общую корутину. Это устраняет повторную генерацию её кода
для каждой позиции при том же типе ожидания. При сортировке дробных
сроков 32 временные цепочки обходятся без повторной инициализации
очередей через локальный пул. При остановке потоков отдельно
регистрировать callback больше не требуется. После `request_stop()`
диспетчер сам уведомляет каждый созданный поток до присоединения.

Выполнена команда
`meson test --benchmark --no-rebuild -C build-bench --print-errorlogs -j 1`.
Все шесть программ отработали без пропусков и диагностик ошибок.
В логах проверены 161 результат ACE и 40 результатов Asio. Отдельно
повторены исходные 20 пар с обычным бэкендом Asio и три пары I/O с
одинаковым бэкендом io_uring.

### Что изменилось относительно 39d10b0

В исходном тесте на 128 таймеров по 1 мс медиана уменьшилась с 1,212
до 1,113 мс. В новом тесте с проверкой срока каждого таймера ускорение
заметнее на больших партиях. Для 8 192 запросов по 1 мс время снизилось
на 44,8%, для 1 048 576 запросов — на 46,1%, с 377 до 203 мс.
При смешанных сроках на миллионе запросов время сократилось на 9,9%.
Регистрация, отмена и очистка миллиона одновременно активных ожиданий
в группе `beforecancel` заняли 197 мс вместо 8,47 с. Эта группа запускается
отдельно без предшествующих партий со смешанными сроками.
В двух самых дорогих сериях на каждую версию приходится по четыре
наблюдения. Сравнение с Asio использует независимые, более длинные серии.

Для 1 024 отмен первые две соседние пары дали +8,0% и −7,2%. В более
длинной серии `smallcancel` с обратным порядком запуска медиана времени
снизилась на 5,7%. Во всех четырёх парах процессов B оказался быстрее.

В предварительной серии внешней доставки старая версия выдала ошибку
из-за выхода за окно 10 мс. Эту серию целиком исключили. Для итоговой
таблицы обе стороны запущены заново с тем же критерием приёмки.

| Серия | Нагрузка | N | Ед. | A | B | Изменение |
|---|---|---:|---|---:|---:|---:|
| late | `timer_lateness/1` | 10 | мс | 1.1115 [1.0865–1.2091] | 1.0793 [1.0319–1.1534] | -2.90% |
| late | `timer_lateness/128` | 10 | мс | 1.1328 [1.0967–1.1998] | 1.1046 [1.0828–1.1993] | -2.49% |
| timer128 | `pair_timer` | 20 | мс | 1.2117 [1.1180–1.4581] | 1.1129 [1.0673–1.1770] | -8.16% |
| timing | `timer_parallel` | 6 | мс | 532.4908 [522.9526–557.8084] | 470.0742 [463.6235–477.2160] | -11.72% |
| timing | `timer_ordering` | 6 | мс | 501.0701 [501.0693–501.9119] | 501.0321 [501.0240–501.0359] | -0.01% |
| timing | `expire_absolute` | 6 | мс | 19.9927 [19.9421–21.1465] | 20.0040 [19.9293–20.3858] | +0.06% |
| initial | `pair_timer_batch/1` | 8 | мс | 1.1263 [1.0826–1.2086] | 1.1047 [1.0718–1.1600] | -1.91% |
| initial | `pair_timer_batch/128` | 8 | мс | 1.1324 [1.0990–1.2003] | 1.0909 [1.0510–1.1636] | -3.67% |
| initial | `pair_timer_batch/1024` | 8 | мс | 1.2538 [1.2077–1.3757] | 1.1781 [1.1474–1.2409] | -6.04% |
| initial | `pair_timer_batch/8192` | 8 | мс | 3.3876 [3.2622–3.7978] | 1.8696 [1.8084–1.9563] | -44.81% |
| initial | `pair_timer_batch/65536` | 8 | мс | 23.7630 [23.0834–25.4962] | 12.1425 [11.4514–12.7110] | -48.90% |
| initial | `pair_timer_spread/128` | 8 | мс | 16.0805 [16.0707–16.6730] | 16.0589 [16.0308–16.3511] | -0.13% |
| initial | `pair_timer_spread/1024` | 8 | мс | 16.2940 [16.2254–16.4462] | 16.2544 [16.1749–16.8425] | -0.24% |
| initial | `pair_timer_spread/8192` | 8 | мс | 19.0818 [18.3747–19.9796] | 18.0814 [17.9660–18.5354] | -5.24% |
| initial | `pair_timer_spread/65536` | 8 | мс | 74.4432 [69.2630–88.4399] | 64.0125 [51.7621–70.6289] | -14.01% |
| beforelarge | `pair_timer_batch/262144` | 4 | мс | 93.6587 [91.0025–94.8501] | 48.2529 [46.1290–50.0503] | -48.48% |
| beforelarge | `pair_timer_batch/1048576` | 4 | мс | 377.2831 [369.4761–387.6507] | 203.3958 [198.0741–208.5881] | -46.09% |
| beforelarge | `pair_timer_spread/262144` | 4 | мс | 268.4298 [260.8001–272.0253] | 234.1013 [229.0585–238.0204] | -12.79% |
| beforelarge | `pair_timer_spread/1048576` | 4 | мс | 1069.6014 [1065.3613–1073.6957] | 963.3572 [907.0811–1052.8469] | -9.93% |
| beforecancel | `pair_timer_churn/128` | 4 | мс | 0.0151 [0.0142–0.0161] | 0.0140 [0.0134–0.0154] | -7.37% |
| beforecancel | `pair_timer_churn/1024` | 4 | мс | 0.1189 [0.1140–0.1259] | 0.1227 [0.1078–0.1250] | +3.23% |
| beforecancel | `pair_timer_churn/8192` | 4 | мс | 41.6981 [41.0478–42.0306] | 0.9341 [0.8922–0.9654] | -97.76% |
| beforecancel | `pair_timer_churn/65536` | 4 | мс | 503.5878 [500.9847–509.6474] | 9.9661 [8.1457–11.3432] | -98.02% |
| beforecancel | `pair_timer_churn/262144` | 4 | мс | 2095.1998 [2091.7137–2104.9395] | 42.1603 [39.8695–45.6848] | -97.99% |
| beforecancel | `pair_timer_churn/1048576` | 4 | мс | 8468.5682 [8440.2318–8692.6880] | 196.8627 [193.7168–229.3146] | -97.68% |
| smallcancel | `pair_timer_churn/128` | 24 | мс | 0.0151 [0.0144–0.0166] | 0.0142 [0.0134–0.0198] | -6.44% |
| smallcancel | `pair_timer_churn/1024` | 24 | мс | 0.1181 [0.1142–0.1248] | 0.1114 [0.1041–0.1290] | -5.65% |
| beforepost | `pair_timer_post` | 8 | мс | 10.0901 [10.0853–10.2396] | 10.0656 [10.0404–10.1643] | -0.24% |
| serial | `timeout_short` | 10 | мс | 8.4057 [7.9586–13.9160] | 3.6361 [3.4531–4.7739] | -56.74% |
| serial | `compose_and` | 10 | мс | 1.0395 [0.9366–1.0899] | 0.6495 [0.6247–0.7605] | -37.51% |
| serial | `compose_or` | 10 | мс | 1.0080 [0.8950–1.3259] | 0.6690 [0.6304–0.7393] | -33.63% |
| serial | `compose_variadic` | 10 | мс | 1.8278 [1.5926–2.0395] | 1.6345 [1.5105–1.8888] | -10.58% |

### Время процессора и опоздание

Все значения в таблице переведены в микросекунды. Для `cpu_time` это
время измеряющего потока за партию. Остальные строки относятся к
опозданию таймера или задержке внешней доставки. В каждой строке
показана медиана соответствующего счётчика по повторам и его диапазон.
У максимумов один результат охватывает все итерации одного повтора.

В `pair_timer_post` при маске 2,3 медиана средней задержки доставки
снизилась с 350 до 28 мкс. Время CPU за партию уменьшилось с 253 до
140 мкс. Время всей партии изменилось меньше чем на 0,3%, поскольку
основную его часть занимает заданная задержка в 10 мс.

| Нагрузка | Счётчик | A, мкс | B, мкс | Изменение |
|---|---|---:|---:|---:|
| `timer_lateness/1` | `cpu_time` | 146.66 [141.82–153.76] | 7.13 [6.42–8.19] | -95.14% |
| `timer_lateness/1` | `mean_late_ns` | 111.01 [86.08–208.57] | 78.86 [31.44–152.87] | -28.97% |
| `timer_lateness/1` | `max_late_ns` | 1702.48 [1250.34–6313.28] | 2053.06 [1153.43–5551.67] | +20.59% |
| `timer_lateness/128` | `cpu_time` | 164.97 [160.49–170.07] | 34.62 [32.46–37.24] | -79.01% |
| `timer_lateness/128` | `mean_late_ns` | 110.06 [77.98–154.48] | 91.10 [69.39–185.43] | -17.22% |
| `timer_lateness/128` | `max_late_ns` | 1653.44 [954.49–2529.60] | 2591.15 [1513.88–4682.80] | +56.71% |
| `pair_timer_post` | `cpu_time` | 253.23 [241.63–261.25] | 140.37 [136.60–160.24] | -44.57% |
| `pair_timer_post` | `mean_post_ns` | 349.84 [324.41–401.48] | 27.95 [15.78–63.26] | -92.01% |
| `pair_timer_post` | `max_post_ns` | 1020.49 [943.41–2243.97] | 759.38 [403.82–1675.49] | -25.59% |

### Опоздания при одинаковом числе итераций

В серии `late` среднее опоздание уменьшилось, но медиана наибольшего
опоздания выросла на 21% для одного таймера и на 57% для 128 таймеров.
Google Benchmark автоматически выбирал от 120 до 162 итераций на повтор.
Чтобы сравнить максимумы блоков одинакового размера, провели две
дополнительные серии того же `bm_timer_lateness` на CPU 3 и CPU 1
по отдельности. Приведены значения A / B в микросекундах.

- При `--benchmark_min_time=128x --benchmark_repetitions=6` получено
  по 48 повторов на версию, размер и CPU. Первые три столбца времени
  показывают медианы затрат CPU за партию, среднего опоздания и
  наибольшего опоздания за весь блок из 128 партий.
- При `--benchmark_min_time=1x --benchmark_repetitions=512` получено
  по 2 048 повторов, каждый с прогревом и одной измеряемой партией.
  В последних двух столбцах показаны перцентили максимального опоздания
  внутри партии. Для p95 и p99 использованы элементы с номерами 1 946
  и 2 028 отсортированной выборки при нумерации с единицы.

На CPU 3 порядок процессов в первой серии был ABBA BAAB BAAB ABBA,
во второй BAAB ABBA. На CPU 1 поменяли местами A и B.

| CPU | Таймеров | CPU за партию | Среднее опоздание | Макс. за блок | p95 макс. за партию | p99 макс. за партию |
|---:|---:|---:|---:|---:|---:|---:|
| 3 | 1 | 142.50 / 6.40 | 114.56 / 70.70 | 2055.12 / 1899.06 | 331.94 / 297.48 | 1580.86 / 1423.60 |
| 3 | 128 | 161.98 / 31.63 | 106.53 / 70.46 | 1897.50 / 2030.09 | 265.22 / 424.05 | 1432.68 / 1457.41 |
| 1 | 1 | 138.08 / 6.53 | 112.58 / 88.93 | 1946.77 / 2120.45 | 427.15 / 323.83 | 1498.63 / 1403.42 |
| 1 | 128 | 157.77 / 31.16 | 130.07 / 72.92 | 2152.91 / 1720.98 | 700.80 / 245.75 | 1864.01 / 1379.14 |

При одинаковом числе итераций медиана времени CPU уменьшилась во
всех четырёх случаях. Изменение медианы максимумов по блокам оказалось
в пределах от −20% до +9%. В отдельных партиях из 128 таймеров на
CPU 3 медиана самого большого опоздания сократилась с 56,2 до 6,9 мкс,
но p95 вырос с 265 до 424 мкс, p99 с 1 433 до 1 457 мкс. На CPU 1
те же перцентили уменьшились с 701 до 246 мкс и с 1 864 до 1 379 мкс.
Внутри серии из четырёх процессов B на CPU 3 разброс p95 для 128
таймеров составил 237–620 мкс. Снижение типичной задержки устойчиво,
ускорение редких пробуждений зависит от условий запуска.

### Миграция, планирование и контрольные сценарии

На маске 0–11 во всех трёх сериях с запуском и остановкой двух раннеров
медиана BM16 снизилась на 5,0–7,2%. В двух сериях по 40 000 проверенных
передач на уже запущенном диспетчере время уменьшилось на 14,7% и 8,5%.
В этих двух сериях все восемь пар соседних процессов дали меньшую
медиану у B.

На CPU 2,3 время BM16 в первых двух сериях выросло на 3,6% и 17,4%.
В третьей серии на этой же маске медиана увеличилась на 14,5%.
При этом у двух соседних пар процессов время выросло, у двух уменьшилось.
На CPU 4,5 разница составила +11,8%, на CPU 0,1 вышло −4,3%.
У прогретой передачи на тех же трёх масках изменения составили +4,6%,
−14,6% и −19,1% соответственно. Маска ограничивает оба потока двумя
доступными CPU. Она не закрепляет каждый из них за отдельным ядром.

У `schedule_throughput` в двух сериях на 4 и 16 раннерах изменение
меняло знак. На 8 раннерах время уменьшилось на 9,1% и 1,8%, на 64
раннерах на 2,0% и 1,9%. При измерении самой постановки
`schedule_submit` в серии `pushagain` получились −1,3% на 16 раннерах
и −1,8% на 64. На одном раннере с маской 0–11 изменение составило
+0,7% и −2,9%. При закреплении на CPU 3 время постановки на одного
раннера выросло на 3,4%. В четырёх парах процессов изменение составило
от +1,5% до +4,3%. На CPU 1 разница медиан составила +0,03%.

У `cutex_race_capture` первая серия дала −23,6%, повторная −0,2%.
В повторной серии соседние пары дали от −9,5% до +12,1%. Величина
первого выигрыша не воспроизвелась. У `nested_router/16` две серии
на одном CPU дали −14,2% и +1,2%. У `spawn_join`, `io_buffer_clone`
и `channel_pending_push` в обеих сериях время по медиане уменьшилось.
У `channel_push_pull` разница составила +3,2% в общей серии и +0,5%
при отдельном запуске. Диапазоны повторов в обеих сериях пересекаются.

| Серия | Нагрузка | N | Ед. | A | B | Изменение |
|---|---|---:|---|---:|---:|---:|
| migration | `reattach_migration` | 24 | мс | 5.9326 [5.4261–7.5096] | 5.5185 [4.8106–11.8949] | -6.98% |
| warm | `reattach_hops` | 24 | мс | 7.1073 [4.9115–7.7045] | 6.0607 [5.4489–6.9234] | -14.73% |
| cores | `reattach_migration` | 10 | мс | 8.9167 [6.4131–13.4558] | 9.2339 [5.9781–13.4812] | +3.56% |
| submit | `schedule_submit/1` | 10 | мс | 5.5282 [5.2592–5.7767] | 5.5674 [5.2271–5.7076] | +0.71% |
| submit | `schedule_submit/4` | 10 | мс | 8.7040 [8.3169–8.9289] | 8.2080 [8.0474–8.9774] | -5.70% |
| submit | `schedule_submit/8` | 10 | мс | 11.6511 [11.2040–12.1875] | 11.0647 [10.7031–12.1379] | -5.03% |
| submit | `schedule_submit/16` | 10 | мс | 17.0524 [15.9171–19.5188] | 16.7711 [15.5182–17.6382] | -1.65% |
| submit | `schedule_submit/64` | 10 | мс | 19.4649 [17.0340–20.7201] | 19.5946 [18.6077–21.0437] | +0.67% |
| hot | `cutex_race_capture` | 10 | мс | 1242.8548 [608.3860–2096.4684] | 949.1752 [660.4629–1382.2298] | -23.63% |
| hot | `cutex_race_isolate` | 10 | мс | 199.6022 [156.9989–228.0581] | 200.9096 [179.4319–212.0597] | +0.65% |
| hot | `schedule_throughput/1` | 10 | мс | 11.0082 [9.8903–12.3125] | 10.5782 [10.1864–11.2552] | -3.91% |
| hot | `schedule_throughput/4` | 10 | мс | 12.6659 [11.6450–13.9087] | 11.9658 [11.5240–12.4495] | -5.53% |
| hot | `schedule_throughput/8` | 10 | мс | 15.4409 [14.0131–18.8460] | 14.0403 [13.4370–15.2025] | -9.07% |
| hot | `schedule_throughput/16` | 10 | мс | 20.1651 [18.0314–21.3534] | 20.1539 [18.7718–21.5518] | -0.06% |
| hot | `schedule_throughput/64` | 10 | мс | 24.3063 [22.3383–25.6193] | 23.8185 [21.7783–24.7651] | -2.01% |
| hot | `reattach_migration` | 10 | мс | 5.7422 [4.9469–7.4247] | 5.3274 [4.9136–6.9010] | -7.22% |
| serial | `channel_push_pull` | 10 | мс | 3.7981 [3.6090–4.0845] | 3.9175 [3.5640–4.6625] | +3.15% |
| serial | `spawn_join` | 10 | мс | 2.0717 [1.8781–2.4287] | 1.9487 [1.7483–2.3359] | -5.94% |
| serial | `nested_router/0` | 10 | нс | 28.733 [27.224–62.927] | 26.203 [24.760–27.931] | -8.81% |
| serial | `nested_router/3` | 10 | нс | 117.336 [100.367–226.399] | 101.037 [93.069–111.362] | -13.89% |
| serial | `nested_router/16` | 10 | нс | 528.631 [435.338–625.625] | 453.340 [423.601–502.780] | -14.24% |
| serial | `io_buffer_append` | 10 | мс | 10.1495 [8.9917–12.2193] | 9.3722 [8.8188–10.0346] | -7.66% |
| serial | `io_buffer_clone` | 10 | мс | 13.4934 [13.0087–16.1762] | 12.9673 [12.1279–14.9976] | -3.90% |
| serial | `channel_pending_push` | 10 | мс | 1.3172 [1.0061–1.5041] | 1.0286 [0.9510–1.1963] | -21.91% |
| pinone | `schedule_submit/1` | 16 | мс | 5.3891 [5.2630–6.1073] | 5.5741 [5.2469–5.9496] | +3.43% |
| more | `schedule_submit/1` | 16 | мс | 5.5111 [5.1487–7.2516] | 5.3536 [5.1501–5.5891] | -2.86% |
| more | `schedule_submit/4` | 16 | мс | 8.3913 [8.0691–10.2746] | 8.1238 [7.7008–8.7983] | -3.19% |
| more | `schedule_submit/8` | 16 | мс | 11.6446 [10.7995–12.5340] | 11.1754 [10.6472–11.7058] | -4.03% |
| more | `schedule_submit/16` | 16 | мс | 17.3112 [15.0286–19.2506] | 16.7136 [14.8067–18.2516] | -3.45% |
| more | `schedule_submit/64` | 16 | мс | 20.5008 [16.2943–21.9413] | 19.8668 [16.5393–21.4852] | -3.09% |
| replay | `cutex_race_capture` | 12 | мс | 646.7803 [587.7702–740.9279] | 645.4401 [602.6876–798.5804] | -0.21% |
| replay | `schedule_throughput/1` | 12 | мс | 10.1622 [9.8407–12.0953] | 10.1646 [9.7801–11.7539] | +0.02% |
| replay | `schedule_throughput/4` | 12 | мс | 12.0559 [11.4356–12.3473] | 12.2714 [11.7717–13.2607] | +1.79% |
| replay | `schedule_throughput/8` | 12 | мс | 14.3547 [13.1768–15.2360] | 14.0905 [13.3454–15.2752] | -1.84% |
| replay | `schedule_throughput/16` | 12 | мс | 19.9915 [19.3700–21.5731] | 20.4744 [19.6750–21.4281] | +2.42% |
| replay | `schedule_throughput/64` | 12 | мс | 24.5012 [23.0327–26.7895] | 24.0372 [21.3641–26.4433] | -1.89% |
| migrateagain | `reattach_migration` | 24 | мс | 5.4612 [4.7863–5.6555] | 5.1878 [4.1995–5.8577] | -5.01% |
| warmagain | `reattach_hops` | 24 | мс | 6.7789 [5.6051–7.5353] | 6.2043 [5.1633–6.7328] | -8.48% |
| coreagain | `reattach_migration` | 24 | мс | 11.3352 [7.7840–17.5039] | 13.3023 [6.9191–23.7506] | +17.35% |
| pushagain | `schedule_submit/16` | 20 | мс | 17.0055 [14.8829–18.3474] | 16.7842 [15.3495–18.4774] | -1.30% |
| pushagain | `schedule_submit/64` | 20 | мс | 19.7535 [15.7889–21.2703] | 19.4015 [16.7854–21.0962] | -1.78% |
| serialagain | `spawn_join` | 20 | мс | 1.7642 [1.6526–1.8833] | 1.7450 [1.6648–1.9544] | -1.09% |
| serialagain | `nested_router/0` | 20 | нс | 24.955 [23.067–28.236] | 23.341 [22.270–25.151] | -6.47% |
| serialagain | `nested_router/3` | 20 | нс | 96.691 [90.079–111.501] | 94.113 [89.089–102.509] | -2.67% |
| serialagain | `nested_router/16` | 20 | нс | 434.667 [411.134–502.246] | 440.051 [414.944–458.071] | +1.24% |
| serialagain | `io_buffer_append` | 20 | мс | 9.1690 [8.5529–9.9179] | 8.4121 [8.0515–9.1900] | -8.25% |
| serialagain | `io_buffer_clone` | 20 | мс | 12.4166 [11.6275–13.6530] | 11.4900 [11.1397–12.2716] | -7.46% |
| serialagain | `channel_pending_push` | 20 | мс | 0.9357 [0.8896–1.0311] | 0.9187 [0.8603–1.0281] | -1.83% |
| solo | `schedule_submit/1` | 24 | мс | 5.4892 [5.1377–5.8742] | 5.4910 [5.2520–5.8424] | +0.03% |
| channel | `channel_push_pull` | 24 | мс | 3.4061 [3.2133–3.6823] | 3.4223 [3.1224–3.8379] | +0.48% |
| twocore | `reattach_migration` | 24 | мс | 10.5609 [6.2543–27.5831] | 12.0899 [6.2119–17.5041] | +14.48% |
| twowarm | `reattach_hops` | 24 | мс | 9.5560 [6.8869–22.8577] | 9.9935 [6.9218–17.9944] | +4.58% |
| altcore | `reattach_migration` | 24 | мс | 6.7391 [4.9579–12.2955] | 7.5310 [4.8244–14.0804] | +11.75% |
| altwarm | `reattach_hops` | 24 | мс | 7.0893 [6.4125–11.1278] | 6.0561 [5.7464–7.7246] | -14.57% |
| othercore | `reattach_migration` | 24 | мс | 10.2755 [5.7977–15.6945] | 9.8325 [6.6888–15.8081] | -4.31% |
| otherwarm | `reattach_hops` | 24 | мс | 10.5163 [6.5722–19.3996] | 8.5090 [5.5595–18.4310] | -19.09% |

### Передача при одинаковом числе итераций

Автоматический подбор числа итераций зависит от времени процесса.
Для дополнительной проверки на каждой маске запущены те же две
программы без изменений, с `--benchmark_min_time=12x` и
`--benchmark_repetitions=4`. В каждом процессе 48 измеряемых партий
по 40 000 переходов. Для каждой версии и каждой строки получены
32 наблюдения из восьми процессов.

У BM16 для масок 2,3 и 0,1 порядок процессов был ABBA BAAB BAAB ABBA,
для масок 4,5 и 0–11 порядок был обратным по версиям. У прогретого
теста A и B меняются местами по отношению к BM16. Колонка «Пар»
показывает, в скольких из восьми соседних пар медиана B была ниже.
Время в миллисекундах относится к одной партии. Для счётчиков Linux
из `wait4` приведены медианы по восьми процессам A / B. Они учитывают
все потоки за весь срок жизни процесса, включая создание и завершение.

| CPU | Тест | A, мс | B, мс | Изменение | Пар | Добровольных переключений | Принудительных |
|---|---|---:|---:|---:|---:|---:|---:|
| 2,3 | BM16 | 12.981 [5.393–27.401] | 8.516 [5.083–33.279] | -34.40% | 6 | 563.5 / 530.5 | 143166.0 / 91754.5 |
| 2,3 | прогретый | 13.504 [6.932–41.334] | 14.870 [6.089–41.188] | +10.12% | 7 | 646.0 / 613.0 | 174729.0 / 166809.5 |
| 4,5 | BM16 | 8.310 [4.977–18.385] | 7.477 [4.363–20.492] | -10.03% | 6 | 292.0 / 280.0 | 75702.5 / 77148.0 |
| 4,5 | прогретый | 8.272 [6.526–27.769] | 6.848 [5.825–24.749] | -17.21% | 6 | 293.5 / 241.5 | 51882.5 / 25266.0 |
| 0,1 | BM16 | 7.268 [5.306–17.890] | 8.857 [4.732–14.384] | +21.87% | 2 | 314.0 / 325.5 | 41104.0 / 74577.0 |
| 0,1 | прогретый | 6.696 [6.124–24.969] | 6.187 [5.212–16.773] | -7.60% | 8 | 172.0 / 176.0 | 8833.0 / 17856.0 |
| 0–11 | BM16 | 5.580 [5.167–6.250] | 5.136 [2.928–6.462] | -7.95% | 8 | 486.5 / 439.5 | 1168.5 / 213.0 |
| 0–11 | прогретый | 6.854 [6.047–11.868] | 5.927 [4.824–6.793] | -13.52% | 8 | 531.0 / 445.0 | 1932.0 / 1453.0 |

На маске 0–11 итоговая версия быстрее во всех восьми парах каждого
теста. Выигрыш по медиане составил 8,0% и 13,5%. На ограниченных масках
результат BM16 во всех трёх случаях поменял знак относительно серий
`twocore`, `altcore` и `othercore`. Например, на CPU 0,1 у B он вырос
на 21,9%, на CPU 2,3 снизился на 34,4%. В обеих сериях число вынужденных
переключений на процесс измерялось десятками тысяч и больше. При доступе
ко всем CPU этот показатель у BM16 был меньше 1 200 с каждой стороны.
Счётчики относятся к процессу, поэтому не позволяют установить цену
индивидуального перехода или причину каждого переключения.

В прогретом тесте на CPU 2,3 общая медиана B выше на 10,1%, хотя семь
из восьми пар дали меньшую медиану B. На этой маске время соседних
процессов сильно менялось, диапазоны повторов у обеих версий доходили
до 41 мс. Сравнение соседних процессов и сравнение всех повторов вместе
используют разную группировку наблюдений. Здесь оба результата важны
для оценки разброса. Устойчивого ускорения на любой паре ядер эти
измерения не подтверждают.

### Короткие вызовы run()

Время пустого `run()` уменьшилось во всех проверенных конфигурациях.
При 16 раннерах медиана сократилась с 1,133 до 0,032 мкс. Выборочное
уведомление позволяет не будить потоки, когда их очереди пусты.
В первой серии медиана B ниже в 16 из 20 сочетаний. Рост в остальных
четырёх составил от 1,9% до 12,5%. В повторной серии `repeatshort`
проверили все четыре и дополнительно одну задачу на 2 и 4 раннерах.
Во всех шести случаях медиана B оказалась ниже.

| Серия | Нагрузка | N | Ед. | A | B | Изменение |
|---|---|---:|---|---:|---:|---:|
| short | `repeated_short_run/1/0` | 16 | мкс | 0.0071 [0.0068–0.0078] | 0.0050 [0.0048–0.0052] | -29.44% |
| short | `repeated_short_run/1/1` | 16 | мкс | 0.0392 [0.0376–0.0405] | 0.0344 [0.0332–0.0398] | -12.10% |
| short | `repeated_short_run/1/10` | 16 | мкс | 0.2439 [0.2387–0.2581] | 0.2324 [0.2259–0.2499] | -4.70% |
| short | `repeated_short_run/1/100` | 16 | мкс | 3.7352 [3.6158–4.3426] | 3.6147 [3.5175–4.2319] | -3.23% |
| short | `repeated_short_run/2/0` | 16 | мкс | 0.0603 [0.0554–0.0622] | 0.0129 [0.0080–0.0238] | -78.60% |
| short | `repeated_short_run/2/1` | 16 | мкс | 0.2414 [0.2253–0.2592] | 0.2268 [0.2007–0.2706] | -6.04% |
| short | `repeated_short_run/2/10` | 16 | мкс | 1.0454 [0.9660–1.1144] | 1.0888 [1.0224–1.3480] | +4.15% |
| short | `repeated_short_run/2/100` | 16 | мкс | 8.5386 [7.9186–9.1561] | 7.8512 [7.2821–10.5586] | -8.05% |
| short | `repeated_short_run/4/0` | 16 | мкс | 0.1452 [0.1358–0.1541] | 0.0116 [0.0113–0.0128] | -92.02% |
| short | `repeated_short_run/4/1` | 16 | мкс | 0.4304 [0.3746–1.4938] | 0.3851 [0.3328–0.7106] | -10.52% |
| short | `repeated_short_run/4/10` | 16 | мкс | 1.7455 [1.5568–2.0043] | 1.7112 [1.6266–2.4758] | -1.97% |
| short | `repeated_short_run/4/100` | 16 | мкс | 12.0234 [10.7109–13.3530] | 11.4820 [10.2299–13.7961] | -4.50% |
| short | `repeated_short_run/8/0` | 16 | мкс | 0.1869 [0.1473–0.2442] | 0.0190 [0.0186–0.0206] | -89.83% |
| short | `repeated_short_run/8/1` | 16 | мкс | 0.7713 [0.6406–1.3849] | 0.8678 [0.7526–1.2237] | +12.51% |
| short | `repeated_short_run/8/10` | 16 | мкс | 3.5527 [3.0836–4.7550] | 3.4139 [2.7109–5.4097] | -3.91% |
| short | `repeated_short_run/8/100` | 16 | мкс | 20.1657 [18.2722–23.5646] | 20.5422 [17.6652–25.8637] | +1.87% |
| short | `repeated_short_run/16/0` | 16 | мкс | 1.1334 [0.8525–1.5091] | 0.0324 [0.0308–0.0345] | -97.14% |
| short | `repeated_short_run/16/1` | 16 | мкс | 5.6502 [4.8934–6.5122] | 6.0722 [5.2190–7.0806] | +7.47% |
| short | `repeated_short_run/16/10` | 16 | мкс | 14.8178 [12.8954–17.6365] | 14.2659 [11.8266–16.5097] | -3.72% |
| short | `repeated_short_run/16/100` | 16 | мкс | 33.8522 [30.7827–40.4133] | 32.9890 [28.4872–38.0721] | -2.55% |
| repeatshort | `repeated_short_run/2/1` | 20 | мкс | 0.2433 [0.2199–0.2585] | 0.2169 [0.2033–0.2283] | -10.86% |
| repeatshort | `repeated_short_run/2/10` | 20 | мкс | 1.0104 [0.9083–1.0660] | 0.9957 [0.9517–1.1196] | -1.46% |
| repeatshort | `repeated_short_run/4/1` | 20 | мкс | 0.4569 [0.3971–0.5315] | 0.4034 [0.3592–0.4941] | -11.70% |
| repeatshort | `repeated_short_run/8/1` | 20 | мкс | 0.9116 [0.7115–1.2456] | 0.8848 [0.7396–1.1102] | -2.95% |
| repeatshort | `repeated_short_run/8/100` | 20 | мкс | 21.0123 [19.3523–26.1791] | 20.1024 [17.5625–23.5355] | -4.33% |
| repeatshort | `repeated_short_run/16/1` | 20 | мкс | 6.1029 [4.9309–9.6506] | 5.7941 [5.0458–7.5047] | -5.06% |

## Массовая отмена после других нагрузок

### Почему сохранялся порядок завершения

В `c99c6aa` после `timer_spread` задачи возвращались группами по срокам,
хотя ставились вперемешку. При неизменном числе раннеров `ace::reload()`
сохраняет очереди. Следующий вызов `schedule()` забирал узлы задач из
списка свободных в обратном порядке возврата. Пул записей колеса, общий
для потока, выдавал свои узлы в прямом порядке возврата. Оба обхода
разносили соседние регистрации по удалённым участкам памяти. Стоимость
возросла уже при постановке ожиданий, затем при их снятии и освобождении.

В `5e76a27` у очередей задач есть страницы по 256 слотов, у записей
колеса — блоки по 1 024. Последний возврат на страницы или в блоки
возвращает позицию выдачи в начало за O(1). Массивы остаются на месте,
очистка всего пула и сортировка указателей не нужны. Служебный узел
очереди хранится отдельно. При частичном освобождении занятые слоты
по-прежнему зарезервированы, включая переданные другой очереди или
другому раннеру. Ускорение после полного освобождения не даёт гарантии
для потока, в котором часть задач постоянно остаётся активной.

### Повторение исходного эффекта

Параметры машины и команды для двух режимов приведены в
[описании парных бенчмарков](../benchmarks/README.md#влияние-предыдущих-партий-на-отмену-в-9d7a85e).
В первой половине раунда четыре запуска чередуют версии и режимы.
Во второй половине те же запуски повторяются в обратном порядке.
Второй раунд начинается с другой пары. На CPU 3 с GCC 16.2.1 получено
по четыре отдельных процесса на каждый вариант, по пять повторов в каждом.

Для 262 144 таймеров медианы отдельных процессов в полной серии лежали
в диапазоне 98,61–108,54 мс до изменения и 33,06–36,53 мс после.
В отдельной группе отмены диапазоны составили 33,01–33,96 мс и
33,68–35,46 мс. Разницу между сериями видно при каждом перезапуске
исходной сборки.

### Какая нагрузка меняет следующую партию

В отдельном опыте размер предшествующих партий совпадал с размером
отмены. Каждая ячейка содержит медиану времени `timer_churn` в мс по
четырём свежим процессам с пятью повторами и `--benchmark_min_time=1x`.
У каждой группы остаётся штатный прогрев. Время предшествующей работы
в ячейку не входит.

| Перед отменой | 262 144 до | 262 144 после | 1 048 576 до | 1 048 576 после |
|---|---:|---:|---:|---:|
| Только отмена | 34,28 | 34,49 | 160,25 | 160,86 |
| Одинаковые задержки 1 мс | 33,74 | 33,95 | 159,52 | 167,66 |
| Перемешанные задержки 1–16 мс | 103,17 | 34,28 | 427,20 | 163,76 |
| Сначала одинаковые, затем перемешанные | 104,45 | 33,82 | 426,88 | 162,03 |

После одних только задержек в 1 мс трёхкратный эффект не воспроизводится.
После перемешанных сроков отношение к отдельному запуску меняется
с 3,01 до 0,99 и с 2,67 до 1,02 соответственно. В серии с одинаковыми
задержками на миллионе ожиданий осталась разница в 4,2% относительно
отдельного запуска. Измерения относятся к `c99c6aa` и `9d7a85e`.
В таблицу вошли только полные серии. При проверке промежуточной версии
`1101de0` один запуск был прерван сигналом SIGTERM на 29-м процессе
и проводился заново.

### Стоимость запроса отмены

В `5cbcb4c` обработчик `timeout_router::cancel()` использует
`ACE_NOINLINE`, чтобы разные типы promise разделяли один путь снятия
таймера. После этой правки изменился только `ace_timers` с GCC.
Остальные семь релизных программ побайтно совпали с `9d7a85e`.

Отдельно измерялась партия из 1 048 576 отмен с GCC. Запускали четыре
варианта в сбалансированном порядке, восемь процессов по пять повторов
на каждый вариант и CPU, `--benchmark_min_time=1x`. В таблице приведены
медианы `cancel_ns` для трёх версий, вошедших в ветку. Четвёртый вариант
менял подсказку вероятности пробуждения раннера и остался экспериментом.

| CPU | `c99c6aa`, нс | `9d7a85e`, нс | `5cbcb4c`, нс |
|---:|---:|---:|---:|
| 3 | 31,22 | 32,28 | 30,17 |
| 4 | 32,24 | 33,13 | 30,57 |

На каждом ядре окончательный вариант опередил `9d7a85e` в семи из
восьми блоков по времени запроса. Для полной партии разница меньше.
На CPU 3 время изменилось со 163,28 до 161,14 мс, на CPU 4 со 163,80
до 163,47 мс. Разброс между процессами сопоставим с этой разницей.

В контрольной серии с тремя размерами подряд (65 536, 262 144 и 1 048 576)
на CPU 3 для каждой версии взяты четыре процесса по три повтора,
`--benchmark_min_time=1x`. Для миллиона ожиданий медианы времени партии
с `c99c6aa` до `5cbcb4c` изменились с 186,36 до 180,01 мс для одинаковых
задержек, с 620,87 до 492,38 мс для смешанных и с 421,28 до 156,69 мс
для отмены после обеих групп. Нагрузка машины менялась. Сравнение
одинаковых размеров в разных порядках выше относится к `9d7a85e`.

Размеры файлов после полной пересборки с одинаковыми флагами, в байтах.
Секции `.text` и суммы text + data + bss по GNU size тоже уменьшились
во всех восьми случаях.

| Программа | GCC до | GCC после | Clang до | Clang после |
|---|---:|---:|---:|---:|
| `ace_benchmarks` | 854 152 | 849 840 | 735 904 | 735 552 |
| `ace_pairs` | 482 704 | 478 400 | 268 088 | 267 904 |
| `ace_probes` | 400 064 | 399 992 | 341 336 | 341 096 |
| `ace_timers` | 178 600 | 173 872 | 150 128 | 149 928 |

## Повторное сравнение с Boost.Asio на `23ad892`

На GCC у ACE меньше медиана времени полной партии в 37 из 40 основных
пар. В трёх дополнительных парах I/O с одинаковым бэкендом `io_uring`
время ACE меньше во всех трёх. На Clang повторены 20 таймерных пар,
во всех 20 медиана ACE ниже. Малые различия меняли знак между запусками.

Использованы Ryzen 5 7500F, Linux 7.3.8, профиль `performance`, GCC 16.2.1
и Clang 23.1.7, C++23, `-O3 -DNDEBUG`, Boost 1.92.0, Asio 1.38.2 и
Google Benchmark 1.8.4. По [методике сравнения](../benchmarks/README.md)
процессы чередовались в порядке ACE, Asio, Asio, ACE. Для исходных пар
и I/O взято по 10 наблюдений на сторону на CPU 0–11. Для таймеров на
CPU 3 взято по 20 с GCC и по 6 с Clang. Минимальное время серии 0,1 с.

| Где ACE уступил в основной серии GCC | Единица | ACE | Asio | Разница к Asio |
|---|---|---:|---:|---:|
| `nested_await/3` | нс/вызов | 78,83 | 74,33 | +6,05% |
| `nested_await/16` | нс/вызов | 335,86 | 320,16 | +4,90% |
| `timer_post` | мкс/партию | 10 026,41 | 10 024,59 | +0,018% |

В отдельных запусках `nested_await` по 30 наблюдений на сторону с масками
CPU 0–11 и CPU 3 время ACE оказалось меньше на 14,5–14,7% при глубине 3
и на 6,7–7,9% при глубине 16. Исходное отставание не воспроизвелось.

У `timer_post` полная партия включает ожидание 10 мс. В отдельных сериях
по 24 наблюдения разница полного времени осталась меньше 0,1%. При этом
измеряющий поток ACE тратил больше процессорного времени на партию
на CPU 3 (137,14 против 95,87 мкс) и на CPU 2,3 (104,22 против 63,28 мкс).
Этот показатель не включает CPU внешнего отправителя.

В `timer_churn/128` цикл запросов отмены у ACE дороже на 7,85% с GCC
(16,53 против 15,32 нс на ожидание) и на 15,50% с Clang (17,39 против
15,05 нс). Полная партия с постановкой и освобождением быстрее у ACE.
В общей серии GCC на 1 048 576 ожиданиях после предыдущих нагрузок
отмена заняла 156,31 против 580,22 мс, одинаковые задержки — 180,29
против 616,97 мс, смешанные — 391,14 против 1 389,09 мс.

В Meson прошла 201 конфигурация в шести программах. Попытку с ошибкой
валидации `timer_post` у Asio и прерванную серию Clang исключили целиком
и повторили с теми же параметрами. На момент паузы отдельная серия
`timer_churn` не завершена, пиковая память повторно не измерялась.

## Ожидание внешних публикаций и малые партии отмены после `75b9cad`

Для сравнения с исходным кодом использованы отдельные программы GCC из
одной конфигурации сборки. Машина и версии инструментов те же, что в
серии `23ad892`. Код измерений и размеры партий не менялись. Каждая
серия до и после изменений состоит из двух циклов ABBA с шестью
повторами по 0,14 с в каждом процессе, по 24 наблюдения на сторону.
Во всех таблицах приводятся медианы. Отрицательная разница означает
меньшее время у новой версии или у ACE относительно Asio.

Опрос единственных часов при пустой очереди повторялся до плановой
проверки сервисов. Теперь раунд заканчивается после первого такого
опроса. При достаточном запасе до срока раннер ждёт на futex без
повторной установки `timerfd`. В цикле отмены возврат каждого следующего
роутера вытеснял предыдущий блок в PMR. Теперь каждый из четырёх
малых классов арены удерживает до 128 блоков для повторной выдачи.
В худшем случае это 20 КиБ на арену с учётом заголовков. Зарезервированные
блоки не входят в счётчик занятой памяти.

| Программа | GCC до, байт | GCC после | Clang до, байт | Clang после |
|---|---:|---:|---:|---:|
| `ace_benchmarks` | 849 840 | 844 672 | 735 552 | 718 328 |
| `ace_pairs` | 478 400 | 477 736 | 267 904 | 259 608 |
| `ace_probes` | 399 992 | 395 280 | 341 096 | 336 776 |
| `ace_timers` | 173 872 | 173 336 | 149 928 | 149 920 |

Во всех восьми сборках сократились также секция `.text` и сумма
`text + data + bss` по GNU size. Проверка инициализации TLS теперь
собрана в одном экземпляре `arena::get_instance()`. Проверка лимита
и создание блока встроены в общий путь выделения.

| Сценарий GCC | CPU | Метрика | `75b9cad` | После | Δ |
|---|---|---|---:|---:|---:|
| `timer_churn/128` | 3 | партия, мкс | 12,22 | 10,54 | −13,71% |
| `timer_churn/128` | 3 | постановка, нс | 42,07 | 33,18 | −21,13% |
| `timer_churn/128` | 3 | запрос отмены, нс | 16,38 | 12,31 | −24,86% |
| `timer_post` | 3 | CPU, мкс | 92,14 | 63,15 | −31,47% |
| `timer_post` | 3 | средняя доставка, мкс | 4,46 | 3,96 | −11,17% |
| `timer_post` | 2, 3 | CPU, мкс | 95,36 | 68,76 | −27,89% |
| `timer_post` | 2, 3 | средняя доставка, мкс | 4,63 | 4,27 | −7,63% |

В `timer_post` полная партия включает таймер на 10 мс и 16 внешних
публикаций. В первой серии полное время изменилось менее чем на 0,002%.
Медиана максимумов повторов на CPU 3 выросла на 0,73%, на CPU 2, 3
с 23,48 до 44,64 мкс (+90,1%). При расширении до шести независимых
циклов ABBA на CPU 2, 3 с теми же параметрами (72 наблюдения на сторону)
медиана максимумов составила 60,82 и 61,82 мкс (+1,64%), затраты CPU
снизились на 26,93%, средняя задержка на 8,56%. Стабильного выигрыша
в максимальной задержке нет. Каждый максимум в этих двух сериях
охватывает 320 доставок (20 партий по 16 задач). Отметка времени берётся
до создания корутины и вызова `schedule`. Вытеснение отправителя в этом
окне тоже входит в задержку. Маска 2, 3 общая у обоих потоков.
CPU учитывает только измеряющий поток.

### Сравнение с Boost.Asio 1.38.2

В 39 из 40 основных пар GCC у ACE меньше медиана полного времени.
Две серии исходных 20 пар с Asio на epoll дали по 20 из 20, отдельно
для I/O с обеих сторон на io_uring результат 3 из 3. На Clang у ACE
меньше время всех 20 таймерных пар. Для исходных пар и io_uring маска
CPU 0–11, по 10 наблюдений на сторону. Таймеры на CPU 3, по 20
наблюдений для GCC и 6 для Clang. Минимальный повтор 0,1 с.

| Сценарий | Метрика | ACE | Asio | Δ |
|---|---|---:|---:|---:|
| `timer_churn/128`, GCC | партия, мкс | 10,93 | 35,65 | −69,34% |
| `timer_churn/128`, GCC | отмена, нс | 14,09 | 14,63 | −3,75% |
| `timer_churn/128`, GCC отдельно | отмена, нс | 12,22 | 14,83 | −17,56% |
| `timer_churn/128`, Clang | отмена, нс | 13,15 | 15,36 | −14,39% |
| `timer_post`, GCC | партия, мкс | 10 016,25 | 10 022,34 | −0,061% |
| `timer_post`, GCC | средняя доставка, мкс | 4,27 | 4,73 | −9,66% |
| `timer_post`, GCC | CPU, мкс | 65,76 | 51,92 | +26,67% |
| `timer_post`, Clang | средняя доставка, мкс | 4,18 | 4,35 | −4,12% |
| `timer_post`, Clang | CPU, мкс | 66,65 | 46,97 | +41,90% |

В отдельных сериях GCC по 24 наблюдения на сторону CPU у ACE дороже
на 33,65% на CPU 3 и на 13,43% и 12,20% в двух сериях на CPU 2, 3.
Средняя доставка заняла соответственно на 9,77%, 14,12% и 17,58%
меньше времени. Медиана максимумов доставки на двух CPU изменилась
от +94,79% до −44,67% относительно Asio. В исходных парах на 64
раннерах CPU измеряющего потока выше у ACE на 11,51% для
`enqueue_drain` и на 60,16% для `warm_queue`. По этим данным нельзя
судить о суммарном CPU всех потоков.

Единственное отставание по времени партии GCC в общей серии пришлось на
`timer_batch/1` (+0,019%). В повторе по 42 наблюдения на CPU 3
расхождение составило −0,017%. При этом среднее опоздание ACE больше
(4,65 против 4,00 мкс в повторе), как и медиана максимальных опозданий
(20,35 против 17,59 мкс в повторе, 113,37 против 15,64 мкс в общей серии).
На Clang в `timer_batch/1024` медиана максимальных опозданий равна
171,77 против 48,98 мкс. Распределения максимумов перекрываются.

| 1 048 576 ожиданий, GCC | ACE, мс | Asio, мс | RSS ACE, МиБ | RSS Asio, МиБ |
|---|---:|---:|---:|---:|
| Одинаковая задержка | 163,02 | 614,97 | 330,48 | 1 237,02 |
| Смешанные сроки | 345,46 | 1 292,53 | 335,16 | 1 236,99 |
| Массовая отмена | 152,07 | 542,58 | 438,07 | 1 297,11 |

В таблице приведено время общей серии. Отдельно массовая отмена
заняла 152,6 против 536,0 мс, смешанные сроки 332,6 против 1 266,8 мс.
Пиковый RSS каждого сценария измерен в шести свежих процессах на сторону.
Повторены также `nested_await` на CPU 3 и 0–11 по 30 наблюдений на
сторону, все три глубины быстрее у ACE в обеих сериях. Все шесть
программ Meson прошли 201 конфигурацию. Исходные JSON парных измерений
проверены через `observations`, `combine` и повторное построение отчётов.

## Прикладные пары ACE и Boost.Asio, 2026-12-30

Набор `ace_workloads` выполняет 22 конфигурации восьми прикладных операций.
Сборка библиотеки соответствует `0be2e04`. Исполнение на Ryzen 5 7500F,
Linux 7.3.8, GCC 16.2.1, C++23, O3, NDEBUG, Google Benchmark 1.8.4,
Boost 1.92.0 и Asio 1.38.2. Один runner либо один поток `io_context`.
Для файлов в epoll добавлен один worker для последовательных `pread`.
Временный файл размером 8 МиБ находится на tmpfs. Обе стороны TCP работают
через localhost в одном процессе.

```bash
meson setup build-bench --reconfigure -Dbenchmarks=true -Dasio_benchmarks=true
ninja -C build-bench ace_workloads asio_workloads asio_uring_workloads
taskset -c 2,3 python3 -B benchmarks/compare.py --ace build-bench/ace_workloads \
  --asio build-bench/asio_workloads --filter '^bm_pair_' \
  --min-time 0.08 --repetitions 4 --rounds 2 --out /tmp/ace-usecases/results/epoll
taskset -c 2,3 python3 -B benchmarks/compare.py --ace build-bench/ace_workloads \
  --asio build-bench/asio_uring_workloads --filter '^bm_pair_(rpc|file_read)' \
  --min-time 0.08 --repetitions 4 --rounds 2 --out /tmp/ace-usecases/results/uring
```

[Исходные 36 сравнений](../benchmarks/README.md#исходные-результаты-прикладных-нагрузок-на-a26b940)
содержат по 16 наблюдений на сторону из четырёх процессов. Скрипт повторно
проверил исходные JSON, контрольные суммы исполняемых файлов и обе таблицы.
Среди 22 конфигураций с Asio по умолчанию у ACE выше медианная пропускная
способность в 14. Для 14 пар с Asio на io_uring таких результатов 7.
Диапазоны пересекаются в двух строках каждой серии. У ACE p99 отдельного
чтения 4 КиБ с глубиной 1 составил 1 098 мкс против 9–10 мкс у Asio. При
глубине 16 p99 составил 31–34 мкс против 29 мкс у epoll с worker и 141 мкс
у Asio с io_uring. В сериях TCP с двумя буферами отдельно проверяли
завершение партии после последнего ответа. При переходе с 1 024 запросов
на 8 192 задержка завершения ACE осталась около 41 мс.

Контрольный запуск `meson test --benchmark --no-rebuild -C build-bench -j1`
прошёл для всех 8 целей и 245 конфигураций без ошибок и пропусков. Его время
не использовано в сравнении. Вариант Asio с io_uring запускается явно.

## Сброс простоя после CQE и выбор SENDMSG, 2026-12-30

Библиотека и тесты собраны из рабочего дерева относительно `a26b940`.
Состав бенчмарков, флаги сокетов, проверка байтов и таймеры не менялись.
Условия те же, что в [прикладной серии](../benchmarks/README.md#результаты-прикладных-нагрузок-на-4d5e2f0).
Linux 7.3.8, Ryzen 5 7500F, GCC 16.2.1, O3, NDEBUG, Boost 1.92.0.
Общий фильтр `^bm_pair_` ограничен отдельным исполняемым файлом.
Каждый раунд включает порядок ACE → Asio → Asio → ACE.

| Цели для `benchmarks/compare.py` | Фильтр | CPU | Минимум, с | Повторы × раунды | Строк с меньшей медианой времени у ACE |
|---|---|---|---:|---|---:|
| `ace_workloads`, `asio_workloads` | общий | 2,3 | 0,08 | 4 × 2 | 22/22 |
| `ace_workloads`, `asio_uring_workloads` | `^bm_pair_(rpc\|file_read)` | 2,3 | 0,08 | 4 × 2 | 14/14 |
| `ace_pairs`, `asio_pairs` | общий | 0–11 | 0,1 | 5 × 1 | 20/20 |
| `ace_pairs`, `asio_uring_pairs` | `^bm_pair_(socket_echo\|pipe_roundtrip)` | 3 | 0,1 | 5 × 1 | 3/3 |
| `ace_timers`, `asio_timers` | `^bm_pair_timer_` | 3 | 0,08 | 3 × 1 | 19/20 |

В 25 из 79 сравнений диапазоны пересекаются. `timer_batch/1` занял
1,0142 мс в ACE и 1,0086 мс в Asio. Разница 0,55% при пересечении
диапазонов. У `timer_post` средняя задержка доставки по медиане повторов
5,79 и 6,78 мкс соответственно. Первая серия с CPU 2,3 целиком исключена
после ошибки валидации партии `timer_post` у ACE. Диагностика бенчмарка
объединяет несколько причин, поэтому точная причина отклонения неизвестна.
На CPU 3 серия прошла без изменения проверок.

Для сравнения версий ACE запускались по четыре отдельных процесса на цель
в порядке исходная → новая → новая → исходная. Google Benchmark измерял
полное прошедшее время `real_time`. Для `ace_benchmarks` использованы
2 повтора с минимумом 0,02 с, для `ace_workloads` 2 × 0,055 с на CPU 2,3,
для `ace_probes` 3 × 0,055 с, для `ace_pairs` 3 × 0,06 с, для
`ace_timers` 2 × 0,06 с на CPU 3. Остальные цели использовали все 12 CPU.
[В таблице по I/O](../benchmarks/README.md#проверка-относительно-a26b940)
приведены все четыре наблюдения в виде медианы и границ диапазона.

При росте медианы более чем на 5% или замедлении без пересечения диапазонов
повторили 18 сценариев в обратном порядке сборок, 4 повтора в процессе с
минимумом 0,075 с. В 17 случаях диапазоны пересеклись. Исключением стал
`bm_buffer_materialize<conversion::text>/64/16` с ростом на 7,9%.
В следующей серии из 16 чередующихся процессов на CPU 3 его медиана
изменилась с 57,56 до 56,60 нс. В четырёх из восьми пар процессов
медленнее оказалась новая сборка. Стабильного замедления не выявлено.

У `bm_pair_warm_queue/64` и `bm_reattach_hops` после коротких повторов
оставалось +5,5% и +5,1% при пересечении диапазонов. Дополнительная
проверка по 16 отдельных процессов на версию, минимум 0,18 с на процесс,
дала 3,467 → 3,431 мс на CPU 0–11 и 6,805 → 6,748 мс на CPU 2,3
соответственно. Замедление наблюдалось в 9/16 и 4/16 пар процессов.
В отдельном повторе `timer_post` на CPU 2,3 все партии прошли проверку,
медиана средней доставки составила 10,72 мкс у ACE и 9,70 мкс у Asio.

В отдельной копии TCP-нагрузки измерен интервал от проверки последнего
ответа до выхода из партии. При одном соединении и ответе 64 байта
для двух буферов у ACE он составил 0,85 мкс на 1 024 запроса и 0,64 мкс
на 8 192 запроса по медиане четырёх повторов. Исходные значения при
автоматическом выборе zero-copy составляли 40,80 и 41,61 мс.
В отдельной сборке с подсчётом `nanosleep` при прогреве и одной партии
`file_read/4096/1` был один вызов на 1 мкс. Запросов на 1 024 мкс
не было ни в одном из шести диагностических сценариев.

Финальный `meson test -C build-bench --benchmark --no-rebuild -j1 --print-errorlogs`
прошёл для всех 8 целей. Проверены 245 строк без ошибок и пропусков.
Повторный анализ исходных JSON воспроизвёл отчёты и таблицы сравнения.

## 2026-12-30. Проверка p99 с совместной обработкой завершений io_uring

Исходный коммит `4d5e2f0`. Использованы существующие `bm_pair_rpc*` и
`bm_pair_file_read*` без изменений протокола, payload, числа операций,
проверки ответов или гистограммы. Окружение то же, что в предыдущей
серии. Linux 7.3.8-arch1-1, Ryzen 5 7500F, governor performance,
GCC 16.2.1, C++23, `-O3 -DNDEBUG`, liburing 2.15, Boost 1.92.0,
Asio 1.38.2, Google Benchmark 1.8.4. TCP через IPv4 loopback, файлы
в tmpfs. Один раннер в маске CPU 2,3. В файловом варианте Asio с epoll
также работает поток для `pread`.

При глубине 16 запросы к файлу могут завершаться на других ядрах.
`IORING_SETUP_COOP_TASKRUN` позволяет обработать эту работу при следующем
входе владельца кольца в ядро, сокращая потребность прерывать его ради
отдельных завершений. `IORING_SETUP_TASKRUN_FLAG` позволяет liburing
заметить ожидающую работу даже при пустой SQ. Вызов
`io_uring_submit_and_get_events()` объединяет отправку и обработку уже
готовой работы с нулевым минимумом ожидаемых событий.

Проверка вариантов на `file_read/4096/16`, мкс, по шесть наблюдений
на сборку в каждом эксперименте. Порядок сборок во второй половине
эксперимента обратный. Сравнивать следует внутри одной строки эксперимента.

| Эксперимент | Исходный p50 / p99 | Только флаги | Флаги и обработка при отправке |
|---|---:|---:|---:|
| 6 конфигураций, ≥0,075 с | 17,60 / 44,67 | 11,26 / 30,59 | — |
| 10 конфигураций, ≥0,05 с | 17,41 / 45,57 | 11,45 / 27,07 | 10,75 / 20,35 |

Сохранение уже опустевшей polling service ещё на один цикл в первом
эксперименте дало p99 45,18 мкс. Менять момент отключения service
не стали. Вариант `DEFER_TASKRUN` требовал ограничения `SINGLE_ISSUER`
и не показал устойчивого преимущества на остальных размерах чтения.
Эти эксперименты не измеряли количество межпроцессорных прерываний.

Воспроизведение целевых серий из корня проекта после сборки release.
Для исходного прогона подставить сохранённый `ace_workloads` от `4d5e2f0`.

```sh
taskset -c 2,3 python3 -B benchmarks/compare.py --ace build-bench/ace_workloads \
  --asio build-bench/asio_workloads --min-time 0.1 --repetitions 3 --rounds 3 \
  --filter '^bm_pair_(rpc/1/(64|4096)|rpc_scatter/1/4096|rpc_file/16/4096|file_read/4096/16)/real_time$'
taskset -c 2,3 python3 -B benchmarks/compare.py --ace build-bench/ace_workloads \
  --asio build-bench/asio_uring_workloads --min-time 0.1 --repetitions 3 --rounds 3 \
  --filter '^bm_pair_rpc/16/4096/real_time$'
```

Безусловный вызов `io_uring_submit_and_get_events()` замедлил
`bm_pipe_io_roundtrip` и `bm_pair_pipe_roundtrip` в двух сериях.
В повторе с обратным порядком запуска время партии выросло на 7,68%
и 4,42%. В обоих случаях диапазоны не пересекались. У последовательной
пары write/read при очередной отправке предыдущий запрос уже завершён.
Поэтому при равенстве числа активных операций и числа ещё не принятых
ядром SQE используется обычный `io_uring_submit()`. Выбор не зависит от
дескриптора, размера данных или вида операции.

В целевой серии ACE на `file_read/4096/16` снизил p99 с 43,26 до
17,60 мкс. У Asio с epoll в этих двух сериях было 37,63 и 35,07 мкс.
В полной серии p99 на этой нагрузке составил 21,18 мкс против
55,42 мкс у Asio с epoll. У ACE выше медиана пропускной способности
во всех 36 прикладных сравнениях. Медиана p99 ниже в 32 из 36, включая
все шесть исходных отставаний. При отдельном прогоне шести случаев
совпали только три победы из шести. На остальных трёх TCP-нагрузках
каждая библиотека выиграла по три из шести пар процессов.

Полная серия `benchmarks/compare.py` завершилась без пропусков. Повторный
анализ JSON воспроизвёл отчёты, хэши бинарников проверены. Меньшее время
означает меньшую медиану времени партии. В строках с таймерами собственно
ожидание также входит во время партии.

| Цели | CPU | Раундов ABBA | Повторов в процессе | Минимум, с | Меньшее время у ACE |
|---|---|---:|---:|---:|---:|
| `ace_workloads` и `asio_workloads` | 2,3 | 2 | 4 | 0,08 | 22/22 |
| `ace_workloads` и `asio_uring_workloads` | 2,3 | 2 | 4 | 0,08 | 14/14 |
| `ace_pairs` и `asio_pairs` | все | 1 | 5 | 0,1 | 20/20 |
| `ace_pairs` и `asio_uring_pairs`, pipe и socket | 3 | 1 | 5 | 0,1 | 3/3 |
| `ace_timers` и `asio_timers` | 3 | 1 | 3 | 0,08 | 19/20 |

Итого 78/79 по времени партии. В `timer_batch/1` у ACE получилось
1 004,97 мкс [1 004,44…1 011,97] против 1 004,10 [1 003,94…1 006,42]
у Asio. Это метрика времени партии. Перцентили задержек запросов
сравниваются отдельно в [таблице p99](../benchmarks/README.md#предыдущая-проверка-p99-на-e875098).

В отдельной проверке на CPU 2,3 запускали `4d5e2f0`, новую сборку и Asio
во всех шести порядках. На сторону пришлось шесть процессов по три
повтора от 0,1 с. На `file_read/4096/16` у исходной версии получилось
50,43 мкс, у новой 22,98 мкс, у Asio с epoll 53,25 мкс. Новая версия
опередила обе другие во всех шести перестановках по медиане p99 процесса.
Время партии чтения сократилось на 33,82%. На остальных пяти нагрузках
время партии уменьшилось на 0,33–1,95%, а p99 был менее стабилен.
На `rpc/1/4096` и `rpc_scatter/1/4096` суммарная медиана p99 оказалась
выше Asio на 6,33% и 6,49%, хотя по медианам процессов ACE выиграл
4 из 6 пар в каждом случае. Объединение всех повторов и подсчёт пар
процессов отвечают на разные вопросы.

Проверка 183 конфигураций ACE относительно `4d5e2f0` в порядке ABBA.
Внутри процесса по два повтора для 22 прикладных нагрузок (0,055 с),
111 базовых (0,02 с) и 20 таймеров (0,06 с), по три повтора для десяти
дополнительных замеров (0,055 с) и 20 пар (0,06 с). Указано минимальное
время. Для прикладных нагрузок использованы CPU 2,3, для таймеров CPU 3,
для остальных все CPU. Повторены 45 случаев с замедлением более 5% или
положительной разницей при непересекающихся диапазонах. Во второй серии
порядок BAAB, четыре повтора по 0,075 с или дольше в процессе.

В первой серии `bm_pipe_io_roundtrip` и `bm_pair_pipe_roundtrip`
изменились на −0,6% и −3,7%. В дополнительной проверке на CPU 5
(ABBA BAAB, по три повтора от 0,1 с) получено +1,0% и +1,7%.
Рост на 4–8% не воспроизвёлся.
Три случая `rpc_scatter` с ростом времени партии на 24,6–44,0%
в короткой серии при повторе показали −0,22…−0,92%. Все три диапазона
пересекались. Для `rpc_file` при одном и 16 клиентах получено
−2,57% и −1,08%. Время чтения `file_read/65536/16` изменилось на −1,71%.

Для дополнительного контроля 17 конфигураций каждый запуск выполнялся
в отдельном процессе. Порядок ABBA BAAB повторялся дважды при минимальном
времени 0,1 с. `schedule_throughput` от 1 до 64 раннеров дал от −1,70%
до +0,71%. У `bm_pipe_io_roundtrip` −0,33%. При этом в общем бинарнике
воспроизвелись различия для маленького буфера, отмены одного получателя
и пустого запуска. Эти сценарии отдельно проверены на CPU 3 и собраны
из тех же функций без остальных сценариев. В обоих случаях использованы
те же параметры GCC, один и тот же исходный текст каждой нагрузки и восемь
пар процессов. Изменение медианы времени новой сборки относительно
`4d5e2f0` приведено в процентах.

| Сценарий | Общий бинарник, CPU 3 | Отдельная сборка, CPU 3 |
|---|---:|---:|
| `bm_buffer_materialize<conversion::bytes>/64/1` | +0,10 | −6,31 |
| `bm_channel_cancel_storm/1` | +4,20 | −1,36 |
| `bm_channel_cancel_storm/16` | +1,30 | −1,11 |
| `bm_channel_cancel_storm/128` | −0,80 | −2,90 |
| `bm_repeated_short_run/1/0` | +3,70 | −0,70 |

Эти операции не отправляют запросов в io_uring. Разница чувствительна
к составу бинарника. В общем бинарнике для одного получателя и пустого
запуска новая сборка была медленнее в семи из восьми пар на CPU 3.
Проверка с другим составом не отменяет этот результат. Точная причина
на уровне машинного кода не установлена.

## 2026-12-30. TCP, отмена получателя канала и пустой запуск

Исходный коммит `e875098`, дополнительно сохранена сборка `4d5e2f0`.
Окружение Linux 7.3.8-arch1-1, Ryzen 5 7500F, governor performance,
GCC 16.2.1, C++23, `-O3 -DNDEBUG`, liburing 2.15, Boost 1.92.0,
Asio 1.38.2, Google Benchmark 1.8.4. Сценарии, размеры партий и
проверки полезной нагрузки остались прежними. TCP использует IPv4
loopback с `TCP_NODELAY`, файловая часть — tmpfs.

В `bm_channel_cancel_storm/1` есть создание дочерней задачи, ожидание
`bus<int, 1>`, отмена, join и полный цикл запуска диспетчера. Единственный
раннер обновлял общий счётчик активности при переходах через нулевую
нагрузку, а при завершении проверял нагрузку повторно. В таком пуле нет
миграции между раннерами. Достаточно acquire-проверки локального счётчика.
Синхронизация списка ожидающих канала при этом сохраняется.

Первичный контроль на CPU 3 с чередованием ABBA BAAB дважды, восемь
пар процессов по одному повтору от 0,1 с. Пустой запуск ускорился
с 4,81 до 3,00 нс, медиана времени партии отмены одного получателя
снизилась со 137,98 до 131,71 нс. По парам процессов улучшение было
в 8/8 и 5/8 соответственно. Для 16 и 128 получателей в этой серии
медианы выросли на 1,50% и 1,14%.

Для TCP проверены раздельные варианты регистрации дескриптора кольца,
`IORING_RECVSEND_POLL_FIRST`, комбинация двух вариантов и
`IORING_SETUP_SINGLE_ISSUER`. Проверка использовала отдельную сборку
`io_ace.cpp` с одинаковыми сценариями. Из них для дальнейшей проверки
выбран режим одного отправителя, соответствующий существующему владению
кольцом. На CPU 2,3 в восьми парах процессов по два повтора от 0,08 с
при изменении только этого флага p99 на `rpc/1/4096` снизился
с 33,28 до 30,98 мкс, на `rpc_scatter/1/4096` с 36,80 до 30,66 мкс.
На `rpc/1/64` он вырос с 19,52 до 21,25 мкс. На 16 клиентах изменения
были в пределах 1%. Сравнение не измеряет время внутри ядра и не даёт
оснований приписывать весь разброс p99 стоимости одного системного вызова.

В полной серии 79/79 сравнений дали меньшую медиану времени партии у ACE.
Это сравнение медиан, не гарантированное преимущество каждого запуска.
Например, у одиночного таймера в `timer_batch/1` медианы 1 005,28 и
1 006,29 мкс, диапазоны пересекаются. В 36 прикладных парах p99 у ACE
меньше в 33 случаях. Два отставания приходятся на одну нагрузку
`rpc_scatter/1/4096`, сравниваемую с разными вариантами Asio. Третье —
чтение 64 КиБ с глубиной 16 против Asio с epoll и файловым потоком.

| Цели | CPU | Раундов ABBA | Повторов в процессе | Минимум, с | Меньшее время у ACE |
|---|---|---:|---:|---:|---:|
| `ace_workloads` и `asio_workloads` | 2,3 | 2 | 4 | 0,08 | 22/22 |
| `ace_workloads` и `asio_uring_workloads` | 2,3 | 2 | 4 | 0,08 | 14/14 |
| `ace_pairs` и `asio_pairs` | все | 1 | 5 | 0,1 | 20/20 |
| `ace_pairs` и `asio_uring_pairs`, pipe и socket | 3 | 1 | 5 | 0,1 | 3/3 |
| `ace_timers` и `asio_timers` | 3 | 1 | 3 | 0,08 | 20/20 |

Команды для двух прикладных серий из корня проекта после сборки release.

```sh
taskset -c 2,3 python3 -B benchmarks/compare.py --ace build-bench/ace_workloads \
  --asio build-bench/asio_workloads --filter '^bm_pair_' --min-time 0.08 --repetitions 4 --rounds 2
taskset -c 2,3 python3 -B benchmarks/compare.py --ace build-bench/ace_workloads \
  --asio build-bench/asio_uring_workloads --filter '^bm_pair_(rpc|file_read)' --min-time 0.08 --repetitions 4 --rounds 2
```

В контроле относительно `e875098` использованы 183 конфигурации,
по схеме ABBA предыдущего раздела. Проверено побайтовое совпадение
всех пяти исходных бинарников с сохранённой сборкой. В десяти
конфигурациях TCP различия медиан времени партии составили от −1,4%
до +1,1%. В повторную проверку включены все замедления свыше 5% и
все замедления без пересечения диапазонов времени партии.

При обратном порядке BAAB перепроверены 20 конфигураций, по четыре
повтора от 0,075 с в каждом процессе. Длительность чтения 64 КиБ
с глубиной 16 сначала выросла на 10,2%, в повторе разница составила
+0,97% с пересечением диапазонов. Время пустого запуска с четырьмя и
восемью раннерами сначала выросло на 52,8% и 21,7%, в повторе снизилось
на 10,66% и 15,10%. В основной серии пустой запуск одного раннера
ускорился на 37,0%, отмена 1, 16 и 128 получателей на 10,5%, 2,1%
и 0,9% соответственно. У `spawn_join` первоначальная разница +8,0%
при повторе составила −0,78%.

В отдельной проверке на CPU 3 запускали сборки `4d5e2f0`, `e875098`
и новую во всех шести порядках, по три повтора от 0,08 с на процесс.
Медианы пустого запуска 4,59 / 4,78 / 2,99 нс. Для одного получателя
128,86 / 141,57 / 126,00 нс. Новая сборка быстрее `e875098` в 6 из 6
пар процессов на пустом запуске и в 5 из 6 на отмене одного получателя.
На 128 получателях медиана выросла на 1,42%, в 5 из 6 пар новая версия
была медленнее. В основной серии это отличие имело обратный знак.

Отдельно проверены все три расхождения p99 из полной серии на CPU 2,3.
Исходная сборка, новая и две версии Asio по два раза занимали каждую
позицию в блоке из четырёх процессов. Восемь процессов на сторону,
три повтора от 0,1 с в каждом. На `rpc_scatter/1/4096` получено
23,93 / 24,13 / 25,86 / 25,41 мкс. Новая сборка опередила Asio с epoll
в 4 из 8 пар процессов и Asio с io_uring в 7 из 8. На чтении 64 КиБ
с глубиной 16 медианы 98,81 / 97,28 / 140,29 / 343,04 мкс.
Общее преимущество по p99 при всех порядках запуска не подтверждено.

В парном сравнении TCP на CPU 2,3 с перестановками трёх сборок
p99 у ACE меньше Asio в семи из восьми конфигураций, на CPU 4,5 —
в шести из восьми. Обе серии дали более высокую медиану p99 на
`rpc/1/4096` против Asio с epoll, на 8,1% и 7,7%. В полной серии
эта же пара дала 32,38 против 49,41 мкс в пользу ACE. При этом медиана
p50 у ACE была ниже Asio во всех восьми сценариях на обеих парах CPU.
В таблицах [сравнения TCP](../benchmarks/README.md#tcp-при-смене-порядка-запуска)
приведены все строки. Наблюдаемые сдвиги длинного хвоста зависят
от серии и CPU. Причина расхождения в этом TCP-сценарии полностью
не установлена.

Дополнительно проверены 15 случаев в отдельных процессах. Порядок
ABBA BAAB повторялся дважды при минимальном времени 0,1 с.
На `schedule_throughput` от 1 до 64 раннеров отличия составили
от −1,84% до +1,07%. На `bm_pipe_io_roundtrip` −0,79%, на
`bm_pair_pipe_roundtrip` −0,50%. Для трёх микробенчмарков без
вызовов диспетчера и io_uring проверено влияние размещения кода.

| Нагрузка | Штатный повтор BAAB | Восемь пар процессов | Дополнительная сборка, CPU 3 |
|---|---:|---:|---:|
| `bm_intrusive_queue_move/0` | +36,43% | +37,86% | −5,56% |
| `bm_buffer_materialize<conversion::text>/64/1` | +10,81% | +10,82% | −1,37% |
| `bm_buffer_materialize<conversion::clone>/4096/1` | +14,44% | −0,50% | +1,59% |

В штатных бинарниках три функции имеют разные начальные адреса, но
одинаковые последовательности инструкций после исключения адресов
переходов, вызовов и RIP-смещений. В диагностической сборке обе версии
компилировались с `-falign-functions=64`. Для каждой функции выравнивание
по границе 64 байт совпало, использованы восемь пар процессов. Влияние
состава и размещения кода существенно. Это не доказывает конкретную
микроархитектурную причину. Измеренные замедления в штатном бинарнике
сохранены в отчёте. Настройки сборки проекта не менялись.
