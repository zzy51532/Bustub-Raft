#!/usr/bin/env python3
"""CLI-level tests for tools/lincheck (stdlib unittest only).

Covers the legacy 4-column history format, the extended optional status column
(ok/failed/unknown), output fields, exit codes 0/1/2 and the 256-op capacity.

Run from the repository root (WSL/Linux):
    python3 scripts/chaos/test_lincheck_cli.py
    LINCHECK_BIN=build-linux/bin/lincheck python3 scripts/chaos/test_lincheck_cli.py
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO_ROOT = HERE.parents[1]
DEFAULT_BIN = REPO_ROOT / "build-linux" / "bin" / "lincheck"


def lincheck_bin() -> Path:
    raw = os.environ.get("LINCHECK_BIN")
    return Path(raw) if raw else DEFAULT_BIN


def parse_fields(stdout: str) -> dict[str, str]:
    fields: dict[str, str] = {}
    for token in stdout.strip().split():
        if "=" in token:
            key, value = token.split("=", 1)
            fields[key] = value
    return fields


class LincheckCliTest(unittest.TestCase):
    def setUp(self) -> None:
        self.binary = lincheck_bin()
        if not self.binary.is_file():
            self.skipTest(f"lincheck binary not built: {self.binary}")
        self.tmp = tempfile.TemporaryDirectory(prefix="lincheck-cli-test-")
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name)

    def write_history(self, text: str, name: str = "history.txt") -> Path:
        path = self.dir / name
        path.write_text(text, encoding="utf-8")
        return path

    def run_lincheck(self, path: Path, *extra: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [str(self.binary), "--file", str(path), *extra],
            capture_output=True, text=True, timeout=30,
        )

    def test_legacy_four_column_format_passes(self) -> None:
        path = self.write_history("# comment\n\nW a 0 10\nR a 11 20\nW b 21 30\nR b 31 40\n")
        proc = self.run_lincheck(path, "--key", "k0")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        fields = parse_fields(proc.stdout)
        self.assertEqual(fields["linearizable"], "1")
        self.assertEqual(fields["key"], "k0")
        self.assertEqual(fields["ops"], "4")
        self.assertEqual(fields["unknown"], "0")
        self.assertEqual(fields["failed"], "0")
        self.assertEqual(fields["reason"], "ok")

    def test_legacy_stale_read_fails_with_exit_1(self) -> None:
        path = self.write_history("W a 0 10\nW b 11 20\nR a 21 30\n")
        proc = self.run_lincheck(path)
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        fields = parse_fields(proc.stdout)
        self.assertEqual(fields["linearizable"], "0")
        self.assertEqual(fields["ops"], "3")
        self.assertTrue(fields["reason"])
        self.assertNotEqual(fields["reason"], "ok")

    def test_empty_value_and_initial_value(self) -> None:
        path = self.write_history("R ~ 0 5\nW a 6 10\nR a 11 15\n")
        proc = self.run_lincheck(path, "--initial", "")
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        self.assertEqual(parse_fields(proc.stdout)["linearizable"], "1")

        path = self.write_history("R ~ 0 5\nW a 6 10\nR a 11 15\n", "initial.txt")
        self.assertEqual(self.run_lincheck(path, "--initial", "").returncode, 0)
        bad = self.write_history("R ~ 0 5\n", "initial_bad.txt")
        self.assertEqual(self.run_lincheck(bad, "--initial", "").returncode, 0)
        self.assertEqual(self.run_lincheck(bad, "--initial", "b").returncode, 1)

    def test_unknown_write_may_be_skipped(self) -> None:
        path = self.write_history("R ~ 0 5\nW a 6 10 unknown\nR ~ 11 15\n")
        proc = self.run_lincheck(path)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        fields = parse_fields(proc.stdout)
        self.assertEqual(fields["linearizable"], "1")
        self.assertEqual(fields["ops"], "3")
        self.assertEqual(fields["unknown"], "1")
        self.assertEqual(fields["failed"], "0")

    def test_unknown_write_may_take_effect(self) -> None:
        path = self.write_history("W a 0 10 unknown\nR a 11 20\n")
        proc = self.run_lincheck(path)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        fields = parse_fields(proc.stdout)
        self.assertEqual(fields["linearizable"], "1")
        self.assertEqual(fields["unknown"], "1")

    def test_failed_write_is_skipped_and_failed_read_ignored(self) -> None:
        path = self.write_history(
            "W a 0 10 failed\nR ~ 11 20\nR never 21 30 unknown\nR also-never 31 40 failed\nR ~ 41 50\n"
        )
        proc = self.run_lincheck(path)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        fields = parse_fields(proc.stdout)
        self.assertEqual(fields["linearizable"], "1")
        self.assertEqual(fields["ops"], "5")
        self.assertEqual(fields["unknown"], "1")
        self.assertEqual(fields["failed"], "2")

        # A failed write must not be visible to a read.
        path = self.write_history("W a 0 10 failed\nR a 11 20\n", "failed_read.txt")
        self.assertEqual(self.run_lincheck(path).returncode, 1)

    def test_status_codes_mixed_capacity_256(self) -> None:
        lines = []
        for i in range(128):
            # Every fourth write is unknown; marking it "may apply" lets the next read see it.
            status = " unknown" if i % 4 == 0 else ""
            lines.append(f"W v{i} {i * 10} {i * 10 + 4}{status}")
            lines.append(f"R v{i} {i * 10 + 5} {i * 10 + 8}")
        self.assertEqual(len(lines), 256)
        path = self.write_history("\n".join(lines) + "\n")
        started = time.monotonic()
        proc = self.run_lincheck(path)
        elapsed = time.monotonic() - started
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
        fields = parse_fields(proc.stdout)
        self.assertEqual(fields["linearizable"], "1")
        self.assertEqual(fields["ops"], "256")
        self.assertEqual(fields["unknown"], "32")
        self.assertLess(elapsed, 10.0)

    def test_capacity_257_is_rejected_as_too_large(self) -> None:
        lines = [f"W v{i} {i * 10} {i * 10 + 4}\nR v{i} {i * 10 + 5} {i * 10 + 8}" for i in range(128)]
        lines.append("W overflow 2000 2001")
        path = self.write_history("\n".join(lines) + "\n")
        proc = self.run_lincheck(path)
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        fields = parse_fields(proc.stdout)
        self.assertEqual(fields["linearizable"], "0")
        self.assertEqual(fields["ops"], "257")
        self.assertIn("history too large", proc.stdout)
        self.assertIn("256", proc.stdout)

    def test_unknown_read_does_not_observe_and_unknown_conflict_fails(self) -> None:
        ok_path = self.write_history(
            "W a 0 10\nR a 11 20\nW b 21 30\nR a 31 40 unknown\nR b 41 50 unknown\n", "ignored.txt"
        )
        self.assertEqual(self.run_lincheck(ok_path).returncode, 0)

        bad_path = self.write_history(
            "W a 0 10 unknown\nR a 11 20\nW b 21 30\nR a 31 40\n", "conflict.txt"
        )
        proc = self.run_lincheck(bad_path)
        self.assertEqual(proc.returncode, 1, proc.stdout + proc.stderr)
        self.assertEqual(parse_fields(proc.stdout)["linearizable"], "0")

    def test_bad_status_and_malformed_lines_exit_2(self) -> None:
        cases = [
            "W a 0 10 maybe\n",
            "W a 0 10 unknown extra\n",
            "W a 0 ten\n",
            "X a 0 10\n",
            "W a 0\n",
        ]
        for idx, text in enumerate(cases):
            with self.subTest(text=text):
                path = self.write_history(text, f"bad{idx}.txt")
                proc = self.run_lincheck(path)
                self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)

    def test_missing_file_and_missing_args_exit_2(self) -> None:
        self.assertEqual(self.run_lincheck(self.dir / "does-not-exist.txt").returncode, 2)
        proc = subprocess.run([str(self.binary)], capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 2)
        proc = subprocess.run([str(self.binary), "--bogus"], capture_output=True, text=True, timeout=30)
        self.assertEqual(proc.returncode, 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
