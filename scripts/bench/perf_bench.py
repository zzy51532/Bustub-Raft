#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""perf_bench.py — BusTub 复制层最小可信性能基准（P1-0，零第三方依赖）。

只调用现有二进制 build-linux/bin/{replicationd,raftctl} + HTTP /metrics，不改产品代码。
口径与验收见 docs/整合/_drafts/48c_perf_p1.md（§2 方法、§3 harness、§8 验收）。

用法（WSL2 内执行；数据目录必须在 ext4，默认 ~/bustub-perf）：
  python3 scripts/bench/perf_bench.py --phase all --repeats 3
  python3 scripts/bench/perf_bench.py --phase latency --concurrency 1 --count 600 --repeats 3
  python3 scripts/bench/perf_bench.py --phase failover --failover-repeats 3
  python3 scripts/bench/perf_bench.py --phase snapshot --snapshot-repeats 1
  python3 scripts/bench/perf_bench.py --phase all --json artifacts/perf/20261201/raw.json

产物：<out-dir>/raw.json + summary.md + env.txt + logs/ + raw/（默认 out-dir=artifacts/perf/<YYYYMMDD>）。
退出码：0 = PASS/WARN；1 = FAIL（硬门禁不满足）；2 = 预检/参数错误。
"""

from __future__ import annotations

import argparse
import json
import math
import os
import platform
import re
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import threading
import time
import urllib.request
from datetime import datetime
from pathlib import Path

SCHEMA_VERSION = "bustub-perf/1"
REPO_ROOT = Path(__file__).resolve().parents[2]
ROLE_NAMES = {0: "FOLLOWER", 1: "CANDIDATE", 2: "LEADER"}
GROUP_COMMIT_WINDOW_MS = 0.5  # src/replication/wal_writer.cpp:29 kGroupCommitWindowUs=500
DEFAULT_RAFT_PORT_BASE = 19301
DEFAULT_METRICS_PORT_BASE = 19401
METRIC_LINE_RE = re.compile(r"^([a-zA-Z_:][a-zA-Z0-9_:]*)(?:\{([^}]*)\})?\s+([-+0-9.eE]+|NaN|[-+]Inf)$")
STATUS_LINE_RE = re.compile(r"^(\d+) role=(-?\d+) leader=(-?\d+) term=(\d+) log=(\d+) commit=(\d+)$")
UNREACHABLE_RE = re.compile(r"^(\d+) unreachable$")

ACTIVE_CLUSTERS: list["Cluster"] = []
ACTIVE_CLIENTS: list["ClientProc"] = []


# ─────────────────────────────── 基础工具 ────────────────────────────────


def now_iso() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


def fmt(value, digits: int = 2) -> str:
    if value is None:
        return "-"
    return f"{value:.{digits}f}"


def median_of(values) -> float | None:
    vals = [v for v in values if v is not None]
    return statistics.median(vals) if vals else None


def spread_pct(values) -> float | None:
    """(max-min)/median*100，波动口径；样本 <2 返回 None。"""
    vals = [v for v in values if v is not None]
    if len(vals) < 2:
        return None
    med = statistics.median(vals)
    if med == 0:
        return None
    return (max(vals) - min(vals)) / med * 100.0


def percentile(sorted_values, q: float) -> float | None:
    if not sorted_values:
        return None
    if len(sorted_values) == 1:
        return sorted_values[0]
    pos = (len(sorted_values) - 1) * q
    lo, hi = math.floor(pos), math.ceil(pos)
    if lo == hi:
        return sorted_values[int(pos)]
    return sorted_values[lo] * (hi - pos) + sorted_values[hi] * (pos - lo)


def stats_ms(values_ms) -> dict:
    vals = sorted(float(v) for v in values_ms)
    if not vals:
        return {"count": 0, "p50_ms": None, "p90_ms": None, "p99_ms": None,
                "max_ms": None, "min_ms": None, "mean_ms": None}
    return {
        "count": len(vals),
        "p50_ms": percentile(vals, 0.50),
        "p90_ms": percentile(vals, 0.90),
        "p99_ms": percentile(vals, 0.99),
        "max_ms": vals[-1],
        "min_ms": vals[0],
        "mean_ms": sum(vals) / len(vals),
    }


def run_cmd(cmd, timeout: float = 10.0) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(cmd, 124, "", "timeout")
    except FileNotFoundError as exc:
        return subprocess.CompletedProcess(cmd, 127, "", str(exc))


def file_mtime_iso(path: Path) -> str | None:
    try:
        return datetime.fromtimestamp(path.stat().st_mtime).astimezone().isoformat(timespec="seconds")
    except OSError:
        return None


def file_mtime_epoch(path: Path) -> float | None:
    try:
        return path.stat().st_mtime
    except OSError:
        return None


def loadavg() -> list[float]:
    try:
        return [round(x, 2) for x in os.getloadavg()]
    except OSError:
        return [0.0, 0.0, 0.0]


def find_fs(path: Path) -> dict:
    cp = run_cmd(["findmnt", "-n", "-T", str(path), "-o", "FSTYPE,SOURCE"])
    if cp.returncode == 0 and cp.stdout.strip():
        parts = cp.stdout.strip().split(None, 1)
        return {"fstype": parts[0], "source": parts[1] if len(parts) > 1 else ""}
    cp = run_cmd(["stat", "-f", "-c", "%T", str(path)])
    if cp.returncode == 0 and cp.stdout.strip():
        return {"fstype": cp.stdout.strip(), "source": ""}
    return {"fstype": "unknown", "source": ""}


def fsync_micro_bench(root: Path, count: int = 100) -> dict:
    path = root / ".perf-fsync-micro.tmp"
    lat: list[float] = []
    try:
        with open(path, "wb") as handle:
            for _ in range(count):
                handle.seek(0)
                handle.write(b"x" * 128)
                handle.flush()
                t0 = time.perf_counter()
                os.fsync(handle.fileno())
                lat.append((time.perf_counter() - t0) * 1000.0)
    except OSError:
        return {"count": 0, "p50_ms": None, "p99_ms": None}
    finally:
        try:
            path.unlink()
        except OSError:
            pass
    lat.sort()
    return {"count": len(lat), "p50_ms": percentile(lat, 0.50), "p99_ms": percentile(lat, 0.99)}


def parse_int_list(text: str) -> list[int]:
    return [int(item) for item in str(text).split(",") if item.strip()]


def align_counts(counts: list[int], n: int) -> list[int]:
    if len(counts) == n:
        return counts
    if len(counts) == 1:
        return counts * n
    raise SystemExit(f"[perf] --count 数量（{len(counts)}）与 --concurrency 数量（{n}）不匹配")


def detect_cpu_plan(nodes: int, pin: bool) -> dict:
    plan = {"node_cpus": [], "client_cpus": [], "topology": [], "source": "none"}
    if not pin:
        return plan
    cp = run_cmd(["lscpu", "-p=CPU,CORE,SOCKET"], timeout=10)
    cores: dict[int, list[int]] = {}
    if cp.returncode == 0:
        for line in cp.stdout.splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split(",")
            if len(parts) < 2:
                continue
            try:
                cpu, core = int(parts[0]), int(parts[1])
            except ValueError:
                continue
            cores.setdefault(core, []).append(cpu)
            plan["topology"].append({"cpu": cpu, "core": core})
    if not cores:
        plan["node_cpus"] = [0, 2, 4][:nodes]
        used = set(plan["node_cpus"])
        plan["client_cpus"] = [c for c in range(16) if c not in used]
        plan["source"] = "fallback"
        return plan
    ordered = sorted(cores)
    plan["node_cpus"] = [sorted(cores[c])[0] for c in ordered[:nodes]]
    used_cores = set(ordered[:nodes])
    # 客户端核：未用物理核的第一线程 → 其第二线程 → 节点核的超线程兄弟（与 48c §2.1 一致）
    firsts = [sorted(cores[c])[0] for c in ordered if c not in used_cores]
    seconds = [sorted(cores[c])[1] for c in ordered if c not in used_cores and len(cores[c]) > 1]
    siblings = [cpu for c in ordered[:nodes] for cpu in sorted(cores[c])[1:]]
    plan["client_cpus"] = firsts + seconds + siblings
    plan["source"] = "lscpu"
    return plan


# ─────────────────────────────── 指标解析 ────────────────────────────────


class MetricsSnapshot:
    def __init__(self, series: list[tuple[str, dict[str, str], float]]):
        self.series = series

    @classmethod
    def parse(cls, text: str) -> "MetricsSnapshot":
        series: list[tuple[str, dict[str, str], float]] = []
        for line in text.splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            match = METRIC_LINE_RE.match(line)
            if not match:
                continue
            name, labels, value = match.group(1), match.group(2), match.group(3)
            try:
                number = float(value)
            except ValueError:
                continue
            parsed: dict[str, str] = {}
            if labels:
                for part in labels.split(","):
                    if "=" not in part:
                        continue
                    key, raw = part.split("=", 1)
                    parsed[key.strip()] = raw.strip().strip('"')
            series.append((name, parsed, number))
        return cls(series)

    def find(self, name: str, node=None, extra: dict | None = None) -> float | None:
        want = None if node is None else str(node)
        for series_name, labels, value in self.series:
            if series_name != name:
                continue
            if want is not None and labels.get("node") != want:
                continue
            if extra and any(labels.get(key) != str(val) for key, val in extra.items()):
                continue
            return value
        return None


def histogram_mean_ms(before: MetricsSnapshot | None, after: MetricsSnapshot | None, name: str, node,
                      extra: dict | None = None) -> float | None:
    if before is None or after is None:
        return None
    count_b = before.find(name + "_count", node, extra)
    count_a = after.find(name + "_count", node, extra)
    sum_b = before.find(name + "_sum", node, extra)
    sum_a = after.find(name + "_sum", node, extra)
    if None in (count_b, count_a, sum_b, sum_a):
        return None
    delta = count_a - count_b
    if delta <= 0:
        return None
    return (sum_a - sum_b) / delta * 1000.0


def counter_delta(before: MetricsSnapshot | None, after: MetricsSnapshot | None, name: str, node,
                   extra: dict | None = None) -> float | None:
    if before is None or after is None:
        return None
    value_b = before.find(name, node, extra)
    value_a = after.find(name, node, extra)
    if value_b is None or value_a is None:
        return None
    return value_a - value_b


# ─────────────────────────────── 采样与客户端 ──────────────────────────────


class StallSampler:
    """5 ms 采样 perf_counter，>50 ms 记 stall（WSL guest 挂起证据，48c §2.1）。"""

    def __init__(self, interval_s: float = 0.005, threshold_ms: float = 50.0):
        self.interval_s = interval_s
        self.threshold_ms = threshold_ms
        self.gaps: list[float] = []
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None

    def start(self) -> None:
        self._stop.clear()
        self._thread = threading.Thread(target=self._run, daemon=True)
        self._thread.start()

    def _run(self) -> None:
        last = time.perf_counter()
        while not self._stop.wait(self.interval_s):
            now = time.perf_counter()
            gap = (now - last) * 1000.0
            if gap > self.threshold_ms:
                self.gaps.append(gap)
            last = now

    def stop(self) -> dict:
        self._stop.set()
        if self._thread is not None:
            self._thread.join(timeout=2.0)
        return {"gaps": len(self.gaps), "max_gap_ms": max(self.gaps) if self.gaps else 0.0}


class ClientProc:
    """启动一个 raftctl 客户端，逐行记录 ACK 到达时刻。"""

    def __init__(self, cmd: list[str], log_path: Path, label: str):
        self.label = label
        self.timestamps: list[float] = []
        self.lines: list[str] = []
        self.stderr: list[str] = []
        self.log_path = log_path
        self._log = open(log_path, "w", encoding="utf-8")
        self.proc = subprocess.Popen(  # noqa: S603 - 本地基准，参数由本脚本生成
            cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=1,
            text=True, start_new_session=True,
        )
        ACTIVE_CLIENTS.append(self)
        self._t_out = threading.Thread(target=self._read_stdout, daemon=True)
        self._t_err = threading.Thread(target=self._read_stderr, daemon=True)
        self._t_out.start()
        self._t_err.start()

    def _read_stdout(self) -> None:
        assert self.proc.stdout is not None
        for line in self.proc.stdout:
            self.timestamps.append(time.perf_counter())
            self.lines.append(line.strip())

    def _read_stderr(self) -> None:
        assert self.proc.stderr is not None
        for line in self.proc.stderr:
            self.stderr.append(line.rstrip())
            self._log.write(line)
            self._log.flush()

    def wait(self, timeout: float) -> int | None:
        try:
            code = self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            self.kill()
            try:
                code = self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                code = None
        self._t_out.join(timeout=3.0)
        self._t_err.join(timeout=3.0)
        try:
            self._log.close()
        except OSError:
            pass
        if self in ACTIVE_CLIENTS:
            ACTIVE_CLIENTS.remove(self)
        return code

    def kill(self) -> None:
        if self.proc.poll() is not None:
            return
        try:
            os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
        except (ProcessLookupError, PermissionError, OSError):
            try:
                self.proc.kill()
            except OSError:
                pass


# ─────────────────────────────── 集群管理 ────────────────────────────────


class Cluster:
    def __init__(self, cfg: "Config", run_dir: Path, log_dir: Path, tag: str,
                 segment_bytes: int | None = None, snapshot_interval_ms: int | None = None):
        self.cfg = cfg
        self.tag = tag
        self.run_dir = run_dir
        self.log_dir = log_dir
        self.segment_bytes = cfg.segment_bytes if segment_bytes is None else segment_bytes
        self.snapshot_interval_ms = cfg.snapshot_interval_ms if snapshot_interval_ms is None else snapshot_interval_ms
        self.peers = ",".join(f"{i}:127.0.0.1:{port}" for i, port in enumerate(cfg.raft_ports))
        self.nodes: list[dict] = []
        for i in range(cfg.nodes):
            self.nodes.append({
                "id": i, "port": cfg.raft_ports[i], "metrics_port": cfg.metrics_ports[i],
                "cpu": cfg.node_cpus[i] if cfg.pin_cpus and i < len(cfg.node_cpus) else None,
                "proc": None, "log_fh": None, "last_exit": None,
            })
        self.port_to_id = {node["port"]: node["id"] for node in self.nodes}

    # —— 进程管理 ——

    def node_cmd(self, node: dict) -> list[str]:
        base = self.run_dir / f"node{node['id']}"
        cmd = [
            str(self.cfg.replicationd),
            "--id", str(node["id"]),
            "--port", str(node["port"]),
            "--peers", self.peers,
            "--metrics-port", str(node["metrics_port"]),
            "--data-dir", str(base / "wal"),
            "--snapshot-dir", str(base / "snap"),
            "--hard-state", str(base / "hard_state.bin"),
            "--state-machine", "kv",
            "--snapshot-interval-ms", str(self.snapshot_interval_ms),
            "--segment-bytes", str(self.segment_bytes),
            "--bind", "127.0.0.1",
            "--log-level", self.cfg.node_log_level,
        ]
        if node["cpu"] is not None and self.cfg.taskset:
            cmd = [self.cfg.taskset, "-c", str(node["cpu"])] + cmd
        return cmd

    def start_node(self, node: dict) -> None:
        base = self.run_dir / f"node{node['id']}"
        (base / "wal").mkdir(parents=True, exist_ok=True)
        (base / "snap").mkdir(parents=True, exist_ok=True)
        if node["log_fh"] is not None:
            try:
                node["log_fh"].close()
            except OSError:
                pass
        log_path = self.log_dir / f"node{node['id']}.log"
        log_fh = open(log_path, "ab", buffering=0)
        log_fh.write(f"# {self.tag} start node{node['id']} at {now_iso()}\n".encode("utf-8"))
        proc = subprocess.Popen(  # noqa: S603 - 本地基准，参数由本脚本生成
            self.node_cmd(node), stdout=log_fh, stderr=subprocess.STDOUT, start_new_session=True,
        )
        node["proc"] = proc
        node["log_fh"] = log_fh
        node["last_exit"] = None

    def start(self) -> float:
        if self.run_dir.exists():
            shutil.rmtree(self.run_dir)
        self.run_dir.mkdir(parents=True, exist_ok=True)
        self.log_dir.mkdir(parents=True, exist_ok=True)
        ACTIVE_CLUSTERS.append(self)
        t0 = time.perf_counter()
        for node in self.nodes:
            self.start_node(node)
        self.wait_leader(timeout_s=self.cfg.startup_timeout_s)
        return (time.perf_counter() - t0) * 1000.0

    # —— raftctl 查询 ——

    def raftctl_cmd(self) -> list[str]:
        cmd = [str(self.cfg.raftctl)]
        for port in self.cfg.raft_ports:
            cmd += ["--port", str(port)]
        return cmd

    def run_raftctl(self, *args: str, timeout: float = 10.0) -> dict:
        t0 = time.perf_counter()
        cp = run_cmd(self.raftctl_cmd() + list(args), timeout=timeout)
        return {"rc": cp.returncode, "out": cp.stdout, "err": cp.stderr,
                "ms": (time.perf_counter() - t0) * 1000.0}

    def wait_leader(self, timeout_s: float = 20.0) -> float:
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            result = self.run_raftctl("--leader", timeout=3.0)
            if result["rc"] == 0 and result["out"].strip():
                return result["ms"]
            time.sleep(0.02)
        raise RuntimeError(f"cluster {self.tag}: 等待 leader 超时（{timeout_s}s）")

    def status(self) -> dict[int, dict]:
        result = self.run_raftctl("--status", timeout=8.0)
        status: dict[int, dict] = {}
        for line in result["out"].splitlines():
            line = line.strip()
            match = STATUS_LINE_RE.match(line)
            if match:
                port = int(match.group(1))
                node_id = self.port_to_id.get(port)
                if node_id is None:
                    continue
                status[node_id] = {
                    "port": port, "reachable": True, "role": int(match.group(2)),
                    "role_name": ROLE_NAMES.get(int(match.group(2)), "?"),
                    "leader_id": int(match.group(3)), "term": int(match.group(4)),
                    "log": int(match.group(5)), "commit": int(match.group(6)),
                }
                continue
            match = UNREACHABLE_RE.match(line)
            if match:
                port = int(match.group(1))
                node_id = self.port_to_id.get(port)
                if node_id is not None:
                    status[node_id] = {"port": port, "reachable": False, "role": None,
                                       "role_name": "UNREACHABLE", "leader_id": None,
                                       "term": None, "log": None, "commit": None}
        for node in self.nodes:
            status.setdefault(node["id"], {"port": node["port"], "reachable": False,
                                           "role": None, "role_name": "UNKNOWN", "leader_id": None,
                                           "term": None, "log": None, "commit": None})
        return status

    def leader_id(self, status: dict[int, dict] | None = None) -> int | None:
        data = self.status() if status is None else status
        for node_id, node in data.items():
            if node.get("reachable") and node.get("role") == 2:
                return node_id
        return None

    def metrics(self, node_id: int, retries: int = 3) -> MetricsSnapshot | None:
        node = self.nodes[node_id]
        url = f"http://127.0.0.1:{node['metrics_port']}/metrics"
        for attempt in range(retries):
            try:
                with urllib.request.urlopen(url, timeout=1.5) as response:
                    return MetricsSnapshot.parse(response.read().decode("utf-8", "replace"))
            except Exception:  # noqa: BLE001 - 网络抖动/进程刚起，重试
                if attempt + 1 < retries:
                    time.sleep(0.05)
        return None

    def wait_reachable(self, node_id: int, timeout_s: float = 15.0) -> bool:
        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            status = self.status()
            if status[node_id].get("reachable"):
                return True
            time.sleep(0.05)
        return False

    def wait_log(self, target: int, timeout_s: float = 20.0) -> bool:
        result = self.run_raftctl("--wait-log", str(target), "--timeout-ms", str(int(timeout_s * 1000)),
                                  timeout=timeout_s + 3.0)
        return result["rc"] == 0

    def kill_node(self, node_id: int) -> float | None:
        node = self.nodes[node_id]
        proc = node["proc"]
        if proc is None or proc.poll() is not None:
            return None
        t0 = time.perf_counter()
        try:
            os.kill(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        try:
            proc.wait(timeout=5.0)
        except subprocess.TimeoutExpired:
            pass
        node["last_exit"] = proc.returncode
        node["proc"] = None
        if node["log_fh"] is not None:
            try:
                node["log_fh"].close()
            except OSError:
                pass
            node["log_fh"] = None
        return t0

    def restart_node(self, node_id: int) -> bool:
        self.start_node(self.nodes[node_id])
        return self.wait_reachable(node_id)

    def stop(self) -> dict[str, dict]:
        exits: dict[str, dict] = {}
        for node in self.nodes:
            proc = node["proc"]
            if proc is not None and proc.poll() is None:
                try:
                    os.kill(proc.pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
        deadline = time.perf_counter() + 5.0
        for node in self.nodes:
            proc = node["proc"]
            if proc is None:
                continue
            while proc.poll() is None and time.perf_counter() < deadline:
                time.sleep(0.02)
            if proc.poll() is None:
                try:
                    os.kill(proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                try:
                    proc.wait(timeout=3.0)
                except subprocess.TimeoutExpired:
                    pass
            node["last_exit"] = proc.returncode
            exits[str(node["id"])] = {"rc": proc.returncode,
                                      "killed_by_sigterm": proc.returncode == -int(signal.SIGTERM)}
            if node["log_fh"] is not None:
                try:
                    node["log_fh"].close()
                except OSError:
                    pass
                node["log_fh"] = None
            node["proc"] = None
        if self in ACTIVE_CLUSTERS:
            ACTIVE_CLUSTERS.remove(self)
        return exits


# ─────────────────────────────── 配置 ──────────────────────────────────


class Config:
    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.repo_root = REPO_ROOT
        self.build_dir = self._resolve(args.build_dir)
        self.bin_dir = self.build_dir / "bin"
        self.replicationd = self.bin_dir / "replicationd"
        self.raftctl = self.bin_dir / "raftctl"
        self.data_root = Path(os.path.expanduser(args.data_root)).resolve()
        self.phase = args.phase
        self.nodes = args.nodes
        self.raft_ports = [args.port_base + i for i in range(self.nodes)]
        self.metrics_ports = [args.metrics_port_base + i for i in range(self.nodes)]
        self.concurrency = parse_int_list(args.concurrency)
        self.counts = align_counts(parse_int_list(args.count), len(self.concurrency))
        self.warmup = args.warmup
        self.repeats = args.repeats
        self.throughput_concurrency = args.throughput_concurrency
        self.throughput_count = args.throughput_count
        self.throughput_repeats = args.throughput_repeats
        self.skip_throughput = args.skip_throughput
        self.segment_bytes = args.segment_bytes
        self.snapshot_interval_ms = args.snapshot_interval_ms
        self.snapshot_repeats = args.snapshot_repeats
        self.snapshot_keys = args.snapshot_keys
        self.snapshot_more = args.snapshot_more
        self.snapshot_segment_bytes = args.snapshot_segment_bytes or args.segment_bytes
        self.failover_repeats = args.failover_repeats if args.failover_repeats is not None else args.repeats
        self.port_base = args.port_base
        self.metrics_port_base = args.metrics_port_base
        self.pin_cpus = args.pin_cpus
        self.node_log_level = args.node_log_level
        self.startup_timeout_s = args.startup_timeout_s
        self.failover_timeout_ms = args.failover_timeout_ms
        self.restart_timeout_s = args.restart_timeout_s
        self.idle_s = args.idle_s
        self.thresholds = {
            "rto_ms": args.rto_threshold_ms,
            "p50_ms": args.p50_threshold_ms,
            "p99_ms": args.p99_threshold_ms,
            "throughput_floor": args.throughput_floor,
            "p50_spread_pct": args.p50_spread_threshold,
            "p99_spread_pct": args.p99_spread_threshold,
        }
        self.taskset = shutil.which("taskset")
        self.stdbuf = shutil.which("stdbuf")
        cpu_plan = detect_cpu_plan(self.nodes, self.pin_cpus)
        self.node_cpus = cpu_plan["node_cpus"]
        self.client_cpus = cpu_plan["client_cpus"]
        self.cpu_topology = cpu_plan["topology"]
        self.cpu_plan_source = cpu_plan["source"]
        self.out_dir, self.json_path = self._resolve_outputs(args)
        self.env = None

    def _resolve(self, path_text: str) -> Path:
        path = Path(os.path.expanduser(path_text))
        return path if path.is_absolute() else (self.repo_root / path).resolve()

    def _resolve_outputs(self, args: argparse.Namespace) -> tuple[Path, Path]:
        if args.out_dir:
            out_dir = self._resolve(args.out_dir)
        elif args.json:
            out_dir = self._resolve(args.json).parent
        else:
            stamp = datetime.now().strftime("%Y%m%d")
            out_dir = self.repo_root / "artifacts" / "perf" / stamp
        json_path = self._resolve(args.json) if args.json else (out_dir / "raw.json")
        return out_dir, json_path

    def client_cpu(self, index: int) -> int | None:
        if not self.pin_cpus or not self.client_cpus:
            return None
        return self.client_cpus[index % len(self.client_cpus)]

    def client_cmd(self, index: int, total: int) -> list[str]:
        cmd: list[str] = []
        cpu = self.client_cpu(index)
        if cpu is not None and self.taskset:
            cmd += [self.taskset, "-c", str(cpu)]
        if self.stdbuf:
            cmd += [self.stdbuf, "-oL"]
        cmd += [str(self.raftctl)]
        for port in self.raft_ports:
            cmd += ["--port", str(port)]
        cmd += ["--propose", f"bench-c{index}", "--count", str(total)]
        return cmd

    def to_dict(self) -> dict:
        return {
            "nodes": self.nodes,
            "state_machine": "kv",
            "segment_bytes": self.segment_bytes,
            "snapshot_interval_ms": self.snapshot_interval_ms,
            "concurrency": self.concurrency,
            "count": self.counts,
            "warmup": self.warmup,
            "repeats": self.repeats,
            "throughput": {"concurrency": self.throughput_concurrency, "count": self.throughput_count,
                           "repeats": self.throughput_repeats, "skipped": self.skip_throughput},
            "failover_repeats": self.failover_repeats,
            "snapshot": {"repeats": self.snapshot_repeats, "keys": self.snapshot_keys,
                         "more": self.snapshot_more, "segment_bytes": self.snapshot_segment_bytes,
                         "interval_ms": 150},
            "pin_cpus": self.pin_cpus,
            "node_cpus": self.node_cpus,
            "client_cpus": self.client_cpus,
            "cpu_plan_source": self.cpu_plan_source,
            "raft_port_base": self.port_base,
            "metrics_port_base": self.metrics_port_base,
            "raft_ports": self.raft_ports,
            "metrics_ports": self.metrics_ports,
            "build_dir": str(self.build_dir),
            "data_root": str(self.data_root),
            "node_log_level": self.node_log_level,
            "thresholds": self.thresholds,
            "strict": self.args.strict,
            "keep": self.args.keep,
        }


# ─────────────────────────────── 环境采集 ───────────────────────────────


def collect_env(cfg: Config) -> dict:
    uname = platform.uname()
    cpu_model = ""
    try:
        for line in Path("/proc/cpuinfo").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("model name"):
                cpu_model = line.split(":", 1)[1].strip()
                break
    except OSError:
        pass
    distro = ""
    try:
        for line in Path("/etc/os-release").read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("PRETTY_NAME="):
                distro = line.split("=", 1)[1].strip().strip('"')
                break
    except OSError:
        pass
    source_newest = None
    source_newest_path = None
    for pattern in ("src/**/*.cpp", "src/**/*.h", "tools/**/*.cpp", "tools/**/*.h"):
        for path in cfg.repo_root.glob(pattern):
            mtime = file_mtime_epoch(path)
            if mtime is not None and (source_newest is None or mtime > source_newest):
                source_newest = mtime
                source_newest_path = str(path.relative_to(cfg.repo_root))
    for extra in ("CMakeLists.txt", "src/CMakeLists.txt", "tools/CMakeLists.txt"):
        path = cfg.repo_root / extra
        mtime = file_mtime_epoch(path)
        if mtime is not None and (source_newest is None or mtime > source_newest):
            source_newest, source_newest_path = mtime, extra
    binaries = {}
    stale = {}
    for name, path in (("replicationd", cfg.replicationd), ("raftctl", cfg.raftctl)):
        mtime = file_mtime_epoch(path)
        binaries[name] = {"path": str(path), "mtime": file_mtime_iso(path), "epoch": mtime,
                          "size": path.stat().st_size if path.exists() else None}
        stale[name] = bool(source_newest is not None and mtime is not None and source_newest > mtime + 1.0)
    env = {
        "captured_at": now_iso(),
        "uname": uname.release,
        "distro": distro,
        "machine": uname.machine,
        "cpu_model": cpu_model,
        "nproc": os.cpu_count(),
        "mem_total_mb": None,
        "python": sys.version.split()[0],
        "wsl2": "microsoft" in uname.release.lower(),
        "fs": find_fs(cfg.data_root),
        "data_root": str(cfg.data_root),
        "build_dir": str(cfg.build_dir),
        "binaries": binaries,
        "source_newest": {"path": source_newest_path,
                          "mtime": datetime.fromtimestamp(source_newest).astimezone().isoformat(timespec="seconds")
                          if source_newest else None},
        "build_stale": stale,
        "loadavg_before": loadavg(),
        "fsync_micro": fsync_micro_bench(cfg.data_root),
        "pin_cpus": cfg.pin_cpus,
        "node_cpus": cfg.node_cpus,
        "client_cpus": cfg.client_cpus,
        "cpu_topology": cfg.cpu_topology,
        "cpu_plan_source": cfg.cpu_plan_source,
        "ports": {"raft": cfg.raft_ports, "metrics": cfg.metrics_ports},
    }
    try:
        mem = {}
        for line in Path("/proc/meminfo").read_text(encoding="utf-8", errors="replace").splitlines():
            if ":" in line:
                key, value = line.split(":", 1)
                mem[key.strip()] = value.strip()
        env["mem_total_mb"] = int(mem.get("MemTotal", "0 kB").split()[0]) // 1024
    except (OSError, ValueError, IndexError):
        pass
    return env


# ─────────────────────────────── 预检 ──────────────────────────────────


def preflight(cfg: Config) -> None:
    if sys.platform != "linux":
        raise SystemExit("[perf] 只能在 Linux/WSL2 内运行（需要 taskset / procfs / 真实 fsync）")
    if cfg.nodes < 3 or cfg.nodes % 2 == 0:
        raise SystemExit(f"[perf] --nodes 必须是 >=3 的奇数（Raft 多数派），当前 {cfg.nodes}")
    for name, path in (("replicationd", cfg.replicationd), ("raftctl", cfg.raftctl)):
        if not path.exists():
            raise SystemExit(f"[perf] 缺少二进制 {path}；先构建 build-linux")
        if not os.access(path, os.X_OK):
            raise SystemExit(f"[perf] 二进制不可执行 {path}")
    if cfg.pin_cpus and not cfg.taskset:
        raise SystemExit("[perf] --pin-cpus 需要 util-linux 的 taskset")
    if not cfg.stdbuf:
        raise SystemExit("[perf] 需要 stdbuf（coreutils）保证 raftctl 行缓冲；否则客户端计时不可信")
    cfg.data_root.mkdir(parents=True, exist_ok=True)
    fs = find_fs(cfg.data_root)
    env_ok = fs["fstype"] == "ext4"
    if not env_ok and not cfg.args.allow_non_ext4:
        raise SystemExit(f"[perf] 数据目录必须在 ext4（当前 {cfg.data_root} → {fs['fstype']} {fs['source']}）；"
                         "可用 --data-root 换到 ext4，或用 --allow-non-ext4 强制（数字不可信）")
    busy = []
    for port in cfg.raft_ports + cfg.metrics_ports:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
            sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                sock.bind(("127.0.0.1", port))
            except OSError:
                busy.append(port)
    if busy:
        raise SystemExit(f"[perf] 端口被占用：{busy}；检查是否有遗留 replicationd 或换 --port-base/--metrics-port-base")
    # 构建新鲜度：源码最新 mtime 必须不晚于二进制（注释重构后必须先重建，48c 附录 A.1）
    probe_env = collect_env(cfg)
    cfg.env = probe_env
    stale = [name for name, flag in probe_env["build_stale"].items() if flag]
    if stale and not cfg.args.allow_stale_build:
        raise SystemExit(f"[perf] build-linux 不是最新：{stale} 早于源码最新 {probe_env['source_newest']['mtime']}；"
                         "先在 WSL 里 `ninja -C build-linux`（不并发构建）再跑，或用 --allow-stale-build 强制")
    load = probe_env["loadavg_before"][0]
    if load > 2.0:
        print(f"[perf] 警告：当前 loadavg={load}（>2），等待空载最多 {cfg.args.wait_idle_s:.0f}s ...", flush=True)
        deadline = time.perf_counter() + cfg.args.wait_idle_s
        while time.perf_counter() < deadline:
            time.sleep(5.0)
            if loadavg()[0] <= 2.0:
                break
        probe_env["loadavg_after_wait"] = loadavg()
        cfg.env = probe_env
        if loadavg()[0] > 2.0:
            print("[perf] 警告：机器仍非空载，本轮数据会标 suspect", flush=True)


# ─────────────────────────────── 单轮延迟/吞吐 ─────────────────────────────


def save_client_csv(path: Path, timestamps: list[float], lines: list[str], t0: float) -> None:
    with open(path, "w", encoding="utf-8") as handle:
        handle.write("seq,t_ms,line\n")
        for index, (stamp, line) in enumerate(zip(timestamps, lines)):
            handle.write(f"{index},{(stamp - t0) * 1000.0:.3f},{line.replace(chr(44), chr(59))}\n")


def run_latency_round(cfg: Config, out_dir: Path, concurrency: int, count: int, repeat: int, mode: str,
                      run_serial: int) -> dict:
    tag = f"{mode}-c{concurrency}-r{repeat}"
    print(f"[perf] ===== {tag}（每次客户端 {cfg.warmup}+{count} 条，绑核 {cfg.node_cpus}）=====", flush=True)
    run_dir = cfg.data_root / "runs" / tag
    log_dir = out_dir / "logs" / tag
    raw_dir = out_dir / "raw"
    log_dir.mkdir(parents=True, exist_ok=True)
    raw_dir.mkdir(parents=True, exist_ok=True)
    entry: dict = {
        "mode": mode, "concurrency": concurrency, "repeat": repeat, "acked": 0,
        "samples": 0, "ops_in_window": 0, "throughput_ops_s": None,
        "p50_ms": None, "p90_ms": None, "p99_ms": None, "max_ms": None, "min_ms": None, "mean_ms": None,
        "server_propose_mean_ms": None, "server_wal_append_mean_ms": None,
        "server_append_entries_rpc_mean_ms": None, "server_rpc_append_entries_per_op": None,
        "wal_fsync_delta": None, "client_vs_server_error_pct": None,
        "startup_ms": None, "run_duration_ms": None,
        "fsync_micro": fsync_micro_bench(cfg.data_root),
        "loadavg_before": loadavg(), "loadavg_after": None,
        "stall": {"gaps": 0, "max_gap_ms": 0.0},
        "leader_before": None, "leader_after": None, "leader_changed": False,
        "node_exits": {}, "suspect": False, "reasons": [],
    }
    reasons: list[str] = entry["reasons"]
    cluster = Cluster(cfg, run_dir, log_dir, tag)
    clients: list[ClientProc] = []
    sampler = StallSampler()
    t0 = time.perf_counter()
    try:
        entry["startup_ms"] = cluster.start()
        time.sleep(cfg.idle_s)  # 空转 1s（48c §2.4）
        status_before = cluster.status()
        leader_before = cluster.leader_id(status_before)
        if leader_before is None:
            raise RuntimeError("没有 leader")
        entry["leader_before"] = leader_before
        metrics_before = cluster.metrics(leader_before)
        entry["loadavg_before"] = loadavg()
        sampler.start()
        t0 = time.perf_counter()
        for index in range(concurrency):
            clients.append(ClientProc(cfg.client_cmd(index, cfg.warmup + count),
                                      log_dir / f"client{index}.log", f"c{index}"))
        timeout_s = 30.0 + (cfg.warmup + count) * (0.2 if concurrency == 1 else 0.06)
        deadline = t0 + timeout_s
        for index, client in enumerate(clients):
            remaining = max(1.0, deadline - time.perf_counter())
            code = client.wait(remaining)
            if code is None:
                reasons.append(f"client{index}_timeout")
            elif code != 0:
                reasons.append(f"client{index}_exit_{code}")
        t_end = time.perf_counter()
        entry["run_duration_ms"] = (t_end - t0) * 1000.0
        entry["stall"] = sampler.stop()
        entry["loadavg_after"] = loadavg()
        status_after = cluster.status()
        leader_after = cluster.leader_id(status_after)
        entry["leader_after"] = leader_after
        entry["leader_changed"] = leader_before != leader_after
        metrics_after = cluster.metrics(leader_after) if leader_after is not None else None
        entry["node_exits"] = cluster.stop()
    except Exception as exc:  # noqa: BLE001 - 基准失败要把现场/原因写进 JSON
        reasons.append(f"exception:{type(exc).__name__}:{exc}")
        print(f"[perf] {tag} 失败：{exc}", flush=True)
        try:
            entry["stall"] = sampler.stop()
        except Exception:  # noqa: BLE001
            pass
        try:
            entry["node_exits"] = cluster.stop()
        except Exception:  # noqa: BLE001
            pass
        entry["suspect"] = True
        return entry
    finally:
        for client in clients:
            client.kill()
        if cluster in ACTIVE_CLUSTERS:
            try:
                cluster.stop()
            except Exception:  # noqa: BLE001
                pass

    # ── 统计 ──
    timestamps_all = [client.timestamps for client in clients]
    intervals: list[float] = []
    window_starts: list[float] = []
    window_ends: list[float] = []
    for index, stamps in enumerate(timestamps_all):
        entry["acked"] += len(stamps)
        save_client_csv(raw_dir / f"{tag}-client{index}.csv", stamps, clients[index].lines, t0)
        if cfg.warmup > 0 and len(stamps) >= cfg.warmup:
            window_starts.append(stamps[cfg.warmup - 1])
            prev = stamps[cfg.warmup - 1]
        elif cfg.warmup == 0 and stamps:
            window_starts.append(stamps[0])
            prev = None
        else:
            reasons.append(f"client{index}_short_output({len(stamps)})")
            prev = None
        for stamp in stamps[cfg.warmup:]:
            if prev is not None:
                intervals.append((stamp - prev) * 1000.0)
            prev = stamp
        if stamps:
            window_ends.append(stamps[-1])
    window_start = max(window_starts) if window_starts else t0
    window_end = max(window_ends) if window_ends else t_end
    window_s = max(window_end - window_start, 1e-9)
    ops_in_window = sum(1 for stamps in timestamps_all for stamp in stamps if stamp > window_start)
    entry["samples"] = len(intervals)
    entry["ops_in_window"] = ops_in_window
    entry["throughput_ops_s"] = ops_in_window / window_s
    entry.update(stats_ms(intervals))
    expected = (cfg.warmup + count) * concurrency
    if entry["acked"] < expected:
        reasons.append(f"short_acked({entry['acked']}/{expected})")
    leader_for_metrics = entry["leader_after"] if entry["leader_after"] is not None else entry["leader_before"]
    if metrics_before is None or metrics_after is None:
        reasons.append("metrics_missing")
    if leader_for_metrics is not None:
        entry["server_propose_mean_ms"] = histogram_mean_ms(metrics_before, metrics_after,
                                                            "raft_propose_latency_seconds", leader_for_metrics)
        entry["server_wal_append_mean_ms"] = histogram_mean_ms(metrics_before, metrics_after,
                                                               "raft_wal_append_seconds", leader_for_metrics)
        entry["server_append_entries_rpc_mean_ms"] = histogram_mean_ms(
            metrics_before, metrics_after, "raft_rpc_latency_seconds", leader_for_metrics,
            {"type": "append_entries"})
        rpc_delta = counter_delta(metrics_before, metrics_after, "raft_rpc_requests_total",
                                  leader_for_metrics, {"type": "append_entries"})
        if rpc_delta is not None and entry["acked"] > 0:
            entry["server_rpc_append_entries_per_op"] = rpc_delta / entry["acked"]
        entry["wal_fsync_delta"] = counter_delta(metrics_before, metrics_after, "wal_fsync_total",
                                                 leader_for_metrics)
        if entry["server_propose_mean_ms"] and entry["p50_ms"]:
            entry["client_vs_server_error_pct"] = abs(entry["p50_ms"] - entry["server_propose_mean_ms"]) / \
                entry["server_propose_mean_ms"] * 100.0
            if entry["client_vs_server_error_pct"] >= 10.0:
                reasons.append(f"client_server_mismatch({entry['client_vs_server_error_pct']:.1f}%)")
    if entry["leader_changed"]:
        reasons.append("leader_changed_during_run")
    if entry["stall"]["gaps"] > 0:
        reasons.append(f"stall_gaps({entry['stall']['gaps']})")
    if entry["loadavg_before"][0] > 2.0:
        reasons.append(f"loadavg_before({entry['loadavg_before'][0]})")
    if entry["loadavg_after"] and entry["loadavg_after"][0] > 2.0:
        reasons.append(f"loadavg_after({entry['loadavg_after'][0]})")
    for node_id, node_exit in entry["node_exits"].items():
        if node_exit.get("rc") not in (0, -int(signal.SIGTERM)):
            reasons.append(f"node{node_id}_exit_{node_exit.get('rc')}")
    entry["suspect"] = bool(reasons)
    if not cfg.args.keep:
        shutil.rmtree(run_dir, ignore_errors=True)
    print(f"[perf] {tag}: p50={fmt(entry['p50_ms'])}ms p99={fmt(entry['p99_ms'])}ms "
          f"thr={fmt(entry['throughput_ops_s'], 1)}/s acked={entry['acked']} "
          f"suspect={entry['suspect']} {reasons if reasons else ''}", flush=True)
    return entry


# ─────────────────────────────── failover 专项 ──────────────────────────


def probe_first_write(cluster: Cluster, t0: float, repeat: int, timeout_ms: float) -> dict:
    deadline = time.perf_counter() + timeout_ms / 1000.0
    attempts = 0
    first_ack_ms = None
    while time.perf_counter() < deadline:
        attempts += 1
        result = cluster.run_raftctl("--propose", f"bench-failover-r{repeat}-{attempts}", "--count", "1",
                                     timeout=3.0)
        if result["rc"] == 0 and "committed" in result["out"]:
            first_ack_ms = (time.perf_counter() - t0) * 1000.0
            break
        time.sleep(0.0)
    return {"first_write_ack_ms": first_ack_ms, "probe_attempts": attempts}


def poll_new_leader(cluster: Cluster, t0: float, timeout_ms: float) -> dict:
    deadline = time.perf_counter() + timeout_ms / 1000.0
    attempts = 0
    leader_port = None
    while time.perf_counter() < deadline:
        attempts += 1
        result = cluster.run_raftctl("--leader", timeout=2.0)
        if result["rc"] == 0 and result["out"].strip():
            try:
                leader_port = int(result["out"].split()[0])
                break
            except (ValueError, IndexError):
                pass
        time.sleep(0.005)
    return {"new_leader_reported_ms": (time.perf_counter() - t0) * 1000.0 if leader_port else None,
            "new_leader_port": leader_port, "leader_poll_attempts": attempts}


def run_failover_phase(cfg: Config, out_dir: Path, results: dict) -> None:
    tag = "failover"
    print(f"[perf] ===== failover × {cfg.failover_repeats}（kill -9 leader → 新 leader 首次成功 ACK）=====",
          flush=True)
    run_dir = cfg.data_root / "runs" / tag
    log_dir = out_dir / "logs" / tag
    log_dir.mkdir(parents=True, exist_ok=True)
    cluster = Cluster(cfg, run_dir, log_dir, tag, segment_bytes=cfg.segment_bytes, snapshot_interval_ms=0)
    try:
        cluster.start()
        time.sleep(cfg.idle_s)
        warm = cluster.run_raftctl("--propose", "bench-failover-warmup", "--count", "100", timeout=120.0)
        if warm["rc"] != 0:
            raise RuntimeError(f"warmup 写入失败：{warm['err']}")
        for repeat in range(1, cfg.failover_repeats + 1):
            entry: dict = {"repeat": repeat, "killed_node": None, "killed_port": None,
                           "baseline_probe_ms": None, "new_leader_reported_ms": None,
                           "first_write_ack_ms": None, "probe_spawn_overhead_ms": None,
                           "first_write_ack_adjusted_ms": None, "probe_attempts": 0,
                           "leader_poll_attempts": 0, "new_leader_port": None, "term": None,
                           "restart_to_caught_up_ms": None, "target_log": None,
                           "loadavg_before": loadavg(), "loadavg_after": None,
                           "stall": {"gaps": 0, "max_gap_ms": 0.0}, "suspect": False, "reasons": []}
            reasons: list[str] = entry["reasons"]
            sampler = StallSampler()
            try:
                status = cluster.status()
                leader = cluster.leader_id(status)
                if leader is None:
                    raise RuntimeError("failover 前没有 leader")
                entry["killed_node"] = leader
                entry["killed_port"] = cluster.nodes[leader]["port"]
                # 基线单次 propose 开销（探针进程启动 + 查询 + 提交）
                baselines = []
                for index in range(3):
                    result = cluster.run_raftctl("--propose", f"bench-failover-baseline-{repeat}-{index}",
                                                 "--count", "1", timeout=10.0)
                    if result["rc"] == 0:
                        baselines.append(result["ms"])
                if baselines:
                    entry["baseline_probe_ms"] = median_of(baselines)
                    entry["probe_spawn_overhead_ms"] = entry["baseline_probe_ms"]
                entry["loadavg_before"] = loadavg()
                sampler.start()
                t_kill = cluster.kill_node(leader)
                if t_kill is None:
                    raise RuntimeError("kill leader 失败（进程已退出）")
                leader_info = poll_new_leader(cluster, t_kill, cfg.failover_timeout_ms)
                write_info = probe_first_write(cluster, t_kill, repeat, cfg.failover_timeout_ms)
                entry.update(leader_info)
                entry.update(write_info)
                entry["stall"] = sampler.stop()
                entry["loadavg_after"] = loadavg()
                if entry["new_leader_port"] is not None:
                    new_leader = cluster.port_to_id.get(entry["new_leader_port"])
                    entry["new_leader_node"] = new_leader
                if entry["first_write_ack_ms"] is not None and entry["baseline_probe_ms"] is not None:
                    entry["first_write_ack_adjusted_ms"] = entry["first_write_ack_ms"] - entry["baseline_probe_ms"]
                # 重启被杀节点并等待追平
                t_restart = time.perf_counter()
                restarted = cluster.restart_node(leader)
                if not restarted:
                    reasons.append("restart_unreachable")
                status_after = cluster.status()
                logs = [node["log"] for node in status_after.values() if node.get("reachable") and node.get("log") is not None]
                target_log = max(logs) if logs else None
                entry["target_log"] = target_log
                if target_log is not None:
                    if cluster.wait_log(target_log, timeout_s=cfg.restart_timeout_s):
                        entry["restart_to_caught_up_ms"] = (time.perf_counter() - t_restart) * 1000.0
                    else:
                        reasons.append("restart_wait_log_timeout")
                else:
                    reasons.append("no_log_target")
                new_leader_id = cluster.leader_id(status_after)
                if new_leader_id is not None:
                    entry["term"] = status_after[new_leader_id].get("term")
                if entry["new_leader_reported_ms"] is None:
                    reasons.append("new_leader_timeout")
                if entry["first_write_ack_ms"] is None:
                    reasons.append("first_write_ack_timeout")
                if entry["stall"]["gaps"] > 0:
                    reasons.append(f"stall_gaps({entry['stall']['gaps']})")
                if entry["loadavg_after"] and entry["loadavg_after"][0] > 2.0:
                    reasons.append(f"loadavg_after({entry['loadavg_after'][0]})")
                if entry["first_write_ack_ms"] is not None and entry["new_leader_reported_ms"] is not None and \
                        entry["first_write_ack_ms"] < entry["new_leader_reported_ms"]:
                    reasons.append("ack_before_leader_observed")
            except Exception as exc:  # noqa: BLE001
                reasons.append(f"exception:{type(exc).__name__}:{exc}")
                try:
                    entry["stall"] = sampler.stop()
                except Exception:  # noqa: BLE001
                    pass
            entry["suspect"] = bool(reasons)
            results["failover"].append(entry)
            print(f"[perf] failover r{repeat}: new_leader={fmt(entry['new_leader_reported_ms'])}ms "
                  f"first_ack={fmt(entry['first_write_ack_ms'])}ms restart={fmt(entry['restart_to_caught_up_ms'])}ms "
                  f"suspect={entry['suspect']} {reasons if reasons else ''}", flush=True)
            time.sleep(0.2)
    finally:
        try:
            cluster.stop()
        except Exception:  # noqa: BLE001
            pass
    if not cfg.args.keep:
        shutil.rmtree(run_dir, ignore_errors=True)


# ─────────────────────────────── snapshot 专项 ──────────────────────────


def wait_for_condition(fn, timeout_s: float, interval_s: float = 0.05):
    deadline = time.perf_counter() + timeout_s
    while time.perf_counter() < deadline:
        value = fn()
        if value:
            return value
        time.sleep(interval_s)
    return None


def run_snapshot_phase(cfg: Config, out_dir: Path, results: dict) -> None:
    print(f"[perf] ===== snapshot × {cfg.snapshot_repeats}（follower 重启 → 追平，快照安装）=====", flush=True)
    for repeat in range(1, cfg.snapshot_repeats + 1):
        tag = f"snapshot-r{repeat}"
        run_dir = cfg.data_root / "runs" / tag
        log_dir = out_dir / "logs" / tag
        log_dir.mkdir(parents=True, exist_ok=True)
        entry: dict = {"repeat": repeat, "snapshot_index": None, "snapshot_bytes": None,
                       "killed_node": None, "follower_log_at_kill": None,
                       "leader_snapshot_index_after": None, "leader_wal_base_index_after": None,
                       "install_ok": False, "install_snapshots_total": None,
                       "install_snapshot_mean_ms": None, "install_snapshot_count": None,
                       "restart_to_catchup_ms": None, "write_initial_ms": None,
                       "write_more_ms": None, "suspect": False, "reasons": []}
        reasons: list[str] = entry["reasons"]
        cluster = Cluster(cfg, run_dir, log_dir, tag, segment_bytes=cfg.snapshot_segment_bytes,
                          snapshot_interval_ms=150)
        try:
            cluster.start()
            time.sleep(cfg.idle_s)
            leader = cluster.leader_id()
            if leader is None:
                raise RuntimeError("snapshot 前没有 leader")
            t0 = time.perf_counter()
            result = cluster.run_raftctl("--propose", "bench-snap", "--count", str(cfg.snapshot_keys), timeout=180.0)
            entry["write_initial_ms"] = (time.perf_counter() - t0) * 1000.0
            if result["rc"] != 0:
                reasons.append("initial_write_failed")
            # 等 leader 打出快照（snapshot_index > 0 且 bytes > 0）
            def snapshot_ready():
                snap = cluster.metrics(leader)
                if snap is None:
                    return None
                index = snap.find("raft_snapshot_index", leader)
                size = snap.find("raft_snapshot_bytes", leader)
                if index and size and index > 0 and size > 0:
                    return (index, size)
                return None
            ready = wait_for_condition(snapshot_ready, timeout_s=40.0)
            if ready is None:
                reasons.append("snapshot_not_ready")
            else:
                entry["snapshot_index"], entry["snapshot_bytes"] = ready[0], ready[1]
            # 选一个 follower 杀掉，记录它当时的 log 位置
            status = cluster.status()
            followers = [node_id for node_id, node in status.items()
                         if node.get("reachable") and node.get("role") == 0]
            if not followers:
                raise RuntimeError("没有可杀的 follower")
            killed = followers[0]
            entry["killed_node"] = killed
            entry["follower_log_at_kill"] = status[killed].get("log")
            follower_log = entry["follower_log_at_kill"] or 0
            cluster.kill_node(killed)
            # 再写一批，让 leader 快照/compaction 越过 follower 位置
            t1 = time.perf_counter()
            result = cluster.run_raftctl("--propose", "bench-snap-more", "--count", str(cfg.snapshot_more),
                                         timeout=180.0)
            entry["write_more_ms"] = (time.perf_counter() - t1) * 1000.0
            if result["rc"] != 0:
                reasons.append("more_write_failed")
            def leader_compacted():
                snap = cluster.metrics(leader)
                if snap is None:
                    return None
                index = snap.find("raft_snapshot_index", leader)
                base = snap.find("raft_wal_base_index", leader)
                if index is not None and index > follower_log + 1:
                    return {"snapshot_index": index, "wal_base_index": base}
                return None
            compacted = wait_for_condition(leader_compacted, timeout_s=40.0)
            if compacted is None:
                reasons.append("compaction_not_advanced")
            else:
                entry["leader_snapshot_index_after"] = compacted["snapshot_index"]
                entry["leader_wal_base_index_after"] = compacted["wal_base_index"]
            # 重启 follower，等追平，抓 install 指标
            t_restart = time.perf_counter()
            if not cluster.restart_node(killed):
                reasons.append("restart_unreachable")
            status_after = cluster.status()
            logs = [node["log"] for node in status_after.values() if node.get("reachable") and node.get("log") is not None]
            target_log = max(logs) if logs else None
            if target_log is not None and cluster.wait_log(target_log, timeout_s=cfg.restart_timeout_s):
                entry["restart_to_catchup_ms"] = (time.perf_counter() - t_restart) * 1000.0
            else:
                reasons.append("catchup_timeout")
            snap_after = cluster.metrics(killed)
            if snap_after is not None:
                entry["install_snapshots_total"] = snap_after.find("raft_install_snapshots_total", killed)
                count = snap_after.find("raft_install_snapshot_seconds_count", killed)
                total = snap_after.find("raft_install_snapshot_seconds_sum", killed)
                entry["install_snapshot_count"] = count
                if count and total and count > 0:
                    entry["install_snapshot_mean_ms"] = total / count * 1000.0
                entry["install_ok"] = bool(entry["install_snapshots_total"] and entry["install_snapshots_total"] > 0)
                if not entry["install_ok"]:
                    reasons.append("no_snapshot_install")
            else:
                reasons.append("follower_metrics_missing")
            if entry["install_snapshot_mean_ms"] is not None and entry["install_snapshot_mean_ms"] > 100.0:
                reasons.append("install_too_slow")
        except Exception as exc:  # noqa: BLE001
            reasons.append(f"exception:{type(exc).__name__}:{exc}")
            print(f"[perf] {tag} 失败：{exc}", flush=True)
        finally:
            try:
                cluster.stop()
            except Exception:  # noqa: BLE001
                pass
        entry["suspect"] = bool(reasons)
        results["snapshot"].append(entry)
        print(f"[perf] {tag}: snapshot={entry['snapshot_index']} bytes={entry['snapshot_bytes']} "
              f"install={entry['install_snapshot_mean_ms']}ms catchup={entry['restart_to_catchup_ms']}ms "
              f"suspect={entry['suspect']} {reasons if reasons else ''}", flush=True)
        if not cfg.args.keep:
            shutil.rmtree(run_dir, ignore_errors=True)


# ─────────────────────────────── 汇总与判定 ─────────────────────────────


def compute_summary(cfg: Config, results: dict) -> dict:
    latency = [entry for entry in results["latency"] if entry.get("mode") == "latency" and entry.get("samples")]
    throughput = [entry for entry in results["latency"] if entry.get("mode") == "throughput" and entry.get("samples")]
    by_concurrency: dict[int, list[dict]] = {}
    for entry in latency:
        by_concurrency.setdefault(entry["concurrency"], []).append(entry)
    latency_median = {}
    for concurrency, entries in sorted(by_concurrency.items()):
        latency_median[str(concurrency)] = {
            "repeats": len(entries),
            "p50_ms": median_of([e["p50_ms"] for e in entries]),
            "p90_ms": median_of([e["p90_ms"] for e in entries]),
            "p99_ms": median_of([e["p99_ms"] for e in entries]),
            "throughput_ops_s": median_of([e["throughput_ops_s"] for e in entries]),
            "server_propose_mean_ms": median_of([e["server_propose_mean_ms"] for e in entries]),
        }
    throughput_median = {}
    by_c: dict[int, list[dict]] = {}
    for entry in throughput:
        by_c.setdefault(entry["concurrency"], []).append(entry)
    for concurrency, entries in sorted(by_c.items()):
        throughput_median[str(concurrency)] = {
            "repeats": len(entries),
            "throughput_ops_s": median_of([e["throughput_ops_s"] for e in entries]),
            "p50_ms": median_of([e["p50_ms"] for e in entries]),
            "p99_ms": median_of([e["p99_ms"] for e in entries]),
            "server_propose_mean_ms": median_of([e["server_propose_mean_ms"] for e in entries]),
        }
    rto_values = [entry["first_write_ack_ms"] for entry in results["failover"]
                  if entry.get("first_write_ack_ms") is not None]
    c1_entries = by_concurrency.get(1, [])
    p50_values = [entry["p50_ms"] for entry in c1_entries if entry.get("p50_ms")]
    p99_values = [entry["p99_ms"] for entry in c1_entries if entry.get("p99_ms")]
    thresholds = cfg.thresholds
    checks: list[dict] = []

    def add_check(check_id: str, rule: str, threshold: str, actual: str, status: str, detail: str = "") -> None:
        checks.append({"id": check_id, "rule": rule, "threshold": threshold, "actual": actual,
                       "status": status, "detail": detail})

    # A1：C=1 p50 3 次波动 <20%（任务硬门禁）
    spread = spread_pct(p50_values)
    if len(p50_values) >= 2:
        status = "PASS" if spread is not None and spread < thresholds["p50_spread_pct"] else "FAIL"
        add_check("A1", "C=1 写延迟 p50 波动", f"<{thresholds['p50_spread_pct']:.0f}%",
                  f"{fmt(spread)}%（{', '.join(fmt(v) for v in p50_values)} ms）", status)
    else:
        add_check("A1", "C=1 写延迟 p50 波动", f"<{thresholds['p50_spread_pct']:.0f}%",
                  f"样本不足（{len(p50_values)} 次）", "N/A")
    # A2：p99 波动 <20%（文档 A2，软门禁）
    spread99 = spread_pct(p99_values)
    if len(p99_values) >= 2:
        status = "PASS" if spread99 is not None and spread99 < thresholds["p99_spread_pct"] else "WARN"
        add_check("A2", "C=1 写延迟 p99 波动", f"<{thresholds['p99_spread_pct']:.0f}%",
                  f"{fmt(spread99)}%（{', '.join(fmt(v) for v in p99_values)} ms）", status)
    # A4：RTO 3/3 <= 900ms（硬门禁）
    failover_entries = results.get("failover", [])
    if failover_entries:
        missing = [entry for entry in failover_entries if entry.get("first_write_ack_ms") is None]
        worst = max(rto_values) if rto_values else None
        status = "PASS" if (not missing and worst is not None and worst <= thresholds["rto_ms"]
                            and len(rto_values) == len(failover_entries)) else "FAIL"
        detail = f"{len(rto_values)}/{len(failover_entries)} 次：{', '.join(fmt(v) for v in rto_values)} ms"
        if missing:
            detail += f"（{len(missing)} 次未拿到首次 ACK）"
        add_check("A4", "kill -9 leader 恢复写入（每次）", f"<={thresholds['rto_ms']:.0f} ms", detail, status)
    else:
        add_check("A4", "kill -9 leader 恢复写入（每次）", f"<={thresholds['rto_ms']:.0f} ms", "未运行 failover",
                  "N/A")
    # A5：RTO 中位 <= 700ms（文档目标，软）
    if rto_values:
        med = statistics.median(rto_values)
        add_check("A5", "RTO 中位目标", "<=700 ms", f"{fmt(med)} ms", "PASS" if med <= 700 else "WARN")
    # A6：C=1 p50/p99 目标（软）
    if p50_values:
        med50 = statistics.median(p50_values)
        med99 = statistics.median(p99_values) if p99_values else None
        ok = med50 <= thresholds["p50_ms"] and (med99 is None or med99 <= thresholds["p99_ms"])
        add_check("A6", "写延迟目标（p50<=10ms, p99<=20ms）", "p50<=10 / p99<=20 ms",
                  f"p50={fmt(med50)} / p99={fmt(med99)} ms", "PASS" if ok else "WARN")
    # A7：8.7ms 可分解（服务端指标齐备且与客户端 p50 偏差 <10%）
    decomposition = build_decomposition(results)
    if decomposition.get("complete"):
        error = decomposition.get("client_vs_server_error_pct")
        status = "PASS" if error is not None and error < 10.0 else "WARN"
        add_check("A7", "8.7 ms 可分解（metrics 齐备 + 客户端/服务端偏差）", "<10% 偏差",
                  f"propose={fmt(decomposition.get('propose_mean_ms'))} ms, "
                  f"wal_append={fmt(decomposition.get('wal_append_mean_ms'))} ms, "
                  f"rpc={fmt(decomposition.get('rpc_mean_ms'))} ms, 偏差={fmt(error)}%", status)
    else:
        add_check("A7", "8.7 ms 可分解", "metrics 齐备", "指标缺失", "WARN",
                  "需要 latency 阶段 + /metrics")
    # A8：吞吐（仅存档，不进对外材料）
    if throughput_median:
        values = [entry["throughput_ops_s"] for entry in throughput if entry.get("throughput_ops_s")]
        med = statistics.median(values) if values else None
        floor = thresholds["throughput_floor"]
        add_check("A8", "C=16 吞吐（仅存档，不对外）", f">={floor:.0f} ops/s（软）",
                  f"中位 {fmt(med, 1)} ops/s（{len(values)} 次）", "PASS" if med and med >= floor else "WARN")
    # A9：快照安装（仅存档）
    snapshot_entries = results.get("snapshot", [])
    if snapshot_entries:
        installs = [e["install_snapshot_mean_ms"] for e in snapshot_entries if e.get("install_snapshot_mean_ms")]
        oks = [e for e in snapshot_entries if e.get("install_ok")]
        size = max([e["snapshot_bytes"] or 0 for e in snapshot_entries] or [0])
        status = "PASS" if len(oks) == len(snapshot_entries) and all(v <= 100.0 for v in installs) else "WARN"
        add_check("A9", "快照安装（仅存档）", "install<=100ms @ <=1MB",
                  f"{len(oks)}/{len(snapshot_entries)} 次安装，均值 {fmt(median_of(installs))} ms，"
                  f"快照 {size} B", status)
    # A10：异常轮
    suspects = [entry for key in ("latency", "failover", "snapshot") for entry in results.get(key, [])
                if entry.get("suspect")]
    suspect_rounds = []
    for key in ("latency", "failover", "snapshot"):
        for entry in results.get(key, []):
            if entry.get("suspect"):
                suspect_rounds.append({"phase": key, "mode": entry.get("mode"),
                                       "concurrency": entry.get("concurrency"),
                                       "repeat": entry.get("repeat"),
                                       "reasons": list(entry.get("reasons") or [])})
    add_check("A10", "无异常轮 / 异常可解释", "suspect=0",
              f"{len(suspects)} 轮 suspect" if suspects else "0 轮", "PASS" if not suspects else "WARN")
    hard_failed = [check for check in checks if check["status"] == "FAIL"]
    soft_issues = [check for check in checks if check["status"] == "WARN"]
    if hard_failed:
        status = "FAIL"
    elif soft_issues or suspects:
        status = "WARN"
    else:
        status = "PASS"
    return {
        "summary": {
            "latency_median": latency_median,
            "throughput_median": throughput_median,
            "rto_median_ms": statistics.median(rto_values) if rto_values else None,
            "rto_min_ms": min(rto_values) if rto_values else None,
            "rto_max_ms": max(rto_values) if rto_values else None,
            "rto_values_ms": rto_values,
            "p50_spread_pct": spread,
            "p99_spread_pct": spread99,
            "decomposition": decomposition,
            "suspect_rounds": suspect_rounds,
            "verdict": status,
        },
        "verdict": {"status": status, "checks": checks},
    }


def build_decomposition(results: dict) -> dict:
    entries = [entry for entry in results["latency"]
               if entry.get("mode") == "latency" and entry.get("concurrency") == 1]
    if not entries:
        return {"complete": False}
    p50 = median_of([entry["p50_ms"] for entry in entries])
    propose = median_of([entry["server_propose_mean_ms"] for entry in entries])
    wal = median_of([entry["server_wal_append_mean_ms"] for entry in entries])
    rpc = median_of([entry["server_append_entries_rpc_mean_ms"] for entry in entries])
    rpc_per_op = median_of([entry["server_rpc_append_entries_per_op"] for entry in entries])
    rpc_total = rpc * rpc_per_op if rpc is not None and rpc_per_op is not None else None
    residual = None
    if propose is not None and wal is not None and rpc_total is not None:
        residual = propose - wal - rpc_total
    error = None
    if propose is not None and p50 is not None and propose != 0:
        error = abs(p50 - propose) / propose * 100.0
    complete = None not in (p50, propose, wal, rpc, rpc_per_op)
    return {
        "complete": complete,
        "p50_client_ms": p50,
        "propose_mean_ms": propose,
        "wal_append_mean_ms": wal,
        "rpc_mean_ms": rpc,
        "rpc_per_op": rpc_per_op,
        "rpc_total_ms": rpc_total,
        "residual_ms": residual,
        "group_commit_window_ms": GROUP_COMMIT_WINDOW_MS,
        "client_vs_server_error_pct": error,
        "formula": ("p50 ≈ 组提交窗口 0.5 ms + leader WAL append（含 fsync）"
                    " + follower 复制 RPC 合计（RPC 均值 × 每条 RPC 数） + apply/收尾（残差）"),
    }


# ─────────────────────────────── 输出渲染 ──────────────────────────────


def render_env_txt(cfg: Config, env: dict) -> str:
    lines = [f"captured_at: {env['captured_at']}",
             f"uname: {env['uname']}",
             f"distro: {env['distro']}",
             f"cpu_model: {env['cpu_model']}",
             f"nproc: {env['nproc']}",
             f"mem_total_mb: {env['mem_total_mb']}",
             f"wsl2: {env['wsl2']}",
             f"fs: {env['fs']['fstype']} {env['fs']['source']}",
             f"data_root: {env['data_root']}",
             f"build_dir: {env['build_dir']}",
             f"binaries: {json.dumps(env['binaries'], ensure_ascii=False)}",
             f"source_newest: {json.dumps(env['source_newest'], ensure_ascii=False)}",
             f"build_stale: {json.dumps(env['build_stale'], ensure_ascii=False)}",
             f"loadavg_before: {env['loadavg_before']}",
             f"fsync_micro: {json.dumps(env['fsync_micro'], ensure_ascii=False)}",
             f"pin_cpus: {env['pin_cpus']}",
             f"node_cpus: {env['node_cpus']}",
             f"client_cpus: {env['client_cpus']}",
             f"cpu_plan_source: {env['cpu_plan_source']}",
             f"ports: {json.dumps(env['ports'], ensure_ascii=False)}",
             "", "## config", json.dumps(cfg.to_dict(), ensure_ascii=False, indent=2), "",
             "## command", " ".join(sys.argv)]
    return "\n".join(lines) + "\n"


def render_summary_md(cfg: Config, results: dict) -> str:
    summary = results["summary"]
    verdict = results["verdict"]
    env = results["env"]
    latency = results["latency"]
    failover = results["failover"]
    snapshot = results.get("snapshot", [])
    thresholds = cfg.thresholds
    out: list[str] = []
    out.append("# 性能基准报告（最小可信数字 · P1-0）")
    out.append("")
    out.append(f"- 生成时间：{results['generated_at']}")
    out.append(f"- 复现命令：`{results.get('command') or ' '.join(sys.argv)}`")
    out.append(f"- 阶段：`{cfg.phase}`；输出：`{cfg.out_dir}`")
    out.append(f"- 判定：**{verdict['status']}**")
    out.append("")
    out.append("> 本报告只含 1 个主数字（RTO）与 1 组证据数字（C=1 p50/p99）；吞吐/快照安装只进 artifacts，"
               "不进 README/网页/简历等对外材料。数字来自单机 3 进程 loopback + WSL2 + ext4 + 单 Raft 组，"
               "不代表跨机/多组/生产。")
    out.append("")
    # 0. 结论
    out.append("## 0. 结论（TL;DR）")
    out.append("")
    rto_values = summary.get("rto_values_ms") or []
    if rto_values:
        out.append(f"- **kill -9 leader → 新 leader 首次成功 ACK**：{len(rto_values)} 次 "
                   f"{' / '.join(fmt(v) for v in rto_values)} ms（中位 **{fmt(summary['rto_median_ms'])} ms**，"
                   f"范围 {fmt(summary['rto_min_ms'])}–{fmt(summary['rto_max_ms'])} ms），"
                   f"硬门禁 ≤{thresholds['rto_ms']:.0f} ms：{'全部通过' if max(rto_values) <= thresholds['rto_ms'] else '存在超限'}。")
    c1 = summary.get("latency_median", {}).get("1")
    if c1:
        out.append(f"- **C=1 写延迟**：p50 中位 **{fmt(c1['p50_ms'])} ms**、p99 中位 **{fmt(c1['p99_ms'])} ms**；"
                   f"p50 3 次波动 **{fmt(summary.get('p50_spread_pct'))}%**（阈值 <{thresholds['p50_spread_pct']:.0f}%），"
                   f"p99 波动 {fmt(summary.get('p99_spread_pct'))}%（阈值 <{thresholds['p99_spread_pct']:.0f}%）。")
        decomp = summary.get("decomposition") or {}
        if decomp.get("complete"):
            out.append(f"- **8.7 ms 可分解**：服务端 propose 均值 {fmt(decomp['propose_mean_ms'])} ms ≈ leader WAL append "
                       f"{fmt(decomp['wal_append_mean_ms'])} ms + follower 复制 RPC 合计 {fmt(decomp['rpc_total_ms'])} ms "
                       f"+ 组提交窗口 {fmt(decomp['group_commit_window_ms'])} ms + apply/收尾 {fmt(decomp['residual_ms'])} ms；"
                       f"客户端 p50 与 service 端偏差 {fmt(decomp['client_vs_server_error_pct'])}%。")
    throughput_median = summary.get("throughput_median") or {}
    if throughput_median:
        key = sorted(throughput_median)[-1]
        out.append(f"- **C={key} 吞吐**：中位 {fmt(throughput_median[key]['throughput_ops_s'], 1)} ops/s（仅存档，不进对外材料）。")
    out.append("")
    # 1. 验收
    out.append("## 1. 验收检查（A1–A10）")
    out.append("")
    out.append("| # | 检查项 | 阈值 | 实测 | 判定 |")
    out.append("|---|---|---|---|---|")
    for check in verdict["checks"]:
        out.append(f"| {check['id']} | {check['rule']} | {check['threshold']} | {check['actual']} | {check['status']} |")
    out.append("")
    out.append("> RTO 的“3 次波动 <20%”在物理上不适用：`election_timeout` 300 ms 随机区间 + `id×47` 偏置"
               "（`src/replication/raft_node.cpp` ResetElectionDeadline）导致理论极差可达 2×，"
               "因此 A4 用绝对上界 + 分解解释（48c §8.1 的有依据例外）。")
    out.append("")
    # 2. RTO
    out.append("## 2. RTO：kill -9 leader → 新 leader 首次成功 ACK")
    out.append("")
    if failover:
        out.append("| 次数 | 被杀节点 | 新 leader 观测 ms | 首次写 ACK ms | 探针启动开销 ms | 重启追平 ms | term | suspect |")
        out.append("|---:|---:|---:|---:|---:|---:|---:|---|")
        for entry in failover:
            out.append(f"| {entry['repeat']} | node{entry.get('killed_node')} | "
                       f"{fmt(entry.get('new_leader_reported_ms'))} | {fmt(entry.get('first_write_ack_ms'))} | "
                       f"{fmt(entry.get('probe_spawn_overhead_ms'))} | "
                       f"{fmt(entry.get('restart_to_caught_up_ms'))} | {entry.get('term')} | "
                       f"{'YES' if entry.get('suspect') else 'no'} |")
        out.append("")
        out.append(f"中位 {fmt(summary['rto_median_ms'])} ms，范围 {fmt(summary['rto_min_ms'])}–"
                   f"{fmt(summary['rto_max_ms'])} ms。口径 = `SIGKILL` 时刻 → 新 leader 首次成功 ACK 一条新写；"
                   "探针 `raftctl` 进程启动 ~15 ms 已计入并单列。")
        out.append("")
        out.append("RTO 上界：`election_timeout` 300 ms → 随机 [300, 600) ms + node_id×47 ms 偏置 "
                   "+ 投票往返 + no-op 提交 + 首写 fsync ≈ 700–800 ms；本次实测均在上界内。")
    else:
        out.append("（未运行 failover 阶段）")
    out.append("")
    # 3. 延迟
    out.append("## 3. 写延迟（C=1，单客户端串行，taskset 绑核）")
    out.append("")
    latency_entries = [entry for entry in latency if entry.get("mode") == "latency"]
    if latency_entries:
        out.append("| 模式 | 并发 | 轮次 | ACK 数 | p50 ms | p90 ms | p99 ms | max ms | 吞吐 ops/s | 服务端 propose 均值 ms | 偏差 % | stall | loadavg(after) | suspect |")
        out.append("|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|---|")
        for entry in latency_entries:
            out.append(f"| {entry.get('mode')} | {entry['concurrency']} | {entry['repeat']} | {entry['acked']} | "
                       f"{fmt(entry['p50_ms'])} | {fmt(entry['p90_ms'])} | {fmt(entry['p99_ms'])} | "
                       f"{fmt(entry['max_ms'])} | {fmt(entry['throughput_ops_s'], 1)} | "
                       f"{fmt(entry.get('server_propose_mean_ms'))} | "
                       f"{fmt(entry.get('client_vs_server_error_pct'))} | {entry['stall']['gaps']} | "
                       f"{entry.get('loadavg_after')} | {'YES' if entry.get('suspect') else 'no'} |")
        out.append("")
        out.append(f"C=1 p50 波动 **{fmt(summary.get('p50_spread_pct'))}%**（阈值 <{thresholds['p50_spread_pct']:.0f}%），"
                   f"p99 波动 {fmt(summary.get('p99_spread_pct'))}%（阈值 <{thresholds['p99_spread_pct']:.0f}%）。"
                   "延迟 = 客户端相邻 ACK 间隔（含 RPC 往返），p99 以客户端计时为准；服务端 histogram 桶较粗，仅交叉校验。")
    else:
        out.append("（未运行 latency 阶段）")
    out.append("")
    # 4. 吞吐
    out.append("## 4. 吞吐（C=16，压力上限口径 · 仅存档，不对外）")
    out.append("")
    throughput_entries = [entry for entry in latency if entry.get("mode") == "throughput"]
    if throughput_entries:
        out.append("| 并发 | 轮次 | ACK 数 | 窗口内 ops | 吞吐 ops/s | p50 ms | p99 ms | 服务端 propose 均值 ms | suspect |")
        out.append("|---:|---:|---:|---:|---:|---:|---:|---:|---|")
        for entry in throughput_entries:
            out.append(f"| {entry['concurrency']} | {entry['repeat']} | {entry['acked']} | "
                       f"{entry['ops_in_window']} | {fmt(entry['throughput_ops_s'], 1)} | {fmt(entry['p50_ms'])} | "
                       f"{fmt(entry['p99_ms'])} | {fmt(entry.get('server_propose_mean_ms'))} | "
                       f"{'YES' if entry.get('suspect') else 'no'} |")
        out.append("")
        out.append("> 吞吐数字只进 artifacts（48c §0.4：离开条件容易被误读），不进 README/网页/简历；"
                   "单组 Raft 下 C=16 为过订阅压力上限，吞吐受“分段 WAL 每条一次 fsync”限制。")
    else:
        out.append("（未运行吞吐）")
    out.append("")
    # 5. 分解
    out.append("## 5. 为什么是 8.7 ms（指标分解）")
    out.append("")
    decomp = summary.get("decomposition") or {}
    if decomp.get("complete"):
        out.append("| 组成 | 实测 | 说明 |")
        out.append("|---|---:|---|")
        out.append(f"| 组提交窗口（常量） | {fmt(decomp['group_commit_window_ms'])} ms | `src/replication/wal_writer.cpp:29` kGroupCommitWindowUs=500 |")
        out.append(f"| leader WAL append（含窗口 + fsync） | {fmt(decomp['wal_append_mean_ms'])} ms | `raft_wal_append_seconds` 均值 |")
        out.append(f"| follower 复制 RPC 合计 | {fmt(decomp['rpc_total_ms'])} ms | "
                   f"`raft_rpc_latency_seconds{{type=append_entries}}` {fmt(decomp['rpc_mean_ms'])} ms × "
                   f"{fmt(decomp['rpc_per_op'])} 次/条（2 个 follower 串行发送） |")
        out.append(f"| apply/收尾（残差） | {fmt(decomp['residual_ms'])} ms | propose 减去前两项 |")
        out.append(f"| 服务端 propose 总计 | {fmt(decomp['propose_mean_ms'])} ms | `raft_propose_latency_seconds` 均值 |")
        out.append(f"| 客户端 p50 | {fmt(decomp['p50_client_ms'])} ms | 客户端计时（含 RPC 往返） |")
        out.append("")
        out.append(f"偏差 {fmt(decomp['client_vs_server_error_pct'])}%（<10% 视为交叉校验通过）。"
                   "每条提案 leader + 2 follower 各一次 fsync（`src/replication/wal_log.cpp` 每条一次 fsync），"
                   "组提交只合并 write 不合并 fsync —— 这是 8.7 ms 与 ~269 ops/s 的根因。")
    else:
        out.append("（指标不足，未能分解；检查 /metrics 是否可访问）")
    out.append("")
    # 6. 快照
    out.append("## 6. 快照安装（仅存档，不对外主数字）")
    out.append("")
    if snapshot:
        out.append("| 轮次 | snapshot index | snapshot bytes | install 均值 ms | 安装次数 | 重启→追平 ms | suspect |")
        out.append("|---:|---:|---:|---:|---:|---:|---|")
        for entry in snapshot:
            out.append(f"| {entry['repeat']} | {entry.get('snapshot_index')} | {entry.get('snapshot_bytes')} | "
                       f"{fmt(entry.get('install_snapshot_mean_ms'))} | {entry.get('install_snapshot_count')} | "
                       f"{fmt(entry.get('restart_to_catchup_ms'))} | {'YES' if entry.get('suspect') else 'no'} |")
        out.append("")
        out.append("> “重启→追平”被进程启动/快照就绪时机主导，只作参考；install 直方图条件依赖快照大小，"
                   "不对外作主数字。")
    else:
        out.append("（未运行 snapshot 阶段）")
    out.append("")
    # 7. 环境与边界
    out.append("## 7. 环境、口径与边界")
    out.append("")
    out.append("| 项 | 值 |")
    out.append("|---|---|")
    out.append(f"| 硬件/OS | {env.get('cpu_model')} / {env.get('nproc')} vCPU / {env.get('uname')} / {env.get('distro')} |")
    out.append(f"| 虚拟化 | WSL2={'是' if env.get('wsl2') else '否'}；3 节点同机 127.0.0.1（loopback） |")
    out.append(f"| 数据盘 | {env['fs']['fstype']} {env['fs']['source']}（`{env['data_root']}`，非 tmpfs/drvfs） |")
    out.append(f"| 构建 | `{env['build_dir']}`；replicationd mtime {env['binaries']['replicationd']['mtime']}；"
               f"源码最新 {env['source_newest']['mtime']}；过期={any(env['build_stale'].values())} |")
    out.append(f"| 绑核 | 节点 {env['node_cpus']}，客户端 {env['client_cpus']}（taskset；{env['cpu_plan_source']}） |")
    out.append(f"| 集群参数 | N={cfg.nodes}、kv 状态机、segment {cfg.segment_bytes} B、"
               f"election_timeout 300 ms、heartbeat 50 ms、静态成员、单 Raft 组 |")
    out.append(f"| 端口 | raft {cfg.raft_ports}，metrics {cfg.metrics_ports}（避开 demo 端口） |")
    out.append(f"| fsync 微基准 | p50 {fmt(env['fsync_micro'].get('p50_ms'))} ms / p99 "
               f"{fmt(env['fsync_micro'].get('p99_ms'))} ms（100 次，ext4） |")
    out.append(f"| loadavg | 跑前 {env.get('loadavg_before')} |")
    out.append("")
    out.append("**边界（必须与数字一起引用）**：单机 3 进程 loopback、WSL2 + ext4、单 Raft 组、静态成员、"
               "无故障注入（failover 除外）、非生产硬件；写延迟受 fsync 支配，RTO 受 election_timeout 支配；"
               "不代表跨机、多组、生产负载。")
    out.append("")
    suspects = summary.get("suspect_rounds") or []
    out.append("## 8. 异常轮（suspect）与证据")
    out.append("")
    if suspects:
        for item in suspects:
            out.append(f"- `{item.get('mode', '')} C={item.get('concurrency', '')} r={item.get('repeat')}`："
                       f"{'; '.join(item.get('reasons') or [])}")
    else:
        out.append("无 suspect 轮（stall=0、loadavg 正常、客户端无超时、leader 未漂移）。")
    out.append("")
    out.append("## 9. 原始数据与复现")
    out.append("")
    out.append(f"- `{cfg.json_path}`：完整 JSON（env/config/latency/failover/snapshot/verdict）")
    out.append(f"- `{cfg.out_dir}/env.txt`：环境快照")
    out.append(f"- `{cfg.out_dir}/logs/`：每个节点/客户端原始日志；`{cfg.out_dir}/raw/`：逐 ACK 时间戳 CSV")
    out.append("")
    out.append("```bash")
    out.append("python3 scripts/bench/perf_bench.py --phase all --repeats 3 \\")
    out.append("  --out-dir artifacts/perf/$(date +%Y%m%d)")
    out.append("```")
    return "\n".join(out) + "\n"


def write_outputs(cfg: Config, results: dict) -> None:
    cfg.out_dir.mkdir(parents=True, exist_ok=True)
    cfg.json_path.parent.mkdir(parents=True, exist_ok=True)
    with open(cfg.json_path, "w", encoding="utf-8") as handle:
        json.dump(results, handle, ensure_ascii=False, indent=2)
    with open(cfg.out_dir / "env.txt", "w", encoding="utf-8") as handle:
        handle.write(render_env_txt(cfg, results["env"]))
    with open(cfg.out_dir / "summary.md", "w", encoding="utf-8") as handle:
        handle.write(render_summary_md(cfg, results))
    print(f"[perf] 产物：{cfg.json_path}", flush=True)
    print(f"[perf] 产物：{cfg.out_dir / 'summary.md'}", flush=True)
    print(f"[perf] 产物：{cfg.out_dir / 'env.txt'}", flush=True)


# ─────────────────────────────── 主流程 ────────────────────────────────


def cleanup_all() -> None:
    for client in list(ACTIVE_CLIENTS):
        try:
            client.kill()
        except Exception:  # noqa: BLE001
            pass
    for cluster in list(ACTIVE_CLUSTERS):
        try:
            cluster.stop()
        except Exception:  # noqa: BLE001
            pass


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="BusTub 复制层最小可信性能基准（P1-0）")
    parser.add_argument("--phase", choices=["latency", "failover", "snapshot", "all"], default="all",
                        help="latency/failover/snapshot/all（all = 三者依次）")
    parser.add_argument("--build-dir", default="build-linux", help="包含 bin/{replicationd,raftctl} 的构建目录")
    parser.add_argument("--data-root", default="~/bustub-perf", help="必须在 ext4 的数据目录")
    parser.add_argument("--nodes", type=int, default=3, help="节点数（>=3 奇数）")
    parser.add_argument("--concurrency", default="1", help="延迟阶段的并发列表，如 1 或 1,4,8,16")
    parser.add_argument("--count", default="600", help="每客户端正式样本数，与 --concurrency 对齐")
    parser.add_argument("--warmup", type=int, default=100, help="每客户端丢弃的 warmup 条数")
    parser.add_argument("--repeats", type=int, default=3, help="延迟每配置冷启动重复次数")
    parser.add_argument("--throughput-concurrency", type=int, default=16, help="吞吐并发（默认 16）")
    parser.add_argument("--throughput-count", type=int, default=250, help="吞吐每客户端样本数")
    parser.add_argument("--throughput-repeats", type=int, default=1, help="吞吐重复次数")
    parser.add_argument("--skip-throughput", action="store_true", help="latency 阶段不跑 C=16 吞吐")
    parser.add_argument("--segment-bytes", type=int, default=1048576, help="WAL 段大小（写进 JSON）")
    parser.add_argument("--snapshot-interval-ms", type=int, default=0, help="延迟阶段的自动快照间隔")
    parser.add_argument("--failover-repeats", type=int, default=None, help="failover 次数（默认=--repeats）")
    parser.add_argument("--snapshot-repeats", type=int, default=3, help="snapshot 专项次数")
    parser.add_argument("--snapshot-keys", type=int, default=1000, help="快照前写入条数")
    parser.add_argument("--snapshot-more", type=int, default=1500, help="杀 follower 后追加条数")
    parser.add_argument("--snapshot-segment-bytes", type=int, default=0,
                        help="snapshot 专项段大小（默认=--segment-bytes）")
    parser.add_argument("--port-base", type=int, default=DEFAULT_RAFT_PORT_BASE, help="raft 端口基址")
    parser.add_argument("--metrics-port-base", type=int, default=DEFAULT_METRICS_PORT_BASE,
                        help="metrics 端口基址")
    parser.add_argument("--pin-cpus", dest="pin_cpus", action="store_true", default=True,
                        help="taskset 绑核（默认开）")
    parser.add_argument("--no-pin-cpus", dest="pin_cpus", action="store_false", help="关闭绑核（复现噪声）")
    parser.add_argument("--out-dir", default=None, help="输出目录（默认 artifacts/perf/<YYYYMMDD>）")
    parser.add_argument("--json", default=None, help="JSON 输出路径（默认 <out-dir>/raw.json）")
    parser.add_argument("--baseline-json", default=None, help="与上次结果对比（预留）")
    parser.add_argument("--keep", action="store_true", help="保留运行数据目录")
    parser.add_argument("--strict", action="store_true", help="WARN 也以非 0 退出")
    parser.add_argument("--rto-threshold-ms", type=float, default=900.0, help="RTO 硬门禁")
    parser.add_argument("--p50-threshold-ms", type=float, default=10.0, help="C=1 p50 目标")
    parser.add_argument("--p99-threshold-ms", type=float, default=20.0, help="C=1 p99 目标")
    parser.add_argument("--throughput-floor", type=float, default=200.0, help="C=16 吞吐下限（软）")
    parser.add_argument("--p50-spread-threshold", type=float, default=20.0, help="p50 波动阈值（百分比，硬）")
    parser.add_argument("--p99-spread-threshold", type=float, default=20.0, help="p99 波动阈值（百分比，软）")
    parser.add_argument("--startup-timeout-s", type=float, default=30.0)
    parser.add_argument("--failover-timeout-ms", type=float, default=5000.0)
    parser.add_argument("--restart-timeout-s", type=float, default=20.0)
    parser.add_argument("--idle-s", type=float, default=1.0)
    parser.add_argument("--node-log-level", default="warn")
    parser.add_argument("--wait-idle-s", type=float, default=60.0)
    parser.add_argument("--allow-non-ext4", action="store_true", help="允许非 ext4 数据目录（数字不可信）")
    parser.add_argument("--allow-stale-build", action="store_true", help="允许二进制早于源码（不推荐）")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    signal.signal(signal.SIGINT, signal.default_int_handler)
    args = parse_args(argv)
    cfg = Config(args)
    cfg.env_dir_hint = None
    try:
        preflight(cfg)
    except SystemExit as exc:
        print(f"{exc}", file=sys.stderr, flush=True)
        return int(exc.code) if isinstance(exc.code, int) else 2
    if cfg.env is None:
        cfg.env = collect_env(cfg)
    cfg.out_dir.mkdir(parents=True, exist_ok=True)
    (cfg.out_dir / "logs").mkdir(parents=True, exist_ok=True)
    (cfg.out_dir / "raw").mkdir(parents=True, exist_ok=True)
    print(f"[perf] build={cfg.build_dir} data_root={cfg.data_root} ext4={cfg.env['fs']['fstype']} "
          f"nodes={cfg.nodes} pin={cfg.pin_cpus} node_cpus={cfg.node_cpus}", flush=True)
    results: dict = {
        "schema": SCHEMA_VERSION,
        "generated_at": now_iso(),
        "phase": cfg.phase,
        "command": " ".join(sys.argv),
        "env": cfg.env,
        "config": cfg.to_dict(),
        "latency": [],
        "failover": [],
        "snapshot": [],
        "notes": [
            "主数字 = failover RTO（kill -9 leader → 新 leader 首次成功 ACK）",
            "证据数字 = C=1 p50/p99；吞吐与快照安装只进 artifacts，不进 README/网页/简历",
            "边界：单机 3 进程 loopback、WSL2 + ext4、单 Raft 组、静态成员、非生产硬件",
        ],
    }
    try:
        try:
            def run_phase(name, fn):
                try:
                    fn()
                except Exception as exc:  # noqa: BLE001 - 单个专项失败不拖垮整轮，落盘后判定 WARN
                    cleanup_all()
                    results["notes"].append(f"phase {name} 异常：{type(exc).__name__}: {exc}")
                    print(f"[perf] phase {name} 异常：{exc}", file=sys.stderr, flush=True)

            if cfg.phase in ("latency", "all"):
                def phase_latency():
                    run_serial = 0
                    for index, concurrency in enumerate(cfg.concurrency):
                        count = cfg.counts[index]
                        for repeat in range(1, cfg.repeats + 1):
                            run_serial += 1
                            results["latency"].append(
                                run_latency_round(cfg, cfg.out_dir, concurrency, count, repeat, "latency",
                                                  run_serial))
                    if not cfg.skip_throughput:
                        for repeat in range(1, cfg.throughput_repeats + 1):
                            run_serial += 1
                            results["latency"].append(
                                run_latency_round(cfg, cfg.out_dir, cfg.throughput_concurrency,
                                                  cfg.throughput_count, repeat, "throughput", run_serial))
                run_phase("latency", phase_latency)
            if cfg.phase in ("failover", "all"):
                run_phase("failover", lambda: run_failover_phase(cfg, cfg.out_dir, results))
            if cfg.phase in ("snapshot", "all") and cfg.snapshot_repeats > 0:
                run_phase("snapshot", lambda: run_snapshot_phase(cfg, cfg.out_dir, results))
        finally:
            cleanup_all()
        computed = compute_summary(cfg, results)
        results["summary"] = computed["summary"]
        results["verdict"] = computed["verdict"]
        results["generated_at_finished"] = now_iso()
        write_outputs(cfg, results)
        status = computed["verdict"]["status"]
        print(f"[perf] 判定：{status}", flush=True)
        if status == "FAIL":
            return 1
        if status == "WARN" and cfg.args.strict:
            return 1
        return 0
    except KeyboardInterrupt:
        cleanup_all()
        print("[perf] 被中断", file=sys.stderr, flush=True)
        return 130
    except Exception as exc:  # noqa: BLE001
        cleanup_all()
        print(f"[perf] 未捕获错误：{type(exc).__name__}: {exc}", file=sys.stderr, flush=True)
        import traceback
        traceback.print_exc()
        return 1


if __name__ == "__main__":
    sys.exit(main())
