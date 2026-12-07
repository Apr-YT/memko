#!/usr/bin/env python3
"""check_ko_src_sync.py — 抓"有人把 KO 源码改到了已废弃的 build/rwProcMem33/"

【为什么不再做 ko/ 与 build/ 副本的两边对账】（2026-12-07 迁移后改的口径）
2026-12-07 起 `ko/rw-driver/` 与 `ko/brk-driver/` 是 KO 源码的唯一事实源：
`build_ko.sh` 直接读它们，构建在 `build/ko_work/` 里做，产物落 `build/ko_built/`。
`build/rwProcMem33/` 是上游 rwProcMem33-afei 的克隆，已冻结废弃、不参与编译、
不可再编辑。

迁移前本脚本做的是 `ko/` 与 `build/` 副本的全量双向对账：`only_snap`（只在
`ko/` 里）、`only_work`、`differ` 三类都计入失败。这个方向在迁移后是错的：
`ko/` 是事实源，正常演进时本来就会领先、会新增文件、会改内容 —— 这些都不该
报红。旧实现自己都打印"只在 ko/ 里——ko/ 是事实源，这是正常方向"，代码却照样
判红；等于下次谁在 `ko/` 里加一个源文件护栏就红，把正常开发判死。

所以本脚本现在只回答一个问题：**有没有人改动了已废弃的 `build/rwProcMem33/`**。
  - 冻结基线：`scripts/ko_retired_baseline.json` 记录迁移时刻废弃目录里每个源码
    文件的哈希（入库，换台机器也能比）。
  - 运行时只比"废弃目录现状 vs 基线"：新增 / 改动 / 删除 → 报红，指引把改动挪回
    `ko/rw-driver` 或 `ko/brk-driver`；不要用 `sync_ko_src.py`（已废弃）。
  - `ko/` 侧的任何变化（新增、内容领先、与废弃目录不同）一律不报红，最多一条
    informational 提示。
  - 废弃目录不存在（新克隆机器没有上游克隆）按通过处理；`ko/` 目录缺失则报红。

用法: python check_ko_src_sync.py <gg-root>
退出码: 0=通过（或废弃目录不存在）, 1=废弃目录被改动 / ko/ 缺失, 2=参数错误或基线缺失
"""

import hashlib
import json
import os
import sys

# 只比源码：编译产物、第三方工具包、图片不在基线范围内。
SRC_EXT = (".c", ".h", ".S")
SRC_NAMES = ("Makefile",)
# 构建生成物：*.mod.c 是 modpost 产物（含有构建机路径、模块名与 __this_module
# 布局），每次编译都会重写；把它放进基线既没意义又会让护栏常态报漂移。
GENERATED_SUFFIXES = (".mod.c", ".mod.o")

WORK_REL = os.path.join("build", "rwProcMem33")
SKIP_DIRS = ("prebuilt", "assets")

# 基线文件：入库的废弃目录冻结快照。不放在被 doc 数字统计的源码目录里。
BASELINE_REL = os.path.join("scripts", "ko_retired_baseline.json")

# 事实源目录（ko/<name>）与废弃目录子路径（build/rwProcMem33/<sub>）的对应关系。
# 两边不再同构（2026-12-04 重排过），必须显式配对，不能靠"相对路径相同"遍历。
PAIRS = (
    ("rw-driver", "rwProcMem33Module/rw_driver"),
    ("brk-driver", "hwBreakpointProcModule/brk_driver"),
)


def want(name):
    if name.endswith(GENERATED_SUFFIXES):
        return False
    return name.endswith(SRC_EXT) or name in SRC_NAMES


def collect(root):
    """返回 {相对路径: sha256}，只含源码类文件；目录不存在返回空 dict。"""
    out = {}
    if not os.path.isdir(root):
        return out
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS and d != ".git"]
        for fn in filenames:
            if not want(fn):
                continue
            full = os.path.join(dirpath, fn)
            rel = os.path.relpath(full, root).replace("\\", "/")
            h = hashlib.sha256()
            with open(full, "rb") as f:
                for chunk in iter(lambda: f.read(65536), b""):
                    h.update(chunk)
            out[rel] = h.hexdigest()
    return out


def _read_text(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode("utf-8", "ignore")
    except OSError:
        return ""


def check_retired_ggtouch(root):
    """GG-TOUCH 已下线：用户态与内核快照都不该再出现它的命令宏。

    2026-12-03 命令号重排时，TAP/SWIPE 的 15/16 号位永久释放（15 与 UNHIDE
    撞号，发 15 会恢复模块可见性）。如果哪天这两处又冒出来，说明有人把死
    代码复活了，必须先核对内核侧是否有实现，否则会重现误触发 UNHIDE。
    """
    hdr = _read_text(os.path.join(root, "agentd", "driver.h"))
    if "MC_GGTOUCH" in hdr or "RWPROC_CMD_GGTOUCH" in hdr:
        print("[ggtouch] FAIL: agentd/driver.h 又出现 GGTOUCH 命令宏（号位已释放）")
        return 1
    return 0


def load_baseline(root):
    """读冻结基线；缺失或解析失败返回 None（调用方按前置缺失报红）。"""
    path = os.path.join(root, BASELINE_REL)
    if not os.path.isfile(path):
        print("[ko-sync] FAIL: 缺少冻结基线 %s" % BASELINE_REL)
        print("         无法判定废弃目录是否被改动；请检查仓库完整检出。")
        return None
    try:
        with open(path, encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError) as exc:
        print("[ko-sync] FAIL: 基线解析失败 %s (%s)" % (BASELINE_REL, exc))
        return None


def main():
    if len(sys.argv) < 2:
        print("[ko-sync] usage: check_ko_src_sync.py <gg-root>", file=sys.stderr)
        return 2
    root = sys.argv[1]
    work_base = os.path.join(root, WORK_REL)

    for name, _ in PAIRS:
        if not os.path.isdir(os.path.join(root, "ko", name)):
            print("[ko-sync] FAIL: 事实源目录不存在: ko/%s" % name)
            print("         ko/ 是 KO 源码的唯一事实源，不能缺。")
            return 1
    if check_retired_ggtouch(root):
        return 1

    if not os.path.isdir(work_base):
        # 新克隆的机器上不会有上游克隆：事实源在 ko/，按通过处理。
        print("[ko-sync] OK (no retired clone at %s; ko/ is the only source)" % WORK_REL)
        return 0

    baseline = load_baseline(root)
    if baseline is None:
        return 2
    base_pairs = baseline.get("pairs") or {}

    failures = 0
    for name, sub in PAIRS:
        base = (base_pairs.get(name) or {}).get("files")
        if base is None:
            print("[ko-sync] FAIL: 基线里缺少 %s 的记录" % name)
            return 2
        retired_dir = os.path.join(work_base, sub.replace("/", os.sep))
        cur = collect(retired_dir)

        # 只比废弃目录现状 vs 基线：新增 / 删除 / 改动 才算问题。
        added = sorted(set(cur) - set(base))
        removed = sorted(set(base) - set(cur))
        changed = sorted(p for p in (set(cur) & set(base)) if cur[p] != base[p])

        # ko/ 侧是事实源：它与废弃目录的任何差异都不参与判定，仅打一条提示。
        snap = collect(os.path.join(root, "ko", name))
        print(
            "[ko-sync] INFO: ko/%s 是事实源（%d 个源文件）；它与废弃目录的差异不判定。"
            % (name, len(snap))
        )

        if not (added or removed or changed):
            continue

        failures += 1
        print(
            "[ko-sync] FAIL: 已废弃的 build 副本被改动（%s，%d 个文件）"
            % (name, len(added) + len(removed) + len(changed))
        )
        if added:
            print("  废弃目录里新增了文件（不会被编进 KO）：")
            for p in added[:10]:
                print("    + %s" % p)
        if removed:
            print("  基线里的文件在废弃目录中被删除：")
            for p in removed[:10]:
                print("    - %s" % p)
        if changed:
            print("  废弃目录里的文件内容被改动：")
            for p in changed[:10]:
                print("    ~ %s" % p)

    if not failures:
        print("[ko-sync] OK: 废弃目录与冻结基线一致（零改动）")
        return 0

    print("\n  改动落错地方了：build/rwProcMem33/ 已冻结废弃、不参与编译。")
    print("  请把改动挪回 ko/rw-driver 或 ko/brk-driver（ko/ 是唯一事实源），再跑构建。")
    print("  不要用 sync_ko_src.py —— 它已废弃，方向会覆盖主线，且已拒绝执行。")
    return 1


if __name__ == "__main__":
    sys.exit(main())
