# DESIGN.md — 跨组件约定与不变量

> 现状数字见 [PROJECT_MAP.md](PROJECT_MAP.md)，字段与命令码见 [PROTOCOL.md](PROTOCOL.md)。
> 本文只写"读代码不容易一眼看出"的约定：边界、锁、失败语义、以及为什么非得这样。

## 1. 信任模型

| 组件 | 身份 | 暴露面 | 信任 |
|---|---|---|---|
| MCP client | 普通用户进程 | —— | 不可信 |
| `memko-mcp.exe` | Windows 普通用户 | stdio；或 `127.0.0.1:8788/mcp` | 半可信：持有 wire key，本身不是安全边界 |
| `memko-agentd` | **设备 root** | `127.0.0.1:34127`（只绑回环） | 全权：读写任意进程、白名单 shell、注入触摸 |
| KO | kernel | `/proc/<key>/<key>` + 匿名 fd | 全权 |

**信任根只有两个**：设备 root 与设备上的 wire key。PC 端配置、`safe_mode` 开关都不是安全
边界——能启动 `memko-mcp.exe` 的人就能改配置。真正的闸门在 agentd（§8）。

全链路不跨网络：`adb forward` 把设备回环端口映射到 PC 回环，两端都只听 `127.0.0.1`。

## 2. 一次调用的通路与超时

```
MCP client
  └─ tools/call ──▶ memko-mcp
       ├ Session::mtx_ 加锁（整次调用串行）
       ├ 参数规范化（"dword"→3，地址→"0x..."）
       └ AgentClient::call(cmd, {"p":{...}})
            ├ 20B 头 + JSON（协商后 XOR）
            └ 127.0.0.1:34127 ── adb forward ──▶ agentd
                 ├ dispatch：AUTH 门 → 地址闸门 → safe_mode → 加锁
                 ├ session_guard
                 └ handler → driver_read → 驱动 33B 头 + 数据区
```

| 跳 | 超时 | 失败表现 |
|---|---|---|
| client → PC server | 客户端自定 | JSON-RPC `error` / `isError:true` |
| PC → agentd 建连 | `connect_timeout_ms`，5s | `GGERR_NO_DEVICE` + `ConnectFailed`（唯一可重放） |
| 单次请求整体 | `io_timeout_ms`，300s | `GGERR_TIMEOUT` / `OutcomeUnknown` |
| agentd 引擎 | 无独立超时，受上一条约束 | 业务错误码 |

`io_timeout_ms` 是**整个请求**的预算（建连 + 发送 + 收完），不是单次 `recv` 上限。
每次收发前按剩余时间重设 socket 超时，对端持续吐杂散帧也拖不过这个总预算。

## 3. 协议不变量

### 3.1 帧头无显式编解码

```
0  u32 magic "GGMC"    4  u16 ver=1     6  u16 cmd
8  u32 seq            12  u32 flags    16  u32 payload_len
20 JSON
```

直接按结构体布局发送，隐含三个前提：两端小端、编译器不插填充、共用 `shared/wire_protocol.h`。
`test_wire` 用偏移断言守这三条。要支持大端或异构平台，得先补 encode/decode。

**枚举值不回收**。删功能只留占位（28/29/37/38/39），删掉会让后续命令码前移，与已部署的
agentd 错位。新命令只追加在枚举末尾——C 枚举允许重复值且不报错，插中间撞车查不出来。

### 3.2 负载四态

请求 `{"p":{}}` / 成功 `{"r":{}}` / 失败 `{"e":{code,message}}` / 分片续帧（同态 + `GGWF_MORE`）。

**响应的 `cmd` 必须回填请求的 `cmd`**。`hex_dump` 与 `read_bytes` 共用一个 handler，
早期硬编码回填 `READ_BYTES`，导致响应 cmd 与请求不一致。

### 3.3 工具数与命令数不相等

63 个工具 → 51 条有效命令。差额：8 个工具纯 PC 本地（标注 5 + `status` + `ui_command` +
`context`）；多工具共用一条命令（`read_bytes`/`hex_dump` → `READ_BYTES`，`watch_*` → `WATCH`
靠 `op` 区分，`search_undo` → `SEARCH_REFINE` 的 `op=undo`）。加工具不一定要加命令。

### 3.4 混淆是协商的

滚动 XOR（`GG_XOR_SEED + 位置`）只防"明文一眼看穿"，不是加密。
PC 端**收到过**带 `GGWF_ENC` 的响应后才给后续请求加混淆，为的是新 server 能连旧 agentd。

- `enc_on_` 是**连接级**状态，重连归零。残留 true 会让每条请求都带加密标志，
  对端解析全失败，表现为所有命令 `ProtocolError` 直到重启进程。
- 分片时 XOR **逐片**做，不能对重组后的整块做。

### 3.5 AUTH 门的位置

顺序：解析 `{"p":{}}` → AUTH → 未认证只放行 `PING` → 地址闸门 → safe_mode → 加锁分发。

在 payload 解析之后，因为 AUTH 要读 `{"p":{"key":...}}`；在 safe_mode 之前，因为认证失败
不该暴露 safe_mode、驱动状态这些引擎信息。密钥比较必须常量时间。

没配 key 时**不放行所有本地连接**：生成 16 字节临时密钥、落 `wire.key.ephemeral`（0600）
并复用、stderr 打印；`/dev/urandom` 不可读则拒绝启动。

### 3.6 单帧与重组上限

`GGWM_MAX_PAYLOAD` 1MiB，`GGWM_MAX_REASSEMBLED` 8MiB，分片要 AUTH 带 `frag:1` 协商。

| 位置 | 超限行为 |
|---|---|
| PC 发送 | `write_frame` 返 -4，`GGERR_BAD_REQUEST`，不重连不重放 |
| agentd 接收 | `payload_len > 1MiB` 直接断连 |
| agentd 发送 | 先 `gg_payload_fits`，超限回 `GGERR_CAP`（带实际字节数 + 上限 + 修法），不静默丢帧 |

`get_results` 的 limit 硬钳 10000（10000 条约 610–740KB）。**确认分片行为前不要上调**。

## 4. 并发

### 4.1 PC 侧两层锁

```
Session::mtx_        整次 tools/call 持锁（含规范化、落盘）
  └ AgentClient::mtx_   单次 call 持锁（建连、握手、发帧、收帧）
```

`AgentClient::mtx_` 保护不到 `last_error`/`last_outcome` 的跨调用读写（`std::string` 并发写是 UB），
也保护不到"关连接 + 重放"会把别的线程正在用的连接掐断。HTTP 下 httplib 线程池会并发进
`call_tool`，所以会话级锁必须有。`local_status()` 假定调用方已持 `Session::mtx_`，不再加锁。

### 4.2 设备端线程

| 线程 | 数量 | 职责 |
|---|---|---|
| main（accept） | 1 | 接连接、上限判定、`pthread_create` 后 detach |
| conn_thread | ≤ 8（`GG_MAX_CLIENTS`） | 收帧 → dispatch → 写响应 |
| freeze_loop | 每会话 1 | 每 100ms 回写冻结值 |
| search worker | 每次搜索 4 | 分片扫描 |
| driver_retry_loop | 1 | 通道自愈重连：`ST_UNAVAILABLE` 时在 `g_eng.mtx` 内走 `driver_reconnect()`；健康 5s 一轮，连续失败退避 2/4/8/16/30s 封顶 |

没有广播线程（事件子系统已删）。

### 4.3 锁与保护对象

| 锁 | 保护 | 持有者 |
|---|---|---|
| `g_eng.mtx` | 全部引擎操作（搜索、结果集、会话、maps 缓存） | dispatch 主路径、`driver_retry_loop` 重试线程 |
| `g_rwproc_buf` 的 `g_rwproc_mtx` | 共享缓冲的"写请求 → read → 拷出" | 搜索 worker、freeze 线程、handler |
| `g_send_mtx` | 单 fd 上帧头与负载不交错 | `send_frame` |
| `f->mtx` | 冻结注册表 | freeze 线程与 handler |

**`g_rwproc_buf` 是全进程共享的一份缓冲，不是每调用一份。** 三处并发用它：搜索 worker 池、
freeze 线程（**不在** `g_eng.mtx` 覆盖内）、handler。请求写入 → `read()` → 拷出必须在同一
临界区，否则 A 刚 read 完还没拷走，B 的 memset/read 就把结果覆盖——表现为读到别的地址的数据、
句柄错位。`check_rwproc_locking.py` 守这条。**删这把锁不是性能优化，是数据破坏。**

### 4.4 快速通道

`PING` / `KERNEL_STATUS` / `LIST_PROCESSES` / `DEVICE_INFO` 不持 `g_eng.mtx`：大进程全量搜索
可持续数十秒，持锁会让客户端看到"进程假死"。

前提：`stat_reads`/`stat_writes` 是 `_Atomic`；整型状态用 `__atomic_load`；字符串快照容忍撕裂。
代价：状态可能与进行中的操作不一致（搜索中读 `result_count`）——这四条命令用于探活和诊断，
不是事务性读取。

### 4.5 三个踩过的阻塞

1. **持锁发送** → 一个不读的对端让新连接 auth 卡 7.44s。现在锁内只快照 + `dup`，锁外逐条发。
2. **socket 无发送超时** → 对端不读时 `send()` 永久阻塞，而 `send_frame` 持全局锁，
   一条僵死连接能让所有响应停住。现在统一设 `SO_SNDTIMEO`。
3. **`dup` 是必需的**：发送期间原 fd 可能被 close 并立刻复用，拿裸 fd 去写会写到别的连接。

## 5. 引擎

### 5.1 搜索

256KB 分块，4 线程按 region 分片。三个易错点：

- **跨块匹配留 carry**：上一块尾部 `sz-1` 字节保留到下一块头部，否则起始于块尾的匹配整条丢。
  三种模式都要。
- **故障页要推进而不是中止**：`driver_read ≤ 0` 时推进到下一页边界继续扫。
- **首字节预筛**：精确搜索先 `memchr` 再 `memcmp`。

### 5.2 模糊搜索

| 字段 | 含义 |
|---|---|
| `fuzzy_bitmap` | 候选位图，1 bit / 元素 |
| `fuzzy_snapshot` | 上一轮快照（原始字节） |
| `fuzzy_regions[]` | 全局元素索引 → 地址 |
| `fuzzy_undo[3]` | refine 前的位图副本 |

`unknown_init` 全置候选 + 快照 → 改变数值 → `refine(op)` 收缩 → 候选够少时物化成 `addrs`。
两个固有限制（写进工具描述）：init 必须在数据稳定时做；`refine` 的 op 必须同时认字符串和数字。

**undo 只回退位图，不回退快照**（3 级）。快照 256MB，每轮拷一份太贵；代价是 undo 之后紧跟的
refine 相当于跳过一次比较。`GG_FUZZY_MAX_BYTES = 256MB`，超出 region 不扫（响应带
`skipped_bytes` / `warning`）。

### 5.3 结果集

- 容量 `GG_RESULT_CAP_DEFAULT = 100000`，`get_results` 单页硬钳 10000。
- **值类型以结果集自身为准**（`exact_vt`/`fuzzy_vt`），调用方传的 `type` 只兜底。
- **基线有效性看 `exact_vals_valid`**：精确搜索置 1（搜索即基线）；区间/AoB/模糊物化置 0，
  首轮 refine 只建基线不筛选。两个坑要一起修：只补 `exact_vt` 会让首轮 refine 把基线当 0。
- 短读不能当成功；分页 OOM 必须报错而不是返回空页（空页会被当成"结果已空"）。
- 结果集是**会话级**的：attach / detach / 目标退出都要清（里面存的是旧进程地址）。

### 5.4 冻结

独立线程每 100ms 回写，上限 256 条。

- 只持 `f->mtx`，不在 `g_eng.mtx` 内——与 handler 的并发靠 `g_rwproc_mtx` 兜。
- 写失败（ESRCH 等）自动停该条目，不让一个失效地址拖住整轮。
- save/load 全或无：deserialize 先离线校验全部条目，任一条非法原表不动。
- 替换必须单锁原子完成：循环线程正在逐条写回，逐条 add/remove 会露出半旧半新中间态。

### 5.5 硬件断点

- 断点是 **per-task** 的，每线程独立占槽位。agentd 在用户态枚举 `/proc/<pid>/task`，
  对每线程 `OPEN → INST → CLOSE`。驱动侧 `INST_PROCESS_HWBP_ALL` 已下线并从枚举删除，
  不要依赖。
- 注册完立刻释放进程句柄，否则每个断点泄漏一个内核 pid 引用。
- 命中缓冲有 `CLEAR_HIT_BUF`，调用方仍应按已消费数去重（`GG_WATCH_MAX_HITS`）。
- 默认禁用：不带 `--hwbp` 时先探测 `GET_NUM_BRPS == 6` 才放行（0 起始的老模块会把
  `NUM_BRPS` 解读成相邻命令、返回 4，据此拒绝）。

### 5.6 区域快照 / 差异

- dump 遇短读**直接报错删文件**，不补 0——补零恢复会把假数据写回。
- restore 前全量校验 FNV，损坏就拒绝。
- `region_diff` 按区间报告，`span` 含被合并的未变字节，`diff_bytes` 是精确差异数，
  两个一起看才知道"全变了"还是"跨了一段"。

## 6. 会话生命周期

```
none ──attach(pid/name)──▶ attached ──detach──▶ none
                             ├─ 目标退出 ──▶ none（target_exit）
                             ├─ pid 被复用 ─▶ none（pid_reused）
                             └─ attach 失败 ─▶ none（attach_failed）
```

**身份是 `(pid, starttime)`，不是 pid。** 目标被杀后 pid 很快被新进程占用，此后读写落到无关
进程上，而且**写会成功、不报错**。`starttime`（`/proc/<pid>/stat` 第 22 字段）在新进程上必然
不同，是唯一可靠判据——comm / uid / maps 都可能雷同。

校验点三处：attach 记录、dispatch 每请求进锁后 `session_guard()`、freeze_loop 每轮。

不变量：

1. `attach` **失败也必须清旧会话**，否则调用方以为切到了新目标，读写还落在旧目标上。
2. `session_drop` 必须同时停 watch、停 freeze、清结果集、失效 maps 缓存。
3. 只剩一个目标。切换 = drop + 重建，不支持多目标并行。
4. 32 位目标直接拒绝（`GGERR_ARCH_UNSUPPORTED`），驱动协议是 64 位布局。

## 7. 驱动通道

### 7.1 read 即请求

```
read(fd, buf, 33 + N)    一次完成「提交请求 + 收回结果」
buf[0..32]  {char cmd; u64 p1,p2,p3; u64 buf_size}  packed
buf[33..]   数据区（请求负载 → 内核；结果 → 用户态）
返回值      ≥0 结果长度；<0 = -errno
```

尺寸靠 `_Static_assert` 锁死（请求头 33、命中条目 312、init_info 1053、pt_regs 288）。

**read 的 count 必须 ≥ `33 + 期望回写量`，而回写量与请求负载长度不总是相等。**
`OPEN_PROCESS` 发 0 字节却要收回 8 字节句柄：count 只给 33 时内核写不进去，随后的
`memcpy(buf+33, 8)` 拿到上一次请求的残留。所以 `rwproc_call_ex(..., resp_cap)` 把"发多少"
和"能收多少"分开。

`r == 0` 表示成功但不报长度（OPEN/INST/标量命令），此时按 `out_cap` 拷。
`r > out_cap` 判协议错位直接失败，不截断——截断会把驱动异常伪装成"部分成功"。
**标量返回命令必须走 `rwproc_call(out=NULL)`**，`check_scalar_cmd.py` 守这条。

### 7.2 句柄

内存模块换 pid 时先 `CLOSE_PROCESS` 旧句柄再 OPEN，`driver_close` 兜底。
句柄对 agentd 不透明：驱动侧是 64 槽表的下标（1 起，0 为无句柄），每条命令
自取一份 `struct pid` 引用，所以并发 CLOSE 不会让正在跑的读写拿到悬空指针。
断点模块的句柄与内存模块**不通用**。硬件断点注册完立刻释放 pid 引用。

### 7.3 匿名 fd 与控制环

节点打开后可走 `ANON_GET_FD`：在当前进程装一个匿名 inode fd（显示为 `anon_inode:dmabuf`），
有 `CONFIG_ANON_RING` 时 mmap 成共享控制环，消息走环而不是 read。

- **环超时后必须拆环**（munmap + 有界等待内核线程），之后回落 read 直到下次重连。
  不拆的话下一笔命令会算出与超时请求相同的 seq，内核完成旧请求时 agentd 误认为新命令完成，
  **读走旧命令的结果**。
- 环不可用时必须无损回落 read。
- 断点模块的匿名通道另有约束：release 回调要接、owner 传 channel 的 filp、按 fd 归属分流
  （详见 `AGENTS.driver.md` §4）。

### 7.4 自检

`driver_self_test` 打开自身进程句柄、回环读写静态变量，读到且值对 → `ST_DRIVER`。
**不看 `/proc/modules`**：模块隐藏后查不到名字，重复 insmod 返回 EEXIST，驱动还可能改名。
最终判据只有自检回环加一次真实 attach 读写。

### 7.5 force=0 的取舍

读写不翻转 PTE，只读 PTE 有效的页。因此**已被回收的文件页读不到**（返回 0 字节），活跃页正常。
这是为规避"翻转 PTE 与目标活跃页竞争导致内核崩溃"。代价是偶发读空，`memko_read_bytes` 在
`bytes: 0` 时返回 `note` 说明原因。

强制读（`force=1`）由 agentd **硬拒**：实测连续两次改 PTE 触发内核崩溃 → 设备重启。schema 已不声明。

强制写仍然可用：写命令带 `force` 时（默认不带），驱动临时把只读 PTE 改成可写，写完改回
（`cmd_mem.c` → `driver_write_force`），用来处理 fork 之后还没写过、PTE 仍是只读的 COW 页。
它绕过了写时复制，**改的是物理页本身**：匿名 COW 页会连带 fork 出它的那个进程一起变；目标是
文件页时（例如某个 so 的只读代码页），改的是所有进程共用的那一页，映射了同一文件页的进程都会
读到新值。所以 `force` 默认不带，只在明确要这个效果时才加。

## 8. 安全边界分层

| 层 | 挡什么 | 挡不住什么 |
|---|---|---|
| HTTP 绑定 + token | 同网段其他主机访问 MCP 端口 | 本机任意进程 |
| Origin 白名单 + 8MiB body | DNS rebinding / CSRF、超大 body 撑爆内存 | 直接构造 POST 的本地程序 |
| wire AUTH | 设备上任意有 INTERNET 权限的 App 连回环端口拿 root | 拿到密钥或 root 的进程 |
| safe_mode 清单 | 误操作改内存、注入触摸 | 只读遍历（搜索/读放行） |
| shell 白名单 | 任意命令执行（默认关闭，双超时） | 白名单内的破坏性用法（`cat /dev/zero`） |
| 进程伪装 | 扫 `/proc/<pid>/cmdline` 的硬特征 | `/proc/<pid>/exe` 指向、内存特征、内核侧检测 |
| `save_to` 路径收敛 | 写到 `export_dir` 之外（绝对路径/盘符/`..` 全拒） | 写满 `export_dir` 所在磁盘 |

配置要求：

- **HTTP** 默认只绑 `127.0.0.1`；非回环地址必须有 `http_token`，否则启动即 FATAL。
  判定用"地址是否回环"而不是字符串等于 `0.0.0.0`。
- **safe_mode** 是单一破坏性命令清单，分发前统一拦截：write / set_results / freeze /
  unfreeze / pause / resume / shell / watch / ghost_tap / ghost_swipe。`watch` 的 poll 放行。
  清单式而不是各 handler 自查，因为早期散落检查漏了 unfreeze / pause / resume / watch。
  PC 端另有表驱动 `write_op` 兜底。
- **进程伪装**清空 `argv[1..]` 与 `environ`，**必须在参数解析与驱动初始化之后**——
  提前清空会让 dtype/key 失效，静默降级。
- **shell** 白名单 `ps/ls/cat/dumpsys/getprop/id`，默认关闭，`read` + `waitpid` 双超时。
- `GG_MAX_CLIENTS = 8` 也是安全项：不限制的话本地进程可以开几千连接耗尽线程栈与 fd。

## 9. 失败语义

| 状态 | 含义 | 可重放 |
|---|---|---|
| `Ok` | 成功 | —— |
| `ConnectFailed` | 一个字节都没发出去 | **可以**（唯一） |
| `SendFailed` | 发送中途失败，远端可能已收到完整请求 | 否 |
| `ResponseTimeout` | 请求已完整发出，截止时间内没有匹配响应 | 否 |
| `OutcomeUnknown` | 读中途断连 / RST | 否 |
| `ProtocolError` | 非法帧（magic/ver/len） | 否 |
| `RemoteError` | 远端明确返回失败码 | 否 |

wire 层还有一条独立判定：写帧失败且 `wr != -4`（不是本地超限）时，关连接、重连、换新 seq 重发。
判据是**整帧是否发完**，不是"一个字节都没发"——实测 agentd 重启后 20 字节头往往还能塞进缓冲，
失败发生在 payload 阶段。整帧没发完，对端连帧都解析不出来，不会执行；发完了绝不重放。
`memko_write` / `memko_set_results` / `memko_freeze` 重放一次就是执行两遍。

**AUTH 被拒（-2）不重试**；AUTH 期间传输断（-1）继续下一轮。这两个混成一个返回码，
会让重启窗口内误报 `GGERR_PERM` 且永不重试。

**不降级**：唯一通道是 KO（rw-driver / brk-driver）。节点打不开、自检失败或驱动报错 → `state=4`，读写直接报错。
不回落 `process_vm_readv`，不回落 `/proc/<pid>/mem`——语义不一致，且用户态读取可被目标观测。
`check_kernel_only.py` 守这条。

**错误要能定位**：短读不是成功（1/4 字节会把"页读不到"报成"值是 0"）；读到 0 字节必须带
`note`；超限回 `GGERR_CAP` + 实际字节数 + 修法；坏响应不能一律归成 `GGERR_INTERNAL`，
要区分"帧非法 / 错误帧不可解析 / 响应体形状不符"；配置项存在但非法 → 启动失败，
不静默回落默认值（`max_save_bytes` 判 `<= 0`，负数会让 `len > max` 恒真）。

## 10. 限额

| 常量 | 值 | 触发时 |
|---|---|---|
| `GGWM_MAX_PAYLOAD` | 1 MiB | 发送拒发 / 接收断连 / `GGERR_CAP` |
| `GGWM_MAX_REASSEMBLED` | 8 MiB | 分片重组封顶 |
| `io_timeout_ms` | 300 s | `GGERR_TIMEOUT` |
| `connect_timeout_ms` | 5 s | `GGERR_NO_DEVICE` |
| `GG_MAX_CLIENTS` | 8 | 直接 close 新连接 |
| conn 接收超时 | 300 s（AUTH 前 10 s） | 空闲连接被断开 |
| `GG_RESULT_CAP_DEFAULT` | 100 000 | 搜索结果封顶 |
| `get_results` limit | 10 000 | 硬钳，不报错 |
| `GG_SEARCH_CHUNK` / `RWPROC_MAX_IO` | 256 KB | 分块 / 单次读上限 |
| `GG_FUZZY_MAX_BYTES` | 256 MiB | 超出 region 不扫描 |
| `GG_FUZZY_UNDO_DEPTH` | 3 | 更早的 refine 不可回退 |
| `GG_FREEZE_MAX` / `_INTERVAL_MS` | 256 / 100 ms | 新增失败 / 回写周期 |
| `GG_WATCH_MAX_HITS` / `GG_RWPROC_MAX_BPS` | 128 / 128 | 本端缓存 / 线程数上限 |
| region dump | 64 MiB | 双端校验 |
| `max_save_bytes` / HTTP body | 256 MiB / 8 MiB | `save_to` 拒绝 / httplib 拒绝 |

## 11. 改动同步清单

**加 MCP 工具**：`schema.cpp` 加 schema → `session.cpp` 的 `TOOLS[]` 加条目 →
跑 `check_dispatch_consistency.py` 与 `check_tool_params.py` → 慢操作在 memko-ui 走 `post_*`。

**加 wire 命令**：枚举末尾追加 → `dispatch` 加 case（破坏性命令加进 `g_destructive_cmds`）→
PC 调用点 → 判断是否进快速通道 → 标量返回用 `rwproc_call(out=NULL)` → **两端同步部署**
（命令码错位不报错，只会执行错命令）。

**改驱动命令码/结构体**：跑 `check_kernel_cmd_sync.py` 与 `check_ko_src_sync.py`；
`driver.c` 的 `_Static_assert` 与 `test_wire` 的头布局断言会拦尺寸错位。

**改 `main()` 初始化顺序**：`memset` + `mutex_init` + `session_pid`/`result_cap` 必须在参数解析
之前。挪回去会让 `--safe`/`--shell`/`--hwbp` 解析完立刻被清零，表现是"参数照收、行为不变"，
而 cmdline 被伪装清空后从外部完全看不出来。

**改锁**：`g_rwproc_buf` 的"写请求 → read → 拷出"必须同一临界区；发送必须在锁外 `dup` 后做。

## 12. 设计层缺口

1. 重组上限 8MiB 且半帧语义只能靠 `OutcomeUnknown` 兜，没有协议级确认。
2. 帧头无显式编解码，依赖同端序、无填充。
3. 单连接单目标，切换即清结果集。
4. 长阻塞工具串行化：`screen_watch_refine` 持 `Session::mtx_`，HTTP 下并发调用排队（上限 10s）。
5. `safe_mode` 清单靠人工维护，新增破坏性命令忘了加就绕过只读保护（PC 侧 `write_op` 兜底）。
