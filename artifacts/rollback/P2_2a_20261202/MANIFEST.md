# P2-2a 回滚基线 MANIFEST — `artifacts/rollback/P2_2a_20261202`

> **文档性质**：回滚基线说明（文件清单 + 校验 + 恢复手册），不是设计方案。
> **用途**：可读性 **P2（49c §3，方案 A2）P2-2a**「`/readyz` 的 friend 探针收敛到独立
> `replica_probe.h/.cpp`」的回滚点。本目录保存动手前 **16 个文件的逐字节只读副本**、
> `SHA256SUMS` / `FILELIST.tsv`、逐文件 diff（`_meta/diffs/`）与回滚脚本。
> **上游依据**：[`docs/整合/_drafts/49c_readability_p2.md`](../../../docs/整合/_drafts/49c_readability_p2.md) §3（方案 A2）。
> **边界**：P2-2a 只做「friend 探针收口」——新建 `replica_probe.h/.cpp`（`friend class ReplicaProbe`）、
> `readiness.h/.cpp` 退回纯判定、`tcp_transport.h` 私有段 friend 换成类并去掉 `readiness.h` 依赖、
> 调用点改 include、`src/replication/CMakeLists.txt` 加源、`replica_app_test.cpp` 加 1 例探针用例；
> **不新增 `ReplicaServer` 公有声明（61 兼容 API 不变）、不改行为、不做 P2-3/P2-4**。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P2_2a_20261202` |
| 对应阶段 | P2（49c）**A2 friend 探针收敛**（2026-12-02，Asia/Shanghai） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/P2_2a_20261202/` |
| 覆盖文件数 | **16 个**（6 个实际改动 + 10 个基线冻结面，见 §2） |
| 校验结果 | 副本自校验 **16/16 OK**（在基线根执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留 mtime |
| 版本控制 | 本仓库**无 `.git`**（`git rev-parse` 报 not a git repository），回滚完全依赖本目录副本 |
| 目录约定 | `files/` 镜像仓库相对路径，恢复时按相同相对路径拷回仓库根 |
| 本批新建文件 | `src/include/replication/replica_probe.h`、`src/replication/replica_probe.cpp`（基线中不存在；回滚脚本会删除） |

## 2. 覆盖文件（16）

### 2.1 本批实际改动的 6 个文件

| # | 文件 | 改动前 | 改动后 | 说明 |
|---|---|---|---|---|
| 1 | `src/include/replication/tcp_transport.h` | 641 行 / 29977 B | 641 行 / 30000 B | 删 `#include "replication/readiness.h"`；加 `class ReplicaProbe;` 前向声明；私有段 `friend auto ProbeReplicaServer(...)` → `friend class ReplicaProbe;`；include 按 clang-format 排序微调（`raft_transport.h` 与 `raft_types.h` 换位）。**公有段逐字不变** |
| 2 | `src/include/replication/readiness.h` | 96 行 / 4753 B | 73 行 / 3785 B | 删 `ReplicaProbeResult` / `ProbeReplicaServer` / `class ReplicaServer;`；头注释去掉 probe 描述（保留判定契约） |
| 3 | `src/replication/readiness.cpp` | 74 行 / 2143 B | 64 行 / 2019 B | 删 probe 实现与 `#include "replication/tcp_transport.h"`（+ 未用的 `<utility>`）；保留 `ReadinessReasonName` / `EvaluateReadiness` |
| 4 | `src/bustub_replica/replica_readiness.cpp` | 62 行 / 2465 B | 62 行 / 2465 B | include 由 `tcp_transport.h` 换成 `replica_probe.h`（调用点 `ProbeReplicaServer` 零改动） |
| 5 | `src/replication/CMakeLists.txt` | 135 行 / 6493 B | 138 行 / 6682 B | `bustub_replication` 对象列表加 `replica_probe.cpp`（readiness.cpp 旁） |
| 6 | `test/replica/replica_app_test.cpp` | 1021 行 / 42704 B | 1051 行 / 44071 B | 补 include `replication/replica_probe.h`；加 1 例 `ReplicaProbeReportsLeaderAndStarted` |

> 逐文件 diff（`diff -u`，改动前副本 vs 当前）见 `_meta/diffs/`；新增两文件的完整内容见
> `artifacts/ci/p2_2a_20261202/after/` 的变更清单与 `_meta/diffs/` 旁注（新增文件无旧副本）。

### 2.2 基线冻结面（本批**未改**，逐字节相同）

| # | 文件 | 说明 |
|---|---|---|
| 7 | `src/include/bustub_replica/replica_readiness.h` | App 级装配声明（本批未改） |
| 8 | `src/replication/tcp_transport.cpp` | Facade 实现（friend 声明在头，TU 无需改） |
| 9 | `src/replication/replica_server.cpp` | ReplicaServer 装配/生命周期（未改） |
| 10 | `src/replication/replica_server_serve.cpp` | ReplicaServer 入站 RPC（未改） |
| 11 | `src/replication/replica_server_internal.h` | 线程归属标记内部头（未改） |
| 12 | `src/CMakeLists.txt` | 复制层源列表总装（新源进 `bustub_replication` 对象库，本文件不用改） |
| 13 | `src/bustub_replica/CMakeLists.txt` | 副本层对象库（未改） |
| 14 | `test/CMakeLists.txt` | 测试 target 由 glob 发现，集合不变（未改） |
| 15 | `CMakeLists.txt` | 根 CMake（B1 冻结；lint `GLOB_RECURSE` 自动纳入新头，未改） |
| 16 | `scripts/linux/format_baseline.txt` | format ratchet 基线（未改；clean 条目按内容每次真检，新文件按"基线外新增"检查） |

> §2.2 的 10 个文件 `diff -u` 均为空（见 §4 的自证命令）。

## 3. 校验与恢复

```bash
# 校验基线副本（在基线根执行）
cd artifacts/rollback/P2_2a_20261202 && sha256sum -c SHA256SUMS   # 16/16 OK

# 一键回滚（还原 16 文件 + 删除本批新建的 replica_probe.{h,cpp} + 还原后复核 sha256）
bash artifacts/rollback/P2_2a_20261202/_meta/rollback.sh --yes
```

回滚后再跑一次静态门禁复核：

```bash
bash scripts/linux/verify_dir1.sh --static-only
bash scripts/linux/verify_phase6.sh --static-only
cmake --build build-linux -j"$(nproc)" --target replicationd raftctl bustub-replica
```

## 4. 本批证据目录

- 构建日志：`artifacts/ci/p2_2a_20261202/after/build.log`
- 测试日志：`artifacts/ci/p2_2a_20261202/after/{replica_app_test,replication_protocol_test,recovery_e2e_test,metrics_test}.log`
- 门禁日志：`artifacts/ci/p2_2a_20261202/after/{dir1_static,phase6_static,format_files_7,format_full,format_full_redlist.txt,layers}.log`
- Windows 编译：`artifacts/ci/p2_2a_20261202/after/win_bustub_replication.log` + `win_bustub_replication_rerun.log`
- 自证：`artifacts/ci/p2_2a_20261202/proof/proof_report.txt`（A 文件白名单 / B friend 面 / C 依赖方向 / D 61 API / E 产物 / F 测试门禁）
- 结论：`artifacts/rollback/P2_2a_20261202/REPORT.md`
