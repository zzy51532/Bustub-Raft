#!/usr/bin/env python3
"""逐行运行 BusTub 复制层（Windows / Linux 通用，Python 标准库）。

它不是"一键 CI"，而是把一次完整演示拆成可读的步骤：
  build -> 规划端口/目录 -> 启动 N 节点 -> 等 leader -> 写 -> 读 -> 指标 -> 快照
  -> kill leader -> 等新 leader -> 再写/读 -> 重启旧节点 -> 状态 -> 停机

用法：
  python3 scripts/run_project_step_by_step.py            # 交互式，每步按 Enter
  python3 scripts/run_project_step_by_step.py --auto     # 不暂停，直接跑完
  python3 scripts/run_project_step_by_step.py --nodes 5  # N=5
  python3 scripts/run_project_step_by_step.py --nodes 1  # 单节点（跳过故障演示）
  python3 scripts/run_project_step_by_step.py --skip-build
  python3 scripts/run_project_step_by_step.py --lease-read
  python3 scripts/run_project_step_by_step.py --trace-hops  # 每个源码跳转点按 Enter

Windows 用 `python scripts\\run_project_step_by_step.py`；
Linux/WSL 用 `python3 scripts/run_project_step_by_step.py`。
"""

from __future__ import annotations

import argparse
import os
import shutil
import signal
import socket
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IS_WINDOWS = os.name == "nt"
EXE = ".exe" if IS_WINDOWS else ""
DEFAULT_BUILD = "build" if IS_WINDOWS else "build-linux"

# 每一步对应的源码跳转点：(标签, 文件, 用于定位的 token)
# P1-S9（49b §3.11）：tcp_transport.cpp / raft_node.cpp 拆成职责文件后，这里同步改成
# 「新文件 + 新 token」（原 21 个指向 tcp_transport.cpp 的锚点里，服务端/选举/复制/apply
# 已分别落到 replica_server_serve.cpp / raft_election.cpp / raft_replication.cpp / raft_apply.cpp）。
DEBUG_VIEWS = {
    "build": [
        ("构建入口", "CMakeLists.txt", "project(BusTub"),
        ("复制层构建", "src/replication/CMakeLists.txt", "add_library("),
        ("进程入口", "tools/replicationd/replicationd.cpp", "auto main"),
    ],
    "start": [
        ("进程入口", "tools/replicationd/replicationd.cpp", "auto main"),
        ("开始监听", "src/replication/replica_server.cpp", "auto ReplicaServer::Start() -> bool"),
        ("Raft 线程", "src/replication/raft_election.cpp", "void RaftNode::RaftLoop()"),
        ("发起选举", "src/replication/raft_election.cpp", "auto RaftNode::StartElection() -> bool"),
        ("投票处理", "src/replication/raft_election.cpp", "auto RaftNode::Vote(const RequestVoteRequest"),
    ],
    "propose": [
        ("CLI 入口", "tools/raftctl/raftctl.cpp", "if (has_propose)"),
        ("客户端 RPC", "src/replication/tcp_transport.cpp", "auto TcpTransport::Propose"),
        ("服务端分发", "src/replication/replica_server_serve.cpp", "void ReplicaServer::ServeConnection"),
        ("Leader 写", "src/replication/raft_replication.cpp", "auto RaftNode::Propose(const std::string"),
        ("组提交", "src/replication/wal_writer.cpp", "auto WalWriter::Append"),
        ("分段 WAL", "src/replication/wal_log.cpp", "auto WalLog::AppendBatch"),
        ("复制到多数派", "src/replication/raft_replication.cpp", "void RaftNode::ReplicateOnce()"),
        ("推进 commit", "src/replication/raft_replication.cpp", "void RaftNode::AdvanceCommitLocked()"),
        ("apply 状态机", "src/replication/raft_apply.cpp", "auto RaftNode::ApplyCommitted() -> bool"),
    ],
    "query": [
        ("CLI 入口", "tools/raftctl/raftctl.cpp", "if (has_query)"),
        ("客户端 RPC", "src/replication/tcp_transport.cpp", "auto TcpTransport::Query"),
        ("ReadIndex/lease", "src/replication/raft_read.cpp", "auto RaftNode::Query(const QueryRequest"),
        ("状态机读", "src/include/replication/state_machine.h", "class KvStateMachine"),
    ],
    "metrics": [
        ("指标注册", "src/replication/replica_server.cpp", "void ReplicaServer::SetMetrics"),
        ("HTTP 启动", "src/replication/http_server.cpp", "auto HttpServer::Start"),
        ("Prometheus 渲染", "src/replication/metrics.cpp", "auto MetricsRegistry::Render"),
    ],
    "snapshot": [
        ("CLI 入口", "tools/raftctl/raftctl.cpp", "if (take_snapshot)"),
        ("管理 RPC", "src/replication/tcp_transport.cpp", "auto TcpTransport::TakeSnapshot"),
        ("拍快照", "src/replication/snapshot_service.cpp", "auto SnapshotService::TakeSnapshot"),
        ("状态机序列化", "src/include/replication/state_machine.h", "auto Serialize"),
        ("原子发布", "src/replication/snapshot_store.cpp", "auto SnapshotStore::Save"),
        ("回收 WAL", "src/replication/raft_recovery.cpp", "auto RaftNode::CompactWal"),
    ],
    "fault": [
        ("CheckQuorum 退位", "src/replication/raft_election.cpp", "void RaftNode::RaftLoop()"),
        ("两阶段选举", "src/replication/raft_election.cpp", "auto RaftNode::StartElection() -> bool"),
        ("投票持久化", "src/replication/hard_state.cpp", "auto HardState::Save"),
        ("新 leader 复制", "src/replication/raft_replication.cpp", "void RaftNode::ReplicateOnce()"),
    ],
    "restart": [
        ("恢复入口", "src/replication/raft_recovery.cpp", "auto RaftNode::RecoverFromWal"),
        ("快照读取", "src/replication/snapshot_store.cpp", "auto SnapshotStore::Load"),
        ("WAL 扫描", "src/replication/wal_log.cpp", "auto WalLog::ScanDirectory"),
        ("重新加入复制", "src/replication/replica_server_serve.cpp", "auto ReplicaServer::Apply(const AppendEntriesRequest"),
    ],
}


def log(message: str = "") -> None:
    print(message, flush=True)


class StepRunner:
    def __init__(self, args: argparse.Namespace) -> None:
        self.args = args
        self.build_dir = (ROOT / args.build_dir).resolve()
        self.bin_dir = self.build_dir / "bin"
        self.daemon = self.bin_dir / f"replicationd{EXE}"
        self.raftctl = self.bin_dir / f"raftctl{EXE}"
        stamp = time.strftime("%Y%m%d-%H%M%S")
        self.work_dir = (ROOT / args.work_dir / stamp).resolve() if args.work_dir else (
            ROOT / "artifacts" / "step-run" / stamp
        ).resolve()
        self.nodes: dict[int, subprocess.Popen] = {}
        self.node_logs: dict[int, tuple[object, object]] = {}
        self.node_args: dict[int, list[str]] = {}
        self.ports: list[int] = []
        self.metrics_ports: list[int] = []
        self.step_no = 0
        self.stopped = False
        self.debug = getattr(args, "debug", True) or getattr(args, "trace_hops", False)
        self.trace_hops = getattr(args, "trace_hops", False)

    # ---------------- 基础工具 ----------------
    def step(self, title: str) -> None:
        self.step_no += 1
        log("")
        log("=" * 78)
        log(f"[Step {self.step_no}] {title}")
        log("=" * 78)
        if not self.args.auto:
            try:
                answer = input("按 Enter 继续（输入 q 退出）: ").strip().lower()
            except EOFError:
                answer = "q"
            if answer == "q":
                raise KeyboardInterrupt

    def show(self, command: list[str]) -> None:
        log("$ " + " ".join(command))

    def run(self, command: list[str], *, cwd: Path | None = None, timeout: int = 60) -> tuple[int, str]:
        self.show(command)
        try:
            result = subprocess.run(
                command,
                cwd=str(cwd or ROOT),
                capture_output=True,
                text=True,
                timeout=timeout,
                check=False,
            )
        except subprocess.TimeoutExpired:
            log("  (超时)")
            return 124, ""
        except FileNotFoundError as exc:
            log(f"  (找不到可执行文件: {exc})")
            return 127, str(exc)
        except OSError as exc:
            log(f"  (无法执行: {exc})")
            return 126, str(exc)
        output = (result.stdout + result.stderr).strip()
        if output:
            for line in output.splitlines():
                log("  " + line)
        if result.returncode != 0:
            log(f"  (exit {result.returncode})")
        return result.returncode, output

    def find_line(self, relative: str, token: str) -> int | None:
        path = ROOT / relative
        if not path.exists():
            return None
        for number, line in enumerate(path.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            if token in line:
                return number
        return None

    def snippet(self, relative: str, line: int | None, context: int = 1) -> list[str]:
        if line is None:
            return []
        path = ROOT / relative
        if not path.exists():
            return []
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        start = max(1, line - context)
        end = min(len(lines), line + context)
        result = []
        for number in range(start, end + 1):
            marker = ">" if number == line else " "
            result.append(f"  {marker} {number:5d} | {lines[number - 1].rstrip()}")
        return result

    def show_hop(self, index: int, total: int, label: str, relative: str, token: str) -> None:
        line = self.find_line(relative, token)
        location = f"{relative}:{line}" if line else f"{relative}:?"
        log(f"  [{index}/{total}] {label:<14} {location}")
        for snippet_line in self.snippet(relative, line):
            log(snippet_line)

    def show_debug(self, view: str, note: str = "") -> None:
        if not self.debug:
            return
        hops = DEBUG_VIEWS.get(view, [])
        if not hops:
            return
        log("")
        log(f"[DEBUG] 代码跳转 {('— ' + note) if note else ''}（VS Code: Ctrl+P 输入 文件:行号）")
        if not self.trace_hops:
            for label, relative, token in hops:
                line = self.find_line(relative, token)
                location = f"{relative}:{line}" if line else f"{relative}:?"
                log(f"  {label:<14} {location}  [{token}]")
            return

        log("  模式: --trace-hops（每个跳转点前等 Enter；这是源码导览，不是进程级断点）")
        for index, (label, relative, token) in enumerate(hops, 1):
            self.show_hop(index, len(hops), label, relative, token)
            try:
                answer = input("      按 Enter 看下一个跳转点（q 退出）: ").strip().lower()
            except EOFError:
                answer = "q"
            if answer == "q":
                raise KeyboardInterrupt

    def tail_logs(self, limit: int = 4) -> None:
        if not self.debug:
            return
        log("")
        log("[DEBUG] 节点最近日志（完整日志在 node*/stdout.log / stderr.log）")
        shown = 0
        for node in sorted(self.nodes):
            base = self.work_dir / f"node{node}"
            for filename in ("stdout.log", "stderr.log"):
                path = base / filename
                if not path.exists():
                    continue
                lines = [ln for ln in path.read_text(encoding="utf-8", errors="replace").splitlines() if ln.strip()]
                for line in lines[-limit:]:
                    log(f"  node{node} {filename}: {line}")
                    shown += 1
                    if shown >= 12:
                        return

    @staticmethod
    def pick_ports(count: int) -> list[int]:
        ports: list[int] = []
        while len(ports) < count:
            sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
            sock.close()
            if port not in ports:
                ports.append(port)
        return ports

    def raftctl_cmd(self, command: list[str]) -> list[str]:
        cmd: list[str] = [str(self.raftctl)]
        for port in self.ports:
            cmd += ["--port", str(port)]
        return cmd + command

    def wait_leader(self, timeout: float = 15.0) -> int | None:
        deadline = time.time() + timeout
        while time.time() < deadline:
            result = subprocess.run(
                self.raftctl_cmd(["--leader"]),
                capture_output=True,
                text=True,
                timeout=5,
                check=False,
            )
            text = (result.stdout + result.stderr).strip()
            if result.returncode == 0 and text.isdigit():
                return int(text)
            time.sleep(0.1)
        return None

    def call_raftctl(self, command: list[str], timeout: int = 10) -> tuple[int, str]:
        result = subprocess.run(
            self.raftctl_cmd(command),
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
        return result.returncode, (result.stdout + result.stderr).strip()

    def propose(self, payload: str, attempts: int = 100) -> None:
        for _ in range(attempts):
            if self.wait_leader(2) is None:
                time.sleep(0.1)
                continue
            code, output = self.call_raftctl(["--propose", payload])
            if code == 0:
                self.show(self.raftctl_cmd(["--propose", payload]))
                for line in output.splitlines():
                    log("  " + line)
                return
            time.sleep(0.1)
        raise RuntimeError(f"propose 失败: {payload}")

    def query(self, key: str, attempts: int = 100) -> None:
        for _ in range(attempts):
            if self.wait_leader(2) is None:
                time.sleep(0.1)
                continue
            code, output = self.call_raftctl(["--query", key])
            if code == 0 and "found=" in output:
                self.show(self.raftctl_cmd(["--query", key]))
                for line in output.splitlines():
                    log("  " + line)
                return
            time.sleep(0.1)
        raise RuntimeError(f"query 失败: {key}")

    def leader_index(self) -> int | None:
        port = self.wait_leader(5)
        if port is None:
            return None
        try:
            return self.ports.index(port)
        except ValueError:
            return None

    def fetch_metrics(self, metrics_port: int) -> str:
        url = f"http://127.0.0.1:{metrics_port}/metrics"
        with urllib.request.urlopen(url, timeout=3) as response:  # noqa: S310
            return response.read().decode("utf-8", errors="replace")

    # ---------------- 生命周期 ----------------
    def find_cmake(self) -> str | None:
        if self.args.cmake:
            return self.args.cmake
        found = shutil.which("cmake")
        if found:
            return found
        candidates = []
        if IS_WINDOWS:
            roots = [
                os.environ.get("ProgramFiles", r"C:\Program Files"),
                os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)"),
            ]
            for root in roots:
                candidates += [
                    Path(root) / "CMake" / "bin" / "cmake.exe",
                    Path(root) / "Microsoft Visual Studio" / "2022" / "Community"
                    / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "CMake" / "bin" / "cmake.exe",
                    Path(root) / "Microsoft Visual Studio" / "2022" / "Community"
                    / "Common7" / "IDE" / "CommonExtensions" / "Microsoft" / "CMake" / "CMake" / "bin" / "cmake.exe",
                ]
        else:
            candidates += [Path("/usr/bin/cmake"), Path("/usr/local/bin/cmake")]
        for candidate in candidates:
            if candidate.exists():
                return str(candidate)
        return None

    def build(self) -> None:
        self.step("构建（cmake --build）")
        self.show_debug("build")
        if self.args.skip_build:
            log("跳过构建（--skip-build）")
        else:
            cmake = self.find_cmake()
            if cmake is None:
                raise RuntimeError(
                    "找不到 cmake：请把 CMake 加入 PATH，或用 --cmake <cmake路径>，或加 --skip-build 直接用已有 build/。"
                )
            jobs = str(max(1, os.cpu_count() or 1))
            code, _ = self.run([cmake, "--build", str(self.build_dir), "-j", jobs], timeout=1800)
            if code != 0:
                raise RuntimeError("构建失败")
        if not self.daemon.exists() or not self.raftctl.exists():
            raise RuntimeError(f"找不到二进制：{self.daemon} / {self.raftctl}")

    def plan(self) -> None:
        self.step("规划端口、数据目录、节点配置")
        self.ports = self.pick_ports(self.args.nodes)
        self.metrics_ports = self.pick_ports(self.args.nodes)
        self.work_dir.mkdir(parents=True, exist_ok=True)
        peers = ",".join(f"{i}:127.0.0.1:{self.ports[i]}" for i in range(self.args.nodes))
        log(f"节点数     : {self.args.nodes}")
        log(f"Raft 端口  : {self.ports}")
        log(f"metrics 端口: {self.metrics_ports}")
        log(f"peers      : {peers}")
        log(f"数据目录   : {self.work_dir}")

    def start_node(self, node: int) -> None:
        base = self.work_dir / f"node{node}"
        base.mkdir(parents=True, exist_ok=True)
        peers = ",".join(f"{i}:127.0.0.1:{self.ports[i]}" for i in range(self.args.nodes))
        daemon_args = [
            str(self.daemon),
            "--id", str(node),
            "--port", str(self.ports[node]),
            "--peers", peers,
            "--data-dir", str(base / "wal"),
            "--snapshot-dir", str(base / "snap"),
            "--hard-state", str(base / "hard_state.bin"),
            "--state-machine", "kv",
            "--metrics-port", str(self.metrics_ports[node]),
            "--log-level", "info" if self.debug else "warn",
            "--idle-ms", "0",
        ]
        if self.args.lease_read:
            daemon_args += ["--lease-read", "--lease-duration-ms", "150", "--max-clock-drift-ms", "20"]
        self.node_args[node] = daemon_args
        stdout = open(base / "stdout.log", "ab", buffering=0)  # noqa: SIM115
        stderr = open(base / "stderr.log", "ab", buffering=0)  # noqa: SIM115
        creationflags = 0
        if IS_WINDOWS:
            creationflags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
        proc = subprocess.Popen(  # noqa: S603
            daemon_args,
            stdout=stdout,
            stderr=stderr,
            stdin=subprocess.DEVNULL,
            cwd=str(ROOT),
            creationflags=creationflags,
        )
        self.nodes[node] = proc
        self.node_logs[node] = (stdout, stderr)
        log(f"  node{node}: pid={proc.pid} port={self.ports[node]} metrics={self.metrics_ports[node]}")

    def start_cluster(self) -> None:
        self.step(f"启动 {self.args.nodes} 节点集群")
        self.show_debug("start", "replicationd 启动 → RaftLoop → 选举")
        for node in range(self.args.nodes):
            self.start_node(node)
        time.sleep(0.5)
        leader = self.wait_leader()
        if leader is None:
            raise RuntimeError("集群没有选出 leader；查看 node*/stderr.log")
        log(f"leader 端口: {leader}")
        self.run(self.raftctl_cmd(["--status"]))
        self.tail_logs()

    def write_and_read(self) -> None:
        self.step("写一条数据并读回（Propose / Query）")
        self.show_debug("propose", "raftctl → TCP → ReplicaServer → WAL → 多数派 → apply")
        self.propose("k=v")
        self.tail_logs()
        self.show_debug("query", "raftctl → Query → ReadIndex/lease → 状态机")
        self.query("k")
        self.tail_logs()

    def metrics(self) -> None:
        self.step("抓取 leader 的 /metrics")
        self.show_debug("metrics", "HTTP /metrics → MetricsRegistry::Render")
        leader = self.leader_index()
        if leader is None:
            raise RuntimeError("找不到 leader")
        body = self.fetch_metrics(self.metrics_ports[leader])
        patterns = (
            "raft_role",
            "raft_term",
            "raft_commit_index",
            "raft_last_applied",
            "raft_apply_lag",
            "raft_rpc_requests_total",
            "raft_lease_valid",
            "wal_fsync_total",
        )
        log(f"GET http://127.0.0.1:{self.metrics_ports[leader]}/metrics")
        shown = 0
        for line in body.splitlines():
            if any(name in line for name in patterns) and not line.startswith("#"):
                log("  " + line)
                shown += 1
                if shown >= 12:
                    break

    def snapshot(self) -> None:
        self.step("触发快照 + 查看 WAL/快照目录")
        self.show_debug("snapshot", "管理 RPC → Serialize → SnapshotStore::Save → CompactWal")
        self.run(self.raftctl_cmd(["--snapshot"]))
        leader = self.leader_index()
        if leader is not None:
            base = self.work_dir / f"node{leader}"
            for path in sorted(base.rglob("*")):
                if path.is_file() and (path.name == "CURRENT" or path.suffix in (".log", ".bin") or path.name == "MANIFEST"):
                    log(f"  {path.relative_to(self.work_dir)}  ({path.stat().st_size} B)")

    def fault_demo(self) -> None:
        if self.args.nodes < 3 or self.args.no_fault:
            self.step("故障演示（跳过：N<3 或 --no-fault）")
            return
        self.step("kill 当前 leader，观察重选；再写一条")
        self.show_debug("fault", "kill → CheckQuorum/选举 → 新 leader")
        leader = self.leader_index()
        if leader is None:
            raise RuntimeError("找不到 leader")
        port = self.ports[leader]
        log(f"杀 node{leader}（port={port}）")
        proc = self.nodes.get(leader)
        if proc is not None:
            proc.kill()
            proc.wait(timeout=10)
        self.nodes.pop(leader, None)
        deadline = time.time() + 15
        new_leader = None
        while time.time() < deadline:
            new_leader = self.wait_leader(2)
            if new_leader is not None and new_leader != port:
                break
            time.sleep(0.2)
        if new_leader is None or new_leader == port:
            raise RuntimeError("leader 被杀后没有选出新 leader")
        log(f"新 leader 端口: {new_leader}")
        self.run(self.raftctl_cmd(["--status"]))

        self.step("在新 leader 上继续写，并读回")
        self.propose("k2=v2")
        self.query("k2")

        self.step("重启旧节点，等待追平")
        self.show_debug("restart", "RecoverFromWal → 快照/WAL → 重新加入")
        self.start_node(leader)
        time.sleep(1.0)
        self.run(self.raftctl_cmd(["--status"]))
        self.run(self.raftctl_cmd(["--wait-log", "3", "--timeout-ms", "10000"]))

    def stop_all(self) -> None:
        if self.stopped:
            return
        self.stopped = True
        log("")
        log("=" * 78)
        log("[Cleanup] 停止所有节点")
        log("=" * 78)
        for node, proc in list(self.nodes.items()):
            if proc.poll() is None:
                log(f"停止 node{node} (pid={proc.pid})")
                proc.terminate()
        for node, proc in list(self.nodes.items()):
            try:
                proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                log(f"node{node} 未在超时内退出，强制 kill")
                proc.kill()
                proc.wait(timeout=5)
            for handle in self.node_logs.get(node, ()):
                try:
                    handle.close()
                except OSError:
                    pass
        self.nodes.clear()
        self.node_logs.clear()
        log(f"数据与日志保留在: {self.work_dir}")

    def run_all(self) -> None:
        if self.debug:
            log("调试视图已开启：每一步会打印 [DEBUG] 代码跳转 + 节点最近日志。")
            log("提示：VS Code 里 Ctrl+P 输入 `文件:行号` 可直接跳到对应函数；--no-debug 可关闭。")
        self.build()
        self.plan()
        self.start_cluster()
        self.write_and_read()
        self.metrics()
        self.snapshot()
        self.fault_demo()
        self.step("最终状态")
        self.run(self.raftctl_cmd(["--status"]))
        self.stop_all()
        log("")
        log("ALL DONE：Windows/Linux 均可按上述步骤运行；报告目录见上方路径。")


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="BusTub replication step-by-step runner")
    parser.add_argument("--nodes", type=int, default=3, help="节点数（默认 3；建议 1/3/5）")
    parser.add_argument("--build-dir", default=DEFAULT_BUILD, help=f"构建目录（默认 {DEFAULT_BUILD}）")
    parser.add_argument("--work-dir", default="artifacts/step-run", help="演示数据/日志根目录")
    parser.add_argument("--cmake", default="", help="cmake 可执行文件路径（默认自动查找 PATH/VS）")
    parser.add_argument("--skip-build", action="store_true", help="跳过 cmake --build")
    parser.add_argument("--auto", action="store_true", help="不逐步暂停（CI/录屏）")
    parser.add_argument("--lease-read", action="store_true", help="启用 leader lease 快速读（默认关）")
    parser.add_argument("--no-fault", action="store_true", help="不做 kill leader/重启演示")
    parser.add_argument("--no-debug", dest="debug", action="store_false",
                        help="关闭代码跳转/日志 tail 视图（默认开启）")
    parser.add_argument("--trace-hops", action="store_true",
                        help="逐跳转点按 Enter 导览（轻量单步视图；不能和 --auto 同用）")
    parser.set_defaults(debug=True)
    args = parser.parse_args()
    if args.nodes < 1:
        parser.error("--nodes 必须 >= 1")
    if args.trace_hops and args.auto:
        parser.error("--trace-hops 是交互式导览，不能和 --auto 同用")
    if args.trace_hops and not args.debug:
        parser.error("--trace-hops 需要调试视图，不要同时加 --no-debug")
    return args


def main() -> int:
    args = parse_args()
    runner = StepRunner(args)
    try:
        runner.run_all()
    except KeyboardInterrupt:
        log("\\n收到中断，开始清理 ...")
        try:
            runner.stop_all()
        except Exception as exc:  # noqa: BLE001
            log(f"清理失败: {exc}")
        return 130
    except Exception as exc:  # noqa: BLE001
        log(f"\\n失败: {exc}")
        try:
            runner.stop_all()
        except Exception as cleanup_exc:  # noqa: BLE001
            log(f"清理失败: {cleanup_exc}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
