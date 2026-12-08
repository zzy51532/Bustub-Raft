#!/usr/bin/env python3
"""P2-0：**定向**更新 format_baseline.txt 的 8 条 debt→clean（不重写无关条目）。

背景（49c §1.6）：clang-format 会改变文件 sha256；ratchet 规则要求 debt 文件内容变
就必须干净。P2-0 只把 8 个"P2 将触碰的 debt 文件"格式化到 clean，因此 baseline 只
允许这 8 行从 debt 改成 clean 并写入**格式化后**的 sha256；其余 162 行逐字节不动。

为什么不用 `format_check.sh --update-baseline`：它会把全 scope 170 个文件的当前
状态整体重写——当前工作区还有 10 个 P1-4 时代既有红（未格式化），全量重写会把它们
的漂移内容重新登记成 debt（=放宽 ratchet，49b §3.10.2 / P2-5b 明令禁止）。本脚本
只做定向替换，可用 `--check` 预演、`--restore` 从备份恢复。

用法（仓库根）：
  python3 artifacts/rollback/P2_B0_20261202/_meta/update_baseline_8.py --check
  python3 artifacts/rollback/P2_B0_20261202/_meta/update_baseline_8.py --apply
  python3 artifacts/rollback/P2_B0_20261202/_meta/update_baseline_8.py --restore
退出码：0 = 成功；1 = 校验失败（不写盘）；2 = 参数/文件错误。
"""
import argparse
import hashlib
import re
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[4]
BASELINE = REPO / "scripts/linux/format_baseline.txt"
BACKUP = Path(__file__).resolve().parent / "format_baseline.before.txt"

TARGETS = [
    "src/include/replication/raft_node.h",
    "src/include/replication/tcp_transport.h",
    "src/include/replication/readiness.h",
    "src/include/replication/snapshot_store.h",
    "src/replication/snapshot_store.cpp",
    "src/include/replication/replicated_wal.h",
    "test/replica/term_vote_lease_safety_test.cpp",
    "test/replica/replica_app_test.cpp",
]
LINE_RE = re.compile(r"^(clean|debt) ([0-9a-f]{64}) (\S+)$")


def sha256_of(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def parse(lines):
    entries = {}
    for idx, line in enumerate(lines):
        stripped = line.rstrip("\n")
        m = LINE_RE.match(stripped)
        if m:
            entries.setdefault(m.group(3), []).append((idx, m.group(1), m.group(2)))
    return entries


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true", help="只预演，不写盘")
    ap.add_argument("--apply", action="store_true", help="写入 baseline（先自动备份）")
    ap.add_argument("--restore", action="store_true", help="从 .before.txt 恢复 baseline")
    args = ap.parse_args()
    if sum([args.check, args.apply, args.restore]) != 1:
        print("用法：--check | --apply | --restore（三选一）", file=sys.stderr)
        return 2

    if args.restore:
        if not BACKUP.is_file():
            print(f"[baseline] 缺少备份：{BACKUP}", file=sys.stderr)
            return 1
        shutil.copy2(BACKUP, BASELINE)
        print(f"[baseline] 已从 {BACKUP} 恢复 {BASELINE.relative_to(REPO)}")
        return 0

    raw = BASELINE.read_bytes()
    text = raw.decode("utf-8")
    lines = text.splitlines(keepends=True)
    entries = parse(lines)
    total = sum(len(v) for v in entries.values())
    clean_n = sum(1 for line in lines if LINE_RE.match(line.rstrip("\n")) and line.startswith("clean "))
    debt_n = total - clean_n
    print(f"[baseline] before: entries={total} clean={clean_n} debt={debt_n} lines={len(lines)}")
    if total != 170 or clean_n + debt_n != 170:
        print(f"[baseline] FAIL：条目数异常（期望 170）", file=sys.stderr)
        return 1

    new_lines = list(lines)
    new_clean = clean_n
    changed = 0
    problems = []
    for path in TARGETS:
        hits = entries.get(path, [])
        if len(hits) != 1:
            problems.append(f"{path}: baseline 命中 {len(hits)} 条（应为 1）")
            continue
        idx, kind, old_hash = hits[0]
        src = REPO / path
        if not src.is_file():
            problems.append(f"{path}: 文件不存在")
            continue
        new_hash = sha256_of(src)
        new_line = f"clean {new_hash} {path}\n"
        if new_lines[idx] == new_line:
            print(f"[baseline] unchanged（已 clean 且哈希一致）：{path}")
            continue
        if kind == "debt":
            new_clean += 1
        new_lines[idx] = new_line
        changed += 1
        print(f"[baseline] {'debt' if kind == 'debt' else 'clean'} {old_hash[:12]}… -> clean {new_hash[:12]}… {path}")

    if problems:
        print("[baseline] FAIL：", file=sys.stderr)
        for p in problems:
            print("  - " + p, file=sys.stderr)
        return 1
    if changed != 8:
        print(f"[baseline] FAIL：实际变更行数 {changed} != 8", file=sys.stderr)
        return 1

    new_text = "".join(new_lines)
    new_total = total
    new_debt = new_total - new_clean
    print(f"[baseline] after : entries={new_total} clean={new_clean} debt={new_debt}（debt −{debt_n - new_debt}）")
    if new_clean + new_debt != 170:
        print("[baseline] FAIL：after 条目数异常", file=sys.stderr)
        return 1

    if args.check:
        print("[baseline] --check 通过（未写盘）")
        return 0

    shutil.copy2(BASELINE, BACKUP)
    tmp = BASELINE.with_suffix(".txt.p2tmp")
    tmp.write_bytes(new_text.encode("utf-8"))
    tmp.replace(BASELINE)
    # 写后校验：只允许 8 行变化（8 删 8 增），其余逐字节相同
    after_lines = BASELINE.read_text(encoding="utf-8").splitlines(keepends=True)
    if len(after_lines) != len(lines):
        print("[baseline] FAIL：行数变化", file=sys.stderr)
        return 1
    diff_idx = [i for i, (a, b) in enumerate(zip(lines, after_lines)) if a != b]
    if len(diff_idx) != 8:
        print(f"[baseline] FAIL：变化行 {len(diff_idx)} != 8 -> {diff_idx}", file=sys.stderr)
        return 1
    print(f"[baseline] 写后校验 OK：仅 {len(diff_idx)} 行变化（行号 {[i + 1 for i in diff_idx]}），共 170 条不变")
    print(f"[baseline] 备份：{BACKUP.relative_to(REPO)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
