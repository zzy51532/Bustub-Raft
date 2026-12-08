#!/usr/bin/env python3
"""P0-4 after 基线工具（capture / seal / verify）。

背景与定位：
- 上游任务：[`docs/整合/37_未完成项优先级与执行计划.md`](../../../../docs/整合/37_未完成项优先级与执行计划.md) §2 P0-4。
- before 回滚点：[`artifacts/rollback/dir1_c0_20261128/`](../../dir1_c0_20261128/)（方向一 C0 只读基线，66 文件）。
- 本目录是 2026-11-29 P0（P0-1..P0-6）完成后的 **after 回滚基线**：P0 收口后的当前工作区快照，
  作为"再往前/往后回滚"的落点，并给 `dir1_c0_to_p0.patch` 的逐文件对账提供 target 哈希。

本机约束：Git Bash 的 `sha256sum.exe`（winuxcmd 移植版）在 `-c`/stdin 上有偏差，
因此生成与校验统一用 Python hashlib，但产出**标准 GNU sha256sum 格式**，Linux/CI 可直接
`sha256sum -c SHA256SUMS` 复核；回滚演练（patch -p1）在 WSL Ubuntu 用 GNU patch 真跑。

子命令：
  inventory  仅打印/核对文件分组与数量（不写文件）
  capture    拷贝分组文件到 files/，生成 SHA256SUMS / FILELIST.tsv / GROUPS.tsv，
             做自校验 + 工作区对账 + 恢复 dry-run，写 _meta/ 证据
  seal       生成 TREE.sha256（checksum-of-checksums）、MAC.txt（记录完整性链）、_meta/keyfacts.tsv
  verify     独立复验：SHA256SUMS 逐文件 -> files/ 与工作区逐字节 -> 恢复 dry-run

只读约束：只读仓库源码，只写本基线目录（artifacts/rollback/p0_after_20261129/**）。
"""

from __future__ import annotations

import datetime as _dt
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

BASE = Path(__file__).resolve().parent.parent          # artifacts/rollback/p0_after_20261129
REPO = BASE.parent.parent.parent                        # repo root
C0 = REPO / "artifacts/rollback/dir1_c0_20261128"       # before 基线
TS_FMT = "%Y-%m-%d %H:%M:%S %z"

# ─────────────────────────── 分组清单（每组可追溯） ───────────────────────────


def load_dir1_c0_66() -> list[str]:
    """A 组：方向一 C0 66 文件（从 C0 FILELIST.tsv 读取，路径去掉 `files/` 前缀）。"""
    out: list[str] = []
    for line in (C0 / "FILELIST.tsv").read_text(encoding="utf-8").splitlines():
        if not line.strip() or line.startswith("path\t"):
            continue
        path = line.split("\t", 1)[0]
        assert path.startswith("files/"), path
        out.append(path[len("files/"):])
    assert len(out) == 66, len(out)
    return out


# B 组：P0-1..P0-6 改动文件并集（每项来源见 _meta/sources.md；去重后 40 个）。
P0_FILES: dict[str, list[str]] = {
    "P0-1/P0-3": [
        "src/include/replication/wal_log.h",
        "src/replication/wal_log.cpp",
        "test/recovery/wal_log_test.cpp",
        "test/recovery/install_atomicity_test.cpp",
        "test/replica/wal_timeline_test.cpp",
        "test/replica/object_store_test.cpp",
        "test/support/faulty_fs.h",
    ],
    "P0-2": [
        "scripts/linux/pitr_cli_e2e.py",
        "src/bustub_replica/archive_coordinator.cpp",
        "src/bustub_replica/replica_archive_service.cpp",
        "src/bustub_replica/replica_builder.cpp",
        "src/include/bustub_replica/archive_coordinator.h",
        "src/include/bustub_replica/replica_archive_service.h",
        "src/include/replication/wal_archive.h",
        "src/include/replication/wal_timeline.h",
        "src/replication/wal_archive.cpp",
        "src/replication/wal_timeline.cpp",
        "test/replica/archive_coordinator_test.cpp",
        "test/replica/replica_archive_service_test.cpp",
        "tools/bustub-pitr/main.cpp",
        "tools/bustub-pitr/pitr_restore.cpp",
        "tools/bustub-pitr/pitr_restore.h",
        "tools/bustub-pitr/pitr_test.cpp",
        "tools/bustub-pitr/README.md",
    ],
    "P0-5": [
        "src/include/replication/readiness.h",
        "src/replication/readiness.cpp",
        "src/include/bustub_replica/replica_readiness.h",
        "src/bustub_replica/replica_readiness.cpp",
        "test/recovery/recovery_e2e_test.cpp",
        "scripts/linux/verify_dir1.sh",
        "src/include/replication/raft_node.h",
        "src/replication/raft_node.cpp",
        "src/include/replication/tcp_transport.h",
        "src/bustub_replica/replica_builder.cpp",
        "tools/replicationd/replicationd.cpp",
        "src/replication/CMakeLists.txt",
        "src/bustub_replica/CMakeLists.txt",
        "test/replica/replica_app_test.cpp",
        "scripts/linux/ci.sh",
    ],
    "P0-6": [
        "scripts/linux/verify_pitr.sh",
        "scripts/linux/verify_backup.sh",
    ],
}

# C 组：CI / verify / 运维脚本（P0 门禁与恢复路径的可执行面）。
SCRIPTS: list[str] = [
    "scripts/linux/ci.sh",
    "scripts/linux/verify_dir1.sh",
    "scripts/linux/verify_phase6.sh",
    "scripts/linux/verify_phase5.sh",
    "scripts/linux/verify_p4.sh",
    "scripts/linux/verify_p5.sh",
    "scripts/linux/verify_backup.sh",
    "scripts/linux/verify_pitr.sh",
    "scripts/linux/check_layers.sh",
    "scripts/linux/format_check.sh",
    "scripts/linux/lint_docs.sh",
    "scripts/linux/pitr_restore.sh",
    "scripts/linux/pitr_test.py",
    "scripts/linux/pitr_cli_e2e.py",
    "scripts/linux/pitr_truncate_wal.py",
    "scripts/lint_docs.py",
    "scripts/linux/run_tests.sh",
]

# D 组：依据/完成报告文档（恢复语义与 P0 口径来源；不参与代码构建）。
DOCS: list[str] = [
    "docs/整合/32_系统SLO与一致性契约.md",
    "docs/整合/33_方向一正确性硬化方案.md",
    "docs/整合/34_崩溃矩阵与恢复语义.md",
    "docs/整合/35_方向一正确性硬化完成报告.md",
    "docs/整合/36_系统总体结构.md",
    "docs/整合/37_未完成项优先级与执行计划.md",
    "docs/整合/38_P0-5完成报告.md",
]


def groups() -> dict[str, list[str]]:
    """返回 {分组名: 文件列表}，组内有序、组间允许重叠（恢复拷贝按并集去重）。"""
    g: dict[str, list[str]] = {}
    g["A_dir1_c0_66"] = load_dir1_c0_66()
    for name, files in P0_FILES.items():
        g[f"B_{name}"] = list(files)
    g["C_scripts"] = list(SCRIPTS)
    g["D_docs"] = list(DOCS)
    return g


def union() -> list[str]:
    seen: dict[str, None] = {}
    for files in groups().values():
        for f in files:
            seen.setdefault(f, None)
    return list(seen)


# ─────────────────────────── 基础工具 ───────────────────────────


def now() -> str:
    return _dt.datetime.now().astimezone().strftime(TS_FMT)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write(path: Path, text: str) -> None:
    # 显式 newline="\n"：Windows 上 Path.write_text 默认翻成 CRLF，会破坏
    # SHA256SUMS / FILELIST.tsv 的跨平台可解析性。
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8", newline="\n")


def tree_digest(paths: list[Path], base: Path) -> str:
    lines = [
        f"{sha256_file(p)}  {p.relative_to(base).as_posix()}"
        for p in sorted(paths, key=lambda p: p.relative_to(base).as_posix())
    ]
    return sha256_bytes(("\n".join(lines) + "\n").encode("utf-8"))


def rel_missing() -> list[str]:
    return [f for f in union() if not (REPO / f).is_file()]


# ─────────────────────────── inventory ───────────────────────────


def cmd_inventory() -> int:
    missing = rel_missing()
    g = groups()
    u = union()
    print(f"repo = {REPO}")
    print(f"c0   = {C0}  exists={C0.is_dir()}")
    for name, files in g.items():
        print(f"{name}: {len(files)}")
    print(f"union(unique) = {len(u)}")
    by_dir: dict[str, int] = {}
    for f in u:
        top = f.split("/")[0] + "/" + (f.split("/")[1] if "/" in f else "")
        by_dir[top] = by_dir.get(top, 0) + 1
    for k in sorted(by_dir):
        print(f"  dir {k}: {by_dir[k]}")
    print(f"missing_files = {len(missing)}")
    for m in missing:
        print(f"  MISSING {m}")
    # A vs B/C/D 重叠（重叠说明该文件既是方向一基线又是 P0 改动面）
    a = set(g["A_dir1_c0_66"])
    b = {f for k, v in g.items() if k.startswith("B_") for f in v}
    c, d = set(g["C_scripts"]), set(g["D_docs"])
    print(f"overlap A∩B = {len(a & b)}")
    for f in sorted(a & b):
        print(f"  A&B {f}")
    print(f"overlap A∩C = {len(a & c)}; B∩C = {len(b & c)}; new_vs_A = {len(set(u) - a)}")
    print(f"P0_union(B) = {len(b)}")
    return 0 if not missing else 1


# ─────────────────────────── capture ───────────────────────────


def cmd_capture() -> int:
    missing = rel_missing()
    if missing:
        print(f"FATAL: {len(missing)} 个清单文件不存在，基线中止（不做部分拷贝）：")
        for m in missing:
            print(f"  - {m}")
        return 1
    started = now()
    base = BASE
    files_dir = base / "files"
    if files_dir.exists():
        shutil.rmtree(files_dir)
    files_dir.mkdir(parents=True)
    (base / "_meta").mkdir(exist_ok=True)

    groups_map = groups()
    log: list[str] = [f"start_ts = {started}", f"repo = {REPO}", f"base = {base}"]

    for rel in union():
        dst = files_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(REPO / rel, dst)
    log.append(f"copied_files = {len(union())}")

    # GROUPS.tsv：分组 -> 文件（含重叠，说明每个文件为什么被收）
    glines = ["group\tpath"]
    for name, files in groups_map.items():
        for f in files:
            glines.append(f"{name}\t{f}")
    write(base / "GROUPS.tsv", "\n".join(glines) + "\n")

    sums: list[str] = []
    flines = ["path\tbytes\tmtime\tsha256"]
    for rel in sorted(union()):
        p = files_dir / rel
        h = sha256_file(p)
        sums.append(f"{h}  files/{rel}")
        mt = _dt.datetime.fromtimestamp(os.stat(p).st_mtime).astimezone().strftime(TS_FMT)
        flines.append(f"files/{rel}\t{p.stat().st_size}\t{mt}\t{h}")
    write(base / "SHA256SUMS", "\n".join(sums) + "\n")
    write(base / "FILELIST.tsv", "\n".join(flines) + "\n")
    log.append(f"filelist_rows = {len(flines) - 1}")

    # 自校验（SHA256SUMS 逐行；等价 sha256sum -c）
    ok, bad = 0, []
    for line in (base / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        h, rel = line.split("  ", 1)
        p = base / rel
        if p.is_file() and sha256_file(p) == h:
            ok += 1
        else:
            bad.append(rel)
    log.append(f"sha256_self_check = OK:{ok} FAILED:{len(bad)}")
    if bad:
        log.append("self_check_failed = " + ", ".join(bad))

    # 工作区对账：files/ 与当前工作区逐字节（应该是 100% SAME：基线=当前树）
    same, diff, absent = 0, [], []
    cmp_lines = []
    for rel in sorted(union()):
        cur = REPO / rel
        if not cur.is_file():
            absent.append(rel)
            cmp_lines.append(f"ABSENT\t{rel}")
            continue
        if sha256_file(files_dir / rel) == sha256_file(cur):
            same += 1
            cmp_lines.append(f"SAME\t{rel}")
        else:
            diff.append(rel)
            cmp_lines.append(f"DIFF\t{rel}")
    log.append(f"workspace_compare = SAME:{same} DIFF:{len(diff)} ABSENT:{len(absent)}")
    write(base / "_meta" / "workspace_compare.log", "\n".join(cmp_lines) + "\n")

    # 恢复 dry-run：files/ -> 临时目录（模拟仓库根）-> 逐字节比对基线
    with tempfile.TemporaryDirectory(prefix="p0_after_dryrun_") as td:
        tmp = Path(td)
        for rel in union():
            dst = tmp / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(files_dir / rel, dst)
        dr_same, dr_diff = 0, []
        dr_lines = []
        for rel in sorted(union()):
            if sha256_file(tmp / rel) == sha256_file(files_dir / rel):
                dr_same += 1
                dr_lines.append(f"SAME\t{rel}")
            else:
                dr_diff.append(rel)
                dr_lines.append(f"DIFF\t{rel}")
        log.append(f"restore_dryrun = SAME:{dr_same} DIFF:{len(dr_diff)}")
        write(base / "_meta" / "dryrun_diff.log", "\n".join(dr_lines) + "\n")
        # 目录级 diff -r（Windows 的 winuxcmd diff 移植版即便无差异也会逐文件打印
        # "diff ..." 噪声；rc=0 才是判据，Linux/GNU diff 的权威复核见 DRYRUN.log §3）。
        try:
            out = subprocess.run(
                ["diff", "-r", "-q", str(files_dir), str(tmp)],
                capture_output=True, text=True, encoding="utf-8", errors="replace",
                timeout=120,
            )
            if out.returncode == 0:
                body = (f"$ diff -r -q {files_dir} {tmp}\n"
                        f"rc=0 (no differences; winuxcmd port emits one comparison line per file)\n")
            else:
                body = (out.stdout or "") + (out.stderr or "")
            write(base / "_meta" / "dryrun_tree_diff.log", body)
            log.append(f"dryrun_tree_diff = rc={out.returncode}" + ("" if out.returncode == 0 else " (diff reported differences)"))
        except Exception as exc:  # noqa: BLE001 - 工具缺失时降级说明
            write(base / "_meta" / "dryrun_tree_diff.log", f"skipped: {exc}\n")
            log.append(f"dryrun_tree_diff = skipped ({exc})")

    write(base / "_meta" / "stepA.log", "\n".join(log) + "\n")
    write(base / "_meta" / "dir_counts.tsv",
          "group\tfiles\n" + "\n".join(f"{k}\t{len(v)}" for k, v in groups_map.items())
          + f"\nunion\t{len(union())}\n")
    print("\n".join(log))
    return 0 if (not bad and not diff and not absent and not dr_diff) else 1


# ─────────────────────────── seal ───────────────────────────


def cmd_seal() -> int:
    base = BASE
    files = sorted((base / "files").rglob("*"))
    files = [p for p in files if p.is_file()]
    # base 传 files/：摘要行是 "<sha>  <仓库相对路径>"（不带 files/ 前缀），
    # 避免与 SHA256SUMS 自身逐行相同（那样 tree_digest 就退化成 SHA256SUMS 的 hash）。
    digest = tree_digest(files, base / "files")
    write(base / "TREE.sha256",
          f"{digest}  tree(files/)  # sha256 of the sorted checksum listing\n")

    def mac(dst: str) -> str:
        return sha256_file(base / dst)

    chain = ["SHA256SUMS", "FILELIST.tsv", "GROUPS.tsv", "TREE.sha256", "MANIFEST.md", "DRYRUN.log"]
    lines = [
        "# MAC.txt — P0-4 after 基线记录完整性链（Manifest Authenticity Chain）",
        "#",
        "# 说明：本文件是“校验和的校验和”，用于发现基线目录内记录被单点篡改/丢失；",
        "# 它不是密钥型 MAC（本仓没有密钥管理），因此只提供**完整性**证据，不提供**真实性**。",
        f"# 生成时间：{now()}",
        "# 生成工具：baseline.py seal（python3 hashlib）",
        "#",
        "# 复核方式（在基线目录执行）：",
        "#   python3 _meta/baseline.py verify",
        "#",
        "# 格式：mac <sha256>  <相对基线目录的路径>",
        "",
    ]
    for f in chain:
        if (base / f).is_file():
            lines.append(f"mac {mac(f)}  {f}")
    write(base / "MAC.txt", "\n".join(lines) + "\n")

    # keyfacts：把关键数字落成机器可读表
    fl = (base / "FILELIST.tsv").read_text(encoding="utf-8").splitlines()
    total_bytes = sum(int(line.split("\t")[1]) for line in fl[1:] if line.strip())
    facts = [
        "key\tvalue",
        "baseline\tp0_after_20261129",
        f"sealed_at\t{now()}",
        f"file_count\t{len(fl) - 1}",
        f"total_bytes\t{total_bytes}",
        f"tree_digest\t{digest}",
        "mac_chain_files\t" + ", ".join(f for f in chain if (base / f).is_file()),
    ]
    write(base / "_meta" / "keyfacts.tsv", "\n".join(facts) + "\n")
    print("\n".join(facts))
    return 0


# ─────────────────────────── verify ───────────────────────────


def cmd_verify() -> int:
    base = BASE
    ok, bad = 0, []
    for line in (base / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        h, rel = line.split("  ", 1)
        p = base / rel
        if p.is_file() and sha256_file(p) == h:
            ok += 1
        else:
            bad.append(rel)
    same, diff, absent = 0, [], []
    for rel in sorted(union()):
        cur = REPO / rel
        if not cur.is_file():
            absent.append(rel)
        elif sha256_file(base / "files" / rel) == sha256_file(cur):
            same += 1
        else:
            diff.append(rel)
    with tempfile.TemporaryDirectory(prefix="p0_after_verify_") as td:
        tmp = Path(td)
        for rel in union():
            dst = tmp / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(base / "files" / rel, dst)
        dr_same = sum(1 for rel in union()
                      if sha256_file(tmp / rel) == sha256_file(base / "files" / rel))
        dr_diff = len(union()) - dr_same
    # MAC 链复核
    mac_bad = []
    mac_path = base / "MAC.txt"
    if mac_path.is_file():
        for line in mac_path.read_text(encoding="utf-8").splitlines():
            if not line.startswith("mac "):
                continue
            # 行格式：`mac <sha256>  <相对基线目录的路径>`（两个空格分隔 sha 与路径）
            digest_part, _, rel = line[4:].partition("  ")
            h = digest_part.strip()
            p = base / rel.strip()
            if not p.is_file() or sha256_file(p) != h:
                mac_bad.append(rel.strip())
    lines = [
        f"verify_at = {now()}",
        f"sha256_self_check = OK:{ok} FAILED:{len(bad)}",
        f"workspace_compare = SAME:{same} DIFF:{len(diff)} ABSENT:{len(absent)}",
        f"restore_dryrun = SAME:{dr_same} DIFF:{dr_diff}",
        f"mac_chain = OK:{'yes' if not mac_bad else 'no'} BAD:{len(mac_bad)}",
    ]
    print("\n".join(lines))
    if bad or diff or absent or dr_diff or mac_bad:
        print("RESULT: FAIL")
        return 1
    print("RESULT: PASS")
    (base / "_meta").mkdir(exist_ok=True)
    write(base / "_meta" / "verify.log", "\n".join(lines) + "\nRESULT: PASS\n")
    return 0


def main() -> int:
    if len(sys.argv) != 2 or sys.argv[1] not in {"inventory", "capture", "seal", "verify"}:
        print(__doc__)
        return 2
    return {"inventory": cmd_inventory, "capture": cmd_capture,
            "seal": cmd_seal, "verify": cmd_verify}[sys.argv[1]]()


if __name__ == "__main__":
    sys.exit(main())
