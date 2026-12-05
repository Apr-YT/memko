#!/usr/bin/env python3
"""check_key_plaintext.py — 仓库里不得出现驱动节点 key 的明文

为什么要有：驱动 key 从编译期常量改成了运行期 insmod 参数（2026-11-27 轮换），
任何一处漏改的硬编码、粘进文档的 "/proc/<key>/<key>"、或者「临时调试」留下的
副本，都会让「设备已经换 key」变成假象：轻则探针永远 open failed，重则把凭证
当示例散出去。这条护栏只做一件事 —— 拿真 key 去扫已跟踪文件。

key 从哪来（按顺序取，取到即用）：
  1. 环境变量 GG_PROC_MEM_KEY / GG_PROC_BP_KEY
  2. configs/agentd.local.conf（deploy.ps1 在 PC 侧留的副本，已 gitignore）
两者都没有 → 退出码 2 = SKIP，run_tests.bat 打印 [SKIP]。
**不能**降级成 PASS：「查不了」和「查了没问题」不是一回事。

本脚本里绝不写 key：只有「读真值」和「grep 仓库」两段逻辑。打印命中时只给
前 4 个十六进制字符，够定位、不构成凭证。

用法: python check_key_plaintext.py <gg-root>
退出码: 0=未命中, 1=命中 / git 不可用, 2=没有 key 可查(SKIP)
"""

import os
import subprocess
import sys

ENV_KEYS = ("GG_PROC_MEM_KEY", "GG_PROC_BP_KEY")
CONF_REL = os.path.join("configs", "agentd.local.conf")
# 当前键名在前，两代旧名在后：48f41cb 把 RWPROC_* 迁到 NK_*，本脚本没跟改，
# 于是配置换成新名后 load_keys 一条都匹配不上，护栏静默降级成 SKIP。
CONF_NAMES = ("NK_MEM", "NK_BRK", "RWPROC_MEM_KEY", "RWPROC_BP_KEY", "GG_MEM_KEY", "GG_BRK_KEY")
MIN_LEN = 16


def load_keys(root):
    """返回 [(来源名, key)]；env 优先，其次本地配置。"""
    keys = []
    for name in ENV_KEYS:
        v = (os.environ.get(name) or "").strip()
        if len(v) >= MIN_LEN:
            keys.append((name, v))
    if not keys:
        path = os.path.join(root, CONF_REL)
        if os.path.isfile(path):
            with open(path, "r", encoding="ascii", errors="replace") as f:
                for line in f:
                    line = line.strip()
                    for name in CONF_NAMES:
                        if line.startswith(name + "="):
                            v = line.split("=", 1)[1].strip()
                            if len(v) >= MIN_LEN:
                                keys.append((name, v))
    return keys


def tracked_files(root):
    out = subprocess.run(["git", "-C", root, "ls-files", "-z"], capture_output=True)
    if out.returncode != 0:
        return None
    return [p for p in out.stdout.split(b"\0") if p]


def main():
    if len(sys.argv) > 1:
        root = os.path.abspath(sys.argv[1])
    else:
        root = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

    keys = load_keys(root)
    if not keys:
        print(
            "SKIP: no driver key available (set GG_PROC_MEM_KEY/GG_PROC_BP_KEY "
            "or write %s)" % CONF_REL
        )
        return 2

    files = tracked_files(root)
    if files is None:
        print("FAIL: git ls-files failed (not a git work tree?)")
        return 1

    hits = []
    scanned = 0
    for rel_b in files:
        rel = rel_b.decode("utf-8", "replace")
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            continue
        try:
            with open(path, "rb") as f:
                data = f.read()
        except OSError:
            continue
        scanned += 1
        low = data.lower()
        for name, key in keys:
            kb = key.lower().encode("ascii", "ignore")
            if not kb or kb not in low:
                continue
            # 二进制也照扫：key 若被编进 .ko 同样是泄漏，只是行号按 \n 计数。
            for idx, line in enumerate(data.replace(b"\r\n", b"\n").split(b"\n"), 1):
                if kb in line.lower():
                    hits.append((rel, idx, name, key))

    if hits:
        for rel, line, name, key in hits:
            print("FAIL: %s:%d contains %s (%s...)" % (rel, line, name, key[:4]))
        print("tracked files scanned: %d, hits: %d" % (scanned, len(hits)))
        return 1

    print("OK: %d tracked files scanned, %d key(s) absent in plaintext" % (scanned, len(keys)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
