# GG_UI.md — PC 侧搜索界面

> imgui + Win32 + D3D11。目标是"打开就能搜"：不用浏览器、不装运行时、不点一串 MCP 工具。
> 工具数见 [PROJECT_MAP.md](PROJECT_MAP.md) §5。

```
build\pc\memko-ui.exe                                   # 启动即自动连接
build\pc\memko-ui.exe --pid 5462 --search --value 100 --type dword
build\pc\memko-ui.exe --pid 5462 --search --value 100 --type dword --page 3
build\pc\memko-ui.exe --pid 5462 --search --value 12345 --type dword ^
                   --write-value 999 --write-all      # 批量写入（绕过二次确认，只给脚本）
```

## 1. 为什么单独做 UI，又不重写协议

搜索是高频强交互操作：改个数、再搜、看结果、冻结——对话式接口做这些很别扭。
但协议不能重写：UI **直接链接 `server/session.cpp`**，调 `Session::call_tool(name, args)`，
和 MCP 客户端走同一条路径：

```
memko-ui.exe ──▶ Session::call_tool("memko_search", {...})
                  └─▶ AgentClient (wire) ── adb forward ──▶ agentd ──▶ KO
```

协议改动、新工具、参数校验全部自动继承，UI 只关心"怎么摆界面"。

## 2. 构建

```bat
scripts\build_ui.bat
```

- imgui 已 vendored 到 `third_party\imgui`（v1.91.9，裁掉 examples/docs 与 win32/dx11
  以外的 backend）。
- 字体构建时从 `C:\Windows\Fonts\msyh.ttc` 复制到 `build\`（19MB，不入库）。
- 产物静态链接，运行时只依赖系统 DLL（`d3d11 / d3dcompiler_47 / dwmapi / gdi32 /
  kernel32 / shell32 / user32 / ws2_32`）。

## 3. 界面

```
┌ 顶栏: GG-UI | 连接设备 | ● 驱动状态 [重连驱动] | 目标: 进程名(pid) | AI 联动 开 | 模块 指针 刷新 ┐
├──────────────┬──────────────────────────────────────────────────────┤
│ 进程列表      │ 值 [100] 类型[dword] 区域[all] [精确搜索][区间搜索]    │
│ (可过滤)      │ [模糊首次扫描] 然后: [变][不变][增][减] [撤销][清空]   │
│              │ 选中: 0x... [值] [写入][冻结][解冻][读值]              │
│              │ [批量冻结前 N][批量写入前 N] N=200                     │
│              ├──────────────────────────────────────────────────────┤
│              │ 结果 N 条 | 第 X - Y  [< 上页] [下页 >]  …工具按钮    │
│              │ 地址 | 值（十进制） | hex      ← 单击选中/双击读值     │
├──────────────┴──────────────────────────────────────────────────────┤
│ 日志（最近 300 条）                                                   │
└─────────────────────────────────────────────────────────────────────┘
```

## 4. 与 AI 联动

`g_eng` 是全局单例：UI 和 MCP 服务器各开一条 TCP 连接，**看到同一个 `session_pid`
和同一份 `results`**。"AI 搜完 UI 能不能看到"从来不是数据问题，缺的是"对方在干什么"。

两条文件通道（`server/shared_ctx.h`，header-only；文件在 `build/gg-shared/`）：

| 文件 | 谁写 | 谁读 | 内容 |
|---|---|---|---|
| `context.json` | memko-ui（attach/搜索/选中 + 400ms 心跳） | AI 调 `memko_context` | 目标进程、搜索值/类型/区域/**模式**、结果数、选中行、最近动作、日志尾部 |
| `cmd.json` | AI 调 `memko_ui_command` | memko-ui（200ms 轮询） | `{id, op, args}`，执行后删文件并写 `cmd_result.json` |

用文件不用本地 socket：崩溃后文件还在（能看到人最后在干什么）、零依赖、`cat` 就知道
谁写了什么。原子写是 tmp + rename，中途崩不会留半个 JSON 把读方卡死。

`search.mode`（`exact/range/fuzzy/none`）是关键字段：`value` 是输入框原文，range 模式下
是 `"90-110"`，AI 不知道 mode 就会当字面量。

**三个场景**：手搜完问 AI（AI 调 `memko_context` 拿到 value/type/selected.addr）；
AI 搜完自动上屏（UI 每 900ms 比对 `result_count`，靠本地基准 `total_seen` 区分"谁改的"）；
AI 驱动窗口（`memko_ui_command` 的 op：attach / search / search_range / fuzzy_init / refine /
select / read / export / refresh）。

`memko_ui_command` **故意不含 write / freeze**：改内存走 `memko_write` 那条有 safe_mode 和审计的
路径，不开第二条。UI 没开时直接报错，不埋队列；写进去的指令超过 30 秒 UI 也丢弃。

边界：

- UI 关掉后 AI 仍能读到最后状态，但 `running=false`。判据是 `closed` 标记（正常退出写）
  加 `ts` 3 秒过期——**强杀不会写 `closed`**，两条都要留。
- 两个进程工作目录必须一致（`build/gg-shared/` 是相对路径），否则设 `GG_SHARED_DIR`。
- 只支持单实例：开两个 memko-ui 会互相覆盖 `context.json`。
- 顶栏可以关掉共享（会删 `context.json`）。

## 5. 结果分页

默认 1000 条/页，`< 上页` / `下页 >` 换 offset 重拉。所有"重新搜索"入口（attach / 精确 /
区间 / 模糊首帧 / 清空）都会把 offset 归零——否则会停在第 N 页看新结果，像"搜了个空的"。
`refresh_results` 开头把 offset 夹回合法范围，结果变少时自动落到最后一页。

## 6. 批量写入

把**当前页**前 N 条改成同一个值。冻结能解冻，写错值不可逆，所以三层限制：

1. 只作用于当前页已加载的 `hits`，不是全部结果集。
2. 上限 `min(页内条数, 滑条 N, 500)`，500 是硬顶。
3. 二次确认：第一次点变红"确认写 N 条？"，3 秒不点自动取消。

写完自动 `refresh_results`。验证不能拿真实进程试：`build/ko/_dev/wt_target.c` 摆 64 个
`volatile` 全局变量，搜一次得 64 个地址，批量写后看靶子心跳。

## 7. 模块与指针（F2 / F3）

两个独立浮窗。窗口标题写快捷键，`draw_ui` 开头真的响应——不要留只写在标题上的假快捷键。

**F2 模块列表**（`memko_module_list`）：Android 上通常 900+ 条，带过滤框；双击把 base 填进
指针地址框。attach 新进程后列表过期，用 `module_dirty` 标记控制重拉，
**不能写成"列表为空就拉"**（拉失败会每帧重试）。

**F3 指针/符号**：解析符号（`memko_resolve_symbol`）→ 追指针链（`memko_pointer_chain`）→
扫描谁指向结果集（`memko_pointer_scan`）。扫完自动把第一个容器填进地址框。

三个容易误解的语义：

1. 指针链里的 `mapped` 说的是"解引用出来的指针指向哪里"，不是这一级地址本身。
   某处存的是普通数值 100，解引用到 0x64 → `mapped:false`、`stopped:"unmapped"`。
   **这是正常结束**，不是失败。
2. `memko_resolve_symbol` 对匿名映射返回 `module:""`，不是失败。
3. `memko_pointer_scan` 返回 `hits:[{container,target,ptype}]`。字段名以
   `agentd` 的 handler 为准，别猜。

**F3 第四个动作：回溯到模块**（`memko_pointer_path`）：给一个目标地址，逐级找"谁指向它"，
直到容器落在**文件映射段**（.so/.dex/.apk）——匿名段、`[heap]`、`[stack]` 不能当锚点。
深度每加一级就是一次全内存扫描，所以走异步；参数是「回溯级数」1~6、`lookback`（默认
0x1000）和可选的模块过滤。结果是一张表，每条带「入簿」：拼成
`模块+偏移, off0, off1...` 直接存进地址簿（见 §10），省掉手抄 6 级偏移。

一个必须纠正的坑：agentd 返回的 `module_offset` 是"锚点 − **该映射段起点**"，而锚点常落在
`.data/.bss`；段起点比模块基址高出整个 LOAD 偏移，直接拿去拼"模块+偏移"会让整条链跑偏。
UI 用 `anchor − 模块列表里的模块基址` 重算，拿不到基址的行标成「段内偏移」、入簿按钮禁用。

## 8. 改 UI 前先看的坑

1. **imgui 必须用稳定 tag**（v1.91.9）。master（1.93 WIP）时字体加载成功、`nfonts=1`
   正常，但界面中文全是方块。
2. **字形范围用 `ImFontGlyphRangesBuilder` 手动拼**（Default + 常用 2500 字 + 界面文字）。
   直接传自己列的字符表一定漏字。
3. **字体文件放 `build/`**：直接从系统字体目录加载会失败。
4. **窗口标题带 `font=<路径> nfonts=<数量>`**：字体出问题截图就能区分"没加载"和
   "glyph 没烘进去"。
5. **慢操作异步化**：搜索家族、attach、connect、进程/模块列表、指针三件套走 `post_*` →
   worker 串行 → UI 线程 `drain_completed` 执行 apply；busy 时相关按钮禁用。
   单地址读写/冻结/undo/翻页仍同步（wire 往返 ms 级）。
   **不变式：worker 绝不碰 `g_app` / 日志 / `ui_publish`**，输入在 post 时快照进 job。
   并发语义钉在 `tests/unit/test_async_runner.cpp`。
6. **状态颜色由 `driver_state` 决定，不许写死绿色**：圆点走统一取色函数，不可用是
   橙红、未知是灰，只有 `ST_DRIVER` 才是绿。在绘制处各自硬编码绿色，会让通道已经
   掉线的指示看起来还正常。

## 9. 已知限制

- 分页一次拉一页，不预取。翻页约 30~80ms。
- 没有 watch/断点面板（低频操作，ARM64 只有 6 个断点槽，误点就占满）。
- 进程列表一次拉全量（900+ 条），靠过滤框缩小，没做懒加载。

## 10. 地址簿（F4）与指针链条目

地址簿是"跨搜索留在手边的那几个值"，落盘在根目录 `memko-ui.track`，一行一条
`表达式<TAB>标签<TAB>类型`（已被 .gitignore 忽略）。冻结状态**不落盘**：重启后
设备端冻结表本来就空了，存下来只会显示一个假的"冻结中"。

每条地址是两种形态之一：

| 形态 | 写法 | 什么时候会失效 |
|---|---|---|
| 绝对地址 | `0x7e474cb000` | 目标进程重启 / 换存档 |
| 指针链（CE pointer path） | `libc.so+0x1a2b, 0x18, 0x2c0` | 模块基址变了也照常解析 |

链的语义与 CE 一致：`模块+off0` 是**指针位置**，读 8 字节得 p1，`p1+off1` 是下一个
指针位置……最后一级加完偏移就是值的地址（不再解引用）。首段也可以写绝对地址，
后面同样按"读指针再加偏移"走。模块名先按整名匹配，匹配不上退化为子串匹配
（`libil2cpp` 这类写法太常见）。

**为什么一定要支持链**：绝对地址在游戏重启后全变野指针，而"血量/金币"这类值的
稳定表达是"对象基址 + 成员偏移"。存链之后，重开游戏只要点一次"刷新全部"。

**添加口**：窗口顶部"标签 / 表达式 / 类型 → 添加"就是 CE 的 Add Address Manually；
另一条路是 F3「回溯到模块」结果里的「入簿」（§7），偏移不用手抄；结果表行右键还有
「回溯并存为链条目」——对这个地址直接跑一次回溯，自动把第一条可用链存进来（慢操作，
异步，只挑第一条：一次回溯可能几十条，替用户猜第三条没有意义）。

同一个地址已经在簿里时**原地升级**成链，而不是回一句"已在簿中"：链严格更好，
重启后还活着；标签和类型保持不变。链条目当场解析（必要时现拉一次模块列表），
解析不通 —— 模块找不到、指针为空、读指针失败 —— 就不入簿：存一条永远读不出来的
僵尸地址比拒绝更糟。入簿后立刻读一次值。

整型的显示以 `value_hex` 为准：qword 走 JSON 数字会被降成 double（超过 2^53 就变形），
值列显示精确十进制、tooltip 给十六进制。

**失败怎么显示**：值列 `—`，tooltip 给具体原因（第几级、空指针还是读不到）；地址列
链条目带 `*` 前缀，还没解析出来时显示 `(待解析)`。自动刷新不写日志，否则每轮几十行
会把有用信息顶掉。

**自动刷新是分片的**：一轮全刷的代价是「条数 ×（链长 + 1）」次同步 wire 往返——64 条
三级链就是 192 次，全压在同一帧的 UI 线程上，界面会一顿一顿。现在每 500 ms 只处理
8 条、游标轮转，64 条约 4 秒走完一轮；手工点「刷新全部」仍是全量，那是用户显式要的，
宁可等也要一次看齐。

**整型读值一律以 `value_hex` 为准，这是三处共用的口径**：`memko_read` 对
byte/word/dword/qword 会额外给 `value_hex`（`agentd/cmd_mem.c`），因为 `value` 走 JSON
double，`0xFFFFFFFFFFFFFFF0` 会回成 `18446744073709552000`。`do_read_one` 打日志、
`track_read_one` 填值、`resolve_addr_expr` 取指针，走同一个判断。曾经有一版注释断言
"`memko_read` 没有 `value_hex`"，照此只取 `value`——那句是错的，会把 qword 大值显示歪。

**脚本入口**（回归验证用 —— 地址簿的添加是 GUI 操作，脚本点不到）：

```bat
build\pc\memko-ui.exe --pid 2419 --track-add "libc.so+0x0" --track-label elf --track-type dword
build\pc\memko-ui.exe --pid 2419 --pointer-path 0x7e475b7a40 --path-depth 1 --path-lookback 0 --path-save 0 --type qword
```

第一条做"连接 → attach → 加一条 → 打印 `[row] ...`"；第二条做"回溯到模块 → 打印
`[chain] module+off expr=...` → 把第 N 条入簿"，参数 `--path-depth / --path-lookback /
--path-module / --path-type`。两条都不建窗口、不写 `context.json`；退出码 0 = 成功。

## 11. 驱动通道状态与一键重连

顶栏的状态圆点如实反映内核驱动通道（KO）的当前状态，不靠会话连接状态推断。判据是
`g_app.driver_state`（整数，取值见 `shared/wire_protocol.h` 的 `gg_engine_state_t`），
颜色集中由同一个取色函数决定，绘制处不许各自写死绿色。

### 三态与界面表现

| `driver_state` | 颜色 | 文案 | 同行表现 |
|---|---|---|---|
| `ST_DRIVER`（通道可用） | 绿 | `● <status>` | 「重连驱动」按钮灰掉，tooltip：通道正常，无需重连 |
| `ST_UNAVAILABLE`（通道不可用） | 橙红 | `● unavailable`（沿用 `status` 文本） | 补一句「通道不可用，点『重连驱动』」，按钮可点 |
| 其它（含 -1，状态未知） | 灰 | `● <status>`；`status` 为空显示 `● 未知` | 按钮可点 |

未连接时保持红色 `● 未连接`。圆点 hover 出 tooltip：状态码含义 + 最近一次重连的结果
或失败原因；没有过重连就只写含义。

### 异常时用户看到什么、点「重连驱动」会发生什么

通道不可用不一定是 KO 掉了，也可能是驱动节点丢失或自检未过。界面不猜原因，把 agentd
回的 `last_error` 原样落到日志和 tooltip。

点「重连驱动」走 `memko_kernel_status`，参数 `op="reconnect"`。agentd 端按
`close → attach → self-test → anon fd 存活检查` 重建整条通道：

- 成功：把响应里的 `state` / `state_str` 刷新回界面状态；日志记
  `驱动重连成功 state=... (...)`；顶栏短暂显示绿色「重连成功」；并
  `ui_publish("driver_reconnect")`。
- 失败：不改 `driver_state`（旧状态仍是最后一次如实知道的样子）；日志记完整原因；
  顶栏显示红色「重连失败: <原因>」约 12 秒。原因较长时内联按 UTF-8 字符边界截断到
  约 60 字节加省略号，完整原因在 tooltip 与日志里。失败不许静默。

重连是异步 job：`run` 在 worker 线程只发工具调用、写 job 自己的结构；`apply` 回到 UI
线程才改 `g_app` / 日志 / 发布事件。进行中按钮文案变「重连中…」并禁用，文件级防重入
标记与 `g_runner.busy()` 双保险。

### 被动刷新与自愈边界

已连接、有会话、worker 空闲且不在重连中时，界面每 3 秒投一次不带 `op` 的
`memko_kernel_status`（agentd fast-path 只读状态）；`apply` 里只有 `state` /
`state_str` 与当前值不同才更新并写一行日志，避免每轮刷屏。

**界面不做自愈**：通道掉线后的自动重试由 agentd 的 `driver_retry_loop` 在锁内按退避
完成；界面只如实反映状态，不主动重建通道。顶栏「连接设备」是 PC 会话级重连（重建
`session_t` + 拉 device_info），和这里的「重连驱动」（驱动通道热重建）不是一回事，
文案刻意分开。

### 字段名不对称（别照抄 conn.cpp）

两条命令的响应字段名不一样：

| 命令 | 整数状态 | 状态文本 | 附加 |
|---|---|---|---|
| `memko_device_info`（DEVICE_INFO） | `drv_state` | `drv_state_str` | — |
| `memko_kernel_status`（KERNEL_STATUS） | `state` | `state_str` | 本次重连成功带 `reconnected: true`；`error` 可为空 |

`conn.cpp` 填初始状态用的是前者；本模块两条 kernel_status 路径必须读后者。照抄
`drv_state` / `drv_state_str` 会拿到空值，状态一直显示未知。
