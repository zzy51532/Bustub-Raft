> **2026-11-25 资料校验**：本文是历史版本/旧口径。当前复制层 CI 为 **143 用例、79.0% 行 / 93.0% 函数、TSan 0 races**；SQL 复制为 **28 个单测**。旧文中的 124 用例 / 83.5% / 81.8% / 951 ms 等数字只用于对比，不要当最新答案；当前口径以 `docs/整合/03_分布式与Raft.md` 和 `docs/整合/04_面试与论文.md` 为准；网络混沌与线性一致性专项进展见 [混沌测试与线性一致性](混沌测试与线性一致性.md)、[chaos-v3-contract.md](chaos-v3-contract.md)（2026-12-17）。

# 代码演进对比：基础 replication → 当前版本

> 用途：面试时回答“你相比最初的 replication 代码改了哪些部分、为什么改”。
> 基线按仓库文档里记录的“改造前”状态描述：**已有内存日志/AppendEntries/简单选主和单文件 WAL，
> 但没有 follower 持久化、没有投票持久化、没有快照/组提交/PreVote/CheckQuorum/多进程运维/观测/验证体系**。
> 如果面试官问“基础版到底长什么样”，先说明这是按仓库改造记录定义的基线。
>
> 当前版本不是“重写一遍 Raft”，而是**保留 Raft 语义、补齐正确性/存储/运维/验证四层**，
> 并把测试 harness 和生产网络实现分开。

---

## 0. 一句话总结

基础版解决的是“**进程内/简单网络下日志能复制**”；
当前版本解决的是“**副本先落盘再 ACK、投票先落盘、日志有界、快照可安装、读有明确语义、进程能部署、
故障能被验证**”。改动集中在 8 个部分：

1. 持久化与恢复（follower WAL、hard state、分段 WAL、组提交、快照+尾部恢复）
2. 快照与日志压缩（状态机抽象、v2 快照、分块 InstallSnapshot）
3. Raft 正确性（PreVote、CheckQuorum、只提交当前任期、no-op、严格 ReadIndex、可选 lease）
4. 服务化与网络（独立 `replicationd`、帧协议、连接/背压、SIGTERM、配置/启动校验）
5. 可观测性（metrics、结构化日志、`raftctl`）
6. 安全与运维（token 认证、metrics 回环、故障 RPC 开关、在线备份/恢复）
7. 测试与 CI（故障注入、崩溃矩阵、分区+线性一致、DST、N=5、soak、覆盖率）
8. 代码结构（C2/C3/C4/C12：公共件/分层/记录格式/格式化/文档门禁）

---

## 1. 基线与当前的总览

| 维度 | 基础 replication | 当前版本 | 关键文件 |
|---|---|---|---|
| follower 持久化 | `Apply` 只改内存日志，直接回 ACK | 先写 WAL + fsync，成功才回 ACK；冲突截断同步回退磁盘 | `tcp_transport.cpp`、`wal_writer.cpp`、`wal_log.cpp` |
| 投票持久化 | `current_term/voted_for` 全内存，重启归零 | `HardState` 文件（20B + CRC），投票/抬 term 前 fsync | `hard_state.*` |
| WAL 形态 | 单文件、无界增长 | 分段 `wal-<start>.log` + `CURRENT`，懒切段、整段 GC、段内回退 | `wal_log.*`、`wal_file.*` |
| fsync 模型 | 持锁逐条 fsync | `WalWriter` 专用 IO 线程 + 组提交（500µs 窗口）；`WalLog` 段内一次 fsync | `wal_writer.*` |
| 日志压缩 | 无 | 状态机快照 + `CompactTo`/`CompactWal`；v2 `snap-<index>/{MANIFEST,state.bin}` | `snapshot_store.*`、`state_machine.h` |
| 落后副本 | 只能 AppendEntries 追 | `next_index <= base` 走分块 InstallSnapshot（64KiB/offset/CRC/续传） | `tcp_transport.cpp`、`snapshot_store.*` |
| 选主 | 简单选主/无心跳 | 随机选举超时 + 心跳 + PreVote 两阶段 + CheckQuorum 宽限期 | `tcp_transport.cpp` |
| commit | 可能“多数派有就提交” | 只提交 `TermAt(index)==current_term_`；leader no-op 推进读点 | `AdvanceCommitLocked`、`StartElection` |
| 读 | 无明确线性一致读 | 严格 ReadIndex（读时刻多数派心跳确认）；lease 可选快路径 | `ReplicaServer::Query` |
| 网络/进程 | 简单 TCP/测试 harness | 独立 `replicationd`、帧协议、每连接 worker、背压、优雅停机 | `tcp_transport.*`、`tools/replicationd` |
| 观测 | 无 | `/metrics`、`/healthz`、`/readyz`、JSON/文本日志、`raftctl` | `metrics.*`、`http_server.*`、`log.*` |
| 安全 | 无 | `--auth-token` 握手、`--metrics-bind` 默认回环、`--allow-fault-rpc` 默认关 | `tcp_transport.cpp`、`http_server.cpp` |
| 备份 | 停进程 copy | 在线快照备份 RPC + backup/restore 脚本（RPO=触发点） | `TakeSnapshot` RPC、`scripts/linux/backup_snapshot.sh` |
| 测试 | 少量功能测试 | 143 用例：崩溃矩阵、故障注入、分区+线性一致、DST、N=5、在线备份 | `test/recovery/*`、`scripts/linux/ci.sh` |
| 代码结构 | 重复的 Put/Get/Sync/记录格式 | C2 `raft_types`、C3 `wal_record`、C4 `file_util`、C12 格式化/文档门禁 | `raft_types.h`、`wal_record.*`、`file_util.*` |

> 兼容性：`WAL1`（`WalFile`）与 `WALR`（`WalLog`）两套记录 magic 都保留；帧版本仍为 3；
> `replicated_wal.*` 仍保留为测试 harness，生产网络路径在 `ReplicaServer + TcpTransport`；P2-4 后移入 `src/legacy/replication/`，默认构建 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 不编译（legacy job 用 `scripts/linux/ci_legacy.sh`）。

---

## 2. 持久化与恢复（改动最大）

### 2.1 follower 从“只改内存”到“先落盘再 ACK”

- **基线**：`ReplicaServer::Apply()` 只修改内存 `log_`，然后 `AppendReply{success=true}`；follower 进程没有任何持久化。
- **当前**：
  - `Apply()` 锁内改内存日志 → 锁外 `WalWriter` 落盘 → fsync 成功才回 `success`；
  - 失败时 `persist_errors_++`、`persist_fail` 日志，leader 会重发；
  - 冲突截断时 `WalFile::RewindTo`/`WalLog::TruncateSegmentTo` 同步回退磁盘，避免重启把被覆盖条目“恢复”出来。
- **文件**：`tcp_transport.cpp` 的 `Apply`、`wal_writer.cpp`、`wal_log.cpp`、`wal_file.cpp`。
- **面试点**：“follower 的 ACK 在 fsync 之前还是之后？”——现在必须在之后。

### 2.2 hard state：投票/任期先落盘

- **基线**：`ReplicaState{current_term,voted_for}` 全内存，重启 term 归零、投票记录丢失。
- **当前**：新增 `HardState`（20 字节：magic+version+term+voted_for+CRC32），`tmp→fsync→rename→父目录 fsync`；投票和抬 term 前持久化，失败回滚并拒绝投票。
- **文件**：`src/include/replication/hard_state.h`、`src/replication/hard_state.cpp`。
- **面试点**：“fsync 成功但回复前崩溃会怎样？”——重启后仍记得投过谁，同 term 不会投第二人。

### 2.3 单文件 WAL → 分段 WalLog

- **基线**：只有 `WalFile`（单文件）；日志无限增长，回退只能重写整个文件。
- **当前**：
  - `WalLog` 按 `wal-<start>.log` 分段 + `CURRENT` manifest；
  - 懒切段、整段回收（`TruncateBefore`）、段内回退（`TruncateSegmentTo`）、扫描时截断半条记录；
  - `WalFile` 保留为单文件/兼容路径。
- **文件**：`wal_log.h/.cpp`、`wal_file.h/.cpp`、`wal_storage.h`。
- **面试点**：为什么只删整段？——段是回收单位，避免重写；活动段永远保留。

### 2.4 组提交：`WalWriter`

- **基线**：`AdvanceCommitLocked` 持 `latch_` 逐条 `wal_file_->Append()`，每条一次 fsync。
- **当前**：
  - 专用 IO 线程 + 队列 + 500µs 合并窗口；
  - 一批任务合一次 write+fsync，唤醒等待者；
  - 调用方锁外等待，不阻塞 Raft 锁。
- **文件**：`wal_writer.h/.cpp`。
- **已优化（2026-12-11）**：`WalLog::AppendBatch` 改为整批 buffer、段内一次 fsync，组提交收益在默认分段路径生效；跨段每段一次。

### 2.5 恢复：快照 + WAL 尾部

- **基线**：重启把日志读回内存，commit/applied 处理不完整。
- **当前**：`RecoverFromWal` 先加载 v2 快照（或 v1 前缀），再读 WAL 尾部；`commit=last_applied=base`，尾部等 leader 追认；快照比 WAL 回收点还旧则拒绝启动。
- **文件**：`tcp_transport.cpp` 的 `RecoverFromWal`、`snapshot_store.cpp`。

---

## 3. 快照与日志压缩

### 3.1 状态机抽象

- **基线**：没有 `StateMachine`；日志就是状态（LogPrefix）。
- **当前**：`StateMachine` 接口（`Apply/Query/Serialize/Restore/Reset`），`KvStateMachine` 与 `LogPrefixStateMachine` 两种实现；快照的输入是“状态”不是“日志”。
- **文件**：`state_machine.h`。

### 3.2 v2 SnapshotStore

- **基线**：只有 v1 单文件快照（内容=日志前缀），无原子世代/校验。
- **当前**：`snap-<index>/{MANIFEST,state.bin}`，MANIFEST 存版本/last_index/last_term/state_bytes/state_crc；tmp→fsync→rename→父目录 fsync；保留 2 代，清理旧代。
- **文件**：`snapshot_store.h/.cpp`、`snapshot_file.*`（v1 兼容）。

### 3.3 分块 InstallSnapshot

- **基线**：无 InstallSnapshot，落后只能逐条 AppendEntries（大前缀追不上/顶爆帧）。
- **当前**：64KiB 块 + offset/CRC + 预算（默认 8 块/轮）+ `.part` 暂存 + 续传；最后 `Save → Restore → ResetToBase/ResetAtBase`；失败清暂存、重传。
- **文件**：`tcp_transport.cpp` 的 `SendSnapshotToPeer/InstallSnapshotChunk`。
- **面试点**：为什么最后要 `apply_latch_` 停写窗口？换状态机/换日志不能和 AppendEntries 交错。

### 3.4 自动/手动快照

- **基线**：无快照/GC，日志无限增长。
- **当前**：`TakeSnapshot` 在 `last_applied` 序列化；Save 成功后才 `CompactTo/CompactWal`；支持自动快照线程和 `--snapshot` RPC。
- **文件**：`TakeSnapshot`、`CompactWal`。

---

## 4. Raft 正确性

| 改动 | 基线 | 当前 | 代码 |
|---|---|---|---|
| 选主 | 简单超时/无心跳 | 随机超时 + 心跳 + PreVote 两阶段 + CheckQuorum 宽限期 | `StartElection/RaftLoop` |
| commit | 可能按多数派直接提交 | 只提交当前任期条目；no-op 顺带推进旧尾部 | `AdvanceCommitLocked` |
| leader no-op | 无 | 当选 append 当前任期空条目；提交后 `current_term_committed_=true`，Query 才允许读 | `StartElection`、`Query` |
| 读 | 无明确读语义/可能读旧 commit | 严格 ReadIndex：读时刻多数派心跳确认；lease 可选快路径（默认关） | `Query`、`ReplicateOnce` |
| 退位 | 无 CheckQuorum | CheckQuorum 失多数派退位；所有退位清 lease | `RaftLoop`、`InvalidateLeaseLocked` |
| 快照触发 | 无 | `next_index<=base` → 安装快照 | `ReplicateOnce` |

**一句话**：Raft 核心语义没变，但补齐了“投票持久化、当前任期提交、读点确认、PreVote/CheckQuorum”这些安全/可用性边界。

---

## 5. 服务化与网络

- **进程形态**：基线偏 harness/demo；当前独立 `tools/replicationd` 进程，支持 `--id/--port/--peers/--data-dir/--snapshot-dir/--hard-state/--metrics-port/...`，启动顺序“先恢复、再 Start”。
- **帧协议**：magic/version/type/body 长度帧、小端编解码、按类型 dispatch；`FillAppendEntries` 限制 4096 条 / 8MiB−256KiB，避免 A13（一次超帧被当网络失败导致复制停滞）。
- **连接模型**：每连接 worker 线程、连接数上限/背压、`SocketTimeout`、`ReapWorkers`，长连接复用；peer DNS/`--bind`。
- **停机**：SIGTERM/SIGINT → 停快照线程 → `ReplicaServer::Shutdown()`（停 Raft/监听/排空 WalWriter）→ 日志。
- **配置**：`config.cpp/startup.cpp` 做参数校验和 `--check-config`。
- **文件**：`tcp_transport.*`、`tools/replicationd`、`config/startup.*`。

---

## 6. 可观测性

- **指标**：`MetricsRegistry` + `/metrics`，覆盖 term/role/log/commit/apply lag、peer match/next/ack、RPC calls/errors/latency、WAL append、快照发送/安装、lease（valid/renew/read/fallback）、persist errors。
- **日志**：`Logger` 级别（debug/info/warn/error）+ JSON/文本、node/event 字段；关键事件 election_start/win/abort、step_down、snapshot_*、wal_gc、persist_fail、snapshot_install_done。
- **HTTP**：`/metrics`、`/healthz`、`/readyz`；默认绑 `127.0.0.1`。
- **CLI**：`raftctl --status/--leader/--propose/--query/--snapshot/--isolate/--heal-all/--wait-*`。
- **文件**：`metrics.*`、`http_server.*`、`log.*`、`tools/raftctl`。

---

## 7. 安全与运维（目标 B 第一周）

| 能力 | 改动 |
|---|---|
| 认证 | `--auth-token`；连接首帧 `kAuth`，常量时间比较；默认关闭兼容旧协议 |
| 故障 RPC | `--allow-fault-rpc` 默认关闭，远程 `SetPeerFaults` 拒绝 |
| metrics | `--metrics-bind` 默认 `127.0.0.1`，不再 `INADDR_ANY` |
| 在线备份 | `kTakeSnapshot` 管理 RPC + `backup_snapshot.sh`/`restore_snapshot.sh`，复制不可变快照世代、校验 CRC、写 backup.meta；RPO=触发点 |
| 边界 | 不是 mTLS；token 明文；无 PITR/成员变更 |

---

## 8. 测试与 CI

- **基线**：少量功能测试/手工 demo。
- **当前**：
  - 143 个复制层用例（Linux TARGETS）；
  - 崩溃矩阵（fsync 前/后、rename 前/后、半条记录）、故障注入存储、网络分区+线性一致、DST 40 种子+突变、N=5 选举/挂 2/挂 3/lease 回退、在线备份恢复；
  - CI 14 阶段：build/unit/layer/docs/format/online backup/p4/p5/stress/ASan/TSan/UBSan/Valgrind/coverage；
  - 覆盖率 81.8% 行 / 94.7% 函数；
  - `scripts/linux/ci.sh`、`verify_p4/p5`、`showcase`。
- **面试点**：基础版没有验证体系；当前能说“每个失败点都有对应测试/证据”。

---

## 9. 代码结构与重构（不改行为）

| 改动 | 内容 | 目的 |
|---|---|---|
| C2 | `raft_types.h` 抽 `Role`，core 不再 include `replicated_wal.h` | 生产核心不依赖 test harness；`check_layers.sh` 门禁 |
| C3 | `wal_record.h/.cpp` 参数化 `WAL1`/`WALR` 记录格式 | 两套 WAL 共用编解码；golden 字节测试 |
| C4 | `file_util.h/.cpp` + `byte_order.h` | fsync/原子写/大小端去重；崩溃语义统一 |
| C12 | clang-format + `format_check.sh` + `lint_docs.py` | 风格/文档门禁 |
| 测试适配 | no-op 使 log 下标 +1，精确断言改 `>=` | 保持测试语义，不掩盖停滞 |

---

## 10. 哪些“没有改”

- **Raft 核心语义**：term/vote、日志匹配、多数派提交、AppendEntries 冲突回退仍遵循论文；
- **两套 WAL 格式 magic**：`WAL1`（WalFile）/`WALR`（WalLog）保留，不偷偷改磁盘字节；
- **`replicated_wal.*` harness**：保留给测试，没有删；P2-4 后位于 `src/legacy/replication/`，默认构建不编译（`BUSTUB_ENABLE_LEGACY_REPLICATION=OFF`）；
- **BusTub 课程核心**：P0–P4 源码/测试基本未动（除 `LogManager` 集成点/测试适配）；
- **缺口**：mTLS、成员变更、PITR/连续 WAL 归档、lease 的时钟假设、自适应组提交窗口、int32 lsn。

---

## 11. 面试 3 分钟讲法

> “基础版是‘内存日志 + 简单 TCP AppendEntries’，能复制但不敢说安全。
> 我主要改了四块：
> 第一，follower 先落盘再 ACK，投票/term 写 HardState，崩溃/重启不会二次投票；
> 第二，把单文件 WAL 换成 WalLog 分段 + WalWriter 组提交，快照/GC/恢复走‘快照+尾部’；
> 第三，Raft 补了 PreVote/CheckQuorum/只提交当前任期/leader no-op/严格 ReadIndex，最近还加了可选 lease；
> 第四，把它做成可部署进程，有 metrics/日志/raftctl/认证/在线备份，并用 143 个用例 + 崩溃矩阵 + 分区 + DST 验证。
> 边界也清楚：SQL 透明复制、mTLS、成员变更、PITR 没做。”

---

## 12. 快速对照表（背这一页）

| 问题 | 基础版 | 当前 |
|---|---|---|
| follower ACK 前 fsync？ | 否 | 是 |
| 投票前持久化？ | 否 | 是（HardState） |
| WAL 无界增长？ | 是 | 分段 + GC |
| 逐条 fsync？ | 是（持锁） | 组提交；WalLog 段内一次 fsync（跨段每段一次） |
| 快照/InstallSnapshot？ | 无 | v2 快照 + 分块安装 |
| PreVote/CheckQuorum？ | 无 | 有 |
| 只提交当前任期？ | 不严格 | 是 |
| leader no-op？ | 无 | 有，`current_term_committed_` 守卫读 |
| 读语义？ | 不明确 | 严格 ReadIndex；lease 可选默认关 |
| 进程化/观测？ | demo/无 | replicationd + metrics/日志/raftctl |
| 安全/备份？ | 无 | token/metrics 回环/故障 RPC 开关；在线快照备份 |
| 测试？ | 少量 | 143 用例 + CI 14 阶段 |
