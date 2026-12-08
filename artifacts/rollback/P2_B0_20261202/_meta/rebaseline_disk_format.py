#!/usr/bin/env python3
"""P2-0：disk_format.sha256 的**定向**格式化重基线（仅 2 个文件，不重写无关条）。

背景：`snapshot_store.h` / `snapshot_store.cpp` 属于 Phase 5 冻结的 "disk 25" 文件集合
（`artifacts/ci/p5_s1_baseline/disk_format.sha256` 逐文件 sha256 钉死），`verify_dir1.sh S3b`
与 `verify_phase6.sh C1` 都按该清单比对当前文件哈希。P2-0 对这两个文件做的是
**纯 clang-format 格式化**（代码 token 流逐 token 相等、注释文字不变、落盘格式常量未动，
见 artifacts/rollback/P2_B0_20261202/_meta/evidence/pure_format_proof.txt），文件字节因此
变化。按仓库既有做法（`artifacts/ci/readability_p0_20261202/`：P0 注释改动同样重基线
sql_state_machine.cpp；更早的 C2/C3/C4/P7-P2a 等同理），只更新这 2 条哈希并在文件头
追加一条重基线说明；其余 23 条逐字节不动。原文件是 CRLF 行尾，这里原样保留。

用法（仓库根）：
  python3 artifacts/rollback/P2_B0_20261202/_meta/rebaseline_disk_format.py --check
  python3 artifacts/rollback/P2_B0_20261202/_meta/rebaseline_disk_format.py --apply
退出码：0 = 成功；1 = 校验失败（不写盘）；2 = 参数错误。
"""
import argparse
import hashlib
import re
import shutil
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[4]
DISK = REPO / "artifacts/ci/p5_s1_baseline/disk_format.sha256"
EVID = REPO / "artifacts/ci/p2_0_20261202"
BEFORE_COPY = EVID / "disk_format.sha256.before"
AFTER_COPY = EVID / "disk_format.sha256.after"

TARGETS = [
    "src/include/replication/snapshot_store.h",
    "src/replication/snapshot_store.cpp",
]
LINE_RE = re.compile(r"^([0-9a-f]{64})\s+(\S+)$")
HEADER_MARK = "# P2-0 format rebaseline"


def sha256_of(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--apply", action="store_true")
    args = ap.parse_args()
    if sum([args.check, args.apply]) != 1:
        print("用法：--check | --apply（二选一）", file=sys.stderr)
        return 2

    if not BEFORE_COPY.is_file():
        print(f"[disk] 缺少 before 快照：{BEFORE_COPY}", file=sys.stderr)
        return 1
    original = BEFORE_COPY.read_bytes()
    if DISK.read_bytes() != original:
        print("[disk] FAIL：当前 disk_format.sha256 与 before 快照不一致（可能已重基线过）", file=sys.stderr)
        return 1

    eol = "\r\n" if b"\r\n" in original else "\n"
    lines = original.decode("utf-8").replace("\r\n", "\n").replace("\r", "\n").splitlines()
    print(f"[disk] 行尾={eol!r}，共 {len(lines)} 行（含注释），目标 {len(TARGETS)} 个文件")

    new_lines = list(lines)
    changed = 0
    problems = []
    for path in TARGETS:
        idxs = []
        for i, line in enumerate(new_lines):
            m = LINE_RE.match(line)
            if m and m.group(2) == path:
                idxs.append(i)
        if len(idxs) != 1:
            problems.append(f"{path}: 命中 {len(idxs)} 条（应为 1）")
            continue
        idx = idxs[0]
        src = REPO / path
        if not src.is_file():
            problems.append(f"{path}: 文件不存在")
            continue
        new_hash = sha256_of(src)
        new_line = f"{new_hash}  {path}"
        old_hash = new_lines[idx].split()[0]
        if old_hash == new_hash:
            print(f"[disk] unchanged：{path}")
            continue
        new_lines[idx] = new_line
        changed += 1
        print(f"[disk] {old_hash[:12]}… -> {new_hash[:12]}…  {path}")
    if problems:
        print("[disk] FAIL：", file=sys.stderr)
        for p in problems:
            print("  - " + p, file=sys.stderr)
        return 1
    if changed != 2:
        print(f"[disk] FAIL：实际变更 {changed} 条 != 2", file=sys.stderr)
        return 1

    comment = [
        f"{HEADER_MARK}（2026-12-02，P2-0 / 49c §1.6）：`snapshot_store.h` / `snapshot_store.cpp` 仅做",
        "# clang-format 19.1.5 纯格式化（代码 token 流逐 token 相等、落盘格式常量/布局未动；",
        "# 见 artifacts/rollback/P2_B0_20261202/REPORT.md 与 _meta/evidence/pure_format_proof.txt），",
        "# 文件字节变化故只重基线这 2 条哈希；其余 23 个文件哈希未变。",
    ]
    new_text = eol.join(comment + new_lines) + eol

    if args.check:
        print("[disk] --check 通过（未写盘）：将追加 4 行说明 + 改写 2 条哈希")
        return 0

    EVID.mkdir(parents=True, exist_ok=True)
    tmp = DISK.with_suffix(".sha256.p2tmp")
    tmp.write_bytes(new_text.encode("utf-8"))
    tmp.replace(DISK)
    shutil.copy2(DISK, AFTER_COPY)
    # 写后校验：+4 行注释、仅 2 条哈希行变化，其余逐字节相同
    after_lines = DISK.read_bytes().decode("utf-8").replace("\r\n", "\n").splitlines()
    body = after_lines[4:]
    diff_idx = [i for i, (a, b) in enumerate(zip(lines, body)) if a != b]
    if len(after_lines) != len(lines) + 4 or len(diff_idx) != 2:
        print(f"[disk] FAIL：写后校验异常（lines {len(lines)}->{len(after_lines)}, changed={len(diff_idx)}）",
              file=sys.stderr)
        return 1
    print(f"[disk] 写后校验 OK：+4 行注释、仅 2 条哈希变化（原行号 {[i + 1 for i in diff_idx]}）")
    print(f"[disk] before/after 证据：{BEFORE_COPY.relative_to(REPO)} / {AFTER_COPY.relative_to(REPO)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
