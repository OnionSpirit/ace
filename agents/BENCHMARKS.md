# ACE Framework - Benchmarking Guide

> Активные benchmark-карточки, их статусы и результаты новых измерений находятся в `board/Tasks/benchmarks/`. Этот документ хранит инвентарь сценариев, методику и исторические результаты; не является вторым активным backlog.

Дата актуализации: 2026-09-25.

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
ninja -C build-bench ace_benchmarks
./build-bench/ace_benchmarks
```

Для существующего build-каталога:

```bash
meson setup build-bench --reconfigure -Dbenchmarks=true
ninja -C build-bench ace_benchmarks
./build-bench/ace_benchmarks
```

Бенчмарки используют Google Benchmark. Опция `-Dbenchmarks=true` добавляет
wrap-зависимость `google-benchmark` и цель `ace_benchmarks`. Цель собирается как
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
| `benchmarks/benchmarks.cpp` | 29 numbered benchmark scenarios (BM1-BM29). |

## Инвентарь

| # | Бенчмарк | Что измеряет |
|---|----------|-------------|
| BM1 | `bm_cutex_race_capture` | Пропускная способность cutex capture/release, 8 runner-ов x 100k. |
| BM2 | `bm_cutex_race_sync` | Cutex с rescheduling и миграцией waiter-ов. |
| BM3 | `bm_timer_parallel` | Масштабируемость clock: 100k таймеров на 4 runner-ах. |
| BM4 | `bm_spawn_cancel` | Массовый spawn и немедленный cancel. |
| BM5 | `bm_timer_ordering` | Доставка таймеров 0..501 ms. |
| BM6 | `bm_multi_runner_cutex` | Целостность счётчика под cutex на 4 runner-ах. |
| BM7 | `bm_channel_push_pull` | Push/pull цикл dynamic bus, 100k сообщений. |
| BM8 | `bm_spawn_join` | Задержка цикла spawn + join. |
| BM9 | `bm_timeout_short` | Пропускная способность clock: 20k таймеров по 1 ms. |
| BM10 | `bm_compose_and`, `bm_compose_or` | Накладные расходы AND/OR-композиций. |
| BM11 | `bm_schedule_throughput` | Attach/yank/release цикл диспетчера, 200k задач. |
| BM12 | `bm_io_buffer_append` | Сборка scatter-gather buffer через append + assemble. |
| BM13 | `bm_io_buffer_clone` | Глубокое копирование `io::buffer`. |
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
and environment are recorded in `board/Tasks/benchmarks/BM27.md` and issue B60.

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
| `tests/cutex_fixture.cpp`: `cutex_fixture.cutex_race_resheduling` | 800k capture/sync операций | `bm_cutex_race_sync` (BM2) |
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
Полный protocol и paths: `board/Tasks/benchmarks/BM27.md`.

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
разница CPU-медиан укладывается в межсерийный разброс. Параметры и 80 измерений
описаны в [BM28](../board/Tasks/benchmarks/BM28.md).

## Проверка B89/B90 — 2026-11-14

Для очереди используется существующий BM27 с 6000 NOP на одном runner,
для отмены — BM21 с 1/10/100 ожидающими чтениями. Реальный io_uring в
текущей среде возвращает EPERM. Benchmark-runner сообщает ошибки этих
сценариев, поэтому сопоставимых результатов времени здесь нет.

### BM29. bm_buffer_materialize

В `benchmarks/benchmarks.cpp` сравниваются string, byte vector и clone для 64, 4096 и 1048576 байтов в 1, 16 или 64 фрагментах. Проверки корректности вынесены в io_buffer_fixture.

[Карточка](../board/Tasks/benchmarks/BM29.md).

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
