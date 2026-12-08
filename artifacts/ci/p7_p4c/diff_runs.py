#!/usr/bin/env python3
"""Compare per-file line hit counts between the pre-CI full run and the standalone coverage rerun."""
import sys

sys.path.insert(0, "/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p7_p4c")
from analyze_info import parse_info  # noqa: E402

root = "/mnt/c/Users/Administrator/Desktop/bustub-master"
old = parse_info(root + "/artifacts/ci/p7_p4c/withp7_src_combined.info")
new = parse_info(root + "/artifacts/ci/p7_p4c/final_cov_combined.info")

for sf in sorted(old):
    if sf not in new:
        print("missing in new:", sf)
        continue
    old_hit = sum(1 for v in old[sf]["lines"].values() if v > 0)
    new_hit = sum(1 for v in new[sf]["lines"].values() if v > 0)
    if old_hit != new_hit:
        print(f"{sf}: {old_hit} -> {new_hit} ({new_hit - old_hit:+d})")
        lost = [ln for ln, v in old[sf]["lines"].items() if v > 0 and new[sf]["lines"].get(ln, 0) == 0]
        if lost:
            print("  lines now uncovered:", lost)
