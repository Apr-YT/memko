#!/usr/bin/env python3
"""check_stale_refs.py — 改名/删除后，文字引用是否还指着旧路径

背景（2026-12-05，一天之内踩到三次）：
  - docs/engineering/RWPROC33_ADAPTER.md 归档改名后，.gitignore 与两处注释
    仍写旧路径，还把「改动前先读那一节」指到一个不再存在的位置
  - tests/integration/run_itest.ps1 仍引 agentd/version.c（第 1 波已改
    ko_version.c）——单元测试与十道护栏全绿，只有真跑集成测试才炸
  - scripts/lint.bat 扫 tools/memko-ui（已移 ui/）和一个根本不存在的 native/，
    两行 for /R 对不存在的目录不报错，静默跳过

这三处的共同点：**编译器、构建脚本、代码符号 grep 都看不见**。
那就是「三遍扫描」里唯一需要人工的那一遍，本脚本把它机械化了。

做法：读 docs/engineering/RENAMES.json（改名账本）：
  - renamed: 旧路径 -> 现路径 / null(已删)
  - exempt : <文件>:<旧名>，有意保留的历史说明（例如「某脚本已于某日删除」）
只对「旧路径在磁盘上确实不存在」的条目扫描。旧路径仍然存在的（如
build/rwProcMem33/ 是上游工作副本）一律不判，避免把合法用法报成过期。

用法: check_stale_refs.py <gg-root>
退出码: 0=无过期引用, 1=发现过期引用, 2=参数错误
"""

import json
import os
import subprocess
import sys

# 历史归档区：里面出现旧名是正常的（改名前的原始记录 + 上游原样）
SKIP_DIRS = (
    "docs/archive/",
    "ko/upstream/",
    "docs/research/",
    "docs/audit/",
)
# NAMING 要引旧名做对照，账本自身当然也含旧名；本脚本的 docstring 要举实例，
# 同样必须写出旧名，否则解释不了它在防什么。
SKIP_FILES = (
    "docs/engineering/NAMING.md",
    "docs/engineering/RENAMES.json",
    "scripts/check_stale_refs.py",
)


def tracked_files(root):
    try:
        out = subprocess.run(
            ["git", "-C", root, "ls-files"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
    except OSError as e:
        print("[stale-refs] FAIL: 无法执行 git: %s" % e, file=sys.stderr)
        return None
    if out.returncode != 0:
        print(
            "[stale-refs] FAIL: git ls-files 失败: %s" % (out.stderr or "").strip(), file=sys.stderr
        )
        return None
    return [ln for ln in out.stdout.splitlines() if ln]


def looks_textual(path):
    try:
        with open(path, "rb") as f:
            return b"\x00" not in f.read(8192)
    except OSError:
        return False


def main():
    if len(sys.argv) < 2:
        print("[stale-refs] usage: check_stale_refs.py <gg-root>", file=sys.stderr)
        return 2
    root = os.path.abspath(sys.argv[1])

    ledger_path = os.path.join(root, "docs", "engineering", "RENAMES.json")
    if not os.path.isfile(ledger_path):
        # 账本还没建不是失败：新克隆/未启用此护栏的仓库不该因此变红
        print("[stale-refs] SKIP: 没有改名账本 docs/engineering/RENAMES.json")
        return 0
    try:
        with open(ledger_path, encoding="utf-8") as f:
            ledger = json.load(f)
    except (OSError, ValueError) as e:
        print("[stale-refs] FAIL: 账本解析失败: %s" % e, file=sys.stderr)
        return 2

    renamed = ledger.get("renamed") or {}
    exempt = set(x for x in (ledger.get("exempt") or []) if ":" in x)

    # 只保留「旧路径已经不在了」的条目。还在的（上游工作副本等）跳过。
    # 账本条目支持两种写法：
    #   "old": "new"                              —— 只要新名
    #   "old": {"to": "new", "why": "..."}        —— 新名 + 为什么（推荐）
    # 带 why 的价值不在于本脚本，而在于半年后有人想「为什么要改、能不能改回去」。
    stale = []
    still_exists = []
    for old, val in renamed.items():
        if isinstance(val, dict):
            new = val.get("to")
            why = val.get("why", "")
        else:
            new = val
            why = ""
        if os.path.exists(os.path.join(root, old.rstrip("/"))):
            still_exists.append(old)
            continue
        stale.append((old, new, why))
    if not stale:
        print("[stale-refs] OK (账本 %d 条，旧路径都还在，无需扫描)" % len(renamed))
        return 0

    files = tracked_files(root)
    if files is None:
        return 2

    hits = []
    scanned = 0
    for rel in files:
        if rel.startswith(SKIP_DIRS) or rel in SKIP_FILES:
            continue
        full = os.path.join(root, rel)
        if not os.path.isfile(full) or not looks_textual(full):
            continue
        scanned += 1
        try:
            with open(full, encoding="utf-8", errors="replace") as f:
                lines = f.readlines()
        except OSError:
            continue
        for lineno, line in enumerate(lines, 1):
            for old, new, why in stale:
                if old not in line:
                    continue
                if ("%s:%s" % (rel, old)) in exempt:
                    continue
                hits.append((rel, lineno, old, new, why, line.strip()[:120]))

    if not hits:
        print(
            "[stale-refs] OK (%d 个跟踪文件，%d 条已失效旧名，无过期引用)" % (scanned, len(stale))
        )
        return 0

    print("[stale-refs] FAIL: %d 处引用仍指向已改名/已删除的路径" % len(hits))
    for rel, lineno, old, new, why, text in hits[:40]:
        print("  %s:%d" % (rel, lineno))
        print("     旧: %s" % old)
        print("     现: %s" % (new if new else "(已删除)"))
        if why:
            print("     因: %s" % why)
        print("     %s" % text)
    if len(hits) > 40:
        print("  ... 另有 %d 处未列出" % (len(hits) - 40))
    print("")
    print('  怎么修：改成现名。若确实是有意保留的历史说明，把 "<文件>:<旧名>"')
    print("         加进 RENAMES.json 的 exempt，并在提交信息里说明理由。")
    return 1


if __name__ == "__main__":
    sys.exit(main())
