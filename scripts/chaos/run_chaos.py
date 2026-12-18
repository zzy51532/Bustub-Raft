#!/usr/bin/env python3
"""Week-3 chaos orchestrator for the 3-process replicationd / bustub-replica cluster.

One run creates a real 3-node Raft cluster (three ``replicationd`` processes)
where every directed inter-node link is proxied by one ``net_proxy.py``
process (6 links: 0->1, 0->2, 1->0, 1->2, 2->0, 2->1).  A concurrent KV
workload produced by ``build-linux/bin/chaos-client`` runs against the node
ports; the recorded history (ok/failed/unknown write semantics) is checked
with ``lincheck`` (up to 256 operations).

Scenarios
---------
healthy      start -> wait /readyz + stable query-ready leader -> workload ->
             cluster convergence (all nodes reachable, one leader, same term,
             same log/commit, log == commit) -> lincheck -> report.
kill-leader  start -> paced workload -> after >= 10 successful writes SIGKILL
             the current leader -> workload keeps retrying on the new leader ->
             wait for the new leader, restart the old leader on the same data
             directories, wait for catch-up/convergence -> lincheck -> report.
             RTO is derived from the monotonic client history:
             end_ns(first successful write served by a node other than the old
             leader after the kill) - kill_ns.
kill-follower  SIGKILL a follower after >= 10 successful writes; the leader
              keeps its quorum (2/3) and serves the whole workload without
              unknown/failed ops; restart the follower, wait /readyz and
              convergence.
partition-follower  Cut a follower from both other nodes (all 4 directed links
              set to proxy reset); the majority {leader, other follower} keeps
              committing while the minority follower's commit index must not
              advance and its propose is rejected; heal -> converge.
isolate-leader  Cut the leader from both followers; it cannot commit or serve
              a linearizable read; the two followers elect a new leader and the
              client retries through it (unknown writes allowed, recorded as
              status=unknown); heal -> old leader catches up -> converge.
split-brain-1-vs-2  Generic 1|2 split: the minority may be the current leader
              or a follower (``--minority auto|leader|follower``; auto picks
              ``seed % 3``).  The minority side must never advance commit or
              accept a propose; the majority keeps serving; after heals all 3
              nodes converge and no term ever shows two leaders.
delay-jitter  Configure per-link ``delay_ms``/``jitter_ms`` on the proxies
              (mode stays pass), run the workload, require lincheck PASS and
              convergence, and verify proxy delay counters are non-zero.

Invariants asserted (failure keeps the work dir and logs, exit 1):
  * partition cut links show injected faults (fault_changes reset, rejected
    connections, zero forwarded bytes during the settled partition window);
  * minority commit/log stay frozen while partitioned; proposes to the
    minority are rejected (raftctl --propose exits non-zero);
  * an isolated old leader cannot return a successful linearizable read
    (raftctl --query exits non-zero);
  * no term ever has two leaders in polled status snapshots; commit indexes of
    every node are monotonic;
  * after healing all 3 nodes are reachable, have exactly one leader, the same
    term, identical log/commit and log == commit;
  * the client history is checked by lincheck (unknown writes may or may not
    take effect; failed writes are skipped; reads that failed are omitted).

Run directory & outputs
-----------------------
* Every run uses ``/tmp/chaos-<runid>`` (outside the repo; ``--work-root``
  changes the parent directory, e.g. ``--work-root /var/tmp`` when ext4 is
  wanted on a WSL whose /tmp is tmpfs) for WALs, hard state, snapshots and
  process logs.
* ``--out`` (default ``/tmp/chaos-runs/<runid>``) receives ``report.md``,
  ``report.json``, ``history.jsonl``, ``history.txt``, ``summary.json``,
  optional ``history.lincheck-*.txt``, ``proxy_state_final.json`` and a copy
  of all logs under ``logs/``.
* Failure keeps ``/tmp/chaos-<runid>`` and prints its path; success removes
  it (unless ``--keep-work``).  All child process groups are always stopped.
* Exit code 0 = ``RESULT: PASS``, 1 = ``RESULT: FAIL``, 2 = usage error.

Known checker limitation
------------------------
``lincheck`` (linearizability.h) accepts at most 256 operations per file
(extended in week 2 for ok/failed/unknown semantics and 256-op capacity).  For a
larger history (``--ops`` above ~256) the orchestrator records the direct
lincheck output ("history too large", exit 1 -- not a violation) and
additionally checks value-closed subsets of at most 256 ok ops that together
cover every successful operation (every read that returned a non-initial value
includes its source write).  This is sound as a necessary condition for
full-history linearizability, but it is not a complete decision procedure
above 256 operations and does not cover unknown/failed writes in the subsets.
"""

from __future__ import annotations

import argparse
import datetime
import hashlib
import json
import math
import os
import platform
import re
import shutil
import signal
import socket
import subprocess
import sys
import time
import traceback
import urllib.error
import urllib.request
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
PROXY_SCRIPT = HERE / "net_proxy.py"
NETNS_SCRIPT = HERE / "netns_netem.sh"
NODE_COUNT = 3
LINKS = [(0, 1), (0, 2), (1, 0), (1, 2), (2, 0), (2, 1)]
LINCHECK_MAX_OPS = 256
KILL_AFTER_OK_WRITES = 10
MIN_WRITE_SLOTS_FOR_KILL = 12
FAULT_AFTER_OK_WRITES = 5
MIN_WRITE_SLOTS_FOR_FAULT = 8
DELAY_JITTER_DEFAULT_MS = 25.0
SCENARIOS = (
    "healthy", "kill-leader", "kill-follower", "partition-follower",
    "isolate-leader", "split-brain-1-vs-2", "delay-jitter", "loss-reorder-dup", "dedup",
    "membership-reconfig",
)
PARTITION_SCENARIOS = ("partition-follower", "isolate-leader", "split-brain-1-vs-2")
SQL_SCENARIOS = ("healthy", "kill-leader", "kill-follower", "isolate-leader", "delay-jitter", "dedup")
NETNS_SCENARIOS = ("healthy", "kill-leader", "kill-follower", "delay-jitter", "loss-reorder-dup",
                   "partition-follower", "isolate-leader", "split-brain-1-vs-2")
SQL_DEFAULT_INITIAL = "init00000000"
SQL_DEDUP_REPLAY = 5
NETEM_DELAY_DEFAULT_MS = 100.0
NETEM_JITTER_DEFAULT_MS = 20.0
NETEM_LOSS_SPEC = ["delay", "10ms", "loss", "5%", "reorder", "10%", "duplicate", "1%"]
NETNS_PARTITION_ELECTION_TIMEOUT_MS = 3000
NETNS_PARTITION_HEARTBEAT_MS = 100
ROLE_LEADER = 2
OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


class Failure(Exception):
    def __init__(self, stage: str, reason: str) -> None:
        super().__init__(reason)
        self.stage = stage
        self.reason = reason


class SkipRun(Exception):
    """Environment does not support the requested backend (exit code 3, never PASS)."""

    def __init__(self, reason: str) -> None:
        super().__init__(reason)
        self.reason = reason


def iso_now() -> str:
    return datetime.datetime.now(datetime.timezone.utc).astimezone().isoformat(timespec="milliseconds")


def to_float(value, default: float = 0.0) -> float:
    try:
        return float(value)
    except (TypeError, ValueError):
        return default


def http_status(url: str, timeout: float = 1.5) -> int | None:
    request = urllib.request.Request(url, method="GET")
    try:
        with OPENER.open(request, timeout=timeout) as response:
            response.read()
            return int(response.status)
    except urllib.error.HTTPError as exc:
        code = exc.code
        exc.close()
        return int(code)
    except Exception:  # noqa: BLE001 - connection refused/timeout/etc.
        return None


def http_get_json(url: str, timeout: float = 1.5) -> tuple[int, dict]:
    request = urllib.request.Request(url, method="GET")
    try:
        with OPENER.open(request, timeout=timeout) as response:
            body = response.read().decode("utf-8", errors="replace")
            return int(response.status), json.loads(body or "{}")
    except urllib.error.HTTPError as exc:
        try:
            body = exc.read().decode("utf-8", errors="replace")
            try:
                return int(exc.code), json.loads(body or "{}")
            except json.JSONDecodeError:
                return int(exc.code), {"raw": body}
        finally:
            exc.close()


def http_post_json(url: str, payload: dict, timeout: float = 2.0) -> tuple[int, dict]:
    data = json.dumps(payload).encode("utf-8")
    request = urllib.request.Request(url, data=data, method="POST",
                                     headers={"Content-Type": "application/json"})
    try:
        with OPENER.open(request, timeout=timeout) as response:
            body = response.read().decode("utf-8", errors="replace")
            return int(response.status), json.loads(body or "{}")
    except urllib.error.HTTPError as exc:
        try:
            body = exc.read().decode("utf-8", errors="replace")
            try:
                return int(exc.code), json.loads(body or "{}")
            except json.JSONDecodeError:
                return int(exc.code), {"raw": body}
        finally:
            exc.close()


class Child:
    """A subprocess in its own session/process-group so the whole tree can be killed."""

    def __init__(self, name: str, cmd: list, log_path: Path) -> None:
        self.name = name
        self.cmd = [str(part) for part in cmd]
        self.log_path = Path(log_path)
        self.log_path.parent.mkdir(parents=True, exist_ok=True)
        self.log_fh = open(self.log_path, "ab", buffering=0)
        self.proc = subprocess.Popen(
            self.cmd,
            stdin=subprocess.DEVNULL,
            stdout=self.log_fh,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        self.pid = self.proc.pid

    def poll(self):
        return self.proc.poll()

    def alive(self) -> bool:
        return self.proc.poll() is None

    def wait(self, timeout=None):
        return self.proc.wait(timeout=timeout)

    def kill_sigkill(self):
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        return self.proc.wait(timeout=10.0)

    def stop(self) -> None:
        """SIGTERM the process group, then SIGKILL after 3 s; always reap."""
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            try:
                self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                try:
                    self.proc.wait(timeout=5.0)
                except subprocess.TimeoutExpired:
                    pass

    def close(self) -> None:
        try:
            self.log_fh.close()
        except OSError:
            pass


class RaftCtl:
    def __init__(self, binary: Path, ports: list[int]) -> None:
        self.binary = str(binary)
        self.ports = list(ports)

    def run(self, *args, timeout: float = 10.0) -> subprocess.CompletedProcess:
        cmd = [self.binary]
        for port in self.ports:
            cmd += ["--port", str(port)]
        cmd += [str(arg) for arg in args]
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)

    def run_on(self, port: int, *args, timeout: float = 10.0) -> subprocess.CompletedProcess:
        """Run raftctl against a single node port (direct RPC to that node only)."""
        cmd = [self.binary, "--port", str(port)] + [str(arg) for arg in args]
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)

    def query_on(self, port: int, key: str, timeout: float = 12.0) -> tuple[bool, str, int | None]:
        try:
            result = self.run_on(port, "--query", key, timeout=timeout)
        except subprocess.TimeoutExpired:
            return False, f"raftctl --port {port} --query {key} timed out after {timeout}s", None
        output = (result.stdout + result.stderr).strip().replace("\n", " | ")
        return result.returncode == 0, output, result.returncode

    def propose_on(self, port: int, payload: str, timeout: float = 12.0) -> tuple[bool, str, int | None]:
        try:
            result = self.run_on(port, "--propose", payload, timeout=timeout)
        except subprocess.TimeoutExpired:
            return False, f"raftctl --port {port} --propose timed out after {timeout}s", None
        output = (result.stdout + result.stderr).strip().replace("\n", " | ")
        return result.returncode == 0, output, result.returncode

    def leader(self) -> int | None:
        try:
            result = self.run("--leader", timeout=6.0)
        except subprocess.TimeoutExpired:
            return None
        if result.returncode != 0:
            return None
        lines = [line.strip() for line in result.stdout.splitlines() if line.strip()]
        if not lines:
            return None
        try:
            return int(lines[-1])
        except ValueError:
            return None

    def status(self) -> list[dict]:
        try:
            result = self.run("--status", timeout=10.0)
        except subprocess.TimeoutExpired:
            return [{"port": port, "reachable": False, "error": "raftctl --status timeout"} for port in self.ports]
        return parse_status(result.stdout, self.ports)

    def query(self, key: str) -> tuple[bool, str]:
        try:
            result = self.run("--query", key, timeout=10.0)
        except subprocess.TimeoutExpired:
            return False, "raftctl --query timeout"
        return result.returncode == 0, (result.stdout + result.stderr).strip()


class NetnsRaftCtl:
    """RaftCtl for nodes inside network namespaces.

    raftctl only dials 127.0.0.1, so each node is probed by running raftctl inside
    that node's namespace (`ip netns exec <ns> raftctl --port <port> ...`).  All
    nodes may reuse the same port, but run_chaos keeps distinct ports for parity
    with the proxy backend; per-node calls are merged into the same output shape
    as RaftCtl (status lines / leader port / first successful query).
    """

    def __init__(self, binary: Path, ports: list[int], namespaces: list[str], ip_bin: str = "ip") -> None:
        self.binary = str(binary)
        self.ports = list(ports)
        self.namespaces = list(namespaces)
        self.ip_bin = ip_bin

    def _cmd(self, index: int, *args) -> list[str]:
        return [self.ip_bin, "netns", "exec", self.namespaces[index], self.binary,
                "--port", str(self.ports[index]), *[str(arg) for arg in args]]

    def run_on(self, port: int, *args, timeout: float = 10.0) -> subprocess.CompletedProcess:
        index = self.ports.index(port)
        return subprocess.run(self._cmd(index, *args), capture_output=True, text=True, timeout=timeout)

    def query_on(self, port: int, key: str, timeout: float = 12.0) -> tuple[bool, str, int | None]:
        try:
            result = self.run_on(port, "--query", key, timeout=timeout)
        except subprocess.TimeoutExpired:
            return False, f"ip netns exec raftctl --port {port} --query {key} timed out after {timeout}s", None
        output = (result.stdout + result.stderr).strip().replace("\n", " | ")
        return result.returncode == 0, output, result.returncode

    def propose_on(self, port: int, payload: str, timeout: float = 12.0) -> tuple[bool, str, int | None]:
        try:
            result = self.run_on(port, "--propose", payload, timeout=timeout)
        except subprocess.TimeoutExpired:
            return False, f"ip netns exec raftctl --port {port} --propose timed out after {timeout}s", None
        output = (result.stdout + result.stderr).strip().replace("\n", " | ")
        return result.returncode == 0, output, result.returncode

    def leader(self) -> int | None:
        for index, port in enumerate(self.ports):
            try:
                result = subprocess.run(self._cmd(index, "--leader"), capture_output=True, text=True, timeout=6.0)
            except subprocess.TimeoutExpired:
                continue
            if result.returncode != 0:
                continue
            lines = [line.strip() for line in result.stdout.splitlines() if line.strip()]
            for line in reversed(lines):
                if line.isdigit() and int(line) in self.ports:
                    return int(line)
        return None

    def status(self) -> list[dict]:
        lines: list[str] = []
        for index, port in enumerate(self.ports):
            try:
                result = subprocess.run(self._cmd(index, "--status"), capture_output=True, text=True, timeout=10.0)
                node_lines = [line for line in result.stdout.splitlines() if line.strip()]
                if result.returncode == 0 and node_lines:
                    lines.extend(node_lines)
                else:
                    lines.append(f"{port} unreachable")
            except subprocess.TimeoutExpired:
                lines.append(f"{port} unreachable")
        return parse_status("\n".join(lines), self.ports)

    def query(self, key: str) -> tuple[bool, str]:
        last = "raftctl --query timeout"
        for port in self.ports:
            try:
                result = self.run_on(port, "--query", key, timeout=10.0)
            except subprocess.TimeoutExpired:
                last = f"raftctl --port {port} --query timeout"
                continue
            output = (result.stdout + result.stderr).strip()
            if result.returncode == 0:
                return True, output
            last = output or last
        return False, last


def parse_status(output: str, ports: list[int]) -> list[dict]:
    parsed: dict[int, dict] = {}
    for line in output.splitlines():
        parts = line.split()
        if len(parts) < 2:
            continue
        try:
            port = int(parts[0])
        except ValueError:
            continue
        if len(parts) == 2 and parts[1] == "unreachable":
            parsed[port] = {"port": port, "reachable": False}
            continue
        entry: dict = {"port": port, "reachable": True}
        for token in parts[1:]:
            if "=" not in token:
                continue
            key, value = token.split("=", 1)
            try:
                entry[key] = int(value)
            except ValueError:
                entry[key] = value
        parsed[port] = entry
    return [parsed.get(port, {"port": port, "reachable": False}) for port in ports]


def evaluate_convergence(statuses: list[dict], node_ports: list[int]) -> tuple[bool, list[str]]:
    reasons: list[str] = []
    if len(statuses) != len(node_ports):
        reasons.append(f"expected {len(node_ports)} node statuses, got {len(statuses)}")
        return False, reasons
    unreachable = [s["port"] for s in statuses if not s.get("reachable")]
    if unreachable:
        reasons.append(f"unreachable nodes: {unreachable}")
    reachable = [s for s in statuses if s.get("reachable")]
    leaders = [s["port"] for s in reachable if s.get("role") == 2]
    if len(leaders) != 1:
        reasons.append(f"expected exactly one leader (role=2), got {leaders}")
    terms = {s.get("term") for s in reachable}
    if len(terms) > 1:
        reasons.append(f"terms differ: {sorted(terms, key=str)}")
    log_commit = {(s.get("log"), s.get("commit")) for s in reachable}
    if len(log_commit) > 1:
        reasons.append(f"log/commit differ: {sorted(log_commit, key=str)}")
    for s in reachable:
        if s.get("log") != s.get("commit"):
            reasons.append(f"node {s['port']} log={s.get('log')} != commit={s.get('commit')}")
    if len(leaders) == 1:
        # raftctl --status prints `leader=<node id>` (ReplicaStats.leader_id), not a port.
        leader_id = node_ports.index(leaders[0]) if leaders[0] in node_ports else None
        for s in reachable:
            if leader_id is None or s.get("leader") != leader_id:
                reasons.append(f"node {s['port']} leader id={s.get('leader')} != leader node id {leader_id}")
    return not reasons, reasons


def read_jsonl(path: Path) -> list[dict]:
    ops: list[dict] = []
    if not path.exists():
        return ops
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as handle:
            for line in handle:
                line = line.strip()
                if not line:
                    continue
                try:
                    ops.append(json.loads(line))
                except json.JSONDecodeError:
                    break  # ignore a trailing partial line while the writer is active
    except OSError:
        return ops
    return ops


def compute_op_stats(ops: list[dict]) -> dict:
    stats = {
        "total": len(ops), "ok": 0, "failed": 0, "unknown": 0,
        "retries": 0, "ops_with_retries": 0, "max_attempts": 0,
        "writes_total": 0, "writes_ok": 0, "reads_total": 0, "reads_ok": 0,
        "writes_failed": 0, "writes_unknown": 0, "reads_failed": 0, "reads_unknown": 0,
    }
    for op in ops:
        status = op.get("status")
        if status in ("ok", "failed", "unknown"):
            stats[status] += 1
        try:
            attempts = int(op.get("attempts", 0))
        except (TypeError, ValueError):
            attempts = 0
        stats["retries"] += max(0, attempts - 1)
        if attempts > 1:
            stats["ops_with_retries"] += 1
        stats["max_attempts"] = max(stats["max_attempts"], attempts)
        if op.get("kind") == "write":
            stats["writes_total"] += 1
            if status == "ok":
                stats["writes_ok"] += 1
            elif status == "failed":
                stats["writes_failed"] += 1
            elif status == "unknown":
                stats["writes_unknown"] += 1
        elif op.get("kind") == "read":
            stats["reads_total"] += 1
            if status == "ok":
                stats["reads_ok"] += 1
            elif status == "failed":
                stats["reads_failed"] += 1
            elif status == "unknown":
                stats["reads_unknown"] += 1
    return stats


def parse_lincheck_output(text: str) -> dict[str, str]:
    """Extract numeric/linearizable fields from a lincheck result line (reason may contain spaces)."""
    fields: dict[str, str] = {}
    for key in ("linearizable", "ops", "unknown", "failed"):
        match = re.search(rf"(?:^|\s){key}=(\d+)(?:\s|$)", text)
        if match:
            fields[key] = match.group(1)
    return fields


def count_history_lines(path: Path) -> int:
    if not path.is_file():
        return 0
    count = 0
    with open(path, "r", encoding="utf-8", errors="replace") as handle:
        for line in handle:
            stripped = line.strip()
            if stripped and not stripped.startswith("#"):
                count += 1
    return count


def run_lincheck(binary: Path, file_path: Path, initial: str, timeout: float = 120.0) -> dict:
    cmd = [str(binary), "--file", str(file_path), "--initial", initial]
    try:
        result = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        return {"cmd": cmd, "exit_code": result.returncode,
                "stdout": result.stdout.strip(), "stderr": result.stderr.strip()}
    except subprocess.TimeoutExpired:
        return {"cmd": cmd, "exit_code": None, "stdout": "", "stderr": f"timed out after {timeout}s"}


def write_lincheck_file(path: Path, ops: list[dict], origin_ns: int, header: list[str]) -> None:
    ordered = sorted(ops, key=lambda op: (op["start_ns"], op["op_id"]))
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        for line in header:
            handle.write(f"# {line}\n")
        for op in ordered:
            kind = "W" if op.get("kind") == "write" else "R"
            value = op.get("value") if op.get("kind") == "write" else (op.get("value") or "")
            token = value if value not in (None, "") else "~"
            start_ms = max(0, (int(op["start_ns"]) - origin_ns) // 1000000)
            end_ms = max(0, (int(op["end_ns"]) - origin_ns) // 1000000)
            handle.write(f"{kind} {token} {start_ms} {end_ms}\n")


def chunked(items: list, size: int) -> list[list]:
    return [items[index:index + size] for index in range(0, len(items), size)]


def build_lincheck_plan(ok_ops: list[dict], out_dir: Path, origin_ns: int, initial: str) -> list[dict]:
    """Split >256-op histories into value-closed subsets of at most 256 ok ops."""
    total = len(ok_ops)
    writes = [op for op in ok_ops if op.get("kind") == "write"]
    reads = [op for op in ok_ops if op.get("kind") == "read"]
    source_by_value: dict[str, dict] = {}
    for op in writes:
        source_by_value.setdefault(op.get("value"), op)

    groups: list[tuple[str, list[dict]]] = []
    if len(writes) <= LINCHECK_MAX_OPS:
        cap = LINCHECK_MAX_OPS - len(writes)
        if cap > 0 and reads:
            chunks = chunked(reads, cap)
            for idx, chunk in enumerate(chunks, 1):
                groups.append((f"all {len(writes)} writes + read group {idx}/{len(chunks)}", writes + chunk))
        if len(writes) == LINCHECK_MAX_OPS:
            groups.append((f"all {len(writes)} writes", list(writes)))
            for read in reads:
                needed = [read]
                source = source_by_value.get(read.get("value"))
                if read.get("value") != initial and source is not None:
                    needed.append(source)
                groups.append((f"read op {read['op_id']} + its source write", needed))
    else:
        write_chunks = chunked(writes, LINCHECK_MAX_OPS)
        for idx, chunk in enumerate(write_chunks, 1):
            groups.append((f"write group {idx}/{len(write_chunks)}", chunk))
        for read in reads:
            needed = [read]
            source = source_by_value.get(read.get("value"))
            if read.get("value") != initial and source is not None:
                needed.append(source)
            groups.append((f"read op {read['op_id']} + its source write", needed))

    plan: list[dict] = []
    for idx, (description, ops_list) in enumerate(groups, 1):
        unique = list({op["op_id"]: op for op in ops_list}.values())
        name = f"history.lincheck-{idx:02d}.txt"
        ids = {op["op_id"] for op in unique}
        value_closed = True
        for op in unique:
            if op.get("kind") == "read" and op.get("value") != initial:
                source = source_by_value.get(op.get("value"))
                if source is None or source["op_id"] not in ids:
                    value_closed = False
        write_lincheck_file(
            out_dir / name, unique, origin_ns,
            [f"value-closed subset: {description}",
             f"derived from history.txt / history.jsonl ({total} successful ops > lincheck per-file limit {LINCHECK_MAX_OPS})"],
        )
        plan.append({"path": out_dir / name, "name": name, "ops_count": len(unique), "description": description,
                     "ops_list": unique, "value_closed": value_closed})
    return plan


def write_lincheck_checks(binary: Path, ok_ops: list[dict], out_dir: Path, origin_ns: int, initial: str) -> dict:
    """Run lincheck on history.txt and, if over the 256-op limit, on closed subsets of ok ops."""
    history_ops = count_history_lines(out_dir / "history.txt")
    result: dict = {
        "checker": str(binary),
        "initial": initial,
        "history_file": "history.txt",
        "successful_ops": len(ok_ops),
        "history_ops": history_ops,
        "max_ops_per_file": LINCHECK_MAX_OPS,
        "full_history": None,
        "runs": [],
        "verdict": "FAIL",
        "note": "",
    }
    full = run_lincheck(binary, out_dir / "history.txt", initial)
    full["file"] = "history.txt"
    full["ops"] = history_ops
    full["parsed"] = parse_lincheck_output(full["stdout"])
    full["ok"] = full["exit_code"] == 0 and "linearizable=1" in full["stdout"]
    full["size_limited"] = full["exit_code"] == 1 and "history too large" in (full["stdout"] + full["stderr"])
    result["full_history"] = full

    if history_ops <= LINCHECK_MAX_OPS:
        result["runs"] = [{
            "file": "history.txt", "ops": history_ops, "description": "full history (ok + failed/unknown write statuses)",
            "value_closed": True, "exit_code": full["exit_code"], "stdout": full["stdout"],
            "stderr": full["stderr"], "ok": full["ok"],
        }]
        result["covered_ops"] = len(ok_ops)
        result["coverage_complete"] = True
        result["verdict"] = "PASS" if full["ok"] else "FAIL"
        if full["ok"]:
            parsed = full["parsed"]
            result["note"] = (
                f"Full history ({history_ops} ops: {len(ok_ops)} ok, "
                f"{parsed.get('unknown', '0')} unknown, {parsed.get('failed', '0')} failed) fits lincheck's "
                f"{LINCHECK_MAX_OPS}-op limit and was checked directly."
            )
        else:
            result["note"] = "lincheck reported a violation/error on the full history (see full_history output)."
        return result

    plan = build_lincheck_plan(ok_ops, out_dir, origin_ns, initial)
    all_ok = True
    all_closed = True
    covered: set[int] = set()
    for item in plan:
        run = run_lincheck(binary, item["path"], initial)
        ok = run["exit_code"] == 0 and "linearizable=1" in run["stdout"]
        result["runs"].append({
            "file": item["name"], "ops": item["ops_count"], "description": item["description"],
            "value_closed": item["value_closed"], "exit_code": run["exit_code"],
            "stdout": run["stdout"], "stderr": run["stderr"], "ok": ok,
        })
        covered.update(op["op_id"] for op in item["ops_list"])
        all_ok = all_ok and ok
        all_closed = all_closed and item["value_closed"]
    all_ids = {op["op_id"] for op in ok_ops}
    coverage_complete = covered >= all_ids
    result["covered_ops"] = len(covered & all_ids)
    result["coverage_complete"] = coverage_complete
    result["subsets"] = len(plan)

    if full["ok"]:
        result["verdict"] = "PASS"
        result["note"] = "Full history passed lincheck directly."
    elif full["size_limited"] and all_ok and all_closed and coverage_complete:
        result["verdict"] = "PASS"
        result["note"] = (
            f"Full history has {history_ops} ops ({len(ok_ops)} ok), above lincheck's per-file limit of {LINCHECK_MAX_OPS}; "
            "running it directly returns exit 1 with 'history too large' (not a violation verdict). "
            f"Verified {len(plan)} value-closed subsets covering all {len(all_ids)} successful ops; every subset passed. "
            "Value-closure (each non-initial read includes its source write) makes each subset's linearizability "
            "a necessary condition for the full history, but this is not a complete decision procedure above 256 ops "
            "and subsets do not include failed/unknown writes."
        )
    else:
        result["verdict"] = "FAIL"
        if not full["ok"] and not full["size_limited"]:
            result["note"] = ("Full-history lincheck failed for a reason other than the 256-op size limit "
                              "(see full_history output).")
        elif not all_ok:
            result["note"] = "At least one value-closed subset failed lincheck (see runs)."
        elif not all_closed or not coverage_complete:
            result["note"] = "Subset coverage or value-closure was incomplete."
        else:
            result["note"] = "lincheck subset verification failed; see runs."
    return result


def resolve_build_dir(raw: str) -> Path:
    path = Path(raw)
    if path.is_absolute():
        return path
    candidate = (Path.cwd() / path).resolve()
    if candidate.exists():
        return candidate
    fallback = (REPO_ROOT / path).resolve()
    return fallback if fallback.exists() else candidate


def git_sha() -> str:
    try:
        result = subprocess.run(["git", "rev-parse", "HEAD"], cwd=str(REPO_ROOT), capture_output=True, text=True, timeout=10)
        if result.returncode == 0:
            return result.stdout.strip()
    except Exception:  # noqa: BLE001
        pass
    return "unknown"


def env_uname() -> str:
    try:
        return " ".join(os.uname())
    except Exception:  # noqa: BLE001
        return platform.platform()


def filesystem_type(path: Path) -> dict:
    """Best-effort filesystem type/mount point for `path` (parses /proc/mounts)."""
    try:
        target = os.path.realpath(str(path))
        best_mount = ""
        best_type = "unknown"
        with open("/proc/mounts", "r", encoding="utf-8", errors="replace") as handle:
            for line in handle:
                parts = line.split()
                if len(parts) < 3:
                    continue
                mount_point = parts[1].replace("\\040", " ")
                if (target == mount_point or target.startswith(mount_point.rstrip("/") + "/")) and \
                        len(mount_point) > len(best_mount):
                    best_mount = mount_point
                    best_type = parts[2]
        return {"type": best_type, "mount": best_mount or "unknown"}
    except OSError as exc:
        return {"type": "unknown", "mount": f"error: {exc}"}


class Orchestrator:
    def __init__(self, args, run_id: str, work_dir: Path, out_dir: Path, build_dir: Path) -> None:
        self.args = args
        self.run_id = run_id
        self.work_dir = work_dir
        self.out_dir = out_dir
        self.build_dir = build_dir
        self.bins = {name: build_dir / "bin" / name
                     for name in ("replicationd", "bustub-replica", "raftctl", "lincheck", "chaos-client")}
        self.network = args.network
        self.backend = args.backend
        self.initial = args.initial
        if self.backend == "sql" and args.scenario != "dedup" and not self.initial:
            self.initial = SQL_DEFAULT_INITIAL
        self.ip_bin = shutil.which("ip") or "ip"
        self.tc_bin = shutil.which("tc") or "tc"
        self.netns: dict = {}
        self.netns_nodes: list[dict] = []
        self.netns_active = False
        self.netns_log_path = work_dir / "logs" / "netns_netem.log"
        self.netns_timing_path: Path | None = None
        self.used_ports: set[int] = set()
        self.children: list[Child] = []
        self.proxies: dict[tuple[int, int], dict] = {}
        self.nodes: dict[int, dict] = {}
        self.client: Child | None = None
        self.ctl: RaftCtl | None = None
        self.ports: dict = {}
        self.proxy_states: dict = {}
        self.kill_ns: int | None = None
        self.new_leader_port: int | None = None
        self.new_leader_observed_ns: int | None = None
        self.new_leader_ready_ns: int | None = None
        self.leader_terms: dict[int, set[int]] = {}
        self.commit_max: dict[int, int] = {}
        self.commit_violations: list[dict] = []
        self._mono_start = time.monotonic()
        self._wall_start = iso_now()
        self.report: dict = {
            "report_version": 2,
            "result": "FAIL",
            "failure": None,
            "scenario": args.scenario,
            "network": args.network,
            "backend": args.backend,
            "run_id": run_id,
            "seed": args.seed,
            "started_at": self._wall_start,
            "git_sha": git_sha(),
            "environment": {"uname": env_uname(), "platform": platform.platform(),
                            "python": sys.version.split()[0], "hostname": socket.gethostname(),
                            "work_fs": filesystem_type(work_dir), "out_fs": filesystem_type(out_dir)},
            "config": {
                "scenario": args.scenario, "seed": args.seed, "writers": args.writers,
                "readers": 0 if args.scenario == "dedup" else args.readers,
                "ops": args.ops, "initial": self.initial, "key": "k", "keep_work": args.keep_work,
                "network": args.network, "backend": args.backend,
                "sql_workload": ("dedup" if args.scenario == "dedup" else ("register" if args.backend == "sql" else None)),
                "op_delay_ms": self._op_delay_ms(), "client_timeout_ms": self._client_timeout_ms(),
                "kill_after_ok_writes": KILL_AFTER_OK_WRITES
                                        if args.scenario in ("kill-leader", "dedup") else None,
                "fault_after_ok_writes": (FAULT_AFTER_OK_WRITES
                                          if args.scenario in ("kill-follower",) + PARTITION_SCENARIOS else None),
                "delay_ms": self._delay_ms() if args.scenario == "delay-jitter" else None,
                "jitter_ms": self._jitter_ms() if args.scenario == "delay-jitter" else None,
                "minority": args.minority if args.scenario == "split-brain-1-vs-2" else None,
                "value_pattern": "c<writer>-<seq>",
            },
            "work_dir": str(work_dir),
            "out_dir": str(out_dir),
            "build_dir": str(build_dir),
            "ports": {},
            "pids": {"nodes": [], "proxies": [], "chaos_client": None},
            "timeline": [],
            "checks": {},
            "operations": None,
            "lincheck": None,
            "fault": None,
            "convergence": None,
            "proxy_state_final": None,
            "artifacts": {},
            "limitations": [],
            "cleanup_warnings": [],
        }

    # ---- argument-derived knobs -------------------------------------------------
    def _op_delay_ms(self) -> int:
        if self.args.op_delay_ms is not None:
            return int(self.args.op_delay_ms)
        if self.args.scenario == "membership-reconfig":
            return 150
        if self.args.scenario == "delay-jitter":
            return 30
        if self.args.scenario == "healthy":
            return 0
        return 50

    def _client_timeout_ms(self) -> int:
        if self.args.timeout_ms is not None:
            return int(self.args.timeout_ms)
        if self.args.scenario == "membership-reconfig":
            return 20000
        if self.args.scenario in ("isolate-leader", "split-brain-1-vs-2", "delay-jitter",
                                  "loss-reorder-dup", "dedup"):
            return 15000
        if self.args.scenario in ("kill-leader", "kill-follower", "partition-follower"):
            return 8000
        return 5000

    def _delay_ms(self) -> float:
        if self.args.delay_ms is not None:
            return float(self.args.delay_ms)
        if self.network == "netns" and self.args.scenario == "delay-jitter":
            return NETEM_DELAY_DEFAULT_MS
        return DELAY_JITTER_DEFAULT_MS

    def _jitter_ms(self) -> float:
        if self.args.jitter_ms is not None:
            return float(self.args.jitter_ms)
        if self.network == "netns" and self.args.scenario == "delay-jitter":
            return NETEM_JITTER_DEFAULT_MS
        return DELAY_JITTER_DEFAULT_MS

    # ---- small helpers ----------------------------------------------------------
    def event(self, name: str, **fields) -> None:
        entry = {"event": name, "t_wall": iso_now(), "t_mono_ns": time.monotonic_ns()}
        entry.update(fields)
        self.report["timeline"].append(entry)

    def alloc_port(self, label: str) -> int:
        for _ in range(1000):
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            try:
                sock.bind(("127.0.0.1", 0))
                port = sock.getsockname()[1]
            finally:
                sock.close()
            if port not in self.used_ports:
                self.used_ports.add(port)
                return port
        raise Failure("ports", f"could not allocate a unique port for {label}")

    def require(self, condition: bool, stage: str, message: str) -> None:
        if not condition:
            raise Failure(stage, message)

    # ---- proxy control / status observation helpers ----------------------------
    def post_proxy_fault(self, link: tuple[int, int], payload: dict) -> dict:
        info = self.proxies[link]
        url = f"http://127.0.0.1:{info['control']}/fault"
        status, body = http_post_json(url, payload)
        self.require(status == 200 and body.get("ok") is True, "proxy_fault",
                     f"POST /fault on link {info['link']} with {payload} returned HTTP {status}: {body}")
        return body

    def proxy_state(self, link: tuple[int, int]) -> dict:
        info = self.proxies[link]
        status, body = http_get_json(f"http://127.0.0.1:{info['control']}/state")
        self.require(status == 200, "proxy_state", f"GET /state on link {info['link']} returned HTTP {status}")
        return body

    def all_proxy_states(self) -> dict[str, dict]:
        return {self.proxies[link]["link"]: self.proxy_state(link) for link in LINKS}

    @staticmethod
    def partition_links(node: int) -> list[tuple[int, int]]:
        """All 4 directed links crossing the cut {node} | {other two nodes}."""
        return [(i, j) for (i, j) in LINKS if (i == node) != (j == node)]

    def _observe_statuses(self, statuses: list[dict]) -> None:
        """Record leaders per term and per-node commit monotonicity from a status poll."""
        node_ports = self.ports.get("nodes", [])
        for st in statuses:
            if not st.get("reachable") or st.get("port") not in node_ports:
                continue
            node = node_ports.index(st["port"])
            term = st.get("term")
            if st.get("role") == ROLE_LEADER and isinstance(term, int):
                self.leader_terms.setdefault(term, set()).add(node)
            commit = st.get("commit")
            if isinstance(commit, int):
                previous = self.commit_max.get(node)
                if previous is not None and commit < previous:
                    self.commit_violations.append({
                        "node": node, "previous_commit": previous, "commit": commit,
                        "t_mono_ns": time.monotonic_ns(),
                    })
                self.commit_max[node] = commit if previous is None else max(previous, commit)

    def _poll_statuses_tracked(self) -> list[dict]:
        assert self.ctl is not None
        statuses = self.ctl.status()
        self._observe_statuses(statuses)
        return statuses

    def _status_of(self, statuses: list[dict], node: int) -> dict:
        port = self.ports["nodes"][node]
        for st in statuses:
            if st.get("port") == port:
                return st
        return {"port": port, "reachable": False}

    def _check_invariants(self, stage: str = "invariant") -> None:
        violations = [{"term": term, "leaders": sorted(nodes)}
                      for term, nodes in sorted(self.leader_terms.items()) if len(nodes) > 1]
        observed = {str(term): sorted(nodes) for term, nodes in sorted(self.leader_terms.items())}
        single_ok = not violations
        commit_ok = not self.commit_violations
        self.report["leader_observations"] = {"by_term": observed, "violations": violations}
        self.report["checks"]["single_leader_per_term"] = {
            "ok": single_ok,
            "detail": (f"leaders observed by term {observed}; no term had two leaders" if single_ok
                       else f"two leaders observed in the same term: {violations}"),
        }
        self.report["checks"]["commit_monotonic"] = {
            "ok": commit_ok,
            "detail": ("every node's commit index was non-decreasing across polls" if commit_ok
                       else f"commit index went backwards: {self.commit_violations}"),
        }
        if not single_ok:
            raise Failure(stage, f"two leaders observed in the same term: {violations}")
        if not commit_ok:
            raise Failure(stage, f"commit index went backwards: {self.commit_violations}")

    def add_limitations(self) -> None:
        work_fs = self.report["environment"].get("work_fs", {})
        fs_note = ""
        if work_fs.get("type") == "tmpfs":
            fs_note = (
                f" Environment note: the run/work dir is on `{work_fs.get('type')}` (mount `{work_fs.get('mount')}`) "
                "in this WSL instance, not ext4, because systemd mounts tmpfs on /tmp; such files disappear when the "
                "WSL VM stops. Use --work-root /var/tmp (ext4 on '/') to keep work dirs on ext4, and copy --out "
                "elsewhere if it must survive a WSL restart."
            )
        notes = [
            "Week-3 scope: three real processes (replicationd for KV or bustub-replica for SQL), a concurrent "
            "workload, kernel-level netem faults under --network netns / per-link userspace TCP proxies under "
            "--network proxy, and linearizability checking with ok/failed/unknown semantics up to 256 ops per file. "
            "No core Raft/replicationd/bustub-replica source changes were made for week 3.",
            "chaos-client --timeout-ms is a per-operation retry deadline checked around RPC attempts; an "
            "in-flight RPC cannot be preempted and is bounded by TcpTransport's built-in socket timeout (~3 s).",
            "history.txt: writes are always written (4 columns when ok, plus status column failed or unknown); reads "
            "are written only when ok (failed/unknown reads have no observed value and stay only in history.jsonl). "
            "Unknown writes are branched by lincheck (may take effect or not); failed writes are skipped. Under no "
            "faults history.txt is the old 4-column format byte-for-byte.",
            "lincheck (src/include/replication/linearizability.h) accepts at most 256 ops per file. When the "
            "history exceeds 256 ops, the direct lincheck run reports 'history too large' (exit 1, not a violation); "
            "the orchestrator additionally verifies value-closed subsets <= 256 ok ops covering every successful op. "
            "That is a necessary condition for full-history linearizability, not a complete check above 256 ops, "
            "and the subsets do not include failed/unknown writes.",
            "Linux/WSL only (signals, network namespaces, Python 3 stdlib); Windows is not supported. Default Raft "
            "timing (heartbeat 50 ms, election timeout 300 ms) is used; no tuned performance claims.",
            "RTO is measured from the workload client's monotonic history as end_ns(first successful write served "
            "by a node in the majority after the cut/kill) - kill_ns/cut_ns; client timestamps use CLOCK_MONOTONIC "
            "and are comparable to Python time.monotonic_ns() on Linux. With retries, RTO includes client retry "
            "backoff and leader rediscovery, not just election time.",
        ]
        if self.backend == "sql":
            notes.append(
                "SQL backend: three `bustub-replica` processes with real TCP and one proxy per directed link. "
                "A SQL register write is `UPDATE kv SET v='<value>' WHERE k=1` and a read is "
                "`SELECT v FROM kv WHERE k=1`; each logical op has one unique (client_id, request_id) reused on "
                "retries. The register workload requires a fixed-width initial value (default '"
                f"{SQL_DEFAULT_INITIAL}') because BusTub's in-place UPDATE rejects tuple size changes "
                "('Tuple size mismatch'), which fences the replica. Single-row table, autocommit statements only; "
                "multi-row/multi-statement transactions are out of scope."
            )
            if self.args.scenario == "dedup":
                notes.append(
                    "SQL dedup workload: `INSERT INTO dedup VALUES (<request_id>, 'd<op_id>')`; the unique "
                    "request_id is the primary key, so a duplicate execution would fail the INSERT (and fence the "
                    "node). Retries reuse (client_id, request_id, sql); the server dedup cache (per client, window "
                    "4096) returns the cached result instead of executing again. Verification is the final "
                    "`SELECT COUNT(*) FROM dedup` plus explicit replays (`--sql-replay`) of already successful "
                    "requests; lincheck is not applicable to a grow-only set-count workload."
                )
            notes.append(
                "SQL backend is supported only with --network proxy: bustub-replica's CLI takes peer ports only "
                "and dials 127.0.0.1. SQL scenarios covered are healthy, kill-leader, kill-follower, "
                "isolate-leader, delay-jitter and dedup."
            )
        if self.network == "netns":
            notes.extend([
                "netns backend (kernel level): three network namespaces c<tag>n0..2 connected by veth pairs to a "
                "Linux bridge b<tag>; node IPs 10.10.0.1..3/24, host bridge IP 10.10.0.254/24. Nodes run via "
                "`ip netns exec <ns> replicationd --bind 0.0.0.0 ...` and are reached by the host client at "
                "10.10.0.<i+1>; all netns/tc operations run through scripts/chaos/netns_netem.sh as root.",
                "netem delay/loss/reorder/duplicate is applied on each node's namespace-side veth egress (all "
                "three nodes), so every packet a node sends (inter-node Raft traffic and replies to the host) "
                "passes the kernel qdisc. tc counters (packets/bytes/drops) are captured before/after; netem does "
                "not expose per-packet delay/reorder/duplicate counters in tc -s, so those are evidenced by the "
                "installed qdisc options plus the workload/lincheck/convergence results.",
                "netns partition uses no iptables/nft (not installed on this WSL image): a prio qdisc on the "
                "isolated node's namespace-side veth sends packets destined to the other two node IPs into a "
                "netem loss 100% band via u32 filters, and a second prio qdisc on its host-side veth sends packets "
                "whose source is one of the other two node IPs into loss 100%. Host<->node management traffic "
                "(client, metrics, raftctl via in-namespace loopback) keeps its default prio band and remains "
                "observable, mirroring the proxy backend where proxies only sit between nodes.",
                "netns partition scenarios start replicationd with a `--config` file setting election_timeout_ms="
                f"{NETNS_PARTITION_ELECTION_TIMEOUT_MS} and heartbeat_ms={NETNS_PARTITION_HEARTBEAT_MS} instead of the "
                "defaults (300/50 ms): a tc blackhole keeps TCP connections open, so each Raft RPC round waits "
                "serially up to kAppendTimeoutMs (500 ms) on the isolated peer; with the 300 ms default election "
                "timeout the two majority nodes keep timing out and re-electing. The fault itself and all assertions "
                "are unchanged; healthy/delay/loss-reorder-dup netns scenarios use the default timing.",
                "netns runs require root (uid 0) and CAP_NET_ADMIN/CAP_SYS_ADMIN plus iproute2 tc netem/prio/u32; "
                "when the environment lacks them the orchestrator writes a SKIP report and exits 3 (never PASS). "
                "Bridge subnet 10.10.0.0/24 is fixed and one lab per tag is assumed; no multi-group or container "
                "orchestration is attempted.",
            ])
        else:
            notes.extend([
                "Partitions are injected with proxy mode=reset on every directed link crossing the cut: existing "
                "TCP connections are closed with RST and new connections are accepted-then-RST (rejected_connections "
                "and connections counters grow, forwarded bytes stay frozen). Blackhole is also implemented (drops "
                "forward bytes keeping sockets open) but partition scenarios use reset for fast, deterministic "
                "failure detection.",
                "net_proxy delay_ms/jitter_ms sleep in each connection/direction pump thread, so ordering within a "
                "direction is preserved (byte stream never corrupted); jitter varies timing across directions/links. "
                "No random byte loss/corruption is implemented (a real partition is modelled by reset/blackhole).",
                "All 6 directed-link proxies run for the whole scenario. Raft is leader-driven, so a follower->leader "
                "proxy shows zero bytes while that node is a follower and only carries traffic when that node "
                "becomes a candidate/leader or sends a reply on its own outbound connection.",
            ])
        self.report["limitations"] = notes
        if fs_note:
            self.report["limitations"].append(fs_note.strip())

    # ---- prepare -----------------------------------------------------------------
    def prepare(self) -> None:
        if self.args.scenario == "membership-reconfig":
            import membership_reconfig
            membership_reconfig.prepare_membership(self, globals())
            return
        self.work_dir.mkdir(parents=True, exist_ok=False)
        self.out_dir.mkdir(parents=True, exist_ok=True)
        # Remove stale artifacts of a previous run that targeted the same --out dir.
        for pattern in ("history.jsonl", "history.txt", "summary.json", "history*.txt", "history.jsonl.tmp",
                        "history.txt.tmp", "proxy_state_final.json", "netns_state_final.json", "verification.json",
                        "report.md", "report.json"):
            for stale in self.out_dir.glob(pattern):
                try:
                    if stale.is_file():
                        stale.unlink()
                except OSError:
                    pass
        stale_logs = self.out_dir / "logs"
        if stale_logs.is_dir():
            shutil.rmtree(stale_logs, ignore_errors=True)
        (self.work_dir / "logs").mkdir(parents=True, exist_ok=True)
        self.event("run_started", scenario=self.args.scenario, work_dir=str(self.work_dir), out_dir=str(self.out_dir))

        required = ["bustub-replica" if self.backend == "sql" else "replicationd", "raftctl", "lincheck", "chaos-client"]
        missing = [str(self.bins[name]) for name in required
                   if not self.bins[name].is_file() or not os.access(self.bins[name], os.X_OK)]
        self.require(not missing, "preflight",
                     f"missing required binaries (build them first): {missing}; build_dir={self.build_dir}")
        if self.network == "netns":
            self._prepare_netns()
            return
        self.require(PROXY_SCRIPT.is_file(), "preflight", f"missing proxy script: {PROXY_SCRIPT}")

        node_ports = [self.alloc_port(f"node{i}") for i in range(NODE_COUNT)]
        metrics_ports = [self.alloc_port(f"metrics{i}") for i in range(NODE_COUNT)]
        proxy_listen = {link: self.alloc_port(f"proxy-listen-{link[0]}->{link[1]}") for link in LINKS}
        proxy_control = {link: self.alloc_port(f"proxy-control-{link[0]}->{link[1]}") for link in LINKS}
        self.ports = {"nodes": node_ports, "metrics": metrics_ports,
                      "proxy_listen": proxy_listen, "proxy_control": proxy_control}
        self.report["ports"] = {
            "nodes": node_ports,
            "metrics": metrics_ports,
            "proxies": [
                {"link": f"{i}->{j}", "listen": proxy_listen[(i, j)], "control": proxy_control[(i, j)],
                 "upstream": node_ports[j]} for (i, j) in LINKS
            ],
        }
        self.ctl = RaftCtl(self.bins["raftctl"], node_ports)
        self.add_limitations()
        self.event("ports_allocated", nodes=node_ports, metrics=metrics_ports,
                   proxy_listen={f"{i}->{j}": proxy_listen[(i, j)] for (i, j) in LINKS},
                   proxy_control={f"{i}->{j}": proxy_control[(i, j)] for (i, j) in LINKS})

        # 1) start all 6 proxies first
        logs = self.work_dir / "logs"
        for (i, j) in LINKS:
            link = f"{i}->{j}"
            cmd = [sys.executable, str(PROXY_SCRIPT),
                   "--listen", f"127.0.0.1:{proxy_listen[(i, j)]}",
                   "--upstream", f"127.0.0.1:{node_ports[j]}",
                   "--control-port", str(proxy_control[(i, j)]),
                   "--link", link]
            child = Child(f"proxy-{i}to{j}", cmd, logs / f"proxy_{i}to{j}.log")
            self.children.append(child)
            info = {"link": link, "pid": child.pid, "child": child, "listen": proxy_listen[(i, j)],
                    "control": proxy_control[(i, j)], "upstream": node_ports[j],
                    "log": f"logs/proxy_{i}to{j}.log", "cmd": cmd}
            self.proxies[(i, j)] = info
            self.report["pids"]["proxies"].append(
                {"link": link, "pid": child.pid, "listen": proxy_listen[(i, j)], "control": proxy_control[(i, j)],
                 "upstream": node_ports[j], "log": info["log"]})
        for (i, j) in LINKS:
            info = self.proxies[(i, j)]
            deadline = time.monotonic() + 10.0
            ready = False
            while time.monotonic() < deadline:
                self.require(info["child"].alive(), "proxy_start",
                             f"proxy {info['link']} exited early (code {info['child'].poll()}); log={info['child'].log_path}")
                try:
                    status, body = http_get_json(f"http://127.0.0.1:{info['control']}/state", timeout=1.0)
                    if status == 200 and body.get("mode") == "pass":
                        ready = True
                        break
                except OSError:
                    pass
                time.sleep(0.03)
            self.require(ready, "proxy_start",
                         f"proxy {info['link']} control API not ready on port {info['control']}; log={info['child'].log_path}")
        self.event("proxies_started", count=len(LINKS))
        self.report["checks"]["proxies_started"] = {"ok": True, "detail": f"{len(LINKS)} proxies answering /state in pass mode"}

        # 2) start the 3 nodes through the proxies
        for i in range(NODE_COUNT):
            (self.work_dir / f"node{i}" / "wal").mkdir(parents=True, exist_ok=True)
            (self.work_dir / f"node{i}" / "snap").mkdir(parents=True, exist_ok=True)
            (self.work_dir / f"node{i}" / "raft").mkdir(parents=True, exist_ok=True)
            cmd = self._node_cmd(i)
            child = Child(f"node{i}", cmd, logs / f"node{i}.log")
            self.children.append(child)
            self.nodes[i] = {"child": child, "cmd": cmd, "pids": [child.pid], "log": f"logs/node{i}.log",
                             "port": node_ports[i], "metrics_port": metrics_ports[i],
                             "peers": cmd[cmd.index("--peers") + 1]}
            self.report["pids"]["nodes"].append(
                {"id": i, "pid": child.pid, "pids": [child.pid], "port": node_ports[i],
                 "metrics_port": metrics_ports[i], "peers": self.nodes[i]["peers"], "log": self.nodes[i]["log"]})
            self.event("node_started", node=i, pid=child.pid, port=node_ports[i], metrics_port=metrics_ports[i])
            time.sleep(0.02)

        # 3) wait /readyz == 200 on all 3 nodes
        t0 = time.monotonic()
        deadline = time.monotonic() + 30.0
        last_codes: dict[str, int | None] = {}
        while True:
            all_ok = True
            for i in range(NODE_COUNT):
                code = http_status(self._node_http(i, "/readyz"))
                last_codes[str(metrics_ports[i])] = code
                if code != 200:
                    all_ok = False
                node = self.nodes[i]["child"]
                if not node.alive():
                    raise Failure("readyz", f"node {i} exited before becoming ready (code {node.poll()}); log={node.log_path}")
            if all_ok:
                break
            if time.monotonic() >= deadline:
                raise Failure("readyz", f"/readyz not 200 on all nodes within 30s: {last_codes}; logs={logs}")
            time.sleep(0.1)
        ready_elapsed_ms = round((time.monotonic() - t0) * 1000, 1)
        self.report["checks"]["readyz"] = {"ok": True, "detail": f"3/3 nodes returned HTTP 200 within {ready_elapsed_ms} ms",
                                           "codes": last_codes, "elapsed_ms": ready_elapsed_ms}
        self.event("readyz_ok", codes=last_codes)

        # 4) wait for a stable, query-ready leader (implies no-op committed in current term)
        t0 = time.monotonic()
        leader_port = self._wait_stable_leader(timeout_s=25.0, settle_s=0.5)
        stable_ms = round((time.monotonic() - t0) * 1000, 1)
        leader_id = node_ports.index(leader_port)
        self.report["checks"]["leader_stable"] = {
            "ok": True, "leader_port": leader_port, "leader_id": leader_id,
            "detail": f"leader port {leader_port} (node {leader_id}) query-ready and unchanged for >= 0.5 s; observed in {stable_ms} ms",
            "elapsed_ms": stable_ms,
        }
        self.event("leader_stable", node=leader_id, port=leader_port, elapsed_ms=stable_ms)

    # ---- netns backend -----------------------------------------------------------
    def _netns_log(self, text: str) -> None:
        try:
            self.netns_log_path.parent.mkdir(parents=True, exist_ok=True)
            with open(self.netns_log_path, "a", encoding="utf-8", newline="\n") as handle:
                handle.write(text)
                if not text.endswith("\n"):
                    handle.write("\n")
        except OSError:
            pass

    def _netns_call(self, *args, timeout: float = 90.0) -> subprocess.CompletedProcess:
        cmd = [str(NETNS_SCRIPT), *[str(arg) for arg in args]]
        self._netns_log("$ " + " ".join(cmd))
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            self._netns_log(f"TIMEOUT after {timeout}s: {exc}")
            raise Failure("netns", f"netns_netem.sh {' '.join(map(str, args))} timed out after {timeout}s") from exc
        if proc.stdout.strip():
            self._netns_log(proc.stdout.rstrip())
        if proc.stderr.strip():
            self._netns_log("[stderr] " + proc.stderr.rstrip())
        self._netns_log(f"[exit {proc.returncode}]")
        return proc

    def _netns_dump(self) -> dict:
        proc = self._netns_call("dump", self.netns["tag"], timeout=30.0)
        self.require(proc.returncode == 0, "netns_dump",
                     f"netns_netem.sh dump failed rc={proc.returncode}: {proc.stderr.strip()}")
        try:
            return json.loads(proc.stdout)
        except json.JSONDecodeError as exc:
            raise Failure("netns_dump", f"invalid JSON from netns_netem.sh dump: {exc}; stdout={proc.stdout[:300]!r}")

    def _node_http(self, i: int, path: str) -> str:
        port = self.ports["metrics"][i]
        host = self.ports["hosts"][i] if self.network == "netns" else "127.0.0.1"
        return f"http://{host}:{port}{path}"

    def _prepare_netns(self) -> None:
        self.require(NETNS_SCRIPT.is_file(), "netns_preflight", f"missing netns backend script: {NETNS_SCRIPT}")
        probe = self._netns_call("probe", timeout=60.0)
        if probe.returncode == 3:
            reason = (probe.stdout.strip().splitlines() or ["environment does not support netns/tc"])[-1]
            if reason.startswith("SKIP:"):
                reason = reason[len("SKIP:"):].strip()
            self.event("netns_probe_skipped", reason=reason)
            raise SkipRun(reason)
        self.require(probe.returncode == 0, "netns_preflight",
                     f"netns_netem.sh probe failed rc={probe.returncode}: {probe.stderr.strip() or probe.stdout.strip()}")
        self.event("netns_probe_ok", output=probe.stdout.strip())
        tag = "w3" + hashlib.sha1(self.run_id.encode("utf-8")).hexdigest()[:6]
        described = self._netns_call("describe", tag, timeout=15.0)
        self.require(described.returncode == 0, "netns_preflight",
                     f"netns_netem.sh describe failed: {described.stderr.strip()}")
        topo = json.loads(described.stdout)
        setup = self._netns_call("setup", tag, timeout=60.0)
        self.require(setup.returncode == 0, "netns_setup",
                     f"netns_netem.sh setup {tag} failed rc={setup.returncode}: "
                     f"{setup.stderr.strip() or setup.stdout.strip()}")
        self.netns_active = True
        self.netns = topo
        self.netns_nodes = topo["nodes"]
        node_ports = [self.alloc_port(f"node{i}") for i in range(NODE_COUNT)]
        metrics_ports = [self.alloc_port(f"metrics{i}") for i in range(NODE_COUNT)]
        self.ports = {"nodes": node_ports, "metrics": metrics_ports,
                      "hosts": [node["ip"] for node in self.netns_nodes]}
        self.report["ports"] = {
            "nodes": node_ports, "metrics": metrics_ports, "hosts": self.ports["hosts"], "network": "netns",
            "netns": {"tag": tag, "bridge": topo["bridge"], "host_ip": topo["host"], "cidr": topo["cidr"],
                      "nodes": topo["nodes"]},
        }
        self.report["netns"] = {
            "tag": tag, "bridge": topo["bridge"], "host_ip": topo["host"], "cidr": topo["cidr"],
            "nodes": topo["nodes"], "probe_output": probe.stdout.strip(), "setup_output": setup.stdout.strip(),
            "final_dump": None, "files": [],
        }
        if self.args.scenario in PARTITION_SCENARIOS:
            # A tc blackhole (100% loss) keeps TCP connections open, so an isolated peer makes each
            # Raft round wait up to kAppendTimeoutMs (500 ms) serially.  Raise the election timeout
            # above that stall (config file, product-supported tuning) so the majority keeps quorum
            # while the isolated peer still receives no votes/heartbeat replies.  The proxy backend
            # resets connections (fast RPC failure) and keeps the defaults.
            timing_path = self.work_dir / "netns_timing.conf"
            timing_path.write_text(
                f"election_timeout_ms={NETNS_PARTITION_ELECTION_TIMEOUT_MS}\n"
                f"heartbeat_ms={NETNS_PARTITION_HEARTBEAT_MS}\n", encoding="utf-8", newline="\n")
            self.netns_timing_path = timing_path
            timing_info = {
                "config_path": str(timing_path),
                "election_timeout_ms": NETNS_PARTITION_ELECTION_TIMEOUT_MS,
                "heartbeat_ms": NETNS_PARTITION_HEARTBEAT_MS,
                "reason": "tc loss 100% blackhole stalls serial peer RPCs up to kAppendTimeoutMs (500 ms); "
                          "raising the election timeout keeps the majority stable without changing the fault",
            }
            self.netns["raft_timing"] = timing_info
            self.report["netns"]["raft_timing"] = timing_info
            self.event("netns_raft_timing", election_timeout_ms=NETNS_PARTITION_ELECTION_TIMEOUT_MS,
                       heartbeat_ms=NETNS_PARTITION_HEARTBEAT_MS)
        self.ctl = NetnsRaftCtl(self.bins["raftctl"], node_ports, [node["ns"] for node in self.netns_nodes],
                                self.ip_bin)
        self.add_limitations()
        self.event("ports_allocated", nodes=node_ports, metrics=metrics_ports, hosts=self.ports["hosts"],
                   network="netns", netns_tag=tag)

        # Start the 3 nodes inside their network namespaces.
        logs = self.work_dir / "logs"
        for i in range(NODE_COUNT):
            for sub in ("wal", "snap"):
                (self.work_dir / f"node{i}" / sub).mkdir(parents=True, exist_ok=True)
            cmd = self._node_cmd(i)
            child = Child(f"node{i}", cmd, logs / f"node{i}.log")
            self.children.append(child)
            self.nodes[i] = {"child": child, "cmd": cmd, "pids": [child.pid], "log": f"logs/node{i}.log",
                             "port": node_ports[i], "metrics_port": metrics_ports[i],
                             "peers": cmd[cmd.index("--peers") + 1]}
            self.report["pids"]["nodes"].append(
                {"id": i, "pid": child.pid, "pids": [child.pid], "port": node_ports[i],
                 "metrics_port": metrics_ports[i], "peers": self.nodes[i]["peers"], "log": self.nodes[i]["log"]})
            self.event("node_started", node=i, pid=child.pid, port=node_ports[i], metrics_port=metrics_ports[i],
                       netns=self.netns_nodes[i]["ns"], ip=self.netns_nodes[i]["ip"])
            time.sleep(0.02)

        # Wait /readyz == 200 on all 3 nodes (HTTP over the bridge host IP).
        t0 = time.monotonic()
        deadline = time.monotonic() + 30.0
        last_codes: dict[str, int | None] = {}
        while True:
            all_ok = True
            for i in range(NODE_COUNT):
                code = http_status(self._node_http(i, "/readyz"))
                last_codes[self.netns_nodes[i]["ip"]] = code
                if code != 200:
                    all_ok = False
                node = self.nodes[i]["child"]
                if not node.alive():
                    raise Failure("readyz", f"node {i} exited before becoming ready (code {node.poll()}); "
                                            f"log={node.log_path}")
            if all_ok:
                break
            if time.monotonic() >= deadline:
                raise Failure("readyz", f"/readyz not 200 on all netns nodes within 30s: {last_codes}; logs={logs}")
            time.sleep(0.1)
        ready_elapsed_ms = round((time.monotonic() - t0) * 1000, 1)
        self.report["checks"]["readyz"] = {"ok": True,
                                           "detail": f"3/3 netns nodes returned HTTP 200 within {ready_elapsed_ms} ms",
                                           "codes": last_codes, "elapsed_ms": ready_elapsed_ms}
        self.event("readyz_ok", codes=last_codes)

        t0 = time.monotonic()
        leader_port = self._wait_stable_leader(timeout_s=25.0, settle_s=0.5)
        stable_ms = round((time.monotonic() - t0) * 1000, 1)
        leader_id = node_ports.index(leader_port)
        self.report["checks"]["leader_stable"] = {
            "ok": True, "leader_port": leader_port, "leader_id": leader_id,
            "detail": f"leader port {leader_port} (node {leader_id}) query-ready and unchanged for >= 0.5 s; "
                      f"observed in {stable_ms} ms",
            "elapsed_ms": stable_ms,
        }
        self.event("leader_stable", node=leader_id, port=leader_port, elapsed_ms=stable_ms)

    def _node_cmd(self, i: int) -> list[str]:
        node_ports = self.ports["nodes"]
        metrics_ports = self.ports["metrics"]
        base = self.work_dir / f"node{i}"
        if self.network == "netns":
            node = self.netns_nodes[i]
            peers = [f"{j}:{self.netns_nodes[j]['ip']}:{node_ports[j]}" for j in range(NODE_COUNT)]
            cmd = [self.ip_bin, "netns", "exec", node["ns"], str(self.bins["replicationd"]),
                   "--config", str(self.netns_timing_path)] if self.netns_timing_path is not None else [
                self.ip_bin, "netns", "exec", node["ns"], str(self.bins["replicationd"])]
            return cmd + [
                    "--id", str(i), "--port", str(node_ports[i]), "--bind", "0.0.0.0",
                    "--peers", ",".join(peers),
                    "--data-dir", str(base / "wal"), "--hard-state", str(base / "hard_state.bin"),
                    "--snapshot-dir", str(base / "snap"), "--state-machine", "kv",
                    "--metrics-port", str(metrics_ports[i]), "--metrics-bind", "0.0.0.0", "--log-json"]
        if self.backend == "sql":
            peers = [str(node_ports[j] if j == i else self.ports["proxy_listen"][(i, j)])
                     for j in range(NODE_COUNT)]
            return [str(self.bins["bustub-replica"]), "--id", str(i), "--port", str(node_ports[i]),
                    "--peers", ",".join(peers),
                    "--db", str(base / "bustub.db"), "--raft-data", str(base / "raft"),
                    "--snapshot-dir", str(base / "snap"), "--hard-state", str(base / "hard_state.bin"),
                    "--metrics-port", str(metrics_ports[i]), "--wait-ms", "15000", "--serve"]
        peers = []
        for j in range(NODE_COUNT):
            port_for_j = node_ports[j] if j == i else self.ports["proxy_listen"][(i, j)]
            peers.append(f"{j}:127.0.0.1:{port_for_j}")
        return [str(self.bins["replicationd"]), "--id", str(i), "--port", str(node_ports[i]),
                "--peers", ",".join(peers),
                "--data-dir", str(base / "wal"), "--hard-state", str(base / "hard_state.bin"),
                "--snapshot-dir", str(base / "snap"), "--state-machine", "kv",
                "--metrics-port", str(self.ports["metrics"][i]), "--log-json"]

    def _wait_stable_leader(self, timeout_s: float, settle_s: float) -> int:
        assert self.ctl is not None
        deadline = time.monotonic() + timeout_s
        candidate: int | None = None
        since = 0.0
        last_note = "raftctl --leader returned no leader"
        while time.monotonic() < deadline:
            leader = self.ctl.leader()
            if leader is None:
                candidate = None
                last_note = "raftctl --leader returned no leader"
                time.sleep(0.05)
                continue
            if leader not in self.ports["nodes"]:
                candidate = None
                last_note = f"raftctl --leader returned unexpected port {leader}"
                time.sleep(0.05)
                continue
            query_ok, query_out = self.ctl.query("k")
            if not query_ok:
                candidate = None
                last_note = f"leader {leader} not query-ready yet: {query_out}"
                time.sleep(0.05)
                continue
            now = time.monotonic()
            if candidate != leader:
                candidate = leader
                since = now
            if now - since >= settle_s:
                leader_again = self.ctl.leader()
                query_ok_again, _ = self.ctl.query("k")
                if leader_again == leader and query_ok_again:
                    return leader
                candidate = None
                last_note = f"leader changed or query failed during settle (leader={leader_again})"
            time.sleep(0.1)
        raise Failure("leader_stable", f"no stable query-ready leader within {timeout_s:.0f}s: {last_note}")

    # ---- workload ----------------------------------------------------------------
    def _client_cmd(self) -> list[str]:
        args = self.args
        cmd = [str(self.bins["chaos-client"]),
               "--ports", ",".join(str(port) for port in self.ports["nodes"]),
               "--writers", str(args.writers), "--readers", str(args.readers), "--ops", str(args.ops),
               "--out-dir", str(self.out_dir), "--seed", str(args.seed),
               "--timeout-ms", str(self._client_timeout_ms()), "--initial", self.initial,
               "--op-delay-ms", str(self._op_delay_ms())]
        if self.network == "netns":
            cmd += ["--hosts", ",".join(self.ports["hosts"])]
        if self.backend == "sql":
            cmd += ["--mode", "sql"]
            if args.scenario == "dedup":
                cmd[cmd.index("--readers") + 1] = "0"
                cmd[cmd.index("--initial") + 1] = ""
                cmd += ["--sql-workload", "dedup",
                        "--sql-setup", "CREATE TABLE dedup (id INT PRIMARY KEY, v VARCHAR(128))",
                        "--sql-verify", "SELECT COUNT(*) FROM dedup",
                        "--sql-replay", str(min(args.ops, SQL_DEDUP_REPLAY))]
            else:
                cmd += ["--sql-workload", "register",
                        "--sql-setup", "CREATE TABLE kv (k INT PRIMARY KEY, v VARCHAR(128))",
                        "--sql-setup", f"INSERT INTO kv VALUES (1, '{self.initial}')"]
        return cmd

    def _start_workload(self) -> None:
        cmd = self._client_cmd()
        child = Child("chaos-client", cmd, self.work_dir / "logs" / "chaos-client.log")
        self.client = child
        self.children.append(child)
        self.report["pids"]["chaos_client"] = {"pid": child.pid, "log": "logs/chaos-client.log", "cmd": cmd}
        self.report["workload_cmd"] = cmd
        self.client_start_ns = time.monotonic_ns()
        self.event("workload_started", pid=child.pid, writers=self.args.writers, readers=self.args.readers,
                   ops=self.args.ops, op_delay_ms=self._op_delay_ms(), timeout_ms=self._client_timeout_ms())

    def _wait_for_successful_writes(self, minimum: int, timeout_s: float = 20.0) -> int:
        assert self.client is not None
        history_jsonl = self.out_dir / "history.jsonl"
        deadline = time.monotonic() + timeout_s
        while time.monotonic() < deadline:
            ops = read_jsonl(history_jsonl)
            ok_writes = sum(1 for op in ops if op.get("kind") == "write" and op.get("status") == "ok")
            if ok_writes >= minimum:
                return ok_writes
            code = self.client.poll()
            if code is not None:
                raise Failure("fault_setup",
                              f"chaos-client exited (code {code}) before {minimum} successful writes were observed "
                              f"(saw {ok_writes}); log={self.client.log_path}")
            time.sleep(0.01)
        raise Failure("fault_setup", f"did not observe {minimum} successful writes within {timeout_s:.0f}s")

    def _finish_workload(self, wait_s: float, poll=None) -> int:
        """Wait for chaos-client to exit, calling poll() each iteration (may raise Failure)."""
        assert self.client is not None
        deadline = time.monotonic() + wait_s
        while True:
            rc = self.client.poll()
            if poll is not None:
                poll()
            if rc is not None:
                self.client_rc = rc
                return rc
            if time.monotonic() >= deadline:
                self.client.stop()
                self.client_rc = self.client.poll()
                raise Failure("workload", f"chaos-client did not finish within {wait_s:.0f}s; killed")
            time.sleep(0.03)

    def _evaluate_workload(self, exit_code: int | None, allow_unknown: bool = False,
                           allow_failed: bool = False) -> list[dict]:
        ops = read_jsonl(self.out_dir / "history.jsonl")
        # A complete run writes ops sorted by op_id; sort defensively for reporting.
        ops.sort(key=lambda op: op.get("op_id", 0))
        stats = compute_op_stats(ops)
        self.report["operations"] = stats
        summary = None
        summary_path = self.out_dir / "summary.json"
        if summary_path.is_file():
            try:
                summary = json.loads(summary_path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError) as exc:
                summary = {"error": str(exc)}
        history_path = self.out_dir / "history.txt"
        history_txt_lines = count_history_lines(history_path)
        # history.txt: every write (ok / failed / unknown) + every ok read; failed/unknown reads are omitted.
        expected_lines = stats["writes_total"] + stats["reads_ok"]
        consistent = history_txt_lines == expected_lines
        self.report["checks"]["workload"] = {
            "ok": False, "exit_code": exit_code, "detail": "",
            "jsonl_ops": len(ops), "expected_ops": self.args.ops, "history_txt_ops": history_txt_lines,
            "expected_history_txt_ops": expected_lines, "history_txt_matches_expected": consistent,
            "history_txt_matches_ok": consistent, "summary_ok": summary is not None and "error" not in summary,
            "allow_unknown": allow_unknown, "allow_failed": allow_failed,
        }
        self.event("workload_finished", exit_code=exit_code, total=stats["total"], ok=stats["ok"],
                   failed=stats["failed"], unknown=stats["unknown"], retries=stats["retries"],
                   elapsed_ms=round((time.monotonic_ns() - self.client_start_ns) / 1e6, 1))

        # Run lincheck before raising so the report always carries its verdict/output.
        origin_ns = None
        if isinstance(summary, dict):
            origin_ns = summary.get("origin_ns")
        if not isinstance(origin_ns, int) and ops:
            origin_ns = min(int(op["start_ns"]) for op in ops)
        if origin_ns is None:
            origin_ns = 0
        ok_ops = [op for op in ops if op.get("status") == "ok"]
        lin = write_lincheck_checks(self.bins["lincheck"], ok_ops, self.out_dir, origin_ns, self.initial)
        self.report["lincheck"] = lin
        self.report["checks"]["lincheck"] = {"ok": lin["verdict"] == "PASS", "detail": lin["note"]}
        parsed = (lin.get("full_history") or {}).get("parsed", {})
        counts_ok = (parsed.get("ops") == str(history_txt_lines)
                     and parsed.get("unknown") == str(stats["writes_unknown"])
                     and parsed.get("failed") == str(stats["writes_failed"]))
        self.report["checks"]["workload"]["lincheck_counts_match"] = counts_ok
        self.event("lincheck_done", verdict=lin["verdict"], runs=len(lin["runs"]),
                   successful_ops=len(ok_ops), history_ops=history_txt_lines,
                   subsets=len(lin["runs"]) if history_txt_lines > LINCHECK_MAX_OPS else None)

        problems: list[str] = []
        if exit_code != 0:
            problems.append(f"chaos-client exit code {exit_code} (expected 0); see logs/chaos-client.log")
        if len(ops) != self.args.ops:
            problems.append(f"history.jsonl has {len(ops)} operations, expected {self.args.ops}")
        if stats["failed"] and not allow_failed:
            problems.append(f"{stats['failed']} failed operations ({stats['writes_failed']} writes, "
                            f"{stats['reads_failed']} reads)")
        if stats["unknown"] and not allow_unknown:
            problems.append(f"{stats['unknown']} unknown operations ({stats['writes_unknown']} writes, "
                            f"{stats['reads_unknown']} reads)")
        if not consistent:
            problems.append(f"history.txt has {history_txt_lines} ops but expected {expected_lines} "
                            f"({stats['writes_total']} writes + {stats['reads_ok']} ok reads)")
        if not counts_ok:
            problems.append(f"lincheck counts {parsed} do not match history.txt lines={history_txt_lines}, "
                            f"write unknown={stats['writes_unknown']}, write failed={stats['writes_failed']}")
        if problems:
            self.report["checks"]["workload"]["detail"] = "; ".join(problems)
            raise Failure("workload", "; ".join(problems))
        self.report["checks"]["workload"].update({
            "ok": True,
            "detail": f"{stats['ok']}/{stats['total']} ops ok ({stats['writes_ok']} writes, {stats['reads_ok']} reads), "
                      f"writes failed={stats['writes_failed']}, writes unknown={stats['writes_unknown']}, "
                      f"reads failed={stats['reads_failed']}, reads unknown={stats['reads_unknown']}, "
                      f"retries={stats['retries']}, history.txt lines={history_txt_lines} (expected {expected_lines}), "
                      f"lincheck counts match={counts_ok}",
        })
        if lin["verdict"] != "PASS":
            raise Failure("lincheck", lin["note"])
        return ok_ops

    # ---- scenarios ---------------------------------------------------------------
    def scenario_healthy(self) -> None:
        self._start_workload()
        assert self.client is not None
        wait_s = max(30.0, self._client_timeout_ms() / 1000.0 * 2 + 20.0)
        try:
            exit_code = self.client.wait(timeout=wait_s)
        except subprocess.TimeoutExpired:
            raise Failure("workload", f"chaos-client did not finish within {wait_s:.0f}s; killed")
        self.client_rc = exit_code
        self._evaluate_workload(exit_code)
        statuses, ok, reasons = self._wait_converged(timeout_s=20.0)
        self._record_convergence(statuses, ok, reasons, prefix="")
        self.require(ok, "convergence", "cluster did not converge after the healthy workload: " + "; ".join(reasons))
        self._check_invariants("invariant")

    def scenario_kill_leader(self) -> None:
        assert self.ctl is not None
        node_ports = self.ports["nodes"]
        self._start_workload()
        assert self.client is not None

        ok_writes = self._wait_for_successful_writes(KILL_AFTER_OK_WRITES, timeout_s=20.0)
        self.require(self.client.poll() is None, "kill_setup",
                     "chaos-client already finished before the leader could be killed; increase --ops or --op-delay-ms "
                     "so operations remain after the first 10 successful writes")
        leader_port = None
        for _ in range(20):
            leader_port = self.ctl.leader()
            if leader_port in node_ports:
                break
            leader_port = None
            time.sleep(0.05)
        self.require(leader_port is not None, "kill_setup", "could not resolve a current leader before the kill")
        old_leader = node_ports.index(leader_port)
        pre_kill_status = self.ctl.status()
        self.report["convergence"] = {"pre_kill": pre_kill_status}
        old_child = self.nodes[old_leader]["child"]
        self.require(old_child.alive(), "kill_setup", f"leader node {old_leader} is not running before the kill")

        # Record the kill instant as close to the SIGKILL as possible.
        self.kill_wall = iso_now()
        self.kill_ns = time.monotonic_ns()
        exit_code = old_child.kill_sigkill()
        self.event("kill_leader", node=old_leader, port=leader_port, pid=old_child.pid, signal="SIGKILL",
                   exit_code=exit_code, ok_writes_before_kill=ok_writes, kill_mono_ns=self.kill_ns)
        fault: dict = {
            "kind": "kill-leader", "old_leader": old_leader, "old_leader_port": leader_port,
            "old_leader_pid": old_child.pid,
            "ok_writes_before_kill": ok_writes, "kill_wall": self.kill_wall, "kill_mono_ns": self.kill_ns,
            "signal": "SIGKILL", "old_leader_exit_code": exit_code,
            "pre_kill_status": pre_kill_status,
        }
        self.report["fault"] = fault

        # Wait for workload completion while opportunistically observing the new leader.
        wait_s = max(30.0, self._client_timeout_ms() / 1000.0 * 2 + 20.0)
        deadline = time.monotonic() + wait_s
        client_rc = None
        while True:
            client_rc = self.client.poll()
            self._observe_new_leader()
            if client_rc is not None:
                break
            if time.monotonic() >= deadline:
                self.client.stop()
                fault["client_rc"] = self.client.poll()
                raise Failure("workload", f"chaos-client did not finish within {wait_s:.0f}s after the kill; killed")
            time.sleep(0.02)
        self.client_rc = client_rc
        self._observe_new_leader()

        # Ensure new leader is elected and query-ready (poll after workload if not seen yet).
        leader_deadline = time.monotonic() + 30.0
        while self.new_leader_ready_ns is None:
            self._observe_new_leader()
            if self.new_leader_ready_ns is not None:
                break
            if time.monotonic() >= leader_deadline:
                raise Failure("new_leader", f"no query-ready new leader within 30s after killing node {old_leader} "
                                            f"(port {leader_port}); last status={self.ctl.status()}")
            time.sleep(0.05)
        new_leader = node_ports.index(self.new_leader_port)
        fault.update({
            "new_leader": new_leader, "new_leader_port": self.new_leader_port,
            "new_leader_observed_wall": self._mono_to_wall(self.new_leader_observed_ns),
            "new_leader_observed_after_kill_ms": round((self.new_leader_observed_ns - self.kill_ns) / 1e6, 1),
            "new_leader_query_ready_wall": self._mono_to_wall(self.new_leader_ready_ns),
            "new_leader_query_ready_after_kill_ms": round((self.new_leader_ready_ns - self.kill_ns) / 1e6, 1),
        })

        ok_ops = self._evaluate_workload(client_rc)
        self._fill_rto(fault, ok_ops, old_leader, new_leader)

        # Restart the old leader on the same data directories and wait for catch-up.
        self.event("old_leader_restarting", node=old_leader, port=leader_port)
        restart_wall = iso_now()
        restart_ns = time.monotonic_ns()
        restart_log = self.work_dir / "logs" / f"node{old_leader}.restart.log"
        new_child = Child(f"node{old_leader}-restart", self.nodes[old_leader]["cmd"], restart_log)
        self.children.append(new_child)
        self.nodes[old_leader]["child"] = new_child
        self.nodes[old_leader]["pids"].append(new_child.pid)
        fault.update({"old_leader_restart_wall": restart_wall, "old_leader_restart_mono_ns": restart_ns,
                      "old_leader_restart_pid": new_child.pid, "old_leader_restart_log": f"logs/node{old_leader}.restart.log"})
        self.report["pids"]["nodes"][old_leader]["pids"].append(new_child.pid)
        self.report["pids"]["nodes"][old_leader]["restart_pid"] = new_child.pid
        self.event("old_leader_restarted", node=old_leader, pid=new_child.pid,
                   after_kill_ms=round((restart_ns - self.kill_ns) / 1e6, 1))

        ready_deadline = time.monotonic() + 30.0
        restart_ready_ns = None
        while time.monotonic() < ready_deadline:
            self.require(new_child.alive(), "old_leader_restart",
                         f"restarted node {old_leader} exited early (code {new_child.poll()}); log={new_child.log_path}")
            if http_status(self._node_http(old_leader, "/readyz")) == 200:
                restart_ready_ns = time.monotonic_ns()
                break
            time.sleep(0.05)
        self.require(restart_ready_ns is not None, "old_leader_restart",
                     f"restarted node {old_leader} did not reach /readyz 200 within 30s; log={new_child.log_path}")
        fault["restart_ready_after_kill_ms"] = round((restart_ready_ns - self.kill_ns) / 1e6, 1)
        fault["restart_to_ready_ms"] = round((restart_ready_ns - restart_ns) / 1e6, 1)
        self.event("old_leader_ready", node=old_leader, pid=new_child.pid,
                   since_restart_ms=fault["restart_to_ready_ms"], since_kill_ms=fault["restart_ready_after_kill_ms"])

        statuses, ok, reasons = self._wait_converged(timeout_s=30.0)
        converged_ns = time.monotonic_ns()
        self._record_convergence(statuses, ok, reasons, prefix="final")
        self.require(ok, "convergence",
                     "cluster did not converge after restarting the old leader: " + "; ".join(reasons))
        fault["restart_to_converged_ms"] = round((converged_ns - restart_ns) / 1e6, 1)
        fault["kill_to_converged_ms"] = round((converged_ns - self.kill_ns) / 1e6, 1)
        self.event("converged", leader_port=self.new_leader_port, kill_to_converged_ms=fault["kill_to_converged_ms"],
                   restart_to_converged_ms=fault["restart_to_converged_ms"])
        self.report["checks"]["fault_injection"] = {
            "ok": True,
            "detail": f"killed leader node {old_leader} after {ok_writes} ok writes; new leader node {new_leader}; "
                      f"old leader restarted and cluster converged",
        }
        self._check_invariants("invariant")

    # ---- SQL dedup scenario (--backend sql --scenario dedup) ----------------------
    def _evaluate_dedup_workload(self, exit_code: int | None) -> None:
        ops = read_jsonl(self.out_dir / "history.jsonl")
        ops.sort(key=lambda op: op.get("op_id", 0))
        stats = compute_op_stats(ops)
        self.report["operations"] = stats
        summary = None
        summary_path = self.out_dir / "summary.json"
        if summary_path.is_file():
            try:
                summary = json.loads(summary_path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError) as exc:
                summary = {"error": str(exc)}
        history_lines = count_history_lines(self.out_dir / "history.txt")
        verification = None
        verification_path = self.out_dir / "verification.json"
        if verification_path.is_file():
            try:
                verification = json.loads(verification_path.read_text(encoding="utf-8"))
            except (OSError, json.JSONDecodeError) as exc:
                verification = {"error": str(exc)}
        request_ids: list[int] = []
        for op in ops:
            try:
                request_ids.append(int(op.get("request_id", 0)))
            except (TypeError, ValueError):
                request_ids.append(0)
        unique_request_ids = len(set(request_ids))
        contiguous = bool(ops) and sorted(request_ids) == list(range(1, len(ops) + 1))
        verify = (verification or {}).get("verify") or {}
        replay = (verification or {}).get("replay") or {}
        observed_count = verify.get("value") if verify.get("integer") else None
        replay_items = replay.get("items") or []
        expected_replays = min(self.args.ops, SQL_DEDUP_REPLAY)
        replay_ok = (replay.get("requested") == expected_replays
                     and replay.get("successes") == expected_replays
                     and len(replay_items) == expected_replays
                     and all(bool(item.get("success")) for item in replay_items))
        self.report["dedup"] = {
            "expected_unique_requests": len(ops), "ops": len(ops), "unique_request_ids": unique_request_ids,
            "request_ids_contiguous_1_to_n": contiguous, "verification": verification,
            "observed_count": observed_count, "replay_ok": replay_ok,
            "sql_workload": (summary or {}).get("sql_workload"), "client_id": (summary or {}).get("client_id"),
        }
        problems: list[str] = []
        if exit_code != 0:
            problems.append(f"chaos-client exit code {exit_code} (expected 0); see logs/chaos-client.log")
        if len(ops) != self.args.ops:
            problems.append(f"history.jsonl has {len(ops)} operations, expected {self.args.ops}")
        if stats["failed"] or stats["unknown"]:
            problems.append(f"{stats['failed']} failed / {stats['unknown']} unknown operations "
                            "(dedup scenario requires every INSERT to finish ok)")
        if history_lines != self.args.ops:
            problems.append(f"history.txt has {history_lines} lines, expected {self.args.ops} writes")
        if unique_request_ids != len(ops) or not contiguous:
            problems.append(f"request ids not unique/contiguous 1..{len(ops)}: unique={unique_request_ids} "
                            f"contiguous={contiguous}")
        if not verify.get("attempted") or not verify.get("success"):
            problems.append(f"final COUNT(*) verification query failed: {verify}")
        elif not verify.get("integer") or observed_count != len(ops):
            problems.append(f"final COUNT(*)={observed_count!r} != unique logical requests {len(ops)}; "
                            f"verification={verify}")
        if not replay_ok:
            problems.append(f"replay of {expected_replays} successful requests with the same request_id "
                            f"failed: requested={replay.get('requested')} successes={replay.get('successes')} "
                            f"items={len(replay_items)}")
        self.report["checks"]["workload"] = {
            "ok": exit_code == 0 and len(ops) == self.args.ops and not stats["failed"] and not stats["unknown"]
                  and history_lines == self.args.ops,
            "detail": f"{stats['ok']}/{stats['total']} INSERT ops ok, failed={stats['failed']}, "
                      f"unknown={stats['unknown']}, retries={stats['retries']}, "
                      f"ops_with_retries={stats['ops_with_retries']}, history.txt lines={history_lines}",
            "exit_code": exit_code, "jsonl_ops": len(ops), "expected_ops": self.args.ops,
            "history_txt_ops": history_lines,
        }
        self.report["checks"]["dedup_count"] = {
            "ok": bool(verify.get("attempted")) and bool(verify.get("success")) and verify.get("integer") is True
                  and observed_count == len(ops),
            "detail": f"SELECT COUNT(*) FROM dedup -> {observed_count!r} (raw output {verify.get('output')!r}); "
                      f"unique logical requests={len(ops)}; query attempts={verify.get('attempts')}",
        }
        self.report["checks"]["dedup_replay"] = {
            "ok": replay_ok,
            "detail": f"replayed {replay.get('successes')}/{replay.get('requested')} already-successful INSERTs "
                      f"with their original (client_id, request_id, sql); all returned success and COUNT stayed "
                      f"{observed_count!r}",
        }
        self.report["checks"]["dedup_request_ids"] = {
            "ok": unique_request_ids == len(ops) and contiguous,
            "detail": f"{unique_request_ids} unique request_ids among {len(ops)} ops, contiguous 1..N={contiguous}",
        }
        self.report["checks"]["lincheck"] = {
            "ok": True,
            "detail": "not applicable to the dedup scenario (grow-only set); verified by the final COUNT(*) and "
                      "same-request_id replays instead",
        }
        self.report["lincheck"] = None
        self.event("dedup_verified", count=observed_count, unique_requests=len(ops), replay=replay.get("successes"),
                   retries=stats["retries"], ops_with_retries=stats["ops_with_retries"])
        if problems:
            self.report["checks"]["workload"]["ok"] = False
            self.report["checks"]["workload"]["detail"] = "; ".join(problems)
            raise Failure("dedup", "; ".join(problems))

    def scenario_sql_dedup(self) -> None:
        assert self.ctl is not None
        node_ports = self.ports["nodes"]
        self._start_workload()
        assert self.client is not None
        ok_writes = self._wait_for_successful_writes(KILL_AFTER_OK_WRITES, timeout_s=20.0)
        self.require(self.client.poll() is None, "kill_setup",
                     "chaos-client already finished before the leader could be killed; increase --ops or "
                     "--op-delay-ms so operations remain after the first 10 successful INSERTs")
        leader_port = None
        for _ in range(20):
            leader_port = self.ctl.leader()
            if leader_port in node_ports:
                break
            leader_port = None
            time.sleep(0.05)
        self.require(leader_port is not None, "kill_setup", "could not resolve a current leader before the kill")
        old_leader = node_ports.index(leader_port)
        pre_kill_status = self.ctl.status()
        self.report["convergence"] = {"pre_kill": pre_kill_status}
        old_child = self.nodes[old_leader]["child"]
        self.require(old_child.alive(), "kill_setup", f"leader node {old_leader} is not running before the kill")
        self.kill_wall = iso_now()
        self.kill_ns = time.monotonic_ns()
        exit_code = old_child.kill_sigkill()
        self.event("kill_leader", node=old_leader, port=leader_port, pid=old_child.pid, signal="SIGKILL",
                   exit_code=exit_code, ok_writes_before_kill=ok_writes, kill_mono_ns=self.kill_ns)
        fault: dict = {
            "kind": "dedup-kill-leader", "old_leader": old_leader, "old_leader_port": leader_port,
            "old_leader_pid": old_child.pid, "ok_writes_before_kill": ok_writes, "kill_wall": self.kill_wall,
            "kill_mono_ns": self.kill_ns, "signal": "SIGKILL", "old_leader_exit_code": exit_code,
            "pre_kill_status": pre_kill_status,
        }
        self.report["fault"] = fault
        wait_s = max(30.0, self._client_timeout_ms() / 1000.0 * 2 + 20.0)
        deadline = time.monotonic() + wait_s
        while True:
            client_rc = self.client.poll()
            self._observe_new_leader()
            if client_rc is not None:
                break
            if time.monotonic() >= deadline:
                self.client.stop()
                fault["client_rc"] = self.client.poll()
                raise Failure("workload", f"chaos-client did not finish within {wait_s:.0f}s after the kill; killed")
            time.sleep(0.02)
        self.client_rc = client_rc
        self._observe_new_leader()
        leader_deadline = time.monotonic() + 30.0
        while self.new_leader_ready_ns is None:
            self._observe_new_leader()
            if self.new_leader_ready_ns is not None:
                break
            if time.monotonic() >= leader_deadline:
                raise Failure("new_leader", f"no query-ready new leader within 30s after killing node {old_leader} "
                                            f"(port {leader_port}); last status={self.ctl.status()}")
            time.sleep(0.05)
        new_leader = node_ports.index(self.new_leader_port)
        fault.update({
            "new_leader": new_leader, "new_leader_port": self.new_leader_port,
            "new_leader_observed_wall": self._mono_to_wall(self.new_leader_observed_ns),
            "new_leader_observed_after_kill_ms": round((self.new_leader_observed_ns - self.kill_ns) / 1e6, 1),
            "new_leader_query_ready_wall": self._mono_to_wall(self.new_leader_ready_ns),
            "new_leader_query_ready_after_kill_ms": round((self.new_leader_ready_ns - self.kill_ns) / 1e6, 1),
        })
        self._evaluate_dedup_workload(client_rc)
        ops = read_jsonl(self.out_dir / "history.jsonl")
        ok_ops = [op for op in ops if op.get("status") == "ok"]
        self._fill_rto(fault, ok_ops, old_leader, new_leader)

        self.event("old_leader_restarting", node=old_leader, port=leader_port)
        restart_wall = iso_now()
        restart_ns = time.monotonic_ns()
        restart_log = self.work_dir / "logs" / f"node{old_leader}.restart.log"
        new_child = Child(f"node{old_leader}-restart", self.nodes[old_leader]["cmd"], restart_log)
        self.children.append(new_child)
        self.nodes[old_leader]["child"] = new_child
        self.nodes[old_leader]["pids"].append(new_child.pid)
        fault.update({"old_leader_restart_wall": restart_wall, "old_leader_restart_mono_ns": restart_ns,
                      "old_leader_restart_pid": new_child.pid,
                      "old_leader_restart_log": f"logs/node{old_leader}.restart.log"})
        self.report["pids"]["nodes"][old_leader]["pids"].append(new_child.pid)
        self.report["pids"]["nodes"][old_leader]["restart_pid"] = new_child.pid
        self.event("old_leader_restarted", node=old_leader, pid=new_child.pid,
                   after_kill_ms=round((restart_ns - self.kill_ns) / 1e6, 1))
        ready_deadline = time.monotonic() + 30.0
        restart_ready_ns = None
        while time.monotonic() < ready_deadline:
            self.require(new_child.alive(), "old_leader_restart",
                         f"restarted node {old_leader} exited early (code {new_child.poll()}); log={new_child.log_path}")
            if http_status(self._node_http(old_leader, "/readyz")) == 200:
                restart_ready_ns = time.monotonic_ns()
                break
            time.sleep(0.05)
        self.require(restart_ready_ns is not None, "old_leader_restart",
                     f"restarted node {old_leader} did not reach /readyz 200 within 30s; log={new_child.log_path}")
        fault["restart_ready_after_kill_ms"] = round((restart_ready_ns - self.kill_ns) / 1e6, 1)
        fault["restart_to_ready_ms"] = round((restart_ready_ns - restart_ns) / 1e6, 1)
        self.event("old_leader_ready", node=old_leader, pid=new_child.pid,
                   since_restart_ms=fault["restart_to_ready_ms"], since_kill_ms=fault["restart_ready_after_kill_ms"])
        statuses, ok, reasons = self._wait_converged(timeout_s=30.0)
        converged_ns = time.monotonic_ns()
        self._record_convergence(statuses, ok, reasons, prefix="final")
        self.require(ok, "convergence",
                     "cluster did not converge after restarting the old leader: " + "; ".join(reasons))
        fault["restart_to_converged_ms"] = round((converged_ns - restart_ns) / 1e6, 1)
        fault["kill_to_converged_ms"] = round((converged_ns - self.kill_ns) / 1e6, 1)
        self.event("converged", leader_port=self.new_leader_port, kill_to_converged_ms=fault["kill_to_converged_ms"],
                   restart_to_converged_ms=fault["restart_to_converged_ms"])
        self.report["checks"]["fault_injection"] = {
            "ok": True,
            "detail": f"SIGKILL leader node {old_leader} after {ok_writes} ok INSERTs; new leader node {new_leader}; "
                      f"client kept retrying with the same request_ids; old leader restarted and cluster converged",
        }
        self._check_invariants("invariant")

    # ---- week-2 fault scenarios ---------------------------------------------------
    def _safe_proxy_snapshot(self) -> dict:
        snapshot: dict[str, dict] = {}
        for link in LINKS:
            info = self.proxies[link]
            try:
                status, body = http_get_json(f"http://127.0.0.1:{info['control']}/state", timeout=0.8)
                snapshot[info["link"]] = body if status == 200 else {"error": f"HTTP {status}"}
            except Exception as exc:  # noqa: BLE001
                snapshot[info["link"]] = {"error": f"{type(exc).__name__}: {exc}"}
        return snapshot

    def _current_leader_node(self) -> int:
        assert self.ctl is not None
        node_ports = self.ports["nodes"]
        for _ in range(40):
            port = self.ctl.leader()
            if port in node_ports:
                return node_ports.index(port)
            time.sleep(0.05)
        raise Failure("leader", "could not resolve a current leader (raftctl --leader)")

    def _inject_partition(self, minority: int) -> dict:
        """Cut node `minority` from both other nodes with proxy reset on all 4 crossing links."""
        links = self.partition_links(minority)
        before = self.all_proxy_states()
        set_states: dict[str, dict] = {}
        for link in links:
            set_states[self.proxies[link]["link"]] = self.post_proxy_fault(link, {"mode": "reset"})
        cut_ns = time.monotonic_ns()
        deadline = time.monotonic() + 5.0
        evidence: dict[str, dict] = {}
        rejected_total = 0
        while time.monotonic() < deadline:
            evidence = {self.proxies[link]["link"]: self.proxy_state(link) for link in links}
            rejected_total = sum(int(st.get("rejected_connections", 0)) for st in evidence.values())
            if rejected_total >= 1:
                break
            for link in links:
                self.require(self.proxies[link]["child"].alive(), "fault_injection",
                             f"proxy {self.proxies[link]['link']} exited during cut")
            time.sleep(0.03)
        self.require(rejected_total >= 1, "fault_injection",
                     f"no rejected reconnect observed on cut links of node {minority} within 5s; states={evidence}")
        time.sleep(0.1)  # let in-flight bytes settle before the frozen-bytes baseline
        settled = {self.proxies[link]["link"]: self.proxy_state(link) for link in links}
        for link in links:
            name = self.proxies[link]["link"]
            self.require(settled[name]["mode"] == "reset", "fault_injection",
                         f"cut link {name} mode is {settled[name]['mode']}, expected reset")
            self.require(settled[name]["fault_changes"] == before[name]["fault_changes"] + 1, "fault_injection",
                         f"cut link {name} fault_changes did not increment exactly once")
        return {
            "links": links, "link_names": [self.proxies[link]["link"] for link in links],
            "before": before, "set": set_states, "evidence": evidence, "settled": settled, "cut_ns": cut_ns,
            "rejected_before": sum(int(before[self.proxies[link]["link"]].get("rejected_connections", 0))
                                   for link in links),
            "rejected_at_evidence": rejected_total,
        }

    def _heal_partition(self, links: list[tuple[int, int]]) -> dict:
        before = {self.proxies[link]["link"]: self.proxy_state(link) for link in links}
        for link in links:
            self.post_proxy_fault(link, {"mode": "pass", "delay_ms": 0, "jitter_ms": 0})
        heal_ns = time.monotonic_ns()
        after = {self.proxies[link]["link"]: self.proxy_state(link) for link in links}
        for link in links:
            name = self.proxies[link]["link"]
            self.require(after[name]["mode"] == "pass", "heal", f"link {name} not pass after heal: {after[name]}")
        return {"heal_ns": heal_ns, "heal_wall": iso_now(), "before": before, "after": after}

    def scenario_partition(self, kind: str) -> None:
        assert self.ctl is not None
        self._start_workload()
        assert self.client is not None
        ok_writes = self._wait_for_successful_writes(FAULT_AFTER_OK_WRITES, timeout_s=20.0)
        self.require(self.client.poll() is None, "fault_setup",
                     f"chaos-client finished before the partition could be injected (saw {ok_writes} ok writes); "
                     "increase --ops or --op-delay-ms")
        leader_node = self._current_leader_node()
        if kind == "isolate-leader":
            minority = leader_node
        elif kind == "partition-follower":
            candidates = [n for n in range(NODE_COUNT) if n != leader_node]
            minority = candidates[self.args.seed % len(candidates)]
        elif self.args.minority == "leader":
            minority = leader_node
        elif self.args.minority == "follower":
            candidates = [n for n in range(NODE_COUNT) if n != leader_node]
            minority = candidates[self.args.seed % len(candidates)]
        else:
            minority = self.args.seed % NODE_COUNT
        majority = [n for n in range(NODE_COUNT) if n != minority]
        minority_was_leader = minority == leader_node
        pre_statuses = self._poll_statuses_tracked()
        self.report["convergence"] = {"pre_fault": pre_statuses}
        fault: dict = {
            "kind": kind, "leader_before": leader_node, "minority_node": minority,
            "minority_was_leader": minority_was_leader, "majority_nodes": majority,
            "ok_writes_before_cut": ok_writes, "pre_fault_status": pre_statuses,
        }
        self.report["fault"] = fault
        cut = self._inject_partition(minority)
        links = cut["links"]
        fault.update({
            "links_cut": cut["link_names"], "cut_mono_ns": cut["cut_ns"], "cut_wall": iso_now(),
            "proxy_links_before": cut["before"], "proxy_links_at_cut": cut["set"],
            "proxy_links_settled": cut["settled"], "rejected_before_cut": cut["rejected_before"],
            "rejected_at_cut_evidence": cut["rejected_at_evidence"],
        })
        self.event("partition_injected", kind=kind, minority=minority, minority_was_leader=minority_was_leader,
                   links=cut["link_names"], mode="reset", cut_mono_ns=cut["cut_ns"])

        statuses = self._poll_statuses_tracked()
        base = self._status_of(statuses, minority)
        self.require(base.get("reachable"), "fault_setup", f"minority node {minority} unreachable after cut")
        base_commit = int(base.get("commit", 0))
        base_log = int(base.get("log", 0))
        base_term = int(base.get("term", 0))
        fault.update({
            "minority_baseline": {"term": base_term, "log": base_log, "commit": base_commit},
            "minority_max_commit": base_commit, "minority_max_log": base_log,
            "minority_stepped_down_ns": None,
        })
        settled_all = self.all_proxy_states()

        if minority_was_leader:
            # The isolated old leader must not answer a linearizable read (stale read check).
            q_ok, q_out, q_rc = self.ctl.query_on(self.ports["nodes"][minority], "k", timeout=12.0)
            fault["isolated_leader_query_probe"] = {
                "rejected": not q_ok, "exit_code": q_rc, "output": q_out,
                "at_ms_after_cut": round((time.monotonic_ns() - cut["cut_ns"]) / 1e6, 1),
            }
            self.report["checks"]["old_leader_read_rejected"] = {
                "ok": not q_ok,
                "detail": f"raftctl --port {self.ports['nodes'][minority]} --query k exited {q_rc}: {q_out}",
            }
            self.require(not q_ok, "old_leader_read",
                         f"isolated old leader node {minority} answered a linearizable read successfully: {q_out}")

        poll_state: dict = {"candidate": None, "candidate_term": None, "candidate_since": None,
                            "observed_ns": None, "ready_ns": None, "frozen_ok": True, "frozen_detail": "",
                            "polls": 0, "last_statuses": None}

        def poll() -> None:
            sts = self._poll_statuses_tracked()
            poll_state["last_statuses"] = sts
            poll_state["polls"] += 1
            st_min = self._status_of(sts, minority)
            if st_min.get("reachable"):
                commit = int(st_min.get("commit", 0))
                log = int(st_min.get("log", 0))
                fault["minority_max_commit"] = max(fault["minority_max_commit"], commit)
                fault["minority_max_log"] = max(fault["minority_max_log"], log)
                if commit > base_commit:
                    poll_state["frozen_ok"] = False
                    poll_state["frozen_detail"] = f"minority node {minority} commit advanced {base_commit}->{commit}"
                if not minority_was_leader and log > base_log:
                    poll_state["frozen_ok"] = False
                    poll_state["frozen_detail"] = f"minority follower {minority} log advanced {base_log}->{log}"
                if (minority_was_leader and st_min.get("role") != ROLE_LEADER
                        and fault["minority_stepped_down_ns"] is None):
                    fault["minority_stepped_down_ns"] = time.monotonic_ns()
                    self.event("old_leader_stepped_down", node=minority,
                               after_cut_ms=round((fault["minority_stepped_down_ns"] - cut["cut_ns"]) / 1e6, 1))
            leaders = []
            for node in majority:
                st_node = self._status_of(sts, node)
                if st_node.get("reachable") and st_node.get("role") == ROLE_LEADER:
                    leaders.append(node)
            if len(leaders) > 1:
                raise Failure("invariant", f"multiple leaders inside majority {majority}: {leaders}")
            now = time.monotonic()
            if len(leaders) == 1:
                node = leaders[0]
                term = self._status_of(sts, node).get("term")
                if poll_state["candidate"] != node or poll_state["candidate_term"] != term:
                    poll_state.update({"candidate": node, "candidate_term": term, "candidate_since": now,
                                       "observed_ns": time.monotonic_ns(), "ready_ns": None})
                    self.event("majority_leader_observed", node=node, term=term,
                               after_cut_ms=round((poll_state["observed_ns"] - cut["cut_ns"]) / 1e6, 1))
                if poll_state["ready_ns"] is None:
                    q_ok, _q_out, _q_rc = self.ctl.query_on(self.ports["nodes"][node], "k")
                    if q_ok:
                        poll_state["ready_ns"] = time.monotonic_ns()
                        self.event("majority_leader_query_ready", node=node, term=term,
                                   after_cut_ms=round((poll_state["ready_ns"] - cut["cut_ns"]) / 1e6, 1))
            else:
                poll_state.update({"candidate": None, "candidate_term": None, "candidate_since": None,
                                   "observed_ns": None, "ready_ns": None})

        wait_s = max(35.0, self._client_timeout_ms() / 1000.0 * 2 + 20.0)
        try:
            client_rc = self._finish_workload(wait_s, poll=poll)
        except Failure:
            fault["poll_state"] = {k: v for k, v in poll_state.items() if k != "last_statuses"}
            fault["proxy_links_settled_full"] = settled_all
            fault["proxy_links_during"] = self._safe_proxy_snapshot()
            raise
        poll()
        self.client_rc = client_rc
        leader_deadline = time.monotonic() + 10.0
        while poll_state["ready_ns"] is None or poll_state["candidate"] is None:
            if time.monotonic() >= leader_deadline:
                raise Failure("new_leader", f"no query-ready majority leader within 10s after workload; "
                                            f"last statuses={poll_state['last_statuses']}")
            time.sleep(0.05)
            poll()
        majority_leader = int(poll_state["candidate"])
        majority_term = poll_state["candidate_term"]
        fault.update({
            "majority_leader": majority_leader, "majority_leader_port": self.ports["nodes"][majority_leader],
            "majority_leader_term": majority_term,
            "majority_leader_observed_ns": poll_state["observed_ns"],
            "majority_leader_ready_ns": poll_state["ready_ns"],
            "majority_leader_observed_after_cut_ms": round((poll_state["observed_ns"] - cut["cut_ns"]) / 1e6, 1),
            "majority_leader_ready_after_cut_ms": round((poll_state["ready_ns"] - cut["cut_ns"]) / 1e6, 1),
        })

        # A stale leader should step down (CheckQuorum) once cut off; wait a bounded time for that
        # so the minority propose probe hits a non-leader and fails fast without appending entries.
        if minority_was_leader and fault["minority_stepped_down_ns"] is None:
            step_deadline = time.monotonic() + 5.0
            while time.monotonic() < step_deadline and fault["minority_stepped_down_ns"] is None:
                poll()
                time.sleep(0.05)
        p_ok, p_out, p_rc = self.ctl.propose_on(self.ports["nodes"][minority], f"k=probe-{self.run_id}",
                                                timeout=12.0)
        self.require(not p_ok, "minority_propose",
                     f"propose to minority node {minority} succeeded while partitioned: {p_out}")
        statuses_end = self._poll_statuses_tracked()
        st_min_end = self._status_of(statuses_end, minority)
        end_commit = int(st_min_end.get("commit", 0)) if st_min_end.get("reachable") else -1
        fault["minority_propose_probe"] = {
            "rejected": not p_ok, "exit_code": p_rc, "output": p_out,
            "role_at_probe": st_min_end.get("role"), "term_at_probe": st_min_end.get("term"),
        }
        fault["minority_max_commit"] = max(fault["minority_max_commit"], end_commit)
        fault["minority_max_log"] = max(fault["minority_max_log"],
                                        int(st_min_end.get("log", 0)) if st_min_end.get("reachable") else base_log)
        if end_commit > base_commit:
            poll_state["frozen_ok"] = False
            poll_state["frozen_detail"] = f"minority node {minority} commit advanced {base_commit}->{end_commit}"

        during_all = self._safe_proxy_snapshot()
        fault["proxy_links_settled_full"] = settled_all
        fault["proxy_links_during"] = during_all
        fault["poll_state"] = {k: v for k, v in poll_state.items() if k != "last_statuses"}

        cut_names = cut["link_names"]
        frozen_bytes: dict[str, dict] = {}
        for name in cut_names:
            frozen_bytes[name] = {
                "settled_bytes": settled_all[name].get("bytes"),
                "during_bytes": during_all[name].get("bytes"),
                "rejected_settled": settled_all[name].get("rejected_connections"),
                "rejected_during": during_all[name].get("rejected_connections"),
                "connections_during": during_all[name].get("connections"),
            }
        bytes_frozen = all(v["settled_bytes"] == v["during_bytes"] for v in frozen_bytes.values())
        rejected_during = sum(int(v.get("rejected_during") or 0) for v in frozen_bytes.values())
        m_links = [(a, b) for (a, b) in LINKS if a in majority and b in majority]
        progress: dict[str, dict] = {}
        for link in m_links:
            name = self.proxies[link]["link"]
            b0 = settled_all[name]["bytes"]
            b1 = during_all[name]["bytes"]
            progress[name] = {"settled": b0, "during": b1,
                              "delta": {"c2s": b1["c2s"] - b0["c2s"], "s2c": b1["s2c"] - b0["s2c"]}}
        majority_bytes_grew = sum(v["delta"]["c2s"] + v["delta"]["s2c"] for v in progress.values()) > 0
        fault["cut_links_bytes_frozen"] = frozen_bytes
        fault["uncut_majority_links_progress"] = progress

        ok_ops = self._evaluate_workload(client_rc, allow_unknown=minority_was_leader, allow_failed=False)
        self._fill_partition_rto(fault, ok_ops, majority, cut["cut_ns"], minority_was_leader)
        minority_ok = [op for op in ok_ops
                       if op.get("node") == minority and int(op.get("start_ns", 0)) >= cut["cut_ns"]]
        progress_delta = {k: v["delta"]["c2s"] + v["delta"]["s2c"] for k, v in progress.items()}

        problems: list[str] = []
        frozen_ok = poll_state["frozen_ok"] and fault["minority_max_commit"] == base_commit
        if not frozen_ok:
            problems.append(poll_state["frozen_detail"] or
                            f"minority commit advanced from {base_commit} to {fault['minority_max_commit']}")
        if not bytes_frozen:
            problems.append(f"cut links forwarded bytes while reset: {frozen_bytes}")
        if rejected_during < 1:
            problems.append(f"no rejected connections observed on cut links: {frozen_bytes}")
        if not majority_bytes_grew:
            problems.append(f"majority links made no byte progress during the partition: {progress}")
        if minority_ok:
            problems.append(f"minority node {minority} served ok ops started after cut: "
                            f"{[op['op_id'] for op in minority_ok]}")
        if not minority_was_leader and majority_leader != leader_node:
            problems.append(f"majority changed leader from {leader_node} to {majority_leader} even though the "
                            "leader was not cut")
        self.report["checks"]["fault_injection"] = {
            "ok": bytes_frozen and rejected_during >= 1,
            "detail": (f"cut links {cut_names} mode=reset, fault_changes+1 each, rejected_connections during "
                       f"partition={rejected_during}, forwarded bytes frozen={bytes_frozen}; majority links "
                       f"progress={progress_delta}"),
            "bytes_frozen": bytes_frozen,
        }
        self.report["checks"]["minority_commit_frozen"] = {
            "ok": frozen_ok,
            "detail": (f"minority node {minority} commit stayed at {base_commit} (baseline log {base_log}, "
                       f"max observed log {fault['minority_max_log']}); propose rejected (exit {p_rc}: {p_out})"
                       if frozen_ok else
                       (poll_state["frozen_detail"] or
                        f"minority commit advanced from {base_commit} to {fault['minority_max_commit']}")),
        }
        self.report["checks"]["minority_served_no_new_ops"] = {
            "ok": not minority_ok,
            "detail": (f"no ok op started on minority node {minority} after cut" if not minority_ok
                       else f"minority node {minority} served ok ops started after cut: "
                            f"{[op['op_id'] for op in minority_ok]}"),
        }
        self.report["checks"]["majority_progress"] = {
            "ok": majority_bytes_grew and fault.get("majority_ok_writes_after_cut", 0) >= 1,
            "detail": (f"majority {majority} served {fault.get('majority_ok_ops_after_cut')} ok ops "
                       f"({fault.get('majority_ok_writes_after_cut')} writes) after cut; majority leader node "
                       f"{majority_leader} (term {majority_term}) query-ready "
                       f"{fault.get('majority_leader_ready_after_cut_ms')} ms after cut; rto_ms={fault.get('rto_ms')}; "
                       f"majority link byte delta={progress_delta}"),
        }
        if problems:
            raise Failure("invariant", "; ".join(problems))

        heal = self._heal_partition(links)
        fault.update({"heal_mono_ns": heal["heal_ns"], "heal_wall": heal["heal_wall"],
                      "proxy_links_after_heal": heal["after"]})
        self.event("partition_healed", kind=kind, minority=minority, links=cut_names, heal_mono_ns=heal["heal_ns"])
        statuses_final, conv_ok, reasons = self._wait_converged(timeout_s=30.0)
        converged_ns = time.monotonic_ns()
        self._record_convergence(statuses_final, conv_ok, reasons, prefix="final")
        fault["heal_to_converged_ms"] = round((converged_ns - heal["heal_ns"]) / 1e6, 1)
        fault["cut_to_converged_ms"] = round((converged_ns - cut["cut_ns"]) / 1e6, 1)
        fault["final_status"] = statuses_final
        self.event("converged", leader_port=self.ports["nodes"][majority_leader],
                   after_heal_ms=fault["heal_to_converged_ms"], after_cut_ms=fault["cut_to_converged_ms"])
        self.require(conv_ok, "convergence",
                     f"cluster did not converge within 30s after healing partition of node {minority}: "
                     + "; ".join(reasons))
        self._check_invariants("invariant")

    # ---- week-3 kernel netem/tc scenarios (--network netns) ------------------------
    @staticmethod
    def _netem_qdiscs(node: dict, side: str) -> list[dict]:
        return [q for q in (node.get(f"{side}_qdisc") or [])
                if isinstance(q, dict) and q.get("kind") == "netem"]

    @staticmethod
    def _flowids(node: dict, side: str) -> list[str]:
        flowids: list[str] = []
        for entry in node.get(f"{side}_filters") or []:
            options = entry.get("options") if isinstance(entry, dict) else None
            if isinstance(options, dict) and options.get("flowid") is not None:
                flowids.append(str(options["flowid"]))
        return flowids

    @staticmethod
    def _netem_loss(qdisc: dict) -> float:
        options = qdisc.get("options") or {}
        return to_float((options.get("loss-random") or {}).get("loss"))

    def _netem_summary(self, dump: dict) -> list[dict]:
        rows: list[dict] = []
        for node in dump.get("nodes") or []:
            row = {"node": node.get("id"), "ns": node.get("ns"), "ip": node.get("ip"),
                   "ns_veth": node.get("ns_veth"), "host_veth": node.get("host_veth"),
                   "ns_qdiscs": [], "host_qdiscs": [], "ns_filters": len(self._flowids(node, "ns")),
                   "host_filters": len(self._flowids(node, "host"))}
            for side, key in (("ns", "ns_qdiscs"), ("host", "host_qdiscs")):
                for qdisc in node.get(f"{side}_qdisc") or []:
                    if not isinstance(qdisc, dict):
                        continue
                    opts = qdisc.get("options") or {}
                    delay = opts.get("delay") or {}
                    entry = {
                        "kind": qdisc.get("kind"), "handle": qdisc.get("handle"), "parent": qdisc.get("parent"),
                        "root": bool(qdisc.get("root") or not qdisc.get("parent")),
                        "packets": int(to_float(qdisc.get("packets"))), "bytes": int(to_float(qdisc.get("bytes"))),
                        "drops": int(to_float(qdisc.get("drops"))),
                    }
                    if qdisc.get("kind") == "netem":
                        entry.update({
                            "delay_ms": round(to_float(delay.get("delay")) * 1000.0, 3),
                            "jitter_ms": round(to_float(delay.get("jitter")) * 1000.0, 3),
                            "loss": self._netem_loss(qdisc),
                            "reorder": to_float((opts.get("reorder") or {}).get("reorder")),
                            "duplicate": to_float((opts.get("duplicate") or {}).get("duplicate")),
                        })
                    row[key].append(entry)
            rows.append(row)
        return rows

    def _netns_check_root_netem(self, dump: dict, delay_s: float, jitter_s: float,
                                loss: float | None = None, reorder: float | None = None,
                                duplicate: float | None = None) -> list[str]:
        problems: list[str] = []
        nodes = dump.get("nodes") or []
        if len(nodes) != NODE_COUNT:
            return [f"dump has {len(nodes)} nodes, expected {NODE_COUNT}"]
        for node in nodes:
            roots = [q for q in self._netem_qdiscs(node, "ns") if q.get("root") or not q.get("parent")]
            if not roots:
                problems.append(f"node {node.get('id')}: no root netem qdisc on {node.get('ns_veth')}")
                continue
            qdisc = roots[0]
            opts = qdisc.get("options") or {}
            d = opts.get("delay") or {}
            got_delay = to_float(d.get("delay"))
            got_jitter = to_float(d.get("jitter"))
            if abs(got_delay - delay_s) > 1e-5:
                problems.append(f"node {node.get('id')}: delay {got_delay}s != expected {delay_s}s")
            if abs(got_jitter - jitter_s) > 1e-5:
                problems.append(f"node {node.get('id')}: jitter {got_jitter}s != expected {jitter_s}s")
            for label, expected, got in (
                ("loss", loss, self._netem_loss(qdisc)),
                ("reorder", reorder, to_float((opts.get("reorder") or {}).get("reorder"))),
                ("duplicate", duplicate, to_float((opts.get("duplicate") or {}).get("duplicate"))),
            ):
                if expected is not None and abs(got - expected) > 1e-6:
                    problems.append(f"node {node.get('id')}: {label} {got} != expected {expected}")
        return problems

    def _netns_check_partition(self, dump: dict, minority: int) -> list[str]:
        problems: list[str] = []
        nodes = dump.get("nodes") or []
        if len(nodes) != NODE_COUNT:
            return [f"dump has {len(nodes)} nodes, expected {NODE_COUNT}"]
        for node in nodes:
            node_id = node.get("id")
            ns_loss = [q for q in self._netem_qdiscs(node, "ns") if self._netem_loss(q) >= 0.999]
            host_loss = [q for q in self._netem_qdiscs(node, "host") if self._netem_loss(q) >= 0.999]
            ns_flowids = self._flowids(node, "ns")
            host_flowids = self._flowids(node, "host")
            ns_prio = [q for q in (node.get("ns_qdisc") or []) if isinstance(q, dict) and q.get("kind") == "prio"]
            host_prio = [q for q in (node.get("host_qdisc") or []) if isinstance(q, dict) and q.get("kind") == "prio"]
            if node_id == minority:
                if not ns_loss:
                    problems.append(f"minority node {node_id}: no netem loss 100% qdisc on {node.get('ns_veth')}")
                if not host_loss:
                    problems.append(f"minority node {node_id}: no netem loss 100% qdisc on {node.get('host_veth')}")
                if not ns_prio or not host_prio:
                    problems.append(f"minority node {node_id}: prio root qdisc missing (ns={bool(ns_prio)}, "
                                    f"host={bool(host_prio)})")
                if sum(1 for f in ns_flowids if f.endswith(":4")) < 2:
                    problems.append(f"minority node {node_id}: expected >= 2 dst u32 filters to band 1:4, "
                                    f"got {ns_flowids}")
                if sum(1 for f in host_flowids if f.endswith(":4")) < 2:
                    problems.append(f"minority node {node_id}: expected >= 2 src u32 filters to band 1:4, "
                                    f"got {host_flowids}")
            else:
                if ns_loss or host_loss or ns_flowids or host_flowids:
                    problems.append(f"node {node_id} unexpectedly carries partition rules: ns_loss={len(ns_loss)} "
                                    f"host_loss={len(host_loss)} ns_filters={ns_flowids} host_filters={host_flowids}")
        return problems

    def _partition_drops(self, dump: dict, minority: int) -> int:
        total = 0
        for node in dump.get("nodes") or []:
            if node.get("id") != minority:
                continue
            for side in ("ns", "host"):
                for qdisc in self._netem_qdiscs(node, side):
                    if self._netem_loss(qdisc) >= 0.999:
                        total += int(to_float(qdisc.get("drops")))
        return total

    def _scenario_netns_delay_jitter(self) -> None:
        assert self.ctl is not None
        delay = self._delay_ms()
        jitter = self._jitter_ms()
        before = self._netns_dump()
        self.report["netns"]["dump_before"] = before
        proc = self._netns_call("netem", self.netns["tag"], "all", "delay", f"{delay:g}ms", f"{jitter:g}ms")
        self.require(proc.returncode == 0, "netem_delay",
                     f"netns_netem.sh netem delay failed rc={proc.returncode}: {proc.stderr.strip()}")
        configured_ns = time.monotonic_ns()
        self.event("netem_delay_jitter_configured", delay_ms=delay, jitter_ms=jitter,
                   spec=f"delay {delay:g}ms {jitter:g}ms", configured_mono_ns=configured_ns)
        settled = self._netns_dump()
        self.report["netns"]["dump_after_config"] = settled
        problems = self._netns_check_root_netem(settled, delay / 1000.0, jitter / 1000.0)
        self.require(not problems, "netem_delay",
                     "root netem qdisc not installed as requested on all nodes: " + "; ".join(problems))
        self._start_workload()
        wait_s = max(60.0, self._client_timeout_ms() / 1000.0 * 3 + 20.0)
        client_rc = self._finish_workload(wait_s)
        self._evaluate_workload(client_rc, allow_unknown=False, allow_failed=False)
        statuses, conv_ok, reasons = self._wait_converged(timeout_s=40.0)
        self._record_convergence(statuses, conv_ok, reasons, prefix="")
        self.require(conv_ok, "convergence",
                     "cluster did not converge after netem delay/jitter: " + "; ".join(reasons))
        final = self._netns_dump()
        self.report["netns"]["final_dump"] = final
        problems = self._netns_check_root_netem(final, delay / 1000.0, jitter / 1000.0)
        rows = self._netem_summary(final)
        packets = [sum(q["packets"] for q in row["ns_qdiscs"] if q["kind"] == "netem") for row in rows]
        if any(count <= 0 for count in packets):
            problems.append(f"not every node passed packets through its netem qdisc: packets={packets}")
        self.require(not problems, "netem_delay", "; ".join(problems))
        stats = self.report["operations"]
        fault = {
            "kind": "netem-delay-jitter", "network": "netns",
            "delay_ms": delay, "jitter_ms": jitter, "configured_mono_ns": configured_ns,
            "tc_spec": f"tc qdisc replace dev <ns_veth> root netem delay {delay:g}ms {jitter:g}ms (all 3 nodes, "
                       "namespace-side egress)",
            "nodes": rows, "packets": packets,
            "client_retries": stats.get("retries"), "ops_with_retries": stats.get("ops_with_retries"),
            "retries": stats.get("retries"),
        }
        self.report["fault"] = fault
        self.report["checks"]["netem_qdisc"] = {
            "ok": True,
            "detail": (f"kernel netem root qdisc on all 3 node veths with delay={delay:g} ms jitter={jitter:g} ms; "
                       f"tc packets observed={packets} (final dump)"),
        }
        self.report["checks"]["fault_injection"] = {
            "ok": True,
            "detail": (f"netem delay {delay:g} ms ± {jitter:g} ms on all 3 node namespace veths; tc counters: "
                       f"packets={packets}, retries={stats.get('retries')}, "
                       f"ops_with_retries={stats.get('ops_with_retries')}"),
        }
        self._check_invariants("invariant")

    def _scenario_netns_loss_reorder_dup(self) -> None:
        assert self.ctl is not None
        before = self._netns_dump()
        self.report["netns"]["dump_before"] = before
        spec = list(NETEM_LOSS_SPEC)
        proc = self._netns_call("netem", self.netns["tag"], "all", *spec)
        self.require(proc.returncode == 0, "netem_loss",
                     f"netns_netem.sh netem loss/reorder/dup failed rc={proc.returncode}: {proc.stderr.strip()}")
        configured_ns = time.monotonic_ns()
        spec_text = " ".join(spec)
        self.event("netem_loss_reorder_dup_configured", spec=spec_text, configured_mono_ns=configured_ns)
        settled = self._netns_dump()
        self.report["netns"]["dump_after_config"] = settled
        problems = self._netns_check_root_netem(settled, 0.010, 0.0, loss=0.05, reorder=0.10, duplicate=0.01)
        self.require(not problems, "netem_loss",
                     "loss/reorder/duplicate qdisc not installed as requested on all nodes: " + "; ".join(problems))
        self._start_workload()
        wait_s = max(60.0, self._client_timeout_ms() / 1000.0 * 3 + 20.0)
        client_rc = self._finish_workload(wait_s)
        # Real packet loss can legitimately leave a small number of ambiguous writes; they are
        # recorded as unknown and branched by lincheck.  Explicit failures are not allowed.
        self._evaluate_workload(client_rc, allow_unknown=True, allow_failed=False)
        statuses, conv_ok, reasons = self._wait_converged(timeout_s=40.0)
        self._record_convergence(statuses, conv_ok, reasons, prefix="")
        self.require(conv_ok, "convergence",
                     "cluster did not converge after netem loss/reorder/duplicate: " + "; ".join(reasons))
        final = self._netns_dump()
        self.report["netns"]["final_dump"] = final
        problems = self._netns_check_root_netem(final, 0.010, 0.0, loss=0.05, reorder=0.10, duplicate=0.01)
        rows = self._netem_summary(final)
        packets = [sum(q["packets"] for q in row["ns_qdiscs"] if q["kind"] == "netem") for row in rows]
        drops = [sum(q["drops"] for q in row["ns_qdiscs"] if q["kind"] == "netem") for row in rows]
        if any(count <= 0 for count in packets):
            problems.append(f"not every node passed packets through its netem qdisc: packets={packets}")
        if sum(drops) <= 0:
            problems.append(f"tc netem drop counters are all zero after 5% loss workload: drops={drops}")
        self.require(not problems, "netem_loss", "; ".join(problems))
        stats = self.report["operations"]
        fault = {
            "kind": "netem-loss-reorder-dup", "network": "netns", "configured_mono_ns": configured_ns,
            "tc_spec": f"tc qdisc replace dev <ns_veth> root netem {spec_text} (all 3 nodes, namespace-side egress)",
            "loss": 0.05, "reorder": 0.10, "duplicate": 0.01, "delay_ms": 10.0,
            "nodes": rows, "packets": packets, "drops": drops,
            "client_retries": stats.get("retries"), "ops_with_retries": stats.get("ops_with_retries"),
            "unknown": stats.get("unknown"), "failed": stats.get("failed"),
        }
        self.report["fault"] = fault
        self.report["checks"]["netem_qdisc"] = {
            "ok": True,
            "detail": (f"kernel netem root qdisc on all 3 node veths with delay 10 ms, loss 5%, reorder 10%, "
                       f"duplicate 1%; tc packets={packets}, tc drops={drops} (final dump)"),
        }
        self.report["checks"]["fault_injection"] = {
            "ok": True,
            "detail": (f"netem {spec_text} on all 3 node namespace veths; tc drops={drops}, "
                       f"tc packets={packets}, client retries={stats.get('retries')}, "
                       f"ops_with_retries={stats.get('ops_with_retries')}, unknown={stats.get('unknown')}"),
        }
        self._check_invariants("invariant")

    def _scenario_netns_partition(self, kind: str) -> None:
        assert self.ctl is not None
        self._start_workload()
        assert self.client is not None
        ok_writes = self._wait_for_successful_writes(FAULT_AFTER_OK_WRITES, timeout_s=20.0)
        self.require(self.client.poll() is None, "fault_setup",
                     f"chaos-client finished before the partition could be injected (saw {ok_writes} ok writes); "
                     "increase --ops or --op-delay-ms")
        leader_node = self._current_leader_node()
        if kind == "isolate-leader":
            minority = leader_node
        elif kind == "partition-follower":
            candidates = [n for n in range(NODE_COUNT) if n != leader_node]
            minority = candidates[self.args.seed % len(candidates)]
        elif self.args.minority == "leader":
            minority = leader_node
        elif self.args.minority == "follower":
            candidates = [n for n in range(NODE_COUNT) if n != leader_node]
            minority = candidates[self.args.seed % len(candidates)]
        else:
            minority = self.args.seed % NODE_COUNT
        majority = [n for n in range(NODE_COUNT) if n != minority]
        minority_was_leader = minority == leader_node
        pre_statuses = self._poll_statuses_tracked()
        self.report["convergence"] = {"pre_fault": pre_statuses}
        before = self._netns_dump()
        self.report["netns"]["dump_before"] = before
        fault: dict = {
            "kind": kind, "network": "netns", "leader_before": leader_node, "minority_node": minority,
            "minority_was_leader": minority_was_leader, "majority_nodes": majority,
            "ok_writes_before_cut": ok_writes, "pre_fault_status": pre_statuses,
            "netem_partition_before": before,
        }
        self.report["fault"] = fault
        proc = self._netns_call("partition", self.netns["tag"], minority, timeout=30.0)
        cut_ns = time.monotonic_ns()
        cut_wall = iso_now()
        self.require(proc.returncode == 0, "fault_injection",
                     f"netns_netem.sh partition {minority} failed rc={proc.returncode}: {proc.stderr.strip()}")
        rule_lines = [line for line in proc.stdout.splitlines() if line.startswith("partition:")]
        settled = self._netns_dump()
        self.report["netns"]["dump_at_cut"] = settled
        problems = self._netns_check_partition(settled, minority)
        self.require(not problems, "fault_injection",
                     "tc partition rules not observed after partition: " + "; ".join(problems))
        drops_settled = self._partition_drops(settled, minority)
        fault.update({
            "tc_partition_rules": rule_lines, "cut_mono_ns": cut_ns, "cut_wall": cut_wall,
            "netem_partition_settled": settled, "partition_drops_settled": drops_settled,
            "links_cut": [f"node{minority}<->node{n}" for n in majority],
            "rejected_before_cut": 0, "rejected_at_cut_evidence": 0,
        })
        self.event("partition_injected", kind=kind, minority=minority, minority_was_leader=minority_was_leader,
                   peers=majority, mode="tc netem loss 100% (prio+u32 filters)", cut_mono_ns=cut_ns)

        statuses = self._poll_statuses_tracked()
        base = self._status_of(statuses, minority)
        self.require(base.get("reachable"), "fault_setup", f"minority node {minority} unreachable after cut")
        base_commit = int(base.get("commit", 0))
        base_log = int(base.get("log", 0))
        base_term = int(base.get("term", 0))
        fault.update({
            "minority_baseline": {"term": base_term, "log": base_log, "commit": base_commit},
            "minority_max_commit": base_commit, "minority_max_log": base_log,
            "minority_stepped_down_ns": None,
        })

        if minority_was_leader:
            q_ok, q_out, q_rc = self.ctl.query_on(self.ports["nodes"][minority], "k", timeout=12.0)
            fault["isolated_leader_query_probe"] = {
                "rejected": not q_ok, "exit_code": q_rc, "output": q_out,
                "at_ms_after_cut": round((time.monotonic_ns() - cut_ns) / 1e6, 1),
            }
            self.report["checks"]["old_leader_read_rejected"] = {
                "ok": not q_ok,
                "detail": f"in-namespace raftctl --port {self.ports['nodes'][minority]} --query k exited {q_rc}: "
                          f"{q_out}",
            }
            self.require(not q_ok, "old_leader_read",
                         f"isolated old leader node {minority} answered a linearizable read successfully: {q_out}")

        poll_state: dict = {"candidate": None, "candidate_term": None, "candidate_since": None,
                            "observed_ns": None, "ready_ns": None, "frozen_ok": True, "frozen_detail": "",
                            "polls": 0, "last_statuses": None}

        def poll() -> None:
            sts = self._poll_statuses_tracked()
            poll_state["last_statuses"] = sts
            poll_state["polls"] += 1
            st_min = self._status_of(sts, minority)
            if st_min.get("reachable"):
                commit = int(st_min.get("commit", 0))
                log = int(st_min.get("log", 0))
                fault["minority_max_commit"] = max(fault["minority_max_commit"], commit)
                fault["minority_max_log"] = max(fault["minority_max_log"], log)
                if commit > base_commit:
                    poll_state["frozen_ok"] = False
                    poll_state["frozen_detail"] = f"minority node {minority} commit advanced {base_commit}->{commit}"
                if not minority_was_leader and log > base_log:
                    poll_state["frozen_ok"] = False
                    poll_state["frozen_detail"] = f"minority follower {minority} log advanced {base_log}->{log}"
                if (minority_was_leader and st_min.get("role") != ROLE_LEADER
                        and fault["minority_stepped_down_ns"] is None):
                    fault["minority_stepped_down_ns"] = time.monotonic_ns()
                    self.event("old_leader_stepped_down", node=minority,
                               after_cut_ms=round((fault["minority_stepped_down_ns"] - cut_ns) / 1e6, 1))
            else:
                poll_state["frozen_ok"] = False
                poll_state["frozen_detail"] = f"minority node {minority} became unreachable during partition"
            leaders = []
            for node in majority:
                st_node = self._status_of(sts, node)
                if st_node.get("reachable") and st_node.get("role") == ROLE_LEADER:
                    leaders.append(node)
            if len(leaders) > 1:
                raise Failure("invariant", f"multiple leaders inside majority {majority}: {leaders}")
            now = time.monotonic()
            if len(leaders) == 1:
                node = leaders[0]
                term = self._status_of(sts, node).get("term")
                if poll_state["candidate"] != node or poll_state["candidate_term"] != term:
                    poll_state.update({"candidate": node, "candidate_term": term, "candidate_since": now,
                                       "observed_ns": time.monotonic_ns(), "ready_ns": None})
                    self.event("majority_leader_observed", node=node, term=term,
                               after_cut_ms=round((poll_state["observed_ns"] - cut_ns) / 1e6, 1))
                if poll_state["ready_ns"] is None:
                    q_ok, _q_out, _q_rc = self.ctl.query_on(self.ports["nodes"][node], "k")
                    if q_ok:
                        poll_state["ready_ns"] = time.monotonic_ns()
                        self.event("majority_leader_query_ready", node=node, term=term,
                                   after_cut_ms=round((poll_state["ready_ns"] - cut_ns) / 1e6, 1))
            else:
                poll_state.update({"candidate": None, "candidate_term": None, "candidate_since": None,
                                   "observed_ns": None, "ready_ns": None})

        wait_s = max(100.0, self._client_timeout_ms() / 1000.0 * 2 + 70.0)
        try:
            client_rc = self._finish_workload(wait_s, poll=poll)
        except Failure:
            fault["poll_state"] = {k: v for k, v in poll_state.items() if k != "last_statuses"}
            fault["netem_partition_during"] = self._netns_dump()
            raise
        poll()
        self.client_rc = client_rc
        leader_deadline = time.monotonic() + 10.0
        while poll_state["ready_ns"] is None or poll_state["candidate"] is None:
            if time.monotonic() >= leader_deadline:
                raise Failure("new_leader", f"no query-ready majority leader within 10s after workload; "
                                            f"last statuses={poll_state['last_statuses']}")
            time.sleep(0.05)
            poll()
        majority_leader = int(poll_state["candidate"])
        majority_term = poll_state["candidate_term"]
        fault.update({
            "majority_leader": majority_leader, "majority_leader_port": self.ports["nodes"][majority_leader],
            "majority_leader_term": majority_term,
            "majority_leader_observed_ns": poll_state["observed_ns"],
            "majority_leader_ready_ns": poll_state["ready_ns"],
            "majority_leader_observed_after_cut_ms": round((poll_state["observed_ns"] - cut_ns) / 1e6, 1),
            "majority_leader_ready_after_cut_ms": round((poll_state["ready_ns"] - cut_ns) / 1e6, 1),
        })

        if minority_was_leader and fault["minority_stepped_down_ns"] is None:
            step_deadline = time.monotonic() + 12.0
            while time.monotonic() < step_deadline and fault["minority_stepped_down_ns"] is None:
                poll()
                time.sleep(0.05)
        p_ok, p_out, p_rc = self.ctl.propose_on(self.ports["nodes"][minority], f"k=probe-{self.run_id}",
                                                timeout=12.0)
        self.require(not p_ok, "minority_propose",
                     f"propose to minority node {minority} succeeded while partitioned: {p_out}")
        statuses_end = self._poll_statuses_tracked()
        st_min_end = self._status_of(statuses_end, minority)
        end_commit = int(st_min_end.get("commit", 0)) if st_min_end.get("reachable") else -1
        fault["minority_propose_probe"] = {
            "rejected": not p_ok, "exit_code": p_rc, "output": p_out,
            "role_at_probe": st_min_end.get("role"), "term_at_probe": st_min_end.get("term"),
        }
        fault["minority_max_commit"] = max(fault["minority_max_commit"], end_commit)
        fault["minority_max_log"] = max(fault["minority_max_log"],
                                        int(st_min_end.get("log", 0)) if st_min_end.get("reachable") else base_log)
        if end_commit > base_commit:
            poll_state["frozen_ok"] = False
            poll_state["frozen_detail"] = f"minority node {minority} commit advanced {base_commit}->{end_commit}"

        during = self._netns_dump()
        self.report["netns"]["dump_during"] = during
        fault["netem_partition_during"] = during
        fault["poll_state"] = {k: v for k, v in poll_state.items() if k != "last_statuses"}
        drops_during = self._partition_drops(during, minority)
        fault["partition_drops_during"] = drops_during
        drops_increased = drops_during > drops_settled
        ok_ops = self._evaluate_workload(client_rc, allow_unknown=minority_was_leader, allow_failed=False)
        self._fill_partition_rto(fault, ok_ops, majority, cut_ns, minority_was_leader)
        minority_ok = [op for op in ok_ops
                       if op.get("node") == minority and int(op.get("start_ns", 0)) >= cut_ns]

        problems: list[str] = []
        frozen_ok = poll_state["frozen_ok"] and fault["minority_max_commit"] == base_commit
        if not frozen_ok:
            problems.append(poll_state["frozen_detail"] or
                            f"minority commit advanced from {base_commit} to {fault['minority_max_commit']}")
        if not drops_increased:
            problems.append(f"tc partition drop counters did not increase during partition "
                            f"(settled={drops_settled}, during={drops_during})")
        if minority_ok:
            problems.append(f"minority node {minority} served ok ops started after cut: "
                            f"{[op['op_id'] for op in minority_ok]}")
        if not minority_was_leader and majority_leader != leader_node:
            problems.append(f"majority changed leader from {leader_node} to {majority_leader} even though the "
                            "leader was not cut")
        self.report["checks"]["fault_injection"] = {
            "ok": drops_increased,
            "detail": (f"tc prio+u32+netem loss 100% rule installed at cut for node {minority} vs peers {majority}; "
                       f"netem blackhole drop counter settled={drops_settled} -> during={drops_during}; "
                       f"host<->node management path preserved; rules: {rule_lines}"),
            "drops_increased": drops_increased,
        }
        self.report["checks"]["minority_commit_frozen"] = {
            "ok": frozen_ok,
            "detail": (f"minority node {minority} commit stayed at {base_commit} (baseline log {base_log}, "
                       f"max observed log {fault['minority_max_log']}); propose rejected (exit {p_rc}: {p_out})"
                       if frozen_ok else
                       (poll_state["frozen_detail"] or
                        f"minority commit advanced from {base_commit} to {fault['minority_max_commit']}")),
        }
        self.report["checks"]["minority_served_no_new_ops"] = {
            "ok": not minority_ok,
            "detail": (f"no ok op started on minority node {minority} after cut" if not minority_ok
                       else f"minority node {minority} served ok ops started after cut: "
                            f"{[op['op_id'] for op in minority_ok]}"),
        }
        self.report["checks"]["majority_progress"] = {
            "ok": fault.get("majority_ok_writes_after_cut", 0) >= 1,
            "detail": (f"majority {majority} served {fault.get('majority_ok_ops_after_cut')} ok ops "
                       f"({fault.get('majority_ok_writes_after_cut')} writes) after cut; majority leader node "
                       f"{majority_leader} (term {majority_term}) query-ready "
                       f"{fault.get('majority_leader_ready_after_cut_ms')} ms after cut; "
                       f"rto_ms={fault.get('rto_ms')}"),
        }
        if problems:
            raise Failure("invariant", "; ".join(problems))

        proc = self._netns_call("heal", self.netns["tag"], minority, timeout=30.0)
        heal_ns = time.monotonic_ns()
        heal_wall = iso_now()
        self.require(proc.returncode == 0, "heal",
                     f"netns_netem.sh heal {minority} failed rc={proc.returncode}: {proc.stderr.strip()}")
        after = self._netns_dump()
        self.report["netns"]["dump_after_heal"] = after
        heal_problems = self._netns_check_partition(after, minority)
        if heal_problems:
            # After heal only the "minority must carry rules" half is expected to fail; check rules gone directly.
            cleared = []
            for node in after.get("nodes") or []:
                if node.get("id") == minority:
                    removed = (not [q for q in self._netem_qdiscs(node, "ns") if self._netem_loss(q) >= 0.999] and
                               not [q for q in self._netem_qdiscs(node, "host") if self._netem_loss(q) >= 0.999] and
                               not self._flowids(node, "ns") and not self._flowids(node, "host"))
                    cleared.append(removed)
            self.require(cleared == [True], "heal", f"partition rules still present after heal: {after}")
        fault.update({"heal_mono_ns": heal_ns, "heal_wall": heal_wall, "netem_partition_after_heal": after})
        self.event("partition_healed", kind=kind, minority=minority, heal_mono_ns=heal_ns)
        statuses_final, conv_ok, reasons = self._wait_converged(timeout_s=30.0)
        converged_ns = time.monotonic_ns()
        self._record_convergence(statuses_final, conv_ok, reasons, prefix="final")
        fault["heal_to_converged_ms"] = round((converged_ns - heal_ns) / 1e6, 1)
        fault["cut_to_converged_ms"] = round((converged_ns - cut_ns) / 1e6, 1)
        fault["final_status"] = statuses_final
        self.event("converged", leader_port=self.ports["nodes"][majority_leader],
                   after_heal_ms=fault["heal_to_converged_ms"], after_cut_ms=fault["cut_to_converged_ms"])
        self.require(conv_ok, "convergence",
                     f"cluster did not converge within 30s after healing partition of node {minority}: "
                     + "; ".join(reasons))
        self._check_invariants("invariant")

    def _fill_partition_rto(self, fault: dict, ok_ops: list[dict], majority: list[int], cut_ns: int,
                            minority_was_leader: bool) -> None:
        after = [op for op in ok_ops if op.get("node") in majority and int(op.get("end_ns", 0)) >= cut_ns]
        after.sort(key=lambda op: int(op["end_ns"]))
        writes_after = [op for op in after if op.get("kind") == "write"]

        def describe(op: dict) -> dict:
            return {"op_id": op["op_id"], "kind": op["kind"], "node": op["node"], "port": op["port"],
                    "attempts": op.get("attempts"), "start_ns": op["start_ns"], "end_ns": op["end_ns"],
                    "after_cut_ms": round((int(op["end_ns"]) - cut_ns) / 1e6, 1)}

        first_op = after[0] if after else None
        first_write = writes_after[0] if writes_after else None
        fault["first_ok_op_after_cut"] = describe(first_op) if first_op else None
        fault["first_ok_write_after_cut"] = describe(first_write) if first_write else None
        fault["majority_ok_ops_after_cut"] = len(after)
        fault["majority_ok_writes_after_cut"] = len(writes_after)
        fault["rto_ms"] = round((int(first_write["end_ns"]) - cut_ns) / 1e6, 1) if first_write else None
        fault["first_op_rto_ms"] = round((int(first_op["end_ns"]) - cut_ns) / 1e6, 1) if first_op else None
        fault["rto_definition"] = ("rto_ms = end_ns of the first successful write served by a majority node "
                                   "with end_ns >= cut_ns, minus cut_ns; first_op_rto_ms uses the first successful "
                                   "op of any kind")
        fault["majority_served_nodes"] = sorted({op.get("node") for op in after})
        self.require(first_write is not None, "rto",
                     f"no successful write served by majority {majority} after the cut "
                     f"(minority_was_leader={minority_was_leader}; workload did not continue)")

    def scenario_kill_follower(self) -> None:
        assert self.ctl is not None
        self._start_workload()
        assert self.client is not None
        ok_writes = self._wait_for_successful_writes(KILL_AFTER_OK_WRITES, timeout_s=20.0)
        self.require(self.client.poll() is None, "kill_setup",
                     "chaos-client already finished before the follower could be killed; increase --ops or --op-delay-ms")
        leader_node = self._current_leader_node()
        followers = [n for n in range(NODE_COUNT) if n != leader_node]
        victim = followers[self.args.seed % len(followers)]
        pre_kill = self._poll_statuses_tracked()
        st_leader = self._status_of(pre_kill, leader_node)
        self.require(st_leader.get("reachable") and st_leader.get("role") == ROLE_LEADER, "kill_setup",
                     f"node {leader_node} is not a leader before kill: {st_leader}")
        victim_child = self.nodes[victim]["child"]
        self.require(victim_child.alive(), "kill_setup", f"follower node {victim} is not running before kill")
        kill_wall = iso_now()
        kill_ns = time.monotonic_ns()
        exit_code = victim_child.kill_sigkill()
        self.event("kill_follower", node=victim, port=self.ports["nodes"][victim], pid=victim_child.pid,
                   signal="SIGKILL", exit_code=exit_code, ok_writes_before_kill=ok_writes, kill_mono_ns=kill_ns)
        fault: dict = {
            "kind": "kill-follower", "leader": leader_node, "leader_port": self.ports["nodes"][leader_node],
            "killed_follower": victim, "killed_follower_port": self.ports["nodes"][victim],
            "killed_follower_pid": victim_child.pid, "ok_writes_before_kill": ok_writes,
            "kill_wall": kill_wall, "kill_mono_ns": kill_ns, "signal": "SIGKILL",
            "killed_follower_exit_code": exit_code, "pre_kill_status": pre_kill,
        }
        self.report["fault"] = fault
        self.report["convergence"] = {"pre_kill": pre_kill}
        observed_leaders: set[int] = set()
        observed_unreachable: set[int] = set()

        def poll() -> None:
            sts = self._poll_statuses_tracked()
            for node in range(NODE_COUNT):
                st = self._status_of(sts, node)
                if not st.get("reachable"):
                    observed_unreachable.add(node)
                elif st.get("role") == ROLE_LEADER:
                    observed_leaders.add(node)

        wait_s = max(30.0, self._client_timeout_ms() / 1000.0 * 2 + 20.0)
        client_rc = self._finish_workload(wait_s, poll=poll)
        poll()
        fault["observed_leaders_during_fault"] = sorted(observed_leaders)
        fault["observed_unreachable_nodes"] = sorted(observed_unreachable)
        self._evaluate_workload(client_rc, allow_unknown=False, allow_failed=False)
        inject_ok = observed_leaders == {leader_node} and victim in observed_unreachable
        self.report["checks"]["fault_injection"] = {
            "ok": inject_ok,
            "detail": (f"SIGKILL follower node {victim} (pid {victim_child.pid}) after {ok_writes} ok writes; "
                       f"leaders observed while dead={sorted(observed_leaders)} (expected only {leader_node}); "
                       f"unreachable observed={sorted(observed_unreachable)} (expected {victim})"),
        }
        self.require(inject_ok, "fault_injection",
                     f"follower kill not observed as expected: leaders={sorted(observed_leaders)}, "
                     f"unreachable={sorted(observed_unreachable)}")

        self.event("follower_restarting", node=victim, port=self.ports["nodes"][victim])
        restart_wall = iso_now()
        restart_ns = time.monotonic_ns()
        restart_log = self.work_dir / "logs" / f"node{victim}.restart.log"
        new_child = Child(f"node{victim}-restart", self.nodes[victim]["cmd"], restart_log)
        self.children.append(new_child)
        self.nodes[victim]["child"] = new_child
        self.nodes[victim]["pids"].append(new_child.pid)
        fault.update({"follower_restart_wall": restart_wall, "follower_restart_mono_ns": restart_ns,
                      "follower_restart_pid": new_child.pid,
                      "follower_restart_log": f"logs/node{victim}.restart.log"})
        self.report["pids"]["nodes"][victim]["pids"].append(new_child.pid)
        self.report["pids"]["nodes"][victim]["restart_pid"] = new_child.pid
        self.event("follower_restarted", node=victim, pid=new_child.pid,
                   after_kill_ms=round((restart_ns - kill_ns) / 1e6, 1))

        ready_deadline = time.monotonic() + 30.0
        restart_ready_ns = None
        while time.monotonic() < ready_deadline:
            self.require(new_child.alive(), "follower_restart",
                         f"restarted follower {victim} exited early (code {new_child.poll()}); log={new_child.log_path}")
            if http_status(self._node_http(victim, "/readyz")) == 200:
                restart_ready_ns = time.monotonic_ns()
                break
            time.sleep(0.05)
        self.require(restart_ready_ns is not None, "follower_restart",
                     f"restarted follower {victim} did not reach /readyz 200 within 30s; log={new_child.log_path}")
        fault["restart_ready_after_kill_ms"] = round((restart_ready_ns - kill_ns) / 1e6, 1)
        fault["restart_to_ready_ms"] = round((restart_ready_ns - restart_ns) / 1e6, 1)
        self.event("follower_ready", node=victim, pid=new_child.pid,
                   since_restart_ms=fault["restart_to_ready_ms"], since_kill_ms=fault["restart_ready_after_kill_ms"])
        statuses, conv_ok, reasons = self._wait_converged(timeout_s=30.0)
        converged_ns = time.monotonic_ns()
        self._record_convergence(statuses, conv_ok, reasons, prefix="final")
        self.require(conv_ok, "convergence",
                     "cluster did not converge after restarting the follower: " + "; ".join(reasons))
        fault["restart_to_converged_ms"] = round((converged_ns - restart_ns) / 1e6, 1)
        fault["kill_to_converged_ms"] = round((converged_ns - kill_ns) / 1e6, 1)
        fault["final_status"] = statuses
        self.event("converged", leader_port=self.ports["nodes"][leader_node],
                   kill_to_converged_ms=fault["kill_to_converged_ms"],
                   restart_to_converged_ms=fault["restart_to_converged_ms"])
        self.report["checks"]["follower_recovered"] = {
            "ok": True,
            "detail": (f"restarted follower node {victim} ready in {fault['restart_to_ready_ms']} ms; "
                       f"cluster converged {fault['restart_to_converged_ms']} ms after restart "
                       f"({fault['kill_to_converged_ms']} ms after kill)"),
        }
        self._check_invariants("invariant")

    def scenario_delay_jitter(self) -> None:
        assert self.ctl is not None
        delay = self._delay_ms()
        jitter = self._jitter_ms()
        before = self.all_proxy_states()
        for link in LINKS:
            self.post_proxy_fault(link, {"mode": "pass", "delay_ms": delay, "jitter_ms": jitter})
        configured_ns = time.monotonic_ns()
        self.event("delay_jitter_configured", delay_ms=delay, jitter_ms=jitter,
                   links=[self.proxies[link]["link"] for link in LINKS], delay_mono_ns=configured_ns)
        configured = self.all_proxy_states()
        for link in LINKS:
            name = self.proxies[link]["link"]
            st = configured[name]
            self.require(st["mode"] == "pass" and st["delay_ms"] == delay and st["jitter_ms"] == jitter,
                         "delay_jitter", f"proxy {name} did not keep delay/jitter config: {st}")
        self._start_workload()
        wait_s = max(40.0, self._client_timeout_ms() / 1000.0 * 3 + 20.0)
        client_rc = self._finish_workload(wait_s)
        self._evaluate_workload(client_rc, allow_unknown=False, allow_failed=False)
        statuses, conv_ok, reasons = self._wait_converged(timeout_s=30.0)
        self._record_convergence(statuses, conv_ok, reasons, prefix="")
        self.require(conv_ok, "convergence",
                     "cluster did not converge after the delay-jitter workload: " + "; ".join(reasons))
        final_states = self.all_proxy_states()
        link_entries: dict[str, dict] = {}
        problems: list[str] = []
        delayed_links = 0
        for link in LINKS:
            name = self.proxies[link]["link"]
            st = final_states[name]
            entry = {"mode": st["mode"], "delay_ms": st["delay_ms"], "jitter_ms": st["jitter_ms"],
                     "delayed_chunks": st["delayed_chunks"], "delay_total_ms": st["delay_total_ms"],
                     "delay_min_ms": st["delay_min_ms"], "delay_max_ms": st["delay_max_ms"],
                     "bytes": st["bytes"], "connections": st["connections"]}
            link_entries[name] = entry
            if st["mode"] != "pass" or st["delay_ms"] != delay or st["jitter_ms"] != jitter:
                problems.append(f"{name}: config drifted: {st}")
            before_bytes = before[name].get("bytes", {"c2s": 0, "s2c": 0})
            forwarded = ((int(st["bytes"]["c2s"]) - int(before_bytes.get("c2s", 0)))
                         + (int(st["bytes"]["s2c"]) - int(before_bytes.get("s2c", 0))))
            entry["forwarded_since_config"] = forwarded
            if forwarded > 0 and st["delayed_chunks"] <= 0:
                problems.append(f"{name}: forwarded {forwarded} bytes since config with "
                                f"delayed_chunks={st['delayed_chunks']}")
            if st["delayed_chunks"] > 0:
                delayed_links += 1
                if st["delay_total_ms"] < st["delayed_chunks"] * delay - 1e-6:
                    problems.append(f"{name}: delay_total_ms={st['delay_total_ms']} < chunks*delay")
                if st["delay_max_ms"] > delay + jitter + 1e-6:
                    problems.append(f"{name}: delay_max_ms={st['delay_max_ms']} > delay+jitter={delay + jitter}")
                if st["delay_min_ms"] is None or st["delay_min_ms"] < delay - 1e-6:
                    problems.append(f"{name}: delay_min_ms={st['delay_min_ms']} < delay={delay}")
        # Raft is leader-driven: steady traffic uses the leader's outbound proxy to each follower
        # (request c2s + response s2c on the same proxy), so a 3-node cluster needs >= 2 delayed links.
        if delayed_links < 2:
            problems.append(f"only {delayed_links} links forwarded delayed traffic "
                            "(expected >= 2: leader outbound to each follower)")
        delay_ok = not problems
        self.report["checks"]["delay_jitter_injection"] = {
            "ok": delay_ok,
            "detail": (f"all 6 proxies configured delay_ms={delay:g}, jitter_ms={jitter:g}; {delayed_links} links "
                       "forwarded delayed traffic within [delay, delay+jitter] and reported non-zero delay counters"
                       if delay_ok else "; ".join(problems)),
            "links": link_entries,
        }
        self.require(delay_ok, "delay_jitter", "; ".join(problems))
        stats = self.report["operations"]
        fault = {
            "kind": "delay-jitter", "delay_ms": delay, "jitter_ms": jitter,
            "configured_mono_ns": configured_ns, "proxy_links_before": before,
            "proxy_links_final": final_states,
            "total_delayed_chunks": sum(st["delayed_chunks"] for st in final_states.values()),
            "total_delay_ms": round(sum(st["delay_total_ms"] for st in final_states.values()), 3),
            "max_observed_delay_ms": max(st["delay_max_ms"] for st in final_states.values()),
            "client_retries": stats.get("retries"), "ops_with_retries": stats.get("ops_with_retries"),
            "delayed_links": delayed_links,
        }
        self.report["fault"] = fault
        self.report["checks"]["fault_injection"] = {
            "ok": True,
            "detail": (f"delay_ms={delay:g} jitter_ms={jitter:g} on all 6 links (mode=pass); "
                       f"{fault['total_delayed_chunks']} chunks delayed across {delayed_links} links, total "
                       f"{fault['total_delay_ms']} ms, max draw {fault['max_observed_delay_ms']} ms; "
                       f"retries={stats.get('retries')}"),
        }
        self._check_invariants("invariant")

    def _fill_rto(self, fault: dict, ok_ops: list[dict], old_leader: int, new_leader: int) -> None:
        assert self.kill_ns is not None
        after = [op for op in ok_ops if op.get("node") != old_leader and int(op.get("end_ns", 0)) >= self.kill_ns]
        after.sort(key=lambda op: int(op["end_ns"]))
        writes_after = [op for op in after if op.get("kind") == "write"]

        def describe(op: dict | None) -> dict | None:
            if op is None:
                return None
            return {"op_id": op["op_id"], "kind": op["kind"], "node": op["node"], "port": op["port"],
                    "attempts": op.get("attempts"), "start_ns": op["start_ns"], "end_ns": op["end_ns"],
                    "after_kill_ms": round((int(op["end_ns"]) - self.kill_ns) / 1e6, 1)}

        first_op = after[0] if after else None
        first_write = writes_after[0] if writes_after else None
        fault["first_ok_op_after_kill"] = describe(first_op)
        fault["first_ok_write_after_kill"] = describe(first_write)
        fault["rto_ms"] = round((int(first_write["end_ns"]) - self.kill_ns) / 1e6, 1) if first_write else None
        fault["first_op_rto_ms"] = round((int(first_op["end_ns"]) - self.kill_ns) / 1e6, 1) if first_op else None
        fault["rto_definition"] = ("rto_ms = end_ns of the first successful write served by a node other than the "
                                   "old leader minus kill_ns; first_op_rto_ms uses the first successful op of any kind")
        fault["new_leader_served_ops"] = sum(1 for op in ok_ops if op.get("node") == new_leader and int(op.get("end_ns", 0)) >= self.kill_ns)
        if first_write is None:
            raise Failure("rto", "no successful write on the new leader after the kill (workload did not recover)")

    def _observe_new_leader(self) -> None:
        assert self.ctl is not None
        old_leader_port = self.report["fault"]["old_leader_port"]
        if self.new_leader_port is None:
            port = self.ctl.leader()
            if port is not None and port != old_leader_port and port in self.ports["nodes"]:
                self.new_leader_port = port
                self.new_leader_observed_ns = time.monotonic_ns()
                self.event("new_leader_observed", node=self.ports["nodes"].index(port), port=port,
                           after_kill_ms=round((self.new_leader_observed_ns - self.kill_ns) / 1e6, 1))
        elif self.new_leader_ready_ns is None:
            query_ok, _ = self.ctl.query("k")
            if query_ok:
                self.new_leader_ready_ns = time.monotonic_ns()
                self.event("new_leader_query_ready", port=self.new_leader_port,
                           after_kill_ms=round((self.new_leader_ready_ns - self.kill_ns) / 1e6, 1))

    def _mono_to_wall(self, mono_ns: int | None) -> str | None:
        if mono_ns is None:
            return None
        delta_s = (mono_ns - time.monotonic_ns()) / 1e9
        return (datetime.datetime.now(datetime.timezone.utc).astimezone() +
                datetime.timedelta(seconds=delta_s)).isoformat(timespec="milliseconds")

    def _wait_converged(self, timeout_s: float) -> tuple[list[dict], bool, list[str]]:
        assert self.ctl is not None
        deadline = time.monotonic() + timeout_s
        statuses: list[dict] = []
        reasons: list[str] = ["no status polled"]
        while time.monotonic() < deadline:
            statuses = self._poll_statuses_tracked()
            ok, reasons = evaluate_convergence(statuses, self.ports["nodes"])
            if ok:
                return statuses, True, []
            time.sleep(0.1)
        return statuses, False, reasons

    def _record_convergence(self, statuses: list[dict], ok: bool, reasons: list[str], prefix: str) -> None:
        conv = self.report.get("convergence")
        if not isinstance(conv, dict):
            conv = {}
            self.report["convergence"] = conv
        entry = {"ok": ok, "reasons": reasons, "nodes": statuses}
        if prefix:
            conv.update({f"{prefix}_ok": ok, f"{prefix}_reasons": reasons, f"{prefix}_nodes": statuses})
        else:
            conv.update({"ok": ok, "reasons": reasons, "final_reasons": reasons, "nodes": statuses})
        conv["final_ok"] = ok
        self.report["checks"]["convergence"] = {
            "ok": ok,
            "detail": ("all 3 nodes reachable, one leader, identical term/log/commit, log == commit"
                       if ok else "; ".join(reasons)),
        }

    # ---- finalization -------------------------------------------------------------
    def collect_artifacts_and_cleanup(self) -> None:
        report = self.report
        warnings = report["cleanup_warnings"]
        # Kernel netns backend: snapshot final qdisc/filter/tc state before teardown.
        if self.network == "netns" and self.netns_active:
            try:
                final_dump = self._netns_dump()
                self.report.setdefault("netns", {})["final_dump"] = final_dump
                with open(self.out_dir / "netns_state_final.json", "w", encoding="utf-8", newline="\n") as handle:
                    json.dump(final_dump, handle, indent=2, ensure_ascii=False)
                    handle.write("\n")
            except Exception as exc:  # noqa: BLE001
                warnings.append(f"netns_state_final.json: {exc}")
        # Snapshot proxy states while the proxies are still alive.
        proxy_states: dict = {}
        for info in self.proxies.values():
            try:
                status, body = http_get_json(f"http://127.0.0.1:{info['control']}/state", timeout=0.8)
                proxy_states[info["link"]] = body if status == 200 else {"error": f"HTTP {status}"}
            except Exception as exc:  # noqa: BLE001
                proxy_states[info["link"]] = {"error": f"{type(exc).__name__}: {exc}"}
        if proxy_states:
            self.proxy_states = proxy_states
            report["proxy_state_final"] = proxy_states
            try:
                with open(self.out_dir / "proxy_state_final.json", "w", encoding="utf-8", newline="\n") as handle:
                    json.dump(proxy_states, handle, indent=2, ensure_ascii=False)
                    handle.write("\n")
            except Exception as exc:  # noqa: BLE001
                warnings.append(f"proxy_state_final.json: {exc}")

        # Stop every child process group (already-dead ones are no-ops).
        exit_codes: dict = {}
        for child in reversed(self.children):
            try:
                child.stop()
            except Exception as exc:  # noqa: BLE001
                warnings.append(f"stop {child.name}: {exc}")
            exit_codes[child.name] = child.proc.poll()
        report["child_exit_codes"] = exit_codes

        # Tear down the network namespaces/bridge/qdiscs after the node processes are gone.
        if self.network == "netns" and self.netns_active and self.netns.get("tag"):
            try:
                teardown = self._netns_call("teardown", self.netns["tag"], timeout=60.0)
                self.netns["teardown_output"] = teardown.stdout.strip()
                self.netns["teardown_rc"] = teardown.returncode
                if teardown.returncode != 0:
                    warnings.append(f"netns teardown rc={teardown.returncode}: {teardown.stderr.strip()}")
                self.netns_active = False
            except Exception as exc:  # noqa: BLE001
                warnings.append(f"netns teardown: {exc}")

        # Copy logs out of the work dir before it may be deleted.
        try:
            if self.work_dir.is_dir():
                src_logs = self.work_dir / "logs"
                if src_logs.is_dir():
                    dst_logs = self.out_dir / "logs"
                    dst_logs.mkdir(parents=True, exist_ok=True)
                    for item in sorted(src_logs.iterdir()):
                        if item.is_file():
                            shutil.copy2(item, dst_logs / item.name)
        except Exception as exc:  # noqa: BLE001
            warnings.append(f"copy logs: {exc}")
        for child in self.children:
            child.close()

        keep = report["result"] not in ("PASS", "SKIP") or bool(self.args.keep_work)
        report["work_kept"] = keep
        report["work_removed"] = False
        if not keep:
            try:
                shutil.rmtree(self.work_dir)
                report["work_removed"] = not self.work_dir.exists()
                if not report["work_removed"]:
                    warnings.append(f"work dir still exists after rmtree: {self.work_dir}")
            except Exception as exc:  # noqa: BLE001
                warnings.append(f"remove work dir: {exc}")

    def write_report(self) -> None:
        report = self.report
        report["finished_at"] = iso_now()
        report["duration_ms"] = round((time.monotonic() - self._mono_start) * 1000, 1)
        artifacts: list[str] = []
        for path in sorted(self.out_dir.rglob("*")) if self.out_dir.is_dir() else []:
            if path.is_file():
                artifacts.append(path.relative_to(self.out_dir).as_posix())
        for name in ("report.md", "report.json"):
            if name not in artifacts:
                artifacts.append(name)
        report["artifacts"] = {"dir": str(self.out_dir), "files": sorted(artifacts)}
        report["pids"]["nodes"] = [
            {"id": node["id"], "pids": node.get("pids", []), "current_pid": node.get("pids", [None])[-1],
             "port": node["port"], "metrics_port": node["metrics_port"], "peers": node.get("peers"),
             "log": node.get("log")}
            for node in report["pids"]["nodes"]
        ]
        try:
            (self.out_dir / "report.json").write_text(
                json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
            (self.out_dir / "report.md").write_text(render_markdown(report), encoding="utf-8")
        except Exception as exc:  # noqa: BLE001
            print(f"warning: failed to write report: {exc}", file=sys.stderr)


def _md(value) -> str:
    return "n/a" if value is None else str(value)


def render_netns_fault_section(add, r: dict) -> None:
    """Render netns/tc-netem fault evidence for --network netns runs."""
    fault = r["fault"]
    kind = fault.get("kind") or "netns"
    add(f"## Kernel netem/tc fault evidence ({kind})")
    add("")
    if kind == "netem-delay-jitter":
        add(f"- Command: `{fault.get('tc_spec')}`")
        add(f"- Applied at monotonic `{fault.get('configured_mono_ns')}`; client retries={fault.get('client_retries')} "
            f"(ops with attempts>1: {fault.get('ops_with_retries')})")
        add("")
        add("| node | ns veth | root qdisc | delay ms | jitter ms | packets | bytes | drops |")
        add("|---|---|---|---|---|---|---|---|")
        for row in fault.get("nodes") or []:
            for qdisc in row.get("ns_qdiscs") or []:
                if qdisc.get("kind") == "netem":
                    add(f"| {row['node']} | `{row['ns_veth']}` | netem | {qdisc.get('delay_ms')} | "
                        f"{qdisc.get('jitter_ms')} | {qdisc.get('packets')} | {qdisc.get('bytes')} | "
                        f"{qdisc.get('drops')} |")
    elif kind == "netem-loss-reorder-dup":
        add(f"- Command: `{fault.get('tc_spec')}`")
        add(f"- Applied at monotonic `{fault.get('configured_mono_ns')}`; tc packets={fault.get('packets')}, "
            f"tc drops={fault.get('drops')}; client retries={fault.get('client_retries')}, "
            f"ops with attempts>1={fault.get('ops_with_retries')}, unknown={fault.get('unknown')}, "
            f"failed={fault.get('failed')}")
        add("")
        add("| node | ns veth | root qdisc | delay ms | loss | reorder | duplicate | packets | bytes | drops |")
        add("|---|---|---|---|---|---|---|---|---|---|")
        for row in fault.get("nodes") or []:
            for qdisc in row.get("ns_qdiscs") or []:
                if qdisc.get("kind") == "netem":
                    add(f"| {row['node']} | `{row['ns_veth']}` | netem | {qdisc.get('delay_ms')} | "
                        f"{qdisc.get('loss')} | {qdisc.get('reorder')} | {qdisc.get('duplicate')} | "
                        f"{qdisc.get('packets')} | {qdisc.get('bytes')} | {qdisc.get('drops')} |")
    elif kind in PARTITION_SCENARIOS:
        add(f"- Minority node **{fault.get('minority_node')}** (was leader before cut: "
            f"{fault.get('minority_was_leader')}) · majority nodes {fault.get('majority_nodes')} · baseline "
            f"leader node {fault.get('leader_before')}")
        add(f"- Cut at **{fault.get('cut_wall')}** (monotonic `{fault.get('cut_mono_ns')}`) after "
            f"{fault.get('ok_writes_before_cut')} successful writes; `tc` drops (loss 100% band) settled="
            f"{fault.get('partition_drops_settled')} -> during={fault.get('partition_drops_during')}")
        add("- Rules installed by `netns_netem.sh partition`:")
        for line in fault.get("tc_partition_rules") or []:
            add(f"  - `{line}`")
        add(f"- Minority baseline term/log/commit: {fault.get('minority_baseline')}; max observed commit="
            f"{fault.get('minority_max_commit')}, max observed log={fault.get('minority_max_log')}")
        qp = fault.get("isolated_leader_query_probe")
        if qp:
            add(f"- Isolated old-leader linearizable read probe rejected: {qp.get('rejected')} "
                f"(exit {qp.get('exit_code')}, +{qp.get('at_ms_after_cut')} ms after cut): `{qp.get('output')}`")
        probe = fault.get("minority_propose_probe")
        if probe:
            add(f"- Minority propose probe rejected: {probe.get('rejected')} (exit {probe.get('exit_code')}, "
                f"role {probe.get('role_at_probe')}, term {probe.get('term_at_probe')}): `{probe.get('output')}`")
        add(f"- Majority leader after cut: node **{fault.get('majority_leader')}** "
            f"(port {fault.get('majority_leader_port')}, term {fault.get('majority_leader_term')}), observed "
            f"+{_md(fault.get('majority_leader_observed_after_cut_ms'))} ms, query-ready "
            f"+{_md(fault.get('majority_leader_ready_after_cut_ms'))} ms after cut")
        add(f"- Majority ok ops after cut: {fault.get('majority_ok_ops_after_cut')} "
            f"({fault.get('majority_ok_writes_after_cut')} writes); **RTO = {_md(fault.get('rto_ms'))} ms**; "
            f"first-op latency = {_md(fault.get('first_op_rto_ms'))} ms")
        add(f"- RTO definition: {fault.get('rto_definition')}")
        stats = r.get("operations") or {}
        add(f"- Client ops: ok={stats.get('ok')}, failed={stats.get('failed')}, unknown={stats.get('unknown')} "
            f"(writes failed/unknown={stats.get('writes_failed')}/{stats.get('writes_unknown')}); "
            f"retries={stats.get('retries')}, ops_with_retries={stats.get('ops_with_retries')}")
        add(f"- Healed at {fault.get('heal_wall')}; tc rules removed (checked by dump); convergence "
            f"{fault.get('heal_to_converged_ms')} ms after heal ({fault.get('cut_to_converged_ms')} ms after cut)")
        settled = fault.get("netem_partition_settled") or {}
        during = fault.get("netem_partition_during") or {}
        if settled and during:
            add("")
            add("| node | side | veth | tc qdisc (settled) | packets settled -> during | bytes settled -> during | drops settled -> during |")
            add("|---|---|---|---|---|---|---|")
            for side, veth_key, dump_key in (("ns", "ns_veth", "ns_qdisc"), ("host", "host_veth", "host_qdisc")):
                def row_for(dump: dict, node_id: int) -> list[dict]:
                    for node in dump.get("nodes") or []:
                        if node.get("id") == node_id:
                            return [q for q in (node.get(dump_key) or []) if isinstance(q, dict)]
                    return []
                for node_id in range(NODE_COUNT):
                    s_rows = row_for(settled, node_id)
                    d_rows = row_for(during, node_id)
                    s_netem = [q for q in s_rows if q.get("kind") == "netem"]
                    d_netem = [q for q in d_rows if q.get("kind") == "netem"]
                    s_q = s_netem[0] if s_netem else (s_rows[0] if s_rows else {})
                    d_q = d_netem[0] if d_netem else (d_rows[0] if d_rows else {})
                    veth = next((n.get(veth_key) for n in (settled.get("nodes") or []) if n.get("id") == node_id), "")
                    add(f"| {node_id} | {side} | `{veth}` | {_md(d_q.get('kind') or s_q.get('kind'))} | "
                        f"{int(to_float(s_q.get('packets')))} -> {int(to_float(d_q.get('packets')))} | "
                        f"{int(to_float(s_q.get('bytes')))} -> {int(to_float(d_q.get('bytes')))} | "
                        f"{int(to_float(s_q.get('drops')))} -> {int(to_float(d_q.get('drops')))} |")
    add("")


def render_fault_section(add, r: dict) -> None:
    """Render the scenario-specific fault section of report.md."""
    if r.get("network") == "netns":
        render_netns_fault_section(add, r)
        return
    fault = r["fault"]
    kind = fault.get("kind") or ("kill-leader" if "old_leader" in fault else "unknown")
    add(f"## Fault injection timeline and invariants ({kind})")
    add("")
    if kind in ("kill-leader", "dedup-kill-leader"):
        add(f"- Old leader: node **{fault['old_leader']}** (port {fault['old_leader_port']}, pid {fault['old_leader_pid']})")
        add(f"- `SIGKILL` at **{fault['kill_wall']}** (monotonic `{fault['kill_mono_ns']}`), after "
            f"{fault.get('ok_writes_before_kill')} successful writes; old leader exit code {fault.get('old_leader_exit_code')}")
        add(f"- New leader: node **{fault.get('new_leader')}** (port {fault.get('new_leader_port')})")
        add(f"  - first observed by polling: {_md(fault.get('new_leader_observed_after_kill_ms'))} ms after kill")
        add(f"  - query-ready observed: {_md(fault.get('new_leader_query_ready_after_kill_ms'))} ms after kill")
        first_op = fault.get("first_ok_op_after_kill")
        first_write = fault.get("first_ok_write_after_kill")
        if first_op:
            add(f"- First successful op on another node after the kill: op #{first_op['op_id']} ({first_op['kind']}, "
                f"node {first_op['node']}, attempts {first_op['attempts']}) ended {first_op['after_kill_ms']} ms after kill")
        if first_write:
            add(f"- First successful write on another node after the kill: op #{first_write['op_id']} "
                f"(node {first_write['node']}, attempts {first_write['attempts']}) ended {first_write['after_kill_ms']} ms after kill")
        add(f"- **RTO = {_md(fault.get('rto_ms'))} ms** (first successful write on the new leader after the kill); "
            f"first-op latency = {_md(fault.get('first_op_rto_ms'))} ms")
        add(f"- Definition: {fault.get('rto_definition')}")
        add(f"- Ops served by the new leader after the kill: {fault.get('new_leader_served_ops')}")
        add(f"- Old leader restarted: pid {fault.get('old_leader_restart_pid')} at {fault.get('old_leader_restart_wall')} "
            f"(+{fault.get('restart_ready_after_kill_ms')} ms after kill); `/readyz` 200 after "
            f"{fault.get('restart_to_ready_ms')} ms; full convergence {fault.get('restart_to_converged_ms')} ms after restart "
            f"({fault.get('kill_to_converged_ms')} ms after kill)")
    elif kind == "kill-follower":
        restart_after_kill = round((fault.get("follower_restart_mono_ns", 0) - fault.get("kill_mono_ns", 0)) / 1e6, 1)
        add(f"- Killed follower: node **{fault['killed_follower']}** (port {fault['killed_follower_port']}, "
            f"pid {fault['killed_follower_pid']})")
        add(f"- `SIGKILL` at **{fault['kill_wall']}** (monotonic `{fault['kill_mono_ns']}`), after "
            f"{fault.get('ok_writes_before_kill')} successful writes; exit code {fault.get('killed_follower_exit_code')}")
        add(f"- Leader unchanged: node **{fault.get('leader')}** (port {fault.get('leader_port')}); leaders observed "
            f"while follower dead: {fault.get('observed_leaders_during_fault')}; unreachable observed: "
            f"{fault.get('observed_unreachable_nodes')}")
        add(f"- Follower restarted: pid {fault.get('follower_restart_pid')} at {fault.get('follower_restart_wall')} "
            f"(+{restart_after_kill} ms after kill); `/readyz` 200 after {fault.get('restart_to_ready_ms')} ms; "
            f"full convergence {fault.get('restart_to_converged_ms')} ms after restart "
            f"({fault.get('kill_to_converged_ms')} ms after kill)")
    elif kind in PARTITION_SCENARIOS:
        add(f"- Minority node **{fault['minority_node']}** (was leader before cut: {fault.get('minority_was_leader')}) · "
            f"majority nodes {fault.get('majority_nodes')} · baseline leader node {fault.get('leader_before')}")
        add(f"- Cut at **{fault.get('cut_wall')}** (monotonic `{fault.get('cut_mono_ns')}`) after "
            f"{fault.get('ok_writes_before_cut')} successful writes")
        add(f"- Cut links (proxy mode=reset, both directions): {fault.get('links_cut')}; rejected_connections "
            f"before={fault.get('rejected_before_cut')}, at cut evidence={fault.get('rejected_at_cut_evidence')}")
        add(f"- Minority baseline term/log/commit: {fault.get('minority_baseline')}; max observed commit="
            f"{fault.get('minority_max_commit')}, max observed log={fault.get('minority_max_log')}")
        probe = fault.get("minority_propose_probe")
        if probe:
            add(f"- Minority propose probe rejected: {probe.get('rejected')} (exit {probe.get('exit_code')}, "
                f"role {probe.get('role_at_probe')}, term {probe.get('term_at_probe')}): `{probe.get('output')}`")
        qp = fault.get("isolated_leader_query_probe")
        if qp:
            add(f"- Isolated old-leader linearizable read probe rejected: {qp.get('rejected')} "
                f"(exit {qp.get('exit_code')}, +{qp.get('at_ms_after_cut')} ms after cut): `{qp.get('output')}`")
        add(f"- Majority leader after cut: node **{fault.get('majority_leader')}** "
            f"(port {fault.get('majority_leader_port')}, term {fault.get('majority_leader_term')}), observed "
            f"+{_md(fault.get('majority_leader_observed_after_cut_ms'))} ms, query-ready "
            f"+{_md(fault.get('majority_leader_ready_after_cut_ms'))} ms after cut")
        add(f"- Majority ok ops after cut: {fault.get('majority_ok_ops_after_cut')} "
            f"({fault.get('majority_ok_writes_after_cut')} writes); **RTO = {_md(fault.get('rto_ms'))} ms**; "
            f"first-op latency = {_md(fault.get('first_op_rto_ms'))} ms")
        fw = fault.get("first_ok_write_after_cut")
        if fw:
            add(f"- First successful write served by majority after cut: op #{fw['op_id']} (node {fw['node']}, "
                f"attempts {fw['attempts']}) ended {fw['after_cut_ms']} ms after cut")
        add(f"- RTO definition: {fault.get('rto_definition')}")
        fb = fault.get("cut_links_bytes_frozen") or {}
        if fb:
            add("")
            add("| cut link | settled bytes c2s/s2c | during bytes c2s/s2c | rejected settled -> during |")
            add("|---|---|---|---|")
            for name, value in fb.items():
                add(f"| {name} | {value['settled_bytes']['c2s']}/{value['settled_bytes']['s2c']} | "
                    f"{value['during_bytes']['c2s']}/{value['during_bytes']['s2c']} | "
                    f"{value.get('rejected_settled')} -> {value.get('rejected_during')} |")
        up = fault.get("uncut_majority_links_progress") or {}
        if up:
            add("")
            add("Majority-majority link byte progress during partition: " + ", ".join(
                f"`{k}`: c2s+{v['delta']['c2s']}/s2c+{v['delta']['s2c']}" for k, v in up.items()))
        add("")
        add(f"- Healed at {fault.get('heal_wall')}; convergence {fault.get('heal_to_converged_ms')} ms after heal "
            f"({fault.get('cut_to_converged_ms')} ms after cut); links after heal: "
            f"{sorted((fault.get('proxy_links_after_heal') or {}).keys())} mode=pass")
        stats = r.get("operations") or {}
        add(f"- Client ops: ok={stats.get('ok')}, failed={stats.get('failed')}, unknown={stats.get('unknown')} "
            f"(writes failed/unknown={stats.get('writes_failed')}/{stats.get('writes_unknown')}); "
            f"retries={stats.get('retries')}, ops_with_retries={stats.get('ops_with_retries')}")
    elif kind == "delay-jitter":
        add(f"- Proxy `delay_ms={fault.get('delay_ms')}` `jitter_ms={fault.get('jitter_ms')}` set on all 6 links "
            f"at monotonic `{fault.get('configured_mono_ns')}` (mode stays pass)")
        add(f"- Delayed chunks total: {fault.get('total_delayed_chunks')} across {fault.get('delayed_links')} links; "
            f"total added delay {fault.get('total_delay_ms')} ms; max draw {fault.get('max_observed_delay_ms')} ms")
        add(f"- Client retries during delay: {fault.get('client_retries')} "
            f"(ops with attempts>1: {fault.get('ops_with_retries')})")
        states = fault.get("proxy_links_final") or {}
        add("")
        add("| link | delay_ms | jitter_ms | delayed chunks | delay total ms | min draw ms | max draw ms | bytes c2s/s2c |")
        add("|---|---|---|---|---|---|---|---|")
        for name, st in states.items():
            add(f"| {name} | {st.get('delay_ms')} | {st.get('jitter_ms')} | {st.get('delayed_chunks')} | "
                f"{st.get('delay_total_ms')} | {st.get('delay_min_ms')} | {st.get('delay_max_ms')} | "
                f"{st['bytes']['c2s']}/{st['bytes']['s2c']} |")
    add("")


def render_dedup_section(add, r: dict) -> None:
    dedup = r.get("dedup") or {}
    add("## SQL request_id dedup verification (`verification.json`)")
    add("")
    add(f"- Unique logical INSERT requests: {dedup.get('expected_unique_requests')} · unique request_ids: "
        f"{dedup.get('unique_request_ids')} · contiguous 1..N: {dedup.get('request_ids_contiguous_1_to_n')}")
    add(f"- Final `SELECT COUNT(*) FROM dedup`: **{dedup.get('observed_count')}**")
    verification = dedup.get("verification") or {}
    verify = verification.get("verify") or {}
    add(f"- Verification query: `{verify.get('sql')}` success={verify.get('success')} "
        f"attempts={verify.get('attempts')} raw output={verify.get('output')!r}")
    replay = verification.get("replay") or {}
    add(f"- Same-request_id replay: {replay.get('successes')}/{replay.get('requested')} returned success "
        f"(attempts={replay.get('attempts')})")
    items = replay.get("items") or []
    if items:
        add("")
        add("| replayed op_id | request_id | SQL | success | attempts | output |")
        add("|---|---|---|---|---|---|")
        for item in items:
            add(f"| {item.get('op_id')} | {item.get('request_id')} | "
                f"`{str(item.get('sql', '')).replace('|', '/')}` | {item.get('success')} | "
                f"{item.get('attempts')} | `{str(item.get('output', '')).strip()}` |")
    add("")
    add("The dedup workload is a grow-only set, not a single-register history, so lincheck is not applicable; "
        "correctness is the unique-request count equality plus successful same-request_id replays and no duplicate "
        "primary key execution (a duplicate INSERT would fail the statement and fence the replica).")
    add("")


def render_netns_state_section(add, r: dict) -> None:
    netns = r.get("netns") or {}
    add("## Kernel network namespace and tc state")
    add("")
    add(f"- Tag `{netns.get('tag')}` · bridge `{netns.get('bridge')}` · host IP `{netns.get('host_ip')}` · "
        f"subnet `{netns.get('cidr')}`")
    add(f"- Probe: `{netns.get('probe_output')}`")
    add(f"- Setup: `{netns.get('setup_output')}`")
    dump = netns.get("final_dump") or {}
    if dump.get("nodes"):
        add("")
        add("| node | netns | ns veth | host veth | IP | interface | root qdisc | netem config | packets | bytes | drops | filters |")
        add("|---|---|---|---|---|---|---|---|---|---|---|---|")
        for node in dump.get("nodes") or []:
            for side, qdisc_key, filter_key in (("ns", "ns_qdisc", "ns_filters"), ("host", "host_qdisc", "host_filters")):
                qdiscs = [q for q in (node.get(qdisc_key) or []) if isinstance(q, dict)]
                filters = node.get(filter_key) or []
                if not qdiscs:
                    qdiscs = [{}]
                for qdisc in qdiscs:
                    opts = qdisc.get("options") or {}
                    desc = ""
                    if qdisc.get("kind") == "netem":
                        delay = opts.get("delay") or {}
                        parts = []
                        if delay.get("delay"):
                            parts.append(f"delay={to_float(delay.get('delay')) * 1000:g}ms")
                        if delay.get("jitter"):
                            parts.append(f"jitter={to_float(delay.get('jitter')) * 1000:g}ms")
                        if (opts.get("loss-random") or {}).get("loss"):
                            parts.append(f"loss={to_float(opts['loss-random']['loss']) * 100:g}%")
                        if (opts.get("reorder") or {}).get("reorder"):
                            parts.append(f"reorder={to_float(opts['reorder']['reorder']) * 100:g}%")
                        if (opts.get("duplicate") or {}).get("duplicate"):
                            parts.append(f"duplicate={to_float(opts['duplicate']['duplicate']) * 100:g}%")
                        desc = " ".join(parts)
                    add(f"| {node.get('id')} | `{node.get('ns')}` | `{node.get('ns_veth')}` | `{node.get('host_veth')}` | "
                        f"{node.get('ip')} | {side} | {_md(qdisc.get('kind'))} | {desc or '-'} | "
                        f"{int(to_float(qdisc.get('packets')))} | {int(to_float(qdisc.get('bytes')))} | "
                        f"{int(to_float(qdisc.get('drops')))} | {len(filters)} |")
    add(f"- Raw tc JSON dumps are in `report.json` (`netns.final_dump` and fault evidence) and "
        f"`netns_state_final.json`.")
    add("")


def render_markdown(r: dict) -> str:
    lines: list[str] = []
    add = lines.append
    add(f"# Chaos run report — `{r['scenario']}` ({r.get('backend', 'kv')}/{r.get('network', 'proxy')}) — "
        f"{r['result']}")
    add("")
    if r.get("failure"):
        add(f"**FAILED** at stage `{r['failure']['stage']}`: {r['failure']['reason']}")
        add("")
    if r.get("skip_reason"):
        add(f"**SKIPPED (not executed)**: {r['skip_reason']}")
        add("")
    add(f"- Result: **RESULT: {r['result']}**")
    add(f"- Run id: `{r['run_id']}`")
    add(f"- Scenario: `{r['scenario']}` · seed: `{r['seed']}` · git SHA: `{r['git_sha']}`")
    add(f"- Backend: `{r.get('backend', 'kv')}` · network: `{r.get('network', 'proxy')}`")
    add(f"- Time: started {r['started_at']} · finished {r.get('finished_at')} · duration {_md(r.get('duration_ms'))} ms")
    work_fs = r["environment"].get("work_fs", {})
    add(f"- Environment: `{r['environment']['uname']}` · Python {r['environment']['python']} · "
        f"work dir filesystem: `{work_fs.get('type')}` on `{work_fs.get('mount')}`")
    add(f"- Build dir: `{r['build_dir']}`")
    add(f"- Work dir: `{r['work_dir']}` ({'removed after success' if r.get('work_removed') else 'kept'}; "
        f"--keep-work={r['config'].get('keep_work')})")
    add(f"- Output dir: `{r['out_dir']}`")
    add("")

    cfg = r.get("config", {})
    add("## Workload configuration")
    add("")
    if r.get("backend") == "sql" and r["scenario"] == "dedup":
        mix = "all ops are `INSERT INTO dedup VALUES (<request_id>, 'd<op_id>')` (writers; readers ignored)"
        shown_readers = 0
    elif r.get("backend") == "sql":
        mix = ("ceil(ops/2) `UPDATE kv SET v='<value>' WHERE k=1` + floor(ops/2) `SELECT v FROM kv WHERE k=1` "
               "shuffled by seed; value = `c<writer>-<seq>` padded with x to len(initial)")
        shown_readers = cfg.get("readers")
    else:
        mix = "ceil(ops/2) writes + floor(ops/2) reads shuffled by seed; value = `c<writer>-<seq>`"
        shown_readers = cfg.get("readers")
    add("| writers | readers | ops (total) | key | initial | per-op timeout (ms) | op delay (ms) | mix |")
    add("|---|---|---|---|---|---|---|---|")
    add(f"| {cfg.get('writers')} | {shown_readers} | {cfg.get('ops')} | `{cfg.get('key')}` | "
        f"`{cfg.get('initial')!r}` | {cfg.get('client_timeout_ms')} | {cfg.get('op_delay_ms')} | "
        f"{mix} |")
    add("")
    if cfg.get("kill_after_ok_writes"):
        add(f"- Kill after >= {cfg['kill_after_ok_writes']} successful writes "
            f"({'dedup' if r['scenario'] == 'dedup' else 'kill-leader'}).")
    if cfg.get("fault_after_ok_writes"):
        add(f"- Fault injected after >= {cfg['fault_after_ok_writes']} successful writes.")
    if cfg.get("minority"):
        add(f"- Split-brain minority selection: `{cfg['minority']}` (auto = node `seed % 3`).")
    if cfg.get("delay_ms") is not None:
        if r.get("network") == "netns":
            add(f"- Kernel netem delay/jitter: `delay {cfg.get('delay_ms'):g}ms {cfg.get('jitter_ms'):g}ms` on all "
                f"3 node namespace veths.")
        else:
            add(f"- Proxy delay/jitter: `delay_ms={cfg.get('delay_ms'):g}`, `jitter_ms={cfg.get('jitter_ms'):g}` "
                f"on all 6 directed links (mode stays pass).")
    if cfg.get("kill_after_ok_writes") or cfg.get("fault_after_ok_writes") or cfg.get("delay_ms") is not None:
        add("")

    ops = r.get("operations")
    add("## Operation statistics (from `history.jsonl`)")
    add("")
    if ops:
        add("| total | ok | failed | unknown | retries (extra attempts) | ops with attempts>1 | max attempts | writes ok/total | writes failed/unknown | reads ok/total | reads failed/unknown |")
        add("|---|---|---|---|---|---|---|---|---|---|---|")
        add(f"| {ops['total']} | {ops['ok']} | {ops['failed']} | {ops['unknown']} | {ops['retries']} | "
            f"{ops['ops_with_retries']} | {ops['max_attempts']} | {ops['writes_ok']}/{ops['writes_total']} | "
            f"{ops.get('writes_failed', 0)}/{ops.get('writes_unknown', 0)} | "
            f"{ops['reads_ok']}/{ops['reads_total']} | {ops.get('reads_failed', 0)}/{ops.get('reads_unknown', 0)} |")
    else:
        add("Workload statistics unavailable (the workload did not complete).")
    add("")

    add("## Checks")
    add("")
    add("| check | result | detail |")
    add("|---|---|---|")
    for name, check in r.get("checks", {}).items():
        add(f"| {name} | {'PASS' if check.get('ok') else 'FAIL'} | {str(check.get('detail', '')).replace('|', '/')} |")
    add("")

    fault = r.get("fault")
    if fault:
        render_fault_section(add, r)

    if r.get("membership"):
        import membership_reconfig
        membership_reconfig.render_membership_section(add, r)

    if r.get("dedup") is not None:
        render_dedup_section(add, r)
    else:
        lin = r.get("lincheck")
        add("## Linearizability check (`build-linux/bin/lincheck`)")
        add("")
        if lin:
            add(f"- Successful operations: {lin['successful_ops']} · history.txt ops: {lin.get('history_ops')} · "
                f"lincheck per-file limit: {lin['max_ops_per_file']} · verdict: **{lin['verdict']}**")
            add(f"- Note: {lin['note']}")
            full = lin.get("full_history") or {}
            add("")
            add(f"Direct run on `history.txt` ({full.get('ops')} ops): exit `{full.get('exit_code')}`")
            add("")
            add("```")
            add(full.get("stdout", ""))
            if full.get("stderr"):
                add(full["stderr"])
            add("```")
            add("")
            add(f"Checked runs ({len(lin.get('runs', []))}); coverage {lin.get('covered_ops')}/{lin.get('successful_ops')} "
                f"successful ops, complete={lin.get('coverage_complete')}:")
            add("")
            add("| file | ops | value-closed | exit | output | subset |")
            add("|---|---|---|---|---|---|")
            for run in lin.get("runs", []):
                output = (run.get("stdout", "") + " " + run.get("stderr", "")).strip().replace("|", "/")
                add(f"| `{run['file']}` | {run['ops']} | {run.get('value_closed')} | {run.get('exit_code')} | "
                    f"{output} | {str(run.get('description', '')).replace('|', '/')} |")
        elif r.get("result") == "SKIP":
            add("Not executed (run was skipped before any workload ran).")
        else:
            add("lincheck was not run (the workload stage did not complete).")
        add("")

    conv = r.get("convergence")
    add("## Cluster convergence (`raftctl --status`)")
    add("")
    if conv:
        def status_table(title: str, statuses: list[dict]) -> None:
            add(f"### {title}")
            add("")
            add("| node port | reachable | role | leader node id | term | log | commit |")
            add("|---|---|---|---|---|---|---|")
            for s in statuses:
                add(f"| {s['port']} | {s.get('reachable')} | {_md(s.get('role'))} | {_md(s.get('leader'))} | "
                    f"{_md(s.get('term'))} | {_md(s.get('log'))} | {_md(s.get('commit'))} |")
            add("")
        if "pre_kill" in conv:
            status_table("Before the kill", conv["pre_kill"])
        if "nodes" in conv:
            status_table("After the workload (healthy)", conv["nodes"])
        if "final_nodes" in conv:
            status_table("After the old leader restarted", conv["final_nodes"])
        add(f"- Final convergence: **{conv.get('final_ok')}**"
            + (f" — {'; '.join(conv.get('final_reasons') or [])}" if not conv.get("final_ok") else ""))
    else:
        add("No convergence snapshot was taken.")
    add("")

    if r.get("network") == "netns":
        render_netns_state_section(add, r)

    add("## Processes, ports and network state")
    add("")
    if r.get("network") == "netns":
        add("| node | netns | IP | Raft port | metrics port | pid(s) | peers | log |")
        add("|---|---|---|---|---|---|---|---|")
        netns_nodes = (r.get("ports", {}).get("netns") or {}).get("nodes") or []
        for node in r.get("pids", {}).get("nodes", []):
            net = netns_nodes[node["id"]] if node["id"] < len(netns_nodes) else {}
            add(f"| {node['id']} | `{net.get('ns')}` | {net.get('ip')} | {node['port']} | {node['metrics_port']} | "
                f"{', '.join(str(p) for p in node.get('pids', []))} | `{node.get('peers')}` | `{node.get('log')}` |")
        add("")
    else:
        add("| node | Raft port | metrics port | pid(s) | peers (own port + Qij) | log |")
        add("|---|---|---|---|---|---|")
        for node in r.get("pids", {}).get("nodes", []):
            add(f"| {node['id']} | {node['port']} | {node['metrics_port']} | "
                f"{', '.join(str(p) for p in node.get('pids', []))} | `{node.get('peers')}` | `{node.get('log')}` |")
        add("")
        add("| link | listen (Qij) | control | upstream | proxy pid | final mode | delay/jitter ms | delayed chunks (total ms) | bytes c2s / s2c | dropped bytes | connections (rejected) |")
        add("|---|---|---|---|---|---|---|---|---|---|---|")
        states = r.get("proxy_state_final") or {}
        for proxy in r.get("ports", {}).get("proxies", []):
            state = states.get(proxy["link"], {})
            byte_info = state.get("bytes", {}) if isinstance(state, dict) else {}
            add(f"| {proxy['link']} | {proxy['listen']} | {proxy['control']} | {proxy['upstream']} | "
                f"{_md(next((p['pid'] for p in r.get('pids', {}).get('proxies', []) if p['link'] == proxy['link']), None))} | "
                f"{_md(state.get('mode') if isinstance(state, dict) else None)} | "
                f"{_md(state.get('delay_ms') if isinstance(state, dict) else None)}/"
                f"{_md(state.get('jitter_ms') if isinstance(state, dict) else None)} | "
                f"{_md(state.get('delayed_chunks') if isinstance(state, dict) else None)} "
                f"({_md(state.get('delay_total_ms') if isinstance(state, dict) else None)}) | "
                f"{_md(byte_info.get('c2s'))} / {_md(byte_info.get('s2c'))} | {_md(state.get('dropped_bytes') if isinstance(state, dict) else None)} | "
                f"{_md(state.get('connections') if isinstance(state, dict) else None)} ({_md(state.get('rejected_connections') if isinstance(state, dict) else None)}) |")
        add("")
    client = r.get("pids", {}).get("chaos_client")
    if client:
        add(f"- chaos-client pid {client.get('pid')}; log `{client.get('log')}`; exit codes: `{r.get('child_exit_codes', {}).get('chaos-client')}`")
    if r.get("child_exit_codes"):
        add(f"- Child exit codes at cleanup: `{json.dumps(r['child_exit_codes'], ensure_ascii=False)}`")
    add("")

    add("## Timeline (selected events)")
    add("")
    add("| time (local) | monotonic ns | event | details |")
    add("|---|---|---|---|")
    for ev in r.get("timeline", []):
        detail_fields = {k: v for k, v in ev.items() if k not in ("event", "t_wall", "t_mono_ns")}
        detail = json.dumps(detail_fields, ensure_ascii=False) if detail_fields else ""
        add(f"| {ev['t_wall']} | {ev['t_mono_ns']} | {ev['event']} | {detail.replace('|', '/')[:400]} |")
    add("")

    add("## Artifacts")
    add("")
    add(f"Paths are relative to the output dir `{r['out_dir']}`:")
    add("")
    for name in r.get("artifacts", {}).get("files", []):
        add(f"- `{name}`")
    add("")

    add("## Limitations and notes")
    add("")
    for note in r.get("limitations", []):
        add(f"- {note}")
    if r.get("cleanup_warnings"):
        add("- Cleanup warnings: " + "; ".join(r["cleanup_warnings"]))
    add("")
    return "\n".join(lines) + "\n"


def parse_args(argv=None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Week-3 chaos orchestrator: 3 real Raft processes (replicationd KV or bustub-replica SQL) with "
                    "userspace TCP proxies (--network proxy) or kernel netns/tc netem faults (--network netns).")
    parser.add_argument("--scenario", required=True, choices=list(SCENARIOS))
    parser.add_argument("--backend", default="kv", choices=["kv", "sql"],
                        help="state machine/process backend: kv = replicationd (default), sql = bustub-replica")
    parser.add_argument("--network", default="proxy", choices=["proxy", "netns"],
                        help="fault injection backend: proxy = net_proxy.py per link (default), "
                             "netns = kernel network namespaces + tc netem (needs root; KV only)")
    parser.add_argument("--build-dir", default="build-linux",
                        help="CMake build dir containing bin/{replicationd,bustub-replica,raftctl,lincheck,chaos-client}")
    parser.add_argument("--out", default=None, help="report/output directory (default /tmp/chaos-runs/<runid>)")
    parser.add_argument("--work-root", default="/tmp",
                        help="parent directory of the per-run work dir chaos-<runid> (default /tmp; use /var/tmp for ext4 on WSL)")
    parser.add_argument("--seed", type=int, default=7)
    parser.add_argument("--writers", type=int, default=2)
    parser.add_argument("--readers", type=int, default=2)
    parser.add_argument("--ops", type=int, default=None,
                        help="total operations (default 100; membership-reconfig 900)")
    parser.add_argument("--keep-work", action="store_true", help="keep /tmp/chaos-<runid> even on success")
    parser.add_argument("--initial", default="", help="initial value of key k passed to chaos-client/lincheck (default empty)")
    parser.add_argument("--timeout-ms", type=int, default=None,
                        help="chaos-client per-operation retry deadline (default: 5000 healthy, 8000 kill-leader/"
                             "kill-follower/partition-follower, 15000 isolate-leader/split-brain/delay-jitter)")
    parser.add_argument("--op-delay-ms", type=int, default=None,
                        help="per-thread think time between operations (default: 0 healthy, 30 delay-jitter, 50 others)")
    parser.add_argument("--minority", default="auto", choices=["auto", "leader", "follower"],
                        help="split-brain-1-vs-2 minority choice: auto (seed %% 3), leader, or follower (default auto)")
    parser.add_argument("--delay-ms", type=float, default=None,
                        help=f"delay-jitter scenario delay in ms (default {DELAY_JITTER_DEFAULT_MS:g} proxy, "
                             f"{NETEM_DELAY_DEFAULT_MS:g} netns)")
    parser.add_argument("--jitter-ms", type=float, default=None,
                        help=f"delay-jitter scenario jitter in ms (default {DELAY_JITTER_DEFAULT_MS:g} proxy, "
                             f"{NETEM_JITTER_DEFAULT_MS:g} netns)")
    args = parser.parse_args(argv)
    if args.ops is None:
        args.ops = 900 if args.scenario == "membership-reconfig" else 100

    def bad(message: str) -> None:
        parser.error(message)

    if args.seed < 0 or args.seed >= 2 ** 64:
        bad("--seed must be in [0, 2^64)")
    if args.writers < 0 or args.readers < 0 or args.writers + args.readers <= 0:
        bad("need --writers >= 0, --readers >= 0 and at least one thread")
    if args.ops < 1 or args.ops > 10_000_000:
        bad("--ops must be in [1, 10000000]")
    # backend / network / scenario compatibility
    if args.network == "netns" and args.backend == "sql":
        bad("--network netns is KV-only (bustub-replica peers dial 127.0.0.1); use --network proxy for SQL")
    if args.scenario == "loss-reorder-dup" and args.network != "netns":
        bad("loss-reorder-dup needs --network netns (kernel netem loss/reorder/duplicate)")
    if args.scenario == "dedup" and args.backend != "sql":
        bad("dedup needs --backend sql (bustub-replica + SQL INSERT dedup workload)")
    if args.backend == "sql" and args.scenario not in SQL_SCENARIOS:
        bad(f"--backend sql supports scenarios {', '.join(SQL_SCENARIOS)}; got {args.scenario}")
    if args.network == "netns" and args.scenario not in NETNS_SCENARIOS:
        bad(f"--network netns supports scenarios {', '.join(NETNS_SCENARIOS)}; got {args.scenario}")
    if args.scenario == "membership-reconfig":
        default_timeout = 20000
    elif args.scenario in ("isolate-leader", "split-brain-1-vs-2", "delay-jitter", "loss-reorder-dup", "dedup"):
        default_timeout = 15000
    elif args.scenario in ("kill-leader", "kill-follower", "partition-follower"):
        default_timeout = 8000
    else:
        default_timeout = 5000
    if args.scenario == "delay-jitter":
        default_delay = 30
    elif args.scenario == "healthy":
        default_delay = 0
    elif args.scenario == "membership-reconfig":
        default_delay = 150
    else:
        default_delay = 50
    timeout_ms = args.timeout_ms if args.timeout_ms is not None else default_timeout
    delay_ms = args.op_delay_ms if args.op_delay_ms is not None else default_delay
    if timeout_ms < 1 or timeout_ms > 86400000:
        bad("--timeout-ms must be in [1, 86400000]")
    if delay_ms < 0 or delay_ms > 3600000:
        bad("--op-delay-ms must be >= 0")
    for name, value in (("--delay-ms", args.delay_ms), ("--jitter-ms", args.jitter_ms)):
        if value is not None and (not math.isfinite(value) or value < 0 or value > 60000):
            bad(f"{name} must be a finite number in [0, 60000]")
    match = re.fullmatch(r"c(\d+)-(\d+)", args.initial)
    if match and int(match.group(1)) < max(args.writers, 1):
        bad("--initial must differ from generated values c<writer>-<seq>")
    if args.backend == "sql" and args.scenario != "dedup":
        resolved_initial = args.initial or SQL_DEFAULT_INITIAL
        if not re.fullmatch(r"[A-Za-z0-9_.-]+", resolved_initial):
            bad("--initial for SQL register mode must be non-empty [A-Za-z0-9_.-] (embedded in a SQL literal, "
                "fixed width)")
        if match and resolved_initial == args.initial:
            bad("--initial must differ from generated values c<writer>-<seq>")
        needed = len(f"c{max(args.writers - 1, 0)}-{args.ops}")
        if len(resolved_initial) < needed:
            bad(f"--initial length {len(resolved_initial)} is too short for fixed-width SQL UPDATE values "
                f"(worst-case generated value has length {needed}); pass a longer --initial")
    if args.scenario == "dedup":
        if args.writers <= 0:
            bad("dedup needs --writers >= 1")
        if args.ops < MIN_WRITE_SLOTS_FOR_KILL:
            bad(f"dedup needs at least {MIN_WRITE_SLOTS_FOR_KILL} operations (got {args.ops})")
    if args.scenario == "kill-leader":
        if args.writers <= 0:
            bad("kill-leader needs --writers >= 1")
        write_slots = (args.ops + 1) // 2 if args.readers > 0 else args.ops
        if write_slots < MIN_WRITE_SLOTS_FOR_KILL:
            bad(f"kill-leader needs at least {MIN_WRITE_SLOTS_FOR_KILL} write operations "
                f"(got {write_slots}; increase --ops or reduce --readers)")
    if args.scenario == "kill-follower" or args.scenario in PARTITION_SCENARIOS:
        if args.writers <= 0:
            bad(f"{args.scenario} needs --writers >= 1")
        write_slots = (args.ops + 1) // 2 if args.readers > 0 else args.ops
        if write_slots < MIN_WRITE_SLOTS_FOR_FAULT:
            bad(f"{args.scenario} needs at least {MIN_WRITE_SLOTS_FOR_FAULT} write operations "
                f"(got {write_slots}; increase --ops or reduce --readers)")
    if not Path(args.work_root).is_dir():
        bad(f"--work-root does not exist or is not a directory: {args.work_root}")
    return args


def main(argv=None) -> int:
    args = parse_args(argv)
    run_id = f"{args.scenario}-{time.strftime('%Y%m%d-%H%M%S')}-{os.getpid()}-{uuid.uuid4().hex[:4]}"
    work_dir = Path(args.work_root) / f"chaos-{run_id}"
    out_dir = Path(args.out).resolve() if args.out else Path("/tmp/chaos-runs") / run_id
    build_dir = resolve_build_dir(args.build_dir)
    orch = Orchestrator(args, run_id, work_dir, out_dir, build_dir)
    exit_code = 1
    try:
        orch.prepare()
        if args.scenario == "healthy":
            orch.scenario_healthy()
        elif args.scenario == "kill-leader":
            orch.scenario_kill_leader()
        elif args.scenario == "kill-follower":
            orch.scenario_kill_follower()
        elif args.scenario == "dedup":
            orch.scenario_sql_dedup()
        elif args.scenario in PARTITION_SCENARIOS:
            if orch.network == "netns":
                orch._scenario_netns_partition(args.scenario)
            else:
                orch.scenario_partition(args.scenario)
        elif args.scenario == "delay-jitter":
            if orch.network == "netns":
                orch._scenario_netns_delay_jitter()
            else:
                orch.scenario_delay_jitter()
        elif args.scenario == "loss-reorder-dup":
            orch._scenario_netns_loss_reorder_dup()
        elif args.scenario == "membership-reconfig":
            import membership_reconfig
            membership_reconfig.run_membership_reconfig(orch, globals())
        else:
            raise Failure("scenario", f"unknown scenario {args.scenario}")
        orch.report["result"] = "PASS"
    except SkipRun as exc:
        orch.report["result"] = "SKIP"
        orch.report["skip_reason"] = exc.reason
        orch.event("skip", reason=exc.reason)
    except Failure as exc:
        orch.report["result"] = "FAIL"
        orch.report["failure"] = {"stage": exc.stage, "reason": exc.reason}
        orch.event("failure", stage=exc.stage, reason=exc.reason)
    except Exception as exc:  # noqa: BLE001
        orch.report["result"] = "FAIL"
        orch.report["failure"] = {"stage": "internal_error", "reason": f"{type(exc).__name__}: {exc}"}
        orch.event("failure", stage="internal_error", reason=str(exc))
        traceback.print_exc()
    finally:
        try:
            orch.collect_artifacts_and_cleanup()
        except Exception as exc:  # noqa: BLE001 - cleanup must never mask the run result
            orch.report["cleanup_warnings"].append(f"cleanup crashed: {type(exc).__name__}: {exc}")
            traceback.print_exc()
        orch.write_report()

    report = orch.report
    report_md = out_dir / "report.md"
    if report["result"] == "PASS":
        ops = report.get("operations") or {}
        if args.scenario == "dedup":
            lin_verdict = "n/a(dedup)"
        else:
            lin_verdict = (report.get("lincheck") or {}).get("verdict")
        summary = (f"{args.scenario}: backend={args.backend} network={args.network} "
                   f"ops ok={ops.get('ok')}/{ops.get('total')} retries={ops.get('retries')} lincheck={lin_verdict}")
        if args.scenario == "kill-leader":
            fault = report.get("fault") or {}
            summary += (f" old_leader={fault.get('old_leader')} new_leader={fault.get('new_leader')} "
                        f"rto_ms={fault.get('rto_ms')} ops_with_retries={ops.get('ops_with_retries')}")
        elif args.scenario == "kill-follower":
            fault = report.get("fault") or {}
            summary += (f" killed_follower={fault.get('killed_follower')} leader={fault.get('leader')} "
                        f"restart_to_ready_ms={fault.get('restart_to_ready_ms')} "
                        f"kill_to_converged_ms={fault.get('kill_to_converged_ms')}")
        elif args.scenario in PARTITION_SCENARIOS:
            fault = report.get("fault") or {}
            summary += (f" minority={fault.get('minority_node')} was_leader={fault.get('minority_was_leader')} "
                        f"majority_leader={fault.get('majority_leader')} term={fault.get('majority_leader_term')} "
                        f"rto_ms={fault.get('rto_ms')} unknown={ops.get('unknown')} failed={ops.get('failed')} "
                        f"ops_with_retries={ops.get('ops_with_retries')}")
        elif args.scenario == "delay-jitter":
            fault = report.get("fault") or {}
            if args.network == "netns":
                summary += (f" netem=delay {fault.get('delay_ms')}ms±{fault.get('jitter_ms')}ms "
                            f"tc_packets={fault.get('packets')} retries={ops.get('retries')}")
            else:
                summary += (f" delay_ms={fault.get('delay_ms')} jitter_ms={fault.get('jitter_ms')} "
                            f"delayed_chunks={fault.get('total_delayed_chunks')} "
                            f"total_delay_ms={fault.get('total_delay_ms')} retries={ops.get('retries')}")
        elif args.scenario == "loss-reorder-dup":
            fault = report.get("fault") or {}
            summary += (f" netem=loss 5% reorder 10% duplicate 1% tc_drops={fault.get('drops')} "
                        f"tc_packets={fault.get('packets')} unknown={ops.get('unknown')} "
                        f"ops_with_retries={ops.get('ops_with_retries')}")
        elif args.scenario == "dedup":
            dedup = report.get("dedup") or {}
            fault = report.get("fault") or {}
            summary += (f" dedup_count={dedup.get('observed_count')} unique_requests={dedup.get('expected_unique_requests')} "
                        f"replay_ok={dedup.get('replay_ok')} old_leader={fault.get('old_leader')} "
                        f"new_leader={fault.get('new_leader')} rto_ms={fault.get('rto_ms')} "
                        f"ops_with_retries={ops.get('ops_with_retries')}")
        elif args.scenario == "membership-reconfig":
            m = report.get("membership") or {}
            cs = m.get("config_summary") or {}
            summary += (f" final_voters={cs.get('final_voters')} phases={len(m.get('phases') or [])} "
                        f"promote_rev={cs.get('promote_revision')} remove_rev={cs.get('remove_revision')} "
                        f"replace_rev={cs.get('replace_revision')} "
                        f"failed={ops.get('failed')} unknown={ops.get('unknown')}")
        print(summary)
        print(f"report={report_md}")
        print("RESULT: PASS")
        exit_code = 0
    elif report["result"] == "SKIP":
        print(f"SKIP: {report.get('skip_reason')}")
        print(f"report={report_md}")
        print(f"out={out_dir}")
        print("RESULT: SKIP")
        exit_code = 3
    else:
        failure = report.get("failure") or {}
        print(f"FAILED at {failure.get('stage')}: {failure.get('reason')}")
        print(f"report={report_md}")
        print(f"work={work_dir}")
        print(f"logs={out_dir / 'logs'}")
        print(f"node_logs={', '.join(str(out_dir / 'logs' / f'node{i}.log') for i in range(NODE_COUNT))}")
        print(f"proxy_logs={out_dir / 'logs'}")
        print("RESULT: FAIL")
        exit_code = 1
    if report.get("cleanup_warnings"):
        print("cleanup_warnings: " + "; ".join(report["cleanup_warnings"]), file=sys.stderr)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
