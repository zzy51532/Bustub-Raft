#!/usr/bin/env python3
"""Unit tests for scripts/chaos/net_proxy.py (stdlib unittest only).

Run from the repository root (WSL/Linux):
    python3 scripts/chaos/test_proxy.py
"""

from __future__ import annotations

import json
import os
import random
import select
import signal
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
PROXY_SCRIPT = HERE / "net_proxy.py"

# Never route localhost requests through an ambient HTTP proxy.
_OPENER = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def http_json(url: str, payload: dict | None = None, method: str | None = None, timeout: float = 3.0):
    data = None if payload is None else json.dumps(payload).encode("utf-8")
    request = urllib.request.Request(
        url, data=data, method=method or ("POST" if payload is not None else "GET"),
        headers={"Content-Type": "application/json"},
    )
    try:
        with _OPENER.open(request, timeout=timeout) as response:
            return response.status, json.loads(response.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        try:
            body = exc.read().decode("utf-8", errors="replace")
            try:
                return exc.code, json.loads(body)
            except json.JSONDecodeError:
                return exc.code, {"raw": body}
        finally:
            exc.close()


def wait_until(predicate, timeout: float = 3.0, interval: float = 0.02, description: str = "condition"):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        last = predicate()
        if last:
            return last
        time.sleep(interval)
    raise AssertionError(f"timed out waiting for {description} (last={last!r})")


def recv_exact(sock: socket.socket, count: int, timeout: float = 5.0) -> bytes:
    sock.settimeout(timeout)
    chunks = []
    remaining = count
    while remaining > 0:
        chunk = sock.recv(min(remaining, 65536))
        if not chunk:
            raise AssertionError(f"connection closed with {remaining} of {count} bytes outstanding")
        chunks.append(chunk)
        remaining -= len(chunk)
    return b"".join(chunks)


class EchoHandler(socketserver.BaseRequestHandler):
    def handle(self) -> None:
        self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        while True:
            try:
                data = self.request.recv(65536)
            except OSError:
                return
            if not data:
                return
            try:
                self.request.sendall(data)
            except OSError:
                return


class EchoServer(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True


class ProxyHarness:
    """Starts one echo server + one net_proxy subprocess on fresh ports."""

    def __init__(self, link: str = "0->1") -> None:
        self.tmpdir = tempfile.TemporaryDirectory(prefix="net-proxy-test-")
        self.echo = EchoServer(("127.0.0.1", 0), EchoHandler)
        self.echo_port = self.echo.server_address[1]
        self.echo_thread = threading.Thread(target=self.echo.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
        self.echo_thread.start()
        self.listen_port = free_port()
        self.control_port = free_port()
        self.link = link
        self.log_path = Path(self.tmpdir.name) / "proxy.log"
        self._log_file = open(self.log_path, "ab")
        self.proc = subprocess.Popen(
            [
                sys.executable, str(PROXY_SCRIPT),
                "--listen", f"127.0.0.1:{self.listen_port}",
                "--upstream", f"127.0.0.1:{self.echo_port}",
                "--control-port", str(self.control_port),
                "--link", link,
            ],
            stdout=self._log_file, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
        )
        self.base = f"http://127.0.0.1:{self.control_port}"
        wait_until(self._state_or_none, timeout=8.0, description="proxy /state")
        assert self.proc.poll() is None, f"proxy exited early, log:\n{self.log()}"

    def log(self) -> str:
        self._log_file.flush()
        return self.log_path.read_text(encoding="utf-8", errors="replace")

    def _state_or_none(self):
        try:
            status, body = http_json(f"{self.base}/state", timeout=1.0)
            return body if status == 200 else None
        except (OSError, urllib.error.URLError):
            return None

    def state(self) -> dict:
        status, body = http_json(f"{self.base}/state")
        assert status == 200, (status, body)
        return body

    def fault(self, mode: str) -> tuple[int, dict]:
        return http_json(f"{self.base}/fault", {"mode": mode})

    def fault_payload(self, payload: dict) -> tuple[int, dict]:
        return http_json(f"{self.base}/fault", payload)

    def connect(self, timeout: float = 3.0) -> socket.socket:
        sock = socket.create_connection(("127.0.0.1", self.listen_port), timeout=timeout)
        sock.settimeout(timeout)
        return sock

    def close(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5.0)
        self._log_file.close()
        self.echo.shutdown()
        self.echo.server_close()
        self.echo_thread.join(timeout=2.0)
        self.tmpdir.cleanup()


class ProxyTestBase(unittest.TestCase):
    def setUp(self) -> None:
        self.harness = ProxyHarness()
        self.addCleanup(self.harness.close)

    def assert_echo(self, sock: socket.socket, payload: bytes) -> None:
        sock.sendall(payload)
        self.assertEqual(recv_exact(sock, len(payload)), payload)


class NetProxyTest(ProxyTestBase):
    def test_state_http_and_error_handling(self) -> None:
        state = self.harness.state()
        self.assertEqual(state["mode"], "pass")
        self.assertEqual(state["link"], "0->1")
        self.assertEqual(state["bytes"], {"c2s": 0, "s2c": 0})
        self.assertEqual(state["dropped_bytes"], 0)
        self.assertEqual(state["connections"], 0)
        self.assertEqual(state["active_connections"], 0)

        status, body = http_json(f"{self.harness.base}/healthz")
        self.assertEqual(status, 200)
        self.assertTrue(body["ok"])

        status, body = http_json(f"{self.harness.base}/fault", {"mode": "bogus"})
        self.assertEqual(status, 400)
        self.assertIn("error", body)
        # invalid mode must not change the state
        self.assertEqual(self.harness.state()["mode"], "pass")

        status, _ = http_json(f"{self.harness.base}/fault", method="GET")
        self.assertEqual(status, 405)
        status, _ = http_json(f"{self.harness.base}/nope")
        self.assertEqual(status, 404)
        status, _ = http_json(f"{self.harness.base}/state", {"mode": "pass"})
        self.assertEqual(status, 405)

    def test_pass_forwards_full_byte_stream(self) -> None:
        first = self.harness.connect()
        second = self.harness.connect()
        self.addCleanup(first.close)
        self.addCleanup(second.close)

        self.assert_echo(first, b"hello-echo")
        self.assert_echo(second, b"second-connection")

        # 256 KiB of binary data across many chunks must arrive byte-for-byte.
        payload = random.Random(7).randbytes(256 * 1024)
        sender = threading.Thread(target=self._send_all_in_chunks, args=(first, payload), daemon=True)
        sender.start()
        received = recv_exact(first, len(payload), timeout=10.0)
        sender.join(timeout=10.0)
        self.assertEqual(received, payload)

        total = len(b"hello-echo") + len(b"second-connection") + len(payload)
        state = wait_until(
            lambda: (lambda s: s if s["bytes"]["c2s"] == total and s["bytes"]["s2c"] == total else None)(self.harness.state()),
            description="all bytes accounted for in /state",
        )
        self.assertEqual(state["dropped_bytes"], 0)
        self.assertEqual(state["connections"], 2)
        self.assertEqual(state["active_connections"], 2)

        first.close()
        second.close()
        wait_until(lambda: self.harness.state()["active_connections"] == 0, description="both connections closed")
        self.assertEqual(self.harness.state()["connections"], 2)

    @staticmethod
    def _send_all_in_chunks(sock: socket.socket, payload: bytes) -> None:
        for offset in range(0, len(payload), 7919):
            sock.sendall(payload[offset:offset + 7919])

    def test_blackhole_drops_bytes_counts_them_and_keeps_socket_open(self) -> None:
        sock = self.harness.connect()
        self.addCleanup(sock.close)
        self.assert_echo(sock, b"warmup")

        status, body = self.harness.fault("blackhole")
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "blackhole")
        before = self.harness.state()
        self.assertEqual(before["bytes"]["c2s"], len(b"warmup"))
        self.assertEqual(before["active_connections"], 1)

        sock.sendall(b"dropped-one")
        after_one = wait_until(
            lambda: (lambda s: s if s["dropped_bytes"] >= len(b"dropped-one") else None)(self.harness.state()),
            description="dropped_bytes grows after first blackholed write",
        )
        self.assertEqual(after_one["mode"], "blackhole")
        self.assertEqual(after_one["active_connections"], 1, "blackhole must not close the socket")
        self.assertEqual(after_one["bytes"]["c2s"], len(b"warmup"), "dropped bytes must not be forwarded/counted as forwarded")
        # The echo server must not have seen anything: the client socket stays quiet.
        readable, _, _ = select.select([sock], [], [], 0.25)
        self.assertEqual(readable, [], "blackholed bytes must not be echoed back")

        sock.sendall(b"dropped-two")
        after_two = wait_until(
            lambda: (lambda s: s if s["dropped_bytes"] >= len(b"dropped-one") + len(b"dropped-two") else None)(self.harness.state()),
            description="dropped_bytes grows after second blackholed write",
        )
        self.assertEqual(after_two["active_connections"], 1)
        self.assertEqual(after_two["connections"], 1)
        self.assertEqual(after_two["bytes"]["c2s"], len(b"warmup"))

        # Switching back to pass keeps the same (never-closed) connection usable
        # and only the bytes sent from now on are forwarded.
        status, body = self.harness.fault("pass")
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "pass")
        sock.sendall(b"after-pass")
        self.assertEqual(recv_exact(sock, len(b"after-pass")), b"after-pass")
        final = self.harness.state()
        self.assertEqual(final["bytes"]["c2s"], len(b"warmup") + len(b"after-pass"))
        self.assertEqual(final["bytes"]["s2c"], len(b"warmup") + len(b"after-pass"))
        self.assertEqual(final["dropped_bytes"], len(b"dropped-one") + len(b"dropped-two"))
        self.assertEqual(final["connections"], 1)
        self.assertEqual(final["active_connections"], 1)

    def test_reset_closes_existing_refuses_new_and_pass_reconnects(self) -> None:
        old = self.harness.connect()
        self.addCleanup(old.close)
        self.assert_echo(old, b"before-reset")

        status, body = self.harness.fault("reset")
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "reset")

        # Existing connection is torn down (EOF or RST).
        old.settimeout(3.0)
        try:
            self.assertEqual(old.recv(1024), b"")
        except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError, OSError):
            pass

        # New connections during reset are reset/refused immediately.
        try:
            new = socket.create_connection(("127.0.0.1", self.harness.listen_port), timeout=2.0)
        except (ConnectionRefusedError, ConnectionResetError, OSError):
            new = None
        if new is not None:
            try:
                new.settimeout(1.0)
                new.sendall(b"should-not-pass")
                try:
                    data = new.recv(1024)
                except (ConnectionResetError, ConnectionAbortedError, BrokenPipeError, OSError):
                    data = None
                self.assertIn(data, (None, b""), "reset mode must not forward bytes")
            finally:
                new.close()

        state = wait_until(lambda: (lambda s: s if s["active_connections"] == 0 else None)(self.harness.state()),
                           description="no active connections in reset mode")
        self.assertEqual(state["mode"], "reset")
        self.assertGreaterEqual(state["rejected_connections"], 1)
        self.assertEqual(state["connections"], 2)

        # Back to pass: new connections work again.
        status, body = self.harness.fault("pass")
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "pass")
        recovered = self.harness.connect()
        self.addCleanup(recovered.close)
        self.assert_echo(recovered, b"recovered-after-reset")
        state = wait_until(lambda: (lambda s: s if s["active_connections"] == 1 else None)(self.harness.state()),
                           description="recovered connection is active")
        self.assertEqual(state["connections"], 3)

    def test_sigterm_exits_cleanly_and_releases_ports(self) -> None:
        harness = ProxyHarness("2->0")
        try:
            self.assertEqual(harness.state()["link"], "2->0")
            harness.proc.send_signal(signal.SIGTERM)
            code = harness.proc.wait(timeout=5.0)
            self.assertEqual(code, 0, f"proxy should exit 0 on SIGTERM, log:\n{harness.log()}")
            self.assertIn("stopped", harness.log())
            # Both listen ports must be free again for a new bind.
            for port, description in ((harness.listen_port, "data listen port"), (harness.control_port, "control port")):
                probe = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                try:
                    probe.bind(("127.0.0.1", port))
                finally:
                    probe.close()
                self.assertTrue(True, description)
        finally:
            harness.close()

    def test_delay_ms_delays_both_directions_and_can_be_cleared(self) -> None:
        status, body = self.harness.fault_payload({"mode": "pass", "delay_ms": 80, "jitter_ms": 0})
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "pass")
        self.assertEqual(body["delay_ms"], 80)
        self.assertEqual(body["jitter_ms"], 0)
        self.assertEqual(body["delayed_chunks"], 0)

        sock = self.harness.connect()
        self.addCleanup(sock.close)
        payload = b"delayed-echo"
        started = time.monotonic()
        sock.sendall(payload)
        self.assertEqual(recv_exact(sock, len(payload), timeout=5.0), payload)
        elapsed = time.monotonic() - started
        self.assertGreaterEqual(elapsed, 0.15, "each direction sleeps delay_ms, so RTT >= 2 * 80 ms")
        self.assertLess(elapsed, 2.0)

        state = wait_until(
            lambda: (lambda s: s if s["delayed_chunks"] >= 2 and s["bytes"]["s2c"] >= len(payload) else None)(
                self.harness.state()
            ),
            description="delayed counters updated",
        )
        self.assertEqual(state["delay_ms"], 80)
        self.assertEqual(state["jitter_ms"], 0)
        self.assertGreaterEqual(state["delayed_chunks"], 2)
        self.assertGreaterEqual(state["delay_total_ms"], 160)
        self.assertEqual(state["delay_max_ms"], 80)
        self.assertEqual(state["delay_min_ms"], 80)
        self.assertEqual(state["bytes"], {"c2s": len(payload), "s2c": len(payload)})
        self.assertEqual(state["dropped_bytes"], 0)

        # Clear the delay; the same connection keeps forwarding and no new sleeps are counted.
        status, body = self.harness.fault_payload({"delay_ms": 0})
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "pass")
        before = self.harness.state()
        started = time.monotonic()
        sock.sendall(b"fast-again")
        self.assertEqual(recv_exact(sock, len(b"fast-again"), timeout=5.0), b"fast-again")
        self.assertLess(time.monotonic() - started, 0.2)
        after = self.harness.state()
        self.assertEqual(after["delayed_chunks"], before["delayed_chunks"])
        self.assertEqual(after["delay_total_ms"], before["delay_total_ms"])
        self.assertEqual(after["bytes"]["c2s"], len(payload) + len(b"fast-again"))

    def test_jitter_varies_delay_and_preserves_byte_stream(self) -> None:
        status, body = self.harness.fault_payload({"mode": "pass", "delay_ms": 15, "jitter_ms": 25})
        self.assertEqual(status, 200)
        self.assertEqual(body["delay_ms"], 15)
        self.assertEqual(body["jitter_ms"], 25)

        sock = self.harness.connect()
        self.addCleanup(sock.close)
        payload = random.Random(11).randbytes(200 * 1024)

        def send_all() -> None:
            for offset in range(0, len(payload), 4096):
                sock.sendall(payload[offset:offset + 4096])

        sender = threading.Thread(target=send_all, daemon=True)
        sender.start()
        received = recv_exact(sock, len(payload), timeout=15.0)
        sender.join(timeout=5.0)
        self.assertEqual(received, payload, "jitter must never reorder or corrupt bytes")

        state = wait_until(
            lambda: (lambda s: s if s["bytes"]["s2c"] >= len(payload) else None)(self.harness.state()),
            description="jittered payload fully forwarded",
        )
        self.assertGreaterEqual(state["delayed_chunks"], 2)
        self.assertGreaterEqual(state["delay_min_ms"], 15)
        self.assertLessEqual(state["delay_max_ms"], 40.001)
        self.assertGreater(state["delay_max_ms"], 15)
        self.assertGreaterEqual(state["delay_total_ms"], state["delayed_chunks"] * 15)
        self.assertLessEqual(state["delay_total_ms"], state["delayed_chunks"] * 40.001)

        # More chunks make the random spread observable as evidence of jitter.
        for idx in range(12):
            data = f"jitter-probe-{idx}".encode()
            sock.sendall(data)
            self.assertEqual(recv_exact(sock, len(data), timeout=5.0), data)
        final = self.harness.state()
        self.assertGreater(final["delayed_chunks"], state["delayed_chunks"])
        self.assertGreater(final["delay_max_ms"] - final["delay_min_ms"], 0.1,
                           "uniform jitter should produce a visible spread")
        self.assertLessEqual(final["delay_max_ms"], 40.001)

    def test_delay_is_per_connection_and_does_not_block_control_http(self) -> None:
        status, _ = self.harness.fault_payload({"mode": "pass", "delay_ms": 150, "jitter_ms": 0})
        self.assertEqual(status, 200)
        first = self.harness.connect()
        second = self.harness.connect()
        self.addCleanup(first.close)
        self.addCleanup(second.close)
        results: dict[str, tuple[float, bytes]] = {}
        errors: list[BaseException] = []

        def echo(name: str, sock: socket.socket, payload: bytes) -> None:
            try:
                started = time.monotonic()
                sock.sendall(payload)
                data = recv_exact(sock, len(payload), timeout=5.0)
                results[name] = (time.monotonic() - started, data)
            except BaseException as exc:  # noqa: BLE001 - surfaced in the main thread below
                errors.append(exc)

        thread_a = threading.Thread(target=echo, args=("a", first, b"aaaaaaaa"), daemon=True)
        thread_a.start()
        time.sleep(0.02)
        thread_b = threading.Thread(target=echo, args=("b", second, b"bbbbbbbb"), daemon=True)
        thread_b.start()
        # Both echo requests are sleeping inside their own pump threads right now;
        # the control HTTP server must still answer promptly.
        control_started = time.monotonic()
        state = self.harness.state()
        control_elapsed = time.monotonic() - control_started
        self.assertLess(control_elapsed, 0.2, "a delayed connection must not block /state")
        thread_a.join(timeout=5.0)
        thread_b.join(timeout=5.0)
        self.assertEqual(errors, [])
        self.assertEqual(results["a"][1], b"aaaaaaaa")
        self.assertEqual(results["b"][1], b"bbbbbbbb")
        self.assertGreaterEqual(results["a"][0], 0.25, "RTT ~= 2 * 150 ms")
        self.assertGreaterEqual(results["b"][0], 0.25)
        # Serialized handling would make the second connection wait for the first
        # one's two sleeps and take >= 600 ms; parallel pump threads keep it ~300 ms.
        self.assertLess(results["b"][0], 0.5, "connections must be delayed independently")
        final = self.harness.state()
        self.assertGreaterEqual(final["active_connections"], 2)
        self.assertGreaterEqual(final["delayed_chunks"], state["delayed_chunks"])
        self.assertGreaterEqual(final["delayed_chunks"], 4)

    def test_delay_jitter_validation_and_partial_updates(self) -> None:
        invalid_payloads = [
            {"delay_ms": -1},
            {"delay_ms": 60001},
            {"jitter_ms": -0.5},
            {"jitter_ms": 70000},
            {"delay_ms": "50"},
            {"jitter_ms": True},
            {"mode": "bogus", "delay_ms": 25},
            {"delay_ms": 25, "unknown_field": 1},
            {},
        ]
        for payload in invalid_payloads:
            with self.subTest(payload=payload):
                status, body = self.harness.fault_payload(payload)
                self.assertEqual(status, 400, body)
                self.assertIn("error", body)
                state = self.harness.state()
                self.assertEqual(state["mode"], "pass")
                self.assertEqual(state["delay_ms"], 0)
                self.assertEqual(state["jitter_ms"], 0)
                self.assertEqual(state["fault_changes"], 0)

        # Partial update: delay/jitter without mode keeps the current mode.
        status, body = self.harness.fault_payload({"mode": "blackhole"})
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "blackhole")
        self.assertEqual(body["delay_ms"], 0)
        status, body = self.harness.fault_payload({"delay_ms": 30, "jitter_ms": 10})
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "blackhole")
        self.assertEqual(body["delay_ms"], 30)
        self.assertEqual(body["jitter_ms"], 10)
        self.assertEqual(body["fault_changes"], 2)
        status, body = self.harness.fault_payload({"mode": "pass"})
        self.assertEqual(status, 200)
        self.assertEqual(body["mode"], "pass")
        self.assertEqual(body["delay_ms"], 30)
        self.assertEqual(body["jitter_ms"], 10)


if __name__ == "__main__":
    unittest.main(verbosity=2)
