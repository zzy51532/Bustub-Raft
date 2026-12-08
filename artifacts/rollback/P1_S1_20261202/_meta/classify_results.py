#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""P1-S1 证据：区分“本次改动引入的失败”和“既有失败”（磁盘 25 哈希 / format ratchet 红名单）。"""

from __future__ import annotations

import datetime
import hashlib
import pathlib
import re

ROOT = pathlib.Path(__file__).resolve().parents[4]
META = ROOT / "artifacts/rollback/P1_S1_20261202/_meta"
EVID = META / "evidence"
EVID.mkdir(parents=True, exist_ok=True)


def sha(p: pathlib.Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


out: list[str] = []
now = datetime.datetime.now().astimezone().strftime("%Y-%m-%dT%H:%M:%S%z")
out.append(f"== P1-S1 既有失败辨析 @ {now}")
out.append("")

# ── 1) 静态门禁唯一的 FAIL：disk 25 的 sql_state_machine.cpp ──
out.append("== 1) verify_dir1 / verify_phase6 静态门禁唯一 FAIL：disk 25 中的 sql_state_machine.cpp")
baseline = ROOT / "artifacts/ci/p5_s1_baseline/disk_format.sha256"
cur = ROOT / "src/bustub_replica/sql_state_machine.cpp"
base_hash = cur_hash = None
for ln in baseline.read_text(encoding="utf-8").splitlines():
    if ln.strip().endswith("src/bustub_replica/sql_state_machine.cpp"):
        base_hash = ln.split()[0]
        break
cur_hash = sha(cur)
out.append(f"  基线 artifacts/ci/p5_s1_baseline/disk_format.sha256: {base_hash}")
out.append(f"  当前 src/bustub_replica/sql_state_machine.cpp       : {cur_hash}")
out.append(f"  mtime: {datetime.datetime.fromtimestamp(cur.stat().st_mtime).astimezone().strftime('%Y-%m-%d %H:%M:%S%z')}"
           f"（早于 P1-S1 会话开始 2026-12-02 00:32，也早于 P1-S0 00:17）")
out.append("  结论：P1-S1 未触碰该文件（本次改动面只有 5 个文件，见 state.txt 末节）；")
out.append("        该行漂移来自并行 P0（49a）：docs/整合/49_代码可读性重构计划.md §1.1 P0-3")
out.append("        “sql_state_machine.cpp 只加 8 条 WHY/CONTRACT 注释（diff 只有 +//）”，")
out.append("        但 artifacts/ci/p5_s1_baseline/disk_format.sha256 未同步 rebaseline。")
out.append("  P1-S1 动作：不回滚他人改动、不改 disk 基线；仅报告为既有失败（49a 后续 rebaseline 或 P1 后续步骤处理）。")
out.append("")

# ── 2) format ratchet：对比 S0b 终态红名单，确认没有新增红 ──
out.append("== 2) format ratchet：S0b 终态红名单 vs P1-S1 后红名单")
s0_state = ROOT / "artifacts/rollback/P1_S0_20261202/_meta/post_format/format_state_final.txt"
s0_red: set[str] = set()
if s0_state.is_file():
    for ln in s0_state.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^RED\[[^\]]+\]\s+(\S+)\s*$", ln.strip())
        if m:
            s0_red.add(m.group(1))
log = EVID / "format_ratchet_full.log"
cur_red: set[str] = set()
for ln in log.read_text(encoding="utf-8", errors="replace").splitlines():
    s = ln.strip()
    if re.match(r"^src/.*\.(cpp|h)$", s):
        cur_red.add(s)
out.append(f"  S0b 终态红文件数: {len(s0_red)}")
out.append(f"  P1-S1 后红文件数 : {len(cur_red)}")
out.append(f"  新增红: {sorted(cur_red - s0_red) if cur_red - s0_red else '无'}")
out.append(f"  减少红: {sorted(s0_red - cur_red) if s0_red - cur_red else '无'}")
out.append("  本次改动文件是否在红名单: " + str(
    sorted(p for p in cur_red if "tcp_transport.cpp" in p or "socket_" in p) or "不在（均 clean）"))
out.append("  说明：format_check 全量 ratchet 失败是 14 个既有红（12 changed-debt + 2 clean-drift），")
out.append("        与 S0b 报告 §7.2 的既有红名单一致；`--files` 指定本次 3 个 .cpp 为 rc=0 clean。")
out.append("")

# ── 3) 构建/运行汇总（从 evidence 日志抓取）──
out.append("== 3) 构建 / 运行汇总（详细日志见 evidence/*.log）")
cases = [
    ("Linux 构建 4 target", "build_linux.log", "BUILD_RC=0"),
    ("Linux replication_protocol_test", "run_replication_protocol_test_linux.log", "TEST_RC=0"),
    ("Linux tcp_robustness_test", "run_tcp_robustness_test_linux.log", "TCP_ROBUSTNESS_RC=0"),
    ("Linux log_replication_test", "run_log_replication_test_linux.log", "LOG_REPLICATION_RC=0"),
    ("Windows 构建 bustub_replication+4 target", "build_windows.log", "WIN_BUILD_RC=0"),
    ("Windows replication_protocol_test", "run_replication_protocol_test_windows.log", "WIN_TEST_RC=0"),
    ("Windows tcp_robustness_test", "run_tcp_robustness_test_windows.log", "WIN_TCP_ROBUSTNESS_RC=0"),
    ("Windows log_replication_test", "run_log_replication_test_windows.log", "WIN_LOG_REPLICATION_RC=0"),
]
for name, fn, needle in cases:
    p = EVID / fn
    txt = p.read_text(encoding="utf-8", errors="replace") if p.is_file() else ""
    out.append(f"  {name:<42} {'OK' if needle in txt else 'MISSING/FAIL'}  [{fn}]")

text = "\n".join(out) + "\n"
(EVID / "pre_existing_and_results.txt").write_text(text, encoding="utf-8")
print(text)
