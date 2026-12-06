#!/usr/bin/env python3
"""check_kmalloc_null.py — ko/ 里每处内存分配之后，第一条语句必须是判空

背景（2026-12-06 外部审计 M-1）：
    rw-driver 的 rwProcMem_dev_init() 里 `g_rwProcMem_devp = x_kmalloc(...)` 之后
    直接 memset，没有判空。内存压力下 insmod 会走进 NULL 解引用，表现为整机重启，
    而不是一次干净的 -ENOMEM。同类写法 brk-driver 早先也有（devp 初始化），
    后补了判空；这条护栏把「分配后立刻判空」钉成规矩。

断言：
    ko/ 下每一处 `x = kmalloc 系列调用(...)` 赋值语句，跳过空行与注释后，
    下一条语句必须是 if，且条件里对这个左值做判空：
        if (!x) / if (unlikely(!x)) / if (x == NULL) / if (NULL == x) / if (x == 0)
    左值取等号前最后一个标识符，所以 `ctx->priv = x_kmalloc(...)` 对应
    `if (!ctx->priv)` 也算通过（条件里出现 priv 即可）。

覆盖的分配函数：x_kmalloc（本仓库的封装）、kmalloc / kzalloc / kcalloc /
    kmalloc_array / kvmalloc / kvmalloc_array / krealloc / kmemdup / kstrdup /
    vmalloc / vzalloc。

口径与盲区：
    - 只管赋值形式。`return kmalloc(...)`、把结果直接当实参、`p = q = kmalloc()`
      这类写法不在范围内。
    - 只认「第一条语句」。先做别的再判空、或者由调用方判空，都按违规处理 ——
      本仓库现有写法全部是紧挨着判，没有例外，所以不设白名单。
    - 只扫 ko/ 快照；build/rwProcMem33 下的工作副本由 check_ko_src_sync.py 保证一致。

用法: python check_kmalloc_null.py <gg-root>
退出码: 0=通过, 1=违反, 2=参数/IO 错误
"""

import os
import re
import sys

SCAN_DIRS = (os.path.join("ko", "rw-driver"), os.path.join("ko", "brk-driver"))
SRC_EXT = (".c", ".h")

ALLOC_RE = re.compile(
    r"\b(?:x_kmalloc|kmalloc|kzalloc|kcalloc|kmalloc_array|kvmalloc|kvmalloc_array"
    r"|krealloc|kmemdup|kstrdup|vmalloc|vzalloc)\s*\("
)
# 等号左边：最后一个标识符（可带下标），等号右边允许一层强制转换
LVALUE_RE = re.compile(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*=\s*(?:\(\s*[\w\s\*]+\)\s*)?$")


def strip_code(text):
    """去掉注释，把字符串/字符字面量的内容抹成空格（引号与换行保留，列号不变）。"""
    out = []
    i, n = 0, len(text)
    state = "code"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if c == "/" and nxt == "/":
                state = "line"
                out.append("  ")
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block"
                out.append("  ")
                i += 2
                continue
            if c == '"':
                state = "str"
            elif c == "'":
                state = "chr"
            out.append(c)
            i += 1
            continue
        if state == "line":
            if c == "\n":
                state = "code"
                out.append("\n")
            else:
                out.append(" ")
            i += 1
            continue
        if state == "block":
            if c == "*" and nxt == "/":
                state = "code"
                out.append("  ")
                i += 2
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        # 字符串 / 字符字面量内部
        if c == "\\" and nxt:
            out.append("  ")
            i += 2
            continue
        if (state == "str" and c == '"') or (state == "chr" and c == "'"):
            state = "code"
            out.append(c)
            i += 1
            continue
        out.append("\n" if c == "\n" else " ")
        i += 1
    return "".join(out)


def match_paren(text, open_pos):
    depth = 0
    for i in range(open_pos, len(text)):
        c = text[i]
        if c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                return i
    return -1


def null_checked(cond, lv):
    """if 的条件里是否对左值 lv 做了判空。"""
    word = re.escape(lv)
    bang = re.search(r"!\s*[\w\.\->\[\]]*\b" + word + r"\b", cond)
    eq_null = re.search(r"\b" + word + r"\s*==\s*(?:NULL|0)\b", cond)
    null_eq = re.search(r"\bNULL\s*==\s*" + word + r"\b", cond)
    return bool(bang or eq_null or null_eq)


def main():
    if len(sys.argv) < 2:
        print("[FAIL] usage: check_kmalloc_null.py <gg-root>", file=sys.stderr)
        return 2
    root = sys.argv[1].rstrip("\\/")
    files = []
    for rel in SCAN_DIRS:
        d = os.path.join(root, rel)
        if not os.path.isdir(d):
            continue
        for name in sorted(os.listdir(d)):
            if name.endswith(SRC_EXT):
                files.append((rel.replace(os.sep, "/") + "/" + name, os.path.join(d, name)))
    if not files:
        print("[FAIL] no ko/ sources found under " + root, file=sys.stderr)
        return 2

    fails = []
    n_sites = 0
    n_files = 0
    for rel, path in files:
        with open(path, encoding="utf-8", errors="replace") as f:
            code = strip_code(f.read())
        n_files += 1
        for m in ALLOC_RE.finditer(code):
            p = m.start()
            ss = max(code.rfind(";", 0, p), code.rfind("{", 0, p), code.rfind("}", 0, p)) + 1
            lv_m = LVALUE_RE.search(code[ss:p])
            if not lv_m:
                continue
            lv = lv_m.group(1)
            n_sites += 1
            line = code.count("\n", 0, p) + 1
            cp = match_paren(code, m.end() - 1)
            semi = code.find(";", cp if cp >= 0 else p)
            rest = code[semi + 1 :].lstrip(" \t\r\n") if semi >= 0 else ""
            ok = False
            nxt = " ".join(rest.split())[:60]
            im = re.match(r"if\s*\(", rest)
            if im:
                op = im.end() - 1
                cend = match_paren(rest, op)
                if cend >= 0:
                    ok = null_checked(rest[op + 1 : cend], lv)
            if not ok:
                fails.append(
                    "%s:%d: %s = %s(...) 之后没有紧跟着判空（下一条语句: %s）"
                    % (rel, line, lv, m.group(0)[:-1].strip(), nxt)
                )

    if fails:
        print("[FAIL] kmalloc null guardrail violations:")
        for f in fails:
            print("  - " + f)
        return 1
    print(
        "[OK] kmalloc null guardrail passed (%d allocation site(s) in %d file(s), "
        "each followed by a NULL check)" % (n_sites, n_files)
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
