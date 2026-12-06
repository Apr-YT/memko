# OPT_REVIEW.md — 全功能优化审查记录（2026-12-07）

> 对 63 个工具按功能域逐个审查：先量，再看代码，有明确收益就改并实测，测不出收益就不做。
> 本文只记结论、数据和取舍；改法的细节在代码注释与各专项文档里。未闭环项在
> [BACKLOG.md](BACKLOG.md)。

## 1. 方法

- **延迟普查**：`tests\bench\tool_survey.py` 用 bench 靶子（10 MB）按"最小安全参数"把每个工具调
  5–20 次取中位数。有副作用的工具只对靶子做并还原；会碰真实屏幕的 `ghost_tap/swipe` 与
  `module_unhide` 不在范围内。报错的调用记 ERR。
- **判据**：改前改后同一台设备（134d2f8）、同一靶子、同一脚本；`n ≥ 10` 的取 p50。收益落在
  设备抖动之内（约 ±15%）就不算收益。
- **验证顺序**：clang-format → 快护栏 `scripts\check_fast.ps1` → 编译 → 部署 →
  `tests\integration\run_itest.ps1`（真机集成测试）→ 全量 `tests\unit\run_tests.bat`。
  每个缺陷修复都配一条能在旧代码上失败的单测。

## 2. 结论总表

| 功能域 | 发现 | 处理 | 改前 → 改后 |
|---|---|---|---|
| 结果集保存 | 2,559 条起保存的是半截 JSON，load 报 corrupt | 已修 | save 成功但不可加载 → 2,559 条完整往返 |
| 模糊/精确 refine | `memko_search_refine(op="undo")` 报 invalid op | 已修 | ERR → 0.60 ms |
| 冻结线程 | 停止要等它睡醒，detach / 换目标多等一个间隔 | 已修 | 100.24 → 0.56 ms |
| AoB 搜索 | 每个字节位置调一次 memcmp | 已修 | 45.03 → 3.4–4.4 ms |
| 进程列表 | 每个进程打开 status 逐行找 Uid | 已修 | 25.95 → 17.78 ms |
| 触摸 | 负数 / 超屏坐标原样下发，负数强转是未定义行为 | 已修（两端校验） | — |
| 单值读取 | qword ≥ 2^53 时 `value` 丢精度 | 补 `value_hex` | — |
| 结果集逐条读值 | 0.44–0.73 µs/条 | 不做（收益不抵复杂度） | — |
| 屏幕差分 | 120–140 ms，成本在 `screencap` 本身 | 不做（无可行替代） | — |
| 区域还原 | 备份文件不记录来源进程 | 待决（见 §5） | — |

普查覆盖 56 个调用（部分工具按参数拆成多行）。改前 7 个 ERR：2 个是真问题（结果集保存、
refine undo），5 个是脚本自己的参数或顺序问题（已修正脚本）。改后 0 个 ERR。

## 3. 逐项记录

### 3.1 结果集保存被截断（缺陷）

`results_serialize` 按每条 24 字节开缓冲，但地址和值两条数组加起来每条要 ~34 字节。
2,559 条就把缓冲写满，循环在 `cap - 24` 处提前停住，落盘的是半截 JSON —— `results_save`
回报成功，`results_load` 报 `corrupt saved set`。小结果集（几十条）不会触发，所以之前没发现。

改法：缓冲按每条 48 字节开，放不下直接返回 NULL（save 报 `result set empty`），不再静默
截断。单测 `test_search` 14b 用 3,000 条 12 位十六进制地址做往返；在旧代码上失败、新代码上通过。
真机：2,559 条 save → load `count=2559`。

### 3.2 `refine op=undo` 两端不一致（缺陷）

schema 把 `undo` 列在 `memko_search_refine` 的 op 枚举里，agentd 也认字符串 `"undo"`，但 PC 端
`norm_op` 漏了这一条，按 schema 调用会得到 `invalid op`。`memko_search_undo` 自己拼
`op="undo"` 绕过了规范化，所以只有这一条路径是坏的。

改法：`wire_protocol.h` 增加 `REFINE_UNDO = 0`；PC 端把 `"undo"` 与数字 0 都规范化成它；agentd
数字分支同样接受 0。单测 `test_session` d3 补了四条断言。真机：`refine undo` 0.60 ms、
`search_undo` 0.51 ms，均正常返回。

### 3.3 冻结线程停不下来（性能）

冻结线程每轮写完后 `usleep(100ms)`，`freeze_stop` 靠 `pthread_join` 等它退出 —— detach 和换目标
（attach 会先 `session_drop`）都要多等最多一个间隔。

改法：轮间等待改成条件变量上的 100 ms 定时等待（`CLOCK_MONOTONIC`），`freeze_stop` 置位后广播，
线程立刻醒来退出。中途试过 5 ms 切片轮询（detach 降到 5 ms），但空转线程每秒要醒 200 次，
条件变量版没有这个代价：空闲时仍然 100 ms 才醒一次。

真机（n=20）：detach 空表 p50 0.69 ms（最小 0.49，最大 1.22），有 1 条冻结 p50 0.54 ms
（0.42–0.83）。改前 100.24 ms。

### 3.4 AoB 逐字节比较（性能）

无通配的 AoB 在每个字节位置调一次 `memcmp`，10 MB 靶子 45 ms，绝大部分是调用开销；精确搜索
同样的内存只要 3–4 ms。

改法：以 pattern 里第一个"整字节确定"的字节为锚点，用 `memchr`（libc 的 NEON 实现）跳过绝大
多数位置，锚点命中才做比较。社区签名常用的半字节通配（`?8`、`??`）不当锚点；全是半字节通配
的 pattern 退回逐位置比较。单测 `test_aob` 补了"首字节通配、锚点后移"和"无锚点"两组。
真机：45.03 → 3.40 / 3.78 / 4.42 ms（三轮），约 10–13 倍。

### 3.5 进程列表的 uid（性能）

`process_uid` 打开 `/proc/<pid>/status` 逐行找 `Uid:`，920 个进程各一次 open 加约 30 次 `fgets`。

改法：`stat("/proc/<pid>")` 取进程属主，一次系统调用。语义上有细微差别：这里是进程属主，
不是 status 第一列的 real uid，两者只在 setuid 过的进程上不同。抽查 system_server 1000、
SystemUI 10226 / 99910226，920 个进程无未知值。真机：25.95 → 17.78 ms（−32%）。剩余时间
是每个进程读 cmdline 与 comm，不再优化。

### 3.6 触摸参数校验（已知缺口）

`cmd_touch.c` 头部原本就记着"schema 层没钳制"：坐标直接 `(uint32_t)valuedouble`，负数与 NaN
的强转是未定义行为，超屏坐标原样交给驱动。

改法：`wire_protocol.h` 定义 `GG_TOUCH_COORD_MAX = 16383`、`GG_TOUCH_MS_MAX = 60000`（不按机型
写死分辨率）；schema 给坐标与时长加 `minimum` / `maximum`；PC 端 `tool_ghost_tap/swipe` 与
agentd `h_ghost_tap/swipe` 用同一组上限兜底（stdio 直调不经过 schema）。滑动时长下限取 1。
单测 `test_session` g1 验证非法参数不会发到设备。真机：`x=-1`、`y=99999`、`ms=0` 均返回
BAD_REQUEST。**没有在设备上注入真实触摸**，合法坐标的注入路径本轮未复测。

### 3.7 单值读取的精度

`memko_read` 的 `value` 是 JSON 数字，qword ≥ 2^53 时丢低位（例如 `0xFFFFFFFFFFFFFFF0` 会回成
18446744073709552000）。`get_results` 早就同时给十进制字符串和 `value_hex`，这里补齐：整数
类型附 `value_hex`，`value` 仍保留数字类型，现有调用方不受影响。

### 3.8 看过但不做的

- **结果集逐条读值**：`results_refresh` 实测 0.73 µs/条（64 MB 靶子 16,383 条 11.9 ms）、
  0.44 µs/条（system_server 100,000 条 44.1 ms）。地址严格连续时已经合并读；按页再合并最多省
  几十毫秒，却要处理短读回退，不值得。
- **屏幕差分**：64×64 的 ROI 也要 120–140 ms，成本在 `screencap` 进程的启动与整帧采集上，
  与 ROI 大小无关。直接读 framebuffer 在这台设备上没有可靠路径，不动。
- **`freeze_serialize`**：按每条 96 字节开缓冲（实际最坏 85），末尾有溢出检查，没有 3.1 的问题。

## 4. 审查过、未发现需要改的部分

- **读写**：单值读对短读报错；`len` 先判范围再转整数；写对短写报错；`bytes` 类型不允许单值读写。
- **区域备份 / 还原**：文件名走 `gg_safe_result_name`，长度上限 `GG_DUMP_MAX_BYTES`；还原前完整
  校验 FNV，校验不过拒绝写回；短写报错并带上已写字节数。
- **冻结表持久化**：加载是全有或全无，损坏文件不碰现有表；`safe_mode` 下拒绝加载。
- **指针 / 注解 / 协议分发**：普查延迟均在 12 ms 以下，未发现异常路径。
- **本轮没有深入看的**：`memko_shell`（配置里是关闭的，普查没有执行它）；内核驱动（本轮未改，
  上一轮外部审计的 12 条已闭环，见 BACKLOG）。这两块只做了延迟普查，不算审过。

## 5. 待决（需要你拍板）

- **区域还原不校验来源进程**：备份头只记地址、长度、校验和。把 A 进程的备份还原到当前 attach 的
  B 进程，地址可写就会写进去。要拦需要改文件格式（加进程名并升版本，旧备份要兼容读取）。
  "重启游戏后把备份还原到新进程"是合理用法，所以不能按 pid / starttime 拦，只能按进程名拦。
- **`watch.stop` 是普通 int**：`watch_loop` 跨线程读它，没有用原子量。实际平台上一致，但严格
  说是数据竞争。改成 `_Atomic` 很小，但断点路径本轮没有真机复测，留到下次动 watch 时一起做。

## 6. 复测

```powershell
python tests\bench\tool_survey.py --out build\tool_survey_after.md   # 约 1.5 分钟，期望 0 个 ERR
pwsh -NoProfile -File scripts\run_one_test.ps1 test_search           # 14b 保存往返
pwsh -NoProfile -File scripts\run_one_test.ps1 test_aob              # 锚点两组
pwsh -NoProfile -File scripts\run_one_test.ps1 test_session          # d3 undo、g1 触摸校验
```

本轮结果：itest ALL PASS（句柄 = 1）；全量单测各二进制全部通过；`check_fast` 代码类护栏全过。
设备端 `check_stealth.sh` 本轮未跑：这条 `adb shell su` 命令在无人值守下需要人工点一次授权，
没有执行。下次在电脑前时跑一遍即可（agentd 本轮改过并已重新部署）。
