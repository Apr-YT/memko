# AGENTS.driver.md — KO / 读路径 / 硬件断点 / 隐蔽性

> 只写"不能怎么改"和"改完怎么验"。现状与数字见 `docs/engineering/DRIVER_MATRIX.md`、
> `PROJECT_MAP.md`。

## 1. 构建：配置漂移会编出"能加载但读错字段"的模块

两个模块的产物是 `rw-driver.ko`（内存）与 `brk-driver.ko`（断点），加载名不同
（同名第二个 `insmod` 直接 `-EEXIST`）。proc 节点路径由 `proc_key` 运行期传入，
与模块名无关，改名不影响 agentd 探测。

**不变量**：`.ko` 必须用**设备 config** 构建。2026-11-27 那次 W/R 断点打死目标，
根因就是用 AOSP 默认 config 编出的模块：`task_struct` 的 `pid` 读 0x648，设备是 0x708，
`sched_class` 之后字段整体 +192 且位移非均匀（元凶 `CONFIG_SCHED_CLASS_EXT`）。

由此产生的硬规则：

- `scripts/ko_layout_assert.h` 把设备 BTF 的 16 项布局写成 `_Static_assert`，
  `build_ko.sh` 构建前编探针模块，不等即 `GG_LAYOUT mismatch` + 退出。**别绕过它**。
- 模块里禁止依赖 `task_struct` 编译期偏移的 inline：`task_pid_nr()` 在错布局下
  恒读 `pushable_tasks.prio`（普通线程恒 120），多线程全部串成一个"tid"。
  需要 tid 用 `__task_pid_nr_ns(t, PIDTYPE_PID, NULL)`；需要身份用 `task_struct *` 指针比较。
- 只用 `current`（per-cpu）、`thread_info`（偏移 0）、调试寄存器、`EXPORT_SYMBOL` 函数。
- 换设备/内核：从 `/sys/kernel/btf/vmlinux` 取新值更新 `ko_layout_assert.h`，
  再把新的设备 config 放进 `build/`，版本三元组与 `STRUCT_MODULE_SIZE` 留空自动推导。

## 2. 读路径：pfn 换算必须走 `virt_to_pfn`

`__va(p) = p - memstart_addr + PAGE_OFFSET`，所以 `cur - PAGE_OFFSET` **不是**物理地址。
早期守卫写 `PHYS_PFN(cur - PAGE_OFFSET)`，少减 `memstart_addr`（本机 2GB），
错位 pfn 落进 MMIO 空洞时 `pfn_to_online_page` 返回 NULL，整页静默丢弃。
表现是"时好时坏"——每页是否被丢取决于地址，所以查了两轮才定位。
修复后全量搜索命中数 13681 → 20698（此前的搜索结果一直在漏）。

**现在的写法**：`pfn_to_online_page(virt_to_pfn((void *)cur))`，`virt_to_pfn` 内部已扣
`memstart_addr`。配套约束：`pmd` 大页要单独处理；页表遍历必须在 `mmap_lock` 内；
`__pa(si.totalram)` 不能当物理地址上界（真机合法 paddr 可达 0xaffffefff，RAM 只有 11.6GB）。

## 3. 写路径：写未驻留页返回 0，不报错

`OnCmdWriteProcessMemory` 在 `force=0`（agentd 恒传 0，强写会 panic）时逐页
`get_proc_phy_addr`，页表项不存在（页从未被 touch）就 `break`，返回**已写字节数 0**，
`last_error` 为空。看起来成功，实际一个字节没写。

- 调用方一律按**返回长度**判成败，不能只看"没有负值"。
- 要写未驻留页，只能让目标进程自己先 touch 那一页（itest 用例 15 的种子页就是这么修的）。
- 读路径同理：`force=0` 读未驻留页是短读，所以 dump 遇短读即失败——
  补零的备份比不备份更危险。

## 4. 匿名通道：proc 节点是 bootstrap，删不掉

`CONFIG_USE_ANON_CHANNEL` 打开后，agentd 通过 proc 节点发 `ANON_GET_FD`，驱动在
**发起系统调用的进程** fd 表里 `fd_install()` 一个 `anon_inode:dmabuf`，之后命令走
`ioctl(fd, <总长>, [33B 头][payload])`。

**proc 节点不能删**：`fd_install` 只能发生在用户态触发的路径里，而用户态第一次触发的
唯一入口就是 proc 节点；它同时是 agentd 崩溃重启的重连入口。纯匿名做不到，别再试。
**key 不能随机化**：key 是路径名，readdir 又被隐藏过滤，随机化后 agentd 无从发现。

四条改动红线：

1. **按 fd 归属分流**。判据是 fd 号（mem-proc / mem-anon / bp-proc / bp-anon），
   不是"当前 anon fd"变量。写死成 `use_anon ? d->rwproc_anon_fd : -1` 会让断点模块的
   `cmd=3` 发到内存模块的匿名 fd，被当成 `READ_PROCESS_MEMORY` 返回 `-EFAULT`
   （症状：`GET_NUM_BRPS=-1`，而它纯位运算不可能返回负数——这个矛盾就是突破口）。
2. **magic 只能挡外来 fd**。每个 fd 校验的是属主模块自己的 magic，把命令发到别的模块的
   fd 上必然通过校验。`"NOVA"` / `"AFEI"` 的作用是防"非本模块造的对象"被当 ctx 解引用。
3. **release 回调要接**：anon fd 走 `anon_channel_release()`，不是模块自己的 release。
   不接 `AnonReleaseThunk → clean_hwbp_owner(filp)`，关 fd 不回收断点，
   agentd 崩溃重连后断点一直挂着，直到卸载模块。
4. **owner 传 channel 的 filp，不传 NULL**。每通道各自 `anon_inode_getfile()`，filp 天然唯一；
   传 NULL 会让归属隔离退化成通配，A 能清 B 的断点。

ioctl 的 `cmd` 必须传**本次可用缓冲区总长**（与 proc `read` 的 `rd` 同值），
传死 33 会让带 payload 的命令在驱动侧 `-EINVAL`。驱动侧闸门两条，与 proc 路径对齐：
`buf_size > 上限`、`buf_size > size - 头长`（减法比较，防 `size_t` 回绕）。

归属隔离的边界：驱动层两个 fd 之间互不影响（`SET_HOOK_PC` 越权返回 `-EINVAL`）；
但 agentd 是单进程、只有一个 bp 匿名 fd，**所有 wire 客户端共用它**，A 的
`CLEAR_HIT_BUF` 能清 B 的。这是已知限制，不是 bug。

## 5. 硬件断点：W/R 型必须由模块自己 step-over

内核侧事实（`arch/arm64/kernel/hw_breakpoint.c`）：

- 数据观察点是同步异常，命中时 ELR 仍停在**尚未提交**的访存指令上。
- `watchpoint_handler` 用 `step = is_default_overflow_handler(wp)` 决定要不要单步过去，
  该判定只认 perf 自己的默认溢出回调。模块用自定义 `hwbp_handler` → `step=0` →
  内核 `if (!step) return 0;`：不撤使能、不 arm 单步、不动 ELR。
  结果是同一条 store 无限重入，目标进程永久冻死（3.7–5.0M 次异常/秒，store 从未提交）。

**修复形态**（已落地，改动前先读）：

- 命中 → 记录 → `wr_slots_toggle(addr, 0)` 把**该地址上所有 WVR 相等的槽**一起摘使能
  → 置 `TIF_SINGLESTEP` + `SPSR.SS` → 单步一条。
- 装回由模块自己注册的用户单步钩子完成（kallsyms 解析，非导出符号）：
  装回该地址的 WCR 使能、清 `TIF_SINGLESTEP`/`SPSR.SS`，返回 `DBG_HOOK_HANDLED`
  让内核不发 SIGTRAP。
- **必须按地址整组摘/装**，不是"找到自己的槽"：同地址允许注册成多个断点（按线程各一份），
  只改第一个匹配槽，其余继续命中，又是一次卡死（实测同地址装 4 个 W：3.18M 次命中、靶子挂住）。
- **不要照抄内核的 `wps_disabled`**：那要写 `task_struct->thread` 的编译期偏移，
  错布局下会让单步落成 SIGTRAP 直接打死目标。现在的纪律见 §1。

**降级绝不允许退化成卡死**，三条路径都要置 `GG_HWBP_FLAG_DEGRADED`：

| 情形 | 处理 |
|---|---|
| 找不到槽位 | `regs->pc += 4` 跳过这条指令（丢一次命中） |
| EL1 侧访问（uaccess 往被监视缓冲写） | 只摘使能，不抢单步 |
| 单步钩子解析不到 / 调试器正在单步 | 只摘使能，不抢单步 |

状态位通过 `GET_HWBP_HIT_COUNT` 数据区第三个 u64 回给 agentd（bit0=做过 step-over，
bit1=出现过降级），最终出现在 `watch poll` 的 `degraded` 字段。

**三条被证伪的捷径，别再用**：

1. `SUSPEND`——只跳过记录，回调照样不摘使能、不推进 PC；旧实现里进程照旧冻死。
   现在 `suspended` 只跳过记录，step-over 照做。
2. `UNINST` 再装回——确实放行，但只能由另一个进程事后做，等于关掉监视。
3. `SET_HOOK_PC` 到 `pc+4`——命中 1:1 看似成立，但**写全丢**（跳过了 store 本身）。

另：把断点挪到 `pc+4` 装 X 断点也不通——回调里直接改 BVR/BCR，perf 的 `bp_on_reg[]`
不认；走 `modify_user_hw_breakpoint` 会拿 mutex，调试异常上下文里必然
scheduling while atomic。

**容量与边界**：

- ARM64 只有 6 个硬件断点槽，`memko_watch_set` 后必须 `memko_watch_clear`，否则后续
  `INST` 返回 `-ENOSPC`（表现为"代码坏了"，实际是槽被占）。
- 模块静态句柄表 `HWBP_MAX_HANDLES=16`，所以 watch 对一个进程最多覆盖前 16 个线程
  （`start_all` 按 `/proc/<pid>/task` 顺序注册，第 17 个起 ENOSPC 被跳过）。
  200+ 线程的进程"没命中"先怀疑这个，不是地址错。
- 命中缓冲 `HWBP_HIT_CAP=1024`：满了不再记录，看到的是**最早 1024 次**。
  watch 适合低频事件，不适合监控高频写。
- `INST_PROCESS_HWBP_ALL` 已下线并从枚举移除（下线时驱动返回 `-EOPNOTSUPP`）：它用
  `group_leader` + `next_thread` 做驱动内线程遍历，错布局下把 `mm_struct` 当
  `task_struct` 走，调用即 oops。agentd 在用户态枚举 `/proc/<pid>/task` 逐线程注册，
  效果等价。原号位 `13` 现归 `BC_UNINST_HWBP`，不要按旧号去认命令。
- `SET_PROCESS_ROOT(10)` 同样下线：靠 comm 字符串扫描猜 cred 偏移，猜错就是静默
  改写目标 uid/gid/cap。将来若需提权只做调用者自提权
  （`commit_creds(prepare_kernel_cred(current))`，且 pid==getpid）。
- `SUSPEND/RESUME` **不冻结线程**，只控制是否记录命中。判"是否冻死"不能看它。

## 6. 隐蔽性：四层，缺一层就等于没做

| 层 | 做法 | 判据 |
|---|---|---|
| dmesg | 裸 `printk` 全改 `printk_debug`（受 `CONFIG_DEBUG_PRINTK`，当前关闭＝空） | `grep -i rwproc` 0 条 |
| procfs | `hide_procfs_dir.h` 过滤 readdir；节点权限 0600 | `ls /proc` 查不到，非 root 打不开 |
| fd 表 | 升级匿名 inode，名字叫 `dmabuf`（不是 `rwproc`），拿不到时退回 proc read | `ls -l /proc/<pid>/fd` 无 proc 节点链接 |
| kprobes | 摘掉 debugfs 的 kprobes 登记目录 | `/sys/kernel/debug/kprobes/list` 无 `proc_root_readdir` |

改完跑 `scripts/check_stealth.sh`（任一项 FAIL 即退出码 1；项数随 `ko/` 里的包数量浮动，
当前 30 项 —— 每份包展开 4 个子检查，所以别把数字写死）。最后一项是
"功能仍正常（日志有 `channel OK`）"——**只验看不见不验还能用，很容易把驱动改瘸了还庆祝隐藏成功**。

**CFI 补丁无法消除**。内核开 `CONFIG_CFI_CLANG` 后所有间接调用点都插了 `__cfi_check()`，
hwbp 的 handler 由内核在**自己的调用点**调用，检查在调用方。模块编译期
`-fno-sanitize=kcfi` 解决不了，关掉就 panic，且没有替代路径。
`cfi_bypass.h` 把几个失败处理函数改成空操作，常驻 patch 是已知代价
（完整性自检能抓到，但需要 root 主动算 text hash，比 dmesg/fd 表那类被动暴露面高得多）。
同一 `#ifdef` 里的 `disable_kprobe_blacklist()` 是 `rw_sym_lookup` 探敏感符号用的，
关掉会让 UNHIDE 逃生舱失效。

**锁节点名是跨版本契约，不要跟着项目名改。** `GG_LOCK_NAME`（`gg_mm` / `gg_lk`）是
单实例锁的 proc 节点名，两个模块各一个。模块加载后 `hide_procfs_dir` 会把自己藏起来，
隐藏态下 `rmmod` 找不到模块（`/proc/modules` 里没有它），只能重启 —— 除非先走逃生舱
`MC_UNHIDE_MODULE`（`memko_module_unhide`），它 `list_add` 把模块挂回链表 + `kobject_add`
恢复 sysfs，之后 `rmmod` 就正常了。所以新版本必须能用**同名**锁查到旧实例并拒绝加载。
换锁名等于放弃这条保护：新模块按新锁名查，查不到旧实例就装进去，同一份物理内存
被两个模块同时操作。项目改名时这一处故意保留旧名；`check_stealth.sh` 里那行自检
也跟着锁名走，不能只改一边。

### 6.1 免重启换 KO（2026-12-06 真机验证）

轮换驱动不必 `reboot`：

```
memko_module_unhide{"module":"mem"}   →   /proc/modules 出现 rw_driver
memko_module_unhide{"module":"brk"}   →   出现 brk_driver
sh start_agentd.sh stop               →   agentd 停（不停会占着节点，rmmod 失败）
rmmod brk_driver; rmmod rw_driver     →   两条都 rc=0，exit 依次跑完
跑 deploy.ps1                          →   推 .ko.gz + insmod，三态自证 7/7
```

两个细节：模块名是 `rw_driver` / `brk_driver`（来自 `KBUILD_MODNAME`，**不是**文件名
`rw-driver_6.12.69-....ko`）；`rmmod` 后 `/proc/modules` 的 `grep -c` 返回 0 是正常结果
（grep 无匹配返回 1，不是失败）。`unhide` 到新模块 `insmod` 之间模块暂时可见（几秒），
新版本 init 里 `hide_by_default` 会重新藏回去。


## 7. 做不到的，别再试

- **自监视会卡死**：同一 task 既是断点目标又是写入者，首次 store 即永久卡住
  （`R` 状态、`utime≈0.05s`、72k 非自愿切换、无 oops）。断点必须装在另一个 task 上，
  fork 靶子或对目标 pid 操作。业务链路天然满足，只有自测写法会踩。
- **readdir 竞态在本机不可证伪**：单全局 `old_filldir` 的跨 ABI 串扰需要真 AArch32
  EL0 + `CONFIG_COMPAT`；Redmi myron 是 64 位纯环境（32 位走 tango32 翻译，
  内核里同样落 `filldir64`），实测 0 vs 0。**不要写成"修复已验证"**，
  只能说"本环境不可证伪"。按 `dir_context` 索引的小表版本已在代码里。
- **proc 节点删不掉、key 不能随机化**，理由见 §4。
- **`ko_rollback/` 不是随时可退的安全网**：那两份包（`.ko.gz`）是旧 key 编的，用当前
  `agentd.conf` 的 key 加载会对不上节点名。回滚要么临时改回旧 key（用完立刻换回、
  不写回仓库），要么 `insmod proc_key=<旧 key>`。回滚时要先 `gzip -dc` 解出 `.ko`
  再 insmod —— 设备上不存明文模块（见 TOUCH.md §7.1）。
- **读路径的"每页固定开销"已经到底**：复用外层 `mm`（省每页 `pid_task`/`mmput`）
  值 0.4 ms / 64 MB；顺序读缓存 pgd→pmd（`7EC0D3C8…`，已回退）实测 0 ms，因为
  顺序访问时这四级一直热在 L1。别再从页表遍历上找收益，要压 64 MB 只能少搬数据
  （搜索策略）。数据见 BENCH.md §3.3–3.4。
- **换 KO 做 A/B 不能只换 `.ko` 文件**：`deploy.ps1` 拒绝不是由当前源码编出的产物
  （`stale artifact`），而它的流程是先 `rmmod` 再部署——被拒后设备上**没有驱动**，
  agentd 的 `unhide` 等命令会一直没人应答，bench 表现为命中 0 或挂住。
  正确顺序是"在 `ko/` 里改源码 → `build_ko.bat` → 部署"；模块已卸载时不要再发 `unhide`。
- 换完 KO 后 agentd 手里的 fd 全指向死 inode，要么重启 agentd，要么
  `memko_kernel_status{"op":"reconnect"}` 热重连。热重连不动 `session_pid`，
  但已装载的 hwbp 属于旧模块实例，**要重新 set**。

## 8. 改完怎么验

```
scripts\build_ko.bat all          # 布局 assert 必须打印 16 项 OK；CRC 修补 missing=0
tests\unit\run_tests.bat          # 结构护栏（含命令码三方同步、KO 改错地方护栏）
scripts\deploy.ps1                # 部署 + insmod
tests\integration\run_itest.ps1   # ITEST ALL PASS
scripts\check_stealth.sh          # 全 PASS（项数随 ko 包数量浮动，不写死）
```

断点改动另跑 `hwbp_smoke`：T01–T18 覆盖闸门、`buf_size` 回绕、per-handle 作用域、
CLEAR_HIT_BUF、双 fd 隔离。**`ITEST ALL PASS` 不等于 hwbp 验过**——要看到 `bp id` 那两行。
