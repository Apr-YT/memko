#include "rw_driver.h"
#include "memko_touch.h"
#include <linux/spinlock.h> /* 句柄表的自旋锁；sched.h 多半间接带入，显式写出来不靠运气 */

/* MEMKO-TOUCH 全局状态（init 里初始化，exit 里销毁）。 */
static struct memko_touch_state g_memko_touch;

/* ── 伪装：.bss 体积 ──────────────────────────────────────────────────────
 * 本模块真实 .bss 只有几 KB，未隐藏时 lsmod 的 Size 落个位数 KB，与厂商
 * 常驻驱动（音频 DSP / 触屏这类 100–500KB）差一个数量级，"过小"本身就是
 * 特征。padding 把 Size 拉进厂商区间：.bss 是 NOBITS 段，不占 .ko 文件空间，
 * 只占加载后的内存。模块默认 hide_by_default，这层是模块被翻出来时的兜底。 */
static char memko_bss_pad[256 * 1024] __attribute__((used));

#define MY_TASK_COMM_LEN 16

#pragma pack(push,1)
struct ioctl_request {
    char     cmd;        /* 1 字节命令 */
    uint64_t param1;     /* 参数1 */
    uint64_t param2;     /* 参数2 */
    uint64_t param3;     /* 参数3 */
    uint64_t buf_size;    /* 紧随其后的动态数据长度 */
};
struct init_device_info {
	int pid;
	int tgid;
	char my_name[MY_TASK_COMM_LEN + 1];
	char my_auxv[1024];
	int my_auxv_size;
};
struct arg_info {
	uint64_t arg_start;
	uint64_t arg_end;
};
#pragma pack(pop)

/* 句柄表外壳（OnCmdXxx）查表取引用后转调这些实现；实现只接收已校验的 pid 指针。 */
static ssize_t read_process_memory(struct pid *proc_pid_struct, struct ioctl_request *hdr, char __user* buf);
static ssize_t write_process_memory(struct pid *proc_pid_struct, struct ioctl_request *hdr, char __user* buf);

static ssize_t OnCmdInitDeviceInfo(struct ioctl_request *hdr, char __user* buf) {
	long err = 0;
	struct init_device_info* pinit_device_info;
	/* 【审计 L-1 2026-12-06】my_name 在结构体里是 [17]，用户态填满 17 字节
	 * 不补 NUL 时 printk("%s") 会一直读到下一个 NUL —— 内核内存进 dmesg。
	 * 拷到本地多留一字节并强制收尾。仅 CONFIG_DEBUG_PRINTK 构建会打印，
	 * 但越界本身与构建开关无关。 */
	char my_name[MY_TASK_COMM_LEN + 2];

	/* 【控制环防护·不可删】控制环（anon_ring.h）由 kthread 处理请求。
	 * 本函数下面要跑的 init_*_offset() 全都用 x_get_current() 做基准推结构体
	 * 偏移；kthread 的 current->mm 为 NULL，探测会算出错误偏移并静默缓存下来
	 * —— 之后所有读写都按错位解释内存，症状是"偶发读到垃圾"，极难回溯。
	 * 该命令只能在真实进程上下文执行（proc 通道 / 匿名 fd 的 ioctl）。 */
	if (current->flags & PF_KTHREAD) {
		return -EPERM;
	}

	pinit_device_info = (struct init_device_info*)x_kmalloc(sizeof(struct init_device_info), GFP_KERNEL);
	if (!pinit_device_info) {
		return -ENOMEM;
	}
	printk_debug(KERN_INFO "MC_INIT_DEVICE_INFO\n");
	memset(pinit_device_info, 0, sizeof(struct init_device_info));
	if (x_copy_from_user((void*)pinit_device_info, (void*)buf, sizeof(struct init_device_info)) == 0) {
		memcpy(my_name, pinit_device_info->my_name, MY_TASK_COMM_LEN + 1);
		my_name[MY_TASK_COMM_LEN + 1] = '\0';
		printk_debug(KERN_INFO "my_name:%s\n", my_name);
		printk_debug(KERN_INFO "pid:%d, tgid:%d\n", pinit_device_info->pid, pinit_device_info->tgid);
		printk_debug(KERN_INFO "my_auxv_size:%d\n", pinit_device_info->my_auxv_size);
		
		do {
			err = init_mmap_lock_offset();
			if(err) { break; }
			err = init_map_count_offset();
			if(err) { break; }
			err = init_proc_cmdline_offset(&pinit_device_info->my_auxv[0], pinit_device_info->my_auxv_size);
			if(err) { break; }
			/* 【R3 2026-11-27】原先这里跑 init_proc_root_offset(my_name)，
			 * 为 MC_SET_PROCESS_ROOT(10) 探测 real_cred 偏移。该命令已整段下线
			 * （见 DispatchCommand 的 MC_SET_PROCESS_ROOT 分支），探测一并删除：
			 * 它按 "comm 扫描 + real_cred==cred 相消" 猜偏移，猜错就静默改错
			 * 目标进程的 cred 字段。 */
			err = init_task_next_offset();
			if(err) { break; }
			err = init_task_pid_offset(pinit_device_info->pid, pinit_device_info->tgid);
		} while(0);
	} else {
		err = -EINVAL;
	}
	kfree(pinit_device_info);
	return err;
}

/* ── 进程句柄表（审计 H-3 2026-12-06）─────────────────────────────────────
 * 原实现 OPEN 把 struct pid * 的内核地址原样交给用户态，其余命令再把它
 * 强转回指针解引用：一是内核堆地址泄漏，二是调用方传错一个整数就是野指针
 * put_pid / 任意地址访问，整机重启而不是 -EINVAL。
 * 现在用户态只拿到 1..GG_PID_TAB_SLOTS 的小整数 id：
 *   - 表持有 OPEN 时 find_get_pid 得到的引用；
 *   - 每条消费命令用 pid_tab_get() 再取一份自己的引用，命令结束 put_pid。
 *     这样并发 CLOSE 放掉表里的引用时，正在执行的命令仍持有有效引用，
 *     不会退化成 use-after-free；
 *   - CLOSE 只认表内 id，重复关闭返回 -EINVAL；
 *   - 表满返回 -EMFILE，agentd 侧按句柄泄漏报错，不会无限开。
 * id 0 保留为"无句柄"，与 agentd 的 `if (!handle)` 判空口径一致。
 * agentd 对 handle 本来就是原样存取、不解析内容，所以这次改动对它透明。 */
#define GG_PID_TAB_SLOTS 64
static struct pid *g_pid_tab[GG_PID_TAB_SLOTS];
static spinlock_t g_pid_tab_lock;

static long pid_tab_install(struct pid *p)
{
	unsigned long flags;
	long id = -EMFILE;
	int i;

	spin_lock_irqsave(&g_pid_tab_lock, flags);
	for (i = 0; i < GG_PID_TAB_SLOTS; i++) {
		if (!g_pid_tab[i]) {
			g_pid_tab[i] = p; /* 接管调用方的引用，失败时由调用方释放 */
			id = i + 1;
			break;
		}
	}
	spin_unlock_irqrestore(&g_pid_tab_lock, flags);
	return id;
}

static struct pid *pid_tab_get(uint64_t id)
{
	unsigned long flags;
	struct pid *p = NULL;

	if (id == 0 || id > GG_PID_TAB_SLOTS)
		return NULL;
	spin_lock_irqsave(&g_pid_tab_lock, flags);
	p = g_pid_tab[id - 1];
	if (p)
		get_pid(p);
	spin_unlock_irqrestore(&g_pid_tab_lock, flags);
	return p;
}

static long pid_tab_remove(uint64_t id)
{
	unsigned long flags;
	struct pid *p = NULL;

	if (id == 0 || id > GG_PID_TAB_SLOTS)
		return -EINVAL;
	spin_lock_irqsave(&g_pid_tab_lock, flags);
	p = g_pid_tab[id - 1];
	g_pid_tab[id - 1] = NULL;
	spin_unlock_irqrestore(&g_pid_tab_lock, flags);
	if (!p)
		return -EINVAL;
	put_pid(p);
	return 0;
}

/* 模块退出时放掉所有残留引用。此时不会再有命令进来，不需要加锁。 */
static void pid_tab_flush(void)
{
	int i;

	for (i = 0; i < GG_PID_TAB_SLOTS; i++) {
		if (g_pid_tab[i]) {
			put_pid(g_pid_tab[i]);
			g_pid_tab[i] = NULL;
		}
	}
}

static ssize_t OnCmdOpenProcess(struct ioctl_request *hdr, char __user* buf) {
	uint64_t pid = hdr->param1, handle = 0;
	struct pid * proc_pid_struct = NULL;
	long id;
	printk_debug(KERN_INFO "MC_OPEN_PROCESS\n");

	printk_debug(KERN_INFO "pid:%llu,size:%ld\n", pid, sizeof(pid));

	proc_pid_struct = get_proc_pid_struct(pid);
	if (!proc_pid_struct) {
		return -EINVAL;
	}
	id = pid_tab_install(proc_pid_struct);
	if (id < 0) {
		release_proc_pid_struct(proc_pid_struct);
		return id;
	}
	handle = (uint64_t)id;

	printk_debug(KERN_INFO "handle:%llu,size:%ld\n", handle, sizeof(handle));
	if (!!x_copy_to_user((void*)buf, (void*)&handle, sizeof(handle))) {
		/* 用户态拿不到 id，这条表项永远没人来关：立即回收 */
		pid_tab_remove(handle);
		return -EINVAL;
	}
	return 0;
}

static ssize_t OnCmdCloseProcess(struct ioctl_request *hdr, char __user* buf) {
	printk_debug(KERN_INFO "MC_CLOSE_PROCESS\n");
	return pid_tab_remove(hdr->param1);
}

static ssize_t OnCmdReadProcessMemory(struct ioctl_request *hdr, char __user* buf) {
	struct pid * proc_pid_struct = pid_tab_get(hdr->param1);
	ssize_t ret;

	if (!proc_pid_struct) {
		return -EINVAL;
	}
	ret = read_process_memory(proc_pid_struct, hdr, buf);
	put_pid(proc_pid_struct);
	return ret;
}

static ssize_t read_process_memory(struct pid * proc_pid_struct, struct ioctl_request *hdr, char __user* buf) {
	size_t proc_virt_addr = (size_t)hdr->param2;
	bool is_force_read = hdr->param3 == 1 ? true : false;
	size_t size = (size_t)hdr->buf_size;
	size_t read_size = 0;   /* 枚举游标：已规划进段、尚未结算的请求偏移 */
	size_t delivered = 0;  /* 已确认写入用户缓冲、从偏移 0 起连续有效的前缀 */
	struct task_struct *lock_task;
	struct mm_struct *lock_mm;
	int lock_held = 0;
#ifdef CONFIG_ENABLE_FAST_PHYMEM
	gg_read_run_t read_run;
	gg_read_run_init(&read_run, buf);
#endif

	printk_debug(KERN_INFO "MC_READ_PROCESS_MEMORY\n");

	printk_debug(KERN_INFO "READ proc_pid_struct*:0x%p,size:%ld\n", (void*)proc_pid_struct, sizeof(proc_pid_struct));

	printk_debug(KERN_INFO "READ proc_virt_addr:0x%zx,size:%ld\n", proc_virt_addr, sizeof(proc_virt_addr));

	if (is_force_read == false && !check_proc_map_can_read(proc_pid_struct, proc_virt_addr, size)) {
		return -EFAULT;
	}

	/* 【根因修复 2026-10-22】整个页表遍历持目标进程的 mmap 读锁。
	 * check_proc_map_can_read() 里确实加了锁，但它只保护「查 VMA」那一小段，
	 * 真正的 pte_offset / page_to_phys 遍历、以及 force 路径的 set_pte 都在锁外。
	 * 全量搜索时目标进程 concurrent munmap() 会释放页表页，我们在锁外继续
	 * 解引用 pte 就是 use-after-free。
	 * 锁粒度是单次 read()（agentd 侧按 ≤256KB 切块），不会长时间卡住目标进程。
	 * down_read_mmap_lock() 依赖 mm_struct 偏移自探测：探测失败 / 候选非法时返回
	 * 非 0，本路径直接 -EAGAIN 报错给上层重试，不退化成无锁遍历。 */
	lock_task = pid_task(proc_pid_struct, PIDTYPE_PID);
	lock_mm = lock_task ? get_task_mm(lock_task) : NULL;
	if (lock_mm) {
		/* 探测失败 / 候选非法时不许退化成无锁遍历页表：并发 munmap 释放页表页
		 * 就是 use-after-free。显式报错给上层重试，不抱着错锁硬走。 */
		if (down_read_mmap_lock(lock_mm) != 0) {
			mmput(lock_mm);
			return -EAGAIN;
		}
		lock_held = 1;
	}

	while (read_size < size) {
		size_t phy_addr = 0;
		size_t pfn_sz = 0;
		pte_t *pte;

		bool old_pte_can_read;
		/* 【P2 2026-12-06】同写路径：外层 mm 引用 + 读锁复用，省掉每页
		 * pid_task/get_task_mm/mmput 这一轮。lock_mm 为空时退回原入口。 */
		phy_addr = lock_mm ? get_proc_phy_addr_mm(lock_mm, proc_virt_addr + read_size, &pte)
		                   : get_proc_phy_addr(proc_pid_struct, proc_virt_addr + read_size, &pte);
		printk_debug(KERN_INFO "calc phy_addr:0x%zx\n", phy_addr);

		if (phy_addr == 0) {
			break;
		}

		/* 【P3 2026-12-06】PMD 大页没有 PTE：*out_pte 留 NULL 是「这是大页」的
		 * 标记，不是「这页不可读」。原来直接 is_pte_can_read(NULL)=0 就 break，
		 * 结果 THP 化的匿名段整段读不到 —— mlock 靶子实测 10MB 档 hits=0、
		 * read_failed=10,485,760，64MB 档少掉 4 MB。phy_addr != 0 且 pte == NULL
		 * 只可能是大页：真没映射时上面 phy_addr == 0 已经 break 了。 */
		old_pte_can_read = pte ? is_pte_can_read(pte) : 1;
		/* 本页是否被 force 改过可读：只有置过 true 的页才需要在离开前复原。
		 * 否则下面提前跳出的分支会把 PTE 停在被改状态，无人复原。 */
		bool pte_flipped = false;
		if (is_force_read) {
			if (!old_pte_can_read) {
				if (!change_pte_read_status(pte, true)) { break; }
				pte_flipped = true;
			}
		} else if (!old_pte_can_read) {
			break;
		}

		pfn_sz = size_inside_page(phy_addr, ((size - read_size) > PAGE_SIZE) ? PAGE_SIZE : (size - read_size));
		printk_debug(KERN_INFO "pfn_sz:%zu\n", pfn_sz);

		/* 本页读取是否成功；失败也要先复原 PTE 再跳出，不在中途留改动。 */
		int read_ok = 1;
#ifdef CONFIG_ENABLE_FAST_PHYMEM
		{
			int ar = gg_read_run_append(&read_run, phy_addr, pfn_sz, read_size,
			                            pte == NULL);
			if (ar == 0) {
				/* 源侧空洞：已攒前缀先 flush 交付；本页及之后既不再写也不计入。 */
				gg_read_run_flush(&read_run);
				read_ok = 0;
			} else if (ar < 0) {
				/* 目的侧短拷：前缀已由 flush 记账，闭合后停止枚举。 */
				read_ok = 0;
			}
		}
#else
		{
			char *lpOutBuf = (char *)(buf + read_size);
			size_t n = read_ram_physical_addr(false, phy_addr, lpOutBuf, pfn_sz);
			delivered += n;
			if (n < pfn_sz)
				read_ok = 0;
		}
#endif

		if (pte_flipped)
			change_pte_read_status(pte, false);

		if (!read_ok)
			break;
		read_size += pfn_sz;
	}
#ifdef CONFIG_ENABLE_FAST_PHYMEM
	/* 枚举结束：把最后一段一次性投出去；交付量由状态机记账。 */
	gg_read_run_flush(&read_run);
	delivered = gg_read_run_delivered(&read_run);
#endif
	if (lock_held) {
		up_read_mmap_lock(lock_mm);
	}
	if (lock_mm) {
		mmput(lock_mm);
	}
	return (ssize_t)delivered;
}

static ssize_t OnCmdWriteProcessMemory(struct ioctl_request *hdr, char __user* buf) {
	struct pid * proc_pid_struct = pid_tab_get(hdr->param1);
	ssize_t ret;

	if (!proc_pid_struct) {
		return -EINVAL;
	}
	ret = write_process_memory(proc_pid_struct, hdr, buf);
	put_pid(proc_pid_struct);
	return ret;
}

static ssize_t write_process_memory(struct pid * proc_pid_struct, struct ioctl_request *hdr, char __user* buf) {
	size_t proc_virt_addr = (size_t)hdr->param2;
	bool is_force_write = hdr->param3 == 1 ? true : false;
	size_t size = (size_t)hdr->buf_size;
	size_t write_size = 0;
	struct task_struct *lock_task;
	struct mm_struct *lock_mm;
	int lock_held = 0;
	printk_debug(KERN_INFO "MC_WRITE_PROCESS_MEMORY\n");
	printk_debug(KERN_INFO "WRITE proc_pid_struct*:0x%p,size:%ld\n", (void*)proc_pid_struct, sizeof(proc_pid_struct));
	printk_debug(KERN_INFO "WRITE proc_virt_addr:0x%zx,size:%ld\n", proc_virt_addr, sizeof(proc_virt_addr));

	if (is_force_write == false && !check_proc_map_can_write(proc_pid_struct, proc_virt_addr, size)) {
		return -EFAULT;
	}

	/* 与读路径同一理由：遍历页表 + force 改 PTE 必须在 mmap 读锁内，
	 * 否则目标进程 munmap 会释放页表页（写页表 = 更危险的 UAF 形态）。 */
	lock_task = pid_task(proc_pid_struct, PIDTYPE_PID);
	lock_mm = lock_task ? get_task_mm(lock_task) : NULL;
	if (lock_mm) {
		/* 同读路径：锁不可用时显式报错，不做无锁页表遍历（写页表 UAF 更危险）。 */
		if (down_read_mmap_lock(lock_mm) != 0) {
			mmput(lock_mm);
			return -EAGAIN;
		}
		lock_held = 1;
	}

	while (write_size < size) {
		size_t phy_addr = 0;
		size_t pfn_sz = 0;
		char * input_buf = NULL;

		pte_t *pte;
		bool old_pte_can_write;
		/* 【P2 2026-12-06】外层已经持有 mm 引用与 mmap 读锁，循环里直接用它，
		 * 不再每页 pid_task + get_task_mm + mmput。lock_mm 为空（自探测失败/
		 * 取不到 mm）时退回原入口，行为与改造前一致。 */
		phy_addr = lock_mm ? get_proc_phy_addr_mm(lock_mm, proc_virt_addr + write_size, &pte)
		                   : get_proc_phy_addr(proc_pid_struct, proc_virt_addr + write_size, &pte);
		printk_debug(KERN_INFO "phy_addr:0x%zx\n", phy_addr);
		if (phy_addr == 0) {
			break;
		}

		/* 大页没有 PTE，按「可写」放行（同读路径 P3 注释）：物理写不经过 PTE
		 * 权限位，force 想改权限也无处可改，写下去仍然落到同一块物理内存。 */
		old_pte_can_write = pte ? is_pte_can_write(pte) : 1;
		if (is_force_write) {
			if (!old_pte_can_write) {
				if (!change_pte_write_status(pte, true)) { break; }
			}
		} else if (!old_pte_can_write) {
			break;
		}

		pfn_sz = size_inside_page(phy_addr, ((size - write_size) > PAGE_SIZE) ? PAGE_SIZE : (size - write_size));
		printk_debug(KERN_INFO "pfn_sz:%zu\n", pfn_sz);

		input_buf = (char*)(((size_t)buf + write_size));
		write_ram_physical_addr(phy_addr, input_buf, false, pfn_sz);
		if (is_force_write && old_pte_can_write == false) {
			change_pte_write_status(pte, false);
		}

		write_size += pfn_sz;
	}
	if (lock_held) {
		up_read_mmap_lock(lock_mm);
	}
	if (lock_mm) {
		mmput(lock_mm);
	}
	return write_size;
}

static ssize_t OnCmdGetProcessMapsCount(struct ioctl_request *hdr, char __user* buf) {
	struct pid * proc_pid_struct = pid_tab_get(hdr->param1);
	ssize_t ret;

	if (!proc_pid_struct) {
		return -EINVAL;
	}
	printk_debug(KERN_INFO "MC_MAPS_COUNT\n");
	ret = get_proc_map_count(proc_pid_struct);
	put_pid(proc_pid_struct);
	return ret;
}

static ssize_t OnCmdGetProcessMapsList(struct ioctl_request *hdr, char __user* buf) {
	struct pid * proc_pid_struct = pid_tab_get(hdr->param1);
	ssize_t ret;

	if (!proc_pid_struct) {
		return -EINVAL;
	}
	printk_debug(KERN_INFO "MC_MAPS_LIST\n");
	printk_debug(KERN_INFO "buf_size:%llu\n", hdr->buf_size);
	/* 【审计 M-2 2026-12-06】rwProcMem_read 的长度校验允许 buf_size == 0，
	 * 而下面传的是 buf_size - 1：无符号回绕成 SIZE_MAX，get_proc_maps_list 里
	 * end_pos = buf + SIZE_MAX 回绕到 buf - 1，循环条件立即成立、返回 0 条 ——
	 * 调用方拿到空列表却没有任何错误。 */
	if (hdr->buf_size < 2) {
		put_pid(proc_pid_struct);
		return -EINVAL;
	}
	ret = get_proc_maps_list(false, proc_pid_struct, (void*)(buf), hdr->buf_size - 1);
	put_pid(proc_pid_struct);
	return ret;
}

static ssize_t OnCmdCheckProcessPhyAddr(struct ioctl_request *hdr, char __user* buf) {
	struct pid * proc_pid_struct = pid_tab_get(hdr->param1);
	size_t proc_virt_addr = (size_t)hdr->param2;
	pte_t *pte;
	int hit;

	if (!proc_pid_struct) {
		return -EINVAL;
	}
	printk_debug(KERN_INFO "MC_ADDR_PHY\n");
	printk_debug(KERN_INFO "proc_virt_addr :0x%zx\n", proc_virt_addr);
	hit = get_proc_phy_addr(proc_pid_struct, proc_virt_addr, &pte) ? 1 : 0;
	put_pid(proc_pid_struct);
	return hit;
}

static ssize_t OnCmdGetPidList(struct ioctl_request *hdr, char __user* buf) {
	printk_debug(KERN_INFO "MC_PID_LIST\n");
	printk_debug(KERN_INFO "buf_size:%llu\n", hdr->buf_size);
	return get_proc_pid_list(false, buf, hdr->buf_size);
}

static ssize_t OnCmdGetProcessRss(struct ioctl_request *hdr, char __user* buf) {
	struct pid * proc_pid_struct = pid_tab_get(hdr->param1);
	uint64_t rss = 0;
	int ret = 0;

	if (!proc_pid_struct) {
		return -EINVAL;
	}
	printk_debug(KERN_INFO "MC_RSS\n");
	rss = read_proc_rss_size(proc_pid_struct);
	put_pid(proc_pid_struct);
	if (!!x_copy_to_user((void*)buf, &rss, sizeof(rss))) {
		return -EINVAL;
	}
	return ret;
}

static ssize_t OnCmdGetProcessCmdlineAddr(struct ioctl_request *hdr, char __user* buf) {
	struct pid * proc_pid_struct = pid_tab_get(hdr->param1);
	size_t arg_start = 0, arg_end = 0;
	int res;
	struct arg_info aginfo = {0};

	if (!proc_pid_struct) {
		return -EINVAL;
	}
	printk_debug(KERN_INFO "MC_CMDLINE_ADDR\n");
	res = get_proc_cmdline_addr(proc_pid_struct, &arg_start, &arg_end);
	put_pid(proc_pid_struct);
	aginfo.arg_start = (uint64_t)arg_start;
	aginfo.arg_end = (uint64_t)arg_end;
	if (!!x_copy_to_user((void*)buf, &aginfo, sizeof(aginfo))) {
		return -EINVAL;
	}
	return res;
}

static ssize_t OnCmdHideKernelModule(struct ioctl_request *hdr, char __user* buf) {
	printk_debug(KERN_INFO "MC_HIDE_MODULE\n");

	if (g_rwProcMem_devp->is_hidden_module == false) {
		g_rwProcMem_devp->is_hidden_module = true; 
		list_del_init(&__this_module.list);
		kobject_del(&THIS_MODULE->mkobj.kobj);
	}
	return 0;
}

/* ── 【对标 AFEI】init 阶段默认隐身 ─────────────────────────────────────────
 * 与 OnCmdHideKernelModule 做同样的事，但不需要用户态发命令。
 * AFEI 的做法是 init 里直接调 hide_module()；这里保持一致。
 * 必须在 proc 节点/匿名通道都注册完之后调用，否则隐藏过程中若出错不易排查。
 * ────────────────────────────────────────────────────────────────────────────*/
#ifdef CONFIG_HIDE_BY_DEFAULT
static void hide_module_by_default(void) {
	if (g_rwProcMem_devp->is_hidden_module == false) {
		g_rwProcMem_devp->is_hidden_module = true;
		list_del_init(&__this_module.list);
		kobject_del(&THIS_MODULE->mkobj.kobj);
		/* 用真 printk（不受 CONFIG_DEBUG_PRINTK 控制），便于首次验证。
		 * 注意：这行会出现在 dmesg 里；正式隐蔽版可改为 printk_debug。 */
		printk_debug(KERN_INFO "[rwProcMem] module hidden by default (init)\n");
	}
}
#endif

/* ── 【新增·逃生舱】恢复驱动可见性 ──────────────────────────────────────────
 * 背景：hide 用 list_del_init(&__this_module.list) 把模块从内核 module 链表
 * 摘掉，导致 rmmod <name> 永远失败、module_exit 永不执行，进而 /proc 节点
 * 永久残留（这就是 full_alignment 里那条 WARN 的根因）。
 * 本函数做逆向操作，让用户态能重新 rmmod 干净卸载：
 *   ① list_add(&__this_module.list, &modules)   —— 重新挂回模块链表
 *      注：`modules` 链表头未导出（EXPORT_SYMBOL 里没有），必须用我们自己
 *      的 rw_sym_lookup 从 kallsyms 里取地址。取不到就跳过链表恢复，
 *      此时仍可用户态 insmod 新版本（幂等注册会清残留）。
 *   ② kobject_add(&THIS_MODULE->mkobj.kobj, &THIS_MODULE->mkobj.kobj.parent,
 *                 "%s", THIS_MODULE->name)      —— 重新挂回 sysfs
 *      kobject_add 已 EXPORT_SYMBOL，可直接调用。
 * 幂等：is_hidden_module == false 时直接返回，不重复挂。
 * ────────────────────────────────────────────────────────────────────────────*/
static int unhide_module(void) {
	unsigned long modules_addr;
	struct list_head *modules_list;
	int ret;

	if (g_rwProcMem_devp->is_hidden_module == false) {
		return 0;   /* 本来就没藏，无需恢复 */
	}

	/* ① 恢复 sysfs 节点（kobject_add 已导出，最稳妥的一步） */
	ret = kobject_add(&THIS_MODULE->mkobj.kobj,
	                  THIS_MODULE->mkobj.kobj.parent,
	                  "%s", THIS_MODULE->name);
	if (ret)
		printk_debug(KERN_INFO "[rwProcMem] unhide: kobject_add failed %d\n", ret);

	/* ② 恢复模块链表 —— `modules` 未导出，走 kallsyms */
	modules_addr = rw_sym_lookup("modules");
	if (modules_addr) {
		modules_list = (struct list_head *)modules_addr;
		list_add(&__this_module.list, modules_list);
		printk_debug(KERN_INFO "[rwProcMem] module unhidden (list restored)\n");
	} else {
		printk_debug(KERN_INFO "[rwProcMem] unhide: 'modules' symbol not found, "
		                 "list not restored (insmod new build instead)\n");
	}

	g_rwProcMem_devp->is_hidden_module = false;
	return 0;
}

/* 命令入口：MC_UNHIDE_MODULE */
static ssize_t OnCmdUnhideKernelModule(struct ioctl_request *hdr, char __user* buf) {
	(void)hdr;
	(void)buf;
	return (ssize_t)unhide_module();
}

/* ── MEMKO-TOUCH：内核虚拟触摸（见 memko_touch.h）─────────────────────────────
 * 回调里只做参数校验 + memcpy + queue_work，绝不 sleep、不拿 memko_touch 的锁。
 * 实际按下/移动/抬起与 msleep 都在 workqueue worker 里。 */
static ssize_t OnCmdTouchTap(struct ioctl_request *hdr, char __user* buf) {
	int r;
	(void)buf;
	r = memko_touch_queue_tap(&g_memko_touch, (uint32_t)hdr->param1,
	                       (uint32_t)hdr->param2, (uint32_t)hdr->param3);
	if (r) {
		printk_debug(KERN_INFO "[memko-touch] tap queue failed %d\n", r);
		return r;
	}
	return 0;
}

/* swipe 的 5 个 u32（x1,y1,x2,y2,ms）经 payload 传来，固定 20 字节。 */
struct memko_touch_swipe_args {
	uint32_t x1, y1, x2, y2, ms;
};

static ssize_t OnCmdTouchSwipe(struct ioctl_request *hdr, char __user* buf) {
	struct memko_touch_swipe_args a;
	int r;
	(void)hdr;
	if (hdr->buf_size < sizeof(a)) return -EINVAL;
	if (x_copy_from_user(&a, buf, sizeof(a))) return -EFAULT;
	r = memko_touch_queue_swipe(&g_memko_touch, a.x1, a.y1, a.x2, a.y2, a.ms);
	if (r) {
		printk_debug(KERN_INFO "[memko-touch] swipe queue failed %d\n", r);
		return r;
	}
	return 0;
}


/* 前置声明：匿名通道桥接需要它，而它本体在文件更下方 */
static inline ssize_t DispatchCommand(struct ioctl_request *hdr, char __user* buf);

/* ── 【AFEI 移植】在当前进程上下文里申请一个匿名通道 fd ──────────────────────
 * ★★ 必须在"用户态主动调用"的路径里执行，不能在 init() 里执行 —— 原因见
 *    anon_channel.h 里 anon_channel_install_fd() 的注释：fd_install() 装的是
 *    **发起本系统调用的进程**（也就是用户态调用者）的 fd 表。
 *    放 init 里只会装进 insmod 进程，insmod 一退出 fd 就没了。
 *
 * 用法（用户态）：
 *     int fd = ioctl(...) 或 read(...)；通过 /proc 通道发 MC_ANON_GET_FD，
 *     驱动把新 fd 号写到 buf 里，用户态后续用
 *     ioctl(fd, sizeof(struct anon_ioctl_request), &req) 通信。
 * ────────────────────────────────────────────────────────────────────────────*/
#ifdef CONFIG_USE_ANON_CHANNEL
static ssize_t OnCmdAnonGetFd(struct ioctl_request *hdr, char __user* buf) {
	int fd;
	int32_t out;

	(void)hdr;
	printk_debug(KERN_INFO "MC_ANON_GET_FD\n");

	/* 【控制环防护·不可删】fd_install() 装的是"发起本系统调用的进程"的 fd 表。
	 * 控制环由 kthread 处理，在 kthread 里进来就是往一个没有 mm 的内核线程
	 * fd 表里装 fd —— 用户态永远拿不到，且匿名 inode 的 file 会跟着泄漏。
	 * 本命令只在真实进程上下文有意义。 */
	if (current->flags & PF_KTHREAD) {
		return -EPERM;
	}

	fd = anon_channel_install_fd();
	if (fd < 0) {
		return fd;
	}

	out = (int32_t)fd;
	if (!!x_copy_to_user((void*)buf, &out, sizeof(out))) {
		/* 拷回失败：用户态拿不到 fd 号，必须把已装的 fd 撤掉，否则泄漏 */
		printk_debug(KERN_INFO "[rwanon] copy_to_user failed, need cleanup fd=%d\n", fd);
		return -EFAULT;
	}
	/* 返回值＝fd 号（数据类命令返回长度/句柄，与 READ/WRITE 语义一致）*/
	return fd;
}
#endif

/* ── 【AFEI 移植】匿名通道 → 统一命令分发的桥接 ──────────────────────────────
 * anon_channel.h 的 ioctl 会把用户请求解析成 struct anon_ioctl_request，
 * 再回调到这里。两个结构体字段布局**完全一致**（都是 pack(1) 的
 * cmd/param1..3/buf_size），所以可以直接指针转换，零开销。
 *
 * ★为什么要转一次而不是让匿名通道直接调 DispatchCommand：
 *   anon_channel.h 是独立头文件，不应依赖 rw_driver.c 的内部符号；
 *   用 thunk 解耦，将来换分发实现只改这一处。
 * ────────────────────────────────────────────────────────────────────────*/
#ifdef CONFIG_USE_ANON_CHANNEL
static long AnonDispatchThunk(struct anon_ioctl_request *req, char __user *buf)
{
	/* 布局兼容性编译期断言：任一侧改字段就立刻报错，避免静默错位 */
	BUILD_BUG_ON(sizeof(struct anon_ioctl_request) != sizeof(struct ioctl_request));
	return (long)DispatchCommand((struct ioctl_request *)req, buf);
}
#endif

static inline ssize_t DispatchCommand(struct ioctl_request *hdr, char __user* buf) {	switch (hdr->cmd) {
	case MC_INIT_DEVICE_INFO:
		return OnCmdInitDeviceInfo(hdr, buf);
	case MC_OPEN_PROCESS:
		return OnCmdOpenProcess(hdr, buf);
	case MC_READ_PROCESS_MEMORY:
		return OnCmdReadProcessMemory(hdr, buf);
	case MC_WRITE_PROCESS_MEMORY:
		return OnCmdWriteProcessMemory(hdr, buf);
	case MC_CLOSE_PROCESS:
		return OnCmdCloseProcess(hdr, buf);
	case MC_MAPS_COUNT:
		return OnCmdGetProcessMapsCount(hdr, buf);
	case MC_MAPS_LIST:
		return OnCmdGetProcessMapsList(hdr, buf);
	case MC_ADDR_PHY:
		return OnCmdCheckProcessPhyAddr(hdr, buf);
	case MC_PID_LIST:
		return OnCmdGetPidList(hdr, buf);
	case MC_RSS:
		return OnCmdGetProcessRss(hdr, buf);
	case MC_CMDLINE_ADDR:
		return OnCmdGetProcessCmdlineAddr(hdr, buf);
	case MC_HIDE_MODULE:
		return OnCmdHideKernelModule(hdr, buf);
	case MC_UNHIDE_MODULE:
		return OnCmdUnhideKernelModule(hdr, buf);
	case MC_TOUCH_TAP:
		return OnCmdTouchTap(hdr, buf);
	case MC_TOUCH_SWIPE:
		return OnCmdTouchSwipe(hdr, buf);
#ifdef CONFIG_USE_ANON_CHANNEL
	case MC_ANON_GET_FD:
		return OnCmdAnonGetFd(hdr, buf);
#endif
	default:
		return -EINVAL;
	}
	return -EINVAL;
}

static ssize_t rwProcMem_read(struct file* filp,
                              char __user* buf,
                              size_t size,
                              loff_t* ppos) {
    struct ioctl_request hdr = {0};
    size_t header_size = sizeof(hdr);

    if (size < header_size) {
        return -EINVAL;
    }

    if (x_copy_from_user(&hdr, buf, header_size)) {
        return -EFAULT;
    }

    if (size < header_size + hdr.buf_size) {
        return -EINVAL;
    }

    return DispatchCommand(&hdr, buf + header_size);
}

/* ── proc 节点 key：运行期 insmod 参数，编译期不留任何默认值 ─────────────
 *   insmod rw-driver_<ver>.ko nk=<hex>
 * 缺失/过短在 dev_init 开头直接拒绝加载。参数缓冲复制到 bss 副本后立即清零，
 * 模块 .rodata 里因此不再有 key 明文（自检项 11 会验）。 */
/* 节点认证 key 的两个参数名：nk 是新名，proc_key 是兼容别名（旧开机脚本
 * 仍传 proc_key=）。两者都写进独立 buffer，init 时优先 nk。用完立即清零。 */
static char g_nk_param[80] = {0};
static char g_proc_key_param[80] = {0};
static char g_node_key[80] = {0};
module_param_string(nk, g_nk_param, sizeof(g_nk_param), 0);
module_param_string(proc_key, g_proc_key_param, sizeof(g_proc_key_param), 0);

/* no_cfi=1：不做 CFI 绕过（insmod 参数，运行期可关）。
 *
 * CFI 绕过把内核的 report_cfi_failure 改成返回 WARN —— 把「函数原型不匹配」
 * 从「立刻 panic」降级成「打印告警后跳过」。代价是真正的类型错误也只留一行
 * 告警，掩盖问题。内核没开 CONFIG_CFI_CLANG、或调试期想看真实 panic 时
 * 应该关掉。默认 0 = 保持既有行为（开着）。
 */
static unsigned int g_no_cfi = 0;
module_param_named(no_cfi, g_no_cfi, uint, 0644);

/* ── 单实例锁 ──────────────────────────────────────────────────────────────
 * 与断点模块同款（完整成因见 brk_driver.c 的对应注释）：hide_by_default 摘掉
 * modules 链表后，内核对重名模块的检查失灵，重复 insmod 会叠加实例 —— 每份
 * 各有一张句柄表和一个 proc_root_readdir kprobe，后加载的那份还会把先加载
 * 那份的 proc 节点 remove 掉，留下悬空 proc_entry。
 * 锁是一个固定名空文件；打得开 = 有活实例 = -EBUSY。force=1 可强载。
 * ────────────────────────────────────────────────────────────────────────*/
#define GG_LOCK_NAME "gg_mm"
static struct proc_dir_entry *g_gg_lock;
static unsigned int g_force = 0;
module_param_named(force, g_force, uint, 0444);

static int gg_lock_open(struct inode *inode, struct file *file) { return 0; }
static ssize_t gg_lock_read(struct file *file, char __user *buf,
			    size_t n, loff_t *pos) { return 0; }
static ssize_t gg_lock_write(struct file *file, const char __user *buf,
			     size_t n, loff_t *pos) { return -EINVAL; }
static int gg_lock_release(struct inode *inode, struct file *file) { return 0; }

static const struct proc_ops gg_lock_pops = {
	.proc_open    = gg_lock_open,
	.proc_read    = gg_lock_read,
	.proc_write   = gg_lock_write,
	.proc_release = gg_lock_release,
};

/* filp_open 在本设备 GKI 内核上未导出，走 rw_sym_lookup 动态解析；
 * 解析不到时锁退化为不生效，功能不受影响。fput 是导出符号。 */
typedef struct file *(*gg_filp_open_fn)(const char *, int, umode_t);
static gg_filp_open_fn g_gg_filp_open;

static bool gg_instance_alive(void)
{
	struct file *f;

	if (!g_gg_filp_open)
		g_gg_filp_open = (gg_filp_open_fn)rw_sym_lookup("filp_open");
	if (!g_gg_filp_open)
		return false;

	f = g_gg_filp_open("/proc/" GG_LOCK_NAME, O_RDONLY, 0);
	if (IS_ERR(f))
		return false;
	fput(f);
	return true;
}

static int gg_lock_install(void)
{
	if (gg_instance_alive()) {
		if (!g_force) {
			pr_err("gg: another instance is running, "
			       "insmod with force=1 to override\n");
			return -EBUSY;
		}
		printk_debug(KERN_INFO "[rw-driver] force=1: take over lock\n");
		remove_proc_entry(GG_LOCK_NAME, NULL);
	}
	g_gg_lock = proc_create(GG_LOCK_NAME, S_IRUSR, NULL, &gg_lock_pops);
	if (!g_gg_lock) {
		printk_debug(KERN_INFO "[rw-driver] lock create failed\n");
		return -ENOMEM;
	}
	return 0;
}

static void gg_lock_uninstall(void)
{
	if (g_gg_lock) {
		proc_remove(g_gg_lock);
		g_gg_lock = NULL;
	}
}

static int rwProcMem_dev_init(void) {
	int lock_ret;

	gg_hide_debugfs_kprobes();	/* 摘掉 debugfs kprobes 表，探针本体不受影响 */

	/* 先取 key：没 key 不进入任何注册流程（不回退默认值） */
	{
		char *src = g_nk_param[0] ? g_nk_param : g_proc_key_param;
		size_t klen = strnlen(src, sizeof(g_nk_param));
		if (klen < 16 || klen >= sizeof(g_node_key)) {
			pr_err("node key missing or too short: insmod with nk=<hex>\n");
			return -EINVAL;
		}
		memcpy(g_node_key, src, klen + 1);
		memzero_explicit(g_nk_param, sizeof(g_nk_param));
		memzero_explicit(g_proc_key_param, sizeof(g_proc_key_param));
	}

	g_rwProcMem_devp = x_kmalloc(sizeof(struct rwProcMemDev), GFP_KERNEL);
	/* 【审计 M-1 2026-12-06】原实现直接 memset：内存压力下 insmod 是
	 * NULL deref（整机重启），而不是一次干净的 -ENOMEM。 */
	if (!g_rwProcMem_devp) {
		return -ENOMEM;
	}
	memset(g_rwProcMem_devp, 0, sizeof(struct rwProcMemDev));
	spin_lock_init(&g_pid_tab_lock);

	/* ── 【AFEI 移植 · 步骤1】运行时 CFI 绕过 ──────────────────────────────
	 * 必须**最早**执行：后续所有操作（含匿名通道注册、乃至本模块里
	 * 任何走间接调用的路径）都可能触发 CFI 检查。
	 * AFEI 的 init_module 里顺序是：
	 *     disable_kprobe_blacklist() → init_arch() → supercalls_init()
	 *     → gyro_init() → cfi_bypass()
	 * 它把 cfi_bypass 放在较后；本移植提前，因为我们的 CFI 风险点在前。
	 *
	 * 注意顺序：先解黑名单（这样 kprobe 方式才能解析到敏感符号），
	 * 再 cfi_bypass（其内部 rw_sym_lookup 可能用 kprobe）。
	 * ────────────────────────────────────────────────────────────────────*/
#ifdef CONFIG_ENABLE_CFI_BYPASS
	if (g_no_cfi) {
		printk_debug(KERN_INFO "[rw-driver] CFI bypass disabled by no_cfi=1\n");
	} else {
		disable_kprobe_blacklist();
		cfi_bypass();
	}
#endif

	/* 单实例锁：CFI 之后、proc 节点之前。抢不到锁就把已分配的 devp 退掉，
	 * 不给后面留下半初始化的状态。 */
	lock_ret = gg_lock_install();
	if (lock_ret) {
		printk_debug(KERN_INFO "[rw-driver] lock install failed %d\n", lock_ret);
		kfree(g_rwProcMem_devp);
		g_rwProcMem_devp = NULL;
		return lock_ret;
	}

#ifdef CONFIG_USE_PROC_FILE_NODE
	/* ── 【根因修复·幂等注册】先清残留，再注册 ────────────────────────────────
	 * 病灶（真机实测锁定）：
	 *   载入带 CONFIG_HIDE_BY_DEFAULT 的模块后，hide_module_by_default() 调用
	 *   list_del_init(&__this_module.list) 把模块从内核模块链表摘掉。此后：
	 *     - rmmod <name> 永远失败（内核在链表里找不到它）
	 *     - 于是 module_exit / rwProcMem_dev_exit 永远不执行
	 *     - 于是 proc_remove 永远不跑，/proc/<KEY> 目录永久残留在 proc_root
	 *       的红黑树（proc_root->subdir）里
	 *   下次任何模块（哪怕是不带 hide 的版本）用同一个 KEY 载入时：
	 *     - proc_mkdir -> proc_register -> pde_subdir_insert 撞上同名节点
	 *       -> WARN(1, "proc_dir_entry '%s/%s' already registered")
	 *       -> 返回 NULL，且残留节点被保留、本次新建的 dp 被 free
	 *     - 因为 proc_parent == NULL，if 不成立，proc_create 被跳过
	 *     - exit 里 proc_entry/proc_parent 都是 NULL，proc_remove 全被跳过
	 *   ⇒ 告警 + 节点空壳 + 功能失效，且**永久恶化**（不再有清理机会）。
	 *
	 * 修复：注册前无条件 remove_proc_subtree(KEY, NULL) 摘掉任何同名残留，
	 *       让 proc_mkdir 一定成功。remove_proc_subtree 已 EXPORT_SYMBOL，
	 *       可直接调用；名字不存在时它返回 -ENOENT，无害。
	 * ────────────────────────────────────────────────────────────────────────*/
	remove_proc_subtree(g_node_key, NULL);

	g_rwProcMem_devp->proc_parent = proc_mkdir(g_node_key, NULL);
	if (g_rwProcMem_devp->proc_parent) {
		g_rwProcMem_devp->proc_entry = proc_create(g_node_key, S_IRUSR | S_IWUSR, g_rwProcMem_devp->proc_parent, &rwProcMem_proc_ops);
	} else {
		/* 双保险：万一 proc_mkdir 仍失败（例如内存不足），退化为把控制文件
		 * 直接挂在 /proc 根下，保证驱动功能可用，不让"告警+失效"重演。 */
		printk_debug(KERN_INFO "[rwProcMem] proc_mkdir failed, fallback to /proc root\n");
		g_rwProcMem_devp->proc_entry = proc_create(g_node_key, S_IRUSR | S_IWUSR, NULL, &rwProcMem_proc_ops);
	}
	if (g_rwProcMem_devp->proc_entry) {
		/* 锁名一并藏：首次调用装 kprobe，第二次只追加名字。 */
		if (g_gg_lock)
			start_hide_procfs_dir(GG_LOCK_NAME);
		start_hide_procfs_dir(g_node_key);
	} else {
		printk_debug(KERN_INFO "[rwProcMem] proc_create failed\n");
	}
#endif

	/* ── 【AFEI 移植 · 步骤2】匿名 inode 通道（可选，与 /proc 并存）─────────
	 * 复用同一套 DispatchCommand：把分发函数注入给匿名通道，
	 * 用户态拿到的 fd 用 ioctl(fd, sizeof(req), &req) 通信，
	 * 命令布局与 /proc 通道的 read() 完全一致。
	 *
	 * ★★ 这里**只注入分发函数**，不创建 fd！
	 *    原因：fd_install() 装的是"发起调用进程"的 fd 表。若在此处
	 *    （insmod 进程内）创建，insmod 退出后 fd 立即回收，通道消失。
	 *    真机实测：全系统扫 /proc/<pid>/fd 找不到任何 anon_inode:rwproc。
	 *    正确做法：由用户态通过 /proc 通道发 MC_ANON_GET_FD，
	 *    驱动在该用户进程上下文里 fd_install ⇒ fd 落在用户态自己进程。
	 * ────────────────────────────────────────────────────────────────────*/
#ifdef CONFIG_USE_ANON_CHANNEL
	anon_channel_set_dispatcher(AnonDispatchThunk);
	printk_debug(KERN_INFO "[rwanon] anon channel dispatcher registered\n");
#endif

	/* ── 【对标 AFEI】最后一步：默认隐身 ────────────────────────────────────
	 * 放在所有初始化完成之后：一旦隐藏成功，后续任何 printk 都不会再出现在
	 * 常规 dmesg 抓取路径里（除非已经拿到 printk 地址）。这也与 AFEI 一致 ——
	 * 它把 hide_module() 放在 init 的收尾位置。 */
#ifdef CONFIG_HIDE_BY_DEFAULT
	hide_module_by_default();
#endif

	/* MEMKO-TOUCH：放在隐身之后。input 设备注册会碰 input 子系统的全局锁，
	 * 与隐身流程无关；失败只让触摸不可用，不影响内存/断点主功能。
	 * input_class 走 kallsyms 解析：设备厂商 .ko 的符号映射表里没有它，
	 * 直接链接会在 CRC 修补阶段 missing，加载时有版本不匹配风险。 */
	if (memko_touch_init(&g_memko_touch,
			     (const struct class *)rw_sym_lookup("input_class"))) {
		printk_debug(KERN_INFO "[memko-touch] input device register failed; touch disabled\n");
	} else {
		printk_debug(KERN_INFO "[memko-touch] memko-touch input device ready\n");
	}

#ifdef CONFIG_DEBUG_PRINTK
	printk_debug(KERN_EMERG "Hello, %s debug\n", g_node_key);
	//test1();
	//test2();
	//test3();
	//test4();
	//test5();
#else
	printk_debug(KERN_EMERG "Hello\n");
#endif
	return 0;
}

static void rwProcMem_dev_exit(void) {
#ifdef CONFIG_USE_PROC_FILE_NODE
	/* ── 【根因修复·对称清理】 ────────────────────────────────────────────────
	 * 原实现依赖 proc_entry / proc_parent 两个指针来定位要删的节点。
	 * 但当 proc_mkdir 失败时它们可能是 NULL，proc_remove 就全被跳过，
	 * 节点永久泄漏（这正是告警的成因之一）。
	 * 现在改为**无条件按名字清理**：remove_proc_subtree(name, NULL) 会从
	 * /proc 根开始按名字摘掉整棵子树，无论节点当时是挂在 /proc 下还是挂在我们
	 * 自建的目录下。名字不存在时返回 -ENOENT，无害。
	 * 保留 proc_remove 调用是为了在极端情况下清掉"非标准挂载点"的残留。
	 * ────────────────────────────────────────────────────────────────────────*/
	if(g_rwProcMem_devp->proc_entry) {
		proc_remove(g_rwProcMem_devp->proc_entry);
		g_rwProcMem_devp->proc_entry = NULL;
	}

	if(g_rwProcMem_devp->proc_parent) {
		proc_remove(g_rwProcMem_devp->proc_parent);
		g_rwProcMem_devp->proc_parent = NULL;
	}

	/* 兜底：不管上面走到哪一步，都按名字把 /proc/<KEY> 整棵子树清除干净 */
	remove_proc_subtree(g_node_key, NULL);

	/* 删锁必须在 stop_hide 之前：锁名还在过滤表里时删，/proc 枚举才连续 */
	gg_lock_uninstall();

	stop_hide_procfs_dir();
#endif

	/* 【AFEI 移植】匿名通道清理：anon fd 由用户态关闭时自动 release，
	 * 这里只做状态复位。 */
#ifdef CONFIG_USE_ANON_CHANNEL
	anon_channel_destroy();
#endif

	/* MEMKO-TOUCH：先撤触摸（flush workqueue 可能睡 1s），再 free devp。 */
	memko_touch_exit(&g_memko_touch);

	/* 客户端没关的句柄在这里统一放掉，不让 struct pid 引用随模块一起消失。 */
	pid_tab_flush();

	kfree(g_rwProcMem_devp);
	printk_debug(KERN_EMERG "Goodbye\n");
}

int __init init_module(void) {
    return rwProcMem_dev_init();
}

void __exit cleanup_module(void) {
    rwProcMem_dev_exit();
}

#ifndef CONFIG_MODULE_GUIDE_ENTRY
//Hook:__cfi_check_fn
unsigned char* __check_(unsigned char* result, void *ptr, void *diag)
{
	printk_debug(KERN_EMERG "my__cfi_check_fn!!!\n");
	return result;
}

//Hook:__cfi_check_fail
unsigned char * __check_fail_(unsigned char *result)
{
	printk_debug(KERN_EMERG "my__cfi_check_fail!!!\n");
	return result;
}
#endif

unsigned long __stack_chk_guard;

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Linux");
MODULE_DESCRIPTION("Linux default module");

