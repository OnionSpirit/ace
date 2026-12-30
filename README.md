# ACE - Async Concurrent Execution

ACE is an experimental, pre-1.0 C++23 coroutine framework for Linux. It provides
a scheduler, coroutine types, task control, synchronization, timers, and
`io_uring`-based I/O.

> [!WARNING]
> ACE is not production-grade. Its API and behavior may change before 1.0, and
> known correctness and portability issues remain. Use it for experiments,
> learning, and framework development rather than critical applications.

Current project version: `0.9.9`.

## What ACE Provides

- Lazy, eager, and yielding coroutine types.
- A configurable multi-runner dispatcher.
- Spawn, join, cancellation, task migration, and future composition.
- Channels, a cooperative mutex (`cutex`), and a hierarchical timer wheel.
- Linux file, console, TCP, UDP, and raw-socket I/O through `io_uring`.
- A header-only public runtime API, with Meson integration for dependencies,
  tests, benchmarks, and the optional entry-point library.

```mermaid
flowchart TB
    App[Application coroutines] --> API[ACE public API]
    API -->|schedule| Dispatcher[Global dispatcher]
    API -->|spawn or post| Runner
    Dispatcher --> Runner[Per-thread runners]
    Runner --> Queues[Local, cross-thread, and service queues]
    Runner --> Router[Future routers]
    Router --> Timers[Clock and timer wheel]
    Router --> Sync[Channels and cutex]
    Router --> Kernel[Per-thread io_uring controller]
    Kernel --> IO[Files, console, and sockets]
    Timers -->|reattach| Runner
    Sync -->|reattach| Runner
    Kernel -->|CQE and reattach| Runner
```

The dispatcher owns one runner per configured thread. Runner 0 executes on the
thread that calls `ace::run()`; additional runners use persistent worker threads.
Automatic `schedule()` uses bounded load-aware sampling, while an explicit
runner target bypasses balancing. `schedule()` is safe for concurrent external
producers, including producers that exit before the queued task completes.
Work submitted while `run()` still has runnable tasks is included in that
call. A single runner checks its own runnable count directly. With multiple
runners, the dispatcher lets workers finish their current rounds and checks
for newly arrived work before returning. Tasks submitted after `run()`
returns stay queued until the next `run()`. Suspended coroutines are routed
to a timer, synchronization primitive, another runner, or an I/O service
and are reattached when they can continue.

## Requirements

- Linux with `io_uring` support.
- A C++23 compiler.
- Meson (1.6 or newer for tests) and Ninja. CMake is also used by Meson to consume the Nukes subproject.
- `liburing` and the Nukes queue library. Meson wrap files are included.
- GoogleTest and mimalloc for tests only.
- Google Benchmark for benchmarks only.
- Doxygen and Graphviz for generated API documentation.

ACE's runtime interface is header-only, but that does not mean dependency-free.
Programs still need the ACE and Nukes include paths and must link `liburing`.
Meson's `ace_dep` supplies those requirements. Enabling `ace_entry` also builds a
small static library that provides the optional weak `main()` entry point.

ACE uses a thread-safe, process-wide new/delete resource for dynamic Nukes
queues. Task queues allocate reusable pages from this resource. A task may
move to another runner and finish after the allocating thread exits. Once
all tasks on the pages have returned, the next batch reuses the slots in
page order regardless of the previous completion order. This storage is
separate from ACE's thread-local coroutine and I/O arenas.

Rebuild all translation units together when upgrading. The internal layouts
of task queues, runners and slab nodes have changed.

### `io_uring` Availability

Each runner owns a thread-local `io_uring` controller. Check it before relying
on I/O in an environment that may deny `io_uring` (for example, a sandboxed
container). The check initializes the ring on the calling thread without
starting its polling service.

```cpp
if (not ace::services::kernel_controller::available()) {
    const int error = ace::services::kernel_controller::initialization_error();
    // error is the negative errno returned by io_uring_queue_init_params().
}
```

Only the owning thread submits to its ring. ACE requests `IORING_SETUP_SINGLE_ISSUER`
so the kernel can use that guarantee. Cooperative completion processing lets
the runner handle pending work on submission or while polling an empty queue.
On `-EINVAL`, ACE retries without the single-issuer flag. A second `-EINVAL`
selects the default ring flags for older kernels. Other errors are final.
The status check reports the result of the last attempt.

If initialization fails, ACE never accesses the uninitialized ring. Awaited I/O
queries complete immediately with that same negative error; direct controller
submit functions return `false`; file-registration functions return the error.
Synchronous fire-and-forget file, socket, and console output reports it through
`ace::io::outcast::fail_cb_handler` instead of falling back to a blocking write.
If service startup or the submission queue runs out of memory, direct submits
return `false`, awaited I/O returns `-ENOMEM`, and fire-and-forget output reports
`-ENOMEM` through the same handler. A rejected request produces no completion. Fire-and-forget file/socket writes
release their command and buffer on every rejection; a rejection without an
error code reports `-EIO` and does not fall back to a blocking write.

Direct `kernel_controller::submit()` captures deferred parameters in storage
of `8 * sizeof(uintptr_t)` bytes, aligned to `alignof(uintptr_t)`. The parameter
tuple must fit and have non-throwing construction from its arguments, move and
destruction; unsupported signatures are rejected at compile time. Moving a queued
request preserves typed parameter lifetime. Pointer arguments remain non-owning
and their pointees must remain valid until the operation completes.

Scatter-gather sends with `send(msghdr*)` or `send(io::buffer&)` use a
single ordinary `SENDMSG` by default. Keep the header, segments and bytes
valid until completion. Pass `MSG_ZEROCOPY` to request `SENDMSG_ZC` when
you can leave the payload in use beyond the peer's receipt of the data.
For zero-copy sends, keep the observer and any borrowed payload alive and
the payload unchanged through the release notification. ACE then reports
the original send result. Handle short writes by sending the remaining bytes.
Buffer conversions reserve space for all chunks and preserve embedded zero
bytes. A clone owns its own chunks.

For awaited I/O, the operation result and the cancellation acknowledgement
are separate. If cancellation is accepted, ACE retains the awaiting coroutine
frame until both complete. Request cancellation on the thread that owns the
ring. Keep externally stored queries and borrowed buffers alive through
completion. A canceled socket creation releases a successful descriptor if
the coroutine never takes ownership of it.
When an awaited request is still in ACE's deferred queue, cancellation
completes it locally with `-ECANCELED`. Requests submitted to the kernel can
be canceled as soon as a submission slot is free, even while earlier
operations are still pending.

## Include Order

Start with `ace/ace.h`, then include extension headers:

```cpp
#include <ace/ace.h>
#include <ace/console.h>
#include <ace/futures/channel.h>
#include <ace/futures/cutex.h>
#include <ace/futures/polling.h>
#include <ace/futures/roaming.h>
#include <ace/futures/timeout.h>
#include <ace/net.h>
```

This order matters. Short names such as `ace::timeout`, `ace::channel`,
`ace::cutex`, `ace::polling`, `ace::println`, and `ace::input` are exported by
extension headers only when `ace/ace.h` has already defined `ACE_H`. Without that
order, use full names such as `ace::futures::timeout` and
`ace::console::println`.

The examples below use the preferred short names.

## Quick Start

```cpp
#include <ace/ace.h>
#include <ace/console.h>
#include <ace/futures/timeout.h>

#include <chrono>

using namespace std::chrono_literals;

ace::task hello() {
    co_await ace::timeout(10ms);
    ace::println("Hello from ACE");
    co_return;
}

int main() {
    ace::schedule(hello());
    ace::run();
}
```

`ace::run()` blocks while the dispatcher processes scheduled work. Concurrent
`run()` calls are rejected. The default runner count is one; `reload()` rejects
zero runners and active/pending work transactionally. Configure more runners
before scheduling work:

```cpp
int main() {
    ace::cfg::g_config._runners_amount = 4;
    if (not ace::reload())
        return 1;

    ace::schedule(hello());
    ace::run();
}
```

Workers start executing only after all worker threads have been created. If
startup throws, scheduled tasks remain untouched and `ace::run()` can be retried.

### Waiting for channel capacity

Use `ace::bus<T, N>` for multiple producers and consumers, `funnel` for one
consumer, `bridge` for a single producer and consumer, or `local` on one thread.
A full bounded queue rejects `push` without moving the value. To wait for space,
use `co_await channel.pending_push(std::move(value))`. The operation owns the
payload from the call onward. On a dynamic channel, `pending_push` delivers
eagerly and throws `std::bad_alloc` if it cannot allocate a node. Keep the channel alive through
completion or cancellation. A named pull can be reused after completion.
Parked channel and cutex operations prevent changes to the runner count via
`reload()` even when no work is runnable.

### Service affinity

A thread-local service must run on its registering thread. Pass its current
runner to `touch` or pass `nullptr` to select the current runner (runner zero
before `run()`). In the latter case drive `run()` on that same thread.
Shared services serialize startup. Callers still synchronize payload access.

## Debug Instrumentation

`is_debug` is true when `NDEBUG` is absent. Test-only hooks and allocator
statistics are inherited from `Toolkit::debug_tools`. Each toolkit derives
from `ace::core::tools::testing_mixin<Toolkit>`, which selects that base
through its compile-time `select_tools()` method.
With `NDEBUG`, those bases are empty: injection setters, `arena::stats()`,
`arena::live_system_chunks`, and `nukes_node_arena::outstanding_bytes()` are
unavailable. Release I/O initializes liburing directly.

When extending instrumentation, make optional member accesses template-dependent
inside `if constexpr (is_debug)`, as the existing generic lambdas do. A discarded
branch alone does not prevent lookup of members missing from the release base.

Use the same `NDEBUG` setting in every translation unit of an executable,
including any ACE entry library: the setting affects class definitions.
Meson builds the fault-injection GTests with `b_ndebug=false` and separately
checks the debug and release contracts, even when the project uses
`-Db_ndebug=true`.

Coroutine allocations use a 16-byte-aligned arena payload with the control block
immediately before the frame. Objects stored inside a coroutine frame must not
require alignment greater than 16 bytes, including by-value parameters and stored
return values. Keep over-aligned objects (including
Nukes-backed channels) in an ordinary caller-owned scope and pass references;
that scope must outlive completion or cancellation of every coroutine using them.
No extra alignment padding or saved allocation pointer is added to each frame.
Alignment diagnostics remain enabled in UBSan builds.

## Coroutine Types

| Type | Start policy | Purpose |
|---|---|---|
| `ace::async<T>` | Lazy | Returns `T`; starts when awaited or attached to a runner. |
| `ace::promise<T>` | Eager | Starts when the coroutine function is called. |
| `ace::automaton<T>` | Lazy | Produces values with `co_yield` and a final value with `co_return`. |
| `ace::generator<T>` | Lazy | Synchronous single-pass sequence for range-for iteration. |
| `ace::task` | Lazy | Alias for `ace::async<void>` and the type accepted by `ace::schedule()`. |

Use the C++23 generator for synchronous iteration.

```cpp
ace::generator<int> numbers() {
    co_yield 1;
    co_yield 2;
}

for (int value : numbers()) {
    ace::println("{}", value);
}
```

The sequence owns its coroutine frame, propagates exceptions through iteration,
and uses standard library allocation. Use `ace::automaton<T>` for asynchronous
sequences that await ACE operations and communicate with `ping()` and `join()`.

```mermaid
stateDiagram-v2
    [*] --> LazyCreated: call async, task, or automaton
    LazyCreated --> Running: co_await, spawn, or schedule
    [*] --> Running: call promise
    Running --> Suspended: co_await not ready
    Suspended --> Running: routed future becomes ready
    Running --> Yielded: automaton co_yield
    Yielded --> Running: ping
    Running --> Finished: co_return
    Running --> Canceled: cancel
    Finished --> [*]
    Canceled --> [*]
```

Every `ace::async<T>` is move-only. Moving it transfers ownership of its
coroutine handle; copying is not supported. This also applies to `ace::task`.
Move assignment releases the previous coroutine using the normal destruction
and cancellation rules before taking the source handle. Self-move is a no-op;
existing observers may keep the replaced frame alive until they release it.

`operation.track()` assigns a trace ID on first use. Repeated calls return the
same ID, including after moving the operation to another owner. An empty or
moved-from operation returns an error. Serialize calls on the same coroutine.

```cpp
ace::async<int> answer() {
    co_return 42;
}

ace::task await_answer() {
    auto operation = answer();
    auto value = co_await std::move(operation);
    ace::println("answer: {}", value);
    co_return;
}
```

### Scheduling Typed Coroutines

`ace::schedule()` accepts `ace::task`, not `ace::async<T>`. Await a typed
coroutine from another coroutine, spawn it, or explicitly discard its result
through `ace::task_wrap()`:

```cpp
int main() {
    auto operation = answer();
    ace::schedule(ace::task_wrap(std::move(operation)));
    ace::run();
}
```

### Spawn, Join, and Cancel

`co_await ace::spawn(child())` attaches the child to the current runner and
returns immediately with a move-only `async_handle`. A regular task's `join()`
waits for completion and returns `bool` for `void` or `std::optional<T>` for a
typed task. `cancel()` requests cancellation, and `done()` checks for a terminal
state.

```cpp
ace::async<int> calculate(int input) {
    co_return input * input;
}

ace::task parent() {
    auto handle = co_await ace::spawn(calculate(7));
    auto result = co_await handle.join();
    if (result)
        ace::println("result: {}", *result);
    co_return;
}
```

### Automatons

Automatons have different handle semantics:

- `ping()` consumes one pending `co_yield` value. After the automaton finishes,
  it can return the final `co_return` value.
- `join()` performs one ping-like read. If the automaton is still active, it
  then requests cancellation; it does not drain every yield.
- Canceling a coroutine waiting in `ping()` or `join()` releases that waiter;
  it does not consume the next value or cancel the automaton.
- `cancel()` explicitly stops the automaton.
- Destroying a live automaton handle automatically cancels the automaton.

```cpp
ace::automaton<int> numbers() {
    co_yield 1;
    co_yield 2;
    co_return 3;
}

ace::task consume_numbers() {
    auto handle = co_await ace::spawn(numbers());
    auto first = co_await handle.ping();
    auto next_and_stop = co_await handle.join();
    co_return;
}
```

## Suspension and Routing

ACE futures install a router in the waiting coroutine. The runner forwards the
coroutine node to that router instead of repeatedly polling the coroutine.

A `router_slot<Handle>` holds one `std::unique_ptr`. An empty slot allocates
nothing. Installing a concrete router allocates one chunk in the current
thread's ACE arena and can throw `std::bad_alloc`. Nested coroutines transfer
ownership without reference counting or moving the router. Its address stays
stable and the source slot becomes empty. Copying a populated slot clones
the router if it is copyable.

Custom futures no longer specify a slot capacity. Use `router_slot<Handle>`
without a size argument. The router must fit the arena budget and require at
most 16-byte alignment. Large routers use the arena's transient allocation
path. Calling `slot.release()` destroys the router immediately.
`auto owner = slot.reset()` detaches it until the returned owner is destroyed.
Discarding the return value releases the router at the end of the expression.

Custom coroutine rules expose the control router as `promise_router`.
The alias `ace::async<T, Rule>::promise_router` selects the implementation
of `ace::core::traits::promise_router_handle` for join, cancellation and yield.
Built-in routers are reconstructed on demand from the frame address.
Each custom router is constructed once from its coroutine handle and retains
its state across observations, even after the owning async goes away.
The promise stores its scheduling policy in `_flags`. Use `ace::roaming` and
`ace::polling` to change it. A nested await borrows the current caller's
routing state during suspension and polling. It never keeps the previous
caller's address or copies the child's terminal status into its parent.

Rebuild all translation units and the entry library together. Their headers
must agree on the layouts of the promise, dispatcher, runner and timeout.
Extensions that used `handle.promise()._locals._runner` should use
`handle.promise()._runner` or access the inherited `promise_locals` base.

### Exceptions and direct awaits

A direct `co_await` of an `ace::async<T>` or `ace::promise<T>` rethrows
the original exception in the caller, including failures before suspension.
Handle it with ordinary C++ exception handling.

```cpp
ace::async<int> read_value() {
    throw std::runtime_error("unavailable");
    co_return 42;
}

ace::task consume() {
    try {
        int value = co_await read_value();
        (void)value;
    } catch (const std::runtime_error& error) {
        std::cerr << error.what() << '\n';
    }
}
```

Include `<iostream>` and `<stdexcept>` for this example. The first direct
await consumes the exception. Awaiting the same failed object again throws
`std::logic_error`. An unconsumed failure is reported when the owner is
released. A spawned task's `join()` keeps its existing status contract.
It returns `false` or an empty optional on failure.

### Cleanup and frame lifetime

Keep the result of `co_await ace::backup(payload)` in a local variable.
A discarded result immediately leaves scope and protects no later operation.

```cpp
ace::task update(bool& rolled_back) {
    auto guard = co_await ace::backup([&rolled_back](ace::promise_lifecycle status) {
        rolled_back = status == ace::promise_lifecycle::e_canceled;
    });
    co_await ace::suspend{};
    guard.detach();
}
```

The guard is immovable and borrows its frame without adding a reference.
Canceling or dropping an incomplete task makes it terminal. Cleanup runs
when the last reference releases the frame, possibly on another thread.
Outstanding I/O or observers can delay that release. Keep borrowed data alive
until cleanup completes. Successful scope exit, exception unwinding and
`detach()` suppress the callback. Use a scope or `detach()` to protect one
operation. The previous `insure`, `emergency` and `emergency_default` APIs
have been removed.

Synchronous callbacks execute in reverse construction order. They may take
no argument or the cancellation status. A throwing callback is reported to
stderr and the remaining guards still run. A lazy `ace::task` or a callable
returning one is scheduled independently. A coroutine callable's closure is
kept alive through completion. Binding reserves the wrapper frame. The
callback creates its own coroutine frame when the wrapper runs. Failure
to publish a task during destruction terminates the process.
There is no ordering guarantee between asynchronous completions. Drive
`ace::run()` after the final release to execute scheduled cleanup. Dispatcher
shutdown discards leftover work without running new coroutine bodies.
Calling `ace::run()` during shutdown throws `std::logic_error`.

```mermaid
sequenceDiagram
    participant C as Coroutine
    participant F as Awaited future
    participant P as Promise router slot
    participant R as Runner
    participant W as Wait facility
    C->>F: co_await
    F->>P: install router
    C-->>R: suspend
    R->>P: inspect router
    P->>W: redirect coroutine node
    W-->>R: future ready, reattach node
    R->>C: resume
```

Timer futures route to the clock's hierarchical time wheel. I/O queries route to
the current thread's `io_uring` controller. Channels and `cutex` maintain waiter
queues. `ace::reattach()` can move a suspended coroutine to another runner.
During a contended `cutex` acquisition the registering runner frees the
temporary router before publishing the waiter. The queued node keeps the
coroutine alive.

When multiple tasks await the same ordinary task through `join()`, completion
wakes each registered waiter. Keep handle operations serialized on the owning
runner. Sharing a move-only result still requires a single consumer.
If allocating the first waiter queue fails, `join()` raises `std::bad_alloc`
and can be retried. Awaited I/O reports a router allocation failure as
`-ENOMEM` before submitting a request. A relative timer whose deadline
exceeds the millisecond timeline raises `std::overflow_error`.

Use one `ace::guard guard(mutex)` per coroutine. A second acquisition before
release throws `std::logic_error`. With `co_await guard.capture()`,
the waiter stays on its runner and scope exit unlocks the mutex. A contended
`co_await guard.isolate()` can move the task to the releasing runner. Always use
`co_await guard.release()` after `isolate()` to return to the original runner.
Avoid thread-local references across migration. Ordinary and volatile guards
support both forms. Cancellation destroys a guard stored directly in the
coroutine frame without reporting a missing release. After `isolate()`, a guard
stored outside that frame must be explicitly released before destruction.
Otherwise its destructor unlocks the mutex and throws `std::logic_error`;
destruction through a `noexcept` owner such as `std::unique_ptr` terminates.
On normal scope exit, a missing release after `isolate()` also unlocks the mutex
and throws `std::logic_error`.

The thread-local clock samples `std::chrono::steady_clock` when registering
a timer. A zero or negative relative wait yields to the scheduler without
starting the clock. Positive relative durations round up to
whole milliseconds. The registration timestamp retains its fractional
millisecond, so a 1 ms timeout can finish exactly 1 ms after registration.
The 1 ms wheel tick selects a bucket. A poll checks due timers within that
bucket without waiting for its end. `expire` preserves its absolute
steady-clock deadline.

A timer cannot complete early. The scheduler limits its polling sleep to
the next wheel check, but operating system scheduling, other work and the
per-poll delivery limit can still delay a wake. There is no hard upper bound
on lateness. `clock::current_time()` returns the last processed millisecond
snapshot.

When many timers expire together, the runner can spend more of the current
round on local continuations while still accepting external submissions.
This helps due tasks catch up during a stream of new registrations. Each
queue retains its own ordering rules. Tasks in different queues have no
guaranteed order relative to one another.

On Linux, when the clock is the only service, submitting work can wake
the runner before the next tick. For intermediate waits it can sleep on
a private futex if the thread's timer slack leaves time for a precise
wake. Near the deadline, or when that check fails, the runner uses a
monotonic `timerfd` opened on demand and reused until runner destruction.
If the kernel timer is unavailable, the dispatcher falls back to bounded
sleeps. ACE leaves the application's timer slack unchanged.

If clock startup or timer insertion fails, the exception is delivered by
`co_await timeout(...)` or `co_await expire(...)` inside the waiting coroutine.
It can be caught there; an uncaught exception follows normal coroutine failure
and cleanup.

ACE also overloads logical composition for futures:

- `a or b` resumes when one operation wins.
- `a and b` waits for both operations.
- `sender >> responder` passes a result into another operation.

If an operand throws while an AND or OR observer awaits it, ACE cancels its
siblings and rethrows the exception at the caller's `co_await`. A bare
`reattach(target)` operand visits the target queue and completes on the
caller's runner. To move the calling coroutine, await `reattach` directly.

Composition supports move-only results. A pipe owns movable temporary operands,
so its returned operation can be stored and awaited later. Borrowed operands
must outlive completion or cancellation. A non-movable temporary must be awaited
within its original full expression.

Do not use `&&` or `||` with non-`bool` ACE-related values. Those operators are
also composition syntax and can select an unintended overload.

## I/O Buffers

`ace::io::any` owns a decayed copy of an lvalue or a moved value. The holder
is move-only and requires a non-throwing payload destructor. Allocation failure
leaves it empty. Exceptions from value construction propagate. Storing a
pointer, including a decayed array, does not extend the pointee's lifetime.

`ace::io::buffer::shape(length)` shrinks the last appended or expanded chunk.
Growing that chunk throws `std::out_of_range`. Calling `shape()` after
`assemble()` throws `std::logic_error`; call `disassemble()` first. These errors
and allocation failure leave the buffer unchanged. Zero and equal lengths are
allowed; an unassembled buffer with no chunks is unchanged.

`buffer.as<std::string>()` and `buffer.as<std::vector<std::byte>>()` copy the
payload into the requested container. Unsupported target types are compile-time
errors.

Formatted append and prepend use one bounded pass for up to 128 bytes.
Longer output is formatted again in its final chunk. Custom formatters should
produce consistent output across passes and must not rely on being called twice.

Typed `buffer::append()` and `prepend()` throw `std::length_error` if the byte
count exceeds `size_t`. The buffer is unchanged.

Typed `io::link::write()` copies the bytes of a vector, array, or span into
its output buffer. Empty typed ranges return without dispatching a write.

`io::link::read_buf()` and `connection::recv_buf()` return accumulated bytes
when a short read or EOF follows data. An empty EOF remains `std::unexpected(0)`.
A read error takes precedence over accumulated bytes and returns a **positive**
errno in `io::input_t`; raw read/recv queries still return negative errno values.
`read_buf()` is lazy; `recv_buf()` is eager and must still be awaited.
`fs::file_link` reads and writes use and advance the descriptor's shared file
position. Fire-and-forget write failures report a negative errno through
`io::outcast::fail_cb_handler`, including blocking writes outside a runner.
Low-level `io::read_query` retains positional semantics: its default offset is
zero, and explicit offsets do not advance the descriptor's current position.

An `fs::file` open query owns the pathname from creation. The source can go
out of scope before the query is awaited. If cancellation wins before the
awaiter takes a successful result, the query closes the opened descriptor.

## Networking

Creating a valid `bind()`, `connect()`, or `listen()` query transfers the file
descriptor to the query and invalidates the source. Bind and connect copy their
address at creation. Awaiting a successful query transfers the FD to the next
entity. A failed kernel operation returns an invalid entity with its error and
closes the FD. Create a fresh socket to retry after a kernel error.

`socket_tcp` and `socket_udp` select IPv4. Their `_v6` variants select IPv6
and carry `sockaddr_in6` address metadata. Raw socket factories are available
for both families and require OS permissions. Text overloads accept numeric
addresses from a bounded `string_view`. Malformed text, including embedded
NUL bytes, gives `EINVAL` without submitting I/O and leaves the source usable.
Use the binary address overload when an IPv6 scope ID is needed.

`accept(address, port)` validates the text address and accepts the next queued
client. Typed `send()`, `sendto()`, and `recv()` return `-EOVERFLOW` without
submitting when the byte count exceeds the limit of one kernel request.

The external-address overload `listener.accept(sockaddr*, socklen_t*, flags)`
uses a writable length: supply the address storage capacity before awaiting it;
the kernel reports the actual address length on completion. Keep the listener,
address storage and length at stable addresses until completion or cancellation,
and do not modify them while the query is pending. A short buffer receives only
its capacity; the returned length can be larger. Connection peer metadata keeps
the returned prefix and zeroes the rest. With a null address pointer, the length
pointer is ignored and peer metadata is zeroed; zero-capacity output also gives
zeroed metadata.

```mermaid
stateDiagram-v2
    [*] --> SocketEntity: co_await socket_tcp or socket_udp
    SocketEntity --> StreamMode: TCP bind
    SocketEntity --> Connection: TCP direct connect
    StreamMode --> Listener: listen
    StreamMode --> Connection: connect
    Listener --> Connection: accept
    SocketEntity --> NetInterface: UDP bind
    NetInterface --> Connection: UDP connect
    Connection --> [*]: close or destruction
    NetInterface --> [*]: close or destruction
    Listener --> [*]: close or destruction
```

`connection::recv_buf()` is special: it returns an eager
`ace::promise<ace::io::input_t>`, so receiving starts immediately when the method
is called. You must still `co_await` that promise to obtain the result and keep
its owning object alive.

```cpp
#include <ace/ace.h>
#include <ace/console.h>
#include <ace/net.h>

#include <cstdint>
#include <string>
#include <string_view>

ace::task tcp_client(std::string_view host, std::uint16_t port) {
    auto socket = co_await ace::net::socket_tcp{};
    if (not socket)
        co_return;

    auto stream = co_await socket.bind("0.0.0.0", 0);
    if (not stream)
        co_return;

    auto connection = co_await stream.connect(host, port);
    if (not connection)
        co_return;

    if (co_await connection.send("hello") < 0)
        co_return;

    auto input = co_await connection.recv_buf();
    if (input)
        ace::println("reply: {}", input.value().as<std::string>());
    co_return;
}
```

## Important Safety Rules

### Coroutine Lambda Lifetime

Coroutine lambdas are supported. For a capturing coroutine lambda, keep the
lambda closure alive until the returned coroutine has completed or been
cancelled. The coroutine may retain a pointer to its closure, so immediately
invoking a temporary capturing lambda and storing its returned `async` can leave
the coroutine with dangling captures. Named coroutine functions remain the
simplest choice when closure lifetime would otherwise be difficult to see.

### Ownership and Lifetime

- Treat every `ace::async<T>` and `async_handle` as move-only.
- Move a typed async when ownership is transferred to `task_wrap()` or another
  owner.
- Do not access a network entity after a consuming transition.
- Self-move assignment of `ace::fs::file` preserves its path and descriptor state.
- Moving `ace::core::tools::queue<T>` preserves node addresses and keeps
  self-removal O(1). Rebinding ordinary nodes takes O(N). Timer queues
  rebind just the two ends in O(1). The source remains empty and reusable. The
  allocator must outlive both queues and their nodes. The internal
  `slab_mempool<T>` cannot be copied or moved because nodes refer to it by address.
- Destroying a queue destroys its remaining payloads and returns their nodes to
  their original pools in O(N). The caller must transfer nodes detached by
  `unlink()` or `pop()` to another queue or explicitly release them. The
  allocating pool must outlive the node even after a transfer. For a node
  supplied directly by the caller, the caller retains the storage.
- Rebuild all translation units together after updating ACE. If you use
  internal queue nodes directly, replace positional initialization and
  structured bindings with named access. For caller-owned storage, use
  `q_node<T> node{}` and `node.construct(value)` so the source pool stays
  null. Traverse a queue using `first()` and `next(node)`. A timer slot
  links its endpoints to a private anchor and omits `owning_queue`.
- Await eager operations such as `recv_buf()` even though they start before the
  await.
- Cancellation is part of coroutine and router lifetime management; do not let
  references used by an operation expire while it is suspended.
- Keep a capturing coroutine lambda's closure alive for the entire lifetime of
  the coroutine returned by that closure.

## Build and Use

Use Meson 0.63 or newer for wrap patches. A fresh setup applies
`subprojects/packagefiles/nukes-brainstorm.patch` to the pinned Nukes revision.
For an existing checkout, use the matching Nukes `brainstorm` branch or apply
the patch once to the pinned revision before rebuilding. Meson can reuse an
existing source directory without applying a changed wrap.

Configure the project and resolve its runtime dependencies:

```bash
meson setup build
meson compile -C build
```

When ACE is a Meson subproject, consume its declared dependency:

```meson
ace_dep = dependency('ace', fallback: ['ace', 'ace_dep'])

executable(
  'my_app',
  'main.cpp',
  dependencies: ace_dep,
)
```

The default build expects the application to provide `main()`. To build ACE's
optional weak entry point for a `co_main()` application, configure with
`-Dace_entry=true`.
The process returns the entry's successful `co_return` code. An unhandled
exception or cancellation returns `EXIT_FAILURE`; a missing `co_main()`
returns 126.

## Tests

```bash
meson setup build-test -Dtests=true
meson compile -C build-test ace_tests
meson test -C build-test --print-errorlogs
```

For an existing build directory, use
`meson setup build-test --reconfigure -Dtests=true` before compiling. Meson
registers each GoogleTest case as a separate test process. Run ACE's own suite
without dependency tests through `meson test -C build-test --suite ace`.

GCC and Clang flags are selected by compiler identity. LTO is opt-in through
Meson `-Db_lto=true`; Clang does not implicitly enable it.

Test targets default to ASan. The sanitizer matrix uses separate build
directories because TSan cannot be combined with ASan:

```bash
meson setup build-asan -Dtests=true -Dtest_sanitizers=address
meson setup build-ubsan -Dtests=true -Dtest_sanitizers=address,undefined -Dtest_leak_detection=disabled
meson setup build-tsan -Dtests=true -Dtest_sanitizers=thread
```

`-Dtest_leak_detection=enabled` requires an LSan-capable environment. The
default `auto` mode records a skipped `ace_tests.lsan_capability` check under
ptrace and still runs correctness tests with leak detection disabled; it never
suppresses non-LSan sanitizer failures.

When the linker supports `--wrap`, Meson includes `timer.wait_contract`.
It checks wakeup races, descriptor cleanup, system-call failures and the
idle delay between consecutive reads in a separate executable. The wrappers
are confined to that test.

## Benchmarks

```bash
meson setup build-bench -Dbenchmarks=true
meson compile -C build-bench ace_benchmarks
./build-bench/ace_benchmarks
```

The benchmark target is compiled as a release target (`-O3` with `NDEBUG`), so
`is_debug` is `false` in benchmark code.

For an existing build directory, use
`meson setup build-bench --reconfigure -Dbenchmarks=true`. Benchmark results are
not correctness tests and should be compared across repeated runs in the same
environment.

With `-Dbenchmarks=true`, Meson also registers `ace_pairs` (portable workloads),
`ace_probes` (isolated operations, warmed handoffs and timer lateness),
`ace_timers` (up to 1,048,576 waits, cancellation and remote submissions)
and `ace_workloads` (persistent TCP, cached file reads, pipelines, fan-out,
serialized updates and deadlines). The workload report includes throughput
and individual operation latency at p50, p95 and p99.
All ACE targets build without Boost. To run the same workloads against
Boost.Asio, install Boost headers with C++20 coroutine and experimental
channel and awaitable operator support, then run

```bash
meson setup build-compare -Dbenchmarks=true -Dasio_benchmarks=true
meson compile -C build-compare ace_pairs asio_pairs ace_timers asio_timers ace_workloads asio_workloads
python3 benchmarks/compare.py --ace build-compare/ace_workloads --asio build-compare/asio_workloads --out /tmp/ace-workloads
python3 benchmarks/compare.py --ace build-compare/ace_pairs --asio build-compare/asio_pairs --out /tmp/ace-comparison
python3 benchmarks/compare.py --ace build-compare/ace_timers --asio build-compare/asio_timers --out /tmp/ace-timers
```

ACE file, pipe and socket workloads require working Linux `io_uring`.
TCP workloads use IPv4 loopback. The default Asio file adapter runs
POSIX `pread` on a dedicated pool thread. The [workload guide](benchmarks/README.md)
also covers native Asio `io_uring`, the measurement boundaries and the capability matrix.

## API Documentation

The Doxygen target is generated directly from the project configuration; it is
not a Meson build target:

```bash
doxygen Doxyfile
```

Open `docs/doxygen/html/index.html`. The Doxygen input includes this README,
the benchmark guide and all public headers under `include/`.

## Project Status

ACE currently targets Linux and GCC/Clang-style toolchains. The project is below
version 1.0, has open bugs and technical debt, and may make breaking API changes.
See `agents/ISSUES.md` for the internal issue register and the generated Doxygen
pages for detailed API contracts.
