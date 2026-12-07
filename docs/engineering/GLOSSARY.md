# GLOSSARY.md — 本仓术语表

> 一个词只留一个正名。代码、对话、文档都用正名；旧叫法收进"别名"列，从此不再用。
> **数字不写在这里**：行数、工具数、护栏道数一律见 `PROJECT_MAP.md`。
> 新词出现当天补一行。改词条名之前先读 `NAMING.md`：标了"契约"的名字一动就断兼容。

| 正名 | 一句话定义 | 别名 / 别再这么说 | 细则见 |
|---|---|---|---|
| **Memko** | 本项目。目录名首字母大写，二进制、命令、工具名一律小写 | gg-mcp、GG-MCP、memko | `NAMING.md` |
| **GG** | 项目早期代号，如今只活在标识符里（`GGCMD_*`、`GGERR_*`、`build/gg-shared`）。是契约，不随改名走 | 拿它当项目名 | `NAMING.md` |
| **KO** | 内核模块（`.ko`）。本仓只有两个：`rw-driver` 与 `brk-driver` | 驱动、内核插件混着叫 | `DRIVER_MATRIX.md` |
| **rw-driver** | 内存读写模块：页表遍历读写物理内存，装匿名 inode fd 后走 ioctl | 读写驱动、mem 驱动 | `AGENTS.driver.md` |
| **brk-driver** | 硬件断点模块：perf_event 断点、多槽位、命中缓冲 | 断点驱动、hwbp 模块 | `AGENTS.driver.md` |
| **agentd** | 设备端 root 常驻进程 `memko-agentd`，管搜索、读写、冻结、监视与驱动对接 | 设备端、daemon、客户端 | `AGENTS.agentd.md` |
| **memko-mcp** | PC 侧 MCP 服务器 `memko-mcp.exe`，stdio 或 http 两种传输 | PC 端、server、服务 | `AGENTS.server.md` |
| **wire** | PC ↔ agentd 的传输协议：定长头 + JSON + AUTH + 分片。唯一事实源是 `shared/wire_protocol.h` | 协议、通信层、RPC | `PROTOCOL.md` |
| **驱动帧头** | agentd → KO 的 ioctl 帧（33B 头 + payload）。和 wire 是两件事，别名不许互换 | 内核协议、ioctl 协议 | `PROTOCOL.md` |
| **工具面** | 对外暴露的 MCP 工具集合：schema 与 handler 必须逐条对齐 | 工具列表、API | `PROJECT_MAP.md` §5 |
| **契约** | 两端或三方必须逐项一致的东西：wire 命令码、工具 schema、驱动命令码 | 约定、规范（太泛，别用） | `PROTOCOL.md` |
| **结果集** | 搜索命中的地址集合，跨工具、跨调用复用；可 save / load / refresh，有容量上限 | 搜索结果列表、命中列表 | `PROJECT_MAP.md` §5 |
| **搜索域** | 共享同一结果集的一组工具（精确 / 区间 / AoB / 模糊 / 指针） | 搜索模块 | `PROJECT_MAP.md` §5 |
| **冻结** | 持续把注册表里的值写回目标地址，不是"锁住内存" | 锁定、lock | `PROJECT_MAP.md` §9 |
| **监视** | 用硬件断点采集"谁在读 / 写这个地址"，产出命中条目 | 监控、watch（当名词用） | `AGENTS.agentd.md` |
| **命中条目** | 一次断点触发的记录：pc、模块归属、寄存器现场 | 命中、hit、日志 | `PROJECT_MAP.md` §5 |
| **会话** | attach 建立的目标绑定，带 pid 复用守卫；目标死了就是 `NO_SESSION` | 连接、session 混着叫 | `AGENTS.agentd.md` |
| **部署自证** | deploy 之后用哈希比对 + driver self-test 证明"设备上跑的确实是这一版" | 部署成功、脚本跑完了 | `README.md` 部署段 |
| **护栏** | `tests/unit/check_*.py` 这类跨文件一致性检查，挂在 `run_tests.bat` | 单测（护栏不是单测） | `PROJECT_MAP.md` §8 |
| **真机闭环** | deploy → itest 才算完成；编译绿、护栏绿都不算 | 测过了、跑通了 | `ACCEPTANCE.md` §2 |
| **源码事实源** | `ko/rw-driver`、`ko/brk-driver` 是 KO 源码唯一事实源，`build_ko.sh` 直接读；`build/rwProcMem33/` 是已冻结废弃的上游克隆，不可再编辑 | 快照、工作副本 | `AGENTS.md` 约定 |
| **探针** | 绕过 MCP，直接从设备读数据的临时二进制或脚本 | 测试程序、demo | `DEVICE_PROBE.md` |
| **靶场** | 真机验证用的真实目标（游戏或靶子进程），不是测试环境 | 测试服、沙箱 | `archive/` 实战记录 |

## 三条使用规则

1. **一个概念一个词**。同一件事出现第二种叫法，改这张表，不要让两个词并存。
2. **能替换长句才算术语**。用这个词省不掉一句解释，它就只是黑话，别收。
3. **能进代码才算术语**。当不了函数名、字段名、命令名的词，收进来只会误导后来的 agent。
