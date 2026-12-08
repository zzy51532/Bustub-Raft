# P0-5 证据汇总（`artifacts/p0_5/`）

> 依据：[`docs/整合/37`](../../docs/整合/37_未完成项优先级与执行计划.md) §2 P0-5；
> 完成报告：[`docs/整合/38_P0-5完成报告.md`](../../docs/整合/38_P0-5完成报告.md)。
> 复跑：`bash artifacts/p0_5/run_p0_5_verify.sh`（WSL Linux，前置 build-linux 已构建）。

环境（本机 WSL2 Linux）：
```text
uname: Linux MM-202312111726 6.18.40.1-microsoft-standard-WSL2 x86_64 GNU/Linux
g++: Ubuntu 15.2.0；cmake 4.2.3；ninja；RelWithDebInfo
build-linux：Ninja，WSL 原生编译（test 二进制为 ELF）
```

## 结果总览

| 组 | 结果 | 日志 |
|---|---|---|
| `verify_dir1.sh --static-only`（P0 文件 / 28 崩溃点 / 61 API / disk 25 / wire / readyz / CI） | PASS=6 FAIL=0 | [`verify_dir1_static.log`](logs/verify_dir1_static.log) |
| `verify_phase6.sh --static-only`（既有 P6 门禁：disk 25 / A2 A3 / S3 契约 / CI 接线） | PASS | [`p6_static.log`](logs/p6_static.log) |
| `check_layers.sh`（分层） | PASS | [`layers.log`](logs/layers.log) |
| `recovery_e2e_test`（WAL/快照/term/真崩/PITR） | 5 passed / 1 skipped（harness-only 子进程用例单跑时按设计 SKIP）/ 0 failed | [`recovery_e2e.log`](logs/recovery_e2e.log) |
| `replica_app_test`（含新增正常/FENCE/未选主 readyz 用例） | 14/14 passed（readyz 过滤 2/2） | [`replica_app_test.log`](logs/replica_app_test.log) / [`replica_app_test__readyz.log`](logs/replica_app_test__readyz.log) |
| `tools/replicationd` 进程级 `/readyz` | 有 peers 选主 → 200 `ready`；无 peers 被动副本 → 503 `no leader` | [`replicationd_readyz.log`](logs/replicationd_readyz.log) |
| `ci.sh TARGETS` 全量单测阶段（64 个 target，RelWithDebInfo） | 64/64 target rc=0 / 0 failed（详见下表） | 本目录 `*.log` |

## 回归 target（全部 rc=0 / 0 failed）

| target | passed | skipped | failed | 日志 |
|---|---:|---:|---:|---|
| `append_batch_test` | 2 | 0 | 0 | [`append_batch_test.log`](logs/append_batch_test.log) |
| `archive_coordinator_test` | 13 | 0 | 0 | [`archive_coordinator_test.log`](logs/archive_coordinator_test.log) |
| `auth_test` | 1 | 0 | 0 | [`auth_test.log`](logs/auth_test.log) |
| `chunked_snapshot_test` | 9 | 0 | 0 | [`chunked_snapshot_test.log`](logs/chunked_snapshot_test.log) |
| `cluster_faults_test` | 1 | 0 | 0 | [`cluster_faults_test.log`](logs/cluster_faults_test.log) |
| `compaction_test` | 4 | 0 | 0 | [`compaction_test.log`](logs/compaction_test.log) |
| `crash_matrix_smoke_test` | 7 | 1 | 0 | [`crash_matrix_smoke_test.log`](logs/crash_matrix_smoke_test.log) |
| `crash_matrix_test` | 4 | 0 | 0 | [`crash_matrix_test.log`](logs/crash_matrix_test.log) |
| `crash_points_test` | 33 | 1 | 0 | [`crash_points_test.log`](logs/crash_points_test.log) |
| `dst_test` | 8 | 0 | 0 | [`dst_test.log`](logs/dst_test.log) |
| `durability_test` | 6 | 0 | 0 | [`durability_test.log`](logs/durability_test.log) |
| `election_test` | 4 | 0 | 0 | [`election_test.log`](logs/election_test.log) |
| `fault_injection_test` | 5 | 0 | 0 | [`fault_injection_test.log`](logs/fault_injection_test.log) |
| `fault_rpc_test` | 1 | 0 | 0 | [`fault_rpc_test.log`](logs/fault_rpc_test.log) |
| `file_util_test` | 3 | 0 | 0 | [`file_util_test.log`](logs/file_util_test.log) |
| `idempotency_test` | 4 | 0 | 0 | [`idempotency_test.log`](logs/idempotency_test.log) |
| `install_atomicity_test` | 9 | 1 | 0 | [`install_atomicity_test.log`](logs/install_atomicity_test.log) |
| `linearizability_test` | 7 | 0 | 0 | [`linearizability_test.log`](logs/linearizability_test.log) |
| `log_recovery_test` | 1 | 0 | 0 | [`log_recovery_test.log`](logs/log_recovery_test.log) |
| `log_replication_test` | 9 | 0 | 0 | [`log_replication_test.log`](logs/log_replication_test.log) |
| `log_store_test` | 3 | 0 | 0 | [`log_store_test.log`](logs/log_store_test.log) |
| `log_test` | 3 | 0 | 0 | [`log_test.log`](logs/log_test.log) |
| `metrics_test` | 3 | 0 | 0 | [`metrics_test.log`](logs/metrics_test.log) |
| `multi_node_test` | 8 | 0 | 0 | [`multi_node_test.log`](logs/multi_node_test.log) |
| `object_store_test` | 35 | 0 | 0 | [`object_store_test.log`](logs/object_store_test.log) |
| `partition_test` | 3 | 0 | 0 | [`partition_test.log`](logs/partition_test.log) |
| `prevote_test` | 2 | 0 | 0 | [`prevote_test.log`](logs/prevote_test.log) |
| `query_read_index_test` | 4 | 0 | 0 | [`query_read_index_test.log`](logs/query_read_index_test.log) |
| `raft_node_test` | 23 | 0 | 0 | [`raft_node_test.log`](logs/raft_node_test.log) |
| `raft_p0_regression_test` | 10 | 0 | 0 | [`raft_p0_regression_test.log`](logs/raft_p0_regression_test.log) |
| `raft_state_test` | 9 | 0 | 0 | [`raft_state_test.log`](logs/raft_state_test.log) |
| `recovery_determinism_test` | 7 | 0 | 0 | [`recovery_determinism_test.log`](logs/recovery_determinism_test.log) |
| `recovery_e2e` | 5 | 1 | 0 | [`recovery_e2e.log`](logs/recovery_e2e.log) |
| `replica_app_test` | 14 | 0 | 0 | [`replica_app_test.log`](logs/replica_app_test.log) |
| `replica_app_test__readyz` | 2 | 0 | 0 | [`replica_app_test__readyz.log`](logs/replica_app_test__readyz.log) |
| `replica_archive_service_test` | 25 | 0 | 0 | [`replica_archive_service_test.log`](logs/replica_archive_service_test.log) |
| `replica_builder_test` | 23 | 0 | 0 | [`replica_builder_test.log`](logs/replica_builder_test.log) |
| `replica_config_test` | 18 | 0 | 0 | [`replica_config_test.log`](logs/replica_config_test.log) |
| `replica_embedded_test` | 3 | 0 | 0 | [`replica_embedded_test.log`](logs/replica_embedded_test.log) |
| `replica_no_setter_after_start_test` | 2 | 0 | 0 | [`replica_no_setter_after_start_test.log`](logs/replica_no_setter_after_start_test.log) |
| `replica_sql_e2e_test` | 1 | 0 | 0 | [`replica_sql_e2e_test.log`](logs/replica_sql_e2e_test.log) |
| `replication_concurrency_test` | 1 | 0 | 0 | [`replication_concurrency_test.log`](logs/replication_concurrency_test.log) |
| `replication_protocol_test` | 10 | 0 | 0 | [`replication_protocol_test.log`](logs/replication_protocol_test.log) |
| `s3_internal_test` | 13 | 0 | 0 | [`s3_internal_test.log`](logs/s3_internal_test.log) |
| `s3_sigv4_test` | 7 | 0 | 0 | [`s3_sigv4_test.log`](logs/s3_sigv4_test.log) |
| `s4_lifecycle_regression_test` | 7 | 0 | 0 | [`s4_lifecycle_regression_test.log`](logs/s4_lifecycle_regression_test.log) |
| `snapshot_archiver_test` | 12 | 0 | 0 | [`snapshot_archiver_test.log`](logs/snapshot_archiver_test.log) |
| `snapshot_atomicity_test` | 10 | 1 | 0 | [`snapshot_atomicity_test.log`](logs/snapshot_atomicity_test.log) |
| `snapshot_state_test` | 10 | 0 | 0 | [`snapshot_state_test.log`](logs/snapshot_state_test.log) |
| `snapshot_test` | 1 | 0 | 0 | [`snapshot_test.log`](logs/snapshot_test.log) |
| `sql_command_test` | 5 | 0 | 0 | [`sql_command_test.log`](logs/sql_command_test.log) |
| `sql_replica_service_test` | 2 | 0 | 0 | [`sql_replica_service_test.log`](logs/sql_replica_service_test.log) |
| `sql_rpc_version_test` | 10 | 0 | 0 | [`sql_rpc_version_test.log`](logs/sql_rpc_version_test.log) |
| `sql_state_machine_test` | 17 | 0 | 0 | [`sql_state_machine_test.log`](logs/sql_state_machine_test.log) |
| `startup_test` | 11 | 0 | 0 | [`startup_test.log`](logs/startup_test.log) |
| `symmetric_raft_test` | 1 | 0 | 0 | [`symmetric_raft_test.log`](logs/symmetric_raft_test.log) |
| `tcp_robustness_test` | 3 | 0 | 0 | [`tcp_robustness_test.log`](logs/tcp_robustness_test.log) |
| `term_vote_lease_safety_test` | 14 | 0 | 0 | [`term_vote_lease_safety_test.log`](logs/term_vote_lease_safety_test.log) |
| `transport_port_test` | 4 | 0 | 0 | [`transport_port_test.log`](logs/transport_port_test.log) |
| `wal_ack_durability_test` | 11 | 1 | 0 | [`wal_ack_durability_test.log`](logs/wal_ack_durability_test.log) |
| `wal_archive_test` | 24 | 0 | 0 | [`wal_archive_test.log`](logs/wal_archive_test.log) |
| `wal_file_test` | 9 | 0 | 0 | [`wal_file_test.log`](logs/wal_file_test.log) |
| `wal_log_test` | 20 | 0 | 0 | [`wal_log_test.log`](logs/wal_log_test.log) |
| `wal_record_test` | 3 | 0 | 0 | [`wal_record_test.log`](logs/wal_record_test.log) |
| `wal_timeline_test` | 24 | 0 | 0 | [`wal_timeline_test.log`](logs/wal_timeline_test.log) |

## 稳定性复跑

| target | 结果 | 日志 |
|---|---|---|
| `recovery_e2e_test --gtest_repeat=2` | 2×（5 passed / 1 skipped）/ 0 failed | [`recovery_e2e_repeat2.log`](logs/recovery_e2e_repeat2.log) |
| `replica_app_test --gtest_repeat=2` | 2×14 passed / 0 failed | [`replica_app_test_repeat2.log`](logs/replica_app_test_repeat2.log) |

## 说明

- 所有动态证据来自 WSL Linux 的 `build-linux`（Ninja/RelWithDebInfo），单次构建后运行；
- 64 个 target = `scripts/linux/ci.sh` 的 `TARGETS` 全量（63 个既有 + 新增 `recovery_e2e_test`）；
  这只覆盖**常规构建 + 单测 + 静态门禁**，不含 sanitizer/Valgrind/覆盖率/压测/P4/P5/P6 动态 e2e 等长时阶段；
- `ChildAckedWritesThenExit` 是 CrashHarness 的 harness-only 子进程工作负载：父用例以
  `--gtest_filter=RecoveryE2ETest.ChildAckedWritesThenExit` fork+exec 时真正执行并在 ACK 后
  `_Exit(9)` 真崩；单独运行整包时按设计 `GTEST_SKIP`（不产生假绿）；
- `PitrRestoreToTargetIndexThenQueryAndTerm` 需要真实 `bustub-pitr`：CI 在单测阶段前构建并
  通过 `BUSTUB_PITR_BIN` 传入；本地缺失时明确 `GTEST_SKIP`。

生成时间：2026-11-29 22:26:10（Asia/Shanghai）
