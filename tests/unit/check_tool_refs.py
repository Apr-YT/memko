#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_tool_refs.py — 工具名的引用一致性：schema 权威 vs 全仓字符串引用

背景（2026-12-05）：工具名从 `gg_*` 改成 `memko_*`（63 个）。改名最怕的是
"漏了一个"——schema.cpp 与 session.cpp 两边都漏改同一个时，名字集合仍然相等，
check_dispatch_consistency.py 会放行；而 ui/main.cpp、tools/*.py、tests/*.py
这 15 个文件里硬编码的名字不在任何护栏的视野里，只有运行时才炸成 unknown tool。

本护栏把"谁用了哪些工具名"扫一遍，三件事：
  ERR ① 出现旧前缀的工具名字符串 —— 改名漏了
  ERR ② 出现本前缀但 schema 里没有的名字 —— 拼写错，或工具已删而调用方还在
  WARN ③ schema 有、全仓却无人引用 —— 可能是死工具

白名单 LEGACY_ALLOWED 里逐条写理由。它只装"长得像工具名但其实不是"的字符串，
不能当"暂时先放过"的抽屉。

用法: python check_tool_refs.py <gg-root>
退出码: 0=通过（可能有 WARN）, 1=有 ERR, 2=前置缺失
"""

import os
import re
import sys

TOOL_PREFIX = "memko_"
OLD_PREFIX = "gg_"

# 计数下限：解析失败必须炸，不能因为扫到 0 个就当没事。
MIN_AUTH = 60
MIN_REF = 100

# 长得像工具名、实际不是的字符串。每条必须写理由。
LEGACY_ALLOWED = {
    "gg_lk": "内核模块全局锁的 proc 节点名（rw-driver 侧 `GG_LOCK_NAME`），不是工具名",
    "gg_mm": "同上，brk-driver 侧的锁节点名",
    "gg_no_such_tool": "回归测试故意构造的不存在名字，用来验 UNKNOWN_TOOL 错误路径",
}

SRC_EXT = (".c", ".cpp", ".h", ".hpp", ".py", ".ps1", ".sh", ".bat")
SKIP_DIRS = {".git", "build", "__pycache__", "node_modules"}
SKIP_PATH_FRAG = ("ko\\upstream", "docs\\archive", "docs\\audit")


def main():
    root = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    )
    root = re.sub(r"^/([a-zA-Z])/", lambda m: m.group(1).upper() + ":/", root)
    root = os.path.normpath(root)

    sc = os.path.join(root, "server", "mcp", "schema.cpp")
    if not os.path.isfile(sc):
        print("[tool-refs] SKIP: 找不到 server/mcp/schema.cpp")
        return 2

    auth = set(
        re.findall(
            r'tool\(\s*"(' + TOOL_PREFIX + r'[a-z_]+)"',
            open(sc, encoding="utf-8", errors="replace").read(),
        )
    )
    if len(auth) < MIN_AUTH:
        print(
            f"[tool-refs] FAIL: schema 只解析到 {len(auth)} 个工具名，应 ≥{MIN_AUTH}"
            f"（前缀改了？正则失效必须炸）"
        )
        return 1

    # 扫全仓：每个工具名字符串 -> 出现在哪些文件
    new_re = re.compile(r'"(' + TOOL_PREFIX + r'[A-Za-z0-9_]+)"')
    old_re = re.compile(r'"(' + OLD_PREFIX + r'[A-Za-z0-9_]+)"')
    used, legacy = {}, {}

    for dp, dns, fns in os.walk(root):
        dns[:] = [d for d in dns if d not in SKIP_DIRS]
        rel_dir = os.path.relpath(dp, root)
        if any(f in rel_dir for f in SKIP_PATH_FRAG):
            continue
        for fn in fns:
            if not fn.endswith(SRC_EXT):
                continue
            p = os.path.join(dp, fn)
            rel = os.path.relpath(p, root)
            try:
                txt = open(p, encoding="utf-8", errors="replace").read()
            except OSError:
                continue
            for m in new_re.finditer(txt):
                used.setdefault(m.group(1), set()).add(rel)
            for m in old_re.finditer(txt):
                legacy.setdefault(m.group(1), set()).add(rel)

    print(f"[tool-refs] gg root = {root}")
    print(f"[tool-refs] schema 权威 {len(auth)} 个 / 全仓引用 {len(used)} 个名字")

    fails, warns = [], []
    ref_total = sum(len(v) for v in used.values())
    if ref_total < MIN_REF:
        fails.append(f"全仓只扫到 {ref_total} 处工具名引用，应 ≥{MIN_REF}（扫描失效？）")

    # ① 旧前缀残留
    for name in sorted(legacy):
        if name in LEGACY_ALLOWED:
            print(f"  [NOTE] {name}: {LEGACY_ALLOWED[name]}")
            continue
        files = ", ".join(sorted(legacy[name]))
        fails.append(f"① 旧前缀残留：{name}  <- {files}")

    # ② 用了 schema 没有的名字
    for name in sorted(set(used) - auth):
        files = ", ".join(sorted(used[name]))
        fails.append(f"② schema 里没有的名字：{name}  <- {files}")

    # ③ schema 有但无人引用
    for name in sorted(auth - set(used)):
        warns.append(f"③ schema 声明但全仓无人引用：{name}")

    if warns:
        print()
        for w in warns:
            print(f"[WARN] {w}")
    if fails:
        print()
        for f in fails:
            print(f"[FAIL] {f}")
        print("\n 改名要改全：schema/、session/、ui/、tools/、tests/、scripts/ 都引用工具名。")
        return 1

    print(
        f"[tool-refs] OK：{ref_total} 处引用全部落在 schema 的 {len(auth)} 个名字内，无旧前缀残留"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
