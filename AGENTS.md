# AGENTS.md — GG-MCP 工作区指令（每个会话自动加载）

## 项目一句话

内核驱动式内存修改服务：PC 上的 AI agent 通过 MCP 直接读写安卓游戏进程内存。
**只走 KO 内核驱动通道**，没有用户态回退（`check_kernel_only.py` 守这条）。

## 目录

顶层职责见 `docs/engineering/PROJECT_MAP.md`，那里是数字与结构的唯一出处。

## 构建与验证

```bat
scripts\build_pc.bat                 :: PC server（MinGW g++ -O3 -flto）
scripts\build_ndk.bat                :: 设备端 agentd（NDK r30 + capstone 5.0.1）
scripts\build_ui.bat                 :: PC 界面
scripts\build_ko.bat [all|rw|brk|release]   :: WSL 一键编两个 KO；release 同时打包
scripts\build_all.bat [pc|android|ko|release|all]

tests\unit\run_tests.bat             :: 单测 + 结构护栏（道数见 PROJECT_MAP）
scripts\test_all.bat                 :: 单测 + 集成 + 基准（缺前置会 SKIP）
tests\integration\run_itest.ps1      :: 真机（需 deploy.ps1 部署 + root）
```

**双入口，别一直跑慢的**：改完先跑 `pwsh scripts\check_fast.ps1`（几秒，只跑
Python 护栏与 ruff，不编译任何 C 代码）；合并前与提交前跑 `run_tests.bat` 全量。
快速入口不覆盖 C 单测，也不能替代全量。

KO 构建先编探针模块校验设备 BTF 布局，不等就 `GG_LAYOUT mismatch` 退出；
版本三元组与 `STRUCT_MODULE_SIZE` 在 `ko/build.env` 留空即自动推导，换内核不用手改。
机制细节见 `AGENTS.driver.md`。

## 硬约束

**真机纪律**：设备端改动必须 deploy → itest 才算闭环。编译绿不等于行为对；
护栏绿也不等于设备对（`run_itest.ps1` 用自带 itest 二进制，链同一份 `driver.c`，
但不是设备上跑的 agentd）。

**密钥**：驱动 key 运行期由 `insmod proc_key=<hex>` 传入，真值只在设备
`/data/adb/memko/agentd.conf`（0600）；PC 副本 `configs/agentd.local.conf`
供 `check_key_plaintext.py` 读取，两者都不入库。wire key 同级别：不入库、不入对话、不贴日志。
`.ko` 外流等于 key 失效，只能重编重部署。

**批处理**：`.bat` 一律 ASCII-only 注释。cmd 按 ANSI（GBK）解析批处理，UTF-8 中文
会吞掉 `^` 续行，脚本直接坏掉。

**文档边界**：数字只写在 `docs/engineering/PROJECT_MAP.md` 一处，其他文档写
"见 PROJECT_MAP"。`docs/research/` 是逆向笔记，仅限本仓，不外发。

**设备唯一**：`deploy.ps1`、`run_itest.ps1`、`insmod`/`rmmod` 之前先
`pwsh scripts\device_lease.ps1 -Action acquire -Serial <序列号> -Purpose "<干什么>"`，
用完 `-Action release`。序列号用 `adb devices` 查。租约在主仓根 `.device.lease`，
四棵 worktree 读同一份；拿不到就等，不要赌"应该没人用"。
卡住时 `-Action status` 看谁占着、占多久了。

## 并行（多 worktree / 多会话）

`docs` / `server` / `ko` / `ui` 四条可同时动，目录归属与合并顺序见
`docs/engineering/WORKSTREAMS.md`。不能并行的三处：

- `ui/` 按文件分主人，同一文件同一时刻只能一个主人；`app_state` 与 `main.cpp` 只在集成里改
- `ko/` 头文件与 `agentd/driver.h` 是同一处命令码，`check_kernel_cmd_sync.py` 要求三处同时一致
- 设备（见上条硬约束）

`codegraph` 索引只在主树 `Memko\.codegraph`，指向 master 工作区。分支树要用先
`codegraph sync`，否则查到的行号是别处的；单目录内查符号用 `grep` 更快。

## 分册（改代码前按主题读）

| 分册 | 什么时候读 |
|---|---|
| `AGENTS.driver.md` | 动 KO、读路径、hwbp、隐蔽性、构建配置 |
| `AGENTS.agentd.md` | 动搜索/结果集/冻结/监视/会话/handler |
| `AGENTS.server.md` | 动 wire、PC server、UI、工具 schema |

每册按主题分节，写的是"不能这么改"和"改完怎么验"；现状描述看 `docs/engineering/`。

## 约定

- **编码规则**：写任何代码前读 `docs/engineering/CODE_RULES.md`。C++ 与 Python
  各一套，每条都标了"谁来判定"——能静态判的进 `check_code_rules.py` /
  `check_py_rules.py`（都挂在 `run_tests.bat`），编译器与 lint 能判的靠编译选项和
  ruff，只能人工的不假装检查过。格式一律由 `.clang-format` / `ruff.toml` 决定，
  不手工调。
- 提交信息：`<域>: <动词开头的一句话>`（域 = agentd / server / wire / ko / scripts / docs / tests / chore）
- 新增工具三处同步：`schema.cpp`、`session.cpp` 的 `kTools[]`、agentd handler。
  前两处由 `check_dispatch_consistency.py` 守，第三处由 `check_wire_dispatch.py` 守
- 新增驱动命令码三处同步：`ko/` 头文件、`ko/` 实现、`agentd/driver.h`，
  `check_kernel_cmd_sync.py` 抓漏
- `ko/` 是 KO 源码唯一事实源：直接改 `ko/rw-driver` / `ko/brk-driver`，
  `build_ko.sh` 在 `build/ko_work/` 里构建，不碰入库目录。`build/rwProcMem33/`
  的工作副本已废弃（`sync_ko_src.py` 已停用），`check_ko_src_sync.py` 只抓"改错地方"
- 改任何文件名/目录名/标识符前先看 `docs/engineering/NAMING.md`：哪些能改、哪些是
  wire 契约不能改、改一次要同步哪几个脚本常量
- **流程**：动行为或契约前按 `docs/engineering/WORKFLOW.md` 对齐；收尾按它的三轴审查。
  术语用 `docs/engineering/GLOSSARY.md` 的正名，不另造同义词

<!-- aoci:begin -->
## AOCI 仓库认知

本仓库接入 AOCI 认知层。完整合同见 `docs/AOCI.md`。

- `aoci_rules` 取会话合同 → `aoci_overview` 建认知 → `aoci_maintain` 收尾
- 上下文压缩后不得沿用旧认知，必须重新 `aoci_overview`
- 不得以 Memory、源码、历史会话替代当前仓库认知；认知与源码冲突时以源码为准
<!-- aoci:end -->
