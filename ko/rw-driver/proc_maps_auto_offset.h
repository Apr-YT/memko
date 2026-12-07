#ifndef PROC_MAPS_AUTO_OFFSET_H_
#define PROC_MAPS_AUTO_OFFSET_H_
#include <linux/err.h>
#include "api_proxy.h"
#include "ver_control.h"
#include "mmap_lock_probe.h"


#ifndef MM_STRUCT_MMAP_LOCK 
#if MY_LINUX_VERSION_CODE < KERNEL_VERSION(5,10,43)
#define MM_STRUCT_MMAP_LOCK mmap_sem
#endif
#if MY_LINUX_VERSION_CODE >= KERNEL_VERSION(5,10,43)
#define MM_STRUCT_MMAP_LOCK mmap_lock
#endif
#endif

static ssize_t g_mmap_lock_offset = 0;
static bool g_init_mmap_lock_offset_success = false;

static ssize_t g_map_count_offset = 0;
static bool g_init_map_count_offset_success = false;

static ssize_t g_vm_file_offset = 0;
static bool g_init_vm_file_offset_success = false;

/* 【R6 2026-11-27】把"找到了"折算成差值 g = found - compiled。
 *
 * 背景：原来两处（6.1.75+ 的 VMA_ITERATOR 分支与旧分支）都是在**扫描变量**
 * g_vm_file_offset 上直接累加（g += 2*8 + vm_pgoff_offset + 8）。扫描变量同时
 * 充当结果，命中一次就把 for 的递增/上界语义破坏掉；而 g_init_*_success 只在
 * 命中后置位，所以这种错位不会报错，只会静默缓存一个错偏移。
 *
 * 现在：先算出候选位置相对 vma 的绝对偏移 found，再用 found 减去编译期
 * &vma->vm_file 偏移得到 g —— 消费侧 get_vm_file() 要的正是这个修正量
 * （accurate_offset = &vma->vm_file - vma + g）。
 *
 * 校验（缺一不可）：
 *   IS_ERR_OR_NULL —— 挡 found == 0 与错误编码（找不到时不应被当成有效命中）；
 *   指针对齐       —— arm64 上结构体里的指针字段必然 8 字节对齐，非对齐的
 *                     候选一定是扫到了别的字段。
 * 校验失败返回 false，调用方继续扫下一个候选，不污染 g。
 */
static inline bool accept_vm_file_offset(struct vm_area_struct *vma,
                                         ssize_t accurate_offset,
                                         int vm_pgoff_offset,
                                         ssize_t *out_delta) {
	ssize_t compiled = (ssize_t)((size_t)&vma->vm_file - (size_t)vma);
	ssize_t found = accurate_offset
	                + (ssize_t)(sizeof(void*) * 2)
	                + (ssize_t)vm_pgoff_offset
	                + (ssize_t)sizeof(unsigned long);

	if (IS_ERR_OR_NULL((void *)(unsigned long)found)
	    || (found & (ssize_t)(sizeof(void*) - 1)) != 0) {
		printk_debug(KERN_INFO "init_vm_file_offset reject found:%zd\n", found);
		return false;
	}
	*out_delta = found - compiled;
	return true;
}

static int get_mytask_maps_cnt(void) {
	struct task_struct * mytask = x_get_current();
	struct mm_struct * mm = get_task_mm(mytask);
	struct vm_area_struct* vma;
	int cnt = 0;
	#if MY_LINUX_VERSION_CODE < KERNEL_VERSION(6,1,0)
	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		cnt++;
	}
	#else
	{
		VMA_ITERATOR(iter, mm, 0);
		for_each_vma(iter, vma) {
			cnt++;
		}
	}
	#endif
	mmput(mm);
	return cnt;
}


/* 【R7 2026-12-06】采样与判定不同步
 *
 * 原逻辑：get_mytask_maps_cnt() 采一次 maps_cnt，然后**不持锁**扫 ±80 字节，
 * 找「某个 int 字段 == maps_cnt」当作 map_count。目标进程多线程增删 VMA 时，
 * 采样与扫描之间这个值就变了，两种表现：
 *   扫不到（值不等） → 返回 -ESPIPE，表现为"驱动加载失败重试"；
 *   误命中（另一 int 字段恰好等于旧值） → maps 输出错乱，但驱动不报错。
 *
 * 为什么不能"扫描期间持 mmap_lock"：扫描的目标正是 mmap_lock 自己的偏移，
 * 拿不到锁就没法持锁扫，会死锁。
 *
 * 改法两步，都不追求原子性，只把误判窗口从"随时可能"压到"同一指令窗"：
 *   1. 双采样：连续两次结果相等才继续，否则重采，至多 8 次；
 *   2. 命中复验：重读该位置，仍等于快照才算命中。
 *
 * 注意返回 -EAGAIN 表示抖动过大（8 次采样都不稳定），与 -ESPIPE（扫完没找到）
 * 一样会让 MC_INIT_DEVICE_INFO 失败，区别只在日志能区分是"进程在变"还是
 * "结构对不上"。真正的重试在 agentd 侧（重新走一次 INIT）。
 */
static int stable_maps_cnt(void) {
	int prev = -1;
	int cur;
	int tries;

	for (tries = 0; tries < 8; tries++) {
		cur = get_mytask_maps_cnt();
		if (cur == prev)
			return cur;
		prev = cur;
	}
	return -1;
}

/* 扫描半径内 4 字节对齐步进的槽位数：-80..+80，步长 sizeof(int)。 */
#define GG_MLOCK_PROBE_SLOTS 41

static int init_mmap_lock_offset(void) {
	struct task_struct *mytask = x_get_current();
	struct mm_struct *mm = get_task_mm(mytask);
	int maps_cnt = stable_maps_cnt();
	ssize_t compiled_lock_off;
	ssize_t g;
	gg_mlock_slot_t slots[GG_MLOCK_PROBE_SLOTS];
	int slot_n = 0;
	ssize_t lock_off = 0;
	int pick;
	int rc = 0;

	if (maps_cnt < 0) {
		mmput(mm);
		printk_debug(KERN_INFO "maps count unstable, defer init\n");
		return -EAGAIN;
	}
	if (g_init_mmap_lock_offset_success) {
		mmput(mm);
		return 0;
	}

	compiled_lock_off = (ssize_t)((size_t)&mm->MM_STRUCT_MMAP_LOCK - (size_t)mm);
	printk_debug(KERN_EMERG "init_mmap_lock_offset maps_cnt:%d, compiled_lock_off:%zd\n",
		     maps_cnt, compiled_lock_off);

	/* 枚举候选 int 槽：按 4 字节对齐步进（int 字段天然 4 对齐），不再逐字节扫。
	 * 逐字节扫会落到 8 字节字段的高/低半字，造出大量伪候选；步进对齐后伪候选
	 * 数量直接压到 1/4，剩余判定交给 gg_mlock_pick() 的对齐与歧义护栏。 */
	for (g = -80; g <= 80; g += (ssize_t)sizeof(int)) {
		char *rp;
		int val;
		ssize_t accurate_offset = compiled_lock_off + g;

		if (accurate_offset < 0 ||
		    (size_t)accurate_offset + sizeof(int) > sizeof(struct mm_struct)) {
			continue;
		}
		rp = (char *)((size_t)mm + (size_t)accurate_offset);
		val = *(int *)rp;
		printk_debug(KERN_EMERG "init_mmap_lock_offset %zd:%zd:%p:%d\n",
			     g, accurate_offset, rp, val);

		if (val != maps_cnt)
			continue;

		/* 复验：扫描期间目标进程可能又增删了 VMA。
		 * volatile 是必要的——不加的话编译器可以把两次读合并成一次。 */
		if (*(volatile int *)rp != maps_cnt) {
			printk_debug(KERN_INFO "mmap_lock cand %zd moved, skip\n", g);
			continue;
		}
		slots[slot_n].off = accurate_offset;
		slots[slot_n].val = val;
		slot_n++;
	}

	pick = gg_mlock_pick(slots, slot_n, maps_cnt, &lock_off);
	switch (pick) {
	case GG_MLOCK_OK:
		g_mmap_lock_offset = lock_off - compiled_lock_off;
		g_init_mmap_lock_offset_success = true;
		printk_debug(KERN_INFO "found mmap_lock lock_off:%zd delta:%zd\n",
			     lock_off, g_mmap_lock_offset);
		break;
	/* 歧义：多个对齐候选，结构对不上，不能猜一个往下走。 */
	case GG_MLOCK_AMBIGUOUS:
		rc = -EEXIST;
		printk_debug(KERN_INFO "mmap_lock offset ambiguous: multiple aligned candidates\n");
		break;
	/* 候选锁位非 8 对齐：一定是扫到了别的字段，禁止交给 rwsem 操作。 */
	case GG_MLOCK_MISALIGNED:
		rc = -EINVAL;
		printk_debug(KERN_INFO "mmap_lock candidate misaligned, reject\n");
		break;
	case GG_MLOCK_NONE:
	default:
		rc = -ESPIPE;
		printk_debug(KERN_INFO "find mmap_lock offset failed: no candidate\n");
		break;
	}

	/* 只有接受成功才置 success；失败路径保持 false，消费侧会拿到明确错误。 */
	if (pick != GG_MLOCK_OK)
		g_init_mmap_lock_offset_success = false;

	mmput(mm);
	return rc;
}

/* 加 / 解锁前的统一护栏：未初始化、越界、非 8 对齐三种情况都直接返回错误，
 * 绝不把候选地址传给 down_read / up_read。返回 0 表示锁位可用。 */
static inline int mmap_lock_probe_guard(struct mm_struct *mm, ssize_t *out_offset) {
	ssize_t accurate_offset;

	if (!g_init_mmap_lock_offset_success) {
		return -ENOENT;
	}
	accurate_offset = (ssize_t)((size_t)&mm->MM_STRUCT_MMAP_LOCK - (size_t)mm +
				    g_mmap_lock_offset);
	if (accurate_offset < 0 ||
	    (size_t)accurate_offset + sizeof(struct rw_semaphore) > sizeof(struct mm_struct)) {
		return -ERANGE;
	}
	if ((accurate_offset & (ssize_t)(GG_MLOCK_ALIGN - 1)) != 0) {
		printk_debug(KERN_INFO "mmap_lock offset %zd misaligned, refuse rwsem op\n",
			     accurate_offset);
		return -EINVAL;
	}
	*out_offset = accurate_offset;
	return 0;
}

static inline int down_read_mmap_lock(struct mm_struct *mm) {
	ssize_t accurate_offset;
	struct rw_semaphore *sem;
	int rc = mmap_lock_probe_guard(mm, &accurate_offset);

	if (rc != 0) {
		return rc;
	}
	printk_debug(KERN_INFO "down_read_mmap_lock accurate_offset:%zd\n", accurate_offset);
	sem = (struct rw_semaphore *)((size_t)mm + (size_t)accurate_offset);
	down_read(sem);
	return 0;
}

static inline int up_read_mmap_lock(struct mm_struct *mm) {
	ssize_t accurate_offset;
	struct rw_semaphore *sem;
	int rc = mmap_lock_probe_guard(mm, &accurate_offset);

	if (rc != 0) {
		return rc;
	}
	printk_debug(KERN_INFO "up_read_mmap_lock accurate_offset:%zd\n", accurate_offset);
	sem = (struct rw_semaphore *)((size_t)mm + (size_t)accurate_offset);
	up_read(sem);
	return 0;
}

static int init_map_count_offset(void) {
	int is_found_map_count_offset = 0;
	struct task_struct * mytask = x_get_current();
	struct mm_struct * mm = get_task_mm(mytask);
	int maps_cnt = get_mytask_maps_cnt();
	if(g_init_map_count_offset_success) {
		mmput(mm);
		return 0;
	}
	printk_debug(KERN_EMERG "init_map_count_offset maps_cnt:%d, mm->map_count:%p:%d\n", maps_cnt, &mm->map_count, (int)mm->map_count);
	
	g_init_map_count_offset_success = true;
	for (g_map_count_offset = -40; g_map_count_offset <= 40; g_map_count_offset += 1) {
		char *rp;
		int val;
		ssize_t accurate_offset = (ssize_t)((size_t)&mm->map_count - (size_t)mm + g_map_count_offset);
		if (accurate_offset >= sizeof(struct mm_struct) - sizeof(ssize_t)) {
			mmput(mm);
			return -EFAULT;
		}
		rp = (char*)((size_t)mm + (size_t)accurate_offset);
		val = *(int*)(rp);
		printk_debug(KERN_EMERG "init_map_count_offset %zd:%zd:%p:%d\n", g_map_count_offset, accurate_offset, rp, val);

		if (val == maps_cnt) {
			printk_debug(KERN_EMERG "val == maps_cnt %zd:%zd:%p:%d\n", g_map_count_offset, accurate_offset, rp, val);
			is_found_map_count_offset = 1;
			break;
		}
	}


	if (!is_found_map_count_offset) {
		g_init_map_count_offset_success = false;
		printk_debug(KERN_INFO "find map_count offset failed\n");
		mmput(mm);
		return -ESPIPE;
	}

	mmput(mm);
	printk_debug(KERN_INFO "g_map_count_offset:%zu\n", g_map_count_offset);
	return 0;
}

#if MY_LINUX_VERSION_CODE >= KERNEL_VERSION(6,1,75)
static int __maybe_unused init_vm_file_offset(void) {
	int is_found_vm_file_offset = 0;
	struct vm_area_struct *vma;
	struct task_struct * mytask = x_get_current();
	struct mm_struct *mm = get_task_mm(mytask);
	if(g_init_vm_file_offset_success) {
		mmput(mm);
		return 0;
	}
	if (down_read_mmap_lock(mm) != 0) {
		mmput(mm);
		return -EFAULT;
	}

	g_init_vm_file_offset_success = false;
	{
		VMA_ITERATOR(iter, mm, 0);
		for_each_vma(iter, vma) {
			if (is_found_vm_file_offset == 1) {
				break;
			}
			for (g_vm_file_offset = -80; g_vm_file_offset <= 80; g_vm_file_offset += 1) {
				char *rp;
				size_t addr_val1;
				size_t addr_val2;
				unsigned long vm_pgoff;
				ssize_t accurate_offset = (ssize_t)((size_t)&vma->vm_file - (size_t)vma + g_vm_file_offset);
				//这里故意屏蔽，因为vm_file已经接近vm_area_struct结构体尾部了
				/*if (accurate_offset >= sizeof(struct vm_area_struct) - sizeof(struct file *))
				{
					mmput(mm);
					return -EFAULT;
				}*/
				rp = (char*)((size_t)vma + (size_t)accurate_offset);
				addr_val1 = *(size_t*)(rp);
				rp += (size_t)sizeof(void*);
				addr_val2 = *(size_t*)(rp);
				printk_debug(KERN_EMERG "init_vm_file_offset %zd:%zd:%p:%zu\n", g_vm_file_offset, accurate_offset, rp, addr_val1);
				if (addr_val1 > 0 && addr_val2 > 0 && addr_val1 == addr_val2) //struct list_head anon_vma_chain;里面两个值一样
				{
					int vm_pgoff_offset = 0;
					int found_vm_pgoff = 0;

					printk_debug(KERN_EMERG "init_vm_file_offset addr_val1 == addr_val2 %zd:%zd:%p:%zu\n", g_vm_file_offset, accurate_offset, rp, addr_val1);
					rp += (size_t)sizeof(void*);
					for (; vm_pgoff_offset < 8 * 5; vm_pgoff_offset += 4) {
						vm_pgoff = *(unsigned long*)(rp);
						if (vm_pgoff > 0 && vm_pgoff < 1000/*这个值是vm_pgoff我见过的最大值吧，如果最大值比1000还有大再改大*/) {
							found_vm_pgoff = 1;
							break;
						}
						rp += 4;
					}
					if (found_vm_pgoff) {
						rp += (size_t)sizeof(unsigned long);
						rp += (size_t)sizeof(struct file *);

						addr_val1 = *(size_t*)(rp);
						rp += (size_t)sizeof(void*);
						addr_val2 = *(size_t*)(rp);

						if (addr_val1 == 0 && addr_val2 == 0) {
							ssize_t delta;
							if (accept_vm_file_offset(vma, accurate_offset, vm_pgoff_offset, &delta)) {
								g_vm_file_offset = delta;
								printk_debug(KERN_EMERG "init_vm_file_offset ok, addr_val1 == addr_val2 == 0 %zd:%d\n", g_vm_file_offset, vm_pgoff_offset);
								is_found_vm_file_offset = 1;
								break;
							}
						}

					}


				}
			}
		}
	}

	up_read_mmap_lock(mm);
	mmput(mm);

	if (!is_found_vm_file_offset) {
		printk_debug(KERN_INFO "find vm_file offset failed\n");
		return -ESPIPE;
	}
	g_init_vm_file_offset_success = true;

	return 0;
}
#else

static int __maybe_unused init_vm_file_offset(void) {
	int is_found_vm_file_offset = 0;
	struct vm_area_struct *vma;
	struct task_struct * mytask = x_get_current();
	struct mm_struct *mm = get_task_mm(mytask);
	if(g_init_vm_file_offset_success) {
		mmput(mm);
		return 0;
	}
	if (down_read_mmap_lock(mm) != 0) {
		mmput(mm);
		return -EFAULT;
	}

	g_init_vm_file_offset_success = false;
	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		if (is_found_vm_file_offset == 1) {
			//已经找到了
			break;
		}
		for (g_vm_file_offset = -80; g_vm_file_offset <= 80; g_vm_file_offset += 1) {
			char *rp;
			size_t addr_val1;
			size_t addr_val2;
			unsigned long vm_pgoff;
			ssize_t accurate_offset = (ssize_t)((size_t)&vma->vm_file - (size_t)vma + g_vm_file_offset);
			//这里故意屏蔽，因为vm_file已经接近vm_area_struct结构体尾部了
			/*if (accurate_offset >= sizeof(struct vm_area_struct) - sizeof(struct file *))
			{
				mmput(mm);
				return -EFAULT;
			}*/
			rp = (char*)((size_t)vma + (size_t)accurate_offset);
			addr_val1 = *(size_t*)(rp);
			rp += (size_t)sizeof(void*);
			addr_val2 = *(size_t*)(rp);
			printk_debug(KERN_EMERG "init_vm_file_offset %zd:%zd:%p:%zu\n", g_vm_file_offset, accurate_offset, rp, addr_val1);
			if (addr_val1 > 0 && addr_val2 > 0 && addr_val1 == addr_val2) //struct list_head anon_vma_chain;里面两个值一样
			{
				int vm_pgoff_offset = 0;
				int found_vm_pgoff = 0;

				printk_debug(KERN_EMERG "init_vm_file_offset addr_val1 == addr_val2 %zd:%zd:%p:%zu\n", g_vm_file_offset, accurate_offset, rp, addr_val1);
				rp += (size_t)sizeof(void*);
				for (; vm_pgoff_offset < 8 * 5; vm_pgoff_offset += 4) {
					vm_pgoff = *(unsigned long*)(rp);
					if (vm_pgoff > 0 && vm_pgoff < 1000/*这个值是vm_pgoff我见过的最大值吧，如果最大值比1000还有大再改大*/) {
						found_vm_pgoff = 1;
						break;
					}
					rp += 4;
				}
				if (found_vm_pgoff) {
					rp += (size_t)sizeof(unsigned long);
					rp += (size_t)sizeof(struct file *);

					addr_val1 = *(size_t*)(rp);
					rp += (size_t)sizeof(void*);
					addr_val2 = *(size_t*)(rp);

					if (addr_val1 == 0 && addr_val2 == 0) {
						ssize_t delta;
						if (accept_vm_file_offset(vma, accurate_offset, vm_pgoff_offset, &delta)) {
							g_vm_file_offset = delta;
							printk_debug(KERN_EMERG "init_vm_file_offset ok, addr_val1 == addr_val2 == 0 %zd:%d\n", g_vm_file_offset, vm_pgoff_offset);
							is_found_vm_file_offset = 1;
							break;
						}
					}

				}


			}
		}
	}

	up_read_mmap_lock(mm);
	mmput(mm);

	if (!is_found_vm_file_offset) {	
		printk_debug(KERN_INFO "find vm_file offset failed\n");
		return -ESPIPE;
	}
	g_init_vm_file_offset_success = true;
	return 0;
}
#endif

static inline struct file * get_vm_file(struct vm_area_struct *vma) {
	/* ── 6.12 定型：直接取编译期字段，不再做运行时偏移探测 ──────────────────
	 * 原实现用 g_vm_file_offset（-80..+80 逐字节试探 + 双值比对）反推 vm_file
	 * 位置，目的是适配"拿不到目标内核头文件"的场景。这里是**同源构建**
	 * （构建树 .config 与设备一致，ko_layout_assert.h 已用 _Static_assert 把
	 * vm_file=88 / vm_pgoff=80 / vm_mm=16 / sizeof=256 与设备 BTF 钉死），
	 * 探测纯属多余，而且会出事：探查过程中只要有一次误判（读到两个偶然相等
	 * 的 size_t），g_vm_file_offset 就被写成错误修正量，之后 get_vm_file()
	 * 返回野指针，d_path(&vm_file->f_path) 直接 oops —— 2026-12-03 实测三次
	 * 整机重启（pstore 无残留，pureason=0x20011，watchdog 兜底重启）。
	 *
	 * 编译期偏移已被断言证明与设备一致，直接用是最安全的读法。
	 * ────────────────────────────────────────────────────────────────────────*/
	return vma->vm_file;
}
#endif /* PROC_MAPS_AUTO_OFFSET_H_ */