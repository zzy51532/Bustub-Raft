# P1-S6 备份与回滚 MANIFEST — raft 复制 / 写路径 + 读路径拆分（49b §3.8）

> 阶段：**P1（49b 可读性 P1）S6：raft 复制 + 读路径**
> 日期：2026-12-02
> 状态：**PASS**（构建 / 14 target 125 用例 / 等价性 110 项 / 静态门禁全绿 / Windows 编译通过）
> 详细结果见 [`REPORT.md`](REPORT.md)。

## 1. 备份基线（before = P1-S5 after 工作区）

| 文件 | 行数 | bytes | sha256 |
|---|---:|---:|---|
| `files/src/replication/raft_node.cpp` | 1272 | 58117 | `91bae30d81a58eb5bf6dad23b337f6821f66df72e4c5e1586705cdfae7b9ee37` |
| `files/src/replication/CMakeLists.txt` | 116 | 5524 | `49d1e5386d6f6b0fb412930afe46e7f423e0e1d2503d2267b9df231628cfe30e` |
| `files/src/include/replication/raft_node.h` | 889 | 50003 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e`（冻结，零 diff） |

校验：`cd artifacts/rollback/P1_S6_20261202 && sha256sum -c SHA256SUMS`（3/3 OK）。

## 2. 本步产物（after）

| 文件 | 行数 | bytes | sha256 | 变化 |
|---|---:|---:|---|---|
| `src/replication/raft_node.cpp` | 610 | 25589 | `350ba24694eda833d8af42b6305f4d8c7cddb86cbbcf928478d18e37f185a834` | 只删 1 段 387-1048（662 行），零插入 |
| `src/replication/raft_replication.cpp`（新） | 550 | 26573 | `5a5a8aca9dff81469b8310527e7519959f31fb7b5af3a3e97785185372e41b3b` | 5 个定义：`MajorityIndexLocked` / `AdvanceCommitLocked` / `AppendEntries` / `ReplicateOnce` / `Propose` |
| `src/replication/raft_read.cpp`（新） | 190 | 8723 | `5c853143daa7c972611409bfd07927eef814ea4738e3923c7dce4e3545c528e3` | 1 个定义：`Query`（ReadIndex + lease 快路径） |
| `src/replication/CMakeLists.txt` | 120 | 5771 | `ebc67e510dd7dca80bc71b97e98c4557ce736165b7d1d3d25a0fa61e2142414d` | +4 行（2 注释 + 2 源） |
| `src/include/replication/raft_node.h` | 889 | 50003 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e` | **零 diff** |

## 3. 回滚

```bash
# dry-run（只打印动作 + 校验备份）
bash artifacts/rollback/P1_S6_20261202/_meta/rollback.sh
# 执行回滚（还原 3 文件 + 删除 2 个 S6 新文件）
bash artifacts/rollback/P1_S6_20261202/_meta/rollback.sh --yes
# 回滚后重建 + 复验
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  wal_ack_durability_test multi_node_test term_vote_lease_safety_test \
  replication_protocol_test crash_points_test query_read_index_test
```

回滚判据：3 个文件 sha256 回到 §1 的 before 值，`raft_replication.cpp` / `raft_read.cpp` 不存在；
`raft_node.h` 本步从未写入，因此回滚不依赖它（但仍按基线一并还原，防止外部误改）。

## 4. 证据目录

| 路径 | 内容 |
|---|---|
| `_meta/apply_s6_split.py` + `apply_s6_split.log` | 机械拆分脚本（逐字节截取 + 自检 34 项）与执行日志 |
| `_meta/s6_equiv.py` + `evidence/s6_equiv.log` | 等价性证明（110 项 PASS：逐字节 / 逐 token / 锁 token / 调用点守恒 / token 账） |
| `_meta/collect_state.py` + `evidence/state_before.txt` / `state_after.txt` / `token_accounting.txt` | 行数 / bytes / token / 哈希汇总 |
| `_meta/moved_functions.tsv` | 6 个定义 before → after 行号 / token / bytes 映射 |
| `_meta/raft_node.diff` / `cmake.diff` / `raft_node_h.diff` | 改动 diff（raft_node.h diff 为 0 字节 = 零改动） |
| `_meta/after_files.sha256` | after 5 文件哈希 |
| `evidence/build_linux.log` / `build_linux_tests.log` | WSL 构建日志（RC=0） |
| `evidence/run_*_linux.log` / `run_tests_summary.txt` | 14 个 target 测试日志（125 PASS / 2 SKIP / 0 FAIL） |
| `evidence/verify_dir1_static_after.log` / `verify_phase6_static_after.log` / `check_layers.log` / `lint_docs.log` / `format_files.log` / `format_ratchet_full.log` | 静态门禁日志 |
| `evidence/build_windows_bustub_replication.log` | Windows MinGW `bustub_replication` 编译日志（RC=0） |
| `evidence/build_tsan.log` / `run_tsan_*.log` | TSan 3 并发 target ×5 证据（49b §3.8） |
| `evidence/function_equivalence.tsv` | 逐函数等价明细（6 行，全部 bytes/tokens/locks equal） |

## 5. 本步边界

- **只做 S6**：未做 S7（`raft_snapshot.cpp` 不存在；`InstallSnapshot` 等 11 个快照定义仍在 `raft_node.cpp`）。
- 未改 `scripts/`、测试、`ci.sh`、其他 12 个冻结文件；`verify_dir1.sh` 本步无需重指。
- `raft_node.cpp` 610 行是 S6 中间态；S7 搬走快照约 170+ 行后回到 49b 的最终 ≤550 目标。
