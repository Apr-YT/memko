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

## 3.1 P1 改前基线（2026-12-06 18:28，设备内存宽裕）

P1「驱动读路径合并连续物理页」要求先有一份内存宽裕时的可比基线，本节就是那份。
§3 表里 10 / 64 MB 两档当时靶子被换出，不能用来对比；本节三档命中数全部等于期望页数，
表示靶子整段驻留，数字可用。

环境：设备 `134d2f8` / 内核 `6.12.69-android16-6-4k`；`rw-driver.ko` `9BF480C5…`
（2026-12-06 17:18 部署的那个）、`memko-agentd` 同批、PC 端 `memko-mcp.exe` 18:28:36 构建。
采集时 `MemFree` 654 MB、`MemAvailable` 5.28 GB、`SwapFree` 10.6 GB。

| tool | measures | n | ok | p50 | p95 | max | note |
|---|---|---:|---:|---:|---:|---:|---|
| `memko_kernel_status` | 驱动通道往返（每次带 KO 自检） | 100 | 100 | 1.1 ms | 1.7 ms | 1.9 ms |  |
| `memko_list_processes` | 进程枚举（读 `/proc`，不 attach） | 20 | 20 | 40.8 ms | 53.9 ms | 73.2 ms |  |
| `memko_search` | 精确搜索 1 MB | 10 | 10 | 1.6 ms | 2.2 ms | 2.2 ms | `hits=255/255` |
| `memko_search` | 精确搜索 10 MB | 10 | 10 | 9.5 ms | 10.2 ms | 10.2 ms | `hits=2559/2559` |
| `memko_search` | 精确搜索 64 MB | 10 | 10 | 31.0 ms | 41.3 ms | 41.3 ms | `hits=16383/16383` |

三档响应里 `pagemap_skipped_bytes` 都是 1,835,008（1.75 MB），`degraded=true`。这是靶子进程
里另外那部分映射的换出页，不落在靶子区间：靶子命中数等于期望值，说明要扫的段一页没漏。

读法：

- 64 MB 的 31.0 ms 是 P1 的对照数字。按 `BENCH` 旧的单页成本（walk 357ns + 物理 559ns）
  估算，16383 页里物理读约 9.2 ms、页表遍历约 5.8 ms，其余是扫描比较与结果处理。
  合并连续页只能压物理读那一段，**上限收益约 1.3–1.4×，不是 2×**。
- 1 MB 的 1.6 ms 已经接近 `memko_kernel_status` 的通道下限（1.1 ms），再快的空间在 wire 不在驱动。
- 10 MB 的 9.5 ms 与 64 MB 的 31.0 ms 呈线性，说明这一段没有截断、没有漏扫。

## 3.2 P1 合并连续物理页：实测负收益，已回退（2026-12-06 19:00–19:50）

改动两版，都在真机上跑了同一条 bench：

- **A 版**（`rw-driver` `5514EE15…`，65,128 B）：`read_process_memory` 把物理地址首尾相接的
  页攒成 ≤64 KB 段；`fast_read_paddr` 不再按页截断，整段交给 `fast_read_linear`；
  `fast_read_linear` 在非 HIGHMEM 页上跨页合并一次 memcpy / copy_to_user，逐页仍走
  `pfn_to_online_page` 守卫。
- **B 版**（`9BF480C5…`，64,584 B）：A 的问题确认后整段回退，逐页读，与 §3.1 基线同源。

| 版本 | 1 MB p50 | 10 MB p50 / hits / read_failed | 64 MB p50 / hits / read_failed |
|---|---:|---|---|
| §3.1 基线（18:28，靶子全驻留） | 1.6 ms | 9.5 ms / 2559 / 0 | 31.0 ms / 16383 / 0 |
| A 版（首次部署后） | 2.9 ms | 42.5 ms / **0** / 10,485,760 | 44.8 ms / 14,847 / 6,291,456 |
| B 版（回退后，同一次重启窗口内三跑） | 2.6–2.8 ms | 40.2–48.2 ms / **0** / 10,485,760 | 87.1 / 99.4 / 207.1 ms / 5,120–11,263 / 20–46 MB |

结论分两层，别混着读：

1. **A 版的跨页路线本身有问题**：一整段 64 KB 走一次 `copy_to_user`，段内任何一页短拷就让
   整段中止；上层再逐页补读，等于同一段读两遍。这是 64 MB 里 6–23 MB `read_failed` 的直接来源。
   所以 A 版不可取，已回退。
2. **回退后的 B 版同样没复现 §3.1 基线**（10 MB 三跑全部 `hits=0`、`read_failed=10,485,760`；
   64 MB 87–207 ms）。B 版二进制与 §3.1 逐字节相同（`9BF480C5…`），所以差异不来自代码：
   两次部署之间设备重启了三次，采 B 版时 `loadavg` 5.97、重启后后台任务仍在跑，
   靶子的 10 MB 段整体读不出来。**在这个窗口里做 A/B 对比不成立**，上表第二、三行只能
   用于说明"设备状态能把 10 MB 档从 9.5 ms 打到全失败"，不能用来算加速比。

因此 P1 的实测结论是：按现有架构（驱动直接往用户缓冲拷），合并连续页的收益上限本来就只有
1.3–1.4×（§3.1），而实现侧一碰到 `copy_to_user` 短拷就放大成整段失败，性价比不成立，代码已回到
`9BF480C5`。要再做这条路，前提是先拆分两件事：内核 bounce 里跨页 `memcpy`，最后一次性
`copy_to_user`；并且测前把设备静置到 10 MB 档 `hits=2559/2559`，否则数字没有意义。

> **2026-12-06 晚修正**：上面第 2 条的"设备状态把 10 MB 档打崩"判读不准确。真实原因是
> 基准靶子的 `mlock` 从来没成功过（Android `RLIMIT_MEMLOCK` 只有 64 KB），页被换出。
> 改靶子后同一台设备 10 MB 档稳定 `hits=2559/2559`。详见 §3.3.1，§3.2 的 A 版结论
> （跨页短拷放大）不受影响。

## 3.3 P2 复用 mm + P3 大页漏读：先把靶子修对，才谈得上比较（2026-12-06 20:00–22:10）

这一节的两个改动性质完全不同，必须分开算：

- **P2**（性能）：`read_process_memory` / `write_process_memory` 的循环复用外层已持有的
  `mm` 引用与 mmap 读锁，不再每页 `pid_task` + `get_task_mm` + `mmput`。
- **P3**（缺陷）：PMD 大页没有 PTE，`get_proc_phy_addr` 返回非 0 物理地址但 `*out_pte` 为
  NULL，而循环里 `is_pte_can_read(NULL) = 0` 直接 `break` —— 大页整段读不到。

### 3.3.1 先纠一个测具缺陷：靶子的 mlock 从来没成功过

`target.c` 一直挂着 `mlock(base, bytes)`，本意是钉住页不被 zram 换出。实测设备上
`ulimit -l` = **64 KB**（root 也一样，Android 的 `RLIMIT_MEMLOCK` 默认值），
6 MB 以上的 `mlock` 必然失败，而失败只往 stderr 打一行、bench 不读 stderr ——
于是 §3 和 §3.2 里那些 `hits=0` / `read_failed=10,485,760` 一直被当成"设备有压力"，
实际是**靶子页被换出**，量到的根本不是驱动速度。§3.2 第二行结论要按这一条修正：
它说明的是"靶子没锁住"，不是"设备状态把 10 MB 档打崩"。

改法（`tests/bench/target.c`）：

1. 先 `setrlimit(RLIMIT_MEMLOCK, RLIM_INFINITY)` 再 `mlock`，锁不上**直接退出**（返回 4），
   让 bench 报"靶子起不来"，而不是静默产出一堆不可比数字。
2. `madvise(MADV_NOHUGEPAGE)`：把靶子固定成 4 KB 页。大页走驱动另一条分支，
   混着测分不清时间花在页表遍历还是大页路径上。
3. 两个行为都做成 `TARGET_MLOCK` / `TARGET_NOHUGEPAGE` 宏，默认都是 1；要专门覆盖
   大页分支时把它设 0。

### 3.3.2 锁页之后才暴露：大页（THP）整段漏读

靶子锁页后 khugepaged 把匿名段收成 2 MB 大页，驱动立刻读不到：

| 版本 | 靶子 | 10 MB 档 | 64 MB 档 |
|---|---|---|---|
| P2（无 P3）`65443E0D…` | 锁页 | `hits=0`、`read_failed=10,485,760` | 69.5 ms、`hits=13311/16383`、漏 12 MB |
| P2（无 P3）`65443E0D…` | 不锁页 | 8.9 ms、`hits=2559/2559` | 76.8 ms、`hits=11775/16383` |
| P2+P3 `DF8FFF79…` | 锁页 | 7.5 ms、`hits=2559/2559` | 18.2 ms、`hits=16383/16383` |
| P2+P3 `DF8FFF79…` | 锁页 + `NOHUGEPAGE` | 3.2–7.5 ms、全满 | 21.7 / 31.1 ms、全满 |

P3 的改法就一行语义：`phy_addr != 0 && pte == NULL` 只可能是大页（真没映射时
`phy_addr == 0` 已经 break），按"可读/可写"放行；force 改权限路径照旧因为 `!pte` 放弃，
不会去写不存在的页表项。

**这不是 P2 引入的**：基线二进制 `9BF480C5…`（P1 之前就在用的那版）在同样的锁页靶子上
也只能读到 12,799 / 12,287 页（漏 14–16 MB），并且因为每页 break 后上层重试，耗时
40.9 / 45.9 ms。也就是说 §3.1 那个 31.0 ms 的基线，是"靶子恰好没被 THP 化"时的数字。

### 3.3.3 锁频绑核后的三方对照（64 MB，每轮 20 次取 p50）

设备侧临时把 8 个核的 `scaling_governor` 设为 `performance`（cpu7 实测 2.88 GHz），
并把 agentd 绑到 cpu7（`taskset -p 80`，agentd 只有 1 个线程）。测完 governor 已还原
`walt`、affinity 已回 `ff`（重新部署时 agentd 重启即可）。

| 版本 | KO | 64 MB p50（两轮） | 命中 |
|---|---|---:|---|
| 基线 | `9BF480C5…` | 40.9 / 45.9 ms | 12,799 / 12,287（漏 14–16 MB） |
| 只 P3 | `02BFBF23…` | 8.9 / 8.7 ms | 16,383 / 16,383 |
| P2+P3 | `DF8FFF79…` | 8.5 / 8.5 ms | 16,383 / 16,383 |

读法：

- **P3 是 40.9 → 8.9 ms 的全部来源**，但那 4.6× 不是"变快"，是把"每页 break + 上层整段
  重试"的假慢去掉了。漏读本身就是缺陷，速度是附带结果。
- **P2 的净收益 = 8.9 → 8.5 ms（约 0.4 ms / 16,383 页，24 ns/页）**，与"省掉 16,383 次
  `pid_task` + 两次原子操作 + `mmput`"的估算量级一致，但仍在噪声内（两轮只差 0.2 ms）。
  它值得留，是因为语义等价、风险为零：外层本来就持有 `mm` 引用和 mmap 读锁，
  每页重新取引用纯属白付。
- 默认 governor 下（不锁频、agentd 不绑核）两版各自 3 轮 64 MB p50 是
  基线 35.0 / 15.6 / 31.9、P2+P3 28.2 / 33.4 / 23.8 —— **完全重叠**。设备当前
  `loadavg` 5–6、`MemFree` 200–800 MB 之间漂，墙钟噪声比 P2 的收益大一个量级，
  不锁频就别指望量出 P2。

### 3.3.4 当前版本的完整一跑（默认 governor）

`DF8FFF79…`，靶子锁页 + 4 KB 页，`loadavg` 5.9：

| 档 | p50 | p95 | 命中 |
|---|---:|---:|---|
| 1 MB | 3.1 ms | 3.6 ms | 255/255 |
| 10 MB | 7.7 ms | 8.6 ms | 2559/2559 |
| 64 MB | 30.0 ms | 36.7 ms | 16383/16383 |

与 §3.1 相比：1 MB 从 1.6 → 3.1 ms（通道下限附近，受设备负载影响最大）、10 MB 9.5 → 7.7 ms、
64 MB 31.0 → 30.0 ms。三档命中数都满，说明这一版没有漏扫。

## 4. 已知缺口（没测，不假装测过）

| 指标 | 为什么没测 |
|---|---|
| 精确搜索 100 MB 耗时 | 靶子能启动，但设备上凑不出 100 MB 连续且全驻留的空间；64 MB 已是当前可测上限（见 §3.1） |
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
