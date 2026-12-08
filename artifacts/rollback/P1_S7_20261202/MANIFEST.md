# P1-S7 备份与回滚 MANIFEST — raft 快照拆分（49b §3.9）

> 阶段：**P1（49b 可读性 P1）S7：raft 快照**
> 日期：2026-12-02
> 状态：见 [`REPORT.md`](REPORT.md)（构建 / 测试 / 等价性 / 静态门禁 / Windows 编译）
> 备份对象：**P1-S7 动手前**（= P1-S6 after）工作区的 3 个文件。

## 1. 备份基线（before = P1-S6 after 工作区）

| # | 文件 | 行数 | bytes | tokens | sha256 | 说明 |
|---|---|---:|---:|---:|---|---|
| 1 | `files/src/replication/raft_node.cpp` | 610 | 25589 | 3496 | `350ba24694eda833d8af42b6305f4d8c7cddb86cbbcf928478d18e37f185a834` | S7 从中删 3 段（308-386 / 399-414 / 420-509，共 185 行） |
| 2 | `files/src/replication/CMakeLists.txt` | 120 | 5771 | — | `ebc67e510dd7dca80bc71b97e98c4557ce736165b7d1d3d25a0fa61e2142414d` | S7 +3 行（2 注释 + 1 源）→ 123 行 |
| 3 | `files/src/include/replication/raft_node.h` | 889 | 50003 | 1943 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e` | **冻结：S7 零 diff** |

校验：`cd artifacts/rollback/P1_S7_20261202 && sha256sum -c SHA256SUMS`（3/3 OK）。

## 2. 本步产物（after）

| 文件 | 行数 | bytes | tokens | sha256 | 变化 |
|---|---:|---:|---:|---|---|
| `src/replication/raft_node.cpp` | **425** | 16775 | 2464 | `32483bd0c199ba078f2b95882547650e5036b4cb5b0327f39492885fcc3a589b` | **−185 行 / +0 行**（3 段纯删除，0 改写） |
| `src/replication/raft_snapshot.cpp`（新） | 227 | 10648 | 1087 | `7e1e22b84d7c4f26ed76519c1e971553aa2582b3e55a0ed9ceb35b07d212cbcb` | 11 个定义逐字搬入（函数体 174 行 / 1032 tokens）+ 脚手架 43 行 |
| `src/replication/CMakeLists.txt` | 123 | 5983 | — | `20cfa1e80486bc6858e6366e3a1e921412821bc3ebd65396e7418419c4e661f7` | +3 行（2 注释 + `raft_snapshot.cpp`） |
| `src/include/replication/raft_node.h` | 889 | 50003 | 1943 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e` | **零 diff**（61 条兼容 API 门禁自动过） |
| `src/replication/raft_node_internal.h` | 44 | — | — | `44d21521f8c73c4ee2acc616d392f0e5c0120648fd2508f89d70d8be18369233` | 未改（`InvokeTestHook` 模板 S4 已在此；S7 无需新增共享声明） |

## 3. 回滚

回滚目标 = **P1-S6 after 状态**（3 文件还原 + 删除 S7 新增的 `raft_snapshot.cpp`）。

```bash
# dry-run（只打印动作 + 校验备份）
bash artifacts/rollback/P1_S7_20261202/_meta/rollback.sh
# 执行回滚（还原 3 文件 + 删除 1 个 S7 新文件）
bash artifacts/rollback/P1_S7_20261202/_meta/rollback.sh --yes
# 回滚后重建 + 复验
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica
cmake --build build-linux -j16 --target chunked_snapshot_test snapshot_atomicity_test \
  install_atomicity_test recovery_determinism_test crash_points_test
```

回滚判据：3 个文件 sha256 回到 §1 的 before 值，`raft_snapshot.cpp` 不存在；
`raft_node.h` 本步从未写入，因此回滚不依赖它（但仍按基线一并还原，防止外部误改）。

## 4. 证据目录（`_meta/`）

| 路径 | 内容 |
|---|---|
| `apply_s7_split.py` + `apply_s7_split.log` | 机械拆分脚本（固定行号截取 + 自检 35 项）与执行日志 |
| `analyze_blocks.py` | 只读结构分析（70 个定义 / 段横幅 / 行号边界） |
| `s7_equiv.py` + `evidence/s7_equiv.log` | 等价性证明（144 项 PASS：逐字节 / 逐 token / 锁 token / 调用点 / token 账 / 边界） |
| `collect_state.py` + `evidence/state_before.txt` / `state_after.txt` / `token_accounting.txt` | 行数 / bytes / token / sha256 汇总 |
| `moved_functions.tsv`（`evidence/`） | 11 个定义 before → after 行号 / token / bytes 映射 |
| `raft_node.diff` / `cmake.diff` / `raft_node_h.diff` | 改动 diff（`raft_node.h` diff 为 0 字节 = 零改动） |
| `after_files.sha256` | after 4 文件哈希 |
| `run_tests_linux.sh` + `evidence/run_*_linux.log` + `run_tests_summary.txt` | WSL 测试日志（9 次运行：8 target + I 过滤器 + 全量） |
| `evidence/build_linux.log` / `build_linux_tests.log` | WSL 构建日志（RC=0，`raft_snapshot.cpp.o` / `raft_node.cpp.o` 实际重编） |
| `evidence/run_tsan_*.log` / `run_tsan_summary.txt` / `evidence/build_tsan.log` | TSan 2 target ×5 轮证据（0 告警） |
| `evidence/verify_dir1_static_after.log` / `verify_phase6_static_after.log` / `check_layers.log` / `lint_docs.log` / `format_files.log` / `format_ratchet_full.log` | 4 个静态门禁 + clang-format 日志（before 日志 = S6 after 原样复制，`static_gates_vs_s6_compare.txt` 证明输出逐字节相同） |
| `evidence/build_windows_bustub_replication.log` | Windows MinGW `bustub_replication` 编译日志（RC=0） |
| `evidence/env.txt` | 平台/工具链版本 |

## 5. 本步边界

- **只做 S7**：未做 S8（CMake 分组整理 / format 收尾）与 S9（文档/脚本联动 + 全量 CI）；`ci.sh`、`verify_dir1.sh`、测试、其他冻结文件均未改。
- `raft_node.h`、`raft_node_internal.h`、`raft_replication.cpp`、`raft_read.cpp`、`raft_election.cpp`、`raft_recovery.cpp`、`raft_apply.cpp` 等 S1–S6 产物哈希全部不变（`s7_equiv.py` E1e 逐项校验）。
- `raft_node.cpp` 是本步唯一改动的既有源文件，且 diff 严格等于 3 段删除；快照相关访问器（`Latch` / `ApplyLatch` / `ApplyMutex` / `ClusterSize` / `PersistErrors` / `MetricRefs` …）按 49b §2.3 留在原文件。
