"""模糊搜索 refine 基准：候选密集（每页都有候选）与候选稀疏（只剩少数页）各测一轮。

复用 bench_mcp 的靶子 / MCP 客户端。靶子静止，所以：
  1. unknown_init            -> 全部 dword 都是候选（每页都有）
  2. refine unchanged x N    -> "密集"耗时：每个候选页都要读
  3. 往靶子里 K 个地址写新值，refine changed -> 只剩 K 个候选（集中在 K 页）
  4. undo -> 候选回到"每页都有"；refine unchanged 的候选数必须一步不少
     （其余页在 3 里没读过、快照是旧的，这一轮只刷新不比较）
  5. 再写 K 个新值，refine changed -> K 个候选；refine unchanged x N -> "稀疏"耗时
输出用英文（cmd/GBK 与 pwsh/UTF-8 两种终端都要能读）。
"""

import json
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bench_mcp as b  # noqa: E402


def tool(c, name, args, timeout=300):
    """调一个工具，返回 (耗时 ms, 解析后的 JSON 或 None, 原始文本)。"""
    t0 = time.time()
    r = c.call("tools/call", {"name": name, "arguments": args}, timeout=timeout)
    ms = (time.time() - t0) * 1000.0
    text = b.result_text(r)
    if b.is_error(r):
        raise RuntimeError("%s -> %s" % (name, text[:160]))
    try:
        obj = json.loads(text)
    except ValueError:
        obj = None
    return ms, obj, text


def count_of(obj):
    """refine/undo 响应用 remaining，精确搜索响应用 count。"""
    if not isinstance(obj, dict):
        return -1
    for key in ("remaining", "count", "elements"):
        if key in obj:
            return int(obj[key])
    return -1


def main(argv):
    mb = int(argv[0]) if argv else 64
    sparse_pages = int(argv[1]) if len(argv) > 1 else 64
    iters = 10
    b.write_cfg()
    err = b.build_target()
    if err:
        print("[fuzzy] target build failed: %s" % err)
        return 2
    b.push_target()
    pid = b.start_target(mb)
    if not pid:
        print("[fuzzy] target failed to start")
        return 2
    c = b.Client()
    rows = []
    try:
        tool(c, "memko_attach", {"pid": pid}, timeout=60)
        ms, obj, text = tool(c, "memko_kernel_status", {}, timeout=60)
        rpc = []
        for _ in range(iters):
            ms, _, _ = tool(c, "memko_kernel_status", {}, timeout=60)
            rpc.append(ms)
        rows.append(("RPC round-trip (kernel_status)", len(rpc), b.pct(rpc, 50), "-"))

        # 找靶子缓冲区地址：先用精确搜索取回填充值的地址。必须放在 unknown_init 之前 ——
        # get_results 会把模糊状态物化成地址数组，之后再 refine 就不是模糊 refine 了。
        _, obj, _ = tool(c, "memko_search", {"value": b.SEARCH_VALUE, "type": "dword"})
        total = count_of(obj)
        _, obj, _ = tool(c, "memko_get_results", {"offset": 0, "limit": 10000})
        items = obj.get("results") or obj.get("items") or obj.get("data") or []
        addrs = [
            int(str(it.get("addr")), 0) for it in items if isinstance(it, dict) and "addr" in it
        ]
        step = max(1, len(addrs) // sparse_pages)
        picked = addrs[::step][:sparse_pages]
        tool(c, "memko_clear_results", {})

        ms, obj, text = tool(c, "memko_search_unknown_init", {"type": "dword"})
        n_init = count_of(obj)
        print("[fuzzy] init %.1f ms count=%d text=%s" % (ms, n_init, text[:200]))
        rows.append(("unknown_init (full read)", 1, ms, n_init))

        def timed(op, n):
            lat, last = [], -1
            for _ in range(n):
                ms, obj, _ = tool(c, "memko_search_refine", {"op": op})
                lat.append(ms)
                last = count_of(obj)
            return lat, last

        lat, n_dense = timed("unchanged", iters)
        rows.append(
            ("refine unchanged, candidates on every page", len(lat), b.pct(lat, 50), n_dense)
        )

        def write_picked(base):
            for i, a in enumerate(picked):
                tool(c, "memko_write", {"addr": hex(a), "value": hex(base + i), "type": "dword"})

        write_picked(0x5A000000)
        lat, n_sparse = timed("changed", 1)
        print("[fuzzy] refine changed -> %d (wrote %d addresses)" % (n_sparse, len(picked)))
        if n_sparse != len(picked):
            print(
                "[fuzzy] WARN: expected %d candidates after change, got %d"
                % (len(picked), n_sparse)
            )

        # 撤销：候选回到"每页都有"的状态。其余页在上一轮 changed 里没被读过（快照是旧的），
        # 这一轮它们只刷新、不比较 —— 候选数必须一点不少，这正是"过期快照不误删"的真机验证。
        _, obj, _ = tool(c, "memko_search_undo", {})
        n_undo = count_of(obj)
        lat, n_after = timed("unchanged", 3)
        rows.append(
            (
                "after undo: refine unchanged (stale pages refreshed)",
                len(lat),
                b.pct(lat, 50),
                n_after,
            )
        )
        print(
            "[fuzzy] undo -> %d; dense count %d; stale round kept exactly that: %s"
            % (n_undo, n_dense, n_undo == n_dense and n_after == n_dense)
        )

        write_picked(0x5B000000)
        lat, n_sparse = timed("changed", 1)
        lat, keep = timed("unchanged", iters)
        rows.append(
            (
                "refine unchanged, candidates on %d page(s) of %d" % (len(picked), total + 1),
                len(lat),
                b.pct(lat, 50),
                keep,
            )
        )
    finally:
        try:
            tool(c, "memko_detach", {}, timeout=30)
        except Exception as e:  # noqa: BLE001
            print("[fuzzy] WARN: detach: %s" % e)
        c.close()
        b.stop_target(pid)

    print("")
    print("| case | iters | p50 ms | count |")
    print("|---|---|---|---|")
    for name, n, p50, cnt in rows:
        print("| %s | %d | %.2f | %s |" % (name, n, p50, cnt))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
