# BACKLOG.md — 未闭环待办

> 只留现在仍然成立的条目。已完成批次的历史与实测数据在
> [../archive/DELIVERY_LOG_2026H2.md](../archive/DELIVERY_LOG_2026H2.md)。
> 优先级：P0 收益明确且改动小；P1 收益明确但成本中等；P2 需要架构级权衡。

## 已闭环 · 内核虚拟触摸（2026-12-06）

`memko_ghost_tap` / `memko_ghost_swipe` 已全链路落地并真机验证：命令码
`MC_TOUCH_TAP=53` / `MC_TOUCH_SWIPE=59`，agentd `driver_touch_*` 真发命令，
`getevent` 抓到完整 DOWN/UP 事件流。实现细节、坐标口径与验收记录见 [TOUCH.md](TOUCH.md)。

第二版改为**不注册 input 设备**：复用真实触屏 `focaltech_ts` 的 `input_dev` 注入
B 协议事件，多设备枚举面的四处痕迹全部消失；虚拟设备只作降级路径。改动已编译通过，
真机判据见 [TOUCH.md](TOUCH.md) §9.1。

## P0 · 三个已经在静默出错的缺陷（2026-12-06 代码审查）

共同点：**不报错**。不是未来风险，是现在就在漏，只是编的版本/跑的场景没撞上。

### P0-1 6.6.31–6.11.x 没有 `get_proc_maps_list` 定义

`ko/rw-driver/proc_maps.h:2795` 的条件是
`== KERNEL_VERSION(6,6,30) || >= KERNEL_VERSION(6,12,0)`。中间所有版本都不匹配，
`:17` 有声明、没有定义，链接期缺失。现在只编 6.12.23 所以没暴露；换 6.6.50 的设备
会在链接阶段炸，且报错点离原因很远。

改法：条件放宽成 `>= KERNEL_VERSION(6,6,30)`——6.6.30 那份依赖的 `VMA_ITERATOR` /
`for_each_vma` / `vma_is_initial_*` 在 6.6.31–6.11 都在。另在文件尾补
`#else #error "proc_maps: 未适配的内核版本"`，把静默缺失变成编译失败。

验收：`build_ko.bat all` 后两个 `.ko` 与改前 **sha 完全相同**（6.12 走同一分支，
产物应逐字节一致；不一致说明改错了）。

### P0-2 偏移扫描的采样与判定不同步

`ko/rw-driver/proc_maps_auto_offset.h:88` 先 `get_mytask_maps_cnt()` 采样，`:95` 起
在**不持 mmap_lock** 的情况下扫 ±80 字节找 `map_count == maps_cnt`。目标进程多线程
增删 VMA，两次之间值就变了：扫不到是"驱动加载失败重试"，误命中是"maps 输出错乱但
驱动不报错"。注释里 R6 修过"扫描变量兼作结果"的同类问题，但没处理采样时点。

改法：采样与扫描包进同一个 `down_read_mmap_lock`/`up_read_mmap_lock` 区间。难点是
`mmap_lock` 偏移本身就是扫描目标——6.12 上 `&mm->mmap_lock` 编译期可得，先走这条，
旧内核再退。

验收：`check_stealth.sh` + `run_itest.ps1` 全绿；连续 20 次 `insmod`/`rmmod` 无失败。

### P0-3 `x_pte_mkwrite` 用栈上伪造的 vma

`ko/rw-driver/linux_kernel_api.h:62`：

```c
struct vm_area_struct vma = {.vm_flags = VM_READ};
return pte_mkwrite(pte, &vma);
```

只初始化 `vm_flags`，其余字段是栈垃圾。现在能跑是因为 6.6 的 `pte_mkwrite` 只读
`vm_flags`——**依赖实现细节，不是接口保证**。

改法：优先 `pte_mkwrite_novma()`（需先查 `device_symvers.txt` 有没有导出）；不行就
先 `memset` 整个结构再设 `vm_flags`，把"垃圾"变成"明确的零"。

验收：COW 页写用例（`h_write` 带 force）仍成功，设备不 panic。

## P0 · 死代码与孤立组件（3,300 行 / 953 KB，删了零损失）

判据只有两条：不产生能力，或让别的工作变慢（搜不到、读错、改漏）。

| 项 | 规模 | 处置 |
|---|---|---|
| `ko/upstream/` | 953 KB / 142 文件 | 压成 `ko/upstream.tar.gz` 或移出仓库。不参与构建，但污染 grep |
| `proc_maps.h` 前 20 份拷贝 | 2,779 行 | 留 3–4 个近期版本，其余删；删前确认没有老设备在用 |
| `anon_ring.h` + `CONFIG_ANON_RING` | 340 行 | 已实测 `err -2`（`kthread_use_mm` 不在 KMI）。要么三个月内换实现，要么删 |
| `server/proxy-server.cpp` + 2 个 bat | 60 行 | 与主链路无关，删 |
| `test.h` | 138 行 | 被 `rw_driver.h` include 进生产，内容基本是注释掉的调试函数。删 include，函数留档到 docs |
| `exports/`、`annotations.json` | 空目录 / 25 B | 删 |

`ko/upstream` 是最大的一笔，但性质是**认知负担**不是代码负担：每次搜
`get_proc_maps_list` 命中两份，每次改驱动先要判断哪份是活的。这类负担在长期维护里
比体积更贵。

`proc_maps.h` 那 20 份已经出现修复分歧：6.12 那份在 `:2874` 修了 `snprintf` 源目标
重叠（`-Wrestrict`），另外 20 份同样的写法没修——不在活跃分支上没人看。

## P1 · 驱动读路径合并连续物理页

现状：`fast_read_linear` 每页一次 `kmap_local_page` + `memcpy`，物理读部分 559ns/页。
pagemap 在本机能读到真实 pfn（未被屏蔽）。

做法：用 pagemap 的 pfn 判断连续物理页，一次 `memcpy` 跨多页。预期物理读 1.5~2×
（全量搜索 0.19s → 0.12s 量级）。

**风险高**：这块是"设备重启"和"静默漏读"两次事故的现场。改完必须跑 `check_stealth` +
`run_itest` + 64KB 区间集合比对，且要在驱动侧改（`ko/` 与工作副本同步）。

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

## P2 · 多结果集（多客户端各看各的）

现状 `g_eng` 单例：UI 一 attach 就把 AI 的模糊基线 `session_drop` 掉，
AI 侧表现为 `refine failed (search first?)`。要支持需要把结果集按连接记账，
属于引擎层改造。目前靠"用之前先跟人说别在 UI 里 attach"规避。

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
| 模糊首次扫描（256MB 快照） | 211~310ms | 6710 万元素 |
| 模糊 refine | 260ms | 全量重读，未按候选页优化 |
| get_results 10000 条 | 69~89ms | 约 850KB JSON |
| 读 4KB / 64KB / 256KB | 2.3 / 20.8 / 93ms | USB 转发，约 2.8MB/s |
| wire 单点读写 | 0.44~0.46ms | 修 Nagle 前是 40ms |
| pointer_scan 单目标 | 280ms | cap 5000；修 pagemap 前 11.7s |
| `filter_results`（29230 条） | 23ms | |
| `screen_diff`（81×37） | 133~186ms | 首帧 1.07s 是 screencap 冷启动 |
| 驱动单页成本 | walk 357ns + phys 559ns | 逐页 4KB |

响应体积：只有 `TARGET_INFO` 会触发分片（1,060,703 字节 / 2 帧）；`HEX_DUMP` 被 256KB
单次读上限钳住、`GET_RESULTS` 被 10000 条钳住，都够不到 1MiB。
