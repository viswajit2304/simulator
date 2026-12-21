# quant-mm-sim

**A C++20 low-latency market-making simulator that connects exchange-style order-book mechanics to the systems effects that drive real trading P&L.**

## What this demonstrates

- A five-stage, thread-per-stage trading pipeline: feed -> engine -> strategy -> risk -> analytics.
- Lock-free SPSC rings on the hot one-producer/one-consumer paths, with cache-line padding and head/tail caching.
- Native Linux/Windows CPU affinity, with an OS-scheduled macOS mode.
- End-to-end market-update-to-applied-action latency using calibrated x86 TSC or monotonic nanoseconds on ARM.
- A price-time-priority limit order book with O(1) cancellation through order locators.
- A passive, post-only market maker with spread, imbalance and inventory skew.
- Independent pre-trade risk controls plus an engine-authoritative hard inventory cap.
- P&L attribution, mid-price marking, Sharpe and drawdown reporting.

For the deeper systems primer, see [docs\CONCEPTS.md](docs/CONCEPTS.md). For implementation design and trade-offs, see [docs\DESIGN.md](docs/DESIGN.md).

## Repository layout

```text
quant-mm-sim\
|-- CMakeLists.txt              # C++20 CMake/Ninja build; header-only qmm_core
|-- scripts\
|   |-- build.sh                # Linux/macOS build (CMake or compiler-only)
|   |-- run-all.sh              # Build, test, run demos, generate dashboard data
|   |-- gen-dashboard-data.py   # Portable JSON-to-dashboard packaging
|   |-- build.ps1               # Finds VS via vswhere, enters vcvars64, builds
|   |-- run-all.ps1             # One command: build, test, run demos, make data.js
|   `-- gen-dashboard-data.ps1  # Packages metrics JSON into docs\data.js
|-- src\
|   `-- main.cpp                # Five-stage pinned pipeline, CLI, TUI, metrics export
|-- include\qmm\
|   |-- core\                   # Cache padding, timing, rings, spinlock, affinity
|   |-- md\                     # Market-data types and deterministic synthetic feed
|   |-- book\                   # Price-time-priority limit order book
|   |-- strategy\               # Market-maker quote logic
|   |-- risk\                   # Position and loss risk gates
|   `-- analytics\              # P&L, Sharpe and drawdown tracking
|-- docs\
|   |-- CONCEPTS.md             # Systems concepts explainer
|   |-- DESIGN.md               # Detailed implementation design
|   |-- dashboard.html          # Self-contained HTML report dashboard (Chart.js)
|   `-- data.js                 # Generated metrics for the HTML dashboard
|-- bench\                      # queue_bench (lock comparison) + affinity_bench
`-- tests\                      # run_tests.cpp: dependency-free unit harness
```

## Build

Linux, macOS (including Apple Silicon), and Windows are supported. The native
executables need a C++20 compiler and the standard library. CMake 3.20+ is the
preferred build system; the Unix build script also supports a compiler-only
build when CMake is absent. Python 3 is needed only to package dashboard data.

On Linux or macOS, from the repository root:

```sh
bash scripts/build.sh
./build/qmm_sim --events 2000000 --rate 1000000 --dashboard
```

The script uses `c++` by default in compiler-only mode; set `CXX=clang++` or
`CXX=g++` to choose another compiler. `QMM_BUILD_DIR` selects an alternate output
directory. A manual CMake build is:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows retains the existing Visual Studio C++ toolset workflow:

```powershell
.\scripts\build.ps1
.\build\qmm_sim.exe --events 2000000 --rate 1000000 --dashboard
```

### Platform behavior

| Feature | Linux | macOS | Windows |
|---|---|---|---|
| CPU placement | `pthread_setaffinity_np`, respecting allowed CPUs/cpusets | OS scheduling; exact CPU pinning unavailable | Windows thread affinity, current processor group |
| Core discovery | sysfs sibling lists, filtered to allowed CPUs | `sysctl` physical/logical counts | Windows topology APIs |
| Timing | Calibrated invariant x86 TSC where supported; monotonic ns otherwise | Same; Apple Silicon uses monotonic ns | TSC calibrated against QPC, or QPC ns fallback |
| Spin hint | x86 `pause` / ARM `yield` | x86 `pause` / ARM `yield` | Architecture-appropriate hint |
| Priority | Best-effort per-thread nice adjustment; no root required | Default scheduler priority | Best-effort Windows priority boost |

Reports identify the clock backend and actual number of pinned stages. A macOS
run does not claim TSC timing or pinned-core performance on Apple Silicon.
Affinity/SMT benchmark comparisons are skipped when the required placement is
unavailable; the queue and false-sharing benchmarks still run with OS scheduling.
Benchmarks restore their original affinity between experiments.

## Run

```sh
./build/qmm_sim --events 2000000 --rate 1000000
```

Options:

| Flag | Meaning |
|---|---|
| `--events N` | Number of synthetic market-data messages to generate. Default in `main.cpp` is 2,000,000. |
| `--rate R` | Feed pacing in events/second. `--rate 1000000` offers 1.0 M events/s; `--rate 0` runs unpaced for peak throughput. |
| `--no-pin` | Disable per-stage CPU pinning and priority boost. Useful for A/B comparisons against the OS scheduler. macOS always uses OS scheduling. |
| `--dashboard` | Draw a live, in-place terminal (TUI) dashboard while the run executes: progress, instantaneous/overall throughput, inventory gauge, a P&L sparkline, and the risk/execution counters. |
| `--metrics-out PATH` | Write a JSON metrics document (config, throughput, latency percentile curve, P&L, risk, downsampled equity curve) to `PATH`. Consumed by the HTML dashboard. |

### Dashboards

Two complementary views are included:

- **Live terminal dashboard** — pass `--dashboard` to watch the pipeline in real time (best with a longer run so the frames are visible):

  ```sh
  ./build/qmm_sim --events 5000000 --rate 500000 --dashboard
  ```

  It redraws in place using ANSI/VT sequences and a Unicode-block P&L sparkline (the console is switched to VT + UTF-8 automatically on Windows).

- **HTML report dashboard** — `docs\dashboard.html` is a single, self-contained, dark-themed page (Chart.js via CDN) that renders KPI cards, the equity curve, the market-update→applied-action tail-latency curve, the lock-comparison charts, and a risk panel. It loads its data from `docs\data.js`, which is generated from the binaries:

  ```sh
  bash scripts/run-all.sh                  # Linux/macOS: build, test, run, package
  bash scripts/run-all.sh 500000 100000    # optional event count and offered rate
  # then open docs/dashboard.html in a browser
  ```

  On Windows use `.\scripts\run-all.ps1`. Both workflows regenerate `docs/data.js`.

  Under the hood, `run-all.ps1` runs `qmm_sim --metrics-out build\metrics.json` and `queue_bench --json build\bench.json`, then `scripts\gen-dashboard-data.ps1` wraps both into `docs\data.js` (`window.QMM_METRICS` / `window.QMM_BENCH`). Every panel degrades gracefully with a placeholder if `data.js` is missing.

## What the end-to-end latency measures

```text
START: feed event ready, immediately before its first enqueue attempt
  -> feed queue -> engine applies market update -> top-of-book snapshot
  -> strategy computes cancels/quotes -> risk checks -> order queue
END: engine finishes placing an accepted order or removing a canceled order
```

The original feed timestamp and event sequence follow the snapshot and every
resulting action unchanged. The endpoint is the action taking effect in the
simulated book, not a later fill, analytics update, or external exchange reply.
Feed generation and the intentional pacing wait happen before the start;
queue waits, scheduling delays, book processing, strategy and risk work are included.

- **One sample per applied action**, not per feed event or entire quote batch.
  Both quotes and successful cancels contribute; one snapshot can produce up to
  four samples. A cancel uses the update that triggered the cancel, not the
  timestamp of the order being canceled.
- The strategy still receives snapshots every **50 feed events**, only for a
  two-sided book. Each snapshot is attributed to its triggering (50th) event.
  Earlier events in that batch are not individually timed. Full snapshot queues
  may drop updates; exported counters report published and dropped snapshots.
- Risk/post-only/inventory rejections and no-op cancels are excluded from the
  latency distribution and counted separately. Clock reversals are excluded and
  reported as `invalid_clock_samples`. An empty run has no latency samples.
- The engine waits for all strategy/risk responses before finalizing the report,
  so delayed final actions are included. Live latency is an EWMA, not a median.

JSON uses `schema_version: 2` and `latency_ns.kind: "market_to_action"`, with
sample counts, endpoint metadata and p50/p99/p99.9/max/mean. The HTML dashboard
recognizes this kind and leaves end-to-end panels unavailable for legacy
`docs/data.js` reports rather than relabeling old feed-handoff numbers.

## Benchmarks and tests

The build produces two benchmarks and three test executables:

```sh
./build/qmm_tests
./build/qmm_pipeline_tests
./build/qmm_platform_tests
./build/queue_bench
./build/affinity_bench
```

On Windows the names have an `.exe` suffix. CMake users can run all correctness
tests with `ctest --test-dir build --output-on-failure` (add `-C Release` for a
multi-configuration generator). The pipeline tests check original-event
propagation, deliberate strategy/risk delays, applied-action filtering, empty
runs, clock reversals, and draining full feedback queues. Platform tests check
clock conversion and actual affinity selection/restoration where supported.
All tests use the same production headers as the simulator; no OS stubs are used.
The GitHub Actions workflow builds/tests on Ubuntu, macOS and Windows.

`queue_bench` measures the true one-way hand-off latency with a **ping-pong**
(only one message in flight, so the number is the pure core-to-core cost, not
backlog residence) and streaming throughput. Representative results on the
AMD EPYC 9V74 (two distinct physical cores):

| Mechanism | latency p50 | latency p99.9 | throughput |
|---|---:|---:|---:|
| `std::mutex` + queue | ~956 ns | ~15,400 ns | ~12 M items/s |
| spinlock + queue | ~155 ns | ~350 ns | ~12 M items/s |
| lock-free SPSC ring | ~125 ns | ~235 ns | ~312 M items/s |

The lock-free ring wins on both the median and, crucially, the tail: neither
thread ever blocks or enters the kernel, so it avoids the sleep/wake syscall
that inflates the mutex tail. `affinity_bench` additionally shows a ~5x
slowdown from false sharing (two counters on one cache line vs padded onto
separate lines).

## Architecture

```text
+---------+  feed_ring   +-----------------+  top_ring   +----------+
|  FEED   |=============>| ENGINE / BOOK   |============>| STRATEGY |
| replay  |   SPSC       | match + top/mid |   SPSC      | quotes   |
+---------+              +-----------------+             +----------+
                               ^      |                       |
                               |      | trade_ring            | risk_in
                               |      v                       v
                         order_ring +-----------+        +----------+
                           SPSC     | ANALYTICS |        |   RISK   |
                                    | P&L/stats |        | limits   |
                                    +-----------+        +----------+
                                          |                  |
                                          `-- promise/future  `-- approved orders
```

The stages communicate through fixed-size lock-free SPSC rings. Shared state that must cross stages immediately, such as position, equity, done flags and live mid price, is published with atomics.

## Historical feed-handoff result: AMD EPYC 9V74

The numbers below predate end-to-end instrumentation and measure **only feed-to-engine handoff**. They are not end-to-end reaction latency. Regenerate metrics to measure the current pipeline.

Run: `build\qmm_sim.exe --events 2000000 --rate 1000000` on AMD EPYC 9V74, 8 physical cores / 16 logical CPUs, SMT on, single NUMA node.

| Area | Metric | Result |
|---|---:|---:|
| Throughput | Offered load | 1.0 M events/s |
| Throughput | Achieved | ~0.95 M events/s |
| Feed -> engine latency | p50 | 110 ns |
| Feed -> engine latency | p99 | ~388,000 ns |
| Feed -> engine latency | p99.9 | ~6.2 ms |
| Feed -> engine latency | max | ~7.7 ms |
| Feed -> engine latency | mean | ~28,000 ns |
| Risk/execution | peak_abs_inventory | ~214, with hard cap 600 |
| Risk/execution | risk_approved | 80,000 |
| Risk/execution | risk_rejects | 0 |
| Risk/execution | post_only_rejects | ~507 |
| P&L | our_fills | ~9,500 |
| P&L | final_position | ~70 |
| P&L | final_equity | ~-765,000 tick-$ |
| P&L | Sharpe | ~-0.15 |

The historical 110 ns median covers receipt by the engine, before book processing and strategy execution. The current headline metric covers the full reaction path described above. Queue micro-benchmarks remain available for isolated handoff measurements; their results should not be compared as equivalent to full trading reaction latency.

## Adverse-selection finding

The negative P&L is a legitimate result, not a cosmetic problem. In this run the strategy is passive and post-only: it rests quotes in the book and refuses to cross the spread. Under queueing, scheduling latency and feed bursts, some resting quotes become stale; informed aggressive flow then trades against those quotes immediately before the market moves against them.

That is the classic market-making failure mode: **latency -> stale quotes -> adverse selection -> negative P&L**. Widening quotes reduced fills and shrank the measured loss, from roughly -765k tick-$ at half-spread 2 to roughly -430k tick-$ at half-spread 6, which supports adverse selection as the driver. The simulator's value is that it quantifies this relationship instead of only demonstrating fast queues in isolation.

## Future work

- Add configurable strategy parameters for half-spread, quote size and skew coefficients.
- Add CSV input as a runtime option so deterministic synthetic tapes and recorded tapes share the same executable path.
- Add ETW/WPA profiling notes for validating thread migration, context switches and core residency during runs.
- Model uninformed (noise) order flow in the synthetic feed so the maker can be profitable in the zero-latency limit, sharpening the latency-vs-P&L study.
