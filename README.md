# BusTub + Raft 复制层（个人项目）

> 在 CMU BusTub 单机存储引擎上补 **Raft 单组复制 + SQL 命令复制 + WAL/快照恢复 + 归档/PITR**；
> 用 3 节点真实进程、28 个崩溃点、**58 target / 559 例**验证边界；网络分区/丢包/延迟由进程级代理与 netns + tc netem 混沌矩阵补充验证。
>
> **边界**：个人项目，单 Raft 组、静态成员、无 TLS、真实 S3 未验证。定位是“可复制、可恢复、可验证”的存储内核，不按工业数据库宣传。

## 是什么 / 不是什么

- **底座**：BusTub 的缓冲池、B+ 树、MVCC、WAL、执行器。
- **新增**：Raft 复制层（选举/日志/commit/ReadIndex）、SQL 命令复制层（事务命令进 Raft 日志）、恢复与归档层（WAL/HardState/快照/PITR/ObjectStore）。
- **不是**：多 Raft / 分片、动态成员变更、真实 S3、通用数据库。

## 架构

```mermaid
flowchart LR
  C["bustub-sql-client"] --> T["TcpTransport<br/>wire v3"]
  T --> S["ReplicaServer"]
  S --> Q["SqlReplicaService"]
  Q --> R["RaftNode"]
  R --> W["WalWriter / WalLog"]
  R --> F["followers<br/>AppendEntries"]
  R --> H["StateMachineHost"]
  H --> M["SqlCommandStateMachine"]
  M --> B["BusTub<br/>catalog / B+tree / MVCC"]
```

**主链**：SQL → `SqlCommand` → Raft 日志 → WAL（fsync）→ 多数派 commit → apply → BusTub。
**三条支路**：快照（`snap-N` + 64 KB 分块安装）、恢复（快照 + WAL + HST1）、归档/PITR（ObjectStore 旁路）。

## 证据数字（2026-12-02 P2 收口）

| 数字 | 含义 |
|---|---|
| **58 target / 559 例** | 默认 CI：553 PASS + 6 SKIP（原 552 + 新增 7 个 linearizability 用例）；另 8 个 legacy target / 35 例由独立 job 覆盖 |
| **84.7%** | `src/replication` 行覆盖（7890/9317，门禁 ≥83.7%） |
| **28 崩溃点** | 25 个 `fork`+`_exit(9)` 真崩 + 3 个等价覆盖 |
| **0.63 s RTO** | kill -9 leader → 新 leader 首次成功 ACK（3 次中位，WSL2 单机 3 进程） |
| **sanitizer** | ASan / TSan / UBSan 各 58/58 target，0 告警 |
| **Windows** | 501 例 = 443 PASS / 57 SKIP / 1 个平台边界失败（PITR e2e 的 `std::system` 引号路径） |
| **混沌验证** | KV+proxy 7 场景 × 3 seeds = **21/21**；netns+netem 4/4（root）；SQL 4/4（含 dedup COUNT=100）；详见 [混沌测试与线性一致性](docs/混沌测试与线性一致性.md) |

> 历史口径（552、64/567、65/572）只在文档里解释，不作为当前数字。网络混沌结果为 2026-12-17 实测；Windows 未运行 netns/netem 与 SQL 混沌。

## 5 分钟跑起来（WSL2 / Linux）

```bash
# 构建
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)"

# 5 幕演示：3 节点启动 → SQL 写 → kill follower/leader + 重启追平
# → 快照 + file:// 归档 + PITR → /readyz /metrics / FENCE 负例
bash scripts/demo/showcase_system.sh --pace 1

# 全功能（5 幕 + 事务/ABORT/read-your-writes/follower read/apply lag）
bash scripts/demo/showcase_full.sh --ci --out artifacts/demo_full/run1
```

预期：`RESULT: PASS`；全功能两套合计 **111/111 断言**（5 幕 84 + SQL/Raft 27），约 16s。
最小门禁：`bash scripts/linux/ci.sh --quick`（含 `chaos smoke`：healthy seed=1）；端到端 PITR：`bash scripts/linux/verify_pitr.sh`（11–13s、64 条断言）。网络混沌手动/夜间：`bash scripts/linux/verify_chaos.sh --scenarios healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter --seeds 1,2,3 --out /var/tmp/chaos-verify --work-root /var/tmp/chaos-work`；netns 需 root，SQL 用 `--backend sql`。

## 一条 SQL 写的 6 步

1. **接入**：wire v3 发 `SqlRequest`（`client_id/request_id/txn_id/sql`），先 `kProtocolHello` 协商版本。
2. **门面**：`HandleSql` 判角色与 FENCE；非 leader 直接回 `not_leader`。
3. **提案**：`SqlCommand` 进 Raft 日志；`WalWriter` 500µs 合并上层任务后落盘，`Append` 返回 true ⇔ 已 fsync。
4. **复制/提交**：`AppendEntries` 到多数派，只提交**当前任期**条目，推进 `commit_index`。
5. **应用**：`ApplyCommitted` → `SqlCommandStateMachine::Apply`（`request_id` 去重 → 执行 → 失败 FENCE）。
6. **返回**：ACK 四条件——本节点是 leader、已 fsync、多数派 match、本机已 apply。

> 组提交的边界：`WalWriter` 在 500µs 窗口内合并上层任务，`WalLog::AppendBatch` 把整批记录拼进 buffer，**段内一次 `write+fsync`，跨段每段一次**；fsync-before-ACK 语义不变。

## 三个取舍

| 取舍 | 选择 | 为什么 |
|---|---|---|
| 复制什么 | **SQL 命令**，不复制物理页 | BusTub 的 `LogRecovery` 主要 redo table heap，B+tree 索引页没有完整 WAL；命令复制让 follower 重执行，索引/catalog 自然维护；代价是依赖执行确定性 |
| 一致性范围 | **单 Raft 组 + 静态成员** | 先把单组复制/恢复做对（28 崩溃点、FENCE、PITR）；多 Raft/分片没做 |
| 归档位置 | 快照/WAL **旁路归档** | 不占写路径；PITR 离线读归档恢复；`file://` 已验证，真实 S3 未验证 |

## Known issues

1. **约 3% 产品竞态（未修）**：`SetStateMachine` 替换/析构与 raft 线程 `ApplyBatch` 并发；CI 最多 3 次重试隔离，TSan 0 不代表没有逻辑竞态。
2. **Windows 非全绿**：501 例 = 443 PASS / 57 SKIP / 1 平台边界失败（PITR e2e 的 `std::system` 引号路径，脚手架限制）；8 个 POSIX-only target 零用例。
3. **真实 S3 未运行时验证**：有 `ObjectStore` 抽象与 S3 编译开关（默认 OFF），归档 e2e 走 `file://`。
4. **legacy 不在默认构建**：8 target / 35 例由 `ci_legacy.sh` 独立跑，不进 sanitizer/coverage。

## 性能基准

- **脚本**：[`scripts/bench/perf_bench.py`](scripts/bench/perf_bench.py)（Python 3 标准库，零第三方依赖）；参数与验收见 [`scripts/bench/README.md`](scripts/bench/README.md)
- **复现**：`python3 scripts/bench/perf_bench.py --phase all --repeats 3 --out-dir artifacts/perf/20261201`
- **结果**：[`artifacts/perf/20261201/summary.md`](artifacts/perf/20261201/summary.md)：RTO 中位 630.95 ms（3 次 630.95 / 507.22 / 667.22），C=1 p50 8.65 ms / p99 9.51 ms，C=16 270.3 ops/s（仅存档）
- **口径**：WSL2 单机 3 进程 loopback + ext4 + 单 Raft 组；换机器/跨机必须重测，不能外推

## 继续读

| 时间 | 去哪 |
|---|---|
| 10 分钟 | [代码阅读地图](docs/代码阅读地图.md)：写主链 + 旧→新文件去向表 |
| 30 分钟 | [HOW_TO_RUN.md](HOW_TO_RUN.md) → [数据流图](docs/整合/41_文件结构与数据流图.md) → [SLO/一致性契约](docs/整合/32_系统SLO与一致性契约.md) |
| 想看验证 | [P2 完成报告](docs/整合/51_P2完成报告.md)、[崩溃矩阵](docs/整合/34_崩溃矩阵与恢复语义.md) |
| 想复现测试 | [测试教程：从单测到崩溃注入](docs/测试教程_从单测到崩溃注入.md)：单测 / CI / sanitizer / 崩溃注入 / 3 节点 e2e / 性能基准 |
| 想看网络混沌 | [网络混沌与线性一致性](docs/混沌测试与线性一致性.md)：进程级代理、netns/tc netem、SQL 去重、ok/failed/unknown 语义 |
| 想看结构 | [系统总体结构](docs/整合/36_系统总体结构.md)、[关键执行链](docs/整合/52_关键执行链逐行分析.md) |

## Credits

本项目基于 CMU 15-445/645 的 BusTub 课程代码，上游 README（含学术诚信警告）见 [docs/upstream_bustub_README.md](docs/upstream_bustub_README.md)。
请勿将课程实现公开传播。
