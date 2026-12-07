# C++20 实时订单簿采集与回放

[English](README.en.md)

采集 Binance USDⓈ-M BTCUSDT 永续合约的公开 L2 行情。C++20 协程并发接收 WebSocket 增量和拉取 HTTPS 深度快照，按序号重建订单簿；采集与离线回放复用同一套状态机。

```mermaid
flowchart LR
    W["WebSocket 深度增量"] --> D["缓冲、序号校验"]
    H["HTTPS 深度快照"] --> D
    D --> S["L2 订单簿状态机"]
    S --> B["买卖档位与可信状态"]
    D --> L["JSONL：快照、增量、重置"]
    L --> R["离线回放"]
    R --> S
```

## 实现

- **异步 I/O。** Boost.Asio 在同一事件循环上调度 WebSocket 读取和 HTTPS 快照协程。快照请求未完成时先缓存增量；建连、读取和重试使用异步定时器。盘口更新串行执行。
- **订单簿重建。** 价格和数量用定点整数表示。每次同步先取最多 1,000 档的快照，再用快照的 `lastUpdateId` 接上缓存增量。同步后校验 `pu` 与上一条更新的 `u`，数量为零则删除对应档位。遇到序号缺口、缓存溢出或盘口超出快照已知覆盖范围，撤销可信状态并重建。
- **可复现回放。** 读取 JSONL 重放快照、增量与重置。使用 `--drop-u` 可主动省略一条更新，检查后续序号缺口是否会撤销可信状态。

## 测试与性能

### 本地处理延迟（早期构建）

Mac mini M4，Release 构建，回放实采行情，共 **4,416 次增量更新**。分别测量 JSON 解析加盘口更新，以及只更新已解析的增量。

| 单条增量处理路径 | P50 | P95 | P99 |
| --- | ---: | ---: | ---: |
| JSON 解析 + 订单簿更新 | 112.08 µs | 247.04 µs | 266.63 µs |
| 已解析增量 → 订单簿更新 | 37.04 µs | 81.96 µs | 90.79 µs |

计时范围是本地处理，不含网络传输、排队或磁盘 I/O。

### 故障注入与回放一致性（早期构建）

| 验证项 | 结果 |
| --- | --- |
| 注入序号断档 | 5/5 次恢复；中位数 1.017 秒 |
| 注入连接中断 | 5/5 次恢复；中位数 1.017 秒 |
| 真实行情回放 | 4/4 段成功重建，同段两次回放输出逐条一致 |
| 自动化测试 | CTest 6/6 通过 |

两类故障注入在本地回环环境中执行，计时均包含 1 秒重连等待。上面两组结果来自早期构建；下方 48 小时实采使用带重连诊断的版本。

### Mac mini M4 实盘行情耐久测试（重连诊断版）

窗口：2026-12-04 18:08:38 至 2026-12-06 18:08:38（北京时间），同一个采集进程连续运行 **48 小时，0 次重启**。

| 恢复指标（首 48 小时） | 结果 |
| --- | ---: |
| 采集进程运行 / 重启 | 48 小时 / 0 次 |
| 完成恢复 | 941 次 |
| 快照覆盖不足，主动重建 | 936 次 |
| WebSocket 读取超时触发 | 5 次 |
| 恢复耗时中位数 / P95 / 最长 | 2.30 / 5.51 / 136.88 秒 |

恢复耗时从盘口失去可信状态到重新可用；期间暂停输出可信盘口。最长一次由快照覆盖不足触发，期间出现九次 WebSocket 建连超时。**54 次**含失败重试的恢复占全部恢复耗时的 **45.6%**。轮转恢复日志的重叠记录去重后与截止前后的累计计数一致；截止时无尚未完成的恢复。

截止前最近一次快照为 12 月 6 日 **18:00:03.854**：收到 **670,323** 条深度增量，其中 **666,265** 条走常规应用路径；应用记录不含另计的快照衔接。到该快照时，盘口可信时间比例为 **97.67%**。这些累计量取自快照，不外推到精确截点。

## 构建与回放

依赖：C++20 编译器、CMake 3.20+、nlohmann/json、Boost.Asio/Beast、OpenSSL；测试需 Python 3 和 OpenSSL 命令行工具；用 CMake 选中的 Python 环境执行 `python3 -m pip install -r requirements-test.txt` 安装本地 WebSocket 测试依赖。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/l2 replay examples/synthetic-depth.jsonl --dump
./build/l2 replay examples/synthetic-depth.jsonl --drop-u 102 --dump
```

合成样例已用 Mac 上部署的回放程序验证：快照成功接上缓存更新，正常回放得到预期买卖档；丢掉更新 102 后，盘口被标记为不可信。

公开源码在 Mac mini 上从零构建 Release，CTest 六项全部通过：回放、断线重连、读取超时、HTTP 拒绝访问、独立整数参考对照，以及合成数据的采集与回放一致性。

## 复现合成延迟基准

Mac mini M4、Apple Clang 21.0.0、Release 构建。合成快照每侧 1,000 档，每条增量更新两档。每种路径预热 5 轮、正式测量 64 轮，分别计入 282,560 次常规增量应用。计时不含网络、磁盘、结果校验和输出。这里的合成消息比上方历史行情消息小，两组数字不能直接用来计算提速倍数。

| 常规增量应用 | P50 | P95 | P99 |
| --- | ---: | ---: | ---: |
| JSON 解析与盘口更新 | 1.209 µs | 1.334 µs | 1.375 µs |
| 从预解析 JSON 更新盘口 | 0.292 µs | 0.334 µs | 0.334 µs |

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DDEPTH_BENCHMARK=ON
cmake --build build --parallel
python3 bench/make_sample.py > build/benchmark.jsonl
./build/l2 replay build/benchmark.jsonl > build/benchmark-observed.jsonl
./build/l2-bench build/benchmark.jsonl build/benchmark-observed.jsonl build/latency.csv
python3 bench/summarize.py build/latency.csv
```
