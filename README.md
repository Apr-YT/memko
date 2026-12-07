# Memko — 内核驱动式内存修改 MCP 服务

PC 上的 AI agent 通过 MCP 工具直接读写安卓游戏进程内存。链路：

```
MCP client ──JSON-RPC──▶ memko-mcp (PC) ──20B 头 + JSON──▶ adb forward tcp:34127
                                                                  │
                                                                  ▼
                                                           memko-agentd (设备 root)
                                                                  │
                                             ioctl([33B 头][payload]) 或 read()
                                                                  ▼
                                              rw-driver.ko (内存) / brk-driver.ko (断点)
```

**大白话**：普通修改器要往目标进程里塞代码或改系统调用，动静大、容易被反作弊盯上。Memko 把读写能力放进内核模块，agentd 只当传话的——不 attach 目标进程、不 hook syscall、没有用户态回退。通道断了就是断了，`kernel_status` 报 `state=unavailable`、读写直接报错，绝不偷偷换一条弱链路顶上。这是本项目的设计底线，具体机制见 `docs/engineering/PROJECT_MAP.md` §3。

## 最短路径

前置：Windows 主机、已 root 的安卓设备（KernelSU/Magisk）、adb、PowerShell 7（pwsh）、NDK r30、WSL（编 KO 用）。

```bat
scripts\build_all.bat                                       :: PC + agentd + 两个 KO
```

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File scripts\deploy.ps1   :: 部署 + 建转发 + 拉回 wire key
```

然后在 MCP 客户端注册 `memko-mcp.exe`（见下方"接入 MCP"），调一次 `memko_kernel_status`，返回 `state_str: "kernel-driver"` 即闭环。

多设备时用 `-Serial <设备号>` 指定目标；首次部署要用 `-NKMem` / `-NKBRK` 传入驱动节点 key。完整参数看 `scripts\deploy.ps1` 头部。

## 构建

```bat
scripts\build_all.bat                    :: 全部
scripts\build_all.bat pc                 :: 只建 PC 端（没装 NDK 时用这个）
scripts\build_pc.bat                     :: 单独建 memko-mcp.exe
scripts\build_ndk.bat                    :: 单独建 agentd（NDK r30 + capstone 5.0.1）
scripts\build_ui.bat                     :: PC 界面
scripts\build_ko.bat [all|rw|brk|release] :: WSL 里编 KO，release 顺带打包
```

产物：`build\pc\memko-mcp.exe`、`build\pc\memko-ui.exe`、`build\agentd\memko-agentd`、
`build\ko_built\rw-driver_*.ko` 与 `brk-driver_*.ko`。

KO 必须用设备 config 在 WSL 里编。`scripts/ko_layout_assert.h` 把设备 BTF 的布局写成静态断言，
构建前先编探针模块，不匹配就 `GG_LAYOUT mismatch` 退出——宁可编不出来，也不给你一个读错字段的模块。
版本三元组与 `STRUCT_MODULE_SIZE` 在 `ko/build.env` 留空即自动推导。换内核不用手改。

`ko/rw-driver/` 与 `ko/brk-driver/` 是 KO 源码的唯一事实源，直接在 `ko/` 里改；构建在
`build/ko_work/` 里做，产物落 `build/ko_built/`。`build/rwProcMem33/` 已冻结废弃、不可再
编辑，没有回写这一步。

## 部署与运行

`deploy.ps1` 做六步：推送 agentd 与脚本 → 加载两个 KO → 启动 agentd → 建立 adb forward →
同步 wire 握手密钥 → 检查 agentd 自检日志；然后再做一次部署自证（磁盘/内存 KO 哈希比对 +
driver self-test）。自证不过就是没部署成功，别只看"脚本跑完了"。

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File scripts\deploy.ps1 -Serial <设备号>
```

脚本已经建了 `adb forward tcp:34127 tcp:34127`，重连设备或换设备后要重建一次。

`configs\server.json` 由部署脚本生成，含设备 wire key，**不入库**；模板是
`configs\server.example.json`。设备侧对应文件在 `/data/adb/memko/agentd.conf`（0600）。
驱动 key 运行期由 `insmod proc_key=<hex>` 传入，wire key 同级别——两者都不进日志、不进对话、
不贴出来；`.ko` 外流等于 key 失效，只能重编重部署。

`memko-mcp.exe` 支持两种传输：

```bat
memko-mcp.exe --config configs\server.json --transport stdio
memko-mcp.exe --config configs\server.json --transport http --port 8788
```

stdio 给本地 MCP 客户端用（宿主管进程生命周期）；http 是 `POST /mcp` + `GET /healthz`，
默认只绑 127.0.0.1，绑 0.0.0.0 必须同时设 `--token`，否则启动即拒绝。

## 接入 MCP

在本地 MCP 客户端配置里加一个 stdio 服务器（路径按实际改）：

```json
{
  "mcpServers": {
    "memko": {
      "command": "<repo>\\build\\pc\\memko-mcp.exe",
      "args": ["--config", "<repo>\\configs\\server.json", "--transport", "stdio"]
    }
  }
}
```

新加的连接器要在宿主里重启应用或信任一次，`memko_*` 工具才会出现在工具列表。
接入后先调 `memko_kernel_status` 验链路；返回 `state_str: "kernel-driver"` 且 `drv_ready: true` 才算通。
如果报 `GGERR_NO_DEVICE`，先查设备 agentd 常驻进程是否还活着——集成测试用独立二进制直连驱动，
不依赖 agentd 常驻，所以 itest 全绿不代表 MCP 链路也通。

工具清单与分组见 `docs/engineering/PROJECT_MAP.md` §5，新增工具要同步 schema、handler 表和 agentd
三处，有护栏守着。

## 测试

```bat
tests\unit\run_tests.bat       :: 单测 + 结构护栏，PC 上可全跑
scripts\test_all.bat           :: 单测 + 集成 + 基准；缺前置会明确 SKIP
```

```powershell
pwsh -NoProfile -ExecutionPolicy Bypass -File tests\integration\run_itest.ps1   :: 真机
```

真机测试需要 root 设备 + adb + 已部署；脚本自己完成 NDK 编译、push、取 key、`su -c` 运行、判退出码。
`run_tests.bat` 找不到 python 会直接失败，护栏不允许静默跳过；确需跳过要显式设
`GG_SKIP_GUARDRAILS=1`。`scripts\benchmark.bat` 目前会报错退出——仓内没有基准源码。

**真机纪律**：设备端改动必须 deploy → itest 才算闭环。编译绿不等于行为对；护栏绿也不等于设备对——
itest 用自带的二进制链同一份 `driver.c`，但不是设备上跑的 agentd。测试道数、用例覆盖和已知债务见
`docs/engineering/PROJECT_MAP.md` §7–§9。

## 目录

```
agentd/   设备端（C, NDK arm64, root）：搜索/读写/冻结/监视/驱动对接
server/   PC 端（C++17）：MCP 协议、会话、wire 客户端
ui/       PC 界面（C++17 + imgui）
ko/       内核模块源码事实源（rw-driver 内存 / brk-driver 断点）与上游资料
shared/   wire 协议唯一事实源（wire_protocol.h）
tests/    unit / integration / regression
scripts/  构建、部署、测试、KO 同步与校验
docs/     engineering/ 活跃文档；reference/ 外部参考；research/ 逆向笔记；archive/ 历史归档
tools/    一次性逆向脚本与 Python 客户端库
```

## 文档入口

- `docs/README.md` — 按主题查哪篇。
- `docs/engineering/PROJECT_MAP.md` — 现状与数字的**唯一出处**，其余文档只写"见 PROJECT_MAP"。
- `AGENTS.md` + `AGENTS.agentd.md` / `AGENTS.driver.md` / `AGENTS.server.md` — 改代码前按主题读，
  写的是"不能这么改"和"改完怎么验"。
- `docs/research/` 是逆向笔记，仅限本仓，不外发。

命名约定见 `docs/engineering/NAMING.md`：Windows 目录写 `Memko`，二进制、命令、工具名一律小写
（`memko-mcp.exe`、`memko_*`）。改文件名、目录名、标识符前先读那份。
