#!/usr/bin/env python3
"""export_check.py - verify exported UI functions across the split.

Two checks:

  flip   Compare the t->T flips reported by sym_diff against the expected
         exported list (`expected_exported.json` next to this script). Every
         expected name must flip; no unexpected name may flip.

  names  For each expected exported function, locate its demangled symbol on
         both sides (clone suffix and anonymous-namespace prefix ignored) and
         compare identifier + parameter signature. A-side missing means the
         static function was fully inlined in the single TU (no out-of-line
         symbol); that is recorded, not treated as a rename.

Usage (run from repo root):
  python tests/tools/ui_split/export_check.py flip --symdiff sym_diff.json
      [--expected expected_exported.json]
  python tests/tools/ui_split/export_check.py names --before-exe A.exe
      --after-exe B.exe [--json OUT.json]

Inputs may also be saved nm dumps via --before-nm / --after-nm.

Exit codes: 0 = check passed, 1 = mismatch, 2 = usage/env error.
"""

import argparse
import json
import re
import subprocess
import sys
from pathlib import Path

CLONE = re.compile(r"\s*\[clone[^\]]*\]")
ANON = "(anonymous namespace)::"
ABI_TAG = re.compile(r"\[abi:[^\]]*\]")
IDENT = re.compile(r"(?:anonymous namespace::)?([A-Za-z_]\w*)(?:\[[^\]]*\])?\s*\(")
BASE_IDENT = re.compile(r"([A-Za-z_]\w*)\s*\(")

HERE = Path(__file__).resolve().parent


def strip_clones(name: str) -> str:
    prev = None
    while prev != name:
        prev = name
        name = CLONE.sub("", name)
    return name.strip()


def norm_sig(sig: str) -> str:
    return ABI_TAG.sub("", sig).replace(ANON, "").strip()


def load_nm_text(nm: str, exe: Path) -> str:
    p = subprocess.run(
        [nm, "--defined-only", "-C", str(exe)],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    if p.returncode != 0:
        raise SystemExit(f"nm failed on {exe}: {p.stderr.strip()}")
    return p.stdout


def load_symbols(text: str) -> dict:
    by_name: dict[str, list[tuple[str, str, str]]] = {}
    for line in text.splitlines():
        m = re.match(r"^[0-9a-fA-F]+\s+([A-Za-z])\s+(.*)$", line.strip())
        if not m:
            continue
        letter, name = m.group(1), strip_clones(m.group(2)).strip()
        name = name.replace(ANON, "")
        if "::{lambda" in name:
            continue
        mi = IDENT.search(name)
        if not mi:
            continue
        ident = mi.group(1)
        sig = name[mi.start() :]
        by_name.setdefault(ident, []).append((letter, sig, name))
    return by_name


def is_template_row(name: str) -> bool:
    """std/nlohmann instantiations that appear in t->T are TU-boundary noise."""
    head = name.lstrip()
    return head.startswith("std::") or head.startswith("nlohmann::")


def cmd_flip(args) -> int:
    sym = json.loads(Path(args.symdiff).read_text(encoding="utf-8"))
    exp = json.loads(Path(args.expected).read_text(encoding="utf-8"))
    expected = set(exp["exported"])

    inlined_a: set[str] = set()
    if args.names_json:
        names = json.loads(Path(args.names_json).read_text(encoding="utf-8"))
        inlined_a = {r["name"] for r in names["rows"] if r["status"] == "a_inlined"}

    flipped = []
    template_flips = 0
    for row in sym.get("t_to_T", []):
        if is_template_row(row[0]):
            template_flips += 1
            continue
        m = BASE_IDENT.search(row[0])
        flipped.append(m.group(1) if m else row[0])
    flipped_set = set(flipped)

    not_flipped = sorted(expected - flipped_set)
    not_flipped_inlined = sorted(set(not_flipped) & inlined_a)
    not_flipped_missing = sorted(set(not_flipped) - inlined_a)
    unexpected = sorted(flipped_set - expected)

    print(
        f"[export-flip] expected={len(expected)} flipped={len(flipped_set)} "
        f"template-t->T={template_flips} "
        f"expected-inlined-on-A={len(not_flipped_inlined)} "
        f"expected-not-flipped={len(not_flipped_missing)} "
        f"unexpected-flips={len(unexpected)}"
    )
    for n in not_flipped_inlined:
        print(f"  INLINED-A    {n}  (baseline 单 TU 内联，无独立符号)")
    for n in not_flipped_missing:
        print(f"  NOT-FLIPPED  {n}")
    for n in unexpected:
        print(f"  UNEXPECTED   {n}")
    return 1 if (not_flipped_missing or unexpected) else 0


def cmd_names(args) -> int:
    if args.before_nm:
        a_text = Path(args.before_nm).read_text(encoding="utf-8", errors="replace")
    else:
        a_text = load_nm_text(args.nm, Path(args.before_exe))
    if args.after_nm:
        b_text = Path(args.after_nm).read_text(encoding="utf-8", errors="replace")
    else:
        b_text = load_nm_text(args.nm, Path(args.after_exe))

    A, B = load_symbols(a_text), load_symbols(b_text)
    exp = json.loads(Path(args.expected).read_text(encoding="utf-8"))
    expected = exp["exported"]

    rows = []
    counts = {"identical": 0, "a_inlined": 0, "missing_b": 0, "sig_diff": 0}
    for name in expected:
        a = A.get(name, [])
        b = B.get(name, [])
        if not b:
            status = "missing_b"
            note = "NOT FOUND IN B"
        elif not a:
            status = "a_inlined"
            note = "A 侧无独立符号（基线内联）；B: " + "; ".join(s for _, _, s in b)
        else:
            a_sigs = sorted({norm_sig(s) for _, s, _ in a})
            b_sigs = sorted({norm_sig(s) for _, s, _ in b})
            if a_sigs == b_sigs:
                status = "identical"
                note = " / ".join(b_sigs)
            else:
                status = "sig_diff"
                note = f"A={a_sigs} B={b_sigs}"
        counts[status] += 1
        rows.append(
            {
                "name": name,
                "status": status,
                "note": note,
                "A": [x[2] for x in a],
                "B": [x[2] for x in b],
            }
        )
        print(f"[{status:10}] {name}  {note[:120]}")

    print("\n" + json.dumps(counts, ensure_ascii=False))
    if args.json_out:
        with open(args.json_out, "w", encoding="utf-8", newline="\n") as f:
            json.dump({"counts": counts, "rows": rows}, f, indent=2, ensure_ascii=False)
    bad = counts["missing_b"] + counts["sig_diff"]
    return 1 if bad else 0


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--expected", default=str(HERE / "expected_exported.json"))
    ap.add_argument("--nm", default="nm")
    sub = ap.add_subparsers(dest="cmd", required=True)

    fp = sub.add_parser("flip")
    fp.add_argument("--symdiff", required=True)
    fp.add_argument("--names-json", help="export_check names JSON, excuses inlined-on-A")

    np = sub.add_parser("names")
    np.add_argument("--before-exe", default="build/pc/memko-ui.before.exe")
    np.add_argument("--after-exe", default="build/pc/memko-ui.exe")
    np.add_argument("--before-nm")
    np.add_argument("--after-nm")
    np.add_argument("--json", dest="json_out")

    args = ap.parse_args(argv)
    if args.cmd == "flip":
        return cmd_flip(args)
    return cmd_names(args)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
