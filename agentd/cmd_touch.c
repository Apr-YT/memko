/* cmd_touch.c — 内核虚拟触摸注入（自 main.c 拆出，2026-10-23，Phase 2·⑥）
 *
 * 域内命令：GGCMD_GHOST_TAP / GGCMD_GHOST_SWIPE
 *
 * 这两条**不依赖 attach** —— 触摸是系统级输入事件，跟目标进程无关
 * （driver_touch_tap 走的是 rw-driver 的内核注入通道）。
 *
 * 坐标/时长校验（2026-12-07 审查补上，原为已知缺口）：schema 声明了
 * minimum/maximum，但 stdio 直调不经过 schema，这里按 wire_protocol.h 的
 * GG_TOUCH_COORD_MAX / GG_TOUCH_MS_MAX 兜底。原来直接 (uint32_t)valuedouble：
 * 负数与 NaN 的强转是未定义行为，超屏坐标则原样交给驱动。
 */
#include "agentd_internal.h"

#include <stdio.h>
#include <string.h>

/* 取 [0, max] 内的数值。非数字、负数、NaN、超限都返回 -1（NaN 比不进区间）。
 * 调用方传来的 max 都在 uint32_t 范围内，转回 uint32_t 是安全截断。 */
static int touch_num(const cJSON *j, uint32_t max, uint32_t *out) {
    if (!cJSON_IsNumber(j)) return -1;
    double v = j->valuedouble;
    if (!(v >= 0.0 && v <= (double)max)) return -1;
    *out = (uint32_t)v;
    return 0;
}

void h_ghost_tap(int fd, uint32_t seq, cJSON *p) {
    cJSON *jx = cJSON_GetObjectItem(p, "x");
    cJSON *jy = cJSON_GetObjectItem(p, "y");
    uint32_t x = 0, y = 0;
    if (touch_num(jx, GG_TOUCH_COORD_MAX, &x) != 0 || touch_num(jy, GG_TOUCH_COORD_MAX, &y) != 0) {
        send_err(fd, GGCMD_GHOST_TAP, seq, GGERR_BAD_REQUEST,
                 "need x,y: numbers in 0..16383 (display coords)");
        return;
    }
    uint32_t hold = 120;
    cJSON *jh = cJSON_GetObjectItem(p, "hold_ms");
    if (jh && touch_num(jh, GG_TOUCH_MS_MAX, &hold) != 0) {
        send_err(fd, GGCMD_GHOST_TAP, seq, GGERR_BAD_REQUEST, "hold_ms must be 0..60000");
        return;
    }

    if (driver_touch_tap(&g_eng.drv, x, y, hold) != 0) {
        send_err(fd, GGCMD_GHOST_TAP, seq, GGERR_DEGRADED, g_eng.drv.last_error);
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "ok", 1);
    cJSON_AddNumberToObject(r, "x", x);
    cJSON_AddNumberToObject(r, "y", y);
    cJSON_AddNumberToObject(r, "hold_ms", hold);
    send_ok(fd, GGCMD_GHOST_TAP, seq, r);
    cJSON_Delete(r);
}

void h_ghost_swipe(int fd, uint32_t seq, cJSON *p) {
    uint32_t x1 = 0, y1 = 0, x2 = 0, y2 = 0;
    if (touch_num(cJSON_GetObjectItem(p, "x1"), GG_TOUCH_COORD_MAX, &x1) != 0 ||
        touch_num(cJSON_GetObjectItem(p, "y1"), GG_TOUCH_COORD_MAX, &y1) != 0 ||
        touch_num(cJSON_GetObjectItem(p, "x2"), GG_TOUCH_COORD_MAX, &x2) != 0 ||
        touch_num(cJSON_GetObjectItem(p, "y2"), GG_TOUCH_COORD_MAX, &y2) != 0) {
        send_err(fd, GGCMD_GHOST_SWIPE, seq, GGERR_BAD_REQUEST,
                 "need x1,y1,x2,y2: numbers in 0..16383 (display coords)");
        return;
    }
    uint32_t ms = 300;
    cJSON *jm = cJSON_GetObjectItem(p, "ms");
    if (jm) {
        /* 时长 0 的滑动没有意义（插值步数为 0），下限取 1 */
        if (touch_num(jm, GG_TOUCH_MS_MAX, &ms) != 0 || ms == 0) {
            send_err(fd, GGCMD_GHOST_SWIPE, seq, GGERR_BAD_REQUEST, "ms must be 1..60000");
            return;
        }
    }

    if (driver_touch_swipe(&g_eng.drv, x1, y1, x2, y2, ms) != 0) {
        send_err(fd, GGCMD_GHOST_SWIPE, seq, GGERR_DEGRADED, g_eng.drv.last_error);
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "ok", 1);
    send_ok(fd, GGCMD_GHOST_SWIPE, seq, r);
    cJSON_Delete(r);
}
