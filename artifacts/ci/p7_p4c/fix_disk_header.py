#!/usr/bin/env python3
"""Clean the disk_format.sha256 header to the P2a rebaseline note (4 WAL files)."""
from pathlib import Path

base = Path("/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p5_s1_baseline/disk_format.sha256")
lines = base.read_text(encoding="utf-8").splitlines()
body = [ln for ln in lines if not ln.startswith("#")]
header = [
    "# Phase 7 P2a rebaseline（P4c 2026-11-28 记录）：wal_log.h / wal_storage.h / wal_writer.h /",
    "# wal_writer.cpp 在 Phase 7 P2a 追加了 WAL timeline sidecar 的纯旁路实现，不改变任何",
    "# WAL/snapshot 落盘字节格式；原始 Phase 5 哈希见",
    "# artifacts/ci/p7_p4c/disk_format_rebaseline.md。其余 21 个文件哈希未变。",
]
base.write_text("\n".join(header + body) + "\n", encoding="utf-8")
print("ok")
