#!/usr/bin/env python3
"""check_stderr_secrets.py — agentd 不得把密钥变量当参数交给日志/打印函数

背景（2026-12-06 外部审计 H-2）：
    main.c 在没有 --wire-key 时用 fprintf(stderr, "...%s", g_wire_key) 把临时
    握手密钥整串打了出来。stderr 通常被 deploy.ps1 / init 重定向进日志文件，
    而日志文件不是 0600 —— 拿到日志就拿到 key，可以直接 AUTH 调 SHELL / WRITE。
    wire_auth.c 的文件头写着「绝不把密钥值写进日志」，但没有任何东西在守它。

断言：
    agentd/ 下每个 log_msg / printf / fprintf 调用，格式串之后的每个参数都不得
    直接携带密钥变量。允许的只有「取长度/取大小」：strlen(x)、sizeof(x)、sizeof x
    —— 打印 `key %zu chars` 是合法的，打印 `key %s` 不是。

密钥变量（SECRET）：g_wire_key、wire_key_buf、rwproc_key / rwproc_bp_key /
rwproc_mem_key（含 _buf 后缀）、mem_key / bp_key、以及任何以 _key_buf 结尾的名字。
    只放行「不是密钥值」的名字：路径缓冲 wire_key_file_buf、标记 g_wire_key_ephemeral、
    长度常量 GG_WIRE_KEY_BYTES、路径函数 gg_ephemeral_key_path —— 它们本来就不匹配
    SECRET，所以不需要白名单；要新增密钥变量时改 SECRET，不要改调用点。

盲区（有意不做，避免误报）：
    - snprintf / vsnprintf 不算输出点：把 key 拷进自己的结构体（driver.c 的
      rwproc_mem_key）是正常用法。所以「先 snprintf 进缓冲再 log_msg("%s", buf)」
      这条绕路查不出来。
    - send_err / send_ok 发给已鉴权的客户端，不属于日志，不在范围内。

用法: python check_stderr_secrets.py <gg-root>
退出码: 0=通过, 1=违反, 2=参数/IO 错误
"""

import os
import re
import sys

SCAN_DIR = os.path.join("agentd")
SRC_EXT = (".c", ".h")

# 输出点 -> 格式串之前固定参数的个数（流指针 / 缓冲区 / 长度），其后才是可变参数
SINK_FIXED_ARGS = {"log_msg": 1, "printf": 1, "fprintf": 2}
SINK_RE = re.compile(r"\b(" + "|".join(SINK_FIXED_ARGS) + r")\s*\(")

SECRET = re.compile(
    r"\b(?:g_wire_key|wire_key_buf|rwproc_key|rwproc_bp_key|rwproc_mem_key"
    r"|rwproc_key_buf|rwproc_bp_key_buf|rwproc_mem_key_buf|mem_key|bp_key"
    r"|\w+_key_buf)\b"
)
STRLEN = re.compile(r"\bstrlen\s*\(\s*[^()]*\)")
SIZEOF_PAREN = re.compile(r"\bsizeof\s*\(\s*[^()]*\)")
SIZEOF_BARE = re.compile(r"\bsizeof\s+[A-Za-z_]\w*")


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


def split_args(inner):
    """按顶层逗号切分实参；字符串内容已抹空，括号内的逗号不切。"""
    args, depth, cur = [], 0, []
    for c in inner:
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        if c == "," and depth == 0:
            args.append("".join(cur))
            cur = []
        else:
            cur.append(c)
    args.append("".join(cur))
    return args


def secret_in(arg):
    """去掉 strlen()/sizeof() 后，参数里若还有密钥变量则返回变量名。"""
    s = STRLEN.sub("", arg)
    s = SIZEOF_PAREN.sub("", s)
    s = SIZEOF_BARE.sub("", s)
    m = SECRET.search(s)
    return m.group(0) if m else None


def main():
    if len(sys.argv) < 2:
        print("[FAIL] usage: check_stderr_secrets.py <gg-root>", file=sys.stderr)
        return 2
    d = os.path.join(sys.argv[1].rstrip("\\/"), SCAN_DIR)
    if not os.path.isdir(d):
        print("[FAIL] agentd/ not found under " + sys.argv[1], file=sys.stderr)
        return 2

    fails = []
    n_calls = 0
    n_files = 0
    for name in sorted(os.listdir(d)):
        if not name.endswith(SRC_EXT):
            continue
        path = os.path.join(d, name)
        with open(path, encoding="utf-8", errors="replace") as f:
            code = strip_code(f.read())
        n_files += 1
        for m in SINK_RE.finditer(code):
            cp = match_paren(code, m.end() - 1)
            if cp < 0:
                continue
            args = split_args(code[m.end() : cp])
            fixed = SINK_FIXED_ARGS[m.group(1)]
            n_calls += 1
            for arg in args[fixed:]:
                secret = secret_in(arg)
                if secret:
                    line = code.count("\n", 0, m.start()) + 1
                    fails.append(
                        "%s:%d: %s() 的参数直接带密钥变量 %s" % (name, line, m.group(1), secret)
                    )

    if fails:
        print("[FAIL] stderr secrets guardrail violations:")
        for f in fails:
            print("  - agentd/" + f)
        return 1
    print(
        "[OK] stderr secrets guardrail passed (%d log call(s) in %d file(s), "
        "no key variable passed as an argument)" % (n_calls, n_files)
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
