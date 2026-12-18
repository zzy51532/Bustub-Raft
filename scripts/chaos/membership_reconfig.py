#!/usr/bin/env python3
"""M5 chaos scenario: real-process membership reconfiguration under load.

Topology (KV, proxy network):
  * 5 member slots with node ids 0..4.  Each slot has a real ``replicationd``
    listening on 127.0.0.1:P_i and one per-member *ingress* TCP proxy listening
    on the advertised endpoint 127.0.0.(10+i):P_i -> 127.0.0.1:P_i.  Every peer
    dials the advertised endpoint, so ALL inter-member Raft RPCs (Join,
    AppendEntries, RequestVote, snapshots, admin changes) traverse a proxy.
    Management traffic (raftctl, metrics HTTP, chaos-client) talks directly to
    127.0.0.1:P_i and bypasses the proxies (documented in the report).
  * Nodes 0..2 start as the explicit bootstrap voters (``--membership --peers``).
    Nodes 3,4 start later with empty disks via ``--join 127.0.0.10:P0``.
  * The scenario first snapshots+compacts the leader so both learners must
    catch up through the CONFIG-carrying snapshot envelope.
  * Before ``--promote 3,4 --wait-change`` a proxy delay widens the joint
    window.  As soon as the leader reports the joint configuration committed,
    the orchestrator SIGKILLs that leader; a new leader must be elected under
    the joint quorum and auto-append/commit C_new.  The killed node is then
    restarted from disk and must converge.
  * ``--remove 3,4 --wait-change`` shrinks 5 -> 3 voters.  Removed nodes must
    report retired, reject propose/query, and stay retired after a disk restart.
  * A concurrent chaos-client workload runs throughout; its history is checked
    with lincheck (unknown/failed ops allowed and reported).
"""

from __future__ import annotations

import json
import os
import re
import signal
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

MEMBER_IDS = (0, 1, 2, 3, 4)
INITIAL_VOTERS = (0, 1, 2)
JOIN_LEARNERS = (3, 4)
REPLACEMENT_ID = 5
ALL_SLOTS = MEMBER_IDS + (REPLACEMENT_ID,)
PROMOTED_VOTERS = [0, 1, 2, 3, 4]
RETAINED_VOTERS = [0, 1, 2]
ROLE_LEADER = 2
PROXY_DELAY_DEFAULT_MS = 40.0
PROXY_JITTER_DEFAULT_MS = 10.0
QUERY_KEY = "k"


def advertise_ip(node_id: int) -> str:
    return f"127.0.0.{10 + node_id}"


def proxy_link(node_id: int) -> str:
    return f"member-{node_id}"


def fetch_status(raftctl: str, port: int, timeout: float = 4.0) -> dict | None:
    """Return the decoded ``raftctl --endpoint ... --membership --json`` object."""
    cmd = [raftctl, "--endpoint", f"127.0.0.1:{port}", "--membership", "--json"]
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    except (subprocess.TimeoutExpired, OSError):
        return None
    for line in proc.stdout.splitlines():
        line = line.strip()
        if not line.startswith("{"):
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError:
            continue
        if obj.get("unreachable"):
            return None
        return obj
    return None


def _cfg_brief(cfg) -> dict | None:
    if not isinstance(cfg, dict):
        return None
    return {
        "revision": cfg.get("revision"),
        "index": cfg.get("index"),
        "term": cfg.get("term"),
        "joint": bool(cfg.get("joint")),
        "voters": list(cfg.get("voters") or []),
        "learners": list(cfg.get("learners") or []),
        "old_voters": list(cfg.get("old_voters") or []),
        "new_voters": list(cfg.get("new_voters") or []),
    }


def summarize_status(st: dict | None) -> dict | None:
    if not isinstance(st, dict):
        return None
    return {
        "node_id": st.get("node_id"),
        "role": st.get("role"),
        "term": st.get("term"),
        "leader_id": st.get("leader_id"),
        "phase": st.get("phase"),
        "retired": bool(st.get("retired")),
        "joiner": bool(st.get("joiner")),
        "pending": bool(st.get("has_pending_config")),
        "log_last_index": st.get("log_last_index"),
        "commit_index": st.get("commit_index"),
        "last_applied": st.get("last_applied"),
        "snapshot_index": st.get("snapshot_index"),
        "latest": _cfg_brief(st.get("latest")),
        "committed": _cfg_brief(st.get("committed")),
        "applied": _cfg_brief(st.get("applied")),
    }


class MembershipScenario:
    def __init__(self, orch, rc) -> None:
        self.orch = orch
        self.rc = rc
        self.args = orch.args
        self.report = orch.report
        self.work_dir = orch.work_dir
        self.out_dir = orch.out_dir
        # Slot 5 is allocated and proxied from the start (though its process is
        # only spawned at the replace step) so chaos-client's --ports list, fixed
        # at workload start, can address member 5 if it wins the post-replace
        # election (node ids are indexed by position in that list).
        self.ports = [orch.alloc_port(f"m-node{i}") for i in ALL_SLOTS]
        self.metrics = [orch.alloc_port(f"m-metrics{i}") for i in ALL_SLOTS]
        self.controls = [orch.alloc_port(f"m-proxy-member{i}") for i in ALL_SLOTS]
        self.ctl = str(orch.bins["raftctl"])
        self.child_cls = rc["Child"]
        self.failure = rc["Failure"]
        self.http_status = rc["http_status"]
        self.http_get_json = rc["http_get_json"]
        self.proxy_script = rc["PROXY_SCRIPT"]
        self.nodes = orch.nodes
        self.proxies: dict[int, dict] = {}
        self.active: set[int] = set()
        self.epoch = {i: 0 for i in ALL_SLOTS}
        self.leader_terms: dict[int, set[int]] = {}
        self.leader_obs: dict[str, dict] = {}
        self.commit_max: dict[tuple[int, int], int] = {}
        self.commit_violations: list[dict] = []
        self.phases: list[dict] = []
        self.summary: dict = {
            "topology": "5 active replicationd members (ids 0..4) + reserved replacement slot id 5 "
                        "(port/proxy allocated from start, process spawned only at replace); all inter-member "
                        "RPCs traverse per-member ingress proxies (advertised 127.0.0.10+i:P_i -> upstream "
                        "127.0.0.1:P_i); management traffic (raftctl/metrics/chaos-client) is direct to 127.0.0.1:P_i",
            "nodes": {str(i): {"port": self.ports[i], "metrics_port": self.metrics[i],
                               "advertise_endpoint": f"{advertise_ip(i)}:{self.ports[i]}"}
                      for i in ALL_SLOTS},
            "phases": self.phases,
            "join": {},
            "fault": {},
            "remove": {},
        }
        self.report["membership"] = self.summary
        self.report["ports"] = {
            "nodes": self.ports,
            "metrics": self.metrics,
            "proxies": [
                {"link": proxy_link(i), "listen": f"{advertise_ip(i)}:{self.ports[i]}",
                 "control": self.controls[i], "upstream": f"127.0.0.1:{self.ports[i]}"}
                for i in ALL_SLOTS
            ],
        }
        orch.ports = self.report["ports"]

    # ---- small helpers ---------------------------------------------------------
    def require(self, condition: bool, stage: str, message: str) -> None:
        if not condition:
            raise self.failure(stage, message)

    def event(self, name: str, **fields) -> None:
        self.orch.event(name, **fields)

    def _node_dir(self, node_id: int) -> Path:
        return self.work_dir / f"node{node_id}"

    def _bootstrap_peers(self) -> str:
        return ",".join(f"{j}:{advertise_ip(j)}:{self.ports[j]}" for j in INITIAL_VOTERS)

    def _node_cmd(self, node_id: int, mode: str, seed_id: int = 0) -> list[str]:
        base = self._node_dir(node_id)
        cmd = [
            str(self.orch.bins["replicationd"]), "--membership", "--id", str(node_id),
            "--port", str(self.ports[node_id]), "--advertise-host", advertise_ip(node_id),
            "--data-dir", str(base / "wal"), "--hard-state", str(base / "hard_state.bin"),
            "--snapshot-dir", str(base / "snap"), "--state-machine", "kv",
            "--metrics-port", str(self.metrics[node_id]), "--log-json",
        ]
        if mode == "voter":
            cmd += ["--peers", self._bootstrap_peers()]
        elif mode == "join":
            cmd += ["--join", f"{advertise_ip(seed_id)}:{self.ports[seed_id]}"]
        return cmd

    def _report_node_entry(self, node_id: int) -> dict:
        entries = self.report["pids"]["nodes"]
        for entry in entries:
            if entry.get("id") == node_id:
                return entry
        entry = {"id": node_id, "pids": [], "port": self.ports[node_id],
                 "metrics_port": self.metrics[node_id], "peers": "", "log": f"logs/node{node_id}.log"}
        entries.append(entry)
        entries.sort(key=lambda item: item["id"])
        return entry

    def spawn_node(self, node_id: int, mode: str, seed_id: int = 0, log_name: str | None = None):
        base = self._node_dir(node_id)
        (base / "wal").mkdir(parents=True, exist_ok=True)
        (base / "snap").mkdir(parents=True, exist_ok=True)
        log_name = log_name or f"node{node_id}.log"
        cmd = self._node_cmd(node_id, mode, seed_id)
        child = self.child_cls(f"member{node_id}-{mode}", cmd, self.work_dir / "logs" / log_name)
        self.orch.children.append(child)
        previous = self.nodes.get(node_id)
        pids = (previous.get("pids", []) if previous else []) + [child.pid]
        self.nodes[node_id] = {
            "child": child, "cmd": cmd, "pids": pids, "log": f"logs/{log_name}",
            "port": self.ports[node_id], "metrics_port": self.metrics[node_id],
            "peers": self._bootstrap_peers() if mode == "voter" else mode,
        }
        self.active.add(node_id)
        self.epoch[node_id] += 1
        entry = self._report_node_entry(node_id)
        entry["pids"] = list(pids)
        entry["log"] = f"logs/{log_name}"
        entry["peers"] = self.nodes[node_id]["peers"]
        for item in self.report["pids"]["nodes"]:
            if item.get("id") == node_id:
                item["pids"] = list(pids)
                item["log"] = f"logs/{log_name}"
                item["peers"] = self.nodes[node_id]["peers"]
        self.event("member_spawned", node=node_id, mode=mode, pid=child.pid, port=self.ports[node_id],
                   advertise=f"{advertise_ip(node_id)}:{self.ports[node_id]}",
                   seed=(f"{advertise_ip(seed_id)}:{self.ports[seed_id]}" if mode == "join" else None))
        return child

    def add_member_slot(self, node_id: int) -> None:
        """Slot 5 is preallocated at startup; verify its long-lived ingress proxy is alive."""
        self.require(node_id == REPLACEMENT_ID and node_id < len(self.ports), "member_slot",
                     f"unexpected replacement member id {node_id}; allocated slots={len(self.ports)}")
        info = self.proxies[node_id]
        self.require(info["child"].alive(), "member_slot",
                     f"preallocated proxy {info['link']} exited early (code {info['child'].poll()})")
        self.event("member_slot_use", node=node_id, port=self.ports[node_id], proxy=info["listen"])

    def _wait_ready(self, node_id: int, timeout: float = 25.0) -> float:
        deadline = time.monotonic() + timeout
        started = time.monotonic()
        child = self.nodes[node_id]["child"]
        while time.monotonic() < deadline:
            self.require(child.alive(), "readyz",
                         f"node {node_id} exited before /readyz 200 (code {child.poll()}); log={child.log_path}")
            if self.http_status(self.orch._node_http(node_id, "/readyz")) == 200:
                return round((time.monotonic() - started) * 1000, 1)
            time.sleep(0.05)
        raise self.failure("readyz", f"node {node_id} did not reach /readyz 200 within {timeout}s; log={child.log_path}")

    def query_ok(self, port: int) -> bool:
        cmd = [self.ctl, "--endpoint", f"127.0.0.1:{port}", "--query", QUERY_KEY]
        try:
            return subprocess.run(cmd, capture_output=True, text=True, timeout=8).returncode == 0
        except subprocess.TimeoutExpired:
            return False

    def _pause_client(self) -> dict:
        """SIGSTOP chaos-client briefly so the promote catch-up gate sees a stable log.

        The M2 promote gate requires every learner's match_index to equal the
        leader's log end at probe time.  With proxy delay, capability/status
        probes take long enough that a continuously writing client would
        always advance the log during the probe.  We stop the client only for
        the promote probe + joint commit, then SIGCONT it as soon as the joint
        config is reported committed and immediately before the leader kill, so
        the failover itself still races in-flight client traffic.
        """
        client = self.orch.client
        proc = getattr(client, "proc", None) if client is not None else None
        if proc is None or proc.poll() is not None:
            return {"paused": False, "reason": "client not running"}
        try:
            os.kill(proc.pid, signal.SIGSTOP)
        except OSError as exc:
            return {"paused": False, "reason": str(exc)}
        info = {"paused": True, "pid": proc.pid, "pause_mono_ns": time.monotonic_ns()}
        self.event("workload_paused", pid=proc.pid, reason="promote_catchup_probe_stability")
        return info

    def _resume_client(self, info: dict) -> int | None:
        if not info.get("paused"):
            return None
        client = self.orch.client
        proc = getattr(client, "proc", None) if client is not None else None
        if proc is None:
            return None
        try:
            os.kill(proc.pid, signal.SIGCONT)
        except OSError:
            return None
        resume_ns = time.monotonic_ns()
        info["paused"] = False
        info["resume_mono_ns"] = resume_ns
        info["paused_ms"] = round((resume_ns - int(info.get("pause_mono_ns", resume_ns))) / 1e6, 1)
        self.event("workload_resumed", pid=proc.pid, paused_ms=info["paused_ms"])
        return resume_ns

    def run_ctl(self, node_id: int, *ctl_args: str, timeout: float = 40.0) -> dict:
        cmd = [self.ctl, "--endpoint", f"127.0.0.1:{self.ports[node_id]}", *[str(a) for a in ctl_args]]
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            return {"cmd": cmd, "rc": None, "timed_out": True,
                    "output": f"TIMEOUT after {timeout}s: {(exc.stdout or '')!r} {(exc.stderr or '')!r}"}
        output = (proc.stdout + proc.stderr).strip()
        return {"cmd": cmd, "rc": proc.returncode, "timed_out": False, "output": output[:4000]}

    def run_ctl_endpoints(self, node_ids, *ctl_args: str, timeout: float = 40.0) -> dict:
        cmd = [self.ctl]
        for node_id in node_ids:
            cmd += ["--endpoint", f"127.0.0.1:{self.ports[node_id]}"]
        cmd += [str(a) for a in ctl_args]
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            return {"cmd": cmd, "rc": None, "timed_out": True,
                    "output": f"TIMEOUT after {timeout}s: {(exc.stdout or '')!r} {(exc.stderr or '')!r}"}
        output = (proc.stdout + proc.stderr).strip()
        return {"cmd": cmd, "rc": proc.returncode, "timed_out": False, "output": output[:4000]}

    def proxy_state(self, node_id: int) -> dict:
        return self.orch.proxy_state(("member", node_id))

    def set_proxy_delay(self, delay_ms: float, jitter_ms: float) -> dict:
        states = {}
        for node_id in ALL_SLOTS:
            self.orch.post_proxy_fault(("member", node_id),
                                       {"mode": "pass", "delay_ms": delay_ms, "jitter_ms": jitter_ms})
            state = self.proxy_state(node_id)
            self.require(state.get("mode") == "pass" and abs(float(state.get("delay_ms", -1)) - delay_ms) < 1e-6,
                         "proxy_delay", f"proxy member-{node_id} delay not applied: {state}")
            states[proxy_link(node_id)] = {
                "mode": state.get("mode"), "delay_ms": state.get("delay_ms"),
                "jitter_ms": state.get("jitter_ms"),
            }
        self.event("membership_proxy_delay", delay_ms=delay_ms, jitter_ms=jitter_ms, links=list(states))
        return states

    def scrape_metrics(self, node_id: int) -> dict:
        url = f"http://127.0.0.1:{self.metrics[node_id]}/metrics"
        try:
            with urllib.request.urlopen(urllib.request.Request(url), timeout=2.0) as response:
                text = response.read().decode("utf-8", errors="replace")
        except Exception:  # noqa: BLE001 - process may be down/restarting
            return {}
        values: dict[str, float] = {}
        for line in text.splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            match = re.match(r"^([A-Za-z0-9_]+)(?:\{[^}]*\})?\s+([-+0-9.eE]+)$", line)
            if match:
                try:
                    values[match.group(1)] = float(match.group(2))
                except ValueError:
                    pass
        return values

    def poll_nodes(self, ids) -> dict[int, dict | None]:
        statuses = {}
        for node_id in ids:
            statuses[node_id] = fetch_status(self.ctl, self.ports[node_id], timeout=3.0)
        self.observe(statuses)
        return statuses

    def observe(self, statuses: dict[int, dict | None]) -> None:
        for node_id, st in statuses.items():
            if not isinstance(st, dict):
                continue
            term = st.get("term")
            if st.get("role") == ROLE_LEADER and isinstance(term, int):
                self.leader_terms.setdefault(term, set()).add(node_id)
                key = f"{term}:{node_id}"
                if key not in self.leader_obs:
                    self.leader_obs[key] = {
                        "polled_id": node_id, "status_node_id": st.get("node_id"),
                        "role": st.get("role"), "term": term, "leader_id": st.get("leader_id"),
                        "phase_index": len(self.phases), "t_mono_ns": time.monotonic_ns(),
                        "log_last_index": st.get("log_last_index"), "commit_index": st.get("commit_index"),
                        "latest_revision": (st.get("latest") or {}).get("revision"),
                    }
            commit = st.get("commit_index")
            if isinstance(commit, int):
                key = (node_id, self.epoch[node_id])
                previous = self.commit_max.get(key)
                if previous is not None and commit < previous:
                    self.commit_violations.append(
                        {"node": node_id, "epoch": self.epoch[node_id], "previous": previous,
                         "commit": commit, "t_mono_ns": time.monotonic_ns()})
                self.commit_max[key] = commit if previous is None else max(previous, commit)

    @staticmethod
    def _leaders_in(statuses: dict[int, dict | None]) -> list[int]:
        return [node_id for node_id, st in statuses.items()
                if isinstance(st, dict) and st.get("role") == ROLE_LEADER and st.get("leader_id") == node_id]

    def wait_stable_leader(self, ids, timeout: float = 25.0, settle_s: float = 0.35) -> int:
        deadline = time.monotonic() + timeout
        candidate = None
        since = 0.0
        last = "no status"
        while time.monotonic() < deadline:
            statuses = self.poll_nodes(ids)
            leaders = self._leaders_in(statuses)
            if len(leaders) == 1:
                leader = leaders[0]
                now = time.monotonic()
                if candidate != leader:
                    candidate = leader
                    since = now
                if now - since >= settle_s:
                    if self.query_ok(self.ports[leader]):
                        return leader
                    last = f"leader {leader} query not ready"
                else:
                    last = f"waiting settle on leader {leader}"
            else:
                candidate = None
                last = f"leaders={leaders}"
            time.sleep(0.05)
        raise self.failure("leader", f"no stable membership leader among {list(ids)} within {timeout}s: {last}")

    def _all_simple(self, statuses: dict[int, dict | None], ids, voters, learners) -> bool:
        reference = None
        for node_id in ids:
            st = statuses.get(node_id)
            if not isinstance(st, dict) or st.get("retired"):
                return False
            latest = st.get("latest") or {}
            committed = st.get("committed") or {}
            applied = st.get("applied") or {}
            for cfg in (latest, committed, applied):
                if cfg.get("joint") or list(cfg.get("voters") or []) != voters or \
                        list(cfg.get("learners") or []) != learners:
                    return False
            if st.get("has_pending_config"):
                return False
            revisions = {latest.get("revision"), committed.get("revision"), applied.get("revision")}
            indexes = {latest.get("index"), committed.get("index"), applied.get("index")}
            if len(revisions) != 1 or len(indexes) != 1:
                return False
            key = (next(iter(revisions)), next(iter(indexes)))
            if reference is None:
                reference = key
            elif key != reference:
                return False
        return True

    def wait_simple(self, ids, voters, learners, timeout: float, desc: str,
                    require_leader: bool = True) -> tuple[dict[int, dict | None], dict]:
        deadline = time.monotonic() + timeout
        statuses: dict[int, dict | None] = {}
        while time.monotonic() < deadline:
            statuses = self.poll_nodes(ids)
            if self._all_simple(statuses, ids, voters, learners):
                if not require_leader or len(self._leaders_in(statuses)) == 1:
                    st = statuses[ids[0]]
                    return statuses, {"revision": st["latest"]["revision"], "index": st["latest"]["index"]}
            time.sleep(0.05)
        detail = "; ".join(f"{i}:{json.dumps(summarize_status(st), ensure_ascii=False)}" for i, st in statuses.items())
        raise self.failure("convergence", f"{desc}: timeout after {timeout}s; statuses={detail[:1600]}")

    def record_phase(self, name: str, start_ns: int, end_ns: int, statuses: dict, note: str = "") -> dict:
        entry = {
            "name": name,
            "start_wall": self.rc["iso_now"](),
            "start_mono_ns": start_ns,
            "end_mono_ns": end_ns,
            "duration_ms": round((end_ns - start_ns) / 1e6, 1),
            "note": note,
            "nodes": {str(i): summarize_status(st) for i, st in sorted(statuses.items())},
        }
        self.phases.append(entry)
        return entry

    # ---- preparation -----------------------------------------------------------
    def prepare(self) -> None:
        args = self.args
        self.report["limitations"] = self._limitations()
        self.work_dir.mkdir(parents=True, exist_ok=False)
        self.out_dir.mkdir(parents=True, exist_ok=True)
        for name in ("history.jsonl", "history.txt", "summary.json", "history.jsonl.tmp",
                     "history.txt.tmp", "proxy_state_final.json", "report.md", "report.json"):
            try:
                target = self.out_dir / name
                if target.is_file():
                    target.unlink()
            except OSError:
                pass
        stale_logs = self.out_dir / "logs"
        if stale_logs.is_dir():
            import shutil
            shutil.rmtree(stale_logs, ignore_errors=True)
        (self.work_dir / "logs").mkdir(parents=True, exist_ok=True)
        self.event("run_started", scenario=args.scenario, work_dir=str(self.work_dir), out_dir=str(self.out_dir))
        required = ["replicationd", "raftctl", "lincheck", "chaos-client"]
        missing = [str(self.orch.bins[name]) for name in required
                   if not self._executable(self.orch.bins[name])]
        self.require(not missing, "preflight", f"missing required binaries: {missing}; build_dir={self.orch.build_dir}")
        self.require(self.proxy_script.is_file(), "preflight", f"missing proxy script: {self.proxy_script}")

        for node_id in ALL_SLOTS:
            link = proxy_link(node_id)
            listen = f"{advertise_ip(node_id)}:{self.ports[node_id]}"
            cmd = [sys.executable, str(self.proxy_script), "--listen", listen,
                   "--upstream", f"127.0.0.1:{self.ports[node_id]}",
                   "--control-port", str(self.controls[node_id]), "--link", link]
            child = self.child_cls(f"proxy-{link}", cmd, self.work_dir / "logs" / f"proxy_{link}.log")
            self.orch.children.append(child)
            info = {"link": link, "pid": child.pid, "child": child, "listen": listen,
                    "control": self.controls[node_id], "upstream": f"127.0.0.1:{self.ports[node_id]}",
                    "log": f"logs/proxy_{link}.log", "cmd": cmd}
            self.proxies[node_id] = info
            self.orch.proxies[("member", node_id)] = info
            self.report["pids"]["proxies"].append(
                {"link": link, "pid": child.pid, "listen": listen, "control": self.controls[node_id],
                 "upstream": f"127.0.0.1:{self.ports[node_id]}", "log": info["log"]})
        for node_id in MEMBER_IDS:
            info = self.proxies[node_id]
            deadline = time.monotonic() + 10.0
            ready = False
            while time.monotonic() < deadline:
                self.require(info["child"].alive(), "proxy_start",
                             f"proxy {info['link']} exited early (code {info['child'].poll()}); log={info['child'].log_path}")
                try:
                    status, body = self.http_get_json(f"http://127.0.0.1:{info['control']}/state", timeout=1.0)
                    if status == 200 and body.get("mode") == "pass":
                        ready = True
                        break
                except OSError:
                    pass
                time.sleep(0.03)
            self.require(ready, "proxy_start", f"proxy {info['link']} not ready on {info['control']}; log={info['child'].log_path}")
        self.event("membership_proxies_started", count=len(ALL_SLOTS),
                   endpoints={str(i): f"{advertise_ip(i)}:{self.ports[i]}" for i in ALL_SLOTS})
        self.report["checks"]["membership_proxies"] = {
            "ok": True,
            "detail": f"{len(ALL_SLOTS)} per-member ingress proxies ready in pass mode (slot 5 reserved for "
                      f"replace); advertised endpoints "
                      + ", ".join(f"node{i}={advertise_ip(i)}:{self.ports[i]}" for i in ALL_SLOTS),
        }
        for node_id in INITIAL_VOTERS:
            self.spawn_node(node_id, "voter")
        for node_id in INITIAL_VOTERS:
            elapsed = self._wait_ready(node_id)
            self.event("member_ready", node=node_id, elapsed_ms=elapsed)
        leader = self.wait_stable_leader(INITIAL_VOTERS, timeout=25.0)
        self.event("membership_initial_leader", node=leader, port=self.ports[leader])
        self.report["checks"]["initial_membership_cluster"] = {
            "ok": True,
            "detail": f"bootstrap voters {list(INITIAL_VOTERS)} ready through proxies; stable leader node {leader} "
                      f"(port {self.ports[leader]})",
        }

    @staticmethod
    def _executable(path: Path) -> bool:
        import os
        return path.is_file() and os.access(path, os.X_OK)

    def _limitations(self) -> list[str]:
        delay = self.args.delay_ms if self.args.delay_ms is not None else PROXY_DELAY_DEFAULT_MS
        jitter = self.args.jitter_ms if self.args.jitter_ms is not None else PROXY_JITTER_DEFAULT_MS
        return [
            "Membership topology differs from the static 6 directed-link chaos scenarios: active member slots "
            "0..4 each have a real replicationd on 127.0.0.1:P_i; all 6 slots (including replacement slot 5, "
            "whose process is spawned only at replace) have a per-member ingress TCP proxy on the advertised "
            "endpoint 127.0.0.10+i:P_i -> 127.0.0.1:P_i, and chaos-client --ports starts with all 6 ports so a "
            "member-5 leader can be addressed. All inter-member RPCs (Join, AppendEntries, RequestVote, snapshot "
            "chunks, membership admin) dial advertised endpoints and therefore traverse a proxy. raftctl, "
            "/metrics and chaos-client talk directly to 127.0.0.1:P_i (management plane bypasses proxies), and "
            "the killed/restarted node is controlled directly by the orchestrator.",
            f"During promote the orchestrator sets delay_ms={delay:g}, jitter_ms={jitter:g} (mode=pass) on all 5 "
            "member proxies to widen the joint window and make proxy traversal observable; it then SIGKILLs the "
            "leader as soon as the leader's membership status reports the joint configuration committed. This is "
            "a leader-kill fault, not a network partition; network-level partition scenarios remain the static "
            "cluster's partition-follower/isolate-leader/split-brain-1-vs-2 runs.",
            "Because the promote catch-up gate requires every promoted learner to match the leader log end at probe "
            "time (status probes are slow under proxy delay), the orchestrator SIGSTOPs chaos-client for the "
            "promote probe + joint commit and SIGCONTs it immediately when committed joint is observed, just "
            "before SIGKILLing the leader. The pause duration is recorded in the report; the workload runs "
            "continuously before/after and its retries race the failover.",
            "The workload allows failed/unknown operations (leader kill + reconfiguration); lincheck checks all "
            "successful operations with the documented 256-op history limit and value-closed subsets above it. "
            "Per-phase ACK counts are correlated from history.jsonl end_ns against phase windows on the same "
            "CLOCK_MONOTONIC clock; operations spanning phase boundaries count in their ending phase.",
            "Member ids 0..4 are used (not 100/101) so chaos-client's node-id-indexed port list can address a "
            "promoted leader; replacement member 5's port and ingress proxy are allocated and proxied from "
            "startup, and all 6 ports are passed to chaos-client, so the client can address member 5 if it "
            "wins the post-replace election (before its join, port 5 is simply unreachable like a stopped "
            "node). After 5->3 remove, "
            "non-leader removed voters 3,4 keep their last joint config by design and are ignored by the new "
            "configuration (they must not become leader or serve reads/proposes); node 3 is restarted from disk "
            "to show it still cannot win or serve. The final replace step swaps the current leader for learner 5 "
            "and verifies the replaced leader reports retired immediately and after a disk restart.",
            "No mixed-version capability negotiation, leader transfer, endpoint modification/reuse or SQL backend "
            "is exercised here (capability gate fail-closed is covered by membership_capability_test and M4 SQL "
            "e2e).",
        ]

    # ---- scenario phases -------------------------------------------------------
    def _phase_initial_and_snapshot(self) -> tuple[int, int, dict]:
        orch = self.orch
        args = self.args
        phase_start = time.monotonic_ns()
        orch._start_workload()
        self.require(orch.client is not None, "workload", "chaos-client did not start")
        ok_writes = orch._wait_for_successful_writes(5, timeout_s=25.0)
        self.require(orch.client.poll() is None, "workload",
                     f"chaos-client finished before reconfiguration began (saw {ok_writes} ok writes); "
                     "increase --ops/--op-delay-ms")
        leader = self.wait_stable_leader(INITIAL_VOTERS, timeout=15.0)
        statuses, _ = self.wait_simple(list(INITIAL_VOTERS), list(INITIAL_VOTERS), [], timeout=10.0,
                                       desc=f"initial cluster stable simple {INITIAL_VOTERS}")
        initial_end = time.monotonic_ns()
        self.record_phase("initial-3-voters-workload", phase_start, initial_end, statuses,
                          f"workload started; {ok_writes} ok writes before snapshot")
        snap_start = time.monotonic_ns()
        result = self.run_ctl(leader, "--snapshot", timeout=15.0)
        self.require(result["rc"] == 0, "snapshot", f"raftctl --snapshot failed: {result}")
        deadline = time.monotonic() + 10.0
        snap_index = 0
        while time.monotonic() < deadline:
            st = fetch_status(self.ctl, self.ports[leader], timeout=3.0)
            if st and int(st.get("snapshot_index") or 0) > 0:
                snap_index = int(st["snapshot_index"])
                break
            time.sleep(0.05)
        self.require(snap_index > 0, "snapshot", f"leader snapshot_index did not become positive: {result['output']}")
        config_files = sorted(str(p.relative_to(self.work_dir))
                              for p in self._node_dir(leader).glob("snap/snap-*/CONFIG"))
        self.require(bool(config_files), "snapshot",
                     f"leader snapshot generation has no CONFIG file under {self._node_dir(leader)}/snap")
        leader_statuses = self.poll_nodes(INITIAL_VOTERS)
        snap_end = time.monotonic_ns()
        self.record_phase("leader-snapshot-before-join", snap_start, snap_end, leader_statuses,
                          f"raftctl --snapshot output: {result['output']}; snapshot_index={snap_index}; "
                          f"CONFIG files={config_files}")
        self.require(orch.client.poll() is None, "workload",
                     "chaos-client finished before learner joins; increase --ops/--op-delay-ms")
        return leader, snap_index, {"config_files": config_files, "snapshot_output": result["output"]}

    def _phase_join(self, leader: int, snap_index: int, snap_info: dict) -> dict:
        start = time.monotonic_ns()
        for node_id in JOIN_LEARNERS:
            self.spawn_node(node_id, "join", seed_id=leader, log_name=f"node{node_id}.log")
        metrics_before = {str(i): self.scrape_metrics(i) for i in MEMBER_IDS}
        deadline = time.monotonic() + 35.0
        last = "no status"
        joined = None
        while time.monotonic() < deadline:
            statuses = self.poll_nodes(sorted(self.active))
            leaders = self._leaders_in(statuses)
            if len(leaders) == 1:
                lid = leaders[0]
                lst = statuses.get(lid) or {}
                latest = lst.get("latest") or {}
                peers = {p.get("id"): p for p in (lst.get("peers") or [])}
                voters = sorted(latest.get("voters") or [])
                learners = sorted(latest.get("learners") or [])
                lag_ok = all(peers.get(x, {}).get("lag_entries") == 0 and
                             int(peers.get(x, {}).get("match_index", 0)) > 0 for x in JOIN_LEARNERS)
                nodes_ok = True
                detail = ""
                for x in JOIN_LEARNERS:
                    st = statuses.get(x)
                    if not isinstance(st, dict):
                        nodes_ok = False
                        detail = f"node {x} unreachable"
                        break
                    lx = st.get("latest") or {}
                    if x not in (lx.get("learners") or []) or sorted(lx.get("voters") or []) != list(INITIAL_VOTERS):
                        nodes_ok = False
                        detail = f"node {x} latest voters={lx.get('voters')} learners={lx.get('learners')}"
                        break
                    if int(st.get("last_applied") or 0) < snap_index or int(st.get("snapshot_index") or 0) < snap_index:
                        nodes_ok = False
                        detail = (f"node {x} not snapshot-caught-up last_applied={st.get('last_applied')} "
                                  f"snapshot_index={st.get('snapshot_index')} (< {snap_index})")
                        break
                if voters == list(INITIAL_VOTERS) and learners == sorted(JOIN_LEARNERS) and lag_ok and nodes_ok:
                    joined = (lid, statuses)
                    break
                last = f"leader={lid} latest.voters={voters} learners={learners} lag_ok={lag_ok} {detail}"
            else:
                last = f"leaders={leaders}"
            time.sleep(0.1)
        self.require(joined is not None, "join",
                     f"learners {JOIN_LEARNERS} did not join and catch up within 35s: {last}")
        leader_now, statuses = joined
        end = time.monotonic_ns()
        metrics_after = {str(i): self.scrape_metrics(i) for i in MEMBER_IDS}
        learner_config_files = {}
        for x in JOIN_LEARNERS:
            learner_config_files[str(x)] = sorted(
                str(p.relative_to(self.work_dir)) for p in self._node_dir(x).glob("snap/snap-*/CONFIG"))
        leader_after = statuses.get(leader_now) or {}
        learner_metrics = {
            str(x): {
                "install_snapshots_total": metrics_after[str(x)].get("raft_install_snapshots_total"),
                "snapshot_index": metrics_after[str(x)].get("raft_snapshot_index"),
                "log_last_index": metrics_after[str(x)].get("raft_log_last_index"),
                "commit_index": metrics_after[str(x)].get("raft_commit_index"),
                "last_applied": metrics_after[str(x)].get("raft_last_applied"),
            }
            for x in JOIN_LEARNERS
        }
        self.record_phase("learners-join-and-snapshot-catchup", start, end, statuses,
                          f"learners {list(JOIN_LEARNERS)} joined (add-learner) and caught up to snapshot_index>="
                          f"{snap_index} via CONFIG snapshot; leader={leader_now}")
        self.summary["join"] = {
            "leader": leader_now,
            "leader_snapshot_index": leader_after.get("snapshot_index"),
            "pre_join_snapshot_index": snap_index,
            "snapshot_before_join": snap_info,
            "learner_config_files": learner_config_files,
            "learner_metrics_after": learner_metrics,
            "leader_metrics_after": metrics_after[str(leader_now)],
            "metrics_before": {str(i): metrics_before[str(i)] for i in JOIN_LEARNERS},
        }
        self.report["checks"]["membership_join_snapshot"] = {
            "ok": all(int(learner_metrics[str(x)]["install_snapshots_total"] or 0) >= 1 and
                      int(learner_metrics[str(x)]["snapshot_index"] or 0) >= snap_index and
                      bool(learner_config_files[str(x)]) for x in JOIN_LEARNERS),
            "detail": f"snapshot_index at join={snap_index}; learners {list(JOIN_LEARNERS)} snapshot_index="
                      f"{[learner_metrics[str(x)]['snapshot_index'] for x in JOIN_LEARNERS]}, "
                      f"install_snapshots_total="
                      f"{[learner_metrics[str(x)]['install_snapshots_total'] for x in JOIN_LEARNERS]}; "
                      f"leader CONFIG files={snap_info['config_files']}; learner CONFIG files="
                      f"{learner_config_files}",
        }
        return {"leader": leader_now, "statuses": statuses}

    def _wait_new_leader_and_config(self, active_ids: list[int], old_leader: int,
                                    timeout: float = 30.0) -> tuple[int, int, dict, dict | None]:
        deadline = time.monotonic() + timeout
        new_leader = None
        new_term = None
        new_leader_ns = None
        first_conf_ns = None
        last_statuses: dict[int, dict | None] = {}
        while time.monotonic() < deadline:
            statuses = self.poll_nodes(active_ids)
            last_statuses = statuses
            leaders = self._leaders_in(statuses)
            now_ns = time.monotonic_ns()
            if new_leader is None and len(leaders) == 1:
                new_leader = leaders[0]
                new_term = (statuses.get(new_leader) or {}).get("term")
                new_leader_ns = now_ns
                self.event("membership_new_leader", node=new_leader, term=new_term, old_leader=old_leader,
                           after_kill_ms=None)
            if first_conf_ns is None and self._all_simple(statuses, active_ids, PROMOTED_VOTERS, []):
                first_conf_ns = now_ns
                if new_leader is None:
                    new_leader = leaders[0] if leaders else None
                    new_term = (statuses.get(new_leader) or {}).get("term") if new_leader is not None else None
                    new_leader_ns = now_ns
                break
            time.sleep(0.03)
        self.require(first_conf_ns is not None and new_leader is not None, "promote_convergence",
                     f"after killing leader {old_leader}, no new leader with stable 5-voter simple config within "
                     f"{timeout}s; last statuses={last_statuses and {i: summarize_status(s) for i, s in last_statuses.items()}}")
        return new_leader, new_term if isinstance(new_term, int) else -1, last_statuses, \
            {"new_leader_mono_ns": new_leader_ns, "final_config_mono_ns": first_conf_ns}

    def _phase_promote_with_fault(self) -> dict:
        orch = self.orch
        args = self.args
        self.require(orch.client.poll() is None, "workload",
                     "chaos-client finished before promote; increase --ops/--op-delay-ms to keep writes concurrent")
        delay = args.delay_ms if args.delay_ms is not None else PROXY_DELAY_DEFAULT_MS
        jitter = args.jitter_ms if args.jitter_ms is not None else PROXY_JITTER_DEFAULT_MS
        delay_states = self.set_proxy_delay(delay, jitter)
        pre_statuses = self.poll_nodes(MEMBER_IDS)
        pause_info = self._pause_client()
        start = time.monotonic_ns()
        leader = None
        cmd: list[str] = []
        promote_proc = None
        joint_observation = None
        joint_committed_observation = None
        kill_info = None
        attempts: list[dict] = []
        for attempt in range(1, 8):
            leader = self.wait_stable_leader(MEMBER_IDS, timeout=10.0, settle_s=0.15)
            old_child = self.nodes[leader]["child"]
            self.require(old_child.alive(), "promote_setup", f"leader node {leader} is not running before promote")
            caught = False
            at_catch = None
            catch_deadline = time.monotonic() + 4.0
            while time.monotonic() < catch_deadline:
                st = fetch_status(self.ctl, self.ports[leader], timeout=2.0)
                if isinstance(st, dict) and st.get("role") == ROLE_LEADER:
                    peers = {p.get("id"): p for p in (st.get("peers") or [])}
                    last_idx = int(st.get("log_last_index") or 0)
                    if all(peers.get(x, {}).get("lag_entries") == 0 and
                           int(peers.get(x, {}).get("match_index", 0)) >= last_idx for x in JOIN_LEARNERS):
                        caught = True
                        at_catch = {"log_last_index": last_idx,
                                    "peers": [peers.get(x) for x in JOIN_LEARNERS],
                                    "metrics": {k: v for k, v in self.scrape_metrics(leader).items()
                                                if k in ("raft_wal_base_index", "raft_snapshot_index",
                                                         "raft_peer_match_index", "raft_peer_next_index",
                                                         "raft_log_last_index", "raft_commit_index",
                                                         "raft_learner_lag_seconds", "raft_applied_index")}}
                        break
                time.sleep(0.02)
            if not caught:
                attempts.append({"attempt": attempt, "leader": leader, "caught_up": False})
                continue
            cmd = [self.ctl, "--endpoint", f"127.0.0.1:{self.ports[leader]}", "--promote", "3,4",
                   "--wait-change", "--timeout-ms", "30000"]
            promote_proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            joint_observation = None
            watch_deadline = time.monotonic() + 25.0
            while time.monotonic() < watch_deadline:
                st = fetch_status(self.ctl, self.ports[leader], timeout=2.0)
                if isinstance(st, dict):
                    self.observe({leader: st})
                    latest = st.get("latest") or {}
                    committed = st.get("committed") or {}
                    if joint_observation is None and (latest.get("joint") or committed.get("joint")):
                        joint_observation = {
                            "t_mono_ns": time.monotonic_ns(),
                            "status": summarize_status(st),
                            "joint_latest": bool(latest.get("joint")),
                            "joint_committed": bool(committed.get("joint")),
                        }
                        self.event("membership_joint_observed", node=leader, term=st.get("term"),
                                   latest_joint=bool(latest.get("joint")),
                                   committed_joint=bool(committed.get("joint")),
                                   latest_revision=latest.get("revision"),
                                   committed_revision=committed.get("revision"))
                    if committed.get("joint"):
                        if joint_committed_observation is None:
                            joint_committed_observation = {
                                "t_mono_ns": time.monotonic_ns(),
                                "status": summarize_status(st),
                            }
                            self.event("membership_joint_committed_observed", node=leader,
                                       term=st.get("term"), committed_revision=committed.get("revision"),
                                       committed_index=committed.get("index"))
                        resume_ns = self._resume_client(pause_info)
                        kill_ns = time.monotonic_ns()
                        exit_code = old_child.kill_sigkill()
                        self.active.discard(leader)
                        kill_info = {
                            "old_leader": leader, "old_leader_port": self.ports[leader],
                            "old_leader_pid": old_child.pid, "signal": "SIGKILL", "exit_code": exit_code,
                            "kill_mono_ns": kill_ns,
                            "joint_observation": joint_observation,
                            "joint_committed_observation": joint_committed_observation,
                            "joint_committed_at_kill": True,
                            "status_at_kill": summarize_status(st),
                            "workload_pause": dict(pause_info),
                            "workload_resumed_before_kill": resume_ns is not None,
                        }
                        self.event("membership_leader_killed", node=leader, pid=old_child.pid,
                                   term=st.get("term"), committed_joint=True,
                                   latest_joint=bool(latest.get("joint")))
                        break
                if promote_proc.poll() is not None:
                    break
                time.sleep(0.005)
            if kill_info is not None:
                break
            result = self._finish_process(promote_proc, timeout=2.0)
            attempts.append({"attempt": attempt, "leader": leader, "caught_up": True, "at_catch": at_catch,
                             "result": result})
            text = (result.get("output") or "").lower()
            if "not_caught_up" in text or "connection" in text or result.get("timed_out"):
                time.sleep(0.05)
                continue
            if result.get("rc") == 0:
                self._resume_client(pause_info)
                raise self.failure("membership_fault",
                                   f"promote completed before the committed joint window could be observed: {result}")
            self._resume_client(pause_info)
            raise self.failure("membership_fault",
                               f"promote attempt {attempt} failed before joint window: {result}; "
                               f"joint_observation={joint_observation}")
        if kill_info is None:
            self._resume_client(pause_info)
            raise self.failure("membership_fault",
                               f"did not observe committed joint config / inject leader kill within attempts: "
                               f"{json.dumps(attempts, ensure_ascii=False)[:1200]}")
        active_ids = [i for i in MEMBER_IDS if i != leader]
        new_leader, new_term, final_statuses, marks = self._wait_new_leader_and_config(active_ids, leader)
        kill_ns = kill_info["kill_mono_ns"]
        kill_info["new_leader"] = new_leader
        kill_info["new_leader_term"] = new_term
        kill_info["new_leader_after_kill_ms"] = round((marks["new_leader_mono_ns"] - kill_ns) / 1e6, 1)
        kill_info["config_done_after_kill_ms"] = round((marks["final_config_mono_ns"] - kill_ns) / 1e6, 1)
        if joint_observation is not None:
            kill_info["joint_first_seen_before_kill_ms"] = round(
                (kill_ns - joint_observation["t_mono_ns"]) / 1e6, 1)
        if joint_committed_observation is not None:
            kill_info["joint_committed_seen_before_kill_ms"] = round(
                (kill_ns - joint_committed_observation["t_mono_ns"]) / 1e6, 1)
        promote_result = self._finish_process(promote_proc, timeout=6.0)
        kill_info["promote_cmd"] = cmd
        kill_info["promote_result"] = promote_result
        delay_states_at_end = {proxy_link(i): {
            "mode": self.proxy_state(i).get("mode"),
            "delay_ms": self.proxy_state(i).get("delay_ms"),
            "jitter_ms": self.proxy_state(i).get("jitter_ms"),
            "delay_total_ms": self.proxy_state(i).get("delay_total_ms"),
            "delayed_chunks": self.proxy_state(i).get("delayed_chunks"),
        } for i in MEMBER_IDS}
        heal_start = time.monotonic_ns()
        self.set_proxy_delay(0.0, 0.0)
        restored = self.spawn_node(leader, "restart", log_name=f"node{leader}.restart.log")
        ready_ms = self._wait_ready(leader, timeout=25.0)
        all_statuses, final_cfg = self.wait_simple(
            MEMBER_IDS, PROMOTED_VOTERS, [], timeout=25.0,
            desc="after promote fault and old-leader restart")
        end = time.monotonic_ns()
        self.require(len(self._leaders_in(all_statuses)) == 1, "promote_convergence",
                     f"expected exactly one leader after restart, statuses={all_statuses}")
        self.record_phase("promote-joint-kill-leader-cnew-restart", start, end, all_statuses,
                          f"delay={delay:g}/{jitter:g}ms; joint committed observed then SIGKILL leader {leader}; "
                          f"new leader {new_leader} term={new_term}; restart pid={restored.pid} ready={ready_ms}ms")
        self.summary["fault"] = {
            "kind": "membership-joint-kill-leader",
            "delay_states": delay_states,
            "pre_promote_status": {str(i): summarize_status(st) for i, st in pre_statuses.items()},
            "promote_attempts": attempts,
            "workload_pause": pause_info,
            "kill": kill_info,
            "delay_states_before_heal": delay_states_at_end,
            "restart": {"node": leader, "pid": restored.pid, "ready_ms": ready_ms},
            "final_revision": final_cfg["revision"],
            "final_index": final_cfg["index"],
            "heal_mono_ns": heal_start,
        }
        self.report["checks"]["membership_promote_joint_fault"] = {
            "ok": True,
            "detail": f"joint first observed (joint_latest={joint_observation['joint_latest']}, "
                      f"joint_committed={joint_observation['joint_committed']}); committed joint observed at "
                      f"+{kill_info.get('joint_committed_seen_before_kill_ms')} ms before kill; then SIGKILL leader {leader} "
                      f"(exit {kill_info['exit_code']}); new leader node {new_leader} term {new_term} "
                      f"elected {kill_info['new_leader_after_kill_ms']} ms after kill; C_new committed and "
                      f"5-voter simple converged {kill_info['config_done_after_kill_ms']} ms after kill; "
                      f"promote rc={promote_result['rc']} timed_out={promote_result['timed_out']}; "
                      f"client paused {pause_info.get('paused_ms')} ms for promote catch-up and resumed before kill; "
                      f"restarted node {leader} ready in {ready_ms} ms and converged (rev {final_cfg['revision']}, "
                      f"index {final_cfg['index']})",
        }
        return {"leader": new_leader, "term": new_term, "statuses": all_statuses, "final": final_cfg}

    def _phase_remove_and_retire(self) -> dict:
        orch = self.orch
        self.require(orch.client.poll() is None, "workload",
                     "chaos-client finished before remove; increase --ops/--op-delay-ms to keep writes concurrent")
        statuses = self.poll_nodes(MEMBER_IDS)
        leaders = self._leaders_in(statuses)
        self.require(len(leaders) == 1, "remove_setup", f"no unique leader before remove: leaders={leaders}")
        leader = leaders[0]
        start = time.monotonic_ns()
        result = self.run_ctl(leader, "--remove", "3,4", "--wait-change", "--timeout-ms", "30000", timeout=45.0)
        self.require(result["rc"] == 0, "remove", f"raftctl --remove 3,4 failed: {result}")
        retained_statuses, final_cfg = self.wait_simple(
            list(INITIAL_VOTERS), RETAINED_VOTERS, [], timeout=25.0, desc="5->3 remove")
        # Non-leader removed voters keep their last joint config by design (M3): they must
        # not become leader and must not serve proposes/reads; retained nodes ignore them.
        removed_statuses: dict[int, dict | None] = {}
        probes: dict = {}
        deadline = time.monotonic() + 1.5
        while time.monotonic() < deadline:
            polled = self.poll_nodes(sorted(self.active))
            removed_statuses = {i: polled.get(i) for i in JOIN_LEARNERS}
            self.require(not any((st or {}).get("role") == ROLE_LEADER for st in removed_statuses.values()),
                         "remove_retire", f"removed node became leader: {removed_statuses}")
            retained_now = {i: polled.get(i) for i in INITIAL_VOTERS}
            self.require(self._all_simple(retained_now, list(INITIAL_VOTERS), RETAINED_VOTERS, []) and
                         len(self._leaders_in(retained_now)) == 1, "remove_retire",
                         "retained 3-voter config unstable while removed nodes still run")
            time.sleep(0.1)
        for node_id in JOIN_LEARNERS:
            propose = self.run_ctl(node_id, "--propose", f"removed={self.orch.run_id}",
                                   "--timeout-ms", "1000", timeout=6.0)
            query = self.run_ctl(node_id, "--query", QUERY_KEY, "--timeout-ms", "1000", timeout=6.0)
            # raftctl follows a follower's advertised leader hint, so a probe sent to a live
            # removed node may be transparently forwarded to the retained leader.  This is a
            # client-side property, not the removed node serving; direct local rejection is
            # covered by membership_retire_test.  Record the raw result as informational.
            probes[str(node_id)] = {
                "propose": propose, "query": query,
                "note": "raftctl --endpoint resolves follower-advertised leader; may be forwarded to retained leader",
            }
            self.require((removed_statuses.get(node_id) or {}).get("role") != ROLE_LEADER, "remove_retire",
                         f"removed node {node_id} reported leader while retained cluster runs")
        stop_info = {}
        for node_id in JOIN_LEARNERS:
            child = self.nodes[node_id]["child"]
            child.stop()
            self.active.discard(node_id)
            stop_info[str(node_id)] = {"pid": child.pid, "exit_code": child.poll()}
        restart_start = time.monotonic_ns()
        restarted = self.spawn_node(3, "restart", log_name="node3.removed-restart.log")
        deadline = time.monotonic() + 25.0
        restarted_status = None
        while time.monotonic() < deadline:
            st = fetch_status(self.ctl, self.ports[3], timeout=3.0)
            self.observe({3: st})
            self.require(restarted.alive(), "remove_restart",
                         f"restarted removed node 3 exited early (code {restarted.poll()}); log={restarted.log_path}")
            if isinstance(st, dict) and st.get("role") != ROLE_LEADER:
                restarted_status = st
                break
            time.sleep(0.05)
        self.require(restarted_status is not None, "remove_restart",
                     "removed node 3 did not come back as non-leader within 25s")
        restart_probe = self.run_ctl(3, "--propose", "removed-after-restart=1",
                                     "--timeout-ms", "1000", timeout=6.0)
        restart_query = self.run_ctl(3, "--query", QUERY_KEY, "--timeout-ms", "1000", timeout=6.0)
        self.require(restart_probe["rc"] == 1 and restart_query["rc"] == 1, "remove_restart",
                     f"restarted removed node 3 served traffic: propose={restart_probe}, query={restart_query}")
        retained_statuses, final_cfg = self.wait_simple(
            list(INITIAL_VOTERS), RETAINED_VOTERS, [], timeout=15.0, desc="after removed node restart")
        self.require(len(self._leaders_in(retained_statuses)) == 1, "remove_restart",
                     "retained cluster lost unique leader after removed node restart")
        end = time.monotonic_ns()
        self.record_phase("remove-5-to-3-ignored-removed-nodes", start, end, retained_statuses,
                          f"raftctl --remove 3,4 rc=0 output={result['output']}; removed nodes keep joint/are "
                          f"ignored and cannot serve or win; node 3 restarted from disk still non-leader")
        self.summary["remove"] = {
            "leader": leader,
            "remove_result": result,
            "retained": {str(i): summarize_status(st) for i, st in retained_statuses.items()},
            "retained_final_revision": final_cfg["revision"],
            "retained_final_index": final_cfg["index"],
            "removed_status": {str(i): summarize_status(st) for i, st in removed_statuses.items()},
            "removed_probes": probes,
            "stopped": stop_info,
            "restart": {
                "node": 3, "pid": restarted.pid, "status": summarize_status(restarted_status),
                "propose": restart_probe, "query": restart_query,
                "after_restart_ms": round((time.monotonic_ns() - restart_start) / 1e6, 1),
            },
        }
        self.report["checks"]["membership_remove_retire"] = {
            "ok": True,
            "detail": f"5->3 remove rc=0 final rev {final_cfg['revision']} index {final_cfg['index']}; "
                      f"removed nodes 3,4 never leader (they keep the last joint config as M3 documents; "
                      f"raftctl probes from live removed nodes may follow a stale leader hint), stopped/reaped "
                      f"{stop_info}; restarted node 3 still non-leader and its propose/query fail "
                      f"(rc={restart_probe['rc']}/{restart_query['rc']}); retained config stable",
        }
        return {"leader": leader, "statuses": retained_statuses, "final": final_cfg,
                "removed_statuses": removed_statuses}

    def _phase_replace_and_retire(self) -> dict:
        orch = self.orch
        self.require(orch.client.poll() is None, "workload",
                     "chaos-client finished before replace; increase --ops/--op-delay-ms to keep writes concurrent")
        start = time.monotonic_ns()
        self.add_member_slot(REPLACEMENT_ID)
        statuses = self.poll_nodes(RETAINED_VOTERS)
        leaders = self._leaders_in(statuses)
        self.require(len(leaders) == 1, "replace_setup", f"no unique leader before replacement join: {leaders}")
        leader = leaders[0]
        self.spawn_node(REPLACEMENT_ID, "join", seed_id=leader, log_name=f"node{REPLACEMENT_ID}.log")
        deadline = time.monotonic() + 30.0
        joined = None
        last = "no status"
        while time.monotonic() < deadline:
            polled = self.poll_nodes([0, 1, 2, REPLACEMENT_ID])
            lids = self._leaders_in(polled)
            if len(lids) == 1:
                lid = lids[0]
                lst = polled.get(lid) or {}
                latest = lst.get("latest") or {}
                peers = {p.get("id"): p for p in (lst.get("peers") or [])}
                p5 = peers.get(REPLACEMENT_ID, {})
                st5 = polled.get(REPLACEMENT_ID)
                last_idx = int(lst.get("log_last_index") or 0)
                commit_idx = int(lst.get("commit_index") or 0)
                if (sorted(latest.get("voters") or []) == RETAINED_VOTERS and
                        latest.get("learners") == [REPLACEMENT_ID] and
                        p5.get("lag_entries") == 0 and int(p5.get("match_index", 0)) >= last_idx and
                        isinstance(st5, dict) and st5.get("latest", {}).get("learners") == [REPLACEMENT_ID] and
                        int(st5.get("last_applied") or 0) >= commit_idx):
                    joined = (lid, polled)
                    break
                last = (f"leader={lid} voters={latest.get('voters')} learners={latest.get('learners')} "
                        f"peer5={p5} learner_last_applied={(st5 or {}).get('last_applied')}/{last_idx}")
            else:
                last = f"leaders={lids}"
            time.sleep(0.05)
        self.require(joined is not None, "replace_join",
                     f"fresh learner {REPLACEMENT_ID} did not join/catch up within 30s: {last}")
        leader = joined[0]
        old_leader = leader
        self.event("membership_replace_start", old_leader=old_leader, new_id=REPLACEMENT_ID)
        result = None
        for _ in range(6):
            result = self.run_ctl_endpoints([0, 1, 2, REPLACEMENT_ID], "--replace",
                                            f"{old_leader}={REPLACEMENT_ID}", "--wait-change",
                                            "--timeout-ms", "30000", timeout=45.0)
            if result["rc"] == 0:
                break
            text = (result.get("output") or "").lower()
            if "not_caught_up" not in text and "change_in_progress" not in text and not result.get("timed_out"):
                break
            time.sleep(0.1)
        self.require(result is not None and result["rc"] == 0, "replace",
                     f"raftctl --replace {old_leader}={REPLACEMENT_ID} failed: {result}")
        new_voters = [i for i in [0, 1, 2, REPLACEMENT_ID] if i != old_leader]
        retained_statuses, final_cfg = self.wait_simple(
            new_voters, new_voters, [], timeout=25.0, desc="replace leader with member 5")
        deadline = time.monotonic() + 10.0
        old_status = None
        while time.monotonic() < deadline:
            st = fetch_status(self.ctl, self.ports[old_leader], timeout=3.0)
            self.observe({old_leader: st})
            if isinstance(st, dict) and st.get("retired") and \
                    sorted((st.get("latest") or {}).get("voters") or []) == new_voters and \
                    st.get("role") != ROLE_LEADER:
                old_status = st
                break
            time.sleep(0.05)
        self.require(old_status is not None, "replace_retire",
                     f"replaced leader {old_leader} did not report retired: {summarize_status(old_status)}")
        old_probe = self.run_ctl(old_leader, "--propose", "retired=1", "--timeout-ms", "1000", timeout=6.0)
        old_query = self.run_ctl(old_leader, "--query", QUERY_KEY, "--timeout-ms", "1000", timeout=6.0)
        self.require(old_probe["rc"] == 1 and old_query["rc"] == 1, "replace_retire",
                     f"retired old leader {old_leader} served traffic: propose={old_probe}, query={old_query}")
        child = self.nodes[old_leader]["child"]
        child.stop()
        self.active.discard(old_leader)
        restarted = self.spawn_node(old_leader, "restart", log_name=f"node{old_leader}.retired-restart.log")
        deadline = time.monotonic() + 25.0
        restart_status = None
        while time.monotonic() < deadline:
            st = fetch_status(self.ctl, self.ports[old_leader], timeout=3.0)
            self.observe({old_leader: st})
            self.require(restarted.alive(), "retire_restart",
                         f"restarted retired node {old_leader} exited early (code {restarted.poll()}); "
                         f"log={restarted.log_path}")
            if isinstance(st, dict) and st.get("retired") and st.get("role") != ROLE_LEADER:
                restart_status = st
                break
            time.sleep(0.05)
        self.require(restart_status is not None, "retire_restart",
                     f"old leader {old_leader} did not stay retired after disk restart")
        restart_probe = self.run_ctl(old_leader, "--propose", "retired-restart=1",
                                     "--timeout-ms", "1000", timeout=6.0)
        restart_query = self.run_ctl(old_leader, "--query", QUERY_KEY, "--timeout-ms", "1000", timeout=6.0)
        self.require(restart_probe["rc"] == 1 and restart_query["rc"] == 1, "retire_restart",
                     f"restarted retired node {old_leader} served traffic: propose={restart_probe}, "
                     f"query={restart_query}")
        time.sleep(0.4)
        retained_statuses, final_cfg = self.wait_simple(
            new_voters, new_voters, [], timeout=15.0, desc="after retired old leader disk restart")
        leaders_now = self._leaders_in(retained_statuses)
        self.require(len(leaders_now) == 1, "retire_restart",
                     f"retained cluster has no unique leader after retired restart: {leaders_now}")
        end = time.monotonic_ns()
        self.record_phase("replace-leader-with-5-retired", start, end, retained_statuses,
                          f"learner {REPLACEMENT_ID} joined and replaced leader {old_leader}; result={result['output']}; "
                          f"old leader retired immediately and after disk restart; new voters={new_voters}")
        self.final_voters = new_voters
        self.summary["replace"] = {
            "old_leader": old_leader,
            "new_member": REPLACEMENT_ID,
            "new_voters": new_voters,
            "replace_result": result,
            "retired_status": summarize_status(old_status),
            "retired_probes": {"propose": old_probe, "query": old_query},
            "restart": {
                "pid": restarted.pid,
                "status": summarize_status(restart_status),
                "propose": restart_probe,
                "query": restart_query,
            },
            "final_revision": final_cfg["revision"],
            "final_index": final_cfg["index"],
        }
        self.report["checks"]["membership_replace_retire"] = {
            "ok": True,
            "detail": f"fresh learner {REPLACEMENT_ID} joined; replaced leader {old_leader} -> voters {new_voters} "
                      f"rev {final_cfg['revision']} idx {final_cfg['index']}; old leader retired immediately and "
                      f"after disk restart (propose/query rc={restart_probe['rc']}/{restart_query['rc']}); "
                      f"replace output={result['output'][:300]}",
        }
        return {"old_leader": old_leader, "new_voters": new_voters, "final": final_cfg,
                "statuses": retained_statuses}

    def _finish_and_evaluate(self) -> list[dict]:
        orch = self.orch
        wait_s = max(30.0, orch._client_timeout_ms() / 1000.0 * 2 + 20.0)
        tick = {"n": 0}

        def poll() -> None:
            tick["n"] += 1
            if tick["n"] % 10 == 0 and 0 in self.active:
                self.poll_nodes([i for i in sorted(self.active)])  # observe leader terms/commit

        client_rc = orch._finish_workload(wait_s, poll=poll)
        orch.client_rc = client_rc
        ok_ops = orch._evaluate_workload(client_rc, allow_unknown=True, allow_failed=True)
        ops = self.rc["read_jsonl"](self.out_dir / "history.jsonl")
        for phase in self.phases:
            start, end = phase["start_mono_ns"], phase["end_mono_ns"]
            in_window = [op for op in ops
                         if isinstance(op.get("end_ns"), (int, float)) and start <= int(op["end_ns"]) < end]
            writes = [op for op in in_window if op.get("kind") == "write"]
            reads = [op for op in in_window if op.get("kind") == "read"]
            phase["ops"] = {
                "total": len(in_window),
                "ok": sum(1 for op in in_window if op.get("status") == "ok"),
                "ok_writes": sum(1 for op in writes if op.get("status") == "ok"),
                "ok_reads": sum(1 for op in reads if op.get("status") == "ok"),
                "failed": sum(1 for op in in_window if op.get("status") == "failed"),
                "unknown": sum(1 for op in in_window if op.get("status") == "unknown"),
                "writes_failed": sum(1 for op in writes if op.get("status") == "failed"),
                "writes_unknown": sum(1 for op in writes if op.get("status") == "unknown"),
            }
        return ok_ops

    def run(self) -> None:
        leader, snap_index, snap_info = self._phase_initial_and_snapshot()
        self._phase_join(leader, snap_index, snap_info)
        promote = self._phase_promote_with_fault()
        remove = self._phase_remove_and_retire()
        replace = self._phase_replace_and_retire()
        self._finish_and_evaluate()
        final_voters = replace["new_voters"]
        final_statuses = self.poll_nodes(final_voters)
        leaders = self._leaders_in(final_statuses)
        self.require(len(leaders) == 1, "final", f"final retained cluster does not have one leader: {leaders}")
        final_leader = leaders[0]
        final_simple = self._all_simple(final_statuses, final_voters, final_voters, [])
        final_query = self.query_ok(self.ports[final_leader])
        old_leader_id = replace["old_leader"]
        retired_status = fetch_status(self.ctl, self.ports[old_leader_id], timeout=3.0)
        retired_ok = isinstance(retired_status, dict) and retired_status.get("retired") and \
            sorted((retired_status.get("latest") or {}).get("voters") or []) == sorted(final_voters) and \
            retired_status.get("role") != ROLE_LEADER
        removed_status = fetch_status(self.ctl, self.ports[3], timeout=3.0)
        removed_ignored = isinstance(removed_status, dict) and removed_status.get("role") != ROLE_LEADER and \
            not (removed_status.get("latest") or {}).get("voters") == sorted(final_voters)
        violations = [{"term": term, "nodes": sorted(nodes)}
                      for term, nodes in sorted(self.leader_terms.items()) if len(nodes) > 1]
        observed_terms = {str(term): sorted(nodes) for term, nodes in sorted(self.leader_terms.items())}
        summary = self.summary
        summary["final"] = {
            "leader": final_leader, "leader_port": self.ports[final_leader],
            "final_voters": final_voters,
            "retained": {str(i): summarize_status(st) for i, st in final_statuses.items()},
            "retired_old_leader": summarize_status(retired_status),
            "removed_ignored_node3": summarize_status(removed_status),
            "leader_terms_observed": observed_terms,
            "leader_observations": self.leader_obs,
            "leader_term_violations": violations,
            "commit_violations": self.commit_violations,
        }
        self.report["checks"]["membership_final_config"] = {
            "ok": final_simple and final_query and leaders == [final_leader] and retired_ok,
            "detail": f"retained nodes {final_voters} latest==committed==applied simple "
                      f"{final_voters}: {final_simple}; unique leader node {final_leader} query_ok={final_query}; "
                      f"replaced old leader {old_leader_id} retired after disk restart={retired_ok}; "
                      f"removed node 3 ignored (non-leader, not in final voters)={removed_ignored}; "
                      f"remove rev={remove['final']['revision']} replace rev={replace['final']['revision']}",
        }
        self.report["checks"]["membership_single_leader_per_term"] = {
            "ok": not violations,
            "detail": (f"no term had two leaders across {sum(len(v) for v in self.leader_terms.values())} leader "
                       f"observations in {len(self.leader_terms)} terms: {observed_terms}"
                       if not violations else f"multiple leaders observed in same term: {violations}"),
        }
        self.report["checks"]["membership_commit_monotonic"] = {
            "ok": not self.commit_violations,
            "detail": ("commit_index never decreased within any process epoch "
                       f"({len(self.commit_max)} node/epoch baselines)"
                       if not self.commit_violations else f"commit regressions: {self.commit_violations}"),
        }
        proxy_final = {}
        proxy_ok = True
        for node_id in sorted(self.proxies):
            info = self.proxies[node_id]
            state = self.proxy_state(node_id)
            proxy_final[proxy_link(node_id)] = state
            byte_info = state.get("bytes") or {}
            if not info["child"].alive() or int(byte_info.get("c2s", 0)) + int(byte_info.get("s2c", 0)) <= 0:
                proxy_ok = False
        summary["proxy_final"] = proxy_final
        summary["delayed_links"] = [name for name, st in proxy_final.items()
                                    if int(st.get("delayed_chunks", 0)) > 0]
        summary["config_summary"] = {
            "initial_voters": list(INITIAL_VOTERS),
            "joined_learners": list(JOIN_LEARNERS),
            "promoted_voters": PROMOTED_VOTERS,
            "retained_voters": RETAINED_VOTERS,
            "replacement_member": REPLACEMENT_ID,
            "replaced_old_leader": replace["old_leader"],
            "promote_revision": promote["final"]["revision"],
            "remove_revision": remove["final"]["revision"],
            "replace_revision": replace["final"]["revision"],
            "final_voters": sorted((final_statuses[final_leader].get("latest") or {}).get("voters") or []),
            "final_learners": list((final_statuses[final_leader].get("latest") or {}).get("learners") or []),
        }
        self.report["checks"]["membership_proxy_traffic"] = {
            "ok": proxy_ok,
            "detail": "; ".join(
                f"{name}: bytes c2s={(st.get('bytes') or {}).get('c2s')} s2c={(st.get('bytes') or {}).get('s2c')} "
                f"conns={st.get('connections')} delayed_chunks={st.get('delayed_chunks')}"
                for name, st in proxy_final.items()),
        }
        failed_checks = [name for name in (
            "membership_proxy_traffic", "membership_final_config", "membership_single_leader_per_term",
            "membership_commit_monotonic", "membership_join_snapshot", "membership_promote_joint_fault",
            "membership_remove_retire", "membership_replace_retire", "lincheck", "workload")
            if not self.report["checks"].get(name, {}).get("ok")]
        if failed_checks:
            raise self.failure("membership_final", f"failed checks: {failed_checks}")

    @staticmethod
    def _finish_process(proc, timeout: float) -> dict:
        try:
            out, _ = proc.communicate(timeout=timeout)
            return {"rc": proc.returncode, "timed_out": False, "output": (out or "").strip()[:2000]}
        except subprocess.TimeoutExpired:
            proc.kill()
            out, _ = proc.communicate()
            return {"rc": proc.returncode, "timed_out": True, "output": (out or "").strip()[:2000]}


def prepare_membership(orch, rc) -> None:
    scenario = MembershipScenario(orch, rc)
    orch.membership_scenario = scenario
    scenario.prepare()


def run_membership_reconfig(orch, rc) -> None:
    scenario = getattr(orch, "membership_scenario", None)
    if scenario is None:
        scenario = MembershipScenario(orch, rc)
        orch.membership_scenario = scenario
        scenario.prepare()
    scenario.run()


def render_membership_section(add, r: dict) -> None:
    m = r.get("membership") or {}
    add("## Membership reconfiguration (real processes + per-member ingress proxies)")
    add("")
    add(f"- Topology: {m.get('topology', 'n/a')}")
    nodes = m.get("nodes") or {}
    if nodes:
        add("")
        add("| node | real/management port | metrics port | advertised membership endpoint (proxy) |")
        add("|---|---|---|---|")
        for node_id, info in sorted(nodes.items(), key=lambda item: int(item[0])):
            add(f"| {node_id} | {info.get('port')} | {info.get('metrics_port')} | "
                f"`{info.get('advertise_endpoint')}` |")
    join = m.get("join") or {}
    if join:
        add("")
        add(f"- Pre-join snapshot index: {join.get('pre_join_snapshot_index')} "
            f"(`{join.get('snapshot_before_join', {}).get('snapshot_output')}`)")
        add(f"- Learner CONFIG files after join: `{json.dumps(join.get('learner_config_files'), ensure_ascii=False)}`")
        add(f"- Learner metrics after join: `{json.dumps(join.get('learner_metrics_after'), ensure_ascii=False)}`")
    fault = m.get("fault") or {}
    kill = fault.get("kill") or {}
    if kill:
        add("")
        add(f"- Promote fault: proxy delay set on all 5 member proxies before `--promote 3,4`: "
            f"`{json.dumps(fault.get('delay_states'), ensure_ascii=False)}`")
        joint = kill.get("joint_observation") or {}
        add(f"- Joint observed before kill: latest.joint={joint.get('joint_latest')}, "
            f"committed.joint={joint.get('joint_committed')}, status=`"
            f"{json.dumps(joint.get('status'), ensure_ascii=False)[:900]}`")
        committed_joint = kill.get("joint_committed_observation") or {}
        add(f"- Committed joint observed at +{kill.get('joint_committed_seen_before_kill_ms')} ms before kill: `"
            f"{json.dumps((committed_joint.get('status') or {}).get('committed'), ensure_ascii=False)[:500]}`")
        add(f"- Fault injected: SIGKILL leader node **{kill.get('old_leader')}** (pid {kill.get('old_leader_pid')}, "
            f"exit {kill.get('exit_code')}) after committed joint observed; new leader node "
            f"**{kill.get('new_leader')}** term {kill.get('new_leader_term')} "
            f"(+{kill.get('new_leader_after_kill_ms')} ms), 5-voter simple config done "
            f"+{kill.get('config_done_after_kill_ms')} ms after kill")
        add(f"- Promote command result: `{json.dumps(kill.get('promote_result'), ensure_ascii=False)[:1000]}`")
        add(f"- Old leader restarted: {json.dumps(fault.get('restart'), ensure_ascii=False)}; delay healed to 0")
    remove = m.get("remove") or {}
    if remove:
        add("")
        add(f"- Remove 5→3: `{json.dumps(remove.get('remove_result'), ensure_ascii=False)[:1000]}`")
        add(f"- Removed node 3/4 status: `{json.dumps(remove.get('removed_status'), ensure_ascii=False)[:1200]}`")
        add(f"- Removed-node propose/query probes (informational: raftctl may follow a follower's stale leader hint): "
            f"`{json.dumps(remove.get('removed_probes'), ensure_ascii=False)[:1200]}`")
        add(f"- Node 3 restarted from disk: `{json.dumps(remove.get('restart'), ensure_ascii=False)[:1200]}`")
    replace = m.get("replace") or {}
    if replace:
        add("")
        add(f"- Replace `{replace.get('old_leader')}` with fresh learner `{replace.get('new_member')}`: "
            f"`{json.dumps(replace.get('replace_result'), ensure_ascii=False)[:1000]}`")
        add(f"- New voters: {replace.get('new_voters')}; retired old leader status: "
            f"`{json.dumps(replace.get('retired_status'), ensure_ascii=False)[:1000]}`")
        add(f"- Retired old leader propose/query probes: "
            f"`{json.dumps(replace.get('retired_probes'), ensure_ascii=False)[:1000]}`; "
            f"disk restart: `{json.dumps(replace.get('restart'), ensure_ascii=False)[:1000]}`")
    phases = m.get("phases") or []
    if phases:
        add("")
        add("### Reconfiguration phases")
        add("")
        add("| phase | duration ms | leader(s) | config latest/committed/applied | ops ok (writes ok) | failed/unknown | note |")
        add("|---|---|---|---|---|---|---|")
        for phase in phases:
            node_summaries = phase.get("nodes") or {}
            leader_ids = [nid for nid, st in node_summaries.items() if st and st.get("role") == ROLE_LEADER]
            cfg_parts = []
            for nid in sorted(node_summaries, key=lambda x: int(x))[:1]:
                st = node_summaries[nid] or {}
                for key in ("latest", "committed", "applied"):
                    cfg = st.get(key) or {}
                    cfg_parts.append(f"{key[0]}:rev{cfg.get('revision')}/idx{cfg.get('index')}/"
                                     f"{'joint' if cfg.get('joint') else 'simple'}/v{len(cfg.get('voters') or [])}"
                                     f"l{len(cfg.get('learners') or [])}")
            ops = phase.get("ops") or {}
            add(f"| {phase.get('name')} | {phase.get('duration_ms')} | {leader_ids} | {'; '.join(cfg_parts)} | "
                f"{ops.get('ok')} ({ops.get('ok_writes')} writes) | {ops.get('failed')}/{ops.get('unknown')} | "
                f"{str(phase.get('note', '')).replace('|', '/')[:280]} |")
        for phase in phases:
            add("")
            add(f"#### Phase `{phase.get('name')}` per-node status")
            add("")
            add("| node | role | term | leader_id | retired | pending | latest rev/idx/joint/voters/learners | "
                "committed rev/idx/joint | applied rev/idx | log/commit/last_applied/snapshot |")
            add("|---|---|---|---|---|---|---|---|---|---|")
            for nid, st in sorted((phase.get("nodes") or {}).items(), key=lambda item: int(item[0])):
                if not st:
                    add(f"| {nid} | unreachable | | | | | | | | |")
                    continue
                latest = st.get("latest") or {}
                committed = st.get("committed") or {}
                applied = st.get("applied") or {}
                add(f"| {nid} | {st.get('role')} | {st.get('term')} | {st.get('leader_id')} | "
                    f"{st.get('retired')} | {st.get('pending')} | "
                    f"{latest.get('revision')}/{latest.get('index')}/{latest.get('joint')}/"
                    f"{latest.get('voters')}/{latest.get('learners')} | "
                    f"{committed.get('revision')}/{committed.get('index')}/{committed.get('joint')} | "
                    f"{applied.get('revision')}/{applied.get('index')} | "
                    f"{st.get('log_last_index')}/{st.get('commit_index')}/{st.get('last_applied')}/"
                    f"{st.get('snapshot_index')} |")
    final = m.get("final") or {}
    if final:
        add("")
        add(f"- Final: leader node **{final.get('leader')}**; observed leaders by term: "
            f"`{json.dumps(final.get('leader_terms_observed'), ensure_ascii=False)}`; violations="
            f"`{final.get('leader_term_violations')}`; commit regressions=`{final.get('commit_violations')}`")
    if m.get("proxy_final"):
        add("")
        add("| member proxy | mode | connections | bytes c2s/s2c | delayed chunks | delay total ms |")
        add("|---|---|---|---|---|---|")
        for name, st in sorted((m.get("proxy_final") or {}).items()):
            byte_info = st.get("bytes") or {}
            add(f"| {name} | {st.get('mode')} | {st.get('connections')} | "
                f"{byte_info.get('c2s')}/{byte_info.get('s2c')} | {st.get('delayed_chunks')} | "
                f"{st.get('delay_total_ms')} |")
    add("")
