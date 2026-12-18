#!/usr/bin/env python3
"""One TCP fault proxy process per directed Raft link (week-1 chaos tooling).

Topology: every message a node processes travels over its real socket.  For a
3-node cluster the orchestrator starts 6 of these processes, one for every
ordered pair ``src->dst``.  A proxy accepts connections on ``--listen``,
connects to ``--upstream`` (the destination node's real port) and forwards the
byte stream unchanged in both directions.

Fault modes (set through the control HTTP API, one mode per proxy/link):

* ``pass``      forward every byte in both directions (default at start).
* ``blackhole`` bytes received from the source node (client -> upstream) are
                discarded and counted in ``dropped_bytes``; sockets are kept
                open (nothing is forwarded, nothing is closed).  Bytes already
                in flight in the reverse direction are still forwarded.
* ``reset``     all existing connections are closed with RST (SO_LINGER 0)
                and newly accepted connections are reset immediately.  The
                listener stays up so that switching back to ``pass`` lets
                clients reconnect.

In addition to the mode, every proxy has per-link ``delay_ms`` and ``jitter_ms``
(both default 0, set through the same ``POST /fault`` body, with or without
``mode``).  Every forwarded chunk in either direction is delayed by
``delay_ms + uniform(0, jitter_ms)`` milliseconds.  The sleep happens in that
connection/direction's own pump thread, so it never blocks the process,
other connections, the opposite direction, or the control HTTP server.
Ordering within one direction is preserved (the pump forwards one chunk at a
time), so the byte stream is never reordered or corrupted; jitter only varies
timing between directions/links, which can reorder RPCs relative to each other.
No random byte loss/corruption is implemented: a real partition is expressed
with ``reset``/``blackhole``, and random drops inside a TCP stream would make
byte-level failures nondeterministic to attribute rather than exercise Raft.

Control HTTP (stdlib ``http.server``, bound to 127.0.0.1):
    GET  /state  -> JSON state (mode, delay/jitter, bytes, dropped_bytes, ...)
    POST /fault  -> body {"mode": "pass"|"blackhole"|"reset",
                          "delay_ms": number >= 0, "jitter_ms": number >= 0}
                    (all fields optional, at least one required; bounds 0..60000)
    GET  /healthz

CLI:
    python3 net_proxy.py --listen 127.0.0.1:Q --upstream 127.0.0.1:P \
        --control-port C [--link 0->1]

Only the Python 3 standard library is used.  Designed for Linux/WSL.
"""

from __future__ import annotations

import argparse
import itertools
import json
import math
import os
import random
import signal
import socket
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit

VALID_MODES = ("pass", "blackhole", "reset")
MAX_DELAY_MS = 60000.0
RECV_CHUNK = 65536
MAX_CONTROL_BODY = 64 * 1024


def log(message: str) -> None:
    """One line per event on stdout (flushed so log files show it promptly)."""
    stamp = time.strftime("%H:%M:%S")
    sys.stdout.write(f"net_proxy[{stamp}] {message}\n")
    sys.stdout.flush()


def parse_host_port(text: str) -> tuple[str, int]:
    host, sep, port_text = text.rpartition(":")
    if not sep or not host or not port_text.isdigit():
        raise argparse.ArgumentTypeError(f"expected HOST:PORT, got {text!r}")
    port = int(port_text)
    if port <= 0 or port > 65535:
        raise argparse.ArgumentTypeError(f"port out of range in {text!r}")
    return host.strip("[]"), port


class ProxyState:
    """Shared mutable state guarded by a single lock."""

    def __init__(self, link: str) -> None:
        self.link = link
        self.lock = threading.Lock()
        self.mode = "pass"
        self.delay_ms = 0.0
        self.jitter_ms = 0.0
        self.delayed_chunks = 0
        self.delay_total_ms = 0.0
        self.delay_min_ms: float | None = None
        self.delay_max_ms = 0.0
        self.rng = random.Random()
        self.bytes_c2s = 0
        self.bytes_s2c = 0
        self.dropped_bytes = 0
        self.connections_total = 0
        self.connections_rejected = 0
        self.connections_closed = 0
        self.fault_changes = 0
        self.active: dict[int, "Connection"] = {}

    def snapshot(self) -> dict:
        with self.lock:
            return {
                "link": self.link,
                "mode": self.mode,
                "delay_ms": round(self.delay_ms, 3),
                "jitter_ms": round(self.jitter_ms, 3),
                "delayed_chunks": self.delayed_chunks,
                "delay_total_ms": round(self.delay_total_ms, 3),
                "delay_min_ms": None if self.delay_min_ms is None else round(self.delay_min_ms, 3),
                "delay_max_ms": round(self.delay_max_ms, 3),
                "bytes": {"c2s": self.bytes_c2s, "s2c": self.bytes_s2c},
                "dropped_bytes": self.dropped_bytes,
                "connections": self.connections_total,
                "active_connections": len(self.active),
                "rejected_connections": self.connections_rejected,
                "fault_changes": self.fault_changes,
            }


class Connection:
    """One accepted client socket paired with its upstream socket."""

    _ids = itertools.count(1)

    def __init__(self, state: ProxyState, client: socket.socket, upstream: socket.socket, peer: str) -> None:
        self.state = state
        self.client = client
        self.upstream = upstream
        self.peer = peer
        self.id = next(Connection._ids)
        self.lock = threading.Lock()
        self.closed_event = threading.Event()
        self.closed = False
        self.threads: list[threading.Thread] = []

    def start(self) -> None:
        for direction in ("c2s", "s2c"):
            thread = threading.Thread(
                target=self._pump, args=(direction,), name=f"conn{self.id}-{direction}", daemon=True
            )
            self.threads.append(thread)
            thread.start()

    def _pump(self, direction: str) -> None:
        src = self.client if direction == "c2s" else self.upstream
        dst = self.upstream if direction == "c2s" else self.client
        state = self.state
        try:
            while True:
                try:
                    data = src.recv(RECV_CHUNK)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not data:
                    break
                with state.lock:
                    mode = state.mode
                if mode == "reset":
                    break
                if direction == "c2s" and mode == "blackhole":
                    # Drop the bytes, keep the socket open, never forward them.
                    with state.lock:
                        state.dropped_bytes += len(data)
                    continue
                delay_ms = self._sample_delay()
                if delay_ms > 0 and self.closed_event.wait(delay_ms / 1000.0):
                    break  # reset/closed while sleeping
                if self.closed:
                    break
                with state.lock:
                    if direction == "c2s":
                        state.bytes_c2s += len(data)
                    else:
                        state.bytes_s2c += len(data)
                try:
                    dst.sendall(data)
                except OSError:
                    break
        finally:
            self.close()

    def _sample_delay(self) -> float:
        """Draw this chunk's delay under the state lock and account for it."""
        state = self.state
        with state.lock:
            base = state.delay_ms
            jitter = state.jitter_ms
            if base <= 0 and jitter <= 0:
                return 0.0
            extra = state.rng.uniform(0.0, jitter) if jitter > 0 else 0.0
            delay = max(0.0, base + extra)
            state.delayed_chunks += 1
            state.delay_total_ms += delay
            if state.delay_min_ms is None or delay < state.delay_min_ms:
                state.delay_min_ms = delay
            if delay > state.delay_max_ms:
                state.delay_max_ms = delay
            return delay

    def close(self, reset: bool = False) -> None:
        with self.lock:
            if self.closed:
                return
            self.closed = True
            self.closed_event.set()
            sockets = (self.client, self.upstream)
        state = self.state
        with state.lock:
            if state.active.pop(self.id, None) is not None:
                state.connections_closed += 1
        for sock in sockets:
            if reset:
                try:
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                except OSError:
                    pass
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass


class ProxyServer:
    def __init__(self, listen: tuple[str, int], upstream: tuple[str, int], control_port: int, link: str) -> None:
        self.listen_addr = listen
        self.upstream_addr = upstream
        self.link = link
        self.state = ProxyState(link)
        self.stop_event = threading.Event()

        self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.listener.bind(listen)
        self.listener.listen(128)
        self.listener.settimeout(0.2)

        handler = type(
            "ControlHandler",
            (ControlHandler,),
            {"proxy": self},
        )
        try:
            self.httpd = _ControlHTTPServer(("127.0.0.1", control_port), handler)
        except OSError:
            self.listener.close()
            raise

    def set_fault(self, mode=None, delay_ms=None, jitter_ms=None) -> dict:
        """Update any of mode/delay_ms/jitter_ms atomically and log the result."""
        with self.state.lock:
            old = self.state.mode
            if mode is not None:
                self.state.mode = mode
            if delay_ms is not None:
                self.state.delay_ms = float(delay_ms)
            if jitter_ms is not None:
                self.state.jitter_ms = float(jitter_ms)
            self.state.fault_changes += 1
            new_mode = self.state.mode
            new_delay = self.state.delay_ms
            new_jitter = self.state.jitter_ms
            conns = list(self.state.active.values()) if self.state.mode == "reset" else []
        if new_mode == "reset":
            for conn in conns:
                conn.close(reset=True)
        log(
            f"link={self.link} fault mode {old} -> {new_mode} "
            f"delay_ms={new_delay:g} jitter_ms={new_jitter:g} (closed={len(conns)})"
        )
        return self.state.snapshot()

    def set_mode(self, mode: str) -> None:
        if mode not in VALID_MODES:
            raise ValueError(f"invalid mode {mode!r}")
        self.set_fault(mode=mode)

    def _accept_once(self) -> None:
        try:
            client, addr = self.listener.accept()
        except socket.timeout:
            return
        except OSError:
            return
        state = self.state
        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

        with state.lock:
            state.connections_total += 1
            mode = state.mode
            if mode == "reset":
                state.connections_rejected += 1
        if mode == "reset":
            # Accept-then-reset: refuses to carry traffic while keeping the
            # listener alive for the recovery to pass mode.
            try:
                client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
            except OSError:
                pass
            try:
                client.close()
            except OSError:
                pass
            return

        try:
            upstream = socket.create_connection(self.upstream_addr, timeout=2.0)
        except OSError as exc:
            log(f"link={self.link} upstream {self.upstream_addr[0]}:{self.upstream_addr[1]} connect failed: {exc}")
            try:
                client.close()
            except OSError:
                pass
            return
        try:
            upstream.settimeout(None)
            upstream.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            upstream.close()
            client.close()
            return

        conn = Connection(state, client, upstream, f"{addr[0]}:{addr[1]}")
        with state.lock:
            if state.mode == "reset":
                # A reset raced with the upstream connect.
                state.connections_rejected += 1
                rejected = True
            else:
                rejected = False
                state.active[conn.id] = conn
        if rejected:
            with conn.lock:
                conn.closed = True
            for sock in (client, upstream):
                try:
                    sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                except OSError:
                    pass
                try:
                    sock.close()
                except OSError:
                    pass
            return
        conn.start()

    def serve(self) -> None:
        log(
            f"link={self.link} listening on {self.listen_addr[0]}:{self.listen_addr[1]} "
            f"upstream={self.upstream_addr[0]}:{self.upstream_addr[1]} "
            f"control=127.0.0.1:{self.httpd.server_address[1]}"
        )
        while not self.stop_event.is_set():
            self._accept_once()

    def shutdown(self) -> None:
        self.stop_event.set()
        try:
            self.listener.close()
        except OSError:
            pass
        with self.state.lock:
            conns = list(self.state.active.values())
        for conn in conns:
            conn.close()
        try:
            self.httpd.shutdown()
        except Exception:  # noqa: BLE001 - best effort on shutdown
            pass
        try:
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class _ControlHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class ControlHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "net-proxy/1"
    proxy: ProxyServer  # set per-instance via the dynamic subclass

    def log_message(self, fmt: str, *args) -> None:  # silence default stderr access log
        return

    def _send_json(self, status: int, payload: dict) -> None:
        body = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
            self.wfile.flush()
        except OSError:
            pass

    def do_GET(self) -> None:  # noqa: N802 - stdlib naming
        path = urlsplit(self.path).path
        if path == "/state":
            self._send_json(200, self.proxy.state.snapshot())
        elif path == "/healthz":
            self._send_json(200, {"ok": True, "link": self.proxy.link})
        elif path == "/fault":
            self._send_json(405, {"error": "use POST /fault with {\"mode\": ...}"})
        else:
            self._send_json(404, {"error": "not found"})

    def do_POST(self) -> None:  # noqa: N802 - stdlib naming
        path = urlsplit(self.path).path
        if path != "/fault":
            if path == "/state":
                self._send_json(405, {"error": "use GET /state"})
            else:
                self._send_json(404, {"error": "not found"})
            return
        length_text = self.headers.get("Content-Length", "0")
        try:
            length = int(length_text)
        except ValueError:
            length = -1
        if length < 0 or length > MAX_CONTROL_BODY:
            self._send_json(400, {"error": "invalid Content-Length"})
            return
        raw = self.rfile.read(length) if length else b""
        try:
            body = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            self._send_json(400, {"error": "body must be JSON"})
            return
        if not isinstance(body, dict):
            self._send_json(400, {"error": "body must be a JSON object"})
            return
        unknown_fields = sorted(set(body) - {"mode", "delay_ms", "jitter_ms"})
        if unknown_fields:
            self._send_json(400, {"error": f"unknown field(s): {unknown_fields}"})
            return
        if not body:
            self._send_json(400, {"error": "body needs at least one of mode, delay_ms, jitter_ms"})
            return
        updates: dict = {}
        if "mode" in body:
            mode = body["mode"]
            if mode not in VALID_MODES:
                self._send_json(400, {"error": f"mode must be one of {list(VALID_MODES)}", "got": mode})
                return
            updates["mode"] = mode
        for field in ("delay_ms", "jitter_ms"):
            if field not in body:
                continue
            value = body[field]
            if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
                self._send_json(400, {"error": f"{field} must be a finite number", "got": value})
                return
            if value < 0 or value > MAX_DELAY_MS:
                self._send_json(400, {"error": f"{field} must be in [0, {MAX_DELAY_MS:g}]", "got": value})
                return
            updates[field] = value
        if not updates:
            self._send_json(400, {"error": "no fault field supplied"})
            return
        self.proxy.set_fault(**updates)
        snapshot = self.proxy.state.snapshot()
        snapshot["ok"] = True
        self._send_json(200, snapshot)


def build_arg_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Per-directed-link userspace TCP fault proxy for week-1 chaos runs.")
    parser.add_argument("--listen", required=True, type=parse_host_port, metavar="HOST:PORT",
                        help="address where the source node's Raft traffic arrives")
    parser.add_argument("--upstream", required=True, type=parse_host_port, metavar="HOST:PORT",
                        help="destination node's real Raft listen address")
    parser.add_argument("--control-port", required=True, type=int, metavar="C",
                        help="control HTTP port (bound on 127.0.0.1)")
    parser.add_argument("--link", default="?", metavar="SRC->DST", help="label for logs and /state, e.g. 0->1")
    return parser


def main(argv: list[str] | None = None) -> int:
    args = build_arg_parser().parse_args(argv)
    if args.control_port <= 0 or args.control_port > 65535:
        print("net_proxy: --control-port must be in 1..65535", file=sys.stderr)
        return 2
    try:
        server = ProxyServer(args.listen, args.upstream, args.control_port, args.link)
    except OSError as exc:
        print(f"net_proxy: cannot bind: {exc}", file=sys.stderr)
        return 1

    http_thread = threading.Thread(target=server.httpd.serve_forever, kwargs={"poll_interval": 0.1},
                                   name="control-http", daemon=True)
    http_thread.start()

    def _handle_signal(signum, _frame):
        log(f"signal {signum} received, shutting down")
        server.stop_event.set()

    signal.signal(signal.SIGTERM, _handle_signal)
    signal.signal(signal.SIGINT, _handle_signal)

    try:
        server.serve()
    finally:
        server.shutdown()
        log(f"link={server.link} stopped")
    return 0


if __name__ == "__main__":
    sys.exit(main())
