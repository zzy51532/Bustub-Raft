# T16 / S6：RaftCore 解散收尾 — 证据摘要

- 任务：S6 收尾四件事：① 把 `RaftNode::RaftCore core_` 解散为 RaftNode 直接字段（`core_.x → x`）、
  删除 `struct RaftCore`；② 删除 `ReplicaServer` 的 `friend` 与仅剩的私有转发依赖（无调用者，安全）；
  ③ 保持 ReplicaServer 61 个公有 API 兼容；④ 清理 12/5 处历史注释；不改 wire / disk / CMake /
  snapshot_service；不触碰 `build/`。
- 结果：**PASS**（未触发 R6_before 回滚）
- R6_before：当前 S5e 完成树（2026-11-27 18:18）；4 文件备份在
  `%TEMP%\t16_backup\`（`C:\Users\Administrator\AppData\Local\Temp\t16_backup`，sha256 见
  `sha256_before.txt`）与 `artifacts/ci/t16_s6/before/`（`before.sha256`）。
- R6_after：本工作区 4 文件（sha256 见 `after.sha256`）；组合 diff `final.diff`。
- 复现：`apply_s6.py`（断言式改写，可重放）→ `verify_s6.py`（27 项静态验收）→
  `run_key_tests.sh`（关键测试）→ `run_ci.sh quick|full`（全量 CI）。日志在 `logs/`。

## 0. 一句话

删除过渡聚合结构 `RaftCore` 与 `RaftNode::core_`：40 个字段按**原名字 / 原类型 / 原初值 / 原顺序**
直接成为 RaftNode 私有成员（`core_.x → x`；raft_node.cpp 429 处代码访问 + raft_node.h 成员声明全部展开）；`ReplicaServer` 与 RaftNode 的
`friend` 关系及 10 个无调用者的私有一行转发随之删除；61 个公有 API 的声明与内联函数体
（去注释后）逐字不变；全仓 `RaftCore` / `core_` / `raft_core_` = 0。build-linux 构建 0 warning/error，
5 个关键测试与 `ci.sh --quick` 全绿，`ci.sh` 全量（ASan/TSan/UBSan/Valgrind/coverage）结果见 §5。

## 1. RaftCore 解散明细

| 对象 | 动作 |
|---|---|
| `struct RaftCore { ... }`（40 个字段 / 101 行字段声明 + 22 行结构 doc） | **整体删除** |
| `RaftNode::core_` 成员（`RaftCore core_;`） | **删除**；字段按原顺序直接成为 RaftNode 私有成员（新增 `===== S6：Raft 状态 / 锁 / 指标字段 =====` 段） |
| `core_.x` 访问（raft_node.cpp 429 处代码访问 + raft_node.h 中 1 处成员声明） | 全部展开为 `x`（`core_.latch_` → `latch_`、`core_.raft_state_` → `raft_state_` …）；连同注释共 543 个 `core_` 记号清零 |
| `LogStore *log_` 私有绑定指针 | 因与直接成员 `LogStore log_` 重名，改名 `bound_log_`（3 处：默认构造 / 借用构造 / `Log()` 两个重载）。**仅私有成员改名，无外部可见性** |
| `RaftNode` 默认构造 | `: log_(&core_.log_)` → `: bound_log_(&log_)`（成员声明顺序保证 `log_` 先构造） |
| `RaftNode::Latch()` / `ApplyLatch()` | `return core_.latch_` → `return latch_`；`core_.apply_latch_` → `apply_latch_` |
| 语义 | 字段名 / 类型 / 初值 / 声明顺序与 `RaftCore` 内完全一致；锁对象、指标对象地址、方法体、临界区范围零变化（无方法体移动） |

## 2. friend 与私有转发删除明细

`ReplicaServer` 侧删除 **10 个无调用者的私有一行转发**（全仓 grep 确认除声明/定义外 0 调用；
`ReplicaServer` 内部只用到 `Apply`（`ServeConnection` 调用）与公有方法转发）：

- S5b：`ApplyCommitted` / `PersistHardStateLocked` / `BecomeFollowerLocked` / `StepDownLocked`
- S5d：`RaftLoop` / `StartElection` / `ReplicateOnce`
- S5b：`ResetElectionDeadlineLocked` / `AdvanceCommitLocked` / `MajorityIndexLocked`

对应地删除 `raft_node.h` 中的 `friend class ReplicaServer;` 及其说明。删除安全性：
① 这些转发方法在 `ReplicaServer` 内 0 调用者（RaftNode 内部直接调用自己的 private 方法）；
② 删除后 `ReplicaServer` 对 RaftNode 的访问全部是公有访问器 / 命令（编译验证）；
③ `Apply`（`ServeConnection` 使用）经 RaftNode 公有 `AppendEntries` 转发，保留。
`ReplicaServer` 61 个公有 API 的声明、内联函数体（去注释后）逐字不变（见 `public_api_61.txt`、
`verify_s6.py`）。

## 3. 历史注释清理

- `raft_core_`：raft_node.h **12 → 0**，raft_node.cpp **5 → 0**（任务点名的 12/5 处全部重写为
  “RaftNode 直接成员 / 本类 latch_ 保护的状态”等现状描述）。
- 4 文件里其他已过时的 `core_.` 记号（tcp_transport.h 68 处 / tcp_transport.cpp 28 处注释，
  含顶部契约段的“记号”说明）一并归一：不再引用不存在的成员；契约段改为“下文直接出现的 Raft
  字段名均指 RaftNode 的私有字段”。
- 最终：4 文件 `grep -c "RaftCore" = 0`、`grep -c "core_" = 0`、`grep -c "raft_core_" = 0`；
  **全仓 `src/` 同样为 0**。

## 4. 静态验收（verify_s6.py，27/27 PASS）

关键项：结构删除 / 三记号 0 次 / friend 删除 / 10 个私有转发删除 / 61 公有 API 与公有段（去注释）
逐字不变 / 非注释代码行差异仅为已知的结构行与 `log_ → bound_log_` 改名 / LF + UTF-8 /
访问器实现指向直接成员。

## 5. 构建与测试（build-linux，WSL2 Ubuntu / g++ 13.2 / 16 核）

| 项 | 结果 |
|---|---|
| 目标任务 5 个关键测试（build-linux 增量构建） | **5/5 PASS**：election 4、multi_node 6、linearizability 7、chunked_snapshot 9、log_replication 9；构建 0 warning/error（`logs/build_key.log`、`logs/key_tests.log`） |
| `bash scripts/linux/ci.sh --quick` | **PASS 7/7**（80s）：build / unit tests（38 target）/ layer / docs / format(skipped) / online backup / stress x10（`logs/ci_quick.log`） |
| `bash scripts/linux/ci.sh`（full，第 4 次尝试） | **PASS 14/14**（308s）：build / unit / layer / docs / format(skipped) / backup / p4 / p5 / stress x10 / **asan ok / tsan ok (0 races) / ubsan ok / valgrind ok / coverage 79.9%（4264/5335 行，函数 92.0%，门槛 79.0%）**（`logs/ci_full_run4.log`、`logs/tmp_full/` 164 个 stage 日志） |
| 前 3 次 full 尝试 | 均只差一个 **sanitizer 阶段的既有 flaky 时序测试**：run1 tsan 阶段 `raft_p0_regression_test`、run2 asan 阶段同一测试同一断言、run3 tsan 阶段 `replication_concurrency_test` 选举超时；其余 13 个阶段每次全绿。**S6 前后目标码对比证明算法路径指令不变**（仅构造/析构内联位置变化），详见 `TSAN_FLAKE_ANALYSIS.md` 与 `logs/run_attempts.md` |

## 6. 未改动 / 保护范围（`scope.txt`）

- S6 修改文件仅 4 个（`raft_node.h/.cpp`、`tcp_transport.h/.cpp`）；`src/ test/ tools/ scripts/` 无第 5 个文件
  mtime 变化。
- `build/` 无任何文件更新（Windows 构建未触碰）；`CMakeLists.txt`（04-02）、`test/CMakeLists.txt`、
  `scripts/linux/ci.sh` 未改；`raft_messages.h` / `wal_record.h`（wire）、`snapshot_service.h/.cpp` 未改
  （mtime 仍是 09:57 / 11:00）。
- 未改任何既有测试文件 / 工具源码（T16 验收要求）。

## 7. 证据索引

| 文件 | 内容 |
|---|---|
| `before/` `after/` + `before.sha256` `after.sha256` | R6_before / R6_after 四文件快照与哈希 |
| `final.diff` | R6_before→R6_after 组合 diff（4 文件） |
| `apply_s6.py` | 断言式改写脚本（可重放） |
| `verify_s6.py` + `logs/verify_s6.log` | 27 项静态验收（27/27 PASS） |
| `public_api_61.txt` | ReplicaServer 61 个兼容公有 API 清单 |
| `linecounts.txt` `scope.txt` | 行数 / 改动范围与保护范围 |
| `logs/build_key.log` `logs/key_tests.log` `logs/*_test.log` | 5 个关键测试构建与运行日志 |
| `logs/ci_quick.log` `logs/ci_full_run4.log` `logs/tmp_full/` | quick CI / full CI（PASS）及其 164 个 stage 日志 |
| `logs/ci_full_run2/run3` `logs/run_attempts.md` `TSAN_FLAKE_ANALYSIS.md` | 前三次 full 的 flaky 失败定位与排除证据 |
| `run_key_tests.sh` `run_ci.sh` `check_tsan_flake.sh` `ab_tsan.sh` `ab_interleaved.sh` `sanitizer_flake.sh` `repro_tsan_race.sh` `codegen_ab.sh` | 复现脚本 |
| `logs/codegen_ab/` | S6 前后 build-tsan 目标码逐符号尺寸对比 |
| `logs/tsan_flake/` `logs/tsan_interleaved/` `logs/tsan_repro/` `logs/sanitizer_flake/` | flake 复现原始日志 |
