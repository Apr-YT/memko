#!/usr/bin/env python3
"""sym_diff.py - full-set nm symbol comparison between two built exes.

Runs `nm --defined-only -C` (NOT `nm -D`) on each exe and compares every
defined symbol, keeping the demangled name, the nm type letter and the binding.

Binding convention (derived from the nm type letter; nm itself encodes binding
in the letter's case):
  lowercase letter  -> local   (t / b / d / r / s ...)
  uppercase letter  -> global  (T / B / D / R ...)
  w / W / v / V     -> weak    (weak text / weak object)
The raw letter is always preserved in the output; binding is a derived label.

Normalization used only for pairing: `[clone ...]` suffixes are stripped
repeatedly, the `(anonymous namespace)::` prefix and `[abi:...]` tags are
removed. Raw demangled names are kept alongside.

Dedup convention: the primary key is (normalized name, type letter, binding).
The comparison is a multiset: duplicates of the same key keep a multiplicity
count, but set membership is decided per key.

Usage (run from repo root):
  python tests/tools/ui_split/sym_diff.py --before-exe A.exe --after-exe B.exe
      [--json OUT.json] [--md OUT.md] [--nm nm]

Alternatively feed saved nm dumps with --before-nm / --after-nm.

Exit codes: 0 = no unexplained difference, 1 = unexplained symbols remain,
2 = usage/env error.
"""

import argparse
import json
import re
import subprocess
import sys
from collections import Counter
from pathlib import Path

LINE = re.compile(r"^(\S+)\s+([A-Za-z])\s+(.*)$")
CLONE = re.compile(r"\s*\[clone[^\]]*\]\s*$")
SECTION = re.compile(r"^C\.\d+\.\d+$")
COMDAT = re.compile(r"^\.[A-Za-z]+\$")
REFPTR = re.compile(r"^\.rdata?\$\.refptr\.|^\.refptr\.")
ANON = "(anonymous namespace)::"
ABI_TAG = re.compile(r"\[abi:[^\]]*\]")
WEAK = {"w", "W", "v", "V"}


def binding_of(letter: str) -> str:
    if letter in WEAK:
        return "weak"
    if letter.islower():
        return "local"
    if letter.isupper():
        return "global"
    return "other"


def norm_name(name: str) -> str:
    prev = None
    while prev != name:
        prev = name
        name = CLONE.sub("", name).strip()
    name = name.replace(ANON, "")
    name = ABI_TAG.sub("", name).strip()
    return name


def parse_dump(text: str):
    """Return (multiset Counter keyed by (name, letter, binding), raw by key)."""
    counts: Counter = Counter()
    raw: dict[tuple, list[str]] = {}
    raw_lines = 0
    for line in text.splitlines():
        line = line.rstrip()
        if not line:
            continue
        m = LINE.match(line)
        if not m:
            continue
        raw_lines += 1
        letter, name = m.group(2), m.group(3)
        key = (norm_name(name), letter, binding_of(letter))
        counts[key] += 1
        raw.setdefault(key, []).append(name)
    return counts, raw, raw_lines


def run_nm(nm: str, exe: Path) -> str:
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


def load_side(args, side: str):
    dump_path = getattr(args, f"{side}_nm")
    exe_path = getattr(args, f"{side}_exe")
    if dump_path:
        text = Path(dump_path).read_text(encoding="utf-8", errors="replace")
    elif exe_path:
        text = run_nm(args.nm, Path(exe_path))
    else:
        raise SystemExit(f"need --{side}-exe or --{side}-nm")
    return parse_dump(text)


def bucket(raw_name: str) -> str:
    if "[clone" in raw_name:
        return "clone"
    if SECTION.match(raw_name) or COMDAT.match(raw_name) or REFPTR.match(raw_name):
        return "comdat_section"
    if raw_name.startswith("_GLOBAL__sub_I_"):
        return "static_init"
    if raw_name.startswith("__tcf"):
        return "tcf"
    return "unexplained"


def write_json(path: str, payload: dict) -> None:
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(payload, f, indent=2, ensure_ascii=False)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    ap.add_argument("--root", default=".")
    ap.add_argument("--before-exe", default="build/pc/memko-ui.before.exe")
    ap.add_argument("--after-exe", default="build/pc/memko-ui.exe")
    ap.add_argument("--before-nm")
    ap.add_argument("--after-nm")
    ap.add_argument("--nm", default="nm")
    ap.add_argument("--json", dest="json_out")
    ap.add_argument("--md", dest="md_out")
    args = ap.parse_args(argv)

    root = Path(args.root).resolve()
    for attr in ("before_exe", "after_exe"):
        val = getattr(args, attr)
        if val and not Path(val).is_absolute():
            setattr(args, attr, str(root / val))

    A, raw_a, lines_a = load_side(args, "before")
    B, raw_b, lines_b = load_side(args, "after")

    only_before_keys = sorted(set(A) - set(B))
    only_after_keys = sorted(set(B) - set(A))

    # Shared names whose letter/binding changed.
    by_name_a: dict[str, list[tuple]] = {}
    by_name_b: dict[str, list[tuple]] = {}
    for key in A:
        by_name_a.setdefault(key[0], []).append(key)
    for key in B:
        by_name_b.setdefault(key[0], []).append(key)

    changed = []
    for name in sorted(set(by_name_a) & set(by_name_b)):
        a_keys = {(k[1], k[2]) for k in by_name_a[name]}
        b_keys = {(k[1], k[2]) for k in by_name_b[name]}
        if a_keys != b_keys:
            for ak in by_name_a[name]:
                for bk in by_name_b[name]:
                    if ak[1:] != bk[1:]:
                        changed.append((name, ak[1], ak[2], bk[1], bk[2]))

    t_to_T = [r for r in changed if r[1] == "t" and r[3] == "T"]
    T_to_t = [r for r in changed if r[1] == "T" and r[3] == "t"]
    b_to_B = [r for r in changed if r[1] == "b" and r[3] == "B"]
    d_to_D = [r for r in changed if r[1] == "d" and r[3] == "D"]
    other_change = [r for r in changed if r not in t_to_T + T_to_t + b_to_B + d_to_D]

    changed_names = {r[0] for r in changed}

    def split_only(keys, raw):
        bins: dict[str, list] = {
            "clone": [],
            "comdat_section": [],
            "static_init": [],
            "tcf": [],
            "flip_counterpart": [],
            "unexplained": [],
        }
        for key in keys:
            name, letter, bind = key
            raw_name = raw[key][0]
            if name in changed_names:
                bk = "flip_counterpart"
            else:
                bk = bucket(raw_name)
            bins[bk].append(
                {
                    "name": name,
                    "letter": letter,
                    "binding": bind,
                    "multiplicity": A[key] if key in A else B[key],
                    "raw": raw_name,
                }
            )
        return bins

    ob = split_only(only_before_keys, raw_a)
    oa = split_only(only_after_keys, raw_b)

    summary = {
        "before_raw_lines": lines_a,
        "after_raw_lines": lines_b,
        "before_keys": len(A),
        "after_keys": len(B),
        "only_before_total": len(only_before_keys),
        "only_after_total": len(only_after_keys),
        "changed_total": len(changed),
        "t_to_T": len(t_to_T),
        "T_to_t": len(T_to_t),
        "b_to_B": len(b_to_B),
        "d_to_D": len(d_to_D),
        "other_change": len(other_change),
        "only_before": {k: len(v) for k, v in ob.items()},
        "only_after": {k: len(v) for k, v in oa.items()},
    }

    print("[sym-diff] " + json.dumps(summary, ensure_ascii=False))
    for label, rows in [
        ("t->T", t_to_T),
        ("T->t", T_to_t),
        ("b->B", b_to_B),
        ("d->D", d_to_D),
        ("other change", other_change),
    ]:
        print(f"\n== {label} ({len(rows)}) ==")
        for name, la, ba, lb, bb in rows:
            print(f"  {la}/{ba} -> {lb}/{bb}  {name}")
    for bk in ("clone", "comdat_section", "static_init", "tcf", "flip_counterpart", "unexplained"):
        print(f"\n== only-before {bk} ({len(ob[bk])}) ==")
        for row in ob[bk]:
            print(f"  {row['letter']}/{row['binding']} x{row['multiplicity']}  {row['raw'][:150]}")
        print(f"\n== only-after {bk} ({len(oa[bk])}) ==")
        for row in oa[bk]:
            print(f"  {row['letter']}/{row['binding']} x{row['multiplicity']}  {row['raw'][:150]}")

    if args.json_out:
        write_json(
            args.json_out,
            {
                "summary": summary,
                "t_to_T": [list(r) for r in t_to_T],
                "T_to_t": [list(r) for r in T_to_t],
                "b_to_B": [list(r) for r in b_to_B],
                "d_to_D": [list(r) for r in d_to_D],
                "other_change": [list(r) for r in other_change],
                "only_before": ob,
                "only_after": oa,
            },
        )
    if args.md_out:
        lines = ["# symbol diff", "", f"before keys={len(A)} after keys={len(B)}", ""]
        lines += ["| bucket | count |", "|---|---|"]
        for k, v in summary.items():
            if isinstance(v, dict):
                continue
            lines.append(f"| {k} | {v} |")
        with open(args.md_out, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(lines) + "\n")

    unexplained = len(ob["unexplained"]) + len(oa["unexplained"])
    return 1 if unexplained else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
