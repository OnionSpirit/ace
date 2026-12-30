# ACE Framework - Project Navigation Index

Дата актуализации: 2026-09-21.

Этот документ описывает текущую архитектуру, публичные API, инварианты и файловую
карту ACE. Он намеренно ссылается на файлы и символы, а не на номера строк:
реализация header-only и быстро меняется. Пользовательский quick start и примеры
находятся в `README.md`; правила тестирования, benchmarks и известные проблемы -
в `TESTING.md`, `BENCHMARKS.md` и `ISSUES.md`.

Документы `TESTING.md`, `BENCHMARKS.md` и `ISSUES.md` сохраняют технический контекст, инвентарь и результаты проверок. Отдельные описания выполненных задач удалены; их история доступна в Git.

## Оглавление

1. [Быстрый старт и сборка](#быстрый-старт-и-сборка)
2. [Точка входа и конфигурация](#точка-входа-и-конфигурация)
3. [Корутины](#корутины)
4. [Комбинаторы](#комбинаторы)
5. [Управление задачами](#управление-задачами)
6. [Каналы и cutex](#каналы-и-cutex)
7. [I/O ownership](#io-ownership)
8. [Сеть](#сеть)
9. [Файлы и консоль](#файлы-и-консоль)
10. [Dispatcher, runner и routing](#dispatcher-runner-и-routing)
11. [io_uring и clock](#io_uring-и-clock)
12. [Service, arena и tools](#service-arena-и-tools)
13. [Критические ограничения](#критические-ограничения)
14. [Файловая карта](#файловая-карта)
15. [Тесты, сборка и coverage](#тесты-сборка-и-coverage)

## Быстрый старт и сборка

ACE - header-only C++ coroutine framework для Linux поверх `io_uring`. Один
`runner` исполняется на поток; `dispatcher` распределяет задачи между runners.

```cpp
#include <ace/ace.h>

ace::task hello() {
    co_return;
}

int main() {
    ace::schedule(hello());
    ace::run();
}
```

Основные команды:

```bash
meson setup build
meson compile -C build

meson setup build-tests -Dtests=true
meson compile -C build-tests
meson test -C build-tests
```

`ace::run()` блокирует вызывающий поток до завершения event loop. Проект использует
C++23 для своей test-конфигурации; требования к consumer build и актуальные
пользовательские команды следует сверять с `README.md` и `meson.build`.

## Точка входа и конфигурация

### Прямой вход

`include/ace/ace.h` экспортирует основной путь `ace::schedule(task)` +
`ace::run()`. `schedule()` принимает `ace::task`; typed `ace::async<T>` нужно
передавать через предусмотренный runner path или `ace::task_wrap()`.

### `co_main`

`include/ace/core/entry.h` содержит weak-entry integration:

```cpp
#include <ace/ace.h>

auto co_main(int argc, char** argv) -> ace::entry {
    co_return 0;
}
```

`ace::entry` является async-результатом с `entry_result::code`. Конкретный режим
entry выбирается Meson option `ace_entry`; fallback executable проверяется
отдельным tooling test, когда этот режим включён. Успешный co_return задаёт
код процесса, необработанное исключение или отмена возвращают EXIT_FAILURE.

### Конфигурация

`include/ace/core/config.h` определяет `ace::cfg::config`, глобальный
`ace::cfg::g_config`, compile-time `ace_param<Tag>` и `detail::resolve<Tag>()`.
`ace::cfg::init()` из `include/ace/core/entry.h` применяет параметры перед стартом
dispatcher.

Ключевые поля:

| Поле | Назначение |
|------|------------|
| `_runners_amount` | Количество runners; по умолчанию один. |
| `_max_allocation_size` | Общий лимит arena; `0` отключает лимит. |
| `_breach_memory_limit` | Разрешить transient malloc fallback вместо `std::bad_alloc`. |

После изменения `_runners_amount` вызывается `ace::reload()`. Смена количества
runner-ов требует отсутствия активных задач и припаркованных channel/cutex waiters.

## Корутины

Основные определения находятся в `include/ace/core/async.h` и
`include/ace/core/traits/promise.h`.

| Тип | Rule | Старт и назначение |
|-----|------|--------------------|
| `ace::async<T>` | `lazy_rule` | `initial_result()` возвращает `std::suspend_always`; запускается ожиданием или планированием. |
| `ace::promise<T>` | `eager_rule` | `initial_result()` возвращает `std::suspend_never`; тело начинает выполняться при вызове. |
| `ace::automaton<T>` | `automaton_rule` | `initial_result()` возвращает `std::suspend_always`; ленивый источник `co_yield` значений. |
| `ace::generator<T>` | `std::generator<T>` | Синхронная single-pass последовательность с range-for, стандартным владением frame и исключениями в итераторе. |
| `ace::task` | `lazy_rule<void>` | Move-only lazy void coroutine, основной тип для `schedule()`. |
| `ace::suspend` | - | Алиас точки приостановки `std::suspend_always`. |

`ace::async<T>` и остальные `async<..., Rule>` move-only. Promise frame хранит
runner/router state, waiters, lifecycle status, roaming/polling flags и return или
yield storage. `initial_suspend()` делегирует `Rule::initial_result()`, а
`final_suspend()` сохраняет frame до корректного освобождения observers.

Деструктор `async` проверяет наличие фрейма. После перемещения в `spawn`
или в очередь у источника остаётся пустой дескриптор, и очистка ему не нужна.
Для непустой корутины `release_owner()` выполняет отмену при необходимости,
будит ожидающих, снимает роутер и освобождает ссылку владельца. При последней
ссылке фрейм уничтожается, поэтому обращаться к promise после этого нельзя.

В `promise_traits` одна структура `promise_flags _flags` с битами
`roaming`, `polling`, `visit_only` и `retained_operation`. Все биты
разделяют одну область памяти. Передача узла между раннерами сериализует
доступ, одновременная запись разных битов не поддерживается.

При прямом ожидании `await_suspend()` передаёт слот и roaming вызывающей
корутине. Последующие проверки идут через `future_handle::poll()`.
Обычный awaitable повторяет `await_ready()`. Вложенный `async` получает
`poll_context` текущего родителя на время вызова, передаёт ему политику
миграции и владение активным роутером, включая повторную парковку.
Адрес родителя в ребёнке не сохраняется. `co_yield` сбрасывает
`_pending_poll`, поскольку обходит `await_transform()` и может следовать
за уже разрушенным временным awaitable.

`unhandled_exception()` сохраняет `std::exception_ptr` и отмечает
`e_failed` только у завершившейся корутины. Прямой `await_resume()`
извлекает исключение и перебрасывает его до чтения результата. Повторное
потребление ошибки даёт `std::logic_error`. Родитель может поймать ошибку,
продолжить выполнение и вернуть собственный результат. Неизвлечённая
ошибка диагностируется при освобождении владельца. Контракт `join()`
через `false` или `std::nullopt` сохранён.

Флаги занимают байт рядом с отдельным признаком `_has_trace`. Это разные
области памяти в модели C++. `track()` при первом вызове выделяет ID
из полного диапазона `size_t` и возвращает его при повторных вызовах
даже после перемещения владельца. ID освобождается с фреймом. Одновременные
вызовы `track()` для одного фрейма требуют внешней синхронизации.

Таблица `control_block::router_ops` одна на тип promise. В префиксе
хранится указатель на неё. Из адреса префикса `frame_address()` получает
адрес следующего за ним фрейма. Встроенный `promise_router` создаётся
по этому адресу на время операции. Для пользовательского типа роутера
сохраняется `std::optional` в `mandatory_locals`, чтобы один раз создать
его по готовому coroutine handle. Все наблюдатели используют тот же объект.
Слот `_runner_router` независимо владеет роутером ожидания в арене и
при передаче перемещает только указатель.

### Automaton

`automaton_rule::initial_result()` возвращает `std::suspend_always`: automaton не
выполняет тело при одном только создании. После spawn внешний
`async_handle<T, automaton_rule>` управляет продвижением и потреблением значений:

- `co_await handle.ping()` продвигает automaton до следующего `co_yield` или
  terminal result и потребляет одно доступное значение;
- `co_await handle.join()` реализует ping + cancel для активного automaton;
- деструктор специализированного handle отменяет ещё активный automaton;
- terminal `co_return` доступен через тот же ping/join result path.

```cpp
ace::automaton<int> sequence() {
    co_yield 1;
    co_yield 2;
    co_return 3;
}

ace::task consume_sequence() {
    auto handle = co_await ace::spawn(sequence());
    auto first = co_await handle.ping();
    auto second = co_await handle.ping();
    auto final = co_await handle.ping();
    co_return;
}
```

`include/ace/core/async_handle.h` содержит `join_handler`, `ping_handler` и
`automaton_join_handler`. Обычный `join()` ждёт terminal status; automaton join
читает следующее значение и применяет cancellation contract.
При перемещении конструктор `async_handle` меняет пустой дескриптор
с исходным через `control_block_handle::swap()`. Счётчик ссылок остаётся
тем же, деструктор источника не отменяет перемещённый automaton.
При нескольких регистрациях обычного join очередь сохраняет каждого
ожидающего до завершения задачи. Это не даёт гарантий параллельного
использования handle с разных потоков или копирования move-only результата.
Отмена корутины, ожидающей `ping()` или `join()`, снимает регистрацию
`_yield_waiter` и возвращает owning node runner-у для cleanup (B85).
Следующее значение и сам automaton остаются доступны; повторная отмена без
новой регистрации не возвращает узел повторно. Определение
`promise_router::cancel_yield()` находится в `runner.h`, где доступен `reattach()`.

### Lifecycle и control block

`include/ace/core/control.h` содержит intrusive `control_block` и copyable
`control_block_handle`. Lifecycle различает initialized, suspended, yielded,
finished, failed и canceled states. `observe()` создаёт handle для join/cancel,
router forwarding и чтения return/yield value. Coroutine frame уничтожается после
освобождения ownership и всех наблюдателей. Move-assignment `async` сначала
помечает прежнюю незавершённую корутину как `e_canceled`, пробуждает
ожидающих и отменяет активный роутер. При self-move ничего не меняется (B40).

## Комбинаторы

`include/ace/core/compose.h` реализует:

| Операция | Поведение |
|----------|-----------|
| `left or right` | Race; отменяет проигравшего observer. |
| `left and right` | Ждёт оба результата. |
| `sender >> responder` | Передаёт результат следующей функции или coroutine function. |

Типы результатов `or`:

| Операнды | Результат |
|----------|-----------|
| `void`, `void` | `int` с индексом победителя. |
| `T`, `void` или `void`, `T` | `std::optional<T>`. |
| `T`, `U` | `std::variant<T, U>`. |

Типы результатов `and`:

| Операнды | Результат |
|----------|-----------|
| `void`, `void` | `void`. |
| `T`, `void` или `void`, `T` | `T`. |
| `T`, `U` | `std::tuple<T, U>`. |

Variadic chains из трёх и более operands представлены
`or_await_composed`/`and_await_composed`. Для capturing обычного callable в
`operator>>` forwarded результат принимается по значению или `const&`, но не по
изменяемой `T&`.
Результаты composition могут быть move-only. Variadic OR использует уникальные
типы variant, а победа void-operation выбирает `std::monostate` при смешанных
типах. При частичной публикации observers и исключении уже созданные handle
отменяются. AND считает завершения на исходном runner без дополнительных
join и очереди. Ошибка внутри операнда отменяет соседние ветви и доходит до
await_resume вызывающей корутины. После миграции observer передаёт узел
на исходный runner до записи результата. Для отдельного операнда
`reattach(target)` целевой runner возвращает узел без вызова awake, чтобы
отмена проигравшего OR на исходном runner не пересекалась с чтением статуса.
Обычный `co_await reattach(target)` по-прежнему переносит выполнение на target.

Pipe хранит movable rvalue-операнды и сохраняет категорию callable;
время жизни заимствованных operands ограничивает время жизни операции.

## Управление задачами

### Dispatcher API

`include/ace/core/dispatcher.h` экспортирует:

| Функция | Назначение |
|---------|------------|
| `ace::schedule(task&&, runner*)` | Поставить task в event loop, опционально на конкретный runner. |
| `ace::run()` | Запустить блокирующий event loop. |
| `ace::empty()` | Проверить, idle ли все runners. |
| `ace::reload()` | Применить новое количество runners. |
| `ace::interrupt()` | Отправить `e_break`. |
| `ace::terminate()` | Отправить `e_shutdown`. |
| `ace::reset_signal()` | Очистить signal pipe. |

### Spawn и post

`include/ace/futures/spawn.h` ставит coroutine в конец очереди и возвращает
`async_handle`. `include/ace/futures/post.h` использует front queue для
приоритетного запуска. Typed async поддерживается runner carrier path; valued
`join()` возвращает `std::optional<T>`.

Carrier привязывается к runner, которому передали исходную typed задачу или
automaton. Пустая задача отклоняется до доступа к promise. Перемещение runner
перепривязывает queued tasks; moved-from runner получает пустую insertion queue.
Уничтожение runner освобождает его runnable nodes. Перемещение и уничтожение
требуют синхронизации с producers и завершения внешних регистраций.

```cpp
ace::async<int> calculate() {
    co_return 42;
}

ace::task parent() {
    auto handle = co_await ace::spawn(calculate());
    auto result = co_await handle.join();
    co_return;
}
```

Другие futures:

| API | Назначение |
|-----|------------|
| `ace::reattach(runner*)` | Мигрировать coroutine на указанный runner. |
| `ace::roaming(bool)` | Разрешить или запретить runner migration. |
| `ace::get_runner{}` | Получить текущий runner. |
| `ace::polling(bool)` | Перевести task в low-priority service pool. |
| `auto guard = co_await ace::backup(payload)` | Локальная страховка при отмене. `guard.detach()` отключает срабатывание. |

## Каналы и cutex

### Channel

`include/ace/futures/channel.h` реализует bounded cooperative channel с режимами
SPSC, MPSC и MPMC. Основные операции: synchronous `push`, awaitable `pull`,
`pending_push` и stream-like `operator<<`/`operator>>`. Короткие aliases `local`,
`bridge`, `funnel` и `bus` зависят от include-order правила, описанного ниже.
Dynamic queues используют queue-local reclamation: MPSC producers синхронизируют
tail handoff через `acq_rel`, MPMC сериализует только competing consumer
head/reclamation transitions, а freelist metadata защищена отдельным per-instance
gate. Bounded MPSC/MPMC публикуют готовность каждого слота через поколение.
У канала две intrusive очереди ожидания под локальной блокировкой. Перед парковкой
router повторно проверяет следующий FIFO slot. Отмена снимает конкретный узел за
O(1) и при необходимости передаёт пробуждение следующему. Runner держит router
до dequeue, включая немедленное пробуждение. Счётчик припаркованных операций
препятствует смене числа runner-ов через reload. Bounded pending_push владеет значением с момента вызова.
При немедленной отправке bounded pending_push не создаёт waiter и возвращает
полноценный завершённый promise. Для одного статического слота достаточно
уведомить одну сторону. При нескольких слотах сохраняется проверка второй
очереди на случай публикации с нарушением порядка резервирования.
При повторной парковке channel router передаёт ошибку выделения в ожидающую
корутину через await_resume. Для pending_push действует контракт eager promise.
Повторное ожидание pull после отказа допустимо.

`runner::retain_operation()` сохраняет привязку роутера до извлечения
узла владельцем. `resume_operation()` публикует его без чтения битовых
полей на чужом потоке. Отмена может снять роутер до извлечения, но само
удержание раннера снимает только владелец. Для операций, удерживающих
исходный раннер до публикации, предусмотрены `register_external_operation()`
и `release_external_operation()`. Оба вида удержания учитываются в `reload()`.

### Локальный backup

В `futures/backup.h` команда возвращает неподвижный guard, который заимствует
контрольный блок фрейма без счётчика. Конструирование вне фрейма запрещено.
Без сохранения результата guard исчезает в конце выражения. Синхронный
функтор хранится по значению. Активные guard вызываются при разрушении
отменённого фрейма в обратном порядке создания. Поддерживаются сигнатуры
без аргументов и с `ace::promise_lifecycle`. Исключение из синхронного
callback диагностируется и не прерывает очистку остальных объектов.

При выходе из области видимости, `detach()` и исключении из тела корутины
страховка не срабатывает. Прежних `insure`, `emergency` и флага конфигурации
больше нет. Отмена и потеря владельца выставляют статус до освобождения
фрейма. Внешние наблюдатели и I/O могут задержать освобождение, а также
изменить поток выполнения деструктора.

Для возврата `ace::task` резервируется обёртка, которая владеет closure до
завершения задачи. Готовая lazy-задача хранится напрямую. При срабатывании
задачи планируются независимо через `schedule()`, порядок завершения не
гарантирован. Отказ публикации из деструктора завершает процесс.
При остановке диспетчер после присоединения workers освобождает очереди
всех раннеров до их разрушения. Повторный обход учитывает публикацию в
ранее обработанную очередь без запуска нового пользовательского кода корутин.
Диспетчер отклоняет повторный `ace::run()` во время остановки через
`std::logic_error`. Иначе синхронный callback мог бы бесконечно ждать
освобождения того самого узла, который сейчас его вызывает.

### Cutex

`include/ace/futures/cutex.h` реализует cooperative userspace mutex. Fast path -
atomic counter без syscall; slow path помещает suspended task в roaming MPSC
queue. `cutex::proxy` обеспечивает RAII, `capture()` сохраняет runner, а `isolate()`
разрешает migration к runner владельца. Ожидание временно задаёт политику
roaming, при возобновлении восстанавливается исходное значение. После `isolate()`
нужно дождаться `release()` для возврата на исходный runner. Для вложенной
lazy-задачи адрес активного runner доступен до привязки promise.
При внешнем уведомлении без runner сохраняется адрес ожидающего.
При принудительном уничтожении приостановленного фрейма обе точки destroy
используют `detail::destroy_frame`. Для локального guard проверяются границы
уничтожаемого фрейма. Вложенная eager-корутина сохраняет обычную диагностику
пропущенного release. После `isolate()` guard вне уничтожаемого фрейма требует явного
release до уничтожения, в том числе при косвенном владении через unique_ptr.

Свободный cutex захватывается одним CAS без выделения router. Если владелец
вышел между await_ready и await_suspend, захват повторяется до аллокации.
При конкуренции redirect освобождает временный router на регистрирующем
runner до увеличения счётчика. Если cutex уже свободен, runner сразу
возобновляет задачу. Иначе после резервирования выполняются только
закрепление исходного runner и публикация готового узла без аллокаций.
Извлечение сериализует сама roaming MPSC queue. Если владелец видит
резервирование до привязки узла, он повторяет извлечение с yield. При
вытеснении публикующего потока передача ждёт его продолжения.
Для отдельного `cutex_control` сохранена секция под `atomic_flag`, поскольку
низкоуровневый `notify()` допускает вызов без парного захвата.
Отказ арены или уничтожение до redirect не освобождает чужой захват.
Обычный unlock больше не создаёт задачу для `pending_notify()`. После `isolate()` обязателен ручной `release()`:
деструктор `noexcept(false)` сначала освобождает cutex, затем сообщает
`std::logic_error`, если release пропущен. При обычном выходе исключение можно
перехватить; бросать его во время раскрутки другого исключения небезопасно (B11).

## I/O ownership

`include/ace/io.h` определяет общий ownership contract для `io::entity`,
`io::link`, query types и `io::guard`.

Ожидающий I/O готовит router до setup_query. При нехватке памяти возвращается
`-ENOMEM` без публикации запроса. Для отложенного close дескриптор остаётся
под RAII до принятия операции ядром или контроллером. Если задача не стартует
или публикация не удалась, дескриптор закрывается синхронно. После принятия
операции повторное закрытие по тому же номеру исключено.

### Entity и link

- `io::entity` и `io::link` move-only и являются единственным владельцем FD;
- move construction переносит FD и инвалидирует source;
- move assignment сначала освобождает старый destination FD, затем принимает
  incoming ownership и перепривязывает guard к destination fields;
- self-move assignment является no-op и сохраняет ownership;
- state-machine transitions используют `consume()`/`extract()` и потребляют
  предыдущую entity;
- destructor guard закрывает оставшийся owned FD через fire-and-forget I/O path.

### Close contract

`entity::close()` немедленно инвалидирует entity и передаёт sole ownership FD
возвращаемому owning `io::close_query`. Если такой query уничтожен до submission,
его destructor всё равно инициирует ровно одно закрытие; после submission close
не отменяется. Повторный `entity::close()` возвращает ready no-op result.

Напрямую созданный `io::close_query(fd)` является non-owning: caller сохраняет
ownership до await/submission, а уничтожение не ожидавшегося query не закрывает
FD. Это намеренное различие зафиксировано в
[N4](ISSUES.md#n4-ownership-напрямую-созданного-и-entity-owned-close_query-различается).

### Binary read contract

- `io::read_query` и сетевые receive queries возвращают raw bytes и не добавляют
  NUL terminator;
- exact-size binary read не пишет за фактически прочитанным диапазоном;
- `transport_entity::recv(std::vector<T>&)` пишет только в существующие
  `size() * sizeof(T)` bytes, не в spare capacity;
- `transport_entity::recv(std::string&)` пишет только в существующие `size()`
  bytes;
- caller заранее изменяет logical size vector/string до требуемого writable
  диапазона; receive operation сама container не resize-ит.

`io::buffer` предоставляет chunked scatter-gather storage: `expand`, `append`,
`prepend`, `shape`, `assemble`, `disassemble`, `clone`, `clear`, `len` и `as<T>`.
Move assignment освобождает прежние chunks и собранный iovec destination,
переносит состояние source и оставляет source пустым; self-move сохраняет буфер.
`io::link` добавляет fire-and-forget `write`/`writeln`, async `read` и
`read_buf`.

## Сеть

`include/ace/net.h` строит move-consuming state machine поверх I/O entities:

```text
TCP socket -> socket_entity -> bind -> stream_mode_entity
                                      -> connect -> connection
                                      -> listen -> listener -> accept -> connection

UDP socket -> socket_entity -> bind -> net_interface
                                      -> connect -> connection
```

Валидные запросы `bind`, `connect` и `listen` потребляют source при создании,
копируют входной адрес и владеют FD до завершения. Ошибка ядра возвращает
invalid entity с errno и закрывает FD. Неверный текст адреса возвращает EINVAL
до submission, source можно использовать повторно. Запросы `fs::file::open*`
забирают путь при создании; успешный FD остаётся во владении запроса до resume.
Для отменённых переходов исходный CQE и отдельно отправленный cancel CQE
дренируются до освобождения адреса запроса. Отправка отмены выполняется
на потоке, которому принадлежит ring. Для in-frame запроса coroutine frame
удерживается до дренирования CQE, включая discard eager результата.

Основные aliases и API:

| Тип | Назначение |
|-----|------------|
| `socket_tcp` | IPv4 TCP socket factory. |
| `socket_udp` | IPv4 UDP socket factory. |
| `socket_raw` | IPv4 raw socket factory. |
| `connection` | Connected IPv4 transport с `send`, `recv`, `recv_buf`. |
| `net_interface` | Indirect IPv4 transport с `sendto`, `recv`, `connect`. |
| `listener` | IPv4 listener с `accept`. |
| `connection_link` | Высокоуровневый `io::link` для connection. |

Фабрики `socket_tcp_v6`, `socket_udp_v6`, `socket_raw_v6` используют
`sockaddr_in6`; IPv4 фабрики используют `sockaddr_in`. Перегрузки с `in_addr_t`
доступны для IPv4. Текстовые перегрузки разбирают ровно переданный диапазон.
`accept(addr, port)` валидирует текст и принимает следующее соединение.
Typed `send/recv/sendto` проверяют длину до умножения и возвращают
`-EOVERFLOW` без submission для длины за пределами SQE.

`connection::recv_buf()` возвращает eager `promise<io::input_t>` и требует
`co_await`. Оба buffer-read пути сохраняют накопленные bytes при EOF;
пустой EOF возвращает `unexpected(0)`, ошибка — положительный errno с
приоритетом над partial data (B24). `io::link::read_buf()` остаётся lazy.
Высокоуровневый `connection_link::read()` и `read_buf()` используют тот же
cancelable `net::recv_query` через io_uring; они не выполняют blocking `::recv`
на runner thread.

## Файлы и консоль

`include/ace/fs.h` определяет move-consuming `ace::fs::file`, async open queries и
`file_link`. Чтение и запись через file_link продвигают общую позицию FD;
низкоуровневый read_query сохраняет explicit/default-offset semantics (B86).
`open_rdonly`, `open_wronly` и `open_rewrite` возвращают query;
`open_rewrite` использует truncate semantics. Self-move assignment `fs::file`
сохраняет pathname и состояние владения FD; обычное move assignment переносит
оба компонента.

`include/ace/console.h` определяет `ace::console::input`, `print` и `println`.
Свободные короткие aliases в namespace `ace` доступны только при корректном
include order, описанном в ограничениях.

## Dispatcher, runner и routing

### Dispatcher и runner

`dispatcher` из `include/ace/core/dispatcher.h` владеет runners. Главный поток
исполняет первый runner внутри `run()`, остальные обслуживаются persistent
`std::jthread`. Автоматический O(1) power-of-two-choices selector сравнивает
rotating anchor и случайного peer по атомарному runnable load.
При поддержке 128-битного целого верхняя половина произведения 64-битного
случайного значения на `runners - 1` даёт индекс в диапазоне от нуля до
`runners - 2`. После прибавления единицы смещение всегда ненулевое
и меньше числа раннеров. На других компиляторах остаётся деление с остатком.

| Операция | Сложность | Примечание |
|----------|-----------|------------|
| automatic `schedule` selection | O(1) worst-case | два relaxed load и thread-local xorshift/cursor |
| runnable load publish/release | O(1) worst-case | atomic RMW; activity notify только на 0↔1 transition |
| local attach/reattach | O(1) amortized | local queue, без межrunner contention |
| external attach/reattach | O(1) amortized | один target MPSC; Nukes freelist transitions сериализованы per-runner |
| runner source fairness | O(1) worst-case | каждые 16 извлечений раннер даёт ход второму источнику. При массовом срабатывании таймеров часть повторного внешнего хода доступна локальным продолжениям |
| worker wake/sleep | O(1) | atomic epoch wait/notify, bounded polling backoff |
| `empty()`/quiescence scan | O(N) | control path, не selection/update hot path |
| `reload()` и first worker start | O(N) | cold path по числу runner-ов |

`schedule()` поддерживает конкурентную отправку из внешних потоков.
Пока есть исполняемые задачи, новые публикации входят в текущий `run()`.
После его возврата они остаются в очереди до следующего `run()`.
При миграции, в том числе у опрашиваемого сервиса, источник сохраняет
счётчик до публикации на назначении. Проверка нулевой нагрузки с acquire
делает результаты завершённых задач видимыми вызывающему потоку.
Для одного раннера достаточно acquire-проверки `quiescent()`. Пока нагрузка
ненулевая, диспетчер вызывает обычный `run_round()`, включая опрос сервисов
и обработку таймеров. В таком пуле не привязывается общий счётчик активности.
Собственный `wake_epoch()` раннера и защита от повторного `run()` сохраняются.
При смене размера `reload()` создаёт и привязывает новый набор раннеров.

Для нескольких раннеров диспетчер сравнивает `_activity_epoch` до и после обхода. Это
позволяет обнаружить перенос из ещё не просмотренного источника в уже
просмотренную очередь.

Нулевая нагрузка возможна до выхода рабочего потока из цикла `yank()`.
В начале рабочего периода поток выставляет `_waiting.in_round` и повторно
проверяет `_execution_enabled`. Он снимает отметку после последнего
`run_round()`, перед ожиданием. При завершении `dispatcher::close_rounds()`
сначала запрещает вход в раунды и затем проверяет отметки. Последовательно
согласованные записи и чтения исключают одновременный пропуск друг друга.
Уже допущенный поток заканчивает выборку задач. Диспетчер снова проверяет
нагрузку и эпоху активности. При появлении работы `open_rounds()` разрешает
исполнение и уведомляет только непустые рабочие раннеры. Переход нагрузки
с нуля на единицу после этой проверки сам будит получателя. В однопоточном
режиме нет рабочих потоков и обе операции пропускаются. При остановке пула
`stop_workers()` запрашивает остановку и будит каждый созданный поток до
присоединения, включая откат частичного запуска.

Счётчик нагрузки растёт до публикации узла. Если раннер видит нагрузку,
но пока не нашёл работу, `dispatcher::run_round` допускает до семи
повторных проходов перед `yield()`. При числе раннеров выше числа доступных
логических CPU первый промах сразу уступает процессор. Сервисные проходы
по-прежнему используют отдельную задержку с экспоненциальным ростом.
Встроенный `reattach_router` передаёт назначение в `runner::migrate()`. Раннер
обновляет `_runner`, переносит владение из слота в локальную переменную,
увеличивает счётчик назначения и передаёт узел через `runner::publish_counted`.
После публикации отправитель не читает узел. Он освобождает роутер в своей
арене до уменьшения счётчика исходного раннера. Это допустимо только для
самостоятельного роутера миграции, деструктор которого не обращается к
фрейму или awaiter. У составного операнда с `visit_only`
по-прежнему отдельный путь. Для произвольного `redirect() == false`
сохранён общий путь с повторной проверкой слота. Пользовательский
деструктор может установить в него новый роутер при первой очистке.
При первичном `runner::attach` проверка задачи выполняется на входе.
После успешной подготовки узла или carrier раннер учитывает его и
публикует через `publish_counted`. Ранее установленный роутер сохраняется.
Отказ публикации возвращает счётчик, а `attach` освобождает узел.
При первом обращении к dispatcher установка аллокатора Nukes и создание
раннеров выполняются под одной защитой инициализации локального `static`.
Это гарантирует настройку до первого узла очереди и исключает повторную
проверку установки аллокатора на каждом `schedule()`. Вектор сразу получает
требуемый размер. При нулевой начальной настройке остаётся один основной
раннер, а `reload()` возвращает `false`.
При создании набора раннеров dispatcher проверяет маску CPU вызывающего
потока через `sched_getaffinity`. Если раннеров больше, чем доступных CPU,
активное ожидание выключено. Иначе worker и основной поток до 80 раз
проверяют свой epoch (на x86 с pause). При ошибке запроса сохраняется
тот же лимит 80. Изменение маски без пересоздания раннеров на него
не влияет. Перед блокировкой ожидающий регистрируется в счётчике и повторно
читает epoch. Публикующий поток всегда увеличивает epoch, но вызывает
notify только при зарегистрированном ожидании. Последовательная
согласованность этих четырёх операций гарантирует, что ожидающий заметит
изменение или получит уведомление. Внешний `bind_activity_epoch()`
сохраняет безусловный notify_all при смене активности.
Счётчик `detail::activity_waiters` общий для единственного диспетчера.
Только привязанные им раннеры используют этот счётчик. Флаг
`_waiting.shared_epoch` сбрасывается при внешней привязке. Восемь байт,
которые ранее занимал указатель на счётчик ожидающих, отведены под
дескриптор таймера и его публикацию. Подготовка системного уведомления
вынесена в `notify_epoch` и пропускается, пока нет зарегистрированных
ожидающих на внутреннем epoch.
В `runner` шестой элемент при разборе по членам содержит
`wait_state` на месте пустого маркера `ACE_CACHE_LINE(6)`. Число
элементов и порядок очередей и счётчиков сохранены. На x86-64 с GCC 16.2
по сравнению с `39d10b0` размер раннера (384 байта) и смещения очередей
и счётчиков не изменились. Внутреннее устройство `wait_state`, диспетчера
и размер `timeout` изменились, поэтому зависимый код нужно пересобрать.

Диспетчер раздельно контролирует повторный вход в `run()` и допуск
рабочих потоков к исполнению задач. Допуск открывается только после
создания всех потоков. Ошибка запуска выходит из `run()`, оставляет
очереди нетронутыми и допускает повторный запуск. Счётчик переходов
между активным и пустым состояниями `_activity_epoch` выровнен по
`ACE_CACHE_LINE_SIZE`. При передаче задач между раннерами его обновления
больше не требуют перечитывать из той же линии кэша флаг допуска
`_execution_enabled` и вектор раннеров. На проверенной платформе
с линией 64 байта единственный диспетчер занимает 448 вместо 384 байт.

`runner` из `include/ace/core/runner.h` содержит:

- local `reg_queue` для своих задач;
- MPSC insert queue для cross-thread задач;
- low-priority service queue для polling tasks;
- `attach`/`attach_front`, `reattach`/`reattach_front`, `yank`, `run` и
  атомарный runnable load;
- carrier path для typed async и automaton.

Оба способа первичной постановки проходят через `runner::enqueue`.
Задача проверяется один раз. Установленный до постановки роутер нужен
при первом запуске, поэтому его сохраняют. При обычном возобновлении
через `reattach` или `reattach_front` отработавший роутер освобождается
перед публикацией. Приоритет `attach_front` и `reattach_front` действует
только на своём раннере. Внешние вызовы проходят через общую очередь
вставки в порядке FIFO.

Один вызов `runner::run()` ограничен 128 успешными шагами.
После каждых 16 шагов раннер дополнительно опрашивает сервис.
Если обе очереди задач пусты, первый опрос единственного сервиса
с установленным сроком пробуждения завершает раунд. Так раннер
избегает повторного обхода колеса перед сном. Явный `yank()` сохраняет
возможность сделать один шаг сервиса даже при установленном сроке.
Если обе очереди всё время заняты, первые две группы по 16 задач дают
каждой очереди полный ход. При непрерывной регистрации коротких таймеров
чередование равных групп может поддерживать уже накопившееся отставание.
Поэтому после выдачи хотя бы восьми таймеров за один `advance()` раннер
может выделять шесть мест повторному внешнему ходу и десять локальному.
Это даёт локальным продолжениям возможность догнать поток новых задач.
Правило действует на всю локальную очередь без обхода и сортировки задач.

Флаги `timer_burst` и `external_backlog` использует только владелец.
Первый отмечает факт выдачи партии на текущем раннере. Второй показывает,
что после внешнего хода работа осталась в обеих очередях. Обнаружив пустую
очередь на границе группы или при извлечении, раннер перестаёт сокращать
внешний ход. В начале каждого вызова `run()` оба флага сбрасываются.
Обычная отмена через `detach()` и наличие далёкого срока сами по себе
не меняют соотношение ходов.

### Routing

`include/ace/core/traits/routing.h` определяет `runner_router_handle`,
control-block router interface и `router_slot`. Конкретные routers
связывают runner с query, timeout, channel, cutex, compose и async handles.

`router_slot<Handle>` хранит один `unique_ptr` на `router_owner`.
Установка и клонирование используют `make_unique`. Унаследованный
`router_owner::operator new` выделяет один блок арены для владельца и
concrete router. Соответствующий `operator delete` возвращает память и при
исключении конструктора. Пустой slot ничего не выделяет. Обычная копия
клонирует объект, для move-only router она бросает `std::logic_error`.
Move, `operator<<` и `forward_from()` переносят указатель без изменения адреса
объекта, оставляя исходный slot пустым. Заимствованные router-ом данные должны
жить до окончания его использования. Параметр вместимости удалён. Размер
определяет арена с учётом лимита и transient-режима, допустимое выравнивание
владельца с объектом до 16 байт.
`release()` уничтожает объект, `reset()` возвращает отсоединённый slot.
Первичный attach сохраняет уже установленный router. При первом join
promise создаёт очередь в арене через `allocate_shared` с `arena_allocator`.
Повторные join используют ту же очередь. При отказе выделить очередь
join сообщает `std::bad_alloc` через await_resume. Для передачи router
этот `shared_ptr` не нужен и не копируется.
Реализация `traits::promise_router` в `traits/promise.h` наследует
`traits::promise_router_handle`. Правило предоставляет шаблонный алиас
`promise_router`, а `async<T, Rule>::promise_router` выбирает его специализацию.

### Сигналы

`include/ace/core/signal.h` определяет `signal_handler`, `termination_signal`,
`interruption_signal`, `sig_pipe_t` и `make_signal`. Service loop различает
`e_shutdown`, `e_idle` и `e_break`. Редкий signal control path сериализует
push/pop, поскольку pipe читают несколько service runner-ов и `reset_signal()`.

## io_uring и clock

### Kernel controller

`include/ace/services/kernelic.h` содержит thread-local `kernel_controller` для
каждого runner. Он готовит и отправляет socket, bind, connect, listen, accept,
send/receive, read/write, open/close, cancel и nop operations через `io_uring`.
Overflow SQEs буферизуются как `kernel_entity` и применяются после появления места
в ring с сохранением FIFO. Получение SQE само резервирует slot, поэтому свежий
slot запрашивается непосредственно перед подготовкой операции. Занятые SQE
и ожидающие terminal CQE учитываются независимо. Отмена запроса, который
ещё в очереди, освобождает аргументы и через `ping()` доставляет подтверждение
и `-ECANCELED` без отправки SQE. `kernel_observer` принимает CQE и возвращает
waiter его runner.

Awaited queries держат coroutine frame до исходного CQE и, при принятой
отмене, отдельного CQE подтверждения. Принятие результата и освобождение
ресурсов разделены: фабрика socket закрывает FD при уничтожении запроса
без `await_resume()`. Отмена отправляется потоком владельца ring, внешние
buffers и query objects сохраняют стабильный адрес до completion.

`kernel_controller::available()` создаёт controller текущего потока при первом
вызове без запуска polling service. С флагами `IORING_SETUP_COOP_TASKRUN` и
`IORING_SETUP_TASKRUN_FLAG` раннер может обработать ожидающие завершения
при отправке SQE. Если все активные запросы ещё находятся в SQ, достаточно
`io_uring_submit()`. Иначе `io_uring_submit_and_get_events()` обрабатывает
уже готовую работу без ожидания новых CQE. При пустой SQ сигнал `IORING_SQ_TASKRUN` позволяет
`io_uring_peek_batch_cqe()` продвинуть отложенную работу без следующей отправки.
Поскольку отправка всегда происходит в потоке владельца кольца, сначала
запрашивается также `IORING_SETUP_SINGLE_ISSUER`. При `-EINVAL` контроллер
повторяет инициализацию без этого флага, сохраняя оба флага совместной
обработки завершений. Только после второго `-EINVAL` следует попытка без
флагов. Между попытками обе структуры обнуляются. Любая другая ошибка
завершает инициализацию. `initialization_error()` возвращает `0` либо
точный отрицательный код последней попытки `io_uring_queue_init_params()`.
При init failure `submit`
возвращает `false`, registration APIs и awaited I/O queries передают этот код,
`ping()` не касается ring и destructor не вызывает `queue_exit()`. Синхронные
fire-and-forget file/socket/console writes сообщают ошибку через
`io::outcast::fail_cb_handler`, не выполняя blocking fallback. Внутренняя
`set_queue_init_for_testing()` доступна только при `is_debug` и предоставляет deterministic init-failure injection
и требует отсутствия I/O in flight на текущем потоке.
Отказ allocation при запуске service или расширении overflow queue возвращает
`false` из direct submit и записывает `-ENOMEM` в `kernel_observer::_submission_error`.
Rejected observer остаётся у вызывающего и не получает CQE/callback. Awaited
query возвращает эту ошибку без suspension; outcast сам завершает command через
обычный cleanup/error handler. Query accounting меняется только после принятия
запроса.
Сборка iovec для file/socket outcast выполняется до захвата command и передачи
ему буфера. Blocking fallback вне runner сохраняет код ошибки с отрицательным
знаком errno.

Iovec storage использует общую arena. Большие physical chunks обслуживаются
transient path. Публичные byte lengths остаются `size_t` до kernel boundary;
один SQE допускает не более `kernel_controller::max_io_length` (`UINT_MAX`).
Oversize query завершает await-path с `-EOVERFLOW`, а direct kernel wrapper
возвращает `false`, не создавая SQE.

### Clock

`include/ace/services/clock.h` реализует иерархическое колесо на каждом
потоке. Для `timeout` положительная длительность округляется вверх до целых
миллисекунд. При регистрации `subscribe` один раз читает `steady_clock` и
сохраняет абсолютный срок как целые миллисекунды и дробный остаток. Это
сохраняет и фазу регистрации, и полный диапазон `timepoint_t`. Абсолютный
`subscribe_at` использует переданный срок с нулевым остатком.

Стрелка указывает на открытый интервал. Уровень определяется старшим битом
оставшихся тиков, слот — соответствующей группой битов номера целевого
тика. Верхний уровень включает и неполный старший разряд. При переходе
через границу круга каскад использует текущее положение стрелки.
`_release_bound` хранит логическую границу обработанных интервалов.
`current_time()` возвращает последний снимок в целых миллисекундах.

Закрытые интервалы и наступившие сроки в открытом интервале дают не более
1024 узлов за опрос. Перенос в локальную очередь сохраняет адрес узла для
отмены. Возврат задач начинается после синхронизации стрелки и времени,
поскольку деструктор роутера может снять соседний таймер или добавить новый.
Лимит расходуется при отборе. Перед разрушением каждого роутера при выдаче
или отмене колесо снимает соответствующую запись и уменьшает счётчик.
Соседние отобранные таймеры остаются доступны для отмены вплоть до их
собственной выдачи. Следующая проверка открытого слота нужна при
наступлении ближайшего дробного срока либо на границе миллисекунды.
Упорядоченный остаток очереди обрабатывается до первого будущего срока.
Вставка в более поздний слот сохраняет результат проверки открытого слота.
Для тика 1 мс остатки от 0 до 999999 нс помещаются в 20 бит. Если сроки
перемешаны, колесо стабильно упорядочивает оставшиеся узлы за четыре
прохода по пять бит. Это также происходит при исчерпании лимита выдачи,
если перед выданными узлами есть ещё не наступившие сроки. Так очередной
опрос не обходит тот же префикс повторно. Перенос ссылок сохраняет адрес узла
для отмены и порядок равных сроков. В каждом проходе 32 пары указателей
на начало и конец временных списков занимают 512 байт на x86-64.
После переноса из каждого списка колесо восстанавливает принадлежность
узла очереди до вызова любого роутера. Сортировка не обращается к пулу
и не выделяет память на таймер.
При более крупном тике слот содержит несколько целых миллисекунд, поэтому
остаются сравнение полного срока и возможные повторные проходы.
Вставка и снятие узла занимают O(1) с учётом амортизации роста пула.
Каскадирование и сортировка требуют работы пропорционально числу узлов.
Если единственный таймер находится в следующем базовом слоте, часы сразу
учитывают его фазу в сроке пробуждения. Для единственного таймера часы
могут пропустить до двух пустых интервалов при расчёте подсказки для сна.
На обороте базового колеса проверка обязательна, поскольку каскад может
заполнить пустой нулевой слот.

Диспетчер применяет backoff, когда обе обычные очереди пусты и есть
polling service. `poll_until` действует в пределах текущего раунда на
текущем потоке. Если остались только часы, раннер может закончить раунд
досрочно и сразу ждать до ближайшей проверки, максимум 1024 мкс.
Если раннер обработал хотя бы один CQE, `_waiting.io_progress` сохраняет
этот факт до следующего раунда. Когда после этого остаётся опрос сервисов
помимо часов, диспетчер сбрасывает счётчик простоя и сразу продолжает
работу. Это важно при последовательных чтениях, когда корутина уже успела
заказать следующее чтение. Пустые опросы не сбрасывают счётчик. Для них
сохраняются первые 16 уступок и рост интервала от 1 мкс. Ближайший срок
часов ограничивает запрошенный сон.

Когда для единственного сервиса до проверки осталось от 1536 мкс,
раннер запрашивает текущий timer slack через `PR_GET_TIMERSLACK`.
При значении до 512 мкс включительно он может ждать до 1024 мкс на
приватном futex. Оставшийся запас позволяет перейти к точному ожиданию.
В `_waiting.alarm` значение `idle` означает отсутствие подписки,
`waiting` служит ожидаемым значением futex, а `notified` сохраняет
пробуждение до входа в ядро. После публикации каждый отправитель
пытается заменить `waiting` на `notified` и будит спящего независимо от
успеха замены. Задержка первого отправителя между этими операциями
не мешает второму. При ошибке чтения, большом slack или недоступном
futex раннер использует тот же путь, что и у близкого срока.

Для точного сна раннер лениво открывает один `timerfd` на `CLOCK_MONOTONIC`.
У единственного сервиса с дедлайном раннер публикует дескриптор в
`_waiting.alarm` и повторно проверяет число активных задач. Число
сервисов определяется по локальной очереди, поскольку отправитель может
увеличить нагрузку ещё до публикации задачи. Внешний отправитель читает
`alarm` после увеличения счётчика. Когда дескриптор доступен, отправитель
выставляет таймер на 1 нс после успешной публикации. Даже если первый
отправитель задержится, второй разбудит раннер самостоятельно. Локальная
публикация сразу попадает в очередь своего раннера.
Последовательная согласованность гарантирует, что ожидающий заметит
увеличение нагрузки или отправитель увидит регистрацию ожидания. Позднее уведомление
может вызвать дополнительный опрос, но только колесо решает, наступил ли срок.
`ppoll` ограничен тем же интервалом. Ошибка создания, установки или ожидания
ведёт к ограниченному `sleep_for`, прерывание возвращает управление раннеру.
Дескриптор остаётся с объектом раннера при переносе очередей и закрывается
после остановки всех отправителей. Настройка timer slack потока сохраняется.

Для wheel необходим конечный tick от 1 ms в диапазоне duration_t и не менее
двух slots с представимым округлением до степени двойки. Некорректное значение
вызывает `std::invalid_argument`. Относительный deadline проверяется до
вставки, переполнение вызывает `std::overflow_error`. Сравнение абсолютных
deadline выполняется в миллисекундах, включая крайние значения timepoint_t.

Scheduler load может задержать пробуждение: hard upper bound на lateness не
гарантируется. `do_timer_on_runner_test` проверяет нижнюю границу по исходным
длительностям, соответствие reported duration и однократную доставку каждого ID;
зависания ограничиваются 30-секундным Meson process timeout (B84).

`include/ace/futures/timeout.h` предоставляет relative `timeout` и absolute
`expire`. Одно поле `_time` хранит задержку или число миллисекунд от эпохи
монотонных часов. Флаг `_absolute` различает эти варианты до регистрации.
При нулевой или отрицательной относительной задержке роутер возвращает
задачу в очередь, не запуская часы. До передачи узла раннеру роутер
остаётся установленным. Это сохраняет уступку, если `promise` или вручную
начатый `task` дошёл до ожидания до первого опроса родителем.
При отмене колесо сначала удаляет запись и уменьшает счётчик. Возврат
задачи раннеру может вызвать деструктор роутера, который снова обратится
к тому же колесу. В `timeout_router::cancel()` поле `_injected_node`
обнуляется до вызова `detach()`. После этого вызова обращаться к роутеру
нельзя. Макрос `ACE_NOINLINE` оставляет общий путь снятия таймера
вне обработчиков отмены для разных типов promise.
Ошибка регистрации, включая `std::bad_alloc`, сохраняется router-ом и
перебрасывается из `await_resume()` в ожидающую корутину. Необработанное
исключение использует обычный coroutine failure lifecycle. Timer count
увеличивается после успешной вставки, поэтому отказ не оставляет phantom timer.
Wheel принадлежит function-local TLS clock instance: при ошибке первого
construction C++ повторяет initialization при следующем обращении; частично
созданный wheel не публикуется. Cancel очищает свой timer pointer до detach,
поскольку detach может немедленно уничтожить router при reattach.

## Service, arena и tools

### Service

`include/ace/core/traits/service.h` содержит CRTP `service_traits` для фоновых
polling services. Поддерживаются thread-local и thread-shared spawn modes, sync
`ping() -> bool` и async `ping() -> promise<bool>` implementations, signal loop,
`touch`, `respawn` и `inspect`. Shared CAS сериализует запуск и откатывает
неудачную попытку. Повторный touch во время ping сохраняет следующий опрос.
Local service привязан к вызывающему потоку, до run() по умолчанию к runner 0.

### Arena

`include/ace/core/arena.h` реализует единую thread-local arena для coroutine
frames, routers, I/O/iovec и framework containers. Малые chunks идут в
`std::pmr::unsynchronized_pool_resource`, большие - в transient malloc path.
`arena_allocator<T>` адаптирует arena к стандартным containers.

Динамические очереди Nukes получают память через `nukes_node_arena` поверх
общего для процесса ресурса new/delete. Он позволяет освобождать память
после выхода создавшего её потока, в том числе при уничтожении статических
очередей. Для обычных элементов используется `nukes_node_allocator<T>`.

Для `ace::task` в `include/ace/core/task_nodes.h` определены специализации
списков свободных узлов Nukes. Локальные очереди, очереди публикаций и
очереди ожидающих cutex могут передавать один и тот же узел. Он удерживает
пул, из которого был выдан, даже после уничтожения исходного раннера.
Обычный возврат восстанавливает ёмкость исходного пула. При `raw_release`
принимающая очередь сохраняет и узел, и живое значение до повторной выдачи
либо уничтожения. Перенос и разрушение самой очереди требуют исключительного
доступа к ней.

Первый слот хранится отдельно, чтобы постоянный служебный узел MPSC не
мешал повторному использованию страниц. Пока на страницах есть занятые
слоты, пул выдаёт освободившиеся по одному. Последний возврат за O(1)
переводит позицию выдачи в начало первой страницы. Порядок завершения
таймеров с разными сроками перестаёт определять расположение следующей
партии задач. Резервирование слота и возврат защищены блокировкой пула.
Выделение страниц и уничтожение корутины происходят вне блокировки, так
как деструктор может поставить новую задачу в ту же очередь.
Типы `runner_pool_t`, `insert_pool_t` и `omni_node` сохранены. Из-за изменения
размеров внутренних структур все единицы трансляции нужно пересобрать вместе.

`subprojects/nukes.wrap` закрепляет опубликованный Nukes commit
`7fe452b2054f97c0ec3d707dfd934b5474fcc1fe`, включающий исправления queues и
freelists. Meson применяет nukes-brainstorm.patch для изменений очередей в 225db68. Payload destruction/reconstruction выполняется
вне freelist gate, поэтому re-entrant destructor не удерживает reclamation lock.

Cross-thread release protocol:

- первый pooled chunk попадает в атомарную ячейку `_single` владельца через
  CAS с release. Только владелец очищает её через exchange с acquire. Пока
  ячейка занята, отправители используют один из восьми intrusive MPSC-стеков.
  Номер стека назначается арене отправителя один раз
  по кругу. Каждый стек занимает отдельную кеш-линию. В заголовке свободного
  блока поле связи заменяет указатель на владельца без выделения узла;
- transient chunk освобождается сразу, а released bytes атомарно учитываются у
  owner;
- owner корректирует accounting при drain;
- каждый chunk удерживает lifetime reference; owner thread может завершиться,
  а pool уничтожается при освобождении последней ссылки после drain.

Для размеров 16, 32, 48 и 64 байта с заголовком арена хранит по стеку
из максимум 128 локально освобождённых блоков. Это до 20 КиБ на арену
при заполнении всех четырёх стеков. При массовой отмене роутеры
возвращаются в свой стек без обращения к PMR. При переполнении очередной
блок сразу уходит в PMR. Пока блок в стеке, поле владельца хранит ссылку
на следующий блок. Перед выдачей арена восстанавливает владельца, чтобы
блок можно было освободить из другого потока. Более крупные блоки
используют общий слот. При вытеснении из общего слота до 16 блоков с полным
размером от 80 до 512 байт остаются в локальном стеке (до 8 КиБ на
арену). Стек хранится в кольцевом буфере. При попадании в общий слот
его занимает вершина стека без поиска в глубине. Если при добавлении
блока стек полон, самый старый блок возвращается в PMR. При смене нагрузки
это позволяет вытеснить блоки прежнего размера за O(1) на операцию.
Блоки больше 512 байт при вытеснении из общего слота сразу возвращаются
в PMR. Каждый удерживаемый блок сохраняет ссылку на владельца и исключён
из занятых байтов. Жёсткий лимит распространяется и на большие transient
allocations. Повторное использование требует совпадения округлённого
размера и обычной проверки лимита.

Чтобы сократить число атомарных операций при массовой постановке задач,
поток-владелец резервирует по 64 ссылки на арену за одно пополнение.
Резерв состоит из ссылок и не занимает память под будущие блоки. При
вытеснении в PMR или локальном освобождении transient-блока ссылка
возвращается в резерв. Другой поток после публикации блока или числа
освобождённых байтов снимает ровно одну ссылку. При завершении владелец
освобождает кэш и вычитает остаток резерва вместе с собственной ссылкой.
Деструктор TLS может обратиться к сохранённому указателю на арену, пока
сам удерживает живой блок. После завершения владельца позднее выделение
берёт ровно одну ссылку, а возврат обходит кэш. После освобождения
последнего блока указатель недействителен.

Маска `_pending` позволяет проверить все стеки одним чтением. Владелец
сначала сбрасывает маску, затем отсоединяет отмеченные списки. Операции
CAS при публикации и exchange при отсоединении выполняются с `acq_rel`.
Если CAS произошёл после отсоединения, этот порядок гарантирует видимость
сброса маски до проверки бита отправителем. Если раньше, блок уже попал
в отсоединённый список. Запоздалое выставление бита допускает дополнительную
проверку пустого стека. Ссылка на арену удерживается до завершения уведомления.

При повторном использовании блока `allocate()` заново начинает время жизни
области данных. Вызов `new_chunk()` нужен только для выделения через
PMR или `malloc` и регистрации новой ссылки на арену.

В отладочной сборке `memory_controller` учитывает фактически полученные
от системы блоки PMR, включая память на обслуживание пула. Счётчики
`pool_held_bytes` и `live_system_chunks` увеличиваются после успешного
запроса. Второй счётчик также включает живые transient-блоки всего процесса.
Для проверки отказа владелец может вызвать
`arena::fail_next_pool_for_testing()`. Следующий запрос пула получит
`std::bad_alloc` от `std::pmr::null_memory_resource()`. Инъекция действует
один раз внутри этой арены. Попадания в локальный кэш и выделения через
`malloc` обходят её. В сборке с `NDEBUG` у арены нет этого метода и флага.

Счётчик операций учитывает каждое выделение и освобождение. При ненулевых
лимите и занятости арена проверяет канал возврата через каждые
`max(1, max_allocation_size / occupied_bytes)` операций. Нулевой лимит
или нулевая занятость означают проверку при каждом выделении.
Счётчик ссылок владельца выровнен на отдельную кеш-линию от полей
`_single` и `_pending`. Возврат блока на чужом потоке меняет счётчик
даже при неизменной маске. Разделение сохраняет протокол владения и
не увеличивает заголовок отдельного блока.

Обычный `sendmsg` передаёт все iovec через один `IORING_OP_SENDMSG`.
Флаг `MSG_ZEROCOPY` выбирает `IORING_OP_SENDMSG_ZC`. Для zero-copy send
kernel_controller хранит результат отправки до CQE с F_NOTIF, не
интерпретируя её флаги как число байтов. Терминальная ошибка без F_MORE
завершает запрос сразу.

Memory limit делится между runners. При breach arena либо использует transient
fallback, либо бросает `std::bad_alloc` согласно `_breach_memory_limit`.

### Tools

`slab_mempool<T>` единолично владеет цепочкой блоков. Копирование и
перемещение самого пула запрещены, поскольку очереди и выданные узлы
обращаются к нему по исходному адресу. Очереди можно перемещать.
Пул выделяет первый блок на 1024 узла при `alloc()`. При
исключении временный блок освобождается, запрос можно повторить. Инициализация
TLS в `noexcept`-операциях I/O обходится без выделения блоков. Между полными
освобождениями пул использует FIFO. Последний возврат за O(1) восстанавливает
последовательную выдачу из уже выделенных блоков. `pop()` и `unlink()`
оставляют узел занятым. После переноса в другую очередь узел возвращается
в исходный пул, который должен пережить узел. Память узла, предоставленного
вызывающей стороной, остаётся у неё.

В обычной `queue<T>` ссылки на концах списка равны нулю. Перемещение
за O(N) обновляет `owning_queue` у каждого узла. Это поле позволяет
`kernel_controller` отличать очередь отложенных запросов от очереди
локальных завершений. В `q_links<timer_record>` оба конца замкнуты на
служебное звено в самом слоте. Перемещение такой очереди меняет только
две ссылки за O(1). У снятого таймера `prev` равен нулю, даже когда
`next` связывает временную цепочку сортировки или свободные узлы.
Служебное звено не содержит таймера. Для обхода очереди используйте
`first()` и `next(node)`, которые возвращают ноль на границе списка.

В обоих случаях адреса узлов и исходный пул в `q_node::source` сохраняются.
Метод `q_node::remove()` остаётся O(1) и работает после уничтожения
исходной очереди. До уничтожения её можно снова использовать.
Перемещение требует исключительного доступа (B45). На x86-64 размер
`timer_node` остался равен 48 байтам, а `time_slot` занимает 24 байта.
Связи вынесены в базовый тип. При прямой работе с внутренними узлами
используйте имена полей и `construct()` вместо структурного связывания
и позиционной инициализации. После обновления нужна полная пересборка.

| Файл | Символы |
|------|---------|
| `include/ace/core/tools/queue.h` | `queue<T>`, `q_links<T>`, `q_node<T>`, `slab_mempool<T>`. |
| `include/ace/core/tools/omniptr.h` | `omniptr<T...>` ограничивает типы указателей, сохраняет явный путь через `void*` и отдаёт адрес слота первого типа через `operator&`. Требуется единое представление объектных указателей. |
| `include/ace/core/tools/id_alloc.h` | `id_allocator`, `async_id_allocator`. |
| `include/ace/core/tools/lifetime.h` | Debug lifetime tracer. |
| `include/ace/core/tools/testing_toolkit.h` | Общая CRTP-база: закрытый `select_tools()`, публичный `debug_tools`. |
| `include/ace/core/tools/macro.h` | Выравнивание, диагностика, `is_debug` и атрибуты `ACE_INLINE`, `ACE_NOINLINE`, `ACE_COLD`, `ACE_WEAK`. |

Компиляторные атрибуты задаются в `macro.h`. Для GCC и Clang
`ACE_NOINLINE` и `ACE_COLD` обозначают запрет встраивания и редкий путь.
В MSVC для первого используется `__declspec(noinline)`, второй пуст.
Если подходящего атрибута нет, корректность кода сохраняется без него.

## Критические ограничения

1. Не использовать `&&` и `||` с не-`bool` типами. ACE перегружает logical
   operators для futures, поэтому mixed condition может попасть в compose
   overload. Использовать вложенные `if` и явное преобразование к `bool`.
2. `ace::async<T>` move-only. Учитывать rvalue semantics `co_await`.
3. Entity state machine потребляет objects через move; предыдущая entity после
   transition недействительна.
4. `connection::recv_buf()` возвращает eager `promise<io::input_t>` и требует
   `co_await`.
5. Socket entities не copyable; хранить через movable member или
   `std::optional`.
6. `schedule()` принимает `ace::task`; typed async требует `task_wrap` или
   соответствующий runner carrier path.
7. Capturing callable в `operator>>` принимает forwarded result по значению или
   `const&`, не по изменяемой `T&`.
8. Automaton создаётся suspended; значения продвигаются и потребляются через
   `ping()`, `join()` выполняет ping + cancel, specialized handle отменяет active
   automaton в destructor.
9. Coroutine lambdas разрешены после решения
   [B13](ISSUES.md#b13-lambda-coroutine-повреждает-захваты-при-observe). Для
   capturing coroutine lambda closure должен жить до завершения или отмены
   возвращённой корутины; immediate invocation временного capturing closure
   небезопасен, если корутина переживает его.
10. Короткие aliases futures и console под `#ifdef ACE_H` доступны только если
    `ace/ace.h` подключён раньше соответствующего header. Иначе использовать
    полные имена `ace::futures::*` и `ace::console::*`.
11. Сохранять arena cross-thread release protocol и lifetime owner storage.
12. Для IPv6 использовать соответствующие aliases с sockaddr_in6 и длиной этого типа.

## Файловая карта

| Файл | Назначение |
|------|------------|
| `include/ace/ace.h` | Основной aggregate include и короткие aliases. |
| `include/ace/core/entry.h` | `co_main`, entry result, config initialization. |
| `include/ace/core/config.h` | Глобальная и compile-time конфигурация. |
| `include/ace/core/async.h` | `async`, `promise`, `automaton`, `task`, promise type и алиас `promise_router`. |
| `include/ace/core/generator.h` | Синхронный range generator на базе `std::generator`. |
| `include/ace/core/async_handle.h` | Spawn handles, join/ping handlers и routers. |
| `include/ace/core/control.h` | Control block, lifecycle и observer handle. |
| `include/ace/core/compose.h` | `or`, `and`, variadic compose и `operator>>`. |
| `include/ace/core/dispatcher.h` | Dispatcher и global scheduling API. |
| `include/ace/core/runner.h` | Runner queues, carrier, reattach и execution. |
| `include/ace/core/signal.h` | Signal handlers и signal pipe. |
| `include/ace/core/arena.h` | Shared arena, `arena_allocator` и durable Nukes node arena. |
| `include/ace/core/traits/future.h` | Future concepts и resume type traits. |
| `include/ace/core/traits/promise.h` | Coroutine rules, promise traits и rule-provided control router. |
| `include/ace/core/traits/routing.h` | Router interfaces и владение объектом в арене. |
| `include/ace/core/traits/service.h` | Background service CRTP. |
| `include/ace/io.h` | Queries, entity/link ownership, buffer, guard и hanged I/O. |
| `include/ace/net.h` | Socket state machine, transports и network queries. |
| `include/ace/fs.h` | File entity, open queries и file link. |
| `include/ace/console.h` | Async console input/output. |
| `include/ace/futures/channel.h` | Cooperative channels. |
| `include/ace/futures/cutex.h` | Cooperative mutex. |
| `include/ace/futures/timeout.h` | Relative и absolute timers. |
| `include/ace/futures/spawn.h` | Back-of-queue spawning. |
| `include/ace/futures/post.h` | Front-of-queue spawning. |
| `include/ace/futures/reattach.h` | Runner migration. |
| `include/ace/futures/roaming.h` | Migration policy. |
| `include/ace/futures/get_runner.h` | Current runner lookup. |
| `include/ace/futures/polling.h` | Low-priority task flag. |
| `include/ace/futures/backup.h` | Локальная страховка отмены и асинхронная очистка. |
| `include/ace/services/kernelic.h` | `io_uring` controller и observers. |
| `include/ace/services/clock.h` | Hierarchical timer wheel. |
| `meson.build` | Build targets, source maps и test registration. |
| `discover_tests.py` | Source discovery и binary consistency verification. |

## Тесты, сборка и coverage

В сборке с `-Dbenchmarks=true` исходный набор `ace_benchmarks` дополнен
четырьмя целями. В `ace_pairs` входят 20 конфигураций прикладных нагрузок.
В `ace_probes` ещё 10 конфигураций для копирования буфера, публикации в
канал, постановки задач, переходов между прогретыми раннерами и опоздания
таймеров. В `ace_timers` добавлены 20 конфигураций для партий до 1 048 576
таймеров, их отмены и поступления внешних задач во время ожидания.
В `ace_workloads` входят 22 конфигурации TCP, чтения файлов, обработки сообщений,
агрегации ответов, переводов между счетами и ожидания с дедлайном.
Все цели ACE работают без Boost. При `-Dasio_benchmarks=true` для
`ace_pairs`, `ace_workloads` и `ace_timers` собираются парные сценарии Asio.
Команды, методика и ограничения сравнения приведены в
[руководстве](../benchmarks/README.md).


### Текущая карта

Test executable собирается из `tests/main.cpp`, `tests/environment.h` и **41
fixture source files**:

```text
arena_fixture.cpp              backup_fixture.cpp
base_fixture.cpp               channel_extra_fixture.cpp
channel_fixture.cpp            clock_initialization_fixture.cpp
compose_extra_fixture.cpp      frame_alignment_fixture.cpp
console_fixture.cpp            context_fixture.cpp
control_block_fixture.cpp      cross_mechanic_fixture.cpp
cutex_extra_fixture.cpp        cutex_fixture.cpp
dispatcher_fixture.cpp         fs_fixture.cpp
future_traits_fixture.cpp      get_runner_fixture.cpp
id_alloc_fixture.cpp           io_any_fixture.cpp
io_buffer_fixture.cpp          io_entity_fixture.cpp
io_hanged_fixture.cpp          io_submission_fixture.cpp
kernel_storage_fixture.cpp
nukes_alignment_fixture.cpp   nukes_concurrency_fixture.cpp
omniptr_fixture.cpp            promise_traits_fixture.cpp
queue_fixture.cpp              router_slot_fixture.cpp
runner_fixture.cpp             service_fixture.cpp
signal_fixture.cpp
socket_echo_fixture.cpp        spawn_extra_fixture.cpp
spawn_fixture.cpp              timer_fixture.cpp
testing_toolkit_fixture.cpp    workload_fixture.cpp
yield_fixture.cpp
```

Fixture classes и helper coroutine functions объявляются в
`tests/environment.h`; каждый fixture source содержит относящиеся к нему
`TEST`/`TEST_F`. Общие fault-injection scopes находятся в
`tests/allocation_failure.h`. Всего [744 теста Google Test](TESTING.md#карта-fixture-классов-итоговая).
Meson регистрирует каждый GTest отдельным процессом с точным `--gtest_filter`.

Помимо source GTests, стандартная конфигурация регистрирует tooling tests:

- `discover_tests.unit` проверяет parser/discovery logic;
- `sanitized_test_runner.unit` проверяет единый ASan/UBSan/TSan/LSan launcher;
- `ace_tests.discovery_consistency` сравнивает source discovery со списком
  собранного GTest binary;
- `ace_tests.lsan_capability` сообщает successful LSan probe либо Meson SKIP
  в ptrace-ограниченном environment;
- `ace_entry.fallback` добавляется при включённом weak-entry mode.

### Результаты проверок

Актуальные результаты приведены в [журнале проверок](TESTING.md#isolate-и-флаги-promise).

Проверка 2026-09-21 после исправлений TLS clock/cancel: Clang 22
ASan+UBSan/LSan host Meson suite прошёл **348/348** (344 GTests и четыре
infrastructure checks), GCC 16 TSan — **347/347** (LSan capability не
регистрируется). Успешные host-прогоны включают `io_uring`.
До последних TLS/cancel изменений дополнительно 33 scheduler/allocation/cutex
tests прошли десять shuffled повторов, четыре I/O fault tests — пять
host-повторов, десять standalone Nukes alignment/concurrency tests — пять
ASan+UBSan повторов. Два новых clock-initialization tests прошли 40 целевых
executions. Итоговая чистая GCC 16 ASan+UBSan/LSan сборка с опубликованным
Nukes прошла 348/348; финальный набор из 39 tests прошёл 20 shuffled повторов
на Clang ASan+UBSan и GCC TSan (по 780 executions). Команды и исторические
результаты фиксируются в `TESTING.md`.

Meson запускает каждый discovered GTest отдельным процессом; для проверки order
dependencies дополнительно используются shuffle/repeated runs по `TESTING.md`.
Результаты относятся к указанной конфигурации, а не к отсутствию открытых issues.

### Coverage

Последний GCC gcov union от **2026-08-23** по уникальным строкам
`include/ace/**`: **2262/2398 = 94.33%**. Методика, команды и module gaps находятся
в `TESTING.md`; значение относится к фактически собранному GCC coverage union и
не означает успешный Clang suite.

### Benchmarks

Опция `-Dbenchmarks=true` включает `ace_benchmarks`, `ace_pairs`,
`ace_probes`, `ace_workloads` и `ace_timers`. Установка `-Dasio_benchmarks=true` добавляет
парные `asio_pairs`, `asio_workloads` и `asio_timers`. Явно собираемые цели
`asio_uring_pairs` и `asio_uring_workloads` позволяют отдельно сравнивать I/O на io_uring.
Актуальные scenarios, baseline protocol и inventory находятся в
`BENCHMARKS.md`; benchmark не заменяет correctness test.


## Test-only toolkit bases (2026-09-22)

Восемь владельцев используют отдельные `*_testing` и
`*_testing::debug_tools`: `dispatcher`, `service_traits`, `slab_mempool`,
`hierarchical_time_wheel`, `kernel_controller`, `arena`, `extern_release`,
`nukes_node_arena`. Общий CRTP `ace::core::tools::testing_mixin<derived_t>`
из `include/ace/core/tools/testing_toolkit.h` содержит закрытый
`static consteval select_tools()` с `if constexpr (is_debug)` и публичный
`debug_tools`. Метод возвращает `std::type_identity`: derived toolkit ещё
неполный при инстанцировании базы и не должен конструироваться. Alias извлекает
выбранный тип — toolkit для debug или отдельный локальный пустой тип для release.
В production-классе отсутствуют debug setters, counters и snapshot
methods при `NDEBUG`; рабочие ownership/cadence/error fields сохраняются.
Обращения к optional members внутри `if constexpr (is_debug)` должны зависеть
от параметра шаблона: нешаблонная discarded branch всё равно проверяет имена.
Arena, dispatcher, slab и clock используют generic lambdas с зависимыми
обращениями, как kernel controller; это исправляет release compilation B83.

`service_traits` выбирает базу отдельно для каждой пары derived type/spawn mode,
с thread-local callback. Slab toolkit намеренно не шаблонный: callback один
на поток для всех payload types. Scoped tests меняют его через
`slab_mempool<int>::set_growth_for_testing()` и восстанавливают прежний callback.
Kernel toolkit сохраняет reset-ring protocol, а release initialize вызывает
`io_uring_queue_init_params()` напрямую. Debug/release определения классов
нельзя смешивать между translation units одного executable.

`tests/testing_toolkit_fixture.cpp` проверяет общую область slab hook,
thread isolation и независимость CRTP service hooks.
`tests/testing_toolkit_contract.cpp` компилируется в двух отдельных targets:
проверяет inheritance, пустые release bases и отсутствие test API через concepts,
а затем обычные allocation/scheduler/timer/I/O paths в обеих конфигурациях.

Полные B80 host suites: GCC/Clang ASan+UBSan+LSan — по 352/352, повторный
GCC TSan — 351/351. Исходный TSan сбой B82 зарегистрирован отдельно;
независимая от B80 shuffled-зависимость B81 исправлена позднее. Подробности в
`TESTING.md`.


## Контракты B42/B43/B46/B56 (2026-10-02)

- `io::buffer::shape(len)` запрещает assembled state через `std::logic_error`
  и увеличение tail через `std::out_of_range`; ошибки и allocation failure
  сохраняют данные, links и accounting. После `disassemble()` shrinking снова
  разрешён. Zero/equal lengths разрешены, отсутствие tail сохраняет no-op.
- `buffer::as<T>()` имеет удалённый primary template: доступны явные
  специализации `std::string` и `std::vector<std::byte>`. Неподдерживаемый
  тип отвергается при компиляции. Consumer contract проверяет оба направления.
- `queue<T>` уничтожает оставшиеся payloads и возвращает nodes общему pool
  за O(N) без allocations; pool должен переживать очередь. Detached nodes
  после `unlink/pop` принадлежат вызывающему.
- External-address `listener::accept` принимает `socklen_t*` как in/out
  pointer; storage и listener должны сохранять адрес и lifetime до завершения
  или отмены query, без изменения storage/length во время ожидания. Capacity
  сохраняется при submit; metadata получает не больше capacity/returned length
  и размера sockaddr_in. Остальные bytes обнуляются. Null addr игнорирует
  addrlen; null/zero-capacity output обнуляет peer metadata (B56).

## Уточнения B28/B37/B53/B60 — 2026-11-01

- Meson выбирает vendor flags через `get_id()`; LTO управляется `b_lto`.
- Fire-and-forget file/socket rejected submissions всегда освобождают command
  и buffer; unspecified error становится `-EIO`. Busy fallback применяется
  только без runner/command slot. `socket::setup_query()` сохраняет bool submit.
- `kernel_entity` хранит typed tuple в 8 uintptr-sized words с прежним
  alignment, проверяет size/alignment/nothrow construction/move/destruction;
  callbacks обеспечивают typed relocation и destruction, включая requeue.
- Debug-only `set_submit_rejection_for_testing` — thread-local scoped hook;
  INT_MIN пропускает submit, <=0 отклоняет без публикации/CQE. Release controller
  не предоставляет setter и не выполняет hook lookup.

## Coroutine frame alignment (B87) — 2026-11-08

Frame allocation сохраняет простой layout control_block + frame, alignment16.
Over-aligned объекты нельзя хранить внутри frame: caller владеет ими в обычном
scope и передаёт ссылки, сохраняя lifetime до completion/cancellation всех users.
В частности bus<int> имеет alignment64 из-за встроенных Nukes queues/freelists.
Два cancellation regressions владеют каналами в TEST_F, coroutine принимает ссылки.
Это ограниченный контракт, не поддержка произвольных over-aligned locals.
UBSan alignment не отключён; arena и протокол cross-thread release сохранены.
Дополнительные padding/cookie из версии B87 от01.11 удалены по запросу пользователя.

## Оптимизация после ревью корректности — 2026-12-22

Pipe `compose` создаёт один eager coroutine frame; storage-параметры владеют movable rvalue-операндами и заимствуют lvalues/immovable temporaries. Все шесть overloads сохраняют прежние return types и forwarding callable. Coroutine function pointer выполняет flatten, generic callable сохраняет вложенный тип результата.

I/O poll читает только возвращённый `io_uring_peek_batch_cqe` префикс без обнуления остального scratch array. В promise осталась единственная база `promise_locals`. Дублирующее поле `promise_type::_locals` удалено. Расширения должны обращаться к унаследованным полям напрямую и пересобрать все единицы трансляции.
