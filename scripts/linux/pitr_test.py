#!/usr/bin/env python3
"""本地 PITR 端到端测试（真实 WalLog 段 + 真实快照归档）。

覆盖 docs/整合/26_Phase6现状盘点.md §4.6 的 P0/P1 缺陷回归：
  * 真实 WLS1 段头 + 20B 段头/24B 记录格式的 WAL 归档可被截断（P0-1）；
  * 快照保持 snap-<N>/ 布局，恢复后 replicationd 能加载（P0-2）；
  * hard_state（HST1）term 不回退、voted_for=-1，恢复节点启动 term >= 快照 last_term（P0-3）；
  * 截断后最后 index 精确等于 target；target <= 快照 index / 缺段 / 坏 CRC / 归档提前结束
    分别以 4/5/6/7 退出（P1-1/P1-2/P1-3）；
  * 恢复到 target 后启动 replicationd，--query 校验“快照 base + WAL 重放到 target”的
    精确状态（例如快照里 k0=v0，target 处 k0=after，恢复后必须查到 after）。

数据来源二选一：
  * 默认使用仓库内真实产物 artifacts/backup-verify（3 节点在线备份生成的
    nodeX/wal/wal-*.log + backup/snap-N/），无需启动集群即可跑负用例；
  * `--generate`（或 artifacts 缺失时自动）启动 3 节点 replicationd：写 k0..k9 →
    触发快照 → 写 k0=after → 停机，把 leader 的 snap-N 与各节点 WAL 复制成测试归档。
    这样测试不依赖历史产物，且 WAL 段由真实 WalLog 写出。

用法（Linux / WSL，需要 build-linux 的 replicationd 与 raftctl）：
  python3 scripts/linux/pitr_test.py
  python3 scripts/linux/pitr_test.py --generate
  python3 scripts/linux/pitr_test.py --build-dir build-linux --keep-work

退出码：0 全部通过；1 有失败用例。
"""

import argparse
import dataclasses
import os
import pathlib
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = pathlib.Path(__file__).resolve().parents[2]
RESTORE_SCRIPT = ROOT / "scripts" / "linux" / "pitr_restore.sh"

# 与 scripts/linux/pitr_truncate_wal.py 及 C++ 侧一致的磁盘格式常量。
SEG_MAGIC = b"WLS1"
SEG_VERSION = 1
SEG_HEADER_BYTES = 20
REC_MAGIC = b"WALR"
REC_VERSION = 1
REC_HEADER_BYTES = 24
MAX_PAYLOAD_BYTES = 1024 * 1024
HARD_STATE_MAGIC = 0x31545348
HARD_STATE_BYTES = 20
VOTED_FOR_NONE = 0xFFFFFFFF

EXIT_OK = 0
EXIT_USAGE = 2
EXIT_SNAPSHOT_INVALID = 3
EXIT_TARGET_NOT_AFTER_SNAPSHOT = 4
EXIT_WAL_GAP = 5
EXIT_WAL_CORRUPT = 6
EXIT_WAL_ENDS_BEFORE_TARGET = 7

DEFAULT_SOURCE = ROOT / "artifacts" / "backup-verify"


# ---------------------------------------------------------------------------
# 小工具
# ---------------------------------------------------------------------------
def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def u32(buf: bytes, offset: int) -> int:
    return struct.unpack_from("<I", buf, offset)[0]


def u64(buf: bytes, offset: int) -> int:
    return struct.unpack_from("<Q", buf, offset)[0]


def encode_record(term: int, lsn: int, payload: bytes) -> bytes:
    """按 WalLog 记录格式生成一条记录（仅测试构造段用）。"""
    buffer = bytearray(REC_HEADER_BYTES + len(payload) + 4)
    buffer[0:4] = REC_MAGIC
    buffer[4] = REC_VERSION
    struct.pack_into("<I", buffer, 8, term)
    struct.pack_into("<Q", buffer, 12, lsn)
    struct.pack_into("<I", buffer, 20, len(payload))
    buffer[REC_HEADER_BYTES : REC_HEADER_BYTES + len(payload)] = payload
    struct.pack_into(
        "<I", buffer, REC_HEADER_BYTES + len(payload), crc32(bytes(buffer[: REC_HEADER_BYTES + len(payload)]))
    )
    return bytes(buffer)


def build_segment(start_index: int, raw_records) -> bytes:
    """按 WalLog 段格式生成一个 `WLS1` 段（仅测试构造段用）。"""
    header = bytearray(SEG_HEADER_BYTES)
    header[0:4] = SEG_MAGIC
    header[4] = SEG_VERSION
    struct.pack_into("<I", header, 8, start_index)
    struct.pack_into("<I", header, 12, 0)
    struct.pack_into("<I", header, 16, crc32(bytes(header[0:16])))
    return bytes(header) + b"".join(raw_records)


def parse_wal_segments(wal_dir: pathlib.Path):
    """解析目录里的 wal-*.log，返回 [{start, path, records:[{index,term,raw,payload,offset,file}]}]。"""
    segments = []
    for path in sorted(pathlib.Path(wal_dir).glob("wal-*.log")):
        data = path.read_bytes()
        if len(data) < SEG_HEADER_BYTES or data[0:4] != SEG_MAGIC:
            raise ValueError(f"bad WAL segment: {path}")
        start = u32(data, 8)
        offset = SEG_HEADER_BYTES
        index = start
        records = []
        while offset < len(data):
            if data[offset : offset + 4] != REC_MAGIC:
                raise ValueError(f"bad record magic at {path}:{offset}")
            payload_len = u32(data, offset + 20)
            if payload_len > MAX_PAYLOAD_BYTES:
                raise ValueError(f"record payload too large at {path}:{offset}")
            total = REC_HEADER_BYTES + payload_len + 4
            raw = data[offset : offset + total]
            records.append(
                {
                    "index": index,
                    "term": u32(data, offset + 8),
                    "lsn": u64(data, offset + 12),
                    "raw": raw,
                    "payload": data[offset + REC_HEADER_BYTES : offset + REC_HEADER_BYTES + payload_len],
                    "offset": offset,
                    "file": path,
                }
            )
            offset += total
            index += 1
        segments.append({"start": start, "path": path, "records": records})
    segments.sort(key=lambda segment: segment["start"])
    return segments


def records_by_index(wal_dir: pathlib.Path):
    result = {}
    for segment in parse_wal_segments(wal_dir):
        for record in segment["records"]:
            result[record["index"]] = record
    return result


def parse_key_values(path: pathlib.Path):
    fields = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        fields[key.strip()] = value.strip()
    return fields


def parse_hard_state(path: pathlib.Path):
    data = path.read_bytes()
    if len(data) != HARD_STATE_BYTES:
        raise AssertionError(f"hard_state size {len(data)} != {HARD_STATE_BYTES}")
    if data[0:4] != b"HST1":
        raise AssertionError(f"hard_state magic {data[0:4]!r} != b'HST1'")
    if data[4] != 1:
        raise AssertionError(f"hard_state version {data[4]} != 1")
    stored = u32(data, 16)
    computed = crc32(data[0:16])
    if stored != computed:
        raise AssertionError(f"hard_state crc mismatch stored={stored:08x} computed={computed:08x}")
    return {"term": u32(data, 8), "voted_for": u32(data, 12), "crc_ok": True}


def free_port() -> int:
    sock = socket.socket()
    try:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]
    finally:
        sock.close()


def as_posix(path) -> str:
    """给 bash 脚本/进程的参数用 POSIX 风格路径（Windows 上也兼容 MSYS bash 的 glob）。"""
    return pathlib.Path(path).as_posix()


def spawn(cmd, log_path: pathlib.Path):
    log_handle = open(log_path, "wb")
    proc = subprocess.Popen(
        [str(part) for part in cmd],
        stdout=log_handle,
        stderr=subprocess.STDOUT,
        cwd=str(ROOT),
    )
    return proc, log_handle


def terminate(proc) -> None:
    if proc is None or proc.poll() is not None:
        return
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=5)


def run_command(cmd, timeout=120, cwd=None):
    return subprocess.run(
        [str(part) for part in cmd],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
        cwd=str(cwd) if cwd else str(ROOT),
    )


class TestFailure(AssertionError):
    pass


def check(condition, message: str) -> None:
    if not condition:
        raise TestFailure(message)


def expect_exit(result, expected: int, label: str) -> None:
    if result.returncode != expected:
        raise TestFailure(
            f"{label}: exit {result.returncode} != {expected}\n"
            f"  stdout: {result.stdout.strip()[-800:]}\n"
            f"  stderr: {result.stderr.strip()[-800:]}"
        )


def parse_log_fields(line: str):
    return dict(re.findall(r"(\w+)=(\S+)", line))


# ---------------------------------------------------------------------------
# 上下文与夹具
# ---------------------------------------------------------------------------
@dataclasses.dataclass
class Context:
    build_dir: pathlib.Path
    replicationd: pathlib.Path
    raftctl: pathlib.Path
    work: pathlib.Path
    source: pathlib.Path
    force_generate: bool
    keep_work: bool


@dataclasses.dataclass
class Fixture:
    source_label: str
    snapshot_archive: pathlib.Path
    snapshot_dir: pathlib.Path
    snapshot_index: int
    snapshot_term: int
    wal_archive: pathlib.Path
    wal_last_index: int
    target: int
    target_term: int
    target_key: str
    target_value: str
    pre_target_value: str
    snapshot_key: str
    snapshot_value: str

    @property
    def hard_state_term(self) -> int:
        return max(self.snapshot_term, self.target_term)

    @property
    def checks(self):
        return [(self.target_key, self.target_value), (self.snapshot_key, self.snapshot_value)]


def resolve_binary(build_dir: pathlib.Path, name: str) -> pathlib.Path:
    for candidate in (build_dir / "bin" / name, build_dir / "bin" / f"{name}.exe"):
        if candidate.is_file():
            return candidate
    raise SystemExit(f"pitr_test: 找不到 {build_dir}/bin/{name}（先构建 {build_dir}）")


def build_fixture(snapshot_archive: pathlib.Path, snapshot_dir: pathlib.Path, wal_archive: pathlib.Path, label: str):
    manifest = parse_key_values(snapshot_dir / "MANIFEST")
    snapshot_index = int(manifest["last_index"])
    snapshot_term = int(manifest["last_term"])
    records = records_by_index(wal_archive)
    if not records:
        raise SystemExit(f"pitr_test: WAL 归档没有记录: {wal_archive}")
    wal_last_index = max(records)
    target = wal_last_index
    if target <= snapshot_index:
        raise SystemExit(
            f"pitr_test: 夹具不合格（target={target} 必须 > snapshot_index={snapshot_index}）: {wal_archive}"
        )
    target_rec = records[target]
    target_payload = target_rec["payload"].decode("utf-8", "replace")
    if "=" not in target_payload:
        raise SystemExit(f"pitr_test: target 记录 payload 不是 k=v: {target_payload!r}")
    target_key, target_value = target_payload.split("=", 1)

    # 快照点最后一条记录（用于验证“恢复后仍保留快照状态”的 key）。
    snapshot_key, snapshot_value = "", ""
    if snapshot_index in records:
        snapshot_payload = records[snapshot_index]["payload"].decode("utf-8", "replace")
        if "=" in snapshot_payload:
            snapshot_key, snapshot_value = snapshot_payload.split("=", 1)
    if not snapshot_key:
        raise SystemExit(f"pitr_test: 快照 index={snapshot_index} 处没有 k=v 记录，夹具不合格")

    # target key 在快照之前必须有一个不同的旧值，才能证明“重放越过了快照点”。
    pre_target_value = ""
    for index in range(1, snapshot_index + 1):
        if index not in records:
            continue
        payload = records[index]["payload"].decode("utf-8", "replace")
        if payload.startswith(f"{target_key}="):
            pre_target_value = payload.split("=", 1)[1]
    if not pre_target_value:
        raise SystemExit(f"pitr_test: 快照前找不到 {target_key} 的旧值，夹具不合格")
    if pre_target_value == target_value:
        raise SystemExit(f"pitr_test: {target_key} 在快照前后值相同，无法区分 PITR 是否重放")

    return Fixture(
        source_label=label,
        snapshot_archive=snapshot_archive,
        snapshot_dir=snapshot_dir,
        snapshot_index=snapshot_index,
        snapshot_term=snapshot_term,
        wal_archive=wal_archive,
        wal_last_index=wal_last_index,
        target=target,
        target_term=target_rec["term"],
        target_key=target_key,
        target_value=target_value,
        pre_target_value=pre_target_value,
        snapshot_key=snapshot_key,
        snapshot_value=snapshot_value,
    )


def discover_fixture(source: pathlib.Path):
    """在 source 下寻找快照世代（snap-*/MANIFEST）与 WAL 段目录。"""
    if not source.is_dir():
        return None
    snapshot_candidates = []
    for manifest in source.rglob("MANIFEST"):
        directory = manifest.parent
        try:
            fields = parse_key_values(manifest)
            index = int(fields["last_index"])
        except (OSError, ValueError, KeyError):
            continue
        if directory.name != f"snap-{index}":
            continue
        if not (directory / "state.bin").is_file():
            continue
        snapshot_candidates.append((index, directory))
    if not snapshot_candidates:
        return None
    snapshot_index, snapshot_dir = max(snapshot_candidates, key=lambda item: item[0])

    wal_dirs = {path.parent for path in source.rglob("wal-*.log")}
    best_wal = None
    for wal_dir in sorted(wal_dirs):
        try:
            segments = parse_wal_segments(wal_dir)
            indexes = [record["index"] for segment in segments for record in segment["records"]]
        except (OSError, ValueError):
            continue
        if not indexes:
            continue
        last_index = max(indexes)
        if best_wal is None or last_index > best_wal[0]:
            best_wal = (last_index, wal_dir)
    if best_wal is None:
        return None
    return build_fixture(snapshot_dir.parent, snapshot_dir, best_wal[1], f"repo-artifacts:{source}")


class Cluster:
    """3 节点本地集群（仅 --generate 时使用）：写数据 → 快照 → 再写 → 停机取归档。"""

    def __init__(self, ctx: Context, base_dir: pathlib.Path):
        self.ctx = ctx
        self.base_dir = base_dir
        self.ports = []
        self.procs = []
        self.log_handles = []

    def start(self):
        self.base_dir.mkdir(parents=True, exist_ok=True)
        while len(self.ports) < 3:
            port = free_port()
            if port not in self.ports:
                self.ports.append(port)
        peers = ",".join(f"{index}:127.0.0.1:{port}" for index, port in enumerate(self.ports))
        for index, port in enumerate(self.ports):
            node_dir = self.base_dir / f"node{index}"
            node_dir.mkdir(parents=True, exist_ok=True)
            cmd = [
                self.ctx.replicationd,
                "--id",
                str(index),
                "--port",
                str(port),
                "--peers",
                peers,
                "--data-dir",
                node_dir / "wal",
                "--snapshot-dir",
                node_dir / "snap",
                "--hard-state",
                node_dir / "hard_state.bin",
                "--state-machine",
                "kv",
                "--metrics-port",
                "0",
                "--log-level",
                "warn",
            ]
            proc, handle = spawn(cmd, node_dir / "node.log")
            self.procs.append(proc)
            self.log_handles.append(handle)
        self.wait_leader(timeout=25)

    def stop(self):
        for proc in self.procs:
            terminate(proc)
        for handle in self.log_handles:
            try:
                handle.close()
            except OSError:
                pass
        self.procs = []
        self.log_handles = []

    def raftctl(self, *args, timeout=25):
        cmd = [self.ctx.raftctl]
        for port in self.ports:
            cmd += ["--port", str(port)]
        cmd += list(args)
        return run_command(cmd, timeout=timeout)

    def wait_leader(self, timeout=25.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.raftctl("--leader", timeout=10).returncode == 0:
                return
            time.sleep(0.05)
        raise RuntimeError("3 节点集群没有选出 leader")

    def propose(self, payload: str):
        result = self.raftctl("--propose", payload, timeout=20)
        if result.returncode != 0:
            raise RuntimeError(f"propose {payload!r} 失败: {result.stderr.strip()}")
        return result

    def take_snapshot(self):
        result = self.raftctl("--snapshot", timeout=60)
        if result.returncode != 0:
            raise RuntimeError(f"snapshot 失败: {result.stderr.strip()}")
        match = re.search(r"snapshot index=(\d+) bytes=(\d+)", result.stdout)
        if not match:
            raise RuntimeError(f"无法解析 snapshot 输出: {result.stdout!r}")
        return int(match.group(1))

    def wait_log(self, index: int, timeout_ms: int = 15000):
        result = self.raftctl("--wait-log", str(index), "--timeout-ms", str(timeout_ms), timeout=timeout_ms / 1000 + 5)
        if result.returncode != 0:
            raise RuntimeError(f"wait-log {index} 失败: {result.stderr.strip()}")


def generate_fixture(ctx: Context):
    """启动真实 3 节点集群生成 WAL 段 + 快照归档，然后停机复制。"""
    fixture_dir = ctx.work / "fixture"
    cluster = Cluster(ctx, fixture_dir / "cluster")
    try:
        cluster.start()
        for index in range(10):
            cluster.propose(f"k{index}=v{index}")
        snapshot_index = cluster.take_snapshot()
        cluster.propose("k0=after")
        cluster.wait_log(snapshot_index + 1)
    finally:
        cluster.stop()

    # 快照归档：任意一个节点上都应有 snap-<snapshot_index>（快照由 leader 产生并复制）。
    snapshot_source = None
    for index in range(3):
        candidate = fixture_dir / "cluster" / f"node{index}" / "snap" / f"snap-{snapshot_index}"
        if (candidate / "MANIFEST").is_file() and (candidate / "state.bin").is_file():
            snapshot_source = candidate
            break
    if snapshot_source is None:
        raise SystemExit(f"pitr_test: 生成夹具失败，找不到 snap-{snapshot_index}")

    snapshot_archive = fixture_dir / "snapshot-archive"
    snapshot_archive.mkdir(parents=True, exist_ok=True)
    destination = snapshot_archive / snapshot_source.name
    if destination.exists():
        shutil.rmtree(destination)
    shutil.copytree(snapshot_source, destination)

    # WAL 归档：选一个记录数覆盖到 snapshot_index+1 的节点，复制它的 wal-*.log。
    wal_archive = fixture_dir / "wal-archive"
    wal_archive.mkdir(parents=True, exist_ok=True)
    chosen = None
    for index in range(3):
        wal_dir = fixture_dir / "cluster" / f"node{index}" / "wal"
        try:
            records = records_by_index(wal_dir)
        except (OSError, ValueError):
            continue
        if records and max(records) >= snapshot_index + 1:
            chosen = wal_dir
            break
    if chosen is None:
        raise SystemExit("pitr_test: 生成夹具失败，没有节点的 WAL 覆盖到 target")
    for path in sorted(chosen.glob("wal-*.log")):
        shutil.copy2(path, wal_archive / path.name)

    print(
        f"[fixture] generated snapshot_index={snapshot_index} "
        f"snapshot={destination} wal={wal_archive}"
    )
    return build_fixture(snapshot_archive, destination, wal_archive, "generated:local-cluster")


# ---------------------------------------------------------------------------
# 被测脚本调用
# ---------------------------------------------------------------------------
def run_restore(
    ctx: Context,
    fixture: Fixture,
    target: int,
    out_dir: pathlib.Path,
    wal_archive=None,
    snapshot_archive=None,
    force=False,
):
    command = [
        "bash",
        as_posix(RESTORE_SCRIPT),
        "--snapshot-archive",
        as_posix(snapshot_archive if snapshot_archive is not None else fixture.snapshot_archive),
        "--wal-archive",
        as_posix(wal_archive if wal_archive is not None else fixture.wal_archive),
        "--target-index",
        str(target),
        "--output-dir",
        as_posix(out_dir),
        "--state-machine",
        "kv",
    ]
    if force:
        command.append("--force")
    return run_command(command, timeout=120)


class RecoveredNode:
    """用 PITR 输出目录启动一个单节点 replicationd，供查询校验。"""

    def __init__(self, ctx: Context, out_dir: pathlib.Path):
        self.ctx = ctx
        self.out_dir = out_dir
        self.port = free_port()
        self.log_path = out_dir / "recovered-node.log"
        self.proc = None
        self.handle = None

    def start(self):
        cmd = [
            self.ctx.replicationd,
            "--id",
            "0",
            "--port",
            str(self.port),
            "--peers",
            f"0:127.0.0.1:{self.port}",
            "--data-dir",
            self.out_dir / "raft",
            "--snapshot-dir",
            self.out_dir / "snap",
            "--hard-state",
            self.out_dir / "hard_state.bin",
            "--state-machine",
            "kv",
            "--log-level",
            "info",
        ]
        self.proc, self.handle = spawn(cmd, self.log_path)

    def stop(self):
        terminate(self.proc)
        if self.handle is not None:
            try:
                self.handle.close()
            except OSError:
                pass

    def __enter__(self):
        self.start()
        return self

    def __exit__(self, exc_type, exc, tb):
        self.stop()
        return False

    def log_text(self) -> str:
        try:
            return self.log_path.read_text(encoding="utf-8", errors="replace")
        except OSError:
            return ""

    def wait_listening(self, timeout=15.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            for line in self.log_text().splitlines():
                if "event=listening" in line:
                    return parse_log_fields(line)
            if self.proc.poll() is not None:
                raise TestFailure(f"replicationd 提前退出（rc={self.proc.returncode}）:\n{self.log_text()[-1500:]}")
            time.sleep(0.05)
        raise TestFailure(f"replicationd 没有打印 listening 日志:\n{self.log_text()[-1500:]}")

    def raftctl(self, *args, timeout=15):
        return run_command([self.ctx.raftctl, "--port", str(self.port)] + list(args), timeout=timeout)

    def wait_leader(self, timeout=15.0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.raftctl("--leader", timeout=5).returncode == 0:
                return
            time.sleep(0.05)
        raise TestFailure(f"恢复节点没有选出 leader:\n{self.log_text()[-1500:]}")

    def status(self):
        result = self.raftctl("--status")
        check(result.returncode == 0, f"--status 失败: {result.stderr.strip()}")
        match = re.search(
            r"role=(-?\d+) leader=(-?\d+) term=(\d+) log=(\d+) commit=(\d+)",
            result.stdout,
        )
        check(match is not None, f"无法解析 --status 输出: {result.stdout!r}")
        return {
            "role": int(match.group(1)),
            "leader": int(match.group(2)),
            "term": int(match.group(3)),
            "log": int(match.group(4)),
            "commit": int(match.group(5)),
        }

    def query(self, key: str, timeout=15.0):
        deadline = time.time() + timeout
        last = ""
        while time.time() < deadline:
            result = self.raftctl("--query", key, timeout=8)
            last = result.stdout + result.stderr
            match = re.search(r"query key=.*? found=(\d+) value=(.*)$", result.stdout.strip())
            if result.returncode == 0 and match:
                return {"found": int(match.group(1)), "value": match.group(2)}
            time.sleep(0.05)
        raise TestFailure(f"query {key!r} 失败: {last.strip()}")


# ---------------------------------------------------------------------------
# 用例
# ---------------------------------------------------------------------------
def assert_restored_layout(fixture: Fixture, out_dir: pathlib.Path, expected_hard_state_term: int):
    snapshot_generation = out_dir / "snap" / f"snap-{fixture.snapshot_index}"
    check(
        (snapshot_generation / "MANIFEST").is_file() and (snapshot_generation / "state.bin").is_file(),
        f"快照布局错误：缺 {snapshot_generation}（必须保持 snap-<index>/ 布局，不能摊平）",
    )
    check(
        not (out_dir / "snap" / "MANIFEST").exists() and not (out_dir / "snap" / "state.bin").exists(),
        "快照被摊平到 snap/ 根目录（SnapshotStore 会扫不到）",
    )
    manifest = parse_key_values(snapshot_generation / "MANIFEST")
    check(int(manifest["last_index"]) == fixture.snapshot_index, "恢复后 MANIFEST last_index 与所选快照不一致")

    current = parse_key_values(out_dir / "raft" / "CURRENT")
    check(int(current["base_index"]) == fixture.snapshot_index, f"CURRENT.base_index={current['base_index']} != 快照 index")

    segments = parse_wal_segments(out_dir / "raft")
    indexes = [record["index"] for segment in segments for record in segment["records"]]
    check(indexes == list(range(fixture.snapshot_index + 1, fixture.target + 1)), f"截断 WAL index 不精确: {indexes[:5]}...")

    hard_state = parse_hard_state(out_dir / "hard_state.bin")
    check(hard_state["term"] == expected_hard_state_term, f"hard_state term={hard_state['term']} != {expected_hard_state_term}")
    check(hard_state["voted_for"] == VOTED_FOR_NONE, f"hard_state voted_for={hard_state['voted_for']} != -1")
    check(hard_state["term"] >= fixture.snapshot_term, "hard_state term < 快照 last_term（term 回退风险）")

    info = parse_key_values(out_dir / "PITR_INFO")
    check(int(info["snapshot_index"]) == fixture.snapshot_index, "PITR_INFO.snapshot_index 不一致")
    check(int(info["target_index"]) == fixture.target, "PITR_INFO.target_index 不一致")
    check(int(info["last_wal_index"]) == fixture.target, "PITR_INFO.last_wal_index != target")
    check(int(info["hard_state_term"]) == expected_hard_state_term, "PITR_INFO.hard_state_term 不一致")
    check(info.get("voted_for") == "-1", "PITR_INFO.voted_for != -1")
    return hard_state


def test_basic_pitr_and_runtime(ctx: Context, fixture: Fixture):
    out_dir = ctx.work / "basic" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir)
    expect_exit(result, EXIT_OK, "真实归档 PITR 恢复")
    hard_state = assert_restored_layout(fixture, out_dir, fixture.hard_state_term)
    check(
        hard_state["term"] >= fixture.snapshot_term,
        f"hard_state term={hard_state['term']} < 快照 last_term={fixture.snapshot_term}",
    )

    with RecoveredNode(ctx, out_dir) as node:
        listening = node.wait_listening()
        check(int(listening["log"]) == fixture.target, f"恢复节点启动 log={listening['log']} != target={fixture.target}")
        check(
            int(listening["term"]) == hard_state["term"],
            f"恢复节点启动 term={listening['term']} != hard_state term={hard_state['term']}",
        )
        check(
            int(listening["term"]) >= fixture.snapshot_term,
            f"恢复节点启动 term={listening['term']} < 快照 last_term={fixture.snapshot_term}（term 回退）",
        )
        node.wait_leader()
        status = node.status()
        check(status["term"] >= hard_state["term"], f"运行中 term={status['term']} 回退到 hard_state term 以下")
        check(status["log"] >= fixture.target, f"恢复节点 log={status['log']} < target={fixture.target}")

        for key, expected_value in fixture.checks:
            reply = node.query(key)
            check(reply["found"] == 1, f"恢复后 query {key} 应为 found=1（快照 base + WAL 到 target 应包含它）")
            check(
                reply["value"] == expected_value,
                f"恢复后 query {key}={reply['value']!r} != 期望 {expected_value!r}",
            )
        # target key 必须是重放后的新值，而不是快照里的旧值（PITR 精确点校验）。
        reply = node.query(fixture.target_key)
        check(
            reply["value"] == fixture.target_value and reply["value"] != fixture.pre_target_value,
            f"PITR 没有精确恢复到 target：{fixture.target_key}={reply['value']!r} "
            f"(快照旧值={fixture.pre_target_value!r}, target 新值={fixture.target_value!r})",
        )


def test_target_equal_snapshot_rejected(ctx: Context, fixture: Fixture):
    out_dir = ctx.work / "target-eq-snapshot" / "out"
    result = run_restore(ctx, fixture, fixture.snapshot_index, out_dir)
    expect_exit(result, EXIT_TARGET_NOT_AFTER_SNAPSHOT, "target==快照 index 应拒绝")
    check("must be > snapshot index" in result.stderr, f"错误信息缺少 target>snapshot 说明: {result.stderr.strip()}")
    check(not out_dir.exists(), "失败后未清理本次新建的半成品输出目录")


def test_target_before_only_snapshot_rejected(ctx: Context, fixture: Fixture):
    if fixture.snapshot_index <= 1:
        return
    out_dir = ctx.work / "target-below-snapshot" / "out"
    result = run_restore(ctx, fixture, fixture.snapshot_index - 1, out_dir)
    expect_exit(result, EXIT_SNAPSHOT_INVALID, "target 之前没有快照时应在快照侧失败(3)")
    check(not out_dir.exists(), "失败后未清理本次新建的半成品输出目录")


def _copy_wal_archive(fixture: Fixture, destination: pathlib.Path) -> pathlib.Path:
    if destination.exists():
        shutil.rmtree(destination)
    shutil.copytree(fixture.wal_archive, destination)
    return destination


def test_bad_record_crc_rejected(ctx: Context, fixture: Fixture):
    wal_dir = _copy_wal_archive(fixture, ctx.work / "bad-record-crc" / "wal")
    records = records_by_index(wal_dir)
    target_record = records[fixture.target]
    path = target_record["file"]
    data = bytearray(path.read_bytes())
    payload_len = u32(data, target_record["offset"] + 20)
    position = target_record["offset"] + REC_HEADER_BYTES + (0 if payload_len > 0 else 8)
    data[position] ^= 0xFF
    path.write_bytes(data)
    out_dir = ctx.work / "bad-record-crc" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir, wal_archive=wal_dir)
    expect_exit(result, EXIT_WAL_CORRUPT, "记录 CRC 损坏应报错")
    check(not out_dir.exists(), "CRC 失败后未清理半成品输出目录")


def test_bad_segment_header_crc_rejected(ctx: Context, fixture: Fixture):
    wal_dir = _copy_wal_archive(fixture, ctx.work / "bad-header-crc" / "wal")
    segment = sorted(wal_dir.glob("wal-*.log"))[0]
    data = bytearray(segment.read_bytes())
    data[5] ^= 0xFF  # reserved 字节，属于段头 CRC 覆盖范围
    segment.write_bytes(data)
    result = run_restore(ctx, fixture, fixture.target, ctx.work / "bad-header-crc" / "out", wal_archive=wal_dir)
    expect_exit(result, EXIT_WAL_CORRUPT, "段头 CRC 损坏应报错")


def test_bad_segment_magic_rejected(ctx: Context, fixture: Fixture):
    wal_dir = _copy_wal_archive(fixture, ctx.work / "bad-magic" / "wal")
    segment = sorted(wal_dir.glob("wal-*.log"))[0]
    data = bytearray(segment.read_bytes())
    data[0:4] = b"WALR"  # 旧脚本的错误假设：段头 magic 不是 WALR
    segment.write_bytes(data)
    result = run_restore(ctx, fixture, fixture.target, ctx.work / "bad-magic" / "out", wal_archive=wal_dir)
    expect_exit(result, EXIT_WAL_CORRUPT, "段头 magic 非法应报错")
    check("WLS1" in result.stderr, f"错误信息应提示真实 magic WLS1: {result.stderr.strip()}")


def test_snapshot_crc_corrupt_rejected(ctx: Context, fixture: Fixture):
    archive = ctx.work / "bad-snapshot" / "snapshot-archive"
    if archive.exists():
        shutil.rmtree(archive)
    generation = archive / f"snap-{fixture.snapshot_index}"
    generation.parent.mkdir(parents=True)
    shutil.copytree(fixture.snapshot_dir, generation)
    state = bytearray((generation / "state.bin").read_bytes())
    check(len(state) > 0, "快照 state.bin 为空，无法构造 CRC 损坏用例")
    state[0] ^= 0xFF
    (generation / "state.bin").write_bytes(state)
    out_dir = ctx.work / "bad-snapshot" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir, snapshot_archive=archive)
    expect_exit(result, EXIT_SNAPSHOT_INVALID, "快照 state.bin CRC 损坏应报错(3)")
    check("crc mismatch" in result.stderr, f"错误信息应说明快照 CRC 不匹配: {result.stderr.strip()}")
    check(not out_dir.exists(), "快照校验失败后未清理半成品输出目录")


def _rewrite_manifest_index(generation: pathlib.Path, index: int, term: int) -> None:
    fields = parse_key_values(generation / "MANIFEST")
    (generation / "MANIFEST").write_text(
        f"version={fields['version']}\n"
        f"last_index={index}\n"
        f"last_term={term}\n"
        f"state_bytes={fields['state_bytes']}\n"
        f"state_crc={fields['state_crc']}\n",
        encoding="utf-8",
    )


def test_older_snapshot_selected_and_replayed(ctx: Context, fixture: Fixture):
    """归档里只有更老的快照（< snapshot-1）时，应从该 base 重放到 target。"""
    if fixture.snapshot_index < 3:
        return
    older_index = fixture.snapshot_index - 2
    archive = ctx.work / "older-snapshot" / "snapshot-archive"
    if archive.exists():
        shutil.rmtree(archive)
    generation = archive / f"snap-{older_index}"
    generation.parent.mkdir(parents=True)
    shutil.copytree(fixture.snapshot_dir, generation)
    _rewrite_manifest_index(generation, older_index, fixture.snapshot_term)

    out_dir = ctx.work / "older-snapshot" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir, snapshot_archive=archive)
    expect_exit(result, EXIT_OK, "只用更老快照的 PITR 恢复")
    info = parse_key_values(out_dir / "PITR_INFO")
    check(int(info["snapshot_index"]) == older_index, f"应选择最老可用快照 base={older_index}: {info['snapshot_index']}")
    check(int(info["target_index"]) == fixture.target, "PITR_INFO.target_index 不一致")
    replay_count = int(info["records_replayed"])
    check(
        replay_count == fixture.target - older_index,
        f"records_replayed={replay_count} != target-snapshot={fixture.target - older_index}",
    )
    indexes = [record["index"] for segment in parse_wal_segments(out_dir / "raft") for record in segment["records"]]
    check(indexes == list(range(older_index + 1, fixture.target + 1)), f"老 base 重放 WAL 区间错误: {indexes}")

    with RecoveredNode(ctx, out_dir) as node:
        listening = node.wait_listening()
        check(int(listening["log"]) == fixture.target, f"老 base 恢复节点 log={listening['log']} != target")
        node.wait_leader()
        for key, expected_value in fixture.checks:
            reply = node.query(key)
            check(reply["found"] == 1 and reply["value"] == expected_value, f"老 base 重放 query {key} 错误: {reply}")


def _write_crafted_archive(directory: pathlib.Path, segments) -> pathlib.Path:
    if directory.exists():
        shutil.rmtree(directory)
    directory.mkdir(parents=True)
    for start_index, raw_records in segments:
        (directory / f"wal-{start_index:09d}.log").write_bytes(build_segment(start_index, raw_records))
    return directory


def test_missing_segment_gap_rejected(ctx: Context, fixture: Fixture):
    records = records_by_index(fixture.wal_archive)
    raw = records[fixture.target]["raw"]
    # index: target, target+2, target+3；缺 target+1，但后面还有记录 → 缺段(5)。
    segments = [
        (fixture.target, [raw]),
        (fixture.target + 2, [raw, raw]),
    ]
    wal_dir = _write_crafted_archive(ctx.work / "gap" / "wal", segments)
    result = run_restore(ctx, fixture, fixture.target + 3, ctx.work / "gap" / "out", wal_archive=wal_dir)
    expect_exit(result, EXIT_WAL_GAP, "WAL 中间缺段应报错")
    check("gap" in result.stderr.lower() or "missing index" in result.stderr.lower(), f"错误信息不明确: {result.stderr.strip()}")


def test_archive_ends_before_target_rejected(ctx: Context, fixture: Fixture):
    records = records_by_index(fixture.wal_archive)
    available = [records[index]["raw"] for index in range(1, fixture.target) if index in records]
    wal_dir = _write_crafted_archive(ctx.work / "short" / "wal", [(1, available)])
    out_dir = ctx.work / "short" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir, wal_archive=wal_dir)
    expect_exit(result, EXIT_WAL_ENDS_BEFORE_TARGET, "WAL 在 target 之前结束应报错")
    check(not out_dir.exists(), "失败后未清理半成品输出目录")

    empty_dir = ctx.work / "short" / "empty-wal"
    empty_dir.mkdir(parents=True, exist_ok=True)
    result = run_restore(ctx, fixture, fixture.target, ctx.work / "short" / "out2", wal_archive=empty_dir)
    expect_exit(result, EXIT_WAL_ENDS_BEFORE_TARGET, "空 WAL 归档应报错")


def test_hard_state_prevents_term_rollback(ctx: Context, fixture: Fixture):
    """恢复后节点启动 term 必须 >= 快照 last_term（修复前是 term=0 → 选举 term=1）。"""
    out_dir = ctx.work / "term" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir)
    expect_exit(result, EXIT_OK, "term 回退回归用例恢复")
    hard_state = parse_hard_state(out_dir / "hard_state.bin")
    check(hard_state["term"] >= fixture.snapshot_term, "hard_state term 小于快照 last_term")
    with RecoveredNode(ctx, out_dir) as node:
        listening = node.wait_listening()
        check(
            int(listening["term"]) >= fixture.snapshot_term,
            f"节点启动 term={listening['term']} < 快照 last_term={fixture.snapshot_term}（term 回退）",
        )
        node.wait_leader()
        status = node.status()
        check(status["term"] > int(listening["term"]), f"选举后 term 没有前进: {status}")
        check(status["term"] >= hard_state["term"], "选举后 term 小于恢复的 hard_state term")


def test_post_gc_archive_starting_after_snapshot(ctx: Context, fixture: Fixture):
    """WAL GC 后归档从快照之后开始（缺 <=snapshot 的旧段）也必须能恢复。

    注意：段头 start 必须等于 snapshot+1，且记录要连续覆盖到 target；
    生成夹具的 snapshot_index 与 target 之间可能有空洞，不能只放 target 一条。
    """
    records = records_by_index(fixture.wal_archive)
    # GC 后的归档必须从 snapshot+1 连续覆盖到 target；只放 target 一条会在
    # snapshot+1..target-1 之间留下 gap，截断器会按 exit 5 拒绝。
    start = fixture.snapshot_index + 1
    raws = [records[index]["raw"] for index in range(start, fixture.target + 1) if index in records]
    if not raws:
        raise SystemExit(f"pitr_test: 夹具缺少 snapshot+1..target 的 WAL 记录: {start}..{fixture.target}")
    wal_dir = _write_crafted_archive(ctx.work / "post-gc" / "wal", [(start, raws)])
    out_dir = ctx.work / "post-gc" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir, wal_archive=wal_dir)
    expect_exit(result, EXIT_OK, "GC 后归档（从 snapshot+1 开始）应能恢复")
    assert_restored_layout(fixture, out_dir, fixture.hard_state_term)
    with RecoveredNode(ctx, out_dir) as node:
        node.wait_listening()
        node.wait_leader()
        for key, expected_value in fixture.checks:
            reply = node.query(key)
            check(reply["found"] == 1 and reply["value"] == expected_value, f"GC 后归档恢复 query {key} 错误: {reply}")


def test_multi_segment_restore(ctx: Context, fixture: Fixture):
    """跨多个 WAL 段归档（且 target 之后还有记录被裁掉）的恢复 + 运行校验。"""
    records = records_by_index(fixture.wal_archive)
    extra = encode_record(fixture.target_term, 9001, b"kx=extra")
    # 段 1 覆盖到 target，段 2 是 target 之后的一条记录；target+1 才包含两条重放记录。
    segments = [
        (1, [records[index]["raw"] for index in range(1, fixture.target + 1) if index in records]),
        (fixture.target + 1, [extra]),
    ]
    wal_dir = _write_crafted_archive(ctx.work / "multi" / "wal", segments)
    out_dir = ctx.work / "multi" / "out"
    target = fixture.target + 1
    result = run_restore(ctx, fixture, target, out_dir, wal_archive=wal_dir)
    expect_exit(result, EXIT_OK, "多段 WAL 归档应能恢复")
    segments_out = parse_wal_segments(out_dir / "raft")
    indexes = [record["index"] for segment in segments_out for record in segment["records"]]
    # 恢复只保留 snapshot+1..target；不要写死成 [fixture.target, target]：生成夹具
    # 的 snapshot_index 与 target 之间可能有空洞（target 不一定等于 snapshot+1）。
    expected_indexes = list(range(fixture.snapshot_index + 1, target + 1))
    check(indexes == expected_indexes, f"多段截断 index 不精确: {indexes} != {expected_indexes}")
    check(len(segments_out) == 2, f"多段截断应保留 2 个输出段（got {len(segments_out)}）")
    with RecoveredNode(ctx, out_dir) as node:
        node.wait_listening()
        node.wait_leader()
        reply = node.query("kx")
        check(reply["found"] == 1 and reply["value"] == "extra", f"跨段重放的 kx=extra 未生效: {reply}")
        reply = node.query(fixture.target_key)
        check(reply["value"] == fixture.target_value, f"多段恢复 target key 错误: {reply}")


def test_truncation_drops_records_beyond_target(ctx: Context, fixture: Fixture):
    """归档里 target 之后还有记录时必须被裁掉（最后 index 精确等于 target）。"""
    records = records_by_index(fixture.wal_archive)
    extra = encode_record(fixture.target_term, 9002, b"ky=extra")
    raws = [records[index]["raw"] for index in range(1, fixture.target + 1) if index in records]
    wal_dir = _write_crafted_archive(ctx.work / "truncate" / "wal", [(1, raws + [extra])])
    out_dir = ctx.work / "truncate" / "out"
    result = run_restore(ctx, fixture, fixture.target, out_dir, wal_archive=wal_dir)
    expect_exit(result, EXIT_OK, "target 之后记录应被裁掉")
    indexes = [record["index"] for segment in parse_wal_segments(out_dir / "raft") for record in segment["records"]]
    check(indexes and indexes[-1] == fixture.target, f"最后 index={indexes[-1] if indexes else None} != target={fixture.target}")
    check(len(indexes) == fixture.target - fixture.snapshot_index, f"截断后记录数={len(indexes)} 不是 target-snapshot")
    with RecoveredNode(ctx, out_dir) as node:
        node.wait_listening()
        node.wait_leader()
        reply = node.query("ky")
        check(reply["found"] == 0, f"target 之后的 ky=extra 被错误重放: {reply}")


def test_output_dir_policy(ctx: Context, fixture: Fixture):
    out_dir = ctx.work / "out-policy" / "out"
    out_dir.mkdir(parents=True)
    (out_dir / "stale.txt").write_text("stale", encoding="utf-8")
    result = run_restore(ctx, fixture, fixture.target, out_dir)
    expect_exit(result, EXIT_USAGE, "非空输出目录未加 --force 应报 usage 错误(2)")
    result = run_restore(ctx, fixture, fixture.target, out_dir, force=True)
    expect_exit(result, EXIT_OK, "--force 应允许覆盖非空输出目录")


TESTS = [
    ("basic-pitr-and-runtime", test_basic_pitr_and_runtime),
    ("target-equal-snapshot-rejected", test_target_equal_snapshot_rejected),
    ("target-before-only-snapshot-rejected", test_target_before_only_snapshot_rejected),
    ("bad-record-crc-rejected", test_bad_record_crc_rejected),
    ("bad-segment-header-crc-rejected", test_bad_segment_header_crc_rejected),
    ("bad-segment-magic-rejected", test_bad_segment_magic_rejected),
    ("snapshot-crc-corrupt-rejected", test_snapshot_crc_corrupt_rejected),
    ("missing-segment-gap-rejected", test_missing_segment_gap_rejected),
    ("archive-ends-before-target-rejected", test_archive_ends_before_target_rejected),
    ("hard-state-prevents-term-rollback", test_hard_state_prevents_term_rollback),
    ("post-gc-archive-starting-after-snapshot", test_post_gc_archive_starting_after_snapshot),
    ("older-snapshot-selected-and-replayed", test_older_snapshot_selected_and_replayed),
    ("multi-segment-restore", test_multi_segment_restore),
    ("truncation-drops-records-beyond-target", test_truncation_drops_records_beyond_target),
    ("output-dir-policy", test_output_dir_policy),
]


# ---------------------------------------------------------------------------
def main(argv=None) -> int:
    global CONTEXT

    parser = argparse.ArgumentParser(description="Local PITR end-to-end test (real WalLog segments + snapshot archive).")
    parser.add_argument("--build-dir", default=str(ROOT / "build-linux"), help="build dir containing bin/replicationd + bin/raftctl")
    parser.add_argument("--source", default=str(DEFAULT_SOURCE), help="snapshot+WAL artifacts root (default: artifacts/backup-verify)")
    parser.add_argument("--generate", action="store_true", help="force generating a fresh 3-node cluster fixture")
    parser.add_argument("--work", default=None, help="work dir (default: a fresh system temp dir)")
    parser.add_argument("--keep-work", action="store_true", help="keep the work dir after the run")
    args = parser.parse_args(argv)

    build_dir = pathlib.Path(args.build_dir).resolve()
    replicationd = resolve_binary(build_dir, "replicationd")
    raftctl = resolve_binary(build_dir, "raftctl")
    if args.work:
        work = pathlib.Path(args.work).resolve()
        if work.exists():
            shutil.rmtree(work)
        work.mkdir(parents=True)
    else:
        work = pathlib.Path(tempfile.mkdtemp(prefix="pitr-e2e-"))
    ctx = Context(
        build_dir=build_dir,
        replicationd=replicationd,
        raftctl=raftctl,
        work=work,
        source=pathlib.Path(args.source).resolve(),
        force_generate=args.generate,
        keep_work=args.keep_work,
    )
    CONTEXT = ctx

    fixture = None if args.generate else discover_fixture(ctx.source)
    if fixture is None:
        if args.generate:
            print(f"[fixture] --generate：启动 3 节点集群生成真实 WAL/快照归档（work={work}）")
        else:
            print(f"[fixture] {ctx.source} 没有可用产物，改为启动 3 节点集群生成夹具（work={work}）")
        fixture = generate_fixture(ctx)
    print(
        f"[fixture] source={fixture.source_label} snapshot_index={fixture.snapshot_index} "
        f"snapshot_term={fixture.snapshot_term} wal_last_index={fixture.wal_last_index} "
        f"target={fixture.target} hard_state_term={fixture.hard_state_term}"
    )
    print(f"[fixture] replicationd={ctx.replicationd}")
    print(f"[fixture] raftctl={ctx.raftctl}")
    print(f"[work] {work}")

    failures = []
    for name, func in TESTS:
        started = time.time()
        try:
            func(ctx, fixture)
            print(f"[PASS] {name} ({time.time() - started:.2f}s)")
        except TestFailure as failure:
            print(f"[FAIL] {name}: {failure}")
            failures.append(name)
        except Exception as error:  # noqa: BLE001 - 测试汇总需要兜底
            print(f"[FAIL] {name}: unexpected {type(error).__name__}: {error}")
            failures.append(name)

    print()
    if failures:
        print(f"PITR TEST FAILED: {len(failures)}/{len(TESTS)} 用例失败: {', '.join(failures)}")
        return 1
    print(f"PITR TEST PASSED: {len(TESTS)}/{len(TESTS)} 用例通过")
    if ctx.keep_work:
        print(f"[work] kept at {work}")
    else:
        shutil.rmtree(work, ignore_errors=True)
    return 0


CONTEXT = None  # 由 main() 设置，供 RecoveredNode 访问


if __name__ == "__main__":
    sys.exit(main())
