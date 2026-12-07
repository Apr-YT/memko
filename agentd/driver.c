/* driver.c — 内核驱动抽象层
 *
 * 只有一种后端：KO 系（rw-driver / brk-driver，insmod 加载），两个模块各一个 /proc 节点。
 * 通信是 read(fd, [33B 头][payload])，读内存/写内存/取句柄全走这条；
 * 装得上就升级成匿名 inode 通道（ioctl），绕开 proc 文件面。
 *
 * 版本族容错：文件名里的内核版本按族匹配（6.12.*），同族补丁任意可加载。
 * 协议细节见 docs/engineering/PROTOCOL.md。
 */
#define _GNU_SOURCE

#include "driver.h"

/* 日志（main.c 定义，非 static；写 --log 文件，失败时静默） */
void log_msg(const char *fmt, ...);
#include "ko_version.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) || defined(__ANDROID__)
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#endif

static int64_t drv_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void set_err(gg_driver_t *d, const char *msg) {
    snprintf(d->last_error, sizeof(d->last_error), "%s", msg ? msg : "");
    d->last_error_at = drv_now_ms();
}

/* 成功路径清空错误：一次失败后只要有成功调用，就说明通道是好的，
 * 别让旧错误继续挂在 kernel_status 里误导排查。需要跨成功保留的调用方
 * 自己 save/restore（如 rwproc_attach 的 mem_err）。 */
static void clear_err(gg_driver_t *d) {
    d->last_error[0] = 0;
    d->last_error_at = 0;
    __atomic_store_n(&d->chan_fail_streak, 0, __ATOMIC_RELAXED);
}

/* 连续多少次"通道级"失败就判通道死了。
 *
 * 为什么不是一次：搜索是多线程的，进程在搜索途中退出、某页刚好被回收，都会让
 * 批里个别命令拿到 EINVAL/ESRCH —— 那说明通道还在回话，只是这笔业务不成立。
 * 为什么不是很多次：真断的时候每条命令都失败，3 次足够在 5s 轮询周期内翻状态，
 * 又不至于让用户对着"状态正常但读不到"发呆太久。 */
#define GG_CHAN_FAIL_STREAK_MAX 3

/* 这些 errno 说明"fd / 内核线程已经不可用"，不是业务错误：
 *   EBADF   fd 被关或指向已死 inode（KO 卸载/重载后最常见）
 *   ENODEV  节点背后设备没了
 *   ENOTTY  ioctl 不认识这个 fd（换模块后 fd 串台）
 *   EIO     驱动侧读写失败
 *   ENXIO   设备号无对应设备
 *   ETIMEDOUT 共享环提交超时（内核线程没在预算内回话）
 * 反例：ESRCH（进程已退出）、EINVAL（参数/地址非法）、EFAULT（地址不可读）、
 * ENOSPC（结果缓冲不够）、EPERM —— 这些通道活得好好的，只该报错不该判死。 */
static int is_channel_errno(int e) {
    switch (e) {
    case EBADF:
    case ENODEV:
    case ENOTTY:
    case EIO:
    case ENXIO:
    case ETIMEDOUT:
        return 1;
    default:
        return 0;
    }
}

/* 记一次失败；连续通道级失败达阈值就把 state 翻成 ST_UNAVAILABLE。
 *
 * ⚠️ 这里只写 state，不调 driver_reconnect：调用点持着 g_rwproc_mtx（通常还有
 * g_eng.mtx），而重连要拿 g_eng.mtx 并换 fd。翻状态后由 main.c 的
 * driver_retry_loop 在自己线程里走同一条 driver_reconnect 路径。
 * ⚠️ 只在 state 已经是 ST_DRIVER 时翻一次，避免降级期间每条命令刷一行日志。 */
static void note_chan_failure(gg_driver_t *d, int e) {
    if (!is_channel_errno(e)) {
        /* 能拿到业务错误，说明内核确实回话了 —— 通道是好的，别让历史失败继续累计 */
        __atomic_store_n(&d->chan_fail_streak, 0, __ATOMIC_RELAXED);
        return;
    }
    int n = __atomic_add_fetch(&d->chan_fail_streak, 1, __ATOMIC_RELAXED);
    if (n < GG_CHAN_FAIL_STREAK_MAX) return;
    if (__atomic_load_n(&d->state, __ATOMIC_RELAXED) != ST_DRIVER) return;
    __atomic_store_n(&d->state, ST_UNAVAILABLE, __ATOMIC_RELAXED);
    log_msg("driver channel: %d 连续通道级失败 (errno=%d %s) — 判为 UNAVAILABLE, "
            "交给重连线程",
            n, e, strerror(e));
}

/* ---------- KO 后端（proc read，33B 头协议） ----------
 *   read(fd, buf, 33 + size)：
 *     buf[0..32] 是 packed 头 {cmd, p1, p2, p3, buf_size}
 *     返回值 = 结果长度，负值 = -errno
 *     读内存：数据回写在 buf+33；OPEN_PROCESS / INST_HWBP：句柄回写 buf+33
 *   引擎所有操作在 g_eng.mtx 下串行，静态缓冲安全。 */

/* init_device_info（与上游 packed 结构一致, sizeof 1053） */
typedef struct __attribute__((packed)) rwproc_init_info {
    int pid;
    int tgid;
    char my_name[17];
    char my_auxv[1024];
    int my_auxv_size;
} rwproc_init_info_t;

#define RWPROC_HDR_SZ 33
#define RWPROC_MAX_IO (256u << 10) /* 单次读写上限 256KB（= GG_SEARCH_CHUNK） */

/* 协议尺寸编译期校验（与上游 packed 结构一致, 错位会毁掉整条通道） */
_Static_assert(sizeof(rwproc_request_t) == 33, "rwproc request header must be 33 bytes");
_Static_assert(sizeof(rwproc_hwbp_hit_item_t) == 312, "rwproc HWBP_HIT_ITEM must be 312 bytes");
_Static_assert(sizeof(rwproc_init_info_t) == 1053, "rwproc init_device_info must be 1053 bytes");
_Static_assert(sizeof(rwproc_hwbp_regs_t) == 288, "rwproc my_user_pt_regs must be 288 bytes");

static uint8_t g_rwproc_buf[RWPROC_HDR_SZ + RWPROC_MAX_IO];

/* ⚠️ g_rwproc_buf 是进程级共享缓冲，三个调用方并发：搜索线程池（N 线程并行
 * driver_read）、冻结线程（独立，只持 f->mtx）、主线程 handler（在 g_eng.mtx 内）。
 * 只有 handler 之间串行。写入请求 → read → 拷出必须同一临界区，否则结果会被
 * 别的线程的下一次请求覆盖：表现为读到别的地址、句柄错位、命中值对不上。
 * 这把锁不是性能优化点，删了就是数据破坏。 */
static pthread_mutex_t g_rwproc_mtx = PTHREAD_MUTEX_INITIALIZER;

/* ---------- 共享内存控制环（对端 ko/.../anon_ring.h） ----------
 * 协议必须与内核逐字节一致，改一边同步另一边，否则 mmap 成功但 magic 校验
 * 不过，自动回落 ioctl —— 功能不坏，环白开。
 *
 * 它省的是足迹不是速度：ioctl 路径本来也只 copy 33 字节头，payload 一直在用户
 * 缓冲直接读写。上环后数据面不再产生 ioctl 系统调用。 */
#define GG_RING_MAGIC 0x31474E52u /* "RNG1" */
#define GG_RING_VERSION 1u
#define GG_RING_SLOT_OFF 4096u /* 头独占第一页，必须与驱动 RING_SLOT_OFF 一致 */
#define GG_RING_ST_STOPPED 2u  /* 驱动侧线程已停（存活期协议，见 anon_ring.h） */

/* 忙等上限（迭代次数）。ARM64 单次 yield ~10ns，2 万次约 200us，
 * 覆盖一次物理内存读（实测 69us/页）还有余量。超过就转 nanosleep：
 * 搜索这类秒级命令不该把 CPU 烧在自旋上。 */
#define GG_RING_SPIN_MAX 20000u
#define GG_RING_TIMEOUT_MS 10000

typedef struct __attribute__((aligned(8))) gg_ring_hdr {
    uint32_t magic;
    uint32_t version;
    uint32_t slot_off;
    uint32_t ring_size;
    uint64_t req_seq;  /* 我方写（release） */
    uint64_t done_seq; /* 驱动写（release） */
    int64_t result;
    int32_t err; /* 驱动侧写的正 errno */
    uint32_t state;
    uint8_t pad[16];
} gg_ring_hdr_t;

_Static_assert(sizeof(gg_ring_hdr_t) == 64, "ring header must be 64 bytes");

static void rwproc_ring_setup(gg_driver_t *d);
static void rwproc_ring_destroy(gg_driver_t *d);

/* 提交一笔环请求并等结果。返回：>=0 = 驱动回写的字节数；-1 = 驱动报 errno；
 * -2 = 环已不可信（超时/驱动线程已停）——调用方必须拆环回落 ioctl，
 * 不能复用：见 call_ex 里 -2 分支的说明。 */
static ssize_t rwproc_ring_submit(gg_driver_t *d, char cmd, uint64_t p1, uint64_t p2, uint64_t p3,
                                  const void *data, size_t data_size) {
    gg_ring_hdr_t *h = (gg_ring_hdr_t *)d->rwproc_ring;
    /* 用常量而不是 h->slot_off：共享页里的字段不可信，setup 校验过一次就够了 */
    uint8_t *slot = (uint8_t *)h + GG_RING_SLOT_OFF;
    rwproc_request_t req;
    uint64_t seq;
    unsigned spins = 0;
    struct timespec t0, now;

    /* 序列号以 done+1 为基准，不用本地自增：上一轮可能已超时被放弃，
     * 只有驱动实际完成的进度才是可靠基准，否则两边会永久错位。 */
    seq = __atomic_load_n(&h->done_seq, __ATOMIC_ACQUIRE) + 1;

    memset(&req, 0, sizeof(req));
    req.cmd = cmd;
    req.param1 = p1;
    req.param2 = p2;
    req.param3 = p3;
    req.buf_size = data_size;
    memcpy(slot, &req, sizeof(req));
    if (data && data_size) memcpy(slot + RWPROC_HDR_SZ, data, data_size);

    __atomic_store_n(&h->req_seq, seq, __ATOMIC_RELEASE);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        if (__atomic_load_n(&h->done_seq, __ATOMIC_ACQUIRE) == seq) break;
        if (spins < GG_RING_SPIN_MAX) {
            spins++;
#if defined(__aarch64__)
            __asm__ __volatile__("yield" ::: "memory");
#else
            __asm__ __volatile__("" ::: "memory");
#endif
            continue;
        }
        /* 退避阶段才取时间：忙等路径上每轮读时钟会把 vDSO 开销叠进延迟 */
        {
            struct timespec ts;
            ts.tv_sec = 0;
            ts.tv_nsec = 20 * 1000 * 1000;
            nanosleep(&ts, NULL);
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - t0.tv_sec) * 1000 + (now.tv_nsec - t0.tv_nsec) / 1000000 >=
            GG_RING_TIMEOUT_MS) {
            snprintf(d->last_error, sizeof(d->last_error),
                     "ring(cmd=%d) timeout after %d ms — 驱动侧线程已停？"
                     "（fd 是否在 munmap 之前就 close 了）",
                     (int)cmd, GG_RING_TIMEOUT_MS);
            return -2;
        }
        /* 线程已停（vm_close 已跑）：共享页没人处理，等下去只会白等 10s。
         * 与超时同路径处理（-2 = 环已不可信，调用方拆环回落）。 */
        if (__atomic_load_n(&h->state, __ATOMIC_RELAXED) == GG_RING_ST_STOPPED) {
            snprintf(d->last_error, sizeof(d->last_error),
                     "ring(cmd=%d) driver thread stopped — 环已失效", (int)cmd);
            return -2;
        }
    }

    if (h->err) {
        errno = h->err;
        snprintf(d->last_error, sizeof(d->last_error), "ring(cmd=%d) failed: %s", (int)cmd,
                 strerror(h->err));
        return -1;
    }
    return (ssize_t)h->result;
}

/* 在匿名 fd 上建环。任何一步失败都只记日志并保持 ioctl 路径 ——
 * 环是可选的数据面，通道可用性不该依赖它。 */
static void rwproc_ring_setup(gg_driver_t *d) {
    size_t size;
    void *p;
    gg_ring_hdr_t *h;

    if (!g_ring_enabled || d->rwproc_anon_fd < 0) return;

    /* attach 重入（重连）时环形同旧 fd，旧环的线程已经不在服务新 fd，
     * 直接舍弃重建；不这么做会泄漏一块映射并让旧 fd 的环继续占着槽位。 */
    if (d->rwproc_ring) rwproc_ring_destroy(d);

    /* payload 区按单次读写上限开；更大的命令（maps 全量列表）回落 ioctl */
    size = GG_RING_SLOT_OFF + RWPROC_HDR_SZ + RWPROC_MAX_IO;
    size = (size + 4095u) & ~(size_t)4095u;

    p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, d->rwproc_anon_fd, 0);
    if (p == MAP_FAILED) {
        log_msg("ring: mmap failed: %s (fallback to ioctl)", strerror(errno));
        return;
    }

    h = (gg_ring_hdr_t *)p;
    if (h->magic != GG_RING_MAGIC || h->version != GG_RING_VERSION ||
        h->slot_off != GG_RING_SLOT_OFF) {
        /* 最常见原因：驱动没编 CONFIG_ANON_RING（没有 .mmap，拿到的是全零页），
         * 或两边协议版本不同步。 */
        log_msg("ring: header mismatch (magic=%08x ver=%u slot=%u) — "
                "驱动是否没编 CONFIG_ANON_RING？fallback to ioctl",
                h->magic, h->version, h->slot_off);
        munmap(p, size);
        return;
    }

    d->rwproc_ring = p;
    d->rwproc_ring_size = size;
    log_msg("ring ready: %zu bytes (payload %zu) — ioctl 已从数据面移除", size,
            size - GG_RING_SLOT_OFF - RWPROC_HDR_SZ);
}

/* 先 munmap 再 close(fd)。驱动侧 munmap 走 vm_close 释放共享页、close 走
 * release 停 kthread，两条路径都幂等，顺序不影响安全；反过来先 close 会让
 * 环线程先停，munmap 时只是释放一块没人处理的页。 */
static void rwproc_ring_destroy(gg_driver_t *d) {
    if (!d->rwproc_ring) return;
    munmap(d->rwproc_ring, d->rwproc_ring_size);
    d->rwproc_ring = NULL;
    d->rwproc_ring_size = 0;
}

/* 通用调用：往节点 fd 发一个请求。data 为 buf+33 的数据（可 NULL）。
 * 成功返回 read() 结果（>=0），失败返回 -1 并置 last_error。
 *
 * resp_cap：期望内核回写 buf+33 的最大字节数，决定 read() 的 count。它不等于
 *   请求负载长度 —— OPEN_PROCESS 只发 33 字节头却要收回 8 字节句柄，count 给少了
 *   内核写不进去，后面 memcpy 拿到的是上一次的残留。
 *
 * out/out_cap：结果拷出目标，在锁内完成。r>0 拷 r 字节；r==0（OPEN_PROCESS /
 *   INST_HWBP / HIT_COUNT 这类不报长度的命令）拷 out_cap 字节。r>out_cap 判失败
 *   不截断 —— 截断会把驱动异常伪装成"部分成功"。 */
static ssize_t rwproc_call_ex(gg_driver_t *d, int fd, char cmd, uint64_t p1, uint64_t p2,
                              uint64_t p3, const void *data, size_t data_size, size_t resp_cap,
                              void *out, size_t out_cap) {
    if (fd < 0) {
        set_err(d, "rwproc node not open");
        return -1;
    }
    /* 内存模块若有匿名通道，命令改走 ioctl —— 只对 mem fd 生效，
     * 断点模块（rwproc_bp_fd）仍走 proc read，两个 fd 不能混用。 */
    /* 两个模块各有一个匿名 fd，按 fd 归属取同一个：写成 use_anon 会让断点模块
     * 拿到内存模块的 fd（GET_NUM_BRPS 回 -14 就是这么来的）。 */
    int anon_fd = -1;
    if (fd >= 0) {
        if (d->rwproc_anon_fd >= 0 && fd == d->rwproc_anon_fd)
            anon_fd = d->rwproc_anon_fd;
        else if (d->rwproc_bp_anon_fd >= 0 && fd == d->rwproc_bp_anon_fd)
            anon_fd = d->rwproc_bp_anon_fd;
    }
    int use_anon = (anon_fd >= 0);
    if (use_anon) fd = anon_fd;
    if (data_size > RWPROC_MAX_IO) {
        snprintf(d->last_error, sizeof(d->last_error), "rwproc request too large: %zu", data_size);
        return -1;
    }
    if (resp_cap > RWPROC_MAX_IO) resp_cap = RWPROC_MAX_IO;
    size_t rd = RWPROC_HDR_SZ + (resp_cap > data_size ? resp_cap : data_size);
    ssize_t r;
    pthread_mutex_lock(&g_rwproc_mtx);

    /* 结果源：环路径在共享页 payload 区，其余在 g_rwproc_buf+33。环只服务内存
     * 模块，装不下的请求自动回落；payload 区按 RWPROC_MAX_IO 开。
     *
     * ★必须用 anon_fd == d->rwproc_anon_fd 判归属，不能用 use_anon ——
     * 断点模块 use_anon 也为真，那样 bp 命令会发到内存模块的环上，而两套命令码
     * 语义完全不同（BC_OPEN_PROCESS=2 vs MC_INIT_DEVICE_INFO=3）。 */
    const uint8_t *res_src = g_rwproc_buf + RWPROC_HDR_SZ;
    /* 尺寸不用再判：data_size 在函数入口已挡掉 >RWPROC_MAX_IO，resp_cap 上面
     * 已 clamp 到同一个上限，而环的 payload 区正是按 RWPROC_MAX_IO 开的。 */
    int use_ring = (anon_fd >= 0 && anon_fd == d->rwproc_anon_fd && d->rwproc_ring);

    errno = 0;
    if (use_ring) {
        /* 请求与结果都在共享页上，g_rwproc_buf 完全不参与 —— 也就没有那
         * 256KB 的 memset。 */
        r = rwproc_ring_submit(d, cmd, p1, p2, p3, data, data_size);
        if (r == -2) {
            /* 环已不可信：内核线程可能还在处理超时那笔，复用会在同一 seq 上拿到
             * 旧命令的结果。munmap 走驱动 vm_close → kthread_stop，阻塞到旧请求做完
             * （有界），之后本进程内全部回落 ioctl。 */
            rwproc_ring_destroy(d);
            log_msg("ring: stalled (%s) — 已拆除, 数据面回落 ioctl", d->last_error);
        }
        if (r >= 0) res_src = (const uint8_t *)d->rwproc_ring + GG_RING_SLOT_OFF + RWPROC_HDR_SZ;
    } else {
        rwproc_request_t *req = (rwproc_request_t *)g_rwproc_buf;
        /* 清到 rd：残留数据会被误当成内核回写的结果 */
        memset(g_rwproc_buf, 0, rd);
        req->cmd = cmd;
        req->param1 = p1;
        req->param2 = p2;
        req->param3 = p3;
        req->buf_size = data_size;
        if (data && data_size) memcpy(g_rwproc_buf + RWPROC_HDR_SZ, data, data_size);
        if (use_anon) {
            /* 匿名通道：arg 指向 [33B 头][payload]，语义与 proc read() 一致，只换
             * 系统调用。cmd 传本次可用的缓冲区总长 rd，不是固定 33 —— 驱动用它做
             * buf_size > size-头 的回绕比较，传死 33 会让带 payload 的命令直接 -EINVAL。 */
            r = ioctl(anon_fd, (unsigned long)rd, g_rwproc_buf);
        } else {
            r = read(fd, g_rwproc_buf, rd);
        }
    }
    if (r < 0) {
        /* ring 的失败原因由 submit 写（超时/errno 文案更具体），别被通用文案盖掉 */
        if (!use_ring) {
            snprintf(d->last_error, sizeof(d->last_error), "rwproc %s(cmd=%d) failed: %s",
                     use_anon ? "ioctl" : "read", (int)cmd, strerror(errno));
        }
        d->last_error_at = drv_now_ms();
        /* 诊断日志：失败罕见，打 fd 归属便于定位 cmd=N 是哪个模块、哪条命令
         * （2026-11-28 查 cmd=5 ENOSPC 时加，留作常驻诊断）。 */
        {
            const char *k = "?";
            if (fd == d->rwproc_mem_fd)
                k = "mem-proc";
            else if (fd == d->rwproc_anon_fd)
                k = "mem-anon";
            else if (fd == d->rwproc_bp_fd)
                k = "bp-proc";
            else if (fd == d->rwproc_bp_anon_fd)
                k = "bp-anon";
            log_msg("rwproc call failed: fd=%d(%s) cmd=%d %s errno=%d (%s) ring=%d", fd, k,
                    (int)cmd, use_anon ? "ioctl" : "read", errno, strerror(errno),
                    use_ring ? 1 : 0);
        }
        /* 运行期通道可能被外部弄断（KO 卸载/重载、fd 指向已死 inode），而旧实现
         * 只在启动时看一次 state —— 之后每条命令都失败，界面却一直显示正常。
         * 连续通道级失败会让 state 翻 UNAVAILABLE，重连线程随后接管。 */
        note_chan_failure(d, errno);
        pthread_mutex_unlock(&g_rwproc_mtx);
        return -1;
    }
    if (out) {
        /* n 的语义是「内核回写了多少字节」，只对回写类命令成立。
         *
         * 少数命令返回的是标量本身（典型 MC_ANON_GET_FD 直接回 fd 号）：fd=12 而
         * out_cap=4 会误报 "result overflow"，文案指不到真因。这类命令必须走
         * rwproc_call()（out=NULL，返回值即标量）。护栏 tests/unit/check_scalar_cmd.py
         * 会扫本文件的调用点，新命令记得加进那边的 SCALAR_CMDS。 */
        size_t n = (r > 0) ? (size_t)r : out_cap;
        if (n > out_cap) {
            snprintf(d->last_error, sizeof(d->last_error),
                     "rwproc result overflow: got %zu, cap %zu (cmd=%d)", n, out_cap, (int)cmd);
            pthread_mutex_unlock(&g_rwproc_mtx);
            return -1;
        }
        if (n) memcpy(out, res_src, n);
    }
    pthread_mutex_unlock(&g_rwproc_mtx);
    clear_err(d); /* 成功：清掉可能残留的陈旧错误，避免 kernel_status 误报 */
    return r;
}

static ssize_t rwproc_call(gg_driver_t *d, int fd, char cmd, uint64_t p1, uint64_t p2, uint64_t p3,
                           const void *data, size_t data_size) {
    return rwproc_call_ex(d, fd, cmd, p1, p2, p3, data, data_size, 0, NULL, 0);
}

/* 节点归属：两个模块都用 /proc/<key>/<key> 的形状，光看路径分不出是谁。
 * 区分的唯一手段是发一条只有一方认识、且对另一方无害的命令。 */
#define RWPROC_KIND_MEM 1
#define RWPROC_KIND_BP 2

/* 探测一个已打开的节点属于哪个模块。
 *
 * 判据只有一条：GET_NUM_BRPS(cmd=3)。
 *   断点模块：cmd3 取执行断点槽数，返回正数（ARM64 实测 6）。
 *   内存模块：cmd3 是 READ_PROCESS_MEMORY，空句柄 → -1/-14。
 * 不拿别的命令试探：内存模块 cmd4/cmd5 是写内存和 CLOSE_PROCESS，
 * 在真断点上试会写用户内存、put_pid。
 *
 * 必须探测：bp 节点错指到内存模块时 hwbp 会拿到 -1，而 -1 与"0 起始枚举的旧
 * 模块"表现一样，排查方向直接被带偏。
 *
 * 返回 RWPROC_KIND_*；read 异常一律按内存模块处理 —— 断点模块在这条命令上不会
 * 失败，归给内存模块只会让 bp 侧继续找下一个候选。
 *
 * 与匿名通道的 magic 无关：本函数只在 /proc 节点 fd 上跑，那条路径不校验 magic。
 * 判据成立的前提是 hdr 全零：空句柄必失败；就算句柄有效，buf_size=0 时也只会
 * 返回 0，而 0 不满足 r>0。 */
static int rwproc_node_kind(int fd) {
    unsigned char buf[RWPROC_HDR_SZ];
    memset(buf, 0, sizeof(buf));
    ((rwproc_request_t *)buf)->cmd = (char)BC_NUM_BRPS;
    ssize_t r = read(fd, buf, sizeof(buf));
    return (r > 0) ? RWPROC_KIND_BP : RWPROC_KIND_MEM;
}

/* 打开指定类型的模块节点。
 * key 非空：只试 /proc/<key>/<key>，并校验类型（配错 key 会明确报出来，
 *          而不是把内存节点的 fd 当成断点节点用）。
 * key 为空：扫描 /proc 找"目录名==内文件名"的候选，逐个探测类型
 *          （模块未隐藏时可发现；已隐藏则必须配置 key）。
 * 返回 fd；-1 失败（last_error 说明原因）。 */
static int rwproc_open_node(gg_driver_t *d, const char *key, int want_kind) {
    const char *want = (want_kind == RWPROC_KIND_BP) ? "breakpoint" : "memory";
    if (key && *key) {
        char path[256];
        snprintf(path, sizeof(path), "/proc/%s/%s", key, key);
        int fd = open(path, O_RDWR);
        if (fd < 0) {
            /* 报错要进日志也回客户端，但不能带真实 path（就是 /proc/<key>/<key>）。
             * 措辞要点明节点种类：断点节点缺失是常态（模块没加载），写成通用文案
             * 会被当成内存节点也挂了。 */
            snprintf(d->last_error, sizeof(d->last_error),
                     "open %s node /proc/<key>/<key> failed: %s", want, strerror(errno));
            return -1;
        }
        int kind = rwproc_node_kind(fd);
        if (kind != want_kind) {
            snprintf(d->last_error, sizeof(d->last_error),
                     "/proc/<key>/<key> is the %s module, not %s (GET_NUM_BRPS probe) — "
                     "--nk-mem / --nk-brk 配反了",
                     kind == RWPROC_KIND_BP ? "breakpoint" : "memory", want);
            close(fd);
            return -1;
        }
        return fd;
    }
    DIR *dp = opendir("/proc");
    if (!dp) {
        set_err(d, "cannot scan /proc");
        return -1;
    }
    struct dirent *de;
    int fd = -1;
    while ((de = readdir(dp)) != NULL && fd < 0) {
        if (de->d_name[0] >= '0' && de->d_name[0] <= '9') continue; /* 跳过 pid 目录 */
        if (strcmp(de->d_name, "self") == 0 || strcmp(de->d_name, "thread-self") == 0) continue;
        char sub[512];
        snprintf(sub, sizeof(sub), "/proc/%s/%s", de->d_name, de->d_name);
        if (access(sub, F_OK) != 0) continue;
        int cand = open(sub, O_RDWR);
        if (cand < 0) continue;
        if (rwproc_node_kind(cand) == want_kind) {
            fd = cand;
            snprintf(d->last_error, sizeof(d->last_error),
                     "auto-discovered %s node: /proc/<%d-char name>", want,
                     (int)strlen(de->d_name));
        } else {
            close(cand);
        }
    }
    closedir(dp);
    if (fd < 0) {
        snprintf(d->last_error, sizeof(d->last_error),
                 "%s module node not found (module not loaded? set %s)", want,
                 want_kind == RWPROC_KIND_BP ? "--nk-brk" : "--nk-mem");
    }
    return fd;
}

static int rwproc_init_device_info(gg_driver_t *d, int fd) {
    rwproc_init_info_t info;
    memset(&info, 0, sizeof(info));
    /* pid 必须是**调用线程**的 tid，不能是 getpid()：驱动 INIT 拿 current 的
     * task_struct 里相邻的 (pid, tgid) 去比对，而命令都跑在每连接的 pthread 上
     * （current->pid == tid != tgid），传 getpid() 永远匹配不上，INIT 回 -ENOENT。
     * 症状：进程先起、KO 后加载时，重连跑在连接线程且偏移未初始化 → 每次都
     * -ENOENT，只能重启 agentd。主线程上 tid==pid，与原行为等价。 */
    info.pid = (int)gettid();
    info.tgid = (int)getpid();
    char comm[17] = "";
    FILE *cf = fopen("/proc/self/comm", "r");
    if (cf) {
        if (fgets(comm, sizeof(comm), cf)) {
            size_t l = strlen(comm);
            while (l && (comm[l - 1] == '\n' || comm[l - 1] == ' ')) comm[--l] = 0;
        }
        fclose(cf);
    }
    snprintf(info.my_name, sizeof(info.my_name), "%s", comm);
    /* auxv: /proc/self/auxv 是 {u64 type, u64 val} 对序列 */
    int afd = open("/proc/self/auxv", O_RDONLY);
    if (afd >= 0) {
        ssize_t n = read(afd, info.my_auxv, sizeof(info.my_auxv));
        if (n > 0) info.my_auxv_size = (int)n;
        close(afd);
    }
    ssize_t r = rwproc_call(d, fd, MC_INIT_DEVICE_INFO, 0, 0, 0, &info, sizeof(info));
    if (r < 0) return -1;
    if (r != 0) { /* 内核返回 0 成功, 负值 -errno */
        snprintf(d->last_error, sizeof(d->last_error), "rwproc CMD_INIT_DEVICE_INFO failed: %lld",
                 (long long)r);
        return -1;
    }
    return 0;
}

int driver_init_rwproc(gg_driver_t *d, const char *mem_key, const char *bp_key) {
    memset(d, 0, sizeof(*d));
    d->state = ST_UNAVAILABLE;
    d->rwproc_mem_fd = -1;
    d->rwproc_anon_fd = -1;
    d->rwproc_bp_anon_fd = -1;
    d->rwproc_bp_fd = -1;
    d->rwproc_handle = 0;
    d->rwproc_pid = -1;
    pthread_mutex_init(&d->rwproc_open_mtx, NULL);
    if (mem_key && *mem_key) snprintf(d->rwproc_mem_key, sizeof(d->rwproc_mem_key), "%s", mem_key);
    if (bp_key && *bp_key) snprintf(d->rwproc_bp_key, sizeof(d->rwproc_bp_key), "%s", bp_key);
    return 0;
}

static void rwproc_try_anon(gg_driver_t *d); /* 定义在本文件下方 */

int rwproc_attach(gg_driver_t *d) {
    /* 1) 打开内存模块节点 */
    d->rwproc_mem_fd = rwproc_open_node(d, d->rwproc_mem_key, RWPROC_KIND_MEM);
    if (d->rwproc_mem_fd < 0) return -GGERR_NOT_FOUND;
    /* 2) 打开断点模块节点（可选; 失败不影响内存读写） */
    char mem_err[256];
    snprintf(mem_err, sizeof(mem_err), "%s", d->last_error);
    d->rwproc_bp_fd = rwproc_open_node(d, d->rwproc_bp_key, RWPROC_KIND_BP);
    if (d->rwproc_bp_fd < 0) {
        /* bp 节点缺失（单模块 apr_dlkm 无 hwbp）= watch 不可用，非错误：
           只进日志，恢复 last_error 为 mem 节点状态，避免 kernel_status 误报。 */
        log_msg("hwbp node not found (watch 不可用, 内存读写正常): %s", d->last_error);
        snprintf(d->last_error, sizeof(d->last_error), "%s", mem_err);
    }
    /* 3) CMD_INIT_DEVICE_INFO（必须首个命令） */
    if (rwproc_init_device_info(d, d->rwproc_mem_fd) != 0) {
        close(d->rwproc_mem_fd);
        d->rwproc_mem_fd = -1;
        return -GGERR_INTERNAL;
    }
    /* 3.5) 升级到匿名通道（失败则继续用 proc read，功能不受影响） */
    rwproc_try_anon(d);

    /* 4) 触发模块隐藏（MC_HIDE_MODULE）：list_del(modules) + kobject_del，
     *    /proc/modules 与 /sys/module 立即消失。失败不致命 —— 节点已开，
     *    fd 引用还在，功能不受影响。 */
    {
        ssize_t hr = rwproc_call(d, d->rwproc_mem_fd, MC_HIDE_MODULE, 0, 0, 0, NULL, 0);
        if (hr < 0) log_msg("rwproc CMD_HIDE_KERNEL_MODULE failed: %s", d->last_error);
    }
    /* 后端标识串去特征：status 回的是中性标签，不是模块名/上游项目名。
     * 拆开拼避免二进制里出现完整的版本标识。 */
    snprintf(d->ko_module, sizeof(d->ko_module), "%s-%d", "rw", 1);
    snprintf(d->ko_version, sizeof(d->ko_version), "rw-driver/v1");
    /* 节点 key 不能出现在这里：drv_link 会进 agentd.log，也会随 memko_kernel_status
     * 回给 PC 客户端。只保留长度，够判断"配没配/配了几位"，反推不出 key。
     * （2026-11-27 修：原先拼的是 mem=<key> bp=<key>，日志与状态接口都是泄密面） */
    snprintf(d->ko_file, sizeof(d->ko_file), "proc nodes: mem=%d-hex bp=%d-hex",
             (int)strlen(d->rwproc_mem_key), (int)strlen(d->rwproc_bp_key));
    d->ko_loaded = 1;
    return 0;
}

/* 在当前进程装一个匿名 inode fd（驱动 MC_ANON_GET_FD）。
 *
 * 必须在用户态触发的路径里做：fd_install() 装的是发起系统调用的进程的 fd 表，
 * 在模块 init 里装只会落到 insmod 进程，insmod 一退就没了。所以 proc 通道是
 * 必须保留的引导入口。
 *
 * 用 rwproc_call（out=NULL）：返回值就是 fd 号，call_ex 的长度校验会把它当成
 * 回写长度，fd 号大一点就误报溢出。失败不致命，proc 通道继续可用。 */
/* 把一个 proc fd 升级成匿名通道 fd（成功则关掉原 proc fd）。
 * 失败返回 -1 —— 调用方保持原 proc fd，功能不受影响。 */
static int rwproc_anon_upgrade(gg_driver_t *d, int fd, char cmd, const char *what) {
    ssize_t r = rwproc_call(d, fd, cmd, 0, 0, 0, NULL, 0);
    if (r < 0) {
        log_msg("%s anon channel unavailable, keep using proc read: %s", what, d->last_error);
        return -1;
    }
    /* ★ 关掉 proc fd：它在 /proc/<pid>/fd 里显示成 /proc/<key>/<key>，
     *   扫 fd 表**不需要知道 key** 就能发现节点，比按路径探测更容易命中。 */
    if (fd >= 0 && fd != (int)r) close(fd);
    log_msg("%s anon channel ready: fd=%d (commands use ioctl; proc fd closed)", what, (int)r);
    return (int)r;
}

/* 两个模块都升级成匿名通道。任一失败则那条通道继续走 proc read。 */
static void rwproc_try_anon(gg_driver_t *d) {
    int a = rwproc_anon_upgrade(d, d->rwproc_mem_fd, MC_ANON_GET_FD, "mem");
    if (a >= 0) {
        d->rwproc_anon_fd = a;
        d->rwproc_mem_fd = a;
    }

    if (d->rwproc_bp_fd >= 0) {
        int b = rwproc_anon_upgrade(d, d->rwproc_bp_fd, BC_ANON_GET_FD, "bp");
        if (b >= 0) {
            d->rwproc_bp_anon_fd = b;
            d->rwproc_bp_fd = b;
        }
    }
    log_msg("anon fd map: mem=%d bp=%d (已用 ioctl 通道)", d->rwproc_mem_fd, d->rwproc_bp_fd);
    /* 环建在内存模块的匿名 fd 上。建不起来只记日志，命令继续走 ioctl。 */
    rwproc_ring_setup(d);
}

/* 取会话句柄：pid 不变就复用，换 pid 时关旧开新。
 * 全程持 rwproc_open_mtx —— 搜索 worker 是多线程的，首次读会同时走到这里，
 * 不加锁时每个线程都会各开一个句柄，只有最后一个被记住，其余永久占着驱动侧
 * 64 格里的一格（2026-12-06 实测一次 64 MB 搜索漏 2 格，句柄表漏到 -EMFILE 就
 * 再也 attach 不上）。 */
static int rwproc_get_handle(gg_driver_t *d, pid_t pid, uint64_t *out) {
    int rc = -1;
    if (d->rwproc_mem_fd < 0) return -1;
    pthread_mutex_lock(&d->rwproc_open_mtx);
    if (d->rwproc_handle && d->rwproc_pid != pid) {
        rwproc_call(d, d->rwproc_mem_fd, MC_CLOSE_PROCESS, d->rwproc_handle, 0, 0, NULL, 0);
        d->rwproc_handle = 0;
        d->rwproc_pid = -1;
    }
    if (!d->rwproc_handle) {
        uint64_t h = 0;
        ssize_t r = rwproc_call_ex(d, d->rwproc_mem_fd, MC_OPEN_PROCESS, (uint64_t)pid, 0, 0, NULL,
                                   0, sizeof(uint64_t), &h, sizeof(h));
        if (r < 0) {
            /* last_error 已由 rwproc_call_ex 置好 */
        } else if (r != 0) {
            snprintf(d->last_error, sizeof(d->last_error),
                     "rwproc CMD_OPEN_PROCESS(pid=%d) failed: %lld", (int)pid, (long long)r);
        } else if (!h) {
            set_err(d, "rwproc CMD_OPEN_PROCESS returned null handle");
        } else {
            d->rwproc_handle = h;
            d->rwproc_pid = pid;
        }
    }
    if (d->rwproc_handle) {
        *out = d->rwproc_handle;
        rc = 0;
    }
    pthread_mutex_unlock(&d->rwproc_open_mtx);
    return rc;
}

int rwproc_open_process(gg_driver_t *d, pid_t pid, uint64_t *handle) {
    uint64_t h = 0;
    int rc = rwproc_get_handle(d, pid, &h);
    if (rc == 0 && handle) *handle = h;
    return rc;
}

int rwproc_close_process(gg_driver_t *d, uint64_t handle) {
    if (d->rwproc_mem_fd < 0 || !handle) return -1;
    pthread_mutex_lock(&d->rwproc_open_mtx);
    rwproc_call(d, d->rwproc_mem_fd, MC_CLOSE_PROCESS, handle, 0, 0, NULL, 0);
    if (d->rwproc_handle == handle) {
        d->rwproc_handle = 0;
        d->rwproc_pid = -1;
    }
    pthread_mutex_unlock(&d->rwproc_open_mtx);
    return 0;
}

/* 临时句柄：只给自检用，不进缓存、不碰会话句柄。自检原来走 rwproc_open_process，
 * 目标在搜时会把正在用的句柄关掉再开一个，中间的读请求随机报错、命中数变少。 */
static int rwproc_open_temp(gg_driver_t *d, pid_t pid, uint64_t *handle) {
    uint64_t h = 0;
    if (d->rwproc_mem_fd < 0) return -1;
    ssize_t r = rwproc_call_ex(d, d->rwproc_mem_fd, MC_OPEN_PROCESS, (uint64_t)pid, 0, 0, NULL, 0,
                               sizeof(uint64_t), &h, sizeof(h));
    if (r < 0) return -1;
    if (r != 0) {
        snprintf(d->last_error, sizeof(d->last_error),
                 "rwproc CMD_OPEN_PROCESS(pid=%d) failed: %lld", (int)pid, (long long)r);
        return -1;
    }
    if (!h) {
        set_err(d, "rwproc CMD_OPEN_PROCESS returned null handle");
        return -1;
    }
    *handle = h;
    return 0;
}

static void rwproc_close_temp(gg_driver_t *d, uint64_t handle) {
    if (d->rwproc_mem_fd < 0 || !handle) return;
    rwproc_call(d, d->rwproc_mem_fd, MC_CLOSE_PROCESS, handle, 0, 0, NULL, 0);
}

/* rwproc 读（调用方已持有引擎锁）。len 上限 RWPROC_MAX_IO。
 * force=0: 只读映射权限允许的页（不翻转 PTE, 避免与目标进程活跃页竞争导致崩溃）。
 * force=1: 让驱动临时改 PTE 强制读（未驻留页/受限页）。
 * handle_override 非 0 时直接用这个句柄，不再去取会话句柄 —— 自检走这条，
 * 否则自检（kernel_status 走无锁快速通道、搜索期间也会被调用）会把搜索正在用的
 * 会话句柄关掉再开一个，中间的读请求随机失败、命中数悄悄变少。
 * 读失败返回部分/错误, 调用方按实际字节数处理。 */
static ssize_t rwproc_read_mem(gg_driver_t *d, pid_t pid, uint64_t addr, void *buf, size_t len,
                               int force, uint64_t handle_override) {
    uint64_t h = handle_override;
    if (len > RWPROC_MAX_IO) len = RWPROC_MAX_IO;
    if (!h && rwproc_get_handle(d, pid, &h) != 0) return -1;
    /* 结果拷出与长度校验都在 rwproc_call_ex 的临界区内完成：
     * 在锁外按返回值 memcpy 会被别的线程的下一次请求覆盖，r>len 时还会写穿调用方缓冲。 */
    return rwproc_call_ex(d, d->rwproc_mem_fd, MC_READ_PROCESS_MEMORY, h, addr, force ? 1 : 0, NULL,
                          len, len, buf, len);
}

static ssize_t rwproc_write_mem(gg_driver_t *d, pid_t pid, uint64_t addr, const void *buf,
                                size_t len, int force) {
    uint64_t h = 0;
    if (len > RWPROC_MAX_IO) len = RWPROC_MAX_IO;
    if (rwproc_get_handle(d, pid, &h) != 0) return -1;
    return rwproc_call(d, d->rwproc_mem_fd, MC_WRITE_PROCESS_MEMORY, h, addr, force ? 1 : 0, buf,
                       len);
}

/* ---------- MEMKO-TOUCH 内核虚拟触摸（memko-touch input 设备） ----------
 * 走内存模块 MC_TOUCH_TAP/MC_TOUCH_SWIPE，见 ko/rw-driver/memko_touch.c。
 * 命令在驱动侧入 workqueue，回调立即返回；真机的按下/抬起在 worker 里做。
 *
 * ★不依赖 attach：触摸是系统级输入事件，与目标进程无关。
 *   rwproc_call_ex 需要的是内存模块 fd（d->rwproc_mem_fd），不是会话 pid。 */
int driver_touch_tap(gg_driver_t *d, uint32_t x, uint32_t y, uint32_t hold_ms) {
    if (d->rwproc_mem_fd < 0) {
        set_err(d, "MEMKO-TOUCH: rwproc fd not open");
        return -1;
    }
    ssize_t r =
        rwproc_call_ex(d, d->rwproc_mem_fd, MC_TOUCH_TAP, x, y, hold_ms, NULL, 0, 0, NULL, 0);
    if (r < 0) return -1;
    if (r != 0) {
        snprintf(d->last_error, sizeof(d->last_error), "MC_TOUCH_TAP failed: %lld", (long long)r);
        return -1;
    }
    return 0;
}

int driver_touch_swipe(gg_driver_t *d, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2,
                       uint32_t ms) {
    if (d->rwproc_mem_fd < 0) {
        set_err(d, "MEMKO-TOUCH: rwproc fd not open");
        return -1;
    }
    /* payload 布局必须与 ko/rw-driver/rw_driver.c 的 memko_touch_swipe_args 一致。 */
    uint32_t args[5] = {x1, y1, x2, y2, ms};
    ssize_t r = rwproc_call_ex(d, d->rwproc_mem_fd, MC_TOUCH_SWIPE, 0, 0, 0, args, sizeof(args), 0,
                               NULL, 0);
    if (r < 0) return -1;
    if (r != 0) {
        snprintf(d->last_error, sizeof(d->last_error), "MC_TOUCH_SWIPE failed: %lld", (long long)r);
        return -1;
    }
    return 0;
}

/* ---------- brk-driver 硬件断点 ---------- */

int rwproc_hwbp_start(gg_driver_t *d, pid_t pid, uint64_t addr, int type, int len,
                      uint64_t *bp_id) {
    if (d->rwproc_bp_fd < 0) return -1;
    if (type <= 0) type = HW_BP_TYPE_W;
    if (len <= 0) len = 4;
    uint64_t handle = 0;
    /* 断点模块的 OPEN_PROCESS 是独立句柄（与内存模块句柄不同） */
    ssize_t r = rwproc_call_ex(d, d->rwproc_bp_fd, BC_OPEN_PROCESS, (uint64_t)pid, 0, 0, NULL, 0,
                               sizeof(uint64_t), &handle, sizeof(handle));
    if (r < 0) return -1;
    if (r != 0) {
        snprintf(d->last_error, sizeof(d->last_error), "rwbp CMD_OPEN_PROCESS(pid=%d) failed: %lld",
                 (int)pid, (long long)r);
        return -1;
    }
    if (!handle) {
        set_err(d, "rwbp CMD_OPEN_PROCESS null handle");
        return -1;
    }
    /* INST: param3 = len | (type << 8) */
    uint64_t id = 0;
    ssize_t r2 = rwproc_call_ex(d, d->rwproc_bp_fd, BC_INST_HWBP, handle, addr,
                                RWBP_PARAM3(len, type), NULL, 0, sizeof(uint64_t), &id, sizeof(id));
    if (r2 < 0) {
        rwproc_call(d, d->rwproc_bp_fd, BC_CLOSE_PROCESS, handle, 0, 0, NULL, 0);
        return -1;
    }
    if (r2 != 0) {
        snprintf(d->last_error, sizeof(d->last_error), "rwbp CMD_INST_PROCESS_HWBP failed: %lld",
                 (long long)r2);
        rwproc_call(d, d->rwproc_bp_fd, BC_CLOSE_PROCESS, handle, 0, 0, NULL, 0);
        return -1;
    }
    /* id 已由 rwproc_call_ex 在临界区内拷出（不能在这里再 memcpy 共享缓冲） */
    if (!id) {
        rwproc_call(d, d->rwproc_bp_fd, BC_CLOSE_PROCESS, handle, 0, 0, NULL, 0);
        set_err(d, "rwbp INST returned null bp id");
        return -1;
    }
    /* 注册完成后立刻释放进程句柄：perf_event 已绑定到 task，模块后续按
     * bp_id 操作，不再需要 struct pid 引用。不释放则每个断点泄漏一个
     * 内核 pid 引用，反复 watch 会累积。 */
    rwproc_call(d, d->rwproc_bp_fd, BC_CLOSE_PROCESS, handle, 0, 0, NULL, 0);
    if (bp_id) *bp_id = id;
    return 0;
}

/* 探测断点模块的命令码基准。
 * 我们的构建：CMD_GET_NUM_BRPS = 3，返回本机执行断点槽数（实测 ARM64 = 6）。
 * afei 的 prebuilt 用 0 起始枚举，同一条 cmd=3 实际是 GET_NUM_WRPS，返回 4。
 * 只发这一条只读命令 —— 0 起始下 cmd=4 才是 INST，绝不能拿去探测。 */
int rwproc_hwbp_probe(gg_driver_t *d) {
    if (d->rwproc_bp_fd < 0) return -1;
    ssize_t r = rwproc_call(d, d->rwproc_bp_fd, BC_NUM_BRPS, 0, 0, 0, NULL, 0);
    if (r < 0) return -1;
    return (int)r;
}

int rwproc_hwbp_get_hits(gg_driver_t *d, uint64_t bp_id, rwproc_hwbp_hit_item_t *out, int cap,
                         int *real, uint64_t *flags) {
    if (d->rwproc_bp_fd < 0) return -1;
    if (real) *real = 0;
    if (flags) *flags = 0;
    /* 命中数 {hit_total, hit_item_cnt, status_flags}。第三项是降级标志，模块按
     * hdr->buf_size 截断回写，所以 buf_size 必须开到 24 —— 只开 16 拿不到 flags；
     * 开 24 而模块是老版本时它只回 16。 */
    uint64_t counts[3] = {0, 0, 0};
    ssize_t r = rwproc_call_ex(d, d->rwproc_bp_fd, BC_HIT_COUNT, bp_id, 0, 0, NULL, sizeof(counts),
                               sizeof(counts), counts, sizeof(counts));
    if (r < 0) return -1;
    if (flags) *flags = counts[2];
    uint64_t avail = counts[1] ? counts[1] : counts[0]; /* 条目数 */
    if (avail == 0) return 0;
    int take = (int)(avail < (uint64_t)cap ? avail : (uint64_t)cap);
    if (take <= 0) return 0;
    size_t bytes = (size_t)take * sizeof(rwproc_hwbp_hit_item_t);
    /* data_size 必须是 bytes，不能是 0：模块读的是 hdr->buf_size，小于
     * sizeof(HWBP_HIT_ITEM) 直接 -EINVAL；resp_cap 只决定 read() 的 count，不写进
     * 协议头。传 0 的症状是"断点注册成功但 hits 恒为 0"。内容不需要下发，data 传 NULL。 */
    ssize_t r2 = rwproc_call_ex(d, d->rwproc_bp_fd, BC_HIT_DETAIL, bp_id, 0, 0, NULL, bytes, bytes,
                                out, bytes);
    if (r2 < 0) return -1;
    int got = (int)((size_t)r2 / sizeof(rwproc_hwbp_hit_item_t));
    if (real) *real = got;
    return 0;
}

int rwproc_hwbp_stop(gg_driver_t *d, uint64_t bp_id) {
    if (d->rwproc_bp_fd < 0) return -1;
    rwproc_call(d, d->rwproc_bp_fd, BC_UNINST_HWBP, bp_id, 0, 0, NULL, 0);
    return 0;
}

/* 解除模块隐身，让 rmmod 重新可用。
 *
 * 两个模块都开了 CONFIG_HIDE_BY_DEFAULT：init 里 list_del_init 把模块从 module
 * 链表摘掉，于是 rmmod 永远 "module not found"、module_exit 不执行、/proc 节点
 * 永久残留。模块内置逃生舱命令（内存 MC_UNHIDE_MODULE / 断点 BC_UNHIDE_MODULE）
 * 会 kobject_add + list_add 挂回链表。
 *
 * 返回 0 = 已恢复可见可 rmmod；<0 = 失败（节点没开、命令不支持、本来就没藏）。
 * 注意这是半程操作：之后仍要手动 rmmod，且 rmmod 前应先停 agentd，
 * 否则 /proc 节点被占用。 */
int rwproc_module_unhide(gg_driver_t *d, int which) {
    /* which: 0=内存模块 1=断点模块 */
    if (which == 1) {
        if (d->rwproc_bp_fd < 0) return -1;
        ssize_t r = rwproc_call(d, d->rwproc_bp_fd, BC_UNHIDE_MODULE, 0, 0, 0, NULL, 0);
        return r < 0 ? -1 : 0;
    }
    if (d->rwproc_mem_fd < 0) return -1;
    ssize_t r = rwproc_call(d, d->rwproc_mem_fd, MC_UNHIDE_MODULE, 0, 0, 0, NULL, 0);
    return r < 0 ? -1 : 0;
}

/* 批量注册全线程：用户态枚举 /proc/<pid>/task，逐线程走 OPEN→INST→CLOSE。
 * 驱动侧 CMD 13 已下线（恒 -EOPNOTSUPP，其实现依赖 group_leader/next_thread
 * inline，布局漂移会崩），不要再改回驱动内枚举。 */
int rwproc_hwbp_start_all(gg_driver_t *d, pid_t pid, uint64_t addr, int type, int len,
                          uint64_t *ids, int cap, int *count) {
    if (d->rwproc_bp_fd < 0) return -1;
    if (type <= 0) type = HW_BP_TYPE_W;
    if (len <= 0) len = 4;
    if (count) *count = 0;
    if (!ids || cap <= 0) {
        set_err(d, "rwbp start_all bad args");
        return -1;
    }

    /* 逐线程注册。perf_event 是 per-task 的，任务切换时硬件槽位自动换装，
     * 不受每 CPU 4 槽限制，与驱动内批量注册等价。 */
    char dir[64];
    snprintf(dir, sizeof(dir), "/proc/%d/task", (int)pid);
    DIR *dp = opendir(dir);
    if (!dp) {
        snprintf(d->last_error, sizeof(d->last_error), "rwbp start_all: cannot open %s: %s", dir,
                 strerror(errno));
        return -1;
    }
    int n = 0;
    struct dirent *de;
    while ((de = readdir(dp)) != NULL && n < cap) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        pid_t tid = (pid_t)strtol(de->d_name, NULL, 10);
        uint64_t id = 0;
        /* 单个线程失败不致命：线程可能刚退出，或该 task 已被释放 */
        if (rwproc_hwbp_start(d, tid, addr, type, len, &id) != 0) continue;
        ids[n++] = id;
    }
    closedir(dp);
    if (count) *count = n;
    if (n == 0) {
        snprintf(d->last_error, sizeof(d->last_error),
                 "rwbp start_all: no thread registered for pid %d", (int)pid);
        return -1;
    }
    return 0;
}

/* ---------- KO 加载 ---------- */

/* ---------- 对外接口 ---------- */

int driver_self_test(gg_driver_t *d) {
    static volatile uint32_t s_magic = 0x12345678u;
    uint32_t back = 0;
    pid_t self = (pid_t)getpid();
    d->state = ST_UNAVAILABLE;
    /* ko_loaded 以"通道自检/节点打开"为准，与 /proc/modules 名字匹配解耦：
     * 驱动伪装改名（apr_dlkm 等）后按名字查必然误报；自检回环通过即驱动
     * 真实加载（节点在、ioctl 注册、数据可读），名字无关。 */
    d->ko_loaded = 0;

    /* KO 型：打开自身进程句柄 + 读回环自检。
     *
     * ⚠️ 自检不能当硬门禁：同一台设备同一个 KO，干净重启后第一次是 OK，之后会
     * 出现"读成功但内容全 0"（驱动对「目标 == 当前进程」这条路径有缺陷），而同
     * 一时刻读目标进程完全正常。拿它判死整条通道，等于让自检缺陷把内存读写、
     * 搜索、冻结全废掉。
     *
     * 现在的口径：
     *   读到期望值         → 通道 OK
     *   读成功但值不对     → 按可用处理，留 WARN（真问题，别静默）
     *   读失败但句柄能打开 → 按可用处理，留 WARN（读自身有已知缺陷）
     *   open_process 失败  → 判不可用（那才是真不通）
     * 依据：节点能打开 + INIT_DEVICE_INFO 成功，attach 阶段已跑过 INIT。 */
    if (d->rwproc_mem_fd >= 0) {
        volatile uint32_t s_stack_magic = 0x5a5a1234u;
        uint32_t back2 = 0;
        uint64_t h = 0;
        if (rwproc_open_temp(d, self, &h) == 0) {
            ssize_t r1 =
                rwproc_read_mem(d, self, (uint64_t)(uintptr_t)&s_magic, &back, sizeof(back), 0, h);
            ssize_t r2 = rwproc_read_mem(d, self, (uint64_t)(uintptr_t)&s_stack_magic, &back2,
                                         sizeof(back2), 0, h);
            int ok1 = (r1 == (ssize_t)sizeof(back) && back == 0x12345678u);
            int ok2 = (r2 == (ssize_t)sizeof(back2) && back2 == 0x5a5a1234u);
            if (ok1 && ok2) {
                /* 【2026-12-06】自检开出来的句柄必须还回去。原来这里直接 return，
                 * 64 槽的句柄表永久少一格：itest 的「表满 64」用例实测只能开到
                 * 63 个（open until full: ok=63 last=-24），真机可用句柄也少一个。 */
                rwproc_close_temp(d, h);
                d->state = ST_DRIVER;
                d->ko_loaded = 1;
                return 1;
            }
            if ((r1 > 0 || r2 > 0) && !ok1 && !ok2) {
                log_msg("self-test: WARN self-read returned wrong values "
                        "(data r=%zd 0x%x, stack r=%zd 0x%x) — 驱动读自身进程有缺陷，"
                        "跨进程读不受影响；通道按可用处理",
                        r1, (unsigned)back, r2, (unsigned)back2);
                rwproc_close_temp(d, h); /* 同 OK 分支：句柄不还就是少一格 */
                d->state = ST_DRIVER;
                d->ko_loaded = 1;
                return 1;
            }
            log_msg("self-test: both reads FAILED (handle=0x%llx data r=%zd, stack r=%zd)",
                    (unsigned long long)h, r1, r2);
            /* 句柄已开、INIT 已过，失败只说明「目标 == 当前进程」这条
             * 读路径不可靠，不说明 ioctl 通路不通 —— 同一时刻跨进程读
             * 正常。判死它会让 state 变 UNAVAILABLE、启动日志与部署断言
             * 一起判失败；2026-12-06 实测因此走到「模块停隐藏态、rmmod
             * 找不到、只能 reboot」。判死只留给 open_process 失败。 */
            rwproc_close_temp(d, h); /* 三条出口都还句柄，别让自检吃掉一格 */
            d->state = ST_DRIVER;
            d->ko_loaded = 1;
            return 1;
        } else {
            log_msg("self-test: open_process(self=%d) failed: %s", (int)self, d->last_error);
        }
        set_err(d, "rwproc self-test read failed");
    }

    set_err(d, "all channels unavailable (not root? KO not loaded?)");
    d->state = ST_UNAVAILABLE;
    return -1;
}

ssize_t driver_read(gg_driver_t *d, pid_t pid, uint64_t addr, void *buf, size_t len) {
    return driver_read_ex(d, pid, addr, buf, len, 0);
}

ssize_t driver_read_ex(gg_driver_t *d, pid_t pid, uint64_t addr, void *buf, size_t len, int force) {
    /* force=1 让驱动临时改 PTE 去读未驻留/受限页。实测对活跃进程使用会触发内核
     * 崩溃并重启设备，与"避免和目标进程活跃页竞争"的判断一致。驱动修好之前
     * 一律拒绝并说明原因。 */
    if (force) {
        set_err(d, "force=1 disabled: driver force-read panics this kernel; retry with force=0");
        return -1;
    }
    /* ---- 内核通信唯一通道 ----
     * 节点读失败直接报错，绝不留落到用户态（裸 process_vm_readv / proc/pid/mem），
     * 避免语义不一致和可被检测的越界读取。调用方按实际返回字节数处理部分读。 */
    {
        if (d->rwproc_mem_fd < 0) {
            set_err(d, "rwproc node not open (attach failed?)");
            return -1;
        }
        ssize_t r = rwproc_read_mem(d, pid, addr, buf, len, force, 0);
        if (r >= 0) {
            atomic_fetch_add_explicit(&d->stat_reads, 1, memory_order_relaxed);
            return r;
        }
        return -1; /* last_error 已由 rwproc_call 置好 */
    }
}

ssize_t driver_write(gg_driver_t *d, pid_t pid, uint64_t addr, const void *buf, size_t len) {
    /* 专用 KO 驱动: 内核通信唯一通道, 失败即报错, 不落用户态（同 driver_read）
     * 注意：这里必须直接调 rwproc_write_mem()，check_kernel_only 的护栏按
     * 函数体文本核对这条约束；改成转调 driver_write_force() 会被判违规。 */
    {
        if (d->rwproc_mem_fd < 0) {
            set_err(d, "rwproc node not open (attach failed?)");
            return -1;
        }
        ssize_t r = rwproc_write_mem(d, pid, addr, buf, len, 0 /* is_force */);
        if (r >= 0) {
            atomic_fetch_add_explicit(&d->stat_writes, 1, memory_order_relaxed);
            return r;
        }
        return -1;
    }
}

ssize_t driver_write_force(gg_driver_t *d, pid_t pid, uint64_t addr, const void *buf, size_t len,
                           int force) {
    /* 与 driver_write 同一条内核通道，唯一区别是允许驱动翻转只读 PTE */
    {
        if (d->rwproc_mem_fd < 0) {
            set_err(d, "rwproc node not open (attach failed?)");
            return -1;
        }
        ssize_t r = rwproc_write_mem(d, pid, addr, buf, len, force ? 1 : 0);
        if (r >= 0) {
            atomic_fetch_add_explicit(&d->stat_writes, 1, memory_order_relaxed);
            return r;
        }
        return -1;
    }
}

void driver_close(gg_driver_t *d) {
    {
        if (d->rwproc_handle) {
            rwproc_call(d, d->rwproc_mem_fd, MC_CLOSE_PROCESS, d->rwproc_handle, 0, 0, NULL, 0);
            d->rwproc_handle = 0;
        }
        /* 先拆环再关 fd：munmap 走驱动 vm_close 释放共享页，close 走 release
         * 停 kthread，两条路径都幂等。 */
        rwproc_ring_destroy(d);
        /* 拿到匿名通道后 rwproc_mem_fd 就是 anon fd，关一次就够 */
        if (d->rwproc_mem_fd >= 0) {
            close(d->rwproc_mem_fd);
            d->rwproc_mem_fd = -1;
        }
        d->rwproc_anon_fd = -1;
        if (d->rwproc_bp_fd >= 0) {
            close(d->rwproc_bp_fd);
            d->rwproc_bp_fd = -1;
        }
        d->rwproc_bp_anon_fd = -1;
        return;
    }
}

/* 显式重连：KO 卸载/重载/回滚后，手里的 proc/anon fd 全指向已死 inode，所有
 * 命令失败到进程重启为止。本函数按启动顺序重建整条通道：
 *   driver_close()     幂等：关句柄、拆环、关两个 fd
 *   rwproc_attach()    开节点 + INIT + 升级 anon + 隐藏模块
 *   driver_self_test() 跨进程回环读
 *   anon fd 存活检查    fcntl(F_GETFD)
 * 任一步失败置 ST_UNAVAILABLE 并写明确 last_error，不允许"看起来还能用"。
 *
 * ⚠️ 必须持 g_eng.mtx 调用（换 fd / 拆环 / 改 state）。
 * ⚠️ 进程句柄随 driver_close 关闭，但 session_pid 保留，下次 driver_read 惰性重开，
 *    目标进程还活着就直接可用。已装的 hwbp 属于旧模块实例，需重新 set。 */
int driver_reconnect(gg_driver_t *d) {
    char old_err[sizeof(d->last_error)];
    snprintf(old_err, sizeof(old_err), "%s", d->last_error);
    log_msg("driver reconnect: closing old channel (state=%s, last_error=%s)",
            driver_state_str(d->state), old_err[0] ? old_err : "-");

    driver_close(d);
    /* driver_close 只收 fd/环/handle；把"看起来还连着"的残留状态一并清掉，
     * 否则重连失败后 kernel_status 仍会显示旧的 ko_loaded / 节点描述。 */
    d->rwproc_pid = -1;
    d->ko_loaded = 0;
    d->state = ST_UNAVAILABLE;
    d->ko_module[0] = 0;
    d->ko_file[0] = 0;
    d->ko_version[0] = 0;
    d->last_error[0] = 0;

    int rc = rwproc_attach(d);
    if (rc != 0) {
        d->state = ST_UNAVAILABLE;
        d->ko_loaded = 0;
        if (!d->last_error[0])
            set_err(d, "reconnect: driver node not found (KO not loaded? load it first)");
        log_msg("driver reconnect FAILED (attach): %s", d->last_error);
        return rc;
    }
    /* 节点与 INIT 已过，再验通道（会置 state/ko_loaded） */
    int st = driver_self_test(d);
    if (st <= 0) {
        d->state = ST_UNAVAILABLE;
        d->ko_loaded = 0;
        snprintf(d->last_error, sizeof(d->last_error),
                 "reconnect: node opened but self-test failed (driver unresponsive)");
        log_msg("driver reconnect FAILED (self-test): %s", d->last_error);
        return -GGERR_INTERNAL;
    }
    /* 匿名通道：升级成功就必须真的可用；升级失败属回落 proc read（功能仍通），
     * 只记日志不判死。 */
    if (d->rwproc_anon_fd >= 0 && fcntl(d->rwproc_anon_fd, F_GETFD) < 0) {
        d->state = ST_UNAVAILABLE;
        d->ko_loaded = 0;
        snprintf(d->last_error, sizeof(d->last_error),
                 "reconnect: anon fd %d invalid after attach (%s)", d->rwproc_anon_fd,
                 strerror(errno));
        log_msg("driver reconnect FAILED (anon fd): %s", d->last_error);
        return -GGERR_INTERNAL;
    }
    __atomic_store_n(&d->chan_fail_streak, 0, __ATOMIC_RELAXED);
    log_msg("driver reconnect OK: %s, self-test channel OK, anon fd mem=%d bp=%d", d->ko_file,
            d->rwproc_anon_fd, d->rwproc_bp_anon_fd);
    return 0;
}

const char *driver_state_str(int state) {
    switch (state) {
    case ST_DRIVER:
        return "kernel-driver";
    default:
        return "unavailable";
    }
}
