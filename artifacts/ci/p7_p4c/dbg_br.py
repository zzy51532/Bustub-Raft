#!/usr/bin/env python3
import collections
f = "/mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/ci/p7_p4c/base50_src_combined.info"
total = 0
keys = collections.Counter()
per_file = collections.Counter()
sf = None
for raw in open(f, encoding="utf-8", errors="replace"):
    line = raw.rstrip("\n")
    if line.startswith("SF:"):
        sf = line[3:]
    if not line.startswith("BRDA:"):
        continue
    total += 1
    parts = line[5:].split(",")
    keys[(sf, int(parts[0]), int(parts[1]), int(parts[2]))] += 1
    per_file[sf] += 1
print("raw BRDA:", total, "unique:", len(keys), "dups:", total - len(keys))
for k, v in list(per_file.items())[:5]:
    print(v, k)
