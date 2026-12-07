/* driver.h — agentd 内核驱动抽象层（仅 rw-driver / brk-driver 两个 KO）
 *
 * 两个 LKM（rw_driver + brk_driver），各自创建 /proc/<AUTH_KEY>/<AUTH_KEY> 节点，
 * 用 read() 走 33 字节头协议（非 ioctl）。协议见 docs/engineering/PROTOCOL.md。
 */
#ifndef GG_AGENTD_DRIVER_H
#define GG_AGENTD_DRIVER_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <sys/types.h>
#include "../shared/wire_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 硬件断点类型（brk_driver 的 param3 编码用） */
#define HW_BP_TYPE_R 1
#define HW_BP_TYPE_W 2
#define HW_BP_TYPE_RW 3
#define HW_BP_TYPE_X 4

/* ---- rw-driver / brk-driver（KO 通道） ---- */

/* rw_driver / brk_driver 共用的 33 字节请求头（packed）：
 * read(fd, buf, 33+data_size)：头在 buf[0..32]，数据区在 buf[33..]；
 * 结果（读回的数据 / 返回句柄 / 命中条目）也写在 buf[33..]。 */
typedef struct __attribute__((packed)) rwproc_request {
    char cmd;
    uint64_t param1;
    uint64_t param2;
    uint64_t param3;
    uint64_t buf_size;
} rwproc_request_t; /* sizeof 33 */

/* 命令码与内核 rw_driver.h 的 MC_* 逐项一致（非连续质数）。
 * 下线的 SET_ROOT/GGTOUCH 号位已释放：用户态不再定义宏，误发会得到 -EINVAL。 */
enum {
    MC_INIT_DEVICE_INFO = 3,
    MC_OPEN_PROCESS = 5,
    MC_READ_PROCESS_MEMORY = 7,
    MC_WRITE_PROCESS_MEMORY = 11,
    MC_CLOSE_PROCESS = 13,
    MC_MAPS_COUNT = 17,
    MC_MAPS_LIST = 19,
    MC_ADDR_PHY = 23,
    MC_PID_LIST = 29,
    MC_RSS = 31,
    MC_CMDLINE_ADDR = 37,
    MC_HIDE_MODULE = 41,
    MC_ANON_GET_FD = 43, /* 在当前进程装一个匿名 inode fd（返回值=fd 号） */
    MC_UNHIDE_MODULE = 47,
    /* MEMKO-TOUCH：内核虚拟触摸，与 ko/rw-driver/rw_driver.h 同步。
     * TAP:  p1=x p2=y p3=hold_ms，无 payload。
     * SWIPE: p1/p2/p3 不用，payload 是 5 个 u32（x1,y1,x2,y2,ms）。 */
    MC_TOUCH_TAP = 53,
    MC_TOUCH_SWIPE = 59,
};

/* 命令码与内核 brk_driver.h 的 BC_* 逐项一致（另一组非连续质数）。 */
enum {
    BC_OPEN_PROCESS = 2,
    BC_CLOSE_PROCESS = 3,
    BC_NUM_BRPS = 5,
    BC_NUM_WRPS = 7,
    BC_INST_HWBP = 11,
    BC_UNINST_HWBP = 13,
    BC_SUSPEND_HWBP = 17,
    BC_RESUME_HWBP = 19,
    BC_HIT_COUNT = 23,
    BC_HIT_DETAIL = 29,
    BC_SET_HOOK_PC = 31,
    BC_HIDE_MODULE = 37,
    BC_UNHIDE_MODULE = 41, /* 驱动侧逃生舱；agentd 不发送 */
    BC_ANON_GET_FD = 43,
    /* 清命中缓冲（param1=0 清本 fd 全部，=bp 只清一条）。驱动已实现，
     * agentd 目前仍靠 watch.c 的已消费游标去重，尚未调用。 */
    BC_CLEAR_HIT_BUF = 47
};

/* brk_driver 的命中条目（packed, 与源码 HWBP_HIT_ITEM 一致, sizeof 312） */
typedef struct __attribute__((packed)) rwproc_hwbp_regs {
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    uint64_t orig_x0;
    uint64_t syscallno;
} rwproc_hwbp_regs_t;

typedef struct __attribute__((packed)) rwproc_hwbp_hit_item {
    uint64_t task_id;
    uint64_t hit_addr; /* 模块实现里 = 命中指令 pc */
    uint64_t hit_time;
    rwproc_hwbp_regs_t regs_info;
} rwproc_hwbp_hit_item_t; /* sizeof 312 */

/* GET_HWBP_HIT_COUNT 数据区的第三个 u64（内核 brk_driver.h 的 GG_HWBP_FLAG_*，
 * 改一边必须同步另一边）。
 * W/R 观察点命中后必须由模块自己 step-over（摘使能 → 单步 → reinstall），否则同一条
 * 访存指令无限重入、目标进程冻死。模块遇到"找不到槽位 / EL1 侧访问"时跳过一次命中，
 * 用这一位告诉上层"这次监视有命中丢失"，而不是静默少报。 */
#define RWBP_HIT_FLAG_STEPOVER (1ULL << 0) /* 至少成功执行过一次 W/R step-over */
#define RWBP_HIT_FLAG_DEGRADED (1ULL << 1) /* 出现过降级：有命中未记录 */

/* INST_PROCESS_HWBP 的 param3 编码: 低字节 len, 次字节 type（HW_BP_TYPE_*） */
#define RWBP_PARAM3(len, type) ((uint64_t)((len) & 0xFF) | ((uint64_t)(type) << 8))

typedef struct gg_driver {
    int state; /* gg_engine_state_t */

    /* KO 加载信息 */
    int ko_loaded;       /* 通道自检/节点打开成功即置位 */
    char ko_module[256]; /* 模块标识（当前构造为 "rw-1"，不是模块真名） */
    char ko_file[512];   /* 节点发现说明 */
    char ko_version[64]; /* 驱动标识 */

    /* KO 后端 */
    int rwproc_mem_fd; /* rw_driver 节点 fd（-1=未打开） */
    /* 匿名 inode 通道 fd（anon_inode:rwproc）。>=0 时内存模块的所有命令改走
     * ioctl(fd, 33, buf)，proc fd 只作为引导/重连入口保留。
     * install_fd 必须由用户态触发，所以它只能靠 proc 通道拿到 —— 不能纯匿名。 */
    int rwproc_anon_fd;
    int rwproc_bp_anon_fd;  /* 断点模块的匿名 fd（同样>=0 时 bp 命令走 ioctl） */
    int rwproc_bp_fd;       /* brk_driver 节点 fd（-1=未打开） */
    uint64_t rwproc_handle; /* 当前 OPEN_PROCESS 的进程句柄（0=未打开） */
    pid_t rwproc_pid;       /* 句柄对应的 pid（换 pid 时自动关旧开新） */
    /* 保护上面两个字段。搜索是多线程的（每个 worker 各自调 driver_read），首次读会
     * 并发走到「还没开 → 开一个」：原来没有锁，几个线程各开一个、只有最后一个被记住，
     * 其余的永久占住驱动侧 64 格里的一格（2026-12-06 实测一个 64 MB 搜索漏 2 格）。 */
    pthread_mutex_t rwproc_open_mtx;
    char rwproc_mem_key[96]; /* 内存模块 auth key（节点名, 空=自动扫描） */
    char rwproc_bp_key[96];  /* 断点模块 auth key */

    /* 共享内存控制环（对端 anon_ring.h）。非 NULL 时内存模块的命令改走环：
     * 请求/payload/结果都是纯内存读写，数据面不再产生 ioctl。装不下的请求回落到 ioctl。
     * ★环是单槽且无并发保护，所有提交都在 g_rwproc_mtx 内串行。 */
    void *rwproc_ring;
    size_t rwproc_ring_size;

    /* X3: 统计计数原子化——KERNEL_STATUS 走快速通道（无锁）在搜索期间读取，
     * 与搜索线程的原子累加并发；_Atomic 消除数据竞争（ARM64 上零额外开销）。
     * 注意这里没有 fallbacks 计数：用户态降级通道（hook/dev/qx）已删除，
     * 驱动失败一律直接报错，不存在"退化路径"，所以也没有可计的东西。 */
    _Atomic uint64_t stat_reads;
    _Atomic uint64_t stat_writes;
    char last_error[256]; /* X3: 快速通道读取容忍撕裂（仅内容短暂不完整, JSON 仍合法） */
    /* last_error 写入时刻（CLOCK_MONOTONIC 毫秒）；0 = 无错误/已清空。成功调用会清空
     * last_error，避免陈旧错误继续挂在 kernel_status 里。本时间戳目前只写不读，留作
     * 后续判"这条错误有多旧"。注意仍有调用点直接写 last_error 而不更新时间戳
     * （如 rwproc_attach 恢复 mem_err），那种情况消息非空但时间戳为 0。 */
    int64_t last_error_at;
    /* 连续"通道级"失败计数（EBADF/ENODEV/ENOTTY/EIO/ENXIO/ETIMEDOUT 这类说明
     * fd 或内核线程已经不可用的错误）。成功一次归零；累计到阈值就把 state 翻成
     * ST_UNAVAILABLE，交给 main.c 的重连线程。业务错误（进程已退出、地址非法、
     * 缓冲不够）不计入，否则一次误读就能把健康通道判死。
     * 写入用 __atomic：读写线程多、重连线程在 g_eng.mtx 内读。 */
    int chan_fail_streak;
} gg_driver_t;

extern int g_ring_enabled;

/* 初始化 KO 后端。mem_key/bp_key 为两模块的 proc 节点 auth key
 * （可 NULL/空 → 自动扫描 /proc 找 <key>/<key> 节点，但节点被隐藏时扫描不到）。 */
int driver_init_rwproc(gg_driver_t *d, const char *mem_key, const char *bp_key);

/* 打开两个 proc 节点 + CMD_INIT_DEVICE_INFO（须在一切读写前调用一次）。
 * 返回 0 成功；负值对应 GGERR_*。 */
int rwproc_attach(gg_driver_t *d);

/* 打开/关闭进程（句柄供 read/write/watch 使用）。0 成功。 */
int rwproc_open_process(gg_driver_t *d, pid_t pid, uint64_t *handle);
int rwproc_close_process(gg_driver_t *d, uint64_t handle);

/* 硬件断点（brk_driver, perf_event 框架）：
 *  start: 装断点 {pid, addr, type(HW_BP_TYPE_*), len} → *bp_id。
 *  get_hits: 取命中（out 数组 cap 个，*real 返回实际数）。模块无清除命令，命中在
 *    断点生命周期内累计，调用方按已消费数去重。
 *  stop: 卸载断点。 */
int rwproc_hwbp_start(gg_driver_t *d, pid_t pid, uint64_t addr, int type, int len, uint64_t *bp_id);
/* 通用批量注册: 驱动内 for_each_thread 枚举进程全部线程并各注册一个断点。
 * ids 返回句柄数组（cap 个）, *count 返回实际注册数。一次调用全覆盖, 不依赖用户态枚举线程。 */
int rwproc_hwbp_start_all(gg_driver_t *d, pid_t pid, uint64_t addr, int type, int len,
                          uint64_t *ids, int cap, int *count);
/* 探测断点模块的命令码基准：GET_NUM_BRPS(3) 返回执行断点槽数。
 * 我们的构建返回 6；0 起始的旧模块会返回 4（那条其实是 GET_NUM_WRPS）。*/
int rwproc_hwbp_probe(gg_driver_t *d);

int rwproc_hwbp_get_hits(gg_driver_t *d, uint64_t bp_id, rwproc_hwbp_hit_item_t *out, int cap,
                         int *real, uint64_t *flags);
int rwproc_hwbp_stop(gg_driver_t *d, uint64_t bp_id);

/* 解除模块隐身（逃生舱），让 rmmod 重新可用。
 * which: 0=内存模块(rw_driver) 1=断点模块(brk_driver)。
 * 返回 0 成功，<0 失败。解除后仍需用户在设备上执行 rmmod。 */
int rwproc_module_unhide(gg_driver_t *d, int which);

/* 自检: 回环读自身静态变量。返回 1=通道 OK, -1=不可用。 */
int driver_self_test(gg_driver_t *d);

/* 跨进程读/写。返回实际字节数；失败返回 -1 并置 last_error。 */
ssize_t driver_read(gg_driver_t *d, pid_t pid, uint64_t addr, void *buf, size_t len);

/* 带 force 的读：force=1 让驱动临时改 PTE 强制读（可用于未驻留页/受限页）。
 * 只有 rwproc 后端有此语义，其余后端忽略。driver_read 等价于 force=0。
 * 注意：force=1 会与目标进程的活跃页竞争，可能触发内核崩溃，只在必要时用。 */
ssize_t driver_read_ex(gg_driver_t *d, pid_t pid, uint64_t addr, void *buf, size_t len, int force);
ssize_t driver_write(gg_driver_t *d, pid_t pid, uint64_t addr, const void *buf, size_t len);
/* 带 force 的写：force=1 允许驱动翻转只读 PTE（COW 页 / 受限页）。
 *
 * 单独一个函数而不给 driver_write 加参数：冻线程每 100ms 调一次写，必须永远走
 * 非 force 路径，force 只该由显式请求触发。
 *
 * 风险：「force 读在这台内核上会 panic」有记录，force 写是否同样危险未验证。
 * 只在可承受重启的设备上单独调用。 */
ssize_t driver_write_force(gg_driver_t *d, pid_t pid, uint64_t addr, const void *buf, size_t len,
                           int force);

/* MEMKO-TOUCH 内核虚拟触摸注入。
 * display 坐标（横屏 2608x1200 逻辑像素）, 驱动内部换算 raw 并注入 input 子系统。
 * 返回 0 成功；-1 失败并置 last_error。 */
int driver_touch_tap(gg_driver_t *d, uint32_t x, uint32_t y, uint32_t hold_ms);
int driver_touch_swipe(gg_driver_t *d, uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2,
                       uint32_t ms);

void driver_close(gg_driver_t *d);

/* 显式重连（KO 卸载/重载/回滚后不必重启 agentd）：
 * close → attach → self_test → anon fd 存活检查。返回 0 成功；负值 GGERR_* 且
 * last_error 有明确原因。必须在引擎锁内调用；旧会话 pid 保留，已装的 hwbp 随旧
 * 模块实例消失，需重新 set。 */
int driver_reconnect(gg_driver_t *d);

/* 状态描述串（供 KERNEL_STATUS 输出） */
const char *driver_state_str(int state);

#ifdef __cplusplus
}
#endif

#endif /* GG_AGENTD_DRIVER_H */
