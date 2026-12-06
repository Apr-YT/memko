/* cmd_mem.c — 内存读写 / 冻结 / 暂停恢复
 *
 * 命令：READ / READ_BYTES / HEX_DUMP / WRITE / FREEZE / UNFREEZE / FREEZE_RESULTS /
 * PAUSE / RESUME。
 *
 * 三个容易改错的地方：
 *   - h_read_bytes 的 cmd 由调用方传入（READ_BYTES 与 HEX_DUMP 共用），响应帧必须回填
 *     请求里的那个 cmd。
 *   - 写类命令逐条校验 vt_size，0 字节会被计成"成功"。
 *   - safe_mode 是只读闸门：write / freeze 必须在入口拒绝。
 */
#include "agentd_internal.h"
#include "freeze.h"
#include "dump.h"
#include "process.h"

#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void h_read(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_READ, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    const char *as =
        cJSON_GetObjectItem(p, "addr") ? cJSON_GetObjectItem(p, "addr")->valuestring : NULL;
    int type = parse_vt(p, VT_DWORD);
    if (type < 0) {
        send_err(fd, GGCMD_READ, seq, GGERR_BAD_REQUEST, "invalid " VT_HINT);
        return;
    }
    if (!as) {
        send_err(fd, GGCMD_READ, seq, GGERR_BAD_REQUEST, "addr required");
        return;
    }
    int sz = vt_size(type);
    /* VT_BYTES 的 vt_size 是 0：拿它做单值读会以 0 长度调驱动，再把零初始化的 buf 当结果 */
    if (sz <= 0) {
        send_err(fd, GGCMD_READ, seq, GGERR_BAD_REQUEST,
                 "type bytes not supported for single-value read (use memko_read_bytes)");
        return;
    }
    uint64_t addr = strtoull(as, NULL, 0);
    uint8_t buf[8] = {0};
    ssize_t got =
        driver_read_ex(&g_eng.drv, g_eng.session_pid, addr, buf, (size_t)sz, parse_force(p));
    if (got < 0) {
        send_err(fd, GGCMD_READ, seq, GGERR_PERM, g_eng.drv.last_error);
        return;
    }
    /* 短读不能当成功：buf 是零初始化的，1/4 字节会把"页读不到"报成"值是 0" */
    if (got != (ssize_t)sz) {
        char msg[128];
        snprintf(msg, sizeof(msg), "short read: %lld of %d bytes (page not resident?)",
                 (long long)got, sz);
        send_err(fd, GGCMD_READ, seq, GGERR_INTERNAL, msg);
        return;
    }
    cJSON *r = cJSON_CreateObject();
    uint64_t raw = read_bits(buf, type);
    cJSON_AddNumberToObject(r, "value", (double)raw);
    /* 整数类型另给精确十六进制：value 走 JSON double，qword ≥ 2^53 会丢低位
     * （0xFFFFFFFFFFFFFFF0 回成 18446744073709552000）。与 get_results 的 value_hex 对齐，
     * value 仍保留数字类型，现有调用方不受影响（2026-12-07 审查补）。 */
    if (type == VT_BYTE || type == VT_WORD || type == VT_DWORD || type == VT_QWORD) {
        char vhex[24];
        snprintf(vhex, sizeof(vhex), "0x%llx", (unsigned long long)raw);
        cJSON_AddStringToObject(r, "value_hex", vhex);
    }
    cJSON_AddNumberToObject(r, "bytes", (double)got);
    send_ok(fd, GGCMD_READ, seq, r);
    cJSON_Delete(r);
}

/* cmd 由调用方传入：HEX_DUMP 与 READ_BYTES 共用本函数，响应帧的 cmd 必须
 * 回填请求里的那个值。旧实现硬编码 GGCMD_READ_BYTES，导致 memko_hex_dump 的
 * 响应 cmd=16 而请求是 17 —— 违反「响应 cmd 回填请求 cmd」的协议约定。 */
void h_read_bytes(int fd, uint16_t cmd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, cmd, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    const char *as =
        cJSON_GetObjectItem(p, "addr") ? cJSON_GetObjectItem(p, "addr")->valuestring : NULL;
    double len_d = cJSON_GetObjectItem(p, "len") ? cJSON_GetObjectItem(p, "len")->valuedouble : 64;
    if (!as) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "addr required");
        return;
    }
    /* len 走 double 再转 size_t：负数/0 会变成巨大值或 0 长度。必须先判范围再转。 */
    if (!(len_d >= 1)) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "len must be >= 1");
        return;
    }
    size_t len = (size_t)len_d;
    if (len > GG_SEARCH_CHUNK) len = GG_SEARCH_CHUNK; /* 单次读上限 256KB（= RWPROC_MAX_IO） */
    uint64_t addr = strtoull(as, NULL, 0);
    uint8_t *buf = malloc(len);
    if (!buf) {
        send_err(fd, cmd, seq, GGERR_INTERNAL, "out of memory");
        return;
    }
    ssize_t got = driver_read_ex(&g_eng.drv, g_eng.session_pid, addr, buf, len, parse_force(p));
    cJSON *r = cJSON_CreateObject();
    if (got < 0) {
        cJSON_AddStringToObject(r, "hex", "");
        cJSON_AddNumberToObject(r, "bytes", 0);
        cJSON_AddStringToObject(r, "error", g_eng.drv.last_error);
    } else {
        char *hex = malloc((size_t)got * 2 + 1);
        if (!hex) {
            free(buf);
            send_err(fd, cmd, seq, GGERR_INTERNAL, "out of memory");
            return;
        }
        for (ssize_t i = 0; i < got; i++) snprintf(hex + i * 2, 3, "%02x", buf[i]);
        cJSON_AddStringToObject(r, "hex", hex);
        cJSON_AddNumberToObject(r, "bytes", (double)got);
        free(hex);
        /* got==0 不是"读到全零"，而是内核判定该页读不了。rwproc 走 is_force=0
         * （不翻转 PTE，避免与目标进程活跃页竞争导致内核崩溃），所以**已被回收的
         * 文件页读不到**。不解释清楚会被当成工具坏了。 */
        if (got == 0)
            cJSON_AddStringToObject(
                r, "note",
                "read 0 bytes: page not resident (is_force=0 does not flip PTE). "
                "Try an address in an executing/active mapping, or memko_search_range within a "
                "mapped region");
    }
    free(buf);
    send_ok(fd, cmd, seq, r);
    cJSON_Delete(r);
}

void h_write(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.safe_mode) {
        send_err(fd, GGCMD_WRITE, seq, GGERR_SAFE_MODE, "safe mode: write denied");
        return;
    }
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_WRITE, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    const char *as =
        cJSON_GetObjectItem(p, "addr") ? cJSON_GetObjectItem(p, "addr")->valuestring : NULL;
    int type = parse_vt(p, VT_DWORD);
    char vbuf[64];
    const char *vs = j_scalar_str(cJSON_GetObjectItem(p, "value"), vbuf, sizeof(vbuf));
    if (!as || !vs) {
        send_err(fd, GGCMD_WRITE, seq, GGERR_BAD_REQUEST, "addr+value required");
        return;
    }
    int ok = 0;
    uint64_t value = parse_value_str(type, vs, &ok);
    if (!ok) {
        send_err(fd, GGCMD_WRITE, seq, GGERR_BAD_REQUEST, "bad value");
        return;
    }
    int sz = vt_size(type);
    if (sz <= 0) {
        send_err(fd, GGCMD_WRITE, seq, GGERR_BAD_REQUEST,
                 "type bytes not supported for single-value write");
        return;
    }
    uint64_t addr = strtoull(as, NULL, 0);
    uint8_t buf[8];
    encode_value_local(type, value, buf);
    /* force：允许驱动翻转只读 PTE（COW 页/受限页）。默认 0 —— 与旧行为一致。
     * 为什么要它：VMA 可写、页也驻留，但 PTE 是 fork 后未写的只读 COW 页时，
     * 非 force 写会由驱动 break 出 0 字节（2026-12-01 真机复现）。 */
    cJSON *jf = cJSON_GetObjectItem(p, "force");
    int force = (jf && (cJSON_IsTrue(jf) || (cJSON_IsNumber(jf) && jf->valueint != 0))) ? 1 : 0;
    ssize_t w = driver_write_force(&g_eng.drv, g_eng.session_pid, addr, buf, (size_t)sz, force);
    if (w < 0) {
        send_err(fd, GGCMD_WRITE, seq, GGERR_PERM, g_eng.drv.last_error);
        return;
    }
    /* 短写必须报错：只判 <0 会把"只落进 2/4 字节"回报成成功，调用方以为改完了 */
    if (w != (ssize_t)sz) {
        char msg[128];
        snprintf(msg, sizeof(msg), "short write: %lld of %d bytes", (long long)w, sz);
        send_err(fd, GGCMD_WRITE, seq, GGERR_INTERNAL, msg);
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "bytes", (double)w);
    send_ok(fd, GGCMD_WRITE, seq, r);
    cJSON_Delete(r);
}

void h_freeze(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.safe_mode) {
        send_err(fd, GGCMD_FREEZE, seq, GGERR_SAFE_MODE, "safe mode: freeze denied");
        return;
    }
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_FREEZE, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    const char *as =
        cJSON_GetObjectItem(p, "addr") ? cJSON_GetObjectItem(p, "addr")->valuestring : NULL;
    int type = parse_vt(p, VT_DWORD);
    char vbuf[64];
    const char *vs = j_scalar_str(cJSON_GetObjectItem(p, "value"), vbuf, sizeof(vbuf));
    if (!as || !vs) {
        send_err(fd, GGCMD_FREEZE, seq, GGERR_BAD_REQUEST, "addr+value required");
        return;
    }
    int ok = 0;
    uint64_t value = parse_value_str(type, vs, &ok);
    if (!ok) {
        send_err(fd, GGCMD_FREEZE, seq, GGERR_BAD_REQUEST, "bad value");
        return;
    }
    int sz = vt_size(type);
    /* vt_size(VT_BYTES)=0：冻结一个 0 长度的值只会让冻结线程空转，且表项永不清除 */
    if (sz <= 0) {
        send_err(fd, GGCMD_FREEZE, seq, GGERR_BAD_REQUEST, "type bytes not supported for freeze");
        return;
    }
    uint8_t buf[8];
    encode_value_local(type, value, buf);
    if (freeze_add(&g_eng.freeze, strtoull(as, NULL, 0), buf, (size_t)sz) < 0) {
        send_err(fd, GGCMD_FREEZE, seq, GGERR_INTERNAL, "freeze table full");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "frozen", (double)freeze_count(&g_eng.freeze));
    send_ok(fd, GGCMD_FREEZE, seq, r);
    cJSON_Delete(r);
}

void h_unfreeze(int fd, uint32_t seq, cJSON *p) {
    const char *as =
        cJSON_GetObjectItem(p, "addr") ? cJSON_GetObjectItem(p, "addr")->valuestring : NULL;
    if (as)
        freeze_remove(&g_eng.freeze, strtoull(as, NULL, 0));
    else
        freeze_clear(&g_eng.freeze);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "frozen", (double)freeze_count(&g_eng.freeze));
    send_ok(fd, GGCMD_UNFREEZE, seq, r);
    cJSON_Delete(r);
}

/* 批量冻结当前结果集（GGCMD_FREEZE_RESULTS）。
 *
 * 带 value：全冻成该值。不带：逐条读当前值再冻结（"锁住现状"），候选收敛到几十个后最常用。
 *
 * 三条不能随手改：
 *   1. 冻结表只有 GG_FREEZE_MAX(256) 槽，超出的不冻结并回报 truncated —— 静默丢弃会让
 *      调用方以为全冻上了，看到值还在变也查不出原因。
 *   2. 别为了"能冻更多"调大上限：freeze_loop 是 100ms 全量重写，256 条已是 2560 次驱动
 *      写/秒，表再大单轮就超过周期，反过来拖慢目标进程。
 *   3. 短读的条目 skip。冻结一个读不到的值等于凭空造值，下一轮会把这个假值写进目标内存。 */
void h_freeze_results(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.safe_mode) {
        send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_SAFE_MODE, "safe mode: freeze denied");
        return;
    }
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    /* 模糊搜索结果在 addrs 里是物化后的候选地址；不物化就冻结一批过期的候选 */
    if (g_eng.results->fuzzy_active) results_materialize(g_eng.results);
    if (!g_eng.results->addrs || g_eng.results->count == 0) {
        send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_BAD_REQUEST, "no results (search first)");
        return;
    }
    /* def=0 用来区分"调用方没给 type"（→ 取结果集自身类型）与"给了非法值"（→ -1 报错）。
     * 不能默认成 VT_DWORD：qword 结果集会被写成半个值。 */
    int type = parse_vt(p, 0);
    if (type == 0) {
        type = g_eng.results->exact_vt > 0 ? g_eng.results->exact_vt : g_eng.results->fuzzy_vt;
    }
    if (type < 0) {
        send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_BAD_REQUEST, "invalid " VT_HINT);
        return;
    }
    int sz = vt_size(type);
    if (sz <= 0) {
        send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_BAD_REQUEST,
                 "type bytes not supported for freeze");
        return;
    }

    uint8_t buf[8];
    int fixed = 0;
    const cJSON *jv = cJSON_GetObjectItem(p, "value");
    if (jv) {
        char vbuf[64];
        int ok = 0;
        uint64_t value = parse_value_str(type, j_scalar_str((cJSON *)jv, vbuf, sizeof(vbuf)), &ok);
        if (!ok) {
            send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_BAD_REQUEST, "bad value");
            return;
        }
        encode_value_local(type, value, buf);
        fixed = 1;
    }

    /* 可选 offset（默认 0）：limit 从结果集第 offset 条起算。
     * 不传时走的仍是原来的「从头算」语义 —— 请求/响应逐字节不变。
     * UI 翻到第 2 页再点批量冻结时必须带它，否则冻的是头部 N 条。 */
    const cJSON *jo = cJSON_GetObjectItem(p, "offset");
    uint64_t offset = 0;
    if (jo) {
        if (!cJSON_IsNumber(jo) || jo->valuedouble < 0 || jo->valuedouble > 1e15) {
            send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_BAD_REQUEST,
                     "offset must be a non-negative integer");
            return;
        }
        offset = (uint64_t)jo->valuedouble;
        /* 越界宁可报错：静默冻 0 条会被当成"已经冻过了"，排查成本比明确失败高。 */
        if (offset >= (uint64_t)g_eng.results->count) {
            char msg[112];
            snprintf(msg, sizeof(msg), "offset out of range (offset=%llu, total=%zu)",
                     (unsigned long long)offset, g_eng.results->count);
            send_err(fd, GGCMD_FREEZE_RESULTS, seq, GGERR_BAD_REQUEST, msg);
            return;
        }
    }
    size_t limit = 0; /* 0 = 到末尾 */
    const cJSON *jl = cJSON_GetObjectItem(p, "limit");
    if (jl && jl->valuedouble >= 1) limit = (size_t)jl->valuedouble;
    size_t start = 0;
    size_t want = results_batch_range(g_eng.results->count, offset, limit, &start);

    size_t room = freeze_count(&g_eng.freeze) < GG_FREEZE_MAX
                      ? GG_FREEZE_MAX - freeze_count(&g_eng.freeze)
                      : 0;
    size_t done = 0, skipped = 0, truncated = 0;
    for (size_t i = 0; i < want; i++) {
        if (done >= room) {
            truncated = want - i;
            break;
        }
        uint64_t addr = g_eng.results->addrs[start + i];
        if (!fixed) {
            ssize_t got = driver_read(&g_eng.drv, g_eng.session_pid, addr, buf, (size_t)sz);
            if (got != (ssize_t)sz) {
                skipped++;
                continue;
            }
        }
        if (freeze_add(&g_eng.freeze, addr, buf, (size_t)sz) < 0) {
            skipped++;
            continue;
        }
        done++;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "frozen_new", (double)done);
    cJSON_AddNumberToObject(r, "frozen_total", (double)freeze_count(&g_eng.freeze));
    cJSON_AddNumberToObject(r, "skipped", (double)skipped);
    cJSON_AddNumberToObject(r, "truncated", (double)truncated);
    cJSON_AddNumberToObject(r, "capacity", (double)GG_FREEZE_MAX);
    /* 只有请求带了 offset 才回显：老客户端的响应保持原样（字段级逐字节一致）。 */
    if (jo) {
        cJSON_AddNumberToObject(r, "offset", (double)start);
        cJSON_AddNumberToObject(r, "total", (double)g_eng.results->count);
    }
    send_ok(fd, GGCMD_FREEZE_RESULTS, seq, r);
    cJSON_Delete(r);
}

void h_pause_resume(int fd, uint32_t seq, cJSON *p, int pause) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, pause ? GGCMD_PAUSE : GGCMD_RESUME, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    int sig = pause ? SIGSTOP : SIGCONT;
    int rc = kill(g_eng.session_pid, sig);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "signal", sig);
    cJSON_AddNumberToObject(r, "rc", rc);
    send_ok(fd, pause ? GGCMD_PAUSE : GGCMD_RESUME, seq, r);
    cJSON_Delete(r);
}

/* ---------------- 冻结表持久化（GGCMD_FREEZE_SAVE / GGCMD_FREEZE_LOAD） ----------------
 * 挂机锁血场景 agentd 重启即冻结全断。落盘同 results save/load：
 * /data/adb/memko/freezes/<name>.json，纯函数在 freeze.c。
 * load 填表后循环线程（attach 时已起）下一轮就写回：safe_mode 必须拒。 */
void h_freeze_save(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_FREEZE_SAVE, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    cJSON *jn = cJSON_GetObjectItem(p, "name");
    if (!cJSON_IsString(jn) || !gg_safe_result_name(jn->valuestring)) {
        send_err(fd, GGCMD_FREEZE_SAVE, seq, GGERR_BAD_REQUEST,
                 "name required: [A-Za-z0-9._-]{1,64}");
        return;
    }
    char *json_t = freeze_serialize(&g_eng.freeze);
    if (!json_t) {
        send_err(fd, GGCMD_FREEZE_SAVE, seq, GGERR_BAD_REQUEST, "freeze list empty");
        return;
    }

    char fdir[256];
    gg_deploy_path(fdir, sizeof(fdir), "%s", "freezes");
    mkdir(fdir, 0700);
    char path[128];
    gg_deploy_path(path, sizeof(path), "freezes/%s.json", jn->valuestring);
    FILE *f = fopen(path, "w");
    if (!f) {
        free(json_t);
        send_err(fd, GGCMD_FREEZE_SAVE, seq, GGERR_PERM, "cannot write file");
        return;
    }
    size_t len = strlen(json_t);
    int ok = fwrite(json_t, 1, len, f) == len;
    fclose(f);
    free(json_t);
    if (!ok) {
        send_err(fd, GGCMD_FREEZE_SAVE, seq, GGERR_INTERNAL, "short write");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "saved", (double)freeze_count(&g_eng.freeze));
    cJSON_AddStringToObject(r, "path", path);
    send_ok(fd, GGCMD_FREEZE_SAVE, seq, r);
    cJSON_Delete(r);
}

void h_freeze_load(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.safe_mode) {
        send_err(fd, GGCMD_FREEZE_LOAD, seq, GGERR_SAFE_MODE, "safe mode: freeze denied");
        return;
    }
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_FREEZE_LOAD, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    cJSON *jn = cJSON_GetObjectItem(p, "name");
    if (!cJSON_IsString(jn) || !gg_safe_result_name(jn->valuestring)) {
        send_err(fd, GGCMD_FREEZE_LOAD, seq, GGERR_BAD_REQUEST,
                 "name required: [A-Za-z0-9._-]{1,64}");
        return;
    }
    char path[128];
    gg_deploy_path(path, sizeof(path), "freezes/%s.json", jn->valuestring);
    FILE *f = fopen(path, "r");
    if (!f) {
        send_err(fd, GGCMD_FREEZE_LOAD, seq, GGERR_BAD_REQUEST, "no such saved freeze list");
        return;
    }
    /* 上限：256 条 × ~96B < 25KB，给 256KB 防异常文件 */
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024) {
        fclose(f);
        send_err(fd, GGCMD_FREEZE_LOAD, seq, GGERR_BAD_REQUEST, "bad file size");
        return;
    }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        send_err(fd, GGCMD_FREEZE_LOAD, seq, GGERR_INTERNAL, "oom");
        return;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    int64_t n = freeze_deserialize(&g_eng.freeze, buf);
    free(buf);
    if (n < 0) {
        send_err(fd, GGCMD_FREEZE_LOAD, seq, GGERR_BAD_REQUEST,
                 "corrupt saved freeze list (table untouched)");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "count", (double)n);
    send_ok(fd, GGCMD_FREEZE_LOAD, seq, r);
    cJSON_Delete(r);
}

/* ---------------- 内存区域快照（GGCMD_REGION_DUMP / REGION_RESTORE） ----------------
 *
 * 与结果集 save/load 一样落设备端：大区域走 wire 回 PC 要几十秒，本地 /data 直接写。
 * 文件格式与 FNV 见 dump.h。
 *
 * 残缺即失败是这对命令的核心语义：
 *   - dump 遇短读直接报错删文件，不补 0 —— 备份不完整没有恢复价值，而"补 0 的完整长度"
 *     会让 restore 把假零写回目标进程。force 读在这台内核上会 panic，所以不留逃生口。
 *   - restore 前完整校验 FNV，文件落盘后损坏就拒绝写回 —— 把坏数据写进目标内存比不恢复
 *     危险得多。 */

static void region_dump_path(char *out, size_t outsz, const char *name) {
    gg_deploy_path(out, outsz, "dumps/%s.bin", name);
}

void h_region_dump(int fd, uint32_t seq, cJSON *p) {
    uint16_t cmd = GGCMD_REGION_DUMP;
    if (g_eng.session_pid <= 0) {
        send_err(fd, cmd, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    cJSON *jn = cJSON_GetObjectItem(p, "name");
    if (!cJSON_IsString(jn) || !gg_safe_result_name(jn->valuestring)) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "name required: [A-Za-z0-9._-]{1,64}");
        return;
    }
    const cJSON *ja = cJSON_GetObjectItem(p, "addr");
    uint64_t addr = 0;
    if (!ja || !j_addr_u64((cJSON *)ja, &addr)) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "addr required (hex string or number)");
        return;
    }
    const cJSON *jl = cJSON_GetObjectItem(p, "len");
    if (!jl || !cJSON_IsNumber(jl) || jl->valuedouble < 1 ||
        jl->valuedouble > (double)GG_DUMP_MAX_BYTES) {
        char msg[96];
        snprintf(msg, sizeof(msg), "len must be 1..%u bytes", GG_DUMP_MAX_BYTES);
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, msg);
        return;
    }
    uint64_t len = (uint64_t)jl->valuedouble;

    char ddir[256];
    gg_deploy_path(ddir, sizeof(ddir), "%s", "dumps");
    mkdir(ddir, 0700);
    char path[128];
    region_dump_path(path, sizeof(path), jn->valuestring);
    /* 来源进程名写进头部：restore 侧据此拦"拿 A 的备份写进 B"。用 comm 而不是
     * cmdline 全路径 —— comm 稳定（重启同名仍同名）、短、不含参数；
     * 按 pid/starttime 拦会挡掉"重启游戏后还原到新进程"这一合理用法。 */
    char pname[GG_DUMP_PNAME_MAX];
    if (process_comm(g_eng.session_pid, pname, sizeof(pname)) != 0) pname[0] = '\0';
    char err[192];
    if (gg_region_dump_to_file(&g_eng.drv, g_eng.session_pid, addr, len, path, pname, err,
                               sizeof(err)) != 0) {
        send_err(fd, cmd, seq, GGERR_INTERNAL, err);
        return;
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "bytes", (double)len);
    char abuf[32];
    snprintf(abuf, sizeof(abuf), "0x%llx", (unsigned long long)addr);
    cJSON_AddStringToObject(r, "addr", abuf);
    cJSON_AddStringToObject(r, "path", path);
    if (pname[0]) cJSON_AddStringToObject(r, "process", pname);
    send_ok(fd, cmd, seq, r);
    cJSON_Delete(r);
}

void h_region_restore(int fd, uint32_t seq, cJSON *p) {
    uint16_t cmd = GGCMD_REGION_RESTORE;
    if (g_eng.safe_mode) {
        send_err(fd, cmd, seq, GGERR_SAFE_MODE, "safe mode: restore denied");
        return;
    }
    if (g_eng.session_pid <= 0) {
        send_err(fd, cmd, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    cJSON *jn = cJSON_GetObjectItem(p, "name");
    if (!cJSON_IsString(jn) || !gg_safe_result_name(jn->valuestring)) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "name required: [A-Za-z0-9._-]{1,64}");
        return;
    }
    /* addr 可选：缺省写回 dump 原址；显式给可把备份写到别处（对照分析用）。
     * override 语义用 0/非 0 区分：地址 0 本身不可写，无歧义。 */
    uint64_t addr = 0;
    const cJSON *ja = cJSON_GetObjectItem(p, "addr");
    if (ja && !j_addr_u64((cJSON *)ja, &addr)) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "invalid addr");
        return;
    }
    char path[128];
    region_dump_path(path, sizeof(path), jn->valuestring);
    /* force：备份来自别的进程也照写。默认拒绝 —— 长度与 FNV 全合法的错写
     * 只有来源进程能拦，而拦错方向（该拦没拦）代价是覆盖别人的内存。 */
    int force = 0;
    const cJSON *jf = cJSON_GetObjectItem(p, "force");
    if (jf) {
        if (cJSON_IsBool(jf)) {
            force = cJSON_IsTrue(jf) ? 1 : 0;
        } else if (cJSON_IsNumber(jf)) {
            force = jf->valuedouble != 0;
        } else {
            send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "force must be boolean");
            return;
        }
    }
    char pname[GG_DUMP_PNAME_MAX];
    if (process_comm(g_eng.session_pid, pname, sizeof(pname)) != 0) pname[0] = '\0';
    gg_dump_hdr_t h;
    char err[192];
    if (gg_region_restore_from_file(&g_eng.drv, g_eng.session_pid, path, addr, pname, force, &h,
                                    err, sizeof(err)) != 0) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, err);
        return;
    }

    uint64_t out_addr = addr ? addr : h.orig_addr;
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "bytes", (double)h.payload_len);
    char abuf[32];
    snprintf(abuf, sizeof(abuf), "0x%llx", (unsigned long long)out_addr);
    cJSON_AddStringToObject(r, "addr", abuf);
    cJSON_AddStringToObject(r, "source", path);
    /* 来源可追溯：备份来自哪个进程、和当前目标对没对上。
     * 空串 = v1 旧备份（核对不了，restore 按旧行为放行）。 */
    if (h.pname[0]) cJSON_AddStringToObject(r, "dump_process", h.pname);
    if (h.pname[0] && pname[0])
        cJSON_AddStringToObject(r, "process_match",
                                strcmp(h.pname, pname) == 0 ? "same" : "forced");
    send_ok(fd, cmd, seq, r);
    cJSON_Delete(r);
}

void h_dump_list(int fd, uint32_t seq, cJSON *p) {
    (void)p;
    uint16_t cmd = GGCMD_DUMP_LIST;
    gg_dump_entry_t ents[128]; /* 备份是低频手工操作，128 个槽足够；超出静默截断 */
    char ddir[256];
    gg_deploy_path(ddir, sizeof(ddir), "%s", "dumps");
    int n = memko_dump_list(ddir, ents, 128);
    if (n < 0) {
        /* 目录还没建过（从没 dump 过）：返回空列表而不是错误 */
        cJSON *r = cJSON_CreateObject();
        cJSON_AddItemToObject(r, "dumps", cJSON_CreateArray());
        send_ok(fd, cmd, seq, r);
        cJSON_Delete(r);
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "name", ents[i].name);
        char abuf[32];
        snprintf(abuf, sizeof(abuf), "0x%llx", (unsigned long long)ents[i].orig_addr);
        cJSON_AddStringToObject(e, "orig_addr", abuf);
        cJSON_AddNumberToObject(e, "bytes", (double)ents[i].payload_len);
        cJSON_AddNumberToObject(e, "checksum", (double)ents[i].checksum);
        if (ents[i].pname[0]) cJSON_AddStringToObject(e, "process", ents[i].pname);
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddItemToObject(r, "dumps", arr);
    send_ok(fd, cmd, seq, r);
    cJSON_Delete(r);
}

/* ---------- 区域差异比较 ---------- */

typedef struct diff_out {
    cJSON *arr;
    size_t count;
    size_t cap;
} diff_out_t;

/* 在扫描热循环里被调用：只做 JSON 组装，不读内存、不写文件。 */
static void diff_emit_json(void *ud, uint64_t addr, uint64_t span, const uint8_t *a_pre,
                           const uint8_t *b_pre, size_t pre_len) {
    diff_out_t *o = (diff_out_t *)ud;
    if (o->count >= o->cap) return;
    char abuf[32], hexa[GG_DIFF_PREFIX * 2 + 1], hexb[GG_DIFF_PREFIX * 2 + 1];
    snprintf(abuf, sizeof(abuf), "0x%llx", (unsigned long long)addr);
    for (size_t i = 0; i < pre_len; i++) {
        snprintf(hexa + i * 2, 3, "%02x", a_pre[i]);
        snprintf(hexb + i * 2, 3, "%02x", b_pre[i]);
    }
    hexa[pre_len * 2] = '\0';
    hexb[pre_len * 2] = '\0';
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "addr", abuf);
    cJSON_AddNumberToObject(e, "span", (double)span);
    cJSON_AddStringToObject(e, "a", hexa);
    cJSON_AddStringToObject(e, "b", hexb);
    cJSON_AddItemToArray(o->arr, e);
    o->count++;
}

/* 取非负整数参数（缺省 def，上限 max）。返回 -1 表示参数非法。 */
static int parse_uint_opt(cJSON *p, const char *key, size_t def, size_t max, size_t *out) {
    *out = def;
    const cJSON *j = cJSON_GetObjectItem(p, key);
    if (!j) return 0;
    if (!cJSON_IsNumber(j) || j->valuedouble < 0 || j->valuedouble > (double)max) return -1;
    *out = (size_t)j->valuedouble;
    return 0;
}

void h_region_diff(int fd, uint32_t seq, cJSON *p) {
    uint16_t cmd = GGCMD_REGION_DIFF;
    cJSON *jn = cJSON_GetObjectItem(p, "name");
    if (!cJSON_IsString(jn) || !gg_safe_result_name(jn->valuestring)) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "name required: [A-Za-z0-9._-]{1,64}");
        return;
    }
    cJSON *jo = cJSON_GetObjectItem(p, "other");
    int two_files = cJSON_IsString(jo) && jo->valuestring[0] != '\0';
    if (cJSON_IsString(jo) && jo->valuestring[0] && !gg_safe_result_name(jo->valuestring)) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "other: [A-Za-z0-9._-]{1,64}");
        return;
    }
    /* 对比当前内存需要 attach；两个文件互比与进程无关（离线分析） */
    if (!two_files && g_eng.session_pid <= 0) {
        send_err(fd, cmd, seq, GGERR_NO_SESSION,
                 "no session (needed to compare against live memory)");
        return;
    }
    size_t gap = 0, limit = 0;
    if (parse_uint_opt(p, "gap", 4, 64, &gap) != 0) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "gap must be 0..64");
        return;
    }
    if (parse_uint_opt(p, "limit", 500, 5000, &limit) != 0 || limit < 1) {
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, "limit must be 1..5000");
        return;
    }

    char pa[128], pb[128];
    region_dump_path(pa, sizeof(pa), jn->valuestring);
    if (two_files) region_dump_path(pb, sizeof(pb), jo->valuestring);

    diff_out_t out;
    out.arr = cJSON_CreateArray();
    out.count = 0;
    out.cap = limit;
    char err[224];
    uint64_t regions = 0, dbytes = 0;
    int trunc = 0;
    int rc = two_files ? gg_region_diff_files(pa, pb, gap, limit, diff_emit_json, &out, &regions,
                                              &dbytes, &trunc, err, sizeof(err))
                       : gg_region_diff_live(&g_eng.drv, g_eng.session_pid, pa, gap, limit,
                                             diff_emit_json, &out, &regions, &dbytes, &trunc, err,
                                             sizeof(err));
    if (rc != 0) {
        cJSON_Delete(out.arr);
        send_err(fd, cmd, seq, GGERR_BAD_REQUEST, err);
        return;
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "name", jn->valuestring);
    cJSON_AddStringToObject(r, "against", two_files ? jo->valuestring : "live");
    cJSON_AddNumberToObject(r, "regions", (double)regions);
    cJSON_AddNumberToObject(r, "diff_bytes", (double)dbytes);
    cJSON_AddNumberToObject(r, "gap", (double)gap);
    if (trunc) cJSON_AddBoolToObject(r, "truncated", 1);
    cJSON_AddItemToObject(r, "diffs", out.arr);
    send_ok(fd, cmd, seq, r);
    cJSON_Delete(r);
}
