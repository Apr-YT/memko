# ACCEPTANCE.md — 验收清单

> 做完一批改动，按这张表判断"能不能算完成"。✅ 本机可验；📱 必须真机。
> 历史验收记录在 `archive/`，不要拿那些勾当现状。

## 1. 本机必过（每次改代码）

| # | 项 | 判据 | 命令 |
|---|---|---|---|
| 1 | PC 编译 | 退出码 0，无 warning | `scripts\build_pc.bat` |
| 2 | agentd 编译 | 退出码 0，`-Wall` 零告警 | `scripts\build_ndk.bat` |
| 3 | KO 编译 | 布局校验 12 项 OK、CRC 修补 `missing=0` | `scripts\build_ko.bat all` |
| 4 | 单测 | 全部用例通过 | `tests\unit\run_tests.bat` |
| 5 | 结构护栏（道数见 `PROJECT_MAP`） | 全部退出码 0，且 SKIP 数必须是 0 | 同上自动执行 |
| 6 | 工具面一致 | `schema N / session N` 且 N 相等 | `python tests\unit\check_dispatch_consistency.py` |
| 7 | 工具参数 | `ERR 0`（WARN 逐条解释） | `python tests\unit\check_tool_params.py` |
| 8 | 驱动命令码三方同步 | `ko/` 头 = `ko/` 实现 = `agentd/driver.h`，已知分叉外无 ERR | `python tests\unit\check_kernel_cmd_sync.py` |
| 9 | KO 快照同步 | `OK (40 source files identical)` | `python scripts\check_ko_src_sync.py` |
| 10 | MCP 冒烟 | stdio 起真进程，`tools/list` 项数与 schema 一致（63） | `tests\regression\test_stdio_smoke.py` |

## 2. 必须真机（设备端改动才算闭环）

| # | 项 | 判据 |
|---|---|---|
| 1 | 驱动自检 | `memko_kernel_status` → `state=1 kernel-driver`，`error` 空 |
| 2 | 全链路 itest | `deploy.ps1` → `run_itest.ps1` **ALL PASS** |
| 3 | 隐蔽性 | `check_stealth.sh` 全 PASS（当前 30 项，含"功能仍正常"那一项） |
| 4 | 搜索 | 精确 / 区间 / AoB / 模糊 init+refine 各一条命中，数量与预期一致 |
| 5 | 读写 | `read_bytes` 读到 ELF 头 `7f454c46`；`write` 后回读一致 |
| 6 | 冻结 | 冻结后目标自增值被压住；解冻后恢复 |
| 7 | 区域快照 | dump → 值漂移 → restore → 读回相等 → 再漂移（证明真写回）→ 篡改文件被 FNV 拒 |
| 8 | 硬件断点 | `watch_set` → 触发 → `watch_poll` 有命中（含 pc/模块归属）→ `watch_clear` |
| 9 | 触摸 | `ghost_tap` 落在目标按钮上，UI 有响应 |
| 10 | 会话守卫 | 目标被 kill 后 `read` 返 `NO_SESSION`，不落到新进程上 |
| 11 | 未认证拒绝 | 不带 key 的 wire 连接调非 PING 命令 → `PERM` |

⚠️ **itest 用的是自带二进制（链 `driver.c`），它绿了不等于设备上的 agentd 是新版。**
判设备端行为前必须先 `deploy.ps1`。

## 3. 真机步骤

```powershell
scripts\build_pc.bat
scripts\build_ndk.bat
scripts\build_ko.bat all          # 改了驱动才需要

scripts\deploy.ps1                # push / insmod / adb forward / 起 agentd，拉回 wire key

build\pc\memko-mcp.exe --config configs\server.json   # 再调 memko_kernel_status，期望 state=1

tests\integration\run_itest.ps1
1..5 | ForEach-Object { tests\integration\run_itest.ps1 }   # 冻结/回滚类时序用例连跑 5 轮

# 改了驱动或通信层，另跑：
scripts\check_stealth.sh
tests\integration\run_hwbp_smoke.ps1
```

## 4. 不算完成的情况

- 只过编译、没跑护栏——工具数不齐、schema 与 handler 不对应，编译期查不出。
- 只过 itest、没重新部署——验的是旧二进制。
- 只跑单轮 itest——冻结与回滚依赖时序，单轮绿不代表稳定。
- `ITEST ALL PASS` 就宣布 hwbp 没问题——hwbp 段探测失败会打 `[skip]` 继续，
  必须看到 `bp id` 那两行。
- `benchmark.bat` 报错当成跳过——仓内无基准源码，它只会失败退出。
