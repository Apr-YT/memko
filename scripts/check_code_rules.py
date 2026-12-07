#!/usr/bin/env python3
"""check_code_rules.py — 项目编码规则的可判定项检查

只做静态可判定项。判断不了的明确交出去，不假装检查过：

  本脚本负责                                交给别的工具 / 人工
  --------------------------------------    ----------------------------------
  命名：文件 / 函数 / 类型 / 类成员 /
        宏 / 常量 / 全局变量
  C 风格强制转换（C++）
  throw 语句（C++，规则禁异常）
  裸 new 承担所有权（C++）
  new[] 与 delete 配对、malloc 与 new 混用
  delete 后同作用域未置 nullptr
  错误码 enum 取值重复；C++ 侧 enum 未用 enum class
  C 侧禁用函数（strcpy/sprintf/...）、atoi 家族、malloc 未判 NULL
  格式（调用 clang-format --dry-run）        RAII 是否真正接管所有权  人工审查
                                            [[nodiscard]] 返回值丢弃  -Wunused-result
                                            有符号 / 无符号混用       -Wsign-compare
                                            释放后置空是否覆盖全路径  人工审查

判定口径来自 2026-12-06 定稿的项目编码规则。存量违规不阻断，走基线棘轮：
基线记录当前各规则违规条目，新增即失败，修掉不必同步改基线（只会更宽松）。

用法:
  check_code_rules.py                    按基线检查，有新增则失败
  check_code_rules.py --list             只打印全部违规，不判基线
  check_code_rules.py --update-baseline  重写基线（存量整改后手动跑）
  check_code_rules.py --no-format        跳过 clang-format 检查（唯一显式口子，默认关）

退出码: 0=通过, 1=有新增违规, 2=环境/参数错误（含 clang-format 不可用）
"""

import argparse
import json
import os
import re
import shutil
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BASELINE = os.path.join(ROOT, "tests", "unit", "code_rules_baseline.json")

# 目录决定语言：同名 .h 在 server/ 下按 C++ 判，在 agentd/ 下按 C 判。
C_DIRS = ["agentd", "shared"]
CPP_DIRS = ["server", "ui"]
SOURCE_EXT = (".c", ".h", ".cpp", ".cc", ".hpp")
# third_party 是 vendored 单头库，不改。
SKIP_PARTS = ("third_party",)
# results 里的状态位（非规则条目），统计与基线都跳过。
META_KEYS = ("format_state",)

KEYWORDS = {
    "if",
    "for",
    "while",
    "switch",
    "return",
    "do",
    "else",
    "sizeof",
    "case",
    "default",
    "goto",
    "typedef",
    "struct",
    "enum",
    "union",
    "catch",
    "try",
    "throw",
    "new",
    "delete",
}

# 函数定义 / 类内联成员函数：行首（可缩进、可带修饰）返回类型 + 名字 + 参数表 + 左花括号。
# 参数表内不允许括号：带初始化列表的构造函数 `X(args) : a_(b) {` 否则会被回溯匹配成定义。
RE_FUNC_DEF = re.compile(
    r"^[ \t]*[A-Za-z_][\w:<>\*&, \t]*?\b([A-Za-z_]\w*)\s*"
    r"\([^;{}()]*\)\s*(?:const\s*)?(?:noexcept\s*)?(?:override\s*)?(?:final\s*)?\{",
    re.M,
)
RE_DEFINE = re.compile(r"^[ \t]*#[ \t]*define[ \t]+([A-Za-z_]\w*)", re.M)

# 文件作用域变量：顶格，排除命名空间 / 类型 / 函数（后者名字后跟 '('）。
RE_GLOBAL = re.compile(
    r"^(?!\s)(?!namespace\b|using\b|typedef\b|template\b|enum\b|struct\b|class\b"
    r"|union\b|extern\s*\"|static_assert\b|return\b|#)"
    r"(?:static\s+|extern\s+|inline\s+|const\s+|constexpr\s+)*"
    r"[\w:<>,\*&]+(?:[ \t]+[\w:<>,\*&]+)*?[ \t]+([A-Za-z_]\w*)\s*"
    r"(?:\[[^\]]*\])?\s*(?:=|;|\{)",
    re.M,
)

# 类型定义：struct / class / enum(class) / union 带定义体。typedef 的 tag 名不算类型名，
# 真正的类型名在 `} name_t;` 尾部，由 RE_TYPEDEF_DEF 抓。
RE_TYPE_DEF = re.compile(
    r"^[ \t]*(?:struct|class|enum(?:\s+class)?|union)\s+(\w+)"
    r"\s*(?::[^{;]*)?\{",
    re.M,
)
RE_USING_ALIAS = re.compile(r"^[ \t]*using\s+(\w+)\s*=", re.M)
RE_TYPEDEF_DEF = re.compile(r"^[ \t]*typedef\b[\s\S]*?\}\s*(\w+)\s*;", re.M)
RE_TYPEDEF_SIMPLE = re.compile(
    r"^[ \t]*typedef\s+(?!struct|enum|union|class)[^;{}\n]+?\b(\w+)\s*;", re.M
)

# C 风格强制转换：括号包一个基本类型，后面跟非运算符。
# 左括号前不能紧跟标识符——否则 `f(void)` 这种参数表会被当成强转。
# 前面是 `)` 时仍算强转：`(unsigned long long)(uint64_t)x` 是两处。
RE_C_CAST = re.compile(
    r"(?<![A-Za-z0-9_])\((?:unsigned[ \t]+|signed[ \t]+)?"
    r"(?:long[ \t]+long|long[ \t]+double|char|short|int|long|float|double|size_t|void|"
    r"[uUiI]\w*_t)(?:[ \t]*\*+)?\)[ \t]*(?![ \t]*\))"
)

RE_ENUM = re.compile(r"enum[ \t]+(?:\w+[ \t\n]*)\{(.*?)\}", re.S)
RE_ENUM_ITEM = re.compile(r"([A-Za-z_]\w*)\s*=\s*(-?\d+|0[xX][0-9a-fA-F]+)")
RE_ENUM_OPEN = re.compile(r"^[ \t]*enum\s+(\w+)\s*(?::[^{]*)?\{", re.M)

# 常量：const / constexpr 定义的具名常量，名字后紧跟 = [ { ;
RE_CONST = re.compile(
    r"\b(?:static\s+)?(?:constexpr|const)\b[^;={}()\n]*?\b([A-Za-z_]\w*)\s*"
    r"(?:\[[^\]]*\])?\s*[={;]"
)

# 类体内数据成员：缩进 >=4，类型 + 名字 + 分号，行内无 '('（排除函数声明）。
RE_MEMBER = re.compile(
    r"^[ \t]{4,}(?![ \t]*(?:return|delete|throw|goto|break|continue|using|typedef"
    r"|friend|static|constexpr|class|struct|enum|union|template|public:|private:"
    r"|protected:)\b)"
    r"(?![^\n]*\()"
    r"([\w:<>,\*&]+(?:[ \t]+[\w:<>,\*&]+)*?)[ \t]+([A-Za-z_]\w*)[ \t]*"
    r"(?:\[[^\]]*\])?[ \t]*(?:=[^;]*)?;",
    re.M,
)

RE_DELETE = re.compile(r"\bdelete(?:\[\])?\s+([A-Za-z_]\w*(?:\s*(?:\.|->)\s*[A-Za-z_]\w*)*)\s*;")

# ── C 侧：没有类型系统兜底，这几类错误编译器抓不到 ──────────────────────
RE_C_BANNED = re.compile(r"\b(strcpy|strcat|sprintf|gets|alloca)\s*\(")
RE_C_ATOI = re.compile(r"\b(atoi|atol|atof)\s*\(")
RE_C_MALLOC = re.compile(
    r"\b([A-Za-z_]\w*(?:\s*(?:->|\.)\s*[A-Za-z_]\w*|\s*\[[^\]]*\]\s*)*)\s*=\s*"
    r"(?:\([^()]*\)\s*)?(?:malloc|calloc|realloc)\s*\("
)


def rule_c_banned(path, text, is_cpp):
    """C 侧禁用无边界检查的字符串/栈分配函数。"""
    if is_cpp:
        return
    for m in RE_C_BANNED.finditer(text):
        yield lineno(text, m.start(1)), "%s 无边界检查，改用 snprintf / 静态缓冲" % m.group(1)


def rule_c_atoi(path, text, is_cpp):
    """atoi 家族无法区分「0」和「解析失败」，改 strtol 并查 endptr。"""
    if is_cpp:
        return
    for m in RE_C_ATOI.finditer(text):
        yield lineno(text, m.start(1)), "%s 无法报告解析失败，改用 strtol/strtod" % m.group(1)


def rule_c_malloc_check(path, text, is_cpp):
    """malloc 返回 NULL 时直接解引用就是段错误，必须判。"""
    if is_cpp:
        return
    for m in RE_C_MALLOC.finditer(text):
        # 成员链里的 `] ` 会带出尾随空格，不 strip 会让后续匹配多一个空格
        name = m.group(1).strip()
        tail = text[m.end() : m.end() + 300]
        if re.search(
            r"(?:!\s*%s(?![A-Za-z0-9_])|%s\s*(?:==|!=)\s*(?:NULL|nullptr)"
            r"|(?:NULL|nullptr)\s*(?:==|!=)\s*%s|\bif\s*\(\s*%s\s*\))"
            % (re.escape(name), re.escape(name), re.escape(name), re.escape(name)),
            tail,
        ):
            continue
        yield lineno(text, m.start()), "分配后未检查 %s 是否为 NULL" % name


def source_files():
    """返回 [(绝对路径, 是否 C++)]。递归子目录，跳过 vendored 代码。"""
    out = []
    for base_dir, is_cpp in ((d, False) for d in C_DIRS):
        out.extend(_walk(base_dir, is_cpp))
    for base_dir, is_cpp in ((d, True) for d in CPP_DIRS):
        out.extend(_walk(base_dir, is_cpp))
    return sorted(set(out))


def _walk(base_dir, is_cpp):
    base = os.path.join(ROOT, base_dir)
    found = []
    for cur, subdirs, names in os.walk(base):
        subdirs[:] = sorted(s for s in subdirs if s not in SKIP_PARTS)
        for name in sorted(names):
            if name.lower().endswith(SOURCE_EXT):
                found.append((os.path.join(cur, name), is_cpp))
    return found


def read(path):
    with open(path, "rb") as f:
        return f.read().decode("utf-8", errors="ignore")


def strip_comments(text):
    """把注释替换成等长空白，保留换行与字符偏移，行号仍可直接算。"""
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        two = text[i : i + 2]
        if two == "//":
            j = text.find("\n", i)
            j = n if j < 0 else j
            out[i:j] = [" "] * (j - i)
            i = j
        elif two == "/*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            for k in range(i, j):
                if out[k] != "\n":
                    out[k] = " "
            i = j
        elif text[i] in "\"'":
            quote = text[i]
            i += 1
            while i < n and text[i] != quote:
                i += 2 if text[i] == "\\" else 1
            i += 1
        else:
            i += 1
    return "".join(out)


def lineno(text, pos):
    return text.count("\n", 0, pos) + 1


def rel(path):
    return os.path.relpath(path, ROOT).replace(os.sep, "/")


def has_upper(name):
    return bool(re.search(r"[A-Z]", name))


def is_upper_snake(name):
    return name == name.upper() and not name.startswith("_")


# ── 命名 ────────────────────────────────────────────────────────────────────


def rule_file_case(path, text, is_cpp):
    """文件名 snake_case。"""
    stem = os.path.splitext(os.path.basename(path))[0]
    if has_upper(stem):
        yield 1, "文件名应 snake_case: %s" % os.path.basename(path)


def rule_func_case(path, text, is_cpp):
    """函数名与成员函数名 snake_case。"""
    for m in RE_FUNC_DEF.finditer(text):
        name = m.group(1)
        if name in KEYWORDS:
            continue
        if has_upper(name):
            yield lineno(text, m.start(1)), "函数名含大写: %s" % name


def rule_type_case(path, text, is_cpp):
    """类型名 snake_case + _t：struct/class/enum/union 定义与 typedef/using 别名。"""
    seen = set()
    for rx in (RE_TYPE_DEF, RE_USING_ALIAS, RE_TYPEDEF_DEF, RE_TYPEDEF_SIMPLE):
        for m in rx.finditer(text):
            name = m.group(1)
            pos = m.start(1)
            if pos in seen or name in KEYWORDS or name.startswith("_"):
                continue
            seen.add(pos)
            if not name.endswith("_t") or has_upper(name):
                yield lineno(text, pos), "类型名应 snake_case + _t: %s" % name


def rule_member_suffix(path, text, is_cpp):
    """class 私有状态成员用尾下划线；struct 聚合字段不要求（它们不是封装状态）。"""
    if not is_cpp:
        return
    for kind, cls_name, body_start, body_end in iter_type_bodies(text):
        if kind != "class":
            continue
        for pos, name in iter_class_members(text, body_start, body_end):
            if name.endswith("_"):
                continue
            yield lineno(text, pos), "类 %s 的成员缺尾下划线: %s" % (cls_name, name)


def rule_macro_case(path, text, is_cpp):
    """宏名 UPPER_SNAKE_CASE。下划线开头的留给编译器和内核。"""
    for m in RE_DEFINE.finditer(text):
        name = m.group(1)
        if name.startswith("_"):
            continue
        if not is_upper_snake(name):
            yield lineno(text, m.start(1)), "宏名非全大写: %s" % name


def rule_const_case(path, text, is_cpp):
    """常量（const / constexpr）UPPER_SNAKE_CASE。"""
    for m in RE_CONST.finditer(text):
        name = m.group(1)
        if name in KEYWORDS or name.startswith("_"):
            continue
        if has_upper(name) and not is_upper_snake(name):
            yield lineno(text, m.start(1)), "常量名非全大写: %s" % name


def rule_global_prefix(path, text, is_cpp):
    """文件作用域变量以 g_ 开头。常量走 UPPER_SNAKE，不重复要求 g_。"""
    for m in RE_GLOBAL.finditer(text):
        name = m.group(1)
        if name.startswith("g_") or name in KEYWORDS:
            continue
        head = text[text.rfind("\n", 0, m.start()) + 1 : m.start(1)]
        if "const" in head:
            continue
        yield lineno(text, m.start(1)), "全局变量缺 g_ 前缀: %s" % name


# ── 类型与错误码 ────────────────────────────────────────────────────────────


def rule_enum_class(path, text, is_cpp):
    """C++ 侧具名 enum 必须 enum class（C 侧没有这个概念，不查）。"""
    if not is_cpp:
        return
    for m in RE_ENUM_OPEN.finditer(text):
        head = text[m.start() : m.start(1)]
        if "class" in head or "struct" in head:
            continue
        yield lineno(text, m.start(1)), "enum 未用 enum class: %s" % m.group(1)


def rule_errno_unique(files):
    """同一个 enum 内取值唯一。不同 enum 复用同一数值是正常的（语义空间不同）。"""
    for path, _ in files:
        text = strip_comments(read(path))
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
                    yield (
                        rel(path),
                        base_line + body.count("\n", 0, item.start()),
                        "同一 enum 内错误码 %d 重复: %s 与 %s" % (num, name, seen[num]),
                    )
                else:
                    seen[num] = name


# ── 资源与错误处理 ──────────────────────────────────────────────────────────


def rule_c_cast(path, text, is_cpp):
    """C++ 侧禁止 C 风格强制转换。C 侧没有 static_cast，不查。"""
    if not is_cpp:
        return
    for m in RE_C_CAST.finditer(text):
        yield lineno(text, m.start()), "C 风格强制转换: %s" % m.group(0).strip()


def rule_throw(path, text, is_cpp):
    """自研代码不主动 throw（项目统一用错误码）。第三方库内部的抛出由边界 catch 兜。"""
    if not is_cpp:
        return
    for m in re.finditer(r"\bthrow\b", text):
        head = text[text.rfind("\n", 0, m.start()) + 1 : m.start()]
        if head.lstrip().startswith("#"):
            continue
        yield lineno(text, m.start()), "throw 语句（规则禁异常）"


def rule_bare_new(path, text, is_cpp):
    """禁止裸 new/delete 承担所有权：应 make_unique / make_shared / 容器。"""
    if not is_cpp:
        return
    for m in re.finditer(r"\bnew\b\s*(?!\[|\]|\()", text):
        yield lineno(text, m.start()), "裸 new 承担所有权"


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


def rule_delete_nullptr(path, text, is_cpp):
    """delete p 之后必须 p = nullptr，否则悬垂。"""
    if not is_cpp:
        return
    for m in RE_DELETE.finditer(text):
        name = m.group(1)
        tail = text[m.end() : m.end() + 200]
        if re.search(r"\b%s\s*=\s*(?:nullptr|NULL|\{\s*\}|0)\s*;" % re.escape(name), tail):
            continue
        yield lineno(text, m.start()), "delete 后未置 nullptr: %s" % name


def rule_malloc_new_mix(files):
    """C++ 文件用 new，C 文件用 malloc，不混。这条跨文件判定。"""
    for path, is_cpp in files:
        text = strip_comments(read(path))
        hit = re.search(r"\bmalloc\s*\(", text)
        if is_cpp and hit:
            yield rel(path), lineno(text, hit.start()), "C++ 文件里用 malloc，应改 new / 容器"
        hit = re.search(r"\bnew\s+\w", text)
        if not is_cpp and hit:
            yield rel(path), lineno(text, hit.start()), "C 文件里出现 new"


# ── 辅助 ────────────────────────────────────────────────────────────────────


def iter_type_bodies(text):
    """yield (类别, 名字, 体起点, 体终点)。类别为 class / struct / union。"""
    for m in re.finditer(r"^[ \t]*(class|struct|union)\s+(\w+)[^;{]*\{", text, re.M):
        start = text.index("{", m.end() - 1)
        depth = 0
        for i in range(start, len(text)):
            if text[i] == "{":
                depth += 1
            elif text[i] == "}":
                depth -= 1
                if depth == 0:
                    yield m.group(1), m.group(2), start + 1, i
                    break


def iter_class_members(text, body_start, body_end):
    """yield (位置, 名字)。只取类作用域顶层的成员声明：
    跳过函数体内的局部变量，也跳过嵌套 struct/class 的字段（它们不是本类的状态）。"""
    depth = 0
    line_start = body_start
    for raw in text[body_start:body_end].split("\n"):
        if depth == 0:
            m = RE_MEMBER.match(raw)
            if m:
                yield line_start + m.start(2), m.group(2)
        depth += raw.count("{") - raw.count("}")
        line_start += len(raw) + 1


# ── 格式检查（交给 clang-format）────────────────────────────────────────────


class FormatToolMissingError(RuntimeError):
    """clang-format 不在 PATH，也不在 NDK 候选目录：格式检查无法执行。"""


# clang-format 查找顺序：先 PATH（shutil.which）；未命中再回退本机 NDK r30
# 工具链 bin（与 scripts/build_ndk.bat 的 NDK 根 / llvm 工具链路径一致）。
# 候选目录只做回退探测，不构成静默跳过：两边都找不到按环境错误 FAIL（退出码 2）。
NDK_LLVM_BIN_CANDIDATES = (r"D:\Kiln\android-ndk-r30\toolchains\llvm\prebuilt\windows-x86_64\bin",)


def _find_clang_format():
    """返回 clang-format 可执行路径；PATH 与 NDK 候选目录都找不到时抛异常。"""
    exe = shutil.which("clang-format")
    if exe:
        return exe
    for cand_dir in NDK_LLVM_BIN_CANDIDATES:
        cand = os.path.join(cand_dir, "clang-format.exe")
        if os.path.isfile(cand):
            return cand
    raise FormatToolMissingError()


def rule_format(files):
    """调用 clang-format --dry-run 判定格式。工具不可用抛 FormatToolMissingError。"""
    exe = _find_clang_format()
    try:
        subprocess.run([exe, "--version"], capture_output=True, check=True)
    except (OSError, subprocess.CalledProcessError):
        raise FormatToolMissingError() from None
    bad = []
    for path, _ in files:
        try:
            r = subprocess.run(
                [exe, "--style=file", "--dry-run", "--Werror", path],
                capture_output=True,
                text=True,
            )
        except OSError:
            raise FormatToolMissingError() from None
        if r.returncode != 0:
            bad.append(rel(path))
    return bad


# ── 主流程 ──────────────────────────────────────────────────────────────────

PER_FILE_RULES = (
    ("file_case", rule_file_case),
    ("func_case", rule_func_case),
    ("type_case", rule_type_case),
    ("member_suffix", rule_member_suffix),
    ("macro_case", rule_macro_case),
    ("const_case", rule_const_case),
    ("global_prefix", rule_global_prefix),
    ("enum_class", rule_enum_class),
    ("c_cast", rule_c_cast),
    ("throw_stmt", rule_throw),
    ("bare_new", rule_bare_new),
    ("new_delete", rule_new_delete),
    ("delete_nullptr", rule_delete_nullptr),
    ("c_banned", rule_c_banned),
    ("c_atoi", rule_c_atoi),
    ("c_malloc_check", rule_c_malloc_check),
)


def collect(check_format):
    """跑全部规则，返回 (results, format_tool_missing)。"""
    files = source_files()
    results = {name: [] for name, _ in PER_FILE_RULES}
    results["malloc_new_mix"] = []
    results["errno_unique"] = []
    results["format"] = []

    for path, is_cpp in files:
        text = strip_comments(read(path))
        for name, fn in PER_FILE_RULES:
            for line, msg in fn(path, text, is_cpp):
                results[name].append((rel(path), line, msg))

    for item in rule_malloc_new_mix(files):
        results["malloc_new_mix"].append(item)
    for item in rule_errno_unique(files):
        results["errno_unique"].append(item)

    format_tool_missing = False
    if check_format:
        try:
            bad = rule_format(files)
        except FormatToolMissingError:
            format_tool_missing = True
        else:
            results["format_state"] = "checked"
            results["format"] = [(f, 0, "格式不符合 .clang-format") for f in bad]
    else:
        results["format_state"] = "skipped"

    return results, format_tool_missing


def print_results(results):
    total = 0
    for name, items in results.items():
        if name in ("format_state",) or not items:
            continue
        print("=== %s (%d) ===" % (name, len(items)))
        for f, line, msg in items:
            print("  %s:%d  %s" % (f, line, msg))
        total += len(items)
    state = results.get("format_state", "skipped")
    if state == "skipped":
        print("=== format ===")
        print("  [SKIPPED] --no-format，格式未检查")
    print()
    print("合计 %d 处" % total)


def normalize_key(key):
    """键里的说明文本可能含空白，例如 c_cast 的 `(float *)`。clang-format 会把它
    改成 `(float*)`，同一次违规换个空格就被当成"新增"。把说明部分的空白去掉，
    让键只依赖语义，不受格式化影响。旧基线读入时也走这里。"""
    head, sep, msg = key.partition("|")
    if not sep:
        return re.sub(r"\s+", "", key)
    return "%s|%s" % (head, re.sub(r"\s+", "", msg))


def item_key(item):
    """违规的稳定标识：文件 + 说明。不含行号——行号随编辑漂移，会导致假新增。"""
    return normalize_key("%s|%s" % (item[0], item[2]))


def key_counts(items):
    """{标识: 出现次数}。同一文件里有 15 处 `(int)` 强转，基线要记住是 15 而不是 1。"""
    counts = {}
    for it in items:
        k = item_key(it)
        counts[k] = counts.get(k, 0) + 1
    return counts


def growth(items, known):
    """新增条目 = 某标识的出现次数超出基线计数的部分。取该标识的末尾几条，
    行号指向真正新增的那几处。修掉一处时计数下降，不会误报。"""
    by_key = {}
    for it in items:
        by_key.setdefault(item_key(it), []).append(it)
    new = []
    for k, lst in by_key.items():
        extra = len(lst) - known.get(k, 0)
        if extra > 0:
            new.extend(lst[len(lst) - extra :])
    return new


def load_baseline():
    """返回 {规则名: {标识: 计数}}。兼容旧版 list 基线（每项按 1 计）。"""
    if not os.path.isfile(BASELINE):
        return {}
    try:
        with open(BASELINE, encoding="utf-8") as f:
            data = json.load(f)
    except (OSError, ValueError):
        return {}
    items = data.get("items")
    if not isinstance(items, dict):
        return {}
    out = {}
    for rule, val in items.items():
        if isinstance(val, dict):
            pairs = ((k, int(n)) for k, n in val.items())
        elif isinstance(val, list):
            pairs = ((k, 1) for k in val)
        else:
            continue
        merged = {}
        for k, n in pairs:
            nk = normalize_key(k)
            merged[nk] = merged.get(nk, 0) + n
        out[rule] = merged
    return out


def save_baseline(results):
    counts = {}
    items = {}
    for k, v in results.items():
        if k in META_KEYS:
            continue
        counts[k] = len(v)
        items[k] = key_counts(v)
    os.makedirs(os.path.dirname(BASELINE), exist_ok=True)
    with open(BASELINE, "w", encoding="utf-8", newline="\n") as f:
        json.dump(
            {
                "note": "存量违规基线，只许降不许升。--update-baseline 重写。"
                "items 是判定依据（标识 -> 该标识的存量出现次数），"
                "不含行号：行号随编辑漂移会假报新增。counts 是条目总数，供人看。",
                "counts": counts,
                "items": items,
            },
            f,
            ensure_ascii=False,
            indent=2,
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

    results, format_tool_missing = collect(check_format=not args.no_format)

    if args.update_baseline:
        save_baseline(results)
        return 0

    if args.list:
        print_results(results)
        return 0

    base = load_baseline()
    grew = []
    for name, items in results.items():
        if name in META_KEYS:
            continue
        known = base.get(name, {})
        new = growth(items, known)
        if new:
            grew.append((name, known, items, new))

    if format_tool_missing:
        msg = (
            "[code-rules] FAIL: 未找到 clang-format（不在 PATH），格式检查未执行；"
            "显式跳过请加 --no-format"
        )
        print(msg)
        return 2

    if not grew:
        total = sum(len(v) for k, v in results.items() if k not in META_KEYS)
        print("[code-rules] OK：%d 处存量违规，无新增" % total)
        if results.get("format_state") == "skipped":
            print("  [SKIPPED] --no-format，格式未检查")
        return 0

    print("[code-rules] 新增违规：")
    for name, known, items, new in grew:
        print(
            "  %-16s 基线 %d -> 现在 %d（新增 %d）"
            % (name, sum(known.values()), len(items), len(new))
        )
        for f, line, msg in new:
            print("      %s:%d  %s" % (f, line, msg))
    print()
    print("存量清单看 --list；确实要接受新基线再跑 --update-baseline")
    return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))
