#!/usr/bin/env python3
"""check_code_rules.py — 项目编码规则的可判定项检查

只做"能静态判定"的部分。判断不了的明确交出去，不假装检查过：

  本脚本负责                              交给别的工具
  --------------------------------       ------------------------------------
  命名：函数 / 宏 / 全局变量 / 类型        RAII               人工审查
  C 风格强制转换（C++ 侧）                释放后置 nullptr   clang-tidy bugprone-use-after-move 等
  new[] 与 delete 配对                     nodiscard          编译器 -Wunused-result
  错误码重复取值                           有符号/无符号混用  编译器 -Wsign-compare
  格式（调用 clang-format --dry-run）      返回值逐层传播     人工审查 + 编译器 -Wunused-result

判定口径来自 2026-12-06 的项目编码规则。存量违规不阻断，走基线棘轮：
基线记录当前各规则违规数，新增即失败，修掉不要求同步改基线（只会更宽松）。

用法:
  check_code_rules.py                  按基线检查，有新增则失败
  check_code_rules.py --list           只打印全部违规，不判基线
  check_code_rules.py --update-baseline  重写基线（存量整改后手动跑）
  check_code_rules.py --no-format      跳过 clang-format 检查

退出码: 0=通过, 1=有新增违规, 2=环境/参数错误
"""
import argparse
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE = os.path.join(ROOT, "tests", "unit", "code_rules_baseline.json")

# 用户态源码。内核模块单独一套格式与命名约定，见 ko/.clang-format。
C_DIRS = ["agentd", "shared"]
CPP_DIRS = ["server", "ui"]
# third_party 是 vendored 单头库，不改。
SKIP_PARTS = ("third_party",)

KEYWORDS = {
    "if", "for", "while", "switch", "return", "do", "else", "sizeof",
    "case", "default", "goto", "typedef", "struct", "enum", "union",
}

# 函数定义：行首（可带修饰）返回类型 + 名字 + 参数表 + 左花括号。
RE_FUNC_DEF = re.compile(
    r"^[A-Za-z_][A-Za-z0-9_ \t\*]*?\b([A-Za-z_]\w*)\s*\([^;{]*?\)\s*\{", re.M
)
RE_DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_]\w*)", re.M)
RE_GLOBAL = re.compile(
    r"^static[ \t]+(?:const[ \t]+)?[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)"
    r"[ \t]*(?:\[|=|;)", re.M
)
RE_TYPE_DEF = re.compile(r"^(?:typedef[ \t]+)?(?:struct|enum|union)[ \t]+(\w+)[ \t\n]*\{", re.M)
RE_CTYPE_TYPEDEF = re.compile(r"^typedef[ \t]+[\w \t\*]+?(\w+)\s*;", re.M)
# C 风格强制转换：括号包一个基本类型，后面跟非运算符。
RE_C_CAST = re.compile(
    r"\((?:unsigned[ \t]+|signed[ \t]+)?"
    r"(?:char|short|int|long|float|double|size_t|void|"
    r"[uUiI]\w*_t)(?:[ \t]*\*+)?\)[ \t]*(?![ \t]*[)\d\-\+])"
)
RE_ENUM = re.compile(r"enum[ \t]+(?:\w+[ \t\n]*)\{(.*?)\}", re.S)
RE_ENUM_ITEM = re.compile(r"([A-Za-z_]\w*)\s*=\s*(-?\d+|0[xX][0-9a-fA-F]+)")


def source_files():
    """返回 [(路径, 是否 C++)]，跳过 vendored 代码。"""
    out = []
    for d in C_DIRS + CPP_DIRS:
        base = os.path.join(ROOT, d)
        if not os.path.isdir(base):
            continue
        for name in sorted(os.listdir(base)):
            if any(p in name for p in SKIP_PARTS):
                continue
            if name.endswith(".c") or name.endswith(".h"):
                out.append((os.path.join(base, name), False))
            elif name.endswith(".cpp") or name.endswith(".cc"):
                out.append((os.path.join(base, name), True))
    return out


def read(path):
    with open(path, "rb") as f:
        return f.read().decode("utf-8", errors="ignore")


def lineno(text, pos):
    return text.count("\n", 0, pos) + 1


def rel(path):
    return os.path.relpath(path, ROOT).replace(os.sep, "/")


def has_upper(name):
    return bool(re.search(r"[A-Z]", name))


# ── 各条规则 ────────────────────────────────────────────────────────────────

def rule_func_case(path, text):
    """函数名 snake_case。"""
    for m in RE_FUNC_DEF.finditer(text):
        name = m.group(1)
        if name in KEYWORDS:
            continue
        if has_upper(name):
            yield lineno(text, m.start(1)), "函数名含大写: %s" % name


def rule_macro_case(path, text):
    """宏名 UPPER_SNAKE_CASE。下划线开头的留给编译器和内核。"""
    for m in RE_DEFINE.finditer(text):
        name = m.group(1)
        if name.startswith("_"):
            continue
        if name != name.upper():
            yield lineno(text, m.start(1)), "宏名非全大写: %s" % name


def rule_global_prefix(path, text):
    """文件作用域全局变量以 g_ 开头。"""
    for m in RE_GLOBAL.finditer(text):
        name = m.group(1)
        if name.startswith("g_") or name in KEYWORDS:
            continue
        # 函数指针表、静态常量数组常以业务名命名，也要求 g_
        yield lineno(text, m.start(1)), "全局变量缺 g_ 前缀: %s" % name


def rule_type_case(path, text):
    """类型名 snake_case 且以 _t 结尾。"""
    for rx in (RE_TYPE_DEF, RE_CTYPE_TYPEDEF):
        for m in rx.finditer(text):
            name = m.group(1)
            if name in KEYWORDS or name.startswith("_"):
                continue
            if not name.endswith("_t") or has_upper(name):
                yield lineno(text, m.start(1)), "类型名应 snake_case + _t: %s" % name


def rule_c_cast(path, text, is_cpp):
    """C++ 侧禁止 C 风格强制转换。C 侧没有 static_cast，不查。"""
    if not is_cpp:
        return
    for m in RE_C_CAST.finditer(text):
        line = lineno(text, m.start())
        # 跳过预处理行和注释行
        head = text[text.rfind("\n", 0, m.start()) + 1:m.start()].strip()
        if head.startswith(("#", "//", "*", "/*")):
            continue
        yield line, "C 风格强制转换: %s" % m.group(0).strip()


def rule_new_delete(path, text, is_cpp):
    """new[] 必须配 delete[]，new 必须配 delete。"""
    if not is_cpp:
        return
    arr_new = len(re.findall(r"\bnew\s+\w[\w:<>,\s]*\[", text))
    arr_del = len(re.findall(r"\bdelete\s*\[\s*\]", text))
    if arr_new and not arr_del:
        yield 1, "有 new[] 但无 delete[]（%d 处）" % arr_new
    if arr_del and not arr_new:
        yield 1, "有 delete[] 但无 new[]（%d 处）" % arr_del


def rule_malloc_new_mix(files):
    """C++ 文件用 new，C 文件用 malloc，不混。这条跨文件判定。"""
    for path, is_cpp in files:
        text = read(path)
        if is_cpp and re.search(r"\bmalloc\s*\(", text):
            yield rel(path), lineno(text, re.search(r"\bmalloc\s*\(", text).start()), \
                "C++ 文件里用 malloc，应改 new / 容器"
        if not is_cpp and re.search(r"\bnew\s+\w", text):
            yield rel(path), lineno(text, re.search(r"\bnew\s+\w", text).start()), \
                "C 文件里出现 new"


def rule_errno_unique(files):
    """同一个 enum 内取值唯一。不同 enum 复用同一数值是正常的（语义空间不同）。"""
    for path, _ in files:
        text = read(path)
        if "enum" not in text:
            continue
        for em in RE_ENUM.finditer(text):
            body = em.group(1)
            base_line = lineno(text, em.start(1))
            seen = {}
            for item in RE_ENUM_ITEM.finditer(body):
                name, val = item.group(1), item.group(2)
                try:
                    num = int(val, 0)
                except ValueError:
                    continue
                if num in seen:
                    yield rel(path), base_line + body.count("\n", 0, item.start()), \
                        "同一 enum 内错误码 %d 重复: %s 与 %s" % (num, name, seen[num])
                else:
                    seen[num] = name


# ── 格式检查（交给 clang-format）────────────────────────────────────────────

def rule_format(files):
    """调用 clang-format --dry-run 判定格式。工具缺失时明确报 NOT CHECKED。"""
    try:
        subprocess.run(["clang-format", "--version"], capture_output=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        return None
    bad = []
    for path, _ in files:
        r = subprocess.run(
            ["clang-format", "--style=file", "--dry-run", "--Werror", path],
            capture_output=True, text=True,
        )
        if r.returncode != 0:
            bad.append(rel(path))
    return bad


# ── 主流程 ──────────────────────────────────────────────────────────────────

def collect(check_format):
    """跑全部规则，返回 {规则名: [(文件, 行, 说明)]}。"""
    files = source_files()
    results = {
        "func_case": [],
        "macro_case": [],
        "global_prefix": [],
        "type_case": [],
        "c_cast": [],
        "new_delete": [],
        "malloc_new_mix": [],
        "errno_unique": [],
        "format": [],
    }

    for path, is_cpp in files:
        text = read(path)
        for name, gen in (
            ("func_case", rule_func_case(path, text)),
            ("macro_case", rule_macro_case(path, text)),
            ("global_prefix", rule_global_prefix(path, text)),
            ("type_case", rule_type_case(path, text)),
            ("c_cast", rule_c_cast(path, text, is_cpp)),
            ("new_delete", rule_new_delete(path, text, is_cpp)),
        ):
            for line, msg in gen:
                results[name].append((rel(path), line, msg))

    for item in rule_malloc_new_mix(files):
        results["malloc_new_mix"].append(item)
    for item in rule_errno_unique(files):
        results["errno_unique"].append(item)

    if check_format:
        bad = rule_format(files)
        results["format_checked"] = bad is not None
        if bad:
            results["format"] = [(f, 0, "格式不符合 .clang-format") for f in bad]
    else:
        results["format_checked"] = False

    return results


def print_results(results):
    total = 0
    for name, items in results.items():
        if name == "format_checked":
            continue
        if not items:
            continue
        print("=== %s (%d) ===" % (name, len(items)))
        for f, line, msg in items:
            print("  %s:%d  %s" % (f, line, msg))
        total += len(items)
    if not results.get("format_checked", False):
        print("=== format ===")
        print("  [NOT CHECKED] 未找到 clang-format，格式未经检查")
    print()
    print("合计 %d 处" % total)


def item_key(item):
    """违规的稳定标识：文件 + 说明。不含行号——行号随编辑漂移，会导致假新增。"""
    return "%s|%s" % (item[0], item[2])


def load_baseline():
    """返回 {规则名: set(标识)}。兼容只有 counts 的旧基线。"""
    if not os.path.isfile(BASELINE):
        return {}
    try:
        with open(BASELINE, encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, ValueError):
        return {}
    items = data.get("items")
    if isinstance(items, dict):
        return {k: set(v) for k, v in items.items()}
    return {}


def save_baseline(results):
    counts = {}
    items = {}
    for k, v in results.items():
        if k == "format_checked":
            continue
        counts[k] = len(v)
        items[k] = sorted(item_key(i) for i in v)
    os.makedirs(os.path.dirname(BASELINE), exist_ok=True)
    with open(BASELINE, "w", encoding="utf-8", newline="\n") as f:
        json.dump(
            {
                "note": "存量违规基线，只许降不许升。--update-baseline 重写。"
                        "items 是判定依据（文件|说明，不含行号），counts 供人看。",
                "counts": counts,
                "items": items,
            },
            f, ensure_ascii=False, indent=2,
        )
        f.write("\n")
    print("基线已写入 %s" % rel(BASELINE))
    for k, v in sorted(counts.items()):
        if v:
            print("  %-16s %d" % (k, v))


def main(argv):
    ap = argparse.ArgumentParser(
        prog="check_code_rules.py",
        description="项目编码规则的可判定项检查",
    )
    ap.add_argument("--list", action="store_true", help="列出全部违规，不判基线")
    ap.add_argument("--update-baseline", action="store_true", help="重写基线")
    ap.add_argument("--no-format", action="store_true", help="跳过格式检查")
    args = ap.parse_args(argv[1:])

    results = collect(check_format=not args.no_format)

    if args.update_baseline:
        save_baseline(results)
        return 0

    if args.list:
        print_results(results)
        return 0

    base = load_baseline()
    grew = []
    for name, items in results.items():
        if name == "format_checked":
            continue
        known = base.get(name, set())
        new = [i for i in items if item_key(i) not in known]
        if new:
            grew.append((name, known, items, new))

    if not grew:
        total = sum(len(v) for k, v in results.items() if k != "format_checked")
        print("[code-rules] OK：%d 处存量违规，无新增" % total)
        if not results.get("format_checked", False):
            print("[code-rules] 注意：clang-format 不可用，格式未检查")
        return 0

    print("[code-rules] 新增违规：")
    for name, known, items, new in grew:
        print("  %-16s 基线 %d -> 现在 %d（新增 %d）" % (name, len(known), len(items), len(new)))
        for f, line, msg in new:
            print("      %s:%d  %s" % (f, line, msg))
    print()
    print("存量清单看 --list；确实要接受新基线再跑 --update-baseline")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
