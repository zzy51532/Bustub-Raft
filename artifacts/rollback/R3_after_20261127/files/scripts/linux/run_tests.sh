#!/usr/bin/env bash
# 跑复制模块的全部测试（14 个二进制），再跑一次多进程 demo
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
PORT="${1:-18341}"

cd "$ROOT"
cmake --build "$BUILD_DIR" -j"$(nproc)" --target log_replication_test tcp_robustness_test \
  replication_concurrency_test replication_protocol_test wal_file_test wal_log_test log_test durability_test \
  idempotency_test election_test snapshot_test snapshot_state_test chunked_snapshot_test partition_test log_store_test compaction_test symmetric_raft_test metrics_test startup_test fault_injection_test multi_node_test crash_matrix_test append_batch_test prevote_test fault_rpc_test wal_record_test file_util_test auth_test linearizability_test cluster_faults_test dst_test
ctest --test-dir "$BUILD_DIR" \
  -R 'LogReplicationTest|TcpRobustnessTest|ReplicationConcurrencyTest|ReplicationProtocolTest|WalFileTest|WalLogTest|LogTest|WalCrashTest|DurabilityTest|IdempotencyTest|ElectionTest|SnapshotTest|SnapshotStateTest|ChunkedSnapshotTest|ChunkedSnapshotClusterTest|SnapshotStoreTest|StateMachineTest|PartitionTest|LogStoreTest|CompactionTest|SymmetricRaftTest|MetricsTest|StartupTest|FaultInjectionTest|MultiNodeTest|CrashMatrixTest|AppendBatchTest|PreVoteTest|FaultRpcTest|WalRecordTest|FileUtilTest|AuthTest|LogTest|LinearizabilityTest|ClusterFaultsTest|DstTest|SqlCommandTest|SqlStateMachineTest' \
  --output-on-failure | tail -20
BUILD_DIR="$BUILD_DIR" bash "$ROOT/scripts/linux/run_demo.sh" "$PORT" | tail -8
