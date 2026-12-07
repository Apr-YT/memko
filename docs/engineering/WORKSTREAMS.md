# 并行工作流：目录所有权与共享资源约定
#
# 为什么要这份表：多个会话同时改同一个仓库时，出问题的从来不是需求冲突，
# 而是两个会话写同一个文件、同一个工作区、同一台设备。规则只有一条——
# **一个目录同一时间只有一个主人**，其余都从这里推导。
#
# 机制细节（worktree 怎么建、设备怎么租）见 §3、§4。

## 1. 工作流与所有权

| 工作流 | 分支 | 独占目录 | 独占资源 |
|---|---|---|---|
| 集成 | `master` | 仓库根（只合并，不写业务代码） | `master` 分支、`-FixDocs`、发版 |
| 界面 | `workstream/ui` | `ui/` | 唯一一台能跑 UI 的显示环境 |
| 设备端 | `workstream/agentd` | `agentd/`、`shared/` | **设备**（整台，见 §4） |
| 驱动 | `workstream/ko` | `ko/`、`build/rwProcMem33/` | **设备**、WSL 内核树 |
| 服务端 | `workstream/server` | `server/` | — |
| 文档与工具 | `workstream/docs` | `docs/`、`scripts/`、`tests/` | `PROJECT_MAP` 数字（见 §3） |

跨流的文件（谁都不许私自改，要走集成）：

- `server/mcp/schema.cpp` + `server/session.cpp` 的 `kTools[]`：新增工具必须同一人同一次改完，
  `check_dispatch_consistency.py` 只认"三处一致"。
- `agentd/driver.h` 命令码 + `ko/` 头文件：新增命令码同理，`check_kernel_cmd_sync.py` 守。
- `AGENTS*.md`：改之前先在集成流里说一声。

**设备端流暂未单独建树**（分支名留给 `workstream/agentd`）。原因是 `agentd/` 的改动
经常同时要动 `ko/` 头文件里的命令码，两条流都得改同一处时，分树只是多一次跨树同步。
需要时按 §4 补一条 `git worktree add`，再把 `agentd/`、`shared/` 的所有权从
"共用"改成"独占"即可。

## 2. 为什么界面只能一个主人

`ui/main.cpp` 是单文件（三千多行），两个人同时改必然冲突，而且冲突点在同一个
函数里，合并时没法判断谁的语义对。想再多开一路，得先把它拆成
`ui/track.cpp` / `ui/results.cpp` 这类分文件——那是独立的一次重构，不是并行手段。

## 3. 共享资源怎么串行

### 设备（只有一台）

`deploy.ps1` 会停 agentd、`rmmod` 驱动、必要时让设备重启。两个会话同时部署，
设备状态会坏在没人认领的时刻。所以设备是**租约制**：

```powershell
pwsh scripts/device_lease.ps1 -Action acquire -Serial <序列号> -Purpose "验证 X"
# ... 干活 ...
pwsh scripts/device_lease.ps1 -Action release
```

租约写在仓库根的 `.device.lease`（不入库）。已被别人占用时会拒绝，并打印占用者、
用途和起始时间；超过 2 小时视为过期（进程可能已死），可用 `-Force` 抢占并在
日志里留下记录。

### 文档数字

`tests/unit/check_doc_numbers.py` 会按源码行数改写 `PROJECT_MAP.md`。**只有集成流
能跑 `-FixDocs`，只在所有分支合并完之后跑一次，且工作区必须干净**。

这条不是洁癖：`-FixDocs` 数的是**工作区文件**的行数，不是 HEAD 的行数。在带
未提交改动的树上跑，等于把别人的半成品行数写进文档——实测过一次，`ui/main.cpp`
带在制改动时写进去的是 4,064 行，而干净提交是 3,706 行，于是所有干净工作树
`doc-numbers` 全部报错，而报错位置离原因很远。

各工作流自己跑会把数字改成"我这棵树的行数"，合并后必然对不上。

`check_fast.ps1 -FixDocs` 现在会**硬拦**：被统计的目录（`ui` / `agentd` / `server` /
`ko` / `shared`）里有未提交的 `.c/.cpp/.h` 改动时，直接拒绝改写并打印脏文件清单，
不再靠人记住。实测过两种情形——脏树上拒绝且 `PROJECT_MAP` 一字未动，干净树上照常
修回被故意写错的数字。

**分支上 `doc-numbers` 报红是正常的**：任何一个流只要改了 `.c/.cpp/.h` 的行数，
它自己那棵树就跟 HEAD 记录的字符串对不上。不要为了"全绿"去跑 `-FixDocs`——
那会把本流的行数推上主干，把干净树弄红。正确做法是留着红，合并后由集成统一重算。
只有 `doc-numbers` 一项红、其余全绿，就是这个状态；别的项红才是真问题。

### KO 工作副本

`build/rwProcMem33/` 是驱动源码的唯一可编辑处，`ko/` 是入库快照，靠
`sync_ko_src.py` 单向回写。所以驱动流独占这两处，别人不许碰。

## 4. worktree 与初始化

每个工作流一棵独立工作树，避免共用 `git index` 与工作区：

```powershell
git worktree add D:\compile\Memko-ui   workstream/ui
git worktree add D:\compile\Memko-srv  workstream/server
git worktree add D:\compile\Memko-ko   workstream/ko
git worktree add D:\compile\Memko-doc  workstream/docs
```

新工作树里没有那些**不入库但构建/运行需要**的本地资产（`configs/server.json`
的 wire key、`configs/agentd.local.conf`、`build/devmod` 符号连接、字体），
建完必须跑一次：

```powershell
pwsh scripts/worktree_bootstrap.ps1 -Target D:\compile\Memko-srv
```

脚本只补缺失项，重复跑无副作用。

**当前实际存在的四棵**（`git worktree list` 为准）：

| 树 | 分支 |
|---|---|
| `D:\compile\Memko` | `master`（集成区） |
| `D:\compile\Memko-srv` | `workstream/server` |
| `D:\compile\Memko-ko` | `workstream/ko` |
| `D:\compile\Memko-doc` | `workstream/docs` |
| `D:\compile\Memko-ui` | `workstream/ui` |

设备端流按 §1 末尾的说明暂未建树。

## 5. 合并协议

1. 工作流在自己的分支上完成，交付"改了什么 + 验到什么程度"（编译 / 护栏 / 真机）。
2. 集成方按依赖顺序合并：`docs` → `server` → `agentd` → `ko` → `ui`。
   顺序不是随意定的，前一个流的产物是后一个流的输入（比如 server 的工具名要先定）。
3. 每合并一个就跑一次 `check_fast.ps1`；全部合完后跑一次 `-Only doc -FixDocs`，
   再跑全量护栏 + 单测。
4. 真机验证在合并后做，期间持设备租约，其它流不得部署。
5. 未经集成合并的分支不推送远端。
