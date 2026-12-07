#!/usr/bin/env python3
"""func_hash.py - extract C++ function bodies and compare their SHA256 hashes.

Body = from the opening '{' to its matching '}'; per line trailing whitespace
stripped; SHA256 over the joined lines. Keyed by function identifier; duplicate
names in one input get a `__2 / __3` suffix.

Source input may be a .cpp file, a directory of .cpp files, or a git revision
spec `rev:path` (read via `git show rev:path`), e.g. `5dac5d1:ui/main.cpp`.

Usage (run from repo root):
  python tests/tools/ui_split/func_hash.py dump [SRC] [--json OUT.json]
  python tests/tools/ui_split/func_hash.py diff [--before SRC] [--after SRC]
      [--json OUT.json] [--md OUT.md]

Defaults: --before `5dac5d1:ui/main.cpp`, --after `ui`.

Exit codes: 0 = sets match, 1 = missing/extra/mismatch, 2 = usage/env error.
No temporary files are written inside the repo.
"""

import argparse
import hashlib
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

MODIFIERS = {"static", "inline", "constexpr", "extern", "virtual", "friend", "const", "explicit"}

CTRL = {
    "if",
    "for",
    "while",
    "switch",
    "catch",
    "else",
    "return",
    "struct",
    "class",
    "enum",
    "namespace",
    "union",
    "using",
    "typedef",
    "template",
    "do",
    "operator",
    "new",
    "delete",
}

NAME_BEFORE_PAREN = re.compile(r"([A-Za-z_~][\w:]*)\s*\(")
GIT_REF = re.compile(r"^([0-9a-f]{7,40}):(.+)$")


def mask_text(text: str) -> list[str]:
    """Replace string/char/comment contents with spaces, keep newlines."""
    out = []
    i, n = 0, len(text)
    state = "normal"
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "normal":
            if c == "/" and nxt == "/":
                state = "line"
                out.append(" ")
                out.append(" ")
                i += 2
                continue
            if c == "/" and nxt == "*":
                state = "block"
                out.append(" ")
                out.append(" ")
                i += 2
                continue
            if c == '"':
                state = "string"
                out.append(c)
                i += 1
                continue
            if c == "'":
                state = "char"
                out.append(c)
                i += 1
                continue
            out.append(c)
            i += 1
            continue
        if state == "line":
            if c == "\n":
                state = "normal"
                out.append(c)
            else:
                out.append(" ")
            i += 1
            continue
        if state == "block":
            if c == "*" and nxt == "/":
                state = "normal"
                out.append(" ")
                out.append(" ")
                i += 2
                continue
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        if state == "string":
            if c == "\\":
                out.append(" ")
                if i + 1 < n:
                    out.append(" ")
                    i += 2
                    continue
            elif c == '"':
                state = "normal"
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
        if state == "char":
            if c == "\\":
                out.append(" ")
                if i + 1 < n:
                    out.append(" ")
                    i += 2
                    continue
            elif c == "'":
                state = "normal"
            out.append("\n" if c == "\n" else " ")
            i += 1
            continue
    return "".join(out).split("\n")


def brace_depth(line: str) -> int:
    d = 0
    for ch in line:
        if ch == "{":
            d += 1
        elif ch == "}":
            d -= 1
    return d


def extract_functions(path: Path) -> dict:
    raw = path.read_text(encoding="utf-8", errors="replace").split("\n")
    masked = mask_text(path.read_text(encoding="utf-8", errors="replace"))
    funcs = {}
    i = 0
    n = len(masked)
    while i < n:
        line = masked[i]
        stripped = line.strip()
        if not stripped or stripped.startswith("//"):
            i += 1
            continue
        if stripped.startswith("#"):
            i += 1
            continue
        if "(" not in stripped:
            i += 1
            continue
        if stripped.startswith("["):
            i += 1
            continue
        tokens = stripped.split()
        ti = 0
        while ti < len(tokens) and tokens[ti].rstrip("*&") in MODIFIERS:
            ti += 1
        lead = tokens[ti].rstrip("*&:") if ti < len(tokens) else ""
        if lead in CTRL:
            i += 1
            continue
        sig_lines = [line]
        sig_idx = i
        paren = line.count("(") - line.count(")")
        j = i + 1
        while paren > 0 and j < n and "{" not in sig_lines[-1] and ";" not in sig_lines[-1]:
            sig_lines.append(masked[j])
            paren += masked[j].count("(") - masked[j].count(")")
            j += 1
        sig_text = " ".join(s.strip() for s in sig_lines)
        if sig_text.endswith(";") or "{" not in sig_text:
            i = j
            continue
        m = NAME_BEFORE_PAREN.search(sig_text)
        if not m:
            i = j
            continue
        name = m.group(1)
        if name in CTRL:
            i = j
            continue
        brace_line = None
        brace_col = None
        for k, sl in enumerate(sig_lines):
            if "{" in sl:
                brace_line = sig_idx + k
                brace_col = sl.index("{")
                break
        if brace_line is None:
            i = j
            continue
        depth_b = 0
        started = False
        k = brace_line
        end = None
        end_col = None
        while k < n:
            ml = masked[k]
            for col, ch in enumerate(ml):
                if ch == "{":
                    depth_b += 1
                    started = True
                elif ch == "}":
                    depth_b -= 1
                    if started and depth_b == 0:
                        end = k
                        end_col = col
                        break
            if end is not None:
                break
            k += 1
        if end is None:
            i = j
            continue
        body = []
        for x in range(brace_line, end + 1):
            bline = raw[x]
            if x == brace_line:
                bline = bline[brace_col:]
            if x == end:
                bline = bline[: end_col + 1]
            body.append(bline.rstrip())
        body_text = "\n".join(body)
        h = hashlib.sha256(body_text.encode("utf-8")).hexdigest()
        key = name
        suffix = 2
        while key in funcs:
            key = f"{name}__{suffix}"
            suffix += 1
        funcs[key] = {
            "hash": h,
            "file": str(path),
            "line": brace_line + 1,
            "sig": sig_text[:160],
        }
        i = end + 1
    return funcs


def collect_files(root: Path, src: str) -> dict:
    """Collect functions from a file, directory, or `rev:path` git spec."""
    ref = GIT_REF.match(src)
    if ref:
        rev, rel = ref.group(1), ref.group(2)
        p = subprocess.run(
            ["git", "-C", str(root), "show", f"{rev}:{rel}"],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        if p.returncode != 0:
            raise SystemExit(f"git show failed for {rev}:{rel}: {p.stderr.strip()}")
        with tempfile.NamedTemporaryFile(
            "w", suffix=".cpp", delete=False, encoding="utf-8", newline="\n"
        ) as tf:
            tf.write(p.stdout)
            tmp = Path(tf.name)
        try:
            funcs = extract_functions(tmp)
        finally:
            tmp.unlink(missing_ok=True)
        for v in funcs.values():
            v["file"] = f"{rev}:{rel}"
        return funcs

    base = Path(src)
    if not base.is_absolute():
        base = root / base
    if base.is_file():
        files = [base]
    elif base.is_dir():
        files = sorted(base.rglob("*.cpp"))
    else:
        raise SystemExit(f"source not found: {src}")
    all_funcs: dict = {}
    for f in files:
        funcs = extract_functions(f)
        for key, val in funcs.items():
            if key in all_funcs:
                suffix = 2
                nk = f"{key}__x{suffix}"
                while nk in all_funcs:
                    suffix += 1
                    nk = f"{key}__x{suffix}"
                all_funcs[nk] = val
            else:
                all_funcs[key] = val
    return all_funcs


def diff_sources(root: Path, before: str, after: str):
    b = collect_files(root, before)
    a = collect_files(root, after)
    missing = sorted(set(b) - set(a))
    extra = sorted(set(a) - set(b))
    mismatch = sorted(k for k in set(b) & set(a) if b[k]["hash"] != a[k]["hash"])
    return b, a, missing, extra, mismatch


def write_json(path: str, payload: dict) -> None:
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        json.dump(payload, f, indent=2, ensure_ascii=False)


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    sub = ap.add_subparsers(dest="cmd", required=True)

    dp = sub.add_parser("dump", help="hash functions from one source")
    dp.add_argument("--root", default=".", help="repo root (default: cwd)")
    dp.add_argument("src", nargs="?", default="ui")
    dp.add_argument("--json", dest="json_out")

    fp = sub.add_parser("diff", help="compare two sources")
    fp.add_argument("--root", default=".", help="repo root (default: cwd)")
    fp.add_argument("--before", default="5dac5d1:ui/main.cpp")
    fp.add_argument("--after", default="ui")
    fp.add_argument("--json", dest="json_out")
    fp.add_argument("--md", dest="md_out")

    args = ap.parse_args(argv)
    root = Path(args.root).resolve()

    if args.cmd == "dump":
        funcs = collect_files(root, args.src)
        if args.json_out:
            write_json(args.json_out, funcs)
        print(f"[dump] {len(funcs)} functions from {args.src}")
        return 0

    b, a, missing, extra, mismatch = diff_sources(root, args.before, args.after)
    print(
        f"[diff] before={len(b)} after={len(a)} missing={len(missing)} "
        f"extra={len(extra)} hash_mismatch={len(mismatch)}"
    )
    for k in missing:
        print(f"  MISSING  {k}  ({b[k]['file']}:{b[k]['line']})")
    for k in extra:
        print(f"  EXTRA    {k}  ({a[k]['file']}:{a[k]['line']})")
    for k in mismatch:
        print(
            f"  MISMATCH {k}\n      before {b[k]['hash'][:16]} "
            f"{b[k]['file']}:{b[k]['line']}\n      after  {a[k]['hash'][:16]} "
            f"{a[k]['file']}:{a[k]['line']}"
        )

    payload = {
        "before_count": len(b),
        "after_count": len(a),
        "missing": missing,
        "extra": extra,
        "mismatch": mismatch,
    }
    if args.json_out:
        write_json(args.json_out, payload)
    if args.md_out:
        lines = [
            f"# func diff: {args.before} vs {args.after}",
            "",
            f"- before: {len(b)}",
            f"- after: {len(a)}",
            f"- missing: {len(missing)}",
            f"- extra: {len(extra)}",
            f"- mismatch: {len(mismatch)}",
        ]
        with open(args.md_out, "w", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(lines) + "\n")
    return 1 if (missing or extra or mismatch) else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
