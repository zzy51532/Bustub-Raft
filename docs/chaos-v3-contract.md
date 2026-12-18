# Chaos v3 contract (week 3: kernel netns/tc netem + SQL workload + request_id dedup)

Status: implemented in week 3 on top of [chaos-v2-contract.md](chaos-v2-contract.md) and
[chaos-v1-contract.md](chaos-v1-contract.md). See [混沌测试与线性一致性.md](混沌测试与线性一致性.md)
for the full week-3 design/evidence/limitations document.

Scope is still **three real Raft processes, one concurrent workload, real TCP, machine-checkable
histories and reports**. Week 3 adds:

1. `scripts/chaos/netns_netem.sh`: kernel-level network fault backend — three network namespaces
   connected through a Linux bridge with veth pairs, `tc netem` delay/jitter/loss/reorder/duplicate,
   and a tc `prio` + `u32` + `netem loss 100%` partition that keeps host↔node management traffic
   observable. `probe` exits 3 (`SKIP`) when the environment lacks root/CAP_NET_ADMIN or netns/veth/
   bridge/netem/u32 support.
2. `scripts/chaos/run_chaos.py --network netns`: runs KV `replicationd` nodes inside the namespaces
   (`ip netns exec ... --bind 0.0.0.0 --peers id:ip:port`), reaches them from the host client via
   `chaos-client --hosts`, uses a `NetnsRaftCtl` that runs `raftctl` inside each namespace, and adds
   `loss-reorder-dup` plus netns variants of `healthy`, `delay-jitter`, and the partition scenarios.
   Reports include tc qdisc/filter configs and counters; `netns_state_final.json` is written before
   teardown. `--network netns` runs require root; when `probe` returns SKIP the orchestrator writes a
   `RESULT: SKIP` report and exits **3** (never PASS). `verify_chaos.sh` propagates SKIP as exit 3.
3. `tools/chaos-client` SQL mode (`--mode sql`, `--hosts`, `--sql-setup`, `--sql-workload register|dedup`,
   `--sql-verify`, `--sql-replay`): real `bustub-replica` SQL RPCs over TCP. Register workload:
   `UPDATE kv SET v='<value>' WHERE k=1` + `SELECT v FROM kv WHERE k=1` with a fixed-width initial
   value (default `init00000000`); dedup workload: `INSERT INTO dedup VALUES (<request_id>, 'd<op_id>')`
   where the unique `(client_id, request_id)` is reused on every retry. `--sql-replay N` resends N
   already-successful requests with their original ids; `--sql-verify` runs the final
   `SELECT COUNT(*) FROM dedup`. `verification.json` records both. `summary.json`/`history.jsonl`
   add `mode`, `client_id`, `request_id`, `sql`, `sql_output` fields in SQL mode only.
4. `run_chaos.py --backend sql`: starts three `bustub-replica` processes (proxy network only), runs
   `healthy`, `kill-leader`, `kill-follower`, `isolate-leader`, `delay-jitter`, and the SQL-only
   `dedup` scenario (leader kill mid-workload + final count/replay checks; lincheck is N/A for a
   grow-only set). SQL fixed-width rationale: BusTub in-place UPDATE rejects tuple size changes
   (`Tuple size mismatch` fences the replica); duplicate primary key INSERT without dedup also fences.
5. `scripts/linux/verify_chaos.sh`: `--backend kv|sql`, `--network proxy|netns`, per-combination
   scenario validation/defaults, SKIP verdicts (exit 3, never counted as passed), and new scenarios.
6. `scripts/chaos/demo.sh`: lincheck negative calibration (stale read, unknown-write skip branch,
   unknown-write violation) + `isolate-leader --seed 7` demo. `scripts/chaos/test_netns_netem.py`:
   5 CLI unit tests. Docs: this file and `混沌测试与线性一致性.md`.
7. Netns partition runs tune Raft timing via a `--config` file (`election_timeout_ms=3000`,
   `heartbeat_ms=100`) because a tc blackhole keeps TCP connections open and each serial Raft peer RPC
   waits up to `kAppendTimeoutMs` (500 ms) on the isolated node; with the 300 ms default the majority
   churns elections. Fault rules/assertions are unchanged; other netns scenarios keep default timing.

`ci.sh --quick` is unchanged (still runs the KV/proxy healthy seed-1 smoke). Not in scope: SQL under
netns, multi-row/multi-statement SQL transactions, dynamic membership, multi-group clusters,
Windows netns, core Raft/replicationd/bustub-replica changes. No files under `artifacts/`,
historical planning docs or private notes are modified.

## Files changed / added

| Path | Change |
|---|---|
| `scripts/chaos/netns_netem.sh` | new privileged netns/veth/bridge/tc backend (`describe/probe/setup/teardown/netem/clear/partition/heal/dump/selftest`) |
| `scripts/chaos/run_chaos.py` | `--backend kv|sql`, `--network proxy|netns`, `NetnsRaftCtl`, `SkipRun` (exit 3), SQL node command, netns scenarios/evidence/renderers, SQL dedup scenario, `hosts` for client, report v2 fields |
| `scripts/chaos/test_netns_netem.py` | new unittest suite for netns_netem.sh CLI (5 tests) |
| `scripts/chaos/demo.sh` | new calibration + isolate-leader demo script |
| `tools/chaos-client/chaos_client.cpp` | `--hosts`, SQL mode (`register`/`dedup`), setup/verify/replay, `verification.json`, SQL JSONL fields, formatted with clang-format 19.1.5 |
| `scripts/linux/verify_chaos.sh` | backend/network matrix flags, scenario compatibility, SKIP (exit 3) propagation, new scenarios |
| `docs/chaos-v3-contract.md` | this file |
| `docs/混沌测试与线性一致性.md` | week-3 design, commands, actual results, problems and boundaries |

No `src/replication/**`, `src/bustub_replica/**`, `tools/bustub-replica/**`, `tools/lincheck/**` or
`tools/raftctl/**` files were modified in week 3. `scripts/linux/ci.sh` was not modified in week 3.

## M5 update (2026-12-18): optional membership-reconfig scenario

The week-3 contract above is preserved. M5 adds one **optional KV/proxy** scenario to
`scripts/chaos/run_chaos.py` (implementation in `scripts/chaos/membership_reconfig.py`):
`membership-reconfig` runs real `replicationd --membership/--join` processes with a per-member ingress
proxy, a concurrent KV workload (`--ops 900 --writers 2 --readers 2 --op-delay-ms 150`, timeout
20000 ms), snapshot CONFIG catch-up for learners 3/4, delayed-proxy promote followed by SIGKILL of the
leader after committed joint, 5→3 remove, and replace of the current leader with a fresh learner 5
whose predecessor must report `retired=true` (immediately and after disk restart). It writes
`report.json` `membership` evidence plus report.md sections and keeps `lincheck`/workload checks.

- Default seven-scenario matrix, SQL/netns combinations and `ci.sh --quick` chaos smoke are unchanged.
- Batch runner: `bash scripts/chaos/verify_membership_reconfig.sh --seeds 7,11,23` (each seed runs once,
  no retries); `verify_chaos.sh --scenarios membership-reconfig` is also accepted for kv/proxy.
- Actual results (after M5 fixes): seeds 7/11/23 and extra seeds 31/41/43 all PASS (900/900 ops,
  failed=0, unknown=0, lincheck PASS; `leader_term_violations=0`); full
  evidence and limitations (only KV/proxy; proxy covers inter-member Raft traffic, management/client
  loopback direct; live removed-voter `raftctl` probes may follow leader hints) are in
  [动态成员变更.md](动态成员变更.md) §11 and [混沌测试与线性一致性.md](混沌测试与线性一致性.md) §11.
- M-1…M-6 real-crash membership points live in `test/recovery/membership_crash_points_test.cpp` and
  the crash matrix gate (`ci.sh TARGETS` 68); see 整合/34 §14.
