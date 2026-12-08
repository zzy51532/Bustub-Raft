#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""比较 S6 前后 build-tsan 目标文件的符号尺寸差异（定位 codegen 变化的来源）。"""
import subprocess
import sys
from pathlib import Path

D = Path("/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/t16_s6/logs/codegen_ab")


def syms(obj):
    out = subprocess.run(["nm", "-S", "--defined-only", "-C", str(obj)],
                         capture_output=True, text=True, check=True).stdout
    d = {}
    for line in out.splitlines():
        parts = line.split(" ", 3)
        if len(parts) != 4:
            continue
        _addr, size, _typ, name = parts
        try:
            sz = int(size, 16)
        except ValueError:
            continue
        d[name] = sz
    return d


for obj in ["raft_node", "tcp_transport"]:
    b = syms(D / f"before_{obj}.o")
    a = syms(D / f"after_{obj}.o")
    changed = [(k, b[k], a[k]) for k in b if k in a and b[k] != a[k]]
    onlyb = [(k, b[k]) for k in b if k not in a]
    onlya = [(k, a[k]) for k in a if k not in b]
    print(f"===== {obj}: total_before={sum(b.values())} total_after={sum(a.values())} "
          f"changed={len(changed)} only_before={len(onlyb)} only_after={len(onlya)}")
    for k, x, y in sorted(changed, key=lambda t: -abs(t[2] - t[1]))[:25]:
        print(f"  changed {y - x:+6d}  {x:6d} -> {y:6d}  {k[:150]}")
    for k, x in sorted(onlyb, key=lambda t: -t[1])[:10]:
        print(f"  only_before {x:6d}  {k[:150]}")
    for k, x in sorted(onlya, key=lambda t: -t[1])[:10]:
        print(f"  only_after  {x:6d}  {k[:150]}")
