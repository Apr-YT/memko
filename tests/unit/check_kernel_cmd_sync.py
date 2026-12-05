#!/usr/bin/env python3
"""check_kernel_cmd_sync.py — 驱动命令码三方同步护栏

背景（2026-11-27）：驱动命令码在三个地方各写一份，靠人手对齐：
  1) ko/ 头文件的 enum（驱动侧「声明」，rw_driver.h / brk_driver.h）
  2) ko/ .c 的 switch case（驱动侧「实现」）
  3) agentd/driver.h 的 enum（客户端侧，MC_* / BC_*）

历史上吃过的亏：hwbp 模块首项从 0 起、agentd 从 1 起发，cmd=1 被当成 CLOSE_PROCESS，
put_pid((struct pid*)1) 解引用野指针直接崩内核（见 brk_driver.h 顶部注释）。
这种错在编译期完全看不出来 —— 只有把三份编号摆在一起比才能发现。

规则：
  ERR  驱动声明了、agentd 没定义（客户端没法发，或更糟：同号发出去落到别的命令）
  ERR  agentd 定义了、驱动没有（对着一个不存在的命令发，行为取决于驱动的 default 分支）
  ERR  同号不同名（编号漂移）
  ERR  驱动声明了但 .c 里没有 case（声明了没实现）
  WARN agentd 定义了但全仓没有任何调用点（只扫 .c/.h/.cpp，排除定义所在的 driver.h）

例外：KNOWN_DIVERGENCES 里逐条写明的已知分叉不算 ERR，按 NOTE 打印。
新增例外必须有理由 —— 那意味着「两边编号确实对不上」，是隐患不是常态。

关于 shared/：shared/wire_protocol.h 只有 wire 层的 GGCMD_*（PC↔agentd 帧命令），
与驱动命令码是两套完全独立的编号，不参与本护栏；驱动侧的第三条腿改用 .c 的
case 分发（见上 2）。wire 层的一致性由 check_dispatch_consistency.py 负责。

用法: python check_kernel_cmd_sync.py <gg-root>
退出码: 0=通过（可能有 WARN）, 1=有 ERR, 2=参数/IO 错误
"""

import os
import re
import sys

KO_REL = "ko"
AGENTD_HDR = os.path.join("agentd", "driver.h")

MODULES = (
    # (标签, 驱动头文件, 驱动实现, agentd 前缀)
    (
        "mem",
        os.path.join(KO_REL, "rw-driver", "rw_driver.h"),
        os.path.join(KO_REL, "rw-driver", "rw_driver.c"),
        "MC_",
    ),
    (
        "bp",
        os.path.join(KO_REL, "brk-driver", "brk_driver.h"),
        os.path.join(KO_REL, "brk-driver", "brk_driver.c"),
        "BC_",
    ),
)

# 已知分叉：key=(模块, 命令号)，value=(驱动名|None, agentd 名|None, 理由)
KNOWN_DIVERGENCES = {}  # 命令号重排后无已知分叉

SCAN_EXT = (".c", ".h", ".cpp")
SKIP_DIRS = {".git", "build", "node_modules", "__pycache__"}


def strip_comments(text):
    """去掉 // 与 /* */ 注释（保留下标位置无关，仅用于枚举解析）。"""
    out = []
    i, n = 0, len(text)
    while i < n:
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
            out.append(" ")
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
        else:
            out.append(text[i])
            i += 1
    return "".join(out)


def parse_enum(text, prefix):
    """解析所有 enum 体，返回 {编号: 名字}，只保留以 prefix 开头的条目。

    支持 `NAME = 5` 与裸 `NAME`（沿用上一个值 +1，C 语义）。重复编号直接覆盖 ——
    真出现重复是驱动自己的 bug，不是本护栏的判据。
    """
    res = {}
    for m in re.finditer(r"\benum\b[^;{]*\{([^{}]*)\}", strip_comments(text), re.S):
        cur = None
        for item in m.group(1).split(","):
            item = item.strip()
            if not item:
                continue
            if "=" in item:
                name, _, num = item.partition("=")
                name, num = name.strip(), num.strip()
                try:
                    cur = int(num, 0)
                except ValueError:
                    continue
            else:
                name = item
                cur = 0 if cur is None else cur + 1
            if name.startswith(prefix):
                res[cur] = name
    return res


def parse_cases(text, prefix):
    """返回实现里出现的命令名集合（`case CMD_X:`）。"""
    return set(re.findall(r"\bcase\s+(" + re.escape(prefix) + r"\w+)\s*:", strip_comments(text)))


def read(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return f.read()


def repo_texts(root, skip_names):
    """收集仓库内所有源码文本（用于调用点扫描），返回 [(相对路径, 文本)]。"""
    out = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fn in filenames:
            if not fn.endswith(SCAN_EXT):
                continue
            full = os.path.join(dirpath, fn)
            if any(full.endswith(s) for s in skip_names):
                continue
            try:
                out.append((os.path.relpath(full, root), read(full)))
            except OSError:
                continue
    return out


def normalize(driver_name, agentd_prefix):
    """MC_ANON_GET_FD / BC_ANON_GET_FD -> ANON_GET_FD"""
    if driver_name and driver_name.startswith(agentd_prefix):
        return driver_name[len(agentd_prefix) :]
    if driver_name and driver_name.startswith(agentd_prefix):
        return driver_name[len(agentd_prefix) :]
    return driver_name


def main():
    if len(sys.argv) < 2:
        print("[check_kernel_cmd_sync] usage: check_kernel_cmd_sync.py <gg-root>", file=sys.stderr)
        return 2
    root = sys.argv[1].rstrip("\\/")

    driver_hdr_path = os.path.join(root, AGENTD_HDR)
    try:
        agentd_text = read(driver_hdr_path)
    except OSError as e:
        print("[check_kernel_cmd_sync] FAIL: 读不到 %s: %s" % (driver_hdr_path, e), file=sys.stderr)
        return 2

    texts = repo_texts(root, skip_names=("agentd\\driver.h", "agentd/driver.h"))

    errs, warns, notes = [], [], []

    for label, hdr_rel, impl_rel, agentd_prefix in MODULES:
        try:
            drv = parse_enum(read(os.path.join(root, hdr_rel)), agentd_prefix)
            impl = parse_cases(read(os.path.join(root, impl_rel)), agentd_prefix)
        except OSError as e:
            print("[check_kernel_cmd_sync] FAIL: %s: %s" % (label, e), file=sys.stderr)
            return 2
        cli = parse_enum(agentd_text, agentd_prefix)

        print(
            "== %s: 驱动 %d 条（实现 %d 条 case）/ agentd %d 条 =="
            % (label, len(drv), len(impl), len(cli))
        )

        # 1) 驱动声明 -> 有没有 case 实现
        for num in sorted(drv):
            name = drv[num]
            if name not in impl:
                errs.append(
                    "%s cmd %d: 驱动头文件声明了 %s，但 .c 里没有 case（声明未实现）"
                    % (label, num, name)
                )

        # 2) 编号逐一比对（两个方向 + 同名检查）
        for num in sorted(set(drv) | set(cli)):
            d_name, c_name = drv.get(num), cli.get(num)
            if (label, num) in KNOWN_DIVERGENCES:
                kd, kc, why = KNOWN_DIVERGENCES[(label, num)]
                if d_name == kd and c_name == kc:
                    notes.append(
                        "%s cmd %d: 驱动 %s / agentd %s —— %s"
                        % (label, num, d_name or "(无)", c_name or "(无)", why)
                    )
                    continue
                errs.append(
                    "%s cmd %d: 已知分叉登记与实际不符（登记 驱动=%s agentd=%s，"
                    "实际 驱动=%s agentd=%s）—— 分叉变了，请重新评估"
                    % (label, num, kd or "-", kc or "-", d_name or "-", c_name or "-")
                )
                continue
            if d_name and not c_name:
                errs.append(
                    "%s cmd %d: 驱动有 %s，agentd 缺常量（客户端无法发这条命令）"
                    % (label, num, d_name)
                )
            elif c_name and not d_name:
                driver_same_num = drv.get(num)
                errs.append(
                    "%s cmd %d: agentd 有 %s，驱动侧没有这个命令号%s"
                    % (
                        label,
                        num,
                        c_name,
                        "（同号驱动命令是 %s）" % driver_same_num if driver_same_num else "",
                    )
                )
            elif normalize(d_name, agentd_prefix) != normalize(c_name, agentd_prefix):
                errs.append(
                    "%s cmd %d: 同号不同名 —— 驱动 %s vs agentd %s" % (label, num, d_name, c_name)
                )

        # 3) agentd 常量 -> 全仓调用点
        for num in sorted(cli):
            name = cli[num]
            hit = any(re.search(r"\b" + re.escape(name) + r"\b", t) for _, t in texts)
            if not hit:
                warns.append("%s cmd %d: %s 全仓无调用点" % (label, num, name))

    if notes:
        print("\n[NOTE] 已知分叉（已在脚本里登记，不计 ERR）：")
        for n in notes:
            print("  - " + n)
    if warns:
        print("\n[WARN] agentd 声明了但全仓没有调用点（不失败，仅供知悉）：")
        for w in warns:
            print("  - " + w)
    if errs:
        print("\n[FAIL] 驱动命令码不同步：")
        for e in errs:
            print("  - " + e)
        return 1

    print("\n[OK] 驱动命令码三方同步（ko/ 头文件 = ko/ 实现 = agentd/driver.h）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
