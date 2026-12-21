# Feed → Engine with an SPSC queue

A focused C++20 extraction of the original simulator. The simulator has two
worker threads: a feed generates limit orders and cancellations, and an engine
owns the order book. The original order book, SPSC algorithm, atomic memory
orders, cached indices, and cache-padding layout are preserved.

```mermaid
flowchart LR
    M["main(): configure and launch"] --> F["t_feed: run_feed()"]
    M --> E["t_engine: run_engine()"]
    F --> Q["Shared SPSC ring"]
    Q --> E
    E --> B["Private order book"]
```

## Build and run

From this directory on macOS or Linux:

```sh
bash build.sh
./build/feed_engine_tests
./build/feed_engine
./build/queue_bench
./build/false_sharing_bench
```

The default simulator run generates 200,000 messages at a target of 100,000 per
second. It prints processing counts, trades, final book state, and throughput.
Per-message latency recording is disabled by default.

```sh
./build/feed_engine --events 1000000 --rate 100000 --seed 42
./build/feed_engine --events 200000 --rate 0
./build/feed_engine --events 200000 --rate 100000 --latency
./build/queue_bench --json build/bench.json
```

`--rate 0` disables pacing. A fixed seed gives reproducible messages with the
same standard-library implementation. Random distributions can differ across
standard libraries. Pacing does not emit catch-up bursts after a scheduler delay.

Alternatively, use CMake on Linux, macOS, or Windows:

```sh
cmake -S . -B build/cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build/cmake --config Release
ctest --test-dir build/cmake -C Release --output-on-failure
```

Visual Studio executables are under `build\cmake\Release\`; single-configuration
generators put them directly in `build/cmake`. This directory is standalone and
requires no parent-project headers or downloaded dependencies.

## The file names and execution flow

Start with [src/main.cpp](src/main.cpp). Like the original project, it contains
explicit stage functions followed by `main()`:

1. `main()` reads options, constructs the synthetic feed, and allocates one ring.
2. It launches `t_feed` with `run_feed()` and `t_engine` with `run_engine()`.
3. `run_engine()` constructs its private book and publishes `engine_ready`.
4. `run_feed()` waits for readiness, then generates orders and pushes messages.
5. `run_engine()` pops messages and calls `add_limit()` or `cancel()`.
6. When generation ends, the feed publishes `feed_done` with release ordering.
7. The engine observes completion with acquire ordering and drains the queue
   before exiting. `main()` joins both workers before reading results.

The main thread coordinates startup and completion; the two workers process
messages. The feed template simply allows tests to supply a short recorded tape.
There is no separate orchestration header or anonymous worker loop to follow.

| File | Responsibility |
|---|---|
| [src/main.cpp](src/main.cpp) | `FeedMsg`, `FeedRing`, `Shared`, `EngineResult`, `run_feed()`, `run_engine()`, and startup |
| [include/qmm/md/feed_replay.hpp](include/qmm/md/feed_replay.hpp) | `SyntheticFeed::next()` generates orders; inherited CSV helpers are available but unused by the simulator |
| [include/qmm/md/types.hpp](include/qmm/md/types.hpp) | Order, trade, and top-of-book message definitions |
| [include/qmm/book/order_book.hpp](include/qmm/book/order_book.hpp) | Existing price-time matching, insertion, cancellation, and top-of-book queries |
| [include/qmm/core/spsc_ring.hpp](include/qmm/core/spsc_ring.hpp) | Existing bounded queue and atomic synchronization |
| [include/qmm/core/cache.hpp](include/qmm/core/cache.hpp) | Existing cache-padding helper |
| [include/qmm/core/cpu.hpp](include/qmm/core/cpu.hpp) | CPU relaxation instruction used while polling |
| [bench/queue_bench.cpp](bench/queue_bench.cpp) | Original mutex, spinlock, and SPSC comparison harness |
| [bench/false_sharing.cpp](bench/false_sharing.cpp) | Independent packed-versus-padded counter experiment |
| [tests/tests.cpp](tests/tests.cpp) | Correctness tests exercising the actual stage functions |

`qmm` and `md` are names retained from the original project; `md` means market
data. All ten `include/qmm` headers were copied unchanged from the parent at the
time of extraction/restoration. Additional benchmark helpers are `spinlock.hpp`,
`affinity.hpp`, `timing.hpp`, and `latency_histogram.hpp`. Their implementations
remain the same. Some inherited comments refer to the larger simulator.

## Atomics and ownership

Only the engine accesses the book and its result counters. After `join()`, the
main thread can safely read those ordinary, non-atomic results. Startup and
completion flags are separate from the queue's per-message synchronization.

The SPSC ring has exactly one producer and one consumer:

| Action | Memory ordering and purpose |
|---|---|
| Producer reads its own tail | Relaxed: only the producer writes it |
| Producer writes a payload, then stores tail | Release: publishes the completed message |
| Consumer refreshes tail | Acquire: observes published payloads |
| Consumer reads a payload, then stores head | Release: announces that the slot is available for reuse |
| Producer refreshes head | Acquire: observes released slots before reusing them |
| Consumer reads its own head | Relaxed: only the consumer writes it |

These relationships make ordinary payload reads and writes safe. `volatile`
would not replace this synchronization. Each side caches the peer's index and
refreshes it only when the queue appears full or empty, reducing shared atomic
reads. There are 65,536 preallocated slots with 65,535 usable entries; leaving
one empty distinguishes full from empty. Index wrapping uses a bit mask.

Both workers poll using `cpu_relax()`. A full queue makes the feed retry; an empty
queue makes the engine retry. Messages are not dropped. Busy polling consumes CPU
time and power. The simulator uses OS placement; the queue benchmark separately
requests core pinning where supported.

## Benchmarks

`queue_bench` retains the original three mechanisms:

- `std::mutex` protecting `std::queue`.
- The existing TTAS `Spinlock` protecting the same `std::queue` implementation.
- The existing lock-free SPSC ring.

It reports ping-pong handoff estimates and streaming throughput, with warm-up
iterations for ping-pong. Handoff is estimated as half the round trip; it is not
an independent one-way measurement. These are queue measurements, without book
processing. The locked queues and SPSC ring also differ in storage and allocation;
the result compares those implementations, not synchronization primitives alone.
The optional JSON output contains results and placement metadata.

On Linux and Windows the benchmark attempts placement on distinct physical cores.
On macOS it uses OS scheduling. Placement failures and clock backend are reported.
x86 can use the original calibrated hardware counter; unsupported x86 and ARM use
monotonic nanoseconds. No particular mechanism is guaranteed to win every run.

`false_sharing_bench` increments two independent atomic counters, first adjacent
and then separated by the original padding helper. It runs five trials with
alternating case order and reports median elapsed times. Its placement is left to
the OS on every platform. A packed/padded ratio above one means padding was faster
in that experiment. It does not measure an unpadded versus padded SPSC pipeline.

False sharing concerns independent variables sharing a coherence line. The SPSC
head and tail are separated with `CachePadded`, and the array is aligned separately.
The original helper uses 64-byte separation on x86 and conservative 128-byte
separation on ARM64. The benefit depends on cache geometry and worker placement.
Padding does not remove the communication needed to transfer payloads.

## Optional processing latency

`--latency` records one sample for every message, from before the first enqueue
attempt until after `add_limit()` or `cancel()` returns. Queue waits, scheduling,
and book processing are included. Generation, deliberate pacing, and external
network/exchange activity are outside this interval. No-op cancellations are
included and counted separately. The feed's virtual `OrderMsg::ts` is not used as
the measurement clock.

The simulator reads a monotonic clock in nanosecond units. Units do not imply
nanosecond resolution. Storage is reserved before worker startup, and sorting
happens after both joins. Instrumentation overhead is not subtracted. Without
`--latency`, there are no per-message measurement reads or stored samples.

## Scope and correctness

Tests cover FIFO delivery, full/empty transitions, wraparound, payload visibility,
price/time priority, cancellations, empty and single-message feeds, optional timing,
and replay equivalence between threaded and sequential book processing. Replay
uses more events than the queue capacity to exercise repeated slot reuse and
completion after the final enqueue.

The preserved book uses allocating map/list/hash-map containers. Only the queue's
steady-state operations are allocation-free. Some inherited comments call cancel
O(1), but the actual price-level lookup costs O(log P) for P levels.

Present this as an order-book simulator studying SPSC synchronization and cache
layout. The simulator contains the feed and engine only; benchmarks run as
separate executables. A complete trading strategy, risk stage, P&L stage, and
external exchange connection are outside this project's scope.
