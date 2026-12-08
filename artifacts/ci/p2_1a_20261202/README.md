# P2-1a 证据目录（2026-12-02）

P2-1a（49c §2，方案 B1）的构建/测试/门禁/CI 原始日志与专项自证。结论与改动清单见
[`../../rollback/P2_1a_20261202/REPORT.md`](../../rollback/P2_1a_20261202/REPORT.md)，
回滚基线见 [`../../rollback/P2_1a_20261202/MANIFEST.md`](../../rollback/P2_1a_20261202/MANIFEST.md)。

## after/（改动后）

| 文件 | 内容 |
|---|---|
| `build.log` | `cmake --build build-linux --target replicationd raftctl bustub-replica + 5 测试` → 30/30，rc=0，1m56s |
| `term_vote_lease_safety_test.log` | 14/14 PASS |
| `crash_points_test.log` | 34 ran：33 PASS + 1 SKIP（`ChildCrashWorkload` 子进程专用）；28 个点用例 28/28 OK，0 FAILED |
| `recovery_determinism_test.log` | 7/7 PASS |
| `query_read_index_test.log` | 4/4 PASS |
| `replication_protocol_test.log` | 10/10 PASS |
| `tests_summary_accurate.txt` | 上面 5 个 target 的精确计数汇总 |
| `dir1_static.log` | `verify_dir1.sh --static-only` → RESULT: PASS（checks: PASS=6 FAIL=0） |
| `phase6_static.log` | `verify_phase6.sh --static-only` → PASS（9 PASS / 0 FAIL） |
| `format_files_4.log` | 本批 4 个 C/C++ 文件 `format_check.sh --files` → PASS |
| `format_full.log` / `format_full_redlist.txt` | ratchet 全 scope → rc=1，既有红 10 个（非本批引入） |
| `gates_summary.txt` | 上四项门禁一行式汇总 |
| `ci_quick.log` | `ci.sh --quick` 全日志：仅 format 阶段既有红，其余 11 行 ok；build/unit tests/crash matrix gate 等全 ok |

## proof/（专项自证）

| 文件 | 内容 |
|---|---|
| `proof_report.txt` | A 平凡拷贝（独立 TU static_assert + 运行）/ B `std::function` 测试钩子=0 / C 28 崩溃点全绿 / D 新头规模与 `RaftDeps` 收缩 → **PROOF RESULT: PASS** |
| `crash_points_ok_list.txt` | `crash_points_test` 运行后 OK 的 28 个崩溃点用例名单 |
| `format_redlist_compare.txt` | 改动前/后 format 红名单对比 + 改动前 3 文件 clean 的双向证明 |

## _scripts/（可复跑脚本）

| 文件 | 作用 |
|---|---|
| `build_targets.sh` | 构建 `replicationd raftctl bustub-replica` + 本批 5 个测试 |
| `run_tests.sh` | 串行跑 5 个测试并生成 `after/tests_summary.txt` |
| `run_gates.sh` | dir1/phase6 静态门禁 + `format_check.sh --files`(4 文件) + 全 scope format 记录 |
| `format_changed.sh` | 固定版本 clang-format 19.1.5 对 4 个改动文件 dry-run/`-i` |
| `proof_gate.sh` / `proof_trivially_copyable.cpp` | P2-1a 专项自证（平凡拷贝 / std::function=0 / 28 点 / 新头规模） |
| `update_test_monotonic_hook.py` | 测试装配 lambda→static thunk+ctx 的一次性变更脚本（CRLF 保持） |

