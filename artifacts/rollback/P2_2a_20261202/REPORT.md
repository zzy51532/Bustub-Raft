# P2-2a 完成报告：`/readyz` friend 探针收敛到 `replica_probe.{h,cpp}`（2026-12-02）

> **任务**：可读性 P2（[`49c`](../../../docs/整合/_drafts/49c_readability_p2.md) §3）**P2-2a / 方案 A2**——
> 把 `/readyz` 的 friend 探针从 `readiness.*` / `tcp_transport.h` 私有段收进独立
> `src/include/replication/replica_probe.h` + `src/replication/replica_probe.cpp`，
> `ReplicaServer` 私有 friend 面从「1 个自由函数」收敛为「1 个 friend class」；
> **不新增 `ReplicaServer` 公有声明、61 兼容 API 逐字不变**。
> **边界**：不做 P2-2b（public probe + 61 API re-baseline）、不做 P2-3/P2-4。
> **回滚点**：[`artifacts/rollback/P2_2a_20261202/`](MANIFEST.md)（16 文件副本，`sha256sum -c` 16/16 OK）。

---

## 1. 结论（一句话）

P2-2a 已完成：新增 `replica_probe.h`（49 行：`ReplicaProbeResult` + `class ReplicaProbe` +
兼容自由函数 `ProbeReplicaServer`）与 `replica_probe.cpp`（34 行：`ReplicaProbe::Collect()`
读 `raft_node_.InstallFenced()/RaftStarted()` + `LeaderId()>=0`），`tcp_transport.h` 只留
`friend class ReplicaProbe;` 且**不再 include** `readiness.h`；`readiness.h/.cpp` 退回纯判定
（`readiness.cpp` 只剩 1 个 include、**不再 include** `tcp_transport.h`）；`replica_readiness.cpp`
改 include `replica_probe.h`（调用点零改动）；`src/replication/CMakeLists.txt` 加源；
`replica_app_test.cpp` 加 1 例 `ReplicaProbeReportsLeaderAndStarted`。
**Linux 构建 0 error/0 warning、4 个指定测试 33 PASS + 1 设计内 SKIP、0 FAILED；`verify_dir1.sh
--static-only` S4/S6 全 PASS（61 API 逐字不变）、`verify_phase6.sh --static-only` PASS；
Windows `bustub_replication` 目标 0 error 编译通过。**

## 2. 改动清单（6 改 2 新）

| # | 文件 | 改动 | 行数/哈希变化 |
|---|---|---|---|
| 1 | `src/include/replication/replica_probe.h` | **新建**：`ReplicaProbeResult`（3 个 bool）+ `class ReplicaProbe`（`explicit ReplicaProbe(ReplicaServer&)` + `Collect()`）+ 兼容入口 `ProbeReplicaServer(ReplicaServer&)`；头注释写明 friend/生命周期/不增公有 API | 0 → 49 行 / 2279 B；sha `bbdd1ae1…` |
| 2 | `src/replication/replica_probe.cpp` | **新建**：`ReplicaProbe::Collect()`（`fenced`/`raft_started`/`has_leader` 三行只读）+ `ProbeReplicaServer` 一行转发；**唯一**为了探针而 include `tcp_transport.h` 的 TU | 0 → 34 行 / 1335 B；sha `f95c5381…` |
| 3 | `src/include/replication/tcp_transport.h` | 删 `#include "replication/readiness.h"`（含 P0-5 include 注释）；加 `class ReplicaProbe;` 前向声明；私有段 `friend auto ProbeReplicaServer(...)` → `friend class ReplicaProbe;`；include 顺序按 clang-format 微调（`raft_transport.h`/`raft_types.h` 换位）。**公有段逐字不变** | 641 行 / 29977 → 30000 B；sha `f6dd44df…` → `0f8a9133…` |
| 4 | `src/include/replication/readiness.h` | 删 `ReplicaProbeResult` / `ProbeReplicaServer` / `class ReplicaServer;` 与对应注释；头注释去掉 probe 描述（判定契约/四输入/优先级逐字保留） | 96 → 73 行；sha `365c5acc…` → `8ee65841…` |
| 5 | `src/replication/readiness.cpp` | 删 probe 实现、`#include "replication/tcp_transport.h"` 与未用 `<utility>`；只剩 `ReadinessReasonName` / `EvaluateReadiness` | 74 → 64 行；sha `6a7137f3…` → `a03209d0…` |
| 6 | `src/bustub_replica/replica_readiness.cpp` | include 由 `tcp_transport.h` 换成 `replica_probe.h`（`replication::ProbeReplicaServer(app.Server())` 调用点零改动） | 62 行 / 2465 B 不变；sha `08ac4f6a…` → `8b2e0937…` |
| 7 | `src/replication/CMakeLists.txt` | `bustub_replication` 对象列表在 `readiness.cpp` 后加 `replica_probe.cpp`（含 2 行注释） | 135 → 138 行；sha `c01b34c4…` → `c704cb8c…` |
| 8 | `test/replica/replica_app_test.cpp` | 补 include `replication/replica_probe.h`；新增 `ReplicaProbeReportsLeaderAndStarted`（启动单节点 → 探针 `fenced=false/raft_started=true/has_leader=true`；`ReplicaProbe` 类入口与自由函数结果逐项相等） | 1021 → 1051 行；sha `347fa3a5…` → `387b50db…` |

**基线冻结面（逐字节相同，`diff` 为空）**：`src/include/bustub_replica/replica_readiness.h`、
`src/replication/tcp_transport.cpp`、`src/replication/replica_server.cpp`、
`src/replication/replica_server_serve.cpp`、`src/replication/replica_server_internal.h`、
`src/CMakeLists.txt`、`src/bustub_replica/CMakeLists.txt`、`test/CMakeLists.txt`、根 `CMakeLists.txt`、
`scripts/linux/format_baseline.txt`。

## 3. 方案 A2 步骤对照（49c §3.3）

| 步骤 | 落地 |
|---|---|
| 1. 新建 `replica_probe.h/.cpp`，`friend class ReplicaProbe` | ✅ `ReplicaProbe::Collect()` 在独立 TU 读三个只读信号；`ReplicaServer` 私有段 `friend class ReplicaProbe;` |
| 2. 删除/收敛原 friend 函数声明，不改 public 段 | ✅ `grep 'friend auto'` = 0；`grep 'friend class'` = 1；S4c/A3 公有声明逐字等于 `public_api_61.txt`（65/61） |
| 3. 更新调用点 | ✅ `replica_readiness.cpp` 改 include；`ProbeReplicaServer` 兼容入口保留（方案 A2 明确"现调用方零改动"）；`readiness.cpp` 不再 include Facade 头 |
| 4. CMake 加源 | ✅ `bustub_replication` 对象列表 +1；Linux/Windows 均生成 `replica_probe.cpp.o/.obj` |
| 5. 构建 + readiness/app/protocol 测试 | ✅ Linux：`replicationd raftctl bustub-replica` + `replica_app_test`/`replication_protocol_test`（另加 `recovery_e2e_test`/`metrics_test`）；新用例 PASS |
| 6. 静态门禁 | ✅ `verify_dir1.sh --static-only`：S4b/S4c、S6 全 PASS（PASS=6/FAIL=0）；`verify_phase6.sh --static-only`：A2/A3 PASS（4 checks） |
| 7. 逐文件 diff 核对 | ✅ 16 个备份文件 6 DIFF（预期）+ 10 SAME；新增仅 2 个文件；`src/test` 内"08:55 后修改"= 本批 8 文件 + 并行任务 P2-5a 的 `scripts/*`（无重叠） |
| 8. Windows `bustub_replication` 编译 | ✅ `cmake --build build --target bustub_replication` → 15 步 0 error/0 warning；复跑 `ninja: no work to do` |

**行为等价论证**：`ReplicaProbe::Collect()` 的函数体与原 `ProbeReplicaServer` 逐字等价
（`server_.raft_node_.InstallFenced()` / `RaftStarted()` / `server_.LeaderId() >= 0`），
只是把声明搬进 probe 头、把定义搬进 probe TU；`ProbeReplicaServer` 仍保留为一行转发，
因此 `/readyz` 两入口（Builder owned-runtime / `tools/replicationd`）的判定输入与优先级不变，
生命周期契约（server 存活期间才可调用）随注释一起搬移。

## 4. 验证证据（WSL2 Ubuntu / RelWithDebInfo / build-linux；Windows MinGW 13.2 + CMake 3.31.6 + Ninja）

### 4.1 构建

```
cmake --build build-linux -j$(nproc) --target replicationd raftctl bustub-replica \
  replica_app_test replication_protocol_test recovery_e2e_test metrics_test
→ [1/23]…[22/23] 22 个可见编译/链接步，rc=0，139.7s，error=0 warning=0
日志：artifacts/ci/p2_2a_20261202/after/build.log
```

### 4.2 测试（0 FAILED）

| target | ran | PASSED | SKIPPED | FAILED |
|---|---|---|---|---|
| `replica_app_test`（含新 `ReplicaProbeReportsLeaderAndStarted`，244 ms PASS） | 15 | 15 | 0 | 0 |
| `replication_protocol_test` | 10 | 10 | 0 | 0 |
| `recovery_e2e_test` | 6 | 5 | 1（`ChildAckedWritesThenExit`=fork 子进程专用，父进程侧设计内 SKIP） | 0 |
| `metrics_test` | 3 | 3 | 0 | 0 |

日志：`artifacts/ci/p2_2a_20261202/after/<target>.log`；新用例结果为
`[ OK ] ReplicaAppTest.ReplicaProbeReportsLeaderAndStarted (244 ms)`。

### 4.3 静态门禁 / format / layer

| 命令 | 结果 |
|---|---|
| `bash scripts/linux/verify_dir1.sh --static-only` | **PASS**（checks: PASS=6 FAIL=0；S4b/S4c 65 条=61 兼容 API 逐字不变；S6 /readyz 统一 PASS） |
| `bash scripts/linux/verify_phase6.sh --static-only` | **PASS**（static only 4 checks；A2/A3 65/61 逐字 PASS） |
| `bash scripts/linux/format_check.sh --files <本批 7 文件>` | **PASS**（7/7 符合 clang-format 19.1.5） |
| `bash scripts/linux/format_check.sh`（ratchet 全 scope） | rc=1，**既有红 4 个**（`archive_coordinator.h` / `replica_app.h` / `replica_archive_service.h` / `replica_builder.h`，mtime 均 2026-11-30，非本批改动面；P2-5b 范围），本批文件**不在红名单** |
| `bash scripts/linux/check_layers.sh` | **ok**（`core 不依赖 test harness；下层不依赖 bustub_replica/*`） |

### 4.4 Windows `bustub_replication` 编译

```
cmake --build build -j 16 --target bustub_replication
→ [1/15]…[14/15] 15 步，exit 0，error=0 warning=0；含
  [1/15] readiness.cpp.obj  [2/15] replica_probe.cpp.obj  …  [14/15] replica_server.cpp.obj
→ 复跑：ninja: no work to do.
产物：build/src/replication/CMakeFiles/bustub_replication.dir/replica_probe.cpp.obj（40 个 obj 齐全）
日志：artifacts/ci/p2_2a_20261202/after/win_bustub_replication{,_rerun}.log
```

> 注：构建目录 `build/` 因 `src/replication/CMakeLists.txt` 变更自动重跑 CMake
> （`Re-running CMake...`），`build.ninja` 已对应当前树；这是 Windows 编译验证的必然副作用。

### 4.5 P2-2a 专项自证（`artifacts/ci/p2_2a_20261202/proof/proof_report.txt`）

- **A. 文件白名单**：16 个备份文件 6 DIFF（=预期改动）+ 10 SAME（冻结）；新增仅
  `replica_probe.h/.cpp` 2 个；08:55 后 `src/test/tools/scripts/docs` 变更扫描 = 本批 8 文件 +
  并行任务 P2-5a 的 4 个 `scripts/*` 文件（写入面不重叠，见 proof A 段）。
- **B. friend 面收敛**：`tcp_transport.h` 中 `friend class` = 1 行（379）、`friend auto` = 0、
  `ProbeReplicaServer|ReplicaProbeResult` = 0、`readiness.h` = 0；`readiness.cpp` 中
  `#include "replication/tcp_transport.h"` = 0；全仓 `ProbeReplicaServer` 只剩 probe 头/cpp +
  1 个生产调用点 + 1 个测试。
- **C. 依赖方向**：`readiness.cpp` 只 include `replication/readiness.h`；`replica_probe.cpp`
  include probe 头 + `tcp_transport.h`；`replica_readiness.cpp` include `replica_probe.h` 且
  不再 include `tcp_transport.h` → 「probe → transport」单向，纯判定层不再反向依赖 Facade。
- **D. 61 API**：dir1 S4b/S4c 与 phase6 A2/A3 四条 PASS 行（65 条公有声明 / 61 兼容 API 逐字）；
  另按 S4 同一截取规则（`class ReplicaServer {` → `\n private:`）对备份副本 vs 当前做逐字节对比：
  **9185 → 9185 字节，`PUBLIC_SECTION_IDENTICAL: True`**（本批只改 private 段与 include）。
- **E. 产物**：Linux `replica_probe.cpp.o`、Windows `replica_probe.cpp.obj` 均在。
- **F. 测试/门禁**：见 §4.2/§4.3 摘要。

## 5. 未做 / 已知边界

- **不做 P2-2b**：未把探针改成 `ReplicaServer::ProbeReadiness()` 公有方法、未 re-baseline
  61 API（需作者批准，49c §3.4）；
- **不做 P2-3（统一错误类型）/ P2-4（legacy）**（lead 明确边界）；
- **兼容自由函数 `ProbeReplicaServer` 保留**在 `replica_probe.h`：方案 A2 明文要求
  （"现调用方零改动"），它不属于 `ReplicaServer` 公有 API，不影响 61 API 冻结；
- **文档**：49c §3.3 的文档回填项写的是"若列出 readiness 文件/probe 位置"；已逐一核对
  `docs/整合/{34,37,41}` 均未逐字列 probe 位置（docs/38 是 P0-5 历史完成报告快照，不改写历史），
  故本批**无文档改动**；`docs/整合/_drafts/49c` 的完成回填留给 lead 收口；
- **format 既有红 4 个不修**（P2-5b 范围；mtime 11-30 早于本批，且不在本批 7 文件内）；
- **未跑 `ci.sh --quick` 全量**（lead 未要求；静态门禁 + 指定测试 + Windows 编译已覆盖本包验收）。

## 6. 回滚

```bash
bash artifacts/rollback/P2_2a_20261202/_meta/rollback.sh --yes
```

还原 16 个基线文件、删除本批新建的 `src/include/replication/replica_probe.{h,cpp}`，并复核
sha256（16/16）。回滚后建议复跑 §4.3 两条静态门禁 + 重建 target 复核。

## 7. 证据索引

| 类别 | 路径 |
|---|---|
| 回滚基线 | `artifacts/rollback/P2_2a_20261202/`（`MANIFEST.md` / `SHA256SUMS` / `FILELIST.tsv` / `_meta/diffs/` / `_meta/rollback.sh`） |
| 构建日志 | `artifacts/ci/p2_2a_20261202/after/build.log` |
| 测试日志 | `artifacts/ci/p2_2a_20261202/after/{replica_app_test,replication_protocol_test,recovery_e2e_test,metrics_test}.log` |
| 门禁日志 | `artifacts/ci/p2_2a_20261202/after/{dir1_static,phase6_static,format_files_7,format_full,format_full_redlist.txt,layers}.log` |
| Windows | `artifacts/ci/p2_2a_20261202/after/win_bustub_replication{,_rerun}.log` |
| 专项自证 | `artifacts/ci/p2_2a_20261202/proof/proof_report.txt`（+ `make_proof_report.sh`） |
| 改动前对照 | `artifacts/rollback/P2_2a_20261202/_meta/diffs/*.diff`（10 个冻结文件 diff 为空） |
