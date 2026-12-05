#!/usr/bin/env python3
"""device_probe.py — 不经 MCP 的 wire 直连自检工具

用途：在不开 memko-mcp.exe 的情况下，直接从 PC 验证「adb forward → memko-agentd →
KO 驱动」整条链。适合部署后冒烟、CI 之外的现场排查、以及写论文/记录时的取数。

为什么要单独一个：MCP 那层会做参数收敛与会话管理，某些失败（驱动返回 0 字节、
分片中断、页面不可写）在 MCP 层只体现为一个错误码。这里直连能看到原始帧与
原始字段。

用法：
  python scripts/device_probe.py --key-file <wire.key> ping
  python scripts/device_probe.py --key-file <wire.key> info
  python scripts/device_probe.py --key-file <wire.key> ls --filter system
  ... attach <pid> / read <addr> [--len N] / dump <addr> --len N [--out F]
  ... results [--limit N] / disasm <addr> / resolve <addr> / ptrscan <addr> [--lookback N]
  ... chain <addr> [--depth N] / freeze <addr> <value> / unfreeze [addr] / watch set|poll|clear
  ... 全局 --attach <pid> 会在子命令前先 attach（会话是 per-connection 的）

前置：设备上 agentd 在跑，且 `adb forward tcp:34127 tcp:34127` 已建立。
密钥：设备 /data/adb/memko/wire.key（root 读）；不传则不带 key（agentd 无鉴权时才通）。
"""

import argparse
import json
import socket
import struct
import sys

MAGIC = 0x47474D43  # "GGMC"
VER = 1
REQ, RESP, ERR, EVENT, ENC, MORE = 0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0020
XOR_SEED = 0xA5
HDR = "<IHHIII"

# wire_protocol.h 的枚举顺序（PING 显式 =1，其余顺序递增）
CMD = {
    "PING": 1,
    "SELF_TEST": 2,
    "LIST_PROCESSES": 3,
    "ATTACH": 4,
    "DETACH": 5,
    "TARGET_INFO": 6,
    "MODULE_LIST": 7,
    "SEARCH": 8,
    "SEARCH_UNKNOWN_INIT": 9,
    "SEARCH_REFINE": 10,
    "SEARCH_RANGE": 11,
    "RESULT_COUNT": 12,
    "GET_RESULTS": 13,
    "CLEAR_RESULTS": 14,
    "READ": 15,
    "READ_BYTES": 16,
    "HEX_DUMP": 17,
    "WRITE": 18,
    "SET_RESULTS": 19,
    "FREEZE": 20,
    "UNFREEZE": 21,
    "MODULE_BASE": 22,
    "CALC_OFFSET": 23,
    "POINTER_SCAN": 24,
    "PAUSE": 25,
    "RESUME": 26,
    "KERNEL_STATUS": 27,
    "DEVICE_INFO": 31,
    "WATCH": 32,
    "DISASSEMBLE": 33,
    "VIEW_MEMORY": 34,
    "RESOLVE_SYMBOL": 35,
    "POINTER_CHAIN": 36,
    "AUTH": 42,
}


def xor_payload(buf: bytearray) -> bytearray:
    for i in range(len(buf)):
        buf[i] ^= (XOR_SEED + i) & 0xFF
    return buf


class Client:
    def __init__(self, host, port, timeout):
        self.s = socket.create_connection((host, port), timeout=timeout)
        self.s.settimeout(timeout)
        self.seq = 0
        self.enc = False

    def _recv_exact(self, n):
        buf = b""
        while len(buf) < n:
            chunk = self.s.recv(n - len(buf))
            if not chunk:
                raise RuntimeError("peer closed after %d/%d bytes" % (len(buf), n))
            buf += chunk
        return buf

    def call(self, name, params=None):
        cmd = CMD[name] if isinstance(name, str) else name
        self.seq += 1
        body = json.dumps({"p": params or {}}, separators=(",", ":")).encode()
        flags = REQ
        if self.enc:
            body = bytes(xor_payload(bytearray(body)))
            flags |= ENC
        self.s.sendall(struct.pack(HDR, MAGIC, VER, cmd, self.seq, flags, len(body)) + body)

        while True:
            magic, ver, rcmd, seq, rflags, plen = struct.unpack(HDR, self._recv_exact(20))
            if magic != MAGIC or ver != VER:
                raise RuntimeError("bad header magic=0x%x ver=%d" % (magic, ver))
            payload = self._recv_exact(plen)
            if rflags & ENC:
                payload = bytes(xor_payload(bytearray(payload)))
                self.enc = True
            if rflags & EVENT:  # 事件帧不占 seq，跳过继续等响应
                continue
            if seq != self.seq:
                continue
            if rflags & MORE:
                # 分片：同 seq / cmd / RESP，最后一片不带 MORE。
                # 不处理的话大响应（如 TARGET_INFO：system_server 有 10193 个映射，
                # 响应 >1MiB）会在 JSON 解析处报 "Unterminated string"。
                parts = bytearray(payload)
                while True:
                    m2, v2, c2, s2, f2, l2 = struct.unpack(HDR, self._recv_exact(20))
                    if m2 != MAGIC or v2 != VER:
                        raise RuntimeError("bad fragment header")
                    piece = self._recv_exact(l2)
                    if f2 & ENC:
                        piece = bytes(xor_payload(bytearray(piece)))
                    if s2 != seq or c2 != rcmd or not (f2 & RESP):
                        raise RuntimeError(
                            "fragment out of order (seq %d/%d cmd %d/%d)" % (s2, seq, c2, rcmd)
                        )
                    parts += piece
                    if not (f2 & MORE):
                        break
                payload = bytes(parts)
            return json.loads(payload.decode("utf-8", "replace"))


def emit(tag, obj):
    sys.stdout.write("%-22s %s\n" % (tag, json.dumps(obj, ensure_ascii=False)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=34127)
    ap.add_argument("--timeout", type=float, default=120.0)
    ap.add_argument("--key-file", default=None)
    ap.add_argument("--attach", type=int, default=None, help="先 attach 该 pid 再做子命令")
    sub = ap.add_subparsers(dest="op", required=True)

    sub.add_parser("ping")
    sub.add_parser("info")
    p = sub.add_parser("ls")
    p.add_argument("--filter", default="")
    p = sub.add_parser("attach")
    p.add_argument("pid", type=int)
    p = sub.add_parser("read")
    p.add_argument("addr")
    p.add_argument("--len", type=int, default=16)
    p = sub.add_parser("search")
    p.add_argument("value")
    p.add_argument("--type", default="dword")
    p.add_argument("--region", default="anonymous")
    p = sub.add_parser("results")
    p.add_argument("--limit", type=int, default=5)
    p = sub.add_parser("disasm")
    p.add_argument("addr")
    p.add_argument("--len", type=int, default=32)
    p = sub.add_parser("resolve")
    p.add_argument("addr")
    p = sub.add_parser("dump")
    p.add_argument("addr")
    p.add_argument("--len", type=int, default=256)
    p.add_argument("--out", default=None)
    p = sub.add_parser("ptrscan")
    p.add_argument("addr")
    p.add_argument("--lookback", type=int, default=0)
    p = sub.add_parser("chain")
    p.add_argument("addr")
    p.add_argument("--depth", type=int, default=4)
    p = sub.add_parser("freeze")
    p.add_argument("addr")
    p.add_argument("value")
    p.add_argument("--type", default="dword")
    p = sub.add_parser("unfreeze")
    p.add_argument("addr", nargs="?", default=None)
    p = sub.add_parser("watch")
    p.add_argument("subop", choices=["set", "poll", "clear"])
    p.add_argument("addr", nargs="?", default=None)

    a = ap.parse_args()
    c = Client(a.host, a.port, a.timeout)

    key = None
    if a.key_file:
        key = open(a.key_file, encoding="utf-8").read().strip()
    if key:
        emit("AUTH", c.call("AUTH", {"key": key, "frag": 1}))
    if a.attach:
        emit("ATTACH", c.call("ATTACH", {"pid": a.attach}))

    if a.op == "ping":
        emit("PING", c.call("PING"))
    elif a.op == "info":
        emit("DEVICE_INFO", c.call("DEVICE_INFO"))
        emit("KERNEL_STATUS", c.call("KERNEL_STATUS"))
    elif a.op == "ls":
        emit("LIST_PROCESSES", c.call("LIST_PROCESSES", {"filter": a.filter} if a.filter else {}))
    elif a.op == "attach":
        emit("ATTACH", c.call("ATTACH", {"pid": a.pid}))
    elif a.op == "read":
        emit("READ_BYTES", c.call("READ_BYTES", {"addr": a.addr, "len": a.len}))
    elif a.op == "search":
        emit("SEARCH", c.call("SEARCH", {"type": a.type, "value": a.value, "region": a.region}))
        emit("RESULT_COUNT", c.call("RESULT_COUNT"))
    elif a.op == "results":
        emit("GET_RESULTS", c.call("GET_RESULTS", {"offset": 0, "limit": a.limit}))
    elif a.op == "disasm":
        emit("DISASSEMBLE", c.call("DISASSEMBLE", {"addr": a.addr, "length": a.len}))
    elif a.op == "resolve":
        emit("RESOLVE_SYMBOL", c.call("RESOLVE_SYMBOL", {"addr": a.addr}))
    elif a.op == "dump":
        # 分块读：单帧上限 1MiB，驱动单次读也有上限；4096 一块最省事
        done = 0
        chunks = []
        base = int(a.addr, 0)
        while done < a.len:
            n = min(4096, a.len - done)
            body = c.call("READ_BYTES", {"addr": "0x%x" % (base + done), "len": n})
            root = body.get("r", body)
            hx = root.get("hex") or ""
            got = root.get("bytes") or 0
            if got == 0:
                sys.stdout.write(
                    "read stopped at +0x%x: %s\n"
                    % (done, json.dumps(root, ensure_ascii=False)[:160])
                )
                break
            chunks.append(bytes.fromhex(hx))
            done += got
        data = b"".join(chunks)
        sys.stdout.write("DUMP               read 0x%x bytes from %s\n" % (len(data), a.addr))
        if a.out:
            with open(a.out, "wb") as f:
                f.write(data)
            sys.stdout.write("                   written to %s\n" % a.out)
        elif data:
            sys.stdout.write("                   head: %s\n" % data[:32].hex())
    elif a.op == "ptrscan":
        emit("POINTER_SCAN", c.call("POINTER_SCAN", {"addr": a.addr, "lookback": a.lookback}))
    elif a.op == "chain":
        emit("POINTER_CHAIN", c.call("POINTER_CHAIN", {"addr": a.addr, "max_depth": a.depth}))
    elif a.op == "freeze":
        emit("FREEZE", c.call("FREEZE", {"addr": a.addr, "value": a.value, "type": a.type}))
    elif a.op == "unfreeze":
        emit("UNFREEZE", c.call("UNFREEZE", {"addr": a.addr} if a.addr else {}))
    elif a.op == "watch":
        params = {"op": a.subop}
        if a.addr:
            params["addr"] = a.addr
        if a.subop == "set":
            params.update({"type": 1, "len": 4})
        emit("WATCH", c.call("WATCH", params))
    return 0


if __name__ == "__main__":
    sys.exit(main())
