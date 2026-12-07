#!/usr/bin/env python3
"""check_ui_exports.py — 界面拆分导出契约的常驻静态核对

背景：ui/ 从单 main.cpp 拆成 11 个编译单元后，跨编译单元可见的导出函数由
``tests/tools/ui_split/expected_exported.json`` 固定（见
``docs/engineering/UI_SPLIT_SPEC.md`` §2）。拆分当时的函数体逐字节比对、
符号全集 diff 靠 ``tests/tools/ui_split/`` 下的工具，那些需要基线提交或基线
构建产物，只在复核拆分时手动跑，不进常驻护栏。

本护栏是纯静态核对，每次跑护栏都执行，不依赖 git 历史、不依赖构建产物、
不编译 C++，抓两类漂移：

  1. 预期导出在头文件里缺原型，或在 .cpp 里缺非静态定义（函数搬丢 / 改名）；
  2. .cpp 里出现预期清单之外的非静态自由函数（误导出；按契约其余函数应保持
     文件内 ``static``）。

用法: check_ui_exports.py <gg-root>
退出码: 0=契约一致, 1=发现漂移, 2=参数/环境错误
"""

import json
import os
import re
import sys

MODIFIERS = {
    "static",
    "inline",
    "constexpr",
    "extern",
    "virtual",
    "friend",
    "const",
    "explicit",
    "unsigned",
    "long",
    "short",
    "struct",
    "enum",
    "class",
    "consteval",
}

KEYWORDS = {
    "if",
    "for",
    "while",
    "switch",
    "catch",
    "else",
    "return",
    "struct",
    "class",
    "enum",
    "namespace",
    "union",
    "using",
    "typedef",
    "template",
    "do",
    "operator",
    "new",
    "delete",
    "sizeof",
}

NAME_BEFORE_PAREN = re.compile(r"([A-Za-z_~][A-Za-z0-9_:~]*)\s*\(")
EXPECTED_REL = os.path.join("tests", "tools", "ui_split", "expected_exported.json")


def mask_line(line: str) -> str:
    """去掉行内注释（``//`` 行尾与单行内闭合的 ``/* */``；字符串内的注释本仓 ui/ 不出现）。"""
    out = []
    i, n = 0, len(line)
    in_str = False
    while i < n:
        c = line[i]
        if in_str:
            out.append(c)
            if c == "\\":
                out.append(line[i + 1] if i + 1 < n else "")
                i += 2
                continue
            if c == '"':
                in_str = False
            i += 1
            continue
        if c == '"':
            in_str = True
            out.append(c)
            i += 1
            continue
        if c == "/" and i + 1 < n and line[i + 1] == "/":
            break
        if c == "/" and i + 1 < n and line[i + 1] == "*":
            end = line.find("*/", i + 2)
            i = n if end == -1 else end + 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


def header_prototypes(ui_dir: str) -> dict[str, str]:
    """收集 ui/*.h 里的函数原型名 -> 头文件相对路径。原型可跨多行，累积到分号。"""
    found: dict[str, str] = {}
    for name in sorted(os.listdir(ui_dir)):
        if not name.endswith(".h"):
            continue
        path = os.path.join(ui_dir, name)
        with open(path, encoding="utf-8") as f:
            lines = f.readlines()
        pending = ""
        pending_file = os.path.join("ui", name)
        for raw in lines:
            line = mask_line(raw).strip()
            if not line or line.startswith(("#", "//", "/*", "*")):
                continue
            pending = (pending + " " + line).strip() if pending else line
            if not pending.endswith(";"):
                continue
            m = NAME_BEFORE_PAREN.search(pending)
            if m:
                ident = m.group(1)
                base = ident.split("::")[-1].lstrip("~")
                if base not in KEYWORDS:
                    found.setdefault(base, pending_file)
            pending = ""
    return found


def cpp_definitions(ui_dir: str) -> list[dict]:
    """收集 ui/*.cpp 顶层自由函数定义。

    定义行在本仓一律顶格书写（无前导空白）；调用点都在函数体内缩进。
    静态判据：签名首行的前置修饰里出现 ``static``。
    """
    defs: list[dict] = []
    for name in sorted(os.listdir(ui_dir)):
        if not name.endswith(".cpp"):
            continue
        path = os.path.join(ui_dir, name)
        with open(path, encoding="utf-8") as f:
            lines = f.readlines()
        for lineno, raw in enumerate(lines, 1):
            stripped = mask_line(raw)
            if not stripped.strip() or stripped.lstrip().startswith(("//", "/*", "*")):
                continue
            if stripped.startswith("#"):
                continue
            # 定义必须顶格；缩进的是函数体内的调用或语句
            if raw[:1].isspace():
                continue
            line = stripped.strip()
            if line.endswith(";") and "{" not in line:
                continue
            m = NAME_BEFORE_PAREN.search(line)
            if not m:
                continue
            ident = m.group(1)
            base = ident.split("::")[-1].lstrip("~")
            if base in KEYWORDS or "::" in ident:
                continue
            tokens = line.split()
            static = tokens and tokens[0] == "static"
            # 去掉前置修饰后剩下返回类型；名字前一个 token 不是修饰才算定义
            ti = 0
            while ti < len(tokens) and tokens[ti].rstrip("*&") in MODIFIERS:
                ti += 1
            if ti >= len(tokens):
                continue
            defs.append(
                {
                    "name": base,
                    "static": static,
                    "file": os.path.join("ui", name),
                    "line": lineno,
                    "sig": line[:120],
                }
            )
    return defs


def main(argv: list[str]) -> int:
    if len(argv) < 1:
        print("[ui-exports] usage: check_ui_exports.py <gg-root>", file=sys.stderr)
        return 2
    root = os.path.abspath(argv[0])
    ui_dir = os.path.join(root, "ui")
    expected_path = os.path.join(root, EXPECTED_REL)

    if not os.path.isdir(ui_dir):
        print("[ui-exports] FAIL: 找不到 ui/ 目录: %s" % ui_dir, file=sys.stderr)
        return 2
    if not os.path.isfile(expected_path):
        print("[ui-exports] FAIL: 找不到导出清单: %s" % expected_path, file=sys.stderr)
        return 2

    try:
        with open(expected_path, encoding="utf-8") as f:
            expected = json.load(f)["exported"]
    except (OSError, ValueError, KeyError) as e:
        print("[ui-exports] FAIL: 导出清单解析失败: %s" % e, file=sys.stderr)
        return 2

    prototypes = header_prototypes(ui_dir)
    defs = cpp_definitions(ui_dir)
    def_by_name: dict[str, list[dict]] = {}
    for d in defs:
        def_by_name.setdefault(d["name"], []).append(d)

    problems: list[str] = []

    missing_proto: list[str] = []
    missing_def: list[str] = []
    static_def: list[str] = []
    for name in expected:
        if name not in prototypes:
            missing_proto.append(name)
        entries = def_by_name.get(name, [])
        if not entries:
            missing_def.append(name)
        elif all(d["static"] for d in entries):
            static_def.append(name)

    for name in missing_proto:
        problems.append("  缺头文件原型: %s" % name)
    for name in missing_def:
        problems.append("  缺 .cpp 非静态定义: %s" % name)
    for name in static_def:
        problems.append("  定义仍是 static（预期为跨 TU 导出）: %s" % name)

    # 反向：清单之外的非静态自由函数。main 是入口，不是模块导出。
    expected_set = set(expected)
    unexpected: list[dict] = []
    for d in defs:
        if d["static"] or d["name"] in expected_set or d["name"] == "main":
            continue
        unexpected.append(d)

    for d in unexpected:
        problems.append(
            "  清单之外的非静态函数: %s  (%s:%d)  %s" % (d["name"], d["file"], d["line"], d["sig"])
        )

    if problems:
        print("[ui-exports] FAIL: %d 处导出契约漂移" % len(problems))
        for p in problems:
            print(p)
        print("")
        print("  对照 docs/engineering/UI_SPLIT_SPEC.md §2：67 个导出函数的原型在")
        print("  ui/*.h、非静态定义在 ui/*.cpp；其余函数保持文件内 static。")
        return 1

    print(
        "[ui-exports] OK：%d 个预期导出均有头文件原型与非静态定义，无清单外误导出" % len(expected)
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
