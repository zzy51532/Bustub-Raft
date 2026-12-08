#!/usr/bin/env python3
"""Diff current ReplicaServer public declarations vs frozen baseline (A3)."""
import re
import sys
from pathlib import Path

root = Path("/mnt/c/Users/Administrator/Desktop/bustub-master")
baseline_path = root / "artifacts/ci/t16_s6/public_api_61.txt"
transport = root / "src/include/replication/tcp_transport.h"


def public_section(text):
    start = text.index("class ReplicaServer {") + len("class ReplicaServer {")
    end = text.index("\n private:", start)
    return text[start:end]


def strip_comments(section):
    out, i = [], 0
    while i < len(section):
        if section.startswith("//", i):
            j = section.find("\n", i)
            i = len(section) if j < 0 else j
        elif section.startswith("/*", i):
            j = section.find("*/", i + 2)
            i = len(section) if j < 0 else j + 2
        else:
            out.append(section[i])
            i += 1
    return "".join(out)


def declarations(section):
    decls, current = [], []
    for line in strip_comments(section).splitlines():
        stripped = line.strip()
        if not stripped:
            if current:
                decls.append(" ".join(current))
                current = []
            continue
        current.append(stripped)
        if stripped.endswith(";") or stripped.endswith("{") or stripped.endswith("}"):
            if current:
                decls.append(" ".join(current))
                current = []
    if current:
        decls.append(" ".join(current))
    return [re.sub(r"\s+", " ", d).strip() for d in decls]


baseline = []
for line in baseline_path.read_text(encoding="utf-8").replace("\r\n", "\n").splitlines():
    m = re.match(r"^\s*(\d+)\.\s+(.*)$", line)
    if m:
        baseline.append(re.sub(r"\s+", " ", m.group(2)).strip())

current = declarations(public_section(transport.read_text(encoding="utf-8")))
print(f"baseline={len(baseline)} current={len(current)}")
for i in range(max(len(baseline), len(current))):
    b = baseline[i] if i < len(baseline) else "<missing>"
    c = current[i] if i < len(current) else "<missing>"
    if b != c:
        print(f"--- [{i+1}]")
        print(f"  BASE: {b}")
        print(f"  CUR : {c}")
