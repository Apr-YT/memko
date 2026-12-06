#!/usr/bin/env python3
"""bench_mcp.py — 端到端延迟基准

测 PC server -> adb forward -> agentd -> KO 的**整条链**，也就是 AI 实际调一次
工具要等多久。设备侧单个函数的耗时不在本文范围（那是 tests/integration/lat_probe.py）。

测两组不需要 attach 的指标 + 精确搜索。搜索此前是空白（BENCH.md「已知缺口」，
理由是没有稳定靶子），现在由 `tests/bench/target.c` 补上：靶子只依赖 libc，
bench 负责编译、推送、启动、按 pid attach、测完 kill，不留残留进程。

用法:
  python tests/bench/bench_mcp.py [--iters N] [--search-mb 1,10,64] [--no-search] [--out FILE]
  依赖：设备在线 + agentd 在跑 + adb forward 已建立（deploy.ps1 会建）
        + NDK clang（编译靶子用；缺了只跑前两组并明确提示，不静默跳过）

退出码: 0=跑完并有结果, 1=设备不可用, 2=参数/环境错误
"""

import argparse
import json
import os
import queue
import statistics
import subprocess
import sys
import threading
import time

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
EXE = os.path.join(ROOT, "build", "pc", "memko-mcp.exe")
CFG_SRC = os.path.join(ROOT, "configs", "server.json")
CFG_TMP = os.path.join(ROOT, "build", "pc", "_bench.json")

TARGET_SRC = os.path.join(ROOT, "tests", "bench", "target.c")
TARGET_BIN = os.path.join(ROOT, "build", "native", "target")
TARGET_DEV = "/data/local/tmp/ggmcp/target"
NDK_CC = os.environ.get(
    "GG_NDK_CC",
    r"D:\Kiln\android-ndk-r30\toolchains\llvm\prebuilt\windows-x86_64\bin"
    r"\aarch64-linux-android28-clang.cmd",
)

# (工具名, 说明, 迭代次数默认值)
# 输出用英文：这个脚本会被 cmd（GBK）和 pwsh（UTF-8）两种终端调用，中文表头
# 在其中一边必然乱码。给人读的中文版在 docs/engineering/BENCH.md。
CASES = (
    ("memko_kernel_status", "driver round-trip (KO self-test each call)", 100),
    ("memko_list_processes", "process enum (reads /proc, no attach)", 20),
)

SEARCH_MBS = (1, 10, 64)
SEARCH_ITERS = 10
# target.c 每页写一个 0x12345678，命中数应等于页数减 1（内存中点那一页被唯一值覆盖）。
# 少于期望值说明有页没被扫到 —— 最可能是设备内存紧张时页被 zram 换出，pagemap 判
# absent 后搜索直接跳过，且 degraded 仍为 false（静默漏读）。
SEARCH_VALUE = "0x12345678"
SEARCH_TYPE = "dword"


def write_cfg():
    with open(CFG_SRC, "r", encoding="utf-8") as f:
        cfg = json.load(f)
    cfg["transport"] = "stdio"
    os.makedirs(os.path.dirname(CFG_TMP), exist_ok=True)
    with open(CFG_TMP, "w", encoding="utf-8", newline="\n") as f:
        json.dump(cfg, f, ensure_ascii=False)


def adb(args, timeout=60):
    """跑一条 adb，返回 (rc, stdout)。调用方必须自己判 rc，不静默忽略。"""
    p = subprocess.run(
        ["adb"] + args,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )
    return p.returncode, p.stdout


def build_target():
    """NDK 编译靶子。返回空串表示成功，否则返回原因。"""
    if not os.path.isfile(NDK_CC):
        return "NDK clang not found: %s" % NDK_CC
    os.makedirs(os.path.dirname(TARGET_BIN), exist_ok=True)
    cmd = '"%s" -O2 -Wall -o "%s" "%s"' % (NDK_CC, TARGET_BIN, TARGET_SRC)
    p = subprocess.run(
        cmd, shell=True, capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    if p.returncode != 0:
        return "compile failed: %s" % (p.stderr or "").strip()[:300]
    return ""


def push_target():
    rc, _ = adb(["shell", "mkdir -p", os.path.dirname(TARGET_DEV)])
    if rc != 0:
        return "mkdir on device failed"
    rc, out = adb(["push", TARGET_BIN, TARGET_DEV])
    if rc != 0:
        return "push failed: %s" % out.strip()[:200]
    rc, _ = adb(["shell", "chmod", "755", TARGET_DEV])
    if rc != 0:
        return "chmod on device failed"
    return ""


def start_target(mb):
    """启动靶子并返回 pid；失败返回 0。先清残留，避免 pidof 拿到旧进程。"""
    rc, _ = adb(["shell", "su", "-c", "pkill -f %s" % TARGET_DEV])
    if rc != 0:
        pass  # 没有残留进程时 pkill 返回非 0，属正常
    rc, _ = adb(
        ["shell", "su", "-c", "setsid nohup %s %d >/dev/null 2>&1 < /dev/null &" % (TARGET_DEV, mb)]
    )
    if rc != 0:
        return 0
    for _ in range(30):
        time.sleep(0.1)
        rc, out = adb(["shell", "su", "-c", "pidof target"])
        if rc == 0 and out.strip():
            return int(out.split()[0])
    return 0


def stop_target(pid):
    if pid > 0:
        rc, _ = adb(["shell", "su", "-c", "kill -9 %d" % pid])
        if rc != 0:
            pass  # 进程已退出时 kill 返回非 0，不影响结果


class Client:
    def __init__(self):
        self.proc = subprocess.Popen(
            [EXE, "--config", CFG_TMP, "--transport", "stdio"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            bufsize=1,
            encoding="utf-8",
            errors="replace",
        )
        self.q = queue.Queue()
        self.err = []
        threading.Thread(target=self._reader, daemon=True).start()
        # stderr 必须持续消费：PIPE 缓冲区只有几十 KB，server 打满就阻塞在 fprintf 上，
        # 整个进程卡死，表现为"调用永不返回"。测试侧最容易犯的错就是这个。
        threading.Thread(target=self._drain_err, daemon=True).start()
        self.seq = 0

    def _drain_err(self):
        for line in self.proc.stderr:
            self.err.append(line.rstrip("\n"))
            if len(self.err) > 4000:
                del self.err[:2000]

    def _reader(self):
        for line in self.proc.stdout:
            self.q.put(line.rstrip("\n"))

    def call(self, method, params=None, timeout=120):
        self.seq += 1
        req = {"jsonrpc": "2.0", "id": self.seq, "method": method}
        if params is not None:
            req["params"] = params
        self.proc.stdin.write(json.dumps(req) + "\n")
        self.proc.stdin.flush()
        deadline = time.time() + timeout
        while True:
            remain = deadline - time.time()
            if remain <= 0:
                raise TimeoutError("no response for %s" % method)
            try:
                line = self.q.get(timeout=remain)
            except queue.Empty:
                raise TimeoutError("no response for %s" % method) from None
            try:
                obj = json.loads(line)
            except ValueError:
                continue  # server 偶发日志混进 stdout，跳过
            if obj.get("id") == self.seq:
                return obj

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    k = min(len(s) - 1, max(0, int(round((p / 100.0) * (len(s) - 1)))))
    return s[k]


def result_text(r):
    res = r.get("result") or {}
    content = res.get("content") or [{}]
    return str(content[0].get("text", ""))


def is_error(r):
    return bool((r.get("result") or {}).get("isError"))


def parse_count(text):
    """从工具结果里取 count；解析不了返回 -1。"""
    try:
        obj = json.loads(text)
    except ValueError:
        return -1
    if isinstance(obj, dict):
        try:
            return int(obj.get("count", -1))
        except (TypeError, ValueError):
            return -1
    return -1


def parse_skip_fields(text):
    """从搜索响应里取 degraded 与两个漏读来源。解析失败一律当"没漏读"。"""
    try:
        obj = json.loads(text)
    except ValueError:
        return False, 0, 0
    if not isinstance(obj, dict):
        return False, 0, 0
    try:
        return (
            bool(obj.get("degraded", False)),
            int(obj.get("pagemap_skipped_bytes", 0) or 0),
            int(obj.get("read_failed_bytes", 0) or 0),
        )
    except (TypeError, ValueError):
        return False, 0, 0


def run_case(c, tool, iters):
    lat = []
    last_err = ""
    ok = 0
    for _ in range(iters):
        t0 = time.time()
        try:
            r = c.call("tools/call", {"name": tool, "arguments": {}})
        except TimeoutError as e:
            last_err = str(e)
            break
        lat.append((time.time() - t0) * 1000.0)
        if not is_error(r):
            ok += 1
        else:
            last_err = result_text(r)[:120]
    return {
        "n": len(lat),
        "ok": ok,
        "p50": pct(lat, 50),
        "p95": pct(lat, 95),
        "max": max(lat) if lat else 0.0,
        "mean": statistics.fmean(lat) if lat else 0.0,
        "err": last_err,
    }


def run_search_case(c, mb, iters):
    """attach 靶子 -> 搜索唯一值 -> 测 N 次。返回 (stats, err)。"""
    pid = start_target(mb)
    if not pid:
        return None, "target failed to start (%d MB)" % mb
    lat = []
    hits = -1
    degraded = False
    pagemap_bytes = 0
    read_failed_bytes = 0
    try:
        r = c.call("tools/call", {"name": "memko_attach", "arguments": {"pid": pid}}, timeout=60)
        if is_error(r):
            return None, "attach: %s" % result_text(r)[:120]
        r = c.call(
            "tools/call",
            {"name": "memko_search", "arguments": {"value": SEARCH_VALUE, "type": SEARCH_TYPE}},
            timeout=300,
        )
        if is_error(r):
            return None, "search: %s" % result_text(r)[:120]
        hits = parse_count(result_text(r))
        degraded, pagemap_bytes, read_failed_bytes = parse_skip_fields(result_text(r))
        expect = mb * 256 - 1  # 每页一个填充值，内存中点那页被唯一值覆盖
        if hits != expect:
            # 命中数少于页数说明有页没被扫到。原因可能是页被换出（pagemap 判
            # absent）或驱动读失败，两者都已在响应里分字段给出，不再靠猜。
            print(
                "[bench] NOTE: %d MB hits=%d expected=%d degraded=%s "
                "pagemap=%d read_failed=%d"
                % (mb, hits, expect, degraded, pagemap_bytes, read_failed_bytes),
                file=sys.stderr,
            )
        for _ in range(iters):
            t0 = time.time()
            r = c.call(
                "tools/call",
                {"name": "memko_search", "arguments": {"value": SEARCH_VALUE, "type": SEARCH_TYPE}},
                timeout=300,
            )
            lat.append((time.time() - t0) * 1000.0)
            if is_error(r):
                return None, "search: %s" % result_text(r)[:120]
    except TimeoutError as e:
        return None, str(e)
    finally:
        try:
            c.call("tools/call", {"name": "memko_detach", "arguments": {}}, timeout=30)
        except TimeoutError:
            # 会话已坏时 detach 也会超时；真原因已记在返回值里，这里只保证靶子
            # 一定被 kill，不能让它盖掉真正的失败原因。打一行留痕，不静默。
            print("[bench] WARN: detach timed out, killing target anyway", file=sys.stderr)
        stop_target(pid)
    return {
        "n": len(lat),
        "ok": len(lat),
        "p50": pct(lat, 50),
        "p95": pct(lat, 95),
        "max": max(lat) if lat else 0.0,
        "mean": statistics.fmean(lat) if lat else 0.0,
        "hits": hits,
        "expect": expect,
        "degraded": degraded,
        "pagemap_bytes": pagemap_bytes,
        "read_failed_bytes": read_failed_bytes,
        "err": "",
    }, ""


def main(argv):
    ap = argparse.ArgumentParser()
    ap.add_argument("--iters", type=int, default=0, help="覆盖默认迭代次数")
    ap.add_argument(
        "--search-mb",
        default=",".join(str(x) for x in SEARCH_MBS),
        help="搜索基准的靶子大小（MB，逗号分隔）",
    )
    ap.add_argument("--no-search", action="store_true", help="跳过搜索基准")
    ap.add_argument("--out", default="", help="把 Markdown 结果写到文件")
    args = ap.parse_args(argv[1:])

    if not os.path.isfile(EXE):
        print("[bench] FAIL: missing %s - run scripts\\build_pc.bat first" % EXE, file=sys.stderr)
        return 2
    if not os.path.isfile(CFG_SRC):
        print("[bench] FAIL: no configs/server.json - run deploy.ps1 first", file=sys.stderr)
        return 2

    search_mbs = []
    if not args.no_search:
        for part in args.search_mb.split(","):
            part = part.strip()
            if not part:
                continue
            try:
                mb = int(part)
            except ValueError:
                print("[bench] FAIL: --search-mb wants integers, got %r" % part, file=sys.stderr)
                return 2
            if mb < 1:
                print("[bench] FAIL: --search-mb must be >= 1", file=sys.stderr)
                return 2
            search_mbs.append(mb)

    target_err = ""
    if search_mbs:
        target_err = build_target()
        if not target_err:
            target_err = push_target()

    write_cfg()
    c = Client()
    lines = []
    try:
        c.call(
            "initialize",
            {
                "protocolVersion": "2024-11-05",
                "capabilities": {},
                "clientInfo": {"name": "bench", "version": "0"},
            },
            timeout=20,
        )
        c.proc.stdin.write(
            json.dumps({"jsonrpc": "2.0", "method": "notifications/initialized"}) + "\n"
        )
        c.proc.stdin.flush()

        # 预热一次：第一次调用含建连 + adb forward，不该算进取样
        try:
            c.call("tools/call", {"name": "memko_kernel_status", "arguments": {}}, timeout=60)
        except TimeoutError:
            print(
                "[bench] FAIL: 设备不可用（预热超时）——检查 adb devices / agentd",
                file=sys.stderr,
            )
            return 1

        # 设备内存状态：搜索按 pagemap 跳过 absent 页，内存紧张时靶子页被 zram
        # 换出会直接表现为命中数变少。把数字打出来，读表的人才知道该不该信。
        rc, meminfo = adb(["shell", "cat", "/proc/meminfo"])
        if rc == 0:
            for ln in meminfo.splitlines():
                if ln.startswith(("MemFree:", "MemAvailable:", "SwapFree:")):
                    print("[bench] device %s" % ln.strip(), file=sys.stderr)

        lines.append("| tool | measures | n | ok | p50 | p95 | max | note |")
        lines.append("|---|---|---:|---:|---:|---:|---:|---|")
        for tool, desc, default_iters in CASES:
            iters = args.iters if args.iters > 0 else default_iters
            r = run_case(c, tool, iters)
            note = r["err"] if r["err"] else ""
            lines.append(
                "| `%s` | %s | %d | %d | %.1f ms | %.1f ms | %.1f ms | %s |"
                % (tool, desc, r["n"], r["ok"], r["p50"], r["p95"], r["max"], note)
            )

        if search_mbs and target_err:
            lines.append(
                "| `memko_search` | exact search (skipped) | 0 | 0 | - | - | - | %s |"
                % target_err.replace("|", "/")
            )
        elif search_mbs:
            iters = args.iters if args.iters > 0 else SEARCH_ITERS
            for mb in search_mbs:
                st, err = run_search_case(c, mb, iters)
                if st is None:
                    lines.append(
                        "| `memko_search` | exact search %d MB | 0 | 0 | - | - | - | %s |"
                        % (mb, err.replace("|", "/"))
                    )
                    continue
                parts = ["hits=%d/%d" % (st["hits"], st["expect"])]
                if st["degraded"]:
                    parts.append("degraded")
                if st["pagemap_bytes"]:
                    parts.append("pagemap=%d" % st["pagemap_bytes"])
                if st["read_failed_bytes"]:
                    parts.append("read_failed=%d" % st["read_failed_bytes"])
                note = " ".join(parts)
                lines.append(
                    "| `memko_search` | exact search %d MB | %d | %d "
                    "| %.1f ms | %.1f ms | %.1f ms | %s |"
                    % (mb, st["n"], st["ok"], st["p50"], st["p95"], st["max"], note)
                )
    finally:
        c.close()

    out = "\n".join(lines)
    print(out)
    if args.out:
        with open(args.out, "w", encoding="utf-8", newline="\n") as f:
            f.write(out + "\n")
        print("\n[bench] results written to %s" % args.out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
