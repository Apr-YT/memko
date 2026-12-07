/* test_mmap_lock_probe.c — mmap_lock 候选判定纯函数单测（gg_mlock_pick）
 *
 * 背景：init_mmap_lock_offset() 在编译期 mmap_lock 基准附近枚举 int 槽，把值等于
 * 稳定采样 VMA 数（map_count）的槽认作 map_count，再按字段顺序推出锁位。旧实现
 * 逐字节扫描、不校验锁位对齐、不判歧义，伪候选被当 rwsem 用，真机三次重启。
 *
 * 本测试驱动与 KO 构建同一份纯判定头（ko/rw-driver/mmap_lock_probe.h，不含 linux
 * 头文件），覆盖验收要求的三类情形并补一组歧义 / 混合噪音：
 *   ① 猜对：唯一对齐候选 -> GG_MLOCK_OK，锁位等于真值偏移；
 *   ② 猜不到：没有槽等于快照值 -> GG_MLOCK_NONE；
 *   ③ 候选不对齐：唯一候选推出的锁位非 8 对齐 -> GG_MLOCK_MISALIGNED；
 *   ④ 歧义：两个对齐候选 -> GG_MLOCK_AMBIGUOUS；
 *   ⑤ 混合：一个对齐候选 + 一个不对齐噪音 -> 唯一对齐候选接受。
 *
 * 真值（6.12 构建树 DWARF）：map_count=128, page_table_lock=132, mmap_lock=136。
 *
 * 编译（Windows MinGW / Linux gcc 通用）：
 *   gcc -O2 -Wall -I<gg> -o test_mmap_lock_probe.exe test_mmap_lock_probe.c
 */
#include "../../ko/rw-driver/mmap_lock_probe.h"

#include <stdio.h>

#define MAP_CNT 42
#define MAP_COUNT_OFF 128
#define LOCK_OFF 136

static int fails = 0;
#define CHECK(cond, msg) do { \
	if (!(cond)) { printf("FAIL: %s\n", msg); fails++; } \
	else { printf("ok  : %s\n", msg); } \
} while (0)

/* ① 猜对：唯一对齐候选被接受，锁位 = map_count + 8 = 136。 */
static void test_hit_aligned(void)
{
	gg_mlock_slot_t slots[] = {
		{ MAP_COUNT_OFF, MAP_CNT },
		{ 120, 7 },
	};
	ssize_t lock_off = 0;
	int rc = gg_mlock_pick(slots, 2, MAP_CNT, &lock_off);

	CHECK(rc == GG_MLOCK_OK, "hit: single aligned candidate accepted");
	CHECK(lock_off == LOCK_OFF, "hit: lock offset is mmap_lock offset 136");
}

/* ② 猜不到：所有槽都不等于快照值 -> NONE，输出偏移保持清零。 */
static void test_none(void)
{
	gg_mlock_slot_t slots[] = {
		{ 120, 7 },
		{ 124, 9 },
		{ 132, 0 },
	};
	ssize_t lock_off = 0;
	int rc = gg_mlock_pick(slots, 3, MAP_CNT, &lock_off);

	CHECK(rc == GG_MLOCK_NONE, "none: no slot matches maps_cnt");
	CHECK(lock_off == 0, "none: out offset left zeroed");
}

/* ③ 候选不对齐：命中槽 132（≡4 mod 8），推出锁位 140 非 8 对齐 -> 拒绝。 */
static void test_misaligned(void)
{
	gg_mlock_slot_t slots[] = { { 132, MAP_CNT } };
	ssize_t lock_off = 0;
	int rc = gg_mlock_pick(slots, 1, MAP_CNT, &lock_off);

	CHECK(rc == GG_MLOCK_MISALIGNED, "misaligned: non-8 lock offset rejected");
	CHECK(lock_off == 0, "misaligned: out offset left zeroed");
}

/* ④ 歧义：两个对齐槽都等于快照值，无法区分 -> AMBIGUOUS。 */
static void test_ambiguous(void)
{
	gg_mlock_slot_t slots[] = {
		{ 128, MAP_CNT },
		{ 256, MAP_CNT },
	};
	ssize_t lock_off = 0;
	int rc = gg_mlock_pick(slots, 2, MAP_CNT, &lock_off);

	CHECK(rc == GG_MLOCK_AMBIGUOUS, "ambiguous: two aligned candidates rejected");
}

/* ⑤ 混合：一个对齐候选 + 一个不对齐噪音候选，对齐候选唯一 -> 接受。 */
static void test_unique_aligned_beats_misaligned(void)
{
	gg_mlock_slot_t slots[] = {
		{ 132, MAP_CNT },
		{ MAP_COUNT_OFF, MAP_CNT },
	};
	ssize_t lock_off = 0;
	int rc = gg_mlock_pick(slots, 2, MAP_CNT, &lock_off);

	CHECK(rc == GG_MLOCK_OK, "mixed: unique aligned candidate accepted");
	CHECK(lock_off == LOCK_OFF, "mixed: aligned lock offset kept");
}

int main(void)
{
	test_hit_aligned();
	test_none();
	test_misaligned();
	test_ambiguous();
	test_unique_aligned_beats_misaligned();

	printf(fails ? "\n== FAILED: %d ==\n" : "\n== ALL PASS ==\n", fails);
	return fails ? 1 : 0;
}
