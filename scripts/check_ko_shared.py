#!/usr/bin/env python3
"""check_ko_shared.py — 两个内核模块之间「本该同源」的共享文件一致性护栏

背景：rw-driver（内存通道）与 brk-driver（断点）各自带了一份同名头文件。
其中 cfi_bypass.h 与 rw_symbol_lookup.h 是**同一份逻辑的两份拷贝**（CFI 绕过
与符号解析对两个模块的用法完全一样），历史上已经分叉过：

  - 2026-12-04 CFI 绕过按 6.12 实际实现重排（report_cfi_failure 路径）时只改了
    brk-driver 那份，内存模块那份停留在旧目标名清单 —— 同一份逻辑两个版本，
    谁先加载谁决定内核被 patch 成什么样。
  - 同一批改动里，两份的 printk/printk_debug 级别也不一致。

这两个模块是独立构建的（各自 Makefile + build_ko.sh 分开编译），没有共享
include 目录，重构成单一源文件要同时动两条构建链。折中做法：保留两份拷贝，
但加一道护栏让它们必须一致 —— 分叉就在 check_ko_src_sync 之前被抓到。

其余同名文件（anon_channel.h / api_proxy.h / hide_procfs_dir.h / ver_control.h）
两个模块需求本就不同（开关不同、导出的 API 集不同），不在本脚本管辖内。

用法: python scripts/check_ko_shared.py <gg-root>
退出码: 0=一致, 1=分叉, 2=参数错误
"""

import hashlib
import os
import sys

# 必须逐字一致的文件：(相对路径 A, 相对路径 B)
MUST_MATCH = (
    (os.path.join("brk-driver", "cfi_bypass.h"), os.path.join("rw-driver", "cfi_bypass.h")),
    (
        os.path.join("brk-driver", "rw_symbol_lookup.h"),
        os.path.join("rw-driver", "rw_symbol_lookup.h"),
    ),
    (
        os.path.join("brk-driver", "hide_debugfs_kprobes.h"),
        os.path.join("rw-driver", "hide_debugfs_kprobes.h"),
    ),
)

BASE_REL = "ko"


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def main(argv):
    if len(argv) != 2:
        sys.stderr.write("usage: check_ko_shared.py <gg-root>\n")
        return 2
    root = argv[1]
    base = os.path.join(root, BASE_REL)
    if not os.path.isdir(base):
        sys.stderr.write("[ko-shared] 跳过：%s 不存在\n" % base)
        return 0

    bad = 0
    for rel_a, rel_b in MUST_MATCH:
        pa = os.path.join(base, rel_a)
        pb = os.path.join(base, rel_b)
        if not os.path.isfile(pa) or not os.path.isfile(pb):
            sys.stderr.write("[ko-shared] 缺失：%s / %s\n" % (rel_a, rel_b))
            bad += 1
            continue
        ha, hb = sha256(pa), sha256(pb)
        if ha != hb:
            sys.stderr.write("[ko-shared] 分叉：%s  !=  %s\n" % (rel_a, rel_b))
            bad += 1
            continue
        sys.stderr.write("[ko-shared] OK  %s\n" % os.path.basename(rel_a))

    if bad:
        sys.stderr.write(
            "[ko-shared] %d 处分叉。这两个模块独立构建，共享逻辑要在 "
            "ko/rw-driver 与 ko/brk-driver 两份同名头文件里各自手动同步，改完跑构建。\n" % bad
        )
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
