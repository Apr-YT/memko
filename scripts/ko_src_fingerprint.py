#!/usr/bin/env python3
"""ko_src_fingerprint.py — 计算 KO 源码树指纹，输出一行 `commit+hash`

为什么要单独一个脚本：这个值要出现在三个地方——编进 .ko 的字符串、
build_ko.sh 的日志、deploy.ps1 的断言。三处各写一份算法必然漂移，
而漂移的后果是"部署被拦下"或"该拦没拦"，两种都难查。所以只留一份实现。

hash 的口径：
  - 目录下**不递归**的 *.c / *.h / *.S，按文件名码点序排序
  - 逐文件算 sha256，再拼 `hash  name\\n` 整体算一次
  - 取前 16 位
  - 换行统一按 LF：build_ko.sh 在编译前会 sed 掉 CRLF，Windows 侧读到的
    可能还是 CRLF，不归一化就会出现"同一份源码两个指纹"

用法: koji_src_fingerprint.py <驱动源码目录> [--with-commit <仓库根>]
退出码: 0=正常, 2=目录不存在
"""
import hashlib
import os
import subprocess
import sys


def fingerprint(directory):
    if not os.path.isdir(directory):
        return None
    names = sorted(
        n for n in os.listdir(directory)
        if n.endswith((".c", ".h", ".S"))
        and os.path.isfile(os.path.join(directory, n))
    )
    outer = hashlib.sha256()
    for name in names:
        with open(os.path.join(directory, name), "rb") as f:
            body = f.read()
        # CRLF → LF：sed 在 WSL 侧做过一次，Windows 侧可能又是 CRLF。
        body = body.replace(b"\r\n", b"\n")
        inner = hashlib.sha256(body).hexdigest()
        outer.update(inner.encode("ascii"))
        outer.update(b"  " + name.encode("utf-8") + b"\n")
    return outer.hexdigest()[:16]


def commit_of(root):
    try:
        out = subprocess.run(
            ["git", "-C", root, "rev-parse", "--short", "HEAD"],
            capture_output=True, text=True, timeout=10,
        )
        if out.returncode == 0:
            return out.stdout.strip() or "nogit"
    except (OSError, subprocess.SubprocessError):
        pass
    return "nogit"


def main(argv):
    if len(argv) < 2:
        sys.stderr.write("用法: ko_src_fingerprint.py <驱动源码目录> [--with-commit <仓库根>]\n")
        return 2
    directory = argv[1]
    fp = fingerprint(directory)
    if fp is None:
        sys.stderr.write("目录不存在: %s\n" % directory)
        return 2

    commit = None
    if len(argv) >= 4 and argv[2] == "--with-commit":
        commit = commit_of(argv[3])

    print("%s+%s" % (commit, fp) if commit else fp)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
