# PROTOCOL.md — wire 协议与驱动协议

> 字段与命令码的唯一事实源是 `shared/wire_protocol.h`（wire）与 `agentd/driver.h`（驱动）。
> 本文写语义与约束；冲突时以头文件为准，并回来改本文。

## 1. wire 协议（PC ↔ agentd）

帧 = 20 字节头 + JSON 负载，小端。

```c
struct gg_wire_header {          // sizeof = 20
  u32 magic;      // 0x47474D43 "GGMC"
  u16 ver;        // 1
  u16 cmd;        // GGCMD_*
  u32 seq;
  u32 flags;      // REQ 0x1 / RESP 0x2 / ERR 0x4 / EVENT 0x8 / ENC 0x10 / MORE 0x20
  u32 payload_len;
};
```

`ENC` 表示负载已 XOR 混淆：每字节异或 `GG_XOR_SEED + 位置`。**只防被动嗅探一眼看穿，
不是加密**——JSON 明文前缀就是已知明文。`EVENT` 保留不再产生（事件子系统已删）。

负载：请求 `{"p":{...}}`、响应 `{"r":{...}}`、错误 `{"e":{"code":N,"message":"..."}}`。

### 1.1 命令枚举

56 条命令值（不含哨兵 `GGCMD_MAX`），有效 51 条。5 条已删占位
（`LOAD_GG`、`CORE_VERSIONS`、`SUBSCRIBE_EVENTS`、`UNSUBSCRIBE_EVENTS`、`RELAY_EVENT`）
调用返回 `BAD_REQUEST`——让客户端看到"功能没了"，而不是等到超时。

**不回收旧值、只在末尾追加**：删值会让后续命令码前移，与已部署的 agentd 错位；
C 枚举允许重复值且不报错，插进中间会与后面的自动值撞车却查不出来。

### 1.2 握手鉴权

```
请求 {"p":{"key":"<hex>","frag":1}}
成功 {"r":{"authed":true}}
失败 {"e":{"code":4,"message":"wire auth failed"}}
```

- 未认证连接只放行 `PING` / `AUTH`，其余 `GGERR_PERM`。堵的是"设备上任意本地 App 连
  `127.0.0.1:34127` 就能拿到 root 能力"这个口子。
- 密钥在 `/data/adb/memko/wire.key`（0600，首启自动生成 32 字节随机 hex），
  `--wire-key-file` 传给 agentd；PC 端 `wire_key` 必须一致，`deploy.ps1` 自动拉取回写。
- 认证判定在 safe_mode / 驱动状态之前，失败响应不泄露引擎信息。
- 比较用常数时间（`wire_auth.c`），避免按首个不同字节提前返回泄露前缀。

### 1.3 分片

单帧 1 MiB（`GGWM_MAX_PAYLOAD`），重组 8 MiB（`GGWM_MAX_REASSEMBLED`）。
分片需要 AUTH 带 `frag:1`；不协商时超限行为见 `DESIGN.md` §3.6。

同一响应所有分片共用 seq，最后一片不带 `MORE`。**XOR 逐片做**（对端按片解），
整块加密再切会让第二片起偏移全错。

### 1.4 错误码

OK=0, BAD_REQUEST=1, NO_DEVICE=2, NO_SESSION=3, PERM=4, VERSION_MISMATCH=5,
DEGRADED=6, TIMEOUT=7, NOT_FOUND=8, ARCH_UNSUPPORTED=9, CAP=10, BUSY=11, INTERNAL=12,
SAFE_MODE=13, SHELL_DISABLED=14。

## 2. 驱动协议

两个独立 LKM（`rw-driver` / `brk-driver`），各自创建 `/proc/<key>/<key>` 节点，
**用 `read()` 走 33 字节头协议**。key 由 `insmod proc_key=<hex>` 运行期传入，
不再是编译期常量。

内存模块 attach 后可升级为匿名 inode fd（`anon_inode:dmabuf`），命令改走
`ioctl(fd, 缓冲区总长, buf)`，buf 布局与 read 相同。

### 2.1 请求格式

```c
#pragma pack(push, 1)
struct rwproc_request {   // sizeof = 33
  char     cmd;
  uint64_t param1, param2, param3, buf_size;
};
#pragma pack(pop)

read(fd, buf, 33 + data_size);   // 头在 buf[0..32]，数据区 buf[33..]
                                 // 返回结果长度；句柄/结果写回 buf+33
```

**read 的 count 必须 ≥ `33 + 期望回写量`**，请求负载长度与回写长度不总是相等——
`OPEN_PROCESS` 发 0 字节却要收回 8 字节句柄。`rwproc_call_ex(..., resp_cap)` 把两个长度分开；
标量返回命令走 `rwproc_call(out=NULL)`。

| 返回 | 含义 | 处理 |
|---|---|---|
| `> 0` | 回写字节数 | 按 `min(r, out_cap)` 拷 |
| `0` | 成功但不报长度（OPEN / INST / COUNT） | 按 `out_cap` 拷 |
| `< 0` | `-errno` | 失败 |
| `> out_cap` | 协议错位 | 直接失败，不截断 |

### 2.2 内存模块命令（质数编号，16 条全实现）

编号是质数序列不是 1–16：删掉的号位不复用，跳号也让日志里的 `cmd=53` 一眼认得出是触摸。

| 码 | 命令 | 说明 |
|---:|---|---|
| 3 | INIT_DEVICE_INFO | 必须首个执行；回写 1053 字节设备信息，驱动据此纠正内核结构体偏移 |
| 5 | OPEN_PROCESS | param1=pid → 句柄写回数据区。句柄是驱动句柄表的槽位号（1..64），不是指针；表满回 `-EMFILE`，之后的命令传无效 id 回 `-EINVAL` |
| 7 | READ_PROCESS_MEMORY | param1=句柄, param2=地址, param3=is_force（恒 0）, buf_size=长度 |
| 11 | WRITE_PROCESS_MEMORY | 同上，数据在 buf+33 |
| 13 | CLOSE_PROCESS | param1=句柄 |
| 17 | MAPS_COUNT | VMA 数量（maps 内容仍由 agentd 解析 `/proc/<pid>/maps`） |
| 19 | MAPS_LIST | VMA 列表 |
| 23 | ADDR_PHY | 虚拟地址 → 物理地址 |
| 29 | PID_LIST | 进程枚举 |
| 31 | RSS | 常驻内存统计 |
| 37 | CMDLINE_ADDR | cmdline 读取 |
| 41 | HIDE_MODULE | 从 `/proc/modules` 与 sysfs 摘除自身 |
| 43 | ANON_GET_FD | 在当前进程装匿名 inode fd，返回值=fd 号 |
| 47 | UNHIDE_MODULE | 放回 module 链表（免重启换 KO 的逃生舱） |
| 53 | TOUCH_TAP | display 坐标，驱动内换算 raw 后注入 input；结构 12 字节 |
| 59 | TOUCH_SWIPE | 同上，payload 5×u32；结构 20 字节 |

`SET_PROCESS_ROOT` 已从枚举删除（曾返 `-EOPNOTSUPP`）：靠 comm 字符串猜 cred 偏移，
猜错就是静默改写 uid/gid/cap。将来要提权只做调用者自提权
（`commit_creds(prepare_kernel_cred(current))`，且 pid==getpid）。

### 2.3 断点模块命令（质数编号，15 条全实现）

| 码 | 命令 | 说明 |
|---:|---|---|
| 2 | OPEN_PROCESS | 句柄与内存模块**不通用** |
| 3 | CLOSE_PROCESS | |
| 5 | NUM_BRPS | 本机可用读断点数；基准探测见 §2.5 |
| 7 | NUM_WRPS | 本机可用写断点数 |
| 11 | INST_HWBP | param2=地址, param3=`len \| (type<<8)`；type：R=1 / W=2 / RW=3 / X=4 |
| 13 | UNINST_HWBP | param1=断点 ID |
| 17 | SUSPEND_HWBP | 语义 = 暂停**记录**，不动硬件、不冻结线程 |
| 19 | RESUME_HWBP | 恢复记录 |
| 23 | HIT_COUNT | 回写 `{hit_total_count, hit_item_arr_count}` + 第三个 u64 状态位 |
| 29 | HIT_DETAIL | param3=起始索引, buf_size=`N*312`；返回**字节数**（不是条数） |
| 31 | SET_HOOK_PC | 劫持 pc；**不是 W/R 的修法**（会丢掉那次写） |
| 37 | HIDE_MODULE | |
| 41 | UNHIDE_MODULE | 逃生舱；agentd 不发送 |
| 43 | ANON_GET_FD | 断点模块自己的匿名通道 |
| 47 | CLEAR_HIT_BUF | 清命中缓冲 |

号位 `13` 曾是 `INST_PROCESS_HWBP_ALL`（已下线并从枚举删除：原实现依赖
`group_leader`/`next_thread` inline，配置漂移时把 `mm` 当 `task_struct` 遍历、调用即崩；
agentd 本来就在用户态逐线程注册）。现归 `UNINST_HWBP`，不要按旧号认命令。

**命中条目**（packed，sizeof 312）：

```c
struct my_user_pt_regs {   // 288
  uint64_t regs[31];       // x0-x30
  uint64_t sp, pc, pstate, orig_x0, syscallno;
};
struct HWBP_HIT_ITEM {     // 312
  uint64_t task_id;        // 命中线程 tid
  uint64_t hit_addr;       // 实现里 = 命中指令 pc
  uint64_t hit_time;
  struct my_user_pt_regs regs_info;
};
```

- 新模块有 `CLEAR_HIT_BUF`；旧模块无清除命令、累计到 1024 需调用方去重。
- 断点模块的 proc 节点与内存模块**长得一样**，打开后靠 `GET_NUM_BRPS > 0` 区分类型；
  key 配反时 open 会成功，后续调用诡异地返回 -1。

### 2.4 已删除的三型后端（hook / dev / qx）

2026-10-21 整条删除，只剩 KO：三型都没有可用 KO、从未真机执行；hook 型自检用
`process_vm_readv` 读自己必然成功，`state=ko-hook` 是假阳性；四套通道语义各写一遍，
实际只有一套在跑。协议细节只留在 git 历史里。

### 2.5 命令码基准的运行时探测

断点模块的历史版本枚举**从 0 起**，而 agentd 按 1 起发。直接发 `cmd=1` 会落到
`CLOSE_PROCESS` → `put_pid((struct pid*)1)` 解引用野指针 → 整机重启。

所以首次 `watch_set` 前探测一次：

```
cmd=3 (GET_NUM_BRPS) → 现役模块返回 6（执行断点槽数）
                     → 0 起始的旧模块返回 4（那条实际是 GET_NUM_WRPS）
```

只有探到 6 才放行，否则 `GGERR_DEGRADED`。**绝不探测 `cmd=4`**——0 起始枚举下那是
`INST_PROCESS_HWBP`，参数全零属高危路径。

### 2.6 自检判据

| 场景 | state |
|---|---|
| 节点可打开 + 回环读写通过 | `kernel-driver` = 1 |
| 其它一切（未 root / 未加载 / 节点名不对 / 读写失败） | `unavailable` = 4 |

方法：`OPEN_PROCESS(getpid())` + 读写自身静态变量回环校验。
`2/3/5` 是已删除的降级态，数字保留但不产生。

### 2.7 共享缓冲与并发

`g_rwproc_buf` 是**进程级共享缓冲**（搜索线程池 + 冻结线程都用），请求写入 → read → 拷出
必须整段在 `g_rwproc_mtx` 内，`check_rwproc_locking.py` 守这条。

## 3. 兼容性

- 仅 arm64；32 位目标不支持（驱动结构 64 位布局）。
- KO 必须与设备内核完全同版本（`install_ko.sh` 按 `uname -r` 的 x.y.z 精确匹配），
  内核升级就要重编，构建链见 `TOOLCHAIN.md`。
- **无降级**：驱动不可用时读写直接报错，不回落用户态通道。
- 模糊搜索快照上限 256MB，超出部分不扫描。
