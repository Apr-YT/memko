# 命名审计

本仓库的命名是四代叠加出来的：上游 afei 的 `rwProcMem33` / `hwBreakpointProc_module`、
自研时期的 `rwNova`、改名后的 `rw-driver` / `brk-driver`、以及产品名 `memko-mcp`。
每一代都留在文件系统里，所以同一个东西常有四个名字，不同东西常共用一个名字。

本文只做两件事：列出对不上的地方，给出可执行的改法。共 42 条，分五层。
数值口径见 [PROJECT_MAP.md](PROJECT_MAP.md)。

---

## 0. 摘要

| 级别 | 含义 | 条目 |
|---|---|---|
| A 类 | 名字与内容直接矛盾，读代码会走错模块 | D1、D3、B1、B4、B5、C3 |
| B 类 | 同一概念多名 / 同一名多概念 | A1、A2、A5、A6、B16、C1、C2、D11、D14 |
| C 类 | 分类与所在目录不符 | A3、A4、B13、B14、B15 |
| D 类 | 风格不统一，不影响正确性 | D5、D8、D9、D13 |

改动分四波，见 §6。**对外契约（63 个工具名、56 个命令值）只在第 4 波动，且加别名不改值。**

> 第 0、1、2 波已落地。下文 §1–§4 各条按**审计时的原状**描述（保留问题现场便于对照），
> 已改的写在对应小节开头，改后名字的完整表在 §6。

---

## 1. 目录层

### A1. 断点模块挂在内存模块的旧项目名下面（已改）

```
原  ko/rwProcMem33/rwProcMem33Module/rw_driver/        → rw-driver.ko
    ko/rwProcMem33/hwBreakpointProcModule/brk_driver/  → brk-driver.ko
现  ko/rw-driver/                                       → rw-driver.ko
    ko/brk-driver/                                      → brk-driver.ko
```

两个平级的驱动，一个嵌在另一个的旧项目名里，中间还夹了一层与目录同名的 `rwProcMem33Module`。
读的人第一反应是"断点是内存模块的子模块"，实际完全独立。

**落地情况**：`check_ko_src_sync.py` / `sync_ko_src.py` 原来靠"相对路径相同"遍历两棵树配对，
快照拆平后两边不再同构，改成显式 `PAIRS` 表（`rw-driver` ↔ `rwProcMem33Module/rw_driver`，
`brk-driver` ↔ `hwBreakpointProcModule/brk_driver`）。顺带一个好处：护栏不再去比上游那 142 个
示例文件，覆盖范围从 182 个降到 40 个，正是参与构建的那份源码。

`build_ko.sh` 的 `dir)` 现指 `ko/rw-driver` / `ko/brk-driver`（ko/ 是唯一事实源），
`mksrc` 取驱动 Makefile；构建落在 `build/ko_work/`，产物落 `build/ko_built/`
（见 `AGENTS.md` 约定）。`build/rwProcMem33/` 已冻结废弃，不再被构建链引用。

### A2. 上游项目名占着目录名（已改）

`rwProcMem33` 是 afei 的项目名，仓库里还有五个回响：`ko/rwProcMem33/docs-afei/`（3 篇上游文档）、
`ko/rwProcMem33/tools/`、文件名 `docs/archive/RWPROC33_PORTING.md` 与
`docs/archive/audit/RWPROC33_2026-10-22.md`、脚本 `scripts/99-rwnova.sh`（已改 `ko-boot.sh`）、
代码前缀 `rwproc_`（第 4 波）。

**落地情况**：上游的东西全部归到 `ko/upstream/`（`docs-afei/`、`tools/`、README、
AFEI_CHANGES.md、7 个示例工程），目录名已不含项目名。`docs/archive/` 的两个文件名不动
——那是历史留档，改名反而丢了对照价值。

**2026-12-06 起目录已归档为 `ko/upstream.tar.gz`**（953 KB → 117 KB，148 文件）。它不进
构建、不比对，唯一作用是反汇编对照，而目录形态会让每次 `grep` 都多命中一份同名函数。
解压即还原：`tar -xzf ko/upstream.tar.gz -C ko`。

### A3. UI 放在工具脚本目录里

`tools/memko-ui/` 2,538 行、两个文件，是产品组件（AI 与人的共享操作界面），却和 20 个一次性
逆向脚本平铺在同一层。`PROJECT_MAP` 已经把它单列为独立进程，目录没跟上。

**方案**：移到 `ui/`。`scripts/build_ui.bat`、`scripts/start_ui.bat` 的路径跟改。

### A4. `tools/` 混装产品库与一次性脚本

`tools/ggghost.py` 是 Python 客户端库（被 `hillclimb_coin.py` 等任务脚本 import），
其余是探索性脚本（`cf_*` 7 个、`pandora_*`、`xor_search`、`ptrscan`、`crop_png` 一类）。

**方案**：`tools/` 只留脚本；客户端库移到 `client/python/gg_client.py`；探针类移到 `tools/probe/`。

### A5. `docs/audit/` 与 `docs/archive/audit/` 同名两级

前者 1 个文件（12-01 核心模块边界审查），后者 6 个文件（10 月的审计留档）。

**方案**：`docs/audit/` 保留为"仍然有效的审查结论"，`docs/archive/audit/` 改名
`docs/archive/audit-2026-10/`，让时间维度写在目录名上。

### A6. `ko/` 快照里 75% 是上游示例程序（已改）

`git ls-files ko/` 共 190 个文件，其中 142 个属于 `testKo` / `testCEServer` / `testDumpMem`
（104 个文件、628K）/ `testMemSearch` / `testHwBp` / `testHwBpClient` / `testHwBpServer`。
这些都不参与 `rw-driver.ko` / `brk-driver.ko` 的构建。

**落地情况**：全部移到 `ko/upstream/`（2026-12-06 归档为 `ko/upstream.tar.gz`），与
`ko/rw-driver`（23 文件）/ `ko/brk-driver`（17 文件）
分开。副作用是 `check_ko_src_sync.py` 改为只比那两个目录，文件数从 182 降到 40
——不再把示例程序的改动当成源码漂移。

---

## 2. 文件层

### B1. `server/proxy-server.cpp` 名不副实（A 类）

60 行，内容是：

```cpp
svr.Post("/api/tools/call", [](const Request&, Response& res) {
    res.set_content(R"({"success":true,"data":"simulated"})", "application/json");
});
svr.set_mount_point("/", "../web");
```

它不转发任何东西，工具调用返回 `"simulated"`，挂载的 `../web` 目录不存在。
不参与 `build_pc.bat`，只被 `build_proxy.bat` / `start_proxy.bat` 两个脚本引用。

**方案**：删 `server/proxy-server.cpp`、`scripts/build_proxy.bat`、`scripts/start_proxy.bat`，
以及 `aoci.code.txt` 里对应的三条登记。**这是删代码，需要确认。**

### B2. `server/session.cpp` 1,478 行 = 63 个工具实现（A 类）

名字是"会话"，内容是全部工具。`Session` 类只占 120 行（构造、`ok`/`fail`、`device_call`、
`norm_*` 四个归一化、`screen_frame_*`），剩下 1,350 行是 `tool_*` 函数。

**方案**：`server/tools/{proc,search,results,mem,freeze,dump,pointer,watch,disasm,annotate,ui}.cpp`，
`session.cpp` 只留生命周期与 `device_call`。工具表 `TOOLS[]` 留在 `session.cpp`（它是对外名字的
单一事实源，`check_dispatch_consistency.py` 靠它解析）。

### B3. `server/device/wire.cpp` 与 `shared/wire_protocol.h` 撞概念

`wire.h` 里的主角是 `AgentClient`（连接、帧、重连、`CallOutcome` 七态），协议定义在
`shared/wire_protocol.h`。同一个词指两个东西。

**方案**：`device/agent_client.{h,cpp}`。

### B4. `agentd/cmd_proc.c` 装的是会话状态（A 类）

```
h_attach  h_detach  session_drop  session_guard  resolve_pid  h_target_info  h_module_list  parse_vt
```

`attach`/`detach`/会话守卫/pid 解析都在里面，而仓库里没有 `session.c`。会话生命周期是
`DESIGN.md` 里单独一节讲的东西，代码里却挂在 "proc" 名下。

**方案**：拆 `agentd/session.c`（attach/detach/guard/drop/resolve_pid/parse_vt），
`cmd_proc.c` 只留 `h_list_processes`、`h_target_info`、`h_module_list`。

### B5. `agentd/cmd_analyze.c` 装七个互不相关的域（A 类）

```
h_disassemble  h_watch  h_module_base  h_calc_offset  h_pointer_scan  h_pointer_path  h_aob_resolve
```

其中 `h_watch` 与 `watch.c`（断点运行时）分家；`h_module_base`/`h_calc_offset` 属于模块/地址域；
`h_disassemble` 属于反汇编域。

**方案**：`cmd_pointer.c`（pointer_scan/path、aob_resolve、calc_offset）、`cmd_disasm.c`（disassemble）、
`h_watch` 挪进 `watch.c`（它与 `watch_*` 运行时共享状态，本来就该在一起）。

### B6. `agentd/cmd_mem.c` 装 freeze 与 SIGSTOP（A 类）

`h_read`、`h_read_bytes`、`h_write`、`h_freeze`、`h_unfreeze`、`h_freeze_results`、
`h_pause_resume`、`h_freeze_save/load`、`h_region_dump`。`pause/resume` 是给目标发 `SIGSTOP`/`SIGCONT`，
与内存无关；`freeze` 已有独立的 `freeze.c`（301 行，含序列化与后台线程）。

**方案**：`cmd_mem.c` 只留 read/write/read_bytes；freeze 系列挪 `cmd_freeze.c`；
`h_pause_resume` 挪 `session.c`（它是进程状态操作）。

### B7. `agentd/cmd_status.c` 里藏着隐蔽性操作

`h_kernel_status`、`h_device_info` 是查询，`h_module_unhide` 是对内核链表摘链的写操作。

**方案**：`module_unhide` 挪到 `cmd_stealth.c` 或并入 `driver.c` 的模块管理入口。

### B8. `agentd/version.c` 名字太泛

只有三个函数：`version_parse`、`version_match_family`、`version_from_ko_name`，
做的是 KO 版本字符串（vermagic）解析与匹配，供 `driver.c` 选模块文件用。

**方案**：`ko_version.c`。

### B9. `agentd/engine_internal.h` 声明引擎，但引擎在 `main.c`

`gg_engine_t g_eng` 定义在 `main.c:45`，没有 `engine.c`。头文件里还留着三个空宏：

```c
/* ---------------- 事件广播遗留覆写（已删除，AI 主力走 pull） ---------------- */
#define EVENT_RESULTS_UPDATE()          ((void)0)
#define EVENT_SESSION_CHANGE(s, p, n)   ((void)0)
#define EVENT_WATCH_HIT(h)              ((void)0)
```

**方案**：两条路。要么把 `g_eng` 与 dispatch 表挪进 `engine.c`，`main.c` 只剩参数解析与线程
（748 → ~200 行）；要么把文件改名 `agentd_internal.h`，承认它只是"跨翻译单元的共享声明"，
顺手删三个空宏。推荐后者，成本低且不动逻辑。

### B10. `agentd/search.c` 2,014 行

搜索、结果集、分页、序列化、undo 栈、模糊物化全在一起。是仓库最大的单文件。

**方案**：`results.c` 接收结果集结构、分页窗口、`results_save/load` 的序列化与两个 undo 栈。

### B11. `agentd/dump.c` 里的 diff 是独立关注点

`gg_diff_begin/feed/finish` 三件套（区间比较 + 合并阈值）与 dump/restore 无耦合。

**方案**：`diff.c`。

### B12. `tests/unit/wtest.cpp` 是诊断工具，不是单测

自述"PC 端 wire 协议测试工具（诊断用）"，用 `wtest.exe <cmd1> <cmd2>` 手工跑，
不被 `run_tests.bat` 执行。名字又与 `test_wire.cpp`、`test_wire_io.cpp`、
`test_wire_malformed.cpp` 撞在同一个前缀上。

**方案**：挪 `tools/wire_cli.cpp`，产物 `wire_cli.exe`。

### B13. `scripts/` 里四个 KO 构建入口

`build_ko.sh`（新：`all` / `release`）、`build_hwbp_ko.sh`、`build_rwproc_ko.sh`（旧：按模块名）、
`build_ko.bat`。旧的两个名字里带着已废弃的模块名。

**方案**：删两个旧 `.sh`；`build_ko.bat` 保留为 Windows 包装（它调 WSL 里的 `build_ko.sh`）。

### B14. 校验脚本两套前缀、同一职责

`scripts/check_ko_shared.py`、`check_ko_src_sync.py`、`check_stealth.sh` 与
`tests/unit/check_{dispatch_consistency,hwbp_detail,kernel_cmd_sync,kernel_only,key_plaintext,rwproc_locking,scalar_cmd,tool_params}.py`
是同一类东西（结构不变量护栏），分居两处。

**方案**：全部归 `tests/unit/check_*.py`，`scripts/` 里只留构建期必需（需要 NDK / WSL 环境的，
如 `check_ko_shared.py` 读两棵源码树，可留在 `scripts/check/`）。`run_tests.bat` 里按环境可用性跳过。

### B15. 测试入口两个

`scripts/test_all.bat` 与 `tests/unit/run_tests.bat`。

**方案**：保留 `tests/run_all.bat`，`scripts/test_all.bat` 改成一行转发。

### B16. 部署脚本还在清理四代旧名产物

`scripts/deploy.ps1` 里有四段只为了兜底的删除：

```powershell
Remove-Item "$Stage\ko\hwBreakpointProc_*.ko"
Remove-Item "$Stage\ko\rwNova_*.ko"
Remove-Item "$Stage\ko\rwProcMem_*.ko"
Remove-Item "$Stage\ko\rwNova33*.ko"
```

这些产物已经不存在（`build/ko/` 现在只有 `rw-driver.ko` / `brk-driver.ko`），
留着它们等于把四代名字写进构建系统的常量里，后来的人会以为还存在这些文件。

**方案**：删四段，`$Stage\ko` 只认两个新名。

---

## 3. 配置与常量

### C1. `gg-ghost` 一个名指三个东西

| 指 | 在哪 |
|---|---|
| 产品（MCP 服务器） | `memko-mcp.exe`、`configs/server.json` |
| 未实现的触摸模块 | `GGCMD_GHOST_TAP/SWIPE`、`memko_ghost_tap/swipe`、`docs/engineering/GG-GHOST.md` |
| 仓库名 | `memko` |

**方案**：产品层用 `memko-mcp`（`configs/server.json`、`server.example.json`）；
仓库名 `memko`；触摸域改名 `touch`（`GGCMD_TOUCH_TAP`、`gg_touch_tap`）；
`GG-GHOST.md` 改名 `TOUCH.md`。命令值与工具名的改动放到第 4 波。

**大小写**：Windows 目录用 `Memko` / `Memko-assets`；二进制、命令、远端 URL 一律
小写（`memko-mcp.exe`、`gitee.com/wei-yetao/memko`）；工具名与 wire 前缀小写
（`memko_*`）。文档里指代这个项目时写 `Memko`。同一个词的几种写法不是几个东西，
但每一层各自的写法是固定的——别在命令里写 `Memko-mcp.exe`，也别在路径里写小写目录名。

### C2. `configs/agentd.local.conf` 的键名

```conf
NK_MEM=<32 位十六进制，见本地 configs/agentd.local.conf>
NK_BRK=<同上>
```

`NK` 无解释（node key？）。`99-rwnova.sh` 头部还写着"旧名 `RWPROC_MEM_KEY` / `RWPROC_BP_KEY`
仍被识别"——同一个东西三代键名。

**方案**：`GG_MEM_KEY` / `GG_BRK_KEY`，保留两代旧名兼容（`driver_init_rwproc` 读环境变量时
按新→旧顺序找），并在 `AGENTS.agentd.md` 的密钥一节登记为"三处同步"的第 4 处。

#### C2.1 代价实例：`check_key_plaintext.py` 因此静默失效

`tests/unit/check_key_plaintext.py` 的 `CONF_NAMES` 曾只认 `RWPROC_MEM_KEY` / `RWPROC_BP_KEY`。
`48f41cb` 把键名迁到 `NK_MEM` / `NK_BRK` 之后，`load_keys` 一条都匹配不上，护栏降级成

```
SKIP: no driver key available
```

而 `run_tests.bat` 把 SKIP 当"无害"打过去，于是"仓库里有没有驱动 key 明文"这条检查
实际上不再执行——`run_tests.bat` 依然全绿。

**已修**：`CONF_NAMES` 补上 `NK_MEM` / `NK_BRK`（新名在前），复跑得
`OK: <N> tracked files scanned, 2 key(s) absent in plaintext`。

> 这里的 `<N>` 故意留成占位：它等于 `git ls-files` 的条目数，每加一个文件就变，
> 写死必然过期（这条审计里就因为写死了而反复对不上）。判断通过与否只看
> `2 key(s) absent`，不看 N。

这是本审计里最值得记住的一条：**改名失败不会报错，只会让守着那个名字的检查悄悄不再生效。**
所以 §8 验收里有一条"护栏的 SKIP 数必须是 0"。

### C3. 配置文件里整个 `ko` 块都是死配置（A 类）

```json
"ko": { "type": "rwproc", "dir": "/data/adb/vendor_security", "file": "",
        "version_pattern": "6.12.*", "strict": true, "dev_path": "", "qx_key": "" }
```

`server/main.cpp` 的 `load_config` 只读 14 个顶层键，**从不读 `ko` 对象**
（`grep '"ko"' server/main.cpp` 无命中）。KO 目录实际由 agentd 从 `/proc/self/exe`
取目录、由 `deploy.ps1` 与 `install_ko.sh` 决定。所以这七个键全部无效，其中
`type` 只有 `rwproc` 一个取值（`dev` / `qx` 后端已删），`dev_path`、`qx_key` 是那两个后端的残留。

**方案**：删整个 `ko` 块，示例配置同步。若以后要让 server 参与选 KO，键名叫
`ko_dir` / `ko_name` / `ko_ver_pattern`，并且必须真的在 `load_config` 里消费。

---

## 4. 代码标识符

### D1. `rwproc_` 前缀盖住了断点层（A 类，最严重）

驱动层有 49 个 `rwproc_*` 标识符、298 处引用。其中这些走的是 `brk-driver.ko`：

```
rwproc_bp_fd  rwproc_bp_anon_fd  rwproc_bp_key  rwproc_bp_count  rwproc_bp_ids  rwproc_bp_tids
rwproc_hwbp_probe  rwproc_hwbp_start  rwproc_hwbp_start_all  rwproc_hwbp_stop
rwproc_hwbp_get_hits  rwproc_hwbp_hit_item_t  rwproc_hwbp_regs_t
```

`rwproc` 是内存模块的旧名（`rw-driver.ko` 原名 `rwProcMem_module`）。给断点函数加这个前缀，
等于告诉读代码的人"它在内存模块里"。改驱动侧问题时按名字去找，会打开错误的 `.c`。

**方案**：

| 现在 | 改为 | 依据 |
|---|---|---|
| `rwproc_hwbp_*`、`rwproc_bp_*`、`rwproc_hwbp_*_t` | `bp_*` | 属于 `brk-driver.ko` |
| `rwproc_call`、`rwproc_call_ex`、`g_rwproc_buf`、`rwproc_ring*`、`g_rwproc_mtx` | `drv_io_*` | 通道层，两个模块共用 |
| `rwproc_attach`、`rwproc_open_process`、`rwproc_close_process`、`rwproc_read_mem`、`rwproc_write_mem`、`rwproc_module_unhide`、`rwproc_init_*` | `driver_*` | 对外 API，与已有的 `driver_read`/`driver_write` 合流 |

### D2. 同一层两套前缀，词汇表分不清哪套是对外 API

对外：`driver_init_rwproc`、`driver_read`、`driver_read_ex`、`driver_write`、`driver_write_force`、
`driver_close`、`driver_reconnect`、`driver_self_test`、`driver_state_str`、`driver_touch_tap/swipe`。
内部：`rwproc_attach`、`rwproc_open_process`、`rwproc_call`、`g_rwproc_buf`、`rwproc_ring_setup`。

`driver_init_rwproc` 一个名字里塞了两套。

**方案**：`driver_*` 定为唯一对外前缀，`drv_io_*` 为通道内部，`bp_*` 为断点。三个前缀，
一条边界，写进 `AGENTS.driver.md`。

### D3. `gg_driver_t` 的三个 KO 元信息字段全是错的（A 类）

| 字段 | 名字暗示 | 实际 | 问题 |
|---|---|---|---|
| `char ko_module[256]` | 模块名 | `snprintf(..., "%s-%d", "rw", 1)` → `"rw-1"` | 不是模块名，是个自造版本号 |
| `char ko_file[512]` | KO 文件路径 | 注释写"节点发现说明"，JSON 里序列化成 `drv_link` | 一名三写 |
| `char ko_version[64]` | 模块版本 | 硬编码 `"rw-driver/v1"` | 不是读出来的 |

**方案**：`ko_name`（`"rw-driver"` / `"brk-driver"`）、`ko_state`（`attached` / `degraded` / `closed`）、
`ko_ver`（从模块 vermagic 真读，读不到置空）。JSON 键统一前缀 `ko_`，`drv_link` 改成 `ko_detail`
并在 `AGENTS.server.md` 里注明这是给 AI 看的自然语言说明。

### D4. `rwproc_request_t` 与 `MC_` / `BC_`（A 类）

33 字节的驱动请求头叫 `rwproc_request_t`，带旧模块名。两套命令枚举是**匿名 enum**，
前缀 `MC_` / `BC_` 在仓库任何地方都没有解释（MemCommand？BreakpointCommand？）。

**方案**：`gg_drv_req_t`；`enum gg_mem_cmd { GG_MEM_OPEN_PROCESS = 5, ... }`、
`enum gg_bp_cmd { GG_BP_OPEN_PROCESS = 2, ... }`。

**代价**：这三个头文件（`agentd/driver.h`、`rw_driver.h`、`brk_driver.h`）三方同步，
`tests/unit/check_kernel_cmd_sync.py` 按名字比对，改名必须同批改并重编两个 `.ko`。
**建议单独一个提交，不与其他改名混。**

### D5. `_ex` 与 `_force` 后缀不是一类意思

`driver_read_ex(..., flags)` 是"带选项"，`driver_write_force(...)` 是"绕过脏页写保护"。
两个后缀读起来像同类，语义无关联。

**方案**：`driver_read_flags` / `driver_write_dirty`。

### D6. handler 签名有唯一例外

全部 handler 是 `void h_x(int fd, uint32_t seq, cJSON *p)`，只有
`h_read_bytes(int fd, uint16_t cmd, uint32_t seq, cJSON *p)` 多一个 `cmd`——因为 `HEX_DUMP`
复用它的实现、只回填不同的命令码。dispatch 因此有两行特例：

```c
case GGCMD_READ_BYTES:  h_read_bytes(fd, h->cmd, seq, p); break;
case GGCMD_HEX_DUMP:    h_read_bytes(fd, h->cmd, seq, p); break;  /* 同 READ_BYTES，仅 cmd 回填不同 */
```

**方案**：`h_read_bytes` 内部用 `g_cur_cmd` 取当前命令（本来就是单线程 dispatch），签名回归统一；
或加 `h_hex_dump` 薄包一层。

### D7. dispatch 表里四个命令写了两遍

`GGCMD_PING`（311 快速路径、332 普通路径）、`GGCMD_KERNEL_STATUS`、`GGCMD_LIST_PROCESSES`、
`GGCMD_DEVICE_INFO` 都有两个 `case`。快速路径是为了在搜索进行中无锁读取状态，但代价是
"哪些命令有快路径"分散在两层判断里。

**方案**：`static const uint16_t kFastCmds[] = {...}` + 一个循环判定，`case` 表只留一份。

### D8. wire 命令名自相矛盾（D 类，只补文档）

- 四个"读"：`READ`（按类型数组）、`READ_BYTES`（原始字节）、`HEX_DUMP`（与 READ_BYTES 同实现）、
  `VIEW_MEMORY`（结构化元素列表）。名字看不出差别。
- 动词位置混排：`GET_RESULTS` / `SET_RESULTS` / `CLEAR_RESULTS` / `RESULT_COUNT` 是动词在前，
  `RESULTS_SAVE` / `RESULTS_LOAD` / `RESULTS_REFRESH` 是名词在前。
- `LOAD_GG`：`GG` 指已删除的核心注入链路，现在只是占位。
- `PAUSE` / `RESUME`：暂停的是目标进程（`SIGSTOP`），名字看不出。
- 七个"算地址"：`MODULE_BASE`、`CALC_OFFSET`、`AOB_RESOLVE`、`RESOLVE_SYMBOL`、
  `POINTER_SCAN`、`POINTER_CHAIN`、`POINTER_PATH`，没有共同词根。

**方案**：**枚举值一个都不改**（已部署到设备，`GGCMD_` 值就是 wire 契约）。在
`shared/wire_protocol.h` 的每个枚举项后补一行"域/动作"注释，另建
`docs/reference/WIRE_COMMANDS.md` 做 56 行对照表（值、域、动作、等价工具名、是否占位）。
新增命令一律 `<域>_<动作>` 两段式。

### D9. 63 个工具名动词位置约各半（D 类，改要一次到位）

动词在前：`memko_get_results`、`memko_set_results`、`memko_clear_results`、`memko_list_processes`、
`memko_read`、`memko_write`、`memko_resolve_symbol`、`memko_calc_offset`、`gg_annotate_*`。
名词在前：`memko_results_save`、`memko_results_load`、`memko_results_refresh`、`memko_module_base`、
`memko_module_list`、`memko_freeze_results`、`memko_pointer_scan`、`memko_watch_set`。

同一个域被拆散：结果集有 `memko_get_results` / `memko_clear_results` / `memko_result_count` 三个动词式
和 `memko_results_save` / `memko_results_load` / `memko_results_refresh` 三个名词式。

**方案**：统一 `gg_<域>_<动作>`：`gg_results_get` / `gg_results_clear` / `gg_results_count` /
`memko_results_save` / `memko_results_load` / `memko_results_refresh`。同时把明显错位的四个读工具改成
`gg_mem_read` / `gg_mem_read_raw` / `gg_mem_hex` / `gg_mem_view`，`memko_pause`/`memko_resume` 改成
`gg_proc_pause` / `gg_proc_resume`。

**代价**：工具名是对外 API，任何 prompt、`tools/*.py`、`docs/` 里的引用都会失效。
做法是 `schema.cpp` 里新旧名同时注册（旧名标 `deprecated`、内部转发），跑满一个版本周期再撤。

### D10. `gg_screen_*` 族缺基础成员（D 类）

有 `memko_screen_diff`、`memko_screen_watch_refine`，但没有 `gg_screen_capture`——截图的
`GGCMD_SCREENSHOT_ROI` 只能经 `memko_ui_command` 间接调用。

**方案**：补 `gg_screen_capture`，或把这两个名字改成 `gg_screencap_diff` / `gg_screencap_refine`。

### D11. 六个名字指同一批模块

`rwproc33`、`rwProcMem33`、`rwNova`、`apr_dlkm`、`rwproc`、`rw-driver`。前五个散落在注释里，
`tools/cfm_coord_read.py` 的头部还写着"走 gg 内核驱动(rwproc33/apr_dlkm)"。

**方案**：全仓 grep 收敛成 `rw-driver` / `brk-driver`（保留 `docs/archive/` 不动，那是历史）。

### D12. `GGERR_CAP` 语义不明（D 类）

`cap` 是 capability 还是 capacity？看用法是"结果集超过 `result_cap`"。

**方案**：`GGERR_RESULT_CAP`。同理 `GGERR_ARCH_UNSUPPORTED` 与 `GGERR_VERSION_MISMATCH`
在 `DESIGN.md` 里补一句边界（前者是 `.ko` 架构不符，后者是 vermagic 不符）。

### D13. 单字母 JSON 键（不改）

`GG_J_REQ "p"` / `GG_J_RES "r"` / `GG_J_ERR "e"` / `GG_J_EVT "ev"`。单字母省字节，但调试时不可读。

**方案**：不动（wire 契约，双端已部署）。在 `PROTOCOL.md` 那张帧格式表下面加一行对照。

### D14. `GG_MOD_NAME_MAX` 给 maps 路径用（B 类）

`process.h` 里 `gg_map_region_t.path[GG_MOD_NAME_MAX]`——模块名的常量在限制映射路径长度。
两个概念共用 256，改一个会影响另一个。

**方案**：`GG_MAP_PATH_MAX`。

---

## 5. 内核侧（只标注，不改结构）

### D15. 头文件里装实现

`ko/.../rw_driver/proc_maps.h` **72,790 字节**，`phy_mem.h` 12,510 字节，都是声明+实现同文件，
被 `rw_driver.h` 一 include 就整体展开。另有 5 对 `*_auto_offset.h` 是自动生成的偏移表
（`proc_maps_auto_offset.h` 13,798 字节）。

**方案**：不改（这是上游 afei 的结构，动它等于重写驱动）。要做的是两件事：在
`AGENTS.driver.md` 写明"这些 `.h` 就是实现，改一处两个模块都受影响"；给 5 个
`*_auto_offset.h` 加文件头注释标明生成器与命令，避免有人以为可以手改。

### D16. 四个头文件在两个模块里各存一份（**明确不做**）

`cfi_bypass.h`、`rw_symbol_lookup.h`、`hide_debugfs_kprobes.h`、`anon_channel.h`
在两个模块目录里各有一份，靠 `scripts/check_ko_shared.py` 逐字节比对防漂移。

原来打算建 `ko/common/` 收成一份。看过构建链之后否了：`build_ko.sh` 把每个模块的源目录
**单独拷进内核树**再 `make M=`，两个 `.ko` 是完全独立的编译单元；要共享一份头，只能让
Makefile 指回仓库路径，那会把构建机绝对路径写进 `.ko` 的 `.rodata` —— 而这两个模块专门用
`-ffile-prefix-map=$(src)=/build` 在抹掉构建机痕迹。为省 4 份头文件去破隐蔽性，不值。

所以这条的结论是：**重复是有意的，护栏才是解法**。`check_ko_shared.py` 保 3 个头
（`anon_channel.h` 两边实现本就不同，不该比），已纳入 `run_tests.bat`。

### D17. 上游示例程序（见 A6）

---

## 6. 执行波次

### 第 0 波：零风险清理（已完成）

| 动作 | 状态 |
|---|---|
| 删 `build/ko/` 下四个旧名产物 | 已做 |
| 删 `tests/unit/test_search.exe`（未跟踪残留） | 已做 |
| 删 `scripts/patches/hwbp-fix.patch`（改动已并入源码） | 已做 |
| `docs/audit/REVIEW_2026-12-01.md` 去掉行数列（原写 search.c 2,067，实为 2,014） | 已做 |
| 删配置里的整个 `ko` 块（C3，无代码消费） | 已做 |
| `deploy.ps1` 四段旧名清理改成 staging 白名单（B16） | 已做 |

### 第 1 波：机械改名（已完成）

`git mv` + 引用跟改，代码零逻辑改动。复验：`run_tests.bat` 全绿且 SKIP=0，
`build_all -Target pc` / `-Target android` / `build_ui.bat` 三产物编译通过，`lint.bat` 干净。

| 原 | 现 | 说明 |
|---|---|---|
| `server/device/wire.{h,cpp}` | `server/device/agent_client.{h,cpp}` | B3 |
| `agentd/version.{c,h}` | `agentd/ko_version.{c,h}` | B8 |
| `agentd/engine_internal.h` | `agentd/agentd_internal.h` | B9，三个空宏留待第 3 波随拆分一起删 |
| `tests/unit/wtest.cpp` | `tools/wire_cli.cpp` | B12，`usage:` 一并改 |
| `tools/memko-ui/{main.cpp,async_runner.h}` | `ui/{main.cpp,async_runner.h}` | A3 |
| `tools/ggghost.py` | `tools/gg_client.py` | A4，6 个脚本的 `from gg_client import` 跟改 |
| `docs/engineering/GG-GHOST.md` | `docs/engineering/TOUCH.md` | C1 |
| `configs/gg-ghost{,.example}.json` | `configs/server{,.example}.json` | C1，`.gitignore` / `main.cpp` 默认值 / `deploy.ps1` 同步 |
| `scripts/build_hwbp_ko.sh`、`build_rwproc_ko.sh` | 删除 | B13，`build_ko.sh all` 覆盖 |
| `scripts/99-rwnova.sh` | `scripts/ko-boot.sh` | A2，设备端落地名改 `service.d/99-gg-ko.sh` |

**A4 的偏离**：计划写的是 `client/python/gg_client.py`，实际留在 `tools/gg_client.py`。
原因是 6 个任务脚本（`hillclimb_coin` / `memdiff` / `ptrchain` / `ptrscan` / `value_track` /
`xor_search`）同目录 import，为一个文件新开一棵 `client/python/` 会把同目录导入改成
`sys.path` 操作，收益不抵风险。目录分层留到第 3 波连 `tools/` 一起做。

**顺带修的两处**：`run_tests.bat` 与 `build_ndk.bat` 里写死的 `agentd\version.c`；
`.bat` / `.ps1` 被文本工具改写后掉了 CRLF，`^` 续行失效导致 `build_ndk.bat` 报
`'ptimizations)' 不是内部或外部命令`，已按 `.gitattributes` 的 `eol=crlf` 复原。

### 第 2 波：结构（`ko/` 重排，已完成）

| 原 | 现 | 说明 |
|---|---|---|
| `ko/rwProcMem33/rwProcMem33Module/rw_driver/` | `ko/rw-driver/` | 23 文件 |
| `ko/rwProcMem33/hwBreakpointProcModule/brk_driver/` | `ko/brk-driver/` | 17 文件 |
| `ko/rwProcMem33/{docs-afei,tools,README.md,AFEI_CHANGES.md}` + 7 个示例工程 | `ko/upstream.tar.gz`（原 `ko/upstream/`） | 148 文件 / 953 KB，已归档，不构建不比对 |
| — | `ko/common/` | **没建**，见 D16 |

同步了 5 个脚本：`build_ko.sh`（`mksrc`）、`check_ko_shared.py`（`BASE_REL` + 3 对相对路径）、
`check_ko_src_sync.py` 与 `sync_ko_src.py`（改成 `PAIRS` 显式配对）、
`check_kernel_cmd_sync.py`（`KO_REL`）。`build_ko.sh` 的 `dir)` 现指 `ko/rw-driver` /
`ko/brk-driver`（2026-12-07 迁移后切到事实源，不再指工作副本）。

**怎么验的**：重排前后各编一次两个 `.ko`，二进制逐字节相同：

```
brk-driver.ko  7ec6203f03960f9464062d438555e9b7aac6b0a55154e8bdf424406757e1bf45
rw-driver.ko   ed996d2281ebecdc8f0135b0b160ae144daad1e02e595de6fc053a85f0e223f4
```

所以这次没有"先上机验一次"的必要——设备上跑的东西一个字节都没变。真正待验的是
`cf10f95` 那批新 `.ko`（设备上现在跑的是 12:27 的 `09dfd8f2…`，与仓库里的
`ed996d22…` 不是同一份），那需要一次部署 + insmod，单独做。

### 第 3 波：文件拆分（只挪函数，不改行为）

B2（`session.cpp` → `server/tools/*`）、B4（`session.c`）、B5（`cmd_analyze.c` 三分）、
B6（`cmd_freeze.c`）、B10（`results.c`）、B11（`diff.c`）。
每拆一个跑一次 `run_tests.bat`；`test_tool_payloads.cpp` 与 `test_service` 覆盖了大部分入口。

### 第 4 波：对外契约（需要单独决策）

D4（`MC_`/`BC_` 改 `GG_MEM_*`/`GG_BP_*`，要重编 `.ko` 并回滚设备）、
D9（63 个工具名统一，新旧名并存一个周期）、C1（`GHOST` → `TOUCH`）、D12（`GGERR_CAP`）。

前两波做完仓库就"能读"了；第 3 波影响可维护性；第 4 波改动面最大、收益最低，
可以只做 D4 和 D9 的明显错位，其余按新增命令的新规则走，存量不动。

### 第 5 波：去上游项目名（2026-12-05，已完成）

上游项目名 `rwproc33` / `rwProcMem33` / `rwNova` 曾被用来指代「我们的 KO 后端」。
本仓早已不是那个项目，改按实际模块名称呼。

| 场景 | 旧 | 新 |
|---|---|---|
| 内存通道后端 | `rwproc33 后端` | `rw-driver 后端` / `KO 后端` |
| 断点路径 | `rwproc33 路径` | `brk-driver 路径` |
| 状态字符串 | `kernel-driver (rwproc33)` | `kernel-driver`（`driver_state_str()` 本来就只返回这个，文档多写的括号部分从来不存在） |
| 工具描述（AI 读） | `rwproc33 hwbp 模块` | `brk-driver hwbp 模块` |
| 启动日志 | `rwnova-boot.log` | `ko-boot.log` |

**验证：三个二进制逐字节相同。** 改的全是注释与 PC 侧文案，重编后
`rw-driver.ko`（`ED996D22…`）、`brk-driver.ko`（`7EC6203F…`）、`memko-agentd`
（`457F0485…`）的 SHA256 与改前一致，CRC 修补 `patched=42 same=64 missing=0`。
`memko-mcp.exe` / `memko-ui.exe` 有变化，因为改了 schema 里给人看的中文描述——预期内。

**明确不动**（是契约与证据，不是遗留）：

- `ANON_CHANNEL_MAGIC 0x41464549`（`"AFEI"`）：内存模块的 ABI，设备上正在跑；
  改了要在跑的 `.ko` 认不出自己的 ctx。断点模块那边已是 `0x4E4F5641`（`"NOVA"`）。
- `ko/{rw,brk}-driver/*.h` 里 `AFEI @0x...` 的地址级对照：逆向还原的依据，
  删了以后没法复核那段逻辑是从哪抄来的。
- `scripts/check_stealth.sh` 的 `rwproc33|rwNova` 模式：它就是要查出旧符号残留，
  改成新名等于把检测面让出去。
- `scripts/install_ko.sh` 的 `rwNova33*` 兼容分支：设备上可能还留着上一版 KO。
- `docs/archive/`、`ko/upstream.tar.gz`、`docs/research/`：历史留档与上游原样。
- `build/rwProcMem33/` 及各脚本里的 `rwProcMem33Module/rw_driver`：上游克隆的目录形状
  仅作历史保留；`PAIRS` 表只用于识别废弃目录被改动，不再做双份对账（见 D16 的同类论证）。

### 还剩一处不属于四波范围

设备上跑的内存模块是 12:27 编的 `09dfd8f2…`，仓库里的产物是 13:45 编的 `ed996d22…`，
大小相同内容不同——`cf10f95` 那次重新构建的 `.ko` 从未上过机。这不是命名问题，
是"交付产物与在跑版本不一致"，需要一次部署 + insmod + `memko_self_test` 才算闭环。
断点模块两边一致（`7ec6203f…`）。

---

## 7. 明确不改的

- **`GGCMD_` 的 56 个数值**：wire 契约，设备上已部署。改名可以，改值不行。
- **`GG_J_*` 单字母键**：同上。
- **`AGENTS.*.md` 的点号分册名**：`AGENTS.md` 生态惯例，且 `AGENTS.md` 的索引表已经说清。
- **`docs/archive/` 里的旧名**：历史留档，改了反而失去对照价值。
- **ko 侧 `*_auto_offset.h` 的自动生成结构**：生成器产物，只加文件头标注。

---

## 8. 验收

第 1、2 波之后：

1. `tests/unit/run_tests.bat` 全绿（17 组单测 + 9 条护栏）。
2. `scripts/build_ko.bat all` 产出两个 `.ko`，CRC 修补 `missing=0`，vermagic 与设备一致。
3. `scripts/build_all.bat -Target pc` / `-Target android` / `build_ui.bat` 三个产物编译通过。
4. `grep -rn "rwProcMem33\|rwNova\|apr_dlkm\|hwBreakpointProc_module"` 除 `docs/archive/`
   与 `ko/UPSTREAM.md` 外无命中。
5. `grep -c "rwproc_" agentd/*.c` 归零，`rwproc_hwbp` 归零（第 4 波完成后）。
6. `run_tests.bat` 的 `[SKIP]` 数为 0（`check_key_plaintext` 一处已修，其余见 §8 说明）。

第 6 条的意义：SKIP 不是通过。护栏按名字找东西，改名之后找不到就跳过，
绿灯是假的。每次改名都要确认没有护栏被跳过。
