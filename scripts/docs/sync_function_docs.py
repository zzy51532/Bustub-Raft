#!/usr/bin/env python3
"""Synchronize the machine-readable function index with the reviewed Markdown docs.

The Markdown files are the reviewed source of truth.  This script copies each
`**作用**` sentence back into `函数清单.tsv` and verifies coverage.

Usage:
    python scripts/docs/sync_function_docs.py
    python scripts/docs/sync_function_docs.py --check
"""

from __future__ import annotations

import argparse
import csv
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DOCS = ROOT / "docs" / "函数说明"
TSV = DOCS / "函数清单.tsv"
DOC_FILES = [
    "01a_复制实现.md",
    "01a2_复制接口.md",
    "01b_SQL复制层.md",
    "01c_legacy.md",
    "02_存储与恢复.md",
    "03_查询执行.md",
    "04_公共基础.md",
    "05_工具与命令行.md",
]

WEAK = [
    re.compile(r"^执行 .*，返回 .*。$"),
    re.compile(r"^实现 .*的业务逻辑。$"),
    re.compile(r"^设置/写入 .*。$"),
    re.compile(r"^判断 .*是否成立。$"),
    re.compile(r"^读取/返回 .*。$"),
]


def parse_doc(path: Path) -> dict[tuple[str, int], tuple[str, str, str, str]]:
    """Return (file, line) -> (signature, description, inputs, outputs)."""
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines()
    out: dict[tuple[str, int], tuple[str, str, str, str]] = {}
    current_file = ""
    i = 0
    while i < len(lines):
        line = lines[i]
        m = re.match(r"^## `([^`]+)`$", line)
        if m:
            current_file = m.group(1)
            i += 1
            continue
        m = re.match(r"^### `[^`]+`（第 (\d+) 行）$", line)
        if not m:
            i += 1
            continue
        line_no = int(m.group(1))
        sig = ""
        desc = ""
        inputs = ""
        outputs = ""
        j = i + 1
        while j < len(lines):
            if lines[j] == "```cpp":
                j += 1
                buf = []
                while j < len(lines) and lines[j] != "```":
                    buf.append(lines[j])
                    j += 1
                sig = "\n".join(buf)
                continue
            if lines[j].startswith("**作用**："):
                desc = lines[j][len("**作用**：") :].strip()
            elif lines[j].startswith("**输入**："):
                inputs = lines[j][len("**输入**：") :].strip()
            elif lines[j].startswith("**输出**："):
                outputs = lines[j][len("**输出**：") :].strip()
            elif lines[j].startswith("### ") or lines[j].startswith("## "):
                break
            j += 1
        if not current_file or not sig or not desc:
            raise ValueError(f"incomplete entry at {path}:{i + 1}")
        out[(current_file, line_no)] = (sig, desc, inputs, outputs)
        # j points at the next `###`/`##` heading; reprocess it instead of skipping.
        i = j
    return out


def load_docs() -> dict[tuple[str, int], tuple[str, str, str, str]]:
    merged: dict[tuple[str, int], tuple[str, str, str, str]] = {}
    for name in DOC_FILES:
        path = DOCS / name
        if not path.exists():
            raise FileNotFoundError(path)
        part = parse_doc(path)
        for key, value in part.items():
            if key in merged:
                raise ValueError(f"duplicate function {key} in {name}")
            merged[key] = value
    return merged


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    docs = load_docs()
    rows = list(csv.DictReader(TSV.open(encoding="utf-8"), delimiter="\t"))
    missing: list[str] = []
    weak: list[str] = []
    for row in rows:
        key = (row["file"], int(row["line"]))
        if key not in docs:
            missing.append(f"{key[0]}:{key[1]}")
            continue
        sig, desc, inputs, outputs = docs[key]
        row["signature"] = sig.replace("\n", " ")
        row["description"] = desc
        row["inputs"] = inputs
        row["outputs"] = outputs
        if not desc or any(p.match(desc) for p in WEAK):
            weak.append(f"{key[0]}:{key[1]} {desc}")

    if missing:
        print("missing in docs:", *missing, sep="\n  ", file=sys.stderr)
        return 1
    if weak:
        print("weak descriptions:", *weak, sep="\n  ", file=sys.stderr)
        return 1

    if args.check:
        # Verify the current TSV already matches the docs.
        stale = 0
        for row in csv.DictReader(TSV.open(encoding="utf-8"), delimiter="\t"):
            key = (row["file"], int(row["line"]))
            if key in docs and (
                row["description"] != docs[key][1]
                or row.get("inputs", "") != docs[key][2]
                or row.get("outputs", "") != docs[key][3]
            ):
                stale += 1
        if stale:
            print(f"stale TSV rows: {stale}", file=sys.stderr)
            return 1
        print(f"ok: {len(rows)} functions, {len(docs)} docs entries")
        return 0

    with TSV.open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(
            f,
            fieldnames=["module", "file", "line", "class", "name", "signature", "description", "inputs", "outputs"],
            delimiter="\t",
        )
        writer.writeheader()
        writer.writerows(rows)
    with_output = sum(1 for row in rows if row.get("outputs", "").strip())
    print(f"synced {len(rows)} functions; docs entries {len(docs)}; weak {len(weak)}; with_output {with_output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
