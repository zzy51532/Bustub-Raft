# 20 Phase 4 完成报告（RaftNode S4/S5/S6）

> **文档编号**：20（Phase 4 交付报告 / Gate-F 汇总）。
> **时间**：2026-11-27 20:40（Asia/Shanghai）。
> **范围**：RaftNode 拆分 S4a/S4b → S5a–S5e → S6 的最终状态、验证数字、残余风险与回滚点。
> **约束**：本报告只是只读汇总 + 文档回填；未修改任何源码 / `CMakeLists.txt` / `build/`，
> 本次唯一写入范围是 `docs/整合/`（`00_总纲.md`、`11`–`19` 的回填段落与本文件）。
> **证据根**：`artifacts/ci/t08_s4b`、`t10_s5a`、`t11_s5b`、`t12_s5c`、`t13_s5d`、`t14_s5e`、`t16_s6`、
> `artifacts/rollback/`（R0/R0b/R3_after/patches）。
> **口径**：本文汇总并取代 doc18（T03/Gate-A）与 doc19（S4 入口终审）里"尚未进入 S4"的状态描述；
> 文档 11–19 中与最终状态冲突的描述，以本文与各篇 `§0.0 Phase 4 最终状态回填` 为准。

---

## 0. 结论（先看 7 条）

1. **Phase 4 完成**：S4a/S4b（`RaftCore` 聚合 + 所有权迁入 `RaftNode`）、S5a–S5e（算法方法分批迁移）、
   S6（解散过渡结构 + Facade 定版）全部落地。最终树 = **R6_after**（2026-11-27 18:32）；
   S6 只改 4 个文件，`build/` 未被触碰。
2. **全量 CI PASS**：2026-11-27 19:45–19:51 跑 `bash scripts/linux/ci.sh`（非 quick），**14/14 阶段 PASS（308s）**；
   base / ASan / TSan / UBSan 四种构建各 **38 个 target、每阶段 213 个 gtest 用例**（合计 **852 次用例执行、0 失败**）；
   TSan **0 races**、ASan **0**、UBSan **0 runtime error**、Valgrind **0 error / 0 leak**；
   coverage **79.9% 行（4264/5335）/ 92.0% 函数（389/423）**（门槛 79.0%）。
3. **兼容性定版**：`ReplicaServer` 的 **61 个兼容公有 API**（65 条公有声明含 ctor/dtor/拷贝禁止项）
   在 S6 前后**逐字不变**；21 个既有测试文件 + 2 个工具对 `ReplicaServer` 的用法零改动。
4. **单锁 / 单状态**：全仓只有一把保护 Raft 状态的锁 `latch_`（沿用原 mutex 对象，不是"新锁 + 旧锁"）；
   `RaftNode` 独占 **40 个** Raft 状态 / 锁 / 指标字段；`RaftState` 是 role/term/vote/leader 的唯一真相；
   `ReplicaServer` 的 Raft 状态字段 = **0**。
5. **最终体量**：`raft_node.h` **599** 行 / `raft_node.cpp` **1557** 行 / `tcp_transport.h` **660** 行 /
   `tcp_transport.cpp` **2463** 行，四文件合计 **5279** 行（详见 §2）。
6. **残余风险不为零**（§6）：**T09 / T14 两个计划项未执行**，`R-SNAP-10`、`R-INV-06`、`R-INV-09`、
   `R-INV-11..15` 仍开放；`ci.sh` 仍缺 2 个测试 target；Windows post-S6（T18）已复验，唯一 flake 是一个
   墙钟 benchmark（R2 1/181，孤立 repeat10 9/10）。→ 可以说"Phase 4 拆分完成 + Linux/WSL 全量验证通过 +
   Windows post-S6 功能测试通过"，**不能**说"零 flake / 所有已知风险清零 / 生产级"。
7. **回滚链完整**：R0（11 文件）→ R0b（226 文件）→ R3_after（227 文件 + patches，= R4a_before）→
   每步 4 文件 before/after 快照（R4b–R6）→ 最终 R6_after（4 文件 SHA256 固定）；R6 之后仅 T17 测试层修复
   改了 2 个测试文件（§4.6）。恢复命令见 §7。

### 0.1 最终树之后的两项补验（2026-11-27 20:14–20:41）

> R6_after 之后**没有生产代码改动**；两项补验收尾均只涉及测试层或 Windows 构建验证：

| 补验 | 状态 | 结果 / 证据 |
|---|---|---|
| **T17-flake**：`raft_p0_regression_test` 的 TSan/ASan flake（测试替身计数非原子 + 断言窗口） | ✅ 完成（20:30） | 只改 2 个测试文件（`in_memory_raft_transport.h` 4 个计数改 `std::atomic<int>`；`raft_p0_regression_test.cpp` 断言改 `WaitUntil`）；修复前基线 12 次复现 6 race/5 失败 → 修复后 build-tsan **80 次迭代 0 warning/0 失败**、build-linux 40 次迭代全绿、ASan 20 次迭代全绿。证据 `artifacts/ci/t17_tsan_flake/` |
| **T18-Windows post-S6**：S4–S6 之后的 Windows 全量重建 + 39 个可运行 target | ✅ 完成（20:37） | 重建 **22/22 + 63/63 + 44/44 步、0 error / 0 warning**，82 个测试 exe + 13 个工具全部重建、源码零漂移；3 轮复验（39 target / 181 用例）：**R1 177 pass/0 fail/4 skip、R2 176/1/4（唯一失败是 `TcpAsyncBatchingBeatsSync` 墙钟 benchmark）、R3 177/0/4**；POSIX-only 34 例编译排除 + 4 runtime skip + 1 Windows-only stub。证据 `artifacts/ci/t18_windows_post_s6/`（`summary.json`、`table_per_target.md`） |

> 补验结论以对应 artifact 为准；本报告 §4.4 / §6 已按"截至 20:40 的可见证据"标注，不把进行中的 T18 写成已全绿。

---

## 1. 最终形态

### 1.1 职责与文件

| 模块 | 文件 | 行数 | 职责 |
|---|---|---|---|
| `RaftNode` | `src/include/replication/raft_node.h` / `src/replication/raft_node.cpp` | **599 / 1557** | Raft 算法（选举 / PreVote / 复制 / commit / apply / ReadIndex / lease / v1 快照安装 / 启动恢复）+ Raft 状态 + 唯一 Raft 锁 + Raft 线程 + Raft 指标；纯函数可独立单测 |
| `SnapshotService` | `src/include/replication/snapshot_service.h` / `src/replication/snapshot_service.cpp` | 143 / 435 | take / send / load / install-chunk、stage 文件、chunk budget、每 peer 发送进度、快照指标 |
| `StateMachineHost` | `src/include/replication/state_machine_host.h` / `src/replication/state_machine_host.cpp` | 44 / 60 | 状态机锁；`ApplyBatch` / `Query` / `Serialize` / `Restore` 的串行化 |
| `ReplicaServer`（Facade） | `src/include/replication/tcp_transport.h` / `src/replication/tcp_transport.cpp` | **660 / 2463**（含 wire 编解码 + `TcpTransport` 客户端） | 网络 / wire / 装配 / 生命周期 / SQL / 指标注册；Raft 操作全部经访问器 / 命令转发 `RaftNode` |
| 依赖注入 | `RaftDeps`（15 个借用钩子） | — | 存储 / 状态机 / 快照 / WAL / 生命周期对象仍由 Facade 拥有，`RaftNode` 只借用指针（`nullptr` = 未装配） |

> `tcp_transport.cpp` 的 2463 行并不全是 Facade：顶部约 1078 行是 wire 编解码，`ReplicaServer` 实现区约
> 1127–1900 行，1901 行之后是 `TcpTransport` 客户端。Facade 里已无 Raft 算法方法体，只剩一行转发 /
> 装配 / 网络 / SQL / 指标注册。

### 1.2 与 doc12 目标形态的差异（已收窄，不改变交付物）

1. doc12 原方案把"解散 `RaftCore`"写在 S5e；实际执行拆成 **S5e = 删除 `ReplicaServer::raft_core_` 引用别名 +
   19 个访问器 / 命令**，**S6 = 解散过渡聚合结构 `struct RaftCore`、字段直接归 `RaftNode` + 删除 friend 与 10 个
   死转发**。两段合起来等价于 doc12 的步骤 5e/6。
2. `RaftDeps` 最终为 **15 个借用钩子**（S2 初版 3 个 → S5b 增加 5 个 → S5c 增加 `stopping` → S5d 增加 6 个），
   多于 doc12 §1.4 的初版 6 个；这是"方法体迁移但不搬依赖所有权"的必然结果，已在 `raft_node.h` 文件头说明。
3. 客户端 RPC 消息没有按 doc17 T06 原文迁进 `raft_messages.h`，而是新建
   `src/include/replication/client_messages.h`（9 个类型 + `ReplicaStats`）；wire / ABI 逐字段一致（doc19 §5.2 已核）。

---

## 2. S4 / S5 / S6 执行明细

> 行数格式：`tcp_transport.h / raft_node.h / raft_node.cpp / tcp_transport.cpp`。
> 每一步的 before/after 4 文件快照与 SHA256 在对应 `artifacts/ci/<step>/` 目录（`before/`、`after.sha256`）。

| 步骤 | 完成时间 | 内容 | 行数变化 | 等价性证据 | 验收结果 | 证据目录 |
|---|---|---|---|---|---|---|
| **S4a** | 2026-11-27 下午（R4a 完成） | 把散落在 `ReplicaServer` 的 Raft 字段 / 唯一锁 / 指标打包成过渡聚合 `struct RaftCore`（纯聚合，行为不变） | `tcp_transport.h` 738 → 783 | 字段名 / 类型 / 初值 / 顺序不变；R4b_before 哈希与 R4a 完成树一致 | 编译通过；R4b_before 作为 S4b 基线（`artifacts/ci/t08_s4b/before`，`tcp_transport.cpp` 与 R4b_before 逐字节一致） | `artifacts/ci/t08_s4b/before` |
| **S4b** | 16:21 | `struct RaftCore` 定义 / 实例从 `tcp_transport.h` 迁到 `raft_node.h`；`RaftNode` 拥有 `core_`，`ReplicaServer` 只留引用别名；不移动任何方法体 | 783→670 / 165→298 / 119→127 / 3613→3613 | gdb 证明 `raft_core_` 与 `core_` 同地址、同一把 `latch_`；`tcp_transport.cpp` 逐字节未改 | 5 target 31 用例 ×2 轮 PASS；`raft_node_test` 23/23 | `artifacts/ci/t08_s4b` |
| **S5a** | 16:45 | 观测 / 配置 / lease 方法体迁入 `RaftNode`（19 个方法）；Facade 保留同名一行转发 | 670→671 / 298→350 / 127→241 / 3613→3557 | 每个方法体内联 `scoped_lock(core_.latch_)`，临界区逐字保留 | 6 target 54 用例 + 额外 7 + 3 全绿 | `artifacts/ci/t10_s5a` |
| **S5b** | 17:06 | 持久化 / commit / apply / 日志 GC / v1 安装 / 启动恢复方法体迁入（10 个方法） | 671→688 / 350→434 / 241→568 / 3557→3321 | token 级等价（迁移前/后函数体）；锁红线逐条保持（锁内 fsync 例外 E1、apply_mutex_ 串行） | 8 target 48 用例 + 10 target 71 用例 + `multi_node_test` ×10 全绿 | `artifacts/ci/t11_s5b` |
| **S5c** | 17:20 | follower 入站 `Vote` / `Apply`→`AppendEntries` / `BecomeFollowerLocked` / `StepDownLocked` 迁入 | 688→700 / 434→476 / 568→794 / 3321→3151 | token 级：`AppendEntries` 2821、`Vote` 1335、降级 383 token 全同 | 6 target 29/29 + 重复轮 PASS；`raft_p0_regression_test` 6/6 | `artifacts/ci/t12_s5c` |
| **S5d** | 17:44 | leader 循环 `RaftLoop` / `StartElection` / `ReplicateOnce` + 客户端路径 `Propose` / `Query` + `StartRaft` / `StopRaft` 迁入（Raft 线程对象归 `RaftNode`） | 700→708 / 476→537 / 794→1423 / 3151→2580 | token 级：7 个函数 417/263/1096/4875/2728/2679/3265 token 全同；红线（锁外 RPC / 锁外发送快照 / 回包重取锁）保留 | 7 target 32/32 ×2 轮 + `multi_node_test` ×10 + 生命周期 7/7 | `artifacts/ci/t13_s5d` |
| **S5e** | 18:16 | 删除 `ReplicaServer::raft_core_` 引用别名与 `RaftNode::MutableCore()`；Facade 剩余 92 行 / 108 个 `raft_core_` 访问全部改为 19 个访问器 / 命令；`raft_core_` 全仓 0 | 708→708 / 537→611 / 1423→1557 / 2580→2506 | 11 个快照回调 token 级等价；临界区迁移计数 20→7（Facade）；`apply_latch_` 1→1 | 8 target 41/41 ×2 轮；15 个附加 target 60/60；`raft_node_test`+`raft_state_test`+`transport_port_test` 36/36 | `artifacts/ci/t14_s5e` |
| **S6** | 18:32 | 解散 `struct RaftCore` / `RaftNode::core_`：40 个字段按原名字 / 类型 / 初值 / 顺序直接成为 `RaftNode` 私有成员；删除 friend 与 10 个无调用者私有一行转发；清理 12/5 处历史注释；61 API 定版 | 708→**660** / 611→**599** / 1557→**1557** / 2506→**2463** | `verify_s6.py` **27/27 PASS**：结构删除、`RaftCore/core_/raft_core_` 全仓 0、friend 删除、61 API 公有段去注释逐字不变；build-tsan 目标码 A/B 仅构造/析构内联位置变化 | 5 个关键测试 35/35；quick CI 7/7；full CI 14/14 PASS（19:51） | `artifacts/ci/t16_s6` |

### 2.1 累计迁移规模

- `ReplicaServer` 侧方法体净迁出：S5a 19 个、S5b 10 个、S5c 4 个、S5d 7 个、S5e 19 个访问器/命令；
  S6 删除 10 个死转发。最终 Facade 对 Raft 的访问全部是公有访问器 / 命令。
- `tcp_transport.cpp`：S4b 前 3613 行 → 最终 2463 行（−1150 行，−31.8%）。
- `raft_node.h` + `raft_node.cpp`：S4b 前 165 + 119 = 284 行 → 最终 599 + 1557 = 2156 行（新增的 Raft 本体）。

---

## 3. 单锁 / 单状态 / 61 API 验收

### 3.1 单锁（保护 Raft 状态的核心锁只有一把）

- 全仓只有一把保护 `RaftState` / Raft 状态的锁：`RaftNode::latch_`。它就是 S4a 之前在 `ReplicaServer`
  里的那支 mutex（S4b 用 gdb 证明 `raft_core_` 与 `core_` 同地址、`&latch_` 相同；S6 解散聚合结构后
  直接成为 `RaftNode` 私有成员，地址不变）。
- 另有 3 把**职责单一、不保护第二份状态**的串行锁，其分工与偏序写在 `tcp_transport.h` 文件头 C15 契约段
  （C15-1…C15-10，T05 落地）与 `raft_node.h` 字段注释里：
  - `apply_latch_`：串行整条 AppendEntries / 快照安装；
  - `apply_mutex_`：串行 `ApplyCommitted` 的"读 last_applied → 取 entries → ApplyBatch → 写回"；
  - `log_append_latch_`：leader 侧 `log_.Append + wal_writer_->Append` 的顺序临界区（P0-2）。
- 锁序（唯一合法嵌套）：`apply_latch_ / apply_mutex_ → latch_ → StateMachineHost::latch_`；
  快照安装路径另有 `apply_latch_ → snapshot_stage_latch_ → latch_`；禁止反向边（C15-2）。

### 3.2 单状态

- role / term / votedFor / leader 的唯一真相是 `RaftNode::raft_state_`（S1 起）；旧字段
  `role_ / current_term_ / voted_for_ / leader_id_` 全仓 0 残留。
- `RaftNode` 独占 **40 个** Raft 状态 / 锁 / 指标字段（S6 从 `RaftCore` 原样并入：`latch_`、`log_`、
  `commit_index_`、`apply_latch_`、`apply_mutex_`、`log_append_latch_`、`persisted_index_`、`last_applied_`、
  `raft_state_`、`raft_thread_`、next/match/last_ack、lease 字段、5 个 Counter、2 个 Histogram 等）；
  `ReplicaServer` 的 Raft 状态字段 = **0**（只剩装配、网络、生命周期、SQL、指标注册所需字段）。
- 反证：`grep -rn "RaftState raft_state_\|std::mutex latch_;\|LogStore log_" src/include/replication/tcp_transport.h`
  在最终树 0 命中；`grep -rn "RaftCore\|core_\|raft_core_\|MutableCore" src/ test/ tools/` 全仓 0 命中。

### 3.3 61 个兼容公有 API

- `ReplicaServer` 公有段共 **65 条声明**：ctor / dtor / deleted copy-ctor / deleted copy-assignment 4 条 +
  **61 个兼容公有 API**（Start/Stop、Raft 操作、快照、硬状态、lease、指标、SQL、peer 观测等）。
- S6 验收（`verify_s6.py`）逐字比较 S6 前后公有段（去注释）：**声明与内联函数体完全一致**；
  21 个既有测试文件 + `tools/bustub-replica`、`tools/replicationd` 对 `ReplicaServer` 的用法未改。
- 与 doc12 的"61 个公有方法"口径一致；区别只是 doc12 计数时把 ctor/dtor 等 4 条排除在外，最终文档统一写作
  "61 个兼容 API（65 条声明）"。

### 3.4 复核命令（只读）

```bash
# 行数
wc -l src/include/replication/raft_node.h src/replication/raft_node.cpp \
      src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp

# 单锁 / 单状态反证（应全部 0 命中）
grep -rn "RaftCore\|raft_core_\|MutableCore" src/ test/ tools/
grep -n "RaftState raft_state_\|std::mutex latch_;\|LogStore log_" src/include/replication/tcp_transport.h

# 61 API 恒等（S6 静态验收脚本，27 项）
python3 artifacts/ci/t16_s6/verify_s6.py . artifacts/ci/t16_s6/before
```

---

## 4. 验证数字（最终树 R6_after）

### 4.1 全量 CI（Linux / WSL2 Ubuntu，g++ 15.2.0，16 vCPU，RelWithDebInfo + Ninja）

| 项 | 结果 | 证据 |
|---|---|---|
| `bash scripts/linux/ci.sh`（非 quick） | **14/14 阶段 PASS**，308s（2026-11-27 19:45–19:51） | `artifacts/ci/t16_s6/logs/ci_full_run4.log`、`ci_full.status.txt` |
| unit tests | **38 target / 每阶段 213 用例**，base + ASan + TSan + UBSan 四构建 = **852 次用例执行，0 失败** | `artifacts/ci/t16_s6/logs/tmp_full/`（164 个 stage 日志） |
| layer check | `[layers] ok：core 不依赖 test harness` | 同上 |
| docs check | `[docs-lint] ok：57 个文件`（本报告落盘后为 58） | 同上 |
| format check | skipped（clang-format 未安装，非真实通过） | 同上 |
| online backup | PASS（`verify_backup.sh`） | 同上 |
| p4 / p5 drills | PASS | 同上 |
| stress | PASS（repeat + shuffle，×10） | 同上 |
| ASan | **0 报告** | `ci_full_run4.log` |
| TSan | **0 races**（38 target） | `ci_full_run4.log` |
| UBSan | **0 runtime error** | `ci_full_run4.log` |
| Valgrind | **0 error / 0 leak** | `ci_full_run4.log` |
| coverage（`src/replication`） | **79.9% 行 4264/5335；92.0% 函数 389/423**（门槛 79.0%） | `ci_full_run4.log` |
| quick CI | **7/7 PASS**（80s）：build / unit 38 target / layer / docs / format skipped / backup / stress ×10 | `artifacts/ci/t16_s6/logs/ci_quick.log` |

### 4.2 关键测试与补充回归

| 组 | 结果 |
|---|---|
| S6 指定的 5 个关键 target | election 4 + multi_node 6 + linearizability 7 + chunked_snapshot 9 + log_replication 9 = **35/35 PASS**（`logs/key_tests.log`） |
| RaftNode 单测补充 | `raft_node_test` 23/23 + `raft_state_test` 9/9 + `transport_port_test` 4/4 = **36/36**（`artifacts/ci/t14_s5e/logs/`） |
| 生命周期回归 | `s4_lifecycle_regression_test` **7/7**（T05T 新增；未进 `ci.sh TARGETS`） |
| 时序稳定性 | `multi_node_test --gtest_repeat=10` 全绿（S5d/S5e 记录）；`tcp_robustness_test` ×10、`replication_protocol_test` ×10（full CI stress 阶段） |
| 多进程演练 | `verify_p4.sh`、`verify_p5.sh`（SOAK 20s）、`verify_backup.sh` PASS（full CI） |

### 4.3 与 S4 入口基线的数字对比

| 指标 | S4 入口（doc19，t06_linux_ci） | Phase 4 最终（R6_after） |
|---|---|---|
| 全量 CI | 14/14 PASS | **14/14 PASS** |
| target / 每阶段用例 | 38 / 213（852 次执行） | **38 / 213（852 次执行）** |
| coverage 行 | 79.7%（4138/5193） | **79.9%（4264/5335）** |
| coverage 函数 | 93.0%（356/383） | **92.0%（389/423）** |
| TSan / ASan / UBSan / Valgrind | 0 / 0 / 0 / 0 | **0 / 0 / 0 / 0** |

> 行 / 函数分母变化来自 S5b–S6 的方法体迁移与结构删除（`src/replication` 统计范围不变）。

### 4.4 Windows 侧（S4 入口 + T18 post-S6 复验）

- **S4 入口（2026-11-27 12:50，`t02w_post_t06`）**：**181 executed = 177 passed + 4 skipped / 0 failed**，
  39/39 测试 exe 相对 pre-T06 全部变化；构建 0 error / 0 warning（doc19 §7.1）。
- **S4–S6 之后（T18，2026-11-27 20:18–20:37）**：`build/` 已重建（all 22/22 + 39 target 63/63 +
  build-tests 44/44 步，**0 error / 0 warning**；82 个测试 exe + 13 个工具全部重建，源码零漂移，
  复跑 `no work to do`）。
- **3 轮复验（39 target / 181 用例）**：

| 轮次 | executed | passed | failed | skipped | 说明 |
|---|---|---|---|---|---|
| R1 | 181 | 177 | 0 | 4 | 与 post-T06 基线逐 target 计数一致 |
| R2 | 181 | 176 | 1 | 4 | 唯一失败：`LogReplicationTest.TcpAsyncBatchingBeatsSync` 墙钟 benchmark（`async_ms < 2×sync_ms`；同测试的确定性断言 `async_sends < sync_sends/2` 每轮通过） |
| R3 | 181 | 177 | 0 | 4 | 与 R1 一致 |

- **POSIX-only 口径**：34 个用例编译排除（`#ifndef _WIN32`）、4 个 runtime skip、1 个 Windows-only stub；
  Linux 214 用例 = Windows executed 181 − 1 stub + POSIX-only 34，恒等式成立。
- **唯一 flake 的孤立复验**：`log_replication_test.TcpAsyncBatchingBeatsSync` repeat10 = **9/10 PASS**；
  失败一次 `async_ms=124.96`（通过轮中位数 15.86ms），属调度噪声；测试源码自 post-T06 后未改。
- **结论**：Windows post-S6 **功能测试通过**（构建 0 error，3 轮中 2 轮全绿、1 轮仅 1 个墙钟 benchmark flake）；
  **不声称"Windows 零 flake"**。证据：`artifacts/ci/t18_windows_post_s6/summary.json`、`table_per_target.md`。

### 4.5 失败与 flake 登记（不隐瞒）

S6 收尾期间共跑 4 次全量 CI，前 3 次各有 **1 个阶段**红，均为**既有测试的时序窗口**而非 S6 引入：

| 运行 | 时间 | 结果 | 唯一失败点 |
|---|---|---|---|
| run1 | 18:37–18:59 | FAILED（13/14） | TSan 阶段 `raft_p0_regression_test`：断言窗口 + `InMemoryRaftTransport::append_calls` 非原子写 |
| run2 | 19:12–19:25 | FAILED（13/14） | ASan 阶段**同一测试同一断言**（ASan 不检测竞争却同点失败 → 证明是时序而非产品竞态） |
| run3 | 19:31–19:44 | FAILED（13/14） | TSan 阶段 `replication_concurrency_test` 选举超时（慢速 + 高负载下的时序 flake） |
| run4 | 19:45–19:51 | **PASS（14/14）** | — |

排除证据：`artifacts/ci/t16_s6/TSAN_FLAKE_ANALYSIS.md`（含 build-tsan ×20 复现率、`codegen_ab/` 目标码
逐符号尺寸对比：Raft 算法路径指令不变，差异仅为构造/析构内联位置）。

**后续修复（T17，2026-11-27 20:30）**：按 `TSAN_FLAKE_ANALYSIS.md` §5 的建议只改测试 / 测试替身
（`in_memory_raft_transport.h` 4 个计数改 `std::atomic<int>`；`raft_p0_regression_test.cpp` 两处断言改
`WaitUntil`），修复前 12 次 TSan 复现 6 race/5 失败 → 修复后 build-tsan **80 次迭代 0 warning/0 失败**、
build-linux 40 次迭代 + ASan 20 次迭代全绿。证据 `artifacts/ci/t17_tsan_flake/`。该修复不涉及生产代码。

### 4.6 最终树之后的补验（T17 / T18）

| 项 | 状态 | 说明 |
|---|---|---|
| T17 测试 flake 修复 | ✅ 完成 | 只改 2 个测试文件；见 §4.5 末段；`artifacts/ci/t17_tsan_flake/`（含 before/after 哈希与 `final.diff`） |
| T18 Windows post-S6 重建 + 39 target | ✅ 完成（20:37） | 构建 22/22+63/63+44/44 步 0 error/0 warning；R1/R2/R3 = 177/0/4、176/1/4、177/0/4；唯一 flake 是墙钟 benchmark；`artifacts/ci/t18_windows_post_s6/` |

> 两项补验均未修改 `raft_node.*` / `tcp_transport.*` 四个核心文件（SHA256 仍等于 R6_after，见 §7.2）。

---

## 5. 测试矩阵与覆盖

- **测试文件 40 个**：`test/replica/` 8 个 + `test/recovery/` 32 个。
- **`ci.sh TARGETS` 38 个**；不在 CI 的 2 个：`log_recovery_test`（1 例，S4 入口已手工 PASS）、
  `s4_lifecycle_regression_test`（7 例，S5a/S5c/S5d/S5e 各阶段手工跑过，未进 CI）。
- **Phase 4 相关新增 / 扩写**：`raft_node_test` 23 例、`raft_state_test` 9 例、`raft_p0_regression_test` 6 例、
  `s4_lifecycle_regression_test` 7 例、`transport_port_test` 4 例；`test/replica/` 现有 **73 个 TEST 宏**
  （其中 66 个在 CI）。
- **覆盖重点**：选举 / PreVote / 分区 / 对称双 leader / 日志复制 / 线性一致读 / 分块快照 / 压缩 / 崩溃矩阵 /
  WAL 恢复 / 幂等 / Transport Port / RaftNode 纯函数与生命周期。
- **已知未覆盖**：P0-2（append+WAL 顺序）无定向回归；非幂等状态机下的快照标号一致性（R-SNAP-10）无测试；
  lease 非法配置被拒（R-INV-14）无测试；`sql_state_machine_test` 的 SQP4 文件级 e2e 仍缺。

---

## 6. 残余风险与未闭环项

> 状态：✅ 已闭环 / 🟨 部分 / ❌ 仍开放。级别沿用 doc13（P0 安全 > P1 并发/契约 > P2 防御/观测 > P3 记录）。

| ID | 级别 | 状态 | 说明 / 影响 | 建议 |
|---|---|---|---|---|
| R-WIN-01 | **P1** | ✅ 关闭（T18） | Windows post-S6：构建 22/22+63/63+44/44 步 0 error/0 warning，82 个测试 exe + 13 工具全部重建、源码零漂移；3 轮 39 target/181 用例 = 177/0/4、176/1/4、177/0/4；POSIX-only 34 编译排除 + 4 runtime skip + 1 stub 已登记 | 若后续要求"零 flake"，按 R-WIN-02 处理 benchmark 断言 |
| R-WIN-02 | P2 | 🟨 已归因 | `log_replication_test.TcpAsyncBatchingBeatsSync` 用墙钟比值断言（`async_ms < 2×sync_ms`），Windows 调度噪声下 1/3 轮失败（孤立 repeat10 = 9/10，失败轮 async 124.96ms vs 通过中位数 15.86ms）；同测试确定性断言（socket round-trip 数）始终通过；测试源码自 post-T06 未改 | 后续把该 benchmark 改为"轮次数/可重试阈值"或标记 `DISABLED_`/soft-fail；不阻塞 Phase 4 交付 |
| R-FLAKE-01 | P2 | ✅ 已修复（T17） | 原 sanitizer 阶段 flake：`raft_p0_regression_test` 断言窗口 + `InMemoryRaftTransport` 计数器非原子；T17 只改测试替身/测试（2 文件），修复后 TSan 80 次迭代 0 warning/0 失败、ASan 20 次全绿；T18 的 3 轮 Windows 复验中 `raft_p0_regression_test` 均 6/6 通过 | 不需要生产代码改动；建议下一轮全量 CI 复跑确认 |
| R-T09-01 | **P1** | ❌ 开放 | `R-SNAP-10`：`SnapshotService::TakeSnapshot` 先读 `last_applied` 再 `SerializeToFile`，读标号与序列化之间没有 `apply_mutex_` 串行窗口；非幂等状态机可能出现"标号落后于内容" | Phase 5 前置：`apply_guard`（或等价串行）+ T-05 测试 |
| R-T09-02 | P2 | ❌ 开放 | `R-INV-06`：no-op WAL 落盘失败分支只降级、不回滚内存 `log_`；重启前后 `LastIndex` 可能不一致 | 与 R-T09-01 同批修（`log_.TruncateFrom`）+ T-15 测试 |
| R-T09-03 | P2 | ❌ 开放 | `R-INV-09`：多数派计算里 leader 自身进度用 `log_.LastIndex()` 而非 `persisted_index_`；单节点 / 自回包场景 commit 可能越过 WAL 持久点 | Phase 5 修 `MajorityIndexLocked` self 进度 + 定向测试 |
| R-T14-01 | P2 | ❌ 未执行 | T14（R5：lease / ReadIndex / 多数派确认）未落地：`R-INV-11`（ReadIndex ack 只看 term）、`R-INV-12`（注释）、`R-INV-13`（端口 sentinel）、`R-INV-14`（lease 参数未校验、`max_clock_drift_ms_` 无读取）、`R-INV-15`（三套多数派语义） | Phase 5 评估；Phase 4 交付**不声称** lease/ReadIndex 安全性增强 |
| R-CI-01 | P3 | 🟨 | `ci.sh TARGETS` = 38，`log_recovery_test`、`s4_lifecycle_regression_test` 未进 CI | 补 target（+2）并复跑 quick/full |
| R-B5-01 | P3 | 🟨 已决策 | B5 性能取舍：`log_append_latch_` 覆盖阻塞式 `wal_writer_->Append`（含 fsync），并发 Propose 串行化、组提交收益受限；按 doc15 §9.3-4 接受（方案 A），`raft_node.h` 已写"不得为吞吐撤锁" | Phase 5/6 用基准评估方案 B（需磁盘格式版本号） |
| R-SNAP-05/06 | P3 | 🟨 | staging 只按 `last_index` 做键；早退 `installed=true` 语义无注释；doc19 §9 已豁免到 Phase 5/6 | 随 Phase 5 快照改造补注释 / 键 |
| R-ROLL-01 | P3 | 🟨 | R4–R6 只有 4 文件 before/after + diff，没有整树快照；整树回滚点最近的是 R3_after（227 文件）+ patches + T05T 增量 | 若需要长期保存，把各步 4 文件快照保留在 `artifacts/ci/<step>/before`（现状即如此，勿清理 artifacts） |
| R-HYGIENE-01 | P3 | 🟨 | 仓库根有 136 KB 的 `test_logreplication.log`（测试残留，非源码；不在本次 docs 写范围） | 由 lead 决定清理 / 归档 |

---

## 7. 回滚点

### 7.1 回滚链

| 基线 | 位置 | 覆盖范围 | 用途 / 状态 |
|---|---|---|---|
| **R0** | `artifacts/rollback/R0_20261127/` | 11 个复制层关键文件（00:21） | 历史参照；已被 R0b 取代，**不再作为 S4+ 回滚点** |
| **R0b** | `artifacts/rollback/R0b_20261127/` | 226 文件（13 目录，08:52） | pre-T04 整体回滚点；`sha256sum -c` 226 OK |
| **R3_after** | `artifacts/rollback/R3_after_20261127/` | 227 文件 + `patches/`（15:24） | **S4 入口整树基线**；`R4a_before = R3_after + patches/T05T_on_R3_after.diff` |
| **R4b_before** | `artifacts/ci/t08_s4b/before/` | 4 文件（S4a 完成树） | S4b 回滚 |
| **R5a/R5b/R5c/R5d/R5e_before** | `artifacts/ci/t10_s5a/before/`、`t11_s5b/before/`、`t12_s5c/before/`、`t13_s5d/before/`、`t14_s5e/before/` | 各 4 文件 | S5a–S5e 每步回滚；另有 `%TEMP%\t10_backup` … `t14_backup` 同内容 |
| **R6_before** | `artifacts/ci/t16_s6/before/` | 4 文件（S5e 完成树） | S6 回滚；`%TEMP%\t16_backup` 同内容 |
| **R6_after（最终核心树）** | 当前工作区；哈希见 `artifacts/ci/t16_s6/after.sha256`、`tree_before_build.sha256` | 4 个核心文件 | 最终交付状态（S4–S6 的产物） |
| **T17 之后（测试层）** | `artifacts/ci/t17_tsan_flake/before/`、`after.sha256`、`final.diff` | 2 个测试文件（`in_memory_raft_transport.h`、`raft_p0_regression_test.cpp`） | R6_after 之后的测试 flake 修复；**不影响核心 4 文件哈希** |

> 回滚粒度：① 回到 R6_after = 恢复上述 4 个核心文件（测试文件保持 T17 后的版本即可，二者正交）；
> ② 回到 T17 之前 = 额外恢复 `artifacts/ci/t17_tsan_flake/before/` 的 2 个文件；
> ③ 回到 R3_after / R0b = 见对应 MANIFEST 的整树恢复 + patches。

### 7.2 最终树 4 文件 SHA256（R6_after）

```text
d84264e8db8fd63380e91f3e0bc7d0f158e97dfb2ae768762d71a10b16b19a86  src/include/replication/raft_node.h
d757cc5dac94b0dc6f2493eb12fa047950834d2a2f775776c08f428189a28eca  src/replication/raft_node.cpp
193826625e5ce3f2d6740d478fc4e1d4ba52a884e582dd5eb97caa9c3e0ff126  src/include/replication/tcp_transport.h
01f49201ff732e5541a3bb61a6ada8da61970b2437f39e7dbd6c1de6f34603d7  src/replication/tcp_transport.cpp
```

### 7.3 恢复命令示例

```bash
# 回到 S6 之前的 S5e 完成树（R6_before）
cp artifacts/ci/t16_s6/before/raft_node.h     src/include/replication/
cp artifacts/ci/t16_s6/before/raft_node.cpp   src/replication/
cp artifacts/ci/t16_s6/before/tcp_transport.h src/include/replication/
cp artifacts/ci/t16_s6/before/tcp_transport.cpp src/replication/

# 回到任一 S5 步骤（以 S5d 前为例：R5d_before）
cp artifacts/ci/t13_s5d/before/raft_node.h     src/include/replication/
cp artifacts/ci/t13_s5d/before/raft_node.cpp   src/replication/
cp artifacts/ci/t13_s5d/before/tcp_transport.h src/include/replication/
cp artifacts/ci/t13_s5d/before/tcp_transport.cpp src/replication/

# 回到 S4 入口（R3_after，整树 227 文件）
cp -r artifacts/rollback/R3_after_20261127/files/. .
# 再叠加 S4-B0-1（T05T）增量：
cd artifacts/rollback/R3_after_20261127/files && \
  git apply -p1 ../../patches/T05T_on_R3_after.diff   # 或 WSL: patch -p1 --batch
```

> 恢复后按 `artifacts/ci/<step>/after.sha256` 校验；构建目录需重新配置 / 重建（仓库无 git，按文件快照回滚）。

---

## 8. 文档回填清单（本次 docs-only 任务）

| 文档 | 回填内容 |
|---|---|
| `00_总纲.md` | §1 登记文档 12–20；§3 能力边界更新为最终测试数字 |
| `11_Phase1-6检查与剩余问题.md` | Phase 4 状态 ✅；RaftNode / SnapshotService 完成；测试 / coverage / CI 数字；§9 下一步改为 Phase 5/6 |
| `12_RaftNode拆分方案.md` | §0.0 最终状态：S1–S6 全部执行、最终行数、61 API、单锁 / 单状态、验证数字 |
| `13_RaftNode风险审查.md` | §0.0 最终状态：P0/P1 风险闭合情况与仍开放项（R-SNAP-10 / R-INV-06 / R-INV-09 / R-INV-11..15） |
| `14_Phase4已完模块审核.md` | §0.0 最终状态：S1/S2 结论仍成立；S4–S6 已完成，本文"No-Go / 不进 S4"为历史结论 |
| `15_Raft锁序与线程契约.md` | §0.0 最终状态：10 条 C15 契约已落 `tcp_transport.h` 文件头；S5 各步 token 等价；锁清单不变 |
| `16_Phase1-4修改文件清单.md` | §0.0 最终状态 + B1–B10 最终状态；S4a–S6 行不再标"未开始"；G6/G7 关闭 |
| `17_Phase4后续执行计划.md` | §0.0 执行结果（T01–T18 计划 vs 实际）；偏差登记（T09 / T14 未执行等） |
| `18_Phase4终审.md` | §0.0：Gate-A PASS 仍有效；其 "S4 = NO-GO" 已被 doc19 条件性 GO + T05T/BL 闭环取代 |
| `19_S4入口终审.md` | §0.0：条件性 GO 的两项前置已闭环；S4–S6 完成；最终 coverage / CI 数字取代其 79.7% 基线 |
| `20_Phase4完成报告.md` | 本文件（汇总 + 残余风险 + 回滚点） |

---

## 9. 证据索引

| 内容 | 位置 |
|---|---|
| S4b（所有权迁移） | `artifacts/ci/t08_s4b/`（README、before/、changes.patch、verification.txt、gdb 证据） |
| S5a / S5b / S5c / S5d / S5e | `artifacts/ci/t10_s5a/`、`t11_s5b/`、`t12_s5c/`、`t13_s5d/`、`t14_s5e/`（各含 before/、after.sha256、verify 脚本 / 等价性日志、测试日志、SUMMARY / verification） |
| S6（解散 + 收口） | `artifacts/ci/t16_s6/`（SUMMARY、final.diff、`public_api_61.txt`、`linecounts.txt`、`verify_s6.py` 27/27、codegen_ab、TSAN_FLAKE_ANALYSIS、`logs/tmp_full/` 164 stage 日志） |
| 全量 CI 最终结果 | `artifacts/ci/t16_s6/logs/ci_full_run4.log`、`ci_full.status.txt`、`ci_full_run4.env.txt` |
| T17 测试 flake 修复 | `artifacts/ci/t17_tsan_flake/`（README、before/after 哈希、`final.diff`、TSan/ASan/Linux 重复日志） |
| T18 Windows post-S6 | `artifacts/ci/t18_windows_post_s6/`（`REPORT.md`、`summary.json`、`table_per_target.md`、`tests/run{1,2,3}` XML + 日志、`flake_logreplication/repeat10`） |
| 回滚基线 / 补丁 | `artifacts/rollback/R0_20261127/`、`R0b_20261127/`、`R3_after_20261127/`、`patches/` |
| 文档 lint | `python3 scripts/lint_docs.py`（本报告落盘后 58 个文件 PASS） |

---

## 10. 边界（不能声称的内容）

1. **不能声称"零 flake / 全平台全绿"**：Windows post-S6 3 轮中 1 轮只有 1 个墙钟 benchmark flake（R-WIN-02），
   T17 修完的 sanitizer flake 尚未在下一轮全量 CI 复验；本报告对 Linux/WSL 全量 CI 与 Windows 功能测试签字，
   不对"零 flake"签字。
2. **不能声称"所有已知风险清零"**：R-SNAP-10 / R-INV-06 / R-INV-09 / R-INV-11..15 仍开放（§6）；
   测试层 flake 已由 T17 修复、Windows 唯一 flake 已归因（R-WIN-02）。
3. **不能声称"Phase 5/6 完成"**：`ReplicaConfig/Builder/ReplicaApp`、`ObjectStore` Port 仍未开始（doc11 §5/§6）。
4. **不能声称"生产级分布式 SQL"**：SQL 复制仍是命令级 MVP、SQL RPC 无版本协商、大库流式快照 / PITR / mTLS /
   多租户 / 成员变更均未实现（与 `00_总纲` §3 口径一致）。
5. **不能声称"等价性 = 全行为等价"**：S5 的等价性是"方法体 token 级 + 既有测试全绿"口径；clamp / 失败路径等
   已记录的行为差异见 doc14 §5.3（`AdvanceCommitIndex` clamp 是有意修复，不属于纯移动）。
