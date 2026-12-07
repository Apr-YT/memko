# UI_SPLIT_SPEC.md — 界面拆分（ui/ 分文件）的验收契约

2026-12-07。把 `ui/main.cpp`（单编译单元，4,414 非空行 / 149 个顶层函数）拆成按子系统分的
多个编译单元的**验收标准与边界**。这份文件存在的理由：没有入库的判据，任何人（包括三个月后
的维护者）都无法复核那次拆分是否守住了"纯搬移"。

拆分本身是 `workstream/ui` 的一次独立重构，不是并行手段（见 `WORKSTREAMS.md` §2）。
拆完之后 `ui/` 才有条件按子系统分工。

## 1. 结果：11 个编译单元 + 10 个模块头

| 模块 | 头 | 实现 | 职责 |
|---|---|---|---|
| 宿主 | — | `ui/main.cpp` | Win32 窗口、D3D11、字体、headless attach、`main` |
| 状态 | `ui/app_state.h` | `ui/app_state.cpp` | 全部行结构 + `app_t`、`g_app` / `g_runner`、`logf`、共享名字表与页上限 |
| 工具层 | `ui/tool_layer.h` | `ui/tool_layer.cpp` | `json_t` 别名、`tool_result_t`、`call_tool`、数值/类型辅助 |
| 会话与连接 | `ui/conn.h` | `ui/conn.cpp` | 读配置、进程列表、连接、附着及异步投递 |
| 搜索与结果 | `ui/search.h` | `ui/search.cpp` | 结果集刷新、精确/区间/模糊/refine、undo/clear、单地址读写冻结 |
| 地址簿 | `ui/track.h` | `ui/track.cpp` | 地址表达式解析、条目增删改查与落盘、F4 窗口 |
| 内存查看 | `ui/view.h` | `ui/view.cpp` | F5 读取与窗口、自动跟随 |
| 批量 | `ui/batch.h` | `ui/batch.cpp` | 批量冻结/写入、导出、复制地址 |
| 指针分析 | `ui/pointer.h` | `ui/pointer.cpp` | 模块表、符号解析、指针链/扫描、回溯到模块、F2/F3 窗口 |
| AI 联动 | `ui/ai_link.h` | `ui/ai_link.cpp` | `context.json` / `cmd.json` 通道、指令执行、结果集跟随、心跳 |
| 主框架 | `ui/gui.h` | `ui/gui.cpp` | 布局与分隔条、顶栏、进程/搜索/结果面板、动作区、日志、`draw_ui` |

`ui/async_runner.h` 是拆分前就有的独立头，未改动。

**共享状态只有一处**：`app_t g_app` 与 `gg::async_runner_t g_runner` 定义在 `ui/app_state.cpp`，
`ui/app_state.h` 里 `extern` 声明。这样动态初始化仍然只在一个编译单元里，不存在跨 TU
初始化顺序问题。不要把它们再拆到别的编译单元。

**命名约束**：`ui/conn` 不叫 `ui/session`，是因为 `server/session.h` 已经占了 `session.h`——
带引号的 include 在 `ui/` 内会先命中本目录，同名会造成静默串头。`ui/` 里引用 server 侧类型
一律用 `-I server` 的裸名字（`#include "session.h"`、`#include "shared_ctx.h"`），
**不要写 `../server/...` 相对路径**。

## 2. 导出接口：67 个函数

只有这 67 个函数是跨编译单元可见的（定义处不带 `static`，原型在对应模块头里）；其余函数保持
文件内 `static`。新增导出 = 改接口，要有理由。

| 头 | 数量 | 函数 |
|---|---:|---|
| `app_state.h` | 1 | `logf` |
| `tool_layer.h` | 5 | `call_tool` `format_bits` `type_idx_from_name` `parse_num` `value_syntax_ok` |
| `conn.h` | 7 | `load_config` `refresh_procs` `post_refresh_procs` `do_connect` `post_connect` `attach_pid` `post_attach` |
| `search.h` | 16 | `refresh_results` `do_exact_search` `post_exact_search` `do_range_search` `post_range_search` `do_unknown_init` `post_unknown_init` `do_refine` `post_refine` `do_undo` `do_clear` `do_read_one` `do_write` `do_freeze` `do_unfreeze` `results_maybe_auto_refresh` |
| `track.h` | 15 | `copy_text` `err_text` `resolve_addr_expr` `expr_is_plain_addr` `take_modules_json` `load_modules_sync` `track_save` `track_load` `track_find` `track_add` `track_add_expr` `track_read_one` `add_page_to_track` `track_maybe_auto_refresh` `draw_track_window` |
| `view.h` | 3 | `do_view` `view_maybe_auto_refresh` `draw_view_window` |
| `batch.h` | 5 | `do_copy_addrs` `do_export` `post_freeze_all` `do_write_all` `post_write_all` |
| `pointer.h` | 10 | `apply_pointer_path` `exec_pointer_path` `do_pointer_chain` `do_pointer_scan` `do_resolve_symbol` `post_path_for_addr` `pp_expr` `pp_save_to_track` `draw_modules_window` `draw_pointer_window` |
| `ai_link.h` | 2 | `ui_publish` `ui_tick` |
| `gui.h` | 3 | `draw_ui` `save_layout` `load_layout` |

`batch.h` 的 5 个是 `do_copy_addrs` `do_export` `post_freeze_all` `do_write_all` `post_write_all`。
`do_freeze_all` **不导出**：全仓无调用点，是基线就有的死函数，保持 `static` 让
`-Wunused-function` 继续响着，别把告警藏起来。
`ui_publish` 原来定义在主文件的匿名 namespace 里、靠同一 TU 内的前向声明对上；拆分后它是
正常外部函数，声明在 `ui/ai_link.h`。

## 3. 验收判据（五条，缺一条就不算完成）

1. **构建**：`scripts\build_ui.bat` 通过，产物 `build\pc\memko-ui.exe`；列进 g++ 参数的
   `ui\*.cpp` 必须正好是上面 11 个（`.bat` 注释 ASCII-only）。
2. **符号**：拆分前后各跑
   `nm --defined-only -C build\pc\memko-ui.exe` 比对。允许的差异只有三类：
   67 个导出函数由局部符号变外部（`t` → `T`）、`g_app` / `g_runner` 由 `b`/局部变全局、
   编译单元边界导致的内联消失（`[clone .constprop.N]` / `[clone .cold]` 增减）与 COMDAT 重排。
   出现第四类差异必须逐条解释；函数名（demangle 后）一个都不能消失。
3. **函数体**：149 个函数按 `{` 到配对 `}` 逐行去尾空白后逐字节相同（SHA256 比对）。
   签名行允许的差异只有：剥 `static`、默认实参留在头文件原型、`static` 剥除后
   clang-format 重算续行缩进。**函数体一行都不能动**。
4. **护栏**：`pwsh scripts\check_fast.ps1` 除 `doc-numbers` 外全绿（18 项 + ruff）。
   `doc-numbers` 会红——`ui/` 的文件数与行数变了，而 `PROJECT_MAP` 记的是旧数字，
   **那是集成流的事**：本流不跑 `-FixDocs`、不改 `PROJECT_MAP.md`。
5. **告警**：`-Wall` 下与拆分前同为 2 条，且逐条同名同类
   （`do_pointer_path` / `do_freeze_all` 的 `-Wunused-function`）。不新增、也不"顺手消掉"。

## 4. 提交边界（12 个）

每个提交只搬一个子系统，且**单独 checkout 都能 build**：

```
ui: 拆出 app_state（类型、g_app/g_runner 与 logf）
ui: 拆出 tool_layer（call_tool 与数值/类型辅助）
ui: 拆出 session（连接/附着/进程列表与异步投递）      ← 文件后改名为 ui/conn
ui: 拆出 search（搜索家族/读写冻结/结果集刷新）
ui: 拆出 view（内存查看窗口与自动跟随）
ui: 拆出 track（地址簿/模块表/条目读写冻结与窗口）
ui: 拆出 batch（批量复制/导出/冻结与批量写入确认）
ui: 拆出 pointer（指针链解析/快照/模块列表与跟随）
ui: 拆出 ai_link（AI 指令执行、心跳发布与结果集跟随）
ui: 拆出 gui（顶栏/面板/结果表/动作区/日志与分隔条）
ui: 把 ui/session 改名为 ui/conn，避免与 server/session.h 同名
ui: do_freeze_all 恢复文件内 static（拆分时误导出）
```

跨流改动只有一处：`scripts\build_ui.bat` 的源文件列表（每步同提交追加）。

## 5. 不做的事

- 不改语义 / 逻辑 / 命名 / 格式，不顺手修 bug，不删死代码。
- 不碰 `agentd/` `server/` `ko/` `build/rwProcMem33/`，不改 `PROJECT_MAP.md`。
- 不上设备、不截图验证界面（本机 D3D 截图为白屏，`HEAD` 版对照同样白，已确认两次）。
- 不 push、不合并 master。

## 6. 复核怎么跑（工具在 `tests/tools/ui_split/`）

工具与本文一起入库，**不要只信"当时全绿"**。全部命令在仓库根执行；退出码 0 = 通过，
1 = 不通过，2 = 用法/环境错误；`--json` 给机读结果；工具不在仓库内写临时文件。
`g++` / `nm` 用 MinGW64（`D:\Kiln\mingw64\bin`），Python 3.13。

| 判据 | 命令 | 期望输出（首行/末行） |
|---|---|---|
| 构建 | `cmd /c scripts\build_ui.bat` | `[OK] ...\build\pc\memko-ui.exe` |
| 函数体逐字节 | `python tests/tools/ui_split/func_hash.py diff --before 5dac5d1:ui/main.cpp --after ui` | `[diff] before=149 after=149 missing=0 extra=0 hash_mismatch=0` |
| 全集符号 diff | `python tests/tools/ui_split/sym_diff.py --before-exe <A 侧 exe> --after-exe build\pc\memko-ui.exe --json sym.json` | `[sym-diff] {...}`，键含 `t_to_T / T_to_t / b_to_B / d_to_D / other_change` 与 `only_before / only_after` 分桶 |
| 导出符号名 | `python tests/tools/ui_split/export_check.py names --before-nm before.nm.txt --after-nm after.nm.txt` | 末行 `{"identical": 45, "a_inlined": 22, "missing_b": 0, "sig_diff": 0}` |
| `-Wall` 告警 | `python tests/tools/ui_split/warn_scan.py scan --root . --json warn.json` | `[warn-scan] 2 warnings, 2 distinct` |
| 告警比对 | `python tests/tools/ui_split/warn_scan.py diff before.json after.json` | `[warn-diff] before=2 after=2 only_before=0 only_after=0` |
| 护栏 | `pwsh -NoProfile -File scripts\check_fast.ps1` | 只有 `doc-numbers` 红（`ui/` 文件数/行数变了，`PROJECT_MAP` 由集成重算） |
| 逐提交可构建 | `pwsh tests/tools/ui_split/verify_commits.ps1 -BaseSha 5dac5d1 -HeadSha 4fefb95` | 每提交一行 `DONE <sha> build=0 func=0 ...`，末行 `commits=12 failures=0` |

A 侧产物怎么来：`git archive 5dac5d1` 导出到别处跑一次 `build_ui.bat`
（`third_party/imgui` 已入库，不需要 bootstrap）。两边符号表用同一条命令生成：

```powershell
& D:\Kiln\mingw64\bin\nm.exe --defined-only -C <exe> | Sort-Object > <side>.nm.txt
```

**`sym_diff` 的口径**（别改成只比全局符号——那是错的）：`nm --defined-only -C` 全集，
主键 = 归一化 demangle 名 + 类型字母 + 绑定（小写 = local，大写 = global，`w/v` = weak），
同名同键多次出现按多重集计数。`t→T` / `T→t` / 符号消失 / 符号新增各自单列。
它的 `unexplained` 桶**不是失败**，是"需要人看一眼"的桶：判定标准是桶里每条都能归到
下面的三类之一，而不是计数为 0。

允许的差异只有三类：
1. 导出函数 `t`（local）→ `T`（global）；
2. `g_app` / `g_runner` 由局部变全局（`b`→`B`），`TYPE_NAMES` / `REGION_NAMES`（`d`→`D`）；
3. 编译单元边界造成的内联消失与 COMDAT 重排：`[clone .constprop.N]` / `[clone .cold]` 增减、
   `nlohmann` / `std` 模板实例在 TU 间的 weak/global 归属变化、`.text.*` 分节重排。

第四类（我们自己的函数消失、`T`→`t`、签名变化）**一条都不允许**。

## 7. 证据快照（2026-12-07，`5dac5d1..87fb154`）

| 项 | 结果 |
|---|---|
| 函数体 | 149/149 逐字节相同，missing=0 extra=0 mismatch=0 |
| 逐提交构建 | 12/12 exit=0（第 13 个只改 docs） |
| 导出符号名 | 67 个：45 两侧同名同签名 + 22 基线被内联无独立符号，0 缺失、0 签名变化 |
| 符号全集 | before 20,477 键 / after 20,666 键；`t→T` 62（39 个自有函数 + 23 个模板实例）、`T→t` 6（全是模板，自有函数 0）、`b→B` 2、`d→D` 2、other 12；only_before 108 / only_after 297，全部落在第 6 节三类 |
| `-Wall` | 2 = 2（`do_pointer_path`、`do_freeze_all`，均 `-Wunused-function`；两者 `-O2` 下都不发射代码，两侧符号表都搜不到） |
| 护栏 | 仅 `doc-numbers` 红 |
| 产物 | 4,698,970 → 4,921,170 字节（+4.73%），归因为内联消失与模板实例重复，**未做 section 级字节归因** |

`do_freeze_all` 是这次唯一被抓住的真错误：它全仓无调用点，基线是 `static` + 未使用
（`-O2` 不发射代码，只在 `-Wall` 里报一句）；拆分时被误导出成 `T`，符号表因此多出一条，
函数体比对完全看不出来。`ff5e8a4` 那一步 `nm | grep do_freeze_all` 能看到 `T do_freeze_all()`，
`4fefb95` 之后消失——这条就是"为什么 `sym_diff` 必须比全集"的活证据。
