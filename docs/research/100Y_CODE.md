# 100Y_CODE.md — 代码级推演

> 与 `100Y_SIMULATION.md` 的区别：那份讲阶段与判据，这份讲**具体代码在哪一年坏、
> 坏在哪一行、换成什么**。现在这一侧全部引自真实源文件（带行号），未来的代际是
> 构想，标了年份和触发事件，不是实测。
>
> 基线 `dd82c9d`。日期口径：Y0 = 2026。

## 读法

六条谱系，每条从**现在真实存在的代码**出发，往后推四五代。判断"哪年坏"用的是
内核演进史的外推：Linux 6.1 把 VMA 从 rbtree 换成 maple tree，这类结构级改动
大约每 8–12 年一次；KMI 导出表收窄大约每 3–5 年一次；`pte→page→phys` 这类链路
二十年没变过。

---

## L1 VMA 遍历：一个文件 20 份拷贝

> **2026-12-06 事后追记：这一节推演的事当天就做了，比 G2 判断的 Y8 早了七年。**
> `proc_maps.h` 已从 2,925 行降到 290 行，19 份历史版本归档到
> `ko/legacy/proc_maps_versions_3.10-6.1.h.gz`，`rw-driver.ko` 的 sha 逐字节不变
> （`9ff11da86198b7ca`）。为什么提前——见本节末尾"提前发生的原因"。
> 下面 G1 描述的是改动前的状态，作为推演依据保留。

### G1 · 2026（真实）

`proc_maps.h` 2,914 行（追记前）的真实结构不是"一套实现"，是**按内核版本整段复制**：

```
#if MY_LINUX_VERSION_CODE == KERNEL_VERSION(3,10,0)     -> 一份 164 行实现
#if MY_LINUX_VERSION_CODE == KERNEL_VERSION(3,10,84)    -> 同一份，微调
... 共 19 个精确版本
#if MY_LINUX_VERSION_CODE >= KERNEL_VERSION(6,6,30)     -> 最后一份（通用分支）
```

`get_proc_maps_list` 这个同名函数在文件里定义了 **20 次**。6.12.23 只匹配最后那份，
前 19 份在预处理阶段全部消失。

**2,914 行里真正进产物的是 135 行。有效代码率 4.6%。**

老版本那 19 份用的是 `mm->mmap` + `vma->vm_next`（`mm->mmap` 在 6.1 被删，
所以它们注定不会被 6.1+ 选中）。6.12 那份用迭代器：

```c
{
	VMA_ITERATOR(iter, mm, 0);
	for_each_vma(iter, vma) {
		...
		vm_file = get_vm_file(vma);
```

这个策略叫"用复制对抗变化"：换内核就复制一份、改两行、改 `ver_control.h` 的宏。
它能用，代价有三条，都在代码里看得见：

1. **支持矩阵是点状的，不是连续的。** 原条件 `== 6,6,30 || >= 6,12,0`，所以
   **6.6.31 到 6.11.x 全都不匹配**。那些内核上 `get_proc_maps_list` 只有
   `:17` 的声明、没有定义，链接阶段直接缺失。现在没人编那些版本，所以没暴露。
   （此条已于 2026-12-06 修复：条件放宽成 `>= 6,6,30` + 文件尾 `#else #error`。）
2. **修 bug 会分歧。** 6.12 那份修了 `snprintf(entry->path, ..., "%s[vdso]",
   entry->path)` 的源目标重叠（`-Wrestrict`），注释写得很清楚。其它 19 份里同样的
   写法**没有修**——因为它们不在活跃分支上，没人看。
3. **代价随版本数线性膨胀。** 每适配一个新内核 +135 行，永久保留。

第二、三条是这份推演里最该被记住的东西：**死代码不会腐烂，但会持续收费**。

### 提前发生的原因（2026-12-06 实测，修正 G2 的判断）

G2 原本预测重构点在**活跃分支 6–8 个**，即 Y8。实际提前到 2026，触发条件不是
"每次改动要做 6 遍"，而是**一次 grep**：

本次任务的起因是核一个函数名，`grep get_proc_maps_list` 一次命中 20 处定义，
需要逐个判断哪个是活的。**认知成本先于维护成本到顶。**

这是个可外推的修正：**拷贝策略的破产点不是"改动次数 × 分支数"，是"第一次有人必须
靠读代码才能回答'哪份在跑'"。** 后者来得早得多——它只需要一次排查，不需要一年的
适配工作。G2 里"边际成本 > 抽象成本"的算法低估了这一点，因为它只计了写代码的成本，
没计读代码的成本。

落地方式也和推演的 G2 不同：推演说"收成 1 份 + 一张差异表"，实际做的是
**归档 + 保留单一实现**，没有做差异表。理由是差异表在只有一份活跃分支时没有读者——
19 份历史代码的差异，等真的要支持老内核时再 diff 更快。

### G2 · Y8 第一次断：拷贝成本超过抽象成本

断点不是内核变了，是**份数到顶**。

按每年适配 0.5–1 个新内核算，Y8 时活跃分支有 6–8 个（老的 19 个永久留着不动）。
这时一个改动要做 6 次：比如给 maps 加一个字段，得改 6 个 `get_proc_maps_list`；
漏改一个，只在老内核上错。

自迭代的转折点就在这里：agent 会算出"每次改动的边际成本 = 活跃分支数 × 单次改造成本"，
这个值超过"抽象一层的成本"时，重构才会发生。按每条改动 15 分钟、一层抽象 3 天算，
盈亏平衡点在 **8 份左右**——和上面算的吻合。

G2 形态（原推演）：20 份收成 1 份 + 一张差异表。

```c
/* 版本差异只剩三个开关，其余全部共用一份实现。 */
struct maps_quirks {
	bool vma_is_iter;      /* 6.1+ 用 VMA_ITERATOR，之前用 mm->mmap */
	bool has_anon_vma_name;/* anon_vma_name() 符号存在 */
	bool vdso_path_ok;     /* 能否读 vm_mm->context.vdso */
};

static const struct maps_quirks *maps_quirks_for(u32 version_code);
```

原推演：文件从 2,914 行降到 400 行左右，发生在 Y8，删掉 2,500 行。

**实际（2026-12-06）：降到 290 行，没有做差异表。** 差异表的前提是"同时维护多个
活跃分支"，而当前只有 6.6.30+ 一个。做了没有读者。归档文件本身就是差异表——真要
支持老内核时，`diff` 两份实现比读一张手写的 quirks 表更快、更准。

这一步顺带确认了一件原推演没算到的事：**通用分支是自包含的**。它调用的
`get_vm_file()` 在 `proc_maps_auto_offset.h:434`，`down_read_mmap_lock()` 在同文件
`:174`，`vma_is_initial_heap/stack` 是 6.1+ 内核 API。删掉 19 份拷贝后编译零错误、
产物 sha 不变，说明前面那些分支之间没有隐藏的相互依赖——它们真的只是并列的拷贝。

### G3 · Y22 第二次断：VMA 遍历语义变化

触发事件：per-VMA lock 铺开到 `for_each_vma` 也要考虑（现在持 mmap_lock 就不管，
之后变成"持锁状态决定用哪个迭代器 API"）。

编译能过，运行时 `WARN_ON` 或踩空。这一代要加的是**锁状态断言**：

```c
/* 遍历前必须能证明当前持锁状态，否则直接返回错误而不是猜。 */
if (mmap_read_locked(mm) != quirk_expects_locked)
	return -EINVAL;
```

注意这一步的方向：不是适配新语义，是**把"假设"变成"检查"**。100 年里每一代都在
做同一件事——把静默的假设改成显式的失败。

### G4 · Y45 终态

`proc_maps` 这个概念可能已经不存在——内核自己提供了等价的查询接口，驱动不再遍历
VMA，只解析内核给的结构。文件降到 150 行（只剩差异表 + 一个薄封装）。

一句话总结这条谱系：**2,914 行里 2,635 行是历史，135 行是现在，150 行是未来。**
中间那 2,635 行已于 2026-12-06 归档，唯一价值是"证明了这个策略的极限在 8 份"——
而实际到顶用了 19 份，说明它比推演的估计更耐拖，靠的是没人去读它。

---

## L2 偏移发现

### G1 · 2026（真实）

`proc_maps_auto_offset.h:95`，±80 字节逐字节扫，靠值相等认字段：

```c
for (g_mmap_lock_offset = -80; g_mmap_lock_offset <= 80; g_mmap_lock_offset += 1) {
	ssize_t accurate_offset = (ssize_t)((size_t)&mm->MM_STRUCT_MMAP_LOCK
	                                    - (size_t)mm + g_mmap_lock_offset);
	rp = (char*)((size_t)mm + (size_t)accurate_offset);
	val = *(int*)(rp);
	if (val == maps_cnt) {
		g_mmap_lock_offset += sizeof(val);
		g_mmap_lock_offset += sizeof(int);
		is_found_mmap_lock_offset = 1;
		break;
	}
}
```

`vm_file` 那一路稍好，有对齐校验（`:53`）：

```c
if (IS_ERR_OR_NULL((void *)(unsigned long)found)
    || (found & (ssize_t)(sizeof(void*) - 1)) != 0) {
	return false;
}
```

**这套机制的真实缺陷，注释里没写**：`maps_cnt` 是在扫描**之前**采样
（`:88` 的 `get_mytask_maps_cnt()`），扫描期间**没有持 mmap_lock**。目标进程多线程
增删 VMA，`map_count` 在采样和扫描之间就变了 —— 要么扫不到（值不等），要么
误命中（另一个 int 字段恰好等于旧值）。前者表现为"驱动加载失败重试"，后者表现为
"maps 输出错乱但驱动不报错"。这两种在真机上都出现过。

### G2 · Y4 换成结构签名

值匹配的本质问题是**判据与被测对象同源**（用 mm 的字段验证 mm 的字段）。换成
跨字段一致性校验：

```c
/* 候选必须同时满足三条，任何一条不成立就跳过。
 * 三条互相独立，误命中概率从 1/窗口 降到约 1/(窗口^2)。 */
static bool mm_struct_candidate_ok(struct mm_struct *mm, ssize_t off, int cnt)
{
	int map_count = *(int *)((char *)mm + off);
	unsigned long highest = *(unsigned long *)((char *)mm + off + 8);

	/* 1. count 与先前采样一致（原判据，保留） */
	if (map_count != cnt)
		return false;
	/* 2. 相邻字段是 highest_vm_end，单调且 >= 任一 vm_end */
	if (highest < mm->task_size / 2 || highest > mm->task_size)
		return false;
	/* 3. 前一个字段必须是自旋锁或 rwsem 的 owner 位（对齐且低 2 位为 0） */
	if (*(unsigned long *)((char *)mm + off - 8) & 0x3)
		return false;
	return true;
}
```

窗口从 ±80 缩到 ±24（有签名就不需要大范围扫），误命中率下降两个数量级。

### G3 · Y10 换成内核自报

不再猜。加载时读 `/sys/kernel/btf/vmlinux`，解析 BTF 拿
`struct mm_struct` 的成员偏移。

```c
/* BTF 是内核自带的类型信息，不是逆向出来的。有它就不该猜。 */
static ssize_t btf_member_off(const char *type, const char *member)
{
	/* 一次解析，缓存到 g_btf_cache；失败才回落到 G2 的签名扫描 */
	...
}
```

这是**质变**：从"事后验证猜得对不对"变成"直接读答案"。现在的 `ko_layout_assert.h`
16 项断言会从"构建期硬断言"退化成"运行时交叉校验"——因为 BTF 已经是权威，
断言只需防 BTF 被裁剪。

### G4 · Y20 BTF 也不可靠时

GKI 可以裁掉 BTF（`CONFIG_DEBUG_INFO_BTF=n`），或者只保留白名单类型的 BTF。
那时唯一的路是**探针模块自己 dump**：加载一个什么都不做的模块，让它 printk 出
`offsetof(struct mm_struct, map_count)`，读 dmesg 拿到值，卸载，再加载真正的驱动。

这听起来荒谬，但它是**唯一不依赖任何假设**的方法——编译器自己算的偏移，不可能错。
代价是每次换内核多一次加载卸载，约 200ms。

### G5 · Y40 终态

偏移发现这件事本身消失。原因不是找到了更好的办法，是**内核不再需要外部模块
知道它的内部布局**——所有需要的操作都有稳定的内核接口。现在这 738 行
（`proc_maps_auto_offset` 403 + `phy_mem_auto_offset` 152 + `proc_list_auto_offset`
117 + `proc_cmdline_auto_offset`）全部作废。

---

## L3 符号解析

### G1 · 2026（真实）

`rw_symbol_lookup.h`，三级策略，注释写得很清楚：

```c
L1  直接调用导出的 kallsyms_lookup_name()      —— 仅 < 5.7（之后不再导出）
L2  kprobe 注册同名探针拿 kp.addr
L3  先解析出 kallsyms_lookup_name 本身，再用它查任意符号
```

**逻辑缺口，注释自己承认了一半**：L3 的前提是"先用 L2 拿到
`kallsyms_lookup_name`"。如果它自己进了 `kprobe_blacklist`，L3 和 L2 一起死。
注释说"调用顺序上应先清黑名单再解析敏感符号"，但 `rw_sym_lookup()`（`:109`）
并没有做这件事——`disable_kprobe_blacklist()` 在 `cfi_bypass.h`，调用方得自己记得
先调它。这是个**顺序依赖的正确性**，没有护栏守。

### G2 · Y6 kprobe 收紧

触发事件：GKI 把 `CONFIG_KPROBES` 从默认 y 改成可选，或者对
`register_kprobe` 加白名单（只允许 `_kprobe_events` 里注册过的符号）。

`RW_HAVE_KPROBE_LOOKUP` 整个失效，L2/L3 全死。剩下 L1 只覆盖 <5.7。

G2 形态：改用 `CONFIG_BPF_KPROBE_OVERRIDE` 或 ftrace 的
`available_filter_functions` 列表——后者是只读的，不注册探针也能知道符号在不在，
但**不给地址**。要地址还是得回到 kprobe。

这一代最可能的实际结果是：**需要地址的那两个符号（`aarch64_insn_write`、
`flush_icache_range`）改用别的办法**。`aarch64_insn_write` 干的事是安全改内核指令，
替代方案是直接 `memcpy` 到 text + `flush_icache_range`——而后者可以用
`dc cvau` / `ic ivau` 指令内联，不需要符号：

```asm
	dc	cvau, %0
	dsb	ish
	ic	ivau, %0
	dsb	ish
	isb
```

**这一步很重要**：CFI 绕过最依赖的两个未导出符号，一个有内联替代，一个
（`aarch64_insn_write`）只是"更安全"，不是"必须"。所以 L3 死掉不会杀死 CFI 绕过，
只会让它变糙。

### G3 · Y15 终态：符号解析整体不需要

CFI 绕过这一整块（`cfi_bypass.h` 471 行）的寿命，取决于内核还用不用 CFI。
`CONFIG_CFI_CLANG` 在 arm64 上是 2020 年代的事，25 年后可能被硬件方案
（BTI/PAC 之后的下一代）取代，那时 patch `__cfi_check_fail` 这招就无意义了。

`rw_symbol_lookup.h` 142 行活到 Y15，然后和它的调用方一起死。

---

## L4 页表遍历

### G1 · 2026（真实）

`phy_mem.h`，链是 `pte_offset_kernel` → `pte_page` → `page_to_phys`：

```c
page_addr = page_to_phys(pte_page(*pte));
page_offset = virt_addr & ~PAGE_MASK;
paddr = page_addr | page_offset;
```

写权限那一路已经踩过一次语义变化（`linux_kernel_api.h:57`）：

```c
#if MY_LINUX_VERSION_CODE < KERNEL_VERSION(6,6,0)
static inline pte_t x_pte_mkwrite(pte_t pte) { return pte_mkwrite(pte); }
#else
static inline pte_t x_pte_mkwrite(pte_t pte) {
	struct vm_area_struct vma = {.vm_flags = VM_READ};
	return pte_mkwrite(pte, &vma);      /* 6.6 起多一个 vma 参数 */
}
#endif
```

### G2 · Y30

触发事件：页表级别从 4 级到 5 级已经发生过一次（arm64 支持 52 位 PA），下一次是
**页表格式本身变**（比如 PTE 加密位全面启用，或者引入两级 pte）。

`pte_offset_kernel` 系列函数的签名会变，但 `pte_page` → `page_to_phys` 这一段
**二十年没动过**，大概率还能再用二十年。

G2 形态：把"取 pte → 取 page → 取 phys"压成一条独立的、只依赖 `struct page` 的链：

```c
/* 只要有 struct page，phys 就是 page 号左移 PAGE_SHIFT。
 * 这一句 100 年不会变，值得单独抽出来被全仓依赖。 */
static inline phys_addr_t memko_page_to_phys(struct page *p)
{
	return (phys_addr_t)page_to_pfn(p) << PAGE_SHIFT;
}
```

### G3 · Y60 终态

**这是全仓唯一一段能原样活到 100 年的代码**。它依赖的是"物理内存有地址、
`struct page` 描述它"这两个事实，不是任何软件设计。

附带结论：`phy_mem_fast.h`（328 行）的 `kmap_local_page` 快路径会活很久，
`xlate_dev_mem_ptr` 慢路径会在某一年被彻底删掉——它本来就是为旧内核留的。

---

## L5 通信通道

### G1 · 2026（真实）

两条并存：proc 节点 read（引导）+ anon inode ioctl（主路径）。

`anon_channel.h` 头部记了 AFEI 的反汇编依据，也记了移植差异——**默认走
"自己进程 open 后 dup"，不是"驱动往目标进程塞 fd"**，因为后者要 `task_work_add`。

`ver_control.h:69` 有一行注释，是这份推演里最有价值的一手材料：

```c
/* ★2026-11-27 实测：该路径调用 kthread_use_mm/kthread_unuse_mm，这两个符号
 *   虽在 GKI 源码里 EXPORT_SYMBOL_GPL，但不在设备 KMI 导出表里 —— 模块加载
 *   直接 `Unknown symbol kthread_unuse_mm (err -2)`。 */
//#define CONFIG_ANON_RING
```

**"源码里导出 ≠ 设备上能链接"**。这一条是 100 年推演的核心约束，比任何反作弊
都硬：对手不是检测，是**白名单**。白名单每年缩一点，缩到某一年就没有你能用的
符号了。

### G2 · Y12

触发事件：`anon_inode_getfile` 被移出 KMI 白名单（现在在，但只因为它被太多
厂商模块用）。

退路：回到 proc 节点，但节点名从随机 hex 改成"看起来像厂商调试节点"的名字
（`/proc/mtk_ccci_dbg` 之类）。这是伪装降级，不是能力降级。

### G3 · Y25

触发事件：SELinux 开始审计 `anon_inode:*` 上的 ioctl（不是拒绝，是记 audit 日志）。
在有 audit 的环境里，"不触发 audit"比"不触发拒绝"难得多。

这一代开始，通道设计的目标从"隐蔽"变成"**看起来正常**"。区别是：隐蔽是
"找不到"，正常是"找到了也不值得记"。后者在长期对抗里更稳，因为它不依赖对手的
疏忽。

### G4 · Y50 终态

通道退化成**标准机制**：一个字符设备，或者一个 netlink 族，或者内核自己提供的
某个通用接口。`anon_channel.h` 314 行、`anon_ring.h` 340 行、`hide_procfs_dir.h`
215 行、`cfi_bypass.h` 471 行，合计 1,340 行全部作废——它们对抗的东西在 Y50 已经不存在了
（没有反作弊，只有内核自身的完整性策略，而那个是合规问题不是技术问题）。

---

## L6 搜索算法

### G1 · 2026（真实）

`search.c` 2,014 行：位图 + 快照 + 两套 undo 栈 + 过滤 + 指针扫描。

### G2 · Y15

算法不变，**数据结构换**。位图在 12GB 内存上意味着 12G/8 = 1.5GB 的位图——
现在靠"只对候选区域建位图"绕开，20 年后内存到 64GB，这个绕法失效。

换成 roaring bitmap 或分区位图，接口不变：

```c
struct memko_bitset {
	uint64_t nbits;
	uint32_t nchunks;
	struct chunk { uint32_t base; uint32_t nwords; uint64_t *words; } *chunks;
};
```

### G3 · Y40

搜索这个动作本身可能消失。**内存快照 + 全量 diff** 比"扫描"更通用：先 dump
整个可写区（64GB 设备上约 8–20 秒），之后所有搜索都在快照上做，不碰设备。
搜索从"设备侧动作"变成"PC 侧动作"，`search.c` 的一半搬到 server。

这是架构级变化：现在的"设备侧搜索 + 结果集 + 冻结"三件套，会拆成"设备侧 dump"
+ "PC 侧分析"。`g_eng` 单例、256 槽冻结、100ms 全量重写这些设计全部作废。

---

## 汇总：按行数的存亡账

| 谱系 | 现在行数 | Y30 存活 | Y100 存活 | 死因 |
|---|---:|---:|---:|---|
| L1 VMA 遍历 | 290（已收成 1 份） | ~290 | ~150 | 2026-12-06 已提前完成，无差异表 |
| L2 偏移发现 | 738 | ~300 | 0 | BTF 取代猜测 |
| L3 符号解析 | 613 | ~80 | 0 | kprobe 白名单 |
| L4 页表遍历 | 803 | 803 | ~700 | 只有这条基本不变 |
| L5 通道 | 1,340 | ~500 | ~150 | KMI 白名单 + 审计 |
| L6 搜索 | 2,014 | ~1,800 | ~400 | 架构移位到 PC 侧 |
| 其余（协议/会话/工具面） | ~22,300 | ~9,000 | ~3,000 | MCP 死、工具面收缩 |
| **合计** | **30,278** | **~12,900** | **~4,400** | |

按行算 Y100 存活 14.5%。但更诚实的口径是**现在的有效行只有 27,499**（90.8%）——
`proc_maps.h` 那 2,779 行死代码不算资产，算负债。按有效行算，100 年后留下 16%。

反过来看：**内核侧 12,262 行里活下来约 1,000 行（8%），但它是唯一活到 100 年的
那部分**。PC 侧 6,752 行在 Y40 之后基本归零，因为 MCP 这个协议形态不会存在。

## 三条从代码里读出来的、比推演更耐用的判断

1. **`proc_maps.h` 的 20 份拷贝，比任何架构决策都更能说明长期维护的本质。**
   它不是懒，是"每次都选最省事的做法"累积 20 次的结果。单次决策都对，20 次之后
   4.6% 的有效代码率。100 年尺度上，**没有一次大重构能替代每次的小克制**。
2. **`kthread_use_mm` 那条 err -2，比任何反作弊文档都重要。** 它说明真正的约束
   是导出白名单，不是检测能力。设计任何内核侧功能前先查 `device_symvers.txt`，
   查不到就当它不存在。
3. **`x_pte_mkwrite` 的 6.6 分支是个警报。** 它是"版本分支天花板"上的第一个裂缝：
   `#if >= 6.6.30` 之后没有分支了，下一个语义变化会静默走进错误的路径。现在
   6.12 走该分支是**碰巧对**（`proc_maps.h:2793` 的注释自己写的"多虑了"就是证据），
   不是设计对。这个债在第 3–5 年就会结算一次。
