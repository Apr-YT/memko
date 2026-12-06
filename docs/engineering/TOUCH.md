# TOUCH — 内核虚拟触摸注入（2026-12-06 真机闭环）

> 数字口径见 [PROJECT_MAP.md](PROJECT_MAP.md)。
>
> 契约：wire `GGCMD_GHOST_TAP` / `GGCMD_GHOST_SWIPE`（数值已定，别改），
> 工具 `memko_ghost_tap` / `memko_ghost_swipe`，内核命令 `MC_TOUCH_TAP=53` /
> `MC_TOUCH_SWIPE=59`（质数序列，与 agentd/driver.h 逐项一致）。

## 1. 当前状态（已实现，真机验证通过）

| 层 | 状态 | 位置 |
|---|---|---|
| PC 工具注册 | 在 | `server/mcp/schema.cpp`、`server/session.cpp` `tool_ghost_tap/swipe` |
| wire 命令 | 在 | `shared/wire_protocol.h` |
| agentd 分发与 handler | 在 | `agentd/main.c`、`agentd/cmd_touch.c` |
| agentd 驱动封装 | 在，`driver_touch_*` 真发 MC 命令 | `agentd/driver.c` |
| 驱动命令 handler | 在，入 workqueue 立即返回 | `ko/rw-driver/rw_driver.c` `OnCmdTouchTap/Swipe` |
| 驱动触摸注入 | 在，复用真实触屏 `focaltech_ts` 的 `input_dev`，不注册新设备 | `ko/rw-driver/memko_touch.c` |

**2026-12-06 真机验收（第一版：注册 `memko-touch` 虚拟设备）**（`134d2f8`，内核 6.12.69）：

- `getevent -pl`：设备 `/dev/input/event8` 名 `memko-touch`，ABS_MT_POSITION_X max 119999 /
  Y max 260799，BTN_TOUCH；
- `dumpsys input`：`Classes: TOUCH | TOUCH_MT`，`Location: memko-touch/input0`，系统已识别；
- `memko_ghost_tap`：返回 `ok:1`，`getevent -lt` 抓到完整 DOWN → 坐标 → SYN → hold_ms →
  UP → SYN 序列，坐标换算正确（x=600→raw 59392，y=1304→raw 128840）；
- `memko_ghost_swipe`：返回 `ok:1`，20 段线性插值 + 逐点 SYN_REPORT。

> 这一版在多设备枚举面留痕（多一个 `/dev/input/event8`、`/proc/bus/input/devices` 多一段、
> dmesg 多一行注册日志、`dumpsys input` 多一个 deviceId），已被第二版取代，记录留作对照。

**第二版：零设备注入（复用真实触屏）** —— 2026-12-06 部署并重启后真机验证通过，
判据与实测见 §9.1。这一版不注册任何 input 设备，`getevent -pl` 与部署前逐行一致。

**坐标口径（实测）**：工具接受的是**竖屏 display 坐标**，驱动校验 `X ≤ 1200`、`Y ≤ 2608`
（`MEMKO_TOUCH_DISPLAY_MAX_X/Y`）。传横屏语义的大 X（如 1304）会命中驱动的 `-EINVAL`，
表现为 `rwproc ioctl(cmd=53) failed: Invalid argument`。schema 文案按此口径写。

历史澄清：2026-08 曾在另一套 rwproc33 私有分支上做通（真机弹窗响应、坐标换算闭环），
但那批补丁从未进本仓库 —— 即"文档记录过、代码没带过来"。2026-12-06 本仓库补齐实现。

早期还有个命令号撞车：原用 `15` 当 TAP，而当时驱动第 15 项是 `CMD_UNHIDE_KERNEL_MODULE`，
调一次触摸等于把隐藏的模块恢复可见，副作用与意图相反。**已修**：命令号重排成质数序列后，
15 / 16 两个号位永久释放，新命令取 53 / 59。

## 2. 三条触摸路径的分工

| 路径 | 需要什么 | 暴露面 | 适用 |
|---|---|---|---|
| `adb shell input tap` | `INJECT_EVENTS` 权限 | 走 InputManager 注入 API，日志/调用栈可查 | 调试；被锁权限的场景直接用不了 |
| `sendevent` 写真实触屏 `/dev/input/eventN` | 设备号 + 正确的 raw 坐标 | 复用真实设备，InputManager 零感知 | 首选。坐标要对，设备号要试 |
| 内核虚拟 input 设备 | root + 驱动 | 多一个 `/dev/input/eventX`，`dumpsys input` 能看到 | 前两条都不可用时 |

内核路径的价值只有两条：**绕开 `INJECT_EVENTS` 权限**，以及**坐标可以用 display 逻辑坐标**
（驱动内换算），不必每次按设备反推 raw。

代价同样明确：多一个输入设备就多一个可枚举对象。所以只要能走 `sendevent`，就不要走这条。
真正把虚拟设备做出来时，第一件事是让它伪装成真实触屏的同名同参数设备（见 §7.1），
否则 `getevent -pl` 一列就露。

## 3. 驱动侧实现规格

### 3.1 注入载体：真实触屏优先，虚拟设备只作降级

**主路径不注册任何设备**。用 `class_find_device(&input_class, ...)` 遍历 input class，
按 `input_dev->name` 找到真实触屏（本机 `focaltech_ts`），直接 `input_event()` 往它的
事件队列里塞标准 B 协议序列。上层看到的事件流与手指物理触摸同构，且：

- `/proc/bus/input/devices`（0444，任何 app 可读）不多段；
- `/dev/input/` 不多节点；
- 不产生 `input: <name> as /devices/virtual/input/inputN` 这条 dmesg；
- `dumpsys input` 不多 deviceId。

`input_class` **不直接链接**：设备厂商 `.ko` 的符号映射表里没有它，CRC 修补阶段会
`missing`，链接期引用有加载版本不匹配的风险。改由 `rw_sym_lookup("input_class")`
运行时解析，拿不到就返回 NULL 走降级。`class_find_device` 返回的 `device` 自带引用，
`memko_touch_exit` 里 `put_device` 释放，热插拔不会 UAF。

降级路径（换机型 / 触屏驱动改名 / 符号解析失败）才注册虚拟设备，参数全部对齐真实
`focaltech_ts`，不带任何项目标识：

```c
idev->name = "focaltech_ts";      /* 真实触屏名 */
idev->phys = NULL;                /* 真实 P: Phys= 为空 */
idev->id.bustype = BUS_SPI;       /* 真实 Bus=001c */
idev->id.vendor = idev->id.product = idev->id.version = 0;  /* 真实全 0 */
__set_bit(INPUT_PROP_DIRECT, idev->propbit);                /* 真实 PROP=2 */
__set_bit(BTN_TOUCH, keybit); __set_bit(BTN_TOOL_FINGER, keybit);
input_set_abs_params(dev, ABS_MT_POSITION_X, 0, 119999, 0, 0);
input_set_abs_params(dev, ABS_MT_POSITION_Y, 0, 260799, 0, 0);
input_set_abs_params(dev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
input_set_abs_params(dev, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
input_set_abs_params(dev, ABS_MT_WIDTH_MAJOR, 0, 119998, 0, 0);
input_set_abs_params(dev, ABS_MT_WIDTH_MINOR, 0, 119998, 0, 0);
input_mt_init_slots(dev, 10, 0);                  /* 真实 ABS_MT_SLOT max 9 */
input_register_device(dev);
```

`ABS_MT_POSITION_*` 的上界是**raw 坐标范围**，必须与真实触屏一致，否则按比例缩放的上层
会算错位置。槽数少于真实设备会让多点手势（捏合、三指）降级。

降级路径的已知残留：`Sysfs=/devices/virtual/input/inputN` 改不掉（这是设备模型给的路径），
以及 input core 那条注册 dmesg。这两条是"有真实触屏却解析失败"时才会出现。

### 3.2 注入序列

必须与真实触屏协议逐字节同构，少一步上层就判定为异常事件。真实 focaltech 用 B 协议
（`ABS_MT_SLOT` + `ABS_MT_TRACKING_ID`），只发 `BTN_TOUCH` + `POSITION` 的旧 A 协议
会被 InputReader 当单点设备，多点手势也对不上：

```c
input_event(dev, EV_ABS, ABS_MT_SLOT, 9);        /* 取最后一槽，避开真实手指 0..8 */
input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, tid);   /* 每次落下递增，1..0x7fff */
input_event(dev, EV_ABS, ABS_MT_POSITION_X, x_raw);
input_event(dev, EV_ABS, ABS_MT_POSITION_Y, y_raw);
input_event(dev, EV_ABS, ABS_MT_TOUCH_MAJOR, 6);
input_event(dev, EV_ABS, ABS_MT_TOUCH_MINOR, 6);
input_event(dev, EV_KEY, BTN_TOUCH, 1);
input_event(dev, EV_SYN, SYN_REPORT, 0);
/* 保持 hold_ms —— 见 §4.2，不能在这里 msleep */
input_event(dev, EV_ABS, ABS_MT_SLOT, 9);
input_event(dev, EV_ABS, ABS_MT_POSITION_X, x_raw);   /* UP 点定位 */
input_event(dev, EV_ABS, ABS_MT_POSITION_Y, y_raw);
input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);     /* 抬起 = TRACKING_ID -1 */
input_event(dev, EV_KEY, BTN_TOUCH, 0);
input_event(dev, EV_SYN, SYN_REPORT, 0);
```

swipe 是同一序列的重复：按下 → 最多 64 步线性插值逐点 `POSITION_X/Y` + `SYN_REPORT`
→ 抬起。步数太少会因输入采样率被判为瞬移，太多则总时长不可控。

### 3.3 坐标换算

display 逻辑坐标 → raw，本机是**竖屏、整数 100 倍并对上限钳位**：

```
raw_x = min(x * 100, 119999)     /* MEMKO_TOUCH_RAW_PER_PX */
raw_y = min(y * 100, 260799)
```

比例必须写 **100**，不能用 `RAW_MAX / DISPLAY_MAX`：`119999/1200` 与 `260799/2608`
的整数除法都得 99，整屏按 99% 缩小，末端（右/下边缘）系统性偏内约 1%。raw 上限
恰好是 display×100−1，所以乘 100 后钳位到上限就是精确映射，`x=1200 → 119999`。

驱动入队时已把超界坐标钳到 display 上限（1200 / 2608），不让应用收到屏外事件；
`x > 1200` 或 `y > 2608` 直接 `-EINVAL`。

换设备必须重新测：截一张已知内容，点四个角，记录 `getevent` 输出的 raw 值，
再解这组线性关系。横屏语义（把 2608 传给 X）会命中驱动的 `-EINVAL`，
表现为 `rwproc ioctl(cmd=53) failed: Invalid argument` —— 2026-12-06 踩过。

### 3.4 命令号分配

驱动命令号是**非连续质数序列**（内存模块 3/5/7/11/…/47，断点模块 2/3/5/…/47），
新命令只能追加在末尾取一个新质数，规则见 `ko/rw-driver/rw_driver.h` 顶部注释：

- `hdr->cmd` 是 `char`，值必须落在 1..127；
- 15 / 16 是**已释放号位**，不复用、不留占位 case；
- 内核 `MC_*` 与 `agentd/driver.h` 的 `MC_*` 必须逐项同值。

### 3.5 缓冲区与并发

`rwproc_call` 的 data 缓冲是**单条驱动通道共享的**，防并发靠引擎锁。触摸请求要在锁内
把参数拷进驱动、发出去、拿回返回值，但 `hold_ms` 的等待**不能**在锁内 ——
一笔 300ms 的 swipe 会堵住整条通道上的所有内存读写。见 §4.2。

## 4. 三条内核硬约束

### 4.1 RCU 内不能睡眠

`for_each_thread` 要在 RCU 读锁内遍历，而 `vmalloc` / `register_user_hw_breakpoint` 会睡眠。
RCU 锁内睡眠 = `scheduling while atomic` = `PANIC_ON_OOPS` 整机重启。
2026-08 的真机重启就是这么来的。

正确写法两阶段：RCU 内只 `get_task_struct` 收集引用，RCU 外逐个注册，完事 `put_task_struct`。
触摸路径本身不遍历线程，但注册设备、批量操作都会碰到同一条规矩。

### 4.2 内核里不做长等待

`hold_ms` 让"按下"和"抬起"之间必须隔一段时间。可选做法，按优先级：

1. **用户态分段**：拆成 `DOWN` / `MOVE` / `UP` 三条命令，agentd 自己 `usleep` 定间隔。
   内核侧永远不做等待，最简单也最安全。
2. **内核 workqueue**：把抬起动作丢进 `schedule_work` / 定时器，返回前释放锁。
3. `msleep` 在持锁路径上 —— 不要。

推荐第 1 条。它把时序问题留在用户态，内核只负责"发一个完整事件"。

### 4.3 别把大数组放内核栈

`clean_hwbp` 曾用 128 槽静态数组，超出内核栈 2KB 触发 `-Wframe-larger-than`，
改 `vmalloc` 才好。任何按"线程数 / 触点数"扩展的数组都过一遍这个检查。

## 5. 上游契约（已就位，实现驱动时不用动）

wire 负载：

```json
GGCMD_GHOST_TAP   {"p":{"x":2035,"y":918,"hold_ms":150}}
GGCMD_GHOST_SWIPE {"p":{"x1":100,"y1":600,"x2":2400,"y2":600,"ms":400}}
```

坐标为 **display 逻辑坐标**，换算在驱动内做。工具参数：

| 参数 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `x` / `y` | int | — | display 坐标 |
| `hold_ms` | int | 120 | 按下保持毫秒 |
| `x1,y1,x2,y2` | int | — | 起点 / 终点 |
| `ms` | int | 300 | 滑动总时长 |

参数校验（2026-12-07 补）：坐标与时长在 schema 里带 `minimum` / `maximum`，PC 端
`tool_ghost_tap/swipe` 与 `cmd_touch.c` 用同一组上限兜底（`shared/wire_protocol.h` 的
`GG_TOUCH_COORD_MAX = 16383`、`GG_TOUCH_MS_MAX = 60000`，不按机型写死分辨率）。负数、NaN、
超限一律 BAD_REQUEST —— 原来负数直接强转 uint32 是未定义行为。stdio 直调不经过 schema，
所以两端都要判。

合法坐标的注入路径已上真机复测（2026-12-07，设备熄屏锁屏时）：`ghost_tap {600, 2100, hold_ms:1}`
返回 `ok:1`，`getevent -lt` 同时抓到 `/dev/input/event7` 的 `ABS_MT_POSITION_X=0xea60`(=600)、
`ABS_MT_POSITION_Y=0x33450`(=2100)、`BTN_TOUCH DOWN` → 3 ms 后 `UP`；`ghost_swipe
{600,2100 → 700,2100, 40ms}` 的 X 依次 0xea60 → 0xfde8(650) → 0x11170(700)。
校验只拦非法值，不改合法值的换算与投放路径。

失败语义沿用全局规则：驱动不可用 → `GGERR_DEGRADED` + `last_error` 原文透出，
不进重放队列（重放只对 `ConnectFailed` 生效）。

## 6. 护栏

| 护栏 | 作用 |
|---|---|
| `scripts/check_ko_src_sync.py` `check_retired_ggtouch` | `agentd/driver.h` 一旦重新出现 `MC_GGTOUCH` / `RWPROC_CMD_GGTOUCH` 就 FAIL —— 号位已释放，重新定义等于准备撞号 |
| `tests/unit/check_kernel_cmd_sync.py` | 内核 `MC_*` 与 agentd `MC_*` 逐项比对，含已知分叉登记 |
| `tests/unit/run_tests.bat` | 上述检查进全量回归 |

新增驱动命令的同步清单（缺一项就是隐性错位）：内核 `rw_driver.h` 枚举 → 内核 switch case →
`agentd/driver.h` 同名同值 → `agentd/driver.c` 封装 → 内核与 agentd 两侧的 `cmd_name` 映射 →
`shared/wire_protocol.h`（仅当需要新 wire 命令）。

## 7. 伪装（2026-08 实机对抗结论，做触摸时一并复用）

### 7.1 驱动侧

按 2026-12-06 的实现状态标注（✅ 已落地 / ⬜ 未做，附原因）：

- ✅ **触摸不新增设备**：复用真实触屏 `input_dev` 注入，`/proc/bus/input/devices`、
  `/dev/input/`、`dumpsys input`、input 注册 dmesg 四处都不多。见 §3.1。
- ✅ **`.bss` 体积**：加 256KB padding，`lsmod` 的 Size 落进真实厂商驱动区间（实测
  `.bss` 0x403c9 ≈ 257KB），规避"过小"判定。`.bss` 是 NOBITS，`.ko` 文件不增大。
- ✅ **符号去特征**：模块符号统一 `memko_*`，`grep -c memko /proc/kallsyms` 实测 0；
  Makefile 的 `-g0` + `-ffile-prefix-map` 掩掉编译路径，`strings` 里只剩 `/build/*.h`。
- ✅ **默认隐身**：`CONFIG_HIDE_BY_DEFAULT` 在 init 末尾 `list_del_init` + `kobject_del`，
  实测 `lsmod`、`/sys/module`、`/proc/modules` 三处均查不到。
- ✅ **workqueue 名**：`ft_ts_wq`（触屏驱动常见风格），不再带项目前缀。
- ⬜ **模块名改厂商名**（`apr_dlkm`）：模块已被摘出链表，`/proc/modules` 看不到，
  改名只在 `.ko` 文件本体可见；文件在 `/data/adb`（root 0700 / 目录 0700）内，
  非 root 应用读不到。改一次要同步 `install_ko.sh` / `deploy.ps1` 白名单 / 归档路径，
  回归面大于收益，暂不做。
- ✅ **自解压加载后删除（2026-12-06）**：设备上**不存明文 `.ko`**，驱动只以 `*.ko.gz`
  形态放在 `ko/`。加载脚本（`install_ko.sh` / `ko-boot.sh`）现解到私有暂存目录
  `/data/adb/memko/.t`（0700）→ `insmod` → 立即删除，成败都删；脚本 `trap` 保证
  提前退出也清干净。部署侧 `deploy.ps1` 用 .NET `GZipStream` 压好再推，哈希对账改成
  在设备上 `gzip -dc | sha256sum`（比的是内核真正吃进去的字节）。
  暂存目录**不选 tmpfs**（`/dev` 的 SELinux 上下文是 `device`，enforcing 下 `insmod`
  会被拒，开机路径首当其冲）；选 `ko/` 同级私有目录，上下文与原来的 `ko/*.ko` 一致。
  收益：拿到 root 翻部署目录，看到的是一坨 gzip 流 —— 没有模块名、没有 `rwProcMem_*`
  符号名、没有构建路径。代价：加载窗口内（几百毫秒）盘上有一个明文 `.ko`，
  `ls ko/` 看不到（在 `.t` 里，目录 0700），期间目录不可穿越。
- ✅ **设备上每种模块只留一份包（2026-12-06）**：`ko/` 里此前会同时出现
  `rw-driver.ko.gz` 与 `rw-driver_6.12.69-....ko.gz`（同内容两个名字）。看着无害，
  实际有两个坑：`ko-boot.sh` 的 `pick_ko` 只认 `<名>_<x.y.z>.ko.gz`，短名那份开机
  用不上；而 `install_ko.sh` 按字典序遍历，`rw-driver.ko.gz` 排在带版本名之前 ——
  哪天只更新了带版本名那份，短名残留旧包会被先 `insmod`，静默加载旧版本。
  现在 `deploy.ps1` 压缩前按 sha 去重（同内容优先留带版本名的），且每次部署先整目录
  删掉 `$Stage` 再重建（`New-Item -Force` 只是复用旧目录，上一轮产物会跟着被推上去，
  这也曾是设备上出现 4 个同名内容明文的来源）。
- ⬜ **proc 节点改厂商短名**：节点名就是运行期 `nk=` 传入的 key，改短名等于换 key，
  必须同时重编两端 .ko 并重部署；现在靠 `hide_procfs_dir` 过滤 readdir + 0600 权限顶住。
- ✅ **无痕读取**：`page_address` 直读 shmem 页缓存 + 手写 xarray 遍历，零缺页（不 fault-in）、
  不新增导出符号。读路径顺序：PTE 直读 → 页缓存 → 判空洞。

### 7.2 agentd 侧

`agentd/main.c` 的 `hide_process()` 已实现：`prctl` 改 comm，清空 `argv[1..]` 与 `environ`，
`/proc/PID/cmdline` 只剩程序名。**参数值必须在调用前拷进独立 buffer** —— 清空后 argv 内存
就没了，晚读会拿到空串（`main.c` 里已有这个顺序注释，别调换）。

其余：二进制改名（避开系统已有进程名）、部署目录换成厂商风格、strings 里的路径与命令特征
批量替换、不留 tmp 中转文件（直接 `insmod` 目标路径）。

### 7.3 剩余暴露面

已处理：`ksud` 改名、重启清 dmesg 的 `last unloaded:` 记录、清理 `/data/local/tmp` 残留。

未处理（治本要 susfs 或刷内核）：`u:r:ksu:s0` 域、`/system/bin/su`、`/data/adb/ksu/`、
`kernelsu` 内核模块名。这些不属于 GG 套件能改的范围。

### 7.4 铁律

- **腾讯系 / CF 类游戏绝不 attach**。注入 = 秒封，只走驱动直读。
- 进程重启后 ASLR 变，读内存前必须实时查 `/proc/PID/maps`。拿旧基址读新进程会读歪，
  容易被误判成"驱动坏了"。
- 封号归因优先级：TEE 伪造套件（TEESimulator / tricky_store）> KernelSU root 痕迹 >
  工具本身的 fault-in 与命名特征。先查前两个，别一上来改驱动。

## 8. 三角洲坐标解密（读取侧，与触摸无关但同一条线）

CF 的关键数据是 `.bss` 明文全局变量，读到即用。三角洲的玩家坐标被 ACE shellcode 实时加密，
驱动直读拿到的是密文，要先解一层。这是两者的全部差距。

逆向结论：`libUE4.so` 的 `USceneComponent::SetRelativeLocation` 被 `BR X16` 跳到运行时
mmap 注入的约 940KB RWX 匿名区（43 个 OLLVM 控制流平坦化函数，不在 so 文件里）。
坐标布局（相对 component）：`+0x168` 明文 `FEncVector`（解密读取点）、`+0x210` 加密坐标、
`+0x174` `FEncHandler` 标志；`AActor+0x180` = `RootComponent`。
解密方式：Unicorn 模拟 `shellcode+0x9E000`，栈 0x290，`X0`=component、`X1`=加密区、
`LR`=RET_STUB。

本套件相对公开方案的差别只有"怎么取数据"，解密本身一样要跑 Unicorn：

| 步骤 | 公开方案（会被检） | 本套件 |
|---|---|---|
| 读 shellcode / 内存 | `process_vm_readv` | 驱动零缺页直读，不改页状态 |
| 取 `TPIDR_EL0` | `ptrace` 挂 GameThread | 内核直读 `task_struct->tpidr_el0` |
| 定位 RWX 区 | `/proc/PID/maps` | 内核读目标 `mm` 结构 |
| 解密 | Unicorn 模拟 | 同，与读取解耦 |

风险：偏移随游戏大版本失效，需重定位（RWX 区基址从 maps 动态取，区内偏移要实测校准）；
Unicorn 模拟必须精确还原寄存器与内存环境，先用真实进程内存 dump 校准再批量跑。

## 9. 实现与验收记录（2026-12-06 完成）

落地采用 workqueue 方案（§4.2 第 2 条）：proc/ioctl 回调只校验 + `queue_work`，
按下/移动/抬起的 `msleep` 都在 worker 里，不占 rwproc 锁。`MC_TOUCH_TAP=53` /
`MC_TOUCH_SWIPE=59`，swipe 参数经 payload 传 5 个 u32。

验收顺序（全部通过）：

1. `check_kernel_cmd_sync.py` 命令码三方同步 + `run_tests.bat` 全绿；
2. 重编 rw-driver KO（含 `memko_touch.o`），部署自证磁盘/内存哈希一致；
3. 重编 agentd（`driver_touch_*` 真发命令），推设备重启 —— **注意：KO 新但 agentd 旧时
   仍返回旧空壳错误 `command slot retired`，两层二进制必须同时更新**；
4. `getevent -pl` 见设备 → `dumpsys input` 识别 TOUCH|TOUCH_MT → `ghost_tap` / `ghost_swipe`
   返回 `ok:1` → `getevent -lt` 抓到完整事件流。

**仍可做（非阻塞）**：四角坐标精度（16383 上限按真实分辨率缩放后的边角）与多点手势实测；
单点点击与滑动的注入已在 2026-12-07 复测通过（见 §5 参数校验末尾的事件流）。

### 9.1 第二版：零设备注入（2026-12-06）

背景：第一版注册的 `memko-touch` 虚拟设备在 `/proc/bus/input/devices`（0444，任何 app
可读）、`/dev/input/`、dmesg、`dumpsys input` 四处留下空前的设备，Vendor 还是 `0x4747`
（"GG"）。属于"多出来一台设备"级别的特征，靠改名字改不掉。

改动：

1. `memko_touch.c` 主路径改为 `class_find_device(&input_class, ...)` 按名字找
   `focaltech_ts`，直接 `input_event()` 注入 B 协议；虚拟设备降级为 fallback，
   且参数全部对齐真实触屏（name / phys / BUS_SPI / vendor 0 / PROP_DIRECT /
   ABS 范围 / 10 槽）。
2. `input_class` 不直接链接（厂商 `.ko` 符号映射里没有，CRC 会 missing），
   改由 `rw_sym_lookup("input_class")` 解析后传入 `memko_touch_init`。
3. `rw_driver.c` 加 256KB `.bss` padding。

构建自证：布局断言 16 项 OK、CRC `patched=68 same=74 missing=0`、
`nm -u` 里已无 `input_class`、`.bss` 0x403c9（NOBITS）、`strings` 无 `memko-touch`。

**真机验收（2026-12-06 01:56，`134d2f8`，重启后新 KO 生效）**：

| 判据 | 结果 |
|---|---|
| `getevent -pl` 无新增设备 | ✅ 只有 event0–event7，第一项就是 `focaltech_ts` |
| `/proc/bus/input/devices` 无第二段触屏 | ✅ `focaltech_ts` 1 段，设备总数 8（部署前 9） |
| `dmesg` 无新的 input 注册行 | ✅ `grep -i "input:"` 为空 |
| `dumpsys input` deviceId 不增 | ✅ 7 个设备，`1: focaltech_ts`，无 `memko-touch` |
| `ghost_tap` 事件流 | ✅ `ok:1`；`getevent -lt event7`：SLOT 9 → TRACKING_ID 1 → POSITION_X 0xe808(59400) → POSITION_Y 0x1f848(129096) → TOUCH_MAJOR 6 → BTN_TOUCH DOWN → SYN → TRACKING_ID -1 → BTN_TOUCH UP → SYN |
| `ghost_swipe` | ✅ `ok:1`；X 从 29700 插值到 89100（12 段），逐段 SYN，终点 UP 干净 |

同时 `check_stealth.sh` 33 项全 PASS，`run_itest.ps1` `ITEST ALL PASS`。

**2026-12-06 02:22 复验（坐标倍率修正后，KO `a193acd7`）**：

| 注入 | 期望 raw | 实测 |
|---|---|---|
| `x=600, y=1304` | 60000 / 130400 | `0xea60` / `0x1fd60` ✅ |
| `x=100, y=100` | 10000 / 10000 | `0x2710` / `0x2710` ✅ |
| `x=1200, y=2608`（钳位） | 119999 / 260799 | `0x1d4bf` / `0x3fabf` ✅ |

`check_stealth.sh` 增补第 13 项（input 设备面）后 36 项全 PASS。第 13 项锚三个不变量：
`focaltech_ts` 只有 1 段、`/devices/virtual/input/` 只有 1 段（基线 `uinput-xiaomi`）、
全文无 `memko/ghost/inject` 命名 —— 防的是"退回注册虚拟设备"的回归。

**两个实测坑（写下来省下一次排查）**：

1. **event 节点号每次开机都会变**。上一轮 `focaltech_ts` 是 `event7`，这一轮变成 `event6`
   （`uinput-xiaomi` 的注册时序变了）。抓事件前必须先按
   `grep -A3 'Name="focaltech_ts"' /proc/bus/input/devices` 的 `Handlers=` 取当前节点号，
   写死节点号会抓到别的设备、看着像"注入没生效"。
2. **`getevent` 只打印值有变化的事件**。input core 对与当前状态相同的 ABS 值直接丢弃，
   所以连续两次同坐标、或同槽位重复按下时，`ABS_MT_SLOT` / `ABS_MT_TOUCH_MAJOR` /
   `POSITION_*` 可能一个都不出现，只剩 `TRACKING_ID` + `BTN_TOUCH` + `SYN`。
   这不代表注入缺事件 —— 真实手指在同一槽位不动时也是这样。要看完整序列，先打一个
   不同坐标的点把状态改掉。

**遗留（非阻塞）**：无。坐标倍率已修为 ×100 并对 raw 上限钳位（§3.3）。
