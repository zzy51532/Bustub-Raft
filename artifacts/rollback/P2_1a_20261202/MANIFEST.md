# P2-1a 回滚基线 MANIFEST — `artifacts/rollback/P2_1a_20261202`

> **文档性质**：回滚基线说明（文件清单 + 校验 + 恢复手册），不是设计方案。
> **用途**：可读性 **P2（49c §2，方案 B1）P2-1a**「`RaftDeps::monotonic_now` 收进独立
> `RaftTestHooks`」的回滚点。本目录保存动手前 **11 个文件的逐字节只读副本**、
> `SHA256SUMS` / `FILELIST.tsv`、逐文件 diff（`_meta/diffs/`）与回滚脚本。
> **上游依据**：[`docs/整合/_drafts/49c_readability_p2.md`](../../../docs/整合/_drafts/49c_readability_p2.md) §2.2–§2.4（方案 B1）。
> **边界**：P2-1a 只做「测试注入面收口」——新建 `raft_test_hooks.h`、`raft_node.h` 删除
> `RaftTestHooks` 定义与 `std::function monotonic_now`、`MonotonicNow` 改读
> `deps_.test_hooks`、1 个测试改 static thunk+ctx；**不改行为、不改 CMake、不做 P2-1b/P2-2**。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P2_1a_20261202` |
| 对应阶段 | P2（49c）**B1 低风险结构 / P2-1a 测试钩子收口**（2026-12-02，Asia/Shanghai） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/P2_1a_20261202/` |
| 覆盖文件数 | **11 个**（5 个实际改动 + 5 个 CMake + `format_baseline.txt`，见 §2） |
| 校验结果 | 副本自校验 **11/11 OK**（在基线根执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留 mtime |
| 版本控制 | 本仓库**无 `.git`**（`git rev-parse` 报 not a git repository），回滚完全依赖本目录副本 |
| 目录约定 | `files/` 镜像仓库相对路径，恢复时按相同相对路径拷回仓库根 |
| 本批新建文件 | `src/include/replication/raft_test_hooks.h`（基线中不存在；回滚脚本会删除） |

## 2. 覆盖文件（11）

### 2.1 本批实际改动的 5 个文件

| # | 文件 | 改动前 | 改动后 | 说明 |
|---|---|---|---|---|
| 1 | `src/include/replication/raft_node.h` | 891 行 / 50009 B | 850 行 | 删 `RaftTestHooks` 定义 + 顶部映射注释 + `std::function monotonic_now`；include 新头；`test_hooks` 字段注释补一句 |
| 2 | `src/replication/raft_node.cpp` | 421 行 / 16556 B | 422 行 | `RaftNode::MonotonicNow` 改读 `deps_.test_hooks.monotonic_now(ctx)`，nullptr 回落 `steady_clock::now()` |
| 3 | `src/replication/raft_node_internal.h` | 44 行 / 1769 B | 44 行 | 注释 1 行：`raft_node.h 的 RaftTestHooks` → `raft_test_hooks.h 的 RaftTestHooks` |
| 4 | `test/replica/term_vote_lease_safety_test.cpp` | 874 行 / 40055 B | 886 行 | `deps_.monotonic_now = [this]{...}` → `deps_.test_hooks.monotonic_now = &NodeHarness::ClockThunk` + `monotonic_now_ctx = this`；文件 CRLF 行尾保持 |
| 5 | `docs/整合/34_崩溃矩阵与恢复语义.md` | 585 行 / 61961 B | 585 行 | §7/§10 探针位置与类型名：`RaftDeps::RaftTestHooks` → `RaftTestHooks`（`raft_test_hooks.h`），文件清单加新头 |

### 2.2 基线冻结面（本批**未改**，逐字节相同）

| # | 文件 | 说明 |
|---|---|---|
| 6 | `CMakeLists.txt` | 根 CMake（B1 冻结；新增头为 header-only，无需登记） |
| 7 | `src/CMakeLists.txt` | 复制层源列表（未改） |
| 8 | `src/replication/CMakeLists.txt` | 复制层对象库（未改） |
| 9 | `src/bustub_replica/CMakeLists.txt` | 副本层（未改） |
| 10 | `test/CMakeLists.txt` | 测试 target（未改；测试 target 名/集合不变） |
| 11 | `scripts/linux/format_baseline.txt` | format ratchet 基线（未改；`raft_node.h` 的 clean 条目按内容每次真检，本次仍 clean） |

> 逐文件 diff（`diff -u`，改动前副本 vs 当前）见 `_meta/diffs/`；§2.2 的 6 个文件 diff 为空。

## 3. 校验与恢复

```bash
# 校验基线副本（在基线根执行）
cd artifacts/rollback/P2_1a_20261202 && sha256sum -c SHA256SUMS   # 11/11 OK

# 一键回滚（还原 11 文件 + 删除本批新建的 raft_test_hooks.h + 还原后复核 sha256）
bash artifacts/rollback/P2_1a_20261202/_meta/rollback.sh --yes
```

回滚后再跑一次静态门禁复核：

```bash
bash scripts/linux/verify_dir1.sh --static-only
bash scripts/linux/verify_phase6.sh --static-only
cmake --build build-linux -j"$(nproc)" --target replicationd raftctl bustub-replica
```

## 4. 本批证据目录

- 构建日志：`artifacts/ci/p2_1a_20261202/after/build.log`
- 测试日志：`artifacts/ci/p2_1a_20261202/after/{term_vote_lease_safety,crash_points,recovery_determinism,query_read_index,replication_protocol}_test.log`
- 门禁日志：`artifacts/ci/p2_1a_20261202/after/{dir1_static,phase6_static,format_files_4,format_full}.log`
- 自证：`artifacts/ci/p2_1a_20261202/proof/proof_report.txt`（A 平凡拷贝 / B `std::function` 清零 / C 28 崩溃点 / D 新头规模）
- CI：`artifacts/ci/p2_1a_20261202/after/ci_quick.log`
- 结论：`artifacts/rollback/P2_1a_20261202/REPORT.md`
