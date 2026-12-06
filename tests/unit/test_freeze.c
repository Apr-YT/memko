/* test_freeze.c — 冻结注册表列表管理单测（T3）
 * 覆盖 freeze_add（新增/同地址更新/超长拒绝/满额拒绝）/remove/clear/count。
 * 不启动循环线程（不触 driver_write），纯列表逻辑，MinGW 可编译。
 */
#include "../../agentd/freeze.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/types.h>

/* 循环线程引用 driver_write；测试不启动线程，提供 shim 满足链接 */
ssize_t driver_write(gg_driver_t *d, pid_t pid, uint64_t addr, const void *buf, size_t len) {
    (void)d;
    (void)pid;
    (void)addr;
    (void)buf;
    (void)len;
    errno = ENOSYS;
    return -1;
}

/* freeze_loop 现在用 process_exists 区分「进程真没了」与「starttime 读不到」；
 * 本测试不启动线程，只需满足链接。返回 1 = 进程还在。 */
int process_exists(pid_t pid) {
    (void)pid;
    return 1;
}

/* freeze_loop 现在每轮比对 process_starttime 防 pid 复用；本测试不起线程，
 * 只需满足链接。返回 0 表示"进程不存在"——正好是本测试里 pid 的实际情况。 */
uint64_t process_starttime(pid_t pid) {
    (void)pid;
    return 0;
}

static int failures = 0;
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (cond) {                                                                                \
            printf("ok  : %s\n", msg);                                                             \
        } else {                                                                                   \
            printf("[FAIL]: %s\n", msg);                                                           \
            failures++;                                                                            \
        }                                                                                          \
    } while (0)

int main(void) {
    gg_freeze_t f;
    CHECK(freeze_init(&f, NULL) == 0, "freeze_init 成功");

    /* 1) 新增单条 */
    uint32_t v1 = 0x12345678;
    CHECK(freeze_add(&f, 0x1000, &v1, sizeof(v1)) == 0, "1) add 单条返回 0");
    CHECK(freeze_count(&f) == 1, "1) count=1");
    CHECK(f.entries[0].addr == 0x1000 && f.entries[0].size == 4 &&
              memcmp(f.entries[0].value, &v1, 4) == 0,
          "1) 条目内容正确");
    CHECK(f.entries[0].active == 1, "1) active=1");

    /* 2) 同地址更新（不新增） */
    uint32_t v2 = 0xdeadbeef;
    CHECK(freeze_add(&f, 0x1000, &v2, sizeof(v2)) == 0, "2) add 同地址返回 0");
    CHECK(freeze_count(&f) == 1, "2) count 仍=1");
    CHECK(memcmp(f.entries[0].value, &v2, 4) == 0, "2) 值已更新");

    /* 3) 超长拒绝 */
    uint8_t big[9] = {0};
    CHECK(freeze_add(&f, 0x2000, big, 9) == -1, "3) size>8 拒绝");
    CHECK(freeze_count(&f) == 1, "3) count 不变");

    /* 4) 多条目 + remove */
    uint64_t v64 = 0x1122334455667788ull;
    CHECK(freeze_add(&f, 0x3000, &v64, 8) == 0, "4) add 8 字节条目");
    CHECK(freeze_count(&f) == 2, "4) count=2");
    CHECK(freeze_remove(&f, 0x1000) == 0, "4) remove 已存在返回 0");
    CHECK(freeze_count(&f) == 1, "4) count=1");
    CHECK(f.entries[0].addr == 0x3000, "4) 剩余条目是 0x3000（memmove 正确）");
    CHECK(freeze_remove(&f, 0x9999) == -1, "4) remove 不存在返回 -1");

    /* 5) clear */
    freeze_clear(&f);
    CHECK(freeze_count(&f) == 0, "5) clear 后 count=0");

    /* 6) 满额拒绝（GG_FREEZE_MAX=256） */
    for (size_t i = 0; i < GG_FREEZE_MAX; i++) {
        uint64_t a = 0x1000000ull + (uint64_t)i * 8;
        CHECK(freeze_add(&f, a, &v64, 8) == 0, "6) 填充条目");
        if (failures > 100) break;
    }
    CHECK(freeze_count(&f) == GG_FREEZE_MAX, "6) 满 256");
    CHECK(freeze_add(&f, 0x99999999, &v64, 8) == -1, "6) 第 257 条拒绝");

    /* 7) size=0 边界（清空后；add 空值不写内容但占位） */
    freeze_clear(&f);
    CHECK(freeze_count(&f) == 0, "7) clear 后 count=0");
    CHECK(freeze_add(&f, 0x7777, NULL, 0) == 0, "7) size=0 允许");
    CHECK(f.entries[f.count - 1].size == 0, "7) size 记录为 0");

    /* 8) freeze save/load 纯函数：round-trip + 全或无 + 输入校验 */
    freeze_clear(&f);
    CHECK(freeze_serialize(&f) == NULL, "8) 空表 serialize 返回 NULL");
    {
        uint32_t v32 = 0xDEADBEEFu;
        uint64_t v64 = 0x1122334455667788ull;
        CHECK(freeze_add(&f, 0x7f0000010000ull, &v32, 4) == 0, "8) 加 dword 条目");
        CHECK(freeze_add(&f, 0x7f0000020000ull, &v64, 8) == 0, "8) 加 qword 条目");
        /* active=0 的条目也要能存取（进程退出自动停写的条目恢复后保持停写） */
        f.entries[1].active = 0;
        char *s = freeze_serialize(&f);
        CHECK(s != NULL, "8) serialize 成功");
        if (s) {
            /* 换一张新表 load：round-trip 后逐字段比对 */
            gg_freeze_t f2;
            CHECK(freeze_init(&f2, NULL) == 0, "8) 第二张表 init");
            uint32_t junk = 0xAAAAAAAau;
            CHECK(freeze_add(&f2, 0x9999, &junk, 4) == 0, "8) 第二张表预放噪声条目");
            int64_t n = freeze_deserialize(&f2, s);
            CHECK(n == 2, "8) load 返回 2 条");
            CHECK(freeze_count(&f2) == 2, "8) load 后 count=2（噪声条目被替换）");
            CHECK(f2.entries[0].addr == 0x7f0000010000ull && f2.entries[0].size == 4 &&
                      f2.entries[0].active == 1 && memcmp(f2.entries[0].value, &v32, 4) == 0,
                  "8) dword 条目 round-trip 完整");
            CHECK(f2.entries[1].addr == 0x7f0000020000ull && f2.entries[1].size == 8 &&
                      f2.entries[1].active == 0 && memcmp(f2.entries[1].value, &v64, 8) == 0,
                  "8) qword 条目 round-trip 完整（active=0 保留）");

            /* 全或无：坏条目必须让原表原样保留 */
            const char *bad_size = "{\"count\":1,\"entries\":[{\"addr\":\"0x1000\",\"size\":9,"
                                   "\"active\":1,\"value\":\"0x00\"}]}";
            int64_t rc = freeze_deserialize(&f2, bad_size);
            CHECK(rc == -1, "8) size=9 非法被拒");
            CHECK(freeze_count(&f2) == 2, "8) 拒载后原表原样保留（全或无）");
            const char *bad_hex = "{\"count\":1,\"entries\":[{\"addr\":\"0x1000\",\"size\":2,"
                                  "\"active\":1,\"value\":\"0xZZ\"}]}";
            CHECK(freeze_deserialize(&f2, bad_hex) == -1, "8) 非 hex value 被拒");
            const char *bad_count = "{\"count\":3,\"entries\":[{\"addr\":\"0x1000\",\"size\":2,"
                                    "\"active\":1,\"value\":\"0x00\"}]}";
            CHECK(freeze_deserialize(&f2, bad_count) == -1, "8) count 与数组不符被拒");
            CHECK(freeze_deserialize(&f2, "not json") == -1, "8) 非 JSON 被拒");
            CHECK(freeze_deserialize(&f2, s) == 2, "8) 好数据再次 load 成功");
            free(s);
        }
    }

    /* 9) size=0 条目序列化：输出必须是确定的空 hex，不能把栈残渣写进存档。
     * 该条目能被产出、但 deserialize 会按 "size 必须在 1..8" 整体拒绝 ——
     * 属于有意的不对称：调用方不该用 0 长度冻结做持久化。 */
    {
        freeze_clear(&f);
        CHECK(freeze_add(&f, 0x8888, NULL, 0) == 0, "9) size=0 条目加入");
        char *s = freeze_serialize(&f);
        CHECK(s != NULL, "9) size=0 表 serialize 成功");
        if (s) {
            CHECK(strstr(s, "\"size\":0") != NULL, "9) 输出含 size:0");
            CHECK(strstr(s, "\"value\":\"0x\"") != NULL,
                  "9) size=0 的 value 是空 hex（不是未初始化栈内容）");
            gg_freeze_t f3;
            CHECK(freeze_init(&f3, NULL) == 0, "9) 第三张表 init");
            CHECK(freeze_deserialize(&f3, s) == -1, "9) size=0 的存档被 deserialize 拒绝");
            free(s);
        }
    }

    /* 10) 写回合并：连续段划分与结果回填（纯函数，不触驱动） */
    {
        gg_freeze_entry_t es[6];
        uint64_t ra[6];
        uint16_t rl[6], ro[6];
        memset(es, 0, sizeof(es));
        for (size_t i = 0; i < 6; i++) {
            es[i].active = 1;
            es[i].size = 4;
        }

        /* 10a) 三条严格相邻 → 一段，长度 12 */
        es[0].addr = 0x1000;
        es[1].addr = 0x1004;
        es[2].addr = 0x1008;
        size_t n = freeze_plan_runs(es, 3, GG_FREEZE_RUN_MAX, ra, rl, ro);
        CHECK(n == 1 && ra[0] == 0x1000 && rl[0] == 12 && ro[0] == 0 && ro[1] == 0 && ro[2] == 0,
              "10a) 相邻三条并为一段 len=12");

        /* 10b) 有空隙 → 两段 */
        es[1].addr = 0x1008;
        n = freeze_plan_runs(es, 2, GG_FREEZE_RUN_MAX, ra, rl, ro);
        CHECK(n == 2 && ro[0] == 0 && ro[1] == 1 && rl[0] == 4 && rl[1] == 4,
              "10b) 地址不衔接分为两段");

        /* 10c) 重叠（后条压在前条中间）→ 必须单独成段，顺序保持 */
        es[0].addr = 0x1000;
        es[0].size = 8;
        es[1].addr = 0x1004;
        es[1].size = 4;
        n = freeze_plan_runs(es, 2, GG_FREEZE_RUN_MAX, ra, rl, ro);
        CHECK(n == 2 && ro[0] == 0 && ro[1] == 1 && ra[1] == 0x1004,
              "10c) 重叠条目不并段，保持覆盖顺序");

        /* 10d) 非 active 条目不参与分段 */
        es[0].addr = 0x1000;
        es[0].size = 4;
        es[0].active = 0;
        es[1].addr = 0x1004;
        es[1].size = 4;
        es[2].addr = 0x1008;
        es[2].size = 4;
        es[2].active = 1;
        n = freeze_plan_runs(es, 3, GG_FREEZE_RUN_MAX, ra, rl, ro);
        CHECK(n == 1 && ro[0] == GG_FREEZE_RUN_NONE && ro[1] == 0 && ro[2] == 0 && rl[0] == 8,
              "10d) 非 active 跳过，后两条仍并段");

        /* 10e) max_run 截断：上限 6 时两条 4 字节相邻条目不能并（8 > 6） */
        es[0].active = 1;
        n = freeze_plan_runs(es, 2, 6, ra, rl, ro);
        CHECK(n == 2 && ro[0] == 0 && ro[1] == 1, "10e) 超过 max_run 不并段");

        /* 10f) 回填：全写成功 */
        es[0].addr = 0x1000;
        es[1].addr = 0x1004;
        es[2].addr = 0x1008;
        es[2].active = 1;
        for (size_t i = 0; i < 3; i++) es[i].last_err = 99;
        n = freeze_plan_runs(es, 3, GG_FREEZE_RUN_MAX, ra, rl, ro);
        freeze_apply_write_result(es, 3, ro, 0, 12, 0);
        CHECK(es[0].last_err == 0 && es[1].last_err == 0 && es[2].last_err == 0,
              "10f) 全写成功三条 last_err 清零");

        /* 10g) 回填：短写到 6 字节 → 第一条成功，第二、三条跨边界记 EIO */
        freeze_apply_write_result(es, 3, ro, 0, 6, 0);
        CHECK(es[0].last_err == 0 && es[1].last_err == EIO && es[2].last_err == EIO,
              "10g) 短写时跨边界条目记 EIO");

        /* 10h) 回填：整段失败 ESRCH → 全部停写 */
        freeze_apply_write_result(es, 3, ro, 0, -1, ESRCH);
        CHECK(es[0].last_err == ESRCH && es[0].active == 0 && es[2].active == 0,
              "10h) ESRCH 整段停写");

        /* 10i) 回填：整段失败非 ESRCH → 记错但保持 active */
        es[0].active = 1;
        es[2].active = 1;
        freeze_apply_write_result(es, 3, ro, 0, -1, EIO);
        CHECK(es[0].last_err == EIO && es[0].active == 1, "10i) EIO 记错但不自动停写");
    }

    if (failures == 0) {
        printf("\nALL FREEZE TESTS PASSED\n");
        return 0;
    }
    printf("\n%d FAILURES\n", failures);
    return 1;
}
