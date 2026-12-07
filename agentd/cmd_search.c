/* cmd_search.c — 搜索与结果集
 *
 * 命令：SEARCH / SEARCH_RANGE / SEARCH_UNKNOWN_INIT / SEARCH_REFINE / RESULT_COUNT /
 * GET_RESULTS / CLEAR_RESULTS / SET_RESULTS。
 *
 * 只消费 agentd_internal.h 的共享声明；引擎耦合仅 g_eng.drv / session_pid / results，
 * 搜索算法本身在 search.c。域内 helper 保持 static（parse_vt 四域共用，已上移）。
 *
 * 两个曾经的线上缺陷，改之前先读：
 *   - parse_refine_op：cJSON 字符串节点的 valueint 恒 0，而 REFINE_* 从 1 起
 *     → 四个 op 全落 default，候选被整体清空。
 *   - h_get_results：addrs/vals 分配失败必须报错，不能回空结果集
 *     （调用方会当成"这页确实没数据"）。
 */
#include "agentd_internal.h"

#include <stdlib.h>
#include <string.h>
#include <stdio.h>    /* save/load 的文件 IO */
#include <sys/stat.h> /* mkdir */

/* region 缺省值取决于有没有给 module：
 *   - 给了 module：默认扫该模块的全部可读段（REGION_ALL）。默认的 REGION_ANONYMOUS
 *     只含匿名可写段，而 .so 代码段是 r-xp，既非匿名也不可写 —— 搜特征码会一个都
 *     搜不到（实测搜 libc 函数序言：不带 region 返回 0，region="all" 返回 206）。
 *   - 没给 module：保持 REGION_ANONYMOUS，这是数值搜索的常见场景，扫全进程会慢一个量级。
 */
static int parse_region(const cJSON *p, int def) {
    const cJSON *j = cJSON_GetObjectItem(p, "region");
    if (!j) {
        const cJSON *jm = cJSON_GetObjectItem(p, "module");
        if (cJSON_IsString(jm) && jm->valuestring[0]) return REGION_ALL;
        return def;
    }
    if (j->type == cJSON_Number) {
        int v = j->valueint;
        if (v >= REGION_ANONYMOUS && v <= REGION_ALL) return v;
        return -1;
    }
    if (j->type == cJSON_String) {
        const char *s = j->valuestring;
        if (s && *s) {
            if (!strcmp(s, "anonymous") || !strcmp(s, "anon")) return REGION_ANONYMOUS;
            if (!strcmp(s, "writable")) return REGION_WRITABLE;
            if (!strcmp(s, "all")) return REGION_ALL;
        }
        return -1;
    }
    return def;
}

/* 从 p 取可选 module 子串（path 过滤），NULL/非串 = 不过滤 */
static const char *get_module(cJSON *p) {
    cJSON *jm = cJSON_GetObjectItem(p, "module");
    return (cJSON_IsString(jm) && jm->valuestring[0]) ? jm->valuestring : NULL;
}

void h_search(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_SEARCH, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    int type = parse_vt(p, VT_DWORD);
    int region = parse_region(p, REGION_ANONYMOUS);
    if (type < 0) {
        send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "invalid " VT_HINT);
        return;
    }
    if (region < 0) {
        send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "invalid " REGION_HINT);
        return;
    }
    char vbuf[512]; /* 组合搜索 "v1;...;v8::span" 最长 8 个 qword hex，64 不够 */
    const char *vs = j_scalar_str(cJSON_GetObjectItem(p, "value"), vbuf, sizeof(vbuf));
    const char *module = get_module(p);
    int64_t found = 0;

    /* 组合搜索 "v1;v2;v3::span"：value 含 ';' 时走 group（语义见 search.c）。
     * 解析在这里做：错误（语法/类型/span）能给出准确 BAD_REQUEST，
     * 而不是吞成 search_group 的 -1。 */
    if (type != VT_BYTES && vs && strchr(vs, ';')) {
        uint64_t vals[GG_GROUP_MAX];
        size_t nvals = 0;
        uint64_t span = 256; /* 缺省窗口：UI 面板字段通常很紧 */
        char gbuf[512];
        if (strlen(vs) >= sizeof(gbuf)) {
            send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "group pattern too long");
            return;
        }
        snprintf(gbuf, sizeof(gbuf), "%s", vs);
        /* 拆 span："...::512" */
        char *dcolon = strstr(gbuf, "::");
        if (dcolon) {
            *dcolon = '\0';
            char *end = NULL;
            span = strtoull(dcolon + 2, &end, 0);
            if (!end || *end || span == 0 || span > GG_GROUP_SPAN_MAX) {
                send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "bad span after '::' (1..4096)");
                return;
            }
        }
        char *save = NULL; /* strtok_r：多连接并发跑 h_search，strtok 全局态会互踩 */
        for (char *tok = strtok_r(gbuf, ";", &save); tok; tok = strtok_r(NULL, ";", &save)) {
            if (nvals >= GG_GROUP_MAX) {
                send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "too many group values (max 8)");
                return;
            }
            int ok = 0;
            vals[nvals] = parse_value_str(type, tok, &ok);
            if (!ok) {
                send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "bad group value");
                return;
            }
            nvals++;
        }
        if (nvals < 2) {
            send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST,
                     "group search needs at least 2 values (v1;v2;...)");
            return;
        }
        found = search_group(&g_eng.drv, g_eng.session_pid, g_eng.results, vals, nvals, type, span,
                             region, module);
        if (found < 0) {
            send_err(fd, GGCMD_SEARCH, seq, GGERR_INTERNAL, "group search failed");
            return;
        }
    } else if (type == VT_BYTES) {
        uint8_t pat[GG_AOB_PAT_MAX], mask[GG_AOB_PAT_MAX];
        int plen;
        /* encoding：字符串搜索模式。value 是原始文本（玩家名/道具名），
         * 转字节走 AoB 路径 —— 调用方自己拼 UTF-16LE hex 十次错三次。
         * 不传 encoding 保持 hex 特征码语义（向后兼容）。 */
        cJSON *jenc = cJSON_GetObjectItem(p, "encoding");
        if (jenc && cJSON_IsString(jenc)) {
            const char *enc = jenc->valuestring;
            int utf16 = !strcmp(enc, "utf-16") || !strcmp(enc, "utf-16le") || !strcmp(enc, "utf16");
            if (!utf16 && strcmp(enc, "utf-8") && strcmp(enc, "utf8")) {
                send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST,
                         "encoding must be utf-8 or utf-16");
                return;
            }
            /* 带终止符搜"完整匹配这个词"，不带搜子串 —— 调用方选 */
            cJSON *jsub = cJSON_GetObjectItem(p, "substring");
            int append_nul = !(jsub && cJSON_IsTrue(jsub));
            plen = gg_str_to_pattern(vs, utf16, append_nul, pat, sizeof(pat));
            if (plen <= 0) {
                send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST,
                         "bad string (invalid utf-8 or too long)");
                return;
            }
            memset(mask, 0xFF, (size_t)plen); /* 文本模式无通配 */
        } else {
            /* AoB 特征码搜索：value 是 hex 字符串 "48 65 4C 4C"，支持通配
             *   ?? 整字节  8? 只比高半字节  ?B 只比低半字节
             * UE4/GNames/GUObjectArray 等公开签名大量用半字节通配，不支持等于全用不了。 */
            plen = parse_hex_pattern_masked(vs, pat, mask, sizeof(pat));
            if (plen <= 0) {
                send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "bad aob pattern");
                return;
            }
        }
        found = search_aob(&g_eng.drv, g_eng.session_pid, g_eng.results, pat, mask, (size_t)plen,
                           region, module);
        if (found < 0) {
            send_err(fd, GGCMD_SEARCH, seq, GGERR_INTERNAL, "aob search failed");
            return;
        }
    } else {
        int ok = 0;
        uint64_t value = parse_value_str(type, vs, &ok);
        if (!ok) {
            send_err(fd, GGCMD_SEARCH, seq, GGERR_BAD_REQUEST, "bad value");
            return;
        }
        found =
            search_exact(&g_eng.drv, g_eng.session_pid, g_eng.results, type, value, region, module);
        if (found < 0) {
            send_err(fd, GGCMD_SEARCH, seq, GGERR_INTERNAL, "search failed");
            return;
        }
    }

    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "count", (double)found);
    cJSON_AddBoolToObject(r, "truncated", found >= (int64_t)g_eng.results->cap);
    /* 覆盖不全有两个来源，都要标 degraded：worker 没起来，或 pagemap 判 absent
     * 跳过了一段（页被换出时正是如此）。不标出来调用方会把 count 当完整结果。 */
    cJSON_AddBoolToObject(r, "degraded",
                          (g_eng.results->worker_fail > 0 ||
                           g_eng.results->pagemap_skipped_bytes > 0 ||
                           g_eng.results->read_failed_bytes > 0)
                              ? 1
                              : 0);
    if (g_eng.results->worker_fail > 0)
        cJSON_AddNumberToObject(r, "worker_fail", g_eng.results->worker_fail);
    if (g_eng.results->pagemap_skipped_bytes > 0)
        cJSON_AddNumberToObject(r, "pagemap_skipped_bytes",
                                (double)g_eng.results->pagemap_skipped_bytes);
    if (g_eng.results->read_failed_bytes > 0)
        cJSON_AddNumberToObject(r, "read_failed_bytes", (double)g_eng.results->read_failed_bytes);
    send_ok(fd, GGCMD_SEARCH, seq, r);
    cJSON_Delete(r);
}

void h_search_range(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_SEARCH_RANGE, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    int type = parse_vt(p, VT_DWORD);
    int region = parse_region(p, REGION_ANONYMOUS);
    if (type < 0) {
        send_err(fd, GGCMD_SEARCH_RANGE, seq, GGERR_BAD_REQUEST, "invalid " VT_HINT);
        return;
    }
    if (region < 0) {
        send_err(fd, GGCMD_SEARCH_RANGE, seq, GGERR_BAD_REQUEST, "invalid " REGION_HINT);
        return;
    }
    double vmin = cJSON_GetObjectItem(p, "min") ? cJSON_GetObjectItem(p, "min")->valuedouble : 0;
    double vmax = cJSON_GetObjectItem(p, "max") ? cJSON_GetObjectItem(p, "max")->valuedouble : 0;
    /* aligned：默认 1。逐字节扫会让一个 8 字节值被命中 8 次（未对齐窗口都落在
     * 区间里），结果数虚高 8 倍。只有查 packed 结构时才需要关掉。 */
    int aligned = 1;
    cJSON *ja = cJSON_GetObjectItem(p, "aligned");
    if (ja) {
        if (cJSON_IsBool(ja))
            aligned = cJSON_IsTrue(ja) ? 1 : 0;
        else if (cJSON_IsNumber(ja))
            aligned = ja->valueint ? 1 : 0;
    }
    int64_t found = search_range(&g_eng.drv, g_eng.session_pid, g_eng.results, type, vmin, vmax,
                                 region, aligned, get_module(p));
    if (found < 0) {
        send_err(fd, GGCMD_SEARCH_RANGE, seq, GGERR_INTERNAL, "range search failed");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "count", (double)found);
    cJSON_AddBoolToObject(r, "truncated", found >= (int64_t)g_eng.results->cap);
    /* 同 h_search：worker 创建失败或 pagemap 跳过一段，都算覆盖不全，必须显式降级 */
    cJSON_AddBoolToObject(r, "degraded",
                          (g_eng.results->worker_fail > 0 ||
                           g_eng.results->pagemap_skipped_bytes > 0 ||
                           g_eng.results->read_failed_bytes > 0)
                              ? 1
                              : 0);
    if (g_eng.results->worker_fail > 0)
        cJSON_AddNumberToObject(r, "worker_fail", g_eng.results->worker_fail);
    if (g_eng.results->pagemap_skipped_bytes > 0)
        cJSON_AddNumberToObject(r, "pagemap_skipped_bytes",
                                (double)g_eng.results->pagemap_skipped_bytes);
    if (g_eng.results->read_failed_bytes > 0)
        cJSON_AddNumberToObject(r, "read_failed_bytes", (double)g_eng.results->read_failed_bytes);
    send_ok(fd, GGCMD_SEARCH_RANGE, seq, r);
    cJSON_Delete(r);
}

void h_unknown_init(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_SEARCH_UNKNOWN_INIT, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    int type = parse_vt(p, VT_DWORD);
    int region = parse_region(p, REGION_ANONYMOUS);
    if (type < 0) {
        send_err(fd, GGCMD_SEARCH_UNKNOWN_INIT, seq, GGERR_BAD_REQUEST, "invalid " VT_HINT);
        return;
    }
    if (region < 0) {
        send_err(fd, GGCMD_SEARCH_UNKNOWN_INIT, seq, GGERR_BAD_REQUEST, "invalid " REGION_HINT);
        return;
    }
    int64_t elems = search_unknown_init(&g_eng.drv, g_eng.session_pid, g_eng.results, type, region,
                                        get_module(p));
    if (elems < 0) {
        send_err(fd, GGCMD_SEARCH_UNKNOWN_INIT, seq, GGERR_INTERNAL, "unknown-init failed");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "elements", (double)elems);
    /* 快照上限截断报告：>0 时模糊搜索没扫到这部分内存，"搜不到"可能只是
     * "没扫"——必须让调用方知道边界在哪（P1-10）。 */
    if (g_eng.results->fuzzy_skipped_bytes > 0) {
        char from[32];
        snprintf(from, sizeof(from), "0x%llx",
                 (unsigned long long)g_eng.results->fuzzy_skipped_from);
        cJSON_AddNumberToObject(r, "skipped_bytes", (double)g_eng.results->fuzzy_skipped_bytes);
        cJSON_AddStringToObject(r, "skipped_from", from);
        char warn[160];
        snprintf(warn, sizeof(warn), "snapshot cap reached: %llu bytes beyond 0x%s not scanned",
                 (unsigned long long)g_eng.results->fuzzy_skipped_bytes, from);
        cJSON_AddStringToObject(r, "warning", warn);
    }
    send_ok(fd, GGCMD_SEARCH_UNKNOWN_INIT, seq, r);
    cJSON_Delete(r);
}

/* refine 的 op：同时接受字符串与数字。
 *
 * schema 里 op 声明为字符串 enum，PC 端会 norm 成数字再下发，但直连 wire 的脚本
 * 发的是字符串。原实现直接取 ->valueint —— cJSON 字符串节点该字段恒 0，而枚举从 1
 * 开始，四个 op 全落 default，**结果集被整体清空**，refine 实际不可用。
 *
 * 非法值一律返回 -1 让调用方报 BAD_REQUEST，不静默退化成默认操作 —— 猜错的默认
 * 会直接毁掉结果集。 */
static int parse_refine_op(const cJSON *p) {
    const cJSON *jo = cJSON_GetObjectItem(p, "op");
    if (!jo) return REFINE_CHANGED;
    if (cJSON_IsNumber(jo)) {
        int v = (int)jo->valuedouble;
        /* PC 端 put_op 把 op 规范化成数字下发，undo 规范化后是 0：这里必须认，
         * 否则 memko_search_refine(op="undo") 被 PC 换成 0 后在这里被拒。 */
        if (v == REFINE_UNDO) return v;
        if (v >= REFINE_INCREASED && v <= REFINE_DECREASED_BY) return v;
        return -1;
    }
    if (cJSON_IsString(jo)) {
        const char *s = jo->valuestring;
        if (!strcmp(s, "increased")) return REFINE_INCREASED;
        if (!strcmp(s, "decreased")) return REFINE_DECREASED;
        if (!strcmp(s, "unchanged")) return REFINE_UNCHANGED;
        if (!strcmp(s, "changed")) return REFINE_CHANGED;
        /* 增量比较：配合 by 参数（"扣了 25 血"场景） */
        if (!strcmp(s, "increased_by")) return REFINE_INCREASED_BY;
        if (!strcmp(s, "decreased_by")) return REFINE_DECREASED_BY;
        if (!strcmp(s, "undo")) return REFINE_UNDO;
    }
    return -1;
}

void h_refine(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_SEARCH_REFINE, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    int op = parse_refine_op(p);
    if (op < 0) {
        send_err(
            fd, GGCMD_SEARCH_REFINE, seq, GGERR_BAD_REQUEST,
            "invalid op (increased|decreased|unchanged|changed|increased_by|decreased_by|undo)");
        return;
    }
    /* by：增量比较的目标变化量。*_BY op 必须给（>0），其他 op 忽略。 */
    double by = 0;
    cJSON *jby = cJSON_GetObjectItem(p, "by");
    if (jby && cJSON_IsNumber(jby)) by = jby->valuedouble;
    if ((op == REFINE_INCREASED_BY || op == REFINE_DECREASED_BY) && by <= 0) {
        send_err(fd, GGCMD_SEARCH_REFINE, seq, GGERR_BAD_REQUEST,
                 "op=increased_by/decreased_by requires by > 0");
        return;
    }
    if (op == REFINE_UNDO) {
        /* 撤销上一步 refine：模糊搜索回退位图，精确/区间搜索回退地址数组。 */
        int64_t back = search_refine_undo(g_eng.results);
        if (back < 0) back = search_refine_undo_exact(g_eng.results);
        if (back < 0) {
            send_err(fd, GGCMD_SEARCH_REFINE, seq, GGERR_BAD_REQUEST,
                     "nothing to undo (no refine step on record)");
            return;
        }
        cJSON *r = cJSON_CreateObject();
        cJSON_AddNumberToObject(r, "remaining", (double)back);
        cJSON_AddBoolToObject(r, "undone", 1);
        send_ok(fd, GGCMD_SEARCH_REFINE, seq, r);
        cJSON_Delete(r);
        return;
    }
    int64_t rem;
    if (g_eng.results->fuzzy_active) {
        rem = search_refine_by(&g_eng.drv, g_eng.session_pid, g_eng.results, op, by);
    } else {
        /* 精确/区间搜索结果: 按"当前值 vs 搜索时快照" refine（GG 标准流程） */
        rem = search_refine_exact_by(&g_eng.drv, g_eng.session_pid, g_eng.results, op, by);
    }
    if (rem < 0) {
        send_err(fd, GGCMD_SEARCH_REFINE, seq, GGERR_INTERNAL, "refine failed (search first?)");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "remaining", (double)rem);
    send_ok(fd, GGCMD_SEARCH_REFINE, seq, r);
    cJSON_Delete(r);
}

/* 反汇编目标进程内存（Capstone ARM64）: {addr, length} →
 * {insns:[{addr,bytes,mnemonic,op_str,comment}]} */

void h_results_save(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_RESULTS_SAVE, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    cJSON *jn = cJSON_GetObjectItem(p, "name");
    if (!cJSON_IsString(jn) || !gg_safe_result_name(jn->valuestring)) {
        send_err(fd, GGCMD_RESULTS_SAVE, seq, GGERR_BAD_REQUEST,
                 "name required: [A-Za-z0-9._-]{1,64}");
        return;
    }
    /* fuzzy 先物化：位图+快照可达 256MB，不落盘；保存的是地址+最近值 */
    if (g_eng.results->fuzzy_active) results_materialize(g_eng.results);
    int vt = g_eng.results->exact_vt > 0 ? g_eng.results->exact_vt : VT_DWORD;
    char *json_t = results_serialize(g_eng.results, vt);
    if (!json_t) {
        send_err(fd, GGCMD_RESULTS_SAVE, seq, GGERR_BAD_REQUEST, "result set empty");
        return;
    }

    char rdir[256];
    gg_deploy_path(rdir, sizeof(rdir), "%s", "results");
    mkdir(rdir, 0700);
    char path[128];
    gg_deploy_path(path, sizeof(path), "results/%s.json", jn->valuestring);
    FILE *f = fopen(path, "w");
    if (!f) {
        free(json_t);
        send_err(fd, GGCMD_RESULTS_SAVE, seq, GGERR_PERM, "cannot write file");
        return;
    }
    size_t len = strlen(json_t);
    int ok = fwrite(json_t, 1, len, f) == len;
    fclose(f);
    free(json_t);
    if (!ok) {
        send_err(fd, GGCMD_RESULTS_SAVE, seq, GGERR_INTERNAL, "short write");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "saved", (double)g_eng.results->count);
    cJSON_AddStringToObject(r, "path", path);
    send_ok(fd, GGCMD_RESULTS_SAVE, seq, r);
    cJSON_Delete(r);
}

void h_results_load(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_RESULTS_LOAD, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    cJSON *jn = cJSON_GetObjectItem(p, "name");
    if (!cJSON_IsString(jn) || !gg_safe_result_name(jn->valuestring)) {
        send_err(fd, GGCMD_RESULTS_LOAD, seq, GGERR_BAD_REQUEST,
                 "name required: [A-Za-z0-9._-]{1,64}");
        return;
    }
    char path[128];
    gg_deploy_path(path, sizeof(path), "results/%s.json", jn->valuestring);
    FILE *f = fopen(path, "r");
    if (!f) {
        send_err(fd, GGCMD_RESULTS_LOAD, seq, GGERR_BAD_REQUEST, "no such saved set");
        return;
    }
    /* 文件大小钳制：正常上限 = 10 万条 × ~24B ≈ 2.4MB，给 8MB 上限防异常文件 */
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0 || sz > 8 * 1024 * 1024) {
        fclose(f);
        send_err(fd, GGCMD_RESULTS_LOAD, seq, GGERR_BAD_REQUEST, "bad file size");
        return;
    }
    char *buf = malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        send_err(fd, GGCMD_RESULTS_LOAD, seq, GGERR_INTERNAL, "oom");
        return;
    }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[got] = '\0';
    int64_t n = results_deserialize(g_eng.results, buf);
    free(buf);
    if (n < 0) {
        send_err(fd, GGCMD_RESULTS_LOAD, seq, GGERR_BAD_REQUEST, "corrupt saved set");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "count", (double)n);
    send_ok(fd, GGCMD_RESULTS_LOAD, seq, r);
    cJSON_Delete(r);
}

/* 手动刷新（重置 refine 基线）: {} → {changed, dropped, count}。
 * 只读操作：不筛选、不写内存；缺基线场景（区间/AoB/模糊物化后）自动建基线。 */
void h_results_refresh(int fd, uint32_t seq, cJSON *p) {
    (void)p;
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_RESULTS_REFRESH, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    if (g_eng.results->count == 0) {
        send_err(fd, GGCMD_RESULTS_REFRESH, seq, GGERR_BAD_REQUEST, "result set empty");
        return;
    }
    size_t dropped = 0;
    int64_t changed = results_refresh(&g_eng.drv, g_eng.session_pid, g_eng.results, &dropped);
    if (changed < 0) {
        send_err(fd, GGCMD_RESULTS_REFRESH, seq, GGERR_BAD_REQUEST,
                 "refresh failed (bad vtype or oom)");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "changed", (double)changed);
    cJSON_AddNumberToObject(r, "dropped", (double)dropped);
    cJSON_AddNumberToObject(r, "count", (double)g_eng.results->count);
    send_ok(fd, GGCMD_RESULTS_REFRESH, seq, r);
    cJSON_Delete(r);
}

/* VT → 协议词表里的类型名（与 server/session.cpp 的字符串映射同一套词）。
 * 为什么要让客户端拿到类型：GET_RESULTS 的 value 一律是**原始位模式**的 u64 十进制，
 * 浮点类型在客户端只能靠这个类型名反解；否则 float 1.0 会显示成 1065353216，
 * 看起来像"搜出来的值不对"。类型由结果集自身（exact_vt/fuzzy_vt）决定，
 * 所以只能从设备端问，客户端不该拿自己的搜索类型去猜。 */
static const char *vt_proto_name(int vt) {
    switch (vt) {
    case VT_BYTE:
        return "byte";
    case VT_WORD:
        return "word";
    case VT_DWORD:
        return "dword";
    case VT_QWORD:
        return "qword";
    case VT_FLOAT:
        return "float";
    case VT_DOUBLE:
        return "double";
    default:
        return "unknown";
    }
}

void h_result_count(int fd, uint32_t seq, cJSON *p) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "count", (double)g_eng.results->count);
    cJSON_AddNumberToObject(r, "cap", (double)g_eng.results->cap);
    cJSON_AddBoolToObject(r, "fuzzy_active", g_eng.results->fuzzy_active ? 1 : 0);
    /* 结果集类型：模糊态还没物化时 exact_vt 为 0，落 fuzzy_vt 上；两者都没有就
     * 不给 type 字段（客户端按"原始位模式"显示，而不是瞎猜 dword）。 */
    {
        int rvt = g_eng.results->exact_vt > 0 ? g_eng.results->exact_vt : g_eng.results->fuzzy_vt;
        if (rvt >= VT_BYTE && rvt <= VT_DOUBLE)
            cJSON_AddStringToObject(r, "type", vt_proto_name(rvt));
    }
    if (g_eng.results->fuzzy_active) {
        cJSON_AddNumberToObject(r, "fuzzy_candidates", (double)results_fuzzy_count(g_eng.results));
    }
    /* summary=true：附带值分布 top-8，要读一遍全量候选（约 20ms / 3 万条），所以不默认开。
     * 模糊态不做：候选是"未知初值"，分布没有意义；物化代价也不可控。 */
    cJSON *js = cJSON_GetObjectItem(p, "summary");
    int want = js && (cJSON_IsBool(js) ? cJSON_IsTrue(js) : js->valuedouble != 0);
    if (want) {
        if (g_eng.results->fuzzy_active) {
            cJSON_AddStringToObject(r, "summary_unavailable", "fuzzy_active");
        } else if (g_eng.session_pid <= 0) {
            cJSON_AddStringToObject(r, "summary_unavailable", "no_session");
        } else if (!g_eng.results->addrs || g_eng.results->count == 0) {
            cJSON_AddStringToObject(r, "summary_unavailable", "no_results");
        } else {
            gg_hist_bin_t bins[8];
            int exact = 0;
            size_t nb = results_value_histogram(&g_eng.drv, g_eng.session_pid, g_eng.results, bins,
                                                8, &exact);
            if (nb == (size_t)-1) {
                cJSON_AddStringToObject(r, "summary_unavailable", "read_failed");
            } else {
                int vt =
                    g_eng.results->exact_vt > 0 ? g_eng.results->exact_vt : g_eng.results->fuzzy_vt;
                cJSON *top = cJSON_AddArrayToObject(r, "top_values");
                for (size_t i = 0; i < nb; i++) {
                    char buf[48];
                    if (vt == VT_FLOAT) {
                        uint32_t b32 = (uint32_t)bins[i].raw;
                        float f;
                        memcpy(&f, &b32, 4);
                        snprintf(buf, sizeof(buf), "%.6g", (double)f);
                    } else if (vt == VT_DOUBLE) {
                        double dv;
                        uint64_t raw = bins[i].raw;
                        memcpy(&dv, &raw, 8);
                        snprintf(buf, sizeof(buf), "%.6g", dv);
                    } else {
                        snprintf(buf, sizeof(buf), "%llu", (unsigned long long)bins[i].raw);
                    }
                    cJSON *o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "value", buf);
                    cJSON_AddNumberToObject(o, "count", (double)bins[i].hits);
                    cJSON_AddItemToArray(top, o);
                }
                /* unique_exact=0 时"唯一值数"只是下限（桶溢出替换过），别当精确值用 */
                cJSON_AddBoolToObject(r, "unique_exact", exact);
                cJSON_AddNumberToObject(r, "bins", (double)nb);
            }
        }
    }
    send_ok(fd, GGCMD_RESULT_COUNT, seq, r);
    cJSON_Delete(r);
}

void h_get_results(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_GET_RESULTS, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    size_t offset = cJSON_GetObjectItem(p, "offset")
                        ? (size_t)cJSON_GetObjectItem(p, "offset")->valuedouble
                        : 0;
    size_t limit = cJSON_GetObjectItem(p, "limit")
                       ? (size_t)cJSON_GetObjectItem(p, "limit")->valuedouble
                       : 100;
    /* 值类型以结果集自身为准（精确搜索 exact_vt / 模糊物化 fuzzy_vt），调用方 type 仅兜底：
       避免类型不匹配读错字节数/错值（2026-08-18 CF 实测：带 type 偶发串旧 buffer） */
    int type = VT_DWORD;
    if (g_eng.results->exact_vt > 0)
        type = g_eng.results->exact_vt;
    else if (g_eng.results->fuzzy_vt > 0)
        type = g_eng.results->fuzzy_vt;
    if (limit > 10000) limit = 10000;

    uint64_t *addrs = malloc(limit * sizeof(uint64_t));
    uint64_t *vals = malloc(limit * sizeof(uint64_t));
    /* 分配失败必须明确报错：旧实现在 addrs/vals 任一为 NULL 时静默返回空结果集，
     * 调用方会把它当成「这页确实没数据」，从而误判搜索结果已空。 */
    if (!addrs || !vals) {
        free(addrs);
        free(vals);
        send_err(fd, GGCMD_GET_RESULTS, seq, GGERR_INTERNAL, "oom");
        return;
    }
    size_t got = 0;
    if (results_get_page(&g_eng.drv, g_eng.session_pid, g_eng.results, offset, limit, addrs, vals,
                         type, &got) != 0) {
        free(addrs);
        free(vals);
        send_err(fd, GGCMD_GET_RESULTS, seq, GGERR_INTERNAL, "page read failed");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(r, "results");
    for (size_t i = 0; i < got; i++) {
        cJSON *o = cJSON_CreateObject();
        char addr[32], val[32], vhex[24];
        snprintf(addr, sizeof(addr), "0x%llx", (unsigned long long)addrs[i]);
        snprintf(val, sizeof(val), "%llu", (unsigned long long)vals[i]);
        snprintf(vhex, sizeof(vhex), "0x%llx", (unsigned long long)vals[i]);
        cJSON_AddStringToObject(o, "addr", addr);
        cJSON_AddStringToObject(o, "value", val); /* 十进制字符串（u64 精确） */
        cJSON_AddStringToObject(o, "value_hex", vhex);
        cJSON_AddItemToArray(items, o);
    }
    cJSON_AddNumberToObject(r, "total", (double)g_eng.results->count);
    free(addrs);
    free(vals);
    send_ok(fd, GGCMD_GET_RESULTS, seq, r);
    cJSON_Delete(r);
}

void h_clear_results(int fd, uint32_t seq, cJSON *p) {
    results_clear(g_eng.results);
    results_init(g_eng.results, g_eng.result_cap);
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 1);
    send_ok(fd, GGCMD_CLEAR_RESULTS, seq, r);
    cJSON_Delete(r);
}

void h_set_results(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.safe_mode) {
        send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_SAFE_MODE, "safe mode: write denied");
        return;
    }
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    /* all=true：整个结果集改成同一个值。没这条时只能发 values 数组，10000 条 ≈ 300KB
     * JSON 还要逐条解析，而结果集本来就在设备端。type 缺省取结果集自身类型 ——
     * 猜成 dword 会把 qword 结果写成半个值。 */
    int all = 0;
    cJSON *ja = cJSON_GetObjectItem(p, "all");
    if (ja) all = cJSON_IsBool(ja) ? (cJSON_IsTrue(ja) ? 1 : 0) : (ja->valuedouble != 0);

    int type = parse_vt(p, all ? 0 : VT_DWORD);
    if (type < 0) {
        send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST, "invalid " VT_HINT);
        return;
    }
    cJSON *vals = cJSON_GetObjectItem(p, "values");
    if (!all && !cJSON_IsArray(vals)) {
        send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST,
                 "values array required (or all=true)");
        return;
    }
    if (all && type == 0) {
        type = g_eng.results->exact_vt > 0 ? g_eng.results->exact_vt : g_eng.results->fuzzy_vt;
        if (type <= 0) {
            send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST,
                     "type required (no search result type on record)");
            return;
        }
    }
    /* vt_size(VT_BYTES)=0、非法 type 为负：逐条写 0 字节会被计成成功，
     * written 虚报成「全改完了」。与 h_write / h_freeze 对齐，入口一次拒绝。 */
    int isz = vt_size(type);
    if (isz <= 0) {
        send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST,
                 "type bytes not supported for set_results");
        return;
    }
    if (g_eng.results->fuzzy_active) results_materialize(g_eng.results);

    if (all) {
        const cJSON *jv = cJSON_GetObjectItem(p, "value");
        if (!jv) {
            send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST, "value required when all=true");
            return;
        }
        char vbuf[64];
        int ok = 0;
        uint64_t value = parse_value_str(type, j_scalar_str((cJSON *)jv, vbuf, sizeof(vbuf)), &ok);
        if (!ok) {
            send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST, "bad value");
            return;
        }
        uint8_t buf[8];
        encode_value_local(type, value, buf);
        /* 可选 offset/limit（默认 0/全部）：只改结果集窗口内的条目。
         * 两个参数都不传时与旧行为完全一致 —— 老客户端收到的请求/响应逐字节不变。
         * values 数组形式不受影响：那里每条自己带 index/addr，偏移语义已由调用方表达。 */
        const cJSON *jo = cJSON_GetObjectItem(p, "offset");
        uint64_t offset = 0;
        if (jo) {
            if (!cJSON_IsNumber(jo) || jo->valuedouble < 0 || jo->valuedouble > 1e15) {
                send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST,
                         "offset must be a non-negative integer");
                return;
            }
            offset = (uint64_t)jo->valuedouble;
            if (offset >= (uint64_t)g_eng.results->count) {
                char msg[112];
                snprintf(msg, sizeof(msg), "offset out of range (offset=%llu, total=%zu)",
                         (unsigned long long)offset, g_eng.results->count);
                send_err(fd, GGCMD_SET_RESULTS, seq, GGERR_BAD_REQUEST, msg);
                return;
            }
        }
        size_t limit = 0; /* 0 = 到末尾 */
        const cJSON *jl = cJSON_GetObjectItem(p, "limit");
        if (jl && jl->valuedouble >= 1) limit = (size_t)jl->valuedouble;
        size_t start = 0;
        size_t want = results_batch_range(g_eng.results->count, offset, limit, &start);
        size_t written = 0, skipped = 0;
        for (size_t i = 0; i < want; i++) {
            if (driver_write(&g_eng.drv, g_eng.session_pid, g_eng.results->addrs[start + i], buf,
                             (size_t)isz) == (ssize_t)isz)
                written++;
            else
                skipped++;
        }
        cJSON *r = cJSON_CreateObject();
        cJSON_AddNumberToObject(r, "written", (double)written);
        cJSON_AddNumberToObject(r, "skipped", (double)skipped);
        cJSON_AddNumberToObject(r, "total", (double)g_eng.results->count);
        if (jo || jl) {
            cJSON_AddNumberToObject(r, "offset", (double)start);
            cJSON_AddNumberToObject(r, "processed", (double)want);
        }
        send_ok(fd, GGCMD_SET_RESULTS, seq, r);
        cJSON_Delete(r);
        return;
    }

    int n = cJSON_GetArraySize(vals);
    if (n > 10000) n = 10000;

    /* 逐条: 按 index 或 addr 解析目标地址, 按 value 写入 */
    size_t written = 0;
    size_t skipped = 0; /* 解析失败/写入失败的条目：必须回报，否则 written 偏小却像是「全成功」 */
    int m = 0;
    for (int i = 0; i < n && m < n; i++) {
        cJSON *o = cJSON_GetArrayItem(vals, i);
        if (!cJSON_IsObject(o)) {
            skipped++;
            continue;
        }
        cJSON *idxj = cJSON_GetObjectItem(o, "index");
        cJSON *addj = cJSON_GetObjectItem(o, "addr");
        cJSON *vj = cJSON_GetObjectItem(o, "value");
        char vbuf[64];
        int ok = 0;
        uint64_t value = parse_value_str(type, j_scalar_str(vj, vbuf, sizeof(vbuf)), &ok);
        if (!ok) {
            skipped++;
            continue;
        }
        uint64_t addr = 0;
        if (addj) {
            /* 数字形式与字符串形式都要吃：这里在数组元素里，走不到 dispatch 的顶层地址闸门 */
            if (!j_addr_u64(addj, &addr)) {
                skipped++;
                continue;
            }
        } else if (idxj && cJSON_IsNumber(idxj) && idxj->valuedouble >= 0 &&
                   (size_t)idxj->valuedouble < g_eng.results->count) {
            addr = g_eng.results->addrs[(size_t)idxj->valuedouble];
        } else {
            skipped++;
            continue;
        }
        uint8_t buf[8];
        encode_value_local(type, value, buf);
        if (driver_write(&g_eng.drv, g_eng.session_pid, addr, buf, (size_t)isz) == (ssize_t)isz) {
            written++;
        } else {
            skipped++;
        }
        m++;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "written", (double)written);
    cJSON_AddNumberToObject(r, "skipped", (double)skipped);
    send_ok(fd, GGCMD_SET_RESULTS, seq, r);
    cJSON_Delete(r);
}

/* 结果集内过滤（GGCMD_FILTER_RESULTS）。只读操作，不受 safe_mode 限制。
 * 至少要给一个条件：一个都不给就退化成"原样重读全量候选"，既慢又会把 exact_vals
 * 改写成当前值，后续 refine 的变化方向全错。 */
void h_filter_results(int fd, uint32_t seq, cJSON *p) {
    if (g_eng.session_pid <= 0) {
        send_err(fd, GGCMD_FILTER_RESULTS, seq, GGERR_NO_SESSION, "no session");
        return;
    }
    if (g_eng.results->fuzzy_active) results_materialize(g_eng.results);
    if (!g_eng.results->addrs || g_eng.results->count == 0) {
        send_err(fd, GGCMD_FILTER_RESULTS, seq, GGERR_BAD_REQUEST, "no results (search first)");
        return;
    }
    int has_min = 0, has_max = 0, exclude_nan = 0, nonzero = 0;
    double vmin = 0, vmax = 0;
    cJSON *jm = cJSON_GetObjectItem(p, "min");
    if (jm) {
        char b[64];
        const char *s = j_scalar_str(jm, b, sizeof(b));
        char *end = NULL;
        vmin = (s && *s) ? strtod(s, &end) : 0;
        if (!s || *s == '\0' || end == s) {
            send_err(fd, GGCMD_FILTER_RESULTS, seq, GGERR_BAD_REQUEST, "bad min");
            return;
        }
        has_min = 1;
    }
    cJSON *jx2 = cJSON_GetObjectItem(p, "max");
    if (jx2) {
        char b[64];
        const char *s = j_scalar_str(jx2, b, sizeof(b));
        char *end = NULL;
        vmax = (s && *s) ? strtod(s, &end) : 0;
        if (!s || *s == '\0' || end == s) {
            send_err(fd, GGCMD_FILTER_RESULTS, seq, GGERR_BAD_REQUEST, "bad max");
            return;
        }
        has_max = 1;
    }
    cJSON *jex = cJSON_GetObjectItem(p, "exclude_nan");
    if (jex) exclude_nan = cJSON_IsBool(jex) ? cJSON_IsTrue(jex) : (jex->valuedouble != 0);
    cJSON *jnz = cJSON_GetObjectItem(p, "nonzero");
    if (jnz) nonzero = cJSON_IsBool(jnz) ? cJSON_IsTrue(jnz) : (jnz->valuedouble != 0);
    if (!has_min && !has_max && !exclude_nan && !nonzero) {
        send_err(fd, GGCMD_FILTER_RESULTS, seq, GGERR_BAD_REQUEST,
                 "at least one of min/max/exclude_nan/nonzero required");
        return;
    }
    if (has_min && has_max && vmin > vmax) {
        send_err(fd, GGCMD_FILTER_RESULTS, seq, GGERR_BAD_REQUEST, "min > max");
        return;
    }
    size_t before = g_eng.results->count;
    int64_t rem = search_filter_exact(&g_eng.drv, g_eng.session_pid, g_eng.results, has_min, vmin,
                                      has_max, vmax, exclude_nan, nonzero);
    if (rem < 0) {
        send_err(fd, GGCMD_FILTER_RESULTS, seq, GGERR_INTERNAL, "filter failed");
        return;
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddNumberToObject(r, "remaining", (double)rem);
    cJSON_AddNumberToObject(r, "removed", (double)(before - (size_t)rem));
    cJSON_AddBoolToObject(r, "undo_available", 1);
    send_ok(fd, GGCMD_FILTER_RESULTS, seq, r);
    cJSON_Delete(r);
}
