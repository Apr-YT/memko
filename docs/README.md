# GG-MCP 文档索引

> 数字只在 [engineering/PROJECT_MAP.md](engineering/PROJECT_MAP.md) 一处维护。
> 本文件只回答"想了解什么，该读哪篇"。

四层：`engineering/`（当前有效）、`reference/`（外部技术参考）、`research/`（逆向笔记，
仅限本仓）、`archive/`（历史归档，不维护）。

## 查什么读哪篇

| 我想知道 | 读这篇 |
|---|---|
| 现在有哪些模块、多少行、什么能跑 | [PROJECT_MAP.md](engineering/PROJECT_MAP.md) |
| 改代码前有哪些坑不能踩 | 根目录 `AGENTS.md` + 三个分册 |
| 组件怎么串、链路怎么走 | [ARCHITECTURE.md](engineering/ARCHITECTURE.md) |
| 跨组件的约定与不变量 | [DESIGN.md](engineering/DESIGN.md) |
| wire 帧 / 命令码 / 驱动 33B 头 | [PROTOCOL.md](engineering/PROTOCOL.md) |
| 驱动能力与哪个 .ko 能用 | [DRIVER_MATRIX.md](engineering/DRIVER_MATRIX.md) |
| 改完算不算完成、怎么验 | [ACCEPTANCE.md](engineering/ACCEPTANCE.md) |
| 下一步做什么 | [BACKLOG.md](engineering/BACKLOG.md) |
| 换机器怎么把 agentd / KO 编出来 | [TOOLCHAIN.md](engineering/TOOLCHAIN.md) |
| 不走 MCP，直接从设备扒内存 | [DEVICE_PROBE.md](engineering/DEVICE_PROBE.md) |
| 触摸注入为什么现在调不通 | [TOUCH.md](engineering/TOUCH.md) |
| PC 界面怎么用、怎么改 | [GG_UI.md](engineering/GG_UI.md) |
| 界面拆分后函数/导出符号有没有搬丢 | [UI_SPLIT_SPEC.md](engineering/UI_SPLIT_SPEC.md) |
| 指针链怎么搜、有什么限制 | [POINTER_PATH.md](engineering/POINTER_PATH.md) |
| UE4 对象/坐标怎么定位 | [UE4_REFLECTION.md](engineering/UE4_REFLECTION.md) + [reference/UE4_ESP_TECH.md](reference/UE4_ESP_TECH.md) |
| 某个名字为什么这么叫、要不要改 | [NAMING.md](engineering/NAMING.md) |
| 某个词在本仓指什么、能不能换个叫法 | [GLOSSARY.md](engineering/GLOSSARY.md) |
| 动手前怎么对齐、收尾怎么审 | [WORKFLOW.md](engineering/WORKFLOW.md) |
| 某次改动当时怎么想的 | [archive/](archive/)（尤其 DELIVERY_LOG_2026H2.md） |

## 工程文档（`engineering/`，17 篇）

**现状类**——事实必须准，数字一律指向 PROJECT_MAP：

| 文件 | 用途 |
|---|---|
| [PROJECT_MAP.md](engineering/PROJECT_MAP.md) | 现状唯一入口：进程边界、链路、各模块行数、63 工具面、驱动命令、构建/测试能力、债务。 |
| [ARCHITECTURE.md](engineering/ARCHITECTURE.md) | 组件划分与数据流、KO 加载与开机启动顺序、已删链路、部署物。 |
| [DESIGN.md](engineering/DESIGN.md) | 跨组件不变量：信任边界、失败语义、锁层级、会话身份、单帧上限、限额表。 |
| [PROTOCOL.md](engineering/PROTOCOL.md) | wire 协议（20B 头 + JSON + AUTH + 分片）与驱动协议（33B 头、两组命令码、命中条目）。 |
| [ACCEPTANCE.md](engineering/ACCEPTANCE.md) | 验收清单与"不算完成"的四种情况。 |
| [DRIVER_MATRIX.md](engineering/DRIVER_MATRIX.md) | 驱动能力矩阵、工具×驱动依赖、KO 版本与构建要求。 |
| [TOOLCHAIN.md](engineering/TOOLCHAIN.md) | 工具链实况与 KO 构建链（WSL、设备 config、布局 assert）。 |

**设计与专项类**：

| 文件 | 用途 |
|---|---|
| [BACKLOG.md](engineering/BACKLOG.md) | 未闭环待办 + 明确不做 + 性能基线。已完成的历史在 `archive/`。 |
| [TOUCH.md](engineering/TOUCH.md) | 内核虚拟触摸设计稿（驱动侧未实现）：三条路径分工、实现规格、内核硬约束、伪装措施。 |
| [GG_UI.md](engineering/GG_UI.md) | PC 界面：异步队列、分页、批量写入、与 AI 联动的两条文件通道。 |
| [UI_SPLIT_SPEC.md](engineering/UI_SPLIT_SPEC.md) | `ui/` 分文件拆分的验收契约：11 个编译单元、67 个跨 TU 导出函数，函数体/符号/告警三条判据与复核命令。 |
| [POINTER_PATH.md](engineering/POINTER_PATH.md) | `memko_pointer_path` 的编址约定、回溯算法、锚点选择、已知限制。 |
| [UE4_REFLECTION.md](engineering/UE4_REFLECTION.md) | UE4 反射定位方法：签名→命中→反汇编→全局地址。 |
| [DEVICE_PROBE.md](engineering/DEVICE_PROBE.md) | 绕过 MCP，直接用探针从设备读数据。 |
| [NAMING.md](engineering/NAMING.md) | 命名审计：目录/文件/标识符/对外契约对不上的地方，四波改法与代价。 |
| [GLOSSARY.md](engineering/GLOSSARY.md) | 术语表：一个词只留一个正名，别名在此收编，数字一律指向 PROJECT_MAP。 |
| [WORKFLOW.md](engineering/WORKFLOW.md) | 动手前的对齐、实现时先让检查红、收尾的三轴审查与判据。 |

`audit/REVIEW_2026-12-01.md` 是最近一次代码审查记录（未合并项在 BACKLOG）。
`audit/AUDIT_FIX_2026-12-06.md` 是外部审计的修复回执：12 条怎么改的、验到哪一步、
真机还差什么。

## 参考（`reference/`）

| 文件 | 用途 |
|---|---|
| [UE4_ESP_TECH.md](reference/UE4_ESP_TECH.md) | UE4 ESP 技术参考：GWorld 链路、实体遍历、坐标读取。 |

## 逆向笔记（`research/`，4 篇合集）

> 仅限本仓内部，不外发。2026-11-27 由 10 篇按主题合并，正文逐字保留。

| 文件 | 覆盖 |
|---|---|
| [腾讯ACE检测机制合集.md](research/腾讯ACE检测机制合集.md) | CF 检测架构与采集面、云下发检测文件解包、三角洲 ACE 集成与坐标 shellcode 加密 |
| [CF逆向合集.md](research/CF逆向合集.md) | CF ESP 数据面框架、Pandora SDK Lua `_G` 定位 |
| [ESP技术路线与矩阵绘制.md](research/ESP技术路线与矩阵绘制.md) | FPS ESP 完整路线、矩阵绘制教程、Unity Camera ICall 定位 |
| [坐标加密与识别.md](research/坐标加密与识别.md) | 坐标 7 种加密形式与破解链、加密类型判别决策树 |

## 归档（`archive/`）

**不维护，只追溯。** 里面的工具数、行数、测试结论都是当时的，不当现状用。

| 组 | 文件 |
|---|---|
| 交付与流程 | `DELIVERY_LOG_2026H2`、`SOURCE_REVIEW_20261023`、`DOC_AUDIT_20261023`、`RING_REVIEW_20261103` |
| 移植与踩坑 | `RWPROC33_PORTING`（rwProcMem33 适配、崩溃定位、hwbp 修复原文）、`HWBP_CRASH_HELP`、`VERSION_MATCHING`（已作废） |
| 审计 | `audit/` 下 6 篇：2026-10-21 基线/缺陷/总结、2026-10-22 联合审计、rwproc33 崩内核根因 |
| 已完成的方案 | `MAIN_C_SPLIT`、`CODE_REFACTOR`、`MERGE_PLAN`、`OPTIMIZATION_SUMMARY` |
| 审查与调研 | `CODE_REVIEW_2026-10-21`、`CHECKPOINT_REVIEW_REPORT`、`PEER_REVIEW_2026-10-23`、`COMMUNITY_TOOLS_SURVEY` |
| 实战与历史 | `PRACTICE_HILLCLIMB`、`DEVICE_STATUS_6.12.69`、`HANDOVER`、`AGENTD_HISTORY`、`CHANGELOG_CLOSED`、`MEMORY`、`OLD_INDEX` |

## 维护约定

1. **数字只写一处**：`PROJECT_MAP.md`。改代码导致事实变化时改那一处，其他文档只留指针。
   逐处替换数字正是 2026-10-23 那次大面积漂移的成因。
2. **新增文档必须挂进本索引**，否则等于不存在。
3. **放哪一层**：能指导当前决策 → `engineering/`；记录"当时怎么想/怎么做" → `archive/`；
   与代码版本无关的逆向笔记 → `research/`。判据是"半年后还要不要照着它做事"。
4. **归档文档在文首标状态**（"快照"/"已作废"/"已完成"），不靠文件名让读者猜。
5. **移动或改名后核对链接**（markdown 相对链接 + 纯文本 `docs/xxx.md` 两类）。
6. `AGENTS.md` 与三个分册只放**约束与判据**；现状与数字指向本索引与 PROJECT_MAP。
