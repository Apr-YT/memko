/* test_read_run.c — 读路径连续段状态机单测（gg_read_run.h）
 *
 * 背景：read_process_memory 把逐页验过在线的物理页攒成段，段关闭时一次性拷回
 * 用户缓冲。返回值口径必须是「从请求起点开始、连续有效的前缀字节数」：
 *   - 源侧守卫不过（页不在线）→ 该页是空洞，前缀到此为止；
 *   - 目的侧 copy 短拷（含尾部重投仍失败）→ 只按实际交付前缀记账。
 * 空洞之后既不得再写用户缓冲，也不得再计入返回。
 *
 * 本测试用可编程 mock 驱动与内核同一份状态机（gg_read_run.h 不含 linux 头文件），
 * 断言两条硬指标：
 *   ① 返回值 == 缓冲内实际有效前缀长度（前缀逐字节比对源镜像）；
 *   ② 空洞之后的缓冲内容未被污染（哨兵 0xA5 保持不变）。
 *
 * 编译（Windows MinGW / Linux gcc 通用）：
 *   gcc -O2 -Wall -I<gg> -o test_read_run.exe test_read_run.c
 */
#include "../../ko/rw-driver/gg_read_run.h"

#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>

#define MOCK_PAGES 16
#define MOCK_BUF   (64u * 1024u)
#define MOCK_PAGE  4096u

typedef struct {
	size_t phy;
	size_t sz;
	bool online;
	unsigned long pfn;
	bool thp;
} page_desc_t;

static page_desc_t g_pages[MOCK_PAGES];
static int g_page_n;

static uint8_t g_src[MOCK_BUF];  /* 源镜像：每页填可识别模式字节 */
static uint8_t g_dst[MOCK_BUF];  /* 目的缓冲：初始哨兵 0xA5，用于查污染 */

static size_t g_short_copy;  /* >0：首次 copy 只交付这么多字节；0 = 全交付 */
static int g_copy_seq;        /* copy 调用序号：偶数=段首投，奇数=尾部重投 */
static bool g_last_dst_hole;

static int fails = 0;
#define CHECK(cond, msg) do { \
	if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } \
	else { printf("ok  : %s\n", msg); } \
} while (0)

static void reset_scenario(void)
{
	memset(g_src, 0, sizeof(g_src));
	memset(g_dst, 0xA5, sizeof(g_dst));
	g_page_n = 0;
	g_short_copy = 0;
	g_copy_seq = 0;
	g_last_dst_hole = false;
}

static void add_page(size_t phy, size_t sz, bool online, unsigned long pfn, bool thp)
{
	page_desc_t *p = &g_pages[g_page_n++];
	p->phy = phy;
	p->sz = sz;
	p->online = online;
	p->pfn = pfn;
	p->thp = thp;
}

/* 源页解析 mock：按 phy 查表，回传在线状态 / pfn / 源指针。 */
static bool mock_resolve(size_t phy, unsigned long *out_pfn,
                        const void **out_src, void *ctx)
{
	(void)ctx;
	for (int i = 0; i < g_page_n; i++) {
		if (g_pages[i].phy != phy)
			continue;
		if (!g_pages[i].online)
			return false;
		*out_pfn = g_pages[i].pfn;
		*out_src = g_src + (size_t)i * MOCK_PAGE;
		return true;
	}
	return false;
}

/* 目的侧投递 mock：返回未交付字节数。重投（奇数序号）一字节都不再交付，
 * 模拟真机尾部重投仍短拷；首次交付量由 g_short_copy 可编程。 */
static size_t mock_copy(char __user *dst, const void *src, size_t len, void *ctx)
{
	bool retry = (g_copy_seq & 1) == 1;
	g_copy_seq++;
	(void)ctx;

	if (retry)
		return len;  /* 重投失败：剩余字节全部未交付 */
	if (g_short_copy == 0) {
		memcpy(dst, src, len);
		return 0;
	}
	size_t take = g_short_copy < len ? g_short_copy : len;
	memcpy(dst, src, take);
	return len - take;
}

/* 镜像 rw_driver.c 读循环的收敛规则：append 返回 0/-1 即闭合前缀停止枚举。 */
static size_t run_request(void)
{
	gg_read_run_t run;
	gg_read_run_init(&run, (char __user *)g_dst, mock_resolve, mock_copy, NULL);
	size_t read_size = 0;

	for (int i = 0; i < g_page_n; i++) {
		int ar = gg_read_run_append(&run, g_pages[i].phy, g_pages[i].sz,
		                            read_size, g_pages[i].thp);
		if (ar == 0) {
			gg_read_run_flush(&run);
			break;
		}
		if (ar < 0)
			break;
		read_size += g_pages[i].sz;
	}
	gg_read_run_flush(&run);
	g_last_dst_hole = run.dst_hole;
	return gg_read_run_delivered(&run);
}

/* 哨兵检查：got 之后的缓冲必须仍是 0xA5（空洞后不得有写入）。 */
static int tail_clean(size_t got)
{
	for (size_t i = got; i < sizeof(g_dst); i++) {
		if (g_dst[i] != 0xA5)
			return 0;
	}
	return 1;
}

int main(void)
{
	/* A：无空洞，三段连续页。返回值必须与枚举长度完全一致（不许少报）。 */
	reset_scenario();
	add_page(0x1000, 0x1000, true, 100, false);
	add_page(0x2000, 0x1000, true, 101, false);
	add_page(0x3000, 0x0400, true, 102, false);
	{
		size_t got = run_request();
		CHECK(got == 0x2400, "A: no-hole returns full enumerated length");
		CHECK(memcmp(g_dst, g_src, got) == 0, "A: valid prefix matches source");
		CHECK(tail_clean(got), "A: tail buffer unpolluted");
	}

	/* B：源侧空洞在第二页。P3 在线也不得写入；返回值只算 P1 前缀。 */
	reset_scenario();
	add_page(0x1000, 0x1000, true, 100, false);
	add_page(0x2000, 0x1000, false, 101, false);
	add_page(0x3000, 0x1000, true, 102, false);
	{
		size_t got = run_request();
		CHECK(got == 0x1000, "B: source hole closes after first valid prefix");
		CHECK(memcmp(g_dst, g_src, got) == 0, "B: valid prefix matches source");
		CHECK(tail_clean(got), "B: post-hole buffer unpolluted (later page not written)");
	}

	/* C：目的侧短拷，尾部重投仍失败。段长 0x2000，首次只交付 0x300。 */
	reset_scenario();
	add_page(0x1000, 0x1000, true, 200, false);
	add_page(0x2000, 0x1000, true, 201, false);
	g_short_copy = 0x300;
	{
		size_t got = run_request();
		CHECK(got == 0x300, "C: short-copy reports delivered prefix only");
		CHECK(memcmp(g_dst, g_src, got) == 0, "C: delivered prefix matches source");
		CHECK(tail_clean(got), "C: post-hole buffer unpolluted");
		CHECK(g_last_dst_hole, "C: destination hole flagged, prefix closed");
	}

	/* D：合法断段（pfn 不连续），两段都完整交付；不得误判为空洞。 */
	reset_scenario();
	add_page(0x1000, 0x1000, true, 300, false);
	add_page(0x2000, 0x1000, true, 302, false);
	{
		size_t got = run_request();
		CHECK(got == 0x2000, "D: clean continuity break delivers both segments");
		CHECK(memcmp(g_dst, g_src, got) == 0, "D: valid prefix matches source");
		CHECK(tail_clean(got), "D: tail buffer unpolluted");
		CHECK(!g_last_dst_hole, "D: clean break does not flag destination hole");
	}

	/* E：首页即不可读。返回 0，缓冲一字节不写。 */
	reset_scenario();
	add_page(0x1000, 0x1000, false, 400, false);
	{
		size_t got = run_request();
		CHECK(got == 0, "E: first page hole returns zero");
		CHECK(tail_clean(got), "E: buffer untouched");
	}

	printf(fails ? "\n== FAILED: %d ==\n" : "\n== ALL PASS ==\n", fails);
	return fails ? 1 : 0;
}
