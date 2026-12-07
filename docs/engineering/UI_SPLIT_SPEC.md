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

## 6. 复核怎么跑

```powershell
# 1 构建
cmd /c scripts\build_ui.bat
# 2 符号（与 5dac5d1 的产物比对，见 docs/engineering/PROJECT_MAP.md 同级的 worktree 说明）
& D:\Kiln\mingw64\bin\nm.exe --defined-only -C build\pc\memko-ui.exe | Sort-Object
# 3 护栏（只允许 doc-numbers 红）
pwsh -NoProfile -File scripts\check_fast.ps1
# 4 告警（build_ui.bat 用 -w，需另跑一次带 -Wall 的编译）
#    同一组 -I 与 -O2 -std=c++17，逐个 ui\*.cpp 只编译不链接，收集 warning:
```

函数体逐字节比对需要一份拆分前的 `ui/main.cpp`：取 `5dac5d1:ui/main.cpp` 即可
（`git show 5dac5d1:ui/main.cpp`）。
