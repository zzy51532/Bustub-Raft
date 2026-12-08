#!/usr/bin/env bash
# P1-S9：刷新文档锚点用——抽取主链/支路关键函数的当前行号（1-based）。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
cd "$ROOT" || exit 1

echo "== 行数 =="
wc -l src/replication/tcp_transport.cpp src/replication/replica_server.cpp \
  src/replication/replica_server_serve.cpp src/replication/wire_codec.cpp \
  src/replication/raft_node.cpp src/replication/raft_recovery.cpp src/replication/raft_apply.cpp \
  src/replication/raft_election.cpp src/replication/raft_replication.cpp src/replication/raft_read.cpp \
  src/replication/raft_snapshot.cpp src/replication/socket_posix.cpp src/replication/socket_win32.cpp

echo
echo "== wire / socket =="
grep -nE "^(auto|void|bool|std::|WireFrame|Frame|Message).*(WriteFrame|ReadFrame|SendAll|CloseSocket|WaitReadable|SetNonBlocking|SetNoDelay|WriteAll)" \
  src/replication/wire_codec.cpp src/replication/socket_posix.cpp src/replication/socket_win32.cpp 2>/dev/null | head -20

echo
echo "== 客户端 TcpTransport =="
grep -nE "^auto TcpTransport::|^void TcpTransport::|^TcpTransport::" src/replication/tcp_transport.cpp

echo
echo "== ReplicaServer（replica_server.cpp） =="
grep -nE "^(auto|void) ReplicaServer::(Start|Stop|HandleSql|SetMetrics|TakeSnapshot|InstallSnapshotChunk|InstallSnapshot|CompactWal|RecoverFromWal|Apply\(|Propose|Query|Vote|Shutdown|Stats)" \
  src/replication/replica_server.cpp

echo
echo "== ServeConnection / ServeLoop（replica_server_serve.cpp） =="
grep -nE "^(auto|void) ReplicaServer::(ServeConnection|ServeLoop|Apply\()" src/replication/replica_server_serve.cpp

echo
echo "== raft_election =="
grep -nE "^(auto|void) RaftNode::(ResetElectionDeadlineLocked|BecomeFollowerLocked|StepDownLocked|BecomeCandidateLocked|Vote|StartRaft|StopRaft|RaftLoop|StartElection)\(" src/replication/raft_election.cpp

echo
echo "== raft_replication / raft_read =="
grep -nE "^(auto|void) RaftNode::(MajorityIndexLocked|AdvanceCommitLocked|AppendEntries|ReplicateOnce|Propose|Query)\(" \
  src/replication/raft_replication.cpp src/replication/raft_read.cpp

echo
echo "== raft_apply / raft_recovery / raft_snapshot =="
grep -nE "^(auto|void) RaftNode::(ApplyCommitted|RecoverFromWal|CompactWal|InstallSnapshot|PersistTermVoteLocked|PersistHardStateLocked|FinishRecovery)\(" \
  src/replication/raft_apply.cpp src/replication/raft_recovery.cpp src/replication/raft_snapshot.cpp

echo
echo "== raft_node.cpp 保留入口抽样 =="
grep -nE "^(auto|void) RaftNode::(RaftNode|State|NodeId|MonotonicNow|LeaseValid|SetClusterPorts|SetHeartbeatMs|Latch)\(" src/replication/raft_node.cpp | head -20

echo
echo "== 其余主表锚点 =="
grep -nE "^(auto|void) (SqlReplicaService::Handle|WalWriter::Append|WalLog::AppendBatch|StateMachineHost::ApplyBatch|SqlCommandStateMachine::Apply|BusTubStorageEngine::ExecuteInTxn|SnapshotService::TakeSnapshot|SnapshotStore::Save|HardState::Save)\(" \
  src/bustub_replica/sql_replica_service.cpp src/replication/wal_writer.cpp src/replication/wal_log.cpp \
  src/replication/state_machine_host.cpp src/bustub_replica/sql_state_machine.cpp \
  src/bustub_replica/bus_tub_storage_engine.cpp src/replication/snapshot_service.cpp \
  src/replication/snapshot_store.cpp src/replication/hard_state.cpp 2>/dev/null
