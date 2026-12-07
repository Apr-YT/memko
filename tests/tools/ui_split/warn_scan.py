#!/usr/bin/env python3
"""warn_scan.py - collect -Wall warnings per TU and compare warning multisets.

Recompiles the UI translation units with `-c -O2 -std=c++17 -Wall` (the shipped
build_ui.bat suppresses warnings with `-w`; this scan deliberately re-enables
them) and reduces each warning to the text after `warning:` (message plus its
`[-Wflag]` tail). File/line/column are dropped before multiset comparison.

Usage (run from repo root):
  python tests/tools/ui_split/warn_scan.py scan [--root .] [--json OUT.json]
  python tests/tools/ui_split/warn_scan.py diff A.json B.json [--json OUT.json]

Exit codes: 0 = warning multisets match, 1 = differ, 2 = usage/env error.
Object files go to the system temp dir; nothing is written inside the repo.
"""

import argparse
import json
import re
import subprocess
import sys
import tempfile
from collections import Counter
from pathlib import Path

WARN = re.compile(r"^(.*):(\d+):(\d+):\s*warning:\s*(.*)$")
INCLUDES = ["third_party", "shared", "server", "third_party/imgui", "third_party/imgui/backends"]


def scan(root: Path, cxx: str, files=None):
    if files is None:
        files = sorted((root / "ui").glob("*.cpp"))
    else:
        files = [Path(f) for f in files]
    counter: Counter = Counter()
    per_file: dict = {}
    with tempfile.TemporaryDirectory() as td:
        for f in files:
            cmd = [cxx, "-c", "-O2", "-std=c++17", "-Wall"]
            for inc in INCLUDES:
                cmd += ["-I", str(root / inc)]
            cmd += [str(f), "-o", str(Path(td) / (f.stem + ".o"))]
            p = subprocess.run(
                cmd, capture_output=True, text=True, encoding="utf-8", errors="replace"
            )
            warns = []
            for line in (p.stderr or "").splitlines():
                m = WARN.match(line.strip())
                if m:
                    msg = m.group(4).strip()
                    counter[msg] += 1
                    warns.append(msg)
            rel = str(f.relative_to(root)) if f.is_absolute() else str(f)
            per_file[rel] = {"rc": p.returncode, "warnings": warns}
    return counter, per_file


def write_json(path: str, payload: dict) -> None:
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(payload, f, indent=2, ensure_ascii=False)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--cxx", default="g++")
    sub = ap.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("scan")
    sp.add_argument("--root", default=".")
    sp.add_argument("--files", nargs="*")
    sp.add_argument("--json", dest="json_out")

    dp = sub.add_parser("diff")
    dp.add_argument("before")
    dp.add_argument("after")
    dp.add_argument("--json", dest="json_out")

    args = ap.parse_args(argv)

    if args.cmd == "scan":
        root = Path(args.root).resolve()
        counter, per_file = scan(root, args.cxx, args.files)
        payload = {
            "count": sum(counter.values()),
            "by_message": dict(counter),
            "per_file": per_file,
        }
        if args.json_out:
            write_json(args.json_out, payload)
        print(f"[warn-scan] {sum(counter.values())} warnings, {len(counter)} distinct")
        for msg, n in counter.items():
            print(f"  x{n}  {msg}")
        return 0

    a = json.loads(Path(args.before).read_text(encoding="utf-8"))
    b = json.loads(Path(args.after).read_text(encoding="utf-8"))
    ca, cb = Counter(a["by_message"]), Counter(b["by_message"])
    only_a = ca - cb
    only_b = cb - ca
    print(
        f"[warn-diff] before={sum(ca.values())} after={sum(cb.values())} "
        f"only_before={sum(only_a.values())} only_after={sum(only_b.values())}"
    )
    for msg, n in sorted(only_a.items()):
        print(f"  BEFORE x{n}  {msg}")
    for msg, n in sorted(only_b.items()):
        print(f"  AFTER  x{n}  {msg}")
    if args.json_out:
        write_json(args.json_out, {"only_before": dict(only_a), "only_after": dict(only_b)})
    return 1 if (only_a or only_b) else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
