#!/usr/bin/env python3
"""P2-5b：disk 25 冻结基线定向重基线（只改 wal_log.h / wal_log.cpp 2 条 + 4 行说明）。

背景：wal_log.h / wal_log.cpp 在 artifacts/ci/p5_s1_baseline/disk_format.sha256 的 25 条
"disk 25" 冻结清单内；P2-5b 对二者做 clang-format 19.1.5 纯格式化 → 文件字节变化 →
verify_dir1.sh S3b / verify_phase6.sh C1 会红。按 P2-0 先例（snapshot_store.*）只重基线
这 2 条哈希并在文件头追加说明，其余 23 条逐字节不变；落盘字节格式本身未变（见纯格式自证）。

用法（在仓库根）：
  python3 artifacts/rollback/P2_5b_20261202/_meta/rebaseline_disk_format.py --check
  python3 artifacts/rollback/P2_5b_20261202/_meta/rebaseline_disk_format.py --apply
"""
import argparse
import hashlib
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[4]
DISK = REPO / "artifacts/ci/p5_s1_baseline/disk_format.sha256"
META = Path(__file__).resolve().parent
BEFORE = META / "disk_format.sha256.before"

TARGETS = [
    "src/include/replication/wal_log.h",
    "src/replication/wal_log.cpp",
]
HEADER = [
    "# P2-5b format rebaseline（2026-12-02，P2-5b / P2_B0 REPORT §8）：`wal_log.h` / `wal_log.cpp`",
    "# 仅做 clang-format 19.1.5 纯格式化（代码 token 流逐 token 相等、落盘格式常量/布局未动；",
    "# 见 artifacts/rollback/P2_5b_20261202/REPORT.md 与 _meta/evidence/pure_format_proof.txt），",
    "# 文件字节变化故只重基线这 2 条哈希；其余 23 个文件哈希未变。",
]


def sha(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser()
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--check", action="store_true")
    g.add_argument("--apply", action="store_true")
    args = ap.parse_args()

    old = DISK.read_bytes().decode("utf-8")
    lines = old.splitlines()
    new_hash = {t: sha(REPO / t) for t in TARGETS}

    out = list(HEADER)
    changed = 0
    seen = set()
    for line in lines:
        parts = line.split()
        if len(parts) == 2 and parts[1] in new_hash and len(parts[0]) == 64:
            seen.add(parts[1])
            if parts[0] != new_hash[parts[1]]:
                changed += 1
            out.append(f"{new_hash[parts[1]]}  {parts[1]}")
        else:
            out.append(line)
    if seen != set(TARGETS):
        print(f"[FAIL] 磁盘基线缺少目标条目: {sorted(set(TARGETS) - seen)}")
        return 1
    if changed != 2:
        print(f"[FAIL] 预期 2 条哈希变化，实际 {changed}")
        return 1

    hash_lines_before = sum(1 for l in lines if len(l.split()) == 2 and len(l.split()[0]) == 64)
    hash_lines_after = sum(1 for l in out if len(l.split()) == 2 and len(l.split()[0]) == 64)
    print(f"[info] 哈希条目 before={hash_lines_before} after={hash_lines_after}（须同为 25）")
    print(f"[info] 说明行 +{len(HEADER)}；总行数 {len(lines)} -> {len(out)}")
    if hash_lines_after != 25 or hash_lines_before != 25:
        print("[FAIL] 哈希条目数不为 25")
        return 1
    for t in TARGETS:
        print(f"  {t}")
        print(f"    old {next(l.split()[0] for l in lines if l.split()[-1] == t and len(l.split()) == 2)}")
        print(f"    new {new_hash[t]}")

    if args.check:
        print("\n[check] PASS：仅 2 条哈希 + 4 行说明将变化；未写盘")
        return 0

    if not BEFORE.is_file():
        shutil.copyfile(DISK, BEFORE)
        print(f"[apply] 已保存改前副本: {BEFORE.relative_to(REPO)}")
    tmp = DISK.with_suffix(".tmp")
    tmp.write_bytes(("\n".join(out) + "\n").encode("utf-8"))
    shutil.move(str(tmp), str(DISK))

    # 写后核验：与改前副本比较，只允许 2 条哈希行变化 + 4 行说明新增
    old_lines = BEFORE.read_bytes().decode("utf-8").splitlines()
    new_lines = DISK.read_bytes().decode("utf-8").splitlines()
    added = len(new_lines) - len(old_lines)
    print(f"\n[apply] 已写入 {DISK.relative_to(REPO)}")
    print(f"[apply] 写后核验：行数 {len(old_lines)} -> {len(new_lines)}（+{added}，预期 +4）")
    if added != len(HEADER):
        print("[FAIL] 写后核验失败（新增行数不符）")
        return 1
    # 去掉新增说明行后，逐行只允许 2 条哈希行不同
    body_new = new_lines[len(HEADER):]
    diff_count = sum(1 for a, b in zip(old_lines, body_new) if a != b)
    print(f"[apply] 写后核验：正文差异 {diff_count} 行（预期 2）")
    if diff_count != 2 or len(body_new) != len(old_lines):
        print("[FAIL] 写后核验失败（正文差异不符）")
        return 1
    print("[apply] PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
