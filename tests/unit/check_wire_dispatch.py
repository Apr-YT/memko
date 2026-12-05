#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""check_wire_dispatch.py — wire 命令码的三方核对：wire 定义 / PC 发出 / agentd 分派

背景（2026-12-05）：AGENTS.md 写着「新增工具三处同步：schema.cpp、session.cpp 的
kTools[]、agentd handler，check_dispatch_consistency.py 抓漏」，但那个脚本只解析
schema.cpp 与 session.cpp，agentd handler 一行都没读。第三处从来没有护栏——
新增工具时 agentd 漏写 case，编译绿、护栏绿，只有真机调用时报 unknown command。
本护栏补的就是这一处。

三方：
  1) shared/wire_protocol.h  enum GGCMD_*    —— 协议面「有哪些命令」
  2) server/                 GGCMD_* 字面量  —— PC 侧「实际发得出哪条」
  3) agentd/                 case GGCMD_*:   —— 设备侧「实际认得哪条」

规则：
  ERR  ① PC 发得出、agentd 没有 case —— 上线即 unknown command
  ERR  ② wire 定义了、agentd 没有 case —— 客户端合法发、设备不认
  WARN ③ agentd 有 case、PC 从不发、且不在 KNOWN_UNSENT —— 可能是新增却没接线
  ERR  ④ KNOWN_UNSENT 里的条目在 agentd 已无 case —— 白名单本身在骗人
  NOTE ⑤ 白名单条目逐条打印理由

白名单里的每条都必须写理由。它是「两边确实对不上」的登记册，不是许愿池。

用法: python check_wire_dispatch.py <gg-root>
退出码: 0=通过（可能有 WARN）, 1=有 ERR, 2=前置缺失
"""

import os
import re
import sys

PREFIX = "GGCMD_"

# 计数下限：低于这个数说明扫描失效（正则改了、目录挪了），必须炸而不是放行。
MIN_CASES = 50
MIN_SENT = 40
MIN_DEFS = 50

# agentd 有 case、PC 侧从不发。逐条写理由，新增必须同样写。
KNOWN_UNSENT = {
    "GGCMD_PING": "连通性探测。协议允许未认证连接发它，但当前 PC 侧从不主动发",
    "GGCMD_HEX_DUMP": (
        "别名 case。工具 memko_hex_dump 走 READ_BYTES，agentd 按 h->cmd 回填不同的命令值"
    ),
    "GGCMD_LOAD_GG": "GG 核心注入链已删，case 保留只为返回错误（PROJECT_MAP §5 的 5 条占位之一）",
    "GGCMD_CORE_VERSIONS": "同上：已删链路的占位",
    "GGCMD_SUBSCRIBE_EVENTS": "同上：已删链路的占位",
    "GGCMD_UNSUBSCRIBE_EVENTS": "同上：已删链路的占位",
    "GGCMD_RELAY_EVENT": "同上：已删链路的占位",
}

CASE_RE = re.compile(r"case\s+(" + PREFIX + r"[A-Z_0-9]+)\s*:")
NAME_RE = re.compile(PREFIX + r"[A-Z_0-9]+")


def strip_comments(text):
    """去掉 // 与 /* */ 注释，避免注释里提到的命令名被当成真实用法。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == '"':  # 跳过字符串，里面可能有 //
            out.append(c)
            i += 1
            while i < n:
                if text[i] == "\\":
                    out.append(text[i : i + 2])
                    i += 2
                    continue
                out.append(text[i])
                if text[i] == '"':
                    i += 1
                    break
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            i = (j + 2) if j >= 0 else n
            continue
        out.append(c)
        i += 1
    return "".join(out)


def read(p):
    return strip_comments(open(p, encoding="utf-8", errors="replace").read())


def walk_src(root, rel):
    d = os.path.join(root, rel)
    if not os.path.isdir(d):
        return []
    out = []
    for dirpath, dirnames, filenames in os.walk(d):
        dirnames[:] = [x for x in dirnames if x not in (".git", "build", "__pycache__")]
        for fn in filenames:
            if fn.endswith((".c", ".cpp", ".h", ".hpp")):
                out.append(os.path.join(dirpath, fn))
    return out


def main():
    root = (
        sys.argv[1]
        if len(sys.argv) > 1
        else os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    )
    root = re.sub(r"^/([a-zA-Z])/", lambda m: m.group(1).upper() + ":/", root)
    root = os.path.normpath(root)

    wire = os.path.join(root, "shared", "wire_protocol.h")
    agentd_dir = os.path.join(root, "agentd")
    server_dir = os.path.join(root, "server")
    if not os.path.isfile(wire) or not os.path.isdir(agentd_dir) or not os.path.isdir(server_dir):
        print("[wire-dispatch] SKIP: 缺 shared/ agentd/ server/ 之一")
        return 2

    # 三方集合
    defs = set(NAME_RE.findall(read(wire))) - {PREFIX + "MAX"}
    cases = set()
    for p in walk_src(root, "agentd"):
        cases |= set(CASE_RE.findall(read(p)))
    sent = set()
    for p in walk_src(root, "server"):
        sent |= set(NAME_RE.findall(read(p)))

    print(f"[wire-dispatch] gg root = {root}")
    print(f"[wire-dispatch] wire 定义 {len(defs)} / PC 发出 {len(sent)} / agentd 分派 {len(cases)}")

    fails, warns = [], []

    # 下限：扫描失效必须炸，不能返回 0
    if len(cases) < MIN_CASES:
        fails.append(f"agentd case 只解析到 {len(cases)} 条，应有 ≥{MIN_CASES}（扫描失效？）")
    if len(sent) < MIN_SENT:
        fails.append(f"server 发出的命令只解析到 {len(sent)} 条，应有 ≥{MIN_SENT}（扫描失效？）")
    if len(defs) < MIN_DEFS:
        fails.append(f"wire 定义的命令只解析到 {len(defs)} 条，应有 ≥{MIN_DEFS}（扫描失效？）")

    # ① PC 发得出、agentd 不认
    for c in sorted(sent - cases):
        fails.append(f"① PC 侧发出、agentd 没有 case：{c}（上线即 unknown command）")

    # ② wire 定义了、agentd 不认
    for c in sorted(defs - cases):
        fails.append(f"② wire 定义、agentd 没有 case：{c}（客户端合法发、设备不认）")

    # ③ agentd 有、PC 不发、又不在白名单
    for c in sorted(cases - sent - set(KNOWN_UNSENT)):
        warns.append(f"③ agentd 有 case、PC 侧从不发，且未登记白名单：{c}")

    # ④ 白名单过期：登记册在骗人，按 ERR 处理
    for c in sorted(set(KNOWN_UNSENT) - cases):
        fails.append(f"④ KNOWN_UNSENT 里的 {c} 在 agentd 已无 case —— 白名单该删了")

    # ⑤ 白名单理由
    for c in sorted(KNOWN_UNSENT):
        if c in cases:
            print(f"  [NOTE] {c}: {KNOWN_UNSENT[c]}")

    if warns:
        print()
        for w in warns:
            print(f"[WARN] {w}")
    if fails:
        print()
        for f in fails:
            print(f"[FAIL] {f}")
        print("\n 新增 wire 命令要三处同时改；确认是历史遗留才进 KNOWN_UNSENT 并写理由。")
        return 1

    print(
        f"[wire-dispatch] OK：三处一致（PC 发 {len(sent)} 条全部有 case，"
        f"{len(KNOWN_UNSENT)} 条白名单有理由）"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
