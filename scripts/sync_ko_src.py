#!/usr/bin/env python3
"""sync_ko_src.py — 已废弃（2026-12-07）

KO 源码自 2026-12-07 起以 `ko/` 为唯一事实源：`build_ko.sh` 直接读
`ko/rw-driver` 与 `ko/brk-driver`，构建在 `build/ko_work/` 里做。
`build/rwProcMem33/` 的工作副本不再使用。

本脚本原来的方向是 work → snap，会把 build 副本反向覆盖到 `ko/`。在「ko 是主线」
之后，这个方向等于覆盖主线，所以保留文件只为拦住旧习惯，不再执行同步。

退出码：1（拒绝执行）
"""

import sys


def main(argv):
    print("[ko-sync] 已废弃：ko/ 是唯一事实源，build_ko.sh 直接读它。")
    print("[ko-sync] 本脚本的 work → snap 方向会覆盖主线，不再执行。")
    print("[ko-sync] 改驱动请直接改 ko/rw-driver 或 ko/brk-driver，然后跑 scripts\\build_ko.bat。")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
