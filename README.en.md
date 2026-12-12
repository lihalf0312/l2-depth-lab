# C++20 Live Order Book Capture and Replay

[简体中文](README.md)

This C++20 project records public L2 market data for the Binance USDⓈ-M BTCUSDT perpetual. It tracks quantities at each bid and ask price and checks whether the update history still supports the quotes it publishes.

The recorder writes snapshots, depth updates and resets to a JSONL file. Offline replay feeds those records through the same [order book state machine](src/book.cpp). You can reproduce the book or skip an update to see exactly when the quotes become unreliable.

## Try an offline replay

You need a C++20 compiler, CMake 3.20 or later and the nlohmann/json headers. Run these commands from the repository root. This build disables capture and tests, so you can use the [synthetic recording](examples/synthetic-depth.jsonl) without an exchange connection.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDEPTH_CAPTURE=OFF -DBUILD_TESTING=OFF
cmake --build build --parallel
./build/l2 replay examples/synthetic-depth.jsonl --dump
./build/l2 replay examples/synthetic-depth.jsonl --drop-u 102 --dump
```

The two runs differ by one update. Compare the last few lines of output.

| Event | Normal replay | Replay without update 102 |
| --- | --- | --- |
| Snapshot with `lastUpdateId = 100` | A buffered update spanning 99–101 brings the book into sync | Same result |
| Update 102 | Quantity at bid 100 drops to zero. Removing that level makes 99 the best bid | The replay skips the message |
| Update 103 | Quantity at ask 101 changes to 4. The book remains `trusted` | The message expects 102 but the book is at 101. The result is `gap` and `trusted` becomes `false` |
| Final `--dump` | Best bid 99 × 2, best ask 101 × 4 | `levels` is `null` |

Update 103 only touches the ask side. Without the sequence check, the missing bid deletion would leave an obsolete best bid on screen.

## How the book stays in sync

```mermaid
flowchart LR
    W["WebSocket depth deltas"] --> D["Buffer and validate sequence"]
    H["HTTPS depth snapshot"] --> D
    D --> S["L2 order book state machine"]
    S --> B["Bid/ask levels and validity"]
    D --> L["JSONL: snapshots, deltas, resets"]
    L --> R["Offline replay"]
    R --> S
```

1. **Collect updates while the snapshot loads.** Boost.Asio runs the WebSocket reader and HTTPS request on one event loop. Coroutines buffer incoming updates while waiting for the snapshot. All changes to the book run serially.
2. **Join the two sources.** Each snapshot covers up to 1,000 levels per side. The book finds a buffered update spanning the snapshot’s `lastUpdateId`. From then on, each message’s `pu` must match the previous `u`. Prices and quantities use fixed-point integers.
3. **Rebuild when the history becomes incomplete.** A sequence gap, buffer overflow or move beyond the known depth of the snapshot invalidates the book. The recorder requests a new snapshot and withholds quotes until it can establish continuity again.

## Build the recorder and run tests

The full build also needs Boost.Asio/Beast and OpenSSL. Tests require Python 3 and the OpenSSL CLI. Install the [test dependency](requirements-test.txt) in the Python environment CMake uses. A separate build directory keeps the offline settings from carrying over.

```bash
python3 -m pip install -r requirements-test.txt
cmake -S . -B build-full -DCMAKE_BUILD_TYPE=Release
cmake --build build-full --parallel
ctest --test-dir build-full --output-on-failure
```

A clean Release build on the Mac mini passed six CTest checks covering replay, disconnect recovery, read timeouts, HTTP access rejection, comparison with an independent integer implementation and parity between synthetic capture and replay.

With network access to the market data feed, you can use the [recorder](src/capture.cpp) to collect 30 seconds of data and replay the resulting file. Choose a new filename for each run. The recorder refuses to overwrite an existing journal.

```bash
./build-full/l2-capture build-full/btcusdt.jsonl --seconds 30
./build-full/l2 replay build-full/btcusdt.jsonl --dump
```

## How often was the book usable over seven days?

A single capture worker on a Mac mini M4 ran for **7 days (168 hours) with zero restarts**, from Dec 4, 2026 at 18:08:38 to Dec 11 at 18:08:38 (UTC+8). Capture continued after the checkpoint. The worker completed **1,880 recoveries**, including 1,845 proactive rebuilds after it exhausted snapshot coverage. During each rebuild the process kept running but withheld quotes.

| Last saved snapshot before cutoff (UTC+8) | Depth updates received | Trusted book time |
| --- | ---: | ---: |
| Dec 6, 18:00:03.854 (48 h checkpoint) | 670,323 | 97.67% |
| Dec 7, 18:00:04.189 (72 h checkpoint) | 1,005,843 | 97.71% |
| Dec 11, 18:00:04.125 (7-day checkpoint) | 2,368,042 | 98.62% |

The last saved snapshot before the seven-day cutoff shows a trusted book for **98.62%** of elapsed time. The table reports the actual observation times without extrapolating to the cutoffs.

### Recovery causes and duration

A recovery starts when the book becomes invalid and ends when it can publish quotes again. The seven-day totals reconcile the worker counters with logs on both sides of the cutoff. No recovery was in progress at the cutoff. The second table covers windows with complete timing data.

| Recovery metric | First 72 h | Next 96 h | Full 7 days |
| --- | ---: | ---: | ---: |
| Completed recoveries | 1,178 | 702 | 1,880 |
| Proactive rebuilds after snapshot coverage was exhausted | 1,162 | 683 | 1,845 |
| Triggered by a WebSocket read timeout | 16 | 14 | 30 |
| End of connection (EOF) | 0 | 4 | 4 |
| Sequence gap | 0 | 1 | 1 |
| Longest recovery | 162.52 s | 82.01 s | 162.52 s |

| Recovery distribution by window | Median | P95 | Intervals with failed retries | Share of recovery time in those intervals |
| --- | ---: | ---: | ---: | ---: |
| First 48 h | 2.30 s | 5.51 s | 54 / 941 | 45.6% |
| Day 3 | 2.29 s | 42.80 s | 26 / 237 | 71.5% |
| Day 7 | 2.39 s | 6.69 s | 1 / 152 | 1.6% |

Only 101 recoveries involved failed retries. They made up 5.4% of the count but accounted for about 45% of total recovery time, counting each affected interval in full. The longest took 162.52 seconds. A WebSocket read timeout was followed by two DNS failures, one peer reset and eight connection timeouts before the book recovered.

## Local latency and fault tests

### Local processing latency (earlier build)

The benchmark replayed **4,416 recorded depth updates** on a Mac mini M4 using a Release build. The first measurement includes JSON parsing. The second starts with an already parsed update.

| Per-update processing path | P50 | P95 | P99 |
| --- | ---: | ---: | ---: |
| JSON parse + book update | 112.08 µs | 247.04 µs | 266.63 µs |
| Pre-parsed delta → book update | 37.04 µs | 81.96 µs | 90.79 µs |

These timings cover local processing and exclude network transit, queuing, and disk I/O.

### Fault injection and deterministic replay (earlier build)

| Check | Result |
| --- | --- |
| Injected sequence gaps | 5/5 recovered, median 1.017 s |
| Injected connection drops | 5/5 recovered, median 1.017 s |
| Replay of live recordings | 4/4 segments rebuilt successfully. Two replays of each segment matched line for line |
| Automated tests | CTest 6/6 passed |

Both fault tests ran on a local loopback and included a one-second reconnect wait. The latency and fault tests used an earlier build. The seven-day run used the version with reconnect diagnostics.

## Reproduce the synthetic latency benchmark

Mac mini M4, Apple Clang 21.0.0, Release build, 1,000 synthetic levels per side and two level updates per message. Each lane used 5 warm-up and 64 measured replays for a total of 282,560 steady-state diff applications per lane. Timing excludes network, disk, view validation and output. The synthetic messages are smaller than the historical exchange messages above. These figures do not measure a speedup over that recording.

| Steady-state path | P50 | P95 | P99 |
| --- | ---: | ---: | ---: |
| JSON parse and book update | 1.209 µs | 1.334 µs | 1.375 µs |
| Book update from pre-parsed JSON | 0.292 µs | 0.334 µs | 0.334 µs |

```bash
cmake -S . -B build-bench -DCMAKE_BUILD_TYPE=Release -DDEPTH_BENCHMARK=ON
cmake --build build-bench --parallel
python3 bench/make_sample.py > build-bench/benchmark.jsonl
./build-bench/l2 replay build-bench/benchmark.jsonl > build-bench/benchmark-observed.jsonl
./build-bench/l2-bench build-bench/benchmark.jsonl build-bench/benchmark-observed.jsonl build-bench/latency.csv
python3 bench/summarize.py build-bench/latency.csv
```
