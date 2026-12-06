# BENCH.md — 端到端延迟基准

## 1. 测什么

AI 客户端调一个 MCP 工具，从发出到收到响应要多久。链路：

```
MCP client -> memko-mcp -> adb forward -> agentd -> KO -> 回程
```

测的是**整条链**，不是设备侧单函数耗时（那由 `tests/integration/lat_probe.py` 覆盖）。
选端到端的理由：AI 感知的就是这个数，中间任何一段变慢都会被算进去。

## 2. 怎么跑

```bat
scripts\benchmark.bat
```

前置：设备在线、agentd 在跑、`adb forward tcp:34127` 已建立（`deploy.ps1` 会建）。

```powershell
python tests\bench\bench_mcp.py                    # 默认迭代次数
python tests\bench\bench_mcp.py --iters 50         # 改迭代次数
python tests\bench\bench_mcp.py --search-mb 1,10   # 改搜索靶子大小（MB）
python tests\bench\bench_mcp.py --no-search        # 只跑免 attach 的两组
```

搜索基准的靶子由 `tests/bench/target.c` 提供：bench 自己用 NDK 编译、推送到
`/data/local/tmp/ggmcp/target`、按 pid attach、测完 `kill -9`，不留残留进程。
NDK 缺失时只跳过搜索并明确打印原因，不静默略过。

脚本输出英文表头：它会被 cmd（GBK）和 pwsh（UTF-8）两种终端调用，中文表头在
其中一边必然乱码。中文说明在本文。

## 3. 基线（2026-12-05；搜索部分 2026-12-06 补）

环境：

- 设备 `134d2f8`，Redmi myron，内核 `6.12.69-android16-6-4k`
- `rw-driver.ko` `9FF11DA8…`、`brk-driver.ko` `7EC6203F…`、`memko-agentd`（2026-12-06 构建）

| tool | measures | n | ok | p50 | p95 | max | note |
|---|---|---:|---:|---:|---:|---:|---|
| `memko_kernel_status` | 驱动通道往返（每次带 KO 自检） | 100 | 100 | 0.8 ms | 1.2 ms | 1.7 ms |  |
| `memko_list_processes` | 进程枚举（读 `/proc`，不 attach） | 20 | 20 | 36.0 ms | 50.7 ms | 53.3 ms |  |
| `memko_search` | 精确搜索 1 MB | 10 | 10 | 1.7 ms | 2.2 ms | 2.2 ms | `hits=255/255` |
| `memko_search` | 精确搜索 10 MB | 10 | 10 | 24.5 ms | 49.9 ms | 49.9 ms | `hits=1024/2559` 页被换出 |
| `memko_search` | 精确搜索 64 MB | 10 | 10 | 42.1 ms | 64.6 ms | 64.6 ms | `hits=14847/16383` 页被换出 |

读法：

- `memko_kernel_status` 的 0.8 ms 是**驱动通道的下限**——只做一次 ioctl 往返加自检，
  不含任何搜索。AI 每轮对话的固定开销以此为底。
- `memko_list_processes` 的 36 ms 主要花在遍历 `/proc` 与读每个进程的 `cmdline`，
  与本机进程数正相关。设备上有 400+ 进程时属正常范围。
- 搜索 1 MB 的 1.7 ms 是**可信基线**：命中数 255/255，靶子全部驻留。
- 10/64 MB 两档**不能用于对比**：设备 `MemFree` 长期只有 200 MB 上下、zram 已用
  1.8 GB，靶子会被 OOM 杀掉或整段读失败。同一档位实测出现过 2559/2559、
  1024/2559、0/2559 三种命中数，耗时在 4.2 / 25.8 / 46.9 ms 之间跳。
  响应里 `pagemap_skipped_bytes`（页不在）和 `read_failed_bytes`（读不动）两个字段
  用来判断这份结果是否可信，任一 > 0 都会让 `degraded=true`。
  要拿可比的搜索耗时，得先让设备腾出内存。

## 4. 已知缺口（没测，不假装测过）

| 指标 | 为什么没测 |
|---|---|
| 精确搜索 10 / 100 MB 耗时 | 靶子已能稳定启动，但设备内存不足以让 10 MB 以上靶子全驻留，命中数不足即不可比 |
| `get_results` 10000 条的耗时 | 需要先攒出 10000 条结果；同样受内存限制 |
| 冻结 256 槽满载时一轮重写耗时 | 需要先冻满 256 条 |
| `pointer_chain` 单次耗时 | 需要稳定的指针链靶子 |

搜索靶子这一块已经补上（`tests/bench/target.c` + bench 的 attach/kill 生命周期），
剩下的缺口共同点是"要设备空出内存才能测准"。补之前先确认 `MemFree` 有几百 MB 余量。

**顺带发现的一个真问题（已修）**：`search.c` 对 `pagemap` 判为 absent 的页直接跳过，
且不计入 `degraded`。内存紧张时页被 zram 换出，结果是**静默漏读**——调用方看到
`count` 偏小、`degraded=false`，会误以为搜全了。现已改为：跳过字节数进
`gg_results_t.pagemap_skipped_bytes`，`degraded` 条件带上它，响应新增同名数字字段。
字段带 `pagemap_` 前缀，与 fuzzy 已有的 `skipped_bytes`（位图上限导致没纳入扫描）区分。

## 5. 回归警戒

暂不设阈值。先积累几轮基线，确认同设备同 `.ko` 下的波动范围——当前重复跑
`memko_kernel_status`，p50 在 0.7–1.2 ms 之间浮动，属噪声。有了稳定基线再定警戒线，
否则阈值本身会成为假警报来源。
