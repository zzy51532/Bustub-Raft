#!/usr/bin/env python3
"""Unit tests for scripts/chaos/netns_netem.sh (no root needed).

Run: python3 scripts/chaos/test_netns_netem.py
"""

from __future__ import annotations

import json
import os
import subprocess
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
SCRIPT = HERE / "netns_netem.sh"


def run_script(*args: str) -> subprocess.CompletedProcess:
    return subprocess.run(["bash", str(SCRIPT), *args], capture_output=True, text=True, timeout=60)


class NetnsNetemCliTest(unittest.TestCase):
    def test_describe_names_and_topology(self) -> None:
        proc = run_script("describe", "ab12")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        topo = json.loads(proc.stdout)
        self.assertEqual(topo["tag"], "ab12")
        self.assertEqual(topo["octet"], 10)
        self.assertEqual(topo["base"], "10.10")
        self.assertEqual(topo["cidr"], "10.10.0.0/24")
        self.assertEqual(topo["bridge"], "bab12")
        self.assertEqual(topo["host"], "10.10.0.254")
        self.assertEqual(len(topo["nodes"]), 3)
        for i, node in enumerate(topo["nodes"]):
            self.assertEqual(node["id"], i)
            self.assertEqual(node["ns"], f"cab12n{i}")
            self.assertEqual(node["ns_veth"], f"vab12n{i}")
            self.assertEqual(node["host_veth"], f"vab12h{i}")
            self.assertEqual(node["ip"], f"10.10.0.{i + 1}")
            # IFNAMSIZ is 15 chars: all generated interface names must fit.
            self.assertLessEqual(len(node["ns_veth"]), 15)
            self.assertLessEqual(len(node["host_veth"]), 15)
            self.assertLessEqual(len(node["ns"]), 15)

    def test_describe_custom_octet(self) -> None:
        proc = run_script("describe", "zz9", "42")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        topo = json.loads(proc.stdout)
        self.assertEqual(topo["base"], "10.42")
        self.assertEqual(topo["host"], "10.42.0.254")
        self.assertEqual([n["ip"] for n in topo["nodes"]], ["10.42.0.1", "10.42.0.2", "10.42.0.3"])

    def test_describe_rejects_bad_arguments(self) -> None:
        for args in (("describe",), ("describe", "BAD_TAG"), ("describe", "abcdefghi"),
                     ("describe", "ok", "0"), ("describe", "ok", "251"), ("describe", "ok", "x")):
            proc = run_script(*args)
            self.assertEqual(proc.returncode, 2, f"args={args} stdout={proc.stdout!r} stderr={proc.stderr!r}")

    def test_unknown_command_is_usage_error(self) -> None:
        proc = run_script("frobnicate")
        self.assertEqual(proc.returncode, 2)
        self.assertIn("unknown command", proc.stderr)

    def test_probe_reports_pass_or_skip_never_fake_pass(self) -> None:
        proc = run_script("probe")
        self.assertIn(proc.returncode, (0, 3), proc.stderr)
        if proc.returncode == 3:
            self.assertIn("SKIP:", proc.stdout)
            self.assertNotIn("PROBE: OK", proc.stdout)
        else:
            self.assertIn("PROBE: OK", proc.stdout)


if __name__ == "__main__":
    unittest.main()
