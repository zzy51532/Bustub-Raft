#!/usr/bin/env bash
# P1-S5 WSL 构建证据：replicationd / raftctl / bustub-replica + 9 个回归测试 target。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
EVID="$REPO/artifacts/rollback/P1_S5_20261202/_meta/evidence"
cd "$REPO" || exit 1
mkdir -p "$EVID"

/usr/bin/time -p cmake --build build-linux -j16 \
  --target replicationd raftctl bustub-replica > "$EVID/build_linux.log" 2>&1
echo "BUILD_MAIN_RC=$?"
grep -E "^\[[0-9]+/[0-9]+\] (Building|Linking).*(raft_election|raft_node|replicationd|raftctl|bustub-replica)|^real" \
  "$EVID/build_linux.log" | tail -8

/usr/bin/time -p cmake --build build-linux -j16 \
  --target term_vote_lease_safety_test replication_protocol_test crash_points_test \
           multi_node_test cluster_faults_test election_test prevote_test partition_test \
           symmetric_raft_test s4_lifecycle_regression_test > "$EVID/build_linux_tests.log" 2>&1
echo "BUILD_TESTS_RC=$?"
tail -3 "$EVID/build_linux_tests.log"
