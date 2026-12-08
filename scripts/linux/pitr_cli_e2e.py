#!/usr/bin/env python3
"""Phase 7 P2b：`bustub-pitr` CLI 的本地 file:// 归档端到端测试。

覆盖任务要求的真实路径（不是 mock）：
  * 从仓库真实产物 `artifacts/backup-verify`（真实 SnapshotStore snap-11/ 世代 +
    真实 WalLog 写出的 WLS1 段）构造 **file:// 对象存储归档**，布局与 Phase 6
    生产上传一致：`<p>/snapshots/snap-11/{MANIFEST,state.bin,ARCHIVE_META}` +
    `<p>/wal/wal-*.log + wal_archive.manifest + wal_timeline.jsonl`；
  * 跑 `bustub-pitr restore`：
      - `--target-index`（PITR 精确截断到某个 Raft index）；
      - `--target-time`（经 wal_timeline.jsonl 的 WalTimeline 解析时间→index）；
      - `--snapshot-index`（只恢复快照）；
      - 负例：target==快照 index(4)、WAL 提前结束(7)、缺 timeline(3)、坏 WAL(6)、
        非空输出目录无 --force(2) / 有 --force(0)；
  * 校验恢复布局（snap/snap-N 不摊平、raft/CURRENT、WAL 区间、HST1 hard_state、
    PITR_INFO/PITR_WAL_META）；
  * **启动真实 replicationd** 加载恢复目录，用 raftctl 查询 kv 状态，证明
    "快照 base + WAL 重放到 target" 的最终状态精确正确（k0=after 而不是快照旧值 v0）。

用法（Linux / WSL，需先构建 build-linux 的 bustub-pitr/replicationd/raftctl）：
  python3 scripts/linux/pitr_cli_e2e.py
  python3 scripts/linux/pitr_cli_e2e.py --build-dir build-linux --keep-work

退出码：0 全部通过；1 有失败用例。
"""

import argparse
import hashlib
import os
import pathlib
import shutil
import struct
import sys
import tempfile
import time
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts" / "linux"))
sys.dont_write_bytecode = True  # 复用 pitr_test 时不在仓库里留下 __pycache__

import pitr_test  # noqa: E402  （复用真实归档解析 / replicationd 恢复节点工具）

DEFAULT_SOURCE = ROOT / "artifacts" / "backup-verify"
TIMELINE_BASE_MS = 1700000000000  # 时间线夹具基准（2023-11-14T22:13:20Z）

EXIT_OK = 0
EXIT_USAGE = 2
EXIT_ARCHIVE_INVALID = 3
EXIT_TARGET_NOT_AFTER_SNAPSHOT = 4
EXIT_WAL_GAP = 5
EXIT_WAL_CORRUPT = 6
EXIT_WAL_ENDS_BEFORE_TARGET = 7


class Failure(AssertionError):
    pass


def check(condition, message: str) -> None:
    if not condition:
        raise Failure(message)


def expect_exit(result, expected: int, label: str) -> None:
    if result.returncode != expected:
        raise Failure(
            f"{label}: exit {result.returncode} != {expected}\n"
            f"  stdout: {result.stdout.strip()[-1200:]}\n"
            f"  stderr: {result.stderr.strip()[-1200:]}"
        )


def u32(data: bytes, offset: int) -> int:
    return struct.unpack_from("<I", data, offset)[0]


# ---------------------------------------------------------------------------
# 真实产物 → file:// 对象存储归档（Phase 6 生产布局）
# ---------------------------------------------------------------------------
def build_object_store_archive(source: pathlib.Path, store_root: pathlib.Path, prefix: str):
    """把 artifacts 里的真实快照世代 + 真实 WAL 段发布成对象存储归档。"""
    fixture = pitr_test.discover_fixture(source)
    if fixture is None:
        raise SystemExit(f"pitr_cli_e2e: {source} 里找不到可用产物（需要 snap-<N>/ + wal-*.log）")

    snapshot_dir = fixture.snapshot_dir
    manifest_fields = pitr_test.parse_key_values(snapshot_dir / "MANIFEST")
    snapshot_index = int(manifest_fields["last_index"])
    snapshot_term = int(manifest_fields["last_term"])
    state_bytes = int(manifest_fields["state_bytes"])
    state_crc = int(manifest_fields["state_crc"], 16)
    state = (snapshot_dir / "state.bin").read_bytes()
    check(len(state) == state_bytes, f"快照 state_bytes 不一致: {len(state)} != {state_bytes}")
    check((zlib.crc32(state) & 0xFFFFFFFF) == state_crc, "快照 state_crc 不一致（夹具本身坏了）")

    prefix_root = store_root / prefix if prefix else store_root
    generation = prefix_root / "snapshots" / f"snap-{snapshot_index}"
    generation.mkdir(parents=True, exist_ok=True)
    (generation / "MANIFEST").write_bytes((snapshot_dir / "MANIFEST").read_bytes())
    (generation / "state.bin").write_bytes(state)
    (generation / "ARCHIVE_META").write_text(
        "version=1\n"
        f"index={snapshot_index}\n"
        f"term={snapshot_term}\n"
        f"bytes={len(state)}\n"
        f"state_crc={state_crc:08x}\n"
        f"created_at={int(time.time() * 1000)}\n",
        encoding="utf-8",
    )

    wal_dir = prefix_root / "wal"
    wal_dir.mkdir(parents=True, exist_ok=True)
    segments = pitr_test.parse_wal_segments(fixture.wal_archive)
    manifest_lines = []
    total_bytes = 0
    for segment in segments:
        data = segment["path"].read_bytes()
        start = segment["start"]
        records = len(segment["records"])
        last = start + records - 1
        total_bytes += len(data)
        shutil.copy2(segment["path"], wal_dir / segment["path"].name)
        manifest_lines.append(
            f"segment={segment['path'].name} start_index={start} last_index={last} records={records} "
            f"base_term={u32(data, 12)} bytes={len(data)} crc32={zlib.crc32(data) & 0xFFFFFFFF:08x} "
            f"sha256={hashlib.sha256(data).hexdigest()}"
        )
    first_index = segments[0]["start"]
    last_index = segments[-1]["start"] + len(segments[-1]["records"]) - 1

    # WalTimeline sidecar（真实 JSONL 格式；ts_ms 单调递增，隔 1 秒一条）。
    # P0-2：timeline 与 WAL 段同属一个归档集合，manifest 记录其指纹；manifest
    # 最后发布（先写 timeline，再写 manifest）。
    records_by_index = pitr_test.records_by_index(fixture.wal_archive)
    timeline_lines = [
        f'{{"index":{index},"term":{records_by_index[index]["term"]},"ts_ms":{TIMELINE_BASE_MS + index * 1000}}}'
        for index in sorted(records_by_index)
    ]
    timeline_text = "\n".join(timeline_lines) + "\n"
    timeline_bytes = timeline_text.encode("utf-8")
    (wal_dir / "wal_timeline.jsonl").write_bytes(timeline_bytes)

    timeline_first = timeline_lines and min(records_by_index) or 0
    timeline_last = timeline_lines and max(records_by_index) or 0
    timeline_line = (
        f"timeline=wal_timeline.jsonl bytes={len(timeline_bytes)} "
        f"crc32={zlib.crc32(timeline_bytes) & 0xFFFFFFFF:08x} "
        f"records={len(timeline_lines)} first_index={timeline_first} last_index={timeline_last} "
        f"sha256={hashlib.sha256(timeline_bytes).hexdigest()}"
    )
    manifest_text = "\n".join(
        [
            "format=1",
            f"segment_count={len(segments)}",
            f"first_index={first_index}",
            f"last_index={last_index}",
            f"total_bytes={total_bytes}",
            timeline_line,
        ]
        + manifest_lines
    ) + "\n"
    (wal_dir / "wal_archive.manifest").write_text(manifest_text, encoding="utf-8")

    return {
        "fixture": fixture,
        "store_root": store_root,
        "prefix": prefix,
        "snapshot_index": snapshot_index,
        "snapshot_term": snapshot_term,
        "wal_first": first_index,
        "wal_last": last_index,
        "target": last_index,
        "target_term": records_by_index[last_index]["term"],
        "records_by_index": records_by_index,
    }


# ---------------------------------------------------------------------------
# CLI 调用与布局校验
# ---------------------------------------------------------------------------
def run_cli(bustub_pitr: pathlib.Path, archive, out_dir: pathlib.Path, *target_args, force=False,
            timeline=None, extra_args=()):
    command = [
        str(bustub_pitr),
        "restore",
        "--object-store-uri",
        str(archive["store_root"]),
        "--archive-prefix",
        archive["prefix"],
        *target_args,
        "--out",
        str(out_dir),
        "--state-machine",
        "kv",
    ]
    if force:
        command.append("--force")
    if timeline is not None:
        command += ["--timeline", str(timeline)]
    command += list(extra_args)
    return pitr_test.run_command(command, timeout=180)


def assert_layout(archive, out_dir: pathlib.Path, target: int, expected_mode: str = "snapshot+truncated_wal"):
    snapshot_index = archive["snapshot_index"]
    generation = out_dir / "snap" / f"snap-{snapshot_index}"
    check(
        (generation / "MANIFEST").is_file() and (generation / "state.bin").is_file(),
        f"快照布局错误：缺 {generation}（必须保持 snap-<N>/ 布局）",
    )
    check(
        not (out_dir / "snap" / "MANIFEST").exists() and not (out_dir / "snap" / "state.bin").exists(),
        "快照被摊平到 snap/ 根目录（SnapshotStore 会扫不到）",
    )
    manifest = pitr_test.parse_key_values(generation / "MANIFEST")
    check(int(manifest["last_index"]) == snapshot_index, "恢复后 MANIFEST last_index 与所选快照不一致")

    current = pitr_test.parse_key_values(out_dir / "raft" / "CURRENT")
    check(
        int(current["base_index"]) == snapshot_index,
        f"CURRENT.base_index={current['base_index']} != 快照 index={snapshot_index}",
    )

    segments = pitr_test.parse_wal_segments(out_dir / "raft")
    indexes = [record["index"] for segment in segments for record in segment["records"]]
    expected_indexes = list(range(snapshot_index + 1, target + 1)) if expected_mode != "snapshot_only" else []
    check(indexes == expected_indexes, f"截断 WAL index 不精确: 前 5 个={indexes[:5]} 期望={expected_indexes[:5]}")
    check(len(indexes) == target - snapshot_index, f"截断 WAL 记录数={len(indexes)} != target-snapshot")

    expected_term = max(
        [archive["snapshot_term"]] + [archive["records_by_index"][index]["term"] for index in expected_indexes]
    )
    for path in (out_dir / "hard_state.bin", out_dir / "raft" / "hard_state.bin"):
        hard_state = pitr_test.parse_hard_state(path)
        check(hard_state["term"] == expected_term,
              f"{path.name} term={hard_state['term']} != 期望 {expected_term}")
        check(hard_state["voted_for"] == pitr_test.VOTED_FOR_NONE, f"{path.name} voted_for != -1")

    info = pitr_test.parse_key_values(out_dir / "PITR_INFO")
    check(info["restore_mode"] == expected_mode, f"PITR_INFO.restore_mode={info['restore_mode']}")
    check(int(info["snapshot_index"]) == snapshot_index, "PITR_INFO.snapshot_index 不一致")
    check(int(info["target_index"]) == target, "PITR_INFO.target_index 不一致")
    check(int(info["last_wal_index"]) == target, "PITR_INFO.last_wal_index != target")
    check(int(info["hard_state_term"]) == expected_term, "PITR_INFO.hard_state_term 不一致")
    check(info["voted_for"] == "-1", "PITR_INFO.voted_for != -1")
    wal_meta = pitr_test.parse_key_values(out_dir / "PITR_WAL_META")
    check(int(wal_meta["last_wal_index"]) == target, "PITR_WAL_META.last_wal_index != target")
    check(int(wal_meta["hard_state_term"]) == expected_term, "PITR_WAL_META.hard_state_term 不一致")
    return expected_term


def start_recovered_node(ctx, out_dir: pathlib.Path):
    node = pitr_test.RecoveredNode(ctx, out_dir)
    node.start()
    listening = node.wait_listening()
    node.wait_leader()
    return node, listening


# ---------------------------------------------------------------------------
# 用例
# ---------------------------------------------------------------------------
def case_target_index(ctx, archive, case_dir: pathlib.Path):
    target = archive["target"]
    out_dir = case_dir / "out-index"
    result = run_cli(ctx.bustub_pitr, archive, out_dir, "--target-index", str(target))
    expect_exit(result, EXIT_OK, "file:// 归档 --target-index 恢复")
    hard_state_term = assert_layout(archive, out_dir, target)

    node, listening = start_recovered_node(ctx, out_dir)
    try:
        check(int(listening["log"]) == target, f"恢复节点启动 log={listening['log']} != target={target}")
        check(int(listening["term"]) == hard_state_term,
              f"恢复节点启动 term={listening['term']} != hard_state term={hard_state_term}")
        fixture = archive["fixture"]
        for key, expected_value in fixture.checks:
            reply = node.query(key)
            check(reply["found"] == 1, f"恢复后 query {key} 应为 found=1")
            check(reply["value"] == expected_value, f"恢复后 query {key}={reply['value']!r} != {expected_value!r}")
        reply = node.query(fixture.target_key)
        check(
            reply["value"] == fixture.target_value and reply["value"] != fixture.pre_target_value,
            f"PITR 未精确恢复到 target：{fixture.target_key}={reply['value']!r} "
            f"(快照旧值={fixture.pre_target_value!r}, target 新值={fixture.target_value!r})",
        )
    finally:
        node.stop()


def case_target_time(ctx, archive, case_dir: pathlib.Path):
    target = archive["target"]
    target_ts = TIMELINE_BASE_MS + target * 1000
    out_dir = case_dir / "out-time"
    result = run_cli(ctx.bustub_pitr, archive, out_dir, "--target-time", str(target_ts))
    expect_exit(result, EXIT_OK, "file:// 归档 --target-time 恢复")
    assert_layout(archive, out_dir, target)
    info = pitr_test.parse_key_values(out_dir / "PITR_INFO")
    check(int(info["target_time_ms"]) == target_ts, "PITR_INFO.target_time_ms 不一致")
    check(int(info["resolved_target_time_ms"]) == target_ts, "PITR_INFO.resolved_target_time_ms 不一致")

    node, listening = start_recovered_node(ctx, out_dir)
    try:
        check(int(listening["log"]) == target, f"time 恢复节点启动 log={listening['log']} != target={target}")
        reply = node.query(archive["fixture"].target_key)
        check(reply["value"] == archive["fixture"].target_value, "time 恢复后 target key 状态不正确")
    finally:
        node.stop()


def case_snapshot_only(ctx, archive, case_dir: pathlib.Path):
    snapshot_index = archive["snapshot_index"]
    out_dir = case_dir / "out-snapshot"
    result = run_cli(ctx.bustub_pitr, archive, out_dir, "--snapshot-index", str(snapshot_index))
    expect_exit(result, EXIT_OK, "file:// 归档 --snapshot-index 恢复")
    assert_layout(archive, out_dir, snapshot_index, expected_mode="snapshot_only")
    info = pitr_test.parse_key_values(out_dir / "PITR_INFO")
    check(int(info["records_replayed"]) == 0, "snapshot-only 不应重放记录")

    node, listening = start_recovered_node(ctx, out_dir)
    try:
        check(int(listening["log"]) == snapshot_index,
              f"snapshot-only 节点启动 log={listening['log']} != snapshot={snapshot_index}")
        fixture = archive["fixture"]
        # snapshot-only = 只到快照点：target key 必须是快照里的旧值，不能被重放成新值。
        reply = node.query(fixture.target_key)
        check(reply["found"] == 1 and reply["value"] == fixture.pre_target_value,
              f"snapshot-only 恢复后 {fixture.target_key} 应为快照旧值 {fixture.pre_target_value!r}: {reply}")
        check(reply["value"] != fixture.target_value,
              f"snapshot-only 不应把 {fixture.target_key} 重放成 target 新值 {fixture.target_value!r}")
        reply = node.query(fixture.snapshot_key)
        check(reply["found"] == 1 and reply["value"] == fixture.snapshot_value,
              f"snapshot-only 恢复后 query {fixture.snapshot_key} 错误: {reply}")
    finally:
        node.stop()


def case_negative_codes(ctx, archive, case_dir: pathlib.Path):
    target = archive["target"]
    snapshot_index = archive["snapshot_index"]

    result = run_cli(ctx.bustub_pitr, archive, case_dir / "out-eq", "--target-index", str(snapshot_index))
    expect_exit(result, EXIT_TARGET_NOT_AFTER_SNAPSHOT, "target == 快照 index 应退出 4")
    check("must be > snapshot index" in result.stderr, f"错误信息缺少约束说明: {result.stderr.strip()}")
    check(not (case_dir / "out-eq").exists(), "失败后未清理本次新建的输出目录")

    result = run_cli(ctx.bustub_pitr, archive, case_dir / "out-far", "--target-index", str(target + 5))
    expect_exit(result, EXIT_WAL_ENDS_BEFORE_TARGET, "target 超出 WAL 末尾应退出 7")

    result = run_cli(ctx.bustub_pitr, archive, case_dir / "out-bad-arg", "--target-index", "0")
    expect_exit(result, EXIT_USAGE, "--target-index 0 应退出 2")

    result = run_cli(
        ctx.bustub_pitr, archive, case_dir / "out-unknown", "--target-index", str(target), "--bogus-flag", "x"
    )
    expect_exit(result, EXIT_USAGE, "未知参数应退出 2")


def case_missing_timeline(ctx, archive, case_dir: pathlib.Path):
    timeline_path = archive["store_root"] / archive["prefix"] / "wal" / "wal_timeline.jsonl"
    hidden = timeline_path.with_name("wal_timeline.jsonl.hidden")
    timeline_path.rename(hidden)
    try:
        result = run_cli(
            ctx.bustub_pitr, archive, case_dir / "out-no-timeline",
            "--target-time", str(TIMELINE_BASE_MS + archive["target"] * 1000),
        )
        expect_exit(result, EXIT_ARCHIVE_INVALID, "缺 timeline 的 --target-time 应退出 3")
        check("timeline" in result.stderr.lower(), f"缺 timeline 报错应明确提到 timeline: {result.stderr.strip()}")
        check("refusing to guess" in result.stderr.lower(), f"缺 timeline 应声明不猜: {result.stderr.strip()}")
        check(not (case_dir / "out-no-timeline").exists(), "缺 timeline 失败后未清理输出目录")

        # manifest 记录 timeline 但对象缺失 = 归档集合不完整：即使显式给 --timeline，
        # P0-2 口径也拒绝（"只认快照+WAL+timeline 完整集合"，不能绕过校验）。
        local_timeline = case_dir / "wal_timeline.jsonl"
        shutil.copy2(hidden, local_timeline)
        result = run_cli(
            ctx.bustub_pitr, archive, case_dir / "out-no-timeline-override",
            "--target-time", str(TIMELINE_BASE_MS + archive["target"] * 1000), timeline=local_timeline,
        )
        expect_exit(result, EXIT_ARCHIVE_INVALID, "manifest 记录 timeline 但对象缺失时 --timeline 也不能绕过")
        check("timeline" in result.stderr.lower(), f"不完整集合报错应提到 timeline: {result.stderr.strip()}")

        # 归档集合本来就没有 timeline（旧格式 manifest，没有 timeline= 行）时，
        # --timeline 本地文件才作为显式兜底生效。
        manifest_path = archive["store_root"] / archive["prefix"] / "wal" / "wal_archive.manifest"
        manifest_text = manifest_path.read_text(encoding="utf-8")
        manifest_without_timeline = (
            "\n".join(line for line in manifest_text.splitlines() if not line.startswith("timeline=")) + "\n"
        )
        check(manifest_without_timeline != manifest_text, "测试夹具应从 manifest 移除 timeline 行")
        manifest_path.write_text(manifest_without_timeline, encoding="utf-8")
        try:
            result = run_cli(
                ctx.bustub_pitr, archive, case_dir / "out-local-timeline",
                "--target-time", str(TIMELINE_BASE_MS + archive["target"] * 1000), timeline=local_timeline,
            )
            expect_exit(result, EXIT_OK, "--timeline 本地兜底应成功（归档集合本来无 timeline）")
        finally:
            manifest_path.write_text(manifest_text, encoding="utf-8")
    finally:
        hidden.rename(timeline_path)


def case_force_policy(ctx, archive, case_dir: pathlib.Path):
    target = archive["target"]
    out_dir = case_dir / "out-force"
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "stale.txt").write_text("stale", encoding="utf-8")
    result = run_cli(ctx.bustub_pitr, archive, out_dir, "--target-index", str(target))
    expect_exit(result, EXIT_USAGE, "非空输出目录未加 --force 应退出 2")
    check((out_dir / "stale.txt").is_file(), "未加 --force 失败时不应删除用户文件")
    result = run_cli(ctx.bustub_pitr, archive, out_dir, "--target-index", str(target), force=True)
    expect_exit(result, EXIT_OK, "--force 应允许覆盖非空输出目录")
    check((out_dir / "stale.txt").is_file(), "--force 只应清理本工具产物，保留用户文件")
    assert_layout(archive, out_dir, target)


def case_corrupt_wal_archive(ctx, archive, case_dir: pathlib.Path):
    # 复制一份归档命名空间并破坏其中一个 WAL 段字节（manifest CRC 不再匹配）。
    bad_prefix = archive["prefix"] + "-bad-wal"
    source_prefix_root = archive["store_root"] / archive["prefix"]
    bad_prefix_root = archive["store_root"] / bad_prefix
    if bad_prefix_root.exists():
        shutil.rmtree(bad_prefix_root)
    shutil.copytree(source_prefix_root, bad_prefix_root)
    segments = sorted((bad_prefix_root / "wal").glob("wal-*.log"))
    check(bool(segments), "坏归档用例：复制后的归档没有 WAL 段")
    data = bytearray(segments[0].read_bytes())
    check(len(data) > 8, "坏归档用例：段文件太小")
    data[5] ^= 0xFF  # 段头 reserved 字节（属于段头 CRC 覆盖范围）
    segments[0].write_bytes(data)

    bad_archive = dict(archive)
    bad_archive["prefix"] = bad_prefix
    result = run_cli(ctx.bustub_pitr, bad_archive, case_dir / "out-bad-wal", "--target-index", str(archive["target"]))
    expect_exit(result, EXIT_WAL_CORRUPT, "WAL 归档损坏应退出 6")
    check(not (case_dir / "out-bad-wal").exists(), "坏归档失败后未清理输出目录")


# ---------------------------------------------------------------------------
def resolve_binary(build_dir: pathlib.Path, name: str) -> pathlib.Path:
    for candidate in (build_dir / "bin" / name, build_dir / "bin" / f"{name}.exe"):
        if candidate.is_file():
            return candidate
    raise SystemExit(f"pitr_cli_e2e: 找不到 {build_dir}/bin/{name}（先构建该 build dir）")


class Context:
    pass


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description="bustub-pitr CLI e2e on a local file:// object store archive.")
    parser.add_argument("--build-dir", default=str(ROOT / "build-linux"))
    parser.add_argument("--source", default=str(DEFAULT_SOURCE))
    parser.add_argument("--work", default=None, help="work dir (default: fresh system temp dir)")
    parser.add_argument("--keep-work", action="store_true")
    args = parser.parse_args(argv)

    build_dir = pathlib.Path(args.build_dir).resolve()
    ctx = Context()
    ctx.build_dir = build_dir
    ctx.bustub_pitr = resolve_binary(build_dir, "bustub-pitr")
    ctx.replicationd = resolve_binary(build_dir, "replicationd")
    ctx.raftctl = resolve_binary(build_dir, "raftctl")
    ctx.work = pathlib.Path(args.work).resolve() if args.work else pathlib.Path(tempfile.mkdtemp(prefix="pitr-cli-e2e-"))
    if ctx.work.exists():
        shutil.rmtree(ctx.work)
    ctx.work.mkdir(parents=True, exist_ok=True)

    store_root = ctx.work / "object-store"
    archive = build_object_store_archive(pathlib.Path(args.source).resolve(), store_root, "node-0")
    print(
        f"[fixture] store={store_root} prefix=node-0 snapshot_index={archive['snapshot_index']} "
        f"snapshot_term={archive['snapshot_term']} wal=[{archive['wal_first']}, {archive['wal_last']}] "
        f"target={archive['target']}"
    )
    print(f"[fixture] bustub-pitr={ctx.bustub_pitr}")
    print(f"[work] {ctx.work}")

    cases = [
        ("target-index-file-archive", case_target_index),
        ("target-time-file-archive", case_target_time),
        ("snapshot-only-file-archive", case_snapshot_only),
        ("negative-exit-codes", case_negative_codes),
        ("missing-timeline", case_missing_timeline),
        ("force-policy", case_force_policy),
        ("corrupt-wal-archive", case_corrupt_wal_archive),
    ]

    failures = []
    for name, function in cases:
        case_dir = ctx.work / name
        case_dir.mkdir(parents=True, exist_ok=True)
        started = time.time()
        try:
            function(ctx, archive, case_dir)
            print(f"[PASS] {name} ({time.time() - started:.2f}s)")
        except (Failure, pitr_test.TestFailure) as failure:
            print(f"[FAIL] {name}: {failure}")
            failures.append(name)
        except Exception as error:  # noqa: BLE001 - 汇总需要兜底
            print(f"[FAIL] {name}: unexpected {type(error).__name__}: {error}")
            failures.append(name)

    print()
    if failures:
        print(f"PITR CLI E2E FAILED: {len(failures)}/{len(cases)} 用例失败: {', '.join(failures)}")
        return 1
    print(f"PITR CLI E2E PASSED: {len(cases)}/{len(cases)} 用例通过")
    if args.keep_work:
        print(f"[work] kept at {ctx.work}")
    else:
        shutil.rmtree(ctx.work, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
