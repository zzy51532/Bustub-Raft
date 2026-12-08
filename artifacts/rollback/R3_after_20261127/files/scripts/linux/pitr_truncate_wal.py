#!/usr/bin/env python3
"""把分段 WAL 截断到精确的 target index。

WalLog segment layout:
  20B segment header: magic(4) version(1) reserved(3) start_index(4) base_term(4) crc(4)
  24B record header: magic(4) version(1) reserved(3) term(4) lsn(8) payload_len(4)
  payload(payload_len) + crc32(4)

Segment 内第 j 条记录的逻辑下标 = start_index + j。
"""
import argparse
import pathlib
import struct
import sys

SEG_HEADER = 20
REC_HEADER = 24


def u32(buf, off):
    return struct.unpack_from("<I", buf, off)[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--archive", required=True)
    ap.add_argument("--target", type=int, required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--snapshot-index", type=int, required=True)
    args = ap.parse_args()

    if args.target < args.snapshot_index:
        print("target < snapshot index", file=sys.stderr)
        return 1
    archive = pathlib.Path(args.archive)
    out = pathlib.Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    segments = []
    for path in sorted(archive.glob("wal-*.log"), key=lambda p: int(p.stem.split("-")[1])):
        data = path.read_bytes()
        if len(data) < SEG_HEADER:
            continue
        if data[:4] != b"WALR":
            print(f"bad segment magic: {path}", file=sys.stderr)
            return 1
        start = u32(data, 8)
        segments.append((start, path, data))

    copied = []
    reached = False
    for start, path, data in segments:
        if start > args.target:
            break
        records = []
        offset = SEG_HEADER
        index = start
        while offset + REC_HEADER <= len(data):
            if data[offset:offset + 4] != b"WALR":
                break
            payload_len = u32(data, offset + 20)
            size = REC_HEADER + payload_len + 4
            if offset + size > len(data):
                break
            if index > args.target:
                reached = True
                break
            records.append(data[offset:offset + size])
            offset += size
            index += 1
        if records:
            target_path = out / path.name
            target_path.write_bytes(data[:SEG_HEADER] + b"".join(records))
            copied.append((start, target_path))
        if reached:
            break
    if not copied:
        print("no WAL records <= target", file=sys.stderr)
        return 1

    manifest = out / "CURRENT"
    lines = ["version=1", f"base_index={args.snapshot_index}"]
    for start, path in copied:
        lines.append(f"segment={start}:{path}")
    manifest.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"copied {len(copied)} segments, target={args.target}, base={args.snapshot_index}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
