/* agentd_internal.h — agentd 内部共享声明
 *
 * main.c 按域拆成 cmd_*.c 之后，各 handler 都紧耦合 g_eng 单例与 send_ok/send_err。
 * 本头文件收敛拆分边界上的共享物：gg_engine_t、g_eng/g_watch 外部声明、帧收发 API、
 * log_msg。
 *
 * 纪律：
 *   - 只放跨翻译单元共享的声明，不放实现（纯头文件，无静态定义）。
 *   - main.c 保留定义与所有权，cmd_*.c 只消费。
 *   - dispatch 仍在 main.c，本头文件不引入用户态回退路径。
 */
#ifndef GG_ENGINE_INTERNAL_H
#define GG_ENGINE_INTERNAL_H

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#include "third_party/cJSON.h"
#include "driver.h"
#include "freeze.h"
#include "search.h"
#include "watch.h"
#include "../shared/wire_protocol.h"

/* ---------------- 事件广播遗留覆写（已删除，AI 主力走 pull） ---------------- */
#define EVENT_RESULTS_UPDATE() ((void)0)
#define EVENT_SESSION_CHANGE(s, p, n) ((void)0)
#define EVENT_WATCH_HIT(h) ((void)0)
#define EVENT_SEARCH_UPDATE(p, c) ((void)0)

/* ---------------- 引擎单例（定义在 main.c） ---------------- */

/* 一条客户端连接自带的上下文。结果集按连接记账：UI 与 MCP 服务器各开一条连接，
 * 各看各的结果 / 模糊快照 / undo 栈，谁 attach 同一个目标都不会清掉对方的。
 * attach 目标仍然是全局唯一的（驱动句柄、freeze、watch 都是单例），所以换目标或
 * 目标退出时，所有连接的结果集一起清 —— 它们里面的地址都属于旧进程。 */
typedef struct gg_conn {
    int fd;
    int authed; /* 本连接是否已通过 GGCMD_AUTH；未认证只放行 PING/AUTH */
    gg_results_t results;
    struct gg_conn *next;
} gg_conn_t;

typedef struct gg_engine {
    gg_driver_t drv;
    gg_freeze_t freeze;
    pid_t session_pid; /* -1 = 未附加 */
    /* attach 时目标的 starttime。每个请求分发前比对，用来识别 pid 复用：
     * 目标退出后 pid 会被回收再分配，session_pid 仍"有效"却已指向别的进程。 */
    uint64_t session_starttime;
    char session_name[256];
    /* 当前正在处理请求的那条连接的结果集。只在持有 mtx 时有效（dispatch 进锁后
     * 指向该连接）；handler 里一律通过它访问，不自己记连接。 */
    gg_results_t *results;
    gg_conn_t *conns; /* 活跃连接链表，session_drop 换目标时逐个清结果集 */
    size_t result_cap;
    int safe_mode; /* 只读会话 */
    int shell_enabled;
    pthread_mutex_t mtx; /* 串行化所有 handler */
    FILE *logf;
} gg_engine_t;

extern gg_engine_t g_eng;
extern gg_watch_t g_watch; /* 硬件断点监视（CE 式"什么访问了这个地址"） */

/* ---------------- 帧收发 ----------------
 * read_full / send_full 在 main.c（读写原始字节，与 socket 生命周期绑定）；
 * send_frame / send_ok / send_err 已搬到 wire_io.c（2026-10-23）。 */

int read_full(int fd, void *buf, size_t len);
int send_full(int fd, const void *buf, size_t len);
int send_frame(int fd, uint16_t cmd, uint32_t seq, uint32_t flags, char *payload, size_t plen);
void send_ok(int fd, uint16_t cmd, uint32_t seq, cJSON *res);
void send_err(int fd, uint16_t cmd, uint32_t seq, int code, const char *msg);

/* ---------------- 日志（实现在 main.c，driver.c 已在用） ---------------- */

void log_msg(const char *fmt, ...);

/* ---------------- 参数解析 helper（实现位于 main.c） ---------------- */

/* 严格解析地址字符串（"0x..." / 十进制）。返回 1 成功、0 非法；out 可为 NULL。
 *
 * 原先各处裸 strtoull 让非法输入一律得到 0，然后拿地址 0 去读内存，调用方看到的是
 * "读失败"而不是"地址写错了"。dispatch 在分发前统一校验 addr/base/pc/fp/sp/lr。 */
int parse_u64_strict(const char *s, uint64_t *out);

/* force 布尔参数解析（只接受 0/1）。实现在 main.c。 */
int parse_force(const cJSON *p);

/* ---------------- 参数解析 helper（跨域共用，实现在 main.c） ----------------
 *   parse_vt         值类型（数字 1-7 或 byte/word/dword 字符串），被搜索、读、写、
 *                    冻结、指针扫描五个域用到。
 *   j_scalar_str     cJSON 标量（数字/字符串/布尔）→ 字符串。写类命令的 value 两种
 *                    形态都有，必须统一入口。
 *   parse_value_str  值字符串 → u64（带 endptr 校验）。
 *   j_addr_u64       地址节点 → u64，吃 "0x..." 与 JSON 数字。数组元素里的地址走不到
 *                    dispatch 的顶层地址闸门，只能靠它。 */
int parse_vt(const cJSON *p, int def);
const char *j_scalar_str(cJSON *node, char *buf, size_t bufsz);
uint64_t parse_value_str(int vtype, const char *s, int *ok);
int j_addr_u64(cJSON *node, uint64_t *out);

/* type/region 无效值的统一报错文案（搜索/读/写/冻结共用，避免各处措辞漂移） */
#define VT_HINT "type: 1-7 或 byte/word/dword/qword/float/double/bytes"
#define REGION_HINT "region: 1-3 或 anonymous/writable/all"

/* ---------------- 外迁命令 handler（实现见各自的 cmd_*.c） ---------------- */

/* cmd_search.c — 搜索与结果集 */
void h_search(int fd, uint32_t seq, cJSON *p);
void h_search_range(int fd, uint32_t seq, cJSON *p);
void h_unknown_init(int fd, uint32_t seq, cJSON *p);
void h_refine(int fd, uint32_t seq, cJSON *p);
void h_result_count(int fd, uint32_t seq, cJSON *p);
void h_results_save(int fd, uint32_t seq, cJSON *p); /* 结果集落盘（跨会话恢复） */
void h_results_load(int fd, uint32_t seq, cJSON *p);
void h_results_refresh(int fd, uint32_t seq, cJSON *p); /* 手动刷新（重置 refine 基线） */
void h_get_results(int fd, uint32_t seq, cJSON *p);
void h_clear_results(int fd, uint32_t seq, cJSON *p);
void h_set_results(int fd, uint32_t seq, cJSON *p);
void h_filter_results(int fd, uint32_t seq, cJSON *p);
/* screen.c — 屏幕区域抓取（raw 流 + ROI 降采样灰度，不做 OCR） */
void h_screenshot_roi(int fd, uint32_t seq, cJSON *p);

/* cmd_mem.c — 内存读写 / 冻结 / 暂停恢复 */
void h_read(int fd, uint32_t seq, cJSON *p);
void h_read_bytes(int fd, uint16_t cmd, uint32_t seq, cJSON *p); /* READ_BYTES 与 HEX_DUMP 共用 */
void h_write(int fd, uint32_t seq, cJSON *p);
void h_freeze(int fd, uint32_t seq, cJSON *p);
void h_freeze_save(int fd, uint32_t seq, cJSON *p); /* 冻结表落盘（跨会话恢复） */
void h_freeze_load(int fd, uint32_t seq, cJSON *p);
void h_unfreeze(int fd, uint32_t seq, cJSON *p);
void h_freeze_results(int fd, uint32_t seq, cJSON *p);
void h_pause_resume(int fd, uint32_t seq, cJSON *p, int pause);
/* 内存区域快照：dump 落盘备份（只读操作），restore 写回（写操作，safe_mode 拒绝）。
 * 残缺即失败：短读/短写/FNV 不符一律报错，不产出残缺备份、不写回坏数据。 */
void h_region_dump(int fd, uint32_t seq, cJSON *p);
void h_region_restore(int fd, uint32_t seq, cJSON *p);
void h_dump_list(int fd, uint32_t seq, cJSON *p);
void h_region_diff(int fd, uint32_t seq, cJSON *p); /* 区域差异比较（CE compare memory） */

/* cmd_view.c — 内存视图 / 符号解析 / 指针链
 * （这三条本来以"前置声明"形式写在 main.c 的 h_kernel_status 之后，
 *   Phase 2 拆分时随区间一起被删过一次，现在收到这里统一管理。） */
void h_view_memory(int fd, uint32_t seq, cJSON *p);
void h_resolve_symbol(int fd, uint32_t seq, cJSON *p);
void h_pointer_chain(int fd, uint32_t seq, cJSON *p);

/* cmd_shell.c — 安全 shell（白名单 argv 直执行，不经 sh）
 * 实现里自己去解析 argv 白名单，dispatch 只负责鉴权/降级判断。
 * 注意：这条只在 g_eng.shell_enabled 时才会被 dispatch 放行。 */
void h_shell(int fd, uint32_t seq, cJSON *p);

/* ---------------- 出站帧（实现在 wire_io.c） ---------------- */

/* 出站帧全局串行锁：多连接线程 + 分片组共用。定义在 wire_io.c。 */
extern pthread_mutex_t g_send_mtx;

/* 分片发送：客户端没声明 frag 能力时不要调（旧客户端看不懂 GGWF_MORE）。 */
int send_frame_fragmented(int fd, uint16_t cmd, uint32_t seq, uint32_t flags, const char *payload,
                          size_t plen);

/* ---------------- 分片注册表（定义在 wire_io.c，从 events.c 搬来） ----------------
 * 客户端是否声明过能重组分片响应（AUTH 带 "frag":1）。
 * 被 wire_io.c 的 send_ok 超长分支查询。 */
int client_supports_frag(int fd);
void clients_register(int fd);
void clients_unregister(int fd);
void clients_set_frag(int fd, int on);

/* ---------------- wire 鉴权（实现在 wire_auth.c） ---------------- */

/* ---------------- 部署根目录（运行期推导） ----------------
 * 所有落盘路径（results/freezes/dumps/wire.key.ephemeral）都以部署根目录为前缀，
 * 由 /proc/self/exe 的目录部分推导 —— 二进制里不再出现 /data/adb/memko 这种
 * 可直接 strings 命中的字面量。定义在 main.c，main() 一开始就解析完。 */
extern char g_deploy_root[192];
/* 拼出 <root>/<rel>，rel 可带 printf 格式。 */
void gg_deploy_path(char *out, size_t outsz, const char *rel, ...);
/* <root>/wire.key.ephemeral（原来写死的宏改为函数） */
const char *gg_ephemeral_key_path(void);

/* 临时密钥落盘位置与长度。main() 启动时打印这个路径，所以要放在头里。 */
#define GG_WIRE_KEY_BYTES 16 /* 128 位，hex 后 32 字符 */

/* 共享密钥（hex）。定义在 wire_auth.c，main() 启动时写入。 */
extern char g_wire_key[65];
/* 1 = 本次用的是自动生成的临时 key（会出现在 AUTH 响应和启动日志里）。 */
extern int g_wire_key_ephemeral;

int read_key_file(const char *path, char *out, size_t outsz);
int load_or_create_ephemeral_key(char *out, size_t outsz);

/* 握手：成功后把 *authed 置 1，dispatch 才放行其余命令。
 * 同时把该连接的读超时从"未认证的短超时"放宽到正常值（实现在 main.c）。 */
void h_auth(int fd, uint32_t seq, cJSON *p, int *authed);
void conn_arm_idle_timeout(int fd);

/* ---------------- 进程/会话域（实现在 cmd_proc.c） ---------------- */

/* session_guard 由 dispatch 在 g_eng.mtx 锁内、switch 之前调用；
 * session_drop 由 session_guard 与 attach/detach 调用。
 * 调用顺序见 cmd_proc.c 顶部注释。 */
pid_t resolve_pid(cJSON *p);
int session_guard(void);
void session_drop(const char *reason);

void h_ping(int fd, uint32_t seq, cJSON *p);
void h_self_test(int fd, uint32_t seq, cJSON *p);
void h_list_processes(int fd, uint32_t seq, cJSON *p);
void h_attach(int fd, uint32_t seq, cJSON *p);
void h_detach(int fd, uint32_t seq, cJSON *p);
void h_target_info(int fd, uint32_t seq, cJSON *p);
void h_module_list(int fd, uint32_t seq, cJSON *p);

/* ---------------- 分析域（实现在 cmd_analyze.c） ---------------- */

/* hwbp 运行时开关：定义在 main.c（main() 的 --hwbp 参数解析写），
 * h_watch 读。g_hwbp_probe: -1 未探测 / 0 不安全 / 1 可用。
 * 探测有副作用（会往断点槽注册），一次进程生命周期只探一次，别每请求重探。 */
extern int g_hwbp_allowed;
extern int g_hwbp_probe;
extern int g_hwbp_probe_rc;

void h_disassemble(int fd, uint32_t seq, cJSON *p);
void h_aob_resolve(int fd, uint32_t seq, cJSON *p);
void h_watch(int fd, uint32_t seq, cJSON *p);
void h_module_base(int fd, uint32_t seq, cJSON *p);
void h_calc_offset(int fd, uint32_t seq, cJSON *p);
void h_pointer_scan(int fd, uint32_t seq, cJSON *p);
void h_pointer_path(int fd, uint32_t seq, cJSON *p);

/* watch_hit_json: 把一次断点命中转成 JSON（watch poll 直接用） */
cJSON *watch_hit_json(const gg_watch_hit_t *h);

/* ---------------- 虚拟触摸（实现在 cmd_touch.c） ---------------- */

/* 不依赖 attach：触摸是系统级输入，走 driver 的内核注入通道。 */
void h_ghost_tap(int fd, uint32_t seq, cJSON *p);
void h_ghost_swipe(int fd, uint32_t seq, cJSON *p);

/* ---------------- 状态域（实现在 cmd_status.c） ---------------- */

/* h_kernel_status / h_device_info 走无锁快速通道（见 cmd_status.c 顶部说明）。
 * SUBSCRIBE/RELAY_EVENT 两个 handler 随事件广播系统一起删除，dispatch 里
 * 这三个 cmd 现在走统一报错（"command removed: events subsystem..."）。 */
void h_kernel_status(int fd, uint32_t seq, cJSON *p);
void h_device_info(int fd, uint32_t seq, cJSON *p);

/* 解除内核模块隐身（逃生舱），让 rmmod 重新可用。只解除隐身，不卸载。 */
void h_module_unhide(int fd, uint32_t seq, cJSON *p);

#endif /* GG_ENGINE_INTERNAL_H */
