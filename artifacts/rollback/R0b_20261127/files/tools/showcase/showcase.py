#!/usr/bin/env python3
"""BusTub 复制层实时演示控制台（零第三方依赖，仅 Python 标准库）。

它启动 3 个真实的 replicationd 进程（分段 WAL + v2 快照 + KV 状态机），然后通过：
  - Prometheus /metrics 抓取每个节点的 role/term/log/commit/WAL 大小/快照指标；
  - raftctl 发写请求、等日志追平、做线性一致读；
  - SIGKILL / SIGTERM 模拟崩溃与优雅停机；
把"复制层到底做了什么"变成可点击、可观察、可导出报告的场景。

用法：
  python3 tools/showcase/showcase.py                 # 打开浏览器 http://127.0.0.1:<port>/
  python3 tools/showcase/showcase.py --scenario       # 无头跑完整剧本，生成 artifacts/showcase/report.md
  bash scripts/linux/showcase.sh                     # 一键包装（自动找 build-linux）
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import traceback
import urllib.error
import urllib.request
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROLE_NAMES = ["FOLLOWER", "CANDIDATE", "LEADER"]
METRIC_RE = re.compile(r"^([a-zA-Z_][a-zA-Z0-9_]*)(?:\{([^}]*)\})?\s+([-+0-9.eE]+)$")
NODE_METRIC_RE = re.compile(r'node="(\d+)"')

# 前端只关心这些指标：其它（peer_* 等）在收集时丢弃，减少传输量。
KEEP_METRICS = {
    "raft_role", "raft_term", "raft_leader_id", "raft_log_last_index",
    "raft_commit_index", "raft_last_applied", "raft_snapshot_index",
    "raft_snapshot_bytes", "raft_snapshots_total", "raft_install_snapshots_total",
    "raft_snapshot_chunks_total", "raft_snapshot_bytes_sent_total",
    "raft_appends_total", "raft_append_rejects_total", "raft_elections_total",
    "raft_leader_changes_total", "raft_persist_errors", "raft_wal_base_index",
    "raft_wal_compactions_total", "raft_peer_match_index", "raft_peer_next_index",
    "raft_peer_last_ack_seconds", "tcp_connections", "wal_fsync_total",
    "wal_bytes", "wal_segments", "wal_records",
}


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def now_iso() -> str:
    return datetime.now().strftime("%H:%M:%S")


def http_get(url: str, timeout: float = 0.6) -> str:
    with urllib.request.urlopen(url, timeout=timeout) as response:
        return response.read().decode("utf-8", "replace")


def parse_metrics(text: str) -> dict[str, float]:
    metrics: dict[str, float] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        match = METRIC_RE.match(line)
        if not match:
            continue
        name = match.group(1)
        if name not in KEEP_METRICS or name.endswith(("_bucket", "_sum", "_count")):
            continue
        try:
            metrics[name] = float(match.group(3))
        except ValueError:
            continue
    return metrics


class Showcase:
    """集群生命周期 + 指标采集 + 场景动作 + 报告。"""

    def __init__(self, args: argparse.Namespace):
        self.args = args
        self.build_dir = Path(args.build_dir).resolve()
        self.replicationd = self.build_dir / "bin" / "replicationd"
        self.raftctl = self.build_dir / "bin" / "raftctl"
        self.lincheck = self.build_dir / "bin" / "lincheck"
        self.data_root = Path(args.data_root).resolve()
        self.artifacts = Path(args.artifacts).resolve()
        self.node_count = max(1, int(getattr(args, "nodes", 3)))
        self.raft_ports = self._pick_ports(self.node_count)
        self.metrics_ports = self._pick_ports(self.node_count)
        self.procs: dict[int, subprocess.Popen] = {}
        self.logs: dict[int, Path] = {}
        self.pids: dict[int, int] = {}
        self.taskset = shutil.which("taskset")
        self.cpu_plan: dict[int, dict] = {}
        self.cpu_allowed: dict[int, list[int]] = {}
        self.cpu_cache: dict[int, tuple[float, int]] = {}
        self.lock = threading.RLock()
        self.action_lock = threading.Lock()
        self.busy = False
        self.running = False
        self.events: list[dict] = []
        self.history: list[dict] = []
        self.metrics: dict[int, dict[str, float]] = {i: {} for i in range(self.node_count)}
        self.started_at = 0.0
        self.last_action: dict | None = None
        self.faults: dict[int, bool] = {}
        self.stop_poller = threading.Event()
        self.poller: threading.Thread | None = None
        self._prepare_dirs()
        self._assign_cpus()

    # ---------- CPU 绑定（可选：每个节点固定一个物理核） ----------

    def _assign_cpus(self) -> None:
        """为每个节点挑一个 CPU，尽量落在不同的物理核上（避开超线程兄弟）。"""
        if not getattr(self.args, "pin_cpus", False):
            return
        if not self.taskset:
            print("[showcase] 警告：找不到 taskset，--pin-cpus 被忽略", file=sys.stderr)
            return
        try:
            cpus = sorted(os.sched_getaffinity(0))
        except AttributeError:
            cpus = list(range(os.cpu_count() or 1))
        if len(cpus) < self.node_count:
            print(f"[showcase] 警告：可用 CPU 只有 {len(cpus)} 个，无法给 {self.node_count} 个节点各分一核；"
                  f"--pin-cpus 被忽略", file=sys.stderr)
            return
        by_core: dict[int, list[int]] = {}
        for cpu in cpus:
            try:
                core = int(Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/core_id").read_text().strip())
            except (OSError, ValueError):
                core = cpu
            by_core.setdefault(core, []).append(cpu)
        chosen: list[tuple[int, int]] = []
        for core in sorted(by_core):
            chosen.append((min(by_core[core]), core))
            if len(chosen) >= self.node_count:
                break
        if len(chosen) < self.node_count:
            print(f"[showcase] 警告：物理核不足（{len(chosen)} < {self.node_count}），--pin-cpus 被忽略",
                  file=sys.stderr)
            return
        for node, (cpu, core) in enumerate(chosen):
            self.cpu_plan[node] = {"cpu": cpu, "core": core}
        self.event("cpu", "CPU 绑定：" + "，".join(
            f"node{node}→cpu{info['cpu']}(core{info['core']})" for node, info in sorted(self.cpu_plan.items())))

    @staticmethod
    def _parse_cpu_list(text: str) -> list[int]:
        cpus: list[int] = []
        for part in text.split(","):
            part = part.strip()
            if not part:
                continue
            if "-" in part:
                start, end = part.split("-", 1)
                cpus.extend(range(int(start), int(end) + 1))
            else:
                cpus.append(int(part))
        return cpus

    def _refresh_cpu_state(self) -> None:
        if not self.cpu_plan:
            return
        for node, pid in list(self.pids.items()):
            proc = self.procs.get(node)
            if proc is None or proc.poll() is not None:
                continue
            try:
                out = subprocess.run([self.taskset, "-pc", str(pid)], capture_output=True, text=True,  # noqa: S603
                                     timeout=2).stdout
                affinity = out.split(":", 1)[1] if ":" in out else ""
                self.cpu_allowed[node] = self._parse_cpu_list(affinity)
            except (OSError, subprocess.SubprocessError, ValueError):
                pass
            cached = self.cpu_cache.get(node)
            if cached is None or time.time() - cached[0] > 0.5:
                try:
                    ps = subprocess.run(["ps", "-o", "psr=", "-p", str(pid)],  # noqa: S603
                                        capture_output=True, text=True, timeout=2).stdout.strip()
                    self.cpu_cache[node] = (time.time(), int(ps))
                except (OSError, subprocess.SubprocessError, ValueError):
                    self.cpu_cache[node] = (time.time(), -1)

    # ---------- 目录与进程 ----------

    @staticmethod
    def _pick_ports(count: int) -> list[int]:
        """分配 count 个互不重复的本地端口（先 bind 再关闭，交给子进程复用）。"""
        ports: list[int] = []
        for _ in range(count):
            for _attempt in range(64):
                port = free_port()
                if port not in ports:
                    ports.append(port)
                    break
            else:
                raise RuntimeError("无法分配足够的本地端口")
        return ports

    def _prepare_dirs(self) -> None:
        self.data_root.mkdir(parents=True, exist_ok=True)
        for i in range(self.node_count):
            (self.data_root / f"node{i}" / "wal").mkdir(parents=True, exist_ok=True)
            (self.data_root / f"node{i}" / "snap").mkdir(parents=True, exist_ok=True)
            self.logs[i] = self.data_root / f"node{i}.log"

    def _peers(self) -> str:
        return ",".join(f"{i}:127.0.0.1:{port}" for i, port in enumerate(self.raft_ports))

    def _node_args(self, node: int) -> list[str]:
        base = self.data_root / f"node{node}"
        args = [
            str(self.replicationd),
            "--id", str(node),
            "--port", str(self.raft_ports[node]),
            "--peers", self._peers(),
            "--metrics-port", str(self.metrics_ports[node]),
            "--data-dir", str(base / "wal"),
            "--snapshot-dir", str(base / "snap"),
            "--hard-state", str(base / "hard_state.bin"),
            "--state-machine", "kv",
            "--snapshot-interval-ms", str(self.args.snapshot_interval_ms),
            "--segment-bytes", str(self.args.segment_bytes),
            "--bind", "127.0.0.1",
            "--allow-fault-rpc",
            "--log-json",
        ]
        if node in self.cpu_plan:
            args = [self.taskset, "-c", str(self.cpu_plan[node]["cpu"]), *args]
        if getattr(self.args, "lease_read", False):
            args.append("--lease-read")
        return args

    def start_node(self, node: int) -> None:
        with self.lock:
            proc = self.procs.get(node)
            if proc is not None and proc.poll() is None:
                return
            with open(self.logs[node], "ab", buffering=0) as log:
                proc = subprocess.Popen(  # noqa: S603 - 本地演示，参数全部由本脚本生成
                    self._node_args(node),
                    stdout=log,
                    stderr=subprocess.STDOUT,
                    start_new_session=True,
                )
            self.procs[node] = proc
            self.pids[node] = proc.pid

    def stop_node(self, node: int, sig: int = signal.SIGTERM) -> dict:
        with self.lock:
            proc = self.procs.get(node)
            if proc is None:
                return {"node": node, "already_stopped": True}
            if proc.poll() is not None:
                return {"node": node, "exit": proc.returncode, "already_stopped": True}
            try:
                os.kill(proc.pid, sig)
            except ProcessLookupError:
                pass
            deadline = time.time() + 10.0
            while time.time() < deadline and proc.poll() is None:
                time.sleep(0.05)
            return {"node": node, "exit": proc.poll(), "signal": sig}

    def start_all(self) -> dict:
        t0 = time.time()
        for i in range(self.node_count):
            self.start_node(i)
        # 先起采集线程，再等 leader：否则 wait_ready 会一直看第一帧快照（那时还没选主）。
        if not self.poller:
            self.poller = threading.Thread(target=self._poll_loop, daemon=True)
            self.poller.start()
        ready = self.wait_ready(15.0)
        elapsed_ms = (time.time() - t0) * 1000.0
        self.running = ready
        self.started_at = time.time()
        self.event("cluster", f"{self.node_count} 节点启动就绪={ready}，用时 {elapsed_ms:.0f} ms")
        return {"ready": ready, "elapsed_ms": round(elapsed_ms, 1), "ports": self.raft_ports,
                "metrics_ports": self.metrics_ports}

    def halt_all(self) -> dict:
        results = [self.stop_node(i) for i in range(self.node_count)]
        self.running = False
        exits = {str(item["node"]): item.get("exit") for item in results}
        self.event("halt", f"SIGTERM 全部节点，退出码 {exits}")
        return {"exits": exits, "graceful": all(item.get("exit") == 0 for item in results)}

    def wait_ready(self, timeout: float) -> bool:
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.snapshot_state()["leader"] >= 0:
                return True
            time.sleep(0.1)
        return False

    # ---------- 观测 ----------

    def _poll_loop(self) -> None:
        while not self.stop_poller.is_set():
            try:
                self.collect_once()
            except Exception:  # noqa: BLE001 - 轮询不能把演示线程打死
                traceback.print_exc()
            time.sleep(0.3)

    def collect_once(self) -> None:
        nodes = []
        for i in range(self.node_count):
            proc = self.procs.get(i)
            alive = proc is not None and proc.poll() is None
            metrics: dict[str, float] = {}
            if alive:
                try:
                    metrics = parse_metrics(http_get(f"http://127.0.0.1:{self.metrics_ports[i]}/metrics"))
                except (urllib.error.URLError, OSError, TimeoutError):
                    metrics = {}
            with self.lock:
                self.metrics[i] = metrics
            nodes.append({"id": i, "alive": alive and bool(metrics), "metrics": metrics})
        with self.lock:
            self._last_nodes = nodes
            self._last_collect = time.time()
            self.history.append({"t": round(time.time() - self.started_at, 1),
                                 "nodes": [{"id": n["id"], "log": n["metrics"].get("raft_log_last_index", 0),
                                            "commit": n["metrics"].get("raft_commit_index", 0)} for n in nodes]})
            self.history = self.history[-160:]

    def snapshot_state(self) -> dict:
        # 动作/等待循环里读状态：最多 150ms 的缓存，保证看到刚刚发生的 commit/leader 变化。
        if time.time() - getattr(self, "_last_collect", 0) > 0.15:
            self.collect_once()
        self._refresh_cpu_state()
        with self.lock:
            nodes = []
            raw = getattr(self, "_last_nodes", None)
            if raw is None:
                self.collect_once()
                raw = getattr(self, "_last_nodes", [])
            for item in raw:
                metrics = item["metrics"]
                nodes.append({
                    "id": item["id"],
                    "raft_port": self.raft_ports[item["id"]],
                    "metrics_port": self.metrics_ports[item["id"]],
                    "alive": item["alive"],
                    "pid": self.procs[item["id"]].pid if item["id"] in self.procs and self.procs[item["id"]].poll() is None else None,
                    "cpu_configured": (self.cpu_plan.get(item["id"]) or {}).get("cpu", -1),
                    "cpu_core": (self.cpu_plan.get(item["id"]) or {}).get("core", -1),
                    "cpu_allowed": sorted(self.cpu_allowed.get(item["id"], [])),
                    "cpu_last": self.cpu_cache.get(item["id"], (0.0, -1))[1],
                    "role": int(metrics.get("raft_role", -1)),
                    "role_name": ROLE_NAMES[int(metrics["raft_role"])] if metrics.get("raft_role") is not None else "DOWN",
                    "term": int(metrics.get("raft_term", 0)),
                    "leader_id": int(metrics.get("raft_leader_id", -1)),
                    "log": int(metrics.get("raft_log_last_index", 0)),
                    "commit": int(metrics.get("raft_commit_index", 0)),
                    "applied": int(metrics.get("raft_last_applied", 0)),
                    "snapshot_index": int(metrics.get("raft_snapshot_index", 0)),
                    "snapshots_total": int(metrics.get("raft_snapshots_total", 0)),
                    "install_snapshots_total": int(metrics.get("raft_install_snapshots_total", 0)),
                    "wal_bytes": int(metrics.get("wal_bytes", 0)),
                    "wal_segments": int(metrics.get("wal_segments", 0)),
                    "wal_records": int(metrics.get("wal_records", 0)),
                    "wal_base_index": int(metrics.get("raft_wal_base_index", 0)),
                    "wal_compactions_total": int(metrics.get("raft_wal_compactions_total", 0)),
                    "fsync_total": int(metrics.get("wal_fsync_total", 0)),
                    "persist_errors": int(metrics.get("raft_persist_errors", 0)),
                    "connections": int(metrics.get("tcp_connections", 0)),
                })
            leader = next((n["id"] for n in nodes if n["alive"] and n["role"] == 2), -1)
            max_log = max((n["log"] for n in nodes if n["alive"]), default=0)
            min_commit = min((n["commit"] for n in nodes if n["alive"]), default=0)
            return {
                "running": any(n["alive"] for n in nodes),
                "busy": self.busy,
                "leader": leader,
                "term": next((n["term"] for n in nodes if n["role"] == 2), 0),
                "max_log": max_log,
                "min_commit": min_commit,
                "nodes": nodes,
                "history": list(self.history),
                "events": list(reversed(self.events[-80:])),
                "last_action": self.last_action,
                "faults": sorted(int(node) for node, isolated in self.faults.items() if isolated),
                "pin_cpus": bool(self.cpu_plan),
                "cpu_plan": {str(node): info for node, info in sorted(self.cpu_plan.items())},
                "node_count": self.node_count,
                "quorum": self.node_count // 2 + 1,
                "config": {"write_count": self.args.write_count, "snapshot_interval_ms": self.args.snapshot_interval_ms},
                "data_root": str(self.data_root),
                "artifacts": str(self.artifacts),
            }

    # ---------- 动作 ----------

    def event(self, kind: str, detail: str) -> None:
        with self.lock:
            self.events.append({"t": now_iso(), "kind": kind, "detail": detail})
            self.events = self.events[-200:]

    def run_raftctl(self, *args: str, timeout: float = 30.0) -> tuple[int, str]:
        ports = [str(p) for port in self.raft_ports for p in ("--port", port)]
        cmd = [str(self.raftctl), *ports, *args]
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)  # noqa: S603
        return proc.returncode, (proc.stdout + proc.stderr).strip()

    def _set_action(self, name: str, ok: bool, detail: str, extra: dict | None = None) -> dict:
        result = {"name": name, "ok": ok, "detail": detail, "at": now_iso(), **(extra or {})}
        self.last_action = result
        self.event(name, detail)
        return result

    def write_entries(self, count: int) -> dict:
        t0 = time.time()
        acked = 0
        # 前 10 条用不同的 k=v，方便“线性一致读”读到具体值；其余用 --count 批量灌日志。
        distinct = min(count, 10)
        for i in range(distinct):
            payload = f"k{i}=v{i}"
            code, out = self.run_raftctl("--propose", payload)
            if code == 0 and "committed index=" in out:
                acked += 1
        rest = count - distinct
        if rest > 0:
            code, out = self.run_raftctl("--propose", "bulk", "--count", str(rest), timeout=120)
            if code == 0:
                acked += out.count("committed index=")
        elapsed = (time.time() - t0) * 1000.0
        # 刚写完就强制抓一帧指标，否则详情里的 log 可能是 150ms 前的旧值。
        self.collect_once()
        state = self.snapshot_state()
        if state["max_log"]:
            self.run_raftctl("--wait-log", str(state["max_log"]), timeout=10)
        return self._set_action("write", acked == count,
                                f"ACK {acked}/{count} 条，用时 {elapsed:.0f} ms，log={state['max_log']}",
                                {"acked": acked, "count": count, "elapsed_ms": round(elapsed, 1)})

    def kill_leader(self, restart: bool = True) -> dict:
        state = self.snapshot_state()
        leader = next((n for n in state["nodes"] if n["alive"] and n["role"] == 2), None)
        if leader is None:
            return self._set_action("kill_leader", False, "当前没有 leader")
        killed = leader["id"]
        quorum = self.node_count // 2 + 1
        t0 = time.time()
        self.stop_node(killed, signal.SIGKILL)
        self.event("kill -9", f"kill leader node{killed} (pid {leader['pid']})")
        restarted_early = False
        new_leader = -1
        deadline = time.time() + 15
        while time.time() < deadline:
            time.sleep(0.05)
            st = self.snapshot_state()
            alive = [n for n in st["nodes"] if n["alive"]]
            # 提前重启后，被 kill 的节点自己也可能重新当选；只有还没重启时才排除它。
            new_leader = next((n["id"] for n in alive if n["role"] == 2 and
                               (n["id"] != killed or restarted_early)), -1)
            if new_leader >= 0:
                break
            # 两节点/单节点集群：杀掉 leader 后剩余节点不够 quorum，必须先重启才有 leader。
            if restart and not restarted_early and len(alive) < quorum:
                self.start_node(killed)
                restarted_early = True
                self.event("restart", f"隔离/崩溃后剩余 {len(alive)} 节点 < quorum {quorum}，提前重启 node{killed}")
        failover_ms = (time.time() - t0) * 1000.0
        result = {"killed": killed, "new_leader": new_leader, "failover_ms": round(failover_ms, 1),
                  "quorum": quorum, "restarted_early": restarted_early}
        if restart:
            if not restarted_early:
                time.sleep(0.3)
                self.start_node(killed)
                result["restarted_early"] = False
            t1 = time.time()
            catched = False
            while time.time() - t1 < 15:
                st = self.snapshot_state()
                alive = {n["id"]: n for n in st["nodes"] if n["alive"]}
                if killed in alive and st["nodes"][killed]["log"] >= st["max_log"]:
                    catched = True
                    break
                time.sleep(0.1)
            result["catchup_ms"] = round((time.time() - t1) * 1000.0, 1)
            result["catchup_ok"] = catched
        ok = new_leader >= 0 and (not restart or result.get("catchup_ok"))
        return self._set_action("kill_leader", ok,
                                f"kill node{killed} → 新 leader node{new_leader} 用时 {failover_ms:.0f} ms"
                                + (f"，node{killed} 追平 {result.get('catchup_ms')} ms" if restart else ""),
                                result)

    def kill_node(self, node: int) -> dict:
        info = self.stop_node(node, signal.SIGKILL)
        self.event("kill -9", f"kill node{node} → exit={info.get('exit')}")
        return self._set_action("kill_node", True, f"node{node} 已被 kill -9", {"node": node, **info})

    def restart_node(self, node: int) -> dict:
        t0 = time.time()
        self.start_node(node)
        catched = False
        while time.time() - t0 < 20:
            st = self.snapshot_state()
            alive = next((n for n in st["nodes"] if n["id"] == node), None)
            if alive and alive["alive"] and alive["log"] >= st["max_log"]:
                catched = True
                break
            time.sleep(0.1)
        ms = (time.time() - t0) * 1000.0
        return self._set_action("restart_node", catched, f"node{node} 重启并追平={catched}，{ms:.0f} ms",
                                {"node": node, "catchup_ms": round(ms, 1), "catchup_ok": catched})

    def wait_snapshot(self, timeout: float = 8.0) -> dict:
        state = self.snapshot_state()
        before = max((n["snapshots_total"] for n in state["nodes"]), default=0)
        before_idx = max((n["snapshot_index"] for n in state["nodes"]), default=0)
        deadline = time.time() + timeout
        fresh = state
        while time.time() < deadline:
            fresh = self.snapshot_state()
            if max((n["snapshots_total"] for n in fresh["nodes"]), default=0) > before or \
               max((n["snapshot_index"] for n in fresh["nodes"]), default=0) > before_idx:
                break
            time.sleep(0.2)
        total = max((n["snapshots_total"] for n in fresh["nodes"]), default=0)
        idx = max((n["snapshot_index"] for n in fresh["nodes"]), default=0)
        segments_before = max((n["wal_segments"] for n in state["nodes"]), default=0)
        segments = {n["id"]: n["wal_segments"] for n in fresh["nodes"]}
        compactions = max((n["wal_compactions_total"] for n in fresh["nodes"]), default=0)
        base_index = max((n["wal_base_index"] for n in fresh["nodes"]), default=0)
        ok = total > before or idx > before_idx
        return self._set_action("snapshot", ok,
                                f"snapshot_index={idx}，WAL base={base_index}，GC 次数={compactions}，"
                                f"段数 {segments_before}→{segments}",
                                {"snapshot_index": idx, "snapshots_total": total, "wal_segments": segments,
                                 "segments_before": segments_before, "compactions": compactions,
                                 "base_index": base_index,
                                 "wal_bytes": {n["id"]: n["wal_bytes"] for n in fresh["nodes"]}})

    def query(self, key: str) -> dict:
        t0 = time.time()
        code, out = self.run_raftctl("--query", key)
        ms = (time.time() - t0) * 1000.0
        ok = code == 0 and "found=" in out
        value = out.split("value=", 1)[1] if "value=" in out else ""
        return self._set_action("query", ok, f"query {key} → {out or '失败'}（{ms:.0f} ms）",
                                {"key": key, "value": value, "elapsed_ms": round(ms, 1), "raw": out})

    # ---------- 线性一致性检查 ----------

    def _now_ms(self) -> float:
        return time.time() * 1000.0

    def run_lincheck(self, history_path: Path) -> tuple[int, str]:
        if not self.lincheck.exists():
            return 127, f"找不到 {self.lincheck}（先构建 lincheck）"
        proc = subprocess.run([str(self.lincheck), "--file", str(history_path)],  # noqa: S603
                              capture_output=True, text=True, timeout=60)
        return proc.returncode, (proc.stdout + proc.stderr).strip()

    def linearizability_check(self, rounds: int = 12) -> dict:
        """并发写/读 k0，记录带时间区间的历史，交给 C++ 检查器现场判定。

        同时跑一个“负例”：W v0 → R 不可能出现的值，检查器必须判违例，
        证明它不是永远返回 true。
        """
        # 每次用一个新的 key：保证历史开始前寄存器一定是“空”，否则上一次运行留下的值
        # 会被检查器误判成“读到了未来的值”（初值必须等于历史开始前的寄存器值）。
        key = f"lck{int(time.time() * 1000) % 1000000}"
        ops: list[tuple[str, str, float, float]] = []
        ops_lock = threading.Lock()
        base = self._now_ms()
        stop = threading.Event()

        def writer() -> None:
            for i in range(rounds):
                if stop.is_set():
                    return
                t0 = self._now_ms()
                code, out = self.run_raftctl("--propose", f"{key}=v{i}")
                t1 = self._now_ms()
                if code == 0 and "committed index=" in out:
                    with ops_lock:
                        ops.append(("W", f"v{i}", t0 - base, t1 - base))

        def reader() -> None:
            for _ in range(rounds):
                if stop.is_set():
                    return
                t0 = self._now_ms()
                code, out = self.run_raftctl("--query", key)
                t1 = self._now_ms()
                if code == 0 and "found=1" in out:
                    value = out.split("value=", 1)[1].strip() if "value=" in out else ""
                    with ops_lock:
                        ops.append(("R", value, t0 - base, t1 - base))
                time.sleep(0.01)

        threads = [threading.Thread(target=writer, daemon=True), threading.Thread(target=reader, daemon=True)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join(timeout=30)
        stop.set()

        with ops_lock:
            ordered = sorted(ops, key=lambda item: item[2])
        self.artifacts.mkdir(parents=True, exist_ok=True)
        history_path = self.artifacts / "lincheck-history.txt"
        lines = [f"{kind} {value if value else '~'} {int(start)} {int(end)}" for kind, value, start, end in ordered]
        history_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

        code, output = self.run_lincheck(history_path)
        linearizable = code == 0

        # 负例自检：一个不可能成立的历史（写完 v0 之后读到一个从未写过的值）。
        negative_path = self.artifacts / "lincheck-negative.txt"
        negative_path.write_text("W v0 0 100\nR never-written 200 300\n", encoding="utf-8")
        negative_code, negative_output = self.run_lincheck(negative_path)
        negative_ok = negative_code == 1

        ok = linearizable and negative_ok
        detail = (f"真实历史 {len(ordered)} ops → {'线性一致✓' if linearizable else '违例✗'}；"
                  f"负例自检 {'正确拒绝✓' if negative_ok else '失败✗'}")
        return self._set_action("linearizability", ok, detail,
                                {"ops": len(ordered), "linearizable": linearizable,
                                 "checker_output": output, "negative_output": negative_output,
                                 "negative_ok": negative_ok, "history_file": str(history_path)})

    # ---------- 网络故障注入 ----------

    def isolate(self, target: str) -> dict:
        if self.node_count < 2:
            return self._set_action("isolate", False, "单节点集群没有网络分区可演示")
        state = self.snapshot_state()
        if target == "leader":
            node = state["leader"]
        elif target == "follower":
            node = next((n["id"] for n in state["nodes"] if n["alive"] and n["role"] != 2), -1)
        else:
            node = int(target)
        if node < 0:
            return self._set_action("isolate", False, "找不到可隔离的节点")
        before_leader = state["leader"]
        t0 = time.time()
        code, out = self.run_raftctl("--isolate", str(node))
        iso_ms = (time.time() - t0) * 1000.0
        if code != 0:
            return self._set_action("isolate", False, f"隔离 node{node} 失败：{out}")
        self.faults[node] = True
        self.event("network", f"isolate node{node}（与所有节点双向丢包），用时 {iso_ms:.0f} ms")

        # 隔离 leader 后要等剩余多数派选出新 leader；隔离 follower 时 leader 应保持不变。
        deadline = time.time() + 6
        mid = self.snapshot_state()
        while time.time() < deadline:
            if target == "leader":
                if mid["leader"] >= 0 and mid["leader"] != node:
                    break
            else:
                if mid["leader"] >= 0:
                    break
            time.sleep(0.1)
            mid = self.snapshot_state()
        new_leader = mid["leader"]
        # 分区期间试写一条：剩余多数派存在时应该成功（用于证明“少数派被隔离不影响可用性”）。
        write_ok = False
        write_detail = ""
        if new_leader >= 0:
            code_w, out_w = self.run_raftctl("--propose", "partition-probe")
            write_ok = code_w == 0
            write_detail = out_w.splitlines()[-1] if out_w else ""

        ok = new_leader >= 0 and write_ok
        detail = (f"隔离 node{node}（原 leader=node{before_leader}）→ 当前 leader=node{new_leader}，"
                  f"分区期间写入{'成功' if write_ok else '失败'}；点“恢复网络”清除故障")
        return self._set_action("isolate", ok, detail,
                                {"isolated": node, "before_leader": before_leader,
                                 "new_leader": new_leader, "write_ok": write_ok,
                                 "write_detail": write_detail, "partition_ms": round(iso_ms, 1)})

    def heal_network(self) -> dict:
        heal_code, heal_out = self.run_raftctl("--heal-all")
        self.faults.clear()
        converged = False
        deadline = time.time() + 15
        while time.time() < deadline:
            st = self.snapshot_state()
            alive = [n for n in st["nodes"] if n["alive"]]
            if st["leader"] >= 0 and alive and all(n["log"] >= st["max_log"] for n in alive):
                converged = True
                break
            time.sleep(0.1)
        ok = heal_code == 0 and converged
        return self._set_action("heal", ok,
                                f"清除网络故障；收敛={converged}；{heal_out}",
                                {"converged": converged, "heal_output": heal_out})

    def start_action(self) -> dict:
        result = self.start_all()
        return self._set_action("start_cluster", result["ready"], f"集群就绪={result['ready']}", result)

    def reset_action(self) -> dict:
        self.halt_all()
        time.sleep(0.3)
        shutil.rmtree(self.data_root, ignore_errors=True)
        self._prepare_dirs()
        result = self.start_all()
        return self._set_action("reset", result["ready"], "清空数据目录并重启", result)

    def halt_action(self) -> dict:
        result = self.halt_all()
        exits = {k: (str(v) if v is not None else "timeout") for k, v in result["exits"].items()}
        return self._set_action("halt", result["graceful"], "所有节点 SIGTERM 退出",
                                {"exits": exits, "graceful": result["graceful"]})

    def handle_action(self, name: str, params: dict) -> dict:
        with self.action_lock:
            self.busy = True
            try:
                if name == "start":
                    return self.start_action()
                if name == "reset":
                    return self.reset_action()
                if name == "halt":
                    return self.halt_action()
                if name == "write":
                    return self.write_entries(int(params.get("count", self.args.write_count)))
                if name == "kill_leader":
                    return self.kill_leader(restart=bool(params.get("restart", True)))
                if name == "kill_node":
                    return self.kill_node(int(params["node"]))
                if name == "restart_node":
                    return self.restart_node(int(params["node"]))
                if name == "snapshot":
                    return self.wait_snapshot()
                if name == "query":
                    return self.query(str(params.get("key", "k0")))
                if name == "linearizability":
                    return self.linearizability_check()
                if name == "isolate_follower":
                    return self.isolate("follower")
                if name == "isolate_leader":
                    return self.isolate("leader")
                if name == "heal":
                    return self.heal_network()
                return self._set_action(name, False, f"未知动作: {name}")
            finally:
                self.busy = False

    # ---------- 报告 ----------

    def build_report(self) -> str:
        state = getattr(self, "final_state", None) or self.snapshot_state()
        lines = [
            "# BusTub 复制层演示报告",
            "",
            f"- 生成时间：{datetime.now().strftime('%Y-%m-%d %H:%M:%S')}",
            f"- 构建目录：`{self.build_dir}`",
            f"- 数据目录：`{self.data_root}`",
            f"- 配置：{self.node_count} 节点、KV 状态机、WAL 段 {self.args.segment_bytes} B、快照间隔 {self.args.snapshot_interval_ms} ms",
            "",
            "## 1. 最终集群状态",
            "",
            "| 节点 | 角色 | term | log | commit | applied | snapshot | WAL base | GC 次数 | WAL 字节 | WAL 段 | fsync 次数 | persist_errors |",
            "|---|---|---|---|---|---|---|---|---|---|---|---|---|",
        ]
        for n in state["nodes"]:
            lines.append(
                f"| node{n['id']} | {n['role_name']} | {n['term']} | {n['log']} | {n['commit']} | "
                f"{n['applied']} | {n['snapshot_index']} | {n['wal_base_index']} | {n['wal_compactions_total']} | "
                f"{n['wal_bytes']} | {n['wal_segments']} | {n['fsync_total']} | {n['persist_errors']} |"
            )
        lines += ["", f"- leader：node{state['leader']}，max_log={state['max_log']}，min_commit={state['min_commit']}"]
        if self.cpu_plan:
            lines += ["", "## 1.5 CPU 绑定（每个节点一个物理核）", "",
                      "| 节点 | 配置 CPU | 物理核 | 允许集合（taskset） | 最近运行 CPU（psr） |",
                      "|---|---|---|---|---|"]
            for n in state["nodes"]:
                lines.append(f"| node{n['id']} | {n.get('cpu_configured', '-')} | {n.get('cpu_core', '-')} | "
                             f"{n.get('cpu_allowed', [])} | {n.get('cpu_last', '-')} |")
            lines += ["", "> `cpu_configured/core` 来自 taskset 与 /sys topology；`允许集合` 是 "
                          "`taskset -pc <pid>` 读到的实际亲和性；`psr` 是采样时所在 CPU。"]
        lines += ["", "## 2. 场景与观测", "", "| 时间 | 动作 | 结果 |", "|---|---|---|"]
        for event in self.events:
            lines.append(f"| {event['t']} | {event['kind']} | {event['detail']} |")
        lines += ["", "## 3. 证据怎么读（每行对应一个真实功能）", "",
                  "| 观测 | 说明 | 对应的实现 |",
                  "|---|---|---|",
                  f"| 启动就绪 | {self.node_count} 个进程从空盘恢复、完成选举的时间 | `RecoverFromWal` + `StartElection`（两阶段 PreVote） |",
                  "| ACK N/N | 客户端拿到成功的条数；每一条都经过 fsync-before-ACK 与多数派提交 | `Propose` → `WalWriter` → `Apply` → `AdvanceCommitLocked` |",
                  "| snapshot_index / GC 次数 / 段数 | 自动快照把状态机序列化落盘，随后回收 WAL 整段 | `TakeSnapshot` → `SnapshotStore::Save` → `CompactWal` → `TruncateBefore` |",
                  "| kill -9 leader 后的新 leader | 崩溃后重新选主；重启节点追平日志 | `RaftLoop` + `StartElection` + `ReplicateOnce` |",
                  "| 线性一致读 k0 = v0 | leader 上的线性一致读（ReadIndex 简化版） | `Query` + `StateMachine::Query` |",
                  "| 一致性检查 | 并发写/读 k0 的历史 + 一个不可能成立的负例，交给 C++ `CheckLinearizable` 判定 | `linearizability.h`（单寄存器回溯检查器） |",
                  "| 隔离 follower / 隔离 leader | 双向丢包后：少数派是否影响写、leader 被隔离后是否重选、恢复后是否收敛 | `TcpTransport::SetNetworkFaults` + `ShouldDrop` + `RaftLoop`/`CheckQuorum` |",
                  "| SIGTERM 退出码 | 停机时先停 Raft/连接，再排空组提交，退出码 0 | `Shutdown` → `StopRaft` → `Stop` → `WalWriter::Stop` |",
                  "",
                  f"> 边界：这是单机演示环境（{self.node_count} 进程）；ReadIndex 为简化版、没有成员变更/mTLS；",
                  "> 数字只代表本次运行，受机器负载影响，报告里保留了动作时间与指标原值便于复核。"]
        pin_flag = " --pin-cpus" if self.cpu_plan else ""
        lines += ["", "## 4. 如何复现", "",
                  "```bash", f"bash scripts/linux/showcase.sh --scenario{pin_flag}", "```", "",
                  "实时控制台：", "", "```bash", f"bash scripts/linux/showcase.sh{pin_flag}", "```", "",
                  "然后在浏览器打开脚本打印的地址，可点击：写 N 条 / kill leader / 重启节点 / 观察快照 / "
                  "线性一致读 / 一致性检查 / 隔离 follower / 隔离 leader / 恢复网络 / 导出报告。"]
        return "\n".join(lines) + "\n"

    def run_scenario(self) -> int:
        print(f"[scenario] 启动 {self.node_count} 节点集群 ...")
        if self.cpu_plan:
            print("[scenario] CPU 绑定：" + "，".join(
                f"node{node}→cpu{info['cpu']}(core{info['core']})" for node, info in sorted(self.cpu_plan.items())))
        try:
            start = self.start_action()
            print("[scenario]", start["detail"])
            if not start["ok"]:
                return 1
            print(f"[scenario] 写入 {self.args.write_count} 条 ...")
            print("[scenario]", self.write_entries(self.args.write_count)["detail"])
            print("[scenario] 等待自动快照 + WAL 回收 ...")
            print("[scenario]", self.wait_snapshot()["detail"])
            print("[scenario] 线性一致性检查（并发写/读 + 负例自检）...")
            print("[scenario]", self.linearizability_check()["detail"])
            if self.node_count >= 3:
                print("[scenario] 网络分区：隔离 follower → 写入 → 恢复 ...")
                print("[scenario]", self.isolate("follower")["detail"])
                print("[scenario]", self.heal_network()["detail"])
                print("[scenario] 网络分区：隔离 leader → 重选 → 写入 → 恢复 ...")
                print("[scenario]", self.isolate("leader")["detail"])
                print("[scenario]", self.heal_network()["detail"])
            else:
                print("[scenario] 节点数 < 3，跳过网络分区（剩余节点不足 quorum，无法演示重选）")
            if self.node_count >= 2:
                print("[scenario] kill -9 leader → 重选 → 重启追平 ...")
                print("[scenario]", self.kill_leader(restart=True)["detail"])
            print("[scenario] 线性一致读 k0 ...")
            print("[scenario]", self.query("k0")["detail"])
            print("[scenario] SIGTERM 全部节点 ...")
            self.final_state = self.snapshot_state()
            halt = self.halt_action()
            print("[scenario]", halt["detail"], "graceful =", halt["ok"])
            if not halt["ok"]:
                print("[scenario] 警告：有节点未以 0 退出（详情与节点日志保留在报告/数据目录里）")
        finally:
            self.stop_poller.set()
            if any(proc.poll() is None for proc in self.procs.values()):
                self.halt_all()
        self.artifacts.mkdir(parents=True, exist_ok=True)
        report = self.build_report()
        (self.artifacts / "report.md").write_text(report, encoding="utf-8")
        (self.artifacts / "report.json").write_text(json.dumps(self.snapshot_state(), ensure_ascii=False, indent=2),
                                                    encoding="utf-8")
        print(f"[scenario] 报告已写入 {self.artifacts / 'report.md'}")
        return 0


class Handler(BaseHTTPRequestHandler):
    showcase: Showcase
    index_html: str = ""

    def log_message(self, fmt: str, *args) -> None:  # noqa: A003 - 静默访问日志
        return

    def _send(self, code: int, content_type: str, body: bytes) -> None:
        self.send_response(code)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(body)

    def json(self, data: dict, code: int = 200) -> None:
        self._send(code, "application/json; charset=utf-8",
                   json.dumps(data, ensure_ascii=False).encode("utf-8"))

    def do_GET(self) -> None:  # noqa: N802 - BaseHTTPRequestHandler 约定
        path = self.path.split("?", 1)[0]
        if path == "/":
            self._send(200, "text/html; charset=utf-8", Handler.index_html.encode("utf-8"))
        elif path == "/api/state":
            self.json(self.showcase.snapshot_state())
        elif path == "/api/report":
            report = self.showcase.build_report()
            self._send(200, "text/markdown; charset=utf-8", report.encode("utf-8"))
        elif path.startswith("/api/log/"):
            try:
                node = int(path.rsplit("/", 1)[1])
                text = self.showcase.logs[node].read_text(encoding="utf-8", errors="replace")
                self._send(200, "text/plain; charset=utf-8", "\n".join(text.splitlines()[-200:]).encode("utf-8"))
            except (ValueError, KeyError, OSError) as exc:
                self.json({"error": str(exc)}, 404)
        else:
            self._send(404, "text/plain; charset=utf-8", b"not found")

    def do_POST(self) -> None:  # noqa: N802
        if self.path.split("?", 1)[0] != "/api/action":
            self._send(404, "text/plain; charset=utf-8", b"not found")
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            payload = json.loads(self.rfile.read(length) or b"{}")
            result = self.showcase.handle_action(str(payload.get("action", "")), payload)
            self.json({"result": result, "state": self.showcase.snapshot_state()})
        except Exception as exc:  # noqa: BLE001 - 演示接口把错误返回给前端
            self.json({"error": f"{type(exc).__name__}: {exc}"}, 500)


def main() -> int:
    parser = argparse.ArgumentParser(description="BusTub replication live showcase")
    parser.add_argument("--build-dir", default="build-linux", help="包含 bin/replicationd 与 bin/raftctl 的构建目录")
    parser.add_argument("--data-root", default="artifacts/showcase/data", help="演示数据目录（放在仓库内，WSL 重启后 /tmp 会丢）")
    parser.add_argument("--artifacts", default="artifacts/showcase", help="报告输出目录")
    parser.add_argument("--port", type=int, default=0, help="HTTP 端口（0 = 自动选）")
    parser.add_argument("--nodes", type=int, default=3,
                        help="节点数（默认 3；支持 1/2/4/5/7…，quorum=⌊N/2⌋+1）")
    parser.add_argument("--write-count", type=int, default=40)
    parser.add_argument("--snapshot-interval-ms", type=int, default=1000)
    parser.add_argument("--segment-bytes", type=int, default=1024)
    parser.add_argument("--pin-cpus", action="store_true",
                        help="每个节点用 taskset 绑定到不同的物理核（需要 >=3 个可用 CPU）")
    parser.add_argument("--lease-read", action="store_true",
                        help="启用 leader lease 快速读（需要 bounded clock drift；默认关闭）")
    parser.add_argument("--scenario", action="store_true", help="无头跑完整剧本并生成报告")
    args = parser.parse_args()

    showcase = Showcase(args)
    if not showcase.replicationd.exists() or not showcase.raftctl.exists():
        print(f"找不到二进制：{showcase.replicationd} / {showcase.raftctl}", file=sys.stderr)
        print("请先构建：cmake --build build-linux -j", file=sys.stderr)
        return 2
    if not showcase.lincheck.exists():
        print(f"[showcase] 警告：找不到 {showcase.lincheck}，“一致性检查”会失败；"
              "可运行 cmake --build build-linux --target lincheck", file=sys.stderr)

    if args.scenario:
        return showcase.run_scenario()

    index = Path(__file__).with_name("index.html").read_text(encoding="utf-8")
    Handler.showcase = showcase
    Handler.index_html = index
    port = args.port or free_port()
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"[showcase] 控制台: http://127.0.0.1:{port}/  （{showcase.node_count} 节点，quorum={showcase.node_count // 2 + 1}）")
    print(f"[showcase] 数据目录: {showcase.data_root}")
    print("[showcase] 在页面上点击“启动集群”开始；Ctrl+C 退出（会先 SIGTERM 所有节点）")
    showcase.start_action()
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n[showcase] 正在停机 ...")
    finally:
        showcase.stop_poller.set()
        showcase.halt_all()
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
