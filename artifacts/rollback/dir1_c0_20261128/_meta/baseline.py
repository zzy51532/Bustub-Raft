#!/usr/bin/env python3
"""方向一 C0 只读基线工具（capture / seal / verify）。

背景：本机 Git Bash 的 sha256sum.exe（winuxcmd 移植版）在 `-c` 与 stdin 处理上有偏差，
因此基线生成与校验统一用 Python hashlib 实现，产出的仍是**标准 GNU sha256sum 格式**
（`<sha256>  <path>`），Linux/CI 上可直接 `sha256sum -c SHA256SUMS` 复核。

子命令：
  capture  拷贝 60 个关键源码文件到 files/，生成 SHA256SUMS / FILELIST.tsv，
           并做“工作区对账 + 恢复 dry-run + 目录级 diff”，写 _meta/ 证据。
  seal     生成 TREE.sha256（checksum-of-checksums）与 MAC.txt（记录完整性链），
           以及 _meta/keyfacts.tsv。
  verify   独立复验：SHA256SUMS 逐文件 → files/ 与工作区逐字节 → 恢复 dry-run。

只读约束：本脚本只读取仓库源码，只写 artifacts/rollback/dir1_c0_20261128/**。
用法：
  python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py capture
  python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py seal
  python3 artifacts/rollback/dir1_c0_20261128/_meta/baseline.py verify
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

BASE = Path(__file__).resolve().parent.parent
ROOT = BASE.parent.parent.parent

# 关键源码清单（方向一 C0 契约/不变量/崩溃矩阵所依赖的代码面；共 60 个文件）
FILES: list[str] = [
    # 1) 核心 10 文件（任务指定阅读面）
    "src/include/replication/raft_node.h",
    "src/replication/raft_node.cpp",
    "src/include/replication/wal_writer.h",
    "src/replication/wal_writer.cpp",
    "src/include/replication/snapshot_service.h",
    "src/replication/snapshot_service.cpp",
    "src/include/replication/snapshot_store.h",
    "src/replication/snapshot_store.cpp",
    "src/include/bustub_replica/replica_app.h",
    "src/bustub_replica/replica_app.cpp",
    # 2) 落盘格式 / 恢复语义支撑（崩溃矩阵解码基础）
    "src/include/replication/wal_record.h",
    "src/replication/wal_record.cpp",
    "src/include/replication/wal_log.h",
    "src/replication/wal_log.cpp",
    "src/include/replication/wal_storage.h",
    "src/include/replication/wal_entry.h",
    "src/include/replication/wal_file.h",
    "src/replication/wal_file.cpp",
    "src/include/replication/hard_state.h",
    "src/replication/hard_state.cpp",
    "src/include/replication/snapshot_file.h",
    "src/replication/snapshot_file.cpp",
    "src/include/replication/state_machine_host.h",
    "src/replication/state_machine_host.cpp",
    "src/include/replication/log_store.h",
    "src/include/replication/raft_state.h",
    "src/include/replication/fault_injection.h",
    "src/replication/fault_injection.cpp",
    # 3) 装配 / 生命周期 / 旁路归档（RPO/RTO 与恢复接线）
    "src/include/bustub_replica/replica_builder.h",
    "src/bustub_replica/replica_builder.cpp",
    "src/include/bustub_replica/archive_coordinator.h",
    "src/bustub_replica/archive_coordinator.cpp",
    "src/include/bustub_replica/replica_archive_service.h",
    "src/bustub_replica/replica_archive_service.cpp",
    # 4) 协议 / 读一致性面 / 就绪端点
    "src/include/replication/client_messages.h",
    "src/include/replication/raft_messages.h",
    "src/include/bustub_replica/sql_replica_service.h",
    "src/bustub_replica/sql_replica_service.cpp",
    "src/include/replication/http_server.h",
    "src/replication/http_server.cpp",
    # 5) 崩溃/耐久/一致性测试（C1–C8 新增用例的宿主文件）
    "test/recovery/crash_matrix_test.cpp",
    "test/recovery/durability_test.cpp",
    "test/recovery/fault_injection_test.cpp",
    "test/recovery/dst_test.cpp",
    "test/recovery/dst_sim.h",
    "test/recovery/wal_log_test.cpp",
    "test/recovery/wal_file_test.cpp",
    "test/recovery/snapshot_state_test.cpp",
    "test/recovery/chunked_snapshot_test.cpp",
    "test/recovery/multi_node_test.cpp",
    "test/recovery/linearizability_test.cpp",
    "test/replica/raft_p0_regression_test.cpp",
    "test/replica/replica_app_test.cpp",
    "test/replica/replica_embedded_test.cpp",
    # 6) 工具入口（生命周期/就绪/CLI 配置面/PITR；RTO 与配置口径来源）
    "tools/replicationd/replicationd.cpp",
    "tools/bustub-replica/options.cpp",
    "tools/bustub-sql-client/main.cpp",
    "tools/bustub-pitr/pitr_restore.cpp",
    # 7) 门禁脚本（CI 接线与 SLO 验收入口）
    "scripts/linux/ci.sh",
    "scripts/linux/verify_phase6.sh",
    "scripts/linux/verify_p4.sh",
    "scripts/linux/verify_p5.sh",
    # 8) 本方向的依据文档（上游口径）
    "docs/整合/28_Phase6完成报告.md",
    "docs/整合/29_Phase7_P3_S3真实适配.md",
    "docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md",
    "docs/整合/31_Phase7_P4c_coverage.md",
]

TS_FMT = "%Y-%m-%d %H:%M:%S %z"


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
    # 显式 newline="\n"：Windows 上 Path.write_text 默认会把 \n 翻成 \r\n，
    # 会破坏 SHA256SUMS / FILELIST.tsv 的跨平台可解析性。
    path.write_text(text, encoding="utf-8", newline="\n")


def tree_digest(paths: list[Path], base: Path) -> str:
    """目录树摘要 = sha256(按相对路径排序的 `sha256  relpath` 行)。"""
    lines = [f"{sha256_file(p)}  {p.relative_to(base).as_posix()}" for p in sorted(paths, key=lambda p: p.relative_to(base).as_posix())]
    return sha256_bytes(("\n".join(lines) + "\n").encode("utf-8"))


def check_prereqs() -> None:
    missing = [f for f in FILES if not (ROOT / f).is_file()]
    if missing:
        print(f"FATAL: {len(missing)} 个清单文件不存在，基线中止（不做部分拷贝）：")
        for m in missing:
            print(f"  - {m}")
        sys.exit(1)


def cmd_capture() -> int:
    check_prereqs()
    started = now()
    log_lines: list[str] = [f"start_ts = {started}", f"root = {ROOT}", f"base = {BASE}"]

    files_dir = BASE / "files"
    if files_dir.exists():
        shutil.rmtree(files_dir)
    files_dir.mkdir(parents=True)
    (BASE / "_meta").mkdir(exist_ok=True)

    for rel in FILES:
        dst = files_dir / rel
        dst.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(ROOT / rel, dst)
    log_lines.append(f"copied_files = {len(FILES)}")

    # ---- SHA256SUMS：GNU sha256sum 格式，路径前缀 files/ ----
    sums_lines: list[str] = []
    filelist_lines: list[str] = ["path\tbytes\tmtime\tsha256"]
    for rel in sorted(FILES):
        p = files_dir / rel
        h = sha256_file(p)
        sums_lines.append(f"{h}  files/{rel}")
        mt = _dt.datetime.fromtimestamp(os.stat(p).st_mtime).astimezone().strftime(TS_FMT)
        filelist_lines.append(f"files/{rel}\t{p.stat().st_size}\t{mt}\t{h}")
    sha_sums_path = BASE / "SHA256SUMS"
    write(sha_sums_path, "\n".join(sums_lines) + "\n")
    write(BASE / "FILELIST.tsv", "\n".join(filelist_lines) + "\n")
    log_lines.append(f"filelist_rows = {len(filelist_lines) - 1}")

    # ---- 自校验（用 python 逐行解析 SHA256SUMS，等价 sha256sum -c）----
    self_ok = 0
    self_bad: list[str] = []
    for line in sha_sums_path.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        h, rel = line.split("  ", 1)
        p = BASE / rel
        if p.is_file() and sha256_file(p) == h:
            self_ok += 1
        else:
            self_bad.append(rel)
    log_lines.append(f"sha256_self_check = OK:{self_ok} FAILED:{len(self_bad)}")
    if self_bad:
        log_lines.append("self_check_failed_files = " + ", ".join(self_bad))
        write(BASE / "_meta" / "stepA.log", "\n".join(log_lines) + "\n")
        print("\n".join(log_lines))
        return 1

    # ---- 工作区对账：基线副本 vs 当前工作区逐字节 ----
    ws_log: list[str] = []
    ws_same = ws_diff = 0
    for rel in sorted(FILES):
        a = files_dir / rel
        b = ROOT / rel
        if b.is_file() and sha256_file(a) == sha256_file(b):
            ws_log.append(f"SAME\t{rel}")
            ws_same += 1
        else:
            ws_log.append(f"DIFF\t{rel}")
            ws_diff += 1
    write(BASE / "_meta" / "workspace_compare.log", "\n".join(ws_log) + "\n")
    log_lines.append(f"workspace_compare = SAME:{ws_same} DIFF:{ws_diff}")

    # ---- 恢复 dry-run：files/ → 临时目录，再与工作区逐字节比较 ----
    dry_log: list[str] = []
    dry_same = dry_diff = 0
    with tempfile.TemporaryDirectory(prefix="dir1_c0_restore_") as tmp:
        tmp_root = Path(tmp)
        # 模拟“把 files/ 覆盖回仓库根”：逐文件复制到 tmp_root/<相对路径>
        for rel in sorted(FILES):
            dst = tmp_root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(files_dir / rel, dst)
        for rel in sorted(FILES):
            restored = tmp_root / rel
            live = ROOT / rel
            if sha256_file(restored) == sha256_file(live):
                dry_log.append(f"SAME\t{rel}")
                dry_same += 1
            else:
                dry_log.append(f"DIFF\t{rel}")
                dry_diff += 1
        write(BASE / "_meta" / "dryrun_diff.log", "\n".join(dry_log) + "\n")
        # 目录级 diff -r（逐顶层目录；WinuxCmd diff 会打印 header，按退出码判定）
        tree_log: list[str] = []
        tree_bad = 0
        top_dirs = sorted({rel.split("/")[0] for rel in FILES})
        for d in top_dirs:
            src = files_dir / d
            dst = tmp_root / d
            proc = subprocess.run(
                ["diff", "-r", str(src), str(dst)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
            tree_log.append(f"diff -r {d} rc={proc.returncode}")
            if proc.returncode != 0:
                tree_log.append(proc.stdout.strip())
                tree_log.append(proc.stderr.strip())
                tree_bad += 1
        write(BASE / "_meta" / "dryrun_tree_diff.log", "\n".join(tree_log) + "\n")
    log_lines.append(f"restore_dryrun = SAME:{dry_same} DIFF:{dry_diff}")
    log_lines.append(f"dryrun_tree_diff = {'clean (0 differences)' if tree_bad == 0 else f'DIRTY ({tree_bad} dirs)'}")

    total_bytes = sum((files_dir / rel).stat().st_size for rel in FILES)
    log_lines.append(f"total_bytes = {total_bytes}")

    # ---- 目录分布 ----
    dir_counts = ["dir\tfiles\tbytes"]
    for d in [
        "src/include/replication", "src/replication", "src/include/bustub_replica",
        "src/bustub_replica", "test/recovery", "test/replica",
        "tools/replicationd", "tools/bustub-replica", "tools/bustub-sql-client", "tools/bustub-pitr",
        "scripts/linux", "docs/整合",
    ]:
        members = [rel for rel in FILES if rel.startswith(d + "/")]
        nbytes = sum((files_dir / rel).stat().st_size for rel in members)
        dir_counts.append(f"{d}\t{len(members)}\t{nbytes}")
    write(BASE / "_meta" / "dir_counts.tsv", "\n".join(dir_counts) + "\n")
    log_lines.append("dir_counts:")
    log_lines.extend(dir_counts)

    # ---- guard：不允许变化的区域树指纹（不在快照内，只留证据）----
    guard = ["guard\tvalue"]
    for d in ["third_party", "cmake", "build_support"]:
        dpath = ROOT / d
        if dpath.exists():
            paths = [p for p in dpath.rglob("*") if p.is_file()]
            guard.append(f"{d}_file_count\t{len(paths)}")
            guard.append(f"{d}_tree_digest\t{tree_digest(paths, dpath)}")
    write(BASE / "_meta" / "guard.tsv", "\n".join(guard) + "\n")
    log_lines.append("guard:")
    log_lines.extend(guard)

    log_lines.append(f"stepA_done_ts = {now()}")
    passed = self_ok == len(FILES) and ws_diff == 0 and dry_diff == 0 and tree_bad == 0
    log_lines.append(f"RESULT: {'PASS' if passed else 'FAILED'}")
    write(BASE / "_meta" / "stepA.log", "\n".join(log_lines) + "\n")
    print("\n".join(log_lines))
    return 0 if passed else 1


def cmd_seal() -> int:
    capture_log = BASE / "_meta" / "stepA.log"
    if not capture_log.is_file() or "RESULT: PASS" not in capture_log.read_text(encoding="utf-8"):
        print("FATAL: stepA 未 PASS，拒绝 seal")
        return 1

    meta = BASE / "_meta"
    sealed_at = now()
    keyfacts = ["key\tvalue", f"baseline\tdir1_c0_20261128", f"sealed_at\t{sealed_at}"]
    # 从 stepA.log 抽取关键事实
    for line in capture_log.read_text(encoding="utf-8").splitlines():
        for key in ("start_ts", "stepA_done_ts", "copied_files", "filelist_rows",
                    "sha256_self_check", "workspace_compare", "restore_dryrun",
                    "dryrun_tree_diff", "total_bytes"):
            if line.startswith(f"{key} = "):
                keyfacts.append(f"{key}\t{line.split(' = ', 1)[1]}")

    # TREE.sha256：对所有副本按相对路径排序的 checksum 清单再取一次 sha256
    files_dir = BASE / "files"
    rels = sorted(p.relative_to(files_dir).as_posix() for p in files_dir.rglob("*") if p.is_file())
    lines = [f"{sha256_file(files_dir / rel)}  {rel}" for rel in rels]
    body = ("\n".join(lines) + "\n").encode("utf-8")
    root_digest = sha256_bytes(body)
    write(BASE / "TREE.sha256", f"{root_digest}  tree(files/)  # sha256 of the sorted checksum listing\n")
    keyfacts.append(f"file_count\t{len(rels)}")
    keyfacts.append(f"tree_digest\t{root_digest}")

    # 目录级摘要（每个顶层目录一棵树）
    for top in sorted({rel.split("/")[0] for rel in rels}):
        sub = [files_dir / rel for rel in rels if rel.startswith(top + "/")]
        keyfacts.append(f"dir_digest[{top}]\t{tree_digest(sub, files_dir)}")

    # MAC.txt：记录完整性链（checksum-of-checksums，不是密钥 MAC）
    chain_targets = ["SHA256SUMS", "FILELIST.tsv", "TREE.sha256", "MANIFEST.md", "DRYRUN.log"]
    missing = [t for t in chain_targets if not (BASE / t).is_file()]
    mac_lines = [
        "# MAC.txt — 方向一 C0 基线记录完整性链（Manifest Authenticity Chain）",
        "#",
        "# 说明：本文件是“校验和的校验和”，用于发现基线目录内记录被单点篡改/丢失；",
        f"# 它不是密钥型 MAC（本仓没有密钥管理），因此只提供**完整性**证据，不提供**真实性**。",
        f"# 生成时间：{sealed_at}",
        f"# 生成工具：{Path(__file__).name} seal（python3 hashlib）",
        "#",
        "# 复核方式（在基线目录执行）：",
        "#   python3 _meta/baseline.py verify",
        "#   sha256sum -c <(grep -v '^#' MAC.txt | grep -v '^$' | sed 's/^mac //')   # Linux（如需手工复核）",
        "#",
        "# 格式：mac <sha256>  <相对基线目录的路径>",
        "",
    ]
    for t in chain_targets:
        if (BASE / t).is_file():
            mac_lines.append(f"mac {sha256_file(BASE / t)}  {t}")
        else:
            mac_lines.append(f"mac MISSING  {t}")
    if missing:
        mac_lines.insert(0, f"# WARNING: 以下链文件在 seal 时尚不存在：{', '.join(missing)}")
    write(BASE / "MAC.txt", "\n".join(mac_lines) + "\n")
    keyfacts.append(f"mac_chain_files\t{', '.join(t for t in chain_targets if (BASE / t).is_file())}")
    keyfacts.append(f"mac_digest\t{sha256_file(BASE / 'MAC.txt')}")

    write(meta / "keyfacts.tsv", "\n".join(keyfacts) + "\n")
    print("\n".join(keyfacts))
    print(f"\nseal RESULT: PASS (tree_digest={root_digest})")
    return 0


def cmd_verify() -> int:
    """独立复验（不依赖 capture 的中间状态）。"""
    out: list[str] = [f"verify_ts = {now()}"]
    sums = BASE / "SHA256SUMS"
    if not sums.is_file():
        print("FATAL: 缺少 SHA256SUMS")
        return 1
    ok = 0
    bad: list[str] = []
    for line in sums.read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        h, rel = line.split("  ", 1)
        p = BASE / rel
        if p.is_file() and sha256_file(p) == h:
            ok += 1
        else:
            bad.append(rel)
    out.append(f"[1] SHA256SUMS 逐文件：OK={ok} FAILED={len(bad)}")
    if bad:
        out.extend(f"    FAILED {r}" for r in bad)

    # [2] files/ 相对工作区
    ws_diff = []
    files_dir = BASE / "files"
    for rel in sorted(p.relative_to(files_dir).as_posix() for p in files_dir.rglob("*") if p.is_file()):
        if not (ROOT / rel).is_file() or sha256_file(files_dir / rel) != sha256_file(ROOT / rel):
            ws_diff.append(rel)
    out.append(f"[2] files/ 与工作区逐字节：SAME={ok - len(bad) - len(ws_diff)} DIFF={len(ws_diff)}")
    out.extend(f"    DIFF {r}" for r in ws_diff)

    # [3] 恢复 dry-run：files/ → 临时目录 → 与工作区比较
    dry_diff = []
    with tempfile.TemporaryDirectory(prefix="dir1_c0_verify_") as tmp:
        tmp_root = Path(tmp)
        for rel in sorted(p.relative_to(files_dir).as_posix() for p in files_dir.rglob("*") if p.is_file()):
            dst = tmp_root / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(files_dir / rel, dst)
        for rel in sorted(p.relative_to(files_dir).as_posix() for p in files_dir.rglob("*") if p.is_file()):
            if sha256_file(tmp_root / rel) != sha256_file(ROOT / rel):
                dry_diff.append(rel)
    out.append(f"[3] 恢复 dry-run 对账：DIFF={len(dry_diff)}")
    out.extend(f"    DIFF {r}" for r in dry_diff)

    # [4] MAC 链
    mac = BASE / "MAC.txt"
    chain_bad = []
    if mac.is_file():
        for line in mac.read_text(encoding="utf-8").splitlines():
            if not line.startswith("mac ") or line.startswith("mac MISSING"):
                continue
            head, rel = line.split("  ", 1)
            expected = head[len("mac "):].strip()
            target = BASE / rel.strip()
            if not target.is_file() or sha256_file(target) != expected:
                chain_bad.append(rel.strip())
        out.append(f"[4] MAC 链校验：BAD={len(chain_bad)}")
        out.extend(f"    BAD {r}" for r in chain_bad)
    else:
        out.append("[4] MAC 链校验：MAC.txt 不存在（capture 阶段正常，seal 后应存在）")

    passed = not bad and not ws_diff and not dry_diff and not chain_bad
    out.append(f"RESULT: {'PASS' if passed else 'FAILED'}")
    write(BASE / "_meta" / "verify.log", "\n".join(out) + "\n")
    print("\n".join(out))
    return 0 if passed else 1


def main() -> int:
    if len(sys.argv) != 2 or sys.argv[1] not in {"capture", "seal", "verify"}:
        print(__doc__)
        return 2
    return {"capture": cmd_capture, "seal": cmd_seal, "verify": cmd_verify}[sys.argv[1]]()


if __name__ == "__main__":
    sys.exit(main())
