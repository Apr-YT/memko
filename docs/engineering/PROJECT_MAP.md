# PROJECT_MAP.md — 现状唯一入口

> 数字口径：本文件是全仓唯一的数字出处，其余文档一律写"见 PROJECT_MAP"。
> 取数方式见 §7，改动代码后照 §7 重跑一遍即可校准。
> 取数日期 2026-12-07。`check_doc_numbers.py` 在每次 `run_tests.bat` 里重算本文件
> 的数字断言，对不上即 FAIL —— 改代码不改这张表会当场红，不靠人记得。

## 1. 定位

PC 上的 MCP 服务器 + 安卓 root 端 agentd + 两个内核模块，让 AI agent 通过标准 MCP
读写游戏进程内存。**只走 KO 通道**：没有用户态回退，没有 KPM，没有 hook 链路。

## 2. 进程边界与代码量（32,611 行，不含测试与第三方）

| 层 | 产物 | 语言 | 位置 | 文件 | 行数 |
|---|---|---|---:|---:|---:|
| PC 侧 | `memko-mcp.exe` | C++17 | Windows | 13 | 4,547 |
| PC 界面 | `memko-ui.exe` | C++17 + imgui | Windows | 22 | 4,768 |
| 设备侧 | `memko-agentd` | C（NDK arm64） | Android root | 32 | 12,773 |
| 协议 | `wire_protocol.h` | 纯 C | 双端共用 | 1 | 262 |
| 内核侧 | `rw-driver.ko` / `brk-driver.ko` | C | Android kernel | 41 | 10,261 |

设备端占一半以上，是真正的重心；PC 侧是协议面与参数收敛层。
内核侧 10,261 行里 `brk_driver.c`（1,471）与 `phy_mem*.h`（916）占大头。

## 3. 通信链路

```
MCP client ──JSON-RPC──▶ memko-mcp ──20B 头 + JSON──▶ adb forward tcp:34127
                              │                                │
                              │                                ▼
                              │                           memko-agentd
                              │                                │
                              │            ioctl([33B 头][payload])  或  read()
                              │                                ▼
                              │                  rw-driver（内存）/ brk-driver（断点）
                              └──────── {"r":{}} / {"e":{}} ──┘
```

内存模块 attach 后把通道升级成匿名 inode fd（`anon_inode:dmabuf`），命令走 ioctl；
拿不到匿名 fd 时退回 proc 节点 read。断点模块同样走匿名通道，两者按 fd 归属分流。

**没有降级链**。节点打不开、自检回环失败或驱动报错时 `kernel_status` 返回
`state=4 (unavailable)`，读写直接报错——既不回落 `process_vm_readv` 也不回落
`/proc/pid/mem`（`check_kernel_only.py` 守这条）。

## 4. 模块职责

### PC 侧 `server/`（13 文件 / 4,547 行）

| 文件 | 行数 | 职责 |
|---|---:|---|
| `session.cpp` | 1554 | 全部工具 handler（表驱动 `TOOLS[]`）+ 参数规范化 + `save_to` 落盘收敛 |
| `device/agent_client.cpp` | 995 | 帧收发、七态失败语义、截止时间、分片重组、adb forward |
| `mcp/schema.cpp` | 704 | 工具 schema，与 handler 的单一对齐点 |
| `main.cpp` | 259 | 入口、配置校验、stdio/HTTP 双传输 |
| `annotations.cpp` | 181 | 标注库（纯本地，不经设备） |
| `shared_ctx.h` | 174 | UI ↔ AI 共享上下文的文件通道（header-only） |
| `mcp/protocol.cpp` | 173 | JSON-RPC 分层、错误码、batch |
| `net_guard.h` | 147 | 监听地址白名单（header-only，可单测） |
| 头文件 5 个 | 360 | `session.h` / `agent_client.h` / `annotations.h` / `protocol.h` / `schema.h` |

### 设备侧 `agentd/`（32 文件 / 12,773 行）

| 文件 | 行数 | 职责 |
|---|---:|---|
| `search.c` | 2,405 | 精确/区间/AoB/模糊搜索，位图 + 快照 + 两套 undo 栈 + 过滤 + 指针扫描 |
| `driver.c` | 1,226 | 唯一内核通道：节点发现与类型校验、33B 头、匿名 fd、hwbp、触摸、自检 |
| `cmd_analyze.c` | 839 | disasm / watch / aob_resolve / module_base / calc_offset / pointer_* |
| `main.c` | 971 | dispatch（四道闸门）+ 连接生命周期 + 通道自愈重连线程 + 参数解析 |
| `cmd_search.c` | 892 | 搜索域 handler + 结果集 save/load/refresh + 过滤 |
| `cmd_mem.c` | 755 | 读写 / 冻结 / 暂停恢复 / dump-restore 的 handler 薄壳 |
| `watch.c` | 576 | 硬件断点监视（perf_event 路径 + ptrace 兜底）+ 命中 enrich |
| `dump.c` | 546 | 区域快照纯函数层：32B 头、流式 FNV、分块循环、diff 状态机 |
| `process.c` | 487 | 进程枚举、maps 解析与 4 槽缓存、`process_starttime()` |
| `cmd_view.c` | 356 | 结构化查看内存 / 符号解析 / 指针链 |
| `cmd_proc.c` | 327 | 会话域（attach/detach/session_guard） |
| `freeze.c` | 409 | 冻结注册表 + 100ms 全量重写 + pid 复用守卫 |
| `elfsym.c` | 260 | ELF `.dynsym`/`.symtab` 最近符号（有界读取） |
| `wire_io.c` | 246 | 出站帧 + 分片 + 全局发送锁 + frag 注册表 |
| `screen.c` | 237 | screencap raw → ROI 灰度降采样（不做 OCR） |
| `wire_auth.c` | 146 | 常量时间比较、临时密钥落盘、AUTH |
| `cmd_shell.c` | 208 | 白名单 argv 直执行（fork+execvp，双超时） |
| `cmd_status.c` | 156 | kernel_status / device_info / module_unhide / 快速通道 |
| `ko_version.c` | 115 | 版本族匹配、KO 文件名版本提取 |
| `disasm.c` | 87 | Capstone ARM64 封装 + 注释启发式 |
| `cmd_touch.c` | 85 | 触摸域 handler（驱动已实现，见 TOUCH.md） |
| 头文件 11 个 | 1,444 | `search.h` 296 / `agentd_internal.h` 242 / `driver.h` 232 / `dump.h` 138 / `watch.h` 145 / 其余 6 个（314） |

`agentd_internal.h` 是跨文件声明的唯一来源，新增 handler 只在这里声明。

### 内核侧 `ko/`（41 文件 / 10,261 行）

下表只列主要文件，全量文件数与行数以 §2 为准。

| 目录 | 文件 | 行数 | 职责 |
|---|---|---:|---|
| `rw_driver/` | `rw_driver.c` | 1093 | 命令分发、页表遍历读物理内存 |
| | `memko_touch.c` | 295 | 复用真实触屏 input_dev 注入触摸事件 |
| | `proc_maps.h` | 312 | VMA 遍历（单一实现）、maps 输出；19 份历史版本已归档到 `ko/legacy/` |
| | `phy_mem.h` | 386 | 页表项权限判断与虚拟地址→物理地址换算 |
| | `phy_mem_fast.h` | 378 | 连续物理页直读/直写（_fast 变体，CONFIG_ENABLE_FAST_PHYMEM 分段） |
| | `phy_mem_auto_offset.h` | 152 | 物理地址自动偏移换算（pgd_offset 重定义） |
| | `anon_channel.h` + `anon_ring.h` | 654 | 匿名 inode 通道、mmap 共享环 |
| | `hide_procfs_dir.h` + `cfi_bypass.h` | 686 | 隐蔽性（`kallsyms_lookup_api.h` 只在 brk 侧） |
| `brk_driver/` | `brk_driver.c` | 1471 | perf_event 断点、多槽位、step-over、命中缓冲 |
| | `brk_proc.c` | 722 | proc 前端与命令分发 |
| | `anon_channel.h` + `cvector.h` + `arm64_register_helper.h` | 845 | 通道、动态数组、寄存器 |
| | `hide_procfs_dir.h` + `cfi_bypass.h` + `anti_ptrace_detection.h` + `kallsyms_lookup_api.h` | 892 | 隐蔽性 |

`ko/rw-driver` 与 `ko/brk-driver` 是驱动源码的唯一可编辑处（事实源），`build_ko.sh` 直接读它们。
`build/rwProcMem33/` 已冻结废弃、不可编辑；`check_ko_src_sync.py` 不再做两边对账，
只对照冻结基线 `scripts/ko_retired_baseline.json` 抓"改了废弃目录"。

## 5. 工具面（63 个）

数字以 `check_dispatch_consistency.py` 输出为准（当前 schema 63 / session 63）。

| 分组 | 数量 | 工具 |
|---|---:|---|
| 进程/会话 | 7 | list_processes, attach, detach, target_info, module_list, pause, resume |
| 搜索/结果集 | 18 | search, search_unknown_init, search_refine, search_undo, filter_results, screen_diff, screen_watch_refine, search_range, result_count, get_results, clear_results, results_save, results_load, results_refresh, region_dump, region_restore, dump_list, region_diff |
| 读写/冻结 | 11 | read, read_bytes, hex_dump, view_memory, write, set_results, freeze, unfreeze, freeze_results, freeze_save, freeze_load |
| 地址解析 | 7 | module_base, calc_offset, aob_resolve, pointer_scan, pointer_chain, pointer_path, resolve_symbol |
| 内核/驱动 | 3 | self_test, kernel_status, module_unhide |
| 硬件断点 | 4 | watch_set, watch_poll, watch_inject, watch_clear |
| 反汇编 | 1 | disassemble |
| 设备/系统 | 3 | status, shell, device_info |
| 标注（PC 本地） | 5 | annotate_add, annotate_list, annotate_get, annotate_remove, annotate_context |
| 虚拟触摸 | 2 | ghost_tap, ghost_swipe |
| UI 联动（PC 本地） | 2 | context, ui_command |

63 个工具里 7 个不碰设备（标注 5 + `status` + `ui_command`），56 个下发到 agentd。
`context` 单列：主体读 `build/gg-shared/context.json`，末尾**尽力**发一次
`RESULT_COUNT` 取设备实时结果数，失败不影响返回 —— 算半本地，计入下发侧。

**wire 枚举 57 条命令值**（不含哨兵 `GGCMD_MAX`），其中 5 条是已删占位
（`LOAD_GG`、`CORE_VERSIONS`、`SUBSCRIBE_EVENTS`、`UNSUBSCRIBE_EVENTS`、`RELAY_EVENT`），
有效 52 条。拆开算：**工具 handler 发出 49 条**；`AUTH` 1 条由连接层握手用
（`server/device/agent_client.cpp`，不在任何 handler 里）；剩 2 条 PC 侧完全不发 ——
`PING`（设备侧心跳，也是 `main.c` 里唯一允许未认证通过的闸门；PC 侧靠 TCP 连接状态判存活）
与 `HEX_DUMP`（设备侧仍有 case，`read_bytes` 已改走 `READ_BYTES`，历史入口保留）。

56 个下发工具共引用 49 条不同命令。数字不完全相等，是两种关系同时存在：

| 关系 | 工具 | 命令 |
|---|---|---|
| 四工具共一条 | `watch_set` / `watch_poll` / `watch_inject` / `watch_clear` | `WATCH` |
| 两工具共一条 | `read_bytes` / `hex_dump` | `READ_BYTES` |
| 两工具共一条 | `search_refine` / `search_undo` | `SEARCH_REFINE`（`op=undo`） |
| 两工具共一条 | `result_count` / `context` | `RESULT_COUNT` |
| 两工具共一条 | `screen_diff` / `screen_watch_refine` | `SCREENSHOT_ROI` |
| 一工具发两条 | `screen_watch_refine` | `SCREENSHOT_ROI` + `SEARCH_REFINE`（先截屏再精炼） |

上表不是读代码凭印象列的：由 `server/session.cpp` 的 handler 函数体逐个提取 `GGCMD_*`
得到。`check_dispatch_consistency.py` 只保证"schema 与 session 表一一对应"，不管工具与
命令的映射，所以改工具后要重算这张表。

## 6. 驱动命令（`agentd/driver.h`，`check_kernel_cmd_sync.py` 三方核对）

命令码不是连续编号，是**质数序列**。理由两条：删掉的号位不复用（历史上 15/16 释放过），
跳号让日志里的 `cmd=53` 一眼能认出是触摸而不是"第 53 个随便什么"。

内存模块 `MC_*` 共 16 条，全部有 `case` 实现（`ko/rw-driver/rw_driver.c`）：

| 码 | 命令 | 用途 |
|---:|---|---|
| 3 | `MC_INIT_DEVICE_INFO` | 设备信息握手 |
| 5 | `MC_OPEN_PROCESS` | attach 目标进程 |
| 7 | `MC_READ_PROCESS_MEMORY` | 页表遍历读 |
| 11 | `MC_WRITE_PROCESS_MEMORY` | 页表遍历写 |
| 13 | `MC_CLOSE_PROCESS` | 释放目标 |
| 17 | `MC_MAPS_COUNT` | VMA 数量 |
| 19 | `MC_MAPS_LIST` | VMA 列表 |
| 23 | `MC_ADDR_PHY` | 虚拟地址 → 物理 |
| 29 | `MC_PID_LIST` | 进程枚举 |
| 31 | `MC_RSS` | 常驻内存统计 |
| 37 | `MC_CMDLINE_ADDR` | cmdline 读取 |
| 41 | `MC_HIDE_MODULE` | 摘出 module 链表 |
| 43 | `MC_ANON_GET_FD` | 装匿名 inode fd |
| 47 | `MC_UNHIDE_MODULE` | 放回链表（免重启换 KO 用） |
| 53 | `MC_TOUCH_TAP` | 触摸点击 |
| 59 | `MC_TOUCH_SWIPE` | 触摸滑动 |

断点模块 `BC_*` 共 15 条，全部有 `case` 实现（`ko/brk-driver/brk_driver.c`）：

| 码 | 命令 | 用途 |
|---:|---|---|
| 2 | `BC_OPEN_PROCESS` | attach |
| 3 | `BC_CLOSE_PROCESS` | 释放 |
| 5 | `BC_NUM_BRPS` | 可用读断点数 |
| 7 | `BC_NUM_WRPS` | 可用写断点数 |
| 11 | `BC_INST_HWBP` | 装断点 |
| 13 | `BC_UNINST_HWBP` | 摘断点 |
| 17 | `BC_SUSPEND_HWBP` | 整组暂停 |
| 19 | `BC_RESUME_HWBP` | 整组恢复 |
| 23 | `BC_HIT_COUNT` | 命中计数 |
| 29 | `BC_HIT_DETAIL` | 命中详情 |
| 31 | `BC_SET_HOOK_PC` | 命中后跳转地址 |
| 37 | `BC_HIDE_MODULE` | 隐藏 |
| 41 | `BC_UNHIDE_MODULE` | 取消隐藏 |
| 43 | `BC_ANON_GET_FD` | 匿名 fd |
| 47 | `BC_CLEAR_HIT_BUF` | 清命中缓冲 |

三方必须逐项一致：`ko/rw-driver/rw_driver.h`、`ko/brk-driver/brk_driver.h`、
`agentd/driver.h`。`check_kernel_cmd_sync.py` 比对的是**这三处**，不比对本表 ——
所以本表写错护栏不会红，只能靠人。2026-12-06 就漂过一次（当时这里还写着
`RWPROC_CMD_*` 1–16、`GGTOUCH_TAP`、实现 14 条），已按代码重写。

历史号位不复用：`13` 曾是 `INST_PROCESS_HWBP_ALL`（驱动侧返回 `-EOPNOTSUPP`，原因见
`AGENTS.driver.md` §5），该命令已删除，号位现归 `BC_UNINST_HWBP`；`SET_PROCESS_ROOT`
同理撤销后不留空号。

## 7. 构建与验证（怎么取数）

| 能力 | 状态 | 命令 |
|---|---|---|
| PC 编译 | ✅ | `scripts\build_pc.bat` |
| agentd 编译 | ✅ | `scripts\build_ndk.bat`（NDK r30 + capstone 5.0.1，`-Wall` 零告警） |
| KO 编译 | ✅ | `scripts\build_ko.bat all`（WSL + 设备 config + 16 项布局 assert） |
| PC 单测 | ✅ | `tests\unit\run_tests.bat`，22 个源 / 5,165 行 |
| 结构护栏 | ✅ | 20 道，挂在 `run_tests.bat`，任一失败即退出 |
| 快速预检 | ✅ | `scripts\check_fast.ps1`：秒级复跑上面那批 Python 护栏（不编译 C），清单与 `run_tests.bat` 强制同步；`-FixDocs` 机械对齐 PROJECT_MAP 数字并复核 |
| 单测单跑 | ✅ | `scripts\run_one_test.ps1 <测试名>`：gcc 命令从 `run_tests.bat` 解析（flags 不漂移），退出码按 32 位解码，`-Diagnose` 以 `-g -O0` 重编译并给 gdb 回溯 |
| 真机集成 | ✅ | `tests\integration\run_itest.ps1` |
| 隐蔽性自检 | ✅ | `scripts\check_stealth.sh`（当前 30 项，随 ko 包数量浮动） |
| 性能基准 | ✅ | `scripts\benchmark.bat` 转调 `tests\bench\bench_mcp.py`（端到端延迟）；模糊 refine 用 `tests\bench\bench_fuzzy.py`。冻结/指针链类指标仍未测 |
| MCP 冒烟 | ✅ | `tests\regression\test_stdio_smoke.py` |

工具数取 `python tests\unit\check_dispatch_consistency.py` 的输出；命令数取
`shared/wire_protocol.h` 的枚举（去掉哨兵与占位）。

当前产物：`memko-mcp.exe`、`memko-ui.exe`、`memko-agentd`（ELF64 AArch64 PIE，
仅 NEEDED `libc.so`/`libdl.so`）、
`build/ko_built/rw-driver_6.12.69-android16-6-4k.ko`（64,896 B）、
`brk-driver_6.12.69-android16-6-4k.ko`（70,768 B）。

## 8. 测试覆盖

**unit**（22 个源，21 个可执行 + 1 个仅语法检查 `test_wire_posix_syntax`）：`test_wire`（头布局）、
`test_wire_io`（真 socket 假 agentd，验失败语义 d1–d3）、`test_wire_malformed`、
`test_session`、`test_tool_payloads`（真 `call_tool` → 假 agentd）、`test_net_guard`、
`test_protocol`、`test_results_page`、`test_search`、`test_aob`、`test_parallel`、
`test_process_maps`、`test_freeze`、`test_dump`、`test_watch`、`test_elfsym`、
`test_version`、`test_shell_security`、`test_async_runner`、`test_read_run`（读段状态机前缀记账）。

**结构护栏 20 道**：工具表一致、kernel-only、rwproc 锁内拷贝、内核读写锁逐条
return 配平（`tests\unit\check_kernel_lock_balance.py`）、日志不带密钥变量
（`tests\unit\check_stderr_secrets.py`）、ko 分配后判空
（`tests\unit\check_kmalloc_null.py`）、hwbp detail buf_size、
标量命令不走 `call_ex`、工具参数双向覆盖、驱动命令码三方同步、驱动 key 明文、
ko 废弃目录改动（`scripts\check_ko_src_sync.py`）、stale 引用（`scripts\check_stale_refs.py`）、本文件的数字断言、
编码规则（`scripts\check_code_rules.py`，走基线棘轮）
（`tests\unit\check_doc_numbers.py`）、wire 命令码三方一致
（`tests\unit\check_wire_dispatch.py`：`wire_protocol.h` 定义 / `server/` 发出 /
`agentd/` 的 case）、工具名引用一致（`tests\unit\check_tool_refs.py`：`schema.cpp`
权威 vs 全仓带引号的工具名）、界面导出清单（`tests\unit\check_ui_exports.py`：每个导出有原型与非静态定义，且不漏清单外的非静态函数）。

**integration**：`itest.c`（真机 + root）+ `hwbp_smoke` + `lat_probe`。
**regression**：`test_api.bat`、`test_stdio_smoke.py`。

## 9. 已知债务

| 项 | 状态 |
|---|---|
| 单帧 1MiB / 重组 8MiB | 硬上限，`get_results` 10000 条约 510–740KB |
| wire 负载混淆 | 滚动 XOR，seed 固定 `0xA5`，是混淆不是加密 |
| 读路径 `force` | `is_force_read`（`rw_driver.c:223`，参数 `param3==1`）永久禁用，本机内核 panic。**与 insmod `force=1`（`:786` 强占锁，在用）同名不同物**，别混 |
| 冻结容量 | 256 槽 / 100ms 全量重写，与搜索共用 `g_rwproc_mtx` |
| 多客户端共享结果集 | `g_eng` 单例，PC 端会话锁串行化整次调用 |
| KO 源码事实源 | 只有 `ko/` 可编辑；`build/rwProcMem33/` 已冻结废弃，改它会被护栏拦下 |
| pagemap 驻留筛选 | 只真机生效，Windows 单测走 fallback 分支 |
| 硬件断点 | 6 槽、16 句柄、1024 命中上限；agentd 层 bp fd 单值，多客户端共享 |
| 32 位目标 | 不支持，attach 直接 `GGERR_ARCH_UNSUPPORTED` |
| `memko_pointer_path` | 已真机验证（`pubgmhd` / `libUE4.so`，`depth=2` 出 11 条链、0.6–0.7s），噪声未做多次采样统计 |
| 基准测试 | 端到端延迟可跑（`benchmark.bat` → `tests\bench\bench_mcp.py`），基线见 `BENCH.md`；搜索/冻结/指针链类指标从未测（无稳定靶子） |

## 10. 推进顺序

1. 真机 itest 保持绿——设备端改动没跑 itest 就不算完成。
2. 靶场回归：真实用例比扩功能更容易暴露问题。
3. 指针链多次采样统计：`pointer_path` 已跑通（11 条链、0.6–0.7s），但只有单次观测。
   要做 20 次采样给 p50/p95，否则"快"是个感觉不是数据。
4. wire 头显式编解码（两端同步改，收益小于前三项）。
