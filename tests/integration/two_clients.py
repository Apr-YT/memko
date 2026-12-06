#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""two_clients.py - 两条客户端连接各看各的结果集（真机）

背景（2026-12-07）：结果集原来挂在 agentd 的引擎单例上，UI 一 attach 就把 AI 的模糊
基线 session_drop 掉，AI 侧 refine 报 search first?。现在结果集按连接记账，attach 同一
目标是幂等的。本用例起两个 MCP 服务器进程（= 两条到 agentd 的连接）验证：

  1. A 模糊初始化后 B attach 同一目标，A 仍能 refine，候选数不变
  2. B 的结果集独立：B 没搜过就是 0；B 精确搜索后 A 的候选数不受影响
  3. A 换目标时两边的结果集一起清空（旧进程的地址不能留给任何连接）
  4. B 断开后 A 仍能正常工作

前置：adb forward tcp:34127 tcp:34127；agentd 已在设备上运行；靶子由本脚本编译推送。
用法: python tests\\integration\\two_clients.py      退出码 0=全过，1=有失败
"""

import json
import os
import sys
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
sys.path.insert(0, os.path.join(ROOT, "tests", "bench"))
import bench_mcp as b  # noqa: E402  复用靶子编译/启动与 stdio 客户端

OTHER_PROC = "system_server"  # 换目标用：常驻、64 位、只做 attach 与计数


def call(c, name, args=None):
    return c.call("tools/call", {"name": name, "arguments": args or {}}, timeout=180)


def obj_of(c, name, args=None):
    """调工具并把返回文本按 JSON 解析；解析不了返回空字典。"""
    r = call(c, name, args)
    if b.is_error(r):
        print("   (error text) %s" % b.result_text(r)[:200].replace("\n", " "))
        return {}
    try:
        return json.loads(b.result_text(r))
    except ValueError:
        return {}


def count_of(c):
    """结果条数。模糊态下 count 恒为 0（未物化），真正的候选数在 fuzzy_candidates。"""
    o = obj_of(c, "memko_result_count")
    if o.get("fuzzy_active"):
        return int(o.get("fuzzy_candidates", -1))
    return int(o.get("count", -1))


def main():
    fails = []

    def check(cond, msg):
        print(("ok  : " if cond else "FAIL: ") + msg)
        if not cond:
            fails.append(msg)

    rc, _ = b.adb(["forward", "tcp:34127", "tcp:34127"])
    if rc != 0:
        print("FAIL: adb forward")
        return 1
    err = b.build_target()
    if err:
        print("FAIL: build target: %s" % err)
        return 1
    err = b.push_target()
    if err:
        print("FAIL: push target: %s" % err)
        return 1
    pid = b.start_target(10)
    if pid <= 0:
        print("FAIL: target did not start")
        return 1
    rc, out = b.adb(["shell", "su", "-c", "pidof %s" % OTHER_PROC])
    other = int(out.split()[0]) if rc == 0 and out.strip() else 0
    b.write_cfg()

    a = b.Client()
    bb = b.Client()
    try:
        r = call(a, "memko_attach", {"pid": pid})
        check(not b.is_error(r), "1) A attach target (pid=%d)" % pid)
        o = obj_of(a, "memko_search_unknown_init", {"type": "dword"})
        n_init = count_of(a)
        check(o.get("elements", 0) > 0 and n_init > 0, "1) A unknown_init -> %d candidates" % n_init)

        r = call(bb, "memko_attach", {"pid": pid})
        check(not b.is_error(r), "1) B attach same target")
        o = obj_of(a, "memko_search_refine", {"op": "unchanged"})
        check(
            o.get("remaining", -1) == n_init,
            "1) A refine after B attach: remaining=%s (expect %d)"
            % (o.get("remaining"), n_init),
        )

        check(count_of(bb) == 0, "2) B has no results of its own")
        r = call(bb, "memko_search", {"value": b.SEARCH_VALUE, "type": b.SEARCH_TYPE})
        n_b = b.parse_count(b.result_text(r))
        check(n_b == 2559, "2) B exact search -> %d hits (expect 2559 for 10 MB)" % n_b)
        check(count_of(a) == n_init, "2) A candidates untouched by B search (%d)" % n_init)

        if other > 0:
            r = call(a, "memko_attach", {"pid": other})
            check(not b.is_error(r), "3) A attach another process (pid=%d)" % other)
            check(count_of(a) == 0, "3) A results cleared on target switch")
            check(count_of(bb) == 0, "3) B results cleared on target switch")
        else:
            check(False, "3) cannot find %s for target-switch case" % OTHER_PROC)

        bb.close()
        time.sleep(0.5)
        r = call(a, "memko_list_processes", {})
        check(not b.is_error(r), "4) A still works after B disconnected")
    finally:
        bb.close()
        a.close()
        b.stop_target(pid)

    if fails:
        print("\n[FAIL] %d check(s) failed" % len(fails))
        return 1
    print("\n[PASS] per-connection result sets: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
