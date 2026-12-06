/* freeze.h — 冻结注册表与循环线程 */
#ifndef GG_AGENTD_FREEZE_H
#define GG_AGENTD_FREEZE_H

#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>
#include <sys/types.h>
#include "driver.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GG_FREEZE_MAX 256
#define GG_FREEZE_INTERVAL_MS 100
/* 轮间等待不轮询：线程在 cond 上做 100ms 定时等待，freeze_stop 广播把它立刻唤醒。
 * （原来 usleep 整睡 100ms，stop 的 join 要等它睡醒：detach / 换目标多等一个间隔。） */
/* 一次合并写最多携带的字节数。上限取自「全部 256 条都是 8 字节且全部相邻」
 * 这一极端情形，所以缓冲永远够用，不需要动态分配。 */
#define GG_FREEZE_RUN_MAX (GG_FREEZE_MAX * 8u)
/* freeze_plan_runs 给非 active 条目的段号 */
#define GG_FREEZE_RUN_NONE 0xffffu

typedef struct gg_freeze_entry {
    uint64_t addr;
    uint8_t value[8];
    uint8_t size;
    int active;
    int last_err; /* 最近一次写入错误号 */
} gg_freeze_entry_t;

typedef struct memko_freeze {
    gg_driver_t *drv;
    pid_t pid;
    /* attach 时目标的 starttime（见 process_starttime）。循环线程每轮比对，
     * 不等就说明 pid 已被复用 —— 必须立刻停写，否则会持续改写一个无关进程。 */
    uint64_t pid_starttime;
    gg_freeze_entry_t entries[GG_FREEZE_MAX];
    size_t count;
    _Atomic int
        running;        /* 跨线程可见性: freeze_loop 轮询、freeze_stop 置 0，用原子读避免数据竞争 */
    int thread_started; /* 线程确实创建成功才允许 join —— 否则会 join 一个未初始化的 pthread_t */
    void *mtx;          /* pthread_mutex_t* */
    void *thread;       /* pthread_t* */
    void *cond;         /* pthread_cond_t*（CLOCK_MONOTONIC）：轮间定时等待，stop 时广播唤醒 */
} gg_freeze_t;

int freeze_init(gg_freeze_t *f, gg_driver_t *drv);
int freeze_start(gg_freeze_t *f, pid_t pid); /* 启动循环线程 */
void freeze_stop(gg_freeze_t *f);            /* 停止线程并清空 */
int freeze_add(gg_freeze_t *f, uint64_t addr, const void *value, size_t size);
int freeze_remove(gg_freeze_t *f, uint64_t addr); /* 移除单条 */
void freeze_clear(gg_freeze_t *f);
size_t freeze_count(gg_freeze_t *f);

/* ---- 写回合并 ----------------------------------------------------------
 *
 * 循环线程原来对每条冻结项各发一次 driver_write：满载 256 条 × 每 100ms 一轮
 * = 2560 次 ioctl/秒，每次都要走 33B 头与页表遍历，并且与搜索共用 rwproc_mtx，
 * 互相拖慢。实际上一次冻结表里大量条目是相邻的（同一结构体的几个字段、
 * 连续数组元素），把它们拼成一段只写一次，ioctl 数按「连续段数」而不是
 * 「条目数」计。
 *
 * 合并有一条不可破的语义：条目按插入顺序写，后加的覆盖先加的。所以只有
 * 「地址严格衔接」的相邻条目才能并入同一段；地址重叠（同址或交叉）的条目
 * 必须单独成段并保持在原顺序，否则合并后谁覆盖谁就变了。
 *
 * 两个函数都是纯函数，不碰驱动：plan 决定怎么分段，apply 把一次写的结果
 * 回填到段内每一条。分开是为了单测能在没有驱动的宿主上验证分段与回填。
 */

/* 按 entries 的插入顺序切分连续段。只看 active 条目。
 * run_addr[] / run_len[] / run_of[] 由调用方提供，长度至少 count（或 GG_FREEZE_MAX）。
 * run_of[i] = 条目 i 的段号，非 active 为 GG_FREEZE_RUN_NONE。返回段数。 */
size_t freeze_plan_runs(const gg_freeze_entry_t *entries, size_t count, size_t max_run,
                        uint64_t *run_addr, uint16_t *run_len, uint16_t *run_of);

/* 把段 run 的一次 driver_write 结果回填到段内各条目。
 * r < 0：整段失败，err 为 errno（ESRCH 表示进程退出，条目停写）；
 * 0 <= r < len：短写，只有区间完全落在 [0, r) 内的条目算成功，其余记 EIO；
 * r == len：全部成功。 */
void freeze_apply_write_result(gg_freeze_entry_t *entries, size_t count, const uint16_t *run_of,
                               uint16_t run, ssize_t r, int err);

/* ---- 冻结表持久化（agentd 重启后恢复冻结）----
 *
 * 序列化格式（value 为 size 字节的 hex，寄存器字节序即存储字节序）：
 *   {"count":N,"entries":[{"addr":"0x..","size":n,"active":0|1,"value":"0x.."}]}
 *
 * serialize：手工拼接（条目结构定长，hex 无转义问题）；空表返回 NULL。
 * deserialize：全或无 —— 任一条目非法（size 不在 1..8 / count 超
 * GG_FREEZE_MAX / 字段缺失）则原表原样保留并返回 -1；全部合法才在
 * **同一把锁内**替换注册表（循环线程可能正在跑，逐条 add 会露出
 * 半旧半新的中间态）。active 保留，last_err 清零。
 * 返回条目数；-1 = 解析/校验失败。 */
char *freeze_serialize(const gg_freeze_t *f);
int64_t freeze_deserialize(gg_freeze_t *f, const char *json_text);

#ifdef __cplusplus
}
#endif

#endif /* GG_AGENTD_FREEZE_H */
