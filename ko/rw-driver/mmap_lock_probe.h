#ifndef GG_MMAP_LOCK_PROBE_H_
#define GG_MMAP_LOCK_PROBE_H_

/*
 * mmap_lock 候选判定纯函数（不包含任何 linux 头文件，可在用户态编译单测）。
 *
 * 背景（见 proc_maps_auto_offset.h）：init_mmap_lock_offset() 在编译期
 * mmap_lock 基准偏移附近枚举 int 槽，把值等于稳定采样 VMA 数（map_count）的
 * 槽认作 map_count，再按 map_count -> page_table_lock -> mmap_lock 的字段顺序
 * 推出锁位。
 *
 * 旧实现的三类缺陷（2026-12-07 三次真机重启归因）：
 *   1. 逐字节扫描且不校验候选锁位对齐：伪候选落在 8 字节字段的半字上，推出的
 *      rwsem 地址非 8 对齐，down_read 触发对齐异常，设备重启；
 *   2. 多个候选同时命中时取第一个，不判歧义；
 *   3. 判定逻辑与内核遍历 / 采样耦合在一起，PC 上无法单测。
 *
 * 本头文件只做"给定候选槽列表，选出唯一合法锁位"的纯判定：
 *   - 输入槽偏移由内核侧按 4 字节对齐步进枚举，并已做越界与 volatile 复验；
 *   - 锁位 = 槽偏移 + GG_MLOCK_MAP_COUNT_TO_LOCK；
 *   - 锁位必须 8 字节对齐（arm64 rw_semaphore 含 atomic_long_t 与指针，8 对齐）；
 *   - 恰好一个对齐候选才接受；0 个 = 猜不到；有候选但全不对齐 = 候选非法；
 *     多个对齐候选 = 歧义。
 */

/* 内核侧 ssize_t / size_t 由已包含的 linux 头文件提供；PC 单测才补 libc 头。 */
#ifndef __KERNEL__
#include <stddef.h>
#include <sys/types.h>
#endif

/* rw_semaphore 在 arm64 上的最小对齐粒度。 */
#define GG_MLOCK_ALIGN 8

/* map_count(int, 4B) 到 mmap_lock 的间距：中间隔 page_table_lock(spinlock_t，
 * arm64 上 4B)。6.12 源码顺序（include/linux/mm_types.h）：
 *   int map_count; spinlock_t page_table_lock; struct rw_semaphore mmap_lock;
 * 构建树 DWARF / 设备 BTF 实测：map_count=128, page_table_lock=132, mmap_lock=136。 */
#define GG_MLOCK_MAP_COUNT_TO_LOCK (sizeof(int) + sizeof(int))

/* 判定结果码（与内核侧 errno 映射分开，保持纯函数不依赖 err.h）。 */
enum gg_mlock_result {
	GG_MLOCK_OK = 0,          /* 唯一对齐候选，接受 */
	GG_MLOCK_NONE = -1,       /* 没有任何槽的值等于快照值 */
	GG_MLOCK_MISALIGNED = -2, /* 有候选，但推出的锁位都不是 8 字节对齐 */
	GG_MLOCK_AMBIGUOUS = -3,  /* 多个对齐候选，无法区分 */
};

typedef struct {
	ssize_t off; /* 候选 int 槽相对 mm 的偏移 */
	int val;     /* 该槽读到的值 */
} gg_mlock_slot_t;

/* 纯判定：
 *   slots/n      枚举到的候选槽（内核侧已做越界与 volatile 复验）
 *   maps_cnt     稳定采样的 VMA 数量
 *   out_lock_off 接受时写出：锁相对 mm 的偏移（已 8 对齐）
 * 返回 GG_MLOCK_OK / GG_MLOCK_NONE / GG_MLOCK_MISALIGNED / GG_MLOCK_AMBIGUOUS。
 *
 * 规则顺序：
 *   1. val != maps_cnt 的槽忽略；
 *   2. 候选锁位 = slot.off + GG_MLOCK_MAP_COUNT_TO_LOCK，必须 8 字节对齐；
 *   3. 对齐候选恰好 1 个 -> OK；多于 1 个 -> AMBIGUOUS；
 *   4. 无候选 -> NONE；有候选但全部不对齐 -> MISALIGNED。
 */
static inline int gg_mlock_pick(const gg_mlock_slot_t *slots, int n, int maps_cnt,
                                ssize_t *out_lock_off)
{
	int aligned = 0;
	int misaligned = 0;
	ssize_t first_aligned = 0;
	int i;

	if (out_lock_off)
		*out_lock_off = 0;

	for (i = 0; i < n; i++) {
		ssize_t lock_off;

		if (slots[i].val != maps_cnt)
			continue;

		lock_off = slots[i].off + (ssize_t)GG_MLOCK_MAP_COUNT_TO_LOCK;
		if ((lock_off & (ssize_t)(GG_MLOCK_ALIGN - 1)) != 0) {
			misaligned++;
			continue;
		}
		aligned++;
		first_aligned = lock_off;
	}

	if (aligned == 1) {
		if (out_lock_off)
			*out_lock_off = first_aligned;
		return GG_MLOCK_OK;
	}
	if (aligned > 1)
		return GG_MLOCK_AMBIGUOUS;
	if (misaligned > 0)
		return GG_MLOCK_MISALIGNED;
	return GG_MLOCK_NONE;
}

#endif /* GG_MMAP_LOCK_PROBE_H_ */
