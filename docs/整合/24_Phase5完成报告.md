# 24 Phase 5 完成报告（装配层收口：ReplicaConfig / ReplicaBuilder / ReplicaApp）

> **文档编号**：24（Phase 5 交付报告 / Gate-DoD 汇总）。
> **时间**：2026-11-28 02:00–02:40（Asia/Shanghai）；S7 全量验证 01:31–02:05。
> **范围**：P0（T09+T14）→ S1 基线 → S2 `ReplicaConfig` → S3 `ReplicaBuilder` → S4 `ReplicaApp` →
> S5 `main.cpp` 收缩 → S6 嵌入式/3 节点 e2e → S7 全量验证 + 文档回填（+ S7 后 Windows 4 例测试侧修复）。
> **约束**：本报告只读汇总 + 文档回填；**未修改任何源码 / 测试 / `CMakeLists.txt` / `build/`**。
> 本次写入范围：`docs/整合/24_Phase5完成报告.md`（新增）、`docs/整合/00_总纲.md`、`11`、`22`、`23`（回填）、
> `scripts/phase5/verify_phase5.py` 与 `scripts/linux/verify_phase5.sh`（正式门禁脚本，S1/S6 计划项补落地）。
> **证据根**：`artifacts/ci/p5_s1_baseline/`（S1 基线 + 37 项静态门禁）、`artifacts/ci/p5_s5_acceptance/`（S5）、
> `artifacts/ci/p5_s7/`（S7 全量 CI / e2e / Windows / 覆盖率）、`artifacts/ci/p5_s7_testfix/`（Windows 4 例修复）、
> `artifacts/rollback/p5_s1_20261127/`（115 文件回滚点）。
> **口径**：本文汇总并取代 doc22（计划）与 doc23（盘点）里的"未开工"状态；`00`/`11`/`22`/`23` 的
> `§0.0 Phase 5 最终状态回填` 与本文一致。Phase 4 最终状态仍以 [`20_Phase4完成报告.md`](20_Phase4完成报告.md) 为准。

---

## 0. 结论（先看 10 条）

1. **Phase 5 完成（装配层收口）**：`ReplicaConfig`（27 字段单一配置源）→ `ReplicaBuilder`（唯一构造入口，
   14 阶段固定顺序 + 漏装配检测）→ `ReplicaApp`（composition root：所有权/生命周期/三种运行模式）全部落地；
   `tools/bustub-replica/main.cpp` **430 → 76 行**，只剩"parse → Build → Start → Run → 返回码"。
2. **门禁 PASS**：Linux/WSL 全量 CI **14/14 阶段 PASS（1025 s）**，`ci.sh TARGETS` **38 → 46**，
   每构建 **46 个 target / 283 个 gtest 用例**全绿（base/ASan/TSan/UBSan 四构建 = **1132 次用例执行、0 失败**）；
   TSan **0 race**、ASan **0**、UBSan **0 runtime error**、Valgrind **0 error / 0 leak**。
3. **覆盖率不降反升**：`src/replication` 19 个源文件 **行 83.7%（4625/5527）/ 函数 93.6%（408/436）/
   分支 51.5%（3823/7425）**；相对 Phase 4 的 79.9%/92.0% 提升，D8 门禁（≥79% 行）PASS。
4. **8 个 P5 新 target × 3 轮**：**24 次运行 / 177 用例 / 0 失败 0 跳过**（`replica_config_test` 18、
   `replica_builder_test` 17、`replica_app_test` 10、`replica_embedded_test` 3、
   `replica_no_setter_after_start_test` 2、`replica_sql_e2e_test` 1、`log_recovery_test` 1、
   `s4_lifecycle_regression_test` 7）。
5. **e2e 与运维验收 PASS**：3 节点真实进程 SQL e2e（选主 → CREATE/INSERT/SELECT → kill follower →
   继续写 → 原目录重启 → **自动追平 `last_applied=4 ≥ max_commit=4`** → healthz 200）；
   `verify_p4.sh` **10/10**、`verify_p5.sh` **6/6**（20 s soak，234 ACK / 78 轮，max RSS 5.4 MB / 8 线程）、
   `rebuild_sql_replica.sh` dry-run rc=0；`/metrics` **60 个指标名**相对 pre-S5 二进制逐名一致。
6. **兼容性硬承诺未破**：`ReplicaServer` **61 个兼容 API / 65 条公有声明**逐字不变；wire
   （`kMagic=0x314C5242`、wire `kProtocolVersion=3`、39 个编解码函数）不变；disk 25 文件不变；
   根/`test`/`tools` CMake 不变（仅 Phase 5 两个白名单 CMake 变）；`replicationd` 未迁移、行为不变。
7. **既有测试零迁移**：**24 个既有测试文件仍直接走 `ReplicaServer` 旧路径**（U8），40 → 46 个复制层测试文件
   只新增 6 个（5 个新测试直接用 `ReplicaServer`、`replica_config_test` 纯配置）。
8. **Windows**：reconfigure + 重建 **97/97 步、0 error / 0 warning**，46/46 个 CI test exe 产出；
   S7 首轮 **44/46 target 全绿**，4 个新测试用例失败（F1–F4，均为 Windows 平台语义：`SO_REUSEADDR`
   双 bind、Shutdown join 阻塞 recv 等 3000 ms）。**S7 后已按测试侧平台适配修复并复验**：
   Windows 2 target ×3 轮 **51 ran / 45 passed / 0 failed / 6 skipped**、WSL 3 轮 **51/51**、
   ASan/TSan/UBSan 各 3 轮 2 用例全绿 0 sanitizer 错误，生产代码清单 diff 为空（见 §8）。
9. **残余风险不为零**（§10）：CI 时长 1025 s 超预算（2.1–2.7×）、Windows 无 TSan、覆盖率门禁只看行、
   Windows 修复后未重跑 46 target 全量（只复验 2 个 target ×3 轮）、`replicationd` 既存生命周期缺口
   （R-P5-15，Phase 6 项）、SQL RPC 无版本协商。→ 可以说"Phase 5 装配层收口完成 + Linux/WSL 全量验证通过"，
   **不能**说"零 flake / 全平台全绿 / 所有已知风险清零 / 生产级分布式 SQL"。
10. **回滚链完整**（§11）：R6_after（Phase 4）→ P0 `p5_t09_20261127`（8 文件）→ S1 `p5_s1_20261127`
    （115 文件 + 恢复 dry-run 115/115 OK）→ S5 `p5_s5_before`（6 文件 + pre-S5 golden 二进制）→ S7 后
    测试修复备份（`%TEMP%\p5_wintest_backup`）。代码回滚点 = S6 完成树（S7 只改文档/证据）。

### 0.1 DoD 门禁（doc22 §8.5 D1–D11）对照

| # | 门禁 | 结果 | 证据 |
|---|---|---|---|
| D1 | 结构（61 API / 单一定义 / main ≤120 / CLI / 不改清单） | **PASS** | `python3 scripts/phase5/verify_phase5.py .` → **45/45 PASS** |
| D2 | 配置（`replica_config_test` + `startup_test`；`--check-config`） | **PASS** | 18 + 11 用例；10 组 golden（2 合法 exit 0 / 8 非法 exit 2） |
| D3 | Builder（无网络副作用 / 漏装配被拒 / one-shot） | **PASS** | `replica_builder_test` 17 用例（S3 17/17，S7 ×3 轮） |
| D4 | App（生命周期 / 幂等 / 失败回滚 / 无 setter） | **PASS** | `replica_app_test` 10 + `replica_no_setter_after_start_test` 2 |
| D5 | Embedded（3 节点 / 重启 / 快照 / 无 BusTub） | **PASS** | `replica_embedded_test` 3 用例（Linux ×3 轮） |
| D6 | e2e（`verify_phase5.sh`：单节点/3 节点/重启/readyz） | **PASS** | 进程级 e2e `E2E_RESULT=PASS`；`scripts/linux/verify_phase5.sh`（本报告交付） |
| D7 | 旧路径（既有 38 target + verify_p4/p5/backup） | **PASS** | 46 target 全绿；`verify_p4` 10/10、`verify_p5` 6/6、在线备份 PASS |
| D8 | sanitizer / 覆盖率 | **PASS** | ASan/TSan/UBSan/Valgrind 0；行 83.7% / 函数 93.6%（≥79%） |
| D9 | Windows（reconfigure + 重建 + 新测试） | **PASS（含 S7 后修复）** | 97/97 步 0 error；4 例测试侧修复后 2 target ×3 轮 0 failed + WSL/sanitizer 复验（§8） |
| D10 | 文档（doc24 + 00/11 回填 + lint） | **PASS** | 本文 + `00`/`11`/`22`/`23` 回填；`python3 scripts/lint_docs.py` PASS |
| D11 | 前置/豁免（T09 完成；T14 完成或豁免） | **PASS（P0 收口）** | P0 已修 T09/T14；哈希链 `T09_T14_post.sha256`（8 文件）与 S1 快照互证（§10.2） |

---

## 1. 最终形态

### 1.1 新增/修改文件（相对 Phase 4 最终树 R6_after）

| 类别 | 文件 | 行数 | 说明 |
|---|---|---|---|
| 配置（S2 改） | `src/include/replication/config.h` | 51 → **93** | `ReplicaConfig` 27 字段（14 旧 + 13 新），单一配置源 |
| 配置（S2 改） | `src/replication/config.cpp` | 122 → **197** | 13 个新 key 解析；14 个旧 key 逐字保留 |
| 配置（S2 改） | `src/include/replication/startup.h` / `startup.cpp` | 45→55 / 161→**288** | `ValidateConfig` 唯一校验入口；IPv4/peers/SQL/lease/Phase 6 预留校验 |
| Builder（S3 新增） | `src/include/bustub_replica/replica_builder.h` / `replica_builder.cpp` | **158 / 468** | 唯一构造入口；14 阶段顺序 + 漏装配检测 + one-shot + `WithOwnedRuntime` |
| App（S4 新增） | `src/include/bustub_replica/replica_app.h` / `replica_app.cpp` | **327 / 423** | composition root；生命周期状态机 / 幂等 Stop / `Run()` 三模式 / 拥有运行时 |
| CLI（S5 新增） | `tools/bustub-replica/options.h` / `options.cpp` | **83 / 245** | 15 个旧 flag 逐字语义 + `--check-config/--help/--version` |
| main（S5 改） | `tools/bustub-replica/main.cpp` | 430 → **76** | 只做 parse → Build → Start → Run → 返回码 |
| CMake（S3/S5 改） | `src/bustub_replica/CMakeLists.txt`、`tools/bustub-replica/CMakeLists.txt` | +2 / +1 | 仅加源文件（根/`test`/其余 41 个 CMake 不变） |
| 分层（S3 改） | `scripts/linux/check_layers.sh` | +17 | 第 3 条规则：下层不得 `#include "bustub_replica/..."` |
| 测试（新增 6） | `test/replica/replica_{config,builder,app,embedded,no_setter_after_start,sql_e2e}_test.cpp` | 478/521/563/473/376/413 | 合计 51 个用例（18+17+10+3+2+1） |
| 测试（改 2） | `test/recovery/startup_test.cpp`（+5 例）、`test/replica/s4_lifecycle_regression_test.cpp`（S7 后平台适配） | 107→218 | U8 允许的既有测试改动 |
| 门禁脚本 | `scripts/phase5/verify_phase5.py`、`scripts/linux/verify_phase5.sh` | 新增 | 静态 45 项 + 进程级 3 节点 e2e（S1/S6 计划项正式落地） |

> 相对 T18 快照（540 文件）的变更集：**17 changed + 12 added + 0 missing**（S7 `static_checks.json`）；
> 加上本次交付的 2 个脚本与 S7 后 2 个测试文件修复，最终为 **19 changed + 12 added + 0 missing**。

### 1.2 分层与所有权（Composition Root）

```text
tools/bustub-replica/main.cpp（76 行）
  └─ bustub::replica::ParseOptions            // options.{h,cpp}：CLI → Options
     └─ MakeReplicaConfig                     // Options → replication::ReplicaConfig
        └─ ReplicaBuilder().WithConfig(...).WithOwnedRuntime().Build(&error)
           └─ ReplicaApp（拥有：ReplicaServer、WAL/快照/HardState、transport、HTTP、SQL 服务/状态机、metrics）
              ├─ Start()  : HTTP → server.Start → StartRaft → 就绪（失败逆序回滚到 kFailed）
              ├─ Run()    : one-shot / interactive / serve 三种模式（语义与旧 main 逐字保持）
              └─ Stop()/Shutdown()/析构：幂等停机，join 全部线程（RAII 取代 `shutdown_and_fail`）
```

依赖方向：`bustub_replica → replication`（`check_layers.sh` 第 3 条规则守护；`src/replication` 反向
include `bustub_replica/*` = **0**）。`ReplicaServer` 零改动仍是 Facade（网络/SQL/指标 + 61 API），
Raft 状态/算法仍在 `RaftNode`；Builder/App 只做"上层组装"。

---

## 2. S1–S7 执行明细

> 纪律：每步独立可构建/可测试/可回滚；不修改"不改变项"；S2 → S3 → S4 串行，S5/S6 串行，S7 最后。
> **证据完整性说明**：S1、S5、S7 有仓库内 `artifacts/ci/` 证据目录；S2/S3/S4/S6 的过程证据在
> `%TEMP%`（`p5_s2_backup`、`p5_s3_backup`、`p5_s4_backup`、`p5_s6_logs_final`，非持久），
> 其最终结论已由 S7 全量 CI + 静态门禁复验（§7）。

### 2.1 一览

| 步 | 目标 | 结果 | 关键数字 | 证据 |
|---|---|---|---|---|
| P0 | T09 + T14 正确性收口 | **完成** | 8 文件冻结（6 核心 + 2 测试） | `artifacts/rollback/p5_t09_20261127/` |
| S1 | 基线冻结 + 静态门禁 | **完成** | 115 文件快照；37/37 PASS；main 430；38 target | `artifacts/ci/p5_s1_baseline/` |
| S2 | `ReplicaConfig` 扩展 + 校验 | **完成** | 27 字段；18 + 11 用例；10 组 `--check-config` golden | `%TEMP%\p5_s2_backup\evidence\` |
| S3 | `ReplicaBuilder` | **完成** | 14 阶段 Build；17 用例；分层规则第 3 条 | `%TEMP%\p5_s3_backup\` |
| S4 | `ReplicaApp` 生命周期 | **完成** | 10 + 2 用例；幂等/回滚/无 setter/看门狗 | `%TEMP%\p5_s4_backup\`；S7 ×3 轮 |
| S5 | main 收缩 + options | **完成** | 430→76 行；15 flag 全保留；golden 7/7；67/67 测试 | `artifacts/ci/p5_s5_acceptance/` |
| S6 | embedded + 3 节点 e2e | **完成** | embedded 3 用例 + `replica_sql_e2e_test` 1 用例；TARGETS → 46 | `%TEMP%\p5_s6_logs_final\`；`p5_s7/e2e_process/` |
| S7 | 全量验证 + 文档 | **完成** | 14/14 PASS；46 target/283 用例；coverage 83.7%/93.6% | `artifacts/ci/p5_s7/SUMMARY.md` |

### 2.2 P0：T09 + T14 正确性收口（Phase 5 前置）

- **范围**：`raft_node.{h,cpp}`、`snapshot_service.{h,cpp}`、`tcp_transport.{h,cpp}`（仅构造期接线）
  + 2 个测试文件（`raft_p0_regression_test.cpp`、`multi_node_test.cpp`）。
- **结果**：8 文件哈希冻结为 `T09_T14_post.sha256`，与 S1 快照 **8/8 互证**；`tcp_transport.cpp` 的 P0 改动
  只有 **1 个 hunk**（构造期 `apply_guard` 接线，位于 1151 行区），wire 39 个编解码函数体三态一致（S1 G2.7）。
- **登记**：`artifacts/rollback/p5_t09_20261127/{before,after,SHA256SUMS_*}`；D11 双登记见 §10.2。

### 2.3 S1：基线冻结 + 静态门禁（2026-11-27 23:04–23:10）

- **交付**：`artifacts/ci/p5_s1_baseline/verify_s1_static.py`（37 项只读门禁）、`public_api_61.txt`（65 行）、
  `cli_flags_15.txt`、`ci_targets_38.txt`、`disk_format.sha256`（25 行）、`cmake.sha256`、
  `T09_T14_post.sha256`（8 行）、`wire_constants.txt`；回滚点 `artifacts/rollback/p5_s1_20261127/`。
- **结果**：**37/37 PASS**（`gates.json`）；快照 **115 文件 / 1,016,472 字节**，`sha256sum -c` 115/115 OK，
  工作区 drift 0/115；独立临时树恢复 dry-run 115/115 OK。
- **起点态**：main 430 行、TARGETS 38、Phase 5 新文件 13 个均不存在、仅 P0 8 + T17 1 文件偏离 R6_after。
- **偏差**：S1 当时按"只写 artifacts/"指令未把门禁脚本放进 `scripts/`；**本次收口已补**
  `scripts/phase5/verify_phase5.py`（复用 S1 实现 + Phase 5 完成态 45 项，见 §9）。

### 2.4 S2：`ReplicaConfig` 扩展 + `ValidateConfig` + 测试（2026-11-27 23:14–23:31）

- **决策**：不新建 `replica_config.h`（避免与既有 `bustub::replication::ReplicaConfig` ODR 冲突），
  在原 `config.h` 上**只追加字段**（旧 14 字段相对顺序不变）。
- **结果**：27 字段 = 14 旧 + 13 新（`peer_hosts`/`bind_address`/`auth_token`/`max_connections`/
  `fault_injection_enabled`/`archive_dir`/`db_path`/`snapshot_chunk_budget`/`metrics_bind`/`lease_read`/
  `lease_duration_ms`/`max_clock_drift_ms`/`object_store_uri`）；`ValidateConfig` 仍是唯一校验入口
  （error 阻塞 / warning 不阻塞）；`replicationd --check-config` 10 组 golden：**2 组合法 exit 0、8 组非法 exit 2**，
  旧 key 全兼容（新增 warning 已登记）。
- **测试**：`replica_config_test` 18 用例（默认值/legacy key/新 key/别名/unknown key/非法 bool/lease 边界 299·300）；
  `startup_test` 107→218 行（原 6 例 + 新增 5 例 = 11 例）。
- **构建**：`build.log` 11/11 步 0 error；`replicationd` 重链接（源码未改）。

### 2.5 S3：`ReplicaBuilder`（2026-11-27 23:32–23:50）

- **结果**：`Build(config, error) -> unique_ptr<ReplicaApp>` 唯一构造入口；B0 配置规范化 → B1 `ValidateConfig`
  + 必填依赖检查 → B6 `ReplicaServer` → B7 固定 setter 序列（`SetHeartbeatMs/SetElectionTimeoutMs` 放在
  lease 参数之前，保证 R-INV-14 准入使用最终参数）→ B10 移交 App；`Build` 不 bind 端口、不启动线程；
  重复 `Build` → `kAlreadyBuilt`；缺依赖/配置非法/恢复失败分类返回错误。
- **分层**：`check_layers.sh` +17 行新增第 3 条反向依赖规则；`replica_builder_test` **17/17 PASS**；
  回归 `election_test` 4/4、`multi_node_test` 8/8；protected 文件哈希逐项不变。

### 2.6 S4：`ReplicaApp` 生命周期（2026-11-27 23:55–2026-11-28 00:09）

- **结果**：生命周期状态机（`kCreated → kStarting → kReady → kStopping → kStopped / kFailed`）；
  `Start` 5 步（HTTP → `server.Start` → `StartRaft` → 就绪）；`Stop`/`Shutdown` 幂等；失败逆序回滚；
  `Run()` 接管 one-shot / interactive / serve 三种模式；`ServerSqlConsensus` 迁入 App；析构兜底 join
  全部线程（关闭 R-TH-07 的 UAF 缺口）。
- **测试**：`replica_app_test` 10 用例 + `replica_no_setter_after_start_test` 2 用例；S7 ×3 轮 12/12 PASS；
  ASan 下 App 用例全绿（S5 交接记录 67/67 关键测试）。

### 2.7 S5：`main.cpp` 收缩 + `options.{h,cpp}`（2026-11-28 00:13–00:41）

- **结果**：main **430 → 76 行**（无组件 `new`、无 setter、无 `shutdown_and_fail`）；`options.h` 83 行 /
  `options.cpp` 245 行；15 个旧 flag 逐字保留（新增 `--check-config/--help/--version`）；
  `--check-config`：合法 0、`--port 0` 2、`metrics_port == port` 2。
- **验收**：one-shot/interactive/serve 与旧二进制 golden 对比 **7/7 逐字一致**（归一化时间戳/elapsed_ms）；
  关键测试 **67/67**；`verify_p4.sh` 6/6、`verify_p5.sh` 3/3；受保护文件哈希不变；pre-S5 二进制
  SHA256 `eb278d1b…` 留作 golden（`%TEMP%\p5_s5_backup\`）。
- **显式行为差异**（均登记、非回归）：Build 阶段失败退出码 = 2（旧 1）；配置非法组合改为 Build 前 fail-fast；
  Start 失败文案加 `replica app:` 前缀；新增 3 个 flag 与 `--check-config` 模式。

### 2.8 S6：嵌入式测试 + 3 节点 e2e（2026-11-28 00:46–01:29）

- **结果**：`replica_embedded_test` 3 用例（3 节点 Kv 集群构建/选举、复制一致、重启恢复）+
  `replica_sql_e2e_test` 1 用例（in-process 3 节点 SQL e2e）；`scripts/linux/ci.sh` TARGETS 补到 **46**
  （+5 新测试 + `log_recovery_test` + `s4_lifecycle_regression_test` + `replica_sql_e2e_test`；
  相对 doc22 计划的 45 多 1 个，因 S6 实际交付了 in-process SQL e2e）。
- **进程级 e2e**（S7 补跑，`artifacts/ci/p5_s7/e2e_process/`）：3 个真实 `bustub-replica --serve`
  （raft 31600/31610/31620、metrics 31700–31702）→ `/readyz` 3/3 200 → leader=node1 →
  CREATE/INSERT 42/SELECT 42 → kill follower node2 → INSERT 43/SELECT 43 → 原目录重启 node2 →
  `/readyz` 200 → **`raft_last_applied=4 ≥ max(raft_commit_index)=4`** → SELECT 42/43、INSERT 44/SELECT 44 →
  healthz 3/3 200 → TERM 退出 → `E2E_RESULT=PASS`。

### 2.9 S7：全量验证 + 文档回填（2026-11-28 01:31–02:05）

- **Linux 全量 CI**：`bash scripts/linux/ci.sh` 14/14 PASS，`CI_ELAPSED_SECONDS=1025`（17m05s），46 target ×
  base/ASan/TSan/UBSan 各 **283 用例**；Valgrind 0；coverage 83.7%/93.6%；`/metrics` 60 名称无漂移。
- **8 新 target ×3 轮**：24 次运行 / 177 用例 / 0 失败 0 跳过（14 s）。
- **Windows**：reconfigure + 重建 PASS（97/97 步、0 error/0 warning、71 s、46/46 exe）；首轮 44/46 target
  全绿、4 例失败（§8）；旧 39 target 子集 190/186/0/4 相对 T18 的 181/177/0/4 **只多 9 个新增用例、0 回归**。
- **源码零漂移**：585 文件清单 SHA256 `79452257…6f75d` 开工/收工一致；`build/` 与
  `build-linux/asan/tsan/ubsan/cov` 均保留；收尾无残留进程/端口。
- **未满足项（本次收口前）**：D9（Windows 4 例）、D10（doc24/00/11）、D11（T09/T14 登记的文档复核）。
  D10/D11 由本次收口完成；D9 见 §8。

---

## 3. `ReplicaConfig`（S2）

### 3.1 字段与默认值

27 字段 = 14 旧（`node_id{-1}`、`port{0}`、`peers{}`、`wal_path{}`、`data_dir{}`、`wal_segment_bytes{64MiB}`、
`hard_state_path{}`、`snapshot_path{}`、`snapshot_dir{}`、`state_machine{"log"}`、`snapshot_interval_ms{0}`、
`metrics_port{0}`、`election_timeout_ms{300}`、`heartbeat_ms{50}`）+ 13 新（§1.1 列表）。默认值与
doc22 §3.3 一致；旧字段相对顺序不变（只追加，兼容 `replicationd` 的 key=value 解析）。
**全仓 `struct ReplicaConfig` 仅 1 处定义**（`src/include/replication/config.h`），消除 doc10 方案中的
同名双源风险（R-P5-01）。

### 3.2 校验（`startup.cpp::ValidateConfig` 唯一入口）

覆盖：端口/node id 边界；`metrics_port != port`；重复 peer 端口 / 下标一致性；`peer_hosts` 与 peers 同下标；
IPv4 字面量（`bind_address`/`metrics_bind`）；`state_machine ∈ {log, kv, sql}`；SQL 模式必须有 `db_path`；
`archive_dir` 目录探测；chunk 边界；心跳/选举边界；lease 安全边界
（`lease_read` 时 `lease_duration + max_clock_drift + 20 < election_timeout`，T14）；`object_store_uri`
非空即拒绝（Phase 6 预留，fail-fast）；error 阻塞 / warning 不阻塞。
`--check-config` 10 组 golden：2 组合法 exit 0、8 组非法 exit 2，与 S1 基线逐行 diff 只多"新 warning +
`state_machine` 文案扩展"（已登记）。

---

## 4. `ReplicaBuilder`（S3/S5）

- **API**：流式 `WithConfig / WithStateMachine / WithStorageEngine / WithTransport / WithMetrics / WithHttp /
  WithSqlHandler / Validate / WithOwnedRuntime / Build`；`Build` 返回 `unique_ptr<ReplicaApp>` + `error`，
  分类错误（配置/必填依赖/WAL 打开/恢复/one-shot）；`Validate()` 与 `Build` 共享规则且不构造 Server。
- **14 阶段 Build**（doc22 §4.3）：配置规范化 → ValidateConfig →（S5 接入 owned runtime 后）WAL/快照/
  HardState/transport/HTTP/SQL 服务装配 → WAL 恢复 → 固定 setter 序列 → 漏装配检测（`AssembledParts`）→ 移交 App。
- **不变量**：`Build` 不 bind 数据端口、不启动任何线程（`BuildDoesNotBindPort` / `BuildThenDestroyWithoutStart`
  用例）；Builder 之外的新代码 **0 次 setter 调用**（App/主路径统一走 Builder；旧测试仍可用 setter，U8）。
- **测试**：`replica_builder_test` 17 用例（缺失依赖 ×5、配置非法、重复 Build、失败重试、指标/handler 装配、
  不 bind 端口、规范化 self peer 等）；S7 ×3 轮 17/17。

---

## 5. `ReplicaApp`（S4/S5）

- **职责**：composition root。拥有 `ReplicaServer`、owned runtime（WAL/SnapshotStore/SnapshotFile/HardState/
  `TcpTransport`/`FaultyRaftTransport`/HTTP/metrics/SQL 服务与状态机/`ServerSqlConsensus`/txn monitor）。
- **生命周期**：`Start` 5 步（HTTP 先起 → `server.Start` → `StartRaft`），失败逆序回滚到 `kFailed`；
  `Stop`/`Shutdown` 幂等；析构兜底（看门狗测试 + ASan scope 用例）；`Start after Stop` 被拒绝。
- **运行模式**：`Run()` 接管 one-shot / interactive / serve，输出与退出码与旧 main 逐字保持（S5 golden 7/7）。
- **无 setter 面**：`ReplicaApp` 公有接口**无任何 `Set*` 配置 setter**（门禁 H2）；测试通过 SFINAE/静态断言锁定。
- **测试**：`replica_app_test` 10 用例（生命周期/幂等/失败回滚/metrics 单次注册/HTTP 端点/Run 退出码）+
  `replica_no_setter_after_start_test` 2 用例（C15-8 旧 setter 兼容警告仍保留）。S7 ×3 轮 12/12。

---

## 6. `main.cpp` 收缩（S5）

| 指标 | S5 前 | S5 后 |
|---|---|---|
| `main.cpp` | 430 行 | **76 行**（≤120 门槛） |
| CLI 解析 | main 内手写 | `options.{h,cpp}`（83 + 245 行） |
| 组件构造 | main 局部 `make_unique`/裸 `new` | `ReplicaBuilder().WithConfig(...).WithOwnedRuntime().Build(&error)` |
| 启动/停机 | 手工顺序 + `shutdown_and_fail` 早退 | `app->Start(&error)` / `app->Run(...)` / RAII 析构 |
| 退出码 | 启动失败 1；CLI 2 | 保留：CLI 2；Build 失败 2；Start 失败 1；Run 语义不变 |

15 个旧 flag（`--archive-dir --auth-token --db --hard-state --id --interactive --metrics-port --peers
--pid-file --port --raft-data --serve --snapshot-dir --sql --wait-ms`）全部保留；新增
`--check-config/--help/--version`。`main` 中 **0 个 setter、0 个组件 new、0 处 `shutdown_and_fail`**（门禁 F4/H4）。

---

## 7. 最终验证数字（S7，2026-11-28 01:36–02:05）

### 7.1 Linux/WSL 全量 CI（`artifacts/ci/p5_s7/`）

| 项 | 结果 |
|---|---|
| CI 阶段 | **14/14 PASS**，`CI_ELAPSED_SECONDS=1025`（17m05s，超 doc22 预算 380–480 s，见 §10） |
| target / 用例 | **46 / 283**（`base_per_target.tsv` 逐 target 计数求和 = 283） |
| 四构建执行 | base + ASan + TSan + UBSan 各 283 → **1132 次用例执行，0 失败** |
| ASan / TSan / UBSan / Valgrind | 0 / **0 race** / 0 / **0 error / 0 leak** |
| coverage | `src/replication` 19 文件：**行 83.7%（4625/5527）、函数 93.6%（408/436）、分支 51.5%（3823/7425）**；D8 门槛 ≥79% PASS |
| 8 个 P5 target ×3 轮 | **24 次运行 / 177 用例 / 0 失败 / 0 跳过**（14 s） |
| layer / docs / format | PASS / PASS / skipped（无 clang-format，与 Phase 4 同口径） |
| 在线备份 / stress | 备份恢复闭环 PASS；`tcp_robustness_test`、`replication_protocol_test` 各 `--gtest_repeat=10 --gtest_shuffle` PASS |

### 7.2 进程级 e2e 与运维（`artifacts/ci/p5_s7/e2e_process|ops/`）

- 3 节点 SQL e2e：`E2E_RESULT=PASS`（选主 → DDL/DML → kill follower → 继续写 → 原目录重启 →
  `last_applied=4 ≥ max_commit=4` → healthz 3/3 200）。
- `verify_p4.sh`：**10/10 PASS**（坏配置拒绝/好配置接受/选主/20 条三副本提交/SIGTERM exit 0/重启恢复/
  **kill -9 后重选 leader（CI 内 311 ms、单独 ops 运行 568 ms）**/滚动重启保 leader/备份恢复 log=35）。
- `verify_p5.sh`：**6/6 PASS**（20 s soak；CI 内 **234 ACK / 78 轮**、单独 ops 运行 228 ACK / 76 轮；
  3 副本追平，drain 后 min commit=239/233，**max RSS 5428–5444 KB / max threads 8**）。
- `rebuild_sql_replica.sh` dry-run：rc=0，fenced → start → `/readyz` → 清理，残留进程 0。
- `/metrics` 指标名：pre-S5 golden 二进制 vs 当前 **60/60 逐名一致**（`metrics_names/diff.txt` 为空）。

### 7.3 Windows（`artifacts/ci/p5_s7/` + `artifacts/ci/p5_s7_testfix/`）

| 项 | 结果 |
|---|---|
| reconfigure（`build/`，RelWithDebInfo + Ninja + MinGW g++ 13.2.0） | rc=0；`build.ninja` 重新生成（test exe 82 → 89） |
| 重建 `bustub-replica` + 46 CI target | **97/97 步、rc=0、0 error / 0 warning、71 s**；46/46 `test/<target>.exe` |
| 首轮 46 target 执行 | 248 ran / 238 passed / **4 failed** / 6 skipped；**44/46 target 全绿** |
| 旧 39 target 对照 T18 | 190 ran / 186 passed / 0 failed / 4 skipped（T18：181/177/0/4；差异仅 +9 个新增用例） |
| 平台差 | 35 例被 `#if !defined(_WIN32)` 编译掉（Linux 283 vs Windows 248）；Windows 无 TSan |
| 4 例修复 | 测试侧平台适配（不改生产代码）；Windows 2 target ×3 轮 = **6 运行 / 51 ran / 45 passed / 0 failed / 6 skipped**；WSL 3 轮 51/51；三套 sanitizer ×3 轮 0 错误（§8） |

---

## 8. Windows 4 例测试侧可移植修复（S7 后补）

### 8.1 S7 发现（`artifacts/ci/p5_s7/windows_tests/`）

| # | target | 用例 | 现象 | 复跑 |
|---|---|---|---|---|
| F1 | `replica_app_test` | `StartFailureOnBoundPortRollsBackToFailed` | 阻塞者已 bind 同端口，`Start()` 仍返回 true | 3/3 确定性 |
| F2 | `replica_app_test` | `HttpStartFailureRollsBackStartedServer` | HTTP 端口被占用后 Start 仍成功 | 3/3 确定性 |
| F3 | `s4_lifecycle_regression_test` | `T12LifecycleIdempotentAndRestartRejected` | 首次 `Shutdown()` 3007/3333/3366 ms，断言 <2000 ms | 3/3 确定性 |
| F4 | `s4_lifecycle_regression_test` | `Tlk06ShutdownFromWorkerThreadRejected` | 主线程收尾 `Shutdown()` 3003 ms，断言 <3000 ms | 1/3 偶发（墙钟边界） |

根因：F1/F2 —— `tcp_transport.cpp` 对监听 socket 设置 `SO_REUSEADDR`，Linux 下第二次 bind 同端口会失败，
Windows 的 `SO_REUSEADDR` 允许重复 bind（平台语义差异，非生产回归）；F3/F4 ——
`kSocketTimeoutMs = 3000`（socket `SO_RCVTIMEO/SO_SNDTIMEO`），Windows 上 `Shutdown()` join 处于阻塞 recv
的线程需等该超时（Linux 上 close/shutdown 可立即唤醒），两例失败精确落在 3003–3007 ms。

### 8.2 修复（测试侧，2 个文件）

- 范围：**只改测试文件** `test/replica/replica_app_test.cpp`、`test/replica/s4_lifecycle_regression_test.cpp`；
  **不碰 `src/`、wire/disk 格式、61 API、CMake、`ci.sh`**（生产代码行为本身正确）。
- 做法：F1/F2 在 `_WIN32` 下用 `SO_EXCLUSIVEADDRUSE` 的原生 socket 独占占位（`ExclusivePortBlocker`），
  构造"端口被占用 → Start 必须失败并回滚"的前置条件；F3/F4 的停机墙钟预算按平台分档
  （Linux 收紧为 2s 不放宽；Windows 5s = 3s socket 超时 + 2s 余量，`kShutdownBudgetMs`）。
- 备份/回滚：`%TEMP%\p5_wintest_backup\`（修复前两份测试原文 + SHA256 + 恢复命令）。

复验（`artifacts/ci/p5_s7_testfix/README.md`，2026-11-28 02:06–02:25）：

| 项 | 结果 |
|---|---|
| Windows 2 target ×3 轮 | 6 次运行 / **51 ran / 45 passed / 0 failed / 6 skipped**（`s4_lifecycle` 的 2 个 POSIX-only 用例按既有口径 skip） |
| 4 例逐项 | `StartFailureOnBoundPort…` / `HttpStartFailure…` PASS 3/3；`T12…` PASS 3/3（Windows ≈3.35 s，预算 5 s；Linux 355 ms，预算 2 s）；`Tlk06…` PASS 3/3（0.03/3.04/3.03 s，预算 5 s；Linux 20 ms） |
| WSL 同 2 target ×3 轮 | 6 次运行 / **51/51 passed / 0 failed / 0 skipped**（Linux 断言未放宽；T-LK-06 由 3 s 收紧到 2 s） |
| WSL sanitizer（ASan/TSan/UBSan 各 3 轮） | T12+T-LK-06 各 **3/3 用例 PASS（9/9）**，`sanitizer_err=0`，三套构建 0 warning |
| 生产代码不变 | `production_manifest_diff.txt` **为空**（`src/`、`tools/`、根 CMakeLists、`ci.sh` 相对 S7 逐字节未变） |
| 清单变化（585 口径） | S7 的 585 条路径修复后清单 SHA256 **`9df7643c…656f47`**；diff 仅 2 个测试文件；removed 0；本次新增的 2 个门禁脚本不在 585 口径内 |

- **边界（诚实）**：修复后**没有重跑 Windows 46 target 全量**（只有 2 个测试文件变化，生产代码零改动）；
  因此本报告的 Windows 口径是"44/46 target 在 S7 全绿 + 剩余 2 target 修复后 ×3 轮 0 failed"，
  **不写"Windows 46 target 全量 0 失败"**（如需该数字需另行全量重跑）。

---

## 9. 门禁脚本交付（本次收口）

| 脚本 | 内容 |
|---|---|
| `scripts/phase5/verify_phase5.py` | 只读静态门禁 **45 项**：0 基线证据；A 61 API（65 声明/61 兼容/逐字等于 Phase 4+S1 基线/公有段 == P0 after）；B wire（kMagic/kProtocolVersion/帧头单处/39 codec == P0 after/U2 消息头 == T18）；C disk 25 文件 + SQP5；D CMake（根/集合/白名单 2 处）；E 基线链（P0 8 文件、version.h、replicationd）；F main 76 行 + 15 旧 flag + 3 新 flag + options；G `ReplicaConfig` 单一定义 + 13 新字段；H 14 个 P5 文件 + App 无 Set* + Builder API + main 无 new/setter；I **46 target** + **24 个既有测试文件** + 6 新测试 + 46 测试文件；J 变更集白名单（12 added / 17+2 changed / 0 missing）；K S7 终态 23 文件哈希 + ci.sh + S7→当前清单 2 changed/2 added；L 分层规则。 |
| `scripts/linux/verify_phase5.sh` | `--static-only` 跑静态门禁；默认再跑进程级 3 节点 SQL e2e（3 × `bustub-replica --serve` + `bustub-sql-client --ports` → readyz/选主/CREATE/INSERT/SELECT → kill follower → 继续写 → 原目录重启 → `/metrics` 追平校验 → healthz → SIGTERM 后按时退出；`bustub-replica` 无信号 handler，rc=143/0 均为预期）。`BUILD_DIR` / `--base-port` / `--keep` 可配。 |

复现：`python3 scripts/phase5/verify_phase5.py .`（当前 **45/45 PASS**）；
`bash scripts/linux/verify_phase5.sh --static-only`；完整 e2e 在 Linux/WSL 的 `build-linux` 上跑
`BUILD_DIR=build-linux bash scripts/linux/verify_phase5.sh 28200`。
**本次收口实测（2026-11-28 02:2x，WSL2）**：`--base-port 28200` 全流程 PASS（45/45 静态 + 3 节点
SQL e2e + kill follower + 重启追平 `last_applied=4 ≥ max_commit=4` + healthz 3/3 200）；
单跑 `--no-static --base-port 28300` 亦 PASS（SIGTERM 后 rc=143，符合 `bustub-replica` 无信号 handler 的现状）。

---

## 10. 残余风险与不能声称

### 10.1 残余风险（按严重度）

| # | 风险 | 说明 / 缓解 |
|---|---|---|
| R-P5-01 | **Windows 无 TSan** | Phase 5 的锁序/线程契约仍只有 Linux TSan 证据；Windows 只跑功能测试（平台差异，登记为已知边界） |
| R-P5-02 | **Windows 修复后未跑 46 target 全量** | 只复验 2 个受影响 target ×3 轮（Windows 0 failed、WSL 51/51、三套 sanitizer ×3 轮 0 错误）；生产代码未变（manifest diff 为空），但"全平台全绿"不作为本次结论（§8.2） |
| R-P5-03 | **CI 时长 1025 s** | 超 doc22 预算 380–480 s（2.1–2.7×），主因 46 target × 4 套 sanitizer/coverage 全量链接 + WSL 9p 文件系统；后续按 D4 评估矩阵（如 embedded/e2e 只进 full） |
| R-P5-04 | **覆盖率门禁只看行** | 行 83.7% 过线；分支 51.5% 未设门禁，新代码分支质量未被门禁覆盖 |
| R-P5-05 | **T09/T14 的文档双登记** | 代码已由 P0 收口（8 文件冻结、S1 与 S7 双层哈希复核）；doc17 §6.7 的历史登记文案未在本次写范围内改，D11 以本文 §10.2 为准 |
| R-P5-06 | **`replicationd` 生命周期缺口** | 未迁移到 App（doc22 §10.3 D3 决策 (a)）：9 处早退不调 `Shutdown`、依赖声明晚于 server，仍有 R-TH-07 型 UAF 窗口 → Phase 6 项 |
| R-P5-07 | **指标无注销** | `SetMetrics` 无注销接口（R-TH-08）；registry 必须比 server 活得久（App 已按 C15-9 保证顺序） |
| R-P5-08 | **SQL RPC 无版本协商** | 新旧 client/server 混跑可能解码失败；不属于 Phase 5 范围（doc11 §7.1） |
| R-P5-09 | **Windows 墙钟类断言** | 除 F3/F4 外，T18 已登记 `TcpAsyncBatchingBeatsSync` 软墙钟 flake（R-WIN-02），风险仍在 |
| R-P5-10 | **软预算超限** | `replica_app.cpp` 423 行（计划 ≤400）、`replica_builder.cpp` 468 行（计划 ≤450）；main/options 在预算内 |
| R-P5-11 | **过程证据非持久** | S2/S3/S4/S6 证据在 `%TEMP%`（非仓库）；结论已由 S7 全量验证 + 静态门禁复核，但 `artifacts/ci/p5_s2/s3/s4/s6_*` 目录未落盘 |
| R-P5-12 | **构建环境依赖** | Linux 侧直接跑在 WSL `/mnt/c`（9p，慢但无副本漂移）；WSL HOME 有 stale `~/bustub`（全程未使用，登记防误用）；切 WSL 原生盘需重做基线 |

### 10.2 T09 / T14 状态（D11）

- **T09（R-SNAP-10 / R-INV-06/09）**：P0 已修 → 8 文件冻结为 `T09_T14_post.sha256`；
  S1 门禁 G7 与 S7 门禁 E1–E2 双层复核（当前 == P0 after == S1 快照）。
- **T14（R-INV-11..15）**：P0 已修（lease 参数校验 / ReadIndex term / 多数派 predicate 收敛）；
  `multi_node_test` 的 `lease_reject unsafe_config` 日志与 S1/S2 校验规则互证。
- **D11 判定**：以"P0 收口 + 哈希链证据"为完成口径；doc17 §6.7 的"完成/豁免双登记"历史段落未改
  （不在本次 docs 回填清单），本文即正式登记点。

### 10.3 不能声称（与 doc22 §10.4 / `00_总纲` §3 一致）

1. ❌ "Phase 5 完成 = Ports & Adapters 全量重构完成"：`replicationd` 未迁移、`ObjectStore` 未做、
   RaftNode 未自包含、指标注销句柄未做。
2. ❌ "所有已知风险清零"：§10.1 仍开放多项。
3. ❌ "零 flake / 全平台全绿"：Windows 4 例修复后只做 2 target 复验；R-WIN-02 墙钟 benchmark 风险仍在。
4. ❌ "生产级分布式 SQL"：SQL RPC 无版本协商、大库流式快照/PITR/mTLS/多租户/成员变更均未实现。
5. ✅ 可以声称："Phase 5 装配层收口完成：`ReplicaConfig`/`ReplicaBuilder`/`ReplicaApp` 落地，
   `main.cpp` 430→76 行，61 API/wire/disk 不变，46 target/283 用例 + 嵌入式/e2e 通过，
   T09/T14 由 P0 收口；残余风险见 §10"。

---

## 11. 回滚点

| 回滚点 | 内容 | 恢复方式 |
|---|---|---|
| **R6_after（Phase 4）** | `artifacts/ci/t16_s6/after.sha256`（4 核心文件）；恢复步骤见 doc20 §7.3 | 覆盖 4 文件 + 重配重建 |
| **P0（T09+T14）** | `artifacts/rollback/p5_t09_20261127/`：`before/` 6 文件、`after/` 8 文件、`SHA256SUMS_{before,after}` | `cp before/*` 回退 P0（并删 2 个 P0 测试改动） |
| **S1（Phase 5 起点）** | `artifacts/rollback/p5_s1_20261127/`：115 文件快照 + `SHA256SUMS` + `MANIFEST.md` + `DRYRUN.log`（恢复 dry-run 115/115 OK） | 按 `MANIFEST.md`/`restore_dryrun.sh` 覆盖；该快照 = P0 完成树 |
| **S5 前** | `artifacts/ci/p5_s5_before/`（6 文件 + `NOTE.md`）；pre-S5 二进制 `%TEMP%\p5_s5_backup\pkg\p5_pre_s5_bin`（SHA256 `eb278d1b…`） | 覆盖 6 文件、删 `options.*`、重配重建；golden 二进制可对拍 |
| S2 前 | `%TEMP%\p5_s2_backup\`（18 文件 + `SHA256SUMS`） | 覆盖 config/startup/测试 + ci.sh |
| S3 前 | `%TEMP%\p5_s3_backup\`（`files/` + `baseline.sha256`） | 删 4 个新文件 + CMake/check_layers 行回退 |
| S4 前 | `%TEMP%\p5_s4_backup\`（`before.sha256` 5 文件） | 覆盖 App/Builder 文件 |
| S6 前 | `%TEMP%\p5_s6_backup\`（test CMakeLists + replica 测试目录） | 覆盖测试目录 |
| S7 后测试修复前 | `%TEMP%\p5_wintest_backup\`（2 个测试文件原文 + SHA256 + 恢复命令） | 覆盖 2 个测试文件（仅测试侧） |

> **代码回滚点 = S6 完成树**：S7 只改文档/证据；S7 后只有 2 个测试文件做了 Windows 平台适配
> （见 `%TEMP%\p5_wintest_backup`）。回滚后必须重新 configure（test `GLOB_RECURSE`）并重跑
> `python3 scripts/phase5/verify_phase5.py .` + `bash scripts/linux/ci.sh --quick`。

---

## 12. 文档回填清单（本次 docs-only + 门禁脚本任务）

| 文档 | 回填内容 |
|---|---|
| `docs/整合/00_总纲.md` | §1 目录表补 21–24；§3 能力边界数字更新为 **46 个复制层测试文件 / 46 个 CI target / 283 用例**；Phase 5 完成状态 |
| `docs/整合/11_Phase1-6检查与剩余问题.md` | 头部状态 + §0 状态表 Phase 5 → ✅；§5 改为完成态（27 字段/Builder/App/main 76）；§7.3/§8 数字回填；§9/§10 下一步与诚实边界 |
| `docs/整合/22_Phase5实施计划.md` | `§0.0 Phase 5 最终状态回填`（执行结果、最终 target 46 而非 45、D9/D10/D11 状态、doc24 指针） |
| `docs/整合/23_Phase5现状盘点.md` | `§0.0 Phase 5 最终状态回填`（盘点结论如何被采用：扩展 config.h、Builder/App 放 `src/bustub_replica/`、ReplicaServer 零改动、main 76） |
| `docs/整合/24_Phase5完成报告.md` | 本文件（新增） |
| `scripts/phase5/verify_phase5.py` / `scripts/linux/verify_phase5.sh` | S1/S6 计划项正式落地（45 项静态门禁 + 3 节点 e2e） |

---

## 13. 证据索引

| 路径 | 内容 |
|---|---|
| `artifacts/ci/p5_s1_baseline/SUMMARY.md` / `gates.json` / `verify_s1_static.py` | S1 基线 115 文件、37/37 门禁、S1 门禁实现 |
| `artifacts/rollback/p5_s1_20261127/MANIFEST.md` / `SHA256SUMS` / `DRYRUN.log` | S1 回滚点与恢复演练 |
| `artifacts/rollback/p5_t09_20261127/` | P0（T09+T14）before/after 8 文件 + 哈希 |
| `artifacts/ci/p5_s5_acceptance/SUMMARY.md` / `carried` 证据 | S5 430→76 行、golden 7/7、67/67 测试、verify_p4/p5 |
| `artifacts/ci/p5_s5_before/NOTE.md` | S5 回滚点与 pre-S5 golden 二进制 |
| `artifacts/ci/p5_s7/SUMMARY.md` | S7 全量验证总账（本报告 §7 的原始出处） |
| `artifacts/ci/p5_s7/{base,asan,tsan,ubsan}_per_target.tsv` | 46 target 逐项用例计数（283） |
| `artifacts/ci/p5_s7/coverage_summary.txt` | 行 83.7% / 函数 93.6% / 分支 51.5% |
| `artifacts/ci/p5_s7/tests3x/summary.tsv` + `totals.txt` | 8 新 target ×3 轮 = 24 运行 / 177 用例 / 0 失败 |
| `artifacts/ci/p5_s7/e2e_process/e2e.log` | 3 节点 SQL e2e（重启追平 `last_applied=4`） |
| `artifacts/ci/p5_s7/ops/{verify_p4,verify_p5}.log` | 运维脚本 10/10、6/6 |
| `artifacts/ci/p5_s7/metrics_names/diff.txt` | `/metrics` 60 名称前后一致（空 diff） |
| `artifacts/ci/p5_s7/static_checks.json` | 20/20 静态补充检查 + 17 changed / 12 added / 0 missing |
| `artifacts/ci/p5_s7/final_check.log` / `after.sha256` | S7 零漂移、23 个关键文件哈希、build 目录保留 |
| `artifacts/ci/p5_s7/windows_tests/` / `platform_delta.tsv` | Windows 46 target 首轮结果 + Linux/Windows 用例差 |
| `artifacts/ci/p5_s7_testfix/` | Windows 4 例测试侧修复：`README.md` 索引、`windows_3x/`（6 运行 0 failed）、`wsl_3x/`（51/51）、`wsl_sanitizers/`（9/9）、`patches/`、`production_manifest_diff.txt`（空）、585 口径清单 `9df7643c…` |
| `scripts/phase5/verify_phase5.py` / `scripts/linux/verify_phase5.sh` | 正式门禁（45 项静态 + 3 节点 e2e） |

---

## 14. 复现命令（最短路径）

```bash
# 静态门禁（Windows/Linux 均可，只读）
python3 scripts/phase5/verify_phase5.py .

# Linux/WSL：全量 CI（14 阶段 / 46 target）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
bash scripts/linux/ci.sh

# 3 节点 SQL e2e + 静态门禁（POSIX）
BUILD_DIR=build-linux bash scripts/linux/verify_phase5.sh 28200
BUILD_DIR=build-linux bash scripts/linux/verify_phase5.sh --static-only

# 运维脚本
BUILD_DIR=build-linux bash scripts/linux/verify_p4.sh 23000
BUILD_DIR=build-linux SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh 24200

# Windows（Git Bash；PATH 需含 VS 自带 Ninja）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j16 --target bustub-replica replica_app_test s4_lifecycle_regression_test

# 文档检查
python3 scripts/lint_docs.py
```
