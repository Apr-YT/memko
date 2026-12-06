/* freeze.c — 冻结注册表与循环线程
 *
 * 循环线程每 GG_FREEZE_INTERVAL_MS 毫秒把注册表内所有地址写回锁定值。
 * 进程退出（写入 ESRCH）时自动停掉对应条目并记 last_err。
 */
#include "freeze.h"
#include "process.h"           /* process_starttime */
#include "third_party/cJSON.h" /* freeze_deserialize 的 JSON 解析 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int freeze_init(gg_freeze_t *f, gg_driver_t *drv) {
    memset(f, 0, sizeof(*f));
    f->drv = drv;
    f->pid = -1;
    f->mtx = malloc(sizeof(pthread_mutex_t));
    f->thread = malloc(sizeof(pthread_t));
    f->cond = malloc(sizeof(pthread_cond_t));
    if (!f->mtx || !f->thread || !f->cond) {
        /* 只成一半时必须回滚另一半：原实现直接 return -1，成功的那块没人释放；
         * 更要紧的是 f->mtx 可能为 NULL，而 freeze_add/freeze_count 等不做判空
         * （只有 freeze_start/freeze_stop 判），一旦被调用就是 lock(NULL) 崩溃。
         * 调用方（main）在这个返回码上直接拒启动，不会走到那些函数。 */
        free(f->mtx);
        free(f->thread);
        free(f->cond);
        f->mtx = NULL;
        f->thread = NULL;
        f->cond = NULL;
        return -1;
    }
    pthread_mutex_init((pthread_mutex_t *)f->mtx, NULL);
    /* 条件变量用 CLOCK_MONOTONIC：定时等待不受系统对时 / 时钟跳变影响 */
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init((pthread_cond_t *)f->cond, &ca);
    pthread_condattr_destroy(&ca);
    return 0;
}

/* 按插入顺序切连续段。重叠判定用「addr < 段尾」而不是「addr != 段尾」：
 * 同址、交叉都算重叠，都不能并段。 */
size_t freeze_plan_runs(const gg_freeze_entry_t *entries, size_t count, size_t max_run,
                        uint64_t *run_addr, uint16_t *run_len, uint16_t *run_of) {
    size_t nrun = 0;
    for (size_t i = 0; i < count; i++) {
        const gg_freeze_entry_t *e = &entries[i];
        if (!e->active || e->size == 0 || e->size > sizeof(e->value)) {
            run_of[i] = GG_FREEZE_RUN_NONE;
            continue;
        }
        if (nrun > 0) {
            uint64_t end = run_addr[nrun - 1] + run_len[nrun - 1];
            /* 地址回绕（end < addr）也走不并段分支：把回绕区当成一段写出去
             * 没有意义，单独成段至少让驱动按它自己的校验报错 */
            int adjacent = (e->addr == end) && (end >= run_addr[nrun - 1]);
            size_t new_len = (size_t)run_len[nrun - 1] + e->size;
            if (adjacent && new_len <= max_run) {
                run_len[nrun - 1] = (uint16_t)new_len;
                run_of[i] = (uint16_t)(nrun - 1);
                continue;
            }
        }
        run_addr[nrun] = e->addr;
        run_len[nrun] = e->size;
        run_of[i] = (uint16_t)nrun;
        nrun++;
    }
    return nrun;
}

void freeze_apply_write_result(gg_freeze_entry_t *entries, size_t count, const uint16_t *run_of,
                               uint16_t run, ssize_t r, int err) {
    size_t off = 0;
    for (size_t i = 0; i < count; i++) {
        if (run_of[i] != run) continue;
        gg_freeze_entry_t *e = &entries[i];
        if (r < 0) {
            /* 驱动失败分支不一定设 errno，调用方已用 EIO 兜底；last_err=0
             * 会被展示端当成「冻结正常」 */
            e->last_err = err;
            if (err == ESRCH) e->active = 0;
        } else if ((size_t)r >= off + e->size) {
            e->last_err = 0;
        } else {
            e->last_err = EIO; /* 短写：锁定值没完整落进目标 */
        }
        off += e->size;
    }
}

static void *freeze_loop(void *arg) {
    gg_freeze_t *f = (gg_freeze_t *)arg;
    while (atomic_load(&f->running)) {
        /* ★ pid 复用守卫：pid 只是编号，目标退出后内核会把它分给新进程。
         * 裸 pid 继续写下去，改的就是别人的内存（写成功、无报错，只能靠现象
         * 才发现）。starttime 在同一个 pid 上对新进程必然不同，是唯一可靠判据。
         * 每轮都查（100ms 一次，一次 open+read，代价远低于写错进程的后果）。 */
        uint64_t st = process_starttime(f->pid);
        if (st == 0) {
            /* 读不到 starttime（pid 1 这类目标在部分权限/内核组合下
             * /proc/<pid>/stat 不可读）。冻结是**写**操作：身份无法确认就不能
             * 继续写 —— 写错进程的代价远高于停掉冻结。但 last_err 必须如实
             * 区分「进程没了」与「确认不了」，否则现场会按"进程不存在"去排查，
             * 而进程其实活得好好的（与 session_guard 那处同一类问题）。 */
            int gone = !process_exists(f->pid);
            pthread_mutex_lock((pthread_mutex_t *)f->mtx);
            for (size_t i = 0; i < f->count; i++) {
                f->entries[i].active = 0;
                f->entries[i].last_err = gone ? ESRCH : EBUSY;
            }
            atomic_store(&f->running, 0);
            pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
            break;
        }
        if (f->pid_starttime != 0 && st != f->pid_starttime) {
            pthread_mutex_lock((pthread_mutex_t *)f->mtx);
            for (size_t i = 0; i < f->count; i++) {
                f->entries[i].active = 0;
                f->entries[i].last_err = ESRCH;
            }
            atomic_store(&f->running, 0);
            pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
            break;
        }
        pthread_mutex_lock((pthread_mutex_t *)f->mtx);
        /* 按连续段合并写：先 plan（纯函数），再逐段拼缓冲、一次 driver_write，
         * 最后按段回填每条的 last_err。缓冲上限 GG_FREEZE_RUN_MAX 是静态的
         * 最坏情形，栈上分配即可。 */
        uint64_t run_addr[GG_FREEZE_MAX];
        uint16_t run_len[GG_FREEZE_MAX];
        uint16_t run_of[GG_FREEZE_MAX];
        uint8_t run_buf[GG_FREEZE_RUN_MAX];
        size_t nrun =
            freeze_plan_runs(f->entries, f->count, GG_FREEZE_RUN_MAX, run_addr, run_len, run_of);
        for (uint16_t ri = 0; ri < nrun; ri++) {
            size_t off = 0;
            for (size_t i = 0; i < f->count; i++) {
                if (run_of[i] != ri) continue;
                memcpy(run_buf + off, f->entries[i].value, f->entries[i].size);
                off += f->entries[i].size;
            }
            errno = 0;
            ssize_t w = driver_write(f->drv, f->pid, run_addr[ri], run_buf, run_len[ri]);
            int werr = errno;
            freeze_apply_write_result(f->entries, f->count, run_of, ri, w, werr ? werr : EIO);
        }
        pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
        /* 轮间等待：在条件变量上定时等一个间隔，freeze_stop 会广播把它立刻唤醒。
         * 原来一觉睡满 100ms，freeze_stop 的 pthread_join 要等这一觉睡醒才返回 ——
         * detach 与换目标（attach 先 session_drop → freeze_stop）平白多等一个间隔
         * （2026-12-07 全工具普查：detach p50 100.2ms）。绝对期限 + 循环重等：
         * 虚假唤醒不会提前进入下一轮。 */
        struct timespec until;
        clock_gettime(CLOCK_MONOTONIC, &until);
        until.tv_nsec += (long)GG_FREEZE_INTERVAL_MS * 1000000L;
        if (until.tv_nsec >= 1000000000L) {
            until.tv_sec += 1;
            until.tv_nsec -= 1000000000L;
        }
        pthread_mutex_lock((pthread_mutex_t *)f->mtx);
        int rc = 0;
        while (rc != ETIMEDOUT && atomic_load(&f->running))
            rc = pthread_cond_timedwait((pthread_cond_t *)f->cond, (pthread_mutex_t *)f->mtx,
                                        &until);
        pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    }
    return NULL;
}

int freeze_start(gg_freeze_t *f, pid_t pid) {
    if (!f || !f->mtx || !f->thread) return -1;
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    if (f->thread_started) { /* 已在运行：不重复创建，否则旧线程变孤儿 */
        pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
        return -1;
    }
    f->pid = pid;
    f->pid_starttime = process_starttime(pid);
    atomic_store(&f->running, 1);
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    if (pthread_create((pthread_t *)f->thread, NULL, freeze_loop, f) != 0) {
        pthread_mutex_lock((pthread_mutex_t *)f->mtx);
        atomic_store(&f->running, 0);
        pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
        return -1; /* 创建失败必须让调用方知道，否则冻结静默失效 */
    }
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    f->thread_started = 1;
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    return 0;
}

void freeze_stop(gg_freeze_t *f) {
    if (!f || !f->mtx) return;
    int started;
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    atomic_store(&f->running, 0);
    started = f->thread_started;
    /* 线程此刻多半在条件变量上等下一轮：置位后必须广播，否则它要等到本轮
     * 100ms 期限才醒来检查 running。 */
    if (f->cond) pthread_cond_broadcast((pthread_cond_t *)f->cond);
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    /* 只在确实创建过线程时 join。原实现无条件 join 一块 malloc 出来但从未
     * 初始化过的 pthread_t —— attach 流程在首次启动前就会调到这里。 */
    if (started && f->thread) {
        pthread_join(*(pthread_t *)f->thread, NULL);
        pthread_mutex_lock((pthread_mutex_t *)f->mtx);
        f->thread_started = 0;
        pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    }
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    memset(f->entries, 0, sizeof(f->entries));
    f->count = 0;
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
}

int freeze_add(gg_freeze_t *f, uint64_t addr, const void *value, size_t size) {
    if (size > 8) return -1;
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    /* 查重：同地址更新值 */
    for (size_t i = 0; i < f->count; i++) {
        if (f->entries[i].addr == addr) {
            memcpy(f->entries[i].value, value, size);
            f->entries[i].size = (uint8_t)size;
            f->entries[i].active = 1;
            f->entries[i].last_err = 0;
            pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
            return 0;
        }
    }
    if (f->count >= GG_FREEZE_MAX) {
        pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
        return -1;
    }
    gg_freeze_entry_t *e = &f->entries[f->count++];
    e->addr = addr;
    memcpy(e->value, value, size);
    e->size = (uint8_t)size;
    e->active = 1;
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    return 0;
}

int freeze_remove(gg_freeze_t *f, uint64_t addr) {
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    for (size_t i = 0; i < f->count; i++) {
        if (f->entries[i].addr == addr) {
            memmove(&f->entries[i], &f->entries[i + 1],
                    (f->count - i - 1) * sizeof(gg_freeze_entry_t));
            f->count--;
            pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
            return 0;
        }
    }
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    return -1;
}

void freeze_clear(gg_freeze_t *f) {
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    memset(f->entries, 0, sizeof(f->entries));
    f->count = 0;
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
}

size_t freeze_count(gg_freeze_t *f) {
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    size_t n = f->count;
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    return n;
}

/* ---------- 冻结表持久化 ----------
 *
 * 冻结列表活在 agentd 内存，重启即丢 —— 挂机锁血场景下这是致命的：
 * 冻结一断，血量被游戏逻辑打下去，用户还以为锁着。save/load 让冻结
 * 像结果集一样可跨会话恢复。序列化/反序列化是纯函数（不碰文件），
 * 文件 IO 在 handler 薄壳，PC 上可 round-trip 单测。 */

static inline int fz_hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

char *freeze_serialize(const gg_freeze_t *f) {
    if (!f || f->count == 0 || f->count > GG_FREEZE_MAX) return NULL;
    /* 每条最坏 ~78 字节（addr 18 + value 19 + 字段开销），256 条 < 22KB */
    size_t cap = 64 + f->count * 96;
    char *s = malloc(cap);
    if (!s) return NULL;
    int off = snprintf(s, cap, "{\"count\":%zu,\"entries\":[", f->count);
    /* 先拷快照再拼串：serialize 不加锁（调用方持锁读会阻塞冻结循环），
     * 直接在锁外逐条读 entries 有撕裂风险 —— 注册表结构定长、写方持锁，
     * 这里持锁拷一份再离线格式化最干净。 */
    gg_freeze_entry_t snap[GG_FREEZE_MAX];
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    size_t n = f->count < GG_FREEZE_MAX ? f->count : GG_FREEZE_MAX;
    memcpy(snap, f->entries, n * sizeof(snap[0]));
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    for (size_t i = 0; i < n && off > 0 && (size_t)off < cap - 96; i++) {
        const gg_freeze_entry_t *e = &snap[i];
        /* vhex 必须清零：size=0 的条目是合法的（freeze_add 接受 0 长度），
         * 此时下面的循环一次都不执行，未初始化的栈内容会被 "%s" 读出去 ——
         * 既是 UB，也会把栈残渣写进存档。同理 e->size 超过 value[8] 时只能
         * 按 8 截断，否则 vhex 越界写（size 是 uint8_t，损坏时可达 255）。 */
        char vhex[19] = {0};
        size_t nbytes = e->size <= sizeof(e->value) ? (size_t)e->size : sizeof(e->value);
        for (size_t b = 0; b < nbytes; b++) snprintf(vhex + b * 2, 3, "%02x", e->value[b]);
        off += snprintf(s + off, cap - (size_t)off,
                        "%s{\"addr\":\"0x%llx\",\"size\":%d,\"active\":%d,"
                        "\"value\":\"0x%s\"}",
                        i ? "," : "", (unsigned long long)e->addr, (int)e->size, e->active ? 1 : 0,
                        vhex);
    }
    if (off <= 0 || (size_t)off >= cap - 4) {
        free(s);
        return NULL;
    }
    /* 收尾的 "]}": 返回值不再使用（直接 return s），所以不加回 off ——
     * clang 分析器对此报 deadcode.DeadStores，虽然无害但会掩盖真正的死赋值。 */
    snprintf(s + off, cap - (size_t)off, "]}");
    return s;
}

int64_t freeze_deserialize(gg_freeze_t *f, const char *json_text) {
    if (!f || !json_text) return -1;
    cJSON *j = cJSON_Parse(json_text);
    if (!j) return -1;
    cJSON *jc = cJSON_GetObjectItem(j, "count");
    cJSON *je = cJSON_GetObjectItem(j, "entries");
    if (!cJSON_IsNumber(jc) || !cJSON_IsArray(je)) {
        cJSON_Delete(j);
        return -1;
    }
    size_t n = (size_t)jc->valuedouble;
    /* cJSON_GetArraySize 返回 int：直接和 size_t 比会触发 -Wsign-compare。
     * 负数只可能来自 API 异常，按非法处理。 */
    int asz = cJSON_GetArraySize(je);
    if (n == 0 || asz < 0 || n != (size_t)asz || n > GG_FREEZE_MAX) {
        cJSON_Delete(j);
        return -1;
    }
    /* 先离线校验全部条目，全或无：任一条非法就放弃，不动原表 ——
     * 半载入的冻结表比没载入的更危险（用户以为都锁上了，实际锁了一半） */
    gg_freeze_entry_t tmp[GG_FREEZE_MAX];
    memset(tmp, 0, sizeof(tmp));
    size_t k = 0;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, je) {
        cJSON *ja = cJSON_GetObjectItem(item, "addr");
        cJSON *js = cJSON_GetObjectItem(item, "size");
        cJSON *jv = cJSON_GetObjectItem(item, "value");
        cJSON *jact = cJSON_GetObjectItem(item, "active");
        if (!cJSON_IsString(ja) || !cJSON_IsNumber(js) || !cJSON_IsString(jv) ||
            !cJSON_IsNumber(jact)) {
            cJSON_Delete(j);
            return -1;
        }
        int sz = (int)js->valuedouble;
        if (sz < 1 || sz > 8) {
            cJSON_Delete(j);
            return -1;
        }
        char *end = NULL;
        uint64_t addr = strtoull(ja->valuestring, &end, 16);
        if (!end || *end) {
            cJSON_Delete(j);
            return -1;
        }
        const char *vs = jv->valuestring;
        if (vs[0] == '0' && (vs[1] == 'x' || vs[1] == 'X')) vs += 2;
        if (strlen(vs) != (size_t)sz * 2) {
            cJSON_Delete(j);
            return -1;
        }
        for (int b = 0; b < sz; b++) {
            int hi = fz_hexval(vs[b * 2]);
            int lo = fz_hexval(vs[b * 2 + 1]);
            if (hi < 0 || lo < 0) {
                cJSON_Delete(j);
                return -1;
            }
            tmp[k].value[b] = (uint8_t)((hi << 4) | lo);
        }
        tmp[k].addr = addr;
        tmp[k].size = (uint8_t)sz;
        tmp[k].active = jact->valuedouble != 0;
        tmp[k].last_err = 0;
        k++;
    }
    /* 单锁原子替换：循环线程可能正在逐条写回，逐条 add/remove 会露出
     * 半旧半新的中间态（一部分地址还在被写旧值） */
    pthread_mutex_lock((pthread_mutex_t *)f->mtx);
    memcpy(f->entries, tmp, k * sizeof(tmp[0]));
    f->count = k;
    pthread_mutex_unlock((pthread_mutex_t *)f->mtx);
    cJSON_Delete(j);
    return (int64_t)k;
}
