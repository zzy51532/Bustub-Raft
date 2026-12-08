#!/usr/bin/env python3
"""Static POSIX-only test inventory for the 39 recovery/replica targets.

Scans test/recovery/*.cpp and test/replica/*.cpp, tracks preprocessor nesting,
and reports every gtest test defined inside an `#if !defined(_WIN32)` branch
(i.e. compiled out on Windows = POSIX-only), plus tests defined inside
`#if defined(_WIN32)` branches (Windows-only stubs).

Output: TSV (target, case, guard_line, kind) + per-target counts.
No source file is modified.
"""
import os
import re
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
TEST_DIRS = ["test/recovery", "test/replica"]
TEST_RE = re.compile(r"^\s*(TEST|TEST_F|TEST_P)\s*\(\s*([A-Za-z0-9_]+)\s*,\s*([A-Za-z0-9_]+)\s*\)")
COND_RE = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)$")


def classify(expr: str):
    """Return 'posix' for !defined(_WIN32) branches, 'win' for defined(_WIN32)."""
    e = expr.replace(" ", "")
    if "!defined(_WIN32)" in e or "!defined(__WIN32__)" in e:
        return "posix"
    if "defined(_WIN32)" in e or "defined(__WIN32__)" in e:
        return "win"
    return None


def main() -> int:
    rows = []
    for d in TEST_DIRS:
        full = os.path.join(ROOT, d)
        for name in sorted(os.listdir(full)):
            if not name.endswith(".cpp"):
                continue
            if name == "s4_lifecycle_regression_test.cpp":
                continue  # not registered in build.ninja / not in the 39-target gate
            target = name[:-4]
            path = os.path.join(full, name)
            stack = []  # (branch_kind, line)
            with open(path, encoding="utf-8", errors="replace") as fh:
                for lineno, line in enumerate(fh, 1):
                    m = COND_RE.match(line)
                    if m:
                        kind, rest = m.group(1), m.group(2)
                        if kind == "if":
                            stack.append(classify(rest))
                        elif kind in ("ifdef", "ifndef"):
                            stack.append(None)
                        elif kind == "elif":
                            if stack:
                                stack[-1] = classify(rest)
                        elif kind == "else":
                            if stack:
                                prev = stack[-1]
                                stack[-1] = None if prev is None else ("win" if prev == "posix" else "posix")
                        elif kind == "endif":
                            if stack:
                                stack.pop()
                        continue
                    mt = TEST_RE.match(line)
                    if mt:
                        posix_depth = [k for k in stack if k == "posix"]
                        win_depth = [k for k in stack if k == "win"]
                        if posix_depth:
                            rows.append((target, f"{mt.group(2)}.{mt.group(3)}", lineno, "posix_only"))
                        elif win_depth:
                            rows.append((target, f"{mt.group(2)}.{mt.group(3)}", lineno, "win_only_stub"))
    out = os.path.join(ROOT, "artifacts", "ci", "t18_windows_post_s6", "posix_only_inventory.tsv")
    with open(out, "w", encoding="utf-8", newline="\n") as fh:
        fh.write("target\tcase\tguard_line\tkind\n")
        for r in rows:
            fh.write("\t".join(map(str, r)) + "\n")
    posix = [r for r in rows if r[3] == "posix_only"]
    win = [r for r in rows if r[3] == "win_only_stub"]
    print(f"posix_only cases: {len(posix)}")
    per = {}
    for r in posix:
        per[r[0]] = per.get(r[0], 0) + 1
    for k in sorted(per):
        print(f"  {k}\t{per[k]}")
    print(f"win_only_stub cases: {len(win)}")
    for r in win:
        print(f"  {r[0]}\t{r[1]}\tline {r[2]}")
    print(f"wrote {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
