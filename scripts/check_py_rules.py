#!/usr/bin/env python3
"""check_py_rules.py — Python 脚本契约检查

ruff 管格式与通用 lint（见 ruff.toml），这里只管 ruff 查不到的项目约定：

  script_contract    可执行脚本必须有 main(argv) 与 sys.exit(main(...))
  swallow_error      except: pass / except Exception: pass
  silent_subprocess  stderr=DEVNULL，或 check=False 之后不查 returncode
  text_open          文本模式 open 缺 encoding="utf-8"
  write_newline      写文件缺 newline="\\n"（避免 CRLF 进仓库）

用 ast 而不是正则：这些判定都依赖上下文，正则会把字符串里的
`except Exception: pass` 也算进去。

用法:
  check_py_rules.py             检查，有违规退出 1
  check_py_rules.py --list      同上，只是措辞不同（保留给习惯）

退出码: 0=通过, 1=有违规, 2=环境错误
"""

import ast
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SCAN_DIRS = ("scripts", "tests/unit", "tests/bench", "tests/tools/ui_split")

# 被当作库 import、不独立运行的文件。加进来要写明理由。
NO_MAIN_OK = {
    # tests/unit 下的模块化辅助，没有 __main__ 入口
    "tests/unit/posix_stub.py",
}


def py_files():
    out = []
    for d in SCAN_DIRS:
        base = os.path.join(ROOT, d)
        if not os.path.isdir(base):
            continue
        for name in sorted(os.listdir(base)):
            if name.endswith(".py"):
                out.append(os.path.join(base, name))
    return out


def rel(path):
    return os.path.relpath(path, ROOT).replace(os.sep, "/")


def parse(path):
    with open(path, encoding="utf-8") as f:
        return ast.parse(f.read(), filename=path)


# ── 脚本契约 ────────────────────────────────────────────────────────────────


def check_contract(path, tree):
    """有 main() 且用 sys.exit(main(...)) 收尾，退出码才不会被丢掉。"""
    name = rel(path)
    if name in NO_MAIN_OK:
        return []
    has_main = any(isinstance(n, ast.FunctionDef) and n.name == "main" for n in tree.body)
    if not has_main:
        return [(1, "缺少顶层 main() 函数")]

    for node in tree.body:
        if not isinstance(node, ast.If):
            continue
        test = node.test
        # if __name__ == "__main__":
        if not (
            isinstance(test, ast.Compare)
            and isinstance(test.left, ast.Name)
            and test.left.id == "__name__"
        ):
            continue
        for sub in ast.walk(node):
            if not isinstance(sub, ast.Call):
                continue
            fn = sub.func
            if (
                isinstance(fn, ast.Attribute)
                and fn.attr == "exit"
                and isinstance(fn.value, ast.Name)
                and fn.value.id == "sys"
                and sub.args
                and isinstance(sub.args[0], ast.Call)
                and isinstance(sub.args[0].func, ast.Name)
                and sub.args[0].func.id == "main"
            ):
                return []
        return [(node.lineno, "入口未用 sys.exit(main(...))，退出码会丢")]
    return [(1, '缺少 if __name__ == "__main__" 入口')]


# ── 吞错 ────────────────────────────────────────────────────────────────────


def check_swallow(path, tree):
    """except 分支只有 pass / ... 等于把错误吃掉。"""
    out = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.ExceptHandler):
            continue
        if len(node.body) == 1 and isinstance(node.body[0], (ast.Pass, ast.Expr)):
            body = node.body[0]
            if isinstance(body, ast.Pass) or (
                isinstance(body, ast.Expr) and isinstance(body.value, ast.Constant)
            ):
                out.append((node.lineno, "except 分支为空，错误被吞掉"))
    return out


def check_subprocess(path, tree):
    """stderr=DEVNULL 藏诊断信息；check=False 之后必须查 returncode。"""
    out = []
    for fn in [n for n in ast.walk(tree) if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef))]:
        has_rc = any(isinstance(n, ast.Attribute) and n.attr == "returncode" for n in ast.walk(fn))
        for node in ast.walk(fn):
            if not isinstance(node, ast.Call):
                continue
            for kw in node.keywords:
                if kw.arg == "stderr" and _is_devnull(kw.value):
                    out.append((node.lineno, "stderr 被丢弃，失败原因不可见"))
                if kw.arg == "check" and _is_false(kw.value) and not has_rc:
                    out.append((node.lineno, "check=False 但本函数未检查 returncode"))
    return out


def _is_devnull(node):
    if isinstance(node, ast.Attribute):
        return node.attr == "DEVNULL"
    if isinstance(node, ast.Name):
        return node.id == "DEVNULL"
    return False


def _is_false(node):
    return isinstance(node, ast.Constant) and node.value is False


# ── 文件 IO ─────────────────────────────────────────────────────────────────


def check_open(path, tree):
    """文本模式必须显式 encoding；写模式加 newline，避免 CRLF 进仓库。"""
    out = []
    for node in ast.walk(tree):
        if not isinstance(node, ast.Call) or not isinstance(node.func, ast.Name):
            continue
        if node.func.id != "open":
            continue
        mode = "r"
        if len(node.args) >= 2 and isinstance(node.args[1], ast.Constant):
            mode = str(node.args[1].value)
        for kw in node.keywords:
            if kw.arg == "mode" and isinstance(kw.value, ast.Constant):
                mode = str(kw.value.value)
        if "b" in mode:
            continue
        kws = {kw.arg for kw in node.keywords}
        if "encoding" not in kws:
            out.append((node.lineno, '文本 open 缺 encoding="utf-8"'))
        if any(c in mode for c in "wax") and "newline" not in kws:
            out.append((node.lineno, '写文件缺 newline="\\n"'))
    return out


CHECKS = (
    ("script_contract", check_contract),
    ("swallow_error", check_swallow),
    ("silent_subprocess", check_subprocess),
    ("text_open", check_open),
)


def main(argv):
    files = py_files()
    total = 0
    for path in files:
        try:
            tree = parse(path)
        except SyntaxError as e:
            print("%s:%s  语法错误: %s" % (rel(path), e.lineno, e.msg))
            total += 1
            continue
        for name, fn in CHECKS:
            for line, msg in fn(path, tree):
                print("%s:%d  [%s] %s" % (rel(path), line, name, msg))
                total += 1
    if total:
        print("\n合计 %d 处" % total)
        return 1
    print("[py-rules] OK：%d 个文件，契约/吞错/编码均通过" % len(files))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
