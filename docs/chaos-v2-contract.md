# Chaos v2 contract (week 2: ok/failed/unknown linearizability, partitions, delay/jitter)

> Later updates: week 3 adds netns/SQL (see [chaos-v3-contract.md](chaos-v3-contract.md));
> M5 adds the optional KV/proxy `membership-reconfig` scenario and M-1…M-6 crash points (see
> [chaos-v3-contract.md](chaos-v3-contract.md) "M5 update" and
> [动态成员变更.md](动态成员变更.md) §11). The week-2 contract below is unchanged.

Status: implemented in week 2 on top of [chaos-v1-contract.md](chaos-v1-contract.md).
Scope is still **three real `replicationd` processes, one userspace TCP fault proxy
per directed inter-node link, a concurrent single-key KV workload, and
machine-readable reports**. Week 2 adds:

1. `ok`/`failed`/`unknown` operation status semantics and a 256-op capacity to
   `CheckLinearizable` / `lincheck`, keeping the old API and text format.
2. `chaos-client` history recording for those semantics (logic-op retries merged
   into one JSONL line; writes always recorded in `history.txt` with an optional
   status column; failed/unknown reads omitted from `history.txt`).
3. Per-link `delay_ms` / `jitter_ms` in `net_proxy.py` (no random byte loss).
4. Four new scenarios + one extra (`partition-follower`, `isolate-leader`,
   `split-brain-1-vs-2`, `delay-jitter`, `kill-follower`), with real fault
   injection evidence and invariants; `healthy` and `kill-leader` are kept.
5. Negative calibration (known violating histories rejected) and CLI tests.
6. `scripts/linux/verify_chaos.sh` plus a `chaos smoke` step in `ci.sh --quick`.

Not in scope and not done: netem, SQL workloads, Raft/replicationd core changes,
`tools/raftctl`, `src/replication/**`, `src/bustub_replica/**`, `artifacts/`.

## Files changed / added

| Path | Change |
|---|---|
| `src/include/replication/linearizability.h` | `Status{kOk,kFailed,kUnknown}` (default `kOk`, appended so 4-field aggregate init still compiles); 256-bit mask; filtered/forced DFS branches |
| `tools/lincheck/lincheck.cpp` | optional 5th status column; counts `unknown`/`failed`; output `linearizable=... key=... ops=... unknown=... failed=... reason=...`; same exit codes 0/1/2 |
| `test/recovery/linearizability_test.cpp` | old tests kept + 8 new tests (failed/unknown write/read semantics, 128/256 capacity, 257 overflow, end<start) |
| `tools/chaos-client/chaos_client.cpp` | writes always in `history.txt` (` failed`/` unknown` status suffix when not ok); reads only when ok; comments updated |
| `scripts/chaos/net_proxy.py` | `delay_ms`/`jitter_ms` per-link, per-connection/direction pump sleep; validation; counters; `/state` fields |
| `scripts/chaos/test_proxy.py` | 4 new tests (delay both directions/clear, jitter spread + byte-stream integrity, per-connection non-blocking + control HTTP, validation/partial updates) |
| `scripts/chaos/test_lincheck_cli.py` | new CLI unittest suite (11 tests) for lincheck legacy/extended formats, exit codes, capacity |
| `scripts/chaos/run_chaos.py` | new scenarios, proxy fault evidence, invariant checks, report v2 rendering, `--minority`, `--delay-ms`, `--jitter-ms` |
| `scripts/linux/verify_chaos.sh` | new scenario/seed matrix runner with summary and non-zero on any failure |
| `scripts/linux/ci.sh` | `--quick` adds `chaos smoke` step (healthy seed 1 in a `/var/tmp/ci-chaos.XXXXXX` temp dir; no `artifacts/`) |
| `docs/chaos-v2-contract.md` | this file |

No core Raft / `replicationd` / `raftctl` files were touched. No product bug was
found while exercising the scenarios (the isolated old leader steps down via
CheckQuorum, rejects reads/proposes, and catches up after heal).

## 1. Linearizability semantics (`linearizability.h`)

`LinearizabilityOp` gains `Status status{Status::kOk}` as its last member:
`kOk`, `kFailed`, `kUnknown`. Existing `LinearizabilityOp{kind, value, start, end}`
aggregate initialization keeps working.

`CheckLinearizable(history, reason, initial_value = "")`:

* Capacity is **256 input operations** (checked before filtering). More than 256
  returns `false` with `reason = "history too large for this checker (max 256 ops)"`.
  The mask is a fixed `std::array<uint64_t, 4>` (4 x 64 bits); memo dead states
  key on all 4 mask words + `0x1f` + register value.
* `end_ms < start_ms` still rejects the input (`operation ends before it starts`).
* Effective history filter:
  * `kFailed` -> skipped (known not to have taken effect; writes and reads alike).
  * `kUnknown` read -> skipped (no observed value, contributes no constraint).
  * `kOk` write/read and `kUnknown` write -> kept.
* Wing & Gong DFS over the effective history sorted by `start_ms`:
  * candidates are unprocessed operations with `start_ms <= min(end_ms of unprocessed)`;
  * `kOk` read: must equal the current register value (otherwise branch fails);
  * `kOk` write: register becomes its value;
  * `kUnknown` write: two branches — **apply** (register becomes its value) and
    **skip** (register unchanged); both mark the operation processed.
* Empty effective history is linearizable.
* Single test histories are tiny; 256-op sequential/overlapping histories complete
  in milliseconds (unit test asserts < 5 s for 256 ops). Worst case remains
  exponential in the number of concurrent distinct writes; this is a backtracking
  checker, not a porcupine-style optimized engine.

Unit tests cover: original 7 tests unchanged (sequential pass, stale read rejected,
overlapping writes, initial value read, empty, never-written read rejected, 20-op
termination) plus failed write skipped, failed/unknown reads ignored, unknown write
may apply or be skipped, unknown write conflict rejected, concurrent unknown writes,
256-op capacity (2 variants) and 257-op overflow, end-before-start.

## 2. `lincheck`

History format (one op per line, `#` comments and blank lines ignored):

```
W <value> <start_ms> <end_ms> [ok|failed|unknown]
R <value> <start_ms> <end_ms> [ok|failed|unknown]
```

* 4-column lines are the legacy format, default status `ok`.
* Optional 5th token: `ok`, `failed`, `unknown` (case-insensitive). Anything else,
  extra trailing tokens, non-integer timestamps, unknown kind, or missing tokens
  -> stderr message and exit code **2**.
* `~` is the empty string. `--file`, `--initial`, `--key` unchanged.
* Output line:
  `linearizable=<0|1> key=<key> ops=<total lines> unknown=<unknown lines> failed=<failed lines> reason=<...>`
  (`ops` is the total parsed history size including failed/unknown; old fields
  `linearizable=`, `key=`, `ops=`, `reason=` remain in place).
* Exit codes: `0` linearizable, `1` violation or capacity refusal (reason says
  which), `2` usage/format/I/O error.
* JSONL input was not added (optional "nice to have"); `history.jsonl` remains
  the statistics record and `history.txt` the checker input.

## 3. `chaos-client` history recording

* One logical operation always produces exactly one `history.jsonl` line.
  Retries (leader rediscovery, explicit `not_leader` rejections, transport errors)
  only increase `attempts`; they never add another history line.
* Final status per logical operation:
  * `ok`: some attempt succeeded (if a previous attempt was ambiguous it still
    counts as ok once the same logical operation succeeds);
  * `failed`: deadline expired and every attempt was an explicit server rejection
    (`reply.success == false`, e.g. `not_leader`) or no leader was reached — the
    write is known not to have taken effect;
  * `unknown`: deadline expired, no attempt succeeded, and at least one attempt
    ended in a transport error/timeout — a write may or may not have committed.
* `history.txt` (lincheck input):
  * **writes**: always written. `ok` is the legacy 4-column line
    `W value start_ms end_ms`; non-ok appends the status:
    `W value start_ms end_ms failed` or `... unknown`.
  * **reads**: written only when `ok` (`R value start_ms end_ms`, `~` for empty).
    `failed`/`unknown` reads have no observation value and are omitted from
    `history.txt` but remain in `history.jsonl` and `summary.json`.
  * Under no faults every op is ok, so `history.txt` is byte-for-byte the old
    4-column format.
* `summary.json` still counts `ok/failed/unknown`, retries, etc. (per-run).

## 4. `net_proxy.py` delay/jitter

* `POST /fault` accepts any combination of `mode`, `delay_ms`, `jitter_ms`
  (at least one; unknown fields -> 400; mode-change atomic: invalid request changes
  nothing). `mode` omitted keeps the current mode.
  * `delay_ms`, `jitter_ms`: finite JSON numbers in `[0, 60000]` (bools, strings,
    NaN/Inf -> 400).
* Each forwarded chunk in either direction sleeps `delay_ms + U(0, jitter_ms)` ms
  in that connection's direction pump thread (`Connection._pump`). It never blocks
  the process, other connections, the opposite direction, or the control HTTP
  server. `reset` closes connections and wakes sleeping pumps via an event.
* A single pump thread handles one direction chunk-by-chunk, so bytes within a
  direction are never reordered/corrupted; jitter varies timing across directions
  and links (and therefore relative ordering of RPCs on different links).
* `/state` adds `delay_ms`, `jitter_ms`, `delayed_chunks`, `delay_total_ms`,
  `delay_min_ms`, `delay_max_ms` alongside existing mode/bytes/connection counters.
* No random byte drop/corruption is implemented: partitions are modelled with
  `reset` (established connections RST'd, new ones accepted-then-RST) or
  `blackhole`; random byte loss inside a TCP stream would be nondeterministic to
  attribute and is not required to exercise Raft safety.

## 5. Scenarios (`run_chaos.py`)

Common defaults: `--ops 100 --writers 2 --readers 2`. Per-scenario defaults:
`healthy` op delay 0 / timeout 5000 ms; `kill-leader`, `kill-follower`,
`partition-follower` 50 ms / 8000 ms; `isolate-leader`,
`split-brain-1-vs-2`, `delay-jitter` 50 ms (30 ms for delay-jitter) / 15000 ms.
Fault scenarios need at least 8 write slots (kill-leader 12) and inject after
5 ok writes (10 for kill-leader/kill-follower).

* **healthy** (kept): startup gates (`/readyz` 200 on 3 nodes, stable query-ready
  leader for 0.5 s) → workload → lincheck → convergence (3 reachable, one
  role=2 leader, same term, same log/commit, log==commit, leader id consistent)
  → single-leader-per-term / commit-monotonic checks. 100 ops now pass lincheck
  directly (previously split into 63-op subsets).
* **kill-leader** (kept): after ≥10 ok writes `SIGKILL` the leader; workload keeps
  retrying on the new leader; old leader restarted on same dirs; waits `/readyz`,
  convergence; RTO from client monotonic history. Adds invariant checks.
* **kill-follower**: after ≥10 ok writes `SIGKILL` a follower chosen by
  `seed % 2` among the two followers. Asserts leaders observed while it is dead
  are only the original leader, the victim is observed unreachable, and the
  workload has no failed/unknown ops (2/3 quorum unchanged). Restarts the same
  data dirs, waits `/readyz` 200, waits convergence; records restart-to-ready /
  restart-to-converged / kill-to-converged.
* **partition-follower**: cut a follower (`seed % 2` among followers) from both
  other nodes using proxy `reset` on all 4 directed crossing links. Asserts:
  cut links show mode reset + `fault_changes+1`, rejected reconnect observed,
  forwarded bytes frozen during the settled partition window; majority-majority
  links forwarded bytes; minority commit (and, being a follower, log) never
  advances; `raftctl --port <minority> --propose` exits non-zero (no leader);
  majority leader unchanged, all ops ok, no ok op starts on the minority after
  the cut; heal to pass, wait convergence.
* **isolate-leader**: cut the current leader on all 4 crossing links. Asserts:
  isolated old leader's `raftctl --port <old> --query k` fails (no stale
  successful read); its commit never advances (uncommitted log entries are
  allowed while it still calls itself leader); majority elects a new leader,
  query-ready; workload continues through retries (unknown writes allowed, failed
  not allowed), no ok op starts on the old leader after the cut, majority serves
  writes; minority propose rejected (after bounded wait for CheckQuorum stepdown,
  which this implementation performs; probe still only requires non-zero exit);
  heal, converge (old leader catches up). Records new leader/term, election
  timing, RTO, unknown/failed/retry counts.
* **split-brain-1-vs-2**: generic 1|2 cut. `--minority auto` picks
  `seed % 3`; `--minority leader` cuts the current leader; `--minority follower`
  cuts a follower. Same evidence/invariants as above, plus reports whether the
  minority was the leader; same-term single-leader and commit-monotonic checks
  across the whole run; after heal all 3 nodes converge to identical log/commit
  (no conflicting commits survive). Tested both with minority=leader and
  minority=follower.
* **delay-jitter**: set `mode=pass, delay_ms=D, jitter_ms=J` (defaults 25/25,
  `--delay-ms`/`--jitter-ms` override) on all 6 proxies. Runs the workload; all
  ops must be ok (no failed/unknown), lincheck PASS, convergence PASS. Asserts
  every proxy kept the config; every link with byte progress since configuration
  has `delayed_chunks > 0`; per link `delay_total_ms >= chunks*D`,
  `D <= delay_min_ms`, `delay_max_ms <= D+J`; at least 2 links carried delayed
  traffic (leader-driven 3-node Raft uses the leader's outbound proxy to each
  follower for both request and response). Records delayed chunk/delay totals
  and retry counts.

RTO in partition scenarios: `end_ns(first successful write served by a majority
node with end_ns >= cut_ns) - cut_ns`, from `history.jsonl` `ok` ops (unknown
writes are not counted as successful). For follower-minority this includes client
think-time up to the next op; for leader-minority it includes old-leader
detection/stepdown + election + client rediscovery.

Failure handling: any failed assertion raises `Failure`, keeps the work dir and
copies logs/artifacts to `--out` (report with stage/reason), prints `RESULT: FAIL`
and exits 1. Success removes the work dir (unless `--keep-work`) and exits 0.
No scenario retries on failure.

## 6. `verify_chaos.sh` and CI

```
bash scripts/linux/verify_chaos.sh \
  [--scenarios healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter] \
  [--seeds 1,2,3] [--build-dir build-linux] [--out DIR] [--work-root /var/tmp] \
  [--backend kv] [--network proxy] [--ops N] [--keep-work] [--fail-fast]
```

* Defaults: all 7 scenarios, seeds `1`, build dir `build-linux`, work root
  `/var/tmp`, `--out` = fresh `mktemp -d /var/tmp/chaos-verify.XXXXXX`.
* `--backend` only accepts `kv`; `--network` only accepts `proxy`; other values
  exit 2. Unknown scenarios / non-integer seeds exit 2.
* Each `(scenario, seed)` runs `run_chaos.py` exactly once (no retries) with
  `--out <out>/<scenario>-s<seed>` and logs to `<out>/<scenario>-s<seed>/run.log`.
* Prints per-run `PASS/FAIL/ERROR`, elapsed ms and report path, then a summary
  table with `runs/passed/failed`; exits 0 only if all pass, 1 otherwise.

`ci.sh --quick` adds a `chaos smoke` step before the summary: builds
`chaos-client lincheck replicationd raftctl`, creates
`mktemp -d /var/tmp/ci-chaos.XXXXXX`, runs only `healthy` seed 1 with
`--work-root $tmp/work --out $tmp/healthy-s1`. Success -> `record "chaos smoke"
"ok (healthy seed=1)"` and removes the temp dir; failure -> `record "chaos smoke"
"FAILED"`, `FAILED=1`, keeps the output dir (report/logs) and prints the last 20
lines of `/tmp/ci_chaos.log` (or build log). Nothing is written under
`artifacts/`. Full CI (`--quick` unset) is unchanged.

## 7. Validation evidence

Commands run in WSL from the repo root (pinned `clang-format` 19.1.5):

* `linearizability_test`: 14/14 passed (2 ms).
* `test_proxy.py`: 9/9 passed (~8 s).
* `test_lincheck_cli.py`: 11/11 passed.
* `python3 -m py_compile scripts/chaos/*.py`: ok; `bash -n` on `verify_chaos.sh`
  and `ci.sh`: ok.
* `scripts/linux/format_check.sh`: ok (127 files: 118 clean, 8 changed, 1 new;
  clang-format 19.1.5). `scripts/readability/code_shape_check.sh --check`: ok
  (0 new/worsened violations).
* Negative calibration: stale-read history (see below) exits 1 with
  `linearizable=0 ... reason=no sequential ordering...`; capacity 257 exits 1
  with `history too large ... (max 256 ops)`. Unknown-write calibration:
  `R ~ 0 5 / W a 6 10 unknown / R ~ 11 15` exits 0 (`linearizable=1
  unknown=1 failed=0`, skip branch); `W a 0 10 unknown / R a 11 20` exits 0
  (apply branch); `W a 0 10 failed / R a 11 20` exits 1 (failed write skipped).
* `verify_chaos.sh` matrix run: all 7 scenarios x seed 1 PASS; key scenarios
  `healthy,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2`
  x seeds 1,2,3 PASS (15/15). `split-brain-1-vs-2 --minority leader` and
  `--minority follower` also PASS. Observed (seed 1 unless noted):
  * healthy: 100/100 ok, lincheck PASS 100 ops direct.
  * kill-leader: RTO 415-562 ms across seeds 1-3; retries 1-3 ops.
  * kill-follower: leader unchanged, follower ready ~60 ms after restart,
    converged ~1.7 s after kill, 100/100 ok.
  * partition-follower: minority commit frozen, majority served 42+ writes,
    rejected connections on cut links, bytes frozen; 100/100 ok; PASS.
  * isolate-leader: old leader read rejected (`no leader`), new leader term
    2/3, query-ready ~0.5-1.0 s after cut, RTO ~379-609 ms across seeds,
    ~4 retried ops, unknown 0 on these runs (allowed, none occurred because the
    old leader stepped down and returned explicit not_leader); PASS.
  * split-brain-1-vs-2: leader-minority case (new leader term 3, RTO ~515 ms,
    4 retried ops) and follower-minority cases (leader unchanged, RTO tens of
    ms) both PASS; single leader per term, commits monotonic, convergence PASS.
  * delay-jitter: 25/25 ms on all 6 links, 805+ delayed chunks, ~30 s total added
    delay, 100/100 ok with 0 retries/failed/unknown, lincheck PASS, 2 links
    (leader outbound to both followers) carried delayed traffic.
* `ci.sh --quick`: **RESULT: PASS** (log `/var/tmp/ci-week2-quick.log`), summary
  includes `chaos smoke  ok (healthy seed=1)`; temp `/var/tmp/ci-chaos.*` dir was
  removed on success. All pre-existing quick steps (build, unit tests, format,
  shape, crash matrix gate, online backup, PITR e2e, stress x10) stayed green.

## Environment notes

Same as v1: WSL `/tmp` is tmpfs here, so persistent evidence uses `--work-root
/var/tmp` and `--out /var/tmp/...`. Nothing is written to `artifacts/`. Windows
native execution is not supported (signals, process groups, Linux paths).
