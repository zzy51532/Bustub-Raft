# Chaos v1 contract (week 1: process-level network faults + 3-node Raft)

> Later updates: see [chaos-v2-contract.md](chaos-v2-contract.md) (ok/failed/unknown + partitions),
> [chaos-v3-contract.md](chaos-v3-contract.md) (netns/SQL + M5 `membership-reconfig` optional
> scenario) and [动态成员变更.md](动态成员变更.md) §11 (M5 chaos/crash evidence). Week-1 contract below is unchanged.

> **Week 2 update:** the checker/client/proxy/scenario extensions (ok/failed/unknown
> semantics, 256-op capacity, `delay_ms`/`jitter_ms`, partition/split-brain/
> delay-jitter/kill-follower scenarios, `verify_chaos.sh`, `ci.sh --quick` chaos
> smoke) are documented in [chaos-v2-contract.md](chaos-v2-contract.md). The
> week-1 sections below are kept as the original baseline (the 63-op limitation
> and single-scenario `run_chaos.py` choices no longer apply).

Status: implemented in week 1. Scope is intentionally limited to **three real
`replicationd` processes, one userspace TCP fault proxy process per directed
inter-node link, a concurrent single-key KV workload, the `healthy` and
`kill-leader` scenarios, and machine-readable reports**. Not in scope for week
1: netem, SQL workloads, linearizability header/protocol changes, CI wiring
(`ci.sh` is untouched).

## Files

| Path | Purpose |
|---|---|
| `scripts/chaos/net_proxy.py` | Per-directed-link TCP fault proxy (Python 3 stdlib) |
| `scripts/chaos/test_proxy.py` | `unittest` suite for the proxy (local echo server) |
| `scripts/chaos/run_chaos.py` | Orchestrator: 6 proxies + 3 nodes + workload + reports |
| `tools/chaos-client/chaos_client.cpp` | C++ KV workload client (`chaos-client` CMake target) |
| `tools/chaos-client/CMakeLists.txt` | Target definition linking `bustub` |
| `tools/CMakeLists.txt` | Adds `add_subdirectory(chaos-client)` (only change there) |

No core replication code, `test/recovery/linearizability.h`, `tools/lincheck`,
`tools/raftctl`, `tools/replicationd`, or `ci.sh` was modified.

## Cluster topology

```
node i (replicationd, --id i --port Pi, kv state machine, WAL/hard-state/snapshot in work/nodei)
  peer j address = 127.0.0.1:Qij   (i != j)        Qij = net_proxy.py listen port
                      127.0.0.1:Pi  (i == j)
net_proxy(i->j): listen 127.0.0.1:Qij  ->  upstream 127.0.0.1:Pj
```

Six proxy processes: Q01, Q02, Q10, Q12, Q20, Q21. Every inter-node Raft RPC
therefore crosses a real loopback TCP connection owned by a separate proxy
process. Node startup order: all proxies first (each `/state` must answer
`mode=pass`), then nodes 0,1,2; the orchestrator waits for `/readyz == 200` on
all three metrics ports and for a stable, query-ready leader before any
workload starts.

## `net_proxy.py`

```
python3 scripts/chaos/net_proxy.py --listen 127.0.0.1:Q --upstream 127.0.0.1:P \
    --control-port C [--link 0->1]
```

* One connection pair per accepted client connection; bytes are forwarded
  unchanged in both directions (`recv`/`sendall` loop, no framing changes).
* Control HTTP binds `127.0.0.1:C`:
  * `GET /state` → JSON
    `{"link","mode","bytes":{"c2s":N,"s2c":N},"dropped_bytes":N,"connections":N,`
    `"active_connections":N,"rejected_connections":N,"fault_changes":N}`
    * `bytes.c2s`: bytes forwarded from source node to upstream.
    * `bytes.s2c`: bytes forwarded from upstream back to the source node.
    * `connections`: cumulative accepted client connections (including ones
      rejected by `reset`); `active_connections`: currently open.
  * `POST /fault` body `{"mode":"pass"|"blackhole"|"reset"}` → 200 + new state
    (`ok:true` added); invalid mode/body → 400. `GET /fault` and
    `POST /state` → 405, unknown path → 404.
  * `GET /healthz` → `{"ok":true}`.
* Modes:
  * `pass`: forward both directions.
  * `blackhole`: bytes received from the source node (forward direction) are
    discarded and added to `dropped_bytes`; sockets stay open and nothing is
    closed, so switching back to `pass` resumes the same connection. Bytes
    already in flight from upstream are still forwarded (the reverse direction
    is governed by its own proxy).
  * `reset`: existing connections are closed with RST (`SO_LINGER` 0); newly
    accepted connections are also RST immediately (the listener stays up), so
    switching back to `pass` lets clients reconnect.
* `SIGTERM`/`SIGINT`: close listener and connections, stop HTTP server, exit 0.
* Log: one line per event on stdout (run orchestrator redirects it to
  `logs/proxy_<i>to<j>.log`).

## `chaos-client`

```
chaos-client --ports P0,P1,P2 --writers W --readers R --ops N --out-dir DIR \
    [--seed S] [--timeout-ms T] [--initial VALUE] [--op-delay-ms D] [--key k]
```

* Uses `TcpTransport` + `TcpClientTransport` (real wire protocol).
* Single key (`--key`, default `k`). Each logical write uses payload
  `k=c<writer>-<seq>` (value `c<writer>-<seq>`, unique in the run). Reads send
  `Query("k")`.
* `--ops N` = total logical operations. With both writers and readers present
  the kind mix is `ceil(N/2)` writes + `floor(N/2)` reads, shuffled
  deterministically from `--seed`; writes are assigned round-robin to writers,
  reads to readers. `--readers 0` → all writes; `--writers 0` → all reads.
* Each thread executes its assigned operations sequentially; `--op-delay-ms`
  is think time between that thread's consecutive operations. Useful for the
  kill-leader scenario so operations remain in flight after the kill.
* Each operation gets one `history.jsonl` line (written incrementally and
  flushed, then rewritten sorted by `op_id` at exit):
  `op_id, thread, kind ("write"|"read"), key, value, status, attempts, node,
  port, term, start_ns, end_ns, error`, plus `index` for writes and
  `found`/`read_index` for reads. `node` is the 0-based index into `--ports`.
  Timestamps are monotonic (`steady_clock`) nanoseconds.
* Retry semantics: on not-leader (`reply.success == false`), transport error
  or timeout, the cached leader is invalidated, the leader is rediscovered via
  `QueryStats` and the operation is retried until `--timeout-ms` after its
  start. One logical operation still yields exactly one JSONL line;
  `attempts` counts Propose/Query RPC attempts (leader discovery calls are not
  attempts).
* Final status: `ok` = server replied success; `unknown` = deadline expired
  and at least one attempt had a transport error/timeout (outcome ambiguous);
  `failed` = deadline expired with only explicit server rejections / no leader
  reached. Reads and writes use the same status names. Failed/unknown ops are
  not written to `history.txt`.
* `history.txt`: successful W/R only, in `lincheck` format
  `W <value> <start_ms> <end_ms>` / `R <value> <start_ms> <end_ms>`; `~` is
  the empty string; ms = `(ns - origin_ns) / 1e6` with `origin_ns` in
  `summary.json`.
* `summary.json`: counters (`total/ok/failed/unknown/retries/ops_with_retries/
  max_attempts/writes_ok/reads_ok/...`) and `origin_ns`.
* Exit code: 0 when every operation finished (even with failed/unknown — see
  summary); 2 on argument or fatal I/O errors.
* `--initial` only affects lincheck's initial value and must differ from the
  generated `c<writer>-<seq>` pattern (rejected with exit 2).

## `run_chaos.py`

```
python3 scripts/chaos/run_chaos.py --scenario healthy|kill-leader \
    --build-dir build-linux --out /tmp/chaos-runs/<name> [--seed 7] \
    [--writers 2 --readers 2 --ops 100] [--keep-work] \
    [--work-root /tmp] [--timeout-ms T] [--op-delay-ms D] [--initial VALUE]
```

* Work dir per run: `--work-root` (default `/tmp`) + `/chaos-<runid>`; WAL,
  hard state, snapshots, per-node `logs/node<i>.log`, per-proxy logs and
  `logs/chaos-client.log`. Default `--out` is `/tmp/chaos-runs/<runid>`.
* Defaults: healthy uses op delay 0 / client timeout 5000 ms; kill-leader uses
  op delay 50 ms / client timeout 8000 ms.
* Ports: 3 node ports, 3 metrics ports, 6 proxy listen ports, 6 proxy control
  ports — all allocated free on 127.0.0.1, never reused within a run.
* Node command: `replicationd --id i --port Pi --peers <own Pi + Qij for j!=i>
  --data-dir work/nodei/wal --hard-state work/nodei/hard_state.bin
  --snapshot-dir work/nodei/snap --state-machine kv --metrics-port Mi
  --log-json`.
* Startup gates: all proxies `/state` ok → all nodes `/readyz` 200 (≤30 s) →
  leader returned by `raftctl --leader`, `raftctl --query k` succeeds
  (leader has committed the current-term no-op and can serve a linearizable
  read) and leader port unchanged for ≥0.5 s.
* `healthy`: start → workload → convergence (`raftctl --status`: 3 reachable,
  exactly one role=2 leader, same term, same log and commit on all nodes,
  log == commit, leader id consistent) → lincheck → report.
* `kill-leader`: start → paced workload → wait until ≥10 successful writes in
  `history.jsonl` → `SIGKILL` the current leader (whole session/process
  group) → workload continues retrying → opportunistically observe the new
  leader and wait until it is query-ready → restart the old leader with the
  same data dirs/hard state/snapshots/ports → wait `/readyz` 200 → wait for
  convergence. `--ops` must give ≥12 write slots.
* RTO: `end_ns` of the first successful write served by a node other than the
  old leader after `kill_ns`, minus `kill_ns` (monotonic; comparable with
  Python `time.monotonic_ns()` on Linux). Also reported: first successful op
  of any kind after the kill, polled observation time of the new leader
  (approximate), old leader restart/ready/converged times.
* Cleanup: every child runs in its own session; cleanup SIGTERMs then
  SIGKILLs each process group and reaps it. On PASS the work dir is removed
  unless `--keep-work`; on FAIL it is kept. Logs and key artifacts are copied
  to `--out/logs` in both cases before removal. Exit code 0 = `RESULT: PASS`,
  1 = `RESULT: FAIL` (final stdout line), 2 = usage error. On failure stdout
  prints `report=`, `work=`, `logs=`, `node_logs=` and the work dir remains.
* Reports: `report.md` and `report.json` with scenario, seed, git SHA, uname,
  filesystem type, ports, PIDs (including restarted pid), timeline, operation
  statistics (total/ok/failed/unknown/retries/attempts>1), convergence
  snapshots, lincheck commands/output, fault timeline + RTO, final proxy
  states, artifact list, limitations.
* Extra files in `--out`: `history.jsonl`, `history.txt`, `summary.json`,
  `history.lincheck-*.txt` (only when >63 successful ops), 
  `proxy_state_final.json`, `logs/*`, `report.md`, `report.json`.

## lincheck 63-op limit (known constraint of existing code)

`src/include/replication/linearizability.h` (`CheckLinearizable`) rejects
histories with more than 63 operations: `lincheck` prints
`linearizable=0 ... reason=history too large for this checker (max 63 ops)`
and exits 1. That is a size-limit refusal, not a violation verdict. The default
`--ops 100` workload produces 100 successful operations, so a direct full
run can never pass on the current checker.

The orchestrator therefore:

1. always runs `lincheck --file history.txt --initial <initial>` and records
   the raw exit code/output (`lincheck.full_history`);
2. if there are ≤63 successful ops, that direct run is the verdict;
3. if there are >63 successful ops, records that the direct run failed only
   because of the size limit, then splits the successful history into
   **value-closed subsets of at most 63 ops** covering every successful op,
   writes each to `history.lincheck-NN.txt` in the same ms-based format, and
   runs `lincheck` on each. Each non-initial read's source write (matched by
   unique value `c<writer>-<seq>`) is included in its subset (all writes are
   included when there are ≤63 writes). PASS requires the direct run to show
   the size-limit refusal (or pass), every subset to print
   `linearizable=1`, and coverage to be complete.

Why this is sound but incomplete: restricting a valid linearization to a
value-closed subset keeps every read's matching write as the last preceding
write, so linearizability of the full history implies linearizability of every
subset. A violation that only appears when all >63 operations are combined
could be missed; this is not a complete decision procedure for >63 ops, and
reports say so explicitly.

## Environment note (current WSL)

In this WSL instance systemd mounts `/tmp` as **tmpfs** (not ext4), and the VM
can stop when idle, wiping tmpfs contents. The run dir is still
`/tmp/chaos-<runid>` by default and reports record the filesystem type.
Use `--work-root /var/tmp` (ext4 on `/`) to keep WAL/working files on ext4,
and copy `--out` under `/tmp` elsewhere (e.g. `/var/tmp/...`) if reports must
survive a WSL restart. Windows native execution is not supported for this
tooling (requires WSL/Linux signals and `/tmp`).
