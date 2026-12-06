#!/usr/bin/env python3
"""check_kernel_lock_balance.py — ko/ 里每条 return 都必须已经放开读写锁

背景（2026-12-06 外部审计 H-1 / M-4）：
    rw-driver 的 get_proc_map_count() 在「偏移越界」分支里只 mmput 就 return，
    漏了 up_read_mmap_lock(mm)。mmap_lock 是进程级读写信号量：带着读锁返回后，
    目标进程此后每一次需要写锁的操作（mmap / munmap / brk / 缺页扩展）都会
    睡死，kill 也要拿 mm 锁，连杀都杀不掉。编译器不报，现有护栏不看，
    只有换内核版本、偏移探测落到越界分支时才在真机上撞到。

断言（对 ko/ 下每个函数单独做，不满足即失败）：
    A. 函数内出现 down_read / down_write（含 _mmap_lock、_nested 变体）之后，
       每一条 return 之前，读锁与写锁必须各自已经放掉。
    B. 函数的右花括号处两类锁的计数都必须为 0。
    C. `if (down_xxx(...) != 0) { ... }` 是「加锁失败」分支 —— 那个分支里锁并没有
       拿到，其中的 return 不算违规。判据是条件里出现 != 0 / < 0 / == -Exxx，
       或条件就是这个调用本身；写成 `== 0` 的（成功分支在花括号里）不放行。

口径与盲区（正则级、按代码行先后计数，不做控制流分析）：
    - 盲区一：解锁语句在文本上排在 return 之前、实际却要走另一条分支才执行。
    - 盲区二：`if (a) up_read(); if (b) return 0;` 且 a 与 b 无关时，按已解锁算。
    - 同一函数先后加两把不同的同类锁会合并计数，只影响「换锁对象」的写法。
    - 函数名以 down_ / up_ 开头的是锁包装（只加不解或只解不加），跳过。
    - 确实要「加锁后留给调用方去解」的函数写进 ALLOW 并写明理由。
    - 只扫 ko/ 快照；build/rwProcMem33 下的工作副本由 check_ko_src_sync.py 保证一致。

用法: python check_kernel_lock_balance.py <gg-root>
退出码: 0=通过, 1=违反, 2=参数/IO 错误
"""

import os
import re
import sys

SCAN_DIRS = (os.path.join("ko", "rw-driver"), os.path.join("ko", "brk-driver"))
SRC_EXT = (".c", ".h")

# 函数名 -> 放行理由。只用于「加锁后有意留给调用方去解」的函数。
ALLOW = {}

TOKEN = re.compile(
    r"(?P<down>\bdown_(?:read|write)(?:_nested|_mmap_lock)?\s*\()"
    r"|(?P<up>\bup_(?:read|write)(?:_non_owner|_mmap_lock)?\s*\()"
    r"|(?P<mlock>\bmmap_(?:read|write)_lock\s*\()"
    r"|(?P<munlock>\bmmap_(?:read|write)_unlock\s*\()"
    r"|(?P<ret>\breturn\b)"
)
IDENT_CALL = re.compile(r"([A-Za-z_]\w*)\s*\(")
NOT_FUNC = {"if", "for", "while", "switch", "do", "else", "sizeof", "return", "case"}
FAIL_COND = re.compile(r"!=\s*0\b|<\s*0\b|==\s*-")
OK_COND = re.compile(r"==\s*0\b")
PLAIN_CALL = re.compile(r"^\s*[\w\.->]*\s*(?:down_\w+|mmap_\w+_lock)\s*\([^()]*\)\s*$")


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


def match_paren(text, open_pos, pair="()"):
    depth = 0
    for i in range(open_pos, len(text)):
        c = text[i]
        if c == pair[0]:
            depth += 1
        elif c == pair[1]:
            depth -= 1
            if depth == 0:
                return i
    return -1


def in_range(rng, p):
    return rng is not None and rng[0] <= p <= rng[1]


def fail_branch_range(body, p):
    """p 处的加锁若写在「加锁失败」分支的条件里，返回该分支的字符区间，否则 None。"""
    ss = max(body.rfind(";", 0, p), body.rfind("{", 0, p), body.rfind("}", 0, p)) + 1
    head = body[ss:p]
    if not re.match(r"\s*if\s*\(", head):
        return None
    op = ss + head.find("(")
    cp = match_paren(body, op)
    if cp < 0:
        return None
    cond = body[op + 1 : cp]
    if OK_COND.search(cond):
        return None
    if not (FAIL_COND.search(cond) or PLAIN_CALL.match(cond)):
        return None
    q = cp + 1
    while q < len(body) and body[q] in " \t\r\n":
        q += 1
    if q < len(body) and body[q] == "{":
        end = match_paren(body, q, "{}")
        return (q, end) if end >= 0 else (q, len(body))
    end = body.find(";", q)
    return (cp, end if end >= 0 else len(body))


def header_name(lines, brace_line, brace_col):
    """由 { 往回拼出函数头；不是函数（结构体/枚举/初始化器/宏）返回 None。"""
    parts = [lines[brace_line][:brace_col].strip()]
    j = brace_line - 1
    while j >= 0 and len(parts) < 12:
        s = lines[j].strip()
        if not s:
            if parts[0] or len(parts) > 1:
                break
            j -= 1
            continue
        if s.startswith("#"):
            j -= 1
            continue
        if s.endswith(";") or s.endswith("}"):
            break
        parts.append(s)
        if "(" in s:
            break
        j -= 1
    header = " ".join(reversed(parts)).strip()
    if not header.endswith(")") or "(" not in header:
        return None
    m = IDENT_CALL.search(header)
    if not m or m.group(1) in NOT_FUNC:
        return None
    return m.group(1)


def find_functions(lines):
    """返回 [(函数名, 首行, 末行)]，只认顶层花括号块里头部以 ) 结尾的那个。"""
    funcs = []
    depth = 0
    name = None
    start = 0
    for i, line in enumerate(lines):
        for col, ch in enumerate(line):
            if ch == "{":
                if depth == 0:
                    name = header_name(lines, i, col)
                    start = i
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth <= 0:
                    depth = 0
                    if name:
                        funcs.append((name, start, i))
                    name = None
    return funcs


def analyze(body, base):
    """base 是函数首行（{ 所在行）在文件里的行号。返回违规描述列表。"""
    fails = []
    held = []      # [(读/写, 加锁编号)]，后加的排在后面
    exempt = {}    # 加锁编号 -> 该锁并未持有的「加锁失败」分支区间
    counter = 0
    for m in TOKEN.finditer(body):
        kind = m.lastgroup
        p = m.start()
        if kind == "ret":
            live = [rw for rw, aid in held if not in_range(exempt.get(aid), p)]
            if live:
                line = base + body.count("\n", 0, p)
                fails.append("%d: return 时仍持有 %s 锁" % (line, "+".join(live)))
            continue
        rw = "write" if "write" in m.group(0) else "read"
        if kind in ("down", "mlock"):
            counter += 1
            held.append((rw, counter))
            rng = fail_branch_range(body, p)
            if rng:
                exempt[counter] = rng
            continue
        for k in range(len(held) - 1, -1, -1):
            if held[k][0] == rw:
                del held[k]
                break
    tail = [rw for rw, aid in held if exempt.get(aid) is None]
    if tail:
        fails.append("%d: 函数结束时仍持有 %s 锁" % (base + body.count("\n"), "+".join(tail)))
    return fails, counter


def main():
    if len(sys.argv) < 2:
        print("[FAIL] usage: check_kernel_lock_balance.py <gg-root>", file=sys.stderr)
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
    skipped = []
    n_funcs = 0
    n_acquire = 0
    for rel, path in files:
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = strip_code(f.read()).split("\n")
        for name, start, end in find_functions(lines):
            body = "\n".join(lines[start : end + 1])
            if name in ALLOW:
                continue
            if name.startswith(("down_", "up_")):
                if "down_" in body:
                    skipped.append(rel + ":" + name)
                continue
            hits, counter = analyze(body, start + 1)
            if counter == 0:
                continue
            n_funcs += 1
            n_acquire += counter
            fails.extend(rel + ":" + h for h in hits)

    if fails:
        print("[FAIL] kernel lock balance guardrail violations:")
        for f in fails:
            print("  - " + f)
        return 1
    print(
        "[OK] kernel lock balance guardrail passed (%d function(s) with down_* in %d file(s), "
        "%d acquire site(s), every return released; %d wrapper(s) skipped)"
        % (n_funcs, len(files), n_acquire, len(skipped))
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
