#!/usr/bin/env python3
"""修正/校验 P2 终验报告里的相对链接（仅本地文件）。"""
import pathlib
import re
import sys

ROOT = pathlib.Path("/mnt/c/Users/Administrator/Desktop/bustub-master")
FILES = [
    ROOT / "artifacts/rollback/P2_final_20261202/REPORT.md",
    ROOT / "docs/整合/51_P2完成报告.md",
]

LINK_RE = re.compile(r"\]\(([^)#]+)\)")

fixes = 0
for path in FILES:
    text = path.read_text(encoding="utf-8")
    out_lines = []
    for line in text.splitlines():
        for target in LINK_RE.findall(line):
            if target.startswith(("http://", "https://", "#")):
                continue
            resolved = (path.parent / target).resolve()
            if resolved.exists():
                continue
            # 逐级尝试上移到仓库根再解析
            alt = None
            base = path.parent
            for _ in range(4):
                base = base.parent
                if base == ROOT.parent:
                    break
                cand = (base / target).resolve()
                if cand.exists():
                    alt = cand
                    break
            if alt is not None:
                rel = "../" * 0
                # 用相对本文件的路径重写
                relpath = None
                for depth in range(1, 5):
                    prefix = "../" * depth
                    if (path.parent / (prefix + target)).resolve() == alt:
                        relpath = prefix + target
                        break
                if relpath:
                    line = line.replace("](" + target + ")", "](" + relpath + ")")
                    fixes += 1
                    print(f"[fix] {path.name}: {target} -> {relpath}")
            else:
                print(f"[BROKEN] {path.name}: {target}")
        out_lines.append(line)
    path.write_text("\n".join(out_lines) + ("\n" if text.endswith("\n") else ""), encoding="utf-8")

print(f"fixes={fixes}")
