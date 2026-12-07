#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_doc_numbers.py — PROJECT_MAP.md 的数字断言 vs 实测值

背景（2026-12-05）：PROJECT_MAP.md 自称「全仓唯一的数字出处」，但它没有任何
机制保证自己是对的。一次核对发现：护栏写 9 道实际 10 道、四层行数全部漂移、
`version.c` 实际叫 `ko_version.c`、单测源数 21 实际 20。漂移全靠人手发现。

本护栏把能机械算的数字全部重算一遍，与文档里的断言逐条比对。

设计原则（这是本文件最容易出错的地方，所以写死）：
  1. **断言定位不到 = FAIL**，不是「跳过」。每一类都有一个「至少应匹配 N 处」
     的下限，写死在 EXPECT_MIN 里。文档改格式导致正则失效时必须炸，不能绿灯。
  2. 只核「有唯一确定性来源」的数字。需要人工判断的一律不核 —— 一条误报会让
     整个护栏被当成噪音关掉，那比没有护栏更糟。
  3. 行数按 LF 计（等价 `wc -l`）。不要用「非空行」，口径不一就是反向结论。

用法: python check_doc_numbers.py <gg-root>
退出码: 0=全部对上, 1=有漂移或有断言定位不到, 2=前置缺失（文档/目录不存在）
"""

import os
import re
import sys

DOC_REL = os.path.join("docs", "engineering", "PROJECT_MAP.md")

# 每类断言「应该匹配到几处」（不是下限，是精确值）。
# 计数单位是 check() 调用次数，不是条款数：每层/每小节各占 2 次（文件数 + 行数）。
# 低于这个数说明有断言从文档里消失了，或者正则匹配不上 —— 两种情况都必须炸。
# 加文件/加层时改这里，这也是本护栏唯一需要手动跟进的常量。
EXPECT_MIN = {
    "layer_rows": 10,  # §2 五层表格：5 层 × 2 个数字
    "section_heads": 6,  # §4 三个小节标题：3 个 × 2 个数字
    "file_rows": 37,  # §4 表格里的单文件行数（含 memko_touch.c 与 phy_mem 三文件）
    "header_rows": 4,  # 两行「头文件 N 个」各 2 个数字
    "tools": 3,  # "63 个工具" + "schema 63 / session 63"
    "wire_enum": 1,
    "tests_src": 2,  # §7 "20 个源 / 4,371 行"
    "tests_break": 3,  # §8 "（20 个源，19 个可执行 + 1 个仅语法检查）"
    "guardrails": 2,  # §7 表格 + §8 正文
    "total_lines": 1,
    "ko_size": 2,
    "layout_assert": 1,  # §7 "16 项布局 assert"
    "cmd_counts": 2,  # §6 "内存模块 MC_* 共 N 条" + "断点模块 BC_* 共 N 条"
}

LAYERS = (
    # (文档里的层名, 目录列表, 是否只算文件本身)
    ("PC 侧", ["server"]),
    ("PC 界面", ["ui"]),
    ("设备侧", ["agentd"]),
    ("协议", ["shared"]),
    ("内核侧", [os.path.join("ko", "rw-driver"), os.path.join("ko", "brk-driver")]),
)

SRC_EXT = (".c", ".cpp", ".h", ".hpp")


def lf(path):
    with open(path, "rb") as f:
        return f.read().count(b"\n")


def walk_src(root, rels):
    out = []
    for rel in rels:
        d = os.path.join(root, rel)
        if not os.path.isdir(d):
            continue
        for dirpath, dirnames, filenames in os.walk(d):
            dirnames[:] = [x for x in dirnames if x not in (".git", "build", "__pycache__")]
            for fn in filenames:
                if fn.endswith(SRC_EXT):
                    out.append(os.path.join(dirpath, fn))
    return out


def num(s):
    return int(s.replace(",", ""))


def main():
    root = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    )
    root = re.sub(r"^/([a-zA-Z])/", lambda m: m.group(1).upper() + ":/", root)
    root = os.path.normpath(root)

    doc_path = os.path.join(root, DOC_REL)
    if not os.path.isfile(doc_path):
        print(f"[doc-numbers] SKIP: 找不到 {DOC_REL}")
        return 2
    doc = open(doc_path, encoding="utf-8", errors="replace").read()
    lines = doc.split("\n")

    # ---------- 真值 ----------
    layer_stat = {}
    for name, rels in LAYERS:
        files = walk_src(root, rels)
        layer_stat[name] = (len(files), sum(lf(p) for p in files))
    total_lines = sum(v[1] for v in layer_stat.values())

    # 全仓源文件索引（文件名 -> [(相对路径, 行数)]），给 §4 单文件行用
    src_index = {}
    all_layers = [r for _, rels in LAYERS for r in rels]
    for p in walk_src(root, all_layers):
        src_index.setdefault(os.path.basename(p), []).append((p, lf(p)))

    # schema 工具数
    sc = os.path.join(root, "server", "mcp", "schema.cpp")
    tools_n = (
        len(re.findall(r'tool\(\s*"', open(sc, encoding="utf-8", errors="replace").read()))
        if os.path.isfile(sc)
        else -1
    )

    # wire 枚举
    wp = os.path.join(root, "shared", "wire_protocol.h")
    wire_n = -1
    if os.path.isfile(wp):
        names = set(
            re.findall(r"GGCMD_[A-Z_0-9]+", open(wp, encoding="utf-8", errors="replace").read())
        )
        wire_n = len(names - {"GGCMD_MAX"})

    # 单测
    ud = os.path.join(root, "tests", "unit")
    tsrcs = []
    if os.path.isdir(ud):
        tsrcs = sorted(f for f in os.listdir(ud) if re.match(r"^test_.*\.(c|cpp)$", f))
    t_src_n = len(tsrcs)
    t_src_lines = sum(lf(os.path.join(ud, f)) for f in tsrcs) if tsrcs else -1
    t_syntax = [f for f in tsrcs if "posix_syntax" in f]
    t_exe_n = t_src_n - len(t_syntax)

    # 护栏道数
    bat = os.path.join(ud, "run_tests.bat")
    guard_n = -1
    if os.path.isfile(bat):
        bat_text = open(bat, encoding="gbk", errors="replace").read()
        seen = []
        for c in re.findall(r"check_[a-z_]+\.py", bat_text):
            if c not in seen:
                seen.append(c)
        # ruff 不是 check_*.py，但它是真实的一道格式 + lint 护栏，按名计数会漏
        if "ruff format --check" in bat_text:
            seen.append("ruff")
        guard_n = len(seen)

    # KO 产物大小
    ko_size = {}
    kb = os.path.join(root, "build", "ko_built")
    if os.path.isdir(kb):
        for f in os.listdir(kb):
            if f.endswith(".ko"):
                ko_size[f] = os.path.getsize(os.path.join(kb, f))

    # ---------- 比对 ----------
    fails = []
    hits = {k: 0 for k in EXPECT_MIN}
    info = []

    def check(kind, where, what, doc_v, real_v):
        hits[kind] += 1
        if doc_v != real_v:
            fails.append(f"{where}: {what} 文档 {doc_v} / 实测 {real_v}")

    # 1) §2 五层表格
    LAYER_RE = re.compile(
        r"^\|\s*(PC 侧|PC 界面|设备侧|协议|内核侧)\s*\|[^|]*\|[^|]*\|[^|]*\|\s*"
        r"(\d+)\s*\|\s*([\d,]+)\s*\|"
    )
    for i, ln in enumerate(lines, 1):
        m = LAYER_RE.match(ln)
        if not m:
            continue
        name = m.group(1)
        want_f, want_l = layer_stat[name]
        check("layer_rows", f"PROJECT_MAP:{i} §2", f"{name} 文件数", int(m.group(2)), want_f)
        check("layer_rows", f"PROJECT_MAP:{i} §2", f"{name} 行数", num(m.group(3)), want_l)

    # 2) §2 标题总行数
    m = re.search(r"进程边界与代码量（([\d,]+) 行", doc)
    if m:
        check("total_lines", "PROJECT_MAP §2 标题", "总行数", num(m.group(1)), total_lines)

    # 3) §4 小节标题 + 其中的单文件表格行
    SEC_RE = re.compile(r"^###\s*[^`]*`(server|agentd|ko)/`（(\d+) 文件 / ([\d,]+) 行）")
    FILE_RE = re.compile(r"^\|(?:[^|\n]*\|)*?\s*`([^`+]+\.[ch](?:pp)?)`\s*\|\s*([\d,]+)\s*\|")
    cur_dir = None
    for i, ln in enumerate(lines, 1):
        sm = SEC_RE.match(ln)
        if sm:
            key = sm.group(1)
            rels = (
                [key]
                if key != "ko"
                else [os.path.join("ko", "rw-driver"), os.path.join("ko", "brk-driver")]
            )
            files = walk_src(root, rels)
            check(
                "section_heads",
                f"PROJECT_MAP:{i} §4 小节",
                f"{key}/ 文件数",
                int(sm.group(2)),
                len(files),
            )
            check(
                "section_heads",
                f"PROJECT_MAP:{i} §4 小节",
                f"{key}/ 行数",
                num(sm.group(3)),
                sum(lf(p) for p in files),
            )
            cur_dir = key
            continue
        if ln.startswith("## ") and not ln.startswith("### "):
            cur_dir = None
            continue
        fm = FILE_RE.match(ln)
        if not fm or cur_dir is None:
            continue
        fname, want = fm.group(1), num(fm.group(2))
        if "*" in fname:
            # 通配符聚合行（phy_mem*.h）无法定位到单个文件，只记 NOTE 不核
            info.append(f"PROJECT_MAP:{i} 通配符行 {fname} 跳过核对")
            continue
        # 相对当前小节目录找，找不到再全仓唯一匹配
        cand = os.path.join(root, cur_dir, fname)
        if os.path.isfile(cand):
            real = lf(cand)
        else:
            ent = src_index.get(os.path.basename(fname), [])
            if len(ent) != 1:
                check("file_rows", f"PROJECT_MAP:{i} §4", f"{fname}（无法唯一定位）", want, -1)
                continue
            real = ent[0][1]
        check("file_rows", f"PROJECT_MAP:{i} §4", fname, want, real)

    # 4) 头文件 N 个 | 行数
    HDR_RE = re.compile(r"^\|\s*头文件\s*(\d+)\s*个\s*\|\s*([\d,]+)\s*\|(.*)$")
    for i, ln in enumerate(lines, 1):
        hm = HDR_RE.match(ln)
        if not hm:
            continue
        want_n, want_l, tail = int(hm.group(1)), num(hm.group(2)), hm.group(3)
        rest = re.search(r"其余\s*(\d+)\s*个", tail)
        listed = re.findall(r"`([A-Za-z0-9_.]+\.h)`", tail)
        if rest:
            # 「其余 N 个」的写法：无法从列表求和，改用所属目录的全部头文件
            sec = None
            for j in range(i - 1, -1, -1):
                sm = re.match(r"^###\s*[^`]*`(server|agentd|ko)/`", lines[j])
                if sm:
                    sec = sm.group(1)
                    break
            if sec is None:
                check("header_rows", f"PROJECT_MAP:{i} §4", "头文件所属小节定位", 1, 0)
                continue
            hs = [p for p in walk_src(root, [sec]) if p.endswith((".h", ".hpp"))]
            check("header_rows", f"PROJECT_MAP:{i} §4", "头文件个数", want_n, len(hs))
            check(
                "header_rows", f"PROJECT_MAP:{i} §4", "头文件行数", want_l, sum(lf(p) for p in hs)
            )
        else:
            tot = 0
            ok = True
            for h in listed:
                sec = None
                for j in range(i - 1, -1, -1):
                    sm = re.match(r"^###\s*[^`]*`(server|agentd|ko)/`", lines[j])
                    if sm:
                        sec = sm.group(1)
                        break
                cand = os.path.join(root, sec or "", h)
                if os.path.isfile(cand):
                    tot += lf(cand)
                else:
                    ent = src_index.get(h, [])
                    if len(ent) == 1:
                        tot += ent[0][1]
                    else:
                        ok = False
            check("header_rows", f"PROJECT_MAP:{i} §4", "头文件个数", want_n, len(listed))
            if ok:
                check("header_rows", f"PROJECT_MAP:{i} §4", "头文件行数", want_l, tot)

    # 5) 工具数（两处：N 个工具 / schema N / session N）
    for i, ln in enumerate(lines, 1):
        for mm in re.finditer(r"(\d+)\s*个工具", ln):
            check("tools", f"PROJECT_MAP:{i}", "工具数", int(mm.group(1)), tools_n)
        mm = re.search(r"schema\s*(\d+)\s*/\s*session\s*(\d+)", ln)
        if mm:
            check("tools", f"PROJECT_MAP:{i}", "schema 工具数", int(mm.group(1)), tools_n)
            check("tools", f"PROJECT_MAP:{i}", "session 工具数", int(mm.group(2)), tools_n)

    # 6) wire 枚举
    mm = re.search(r"wire 枚举\s*(\d+)\s*条命令值", doc)
    if mm:
        check("wire_enum", "PROJECT_MAP §5", "wire 枚举数", int(mm.group(1)), wire_n)

    # 7) 单测源 / 行
    mm = re.search(r"(\d+)\s*个源\s*/\s*([\d,]+)\s*行", doc)
    if mm:
        check("tests_src", "PROJECT_MAP §7", "单测源数", int(mm.group(1)), t_src_n)
        check("tests_src", "PROJECT_MAP §7", "单测行数", num(mm.group(2)), t_src_lines)

    # 8) 单测构成
    mm = re.search(r"（(\d+) 个源，(\d+) 个可执行 \+ (\d+) 个仅语法检查", doc)
    if mm:
        check("tests_break", "PROJECT_MAP §8", "源数", int(mm.group(1)), t_src_n)
        check("tests_break", "PROJECT_MAP §8", "可执行数", int(mm.group(2)), t_exe_n)
        check("tests_break", "PROJECT_MAP §8", "仅语法检查数", int(mm.group(3)), len(t_syntax))

    # 9) 护栏道数（两处写法：§8 的「结构护栏 10 道」、§7 表格的「| 结构护栏 | ✅ | 10 道」）
    GUARD_RE = re.compile(
        r"结构护栏\s*(\d+)\s*道"
        r"|结构护栏\s*\|[^|\n]*\|[^|\n]*?(\d+)\s*道"
    )
    for i, ln in enumerate(lines, 1):
        for mm in GUARD_RE.finditer(ln):
            want = int(mm.group(1) or mm.group(2))
            check("guardrails", f"PROJECT_MAP:{i}", "护栏道数", want, guard_n)

    # 10) KO 产物大小（文件名可带目录前缀，比对时取 basename）
    for i, ln in enumerate(lines, 1):
        for mm in re.finditer(r"`([A-Za-z0-9_.\-/]+\.ko)`（([\d,]+) B）", ln):
            f, want = os.path.basename(mm.group(1)), num(mm.group(2))
            if f in ko_size:
                check("ko_size", f"PROJECT_MAP:{i}", f, want, ko_size[f])
            else:
                # 断言在文档里定位到了，只是本机没有构建产物可比。自检统计的是
                # 「文档断言还能否被正则找到」，不是「实际核对了几个数」；否则
                # CI 干净 checkout 没有 build/ko_built，会把 0 处误判成正则失效。
                hits["ko_size"] += 1
                info.append(f"PROJECT_MAP:{i} {f} 无构建产物，跳过大小核对")

    # 11) 布局断言项数（scripts/ko_layout_assert.h 里宏调用的次数，减掉 #define 自身）
    la = os.path.join(root, "scripts", "ko_layout_assert.h")
    if os.path.isfile(la):
        n_la = (
            len(
                re.findall(
                    r"GG_LAYOUT_ASSERT\(", open(la, encoding="utf-8", errors="replace").read()
                )
            )
            - 1
        )
        mm = re.search(r"(\d+) 项布局 assert", doc)
        if mm:
            check("layout_assert", "PROJECT_MAP §7", "布局断言项数", int(mm.group(1)), n_la)

    # 12) 驱动命令条数（§6「内存模块 MC_* 共 N 条」/「断点模块 BC_* 共 N 条」）
    #     只数带行首的 `NAME = 数字`，注释与 #define 都不匹配。
    dh = os.path.join(root, "agentd", "driver.h")
    if os.path.isfile(dh):
        body = open(dh, encoding="utf-8", errors="replace").read()
        n_mc = len(re.findall(r"^\s*MC_[A-Z0-9_]+\s*=\s*\d+", body, re.M))
        n_bc = len(re.findall(r"^\s*BC_[A-Z0-9_]+\s*=\s*\d+", body, re.M))
        for pat, what, real in (
            (r"内存模块 `MC_\*` 共 (\d+) 条", "内存模块命令数", n_mc),
            (r"断点模块 `BC_\*` 共 (\d+) 条", "断点模块命令数", n_bc),
        ):
            mm = re.search(pat, doc)
            if mm:
                check("cmd_counts", "PROJECT_MAP §6", what, int(mm.group(1)), real)

    # ---------- 断言定位下限 ----------
    for kind, need in EXPECT_MIN.items():
        if hits[kind] != need:
            fails.append(
                f"{kind}: 只定位到 {hits[kind]} 处断言，应为 {need} 处"
                f"（文档改格式了？正则失效必须炸，不能静默通过）"
            )

    # ---------- 输出 ----------
    print(f"[doc-numbers] gg root = {root}")
    for ln in info:
        print(f"  [NOTE] {ln}")
    if fails:
        print(f"\n[FAIL] PROJECT_MAP 有 {len(fails)} 处数字与实测不符：")
        for f in fails:
            print(f"  - {f}")
        print("\n 改代码后请按 §7 重跑并更新 PROJECT_MAP；文档数字不是装饰。")
        return 1
    print(
        f"[doc-numbers] OK：{sum(hits.values())} 处数字断言全部与实测一致"
        f"（层 {hits['layer_rows']} / 单文件 {hits['file_rows']} / 头文件 {hits['header_rows']}"
        f" / 工具 {hits['tools']} / 护栏 {hits['guardrails']}"
        f" / 布局断言 {hits['layout_assert']} / 命令条数 {hits['cmd_counts']}）"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
