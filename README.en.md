# C++20 Live Order Book Capture and Replay

[简体中文](README.md)

A public L2 order book recorder for the Binance USDⓈ-M BTCUSDT perpetual. C++20 coroutines receive WebSocket deltas while fetching an HTTPS depth snapshot. Live capture and offline replay use the same sequence-aware state machine.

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

## Implementation

- **Asynchronous I/O.** Boost.Asio schedules concurrent WebSocket and HTTPS coroutines on a single event loop. Deltas are buffered while the snapshot is in flight. Connection, read, and retry waits use asynchronous timers; book updates are serialized.
- **Book reconstruction.** Prices and quantities use fixed-point integers. Each sync takes a snapshot with up to 1,000 levels per side and bridges buffered deltas against the snapshot’s `lastUpdateId`. Once synchronized, it checks each `pu` against the previous `u`; a zero quantity removes the corresponding price level. Sequence gaps, buffer overflow, or exhausted snapshot coverage invalidate the book and trigger a rebuild.
- **Reproducible replay.** Replay snapshots, deltas, and resets from JSONL. Use `--drop-u` to omit a chosen update and test whether the resulting sequence gap invalidates the book.

## Testing and performance

### Local processing latency (earlier build)

Mac mini M4, Release build, replaying **4,416 recorded depth updates**. The two measurements time JSON parsing plus the book update, and the book update alone with a pre-parsed delta.

| Per-update processing path | P50 | P95 | P99 |
| --- | ---: | ---: | ---: |
| JSON parse + book update | 112.08 µs | 247.04 µs | 266.63 µs |
| Pre-parsed delta → book update | 37.04 µs | 81.96 µs | 90.79 µs |

These timings cover local processing and exclude network transit, queuing, and disk I/O.

### Fault injection and deterministic replay (earlier build)

| Check | Result |
| --- | --- |
| Injected sequence gaps | 5/5 recovered; median 1.017 s |
| Injected connection drops | 5/5 recovered; median 1.017 s |
| Replay of live recordings | 4/4 segments rebuilt successfully; two replays of each segment matched line for line |
| Automated tests | CTest: 6/6 passed |

Both fault scenarios used a local loopback and included a one-second reconnect wait. The results above come from an earlier build; the 48-hour live test below used the build with reconnect diagnostics.

### Mac mini M4 live market-data soak test (reconnect diagnostics build)

The same capture worker ran for **48 hours with zero restarts** from Dec 4, 2026 at 18:08:38 to Dec 6 at 18:08:38 (UTC+8).

| Recovery metric, first 48 hours | Result |
| --- | ---: |
| Worker runtime / restarts | 48 h / 0 |
| Completed recoveries | 941 |
| Proactive rebuilds triggered by exhausted snapshot coverage | 936 |
| Triggered by a WebSocket read timeout | 5 |
| Median / P95 / max recovery | 2.30 / 5.51 / 136.88 s |

Recovery runs from book invalidation to a usable book; trusted levels are withheld while the book is invalid. Exhausted snapshot coverage triggered the longest recovery, followed by nine WebSocket connection timeouts during retries. **54** recoveries included a failed retry and accounted for **45.6%** of total logged recovery time. Deduplicated rotated logs reconciled with the worker counters on both sides of the cutoff; no recovery was still open at the cutoff.

The last pre-cutoff snapshot, Dec 6 at **18:00:03.854** (UTC+8), recorded **670,323** depth deltas, **666,265** on the regular apply path (excluding separately counted snapshot bridges), and **97.67%** of elapsed time with a valid book. These figures are as of the snapshot.

## Build and replay

Requirements: a C++20 compiler, CMake 3.20+, nlohmann/json, Boost.Asio/Beast, and OpenSSL. Tests require Python 3 and the OpenSSL CLI. Install the local WebSocket fixture dependency with `python3 -m pip install -r requirements-test.txt` in the Python environment selected by CMake.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/l2 replay examples/synthetic-depth.jsonl --dump
./build/l2 replay examples/synthetic-depth.jsonl --drop-u 102 --dump
```

The synthetic example was verified with the deployed Mac replay binary: the snapshot bridged buffered updates, normal replay produced the expected levels, and dropping update 102 invalidated the book.

The public-source Mac mini Release build passed all six CTest checks: replay, injected disconnect recovery, read timeout, HTTP access rejection, an independent integer reference, and synthetic capture/replay parity.

## Reproduce the synthetic latency benchmark

Mac mini M4, Apple Clang 21.0.0, Release build, 1,000 synthetic levels per side and two level updates per message. Each lane used 5 warm-up and 64 measured replays: 282,560 steady-state diff applications per lane. Timing excludes network, disk, view validation and output. The synthetic messages are smaller than the historical exchange messages above; these figures do not measure a speedup over that recording.

| Steady-state path | P50 | P95 | P99 |
| --- | ---: | ---: | ---: |
| JSON parse and book update | 1.209 µs | 1.334 µs | 1.375 µs |
| Book update from pre-parsed JSON | 0.292 µs | 0.334 µs | 0.334 µs |

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDEPTH_BENCHMARK=ON
cmake --build build --parallel
python3 bench/make_sample.py > build/benchmark.jsonl
./build/l2 replay build/benchmark.jsonl > build/benchmark-observed.jsonl
./build/l2-bench build/benchmark.jsonl build/benchmark-observed.jsonl build/latency.csv
python3 bench/summarize.py build/latency.csv
```
