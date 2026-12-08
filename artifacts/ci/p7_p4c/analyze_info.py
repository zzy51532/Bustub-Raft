#!/usr/bin/env python3
"""P4c coverage analysis: per-file rates + uncovered lines/branches with source context.

Usage:
  analyze_info.py <info-file> [--root SRC_ROOT] [--top N]

Reads one or more lcov tracefiles (concatenated by lcov -a). Prints:
  1) per-file line/function/branch coverage table (sorted worst-first), plus totals;
  2) uncovered lines grouped by file, with source text;
  3) partially-covered branches (taken=0) grouped by file, with source text (deduped by line).

No third-party deps: plain lcov info parser.
"""
import argparse
import collections
import os
import sys


def parse_info(path):
    """Return dict: filename -> {'lines': {line: hit}, 'branches': {(line, block, branch): taken},
    'functions': {name: hit}}"""
    files = {}
    current = None
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for raw in handle:
            line = raw.rstrip("\n")
            if line.startswith("SF:"):
                current = {"lines": {}, "branches": {}, "functions": {}, "fn_total": 0}
                files[line[3:]] = current
            elif line == "end_of_record":
                current = None
            elif current is None:
                continue
            elif line.startswith("DA:"):
                parts = line[3:].split(",")
                if len(parts) >= 2:
                    try:
                        current["lines"][int(parts[0])] = int(parts[1])
                    except ValueError:
                        pass
            elif line.startswith("BRDA:"):
                # lcov 2.0: BRDA:<line>,<block>,<branch>,<taken>；block 可能是 "e0"（异常分支组）。
                parts = line[5:].split(",")
                if len(parts) >= 4:
                    try:
                        taken = 0 if parts[3] == "-" else int(parts[3])
                        current["branches"][(int(parts[0]), parts[1], parts[2])] = taken
                    except ValueError:
                        pass
            elif line.startswith("FNA:"):
                # lcov 2.0: FNA:<block_id>,<count>,<mangled name>
                parts = line[4:].split(",", 2)
                if len(parts) == 3:
                    try:
                        current["functions"][parts[2]] = int(parts[1])
                    except ValueError:
                        pass
            elif line.startswith("FNF:"):
                try:
                    current["fn_total"] = int(line[4:])
                except ValueError:
                    pass
    return files


def rate(hit, total):
    return 100.0 * hit / total if total else 0.0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("info")
    ap.add_argument("--root", default="")
    ap.add_argument("--top", type=int, default=25)
    ap.add_argument("--per-file", action="store_true", help="print full per-file table (not just top)")
    args = ap.parse_args()

    files = parse_info(args.info)

    table = []
    for sf, data in files.items():
        line_total = len(data["lines"])
        line_hit = sum(1 for v in data["lines"].values() if v > 0)
        fn_total = data.get("fn_total", 0) or len(data["functions"])
        fn_hit = sum(1 for v in data["functions"].values() if v > 0)
        br_total = len(data["branches"])
        br_hit = sum(1 for v in data["branches"].values() if v > 0)
        table.append((line_hit, line_total, fn_hit, fn_total, br_hit, br_total, sf))
    table.sort(key=lambda row: (rate(row[0], row[1]), row[6]))

    total_lines = sum(row[1] for row in table)
    hit_lines = sum(row[0] for row in table)
    total_fns = sum(row[3] for row in table)
    hit_fns = sum(row[2] for row in table)
    total_brs = sum(row[5] for row in table)
    hit_brs = sum(row[4] for row in table)

    print("=" * 120)
    print(f"TOTAL lines {rate(hit_lines, total_lines):5.2f}% ({hit_lines}/{total_lines})  "
          f"functions {rate(hit_fns, total_fns):5.2f}% ({hit_fns}/{total_fns})  "
          f"branches {rate(hit_brs, total_brs):5.2f}% ({hit_brs}/{total_brs})")
    print("=" * 120)

    shown = table if args.per_file else table[: args.top]
    print(f"{'file':<32} {'lines':>7} {'line%':>7} {'fn%':>7} {'br%':>7}")
    for line_hit, line_total, fn_hit, fn_total, br_hit, br_total, sf in shown:
        print(f"{os.path.basename(sf):<32} {line_hit:>4}/{line_total:<4} {rate(line_hit, line_total):>7.2f} "
              f"{rate(fn_hit, fn_total):>7.2f} {rate(br_hit, br_total):>7.2f}")

    # uncovered lines / branches
    print("\n" + "=" * 120)
    print("UNCOVERED LINES")
    print("=" * 120)
    for line_hit, line_total, fn_hit, fn_total, br_hit, br_total, sf in table:
        uncovered = sorted(n for n, v in files[sf]["lines"].items() if v == 0)
        if not uncovered:
            continue
        print(f"\n### {sf}  ({len(uncovered)} uncovered)")
        source = None
        if args.root:
            candidate = sf if os.path.isabs(sf) else os.path.join(args.root, sf)
            try:
                with open(candidate, "r", encoding="utf-8", errors="replace") as handle:
                    source = handle.read().splitlines()
            except OSError:
                source = None
        for n in uncovered:
            text = source[n - 1].strip() if source and 0 < n <= len(source) else ""
            print(f"  {n:>5}: {text}")

    print("\n" + "=" * 120)
    print("BRANCHES WITH taken=0")
    print("=" * 120)
    for line_hit, line_total, fn_hit, fn_total, br_hit, br_total, sf in table:
        by_line = collections.defaultdict(list)
        for (line_no, block, branch), taken in files[sf]["branches"].items():
            if taken == 0:
                by_line[line_no].append((block, branch))
        if not by_line:
            continue
        print(f"\n### {sf}  ({len(by_line)} lines with untaken branch)")
        source = None
        if args.root:
            candidate = sf if os.path.isabs(sf) else os.path.join(args.root, sf)
            try:
                with open(candidate, "r", encoding="utf-8", errors="replace") as handle:
                    source = handle.read().splitlines()
            except OSError:
                source = None
        for line_no in sorted(by_line):
            text = source[line_no - 1].strip() if source and 0 < line_no <= len(source) else ""
            print(f"  {line_no:>5}: {text}")


if __name__ == "__main__":
    sys.exit(main())
