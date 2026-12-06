#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""tool_survey.py - 全部工具的端到端延迟普查（真机）

为什么要它：BENCH.md 只盯住搜索一条线，冻结 / 指针 / dump / 注解 / 反汇编这些工具
从没量过。本脚本用 bench 靶子（自带已知值）把每个工具按"最小安全参数"调一遍，
输出中位延迟，一眼看出哪些工具慢得离谱。

范围与安全：有副作用的工具（write / freeze / pause / watch）只对靶子做，做完还原；
会碰真实屏幕的（ghost_tap / ghost_swipe）与 module_unhide 不在普查范围内。
报错的调用记为 ERR 并列出，不算通过。

用法:
    python tests\\bench\\tool_survey.py                # 打印表格
    python tests\\bench\\tool_survey.py --out build\\tool_survey.md
"""

import argparse
import json
import os
import re
import statistics
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench_mcp as b  # noqa: E402


def call(c, name, args):
    return c.call("tools/call", {"name": name, "arguments": args}, timeout=300)


def first_addr(text):
    m = re.search(r"0x[0-9a-fA-F]{6,}", text)
    return m.group(0) if m else ""


def build_cases(hit, page):
    """(工具, 参数, 迭代次数, 还原动作或 None)。迭代数小的都是预期较慢或有副作用的。"""
    dword = {"type": "dword"}
    return [
        ("memko_list_processes", {}, 20, None),
        ("memko_device_info", {}, 20, None),
        ("memko_kernel_status", {}, 20, None),
        ("memko_status", {}, 20, None),
        ("memko_self_test", {}, 5, None),
        ("memko_target_info", {}, 20, None),
        ("memko_module_list", {}, 20, None),
        ("memko_module_base", {"name": "libc.so"}, 20, None),
        ("memko_read", {"addr": hit, "type": "dword"}, 20, None),
        ("memko_read_bytes", {"addr": hit, "len": 4096}, 20, None),
        ("memko_read_bytes", {"addr": hit, "len": 65536}, 10, None),
        ("memko_hex_dump", {"addr": hit, "len": 64}, 20, None),
        ("memko_view_memory", {"addr": hit, "range": 64, "element_type": "int32"}, 20, None),
        ("memko_disassemble", {"addr": hit, "length": 64}, 20, None),
        ("memko_result_count", {}, 20, None),
        ("memko_result_count", {"summary": True}, 5, None),
        ("memko_get_results", {"offset": 0, "limit": 100}, 20, None),
        ("memko_get_results", {"offset": 0, "limit": 1000}, 10, None),
        ("memko_results_refresh", {}, 10, None),
        ("memko_search", {"value": b.SEARCH_VALUE, "type": "dword"}, 20, None),
        ("memko_search_range", {"min": "0x1", "max": "0x20000000", "type": "dword"}, 5, None),
        ("memko_search_range", {"min": "0x1", "max": "0x20000000", "type": "float"}, 5, None),
        ("memko_search_unknown_init", dict(dword), 5, None),
        ("memko_search_refine", {"op": "unchanged"}, 5, None),
        # undo 栈最多存 3 步：每撤销一步就再压一轮 unchanged，下一轮才有步可撤
        (
            "memko_search_refine",
            {"op": "undo"},
            5,
            ("memko_search_refine", {"op": "unchanged"}),
        ),
        ("memko_search_undo", {}, 5, ("memko_search_refine", {"op": "unchanged"})),
        ("memko_search", {"value": b.SEARCH_VALUE, "type": "dword"}, 1, None),
        ("memko_filter_results", {"min": "0x12345678", "max": "0x12345678"}, 10, None),
        ("memko_results_save", {"name": "survey"}, 10, None),
        ("memko_results_load", {"name": "survey"}, 10, None),
        ("memko_region_dump", {"name": "survey", "addr": page, "len": 4096}, 10, None),
        ("memko_region_dump", {"name": "survey64k", "addr": page, "len": 65536}, 5, None),
        ("memko_dump_list", {}, 20, None),
        ("memko_region_diff", {"name": "survey"}, 10, None),
        ("memko_region_restore", {"name": "survey"}, 5, None),
        ("memko_write", {"addr": hit, "value": b.SEARCH_VALUE, "type": "dword"}, 20, None),
        (
            "memko_freeze",
            {"addr": hit, "value": b.SEARCH_VALUE, "type": "dword"},
            10,
            ("memko_unfreeze", {"addr": hit}),
        ),
        ("memko_unfreeze", {"addr": hit}, 20, None),
        ("memko_pointer_scan", {"addr": hit, "type": "qword"}, 3, None),
        ("memko_pointer_chain", {"addr": hit, "max_depth": 3}, 3, None),
        ("memko_pointer_path", {"addr": hit, "depth": 2}, 3, None),
        ("memko_aob_resolve", {"pattern": "78 56 34 12"}, 10, None),
        ("memko_calc_offset", {"addr": hit}, 20, None),
        ("memko_resolve_symbol", {"addr": hit}, 20, None),
        ("memko_annotate_add", {"tag": "survey", "address": hit, "type": "dword"}, 10, None),
        ("memko_annotate_list", {}, 20, None),
        ("memko_annotate_get", {"tag": "survey"}, 20, None),
        ("memko_annotate_context", {"tag": "survey"}, 20, None),
        ("memko_annotate_remove", {"tag": "survey"}, 20, None),
        ("memko_screen_diff", {"x": 0, "y": 0, "w": 64, "h": 64}, 5, None),
        ("memko_watch_set", {"addr": hit, "type": "dword", "len": 4}, 5, ("memko_watch_clear", {})),
        ("memko_watch_poll", {}, 20, None),
        ("memko_watch_clear", {}, 20, None),
        ("memko_pause", {}, 3, ("memko_resume", {})),
        ("memko_resume", {}, 10, None),
        ("memko_detach", {}, 20, ("memko_attach", {"pid": 0})),  # pid 在运行时回填
    ]


def main(argv=None):
    ap = argparse.ArgumentParser(description="tool latency survey on the bench target")
    ap.add_argument("--iters-scale", type=float, default=1.0, help="迭代次数倍率（<1 跑得更快）")
    ap.add_argument("--out", default="", help="把 Markdown 表格写到这个文件")
    args = ap.parse_args(argv)

    rc, _ = b.adb(["forward", "tcp:34127", "tcp:34127"])
    if rc != 0:
        print("[FAIL] adb forward")
        return 1
    err = b.build_target()
    if not err:
        err = b.push_target()
    if err:
        print("[FAIL] target: %s" % err)
        return 1
    pid = b.start_target(10)
    if pid <= 0:
        print("[FAIL] target did not start")
        return 1
    b.write_cfg()
    c = b.Client()
    rows = []
    errors = []
    try:
        call(c, "memko_attach", {"pid": pid})
        call(c, "memko_search", {"value": b.SEARCH_VALUE, "type": "dword"})
        hit = first_addr(b.result_text(call(c, "memko_get_results", {"offset": 0, "limit": 1})))
        page = "0x%x" % (int(hit, 16) & ~0xFFF) if hit else hit
        if not hit:
            print("[FAIL] no hit address from search")
            return 1
        for name, a, iters, undo in build_cases(hit, page):
            if name == "memko_detach":
                undo = ("memko_attach", {"pid": pid})
            a = dict(a)
            n = max(1, int(round(iters * args.iters_scale)))
            ts = []
            err_text = ""
            for _ in range(n):
                t0 = time.time()
                r = call(c, name, a)
                ts.append((time.time() - t0) * 1000.0)
                if b.is_error(r):
                    err_text = b.result_text(r)[:160].replace("\n", " ")
                    break
                if undo:
                    ru = call(c, undo[0], undo[1])
                    if b.is_error(ru):
                        err_text = "undo %s: %s" % (undo[0], b.result_text(ru)[:120])
                        break
            if err_text:
                errors.append((name, json.dumps(a, ensure_ascii=False), err_text))
                rows.append((name, a, -1.0, n))
            else:
                rows.append((name, a, statistics.median(ts), n))
    finally:
        c.close()
        b.stop_target(pid)

    rows.sort(key=lambda x: -x[2])
    print("%-28s %9s %5s  %s" % ("tool", "p50 ms", "n", "args"))
    for name, a, ms, n in rows:
        print("%-28s %9.2f %5d  %s" % (name, ms, n, json.dumps(a, ensure_ascii=False)))
    if errors:
        print("\n[ERR] %d call(s) returned an error:" % len(errors))
        for name, a, text in errors:
            print("  %s %s -> %s" % (name, a, text))
    if args.out:
        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8", newline="\n") as f:
            f.write("| tool | p50 ms | n | args |\n|---|---:|---:|---|\n")
            for name, a, ms, n in rows:
                val = "ERR" if ms < 0 else "%.2f" % ms
                f.write("| `%s` | %s | %d | `%s` |\n" % (name, val, n, json.dumps(a)))
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
