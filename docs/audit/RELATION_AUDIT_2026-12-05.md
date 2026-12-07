# 关系审计 2026-12-05

用「上游 / 下游 / 层级 / 契约」四问实跑一遍源码目录，回答一个问题：
**现在改一个目录名或文件名，谁会断、断在哪、有没有东西会提醒。**

结论先说：层级与契约是钉死的，护栏是真的绿（十道全过、SKIP=0）。
断的只会是**注释与配置里的路径字符串**——它们不被编译器检查，不被护栏扫描，
改名之后静默失效。本次抓到 7 条：3 条死链、2 条注释过期、1 处动态数字写死、
1 处护栏兜底按 cwd 推导，其中 6 条已修。

---

## 1. 四问的答案

### 层级：干净，有一条单向依赖

`agentd/` 的跨目录 include 只有一种：

```
agentd\main.c:6            #include "../shared/wire_protocol.h"
agentd\process.c:3         #include "../shared/wire_protocol.h"
agentd\watch.c:15          #include "../shared/wire_protocol.h"
agentd\agentd_internal.h:25 #include "../shared/wire_protocol.h"
agentd\driver.h:12         #include "../shared/wire_protocol.h"
agentd\search.h:10         #include "../shared/wire_protocol.h"
```

没有一处 include `server/` 或 `ui/`。设备侧拿到的是纯 C 契约，方向正确。

`ui/` 依赖 `server/` 是**有意设计**，不是意外：`scripts/build_ui.bat` 显式给了
`-I "%ROOT%\server"`，`ui/main.cpp:5` 写着纪律「不碰 agentd 协议：全部操作走
server 的 Session::call_tool」。所以 UI 与 server 同层，不是平行两层。

`shared/wire_protocol.h` 被 6 个 agentd 文件 + 1 个 server 头 + 2 个测试引用，
是唯一的跨端契约点。改成别的路径只有 9 处要跟。

### 契约：单点，且写明了为什么不能动

57 个命令值在一个 `enum gg_cmd` 里，紧邻的注释把三条禁令写死了：

- 28/29 占位不许回收（会让后续命令码整体前移，与已部署端错位）
- 不许往里插新命令（C 枚举允许重复值且不报错，自动值与硬编码撞车查不出来）
- 新命令一律追加在末尾

这是全仓质量最高的一处：**把"为什么不能这么做"写在了代码旁边**，
而不是写在文档里等人去查。

### 上游：有护栏，且是真的绿

十道护栏在仓根跑，全部 exit=0、SKIP=0：

| 护栏 | 结果 |
|---|---|
| `check_kernel_only.py` | OK，rwproc 路径无用户态回退 |
| `check_dispatch_consistency.py` | OK，schema 63 = session 63 |
| `check_kernel_cmd_sync.py` | OK，mem 14/14/14、bp 15/15/15 |
| `check_tool_params.py` | OK，ERR 0 / WARN 0 |
| `check_key_plaintext.py` | OK，432 文件无 key 明文 |
| `check_scalar_cmd.py` | OK，10 个调用点无标量命令（2026-12-07 复核） |
| `check_hwbp_detail.py` | OK，1 处调用 data_size 非 0 |
| `check_rwproc_locking.py` | OK，3 个 unlock 点、6 个 buf 引用在锁内 |
| `check_ko_src_sync.py` | OK，40 个源文件一致 |
| `check_ko_shared.py` | OK，3 个共享头逐字节一致 |

注意：十道护栏都接 `<gg-root>` 参数，`run_tests.bat` 也逐一传了 `%ROOT%`——
所以从任意目录运行 `run_tests.bat` 都是对的。其中一道的**无参兜底**曾经写成
`"."`（按 cwd），在仓外无参手工调用时会静默降级成
`SKIP: .\agentd\driver.c 不存在`；2026-12-05 改成按 `__file__` 推导、
2026-12-07 把 SKIP / WARN 两个出口改成 FAIL，见 §2 的 N7。

### 下游：一份源码两处存放，靠比对守住

`ko/`（快照，190 文件入库）与 `build/rwProcMem33/`（上游 clone，工作副本，不入库）
两边漂移由 `check_ko_src_sync.py` 按显式 `PAIRS` 表比对，当前 40 个源文件一致。
这是四问里唯一"结构性重复"的地方，`NAMING.md` D16 已经论证过为什么不合并
（合并会把构建机绝对路径写进 `.ko` 的 `.rodata`，破 `-ffile-prefix-map` 的隐蔽性）。

---

## 2. 本次新发现（`NAMING.md` 未覆盖）

### N1. 三条引用指向已归档改名的文档（已断）

`RWPROC33_ADAPTER.md` 于 2026-11-27 下沉并改名为 `docs/archive/RWPROC33_PORTING.md`，
但三个引用点没跟：

| 位置 | 原文 |
|---|---|
| `.gitignore:5` | `生成/复用方法见 docs/engineering/RWPROC33_ADAPTER.md §十一` |
| `scripts/fix_modc.py:11` | `RWPROC33_ADAPTER.md §10.4.1 也记过这个缺陷。` |
| `ko/brk-driver/ver_control.h:27` | `见 RWPROC33_ADAPTER.md 10.4` |

`.gitignore` 里那条最糟：它劝人「改动前先读那一节」，而那一节已经不在那儿了。
`docs/archive/` 内的引用（`DEVICE_STATUS`、`DOC_AUDIT`、`HANDOVER`、`MEMORY`、
`RWPROC33_PORTING` 自身、`RWPROC33_2026-10-22`）是历史留档，按 `NAMING.md §7` 不动。

**改法**：三处改成 `docs/archive/RWPROC33_PORTING.md`，节号 `§十一` 与 `§10.4`
是否在新文件里仍然有效需逐一核对（新文件是重写而非纯改名）。

### N2. `.gitignore` 两处注释过期

```
L9:  快照形式存放在 ko/rwProcMem33/，两边漂移由 ...
L20: ... 按 docs/audit/RWPROC33_2026-10-22.md 复现
```

实际：快照在 `ko/rw-driver/` + `ko/brk-driver/`（`ko/rwProcMem33/` 不存在），
那份审计在 `docs/archive/audit/RWPROC33_2026-10-22.md`（`docs/audit/` 只剩
`REVIEW_2026-12-01.md`）。这两条是第 1、2 波重排后漏改的注释。

### N3. `PROJECT_MAP.md` §5 的命令值数字偏 1

文中写「wire 枚举 **56 条**命令值（不含哨兵 `GGCMD_MAX`）… 有效 **51** 条」。
实测 `shared/wire_protocol.h` 的 `enum gg_cmd`：**57 条**命令值（58 行含 `GGCMD_MAX`），
去掉 5 条已删占位（`LOAD_GG`、`CORE_VERSIONS`、`SUBSCRIBE_EVENTS`、
`UNSUBSCRIBE_EVENTS`、`RELAY_EVENT`），有效 **52 条**。

`PROJECT_MAP.md` 自称"全仓唯一的数字出处"，这一处自己偏了 1。
触发原因不可考（可能是某条命令加进去时没回头改表），影响是：按这张表数
工具↔命令的对应关系时，会得出"55 个下发工具 / 51 条有效命令"的错配感，实际 52。

### N4. `NAMING.md §C2.1` 把动态数字写死了

写的是 `OK: 433 tracked files scanned`，审计时实测 `432`。
但这**不是过期，是数字本来就不该写死**：它等于 `git ls-files` 的条目数，
每加一个文件就变。本轮提交这份审计报告后，它又回到 433。

第一版改法（433→432）是错的——那只是把当时的瞬时值换成另一个会过期的值。
**已改**为占位符 `<N>`，并注明判据是 `2 key(s) absent` 而不是 N。
同一条也解释了为什么 `PROJECT_MAP.md` 定下"数字只写一处"的规矩：
写死的数字没有守卫，只有占位加判据才不会烂。

### N5. 同一依赖两种 include 写法

```cpp
// server/ 顶层与 server/ 下一层，各写一套
server\main.cpp:27               #include "../third_party/json.hpp"
server\annotations.h:15          #include "../third_party/json.hpp"
server\session.h:13              #include "../third_party/json.hpp"
server\shared_ctx.h:39           #include "../third_party/json.hpp"
server\mcp\schema.h:7            #include "../../third_party/json.hpp"
server\device\agent_client.h:11  #include "../../third_party/json.hpp"
```

同一个头，4 处写 `../`、2 处写 `../../`。`third_party/` 一旦移位，要按目录深度
分两种写法改，且漏改的那一处报的是"找不到 json.hpp"，与真实原因无关。

`server/device/agent_client.h` 同样有两种写法：`session.h:12` 写
`"device/agent_client.h"`，而 `agent_client.cpp:2` 写 `"agent_client.h"`。
后者靠编译器把源文件所在目录自动加进搜索路径才成立——也就是说，
它依赖"文件与头同目录"这一隐含前提。

**改法（低风险、不改行为）**：`server/` 下统一用 `#include "third_party/json.hpp"`
并把 `%ROOT%` 也放进 `-I`；或统一保持相对写法但补一条 `lint` 检查。
现成工具：`scripts/lint.bat` 已经是入口。

### N6. `docs/research/` 四个非 ASCII 文件名（登记，不阻塞）

```
docs/research/CF逆向合集.md
docs/research/ESP技术路线与矩阵绘制.md
docs/research/坐标加密与识别.md
docs/research/腾讯ACE检测机制合集.md
```

只被 `docs/README.md` 与 `docs/archive/OLD_INDEX.md` 的 markdown 链接引用，
没有任何 `.bat` / `.ps1` / `.py` 遍历或执行它们，所以当前安全。
但 `.bat` 一律 ASCII-only 是本仓硬约束（cmd 按 GBK 解析），将来若有脚本要
批量处理 `docs/` 下的文件，这四个会炸。建议在 `NAMING.md` 的「明确不改的」
下面加一行登记，避免下次有人以为是遗漏。

### N7. 一道护栏的无参兜底按 cwd 推导（已修）

十道护栏都接 `<gg-root>`，`run_tests.bat` 逐一传了 `%ROOT%`，所以常规路径没问题。
差别在**无参调用时的兜底**：

| 脚本 | 无参兜底 | 判 |
|---|---|---|
| `check_dispatch_consistency.py` | 按 `__file__` 推 `../..` | 对 |
| `check_key_plaintext.py:67` | 按 `__file__` 推 `../..` | 对 |
| `check_scalar_cmd.py:72` | `root = "."`（按 cwd） | **错** |

后果：在仓外无参调用 `check_scalar_cmd.py`，它找不到
`.\agentd\driver.c`，打一行 `SKIP` 并 **exit 0**。绿灯是假的，且不报错——
与 `NAMING.md §C2.1` 记录的"改名让护栏静默失效"是同一个故障模式。

**已改**：兜底改成按 `__file__` 推 `../..`，与另外两道一致。
验证：仓外无参 → `OK (7 个 rwproc_call_ex 调用点)`；仓内无参 → 同样 OK；
显式传 root → 同样 OK。三种调用方式现在结果一致。

**遗留建议（2026-12-07 已改）**：`check_scalar_cmd.py` 在 `driver.c` 不存在时
原先 `SKIP` + `exit 0`。`agentd/driver.c` 是本仓跟踪文件，它不存在只可能是
`root` 传错了，此时报 `FAIL` 比 `SKIP` 正确。

同时把旁边那个同构出口一起改了：`find_calls` 一个 `rwproc_call_ex` 调用点都
扫不到时，原先 `WARN` + `exit 0`。两种都是"判据失效却打绿灯"，与 `NAMING.md
§C2.1` 记的"改名让护栏静默失效"是同一个故障模式，一并改 FAIL。

四种状态实测（Python 3.14，2026-12-07）：

| 输入 | 旧行为 | 新行为 |
|---|---|---|
| 正常传仓库根 | OK (10 个调用点) | OK (10 个调用点)，exit 0 |
| `root` 指到不存在路径 | SKIP，exit 0（假绿） | FAIL 并点名 root，exit 1 |
| `root` 是空目录 | SKIP，exit 0（假绿） | FAIL，exit 1 |
| 无参、从 `C:\` 调用 | OK（按 `__file__` 推导） | 同左，exit 0 |
| `driver.c` 里函数被改名 | WARN，exit 0（假绿） | FAIL 并说明护栏已失效，exit 1 |

改后 `check_fast.ps1` 18 项全绿。代价是"只拷了部分目录"的场景会直接红——
这正是想要的：那次红是唯一能让人发现"根传错了"的信号。

---

## 3. 动作清单

前六条已在本轮改完，改后十道护栏复跑 **PASS=10 / FAIL=0**，
其中 `check_ko_src_sync.py` 仍报 40 文件一致（`ver_control.h` 两处同批改，
哈希仍相同），`check_key_plaintext.py` 与 `NAMING.md` 现在都是 432。

| # | 动作 | 涉及 | 状态 |
|---|---|---|---|
| 1 | 三处 `RWPROC33_ADAPTER` → `docs/archive/RWPROC33_PORTING.md`，节号已核对存在（`§十一` L640、`§10.4` L508、`§10.4.1` L588） | N1 | 已改 |
| 2 | `.gitignore` 两处注释改成当前路径 | N2 | 已改 |
| 3 | `PROJECT_MAP.md §5` 56→57、51→52 | N3 | 已改 |
| 4 | `NAMING.md §C2.1` 的动态文件数改成占位符 `<N>` | N4 | 已改（第一版改成 432 是错的，已纠正） |
| 5 | `check_scalar_cmd.py` 无参兜底改按 `__file__` 推导 | N7 | 已改 |
| 6 | 统一 `third_party` include 写法 | N5 | **未改**，需编译验证 |
| 7 | `NAMING.md §7` 登记 `docs/research/` 非 ASCII 文件名 | N6 | **未改**，纯登记 |
| 8 | `check_scalar_cmd.py` 的 SKIP 改 FAIL（连同 WARN 出口） | N7 遗留 | 已改（2026-12-07） |

第 1 条改动波及 `ko/brk-driver/ver_control.h`，而它是快照与工作副本逐字节比对的
40 个文件之一，所以 `build/rwProcMem33/hwBreakpointProcModule/brk_driver/ver_control.h`
必须同批改——只改一边会让 `check_ko_src_sync.py` 变红。
这就是四问里"下游"那一问在注释级别的一个实例：**改一行注释也有下游。**

---

## 4. 方法本身的一条补充

四问在这次实测里抓到了 N1——而 N1 是所有问题里唯一"已经造成误导"的那条。
它能被抓到，靠的不是编译器、不是护栏、也不是 grep 代码符号，而是：

**把"引用"的定义扩大到注释与配置里的路径字符串。**

编译器只看 `#include`，护栏只看枚举值与函数签名。指向文档的路径写在
`.gitignore` 注释里、写在 `.py` 的 docstring 里、写在 `.h` 的行注释里——
三者都不在任何自动检查的覆盖范围，改一次名就静默失效一次。

所以「上游：谁引用我」这一问，实际要问三遍：

1. 代码引用：`#include`、`import`、函数名 → 编译器与护栏管
2. 路径引用：脚本常量、`-I` 参数、部署脚本里的文件名 → 构建报错管
3. **文字引用：注释、docstring、`.gitignore`、文档里的相对链接 → 没人管**

第 3 类是本仓最容易漏的，因为它恰恰是"给人看"的那一类——
而 `NAMING.md §C2.1` 记录的 `check_key_plaintext.py` 静默失效，也是同一类。

实用做法：改名后跑一次

```powershell
git grep -n "<旧名>" -- . ':!docs/archive'
```

命中项按"这是代码 / 这是路径 / 这是文字"分类处理。`docs/archive` 排除掉，
历史留档按既有约定不动。
