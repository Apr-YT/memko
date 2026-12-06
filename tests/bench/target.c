/* tests/bench/target.c — 精确搜索基准的常驻靶子（设备端，仅依赖 libc）
 *
 * 为什么单独一个程序：搜索耗时需要一块大小可控、内容已知、生命周期由 bench
 * 掌握的内存。itest.c 里有同类靶子，但它要和 agentd 的多个源文件一起编译；
 * 这个只要一条 NDK clang 命令，bench 也能自己拉起和杀掉。
 *
 * 用法: target <MB>
 *   分配 MB 兆匿名内存（1..1024，缺省 64），逐页 fault-in 后写入已知图案，
 *   打印 pid 后常驻。bench 按 pid attach，测完 kill。
 *
 * 图案：每页首 dword = 0x12345678；内存中点 = 0xDEADBEEF（唯一值，验命中数）。
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#define PAGE_BYTES 4096u
#define FILL_DWORD 0x12345678u
#define UNIQUE_DWORD 0xDEADBEEFu

int main(int argc, char **argv) {
    size_t mb = 64;
    if (argc > 1) {
        long v = strtol(argv[1], NULL, 10);
        if (v < 1 || v > 1024) {
            fprintf(stderr, "target: MB out of range (1..1024)\n");
            return 2;
        }
        mb = (size_t)v;
    }

    setsid(); /* 脱离 adb shell 会话，父进程退出后靶子仍存活 */

    size_t bytes = mb << 20;
    unsigned char *base = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        fprintf(stderr, "target: mmap %zu MB failed\n", mb);
        return 3;
    }

    /* 逐页写而不是 memset 一次：驱动按物理地址落盘，页未驻留时写会静默返回 0，
     * 这里保证每一页都真的 fault-in 过。 */
    for (size_t off = 0; off < bytes; off += PAGE_BYTES)
        *(volatile unsigned int *)(base + off) = FILL_DWORD;
    *(volatile unsigned int *)(base + bytes / 2) = UNIQUE_DWORD;

    /* 钉住不让 zram 换出：搜索按 pagemap 判页 absent 就直接跳过，被换出的页在
     * pagemap 里正是 absent —— 表现为命中数变少而 degraded 仍为 false 的静默漏读。
     *
     * 【2026-12-06】Android 的 RLIMIT_MEMLOCK 默认只有 64KB（root 也一样，
     * `ulimit -l` 实测 64），不先提升的话 mlock 必然失败，10/64MB 靶子的页照样
     * 被换出 —— 当天 10MB 档连续五次 hits=0、read_failed=10,485,760 就是这个，
     * 量到的根本不是驱动速度。所以先抬上限，再锁；锁不上就直接退出，
     * 让 bench 报"靶子起不来"，而不是拿一堆不可比的数字。 */
    {
        struct rlimit rl;
        rl.rlim_cur = RLIM_INFINITY;
        rl.rlim_max = RLIM_INFINITY;
        if (setrlimit(RLIMIT_MEMLOCK, &rl) != 0)
            fprintf(stderr, "target: setrlimit(RLIMIT_MEMLOCK) failed: %s\n", strerror(errno));
    }

    /* 【2026-12-06 A/B 开关】这两个宏是给"想知道某一半贡献多少"时用的，
     * 结论已落 docs/engineering/BENCH.md §3.3，默认值就是基准该用的值：
     *   TARGET_MLOCK=1        锁页。不锁的话页会被 zram 换出，命中数随机少，
     *                         量到的不是驱动速度（§3.2 那批 hits=0 的真实原因）。
     *   TARGET_NOHUGEPAGE=1   固定 4 KB 页。大页走驱动里另一条分支（没有 PTE），
     *                         混着测就分不清时间花在页表遍历还是大页路径上；
     *                         要覆盖大页分支时把它设 0 重跑。 */
#ifndef TARGET_MLOCK
#define TARGET_MLOCK 1
#endif
#ifndef TARGET_NOHUGEPAGE
#define TARGET_NOHUGEPAGE 1
#endif
#if TARGET_NOHUGEPAGE
    if (madvise(base, bytes, MADV_NOHUGEPAGE) != 0)
        fprintf(stderr, "target: madvise(NOHUGEPAGE) failed: %s\n", strerror(errno));
#endif
#if TARGET_MLOCK
    if (mlock(base, bytes) != 0) {
        fprintf(stderr, "target: mlock %zu MB failed: %s\n", mb, strerror(errno));
        return 4;
    }
#endif

    printf("%d\n", (int)getpid());
    fflush(stdout);

    for (;;)
        pause();
    return 0;
}
