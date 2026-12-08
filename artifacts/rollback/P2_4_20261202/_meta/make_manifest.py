#!/usr/bin/env python3
"""P2-4 回滚基线：生成 FILELIST.tsv / SHA256SUMS（在基线根运行）。"""
import hashlib
import pathlib
import sys

BASE = pathlib.Path(__file__).resolve().parent.parent
ROOT = BASE.parent.parent.parent

paths = [p for p in (BASE / "_meta" / "baseline_files.txt").read_text(encoding="utf-8").splitlines() if p.strip()]

rows = []
sums = []
for rel in paths:
    src = BASE / "files" / rel
    if not src.is_file():
        sys.exit(f"missing baseline copy: {src}")
    data = src.read_bytes()
    sha = hashlib.sha256(data).hexdigest()
    st = src.stat()
    rows.append((rel, len(data), st.st_mtime, sha))
    sums.append(f"{sha}  files/{rel}")

with open(BASE / "FILELIST.tsv", "w", encoding="utf-8", newline="\n") as fh:
    fh.write("path\tbytes\tmtime\tsha256\n")
    for rel, size, mtime, sha in rows:
        import datetime

        stamp = datetime.datetime.fromtimestamp(mtime, datetime.timezone.utc).astimezone().strftime("%Y-%m-%d %H:%M:%S")
        fh.write(f"{rel}\t{size}\t{stamp}\t{sha}\n")

with open(BASE / "SHA256SUMS", "w", encoding="utf-8", newline="\n") as fh:
    fh.write("\n".join(sums) + "\n")

print(f"[manifest] {len(rows)} files; FILELIST.tsv + SHA256SUMS written")
