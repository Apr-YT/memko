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
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>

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
     * root 下 RLIMIT_MEMLOCK 一般够用；失败不致命，但要让调用方看见。 */
    if (mlock(base, bytes) != 0)
        fprintf(stderr, "target: mlock %zu MB failed, pages may be swapped out\n", mb);

    printf("%d\n", (int)getpid());
    fflush(stdout);

    for (;;)
        pause();
    return 0;
}
