#!/usr/bin/env python3
"""T17-F: 证明 Linux 分支不包含任何 Windows-only 重试/日志代码（行为不变）。

用 t17-build/compile_commands.json 里的真实编译参数，对
  A) 改动前的 snapshot_store.cpp（/home/administrator/t17f_wsl_backup/snapshot_store.cpp.orig）
  B) 改动后的 snapshot_store.cpp（/home/administrator/t17-src/...，与工作区同 SHA）
分别做 `g++ -E -P`，然后比较预处理输出。
预期：差异只出现在新增的两个 Linux 分支包装函数和 4 个调用点；
      新增输出里不存在 kPublishRetry / kPublishRetryDelay / sleep_for / [snapshot_store]。
"""
import json
import re
import shlex
import subprocess
import sys

BUILD = "/home/administrator/t17-build"
NEW = "/home/administrator/t17-src/src/replication/snapshot_store.cpp"
OLD = "/home/administrator/t17f_wsl_backup/snapshot_store.cpp.orig"

cc = json.load(open(f"{BUILD}/compile_commands.json"))
entry = next(e for e in cc if e["file"].endswith("src/replication/snapshot_store.cpp"))
args = shlex.split(entry["command"])[1:]  # 去掉编译器路径
flags = []
i = 0
while i < len(args):
    a = args[i]
    if a == "-o":
        i += 2
        continue
    if a in ("-c", "-MD", "-MT", "-MF"):
        i += 2 if a != "-c" else 1
        continue
    if a.endswith("snapshot_store.cpp") or a.endswith(".o"):
        i += 1
        continue
    flags.append(a)
    i += 1
flags = [f for f in flags if f not in ("-MD", "-MT", "-MF")]


def preprocess(src: str) -> str:
    cmd = ["g++", "-E", "-P", "-x", "c++"] + flags + [src]
    res = subprocess.run(cmd, cwd=BUILD, capture_output=True)
    if res.returncode != 0:
        print("PREPROCESS FAILED:", " ".join(cmd), res.stderr[:2000].decode("utf-8", "replace"), file=sys.stderr)
        sys.exit(1)
    return res.stdout.decode("utf-8", "replace")


old_out = preprocess(OLD)
new_out = preprocess(NEW)
open(f"{BUILD}/../t17f_pre_snapshot_store_old.i", "w").write(old_out)
open(f"{BUILD}/../t17f_pre_snapshot_store_new.i", "w").write(new_out)

win_only = re.compile(r"kPublishRetry|kPublishRetryDelay|sleep_for|\[snapshot_store\]|std::chrono")
old_hits = sorted(set(win_only.findall(old_out)))
new_hits = sorted(set(win_only.findall(new_out)))
print("windows-only tokens in OLD preprocessed:", old_hits)
print("windows-only tokens in NEW preprocessed:", new_hits)
print("old_bytes=%d new_bytes=%d" % (len(old_out), len(new_out)))

import difflib

diff = list(difflib.unified_diff(old_out.splitlines(), new_out.splitlines(), "old", "new", lineterm="", n=2))
changed = [l for l in diff if l.startswith(("+", "-")) and not l.startswith(("+++", "---"))]
print("diff_hunks=%d changed_lines=%d" % (sum(1 for l in diff if l.startswith("@@")), len(changed)))
for l in changed:
    print("  " + l[:220])
