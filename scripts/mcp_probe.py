#!/usr/bin/env python3
"""mcp_probe.py — 以 stdio 驱动 memko-mcp.exe 做端到端自检

和 device_probe.py 互补：那个直连 wire 看原始帧，这个走用户实际使用的 MCP 层
（initialize → tools/call），能抓「schema 声明了但 session 没转发」「MCP 层参数
收敛错」这类只有经过那一层才暴露的问题。

用法：
  python scripts/mcp_probe.py --exe build/pc/memko-mcp.exe \
      --key-file <wire.key> [--adb adb] [--serial 134d2f8] [--port 34127]

前置：adb forward tcp:34127 tcp:34127 已建立、agentd 在跑。
不传 --key-file 则 config 里 wire_key 为空（仅对无鉴权 agentd 可用）。
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile
import time


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--exe", required=True)
    ap.add_argument("--key-file", default=None)
    ap.add_argument("--adb", default="adb")
    ap.add_argument("--serial", default="")
    ap.add_argument("--port", type=int, default=34127)
    ap.add_argument("--sort", default="")
    a = ap.parse_args()

    key = open(a.key_file, encoding="utf-8").read().strip() if a.key_file else ""
    tmp = tempfile.mkdtemp(prefix="ggmcp-probe-")
    cfg_path = os.path.join(tmp, "config.json")
    cfg = {
        "transport": "stdio",
        "adb": a.adb,
        "serial": a.serial,
        "agent_port": a.port,
        "safe_mode": False,
        "shell_enabled": False,
        "result_cap": 100000,
        "export_dir": os.path.join(tmp, "exports"),
        "max_save_bytes": 268435456,
        "wire_key": key,
    }
    with open(cfg_path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(cfg, f, ensure_ascii=False, indent=2)

    p = subprocess.Popen(
        [a.exe, "--config", cfg_path, "--transport", "stdio"],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
        bufsize=1,
    )

    def send(obj):
        p.stdin.write(json.dumps(obj, ensure_ascii=False) + "\n")
        p.stdin.flush()

    def call(tag, req_id, name, args):
        send(
            {
                "jsonrpc": "2.0",
                "id": req_id,
                "method": "tools/call",
                "params": {"name": name, "arguments": args},
            }
        )
        line = p.stdout.readline()
        text = line.strip()[:400] if line else "(no response)"
        sys.stdout.write("%-14s %s\n" % (tag, text))

    send(
        {
            "jsonrpc": "2.0",
            "id": 1,
            "method": "initialize",
            "params": {
                "protocolVersion": "2024-11-05",
                "capabilities": {},
                "clientInfo": {"name": "probe", "version": "0"},
            },
        }
    )
    line = p.stdout.readline()
    sys.stdout.write("%-14s %s\n" % ("initialize", line.strip()[:220] if line else "(no response)"))
    send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    time.sleep(0.2)

    call("kernel_status", 2, "memko_kernel_status", {})
    call("list_processes", 3, "memko_list_processes", {"filter": a.sort})

    p.stdin.close()
    try:
        p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        p.kill()
    err = p.stderr.read()
    if err.strip():
        sys.stdout.write("stderr: %s\n" % err.strip()[:400])
    return 0


if __name__ == "__main__":
    sys.exit(main())
