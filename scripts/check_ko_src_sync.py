#!/usr/bin/env python3
"""check_ko_src_sync.py — KO 模块源码快照与工作副本的一致性护栏

背景（2026-10-23）：整套系统的地基是两个内核模块（rw-driver 内存通道 /
brk-driver 断点），但它们的源码长期只存在于 build/rwProcMem33/ —— 那是上游
rwProcMem33-afei 的 git 克隆，被 .gitignore 整体排除。结果是：仓库里的
.gitignore 只跟踪了一个产物 .ko，源码（含四条真机修复）在任何一台新机器上
都无法重建。

为什么不做成 submodule：那个克隆有 4 个未推送提交 + 若干未提交修改，
submodule 只记 commit 指针，克隆方拉不到这些内容，等于没入库。

现在的做法：源码以**快照**形式提交在 ko/rw-driver/ 与 ko/brk-driver/，工作副本仍留在
build/rwProcMem33/（保留上游 history 与 remote）。本脚本负责发现两边漂移 ——
改了工作副本却忘了同步快照，是这套方案的唯一失效模式。

用法: python check_ko_src_sync.py <gg-root>
退出码: 0=一致（或工作副本不存在，按通过处理）, 1=漂移, 2=参数错误

同步方法（在工作副本改动**已经验证过**之后执行）:
    python scripts/sync_ko_src.py <gg-root>
"""

import hashlib
import os
import sys

# 只比源码：编译产物、第三方工具包、图片不在快照范围内。
SRC_EXT = (".c", ".h", ".S")
SRC_NAMES = ("Makefile",)
# 构建生成物：*.mod.c 是 modpost 产物（含有构建机路径、模块名与 __this_module
# 布局），每次编译都会重写；把它放进快照既没意义又会让护栏常态报漂移。
# 2026-11-27 起从快照删除，并在比较时排除。
GENERATED_SUFFIXES = (".mod.c", ".mod.o")

WORK_REL = os.path.join("build", "rwProcMem33")
SKIP_DIRS = ("prebuilt", "assets")

# 快照目录与工作副本目录的对应关系。快照在 2026-12-04 按产物名重排成
# ko/rw-driver 与 ko/brk-driver（原来嵌在 ko/rwProcMem33/rwProcMem33Module/
# rw_driver 这种四层里），工作副本仍是上游克隆的原样，所以两边不再同构，
# 必须显式配对 —— 不能再靠"相对路径相同"遍历。
PAIRS = (
    ("rw-driver", os.path.join("rwProcMem33Module", "rw_driver")),
    ("brk-driver", os.path.join("hwBreakpointProcModule", "brk_driver")),
)


def want(name):
    if name.endswith(GENERATED_SUFFIXES):
        return False
    return name.endswith(SRC_EXT) or name in SRC_NAMES


def collect(root):
    """返回 {相对路径: sha256}，只含源码类文件。"""
    out = {}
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


def main():
    if len(sys.argv) < 2:
        print("[ko-sync] usage: check_ko_src_sync.py <gg-root>", file=sys.stderr)
        return 2
    root = sys.argv[1]
    work_base = os.path.join(root, WORK_REL)

    for name, _ in PAIRS:
        if not os.path.isdir(os.path.join(root, "ko", name)):
            print("[ko-sync] FAIL: 快照目录不存在: ko/%s" % name)
            print("         ko/ 是 KO 源码的唯一入库副本，不能缺。")
            return 1
    if check_retired_ggtouch(root):
        return 1

    if not os.path.isdir(work_base):
        # 新克隆的机器上不会有工作副本：快照本身就是真相，按通过处理。
        print("[ko-sync] OK (no working copy at %s; snapshot is the only source)" % WORK_REL)
        return 0

    total = 0
    failures = 0
    for name, sub in PAIRS:
        a = collect(os.path.join(root, "ko", name))
        b = collect(os.path.join(work_base, sub))
        total += len(a)

        only_snap = sorted(set(a) - set(b))
        only_work = sorted(set(b) - set(a))
        differ = sorted(p for p in (set(a) & set(b)) if a[p] != b[p])
        if not (only_snap or only_work or differ):
            continue

        failures += 1
        print(
            "[ko-sync] FAIL: %s 与工作副本不一致（%d 个文件）"
            % (name, len(only_snap) + len(only_work) + len(differ))
        )
        if only_work:
            print("  只在工作副本（build/）里 —— 改了但没同步到 ko/：")
            for p in only_work[:10]:
                print("    + %s" % p)
        if only_snap:
            print("  只在快照（ko/）里 —— 工作副本被删或被回退：")
            for p in only_snap[:10]:
                print("    - %s" % p)
        if differ:
            print("  内容不同：")
            for p in differ[:10]:
                print("    ~ %s" % p)

    if not failures:
        print("[ko-sync] OK (%d source files identical)" % total)
        return 0

    print("\n  如果你确认 build/ 里的是要保留的版本，执行：")
    print("    python scripts/sync_ko_src.py %s" % root)
    print("  如果是 build/ 被弄脏了，反向同步（用快照覆盖工作副本）请手动 cp，")
    print("  并注意那会覆盖掉内核侧的本地修改 —— 先 git -C build/rwProcMem33 status 看清楚。")
    return 1


if __name__ == "__main__":
    sys.exit(main())
