#!/usr/bin/env python3
"""P2-5b：format ratchet 基线定向更新（只改 10 行，不全量重写）。

把 10 个已纯格式化的文件对应基线行改为 `clean <新 sha256> <path>`：
  - 7 个原 debt → clean（debt 81→74）；
  - 3 个原 clean 仅同步哈希（archive_coordinator.h / replica_archive_service.h /
    replica_readiness.h，clean 条目每次必检，哈希漂移不影响门禁但需同步）；
其余 166 行逐字节不变，条目总数 170 不变。

用法（在仓库根）：
  python3 artifacts/rollback/P2_5b_20261202/_meta/update_format_baseline_10.py --check
  python3 artifacts/rollback/P2_5b_20261202/_meta/update_format_baseline_10.py --apply
退出码：0 = 校验/写入通过；1 = 前提不满足（有意外行变化等）。
"""
import argparse
import hashlib
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[4]
BASELINE = REPO / "scripts/linux/format_baseline.txt"
META = Path(__file__).resolve().parent
BEFORE_COPY = META / "format_baseline.before.txt"

FILES = [
    "src/include/bustub_replica/archive_coordinator.h",
    "src/include/bustub_replica/replica_app.h",
    "src/include/bustub_replica/replica_archive_service.h",
    "src/include/bustub_replica/replica_builder.h",
    "src/include/bustub_replica/replica_readiness.h",
    "src/include/replication/filesystem_retry.h",
    "src/include/replication/snapshot_archiver.h",
    "src/include/replication/wal_archive.h",
    "src/include/replication/wal_log.h",
    "src/replication/wal_log.cpp",
]


def sha256_of(p: Path) -> str:
    h = hashlib.sha256()
    h.update(p.read_bytes())
    return h.hexdigest()


def counts(lines):
    n = c = d = 0
    for line in lines:
        parts = line.split()
        if len(parts) < 3 or parts[0] not in ("clean", "debt"):
            continue
        n += 1
        if parts[0] == "clean":
            c += 1
        else:
            d += 1
    return n, c, d


def main() -> int:
    ap = argparse.ArgumentParser()
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--check", action="store_true")
    g.add_argument("--apply", action="store_true")
    args = ap.parse_args()

    raw = BASELINE.read_bytes().decode("utf-8")
    lines = raw.splitlines(keepends=True)

    new_hashes = {f: sha256_of(REPO / f) for f in FILES}
    wanted = {f: f"clean {new_hashes[f]} {f}" for f in FILES}

    out, changed, missing = [], [], set(FILES)
    for line in lines:
        parts = line.rstrip("\n").split()
        if len(parts) >= 3 and parts[0] in ("clean", "debt"):
            path = parts[2]
            if path in wanted:
                missing.discard(path)
                old = line.rstrip("\n")
                new = wanted[path]
                if old != new:
                    changed.append((path, old, new))
                out.append(new + "\n")
                continue
        out.append(line)

    if missing:
        print(f"[FAIL] 基线中找不到 {len(missing)} 条: {sorted(missing)}")
        return 1

    before_counts = counts(lines)
    after_counts = counts(out)
    print(f"[info] baseline={BASELINE.relative_to(REPO)}")
    print(f"[info] entries={len(lines)} 行；目标 10 行将更新，其余 {len(lines)-10} 行保持不变")
    print(f"[info] 计数 before: entries={before_counts[0]} clean={before_counts[1]} debt={before_counts[2]}")
    print(f"[info] 计数 after : entries={after_counts[0]} clean={after_counts[1]} debt={after_counts[2]}")

    expected_counts = (170, 96, 74)
    if after_counts != expected_counts:
        print(f"[FAIL] 计数与预期 {expected_counts} 不符")
        return 1
    if before_counts != (170, 89, 81):
        print(f"[WARN] 改前计数与 P2-0 结果 (170,89,81) 不同: {before_counts}（继续按实际记录）")
    if len(changed) != 10:
        print(f"[FAIL] 预期恰好 10 行变化，实际 {len(changed)} 行")
        return 1
    if len(out) != len(lines):
        print("[FAIL] 行数变化（条目数必须不变）")
        return 1

    print("\n== 10 行变化（old -> new，sha 只显示前 12） ==")
    for path, old, new in changed:
        print(f"  {path}")
        print(f"    - {old.split()[0]} {old.split()[1][:12]}…")
        print(f"    + {new.split()[0]} {new.split()[1][:12]}…")

    if args.check:
        # 校验：新内容恰好 = 旧内容替换这 10 行
        expect = []
        for line in lines:
            parts = line.rstrip("\n").split()
            if len(parts) >= 3 and parts[2] in wanted:
                expect.append(wanted[parts[2]] + "\n")
            else:
                expect.append(line)
        if expect == out:
            print("\n[check] PASS：只替换这 10 行，其余逐字节不变；未写盘")
            return 0
        print("\n[check] FAIL：替换结果与预期不一致")
        return 1

    # --apply
    if not BEFORE_COPY.is_file():
        shutil.copyfile(BASELINE, BEFORE_COPY)
        print(f"[apply] 已保存改前副本: {BEFORE_COPY.relative_to(REPO)}")
    tmp = BASELINE.with_suffix(".tmp")
    tmp.write_bytes("".join(out).encode("utf-8"))
    shutil.move(str(tmp), str(BASELINE))

    # 写后核验：与改前副本相比只有 10 行变化
    old_lines = BEFORE_COPY.read_bytes().decode("utf-8").splitlines()
    new_lines = BASELINE.read_bytes().decode("utf-8").splitlines()
    diffs = [(i, a, b) for i, (a, b) in enumerate(zip(old_lines, new_lines)) if a != b]
    print(f"\n[apply] 已写入 {BASELINE.relative_to(REPO)}")
    print(f"[apply] 写后核验：与改前副本差异 {len(diffs)} 行（预期 10）")
    if len(diffs) != 10 or len(old_lines) != len(new_lines):
        print("[FAIL] 写后核验失败")
        return 1
    print("[apply] PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
