#ifndef PROC_MAPS_H_
#define PROC_MAPS_H_

//声明
//////////////////////////////////////////////////////////////////////////
#include <linux/pid.h>
#include <linux/types.h>
#include <linux/mm_types.h>
#if MY_LINUX_VERSION_CODE >= KERNEL_VERSION(4,14,83)
#include <linux/sched/task.h>
#include <linux/sched/mm.h>
#endif

static inline int down_read_mmap_lock(struct mm_struct *mm);
static inline int up_read_mmap_lock(struct mm_struct *mm);
static inline size_t get_proc_map_count(struct pid* proc_pid_struct);
static int get_proc_maps_list(bool is_kernel_buf, struct pid* proc_pid_struct, char* buf, size_t buf_size);

//实现
//////////////////////////////////////////////////////////////////////////
#include <linux/err.h>
#include <linux/sched.h>
#include <linux/limits.h>
#include <linux/dcache.h>
#include <asm/uaccess.h>
#include <linux/path.h>
#include <asm-generic/mman-common.h>
#include "api_proxy.h"
#include "proc_maps_auto_offset.h"
#include "ver_control.h"

#define MY_PATH_MAX_LEN 1024
#pragma pack(push,1)
struct map_entry {
    unsigned long start;
    unsigned long end;
    unsigned char flags[4];
    char path[MY_PATH_MAX_LEN];
};
#pragma pack(pop)

static inline size_t get_proc_map_count(struct pid* proc_pid_struct) {
	ssize_t accurate_offset;
	struct task_struct *task;
	struct mm_struct *mm;
	size_t count = 0;

	/* 【审计 H-1 2026-12-06】句柄与 task/mm 都要判空。
	 * 原实现直接 get_task_mm(task)：task 为 NULL（pid 已回收）时空指针解引用；
	 * mm 为 NULL（内核线程或进程已退出）时 down_read/mput 同样会炸。 */
	if (!proc_pid_struct) {
		return 0;
	}
	task = pid_task(proc_pid_struct, PIDTYPE_PID);
	if (!task) {
		return 0;
	}
	mm = get_task_mm(task);
	if (!mm) {
		return 0;
	}

	if (g_init_map_count_offset_success == false) {
		mmput(mm);
		return 0;
	}

	if (down_read_mmap_lock(mm) != 0) {
		mmput(mm);
		return 0;
	}

	//精确偏移
	accurate_offset = (ssize_t)((size_t)&mm->map_count - (size_t)mm + g_map_count_offset);
	printk_debug(KERN_INFO "mm->map_count accurate_offset:%zd\n", accurate_offset);
	/* 【审计 H-1/M-4 2026-12-06】越界分支原先只 mmput 就 return，漏了 up_read：
	 * mmap_lock 读锁永不释放，目标进程此后 mmap/munmap/brk/缺页扩展要拿写锁的
	 * 全部 D 状态死锁；kill 也要拿 mm 锁，进程连杀都杀不掉。
	 * 下界一并补：负偏移会读到 mm_struct 前方内存。上界按 int 的实际读取宽度算。 */
	if (accurate_offset < 0 ||
	    (size_t)accurate_offset + sizeof(int) > sizeof(struct mm_struct)) {
		up_read_mmap_lock(mm);
		mmput(mm);
		return 0;
	}
	count = (size_t)*(int *)((size_t)mm + (size_t)accurate_offset);

	up_read_mmap_lock(mm);
	mmput(mm);
	return count;
}


static inline int check_proc_map_can_read(struct pid* proc_pid_struct, size_t proc_virt_addr, size_t size) {
	struct task_struct *task = pid_task(proc_pid_struct, PIDTYPE_PID);
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	int res = 0;
	if (!task) { return res; }

	mm = get_task_mm(task);

	if (!mm) { return res; }


	//printk_debug(KERN_EMERG "mm:%p\n", &mm);
	//printk_debug(KERN_EMERG "mm->map_count:%p:%lu\n", &mm->map_count, mm->map_count);
	//printk_debug(KERN_EMERG "mm->mmap_lock:%p\n", &mm->mmap_lock);
	//printk_debug(KERN_EMERG "mm->hiwater_vm:%p:%lu\n", &mm->hiwater_vm, mm->hiwater_vm);
	//printk_debug(KERN_EMERG "mm->total_vm:%p:%lu\n", &mm->total_vm, mm->total_vm);
	//printk_debug(KERN_EMERG "mm->locked_vm:%p:%lu\n", &mm->locked_vm, mm->locked_vm);
	//printk_debug(KERN_EMERG "mm->pinned_vm:%p:%lu\n", &mm->pinned_vm, mm->pinned_vm);

	//printk_debug(KERN_EMERG "mm->task_size:%p:%lu,%lu\n", &mm->task_size, mm->task_size, TASK_SIZE);
	//printk_debug(KERN_EMERG "mm->highest_vm_end:%p:%lu\n", &mm->highest_vm_end, mm->highest_vm_end);
	//printk_debug(KERN_EMERG "mm->pgd:%p:%p\n", &mm->pgd, mm->pgd);


	if (down_read_mmap_lock(mm) != 0) {
		goto _exit;
	}

	vma = find_vma(mm, proc_virt_addr);
	if (vma) {
		if (vma->vm_flags & VM_READ) {
			size_t read_end = proc_virt_addr + size;
			if (read_end <= vma->vm_end) {
				res = 1;
			}
		}
	}
	up_read_mmap_lock(mm);

_exit:mmput(mm);
	return res;
}
static inline int check_proc_map_can_write(struct pid* proc_pid_struct, size_t proc_virt_addr, size_t size) {
	struct task_struct *task = pid_task(proc_pid_struct, PIDTYPE_PID);
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	int res = 0;

	if (!task) { return res; }

	mm = get_task_mm(task);

	if (!mm) { return res; }

	if (down_read_mmap_lock(mm) != 0) {
		mmput(mm);
		return res;
	}

	vma = find_vma(mm, proc_virt_addr);
	if (vma) {
		if (vma->vm_flags & VM_WRITE) {
			size_t read_end = proc_virt_addr + size;
			if (read_end <= vma->vm_end) {
				res = 1;
			}
		}
	}
	up_read_mmap_lock(mm);
	mmput(mm);
	return res;
}


/*【本地新增·6.12 适配】复用 6.6.30 实现
 *
 * 依据 2026-08-18 日志（工作区记忆 _archive/2026-08-18.md L351），
 * 当年处理同一个问题用的就是这个改法。
 *
 * 【R7 2026-12-06】条件从 `== 6,6,30 || >= 6,12,0` 放宽成 `>= 6,6,30`。
 *
 * 原条件只覆盖 6.6.30 与 6.12+ 两个点，6.6.31 到 6.11.x 全部落空 ——
 * 那些内核上 get_proc_maps_list 只有 :17 的声明、没有定义，链接期缺符号。
 * 现在只编 6.12.23 所以没暴露，换 6.6.50 的设备会炸在链接阶段，且报错点
 * 离原因很远。
 *
 * 6.6.31–6.11 与 6.6.30 的 VMA 遍历方式相同（VMA_ITERATOR + for_each_vma
 * 从 6.1 沿用到 6.12，vma_is_initial_heap/stack、down_read_mmap_lock 都在），
 * 所以直接复用，不需要新写。文件尾补了 #error 兜住真正没适配的版本。
 */
#if MY_LINUX_VERSION_CODE >= KERNEL_VERSION(6,6,30)
#include <linux/mm_inline.h>
struct anon_vma_name * __weak anon_vma_name(struct vm_area_struct* vma) {
	return NULL;
}

static int get_proc_maps_list(bool is_kernel_buf, struct pid* proc_pid_struct, char* buf, size_t buf_size) {
	struct task_struct* task;
	struct mm_struct* mm;
	struct vm_area_struct* vma;
	char *path_buf = NULL;
    struct map_entry *entry = NULL;
	int success_cnt = 0;
	int ret = 0;
	size_t copy_pos;
	size_t end_pos;

	task = pid_task(proc_pid_struct, PIDTYPE_PID);
	if (!task) {
		ret = -ESRCH;
		goto out;
	}

	mm = get_task_mm(task);

	if (!mm) {
        ret = -EINVAL;
        goto out;
	}
	if (is_kernel_buf) {
		memset(buf, 0, buf_size);
	}
	//else if (clear_user(buf, buf_size)) { return -4; } //清空用户的缓冲区

	path_buf = x_kmalloc(MY_PATH_MAX_LEN, GFP_KERNEL);
    if (!path_buf) {
        ret = -ENOMEM;
        goto out_mm;
    }
    entry = x_kmalloc(sizeof(*entry), GFP_KERNEL);
    if (!entry) {
        ret = -ENOMEM;
        goto out_kpath;
    }

	copy_pos = (size_t)buf;
	end_pos = (size_t)((size_t)buf + buf_size);

	if (down_read_mmap_lock(mm) != 0) {
        ret = -EBUSY;
        goto out_kentry;
	}

	{
		VMA_ITERATOR(iter, mm, 0);
		for_each_vma(iter, vma) {
			struct file* vm_file;
			struct anon_vma_name *anon_name = NULL;
			if (copy_pos + sizeof(*entry) >= end_pos) {
				break;
			}
			memset(entry, 0, sizeof(*entry));
			entry->start = vma->vm_start;
			entry->end   = vma->vm_end;
			entry->flags[0] = (vma->vm_flags & VM_READ)     ? 1 : 0;
			entry->flags[1] = (vma->vm_flags & VM_WRITE)    ? 1 : 0;
			entry->flags[2] = (vma->vm_flags & VM_EXEC)     ? 1 : 0;
			entry->flags[3] = (vma->vm_flags & VM_MAYSHARE) ? 1 : 0;
			memset(entry->path, 0, sizeof(entry->path));
			vm_file = get_vm_file(vma);
			if (vm_file) {
				char* path;
				memset(path_buf, 0, MY_PATH_MAX_LEN);
				path = d_path(&vm_file->f_path, path_buf, MY_PATH_MAX_LEN);
				if (path > 0) {
					strncat(entry->path, path, sizeof(entry->path) - 1);
				}
			} else if (!vma->vm_mm) {
				/* 这里原来是 snprintf(entry->path, sizeof, "%s[vdso]", entry->path)：
				 * 源与目标是同一块内存，违反 C 的 restrict 约定，6.12 的编译器直接报
				 * -Wrestrict。它"碰巧"没出问题只是因为上面刚 memset 成空串，%s 读到
				 * 首字节 0 就停了 —— 前缀本来就是空的，直接写常量完全等价。 */
				snprintf(entry->path, sizeof(entry->path), "[vdso]");
			} else if (vma_is_initial_heap(vma)) {
				snprintf(entry->path, sizeof(entry->path), "[heap]");
			} else if (vma_is_initial_stack(vma)) {
				snprintf(entry->path, sizeof(entry->path), "[stack]");
			} else {
				anon_name = anon_vma_name(vma);
				if(anon_name) {
					snprintf(entry->path, sizeof(entry->path), "[anon:%s]", anon_name->name);
				}
			}
				
			if (is_kernel_buf) {
				memcpy((void *)copy_pos, entry, sizeof(*entry));
			} else {
				if (x_copy_to_user((void *)copy_pos, entry, sizeof(*entry))) {
					break;
				}
			}
			copy_pos += sizeof(*entry);
			success_cnt++;
		}
	}
    up_read_mmap_lock(mm);
    ret = success_cnt;

out_kentry:
    kfree(entry);
out_kpath:
    kfree(path_buf);
out_mm:
    mmput(mm);
out:
    return ret;
}
#else
/* 【R7 2026-12-06】真正没适配的版本在这里拦住。
 *
 * 上面 20 个精确版本快照 + 6.6.30 以上通用分支全部落空时，
 * get_proc_maps_list 只剩 :17 的声明、没有定义。原本要等到链接期才炸，
 * 报错是一串 undefined reference，看不出根因是内核版本。
 * 这里提前变成编译错误，并写清怎么修。
 */
#error "proc_maps: 未适配的内核版本 —— 在 ver_control.h 选一个已覆盖的 MY_LINUX_VERSION_CODE，或在 proc_maps.h 补一份实现"
#endif
#endif /* PROC_MAPS_H_ */
