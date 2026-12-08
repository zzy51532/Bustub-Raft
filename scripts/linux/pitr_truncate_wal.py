#!/usr/bin/env python3
"""PITR: 校验快照世代 + 分段 WAL 归档，并把 WAL 精确截断到 target index。

修复要点（对应 docs/整合/26_Phase6现状盘点.md §4.6）：
  * P0-1：段头 magic 是 `WLS1`（0x31534C57），不是记录头 magic `WALR`。
  * P1-1/P1-3：校验段头 CRC / 记录 CRC / 段连续性，并断言截断后的最后一条
    index 精确等于 target（否则报错，不静默少恢复）。
  * P0-3：输出 hard_state（term/votedFor），term = max(快照 last_term,
    重放记录里的最大 term)，voted_for = -1；避免恢复节点 term 回退。
  * P0-2 的配套：只输出合法的 `wal-<start:09d>.log` + `CURRENT`，且 CURRENT 的
    base_index 恒等于快照 index；快照目录布局由 pitr_restore.sh 保持 `snap-<N>/`。

磁盘格式（与 src/replication/wal_log.cpp、wal_record.h、hard_state.h 一致，本脚本
只读不改 C++ 格式）：
  20B 段头：magic(4='WLS1') version(1) reserved(3) start_index(4) base_term(4) crc(4)
            crc = Crc32(header[0..16])，小端
  24B 记录头：magic(4='WALR') version(1) reserved(3) term(4) lsn(8) payload_len(4)
            + payload(payload_len) + crc32(4)，crc = Crc32(记录头+payload)
  段内第 j 条记录的逻辑下标 = start_index + j。
  hard_state 20B：magic(4='HST1') version(1) reserved(3) term(4) voted_for(4) crc(4)
            crc = Crc32(前 16 字节)；voted_for=-1 写成 0xFFFFFFFF。

退出码（pitr_restore.sh 原样透传）：
  0 成功
  2 参数/用法错误
  3 快照归档非法（MANIFEST 版本/目录名/state_bytes/state_crc 不匹配）
  4 target <= 快照 index（target 必须严格晚于快照 base，保证至少有 1 条 WAL 可重放）
  5 WAL 缺段/不连续（归档中间缺记录，无法连续重放到 target）
  6 WAL 损坏（段头 magic/CRC、记录 magic/CRC、长度非法等）
  7 WAL 归档在 target 之前结束（最后 index != target）
"""

import argparse
import datetime
import os
import pathlib
import struct
import sys
import zlib

# --- 磁盘格式常量（与 C++ 侧一致，仅读取/校验，不改变格式）----------------------
SEG_MAGIC = b"WLS1"
SEG_MAGIC_U32 = 0x31534C57
SEG_VERSION = 1
SEG_HEADER_BYTES = 20

REC_MAGIC = b"WALR"
REC_MAGIC_U32 = 0x524C4157
REC_VERSION = 1
REC_HEADER_BYTES = 24
MAX_PAYLOAD_BYTES = 1024 * 1024

HARD_STATE_MAGIC = 0x31545348  # 'HST1'
HARD_STATE_VERSION = 1
HARD_STATE_BYTES = 20
VOTED_FOR_NONE = 0xFFFFFFFF

MANIFEST_VERSION = 2
FORMAT_VERSION = 1

# --- 退出码 -------------------------------------------------------------------
EXIT_OK = 0
EXIT_USAGE = 2
EXIT_SNAPSHOT_INVALID = 3
EXIT_TARGET_NOT_AFTER_SNAPSHOT = 4
EXIT_WAL_GAP = 5
EXIT_WAL_CORRUPT = 6
EXIT_WAL_ENDS_BEFORE_TARGET = 7


class PitrError(Exception):
    """携带退出码的 PITR 错误。"""

    def __init__(self, code: int, message: str) -> None:
        super().__init__(message)
        self.code = code
        self.message = message


def fail(code: int, message: str) -> None:
    raise PitrError(code, message)


def crc32(data) -> int:
    """与 src/include/replication/crc32.h 相同的 CRC32（IEEE 802.3）。"""
    return zlib.crc32(data) & 0xFFFFFFFF


def u32(buf, offset: int) -> int:
    return struct.unpack_from("<I", buf, offset)[0]


def u64(buf, offset: int) -> int:
    return struct.unpack_from("<Q", buf, offset)[0]


def fsync_write(path: pathlib.Path, data: bytes) -> None:
    """tmp + fsync + rename(+fsync 父目录)，与 C++ 侧原子发布语义一致。"""
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + ".tmp")
    with open(tmp, "wb") as handle:
        handle.write(data)
        handle.flush()
        os.fsync(handle.fileno())
    os.replace(tmp, path)
    try:
        dir_fd = os.open(str(path.parent), os.O_RDONLY)
    except OSError:
        return
    try:
        os.fsync(dir_fd)
    except OSError:
        pass
    finally:
        os.close(dir_fd)


# ---------------------------------------------------------------------------
# 快照侧校验
# ---------------------------------------------------------------------------
def parse_manifest(manifest_path: pathlib.Path):
    if not manifest_path.is_file():
        fail(EXIT_SNAPSHOT_INVALID, f"missing snapshot MANIFEST: {manifest_path}")
    try:
        text = manifest_path.read_text(encoding="utf-8")
    except OSError as error:
        fail(EXIT_SNAPSHOT_INVALID, f"cannot read snapshot MANIFEST: {error}")
    fields = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            fail(EXIT_SNAPSHOT_INVALID, f"bad MANIFEST line: {line!r}")
        key, value = line.split("=", 1)
        fields[key.strip()] = value.strip()
    for key in ("version", "last_index", "last_term", "state_bytes", "state_crc"):
        if key not in fields:
            fail(EXIT_SNAPSHOT_INVALID, f"snapshot MANIFEST missing field {key!r}")
    try:
        version = int(fields["version"], 10)
        last_index = int(fields["last_index"], 10)
        last_term = int(fields["last_term"], 10)
        state_bytes = int(fields["state_bytes"], 10)
        state_crc = int(fields["state_crc"], 16)
    except ValueError:
        fail(EXIT_SNAPSHOT_INVALID, "snapshot MANIFEST has non-numeric field")
    if version != MANIFEST_VERSION:
        fail(EXIT_SNAPSHOT_INVALID, f"unsupported snapshot MANIFEST version={version} (want {MANIFEST_VERSION})")
    if last_index <= 0:
        fail(EXIT_SNAPSHOT_INVALID, f"snapshot last_index must be > 0 (got {last_index})")
    if last_term < 0:
        fail(EXIT_SNAPSHOT_INVALID, f"snapshot last_term must be >= 0 (got {last_term})")
    if state_bytes < 0:
        fail(EXIT_SNAPSHOT_INVALID, f"snapshot state_bytes must be >= 0 (got {state_bytes})")
    return fields, last_index, last_term, state_bytes, state_crc


def load_snapshot(snapshot_dir: pathlib.Path):
    snapshot_dir = pathlib.Path(snapshot_dir)
    if not snapshot_dir.is_dir():
        fail(EXIT_SNAPSHOT_INVALID, f"snapshot generation dir not found: {snapshot_dir}")
    manifest_path = snapshot_dir / "MANIFEST"
    state_path = snapshot_dir / "state.bin"
    if not state_path.is_file():
        fail(EXIT_SNAPSHOT_INVALID, f"missing snapshot state.bin: {state_path}")
    fields, last_index, last_term, state_bytes, state_crc = parse_manifest(manifest_path)
    expected_name = f"snap-{last_index}"
    if snapshot_dir.name != expected_name:
        fail(
            EXIT_SNAPSHOT_INVALID,
            f"snapshot dir name {snapshot_dir.name!r} does not match MANIFEST last_index={last_index}",
        )
    try:
        state = state_path.read_bytes()
    except OSError as error:
        fail(EXIT_SNAPSHOT_INVALID, f"cannot read snapshot state.bin: {error}")
    if len(state) != state_bytes:
        fail(
            EXIT_SNAPSHOT_INVALID,
            f"state.bin size {len(state)} != MANIFEST state_bytes {state_bytes}",
        )
    actual_crc = crc32(state)
    if actual_crc != state_crc:
        fail(
            EXIT_SNAPSHOT_INVALID,
            f"state.bin crc mismatch: MANIFEST state_crc={state_crc:08x} actual={actual_crc:08x}",
        )
    return {
        "dir": snapshot_dir,
        "index": last_index,
        "term": last_term,
        "state_bytes": state_bytes,
        "state_crc": state_crc,
        "fields": fields,
    }


# ---------------------------------------------------------------------------
# WAL 归档解析/校验
# ---------------------------------------------------------------------------
def read_wal_archive(archive: pathlib.Path):
    """解析归档内所有 wal-*.log；任何格式/CRC 错误都以 6 退出。"""
    archive = pathlib.Path(archive)
    if not archive.is_dir():
        fail(EXIT_WAL_GAP, f"WAL archive dir not found: {archive}")
    files = sorted(path for path in archive.glob("wal-*.log") if path.is_file())
    if not files:
        fail(EXIT_WAL_ENDS_BEFORE_TARGET, f"WAL archive has no wal-*.log segments: {archive}")

    segments = []
    starts = {}
    for path in files:
        try:
            data = path.read_bytes()
        except OSError as error:
            fail(EXIT_WAL_CORRUPT, f"cannot read WAL segment {path}: {error}")
        if len(data) < SEG_HEADER_BYTES:
            fail(EXIT_WAL_CORRUPT, f"short WAL segment header ({len(data)}B) in {path}")
        if data[0:4] != SEG_MAGIC:
            fail(
                EXIT_WAL_CORRUPT,
                f"bad segment magic {data[0:4]!r} (want b'WLS1' / 0x{SEG_MAGIC_U32:08X}) in {path}",
            )
        if data[4] != SEG_VERSION:
            fail(EXIT_WAL_CORRUPT, f"bad segment version {data[4]} (want {SEG_VERSION}) in {path}")
        actual_header_crc = crc32(data[0:16])
        header_crc = u32(data, 16)
        if actual_header_crc != header_crc:
            fail(
                EXIT_WAL_CORRUPT,
                f"segment header crc mismatch in {path}: stored={header_crc:08x} computed={actual_header_crc:08x}",
            )
        start_index = u32(data, 8)
        if start_index <= 0:
            fail(EXIT_WAL_CORRUPT, f"segment start_index must be > 0 (got {start_index}) in {path}")
        if start_index in starts:
            fail(
                EXIT_WAL_CORRUPT,
                f"duplicate segment start_index={start_index}: {starts[start_index]} and {path}",
            )
        starts[start_index] = path

        records = []
        offset = SEG_HEADER_BYTES
        index = start_index
        while offset < len(data):
            remaining = len(data) - offset
            if remaining < REC_HEADER_BYTES:
                fail(EXIT_WAL_CORRUPT, f"truncated record header at offset {offset} (index={index}) in {path}")
            if data[offset : offset + 4] != REC_MAGIC:
                fail(
                    EXIT_WAL_CORRUPT,
                    f"bad record magic {data[offset:offset + 4]!r} (want b'WALR' / 0x{REC_MAGIC_U32:08X}) "
                    f"at offset {offset} (index={index}) in {path}",
                )
            if data[offset + 4] != REC_VERSION:
                fail(
                    EXIT_WAL_CORRUPT,
                    f"bad record version {data[offset + 4]} at offset {offset} (index={index}) in {path}",
                )
            payload_len = u32(data, offset + 20)
            if payload_len > MAX_PAYLOAD_BYTES:
                fail(
                    EXIT_WAL_CORRUPT,
                    f"record payload_len={payload_len} exceeds limit {MAX_PAYLOAD_BYTES} at index={index} in {path}",
                )
            total = REC_HEADER_BYTES + payload_len + 4
            if offset + total > len(data):
                fail(
                    EXIT_WAL_CORRUPT,
                    f"truncated record body at offset {offset} (index={index}, need {total}B, "
                    f"have {len(data) - offset}B) in {path}",
                )
            stored_crc = u32(data, offset + REC_HEADER_BYTES + payload_len)
            actual_crc = crc32(data[offset : offset + REC_HEADER_BYTES + payload_len])
            if stored_crc != actual_crc:
                fail(
                    EXIT_WAL_CORRUPT,
                    f"record crc mismatch at index={index} in {path}: "
                    f"stored={stored_crc:08x} computed={actual_crc:08x}",
                )
            records.append(
                {
                    "index": index,
                    "term": u32(data, offset + 8),
                    "lsn": u64(data, offset + 12),
                    "bytes": data[offset : offset + total],
                }
            )
            offset += total
            index += 1
        segments.append({"start": start_index, "path": path, "records": records})

    segments.sort(key=lambda segment: segment["start"])
    return segments


def plan_truncated_wal(segments, snapshot_index: int, target: int):
    """选出 (snapshot_index, target] 的记录，并切成连续的输出段。

    只要求 target 之前的区间连续可重放；<= snapshot_index 的旧记录可以缺失
    （WAL GC 之后归档通常从 snapshot+1 附近开始），但一旦区间内缺 index 就报错。
    """
    low = snapshot_index + 1
    by_index = {}
    for segment in segments:
        for record in segment["records"]:
            index = record["index"]
            if index <= snapshot_index or index > target:
                continue
            if index in by_index:
                fail(EXIT_WAL_CORRUPT, f"duplicate WAL record index={index} in archive")
            by_index[index] = record

    if not by_index:
        fail(
            EXIT_WAL_ENDS_BEFORE_TARGET,
            f"WAL archive has no records in ({snapshot_index}, {target}], cannot reach target",
        )

    missing = None
    for index in range(low, target + 1):
        if index not in by_index:
            missing = index
            break
    if missing is not None:
        later = [index for index in by_index if index > missing]
        if later:
            fail(
                EXIT_WAL_GAP,
                f"WAL archive gap: missing index={missing} (archive has records before and after it)",
            )
        last_available = max(by_index)
        fail(
            EXIT_WAL_ENDS_BEFORE_TARGET,
            f"WAL archive ends at index={last_available}, cannot reach target={target}",
        )

    output_segments = []
    for segment in segments:
        keep = [record for record in segment["records"] if low <= record["index"] <= target]
        if not keep:
            continue
        expected_start = output_segments[-1]["start"] + len(output_segments[-1]["records"]) if output_segments else low
        if keep[0]["index"] != expected_start:
            fail(
                EXIT_WAL_CORRUPT,
                f"WAL archive segment discontinuity: next index={keep[0]['index']} but expected={expected_start}",
            )
        output_segments.append(
            {"start": keep[0]["index"], "records": keep, "source": segment["path"]}
        )
        if keep[-1]["index"] == target:
            break

    total = sum(len(segment["records"]) for segment in output_segments)
    last_index = output_segments[-1]["start"] + len(output_segments[-1]["records"]) - 1
    if total != target - snapshot_index or last_index != target:
        fail(
            EXIT_WAL_ENDS_BEFORE_TARGET,
            f"WAL truncation produced last_index={last_index} records={total}, target={target}",
        )
    return output_segments, by_index


# ---------------------------------------------------------------------------
# 输出
# ---------------------------------------------------------------------------
def build_segment_header(start_index: int) -> bytes:
    header = bytearray(SEG_HEADER_BYTES)
    header[0:4] = SEG_MAGIC
    header[4] = SEG_VERSION
    # header[5:8] reserved 保持 0
    struct.pack_into("<I", header, 8, start_index)
    struct.pack_into("<I", header, 12, 0)  # base_term：WalLog::CreateSegment 也写 0
    struct.pack_into("<I", header, 16, crc32(bytes(header[0:16])))
    return bytes(header)


def write_truncated_wal(out_dir: pathlib.Path, output_segments, snapshot_index: int):
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    for stale in list(out_dir.glob("wal-*.log")):
        if stale.is_file():
            stale.unlink()
    current_path = out_dir / "CURRENT"
    if current_path.is_file():
        current_path.unlink()

    lines = ["version=1", f"base_index={snapshot_index}"]
    for segment in output_segments:
        start_index = segment["start"]
        data = build_segment_header(start_index) + b"".join(record["bytes"] for record in segment["records"])
        path = out_dir / f"wal-{start_index:09d}.log"
        fsync_write(path, data)
        segment["out_path"] = path
        lines.append(f"segment={start_index}:{path.resolve()}")
    fsync_write(current_path, ("\n".join(lines) + "\n").encode("utf-8"))


def verify_truncated_wal(out_dir: pathlib.Path, snapshot_index: int, target: int):
    """回读自己写出的 WAL，断言 base/首 index/最后 index/条数都精确。"""
    out_dir = pathlib.Path(out_dir)
    current_lines = (out_dir / "CURRENT").read_text(encoding="utf-8").splitlines()
    base = None
    for line in current_lines:
        if line.startswith("base_index="):
            base = int(line.split("=", 1)[1], 10)
    if base != snapshot_index:
        fail(EXIT_WAL_CORRUPT, f"output CURRENT base_index={base} != snapshot_index={snapshot_index}")
    segments = read_wal_archive(out_dir)
    indexes = [record["index"] for segment in segments for record in segment["records"]]
    if not indexes:
        fail(EXIT_WAL_CORRUPT, "output WAL is empty after truncation")
    if indexes != list(range(snapshot_index + 1, target + 1)):
        fail(
            EXIT_WAL_CORRUPT,
            f"output WAL indexes are not exactly snapshot+1..target "
            f"(first={indexes[0]}, last={indexes[-1]}, count={len(indexes)})",
        )


def write_hard_state(path: pathlib.Path, term: int, voted_for: int = -1) -> None:
    buffer = bytearray(HARD_STATE_BYTES)
    struct.pack_into("<I", buffer, 0, HARD_STATE_MAGIC)
    buffer[4] = HARD_STATE_VERSION
    struct.pack_into("<I", buffer, 8, term & 0xFFFFFFFF)
    struct.pack_into("<I", buffer, 12, voted_for & 0xFFFFFFFF)
    struct.pack_into("<I", buffer, 16, crc32(bytes(buffer[0:16])))
    fsync_write(pathlib.Path(path), bytes(buffer))


def write_meta(
    path: pathlib.Path,
    snapshot,
    target: int,
    target_term: int,
    max_term: int,
    output_segments,
    args,
) -> None:
    created_at = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    lines = [
        f"format={FORMAT_VERSION}",
        "restore_mode=snapshot+truncated_wal",
        f"snapshot_index={snapshot['index']}",
        f"snapshot_term={snapshot['term']}",
        f"target_index={target}",
        f"target_term={target_term}",
        f"last_wal_index={target}",
        f"last_wal_term={target_term}",
        f"records_replayed={target - snapshot['index']}",
        f"segments_emitted={len(output_segments)}",
        f"hard_state_term={max_term}",
        "voted_for=-1",
        f"snapshot_state_bytes={snapshot['state_bytes']}",
        f"snapshot_state_crc={snapshot['state_crc']:08x}",
        f"source_snapshot_dir={snapshot['dir']}",
        f"source_wal_archive={pathlib.Path(args.archive).resolve()}",
        f"created_at_utc={created_at}",
    ]
    if args.state_machine:
        lines.append(f"state_machine={args.state_machine}")
    fsync_write(pathlib.Path(path), ("\n".join(lines) + "\n").encode("utf-8"))


# ---------------------------------------------------------------------------
def main(argv=None) -> int:
    parser = argparse.ArgumentParser(
        description="Validate a snapshot generation + segmented WAL archive, then truncate WAL exactly to --target.",
    )
    parser.add_argument("--archive", required=True, help="WAL archive dir (wal-*.log, WLS1 segments)")
    parser.add_argument("--snapshot-dir", required=True, help="snapshot generation dir (snap-<N>/MANIFEST+state.bin)")
    parser.add_argument("--target", required=True, type=int, help="inclusive target logical index")
    parser.add_argument("--out", required=True, help="output WAL dir (wal-*.log + CURRENT)")
    parser.add_argument("--hard-state", default=None, help="optional path to write recovered hard_state (HST1)")
    parser.add_argument("--meta", default=None, help="optional path to write key=value restore metadata")
    parser.add_argument("--state-machine", default=None, help="optional state machine kind recorded in metadata")
    args = parser.parse_args(argv)

    try:
        if args.target <= 0:
            fail(EXIT_USAGE, f"--target must be a positive integer (got {args.target})")
        snapshot = load_snapshot(pathlib.Path(args.snapshot_dir))
        if args.target <= snapshot["index"]:
            fail(
                EXIT_TARGET_NOT_AFTER_SNAPSHOT,
                f"target={args.target} must be > snapshot index={snapshot['index']} "
                f"(restore to the snapshot point is not a PITR replay; use restore_snapshot.sh for that)",
            )
        segments = read_wal_archive(pathlib.Path(args.archive))
        output_segments, by_index = plan_truncated_wal(segments, snapshot["index"], args.target)
        target_term = by_index[args.target]["term"]
        hard_state_term = max([snapshot["term"]] + [record['term'] for record in by_index.values()])
        write_truncated_wal(pathlib.Path(args.out), output_segments, snapshot["index"])
        verify_truncated_wal(pathlib.Path(args.out), snapshot["index"], args.target)
        if args.hard_state:
            write_hard_state(pathlib.Path(args.hard_state), hard_state_term, -1)
        if args.meta:
            write_meta(
                pathlib.Path(args.meta),
                snapshot,
                args.target,
                target_term,
                hard_state_term,
                output_segments,
                args,
            )
        print(
            "pitr-truncate: "
            f"snapshot={snapshot['index']} snapshot_term={snapshot['term']} target={args.target} "
            f"target_term={target_term} last_index={args.target} records={args.target - snapshot['index']} "
            f"segments={len(output_segments)} hard_state_term={hard_state_term} voted_for=-1"
        )
        return EXIT_OK
    except PitrError as error:
        print(f"pitr_truncate_wal: {error.message}", file=sys.stderr)
        return error.code
    except OSError as error:
        print(f"pitr_truncate_wal: I/O error: {error}", file=sys.stderr)
        return EXIT_USAGE


if __name__ == "__main__":
    sys.exit(main())
