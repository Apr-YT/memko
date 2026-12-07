# BACKLOG.md — 未闭环待办

> 只留现在仍然成立的条目。已完成批次的历史与实测数据在
> [../archive/DELIVERY_LOG_2026H2.md](../archive/DELIVERY_LOG_2026H2.md)。
> 优先级：P0 收益明确且改动小；P1 收益明确但成本中等；P2 需要架构级权衡。

## 已闭环 · KO 源码主线切到 ko/（2026-12-07）

此前源码的权威副本在 `build/rwProcMem33/`（上游克隆，不入库），`ko/` 只是备份；
`build_ko.sh` 一手读 build、一手从 ko/ 拷 Makefile，两边容易分叉，`sync_ko_src.py`
还能把 build 的改动反向覆盖到 ko/。

2026-12-07 起 `ko/rw-driver` / `ko/brk-driver` 是唯一事实源：`dir` 直接指向它们，
构建落在 `build/ko_work/`（避免 `make clean` / `sed -i` 污染入库目录）；
`sync_ko_src.py` 废弃，`check_ko_src_sync.py` 保留为「抓改错地方」；
`ko/brk-driver/Makefile` 补上了原来只在生成版里有的两个 `-Wno-*`。

**遗留**：设备 `134d2f8` 在验证时断开，设备上跑的 KO 版本未确认。入库产物 64,728 B
（`src_commit fcebefc` 合并后源码变过），12-06 的记录是 58,936 B。重新部署 KO 前先
确认设备版本——那条路有自举环风险。

## 已闭环 · 大页（THP）整段漏读（2026-12-06）

PMD 大页没有 PTE，`get_proc_phy_addr` 算出了物理地址，但 `*out_pte` 留 NULL，读循环里
`is_pte_can_read(NULL) = 0` 直接 `break` —— 目标进程里被 THP 化的匿名段（游戏堆、`mlock`
过的缓冲）**整段读不到**，表现为命中数少、`read_failed` 大。改法：`phy_addr != 0 &&
pte == NULL` 只可能是大页（真没映射时上面已经 break），按可读/可写放行；force 改权限
照旧因为 `!pte` 放弃。实测 64 MB 档从 12,799/16,383 恢复到 16,383/16,383，p50
40.9 → 8.9 ms。发现过程与全套对照见 [BENCH.md](BENCH.md) §3.3。

同一轮还修了基准靶子：`ulimit -l` 只有 64 KB，`mlock` 一直失败，页被换出，
之前所有"10 MB 档 hits=0"都是这个原因（§3.3.1）。

## 已闭环 · 读/写循环复用外层 mm 引用（2026-12-06）

`read_process_memory` / `write_process_memory` 外层早已 `get_task_mm` + `down_read_mmap_lock`
持有 `mm`，循环里却每页再 `pid_task` + `get_task_mm` + `mmput` 一遍。新增
`get_proc_phy_addr_mm(mm, ...)` 只做页表遍历，原 `get_proc_phy_addr(pid, ...)` 退化为薄包装
（单次查询处仍用它）。64 MB = 16,383 页，每页省两次原子操作 + 一次 `mmput` 的
`exit_mmap` 判定。净收益实测约 0.4 ms / 64 MB（8.9 → 8.5 ms，锁频绑核下），
**在默认 governor 的噪声内测不出**，留着是因为语义等价、零风险。数据见
[BENCH.md](BENCH.md) §3.3.3。

## 已试 · 顺序读缓存 pmd 项（2026-12-06，无可测收益，已回退）

读循环按页顺序推进，同一个 2 MB 区间共用一个 pmd 项，理论上可以省掉每页重走
pgd→pmd 四级。真机锁频绑核下与 HEAD 最好成绩 8.1 : 8.2 ms，完全重叠，代码已回退。
原因是顺序访问时这四级本来就一直热在缓存里，省不出时间。驱动侧"每页固定开销"
这条线到此为止，再压只能减少搬运的数据量（搜索策略）。数据见
[BENCH.md](BENCH.md) §3.4。

## 已闭环 · 模糊 refine 只读还有候选的页（2026-12-06）

模糊 refine 原来每轮把快照区（上限 256 MB）整段重读，哪怕那一页的候选早被清光。现改为
按页先看候选位图，没有候选的页不发读。配套加了"快照是否新鲜"的页标记：被跳过的页
undo 之后可能重新有候选，这时拿旧快照比较会误删，所以那一轮只刷新、不比较。
真机 64 MB 靶子：候选每页都有时 51–54 ms，只剩 64 页时约 1 ms，只剩 1024 页时 3 ms；
undo 后一轮的候选数与撤销前完全相等。收益从第二轮 refine 起才有，大小取决于候选
收敛得有多集中。数据与边界见 [BENCH.md](BENCH.md) §3.5。

## 已试 · 大 region 拆给多个 worker（2026-12-06，无可测收益，已回退）

原来按 region 个数分片，一个 64 MB 的 region 只有一个线程扫。试过把它拆成每线程一段
（段长 256 KB 的整数倍，跨切点的匹配由左段多读几个字节来接，左右各报一半、不漏不重）。
单测全部通过后上真机做交错对照（新 → 旧 → 新，每轮 20–40 次，p50）：

| 版本 | 64 MB 精确搜索 p50 | 命中 |
|---|---:|---|
| 拆分版（第一轮 20 次） | 18.7 ms | 16,383 / 16,383 |
| 拆分版（第二轮 40 次） | 22.4 ms | 16,383 / 16,383 |
| 拆分版（第三轮 40 次） | 22.8 ms | 16,383 / 16,383 |
| 不拆（夹在中间，40 次） | 20.1 ms | 16,383 / 16,383 |

不拆的那次落在拆分版自己的波动范围里，**测不出收益**。同一个二进制前后能差 4 ms，
说明默认 governor 下的抖动比这项改动的效果大。没有定位时间到底花在哪（可能是 8 个核里
小核拖后腿、内存带宽、或搜索前的串行部分），**这些只是猜测，没有量过**。代码已回退，
数据见 [BENCH.md](BENCH.md) §3.6。

如果以后要再试，先量清楚时间构成，再决定是"只拆给大核"还是放弃。

## 已修 · AoB 长特征把读缓冲写出界（2026-12-06，做上面那项时顺带发现）

搜索线程的读缓冲固定比一块多 256 字节，留给块尾做跨块匹配。特征最长 512 字节，块尾最多要
留 511 字节，所以**特征超过 257 字节就会堆损坏**。现改为按上限 `GG_AOB_PAT_MAX` 预留，
单测 `test_aob.c` 新增 512 字节特征用例（原缓冲上这一用例直接崩，退出码 `0xC0000374`）。
实际影响很小：常见的特征都在几十字节以内。

## 已闭环 · 驱动句柄泄漏（2026-12-06 发现，同日定位并修复）

现象：itest 第 17 组要求句柄表能开到 63–64 个，一次复测里变成"首个句柄 = 4、只能再开 61 个"，
重载驱动后恢复。后来缩到确定性复现：重载驱动后首个句柄 = 1，**每跑一次
`tests/bench/bench_mcp.py`（attach → 搜索 → detach → 杀靶子）就多占一格**，跑 5 次稳定在 2，
不再增长。

定位（给 `MC_OPEN_PROCESS`/`MC_CLOSE_PROCESS` 加临时日志，看开合序列）：两个独立原因。

1. **多线程首次读会重复开句柄**。`rwproc_handle` 是"懒开"的，搜索有 4–8 个 worker 线程各自
   调 `driver_read`，首次读同时走到"还没开 → 开一个"，一次 10 MB 搜索的日志是同 pid 连开三个：
   ```
   open pid=6974 h=2      open pid=6974 h=3      open pid=6974 h=4
   ```
   只有 `h=4` 被记住，`h=2` `h=3` 永久占住驱动侧 64 格里的两格。还伴随一次撕裂读
   （`close-old oldpid=… h=0 rc=-1`：条件里读到非零、取值时已被别的线程清零）。
2. **detach 不还句柄**。`h_detach` 和 `h_attach` 各自手写了一套清理，没走 `session_drop`，
   所以会话结束时那个句柄没人关；只能等下一次换 pid 或 agentd 退出才还，而换 pid 时
   "关旧"是在目标已经被杀之后才发生的。这一条是"每次基准少一格"的直接原因。

改法（`agentd/driver.c` / `driver.h` / `cmd_proc.c`）：

- 新增 `rwproc_open_mtx` 保护 `rwproc_handle`/`rwproc_pid`，把"换 pid 关旧 + 懒开"整体做成
  原子操作（`rwproc_get_handle`），读/写路径都从它拿句柄，不再直接读字段。
- `h_attach` / `h_detach` 改走 `session_drop`，句柄在会话结束、目标还活着的时候归还。
- 自检（`memko_kernel_status` 每次都跑）改用**临时句柄**，不再复用会话句柄 —— 它原来会把
  搜索正在用的句柄关掉再开一个，中间的读请求随机失败、命中数悄悄变少。

验证（真机 `134d2f8`，重载驱动后）：基线 itest `handle = 1`；跑 2 次 10 MB 基准 + 1 次
64 MB 基准（20 次迭代）后再测，仍是 `handle = 1`、itest ALL PASS；64 MB 命中
16,383 / 16,383、p50 19.4 ms（与修复前 19.5 ms 同量级，说明没引入回归）；隐蔽性 30 项全过。

残留：修复前已经漏在表里的格子不会自己回来，要靠重载驱动清掉。往后如果又出现
"首个句柄 > 1"，先怀疑有新路径绕过 `session_drop` 开句柄。

## P2 · 内核侧做比较，只回命中地址（2026-12-07 评估：不做）

原条目写的是"没有读透代码、没有估算收益，列在这里只是为了下次不用重新想"。现已读完
`agentd/search.c` 的扫描主循环（`search_worker_main` 在 186 行起，两处 `memcmp` 在
249 / 326 行，后者是"每字节一次调用太贵"那次优化之后的对齐主路径）并对着基准算了一遍，
结论是**收益落在噪声里，代价落在稳定性上**。

### 现状怎么扫

worker 线程 × `driver_read(d, pid, addr, chunk + carry, rd)` 读一块，回来
`memcmp(chunk + i, w->pat, w->pat_len)` 逐位比。`driver_read` 是独立 ioctl，
线程安全，搜索期间持 `g_eng.mtx`。

### 拆开看耗时（64 MB 靶子）

| 段 | 耗时 | 来源 |
|---|---:|---|
| 读：walk + kmap + `copy_to_user` | 8.5 ms | BENCH §3.3，锁频绑核 |
| 用户态扫描：`memcmp` + 循环 | ~11 ms | 19.5 − 8.5，条件不同（默认 governor），只作量级参考 |
| 合计 | 19.5–20.1 ms | 性能基线表 |

内核侧比较能省的只有 `copy_to_user` 那次写 + 用户态再读回来的一趟；walk 与 kmap
一页都省不掉，`memcmp` 也得在内核里再做一遍。按一半算，19.5 → 15 ms 量级，
也就是 **1.3×**。

而 BENCH §3.6 记的是：**同一个二进制前后能差 4 ms**（18.7 / 22.4 / 22.8 对 20.1）。
1.3× 比这个抖动还小，等于做完了也证明不了。

### 代价

1. **ioctl 变成 500 ms 级长任务**。全量搜 `system_server` 现在 498 ms，搬进内核就是
   一次不可中断的 ioctl，期间持 `mmap_lock` 读锁，目标进程的 `mmap` / `munmap` 全堵住。
   现在的设计里"长任务"从不在内核里跑，这是有意的。
2. **结果得有新通道**。命中地址不能塞进 1 MiB 帧（现有分片只服务 `TARGET_INFO`），
   等于再实现一套结果集，还要分级取回。
3. **三处同步 + schema**：`ko/` 头文件、`ko/` 实现、`agentd/driver.h`，再加 PC 工具 schema，
   由 `check_kernel_cmd_sync.py` 和 `check_dispatch_consistency.py` 两边守。
4. **故障形态变差**。现在搜索慢是"调用方等一会儿"，改后是"设备侧整段无响应"，
   排查成本和收益不成比例。

### 该往哪走

瓶颈不是"数据过了几道手"，是**要扫的字节太多**。已经在这条线上的：模糊搜索（把
6710 万元素收敛到候选）、region 收窄、`pagemap` 跳过 absent 页、大页整段放行。
下面要继续，优先"少扫"，不是"扫得更快"。

真要重开这条，最小成本的形态是把 `memcmp` 挪进读循环（驱动读一页比一页、只回命中），
但那仍然要吃上面第 1 条的锁与不可中断问题——先有"某个 profile 证明 `copy_to_user`
是主要成本"的证据再动手，没有就别开。

## 已闭环 · 外部代码审计的 12 条发现（2026-12-06）

审计报告列 12 条，全部修完：第一批 11 条（H-1/H-2、M-1..M-6、L-1..L-3），
第二批 H-3（驱动句柄改成 1..64 的小整数 id，`struct pid *` 不再出内核）。
逐条改法与验证边界见 [../audit/AUDIT_FIX_2026-12-06.md](../audit/AUDIT_FIX_2026-12-06.md)。
同期还修掉一处 HEAD 上编不过的 `GG_SEARCH_NTHREADS` 改名残留。
真机 itest 已在新 KO 上通过（用例 1–17 共 81 条 0 失败；补入 M-2 / M-3 / L-3 的
畸形长度用例 18 后整轮 85 条 0 失败）。H-2 / L-2 / M-6 在整包部署 agentd 后做了
新旧对照，三条都验证通过；`check_stealth.sh` 30 项全 PASS；审计建议的三道护栏
（锁配平 / 日志密钥 / 分配判空）已补上，结构护栏共 19 道。
12 条里只有 H-1 没有在真机上触发（正常设备走不到那条分支），由锁配平护栏守着。
`run_itest.ps1` 读 key 的键名已改为同时认 `NK_*` 与 `RWPROC_*`，复跑确认两个 key
都能从设备配置读到。逐条实测值见回执 §5、§6。

## 已闭环 · 内核虚拟触摸（2026-12-06）

`memko_ghost_tap` / `memko_ghost_swipe` 已全链路落地并真机验证：命令码
`MC_TOUCH_TAP=53` / `MC_TOUCH_SWIPE=59`，agentd `driver_touch_*` 真发命令，
`getevent` 抓到完整 DOWN/UP 事件流。实现细节、坐标口径与验收记录见 [TOUCH.md](TOUCH.md)。

第二版改为**不注册 input 设备**：复用真实触屏 `focaltech_ts` 的 `input_dev` 注入
B 协议事件，多设备枚举面的四处痕迹全部消失；虚拟设备只作降级路径。改动已编译通过，
真机判据见 [TOUCH.md](TOUCH.md) §9.1。

## 已闭环 · 三个 P0 静默缺陷（2026-12-06）

共同点：**不报错**。不是未来风险，是现在就在漏，只是编的版本/跑的场景没撞上。
落地结果：`rw-driver_6.12.69-android16-6-4k.ko` = 58,936 B，sha `9ff11da86198`，
磁盘/内存/构建三者一致；`run_itest.ps1` ALL PASS、`check_stealth.sh` 30 项全 PASS、
`run_tests.bat` 全绿。

### P0-1 6.6.31–6.11.x 没有 `get_proc_maps_list` 定义 ✅

`ko/rw-driver/proc_maps.h` 原条件是
`== KERNEL_VERSION(6,6,30) || >= KERNEL_VERSION(6,12,0)`。中间所有版本都不匹配，
`:17` 有声明、没有定义，链接期缺失。现在只编 6.12.23 所以没暴露；换 6.6.50 的设备
会在链接阶段炸，且报错点离原因很远。

已改成 `>= KERNEL_VERSION(6,6,30)`，并在文件尾补 `#else #error`，真正没适配的版本
现在变成编译错误而不是链接错误。

**验收方式调整过**：原计划比对"改前/改后 sha 完全相同"，但同一轮还改了两处代码，
无法隔离。实际判据改为——`#error` 未触发即说明 6.12 命中通用分支；产物功能由
itest + stealth 覆盖。

### P0-2 偏移扫描的采样与判定不同步 ✅（改法与初稿不同）

`ko/rw-driver/proc_maps_auto_offset.h` 先 `get_mytask_maps_cnt()` 采样，再不持锁扫
±80 字节找 `map_count == maps_cnt`。目标进程多线程增删 VMA 时值会变：扫不到是
"加载失败重试"，误命中是"maps 输出错乱但驱动不报错"。

**初稿写的"包进同一个锁区间"是错的**：扫描目标正是 `mmap_lock` 自己的偏移，拿不到锁
就没法持锁扫，会死锁。实际改法两步，都不追求原子性，只把窗口从"随时可能"压到
"同一指令窗"：

1. `stable_maps_cnt()`：连续两次采样相等才继续，至多 8 次；不稳定返回 `-EAGAIN`。
2. 命中后复验：用 `*(volatile int *)rp` 重读该位置，仍等于快照才算命中。

`-EAGAIN` 与 `-ESPIPE` 一样会让 `MC_INIT_DEVICE_INFO` 失败，区别只在日志能区分是
"进程在变"还是"结构对不上"。

### P0-3 `x_pte_mkwrite` 用栈上伪造的 vma ❌ 撤回：误报

原判断"只初始化 `vm_flags`、其余字段是栈垃圾"**不成立**。C 的指定初始化器会把未指定
的成员全部零初始化，原代码的其余字段本来就是零。

改的时候还撞出一个真事实：6.12 里 `vm_flags` 是 **`const` 成员**
（`mm_types.h:731` `const vm_flags_t vm_flags`），`memset` 后赋值直接编译失败
（`error: cannot assign to non-static data member with const-qualified type`）。
代码已还原，只在注释里记下这两点防止下次再改。

保留的观察：`vm_flags` 变 const 说明内核在把 vma 往"不可变快照"方向推。哪天
`pte_mkwrite` 开始读 `vm_page_prot` / `vm_ops`，就不是清零能解决的，得传真实 vma。
届时是编译期报错，不是静默错，能及时发现。

## ✅ 已清理 · 死代码与孤立组件（2026-12-06 执行，-2,833 行）

判据只有两条：不产生能力，或让别的工作变慢（搜不到、读错、改漏）。六项里五项执行，
一项判断有误撤回。

| 项 | 规模 | 结果 |
|---|---|---|
| `ko/upstream/` | 953 KB / 148 文件 | ✅ 压成 `ko/upstream.tar.gz`（117 KB），原目录删除 |
| `proc_maps.h` 前 19 份拷贝 | 2,635 行 | ✅ 归档到 `ko/legacy/proc_maps_versions_3.10-6.1.h.gz`，主文件 2,925 → 290 行 |
| `server/proxy-server.cpp` + 2 个 bat | 60 行 | ✅ 删除（`NAMING.md` B1 早有计划） |
| `test.h` | 138 行 × 2 | ✅ 删除，`rw_driver.h:24` 的 include 一并去掉 |
| `exports/`、`annotations.json` | 空目录 / 25 B | ✅ 删除（均未被 git 跟踪，属本地残留） |
| `anon_ring.h` + `CONFIG_ANON_RING` | 340 行 | ❌ **撤回，不是死代码** |

### 为什么 `anon_ring.h` 不能删

原判断"340 行死代码"错了。它在**无条件 include 链**上：
`rw_driver.h:38` → `anon_channel.h:92` → `anon_ring.h`。`CONFIG_ANON_RING` 只包住
`:71–324` 的实现体，`:325` 的 `#else` 是空桩，而 `anon_channel.h:165` 无条件调用
`anon_ring_set_dispatcher()`。删文件 = 编译失败，删 `#else` 空桩 = 符号未定义。

真正死的是 `#ifdef` 里面那 254 行——但它有对照价值（`kthread_use_mm` 的用法、
控制环布局），删了要重做就从零写。**保留，不再列为负担。**

### 两条验证证据

删 `test.h` 与删 `proc_maps.h` 19 份拷贝后，`rw-driver.ko` 的 sha 均为
`9ff11da86198b7ca`，与改前**逐字节相同**。两者都不在 6.12 的预处理路径上，
产物不变是预期结果；若变了，说明删到了活跃代码。

`proc_maps.h` 那 19 份存在修复分歧：6.12 那份在归档前修了 `snprintf` 源目标重叠
（`-Wrestrict`），另外 19 份同样的写法没修——不在活跃分支上没人看。这是"每份拷贝
各自演化"的典型后果，也是把它们收成一份的理由。

## ✅ 已修 · 源码→产物→设备的新鲜度链（2026-12-06）

### 断链实测

改 `rw_driver.c` 加一行字符串、**不重新编译**，直接跑 `deploy.ps1`：

| 状态 | 源码 md5 | 产物 sha | 设备 sha | deploy 报告 |
|---|---|---|---|---|
| 基线 | `a29107` | `9ff11da8` | `9ff11da8` | — |
| 加探针、不编译 | `dd717d` | `9ff11da8` | `9ff11da8` | **"磁盘、内存、驱动自检三者一致" / "部署完成"** |
| 加探针、编译 | `dd717d` | **`8b075df7`** | `9ff11da8` | — |

第二行是断点：源码已漂移，而 deploy 报的三个判据（磁盘 KO / 内存 KO / 构建产物）**是同一个文件的三个副本，恒等**。它能证明"抄写没抄错"，不能回答"这份 KO 是不是现在的源码编的"。

### 修补

`scripts/ko_src_fingerprint.py`（新增）：源码目录指纹 + 清单 + 校验，三件事一个入口。
三个动词，调用方只给参数，不自己算哈希、不自己拼 JSON——
这套逻辑原来分散在 bash（拼清单）、python（算指纹）、PowerShell（比对）三处，
任何一处改口径都会静默漏检。

```
ko_src_fingerprint.py <dir>                    打印指纹
ko_src_fingerprint.py <dir> --manifest <ko>    写 <ko>.json 清单
ko_src_fingerprint.py <dir> --verify <ko>      校验，退出码 0/1/2/3
```

清单字段：`ko` / `sha256` / `src_hash` / `src_commit` / `src_dir` / `built_utc`。

`scripts/build_ko.sh`：编译后调 `--manifest` 写清单，不再用 heredoc 拼 JSON。

`scripts/deploy.ps1`：
- `Assert-KoFreshness` 函数封装校验，主流程一行调用；
- **预检放在 0.2)，任何设备改动之前**。原先写在 `[2/6]` 里，断言失败时
  agentd 与脚本已经推完，设备停在"新脚本配旧 KO"的半装状态；
- 脚本加 `trap`，7 处 `throw` 统一收成一行"部署中止: <原因>"，不再打印调用栈。

负向验证：改源码不编译 → `[FAIL] 拒绝部署`，在任何推送之前中止，退出码 1。

**判据只比 `src_hash`，不比 `src_commit`。** commit 是标签，改文档、改脚本
都会让它变，而源码可以一个字没动——拿它做判据会把"改了个 README"判成
"源码已改"，属于误报。实测：清单 commit 写 `f9118fe`、当前 `348c55b`、
hash 相同 → rc=0 放行。这条是被自己误拦一次之后补上的。

**为什么不做进 .ko**：试过在 `rw_driver.c` 里加一个 `.rodata` 字符串（`MEMKO_SRC_REV`），换上去之后 agentd 启动自检报 `self-test: both reads FAILED`，通道被判不可用。同一份代码去掉那个字符串就正常，唯一变量就是它。段布局对驱动读路径有什么影响没查清之前，不往 KO 里加东西。旁路清单能满足断言，且零侵入。

另外记一条被证伪的方案：`-D` 传字符串走过弯路——内核 make 的 `KCFLAGS` 会把引号吃掉，`-DMEMKO_SRC_REV=a+b` 展开成非法 token。要用可以，得像 `clang -DMEMKO_SRC_REV="\"abc\""` 那样内联转义，或者生成头文件 + `-I`。

## P0 · `driver_self_test` 把"读自身失败"当成"通道不通" ✅（2026-12-06 已改判定）

这一条是上面那次实验的副产品，比新鲜度链严重。

`agentd/driver.c` 的 `driver_self_test`（改前行号约 931）：

```c
log_msg("self-test: both reads FAILED ...");
set_err(d, "rwproc self-test read failed");
d->state = ST_UNAVAILABLE;
return -1;
```

而同一函数开头的注释写的是：

> 自检不能当硬门禁：同一台设备同一个 KO，干净重启后第一次是 OK，之后会出现
> "读成功但内容全 0"（驱动对「目标 == 当前进程」这条路径有缺陷），而同一时刻
> 读目标进程完全正常。拿它判死整条通道，等于让自检缺陷把内存读写、搜索、冻结全废掉。

注释的意图是宽容，代码却在"读失败"分支上判死。两个分支处理不一致：
- 读成功但值不对 → WARN，按可用处理
- 读失败（r1=r2=0）→ 判死

可"读自身失败"和"跨进程读失败"不是一回事。前者有已知缺陷，后者才是真不通。

**后果是自举环死锁**，2026-12-06 实测走了一遍：

```
self-test FAILED → state=UNAVAILABLE → memko_module_unhide 下发不了
  → 模块停在隐藏态 → rmmod 按名找不到 → 换不回可用的 KO
  → 只能 reboot
```

逃生舱依赖被救对象。

**已改（2026-12-06）**：`both reads FAILED` 时按 WARN 处理，置 `state=ST_DRIVER`、
`ko_loaded=1` 并返回 1；判死只留给 `rwproc_open_process` 失败。函数头注释的口径同步
改成四档（读到值 / 值不对 / 读失败但句柄在 / 句柄打不开）。

**为什么敢放过**：句柄已开、`INIT_DEVICE_INFO` 已过，说明 ioctl 通路在；失败只落在
「目标 == 当前进程」这条读路径上，同一时刻跨进程读正常。这跟同函数里「读成功但值不对」
按可用处理是同一个判断，之前只是漏了"读失败"这一支。

**还没验证的**：`h_module_unhide` → `rwproc_module_unhide` 只检查 fd、不检查 `state`，
dispatch 也没有 state 门禁。所以"state=UNAVAILABLE 导致 unhide 下发不了"这句在代码里
找不到直接证据，实测那次死锁的具体环节没复现。

**真机复验（2026-12-06，`-SkipKo` 只换 agentd）**：部署后
`driver self-test: channel OK (kernel-driver)`，磁盘/内存/构建三者一致，
`check_stealth.sh` 30 项全 PASS。连续 5 次启动都是 `channel OK`，**没有一次触发
`both reads FAILED`** —— 改动没破坏正常路径已验，但"读失败按可用处理"这支在运行时
未被触发（设备当前不退化，不换 KO 复现不出来），只有代码审查背书。unhide 实测仍留到
"本来就要换 KO"的窗口，避免为验证而 rmmod + insmod。

**未解**：那个 `.rodata` 字符串为什么会让读自身失败，没有查清。可能是段布局影响了
某个偏移自适应扫描，也可能只是该 self-test 本身的脆弱性。查清之前别往 KO 里加符号。

## P1 · 搜索对换出页静默漏读 ✅（2026-12-06 已修）

`agentd/search.c` 用 `pm_skip_absent` 按 `pagemap` 判定页是否驻留，absent 就跳过，
且**不计入 `degraded`**。设备内存紧张时页被 zram 换出，`pagemap` 正是 absent，于是
命中数变少而调用方看不出来。

2026-12-06 实测（bench 靶子每页一个已知 dword）：10 MB 应命中 2559，实际 1024；
64 MB 应命中 16383，实际 14847。两次返回都是 `degraded=false, truncated=false`。
同一靶子 `mlock` 失败——设备 `ulimit -l` 硬限制 64 KB，`VmLck: 0 kB`，页钉不住。

**已修**：`gg_results_t` 新增 `pagemap_skipped_bytes`，worker 跳过 absent 页时累加，
`search_run_parallel` 汇总；`h_search` / `h_search_range` 的 `degraded` 条件带上它，
并新增同名字段下发。只有 `pagemap` **明确判 absent** 的字节才计入——`pagemap` 读失败
时保守前进的那一页不算，否则会把 pagemap 故障也报成漏读。

字段名用 `pagemap_` 前缀是为了跟 fuzzy 已有的 `skipped_bytes`（位图上限导致没纳入
扫描）区分开：两者都表示"结果不完整"，但来源不同，混成一个字段调用方没法判断该
缩小 region 还是该先腾内存。

**真机已验证（2026-12-06，部署 `2de2785`，`-SkipKo`）**：10 MB / 64 MB 两档返回
`degraded: true` + `pagemap_skipped_bytes: 1830912`，此前是 `degraded: false` 完全静默。
修复的核心目的达成：调用方现在能知道"结果不完整"。

**归因已闭合（`read_failed_bytes`，2026-12-06）**：`driver_read` 返回 ≤0 后由
`gg_fault_advance` 推进跳过的字节现在单独计入 `read_failed_bytes`，随响应下发且计入
`degraded`。实测 hits=0 的一次返回 `pagemap_skipped_bytes:1835008` +
`read_failed_bytes:10485760`（恰好等于靶子全量 10 MB），两条来源合起来对得上。

**仍未定的是基准本身**：同一靶子同一档位测出过 2559/2559、1024/2559、0/2559 三种
结果，耗时随之在 4.2 / 25.8 / 46.9 ms 之间跳。设备 `MemAvailable` 有 5 GB 但
`MemFree` 只有 200 MB 上下，靶子会被 OOM 杀掉或整段读失败。**搜索耗时基准在腾出
内存前不可用**；这两个字段只用来判断"这份结果是否可信"。

## P1 · 驱动读路径合并连续物理页（2026-12-07 二次尝试：无可测收益，无回归，代码保留）

实测结论见 [BENCH.md](BENCH.md) §3.7。同会话、锁频绑核、每轮 20 次取 p50，两版交错：

- **64 MB**：基线 p50 三轮 15.2 / 10.1 / 10.8 ms（稳态 r2/r3 极差 0.7 ms，r1 15.2
  为离群），新版 9.8 / 9.4 / 9.8 ms（极差 0.4 ms）；中位 10.8 → 9.8 ms，名义 9.3%。
  改动前后中位差 1.0 ms，与基线稳态轮间差 0.7 ms 同量级，落在同版本抖动内（§3.6 同一
  二进制自差 4 ms），**判为无可测的显著收益；未观察到变慢**。
- **10 MB**：中位 3.0 → 3.0 ms，无变化。
- 两档命中全满（64 MB 16383/16383、10 MB 2559/2559），`read_failed_bytes=0`；64 MB
  按 64 KB 切 1024 区间逐字节比对，0 区间不一致、0 字节差异；itest ALL PASS；stealth
  与基线同状态（29 PASS / 1 FAIL，唯一 FAIL 同为 `virtual/input 有 7 段`，基线 KO 上
  同样 FAIL，与本次读路径改动无关）。

**与 2026-12-06 A 版（§3.2，已回退）的做法差别**：A 版把物理连续页攒成段后整段交给
`fast_read_linear` 跨页 `copy_to_user`，段内任何一页短拷就让整段中止、上层逐页补读，
等于同一段读两遍，造成 6–23 MB `read_failed`。本次（v2 路线 b）枚举层逐虚拟页照旧，
每页并入段前单独过 `pfn_to_online_page` 守卫；段关闭时经内核线性映射一次性直投，短拷
**只重投未交付尾部一次**（同一把 mmap 读锁内，源不重读物理页）；重投仍短拷按实际交付
前缀结束，绝不整段判失败让上层重读整段。枚举层零改动，返回计数口径与 HEAD 一字不差
（`read_size += pfn_sz` 不变；如实上报交付字节列为后续单独一轮的观察项，本轮未做）。

**代码保留，不回退**：收益不可辨但不恶化——命中全满、`read_failed=0`、64 KB 逐字节
一致、itest 全绿、stealth 与基线同状态，语义与 HEAD 等价。与 §3.3.3 里 P2 的处理同类：
值得留是因为等价且便宜，不是为了那几个百分点的名义提速。

**已知边界（残余面，别当成已闭环）**：

- 段化后单次短拷的未交付范围从"当前 1 页"扩到"本次 flush 段尾若干页"；返回值仍按枚举
  长度上报，与 HEAD 同口径（既有缺陷类，本轮未改）。
- **大页类型未区分（THP / devmap）——当前配置走不到，不等于已建防线**：匿名 THP 与
  devmap PMD leaf 都标 `pte == NULL`，类型标志不区分二者；大页/普通页混合区间未在
  靶内复现（THP 专项靶子整段 32 个 2 MB 大页）。设备 config 实证
  `# CONFIG_ZONE_DEVICE is not set`、`# CONFIG_DEV_DAX is not set`，pgmap /
  device-dax / GPU 直连这套设备内存子系统未编进内核，devmap PMD leaf 在这台机器上
  **不可能被实例化**，这条路当前走不到。措辞要留住：不能写成"守卫识别并拒绝了设备
  帧"——`pfn_to_online_page()` 里的设备识别分支在 `CONFIG_ZONE_DEVICE=n` 下被
  config 短路，当前并没有一道我们自己的判据在挡。将来若真机内核打开 `ZONE_DEVICE`：
  内核侧对已注册设备帧仍有两道闸返回 NULL（`memory_hotplug.c`
  `pfn_to_online_page()` 的 section 在线闸 `online_section()` 与 `get_dev_pagemap()`
  pgmap 慢路径）；**我们自己的代码侧目前没有防线**，需要时应在 `phy_mem.h` 的
  `pmd_leaf` 分支显式区分 `pmd_devmap()`，把这类叶标记为不可并入段，不能只靠内核
  簿记兜底。
- **THP ↔ 普通页标志翻转断段（效率损失，非正确性问题）**：`thp` 标志取自
  `pte == NULL`，类型翻转处先 flush 旧段再起新段；代价只是多一次段关闭 + 一次
  `copy_to_user` 调用，不重读源页、不丢数据，不产生静默读错。
- legacy（`#else` 慢路径）构建开关恒开，本轮未单独交叉编译验证。

历史回顾：2026-12-06 首次尝试的 A 版负收益与回退过程见 §3.2；当时"跨页拷回用户一遇
短拷就放大成整段失败"的结论，在本次路线里由尾部重投 + 前缀返回对症处理。

## 已闭环 · `memko_pointer_path` 真机验证

真机在 `com.tencent.tmgp.pubgmhd`（libUE4.so 基址 `0x73e0809000`）验过：
从 libUE4.so rw 段取真实指针作 target，`depth=2, module="libUE4.so", lookback=4096`
出 11 条链、anchors=7、耗时 0.6–0.7s；`memko_read` 值与链一致，
`memko_pointer_chain` 从锚点正走落到同一 target，重跑 `expr` 不变。细节见
[POINTER_PATH.md](POINTER_PATH.md) §4。

## P2 · 驱动主动塞 fd（彻底去掉 proc 节点）

proc 节点必须保留（`fd_install` 只能由用户态触发，节点是唯一入口与重连入口），
key 也因此不能随机化。

做法：模块参数传 pid，init 时 `task_work_add` 往目标进程塞 fd，节点建完即删。
代价：agentd 重启后 pid 变了就失效，必须重新 insmod（隐藏模块 rmmod 不了，只能装不同
模块名的副本）。**这是换一种运维约束，不是纯收益。**

## 已闭环 · 触摸坐标倍率取整偏差（2026-12-06）

原实现 `raw = display * (RAW_MAX / DISPLAY_MAX)`，整数除法得 99 而非 100，整屏按 99%
缩小、末端偏内约 1%。改为 `MEMKO_TOUCH_RAW_PER_PX=100` 乘后钳位到 raw 上限，
`x=1200 → 119999` 精确命中边缘。细节见 [TOUCH.md](TOUCH.md) §3.3。

## 已闭环 · 多结果集：结果集按连接记账（2026-12-07）

原来结果集挂在 `g_eng` 单例上，UI 一 attach 就把 AI 的模糊基线 `session_drop` 掉，
AI 侧表现为 `refine failed (search first?)`，只能靠"用之前先跟人说别在 UI 里 attach"规避。

改法（agentd 侧，UI 端未动）：每条连接自带一份结果集（`gg_conn_t`；模糊位图 / 快照 / undo 栈
都在 `gg_results_t` 里，所以自然也各一份），`dispatch` 进锁后把 `g_eng.results` 指向当前连接。
attach 同一目标（pid 与 starttime 都相同）是幂等的，不再清会话。换目标或目标退出时所有连接
的结果集一起清 —— attach 目标、freeze、watch 仍是全局一份，旧进程的地址不能留给任何连接。
连接断开即释放它那一份（模糊快照最大 256 MB）。

真机验证（`tests\integration\two_clients.py`，两个 MCP 服务器进程 = 两条连接）：A 模糊初始化
271.8 万候选 → B attach 同一目标 → A refine 仍剩 271.8 万；B 自己的结果集为 0、精确搜索
2,559 命中，不影响 A；A 换目标后两边都清零；B 断开后 A 仍正常。itest ALL PASS，句柄仍为 1。

## 已闭环 · 全功能优化审查（2026-12-07）

63 个工具逐个量延迟、看代码，修了 5 项、补了 1 项，其余判定不做。完整记录见
[OPT_REVIEW.md](OPT_REVIEW.md)。

| 项 | 改前 → 改后 |
|---|---|
| 结果集保存 2,559 条起落盘半截 JSON，load 报 corrupt | 已修，完整往返 |
| `memko_search_refine(op="undo")` 报 invalid op（PC 端漏了这条映射） | 已修 |
| detach / 换目标等冻结线程睡醒 | 100.24 → 0.56 ms |
| AoB 每个字节位置调一次 memcmp | 45.03 → 3.4–4.4 ms |
| 进程列表逐个打开 status 取 uid | 25.95 → 17.78 ms |
| 触摸负数 / 超屏坐标原样下发 | 两端校验 |
| `memko_read` qword ≥ 2^53 丢精度 | 补 `value_hex` |

普查脚本 `tests\bench\tool_survey.py` 留作回归手段：56 个调用、0 个 ERR 为基线。

## 已闭环 · 审查留下的两项（2026-12-07 晚）

- **区域还原校验来源进程**：备份头升 v2（64 字节，加 `pname_len` + `pname[32]` = dump 时
  `/proc/<pid>/comm`）。restore 发现备份的进程名与当前 attach 目标不同 → 拒绝写回并点名两者，
  `force=true` 才放行；校验在 FNV 全量读之前。v1 旧备份（无进程名）按旧行为放行，
  `dump_list` 无 `process` 字段。按 comm 拦，不按 pid/starttime —— "重启游戏后还原到新进程"
  仍是合理用法。单测 `test_dump` + itest + 真机 MCP 端到端（`target` → `system_server` 被拒）
  三层验证。详见 OPT_REVIEW §5。
- **`watch.stop` 改 `_Atomic int`**：`watch.h` 加 `<stdatomic.h>`，只换数据类型、读写点不变。
  hwbp 冒烟 23/0、itest 与全量单测全过。

## 已闭环（留一行，细节见归档）

- **写 COW 页返回 0 字节**：`h_write` 接受 `force`（默认 0），`driver_write_force` 已实现并在
  真机验证——COW 页 `force=1` 写成功、设备不 panic。**但样本只有两次，force 只该由显式
  请求触发，不设默认值**；PC schema 暂不暴露。
- **分片半帧语义**：`read_full_frame` 分片中途失败返回专属码 `-5`，对外
  `GGERR_NO_DEVICE` + `OutcomeUnknown`（不重放），`last_error` 带已重组字节数。
  用例 `test_wire_malformed.cpp` C7/C8/C9。
- **断点模块产物缺失**：已不成立，`build/ko_built/` 两个 .ko 齐全。

## 明确不做

- **CFI 补丁还原**：检查在内核侧调用点，模块编译期管不到；关掉直接 panic。
- **搜索结果自动刷新值**：每帧重读几百个地址会打满设备 IO，且读会触发缺页干扰目标。
  要刷新用 `memko_results_refresh` 手动触发。
- **UI 做 watch/断点面板**：低频操作，ARM64 只有 6 个断点槽，误点一下就把槽占满。
- **`benchmark.bat` 补源码**：设备 IO 抖动大于被测差异，撑不起稳定基准。

## 性能基线（改优化前先看）

目标 system_server（10,193 个映射），设备 134d2f8 / 6.12.69：

| 场景 | 数值 | 条件 |
|---|---|---|
| 精确全量搜索 region=all | 498ms（min 316ms） | dword 不存在，扫完不截断 |
| 精确全量搜索 region=writable | 291ms（min 225ms） | 同上 |
| 精确搜索命中截断 | 19.5ms | 到 100000 上限即停，不代表全量 |
| 精确搜索 64 MB 锁页靶子 | 19.5~20.1ms | 默认 governor、未锁频绑核，p50；拆给多线程无收益，见 BENCH §3.6 |
| 模糊首次扫描（256MB 快照） | 211~310ms | 6710 万元素 |
| 模糊 refine（全量重读时） | 260ms | system_server，6710 万元素，候选每页都有 |
| 模糊 refine（按候选页读后） | 候选每页都有 51~54ms；只剩 64 页约 1ms；1024 页 3ms | 64MB 锁页靶子，见 BENCH §3.5 |
| get_results 10000 条 | 69~89ms | 约 850KB JSON |
| 读 4KB / 64KB / 256KB | 2.3 / 20.8 / 93ms | USB 转发，约 2.8MB/s |
| wire 单点读写 | 0.44~0.46ms | 修 Nagle 前是 40ms |
| pointer_scan 单目标 | 280ms | cap 5000；修 pagemap 前 11.7s |
| `filter_results`（29230 条） | 23ms | |
| `screen_diff`（81×37） | 133~186ms | 首帧 1.07s 是 screencap 冷启动 |
| 驱动单页成本 | walk 357ns + phys 559ns | 逐页 4KB |

响应体积：只有 `TARGET_INFO` 会触发分片（1,060,703 字节 / 2 帧）；`HEX_DUMP` 被 256KB
单次读上限钳住、`GET_RESULTS` 被 10000 条钳住，都够不到 1MiB。
