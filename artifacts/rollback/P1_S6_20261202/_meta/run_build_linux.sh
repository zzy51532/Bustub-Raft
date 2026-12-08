#!/usr/bin/env bash
# P1-S6 WSL 构建证据：replicationd / raftctl / bustub-replica + 14 个回归测试 target。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S6_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"

/usr/bin/time -p cmake --build build-linux -j16 \
  --target replicationd raftctl bustub-replica > "$EVID/build_linux.log" 2>&1
echo "BUILD_MAIN_RC=$?"
grep -E "(raft_replication|raft_read|raft_node)\.cpp\.o|Linking CXX executable" "$EVID/build_linux.log" | tail -10
grep -E "^real" "$EVID/build_linux.log" | tail -1

/usr/bin/time -p cmake --build build-linux -j16 \
  --target wal_ack_durability_test multi_node_test term_vote_lease_safety_test \
           replication_protocol_test crash_points_test query_read_index_test \
           log_replication_test replication_concurrency_test append_batch_test \
           linearizability_test raft_p0_regression_test tcp_robustness_test \
           crash_matrix_test dst_test > "$EVID/build_linux_tests.log" 2>&1
echo "BUILD_TESTS_RC=$?"
grep -E "Linking CXX executable" "$EVID/build_linux_tests.log" | wc -l | sed 's/^/LINKED_TARGETS=/'
tail -3 "$EVID/build_linux_tests.log"
