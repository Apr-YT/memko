# DRIVER_MATRIX.md — 驱动能力与 KO 版本

> 真机基准：Redmi myron / 6.12.69 / KO 通道。协议字段见 [PROTOCOL.md](PROTOCOL.md)，
> 构建见 [TOOLCHAIN.md](TOOLCHAIN.md)。

## 1. 唯一驱动型

| 项 | 值 |
|---|---|
| 通道 | `/proc/<key>/<key>` 的 33B 头 read；内存模块可升级为匿名 fd + ioctl |
| 两个 LKM | `rw-driver`（内存 + GG-TOUCH）/ `brk-driver`（硬件断点） |
| 加载 | `install_ko.sh` 预加载；agentd **不做 insmod**（模块隐藏，重复 insmod 会 EEXIST） |
| 通道失败 | **直接报错，不降级** |

没有降级链，所以 rwproc 出问题就是真出问题，不会"悄悄变慢"。

## 2. 状态值

| state | 常量 | 判定 |
|---|---|---|
| 1 | `ST_DRIVER` | `OPEN_PROCESS(self)` + 读写静态变量回环成功 → `kernel-driver` |
| 4 | `ST_UNAVAILABLE` | 通道不可用 |

2/3/5 是已删除的降级态，枚举保留数字但不产生。

**自检的局限**：读的是**自己**进程，只证明节点与页表遍历可用，不证明别的进程能读。
真实可用性看 `attach` + 实际读写。

## 3. 工具 × 依赖

**需要设备通道**：read / read_bytes / hex_dump / view_memory / write / set_results /
search 家族 / freeze 家族 / pointer 家族 / aob_resolve / filter_results / results_refresh /
results_save / results_load / region_dump / region_restore / dump_list / region_diff /
screen_diff / screen_watch_refine。

**需要会话（先 attach）**：target_info / module_list / module_base / calc_offset /
resolve_symbol / disassemble / pause / resume / watch 家族 / result_count / get_results /
clear_results / search_undo。

**不依赖会话**：kernel_status / self_test / device_info / status / list_processes /
attach / detach / shell / module_unhide。

**纯 PC 本地**：annotate 家族 / context / ui_command。

**触控**：ghost_tap / ghost_swipe，走 KO 的 `MC_TOUCH_TAP`(53) / `MC_TOUCH_SWIPE`(59)，
复用真实触屏 `input_dev` 注入，会真实点击屏幕。

## 4. 硬件断点：可用，但有明确边界

自编译模块 + 运行时命令码探测（`GET_NUM_BRPS == 6`）才放行。
afei 的 prebuilt 会崩内核，已不再使用；`deploy.ps1` 会清掉 staging 里的旧名文件。

### 4.1 四个原始缺陷（自编译模块已全部修掉）

| 位置 | 缺陷 | 后果 |
|---|---|---|
| 命令枚举 | 首项无赋值、从 0 起，而 agentd 按 1 起发 | `cmd=1` 落到 `CLOSE_PROCESS` → `put_pid((struct pid*)1)` 解引用野指针 → 整机重启 |
| 命中回调 | 调试异常上下文里 `mutex_lock` + `vmalloc` | `scheduling while atomic`，命中即崩 |
| HIT_DETAIL | 返回**条目数**，调用方按 `字节数/312` 折算 | 条数 < 312 时恒为 0 → 永远取不到命中 |
| 执行断点 | 只摘使能，perf 仍会把断点写回硬件 | PC 停在断点指令上无限重复触发，进程卡在 R 状态 |

修法：枚举从 1 起、句柄表改固定 16 槽数组、命中缓冲在 INST 时一次性分配、回调内只
`memcpy`、`struct mutex` → `raw_spinlock_t`、`copy_to_user` 挪到锁外、DETAIL 返回字节数。

执行断点的"挪位"不能在回调里走 perf API（会拿 mutex），改为直接写 BVR 两段式：
首次命中记录后把断点挪到 `pc+4` 让原指令执行，在 `pc+4` 再命中时挪回原地址（这次不记录）。
**数据断点不能用这个办法**——那会跳过 store 本身，写全丢。W/R 型必须走模块自己的
step-over（见 `AGENTS.driver.md` §5）。

### 4.2 `struct module` 尺寸必须对

| 树 | this_module | 能否加载 |
|---|---|---|
| vanilla 6.12 + 设备 config | 1280 | ❌ |
| vanilla + GKI 的 `module.h` | 1344 | ❌ |
| **完整 GKI android16-6.12 + 设备真值 config** | **1600 (0x640)** | ✅ |

差的 256 字节不是换头文件能补的：GKI 在末尾加了 `scmversion`、无条件 `sig_ok`、
4×`ANDROID_KABI_RESERVE`，这些字段受 GKI 特有 CONFIG 影响，只有完整 GKI 树让
`olddefconfig` 认全设备 config 才对得上。设备 BTF 的 `struct module` size 也是 1600，
两条独立来源互相印证。

vermagic 由 `SUBLEVEL=69` + `CONFIG_LOCALVERSION="-android16-6-4k"` 直接产出，
不做二进制改串。设备 `uname -r` 带 git hash 与 ABO 编号，但内核比较 vermagic 时放宽到
该后缀，所以 `6.12.69-android16-6-4k` 能加载。

### 4.3 版本表为空不影响加载

树没编过 `vmlinux` 就没有 `Module.symvers`，`__versions` 为空，实测仍能 insmod——
内核按名解析未定义符号，版本表空只警告不拒绝。要真 CRC 必须完整编译内核树；
本项目走 `patch_ko_versions.py` 从厂商 ko 的映射 + kcrctab 补 CRC，修完 `missing=0`。

### 4.4 命令码基准探测

```
cmd=3 (GET_NUM_BRPS) → 现役模块 6（执行断点槽数）
                     → 0 起始的旧模块 4（那条实际是 GET_NUM_WRPS）
```

只有 6 才放行，否则 `GGERR_DEGRADED`。**绝不探测 cmd=4**（0 起始下是 INST，参数全零高危）。
`agentd --hwbp` 可跳过探测（自担风险）。

### 4.5 隐藏模块的两个副作用

`CONFIG_HIDE_BY_DEFAULT` 把模块从内核链表摘除后：

- `rmmod` 永久失败，换模块只能**重启设备**；
- `insmod` 同名模块**不会被拒**，后加载的会 `remove_proc_subtree` 顶掉前一个的节点——
  表现为"明明部署了新版，`cmd=3` 却返回 4"。

排查：发 `cmd=3` 看返回 6 还是 4。

## 5. KO 版本谱系

**现役**（`build/ko_built/`，`deploy.ps1` 只从这里取件）：

| 文件 | 大小 | 职责 |
|---|---:|---|
| `rw-driver_6.12.69-android16-6-4k.ko` | 50,824 | 内存读写 + GG-TOUCH |
| `brk-driver_6.12.69-android16-6-4k.ko` | 70,768 | 硬件断点 |

两者 CRC 修补 `missing=0`，vermagic `6.12.69-android16-6-4k SMP preempt mod_unload
modversions aarch64`。`build/ko/` 里另存同内容的无版本后缀副本（入库，随仓库走）。

**历史产物**（`build/ko/_dev/`，别按时间戳选）：

| 文件 | 结论 |
|---|---|
| `rwproc_v2.ko` | 旧版里最稳的一份，留作对照 |
| `rwProcMem_gki.ko` | 读全 0，弃用（pfn 判据写错） |
| `rwproc_dbg.ko` | 唯一开 `CONFIG_DEBUG_PRINTK` 的版本，抓页表日志用 |
| `prebuilt/rwProcMem_slim.ko` | vermagic 不匹配，insmod 报 `module_layout` |

## 6. 已定案的两个故障模式

### 6.1 部分页静默读不到

`phy_mem_fast.h` 的 pfn 守卫曾写 `PHYS_PFN(cur - PAGE_OFFSET)`。arm64 线性映射是
`__va(p) = p - memstart_addr + PAGE_OFFSET`，所以 `cur - PAGE_OFFSET = p - memstart_addr`，
不是 p（本机 memstart_addr ≈ 2GB）。错位 pfn 落进 MMIO 空洞时 `pfn_to_online_page` 返回
NULL，整页被静默丢弃——是否被丢取决于地址，所以表现为"时好时坏"。

修法：`pfn_to_online_page(virt_to_pfn((void *)cur))`。修复后全量搜索 count 13681 → 20698，
耗时不变，说明此前约三分之一的页根本没读到。

### 6.2 两个同名功能模块并存

设备上曾并存 `apr_dlkm.ko`（rwProcMem 的原始编译名）与 `rwProcMem_<ver>.ko`。
模块名不同所以都能 insmod，但 proc 节点只有一个——先加载的占住，后加载的
`proc_mkdir` 失败 fallback 到 `/proc` 根。**agentd 永远打开先加载那个**，
表现为"换了 KO 不生效"。根因是 deploy 的 staging 目录从不清理，现在每次部署前清空。

## 7. 已删除的链路

| 链路 | 时间 | 原因 |
|---|---|---|
| GG 核心注入（`lib5_stub` + `libKernelGg.so`） | 2026-10-21 | 从未成功；唯一会改写用户 `lib5.so` 的动作；只认 qx/dev 协议，不支持本仓 KO 通道 |
| hook / dev / qx 三型后端 | 2026-10-21 | 都没有可用 KO、从未真机执行；hook 型自检用 `process_vm_readv` 读自己必然成功，是假阳性 |

wire 命令码 28/29 保留占位，调用返回明确错误。

## 8. 驱动相关待办

- 读路径合并连续页：2026-12-07 二次尝试（连续段直投 + 尾部重投）真机 A/B 无可测收益、
  无回归，代码保留；结论与已知边界见 BACKLOG P1、BENCH §3.7。
- `memko_disassemble` 对 ELF 头起始地址返回 `count=0` —— 已定性为预期行为，非缺陷：`h_disassemble` 读内存失败会明确报 `GGERR_INTERNAL "read failed"`，不会返回 0；0 条只出现在读到有效字节但 Capstone 解不出指令时。ELF magic 与 header 字段按 arm64 指令解码大多无效，从头扫到第一个无效半字即停。
- hwbp 双 fd 的 T19–T22 用例已上机通过（23/23 PASS）：关 a1 后 a2 仍存活、A 清不掉 B（cross=-22）、匿名双通道 a1/a2 独立计数。文档此前的"缺上机结果"已消掉。
