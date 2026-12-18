# BusTub + Raft 复制层

在 CMU 15-445/645 BusTub 单机存储引擎上实现的复制与恢复模块：单组 Raft 共识、SQL 命令复制、WAL / 快照恢复、旁路归档与 PITR。

- **课程底座**：BusTub 的缓冲池、B+ 树、MVCC、WAL、执行器。
- **新增部分**：`src/replication/`、`src/bustub_replica/`、`src/include/{replication,bustub_replica}/`、`tools/`、`test/recovery`、`test/replica`、`scripts/`。
- **项目范围**：单 Raft 组、静态成员、无 TLS、真实 S3 未验证；个人项目，不是生产级数据库。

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

- **写路径**：客户端 SQL → wire v3 帧 → `ReplicaServer::HandleSql` → `SqlReplicaService::Handle` → `SqlCommand` → `RaftNode::Propose` → `WalWriter` / `WalLog`（fsync）→ `AppendEntries` 多数派 → commit → `ApplyCommitted` → `SqlCommandStateMachine::Apply` → BusTub；完成 WAL fsync、多数派提交与本机 apply 后才返回成功。
- **复制单位**：SQL 命令（BEGIN / COMMIT / ABORT / DML），不是物理页；follower 重新执行同一命令序列，由执行器维护 catalog 与索引。
- **读路径**：只读 SQL 默认由 leader 走 ReadIndex（`raft_read.cpp` / `sql_replica_service.cpp`）；`sql_state_machine` 负责请求幂等和去重窗口。
- **旁路**：快照生成/发布/分块安装（`snapshot_store.cpp`、`snapshot_service.cpp`、`raft_snapshot.cpp`）、启动恢复（`raft_recovery.cpp` + WAL + HardState）、归档与离线 PITR（`archive_coordinator.cpp`、`replica_archive_service.cpp`、`tools/bustub-pitr`）。

## 代码结构

| 路径 | 内容 |
|---|---|
| `src/replication/` | wire 编解码、TCP 传输、服务端与客户端 RPC、Raft（选举/复制/提交/读/快照/恢复）、WAL、快照存储、归档、指标与配置 |
| `src/bustub_replica/` | `SqlCommand`、SQL 状态机与快照（SQP6）、`SqlReplicaService`、`ReplicaBuilder` / `ReplicaApp`、归档协调、BusTub 存储适配 |
| `src/include/{replication,bustub_replica}/` | 上述模块的接口、消息类型与不变量注释 |
| `src/{buffer,storage,execution,planner,optimizer,concurrency,recovery,binder,catalog,common,type}/` | BusTub 课程内核 |
| `src/legacy/` | 已停用的 legacy `ReplicatedWal` harness，默认构建不编译 |
| `tools/` | `bustub-replica`、`bustub-sql-client`、`bustub-pitr`、`raftctl`、`lincheck`、`showcase` 等命令行工具 |
| `test/recovery`、`test/replica`、`test/optimizer` | 复制/恢复/崩溃注入/混沌、SQL 复制/e2e、优化器规则测试；其余为课程测试 |
| `scripts/` | 构建、CI、演示、基准、混沌与验证脚本 |
| `docs/` | 设计、数据流、代码阅读地图、测试与恢复报告（见下方“文档”） |

## 构建与运行（WSL2 / Linux）

```bash
# 构建
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)"

# 快速自检（构建 + 单测 + 压测 + chaos smoke）
bash scripts/linux/ci.sh --quick

# 3 节点复制演示：写 SQL → kill follower/leader + 重启追平 → 快照 + file:// 归档 + PITR
bash scripts/demo/showcase_system.sh --pace 1

# SQL shell
./build-linux/bin/bustub-shell
```

完整环境、常见问题与 Windows 步骤见 [`HOW_TO_RUN.md`](HOW_TO_RUN.md)。

## 测试与验证

- 默认构建覆盖：gtest 单测、组件/e2e、崩溃注入、故障注入、线性一致性、快照/安装原子性、恢复确定性、网络混沌、SQL 复制。
- 主要入口：
  - `bash scripts/linux/ci.sh --quick` / `bash scripts/linux/ci.sh`（full 含 sanitizer、Valgrind、覆盖率、崩溃矩阵、PITR e2e 等，具体阶段以脚本为准）；
  - `bash scripts/linux/verify_pitr.sh`、`bash scripts/linux/verify_chaos.sh ...`；
  - `bash scripts/linux/ci_legacy.sh`（legacy harness，单独 job，默认构建不编译）。
- 复现步骤与判读方式见 [`docs/测试教程_从单测到崩溃注入.md`](docs/测试教程_从单测到崩溃注入.md)；当前验证矩阵与报告见 [`docs/整合/51_P2完成报告.md`](docs/整合/51_P2完成报告.md)、[`docs/混沌测试与线性一致性.md`](docs/混沌测试与线性一致性.md)。

## 文档

| 文档 | 内容 |
|---|---|
| [`HOW_TO_RUN.md`](HOW_TO_RUN.md) | 编译、测试、demo、SQL shell、排障 |
| [`docs/代码阅读地图.md`](docs/代码阅读地图.md) | 按数据流读主链（10 分钟版）与拆分去向 |
| [`docs/测试教程_从单测到崩溃注入.md`](docs/测试教程_从单测到崩溃注入.md) | 单测、CI、sanitizer、覆盖率、崩溃注入、e2e、基准 |
| [`docs/整合/36_系统总体结构.md`](docs/整合/36_系统总体结构.md) | 分层、线程、锁、磁盘格式 |
| [`docs/整合/41_文件结构与数据流图.md`](docs/整合/41_文件结构与数据流图.md) | 写链与快照/恢复/归档支路 |
| [`docs/整合/32_系统SLO与一致性契约.md`](docs/整合/32_系统SLO与一致性契约.md) | 写确认条件、一致性契约与故障模型 |
| [`docs/整合/34_崩溃矩阵与恢复语义.md`](docs/整合/34_崩溃矩阵与恢复语义.md) | 28 个崩溃点与恢复语义 |
| [`docs/整合/51_P2完成报告.md`](docs/整合/51_P2完成报告.md) | 当前构建与验证报告 |
| [`docs/整合/52_关键执行链逐行分析.md`](docs/整合/52_关键执行链逐行分析.md) | 写路径/选举/复制/快照逐段分析 |
| [`docs/指标说明.md`](docs/指标说明.md) | HTTP 端点与指标 |
| [`docs/项目文件地图.md`](docs/项目文件地图.md) | 目录地图与文件整理规则 |
| [`docs/README.md`](docs/README.md) | 全部技术文档索引 |

## 已知限制

1. `SetStateMachine` 替换/析构与 Raft 线程 `ApplyBatch` 之间仍有一个约 3% 的竞态未彻底修复（CI 以重试隔离，TSan 0 不代表没有逻辑竞态）。
2. Windows 不是全量通过：存在平台相关的 SKIP 与 1 个 PITR e2e 平台边界失败。
3. 真实 S3 未做运行时验证：有 `ObjectStore` 抽象与 S3 编译开关（默认 OFF），归档 e2e 使用 `file://`。
4. 仅单 Raft 组、静态成员，没有动态成员变更/分片/多租户。
5. legacy `ReplicatedWal` harness 不在默认构建中，测试由独立 job 覆盖。

## Credits

本项目基于 CMU 15-445/645 的 BusTub 课程代码，上游 README（含学术诚信说明）见 [docs/upstream_bustub_README.md](docs/upstream_bustub_README.md)。BusTub 课程代码版权归原作者所有。
