#!/usr/bin/env python3
"""ko_src_fingerprint.py — KO 产物与源码的一致性校验

为什么要有这个脚本：光有 KO 的 sha 证明不了任何事。两份 KO 相同只说明它们
一样，不能说明它对应现在的源码 —— 2026-12-06 实测过改驱动源码不编译直接
deploy，脚本照样打印"磁盘、内存、构建产物三者一致"，因为那三个判据是同一个
文件的三个副本，恒等。

所以需要一个外部真值：源码目录的内容指纹。这个指纹要出现在两处（build 写进
清单、deploy 拿去比对），两处各写一份算法必然漂移，漂移的后果是"该拦没拦"
或"误拦"，两种都难查。因此全部逻辑收在本文件，调用方只给动词。

三种用法，同一套算法：
  <dir>                  打印源码指纹到 stdout
  <dir> --manifest <ko>  写 <ko>.json 清单
  <dir> --verify <ko>    校验 <ko> 与其清单、当前源码是否一致

指纹口径：
  - 目录下**不递归**的 *.c / *.h / *.S，按文件名码点序排序
  - 逐文件算 sha256，再拼 `hash  name\\n` 整体算一次，取前 16 位
  - 换行统一按 LF：build_ko.sh 编译前会 sed 掉 CRLF，Windows 侧读到的可能
    还是 CRLF，不归一化就会出现"同一份源码两个指纹"

比对只比 src_hash，不比 commit。
  commit 是标签，会因无关提交（改文档、改脚本）而变，源码可以一个字没动；
  拿它做判据会把"改了个 README"判成"源码已改"，属于误报。hash 才是内容真值。
  commit 仍写进清单，供人事后归因，不参与判定。

退出码：0=正常/一致，1=不一致，2=参数错误或文件缺失，3=缺少清单
"""

import argparse
import datetime
import hashlib
import json
import os
import subprocess
import sys


def fingerprint(directory):
    """返回目录内容指纹前 16 位；目录不存在返回 None。"""
    if not os.path.isdir(directory):
        return None
    names = sorted(
        n
        for n in os.listdir(directory)
        if n.endswith((".c", ".h", ".S")) and os.path.isfile(os.path.join(directory, n))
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


def sha256_of(path):
    """返回文件的 sha256 十六进制串；文件不存在返回 None。"""
    if not os.path.isfile(path):
        return None
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def commit_of(root):
    """返回仓库短 commit；取不到时返回 'nogit'。"""
    if not root:
        return "nogit"
    try:
        out = subprocess.run(
            ["git", "-C", root, "rev-parse", "--short", "HEAD"],
            capture_output=True,
            text=True,
            timeout=10,
        )
    except (OSError, subprocess.SubprocessError):
        # git 不可用（未安装，或这个目录不是 git 仓库）。manifest 里记为 nogit，
        # 下游 --verify 会看到该字段，不是静默降级。指针来源另有 src_hash。
        return "nogit"
    if out.returncode == 0:
        return out.stdout.strip() or "nogit"
    return "nogit"


def manifest_path(ko_path):
    return ko_path + ".json"


def write_manifest(args):
    fp = fingerprint(args.directory)
    if fp is None:
        sys.stderr.write("目录不存在: %s\n" % args.directory)
        return 2
    ko_sha = sha256_of(args.manifest)
    if ko_sha is None:
        sys.stderr.write("产物不存在: %s\n" % args.manifest)
        return 2

    src_dir = args.directory
    if args.root:
        src_dir = os.path.relpath(src_dir, args.root).replace(os.sep, "/")

    data = {
        "ko": os.path.basename(args.manifest),
        "sha256": ko_sha,
        "src_hash": fp,
        "src_commit": commit_of(args.root),
        "src_dir": src_dir,
        "built_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y%m%dT%H%M%SZ"),
    }
    with open(manifest_path(args.manifest), "w", encoding="utf-8", newline="\n") as f:
        json.dump(data, f, ensure_ascii=False, indent=2, sort_keys=False)
        f.write("\n")
    print("%s  (%s)" % (manifest_path(args.manifest), fp))
    return 0


def verify(args):
    """校验产物与其清单、当前源码是否一致。"""
    ko = args.verify
    mp = manifest_path(ko)
    if not os.path.isfile(mp):
        sys.stderr.write("缺少清单: %s\n" % mp)
        return 3
    try:
        with open(mp, encoding="utf-8") as f:
            m = json.load(f)
    except (OSError, ValueError) as exc:
        sys.stderr.write("清单读取失败: %s (%s)\n" % (mp, exc))
        return 2

    ko_sha = sha256_of(ko)
    if ko_sha is None:
        sys.stderr.write("产物不存在: %s\n" % ko)
        return 2
    if ko_sha != m.get("sha256"):
        sys.stderr.write(
            "产物被替换过: %s\n实际 sha: %s\n清单 sha: %s\n"
            % (os.path.basename(ko), ko_sha[:16], str(m.get("sha256"))[:16])
        )
        return 1

    fp = fingerprint(args.directory)
    if fp is None:
        sys.stderr.write("目录不存在: %s\n" % args.directory)
        return 2
    if fp != m.get("src_hash"):
        sys.stderr.write(
            "源码与产物不符: 产物 %s / 源码 %s\n"
            "产物来自 %s，之后源码有改动。\n" % (m.get("src_hash"), fp, m.get("src_commit"))
        )
        return 1

    print(m.get("src_commit"), fp)
    return 0


def main(argv):
    ap = argparse.ArgumentParser(
        prog="ko_src_fingerprint.py",
        description="KO 源码目录指纹：计算、写清单、校验",
    )
    ap.add_argument("directory", help="驱动源码目录")
    ap.add_argument("--root", metavar="REPO", help="仓库根，用于取 commit 与相对路径")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--manifest", metavar="KO", help="写入 <KO>.json 清单")
    g.add_argument("--verify", metavar="KO", help="校验 <KO> 与清单、当前源码一致")
    args = ap.parse_args(argv[1:])

    if args.manifest:
        return write_manifest(args)
    if args.verify:
        return verify(args)

    fp = fingerprint(args.directory)
    if fp is None:
        sys.stderr.write("目录不存在: %s\n" % args.directory)
        return 2
    print(fp)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
