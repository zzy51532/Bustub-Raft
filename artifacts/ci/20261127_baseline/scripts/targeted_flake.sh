#!/usr/bin/env bash
# T02 targeted flake investigation + extra coverage evidence.
# 1) online backup stage x10
# 2) ASan test stage x10
# 3) TSan test stage x3
# 4) log_recovery_test (39th test, missing from ci.sh TARGETS) x1
# 5) flake baseline per T02 step 5
set -uo pipefail
cd /home/administrator/bustub || exit 3
BASE=/mnt/c/Users/Administrator/AppData/Local/Temp/phase4_t02/targeted
mkdir -p "$BASE"/{backup_repeat,asan_repeat,tsan_repeat,flake}
rm -f "$BASE"/backup_repeat/* "$BASE"/asan_repeat/* "$BASE"/tsan_repeat/* "$BASE"/flake/* 2>/dev/null
SUMMARY="$BASE/summary.txt"
: > "$SUMMARY"
TARGETS=(log_replication_test tcp_robustness_test replication_concurrency_test replication_protocol_test wal_file_test durability_test idempotency_test election_test snapshot_test snapshot_state_test chunked_snapshot_test partition_test log_store_test compaction_test symmetric_raft_test metrics_test startup_test fault_injection_test file_util_test wal_record_test log_test auth_test multi_node_test crash_matrix_test append_batch_test prevote_test fault_rpc_test linearizability_test cluster_faults_test dst_test wal_log_test sql_command_test sql_state_machine_test raft_state_test raft_node_test raft_p0_regression_test transport_port_test sql_replica_service_test)

log() { echo "$*" | tee -a "$SUMMARY"; }

# ---------------- 1) online backup x10 ----------------
log "===== [1] online backup x10 $(date '+%H:%M:%S') ====="
bk_fail=0
for i in $(seq 1 10); do
  f="/tmp/t02_bk_${i}.log"
  BUILD_DIR="$PWD/build-linux" bash scripts/linux/verify_backup.sh >"$f" 2>&1
  rc=$?
  cp "$f" "$BASE/backup_repeat/iter${i}.log"
  if [ "$rc" -eq 0 ]; then
    log "backup iter $i: PASS"
  else
    bk_fail=$((bk_fail + 1))
    log "backup iter $i: FAIL rc=$rc"
    tail -6 "$f" | sed 's/^/    /' | tee -a "$SUMMARY"
  fi
  rm -f "$f"
done
log "backup x10: fail=$bk_fail/10"

# ---------------- 2) ASan test stage x10 ----------------
log ""
log "===== [2] ASan test stage x10 $(date '+%H:%M:%S') ====="
asan_fail=0
for it in $(seq 1 10); do
  it_fail=0
  for target in "${TARGETS[@]}"; do
    f="/tmp/t02_asan_it${it}_${target}.log"
    ASAN_OPTIONS=detect_leaks=1 "./build-asan/test/$target" --gtest_brief=1 >"$f" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
      it_fail=$((it_fail + 1))
      cp "$f" "$BASE/asan_repeat/FAIL_it${it}_${target}.log"
      log "  asan it$it FAIL $target rc=$rc"
      tail -5 "$f" | sed 's/^/      /' | tee -a "$SUMMARY"
    fi
    if grep -qE 'ERROR: (Address|Leak|Thread|Memory)Sanitizer' "$f" 2>/dev/null; then
      it_fail=$((it_fail + 1))
      cp "$f" "$BASE/asan_repeat/SANERR_it${it}_${target}.log"
      log "  asan it$it SANITIZER-ERROR in $target"
    fi
    rm -f "$f"
  done
  if [ "$it_fail" -eq 0 ]; then
    log "asan iter $it: PASS (38/38)"
  else
    asan_fail=$((asan_fail + 1))
    log "asan iter $it: FAIL (issues=$it_fail)"
  fi
done
log "asan x10: fail=$asan_fail/10"

# ---------------- 3) TSan test stage x3 ----------------
log ""
log "===== [3] TSan test stage x3 $(date '+%H:%M:%S') ====="
tsan_fail=0
for it in $(seq 1 3); do
  it_fail=0
  for target in "${TARGETS[@]}"; do
    f="/tmp/t02_tsan_it${it}_${target}.log"
    TSAN_OPTIONS="halt_on_error=0" "./build-tsan/test/$target" --gtest_brief=1 >"$f" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
      it_fail=$((it_fail + 1))
      cp "$f" "$BASE/tsan_repeat/FAIL_it${it}_${target}.log"
      log "  tsan it$it FAIL $target rc=$rc"
      tail -5 "$f" | sed 's/^/      /' | tee -a "$SUMMARY"
    fi
    if grep -q 'WARNING: ThreadSanitizer' "$f" 2>/dev/null; then
      it_fail=$((it_fail + 1))
      cp "$f" "$BASE/tsan_repeat/WARN_it${it}_${target}.log"
      log "  tsan it$it WARNING in $target"
    fi
    rm -f "$f"
  done
  if [ "$it_fail" -eq 0 ]; then
    log "tsan iter $it: PASS (0 races, 38/38)"
  else
    tsan_fail=$((tsan_fail + 1))
    log "tsan iter $it: FAIL (issues=$it_fail)"
  fi
done
log "tsan x3: fail=$tsan_fail/3"

# ---------------- 4) log_recovery_test (39th test) ----------------
log ""
log "===== [4] log_recovery_test (not in ci.sh TARGETS) $(date '+%H:%M:%S') ====="
./build-linux/test/log_recovery_test --gtest_brief=1 > /tmp/t02_log_recovery.log 2>&1
rc=$?
cp /tmp/t02_log_recovery.log "$BASE/flake/log_recovery_test.log"
log "log_recovery_test rc=$rc"
sed 's/^/    /' /tmp/t02_log_recovery.log | tail -8 | tee -a "$SUMMARY"

# ---------------- 5) flake baseline ----------------
log ""
log "===== [5] flake baseline $(date '+%H:%M:%S') ====="

run_repeat() {
  local name="$1" bin="$2" reps="$3"
  shift 3
  local i rc fail=0 start end dur
  start=$(date +%s.%N)
  for i in $(seq 1 "$reps"); do
    "$bin" "$@" --gtest_brief=1 >"/tmp/t02_flake_${name}_${i}.log" 2>&1
    rc=$?
    if [ "$rc" -ne 0 ]; then
      fail=$((fail + 1))
      cp "/tmp/t02_flake_${name}_${i}.log" "$BASE/flake/FAIL_${name}_iter${i}.log"
      log "  flake $name iter $i: FAIL rc=$rc"
      tail -5 "/tmp/t02_flake_${name}_${i}.log" | sed 's/^/      /' | tee -a "$SUMMARY"
    fi
    rm -f "/tmp/t02_flake_${name}_${i}.log"
  done
  end=$(date +%s.%N)
  dur=$(awk "BEGIN{printf \"%.2f\", $end - $start}")
  log "flake $name x$reps: fail=$fail/$reps (${dur}s)"
}

run_repeat multi_node ./build-linux/test/multi_node_test 20
run_repeat multi_node_leader_noop ./build-linux/test/multi_node_test 10 --gtest_filter='*LeaderNoopCommitsBeforeRead*'
run_repeat tcp_robustness ./build-linux/test/tcp_robustness_test 10
run_repeat symmetric_raft ./build-linux/test/symmetric_raft_test 3

log ""
log "===== DONE $(date '+%H:%M:%S') ====="
