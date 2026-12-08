#!/usr/bin/env bash
# S7: ops-script verification — verify_p4.sh, verify_p5.sh, rebuild_sql_replica.sh dry-run, CLI contract.
set -uo pipefail
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT=$ROOT/artifacts/ci/p5_s7/ops
rm -rf "$OUT"; mkdir -p "$OUT"
cd "$ROOT" || exit 1

echo "== build tools needed by ops scripts ==" | tee "$OUT/ops_summary.txt"
start=$(date +%s)
cmake --build build-linux -j"$(nproc)" --target bustub-replica replicationd raftctl bustub-sql-client replication-demo raft-cluster-demo >"$OUT/tools_build.log" 2>&1
echo "tools_build_rc=$? tools_build_seconds=$(( $(date +%s) - start ))" | tee -a "$OUT/ops_summary.txt"
tail -3 "$OUT/tools_build.log" | tee -a "$OUT/ops_summary.txt"

echo; echo "== CLI contract ==" | tee -a "$OUT/ops_summary.txt"
{
  "$ROOT/build-linux/bin/bustub-replica" --check-config --id 0 --port 28100 --peers 28100; echo "check_config_good_rc=$?"
  "$ROOT/build-linux/bin/bustub-replica" --check-config --port 0; echo "check_config_bad_port_rc=$?"
  "$ROOT/build-linux/bin/bustub-replica" --check-config --id 5 --port 28100 --peers 28100,28101,28102; echo "check_config_bad_id_rc=$?"
  "$ROOT/build-linux/bin/bustub-replica" --version; echo "version_rc=$?"
} >"$OUT/cli_contract.log" 2>&1
grep -E "_rc=" "$OUT/cli_contract.log" | tee -a "$OUT/ops_summary.txt"

echo; echo "== verify_p4.sh (BASE_PORT=23300) ==" | tee -a "$OUT/ops_summary.txt"
start=$(date +%s)
BUILD_DIR="$ROOT/build-linux" bash "$ROOT/scripts/linux/verify_p4.sh" 23300 >"$OUT/verify_p4.log" 2>&1
rc_p4=$?
echo "verify_p4_rc=$rc_p4 seconds=$(( $(date +%s) - start ))" | tee -a "$OUT/ops_summary.txt"
grep -E '^\[p4\]' "$OUT/verify_p4.log" | tail -12 | tee -a "$OUT/ops_summary.txt"

echo; echo "== verify_p5.sh (BASE_PORT=24500, SOAK_SECONDS=20) ==" | tee -a "$OUT/ops_summary.txt"
start=$(date +%s)
BUILD_DIR="$ROOT/build-linux" SOAK_SECONDS=20 bash "$ROOT/scripts/linux/verify_p5.sh" 24500 >"$OUT/verify_p5.log" 2>&1
rc_p5=$?
echo "verify_p5_rc=$rc_p5 seconds=$(( $(date +%s) - start ))" | tee -a "$OUT/ops_summary.txt"
grep -E '^\[p5\]' "$OUT/verify_p5.log" | tail -16 | tee -a "$OUT/ops_summary.txt"

echo; echo "== rebuild_sql_replica.sh dry-run ==" | tee -a "$OUT/ops_summary.txt"
rm -rf /tmp/p5_s7_rebuild; mkdir -p /tmp/p5_s7_rebuild/node1
start=$(date +%s)
BUILD_DIR="build-linux" bash "$ROOT/scripts/linux/rebuild_sql_replica.sh" \
  --node 1 --port 28191 --peers 28190,28191,28192 --metrics-port 28196 \
  --data-root /tmp/p5_s7_rebuild/node1 --force >"$OUT/rebuild_dryrun.log" 2>&1
rc_rb=$?
echo "rebuild_dryrun_rc=$rc_rb seconds=$(( $(date +%s) - start ))" | tee -a "$OUT/ops_summary.txt"
cat "$OUT/rebuild_dryrun.log" | tee -a "$OUT/ops_summary.txt"
pid=$(cat /tmp/p5_s7_rebuild/node1/rebuild.pid 2>/dev/null || true)
if [ -n "${pid:-}" ] && kill -0 "$pid" 2>/dev/null; then
  kill -TERM "$pid" 2>/dev/null || true
  for _ in $(seq 1 20); do kill -0 "$pid" 2>/dev/null || break; sleep 0.2; done
  kill -9 "$pid" 2>/dev/null || true
  echo "rebuild_node_cleaned_up_pid=$pid" | tee -a "$OUT/ops_summary.txt"
fi
# leftover check
if pgrep -af "bustub-replica|replicationd|raftctl" | grep -v pgrep >"$OUT/leftover_processes.txt" 2>/dev/null; then
  echo "WARN leftover processes:" | tee -a "$OUT/ops_summary.txt"
  cat "$OUT/leftover_processes.txt"
else
  echo "leftover_processes=0" | tee -a "$OUT/ops_summary.txt"
fi

rc=0
[ "$rc_p4" = "0" ] || rc=1
[ "$rc_p5" = "0" ] || rc=1
[ "$rc_rb" = "0" ] || rc=1
echo "OPS_RESULT=$([ "$rc" = 0 ] && echo PASS || echo FAIL)" | tee -a "$OUT/ops_summary.txt"
exit "$rc"
