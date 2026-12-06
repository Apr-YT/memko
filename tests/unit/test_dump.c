/* test_dump.c — region dump/restore 与区域 diff 的护栏（dump.h / dump.c）
 *
 * 覆盖：
 *   - 头部 pack/unpack 往返（v2 带来源进程名）、v1 旧头部兼容读、坏
 *     magic/version/payload_len/pname_len 拒绝、短缓冲拒绝
 *   - dump→restore 完整流程（假驱动映射一块静态内存）：写回内容、头部版本/偏移、
 *     来源进程校验（同名放行 / 异名拒绝且不写 / force 放行）、v1 文件放行
 *   - FNV-1a 流式累积、已知向量、翻位检测
 *   - 区域 diff 状态机
 * 真驱动下的同一条链路走 itest（设备端）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dump.h"

/* ---- 假驱动：把 [FAKE_ADDR, FAKE_ADDR+FAKE_LEN) 映射到静态缓冲。
 * dump/restore 的核心循环只需要这两个函数，本机就能跑完整流程（含失败分支）。 ---- */
#define FAKE_ADDR 0x10000000ull
#define FAKE_LEN 4096u
static uint8_t g_ram[FAKE_LEN];

#include "driver.h"
static int fake_ok(uint64_t addr, size_t len) {
    if (addr < FAKE_ADDR) return 0;
    uint64_t off = addr - FAKE_ADDR;
    return off <= FAKE_LEN && len <= FAKE_LEN - off;
}
ssize_t driver_read_ex(gg_driver_t *d, pid_t pid, uint64_t addr, void *buf, size_t len, int force) {
    (void)d;
    (void)pid;
    (void)force;
    if (!fake_ok(addr, len)) return -1;
    memcpy(buf, g_ram + (addr - FAKE_ADDR), len);
    return (ssize_t)len;
}
ssize_t driver_write(gg_driver_t *d, pid_t pid, uint64_t addr, const void *buf, size_t len) {
    (void)d;
    (void)pid;
    if (!fake_ok(addr, len)) return -1;
    memcpy(g_ram + (addr - FAKE_ADDR), buf, len);
    return (ssize_t)len;
}

static int fails = 0;
#define CHECK(cond, msg)                                                                           \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            printf("  [FAIL] %s\n", msg);                                                          \
            fails++;                                                                               \
        }                                                                                          \
    } while (0)

/* ---- 差异回调收集（gg_diff_feed 在热循环里回调，这里只做拷贝） ---- */
#define MAXREC 64
typedef struct {
    uint64_t addr;
    uint64_t span;
    size_t pre;
    uint8_t a[GG_DIFF_PREFIX];
    uint8_t b[GG_DIFF_PREFIX];
} rec_t;
static rec_t g_recs[MAXREC];
static int g_nrecs;

static void rec_cb(void *ud, uint64_t addr, uint64_t span, const uint8_t *a, const uint8_t *b,
                   size_t pre) {
    (void)ud;
    if (g_nrecs >= MAXREC) return;
    rec_t *r = &g_recs[g_nrecs++];
    r->addr = addr;
    r->span = span;
    r->pre = pre;
    memcpy(r->a, a, pre);
    memcpy(r->b, b, pre);
}

/* 跑一趟完整扫描（begin+feed+finish），返回区间数 */
static size_t diff_run(const uint8_t *a, const uint8_t *b, size_t len, uint64_t base, size_t gap,
                       size_t max_regions, gg_diff_state_t *st_out) {
    gg_diff_state_t st;
    gg_diff_begin(&st, base, gap, max_regions);
    g_nrecs = 0;
    gg_diff_feed(&st, a, b, len, rec_cb, NULL);
    gg_diff_finish(&st, rec_cb, NULL);
    if (st_out) *st_out = st;
    return st.regions;
}

int main(void) {
    /* ---- header pack/unpack 往返（v2：带来源进程名） ---- */
    {
        uint8_t hdr[GG_DUMP_HEADER_LEN];
        gg_dump_hdr_t h;
        memset(&h, 0, sizeof(h));
        h.version = GG_DUMP_VERSION;
        h.orig_addr = 0x7f00abcd1234ull;
        h.payload_len = 0x10000ull;
        h.checksum = 0xdeadbeefu;
        snprintf(h.pname, sizeof(h.pname), "com.game.target");
        gg_dump_header_pack(hdr, &h);
        gg_dump_hdr_t o;
        CHECK(gg_dump_header_unpack(hdr, sizeof(hdr), &o) == 0, "unpack valid header");
        CHECK(o.orig_addr == 0x7f00abcd1234ull, "orig_addr roundtrip");
        CHECK(o.payload_len == 0x10000ull, "payload_len roundtrip");
        CHECK(o.checksum == 0xdeadbeefu, "checksum roundtrip");
        CHECK(strcmp(o.pname, "com.game.target") == 0, "pname roundtrip");
        CHECK(o.version == GG_DUMP_VERSION && o.hdr_len == GG_DUMP_HEADER_LEN,
              "v2 header length = 64");
        /* magic 字节序："GGRD" 小端 → 44 52 47 47 */
        CHECK(hdr[0] == 'D' && hdr[1] == 'R' && hdr[2] == 'G' && hdr[3] == 'G',
              "magic bytes little-endian GGRD");
        /* pname_len 字段与实际写入一致，尾部剩余字节为零（不泄漏栈内容） */
        uint32_t nl = 0;
        memcpy(&nl, hdr + 28, 4);
        CHECK(nl == strlen("com.game.target"), "pname_len field matches");
        int tail_zero = 1;
        for (size_t i = GG_DUMP_HEADER_LEN_LEGACY + nl; i < sizeof(hdr); i++)
            if (hdr[i] != 0) tail_zero = 0;
        CHECK(tail_zero, "pname tail zeroed");
    }

    /* ---- v1 旧头部（32 字节、无进程名）必须仍能读 ---- */
    {
        uint8_t hdr[GG_DUMP_HEADER_LEN];
        gg_dump_hdr_t h;
        memset(&h, 0, sizeof(h));
        h.version = GG_DUMP_VERSION_LEGACY;
        h.orig_addr = 0x400000ull;
        h.payload_len = 512;
        h.checksum = 0x1234u;
        gg_dump_header_pack(hdr, &h);
        gg_dump_hdr_t o;
        /* 只给 32 字节（v1 文件的真实长度）也必须解析成功 */
        CHECK(gg_dump_header_unpack(hdr, GG_DUMP_HEADER_LEN_LEGACY, &o) == 0, "v1 header unpack");
        CHECK(o.version == GG_DUMP_VERSION_LEGACY && o.hdr_len == GG_DUMP_HEADER_LEN_LEGACY,
              "v1 hdr_len = 32");
        CHECK(o.pname[0] == '\0', "v1 has no source process");
        CHECK(o.orig_addr == 0x400000ull && o.payload_len == 512, "v1 fields roundtrip");
    }

    /* ---- 坏头部必须拒绝 ---- */
    {
        uint8_t hdr[GG_DUMP_HEADER_LEN];
        gg_dump_hdr_t h, o;
        memset(&h, 0, sizeof(h));
        h.version = GG_DUMP_VERSION;
        h.orig_addr = 0x1000;
        h.payload_len = 0x100;
        snprintf(h.pname, sizeof(h.pname), "pp");
        gg_dump_header_pack(hdr, &h);
        hdr[0] ^= 0xff; /* 坏 magic */
        CHECK(gg_dump_header_unpack(hdr, sizeof(hdr), &o) == -1, "bad magic rejected");
        gg_dump_header_pack(hdr, &h);
        hdr[4] = 9; /* 坏版本 */
        CHECK(gg_dump_header_unpack(hdr, sizeof(hdr), &o) == -1, "bad version rejected");
        gg_dump_header_pack(hdr, &h);
        /* pname_len 超出数组：按它 memcpy 会越界 */
        uint32_t bad_nl = GG_DUMP_PNAME_MAX;
        memcpy(hdr + 28, &bad_nl, 4);
        CHECK(gg_dump_header_unpack(hdr, sizeof(hdr), &o) == -1, "pname_len overflow rejected");
        h.payload_len = 0; /* len=0 */
        gg_dump_header_pack(hdr, &h);
        CHECK(gg_dump_header_unpack(hdr, sizeof(hdr), &o) == -1, "len=0 rejected");
        h.payload_len = GG_DUMP_MAX_BYTES + 1; /* len 超上限 */
        gg_dump_header_pack(hdr, &h);
        CHECK(gg_dump_header_unpack(hdr, sizeof(hdr), &o) == -1, "len over cap rejected");
        h.payload_len = GG_DUMP_MAX_BYTES; /* 恰好等于上限：合法边界 */
        gg_dump_header_pack(hdr, &h);
        CHECK(gg_dump_header_unpack(hdr, sizeof(hdr), &o) == 0, "len==cap accepted");
        h.payload_len = 0x100;
        gg_dump_header_pack(hdr, &h);
        CHECK(gg_dump_header_unpack(hdr, GG_DUMP_HEADER_LEN_LEGACY - 1, &o) == -1,
              "short buffer rejected");
        CHECK(gg_dump_header_unpack(hdr, GG_DUMP_HEADER_LEN_LEGACY, &o) == -1,
              "v2 header needs full 64 bytes");
    }

    /* ---- dump → restore 全流程（假驱动） ---- */
    {
        const char *path = "test_dump_tmp.bin";
        const char *v1path = "test_dump_tmp_v1.bin";
        char err[192];
        remove(path);
        remove(v1path);
        gg_driver_t drv;
        memset(&drv, 0, sizeof(drv));

        /* 原始内容：可辨认的序列，restore 后逐字节对得上 */
        for (size_t i = 0; i < FAKE_LEN; i++) g_ram[i] = (uint8_t)(i * 7 + 3);

        gg_dump_hdr_t rh;
        CHECK(gg_region_dump_to_file(&drv, 1, FAKE_ADDR, FAKE_LEN, path, "proc_a", err,
                                     sizeof(err)) == 0,
              "dump to file");

        /* 文件头必须是 v2 且记着来源进程 */
        FILE *f = fopen(path, "rb");
        CHECK(f != NULL, "dump file created");
        if (f) {
            gg_dump_hdr_t fh;
            CHECK(gg_dump_read_header(f, &fh, err, sizeof(err)) == 0, "read_header from file");
            CHECK(fh.version == GG_DUMP_VERSION && fh.hdr_len == GG_DUMP_HEADER_LEN,
                  "file header is v2");
            CHECK(strcmp(fh.pname, "proc_a") == 0, "file header records source process");
            CHECK(fh.orig_addr == FAKE_ADDR && fh.payload_len == FAKE_LEN,
                  "file header records range");
            fclose(f);
        }

        /* 同名目标恢复：内容逐字节回到 dump 时的快照 */
        memset(g_ram, 0xEE, FAKE_LEN);
        memset(&rh, 0, sizeof(rh));
        CHECK(gg_region_restore_from_file(&drv, 1, path, 0, "proc_a", 0, &rh, err, sizeof(err)) ==
                  0,
              "restore into same-name target");
        int same = 1;
        for (size_t i = 0; i < FAKE_LEN; i++)
            if (g_ram[i] != (uint8_t)(i * 7 + 3)) same = 0;
        CHECK(same, "restore wrote back every byte");
        CHECK(strcmp(rh.pname, "proc_a") == 0, "restore reports source process");
        CHECK(rh.orig_addr == FAKE_ADDR && rh.payload_len == FAKE_LEN, "restore reports range");

        /* 异名目标：拒绝，且一个字节都不许写 */
        memset(g_ram, 0xEE, FAKE_LEN);
        err[0] = '\0';
        CHECK(gg_region_restore_from_file(&drv, 1, path, 0, "proc_b", 0, NULL, err, sizeof(err)) !=
                  0,
              "restore into other process refused");
        CHECK(strstr(err, "proc_a") && strstr(err, "proc_b"), "refusal names both processes");
        int untouched = 1;
        for (size_t i = 0; i < FAKE_LEN; i++)
            if (g_ram[i] != 0xEE) untouched = 0;
        CHECK(untouched, "refusal wrote nothing");

        /* force：放行 */
        CHECK(gg_region_restore_from_file(&drv, 1, path, 0, "proc_b", 1, NULL, err, sizeof(err)) ==
                  0,
              "force allows foreign restore");
        same = 1;
        for (size_t i = 0; i < FAKE_LEN; i++)
            if (g_ram[i] != (uint8_t)(i * 7 + 3)) same = 0;
        CHECK(same, "forced restore wrote back every byte");

        /* 目标名解析不出来（NULL/空串）：按旧行为放行（进程已退出时靠写失败兜底） */
        memset(g_ram, 0xEE, FAKE_LEN);
        CHECK(gg_region_restore_from_file(&drv, 1, path, 0, NULL, 0, NULL, err, sizeof(err)) == 0,
              "unknown target name falls back to legacy behaviour");

        /* addr_override：写到别处（对照分析用）。先用可辨认序列填满，dump 前半块，
         * 再把整块抹成 0xEE，然后写回到后半块 —— 只有后半块该出现序列首字节。 */
        for (size_t i = 0; i < FAKE_LEN; i++) g_ram[i] = (uint8_t)(i * 7 + 3);
        CHECK(gg_region_dump_to_file(&drv, 1, FAKE_ADDR, FAKE_LEN / 2, path, "proc_a", err,
                                     sizeof(err)) == 0,
              "dump half page for override test");
        memset(g_ram, 0xEE, FAKE_LEN);
        CHECK(gg_region_restore_from_file(&drv, 1, path, FAKE_ADDR + FAKE_LEN / 2, "proc_a", 0, NULL,
                                          err, sizeof(err)) == 0,
              "restore with addr override");
        CHECK(g_ram[FAKE_LEN / 2] == 3 && g_ram[FAKE_LEN / 2 + 1] == 10 && g_ram[0] == 0xEE,
              "addr override wrote to the requested offset only");

        /* v1 旧文件（32 字节头 + 数据）：无进程名 → 不做来源校验，数据偏移 32 */
        {
            FILE *vf = fopen(v1path, "wb");
            CHECK(vf != NULL, "v1 file created");
            if (vf) {
                uint8_t hdr[GG_DUMP_HEADER_LEN];
                gg_dump_hdr_t h;
                memset(&h, 0, sizeof(h));
                h.version = GG_DUMP_VERSION_LEGACY;
                h.orig_addr = FAKE_ADDR;
                h.payload_len = FAKE_LEN;
                uint8_t payload[FAKE_LEN];
                for (size_t i = 0; i < FAKE_LEN; i++) payload[i] = (uint8_t)(i * 3 + 1);
                h.checksum = gg_fnv1a32(payload, FAKE_LEN, GG_FNV_OFFSET_BASIS);
                gg_dump_header_pack(hdr, &h);
                fwrite(hdr, 1, GG_DUMP_HEADER_LEN_LEGACY, vf);
                fwrite(payload, 1, FAKE_LEN, vf);
                fclose(vf);
            }
            memset(g_ram, 0xEE, FAKE_LEN);
            CHECK(gg_region_restore_from_file(&drv, 1, v1path, 0, "proc_b", 0, NULL, err,
                                              sizeof(err)) == 0,
                  "v1 dump restores despite unknown source");
            same = 1;
            for (size_t i = 0; i < FAKE_LEN; i++)
                if (g_ram[i] != (uint8_t)(i * 3 + 1)) same = 0;
            CHECK(same, "v1 dump wrote back every byte (data offset 32)");
        }

        /* 短读失败：dump 必须删掉半成品文件、不留可用的备份 */
        remove(path);
        CHECK(gg_region_dump_to_file(&drv, 1, FAKE_ADDR + FAKE_LEN - 256, 512, path, "proc_a", err,
                                     sizeof(err)) != 0,
              "dump past the mapped end fails on short read");
        FILE *mf = fopen(path, "rb");
        CHECK(mf == NULL, "failed dump leaves no file behind");
        if (mf) fclose(mf);
        remove(path);
        remove(v1path);
    }

    /* ---- FNV-1a：流式累积 == 一次算完；已知向量；翻位检测 ---- */
    {
        uint8_t data[300];
        for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 37 + 5);
        uint32_t whole = gg_fnv1a32(data, sizeof(data), GG_FNV_OFFSET_BASIS);
        uint32_t split = gg_fnv1a32(data, 100, GG_FNV_OFFSET_BASIS);
        split = gg_fnv1a32(data + 100, 150, split);
        split = gg_fnv1a32(data + 250, 50, split);
        CHECK(whole == split, "streamed fnv equals one-shot");
        /* 空块不改状态（seed 透传语义；dump len>0 下的防御性确认） */
        CHECK(gg_fnv1a32(data, 0, 0x1234) == 0x1234, "empty block is identity");
        /* 标准 FNV-1a 向量：与 PC 侧/外部现成实现可互校验 dump 文件的前提 */
        CHECK(gg_fnv1a32(NULL, 0, GG_FNV_OFFSET_BASIS) == 0x811c9dc5u, "fnv empty = basis");
        uint8_t one = 'a';
        CHECK(gg_fnv1a32(&one, 1, GG_FNV_OFFSET_BASIS) == 0xe40c292cu, "fnv 'a' vector");
        /* 翻一个位，校验和必须变（restore 拒坏文件的根据） */
        data[42] ^= 0x01;
        CHECK(gg_fnv1a32(data, sizeof(data), GG_FNV_OFFSET_BASIS) != whole,
              "single bit flip changes sum");
    }

    /* ---- 区域差异状态机：区间划分 / gap 合并 / 跨块 / 截断 ---- */
    {
        uint8_t a[256], b[256];
        gg_diff_state_t st;
        memset(a, 0x11, sizeof(a));
        memset(b, 0x11, sizeof(b));

        /* 全同 */
        CHECK(diff_run(a, b, sizeof(a), 0x1000, 0, 0, &st) == 0, "identical buffers -> 0 regions");
        CHECK(st.diff_bytes == 0, "identical -> diff_bytes 0");

        /* 单字节差异：地址 = base + 偏移，span=1，前缀带新旧值 */
        b[100] = 0x22;
        CHECK(diff_run(a, b, sizeof(a), 0x1000, 0, 0, &st) == 1, "single byte diff -> 1 region");
        CHECK(g_recs[0].addr == 0x1000 + 100 && g_recs[0].span == 1,
              "region addr/span at base+100");
        CHECK(st.diff_bytes == 1, "single byte -> diff_bytes 1");
        /* span=1 时前缀截到 1 字节（pre 取 min(pre_len, span)） */
        CHECK(g_recs[0].pre == 1 && g_recs[0].a[0] == 0x11 && g_recs[0].b[0] == 0x22,
              "prefix carries old/new byte");

        /* 两段差异相隔 3 个相同字节：gap=0 分开，gap=4 合并 */
        memset(b, 0x11, sizeof(b));
        b[10] = 0xAA;
        b[14] = 0xBB;
        CHECK(diff_run(a, b, sizeof(a), 0x2000, 0, 0, &st) == 2, "gap=0 -> two separate regions");
        CHECK(st.diff_bytes == 2, "gap=0 -> diff_bytes 2");
        CHECK(diff_run(a, b, sizeof(a), 0x2000, 4, 0, &st) == 1, "gap=4 merges gaps of 3 bytes");
        CHECK(g_recs[0].span == 5, "merged span covers from first to last diff");
        CHECK(st.diff_bytes == 2, "merged region still reports exact diff_bytes (2)");
        /* gap 恰好等于间隔时合并，小于时分开（边界） */
        CHECK(diff_run(a, b, sizeof(a), 0x2000, 3, 0, NULL) == 1, "gap==3 merges exactly");
        CHECK(diff_run(a, b, sizeof(a), 0x2000, 2, 0, NULL) == 2, "gap==2 splits");

        /* 跨块：32 字节连续差异分三次 feed，必须仍是 1 个区间 */
        memset(b, 0x11, sizeof(b));
        for (int i = 8; i < 40; i++) b[i] = (uint8_t)(0x50 + i);
        gg_diff_begin(&st, 0x3000, 0, 0);
        g_nrecs = 0;
        gg_diff_feed(&st, a, b, 16, rec_cb, NULL);
        gg_diff_feed(&st, a + 16, b + 16, 16, rec_cb, NULL);
        gg_diff_feed(&st, a + 32, b + 32, 224, rec_cb, NULL);
        gg_diff_finish(&st, rec_cb, NULL);
        CHECK(g_nrecs == 1, "cross-chunk run stays a single region");
        CHECK(g_recs[0].addr == 0x3000 + 8 && g_recs[0].span == 32,
              "cross-chunk region addr/span correct");
        CHECK(st.diff_bytes == 32, "cross-chunk diff_bytes 32");
        /* 前缀只在段起点块内抓：起点在块 1 的 i=8，块内剩余 8 字节 */
        CHECK(g_recs[0].pre == 8, "cross-chunk prefix limited to start chunk remainder");
        CHECK(g_recs[0].a[0] == 0x11 && g_recs[0].b[0] == (uint8_t)(0x50 + 8),
              "cross-chunk prefix starts at run start");

        /* max_regions 截断 */
        memset(b, 0x11, sizeof(b));
        for (int i = 0; i < 100; i += 2) b[i] = 0x99; /* 50 个单字节区间 */
        CHECK(diff_run(a, b, sizeof(a), 0x4000, 0, 3, &st) == 3, "max_regions stops at 3");
        CHECK(st.truncated == 1, "max_regions sets truncated");
        CHECK(g_nrecs == 3, "only 3 callbacks emitted");

        /* 尾字节差异必须在 finish 时吐出（in_run 未关闭） */
        memset(b, 0x11, sizeof(b));
        b[255] = 0x77;
        gg_diff_begin(&st, 0x6000, 0, 0);
        g_nrecs = 0;
        gg_diff_feed(&st, a, b, 256, rec_cb, NULL);
        CHECK(g_nrecs == 0, "trailing diff not emitted before finish");
        gg_diff_finish(&st, rec_cb, NULL);
        CHECK(g_nrecs == 1 && g_recs[0].addr == 0x6000 + 255, "finish flushes the trailing region");

        /* 空块 feed 是 no-op（分块循环的边界，块大小正好整除时会出现） */
        gg_diff_begin(&st, 0x5000, 0, 0);
        g_nrecs = 0;
        gg_diff_feed(&st, a, b, 0, rec_cb, NULL);
        gg_diff_finish(&st, rec_cb, NULL);
        CHECK(st.base == 0x5000 && st.regions == 0, "empty feed is a no-op");

        /* 长区间前缀上限 16 */
        memset(b, 0x11, sizeof(b));
        memset(b + 32, 0x77, 64); /* 64 字节连续差异 */
        CHECK(diff_run(a, b, sizeof(a), 0x7000, 0, 0, &st) == 1, "long run -> 1 region");
        CHECK(g_recs[0].span == 64, "long run span == 64");
        CHECK(g_recs[0].pre == GG_DIFF_PREFIX, "long run prefix capped at 16");
    }

    if (fails) {
        printf("test_dump: %d failure(s)\n", fails);
        return 1;
    }
    printf("test_dump: all passed\n");
    return 0;
}
