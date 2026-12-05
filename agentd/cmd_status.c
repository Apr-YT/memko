/* cmd_status.c — 状态域（自 main.c 拆出，2026-10-23，Phase 2·⑦）
 *
 * 域内命令：GGCMD_KERNEL_STATUS / DEVICE_INFO（SUBSCRIBE/RELAY_EVENT 随事件广播删除）
 *
 * **前两个走"快速通道"（无锁执行）**，这是刻意的：大进程搜索期间
 * g_eng.mtx 被长期持有，如果 PING/KERNEL_STATUS 也要排队，探活就会超时，
 * 从外部看像"agentd 挂了"。快速通道用原子读快照，容忍字符串短暂撕裂
 * （JSON 仍合法），换来的是任何时候都能响应。
 *
 * 改这几个 handler 时注意：
 *   - 新增字段如果要跨字段保持一致（比如 total = used + free），快速通道做不到，
 *     要么放弃一致性（标注为"近似值"），要么把命令挪到锁内（会影响探活）。
 *   - SNAP 宏只做 strncpy + 保证 NUL 结尾，不要往里加 strlen 之类的重活。
 */
#include "agentd_internal.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h> /* getuid —— device_info 里判断是否 root */

void h_kernel_status(int fd, uint32_t seq, cJSON *p) {
    gg_driver_t *d = &g_eng.drv;
    const cJSON *opj = cJSON_GetObjectItem(p, "op");
    const char *op = (opj && cJSON_IsString(opj) && opj->valuestring) ? opj->valuestring : "";
    int reconnected = 0;
    /* op=reconnect：显式重建驱动通道（KO 卸载/重载/回滚之后不必重启 agentd）。
     * 这条分支由 main.c 分发器踢出快速通道，执行到这里时已持 g_eng.mtx。
     * 失败一律 send_err（带 last_error），不做"返回旧状态假装没事"的降级。 */
    if (*op) {
        if (strcmp(op, "reconnect") == 0) {
            int rc = driver_reconnect(d);
            if (rc != 0) {
                send_err(fd, GGCMD_KERNEL_STATUS, seq,
                         rc == -GGERR_NOT_FOUND ? GGERR_NOT_FOUND : GGERR_INTERNAL,
                         d->last_error[0] ? d->last_error : "driver reconnect failed");
                return;
            }
            reconnected = 1;
        } else {
            send_err(fd, GGCMD_KERNEL_STATUS, seq, GGERR_BAD_REQUEST,
                     "unknown op (supported: reconnect)");
            return;
        }
    }
    cJSON *r = cJSON_CreateObject();
    /* X3: 本 handler 经快速通道（无锁）执行, 与锁内引擎操作（搜索/attach 等）
     * 并发 —— 整型字段原子读（ARM64 对齐原子读写零额外开销）,
     * 字符串快照容忍撕裂（仅内容短暂不完整, JSON 仍合法）。 */
    int st = __atomic_load_n(&d->state, __ATOMIC_RELAXED);
    uint64_t reads = atomic_load_explicit(&d->stat_reads, memory_order_relaxed);
    uint64_t writes = atomic_load_explicit(&d->stat_writes, memory_order_relaxed);
    int ko_loaded = __atomic_load_n(&d->ko_loaded, __ATOMIC_RELAXED);
    int frozen = freeze_count(&g_eng.freeze);
    int safe = __atomic_load_n(&g_eng.safe_mode, __ATOMIC_RELAXED);
    int shell = __atomic_load_n(&g_eng.shell_enabled, __ATOMIC_RELAXED);
    int s_pid = __atomic_load_n(&g_eng.session_pid, __ATOMIC_RELAXED);
    char err[256], ko_mod[256], ko_file[512], ko_ver[64], s_name[256];
#define SNAP(dst, src)                                                                             \
    do {                                                                                           \
        strncpy((dst), (src), sizeof(dst) - 1);                                                    \
        (dst)[sizeof(dst) - 1] = 0;                                                                \
    } while (0)
    SNAP(err, d->last_error);
    SNAP(ko_mod, d->ko_module);
    SNAP(ko_file, d->ko_file);
    SNAP(ko_ver, d->ko_version);
    SNAP(s_name, g_eng.session_name);
#undef SNAP
    int w_active = __atomic_load_n(&g_watch.active, __ATOMIC_RELAXED);
    int w_pid = __atomic_load_n(&g_watch.pid, __ATOMIC_RELAXED);
    int w_hits = __atomic_load_n(&g_watch.hit_count, __ATOMIC_RELAXED);
    int w_mode = __atomic_load_n(&g_watch.use_driver, __ATOMIC_RELAXED);

    cJSON_AddNumberToObject(r, "state", st);
    cJSON_AddStringToObject(r, "state_str", driver_state_str(st));
    cJSON_AddNumberToObject(r, "reads", (double)reads);
    cJSON_AddNumberToObject(r, "writes", (double)writes);
    cJSON_AddStringToObject(r, "error", err);
    cJSON_AddBoolToObject(r, "drv_ready", ko_loaded ? 1 : 0);
    cJSON_AddStringToObject(r, "drv_id", ko_mod);
    cJSON_AddStringToObject(r, "drv_link", ko_file);
    cJSON_AddStringToObject(r, "drv_rev", ko_ver);
    cJSON_AddNumberToObject(r, "frozen", (double)frozen);
    cJSON_AddBoolToObject(r, "safe_mode", safe ? 1 : 0);
    /* ---- O2 可观测性扩展：只读暴露已有字段, 零行为变化 ----
     * 这些字段经 memko_status 的 kernel 子对象透传到 PC 端,
     * 无需改 PC 端 local_status()（它整对象透传 ks）。 */
    cJSON_AddBoolToObject(r, "shell_enabled", shell ? 1 : 0);
    cJSON_AddNumberToObject(r, "session_pid", (double)s_pid);
    cJSON_AddStringToObject(r, "session_name", s_name);
    cJSON_AddBoolToObject(r, "watch_active", w_active ? 1 : 0);
    cJSON_AddNumberToObject(r, "watch_pid", (double)w_pid);
    cJSON_AddNumberToObject(r, "watch_hits", (double)w_hits);
    /* 0=ptrace 1=QX驱动 2=brk-driver 驱动（见 watch.h use_driver 注释） */
    cJSON_AddNumberToObject(r, "watch_mode", (double)w_mode);
    /* 显式重连的结果：true 表示本次调用的 op=reconnect 成功，上面的
     * state/ko_loaded/anon 信息全部来自**重连之后**重新建立的通道。 */
    if (reconnected) cJSON_AddBoolToObject(r, "reconnected", 1);
    send_ok(fd, GGCMD_KERNEL_STATUS, seq, r);
    cJSON_Delete(r);
}

/* cmd_view.c / cmd_shell.c 的 handler 声明统一在 agentd_internal.h，
 * 本文件不再重复前置声明（拆分期残留，重复声明与头文件不一致时编译器不报错）。 */

void h_device_info(int fd, uint32_t seq, cJSON *p) {
    cJSON *r = cJSON_CreateObject();
    /* X3: 快速通道无锁执行, state 原子读（attach/self_test 锁内写） */
    int st = __atomic_load_n(&g_eng.drv.state, __ATOMIC_RELAXED);
    cJSON_AddStringToObject(r, "agentd", "1.0.0");
    cJSON_AddStringToObject(r, "arch", "arm64");
    cJSON_AddNumberToObject(r, "root", getuid() == 0 ? 1 : 0);
    cJSON_AddNumberToObject(r, "drv_state", st);
    cJSON_AddStringToObject(r, "drv_state_str", driver_state_str(st));
    send_ok(fd, GGCMD_DEVICE_INFO, seq, r);
    cJSON_Delete(r);
}

/* 解除内核模块隐身 —— 让 rmmod 重新可用。
 *
 * 两个 KO 都开了 CONFIG_HIDE_BY_DEFAULT：init 里 list_del_init 把模块从内核
 * module 链表摘掉，于是 rmmod 永远报 module not found、module_exit 永不执行、
 * /proc 节点永久残留。之前没有出口，换驱动版本只能重启设备。
 *
 * 本命令只做「反隐藏」这一步（把模块挂回链表 + sysfs），**不卸载**：
 * 真正卸载要先停 agentd（否则 /proc 节点被占用，rmmod 会失败），
 * 再在设备上执行 rmmod <模块名>。两步分开是有意的 —— 卸载是不可逆的，
 * 不该由一条远程命令顺带做掉。
 */
void h_module_unhide(int fd, uint32_t seq, cJSON *p) {
    const cJSON *jm = cJSON_GetObjectItem(p, "module");
    const char *which = (cJSON_IsString(jm) && jm->valuestring[0]) ? jm->valuestring : "";
    cJSON *r = cJSON_CreateObject();

    if (!strcmp(which, "mem") || !strcmp(which, "brk")) {
        int is_brk = !strcmp(which, "brk");
        int rc = rwproc_module_unhide(&g_eng.drv, is_brk);
        cJSON_AddBoolToObject(r, "unhidden", rc == 0);
        cJSON_AddStringToObject(r, "module", which);
        if (rc != 0)
            cJSON_AddStringToObject(r, "error",
                                    is_brk
                                        ? "breakpoint module node unavailable or command rejected"
                                        : "memory module node unavailable or command rejected");
        else
            cJSON_AddStringToObject(r, "info",
                                    "module is visible again; stop agentd then run: rmmod <name>");
    } else {
        cJSON_AddBoolToObject(r, "unhidden", 0);
        cJSON_AddStringToObject(r, "error", "module must be \"mem\" or \"brk\"");
    }
    send_ok(fd, GGCMD_MODULE_UNHIDE, seq, r);
    cJSON_Delete(r);
}
