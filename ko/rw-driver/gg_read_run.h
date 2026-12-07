#ifndef GG_READ_RUN_H_
#define GG_READ_RUN_H_

/* ============================================================================
 * gg_read_run.h —— 读路径连续段攒段 + 已交付前缀记账（内核 / PC 单测共用同一份）
 *
 * 背景：read_process_memory 逐页枚举目标进程内存，把"已验证在线"的连续物理页
 * 攒成段，段关闭时一次性拷回用户缓冲。本文件只装与内核 API 无关的纯状态机：
 *   - 段的并入 / 断段起新段；
 *   - 每段实际交付字节记账；
 *   - 返回值口径：从请求起点开始、连续有效的前缀字节数。
 *
 * 两类空洞（状态机据此闭合前缀，之后既不写用户缓冲也不再计数）：
 *   1. 源侧：resolve 判本页不在线（MMIO / reserved / pfn 越界）；
 *   2. 目的侧：copy 短拷，尾部重投一次后仍有剩余。
 *
 * 两条接线路径（同一状态机，两种构建形态）：
 *   - 内核（__KERNEL__）：不存函数指针。append/flush 直接调用 phy_mem_fast.h
 *     提供的 static __always_inline 直连实现，读循环里没有每页一次的间接调用；
 *   - PC 单测（__KERNEL__ 未定义）：用可编程 mock 回调驱动同一状态机，断言前缀
 *     长度与空洞后缓冲未被污染。
 *
 * 内核侧直连实现（pfn_to_online_page / x_copy_to_user）在 phy_mem_fast.h 里接。
 * 本头文件不包含任何 linux/ 头文件；__user 注解缺失时按空宏处理。
 * ==========================================================================*/

/* 内核侧 bool / size_t / unsigned long 由已包含的 linux 头文件提供；
 * PC 单测（__KERNEL__ 未定义）才补 libc 标准头。 */
#ifndef __KERNEL__
#include <stdbool.h>
#include <stddef.h>
#endif

#ifndef __user
#define __user
#endif

#ifdef __KERNEL__

/* 直连实现定义在 phy_mem_fast.h（static __always_inline）；原型先在此声明，
 * 使状态机在内核 / PC 两种构建下的调用形态保持一致。 */
static __always_inline bool gg_run_kernel_resolve(size_t phy_addr,
                                                  unsigned long *out_pfn,
                                                  const void **out_src);

static __always_inline size_t gg_run_kernel_copy(char __user *dst, const void *src,
                                                 size_t len);

#else

/* 源页解析回调：
 *   phy_addr 本页物理地址（枚举层已过 P3 / 可读判定）；
 *   out_pfn  出参：本页 pfn（virt_to_pfn 口径），供连续性比较；
 *   out_src  出参：本页线性映射源指针，供 copy 回调投递；
 * 返回 true = 在线可读；false = 源侧空洞，本页不入段。
 */
typedef bool (*gg_run_resolve_fn)(size_t phy_addr, unsigned long *out_pfn,
                                  const void **out_src, void *ctx);

/* 目的侧投递回调：把 src[0..len) 拷到 dst；返回未交付字节数（0 = 全交付）。 */
typedef size_t (*gg_run_copy_fn)(char __user *dst, const void *src, size_t len, void *ctx);

#endif /* __KERNEL__ */

typedef struct gg_read_run {
	char __user *user_buf;   /* 本次请求用户缓冲基址 */
	const void *src;         /* 段首源指针（resolve 出参） */
	size_t len;              /* 段内已攒字节数 */
	size_t user_off;         /* 段在 user_buf 中的起始偏移 */
	unsigned long last_pfn;   /* 末页 pfn */
	bool thp;                /* 段首是否 PMD 大页（pte == NULL） */
	bool active;
	size_t delivered;         /* 已确认写入 user_buf、从偏移 0 起连续有效的前缀 */
	bool dst_hole;           /* 目的侧短拷：前缀已闭合，禁止再写 / 再计 */
#ifndef __KERNEL__
	gg_run_resolve_fn resolve;
	gg_run_copy_fn copy;
	void *ctx;
#endif
} gg_read_run_t;

#ifdef __KERNEL__

static inline void gg_read_run_init(gg_read_run_t *run, char __user *user_buf)
{
	run->user_buf = user_buf;
	run->active = false;
	run->len = 0;
	run->delivered = 0;
	run->dst_hole = false;
}

#else

static inline void gg_read_run_init(gg_read_run_t *run, char __user *user_buf,
                                    gg_run_resolve_fn resolve,
                                    gg_run_copy_fn copy, void *ctx)
{
	run->user_buf = user_buf;
	run->active = false;
	run->len = 0;
	run->delivered = 0;
	run->dst_hole = false;
	run->resolve = resolve;
	run->copy = copy;
	run->ctx = ctx;
}

#endif /* __KERNEL__ */

/*
 * 把当前段一次性拷回用户；短拷只对尾部重投 1 次。
 *
 * 返回本次段内新交付字节。交付量累加到 delivered；若重投后仍短拷，置 dst_hole：
 * 前缀到此为止，调用方不得再并入后续页、不得再向用户缓冲写。
 *
 * 为什么按"实际交付前缀"记账而不是按段长：copy_to_user 短拷只保证前缀有效，
 * 段尾未交付部分在用户缓冲里是旧值 / 零值；按段长上报会把空洞当成功字节，
 * 上层（agentd 搜索）按返回值扫到空洞数据。
 */
static inline size_t gg_read_run_flush(gg_read_run_t *run)
{
	size_t delivered_seg = 0;
	size_t remaining;

	if (!run->active || run->len == 0)
		return 0;

#ifdef __KERNEL__
	remaining = gg_run_kernel_copy(run->user_buf + run->user_off, run->src, run->len);
#else
	remaining = run->copy(run->user_buf + run->user_off, run->src, run->len, run->ctx);
#endif
	delivered_seg = run->len - remaining;

	if (remaining > 0) {
		/* 尾部重投：只投未交付部分，源不重读物理页；上限 1 次。 */
#ifdef __KERNEL__
		size_t tail = gg_run_kernel_copy(run->user_buf + run->user_off + delivered_seg,
		                                 (const char *)run->src + delivered_seg, remaining);
#else
		size_t tail = run->copy(run->user_buf + run->user_off + delivered_seg,
		                        (const char *)run->src + delivered_seg, remaining, run->ctx);
#endif
		delivered_seg += remaining - tail;
		if (tail > 0)
			run->dst_hole = true;
	}

	run->delivered += delivered_seg;
	run->active = false;
	run->len = 0;
	return delivered_seg;
}

/*
 * 把一页并入段；不连续 / 类型不一致时先 flush 旧段再起新段。
 *
 * phy_addr : 本页物理地址
 * sz       : 本页本次读取字节数（<= PAGE_SIZE）
 * user_off : 本页在 user_buf 中的偏移（= 当前枚举游标）
 * thp      : 本页是否 PMD 大页（pte == NULL）
 *
 * 返回：
 *    1 = 本页已入段（或新段已起，旧段完整交付）；
 *    0 = 源侧守卫不过，本页未入段（源空洞），调用方 flush 前缀后停止枚举；
 *   -1 = 断段旧段 flush 短拷（目的空洞），前缀已闭合，调用方停止枚举。
 */
static inline int gg_read_run_append(gg_read_run_t *run, size_t phy_addr, size_t sz,
                                    size_t user_off, bool thp)
{
	unsigned long pfn;
	const void *src;

	if (run->dst_hole)
		return -1;

#ifdef __KERNEL__
	if (!gg_run_kernel_resolve(phy_addr, &pfn, &src))
#else
	if (!run->resolve(phy_addr, &pfn, &src, run->ctx))
#endif
		return 0;

	if (run->active && run->thp == thp && pfn == run->last_pfn + 1) {
		run->len += sz;
		run->last_pfn = pfn;
		return 1;
	}

	/* 断段：旧段先一次性投出去。短拷会在 flush 内置 dst_hole。 */
	gg_read_run_flush(run);
	if (run->dst_hole)
		return -1;

	run->src = src;
	run->len = sz;
	run->user_off = user_off;
	run->last_pfn = pfn;
	run->thp = thp;
	run->active = true;
	return 1;
}

/* 已确认连续有效的前缀字节数（本次 read 的返回值口径）。 */
static inline size_t gg_read_run_delivered(const gg_read_run_t *run)
{
	return run->delivered;
}

#endif /* GG_READ_RUN_H_ */
