# BusTub 复制层 P0–P5 实现说明

> 对应版本：`replication 0.4.0`，线协议 v4。
> 本文沿用 `bustub-p0-p4-function-guide-zh.md` 的组织方式：先说范围，再画整体数据流，
> 然后按阶段拆模块，最后给边界、复现顺序和"怎么讲"。
> 和那份文档的区别：P0–P4 讲的是 Lab 里补的函数，这里讲的是**在 BusTub 的 WAL 之上补的一层
> 可部署的 Raft 复制**——它不属于任何 Lab，但每一块都要能对着代码和测试讲清楚。
>
> **M1–M5 增补（2026-12-18）**：本文 P0–P5 主体仍是原实现说明；之后新增的**动态成员变更**
> （learner join / joint consensus promote / remove / replace / retired、`bustub-replica` SQL owned
> runtime、能力协商 capability gate、成员指标/日志；M5 真进程成员混沌、M-1…M-6 真崩与 5 个生产修复）
> 以 [`动态成员变更.md`](动态成员变更.md) 为准。
> 本文 §1、§12、§13、§15、§16 中过时的测试数字与边界已按当前默认口径同步（历史报告仍是时点快照）。

---

## 1. 先明确范围

BusTub 原本是一个单机数据库教学项目：`LogManager` 负责把 `LogRecord` 追加到 WAL，
`DiskManager` 负责页读写，事务/执行器在它们之上。**没有副本、没有选主、没有快照安装**。

这个项目做的是在它旁边**新增**一套复制层（不改 Lab 的判分代码）：

```text
src/include/replication/   头文件（对上层暴露的接口）
src/replication/           实现（WAL/快照/Raft/传输/指标/日志/校验）
tools/replicationd/        每个进程一个副本的守护进程
tools/replication-demo/    多进程 demo（1 个进程内 leader + 3 个 replicationd）
tools/raft-cluster-demo/   对称 Raft demo（3 个 replicationd 都选主）
tools/raftctl/             运维/演练客户端（status/leader/propose/query/wait + --endpoint/--membership/
                           --add-learner/--promote/--remove/--replace/--wait-change/--json）
tools/bustub-replica/      SQL owned runtime（--membership/--join/--advertise-host/--check-config）
test/recovery/、test/replica/   复制/恢复/崩溃/SQL/成员变更测试（默认 CI：77 target / 702 例，2026-12-25 当前口径，见 测试教程）
scripts/linux/             CI、全量测试、P4/P5 演练
deploy/                    systemd / Kubernetes / 运维手册
```

P0–P5 各自要解决的问题：

| 阶段 | 一句话目标 | 主要交付 |
|---|---|---|
| P0 | 先做到"不丢数据" | 每副本落盘、fsync-before-ACK、hard state、组提交、心跳/PreVote/CheckQuorum、v1 快照、去重 |
| P1 | 可观测、可配置 | `MetricsRegistry` + `/metrics` `/healthz` `/readyz`、`--config`、结构化日志 |
| P2 | 磁盘不随写入线性增长 | 分段 WAL（`WAL-<start>.log` + `CURRENT`）、懒切段、整段回收、段内截断 |
| P3 | 真快照 + 落后副本自动追平 | `StateMachine` 抽象、`SnapshotStore` v2 世代目录、分块 `InstallSnapshot` |
| P4 | 能部署、能运维 | `--check-config`、SIGTERM 优雅停机、JSON 日志、`--bind`/跨机 peers、systemd/K8s、`raftctl` |
| P5 | 证明它对 | 故障注入、崩溃矩阵、soak、网络故障 + 线性一致性、DST（含突变校准） |

---

## 2. 整体系统是怎样串起来的

```text
                     客户端 / 上层（LogManager.AppendLogRecord）
                                  │
                     Propose(payload) / Query(key)  ──Raft 帧（v4，小端）──┐
                                  ▼                                        │
        ┌──────────────── ReplicaServer（每个进程一个节点）────────────────┤
        │  role / current_term / voted_for / LeaderId                       │
        │  LogStore（逻辑下标 1..N，base 之前不占内存）                       │
        │  commit_index / last_applied                                     │
        │  ├─ Apply(AppendEntries)  → 追加 → 落盘 → 回 ACK → ApplyCommitted │
        │  ├─ Propose              → 追加 → 落盘 → 复制 → 多数派 → Apply    │
        │  ├─ Query（严格 ReadIndex）→ 多数派心跳确认 → 等 apply → 读状态机 │
        │  └─ InstallSnapshotChunk → 暂存 .part → Save → Restore → 换日志   │
        └───────────────┬───────────────────────────┬──────────────────────┘
                        │                           │
                 WalWriter（组提交）            TcpTransport（对 peer）
                        │                           │
                 WalStorage 接口                      └─ AppendEntries / RequestVote /
                 ├─ WalLog（分段目录 + CURRENT）           InstallSnapshotChunk / Query
                 └─ WalFile（单文件，测试/兼容）
                        │
                 SnapshotStore（snap-<index>/{MANIFEST,state.bin}）
                        │
                 StateMachine（LogPrefix / KV）
```

一次写的完整路径：

```text
Propose(payload)
  → 追加到 LogStore（内存）
  → WalWriter.Append（组提交：一窗口内的记录合并成一次 write+fsync）
  → fsync 成功后才继续
  → 复制给 peers，收到多数派 ACK
  → commit_index 前进（只提交当前任期的条目）
  → ApplyCommitted：把 commit+1.. 交给状态机
  → 返回 success/index
```

一次崩溃恢复：

```text
打开快照（v2 优先，v1 兼容）
  → StateMachine.Restore（v2）或按 v1 前缀重放
  → WalLog.Recover：只读 snapshot_index 之后的段
  → 内存日志 = base + 尾部；commit_index = base
  → 尾部未提交，等 leader 后续 AppendEntries 追认
```

一次快照安装（follower 落后到 base 之前）：

```text
leader: next_index[peer] ≤ log.BaseIndex()
  → 读 SnapshotStore 最新一代（没有就先 TakeSnapshot）
  → 64 KiB 分块发 kInstallSnapshotChunk（offset + chunk_crc）
follower: .part 暂存 → offset 不连续就回 next_offset
  → 最后一块：Save（原子发布）→ Restore → 换日志/WAL
```

---

## 3. 阅读本文时需要掌握的几点约定

### 3.1 逻辑下标和物理记录是两套编号

- **index**：Raft 日志下标，从 1 开始，压缩后用 `base_index` 表示"前缀已经进快照"；
- **lsn**：`LogRecord` 自己的序列号，复制层不解释它，只原样透传；
- 分段 WAL 里没有索引表：段名 `wal-<start_index>.log` + 段内顺序就是 index。

### 3.2 "落盘"要区分三个强度

| 动作 | 保证 | 在本项目里的位置 |
|---|---|---|
| `fwrite` | 进了用户态缓冲 | 不算落盘 |
| `fflush` | 交给内核 | 不算落盘 |
| `fsync`/`_commit` | 设备确认 | 只有它之后才允许 ACK |
| 目录 fsync | rename/create 可见 | `CURRENT`、快照代际发布 |

所以"先落盘再 ACK"在代码里是**一个顺序**，不是一句口号：`Apply` 里先 `AppendBatch`（整批一次 fsync；跨段时每段一次），
再改 `persisted_index_`，最后才设置 `reply.success=true`。

### 3.3 四个下标不要混

| 名字 | 含义 |
|---|---|
| `commit_index` | 已提交（多数派）的最大 index；不落盘，重启后从快照点重新推进 |
| `last_applied` | 已经交给状态机的最大 index |
| `snapshot_index` | 落盘快照覆盖到的最大 index（v2 `MANIFEST.last_index`） |
| `wal base_index` | WAL 里"整段已删、恢复时跳过"的边界 |

约束：`wal_base ≤ snapshot_index`（否则拒绝启动：中段日志已经没了）；`last_applied ≤ commit_index`。

### 3.4 线程模型与锁

| 线程 | 职责 |
|---|---|
| ServeLoop + 每连接 worker | 收发帧、调用 Apply/Vote/Propose/Query/InstallSnapshotChunk |
| RaftLoop（10ms 粒度） | 选举检查、心跳、`ReplicateOnce` |
| WalWriter IO 线程 | 组提交，真正的 write+fsync |
| daemon 快照线程 | 周期性 `TakeSnapshot()` |

锁的层次（从外到内）：`apply_latch_` → `state_machine_latch_` → `latch_`；
WAL 的写串行化在 `WalWriter::io_mutex_` 里；快照发送进度在 `snapshot_send_latch_`；
安装暂存在 `snapshot_stage_latch_`。拿锁顺序反了就是死锁，代码里每个入口都按这个顺序写。

### 3.5 "失败"有三种，处理方式不同

1. **RPC 失败**：等同于丢包，下一轮重试；
2. **持久化失败**：`persist_errors_++`，绝不回 success（P5 用故障注入验证）；
3. **没有多数派**：Propose 失败并带 `leader_id` 提示；Query 直接拒绝（宁可失败也不返回旧值）。

---

## 4. P0：先做到"不丢数据"

### 4.1 WAL 文件格式与崩溃恢复

源码：[`wal_file.h`](../src/include/replication/wal_file.h)、[`wal_file.cpp`](../src/replication/wal_file.cpp)

单条记录：`magic 'WALR' | version | reserved | term | lsn | len | payload | crc32`（24B 头）。

CRC 不是为了防篡改，而是回答"这条是不是只写了一半"。恢复时遇到第一条 CRC 不匹配就截断到它之前，
所以崩溃留下的半条记录不会变成一条无法解释的坏日志。

### 4.2 fsync-before-ACK 落在哪一行

源码：[`tcp_transport.cpp`](../src/replication/tcp_transport.cpp) 的 `ReplicaServer::Apply`

```cpp
// 锁内：改内存日志、收集要落盘的条目
// 锁外：一次组提交
if (!wal_writer_->AppendBatch(to_persist, nullptr)) { ... reply.success = false; return reply; }
// 锁内：persisted_index_ = log_.LastIndex()
// 锁内：commit_index_ = min(leader_commit, last_index)
// 锁外：ApplyCommitted()（把提交点交给状态机）
reply.success = true;
```

测试 `DurabilityTest.FollowerPersistsBeforeAck` 在服务端还活着的时候，用另一个只读句柄
`Recover` 出同样的记录——证明"ACK 时确实已经在文件里"。

### 4.3 hard state（term / votedFor）

源码：[`hard_state.h`](../src/include/replication/hard_state.h)

投票前先 `fsync` 投票记录；抬任期同样先落盘。否则重启后会在旧任期里再投一次票，
同一任期选出两个 leader。

### 4.4 组提交（WalWriter）

源码：[`wal_writer.h`](../src/include/replication/wal_writer.h)、[`wal_writer.cpp`](../src/replication/wal_writer.cpp)

一个专用 IO 线程 + 队列 + 0.5ms 合并窗口：窗口内到达的任务合并成一次 write + 一次 fsync，
再一起唤醒等待者。

P0 文档里记录的数字：**8 线程并发 200 次 append → 25 次 fsync**（逐条写是 200 次），
由 `WalFileTest.GroupCommitBatchesFsyncs` 固化。

### 4.5 心跳、随机超时、PreVote、CheckQuorum

源码：`ReplicaServer::RaftLoop / StartElection / Vote`

- 心跳 50ms、选举超时 300ms 起（每个节点再加 `id*47` 的偏移，避免同票分裂）；
- PreVote：不抬任期、不落盘、不记票，只回答"如果你真来拉票我会不会投你"；
- CheckQuorum：leader 在 `election_timeout*3` 宽限期后检查最近 ACK，不够多数派就主动退位。

> **实现现状（2026-11 修复后）**：`ReplicaServer::StartElection@1747` 现在走**两阶段选举**：
> 先发 `pre_vote=true` 的预投票（不抬任期、不落盘、不记票），拿到多数派后才
> `++current_term_`、投自己、`PersistHardStateLocked@2024`、再发正式投票。
> 预投票失败时任期保持不变——分区恢复的旧节点不会用更高 term 打断健康集群。
> 回归：`prevote_test` 的 `FailedPreVoteDoesNotBumpTerm` / `PreVoteRoundPrecedesRealVote`
> （后者用假 peer 捕获报文，断言顺序必须是 `pre_vote=true → pre_vote=false`）。

### 4.6 v1 快照与日志压缩

源码：[`snapshot_file.h`](../src/include/replication/snapshot_file.h)

v1 快照的内容就是"1..last_index 的日志前缀"：能省内存、能让落后的 follower 追平，
但**快照体积等于日志前缀**——这是 P3 要解决的核心问题。

### 4.7 客户端去重

`(client_id, seq)` → index 的映射在内存里；重复提交直接返回第一次的下标，不再写第二条。
已知限制：去重表不持久化，重启后清空（P3 之后仍未做进快照）。

### 4.8 P0 踩过的坑

| 现象 | 根因 | 修复 |
|---|---|---|
| 服务端重启后偶发 `std::terminate` | ticker 线程比 `TcpTransport` 活得久，回调里访问已析构对象 | `ReplicatedWal::Shutdown()` + 成员声明顺序 |
| 冲突回退后日志条数不对 | 只截了内存没截 WAL | `RewindTo` + 冲突路径显式调用 |
| Windows 上偶发双主/震荡 | `std::random_device` 退化 + CheckQuorum 宽限期短于死节点 RPC 超时 | 每节点超时偏移 + 宽限 3× + 选举时重置 `last_ack_` |

---

## 5. P1：先让系统"能看"

源码：[`metrics.h`](../src/include/replication/metrics.h)、[`http_server.h`](../src/include/replication/http_server.h)、
[`config.h`](../src/include/replication/config.h)

- `MetricsRegistry`：Counter / Gauge / Histogram + Prometheus 文本渲染；
- `HttpServer`：最小 HTTP/1.1，独立端口，`/metrics` `/healthz` `/readyz`；
- `ReplicaConfig`：key=value 配置（`node_id/port/peers/data_dir/snapshot_dir/...`），未知 key 直接报错。

指标是后面所有阶段的验收工具：没有 `raft_role`、`raft_commit_index`、`wal_fsync_total`，
P2–P5 的很多问题只能靠 printf 猜。

---

## 6. P2：分段 WAL 与整段回收

源码：[`wal_log.h`](../src/include/replication/wal_log.h)、[`wal_log.cpp`](../src/replication/wal_log.cpp)、
[`wal_storage.h`](../src/include/replication/wal_storage.h)

### 6.1 为什么分段

单文件在压缩时要整体重写（O(日志)、阻塞写）。分段之后：

- 回收 = 删整段，不重写；
- 恢复 = 只读快照之后的段；
- 段名自带起始下标，不需要索引表。

### 6.2 磁盘格式

```text
<data-dir>/CURRENT                 # 文本：version / base_index / segment 列表
<data-dir>/wal-<start_index>.log   # 段头 20B：magic 'WLS1' | version | start_index | base_term | CRC
                                   # 记录：与 v1 完全相同的 24B 头 + payload + CRC
```

### 6.3 懒切段

写之前判断当前段满没满（默认 64 MiB / 100 万条），满了先换段再写。
好处：不会留下"空的下一个段"，段数 = `ceil(条数 / 每段条数)`，运维看文件数就能对上账。

### 6.4 恢复与数据安全

- 段列表以目录扫描为准，`CURRENT` 只提供 `base_index`（manifest 写一半崩了也不丢日志）；
- 只有**最后一段**允许截断半条记录；**中间段坏 → 拒绝启动**（不能悄悄丢一段）；
- `snapshot_index < WAL base` → 拒绝启动（中段已经删了，装出来的状态一定是错的）。

### 6.5 回收与回退

- `TruncateBefore(index)`：删掉"整段 end ≤ index"的旧段，活动段永远保留；
- `ResetAtBase(index, entries)`：装快照/压缩时把基准挪过去，新段从 `index+1` 开始；
- `RewindTo(records)`：只截**目标段**到记录边界 + 删除后续段，前面的段一个字节都不动
  （债务清偿后不再是"重写全部保留记录"）。

### 6.6 顺带修掉的真 bug

`ReplicatedWal::FlushCommitted()` 会被 Append 主路径和复制 worker 并发调用，
两者都在锁外算"已提交未落盘"区间，于是同一批记录被写两遍。
表现是 `compaction_test` 偶发"WAL 里剩 2 条而不是 1 条"，之前被误判为 Windows 抖动。
修法：`wal_flush_mutex_` 把"算区间 → 写盘 → 推进 `persisted_index_`"整体串行。

---

## 7. P3：状态机快照与分块安装

源码：[`state_machine.h`](../src/include/replication/state_machine.h)、
[`snapshot_store.h`](../src/include/replication/snapshot_store.h)、
[`snapshot_store.cpp`](../src/replication/snapshot_store.cpp)

### 7.1 状态机抽象

`Apply / Serialize / Restore / Reset / Query`。两个实现：

- `LogPrefixStateMachine`：状态 = 日志前缀（兼容 v1，大小 O(日志)）；
- `KvStateMachine`：状态 = KV map（payload `k=v` / `-k`），大小 O(key)。

测试里 1000 条日志只对应 3 个 key，序列化后 **< 200 字节**——快照终于不再等于日志。

### 7.2 v2 快照存储

```text
<snapshot-dir>/snap-<last_index>/MANIFEST    # version/last_index/last_term/state_bytes/state_crc
<snapshot-dir>/snap-<last_index>/state.bin
```

写入：tmp 目录 → 两个文件 fsync → 目录 fsync → rename → 父目录 fsync；保留最近 2 代。
加载：目录名与 index 一致、长度一致、CRC 一致；**最新一代坏了就报错**，不退回旧代。

### 7.3 一条完整链路

```text
提交 → ApplyCommitted 交给状态机
     → TakeSnapshot：停写序列化 → 落盘 → 成功后 CompactWal(index)
     → 重启：Restore 快照 → WAL 只重放尾部 → 未提交尾部不 Apply
```

关键顺序：**先写快照、再删日志**。反过来中间崩溃就是永久丢数据。

### 7.4 分块 InstallSnapshot

消息 12/13：`term/leader/last_index/last_term/total_bytes/offset/chunk_crc/len/data`
→ 回复 `term/success/installed/next_offset`。

- leader 触发：`log_.BaseIndex() > 0 && next_index_[peer] <= log_.BaseIndex()`；
- 每轮最多发 `budget` 块（默认 8），发不完只记进度，下一轮续传；
- 只有发送失败才 500ms 节流；`reply.next_offset` 支持断点续传；
- follower：`.part` 暂存 → 每块校验 CRC → 最后一块 Save + Restore + 换日志/WAL。

### 7.5 踩过的坑

| 现象 | 根因 | 修复 |
|---|---|---|
| kill 一个 follower 再拉起，测试进程直接 terminate | `ReplicaServer` 析构只 `Stop()` 没 `StopRaft()`，留下 joinable 线程 | 析构里两个都收 |
| 集群测试里 follower 不触发快照 | `TakeSnapshot` 只回收 WAL，没压缩内存日志，`next_index` 永远大于 base | 增加 `log_.CompactTo(up_to)` |
| TSan 报 `SetSnapshotChunkBudget` 数据竞争 | 测试线程改、raft 线程读普通 int | 改成 `std::atomic<int>` |

---

## 8. P4：部署与运维

源码：[`replicationd.cpp`](../tools/replicationd/replicationd.cpp)、[`raftctl.cpp`](../tools/raftctl/raftctl.cpp)、
[`startup.cpp`](../src/replication/startup.cpp)、[`log.cpp`](../src/replication/log.cpp)

### 8.1 启动校验

`--check-config`：端口、`metrics_port` 不得与 Raft 端口相同、peers 重复、`node_id` 越界、
状态机类型、`snapshot_interval_ms` 必须配 `snapshot_dir`、目录可写探测、磁盘剩余 ≥ 2×段大小。
适合放 systemd `ExecStartPre` / K8s initContainer。

### 8.2 优雅停机

```text
SIGTERM → 停快照线程 → StopRaft → Stop（join 所有连接 worker）
        → WalWriter::Stop（排空队列）→ exit 0
```

顺序的意义：先停掉会写日志的线程，再等 writer 排空，已 ACK 的写入一定已经 fsync。

### 8.3 跨机与日志

- `--bind`（默认 127.0.0.1）、`--peers id:host:port`，host 支持 DNS（K8s headless Service）；
- `--log-json`：一行一个 JSON（ts/level/node/event），数字字段不加引号。

### 8.4 部署制品

- `deploy/systemd/`：`ExecStartPre=--check-config`、`ProtectSystem=strict`、`LimitNOFILE`；
- `deploy/k8s/`：StatefulSet + headless Service + PDB + PVC + 探针；
- `deploy/README.md`：安装、滚动升级、备份恢复演练、已知限制。

### 8.5 运维工具 `raftctl`

`--status / --leader / --propose / --query / --wait-log / --wait-leader`。
它是"外部观察者"，验收脚本不依赖被测进程自己的日志。

---

## 9. P5：证明它对

### 9.1 故障注入（存储层）

源码：[`fault_injection.h`](../src/include/replication/fault_injection.h)

`FaultyWalStorage` 按调用次数注入失败（append/recover/reset/rewind），以及两个崩溃点
（fsync 前/后 `_Exit`）。`SnapshotStore::SetFaultInjection(N)` 让 Save 失败。

验证的语义：append 失败不回 ACK；recover 失败拒绝启动；快照失败不回收 WAL；
安装最后一块落盘失败不重置本地日志/状态机。

### 9.2 崩溃矩阵

`crash_matrix_test`（POSIX）：fork 子进程在 fsync 前/后、段边界直接 `_Exit(9)`，
恢复后条数必须精确——fsync 前只丢正在写的那条，fsync 后一条不少。

### 9.3 soak

`verify_p5.sh`：3 节点持续写，每 6 轮 `kill -9` 一个节点并重启，最后 drain 提案 +
等 commit 水位 + 校验三副本一致 + RSS/线程数。

实测（20s）：ACK **244** 条，三副本 `log=commit=244`，最大 RSS **5268 KB**、8 线程。

这里必须讲清楚一个 Raft 语义：**kill 过 leader 后，新 leader 要提交一条当前任期的新记录，
才能把旧任期尾部一起带进 commit**（§5.4.2）。所以 soak 收尾要补 drain 提案，
否则 commit 会停在 acked 之前——不是丢数据。

### 9.4 网络故障 + 线性一致性

- `NetworkFaults{partition, drop_every_nth, delay_ms}`：单向丢包，能构造非对称分区；
- `kQuery` + 严格 ReadIndex：只有 leader 回答；读时刻向多数派发一轮空 AppendEntries 确认 leadership，再等 `last_applied ≥ 读点`；无多数派就失败；
- 检查器 [`linearizability.h`](../src/include/replication/linearizability.h)：Wing & Gong 回溯；
- 集群测试：写 8 次读 8 次 → 单向分区后多数派继续写 → 恢复追平 → 50% 丢包继续提交 →
  整段历史交给检查器，**线性一致**（485 ms）。

### 9.5 确定性模拟测试（DST）

源码：[`dst_sim.h`](../test/recovery/dst_sim.h)、[`dst_test.cpp`](../test/recovery/dst_test.cpp)

单线程事件队列 + 虚拟时钟/网络/磁盘 + 种子驱动。不变量：选举安全、已提交一致性、收敛、同种子可复现。

**突变校准**：把"只能提交当前任期"关掉（`SetCommitAnything(true)`），
DST 必须在 80 个种子内抓到违规——抓不到就说明测试太弱。它抓到了。

边界要说清楚：模拟器是**协议模型**，不是 `ReplicaServer` 本身；真实 socket/线程由 P4/P5 的进程级测试覆盖。

---

## 10. 关键决策复盘

| 决策 | 备选 | 为什么这么选 | 代价 |
|---|---|---|---|
| 对称 per-process Raft（每个进程都是完整节点） | 一个中心 leader + 被动 follower | 没有"特殊进程"，leader 挂了别处能接；更接近真实产品 | 每个节点都要选主/心跳逻辑 |
| 分段 WAL + 整段回收 | 单文件 + 定期压缩重写 | 回收是 unlink，不阻塞写 | 段边界/恢复更复杂 |
| 快照先落盘、再删 WAL | 先删再写 | 崩溃不会丢已压缩前缀 | 峰值磁盘占用多一代 |
| 快照 index 比 WAL base 旧 → 拒绝启动 | 尽量恢复 | 中段日志已经没了，装出来的状态一定是错的 | 可用性换正确性 |
| commit 只提交当前任期（Raft §5.4.2） | 任一条目多数派就提交 | 防止旧任期条目被错误提交 | leader 切换后需要一次新写推进 commit |
| 分块快照 + offset 续传 | 整份一次 RPC | 大快照不撑爆内存/连接，失败可续 | 协议更复杂 |
| DST 用模型而不是生产代码 | 给生产代码注入时钟/网络 | 单线程事件队列才能穷举交错；改造成本可控 | 只验证算法规则，不验证 socket/线程 |

---

## 11. 修过的 bug（真实案例）

1. **Histogram 越界**：`+Inf` bucket 少分配了一个，ASan 报 `heap-buffer-overflow`。修：`buckets_.size()+1`。
2. **ticker UAF**：`ReplicatedWal` 的 ticker 线程比 `TcpTransport` 活得久。修：`Shutdown()` + 调整成员声明顺序。
3. **FlushCommitted 重复写盘**：两个线程在锁外算同一个区间，同一批记录写两遍；compaction 偶发"剩 2 条"的真因。修：`wal_flush_mutex_` 串行化"算区间→写盘→推进 persisted"。
4. **析构 terminate**：`ReplicaServer` 析构只停 serve 线程，raft 线程仍 joinable。修：析构里 `StopRaft()` + `Stop()`。
5. **快照触发不了**：`TakeSnapshot` 只删 WAL 段、没压缩内存日志，leader 永远走正常复制。修：`CompactTo(up_to)`。
6. **TSan 竞争**：`SetSnapshotChunkBudget` 普通 int 被跨线程读写。修：`std::atomic<int>`。
7. **Windows 双主/震荡**：随机数退化 + CheckQuorum 宽限短于死节点 RPC 超时。修：节点偏移 + 宽限 3× + 选举重置 ack。
8. **Soak 的 commit 落后**：不是 bug，是"新 leader 需要当前任期条目"的语义；修的是测试（drain 提案），不是代码。

---

## 12. 验收矩阵

| 类别 | 用例/脚本 | 结果 |
|---|---|---|
| 默认单测/集成 | `ci.sh --quick` / gtest | **77 target / 702 例**（2026-12-25 当前口径：在 M5 的 68 target / 639 例上新增 9 target / 63 例——5 个 HTTP epoll/IO target 23 例、HTTP worker pool target 15 例、3 个 SQL ingress target 25 例；`ci.sh --quick` 16/16 阶段 PASS。历史 2026-12-18 M5 基线为 68 target / 639 例 = 632 PASS + 7 SKIP，其中 membership 10 target / 74 例，`ctest -N` 当时注册 863 例；legacy 8/35 独立 job） |
| Windows MinGW 13.2 | `wal_log` 15、`snapshot_state` 10、`chunked` 5、`fault` 4、`startup` 6、`linearizability` 14 等 | 全过（POSIX-only 为空跑） |
| 全量 CI | build / unit / layer / docs / format / online backup / p6 / pitr / chaos smoke / stress×10 / ASan / TSan / UBSan / Valgrind / coverage | 全绿；TSan 0 races |
| 覆盖率 | lines | **84.4%（11590/13730）**，只统计 `src/replication`，门禁 ≥83.7%（2026-12-25 完整 CI；新增文件 89.7%（3510/3915）≥80.0%；2026-12-18 M5 历史口径 84.7%（7890/9317）） |
| 网络混沌（KV+proxy） | 7 场景 × 3 seeds | **21/21 PASS** |
| 成员变更混沌（M5，KV+proxy） | `membership-reconfig` 6 seeds（7/11/23/31/41/43，900 ops） | **6/6 PASS**；workload 900/900、lincheck PASS；见 [`动态成员变更.md`](动态成员变更.md) §11 |
| netns + tc netem | healthy/delay-jitter/loss-reorder-dup/isolate-leader（root） | **4/4 PASS**；isolate-leader RTO ≈10.5s（`election_timeout=3000ms`） |
| SQL 混沌 | healthy/kill-leader/isolate-leader/dedup（proxy） | **4/4 PASS**；dedup `COUNT(*)=100` |
| 多进程 demo | 3 follower × 70 条（kill/restart 一次） | **70/70/70 PASS** |
| 对称 demo | 3 节点 × 71 条（kill/restart node 1） | **71/71/71 PASS** |
| 快照追平 | 分区后重启 follower，自动分块安装 | **951 ms** 追平 |
| P4 演练 | SIGTERM / kill -9 / 滚动重启 / 备份恢复 | exit 0；重选 leader **862 ms**；恢复 `log=30` |
| P5 soak | 20s，13 次 kill -9 | ACK **244**，`log=commit=244` |
| 线性一致性 | 真集群 + 分区/丢包历史 | 通过（485 ms） |
| DST | 40 种子 × 30 步 + 突变校准 | 全部通过，突变 80 种子内被抓 |

> 口径说明（2026-12-25）：上表“默认单测/集成”行已更新为当前 77 target / 702 例（新增 9 target / 63 例，实现与该轮 CI/Windows/压测证据见同轮执行结果文档，本地维护、未纳入仓库）；其中 2026-12-18 M5 的 68 target / 639 例（632 PASS + 7 SKIP）与 `ctest -N` 863 例是历史基线，更早 67 target / 628 例、58 target / 559 例与 M3 的 65 target 已过时；当前 `ctest -N` 注册数未重新核对。网络混沌/SQL 混沌/S3 等沿用 [混沌测试与线性一致性](混沌测试与线性一致性.md) 与历史证据；多进程 demo / 对称 demo / 快照追平 / P4 演练 / P5 soak 是历史实测记录，保留作当时对比。成员变更的测试命令、失败矩阵与限制见 [`动态成员变更.md`](动态成员变更.md) §10–§11。

---

## 13. 明确没做的（边界）

| 项 | 原因 |
|---|---|
| mTLS / TLS 加密 | 安全是独立工程（证书分发、轮换、授权模型）；RPC 只有共享密钥 `--auth-token`（明文连接） |
| 在线备份 / PITR | 已有在线快照备份 MVP + 对象存储归档（本地 `file://` 已验证，真实 S3 未运行时验证）+ `bustub-pitr`（`--target-index`/`--target-time`，后者依赖 timeline 被归档）；无连续流式归档/多活 |
| 动态成员变更 | 单组 M1–M5 已支持（默认关闭：`--membership`/`--join`，见 [`动态成员变更.md`](动态成员变更.md)）；不做 leader transfer、同 ID 原地改 endpoint、移除后 ID 重用、多 Raft 组/分片；capability gate 要求所有当前 voter 先升级到支持能力公告的二进制且配置/快照落盘后不支持降级；snapshot in-flight 为推导值。M5 已做 KV/proxy `membership-reconfig` 3 seeds 与 M-1…M-6 真崩；SQL 成员混沌、netns/loss 下成员场景、混合能力版本滚动升级故障仍未注入 |
| 段保留策略 / 段内压缩 / 阈值触发快照 | 存储格式 v3 与产品需求，未定 |
| 24h soak、真实 ENOSPC/EIO | 需要长跑环境与可控块设备 |
| 并发客户端线性一致性 | 已做单 key 2 写 2 读 100 ops + 256 ops 检查器；多 key/事务、真实 unknown e2e 与更长历史（>256）仍未覆盖 |
| DST 覆盖快照/PreVote/CheckQuorum | 当前模拟器只保留选举/复制/提交/崩溃/分区 |

---

## 14. 建议的阅读与复现顺序

```bash
# 1. 构建
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j$(nproc) --target replicationd raftctl replication-demo \
  wal_log_test snapshot_state_test chunked_snapshot_test

# 2. 单测（复制层过滤集）
ctest --test-dir build-linux -R 'WalLogTest|SnapshotStateTest|ChunkedSnapshotTest|DstTest|...'

# 3. 多进程 demo（分段 WAL + v2 快照）
DATA_DIR=/tmp/demo bash scripts/linux/run_demo.sh 18301

# 4. 部署/运维演练
bash scripts/linux/verify_p4.sh 21000

# 5. 网络混沌（KV proxy；netns 需 root，SQL 用 --backend sql）
bash scripts/linux/verify_chaos.sh --scenarios healthy,kill-follower,kill-leader,partition-follower,isolate-leader,split-brain-1-vs-2,delay-jitter --seeds 1,2,3 --out /var/tmp/chaos-verify --work-root /var/tmp/chaos-work

# 6. 故障注入 + soak
SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh 24100

# 7. 全量 CI（含 P4/P5 阶段与 chaos smoke）
bash scripts/linux/ci.sh
```

阅读顺序建议：`wal_file`（格式）→ `wal_writer`（组提交）→ `tcp_transport` 的 `Apply/Propose`
（Raft 主路径）→ `wal_log`（分段）→ `state_machine + snapshot_store`（快照）→
`tcp_transport` 的 `InstallSnapshotChunk`（分块安装）→ `scripts/linux/verify_p4.sh`、`verify_p5.sh`。

---

## 15. 怎么讲

### 15.1 30 秒

> "在 BusTub 的 WAL 之上补了一层可部署的 Raft 复制：每副本先落盘再 ACK、
> 组提交把 200 次 fsync 合并成 25 次；WAL 按段组织，回收只删整段；
> 快照从'日志前缀'换成状态机序列化 + 世代目录，落后副本用 64 KiB 分块安装、支持续传；
> 配置/指标/优雅停机/K8s 都有，最后用故障注入、崩溃矩阵、soak、协议内网络分区+线性一致性、
> 进程级代理与内核 netns/tc netem 混沌和一套带突变校准的 DST 证明它。"

### 15.2 3 分钟

1. **问题**：原版只有单机 WAL，没有副本 → 丢一台就丢数据。
2. **P0 不丢数据**：fsync-before-ACK、hard state、组提交、选举/心跳/PreVote、v1 快照。
3. **P2 磁盘可控**：分段 WAL + `CURRENT`，懒切段，GC 只 unlink；恢复只读快照之后的段。
4. **P3 真快照**：`StateMachine` 抽象，v2 世代目录（MANIFEST+CRC+原子发布），
   分块 InstallSnapshot（offset/CRC/next_offset 续传、每轮预算）。
5. **P4 能上线**：`--check-config`、SIGTERM 排空、JSON 日志、systemd/K8s、`raftctl`、
   备份恢复演练。
6. **P5 证明**：故障注入验证失败路径；fork+`_Exit` 验证 fsync 语义；soak 用 kill -9；
   网络分区 + 50% 丢包下历史仍线性一致；DST 用 40 个种子跑混沌，并用"故意写错的提交规则"
   校准它真能抓 bug。

### 15.3 高频追问

- **"怎么保证不丢数据？"** → fsync-before-ACK + hard state 先落盘 + 快照先写后删 WAL；
  用 `crash_matrix_test` 在 fsync 前/后强制崩溃验证。
- **"为什么分段 WAL？"** → 单文件压缩要整体重写、阻塞写；分段后回收是 unlink，
  恢复只读尾部，段名自带下标。
- **"快照怎么传？"** → 64 KiB 分块，带 offset 和每块 CRC；follower 暂存 `.part`，
  不连续就回 `next_offset`，落盘成功才发布成新代。
- **"为什么 commit 只提交当前任期？"** → Raft §5.4.2；旧任期条目可能来自未提交的旧 leader。
  kill 后新 leader 需要一条当前任期记录才能推进 commit（soak 里的 drain 提案）。
- **"怎么测的？"** → 默认 77 target / 702 例（2026-12-25 当前口径：新增 9 target / 63 例覆盖 HTTP epoll/IO、HTTP worker pool 与 SQL ingress；历史 2026-12-18 M5 为 68 target / 639 例，其中 membership 10 target / 74 例，含真实进程 KV/SQL 成员 e2e 与 M-1…M-6 真崩；更早 67/628、58/559）、Windows 交叉、故障注入、崩溃矩阵（28+6 点）、M5 `membership-reconfig` 6 seeds、旧 KV 混沌 21/21 / SQL 4/4 / netns 4/4、soak、
  协议内网络故障+线性一致性、进程级代理/netns+tc netem 混沌（21/21、4/4、SQL 4/4）、DST（种子可复现 + 突变校准）、CI 全绿 + TSan 0 races。
- **"最大的坑？"** → FlushCommitted 并发重复写盘（compaction 偶发失败的真因）；
  ReplicaServer 析构留下 joinable 线程；快照只删 WAL 没压缩内存日志。

### 15.4 项目要点（可直接用）

- 在 BusTub 上实现可部署的 Raft 复制层：fsync-before-ACK、组提交（200 次 append → 25 次 fsync）、
  PreVote/CheckQuorum、客户端去重。
- 设计分段 WAL（`CURRENT` + 懒切段 + 整段回收 + 段内截断）与 v2 状态机快照
  （`MANIFEST`+CRC+世代目录），实现 64 KiB 分块 `InstallSnapshot` 与断点续传。
- 建立验证体系：故障注入、fork 崩溃矩阵、20s kill -9 soak、网络分区+线性一致性检查、
  种子化 DST（含突变校准）；CI 覆盖 ASan/TSan/UBSan/Valgrind，行覆盖率 83%。

---

## 16. 一页速查

```text
写 ：Propose → LogStore → WalWriter(组提交) → fsync → 多数派 → commit → Apply → ACK
读 ：Query（仅 leader）→ 读点=commit_index → 等 last_applied ≥ 读点 → 读状态机
恢复：快照 Restore → WAL 只读尾部 → 未提交尾部等 leader 追认
快照：StateMachine → snap-<index>/{MANIFEST,state.bin} → tmp+fsync+rename → 保留 2 代
安装：64 KiB 分块 + offset/CRC/next_offset；每轮预算，失败才节流
WAL ：wal-<start>.log + CURRENT；懒切段；GC 删整段；回退只截目标段
部署：--check-config / SIGTERM 排空 / --log-json / --bind / systemd+K8s
验证：77 target / 702 用例（2026-12-25 默认 CI；新增 9/63：HTTP 23 + worker pool 15 + SQL ingress 25；历史 M5 口径 68/639、成员 10 target / 74 例）/ crash matrix 28+6 点 / M5 成员混沌 6 seeds / soak 244 条 / 分区+线性一致 / DST 40 种子+突变
边界：无 mTLS；单组动态成员已支持（默认关闭，限制见 动态成员变更.md）；真实 S3 未验证；DST 是协议模型；24h 与 ENOSPC 未跑
```

---
---

# 附录 A：代码地图与线协议

> 本附录是“代码级”补充：函数名是稳定锚点，行号以本文写作时的仓库为准（改代码后会漂移，
> 用编辑器跳函数名即可）。所有引用都来自 `src/`、`tools/`、`test/`、`scripts/` 下的真实文件。

## A.1 分层与职责

| 层 | 文件 | 职责 | 不负责 |
|---|---|---|---|
| 上层接入 | `src/include/recovery/log_manager.h` 等 Lab 代码 | 产生 `LogRecord` | 不懂副本 |
| 复制核心 | `src/replication/tcp_transport.{h,cpp}` | Raft 角色、日志、提交、RPC 服务端/客户端 | 不直接读写文件（交给 WalWriter） |
| 落盘接口 | `src/include/replication/wal_storage.h` | 抽掉“单文件/分段”的差异 | 不做组提交 |
| 落盘实现 | `wal_file.cpp`、`wal_log.cpp`、`hard_state.cpp`、`snapshot_file.cpp`、`snapshot_store.cpp` | 记录格式、CRC、fsync、目录布局 | 不懂 Raft |
| 组提交 | `wal_writer.cpp` | 把并发 append 合并成一次 write+fsync | 不做日志匹配 |
| 状态机 | `state_machine.h` | Apply/Serialize/Restore/Query | 不碰日志/文件 |
| 可观测 | `metrics.cpp`、`http_server.cpp`、`log.cpp`、`startup.cpp`、`config.cpp` | 指标、探针、JSON 日志、启动校验 | 不参与复制 |
| 工具 | `tools/replicationd`、`raftctl`、两个 demo | 进程编排、运维客户端、演示 | 不实现协议 |
| 测试/演练 | `test/recovery/*`、`scripts/linux/*` | 单测、故障注入、soak、P4 演练 | 不改产品逻辑 |

## A.2 帧格式与常量

`tcp_transport.cpp` 顶部（约 270–310 行）：

```text
frame := magic(4) | version(1) | type(1) | reserved(2) | body_len(4) | body
         所有整数小端；body 的格式由 type 决定
```

| 常量 | 值 | 作用 |
|---|---|---|
| `kMagic` | `0x314C5242`（内存里 `'B','R','L','1'`） | 快速判断“对端说的是不是我们的协议” |
| `kProtocolVersion`（帧头） | 3 | 帧格式版本；不匹配直接关连接 |
| `kFrameHeaderBytes` | 12 | 帧头长度 |
| `kMaxBodyBytes` | 8 MiB | 防止对端声明一个巨大 body 让我们 OOM |
| `kMaxEntriesPerRequest` | 4096 | 单次 AppendEntries 条目上限 |
| `kMaxPayloadBytes` | 1 MiB | 单条记录上限 |
| `kMaxSnapshotChunkBytes` | 64 KiB | 分块快照的单块上限 |
| `kSocketTimeoutMs` | 3000 | 服务端连接读写超时（半死连接不会永久挂住） |
| `kConnectTimeoutMs` | 500 | 客户端连接超时 |
| `kAcceptPollMs` | 20 | accept 轮询粒度（也是 Stop 的响应延迟上限） |
| `kVoteTimeoutMs` | 200 | RequestVote 单次 RPC 的收发超时 |
| `kAppendTimeoutMs` | 500 | AppendEntries 单次 RPC 的收发超时 |

`SocketTimeoutScope`（RAII）：进入时把连接超时改成 `kVoteTimeoutMs/kAppendTimeoutMs`，
析构时恢复成 `kSocketTimeoutMs`。作用是把“一次 RPC 等多久”和“连接空闲多久”分开：
投票/追加用短超时，快速把死节点当丢包处理；连接本身保持长超时，避免频繁重连。

`WriteFrame`（约 425 行）只做编码；`ReadFrame`（约 440 行）先读 12B 头，校验 magic/version/长度，
再按声明长度读 body。**任何一步失败都只返回 false，调用方关连接**，绝不“猜剩下的字节”。

## A.3 消息类型

| 值 | 类型 | 方向 | body 字段（编码顺序） |
|---|---|---|---|
| 1 | `kAppendEntries` | leader → follower | term, leader_id, prev_index, prev_term, leader_commit, entries[] |
| 2 | `kStatusRequest` | 客户端 → 节点 | 空 |
| 3 | `kAppendReply` | follower → leader | term, success, match_index, x_term, x_index, x_len |
| 4 | `kStatusReply` | 节点 → 客户端 | log_size, commit, term, connections, requests, rejected, uptime, leader_id, role（尾部字段可缺省） |
| 5 | `kBusy` | 节点 → 客户端 | reason（背压） |
| 6 | `kRequestVote` | candidate → peer | term, candidate_id, last_log_index, last_log_term, pre_vote |
| 7 | `kRequestVoteReply` | peer → candidate | term, granted |
| 8 | `kInstallSnapshot` | leader → follower | v1：last_index, last_term, count, entries[]（兼容保留） |
| 9 | `kInstallSnapshotReply` | follower → leader | term, success |
| 10 | `kPropose` | 客户端 → leader | lsn, payload |
| 11 | `kProposeReply` | leader → 客户端 | term, success, index, leader_id |
| 12 | `kInstallSnapshotChunk` | leader → follower | term, leader_id, last_index, last_term, total_bytes, offset, chunk_crc, data |
| 13 | `kInstallSnapshotChunkReply` | follower → leader | term, success, installed, next_offset |
| 14 | `kQuery` | 客户端 → leader | term, key |
| 15 | `kQueryReply` | leader → 客户端 | term, leader_id, success, found, value |

每个类型都有成对的 `EncodeXxx / DecodeXxx`（都在 `tcp_transport.cpp` 的匿名命名空间里）。
解码器统一用 `ByteReader`：越界返回 false，最后 `AtEnd()` 校验没有多余字节。

## A.4 连接生命周期

`ReplicaServer::ServeLoop`（约 2207 行）：

1. `WaitReadable(listener, 20ms)`，没有连接就回到循环顶部检查 `stop_`；
2. `accept`；
3. `SetSocketTimeouts(3000, 3000)` + `SetNoDelay`；
4. 连接数 ≥ `max_connections_`（默认 128）→ 回 `kBusy` 并关闭（背压，而不是无限建线程）；
5. `ReapWorkers()` 回收已退出线程；
6. 每条连接一个线程跑 `ServeConnection`；连接对象用 `SocketHandle` 独占所有权。

`ServeConnection` 是一个大 `while (!stop_)`：读帧 → 按 type 分派 → 写回复 → `continue`；
解码失败或写失败就 `break`。**未知 type 直接关连接**，所以新增消息类型是“旧节点连不上新节点”，
而不是“误解码”。

## A.5 一个已知的不一致（务必知道）

`version.h` 里 `kProtocolVersion = 4`（用于 `--version` 和文档的“能力版本”），
但帧头里的 version 常量在 `tcp_transport.cpp` 里仍是 **3**。这是刻意保持的：
12–15 号消息是**追加**的，旧节点遇到未知 type 会直接关连接，不会错误解析；
如果改帧头版本，旧节点会在握手阶段就拒掉所有连接，滚动升级更麻烦。

代价：两个“版本号”含义不同，排障时要区分：
- `--version` 打印的 `protocol v4` = 能力集（含分块快照/Query）；
- 帧头 version=3 = 线格式（帧布局 + 小端编码）。
这一条已作为“已知不一致”记录，后续要么统一，要么在文档里一直保留说明。

---

# 附录 B：P0 逐函数（不丢数据）

## B.1 `WalFile` 的数据结构与打开

```cpp
// wal_file.h
std::string path_;
std::FILE *file_{nullptr};
lsn_t last_lsn_{INVALID_LSN};
std::size_t record_count_{0};
std::uint64_t size_bytes_{0};
std::atomic<std::uint64_t> fsync_count_{0};
```

`Open`（约 78 行）：先 `r+b`，失败再 `w+b`（不存在就创建），然后 `fseek(END)` 记录大小。
`Close` 只 `fclose`，不 fsync——正确性由每次 `AppendBatch` 里的 `Sync()` 保证。

## B.2 记录布局（`AppendBatch`，约 144 行）

```text
offset 0  magic 'WAL1'(4)   4 version(1)   5..7 reserved(3)
offset 8  term(4)
offset 12 lsn(8)
offset 20 len(4)
offset 24 payload(len)
offset 24+len crc32(4)     // 覆盖 header + payload
```

实现细节：

- 整批先拼进一个 `std::vector<char> buffer`，最后 `WriteExact` 一次、`Sync()` 一次；
- `size_bytes_ += buffer.size()`、`record_count_ += entries.size()`、`last_lsn_ = entries.back().lsn`；
- payload > 1 MiB 直接失败，不会先写一半；
- `Sync()` 先 `fflush` 再 `fsync`（Windows `_commit`），`fsync_count_++` 在真正调用前加，
  所以“尝试过的 fsync 次数”也被统计。

## B.3 恢复的四个截断点（`Recover`，约 201 行）

循环读固定 24B 头：

1. `fread == 0`：正好在记录边界，正常结束；
2. `0 < fread < 24`：头部半条 → `TruncateAt(offset)`；
3. magic/version 不对，或 `len > 1 MiB`：→ `TruncateAt(offset)`；
4. payload/CRC 短读，或 CRC 不匹配：→ `TruncateAt(offset)`。

`offset` 只在“这条记录完全通过校验”后才前进，所以截断点永远落在记录边界上。
恢复结束后更新 `record_count_/last_lsn_/size_bytes_` 并把文件指针放回末尾。

## B.4 回退（`RewindTo`，约 274 行）

只扫**头部**（跳过 payload），数到 `records` 条后 `TruncateAt(offset)`；不校验 CRC（CRC 在 Recover 时才验）。
代价 O(records)，但冲突回退不常见，可接受。分段实现见 D.7。

## B.5 `Reset`

`Close` → `std::remove` → 计数清零 → `Open`。安装快照/迁移时用它清空单文件。

## B.6 `WalWriter`：组提交的实现细节

`Task` 字段（`wal_writer.h`）：

```cpp
std::vector<WalEntry> entries;
bool rewind{false};      // 回退到 rewind_records
bool reset{false};       // 清空 + 重写 entries
bool truncate{false};    // 回收 <= truncate_index
int base_index{-1};      // reset/truncate 前要设置的基准
int truncate_index{0};
std::size_t rewind_records{0};
bool done{false}; bool ok{true}; std::string error;
```

`Submit`（约 63 行）：入队 → `notify_one` → 在 `completion_cv_` 上等 `task->done`。
等待期间释放 `mutex_`（`wait` 的谓词），所以 IO 线程可以继续取任务。

`Loop`（约 165 行）两种批次：

- **普通批次**：`batch.swap(queue_)` 后把这一批所有 `entries` 合并成一个 vector，
  **一次** `file_->AppendBatch(merged, &failure)`；成功则所有 task `ok=true`，失败则全部带同一个 error。
  这是 `200 次 append → 25 次 fsync` 的来源。
- **含 reset/rewind/truncate 的批次**：不能合并，按入队顺序逐个执行；
  一旦某个 task 失败，后续 task 直接标记失败（`failure` 传播）。
  `reset` 分支先 `SetBaseIndex(task->base_index)` 再 `Reset`/`AppendBatch`；
  `truncate` 分支先 `SetBaseIndex` 再 `TruncateBefore`。

停止语义：`Stop()` 置 `stop_` 并 `notify_all`；`Loop` 在“队列为空且 stop”时才 break，
所以 `Stop()` 返回时队列已排空（已 ACK 的写入一定落盘）。

## B.7 `ReplicaServer` 生命周期

- 构造：只存 `id/port`；
- `Start`（约 861 行）：建监听 socket（默认 127.0.0.1，`SO_REUSEADDR`）、`bind`、`listen`、启动 `ServeLoop` 线程；
- `Stop`：幂等；先 join accept 线程，再 `listen_socket_.Reset()`，再 shutdown 所有连接、join worker；
- `Shutdown`：`StopRaft` → `Stop` → `WalWriter::Stop`（析构复用）；
- `RecoverFromWal` / `LoadHardState`：必须在 `Start` 之前调用（否则会先对外服务再补数据）。

## B.8 `Apply`：follower 侧主路径（约 2102 行）

按顺序：

1. `apply_latch_`：整条 AppendEntries 串行（follower 只有一个 leader，不会成为瓶颈）；
2. 锁内：term 检查 → 抬任期先落盘 → 认领 leader → 重置选举计时；
3. `prev_log_index > last`：回 `x_len = last+1`；
4. `prev_log_index >= base && TermAt(prev) != prev_term`：回 `x_term/x_index`（x_index 回退到该 term 的第一条）；
5. 逐条比较：`index <= base` 跳过（已进快照）；已存在但 term 不同 → `TruncateFrom(index)` + 追加；
   不存在 → 追加；
6. 计算 `to_persist` 起点：
   `start = max({truncated_at > 0 ? truncated_at : persisted_index_+1, base+1})`；
7. 锁外：`RewindTo(truncated_at-1)`（如果有冲突）+ `AppendBatch(to_persist)`；
8. 失败 → `persist_errors_++`、`reply.success=false`，返回；
9. 锁内：`persisted_index_ = LastIndex()`、`commit_index_ = min(leader_commit, LastIndex())`、
   `reply.success=true`、`match_index=LastIndex()`；
10. 锁外：`ApplyCommitted()`（ACK 前状态已推进）。

注意：第 7 步的 `RewindTo` 参数是“保留多少条”，不是 index——所以是 `truncated_at - 1`。

## B.9 `Propose`：leader 侧主路径（约 1865 行）

1. 锁内检查 `role_ == LEADER`；不是就 `append_rejects_total_++` 并返回 leader 提示；
2. 追加到 `log_`，记 `reply.index`；
3. 锁外 `wal_writer_->Append(entry)`（组提交 + fsync）；失败 `persist_errors_++`、`success=false`；
4. 锁内 `persisted_index_ = max(persisted, index)`；
5. 10 秒循环：每 1ms 检查一次 `commit_index_ >= reply.index`；期间每轮都调 `ReplicateOnce()`；
6. 提交了 → `appends_total_++`、记录 propose 延迟、`ApplyCommitted()`、返回 success；
7. 超时/失去 leader → 返回 `success=false` + 当前 `term/leader_id`。

## B.10 `Vote` / PreVote（约 1994 行）

PreVote 分支：

```cpp
reply.term = current_term_;
if (request.term < current_term_) return reply;          // 不抬任期
reply.granted = request.last_log_term > last_term ||
                (== 且 last_index >= LastIndex());
```

正式投票：

1. `request.term < current_term_` → 拒绝；
2. 抬任期 → `voted_for_=-1` → `PersistHardStateLocked()`（失败直接返回，不投票）；
3. 候选人日志必须“至少和我一样新”，否则拒绝；
4. 本任期已投给别人 → 拒绝；
5. `voted_for_ = candidate` → `PersistHardStateLocked()`；失败则回滚 `voted_for_`；
6. `granted=true` + 重置选举计时。

关键顺序：**落盘成功才 `granted=true`**，否则重启后可能在同一任期投两票。

## B.11 选举与复制

- `StartElection`（约 1708 行）：`term++` → 投自己 → 落盘 → `ResetElectionDeadlineLocked` →
  给每个 peer 发 `RequestVote`；票数在 `HandleVoteReply` 里累计（用 `voted_for_us_` 集合去重）。
- `ResetElectionDeadlineLocked`（约 1628 行）：`uniform(election_timeout + id*47, 2*election_timeout + id*47)`。
- `ReplicateOnce`（约 1787 行）：锁内组包 `AppendEntriesRequest`（`prev_index=next-1`，`entries=Slice(next, last)`）；
  锁外逐个发送；锁内应用回复：
  - `success`：`match=max(match, reply.match)`、`next=match+1`；
  - `x_len>0 && x_term==0`：`next=x_len`（follower 日志短）；
  - `x_term!=0`：在本任期日志里找该 term 的最后一条 +1，找不到用 `x_index`；
  - 否则 `next=max(1, next-1)`。
  最后 `AdvanceCommitLocked`。
- `MajorityIndexLocked`（约 1661 行）：把自己和所有 peer 的 match 排序，取 `n/2` 位置（中位数）。

## B.12 `SnapshotFile`（v1）

格式：`magic 'SNP1' | version | reserved | last_index | last_term | count | count × entry | crc32`。
写入 `tmp → fsync → rename → 目录 fsync`；读取校验 magic/version/整文件 CRC。
v1 的内容是日志前缀，恢复时直接 `ResetToBase + Append(entries)`（或在挂状态机时按前缀重放）。

## B.13 去重（在 in-process 的 `ReplicatedWal` 里，不在 daemon 路径）

**纠正一个容易混淆的点**：去重不在每进程的 `ReplicaServer::Propose` 里，而在
`ReplicatedWal::AppendInternal`（`src/legacy/replication/replicated_wal.cpp:1049`，P2-4 迁移后路径）——它是“一个进程模拟整个集群”的
测试/演示 harness，被 `replication-demo` 的 leader 侧和部分测试使用。

```cpp
if (dedup_enabled) {
  const auto client_it = dedup_.find(client_id);
  if (client_it != dedup_.end()) {
    const auto seq_it = client_it->second.find(seq);
    if (seq_it != client_it->second.end()) {
      dedup_hits_++;
      return seq_it->second;  // 重复请求：返回第一次的下标，不写第二条
    }
  }
}
```

入口是 `AppendWithSeq(client_id, seq, payload, lsn)`；`Append(payload, lsn)` 传 `-1,-1` 关闭去重。

**daemon（per-process Raft）没有这条路径**：`ReplicaServer::Propose(payload, lsn)` 不带 client_id/seq，
所以“幂等”要么由上层（`LogManager`/客户端）自己做，要么只能走 `ReplicatedWal` 的进程内路径。
去重表也只在内存里，重启清空——这是已知边界。

---

# 附录 C：P1 代码细节（指标、HTTP、配置）

## C.1 `MetricsRegistry` 的数据结构

`metrics.h`：

```cpp
struct Entry {
  std::string name;
  std::string labels;
  enum class Kind { COUNTER, GAUGE, HISTOGRAM } kind;
  const Counter *counter;                 // COUNTER
  std::function<double()> getter;         // GAUGE：注册方持有对象，注册表只存取值函数
  const Histogram *histogram;             // HISTOGRAM
};
std::vector<Entry> entries_;  // 注册顺序 = 渲染顺序
```

- `RegisterCounter(name, labels, const Counter*)`：指针，值由持有方更新；
- `RegisterGauge(name, labels, std::function<double()>)`：**每次渲染时调用 getter**，
  所以可以把 `LastApplied()`、`wal_storage_->SizeBytes()` 这种“需要现算”的量做成 gauge；
- `RegisterHistogram(name, labels, const Histogram*)`；
- `Render()` 在 `latch_` 下遍历，输出：

```text
# TYPE <name> counter|gauge|histogram
<name>{<labels>} <value>
```

Histogram 额外输出每个 bucket（**累计值**）、`_sum`、`_count`。

## C.2 Histogram 的索引细节

`Histogram::Observe`（`metrics.cpp`）：

1. 线性找第一个 `value <= buckets_[i]` 的 i，`bucket_counts_[i]++`；
2. 都比它小就落进 `bucket_counts_[buckets_.size()]`（即 `+Inf`）；
3. `count_++`、`sum_micros_ += value * 1e6`（整数微秒，避免浮点累加误差）。

构造时 `bucket_counts_(buckets.size() + 1)`——早期只分配了 `buckets.size()`，
`+Inf` 那次写入直接 ASan `heap-buffer-overflow`，这是修过的真 bug（§11）。

## C.3 `HttpServer`

- `Route(path, handler)` 存 `std::map<std::string, std::function<HttpResponse()>>`；
- `ServeLoop`：`accept` → 读请求行/头部（最小实现，丢弃 body）→ 解析 `GET <path>` →
  查表 → 拼 `HTTP/1.1 <status> <reason>\r\nContent-Length: N\r\nConnection: close\r\n\r\n<body>`；
- 未命中返回 404；handler 抛异常不是预期路径（所有 handler 都是纯函数/读原子量）。

`/readyz` 的实现就是 `server.LeaderId() >= 0`：没有 leader 返回 503，K8s readinessProbe 直接用它。

## C.4 `ReplicaConfig::LoadFromFile`

- 逐行读，`#` 之后是注释，`Trim` 空格/制表；
- `key=value`，未知 key **直接失败**（防止拼写错误静默生效）；
- `peers` 用 `ParsePeers`：`id:port,id:port,...`，解析失败的项跳过；
- 支持的 key：`node_id / port / peers / wal / data_dir / wal_segment_bytes / hard_state /
  snapshot / snapshot_dir / state_machine / snapshot_interval_ms / metrics_port /
  election_timeout_ms / heartbeat_ms`。

## C.5 指标清单（注册位置 → 更新点）

| 指标 | 类型 | 更新点 | 用途 |
|---|---|---|---|
| `raft_term` | gauge | `Term()` | 观察任期抖动 |
| `raft_role` | gauge | `GetRole()` | 0/1/2，选主排障 |
| `raft_leader_id` | gauge | `LeaderId()` | 谁认为谁是 leader |
| `raft_log_last_index` / `raft_commit_index` | gauge | `LogSize/CommitIndex` | 复制进度 |
| `raft_last_applied` | gauge | `LastApplied()` | 状态机是否跟上 |
| `raft_snapshot_index/bytes` | gauge | 原子成员 | 快照进度/体积 |
| `raft_appends_total` | counter | `Propose` 成功 | 写入吞吐 |
| `raft_append_rejects_total` | counter | 非 leader 的 Propose | 客户端打错节点 |
| `raft_elections_total` | counter | `StartElection` | 选主频率 |
| `raft_leader_changes_total` | counter | `BecomeLeader` | 稳定性 |
| `raft_propose_latency_seconds` | histogram | Propose 成功/拒绝 | 写延迟 |
| `raft_peer_match_index/next_index/last_ack_seconds` | gauge | per-peer 数组 | 落后/失联定位 |
| `tcp_connections` | gauge | `ConnectionCount()` | 连接数 |
| `wal_fsync_total` | gauge | `WalFsyncCount()` | 组提交效果 |
| `raft_wal_base_index` | gauge | `CompactWal`/恢复 | 回收进度 |
| `raft_wal_compactions_total` | counter | `CompactWal` | 回收次数 |
| `raft_persist_errors` | gauge | 每次持久化失败 | 磁盘健康 |
| `wal_bytes/wal_segments/wal_records` | gauge | `WalStorage` 原子量 | 磁盘占用 |
| `raft_snapshots_total` | counter | `TakeSnapshot` 成功 | 快照频率 |
| `raft_install_snapshots_total` | counter | 安装完成 | 追平次数 |
| `raft_snapshot_chunks_total` / `raft_snapshot_bytes_sent_total` | counter | 每块发送 | 快照带宽 |
| `raft_install_snapshot_seconds` | histogram | 安装完成 | 安装耗时 |

`metrics_test` 覆盖：配置解析、HTTP 三端点、计数器增长；`wal_log_test` 断言
`wal_bytes/wal_segments/wal_records` 确实出现在渲染结果里。

---

# 附录 D：P2 代码细节（分段 WAL）

## D.1 接口语义

`WalStorage` 的每个方法都有明确的“调用方假设”：

| 方法 | 成功语义 | 调用方 |
|---|---|---|
| `Append/AppendBatch` | 返回 true = 已经 fsync | `WalWriter::Loop` |
| `Recover` | 返回 true = `entries` 是 `base` 之后所有合法记录 | `ReplicaServer::RecoverFromWal` |
| `RewindTo(n)` | 保留 `base+1 .. base+n`，其余丢弃 | 冲突回退 / 回退任务 |
| `Reset` | 清空并从 `base+1` 重新开始 | 安装快照/迁移 |
| `TruncateBefore(i)` | 删除“整段 end ≤ i”的段，活动段保留 | `CompactWal` |
| `SetBaseIndex` | 只改内存语义，下一次写/回收才落 manifest | Reset/Truncate 任务 |

`WalFile` 继承它，`SetBaseIndex/BaseIndex/TruncateBefore/SegmentCount` 用接口默认实现
（单文件没有段概念，GC 是 no-op，压缩走 `Reset`）。

## D.2 `WalLog` 的字段与不变量

```cpp
struct Segment { int start_index; size_t records; std::string path; };
std::vector<Segment> segments_;   // 按 start_index 升序
int base_index_{0};               // snapshot 边界
uint64_t segment_bytes_{64MiB};   // 懒切段阈值
size_t segment_entries_{100000};
uint64_t total_records_{0};       // 磁盘上实际记录数（含 <= base 的）
uint64_t fsync_count_{0};
FILE *active_{nullptr};           // 最后一段的写句柄
uint64_t active_bytes_, active_records_{...};
std::atomic<uint64_t> tracked_bytes_{0};
std::atomic<size_t> tracked_segments_{0};
```

不变量：

- 段按 `start_index` 升序，且相邻段满足 `next.start = prev.start + prev.records`（正常路径）；
- `segments_.back()` 是活动段；`active_->` 指向它的末尾；
- `total_records_ = Σ segment.records`；
- `tracked_bytes_ = Σ 文件大小`，`tracked_segments_ = segments_.size()`。

## D.3 打开、扫描、创建段

`Open`（约 117 行）见 §3.2。补充：

- `LoadManifest` 只解析 `base_index=`；`segment=` 行被有意忽略（恢复以目录扫描为准）；
- `ScanDirectory` 只认 `wal-*.log`，按文件名字典序排序（9 位零填充 → 时间序）；
- 读段头失败（空文件/半截）直接跳过；magic/version 不对则整个 `Open` 失败；
- `CreateSegment`（约 342 行）写 20B 头：

```text
0 magic 'WLS1'(4) | 4 version(1) | 5 reserved(3) | 8 start_index(4) | 12 base_term(4) | 16 crc32(16B)
```

`base_term` 目前恒为 0（预留给“段起始 term”的加速点），读端只校验 magic/version/start_index，
不依赖 base_term。

- `OpenActive`：`CloseActive` → `fopen(r+b)` → `fseek(END)` → `active_bytes_=ftell`、
  `active_records_=segment.records`。

## D.4 追加：懒切段 + 每条 fsync

`AppendBatch`（约 418 行）循环体：

1. 懒切段判断（见 §3.3）；
2. 校验 payload 上限；
3. 拼 24B 头 + payload + CRC（与 v1 完全一致）；
4. `fwrite` + `fflush` + `SyncFile`；**失败立即返回 false**，不推进任何计数；
5. 成功：`fsync_count_++`、`active_bytes_ += record.size()`、`active_records_++`、
   `total_records_++`、`tracked_bytes_ += record.size()`、`segments_.back().records = active_records_`。

**不写 manifest**：manifest 的 `segment=` 只用于排障，恢复时会重扫；每条都刷 manifest
会多一次 fsync（段头 20B 的小文件 fsync 也不便宜）。

## D.5 切段

`Rotate`（约 467 行）：`CloseActive` → `next_start = last.start + last.records` →
`CreateSegment(next_start)` → `SaveManifest` → `SyncDirectory(dir_)`。

顺序的意义：先关旧段（保证数据在文件里），再建新段（fsync 段头），再发布 manifest，
最后刷目录项。任何一步崩溃，恢复时要么看到旧段（没有新段），要么看到新段（旧段已完整）。

## D.6 manifest 格式

```text
version=1
base_index=<N>
segment=<start>:<绝对路径>
segment=<start>:<绝对路径>
...
```

为什么只记这两类：

- `base_index` 必须持久化（决定恢复时跳过多少）；
- 段列表只是“排障提示”，恢复以目录为准；写绝对路径是为了换机器时能看出原始位置，
  真正恢复用的是扫描到的路径。

`SaveManifest`（约 172 行）：写 `.tmp` → `fflush` → `fsync` → 删除旧文件 → `rename` →
`SyncDirectory(dir_)`。Windows 上 `rename` 不能覆盖已存在目标，所以先 `remove`。

## D.7 回收、重置、回退

**`TruncateBefore(index)`**（约 624 行）：

```cpp
if (index > base_index_) base_index_ = index;          // 能回收 = 已进快照
if (segments_.size() <= 1) return SaveManifest(error); // 活动段永远保留
for each segment except last:
  if (start + records - 1 <= index) unlink; total_records_ -= records; tracked_bytes_ -= size;
segments_ = kept; tracked_segments_ = size; SaveManifest;
```

**`Reset`**（约 606 行）：删所有段 → 计数清零 → `CreateSegment(base_index_+1)` → `SaveManifest`。

`Reset` 的 `base_index_` 是调用方先设置的：
`WalWriter::ResetAtBase(base, entries, ...)` 创建 `reset=true, base_index=base` 的 task；
`Loop` 在 `reset` 分支先 `file_->SetBaseIndex(task->base_index)` 再 `Reset`。
安装快照/leader 压缩都走这条链。

**`RewindTo(records)`**（约 503 行）：见 §3.4 的五步。补充边界：

- `records == 0` → `Reset`（回到 base+1）；
- 目标 index 落在第一段之前（全部 <= base）→ `Reset`；
- `last_kept` 超过总条数 → 返回 false（"fewer records"）；
- 目标段之后的所有段都删，无论里面有没有 `<= base` 的记录。

**`TruncateSegmentTo`**（约 567 行）：顺序读 `keep` 个 24B 头，累加
`header(24) + payload_len + crc(4)` 得到 offset；`ftruncate` + `fflush` + `fsync`；
`segment.records = keep`；按 `old_size - offset` 扣 `tracked_bytes_`。

## D.8 并发安全的指标

`tracked_bytes_/tracked_segments_` 是 `std::atomic`，写路径用默认 `seq_cst`，读用 `relaxed`。
这样 `SizeBytes()/SegmentCount()` 不需要锁，HTTP 线程读它们不会与切段/回收发生数据竞争
（之前 `SizeBytes()` 遍历 `segments_` 是 UAF/race 隐患）。

## D.9 失败路径

| 场景 | 行为 |
|---|---|
| 目录创建失败 | `Open` 返回 false |
| 段头坏（非最后一段） | `Open` 返回 false（拒绝启动） |
| 最后一段半条记录 | 截断 + 继续启动 |
| append 写/fsync 失败 | 返回 false，计数不推进；上层 `persist_errors_++` |
| manifest fsync/rename 失败 | 返回 false；内存中的段列表已更新，下次 `Open` 以磁盘为准 |
| `RewindTo` 目标超界 | 返回 false，不改任何文件 |

## D.10 测试对照

`wal_log_test`（15 项）覆盖：轮转、重开、base 恢复、整段回收、回退（含“只截目标段”）、
`RewindTo(0)`、撕裂尾、中间段损坏拒启、快照 base 跳过、快照过旧拒启、服务端跨段重启、
GC 指标、`Reset` 落 base+1。

---

# 附录 E：P3 代码细节（状态机快照 + 分块安装）

## E.1 `StateMachine` 与两种序列化格式

接口（`state_machine.h`）：

```cpp
virtual void Apply(const WalEntry &) = 0;
virtual bool Serialize(std::vector<char> *) = 0;
virtual bool Restore(const char *, size_t) = 0;
virtual void Reset() = 0;
virtual bool Query(const std::string &key, std::string *value);  // 默认 false
```

**`LogPrefixStateMachine`**：

```text
count(4) | count × { term(4) | lsn(8) | len(4) | payload(len) }
```

`Restore` 严格校验长度，截断的载荷返回 false。

**`KvStateMachine`**：

```text
count(4) | count × { klen(4) | key | vlen(4) | value }   // 按 key 升序
```

`Apply` 的 payload 语义：`k=v` 写入、`-k` 删除、无 `=` 的当作 key（值为空）。
`Serialize` 用 `std::map` 的迭代顺序（有序），所以同一状态字节稳定；
`Restore` 用局部 map，成功后才 swap（失败不破坏当前状态）。

## E.2 `SnapshotStore` 的磁盘格式与原子发布

```text
<dir>/snap-<last_index>/MANIFEST
version=2
last_index=N
last_term=T
state_bytes=B
state_crc=xxxxxxxx        # 8 位十六进制

<dir>/snap-<last_index>/state.bin      # B 字节
```

`Save`（约 116 行）：

1. `last_index > 0`；测试钩子 `fail_saves_` 可注入失败；
2. `mkdir snap-N.tmp`（先 `remove_all` 清残留）；
3. `state.bin`：`fwrite` + `fflush` + `fsync`；
4. `MANIFEST`：同上；
5. `SyncDirectory(tmp)`：让两个文件“存在”这件事可见；
6. `remove_all(snap-N)`（正常不存在）→ `rename(tmp, snap-N)`；
7. `SyncDirectory(dir)`；
8. `CleanupOlderThan(Scan())`：只留最近 `keep_generations_`（默认 2）代。

`Load`（约 283 行）：`Scan()` 取最大 index 的一代 → `ReadGeneration`：

- `MANIFEST` 可读、`version == 2`；
- `last_index` 与目录名一致；
- `state_bytes` 与 `state.bin` 实际大小一致；
- `Crc32(state) == state_crc`；
- 任何一项失败 → 返回 false，**不退回旧代**。

`CleanupBroken`：删 `*.tmp` 和缺 `MANIFEST` 的目录（daemon 启动时调用）。

## E.3 `TakeSnapshot`（约 1092 行）

```cpp
if (!state_machine_ || !snapshot_store_) return -1;
std::scoped_lock sm(state_machine_latch_);       // 与 ApplyCommitted 互斥
up_to = last_applied_;                           // 拍在“已应用”的点
if (up_to <= 0) return 0;
if (up_to <= store->LatestIndex()) return up_to; // 幂等
term = (up_to == log_.BaseIndex()) ? 0 : log_.TermAt(up_to);
state = state_machine_->Serialize();
if (!store->Save(up_to, term, state, &error)) { persist_errors_++; return -1; }
snapshot_index_ = up_to; snapshot_bytes_ = state.size(); snapshots_total_.Inc();
{ lock latch_; log_.CompactTo(up_to); }          // 内存前缀也丢掉
CompactWal(up_to);                                // 最后才删 WAL 段
```

`term` 的取法：`up_to == base` 时 `TermAt` 返回 `base_term`，但安装场景基 term 可能没存，
所以显式给 0；否则取日志里的 term。

`log_.CompactTo(up_to)` 是“leader 能触发快照安装”的前提：
只删 WAL 段、内存还留前缀时，`next_index_[peer]` 永远大于 `BaseIndex()`，
`ReplicateOnce` 会一直走 AppendEntries。

## E.4 leader 发快照（约 1145/1160 行）

`LoadSnapshotForSend`：

```cpp
if (store->LatestIndex() <= 0) TakeSnapshot();   // 没有就现打一份
if (store->LatestIndex() <= 0) return false;
return store->Load(index, term, state, &error);
```

`SendSnapshotToPeer(peer)`：

1. `snapshot_send_latch_` 内检查“上次失败时间”，失败后 500ms 内不再试（死节点节流）；
2. 读最新快照（`Load` 返回整个 `state`）；
3. 按 peer 取 `snapshot_offset_`；如果 `snapshot_send_index_[peer] != index` 说明换代，offset 归零；
4. `budget = snapshot_chunk_budget_.load()`（默认 8 块 = 512KiB）；
5. 循环发块：
   - 64KiB 切片 + `chunk_crc`；
   - `transport_->InstallSnapshotChunk` 返回 false（网络）→ 记 offset + 失败时间，返回 false；
   - `reply.term > Term()` → 退位；
   - `reply.success=false` → 用 `reply.next_offset` 续传，连续失败 3 次就归零并节流；
   - 成功 → `offset += size`、`sent++`、两个 counter 增加；
6. 预算用完 → 记 offset，返回 false（**不节流**，下一轮心跳继续）；
7. 全部发完 → 清 offset/失败时间，`match_index_[peer]=index`、`next_index_[peer]=index+1`。

## E.5 follower 收快照（约 1274 行）

**阶段 1：校验（`latch_`）**

- `request.term < current_term_`：拒绝（过期 leader）；
- 抬任期 → 先落盘；
- 认领 `leader_id_`、重置选举计时；
- `last_index <= log_.LastIndex()`：幂等成功（`installed=true`）；
- `snapshot_store_ == nullptr`、`total_bytes == 0`、`offset + data > total`：拒绝；
- `Crc32(data) != chunk_crc`：拒绝（不写盘）。

**阶段 2：暂存（`snapshot_stage_latch_`）**

- 新 `last_index` 或没有暂存路径：创建 `<snapshot-dir>/incoming-<index>.part`，计数归零；
- `offset != snapshot_stage_bytes_`：回 `next_offset = snapshot_stage_bytes_`；
- 否则按偏移追加写；成功后 `snapshot_stage_bytes_ += data.size()`、回 `next_offset`；
- 未收满：返回 `success=true, installed=false`（leader 继续发）。

**阶段 3：收尾（`apply_latch_` → `state_machine_latch_` → `latch_`）**

1. 读回整份 `state`；
2. `snapshot_store_->Save(last_index, last_term, state)`——**不挡 AppendEntries**；
3. 拿 `apply_latch_`，锁内再检查一次 `last_index <= LastIndex()`（安装期间被正常复制追上就幂等收尾）；
4. `state_machine_->Restore`；
5. 锁内：`log_.ResetToBase`、`commit=persisted=last_applied=wal_base=snapshot_index=last_index`、
   `snapshot_bytes_=state.size()`；
6. `wal_writer_->ResetAtBase(last_index, {})`；
7. 删 `.part`、清暂存状态、`install_snapshots_total_++`、记录延迟直方图。

注意：第 2 步在第 3 步之前——先让快照落盘，再切日志；即使切日志前崩溃，
重启时 `RecoverFromWal` 会发现“快照 index > WAL base”，仍然一致。

## E.6 恢复（约 944 行）

优先级：v2 store > v1 file > 无快照。

- v2：`store->Load` → `Restore` → `snapshot_index_/snapshot_bytes_`；
- v1：`Read` → 校验 `entries.size()==last_index` →（挂了状态机就）`Reset + 逐条 Apply`；
- guard：`base_index < wal_storage_->BaseIndex()` → 拒绝启动；
- `wal_storage_->SetBaseIndex(base)` → `Recover(tail)`；
- 锁内：`log_.ResetToBase(base, term)`、`Append(tail)`、`persisted=base+tail`、
  `commit=base`、`last_applied=base`；
- `wal_writer_->Start()`（必须在恢复完成后，避免 writer 与恢复并发）。

## E.7 `ApplyCommitted`（约 1065 行）

```cpp
std::scoped_lock sm(state_machine_latch_);
{ lock latch_; target=commit_index_; if (target<=last_applied_) return;
  entries = log_.EntryAt(last_applied_+1 .. target); }
for (e : entries) state_machine_->Apply(e);   // 锁外
{ lock latch_; last_applied_ = max(last_applied_, target); }
```

两个注意点：

- `state_machine_latch_` 覆盖整个“取条目 → Apply → 推进 last_applied”，所以
  `TakeSnapshot` 不会拍到一半的状态；
- Apply 在 `latch_` 外——状态机慢不会挡选举/心跳。

## E.8 v1 `InstallSnapshot`（兼容路径）

接收完整前缀（`entries.size()==last_index`），`ResetToBase` 后把 entries 逐条 `Apply` 进状态机。
协议 8/9 保留给旧客户端/旧测试；新代码走 12/13 的分块路径。

## E.9 故障注入点

- `SnapshotStore::SetFaultInjection(N)`：接下来 N 次 `Save` 失败；
- `FaultyWalStorage`：append/recover/reset/rewind 失败；
- `fault_injection_test` 断言：快照 `Save` 失败时 `TakeSnapshot()==-1`、`wal.BaseIndex()` 不变、
  `SnapshotIndex()==0`、状态机仍是旧状态；分块安装最后一块失败时不重置日志/状态机。

## E.10 测试对照

- `snapshot_state_test`（10 项）：状态机闭环、KV 压缩比、存储读写/保留两代/CRC 损坏/
  缺 MANIFEST/半截 tmp/目录名不匹配、v1→v2 迁移链、服务端“提交→快照→回收→重启恢复”、
  快照后尾部重放；
- `chunked_snapshot_test`（6 项）：分块安装、乱序续传、坏块拒绝、幂等重装、装完继续追加+重启、
  3 节点集群自动追平（leader 预算设为 1 块/轮）。

---

# 附录 F：P4 代码细节（部署与运维）

## F.1 `ValidateConfig` 的规则表

`startup.cpp` 的 `ValidateConfig` 把所有“启动前能发现”的问题集中检查，并把错误/警告分开：

| 规则 | 级别 | 代码位置 |
|---|---|---|
| `node_id >= 0` | error | `ValidateConfig` |
| `1 <= port <= 65535` | error | 同上 |
| `0 <= metrics_port <= 65535` | error | 同上 |
| `metrics_port != port` | error | 同上（监控不能和数据面共用端口） |
| `state_machine ∈ {log, kv}` | error | 同上 |
| `snapshot_interval_ms > 0` 必须有 `snapshot_dir` | error | 同上 |
| `wal_segment_bytes > 0` | error | 同上 |
| `election_timeout >= 2 * heartbeat` | warning | 同上 |
| `node_id` 在 peers 范围内 | error | 同上 |
| peers 端口非法 / 重复 | error | 同上 |
| `peers[node_id] != port` | warning（daemon 会覆盖） | 同上 |
| `data_dir` 可写探测 | error | `ProbeWritableDirectory` |
| 剩余磁盘 < 2×段大小 | warning | `std::filesystem::space` |
| 没配 `data_dir/wal` | warning（内存模式） | `ValidateConfig` |
| `snapshot_dir` 或 v1 `snapshot` 的父目录可写 | error | `ProbeWritableDirectory` |
| `hard_state` 父目录可写 | error | 同上 |

`ProbeWritableDirectory` 不是只 `access()`：它 `create_directories` → 写 `.write_probe` → 删除，
能发现“目录存在但只读/配额满”的情况。

`--check-config` 解析完参数后调用同一套校验，成功打印 `config ok (...)` 并返回 0。

## F.2 `Logger` 的两种输出

```cpp
Logger::Configure(log_json, id);
Logger::Event(LogLevel::kInfo, "listening", {{"port","7000"}, {"term","3"}, ...});
```

- 文本：`<ts> <level> node=<id> event=<name> k=v ...`；
- JSON：`{"ts":"...","level":"info","node":0,"event":"...","port":7000,...}`；
- `ts` 是 RFC3339 UTC 毫秒（`gmtime_s/gmtime_r`），跨机排障不依赖本地时区；
- 字段值全数字（`0-9/-.`）不加引号，其余字符串做 JSON 转义（`"`、`\`、`\n`、`\r`、`\t`、
  其他 <0x20 转 `\u00XX`）；
- 一次 `fwrite` 输出整行，避免并发日志交错。

daemon 只在这几个地方打日志：`snapshot_cleanup`、`metrics_listening`、`listening`、
`snapshot`、`shutdown_begin`、`shutdown_complete`。热路径不打。

## F.3 `replicationd` 的 main 流程

1. **第一遍 argv**：只找 `--config` 并加载（后面的命令行覆盖配置）；
2. 初始化变量：`id/port/idle_ms/metrics_port/wal_path/data_dir/segment_bytes/
   hard_state_path/snapshot_path/snapshot_dir/state_machine/snapshot_interval_ms/bind_address/
   peers/import_snapshot_path/log_json/check_config_only`；
3. **第二遍 argv**：逐项解析；`--help/--version` 直接返回；
4. peers 解析：`id:port` 或 `id:host:port`（`id:host:port` 允许 DNS 名）；
   没有 `--peers` 时用配置文件里的 `peers`（loopback）；
5. **迁移模式**：`--import-v1-snapshot` 在端口校验之前处理（不需要服务）；
6. 组装 `effective` 配置（命令行已覆盖）→ `ValidateConfig` → 打印 warning/error；
7. `--check-config`：只校验并退出；
8. `Logger::Configure` + `std::signal(SIGINT/SIGTERM)`；
9. 创建对象（顺序很重要）：
   - `SnapshotStore` + `StateMachine`（恢复要先装它们）；
   - v1 `SnapshotFile`（如果配了）；
   - `WalStorage`（`WalLog` 优先，否则 `WalFile`）；
   - `server.SetWalStorage` → `RecoverFromWal`；
   - `HardState` + `LoadHardState`；
   - `SetClusterPorts/SetTransport/SetBindAddress`；
   - 超时参数；
10. `server.Start()`，对称模式再 `StartRaft()`；
11. `SetMetrics`（此时 peers 已就绪）+ 启动 HTTP；
12. 启动快照线程（仅当 `snapshot_interval_ms > 0 && snapshot_store`）；
13. 主循环：无限等信号，或 idle 模式等“log/commit 不再变化”；
14. 统一 `shutdown(reason)`：停快照线程 → `server.Shutdown()` → 日志 → 返回 0。

## F.4 绑定地址与 peer DNS

- `SetBindAddress("0.0.0.0")` 时 `Start` 用 `INADDR_ANY`；否则 `inet_pton` 解析，失败直接 `Start` 返回 false；
- `TcpTransport::SetPeerAddress(node, host, port)` 写 `hosts_[node]`；
- `Connect(node)`：先 `inet_pton(AF_INET, host)`，失败再 `getaddrinfo`（`AF_INET` + `SOCK_STREAM`），
  成功后 `ConnectSocket` 500ms 超时；连接按 peer 缓存，失败会 `Reset()` 以便重连。

## F.5 `raftctl` 的实现

| 命令 | 实现 |
|---|---|
| `--status` | 对每个 port 调 `TcpTransport::QueryStats`，打印 `port role= leader= term= log= commit=` |
| `--leader` | 轮询 `QueryStats`，找 `role==2` |
| `--propose k=v --count N` | 先找 leader，再 `TcpTransport::Propose(leader, payload, lsn, &reply)`，失败返回 1 |
| `--query k` | `TcpTransport::Query`（严格 ReadIndex，读时刻多数派心跳确认），打印 `found/value` |
| `--snapshot` | `TcpTransport::TakeSnapshot`，触发一代快照并打印 index/bytes（备份用） |
| `--auth-token s` | 给 `TcpTransport` 设置共享密钥，连接时先发 `kAuth` 握手 |
| `--wait-leader` | 50ms 轮询直到有 leader 或超时 |
| `--wait-log N` | 轮询所有节点 `log_size >= N` |
| `--snapshot` + backup/restore 脚本 | 已实现在线快照备份 MVP（RPO=触发点）；见 `scripts/linux/backup_snapshot.sh` / `restore_snapshot.sh` |

`QueryStats` 解码对尾部字段（`leader_id/role`）是“有就读、没有默认 -1”，所以新旧版本混跑也能查状态。

## F.6 部署制品关键字段

**systemd**（`deploy/systemd/replicationd.service`）：

- `ExecStartPre=... --check-config`：配置错误在起服务前失败；
- `KillSignal=SIGTERM`、`TimeoutStopSec=30`、`Restart=always`、`RestartSec=2`；
- `ProtectSystem=strict` + `ReadWritePaths=/var/lib/replicationd`：只允许写数据目录；
- `LimitNOFILE=65536`、`NoNewPrivileges`、`CapabilityBoundingSet=`。

**K8s**（`deploy/k8s/`）：

- headless Service + `publishNotReadyAddresses`：Pod 起来前 DNS 就可解析，节点才能互相拉票；
- `volumeClaimTemplates` 每个 Pod 一块 PVC 挂 `/var/lib/replicationd`；
- readiness `/readyz`（有 leader 才 200）、liveness `/healthz`；
- PDB `minAvailable: 2`；`podAntiAffinity` 尽量打散；
- `readOnlyRootFilesystem` + 非 root + 去掉 capabilities；
- 启动命令里用 `HOSTNAME` 最后一段做 node id，peers 用 `replication-<i>.replication.<ns>.svc...`。

## F.7 SIGTERM 时序

```text
SIGTERM → handler 置 g_stop（只碰 sig_atomic_t）
主循环看到 → Logger shutdown_begin
  → snapshot_stop=true; join 快照线程
  → server.Shutdown():
      StopRaft()            // 不再选举/心跳
      Stop()                // 关监听、join accept 线程、shutdown+join 所有 worker
      wal_writer_->Stop()   // 排空队列、join IO 线程
  → Logger shutdown_complete
  → return 0
```

顺序的理由：`StopRaft` 先停“会继续写日志”的线程，`Stop` 等所有请求处理完，最后才排空 writer；
反过来的话，停机过程中还可能产生新的写入，`Stop` 之后 writer 已关就丢数据。

---

# 附录 G：P5 代码细节（故障注入、崩溃矩阵、网络、线性一致、DST）

## G.1 `FaultyWalStorage`

`fault_injection.h/cpp`：

```cpp
struct FaultPlan {
  int fail_append_at, fail_recover_at, fail_reset_at, fail_rewind_at;
  int crash_before_append_at, crash_after_append_at;
};
```

每个方法先 `calls_++`，等于计划值就：
- `fail_*`：`injected_failures_++`，返回 false 并填 error；
- `crash_*`：`std::_Exit(9)`（跳过析构/flush，模拟掉电）。

其余调用完全透传给 `inner_`。`AppendCalls()/RecoverCalls()/InjectedFailures()` 供测试断言。

## G.2 `crash_matrix_test` 的 fork 细节

子进程：

```cpp
WalLog wal{dir}; wal.SetSegmentLimits(1MB, segment_entries);
wal.Open();
FaultPlan plan; plan.crash_before_append_at = at;   // 或 after
FaultyWalStorage faulty{&wal, plan};
for (i=1..10) faulty.Append(MakeEntry(i));
_exit(0);   // 没触发崩溃点
```

父进程 `waitpid`，要求 `WIFEXITED && WEXITSTATUS==9`；然后用新的 `WalLog` `Open+Recover`：

- `crash_before_append_at=at` → 磁盘上 `at-1` 条；
- `crash_after_append_at=at` → 磁盘上 `at` 条（fsync 已发生）。

段边界用例把 `segment_entries` 设为 2，在 3/4/5 处崩，覆盖“刚切完段/段写一半”。

## G.3 `verify_p5.sh` 的 soak 逻辑

1. 先跑 `fault_injection_test`、`crash_matrix_test`（存在才跑，否则 FAIL）；
2. 起 3 个 daemon（分段 WAL + v2 快照 + 100ms 自动快照），`wait_leader`；
3. soak 循环（默认 30s）：
   - 每轮 `raftctl --propose sN --count 3`，成功就 `acked += 3`；
   - 每 6 轮 `kill -9` 一个节点（轮换 0/1/2），`wait` 后立即重启；
   - 每轮读 `/proc/<pid>/status` 的 `VmRSS` 和 `/proc/<pid>/task` 数量，记最大值；
4. 收尾 `drain` 提案：**新 leader 必须提交一条当前任期的记录**，才能把旧任期尾部一起带进 commit；
5. `wait_log(acked)`（45s）+ 等 `min(commit) >= acked`（20s）；
6. `--status` 对比三副本 log 差 ≤ 3；
7. RSS > 512MB 或线程 > 200 判失败；
8. 逐个 SIGTERM，退出码非 0 判失败。

## G.4 网络故障注入

```cpp
struct NetworkFaults { bool partition; int drop_every_nth; int delay_ms; };
void TcpTransport::SetNetworkFaults(int peer, const NetworkFaults &);
```

- 按 peer 存 `faults_`，`fault_latch_` 保护；`ShouldDrop(peer)` 在**每个出站 RPC 开头**调用：
  `SendAppendEntries / RequestVote / InstallSnapshot / InstallSnapshotChunk / Propose / Query / QueryStats`；
- `partition` 直接 `dropped_++` 返回 true；
- `drop_every_nth` 用 per-peer 计数器取模；
- `delay_ms` 在锁外 `sleep_for`；
- 单向语义：A 配 `partition(B)` 只影响 A→B，B→A 需要 B 自己配，所以能构造非对称分区。

`cluster_faults_test` 用它：先写 8 条并读回，再 `SetNetworkFaults(follower, {true,...})` 写 4 条
（2/3 多数派仍提交），恢复后等 follower 追平，再 50% 丢包写 4 条，最后把历史交给检查器。

## G.5 `Query` 的 ReadIndex 实现

见 §4.5/E？不，见正文。代码级要点：

- 锁内：term 处理、`role != LEADER` 返回、`state_machine_ == nullptr` 返回；取 term/read_index/last_index/last_term；
- 锁外：向每个 peer 发一轮空 AppendEntries（当前 term）；统计同 term 回复，达到 quorum 才算读时刻仍为 leader；reply.term 更高立即退位并失败；
- 重新确认 role/term 未变，取最新 `commit_index_`（读点）；
- 锁外轮询 `LastApplied() >= read_index`，1ms 间隔，2s 超时；
- 最后在 `state_machine_latch_` 下 `Query`，`found` 区分“key 不存在”和“值为空”。
- lease 快路径可选（`--lease-read`，默认关闭；依赖有界时钟漂移），不支持 follower 读。

## G.6 线性一致性检查器

```cpp
struct LinearizabilityOp {
  enum class Kind {kWrite,kRead};
  enum class Status {kOk,kFailed,kUnknown};
  Kind kind; std::string value; int64_t start_ms, end_ms; Status status{kOk};
};
bool CheckLinearizable(history, reason, initial_value = "");
```

DFS 状态：`(mask, current_value)`：

- 候选：未线性化且 `start <= min(end of 未线性化)` 的操作；
- 读：`op.value == current_value` 才能选；
- 写：`kOk` 必须更新当前值；`kFailed` 跳过；`kUnknown` 写有“生效/不生效”两条分支；
- 失败记忆化：key = 4×`uint64_t` mask（小端）+ `\x1f` + value；
- 上限 **256** 个操作（4 个 `uint64_t` 位掩码）；未知读不进入有效历史。

## G.7 DST 模拟器

`dst_sim.h` 的结构：

```cpp
struct SimConfig { int nodes; int64_t tick_ms, heartbeat_ms, election_min/max, rpc_delay;
                   double drop_probability; size_t max_events; };
struct SimMessage { Type; from, to; term, leader_id; prev_index, prev_term, leader_commit;
                    entries; success, match_index, x_term, x_index, x_len; granted; };
struct SimNode { role, term, voted_for, leader_id; LogStore log; commit, last_applied;
                 next/match maps; election_deadline, heartbeat_deadline;
                 std::vector<WalEntry> durable_log; int durable_term, durable_vote;
                 unique_ptr<KvStateMachine>; mt19937_64 rng; };
```

事件队列：`priority_queue<Event>`，比较 `(time, seq)`；`RunUntilQuiet(ms)` 反复 pop 直到
`time > now + ms` 或 `max_events`。

每个节点启动时调度一个 `Tick`；`Tick`：

- leader：到 `heartbeat_deadline` 就 `SendAppendEntries` 给所有 peer；
- 非 leader：到 `election_deadline` 就 `StartElection`；
- 然后调度下一个 `Tick`（`tick_ms` 后）。

`StartElection`：`term++`、投自己、`Persist`、给所有 peer 发 `RequestVote`；
`HandleVoteReply` 用 `voted_for_us_`（`(term, voter)` 集合）计票，过半 `BecomeLeader`。

`HandleAppendEntries`：term、prev 检查、冲突截断、追加、`Persist`（内存→durable）、
`commit=min(leader_commit, last)`、`ApplyCommitted`。

`AdvanceCommit`：

```cpp
matches = 各节点 match（自己用 LastIndex）
sort desc; candidate = matches[n/2];
for (index = candidate; index > commit; --index)
  if (commit_anything_ || log.TermAt(index) == term) { commit = index; break; }
```

`SetCommitAnything(true)` 就是突变：去掉 `TermAt==term` 条件。

`CheckInvariants`：选举安全（`leaders_by_term_`）、已提交一致性（`committed_` map）；
`VerifyConvergence`：活节点在 `min(commit)` 之前逐条相同。

`Crash(id, torn)`：`durable_log` 可选 `pop_back()`（torn），内存日志重置为 durable，
term/vote 复位，状态机 `Reset()`；`Restart` 重新调度 Tick，并按 `event_count_` 重播种 RNG。

## G.8 测试对照表

| 文件 | 用例数（Linux） | 钉住的行为 |
|---|---|---|
| `wal_file_test` | 8 | 记录格式、撕裂尾、CRC 损坏、组提交 fsync 合并 |
| `wal_log_test` | 15 | 轮转、重开、base、GC、段内回退、损坏拒启、GC 指标 |
| `compaction_test` | 4 | 压缩、快照拼前缀、落后 follower 自动追、重启 |
| `durability_test` | 4 | 先落盘再 ACK、冲突截断、投票持久化 |
| `snapshot_test` | 1 | v1 快照恢复 |
| `snapshot_state_test` | 10 | 状态机、v2 存储、服务端快照链、v1 迁移、尾部重放 |
| `chunked_snapshot_test` | 6（Windows 5） | 分块、续传、坏块、幂等、重启、集群自动追平 |
| `startup_test` | 6 | 配置校验、可写探测 |
| `fault_injection_test` | 4 | append/recover/快照/安装失败路径 |
| `crash_matrix_test` | 4（POSIX） | fsync 前/后、段边界、正常退出 |
| `prevote_test` | 2（POSIX） | 预投票失败不抬任期、PreVote→正式投票顺序 |
| `fault_rpc_test` | 1（POSIX） | 远程设置网络故障后出站 RPC 被丢弃、清除后可重新选主 |
| `append_batch_test` | 2（POSIX） | 5000 条 backlog / 9MiB payload 分批追平 |
| `linearizability_test` | 7 | 检查器正/负例 |
| `cluster_faults_test` | 1（POSIX） | 分区/丢包下历史线性一致 |
| `dst_test` | 8 | DST 混沌 + 突变校准 + 确定性 |
| `wal_log_test` 等其余 | — | 见 §12 验收矩阵 |

---

# 附录 H：三条端到端调用链（函数级）

## H.1 客户端写

1. `raftctl --propose` → `TcpTransport::Propose(node,...)`（编码 `kPropose`）；
2. `ReplicaServer::ServeConnection` 解码 → `Propose(payload, lsn)`；
3. `Propose` 锁内 `log_.Append` → `reply.index`；
4. `wal_writer_->Append`（`Submit` → IO 线程 `AppendBatch` → fsync）；
5. `persisted_index_` 更新；
6. 循环 `ReplicateOnce`：组包 → 发 `kAppendEntries` → 收 `kAppendReply` → `match/next` 更新 →
   `AdvanceCommitLocked`；
7. 多数派后 `commit_index_ >= index`；
8. `ApplyCommitted`：状态机 `Apply`；
9. `reply.success=true` → `kProposeReply` → `raftctl` 打印 `committed index=...`。

## H.2 崩溃恢复

1. `WalLog::Open` → `ScanDirectory`（按文件重建段）→ `ScanSegmentFile`（CRC/截断）；
2. `ReplicaServer::RecoverFromWal`：
   - v2：`SnapshotStore::Load` → `ReadGeneration`（CRC）→ `StateMachine::Restore`；
   - v1：`SnapshotFile::Read` → 前缀重放；
   - guard：`base < wal->BaseIndex()` → 拒绝；
3. `wal->SetBaseIndex(base)` → `Recover(tail)`（跳过 `<= base`）；
4. `log_.ResetToBase` + `Append(tail)`；
5. `commit=base`、`last_applied=base`、`persisted=base+tail`；
6. `wal_writer_->Start`；
7. 之后 leader 的 `AppendEntries` 把 `commit` 往前推，`ApplyCommitted` 增量应用。

## H.3 落后 follower 安装

1. leader `ReplicateOnce`：`next_index[peer] <= log_.BaseIndex()` → `need_snapshot`；
2. `LoadSnapshotForSend`：没有快照先 `TakeSnapshot` → `Store::Load`；
3. `SendSnapshotToPeer` 循环：64KiB 块 + offset + CRC → `TcpTransport::InstallSnapshotChunk`；
4. follower `InstallSnapshotChunk`：
   - 校验 term/幂等/长度/CRC；
   - `.part` 追加（offset 不符回 `next_offset`）；
   - 收满：读回 → `SnapshotStore::Save` → `apply_latch_` → `Restore` → `ResetToBase` →
     `ResetAtBase` → 删 `.part`；
5. leader 收到 `installed` → `match_index=index`、`next_index=index+1`。

## H.4 快照生成（leader/follower 通用）

`TakeSnapshot`：`state_machine_latch_` → `last_applied_` → 幂等检查 → `Serialize` →
`SnapshotStore::Save` → 更新指标 → `log_.CompactTo` → `CompactWal`。

---

# 附录 I：并发与锁

## I.1 线程清单

| 线程 | 创建位置 | 退出方式 |
|---|---|---|
| accept 线程 | `ReplicaServer::Start` | `Stop()` join |
| 每连接 worker | `ServeLoop` | 连接关闭/`Stop()` shutdown + join |
| Raft ticker | `StartRaft` | `StopRaft()` join |
| WalWriter IO | `WalWriter::Start` | `Stop()` join |
| 快照线程 | daemon main | `snapshot_stop` + join |
| HTTP 线程 | `HttpServer::Start` | 析构/Stop |

## I.2 锁与保护对象

| 锁 | 保护 |
|---|---|
| `latch_` | `role/term/voted_for/leader_id/log_/commit/last_applied/persisted_index_/next/match/last_ack/cluster_ports/...` |
| `apply_latch_` | 整条 `Apply`；legacy `InstallSnapshot`；分块安装的“收尾” |
| `state_machine_latch_` | `ApplyCommitted` 与 `TakeSnapshot/Restore` 互斥 |
| `snapshot_stage_latch_` | follower 暂存路径/偏移 |
| `snapshot_send_latch_` | per-peer offset、换代、失败时间 |
| `connections_latch_` | `connections_/workers_` |
| `stop_latch_` | `Stop()` 幂等 |
| `WalWriter::mutex_/completion_cv_` | 任务队列与等待者 |
| `WalWriter::io_mutex_` | 真正写文件的串行化 |
| `SnapshotStore::latch_` | Save/Load/Scan/统计 |

## I.3 拿锁顺序

```text
apply_latch_  →  state_machine_latch_  →  latch_（latch_ 是叶子锁）
```

- `Apply`：`apply_latch_` → `latch_`（scope）→ 释放 → `ApplyCommitted`（`state_machine_latch_` → `latch_`）；
- `TakeSnapshot`：`state_machine_latch_` → `latch_`；
- 分块安装收尾：`apply_latch_` → `latch_`（幂等检查，释放）→ `state_machine_latch_` → `latch_`。

**不在持有 `latch_` 时去拿 `apply_latch_/state_machine_latch_`**，所以没有环。
WAL 的写由 `io_mutex_` 串行，存储实现内部不再拿 Raft 锁。

## I.4 锁内绝不做的两件事

1. **fsync**：`Apply`/`Propose` 都在锁外调 `WalWriter`；
2. **网络 IO**：`ReplicateOnce` 锁内只组包，发送在锁外；`SendSnapshotToPeer` 完全在锁外。

## I.5 原子量清单

`persist_errors_`、`wal_base_index_`、`snapshot_index_`、`snapshot_bytes_`、
`tracked_bytes_/tracked_segments_`、`snapshot_chunk_budget_`、`dropped_`、
`requests_/rejected_/max_connections_`、`stop_/raft_stop_/ticker_stop_/snapshot_stop`。

## I.6 已知并发注意点

- `stop_` 与监听 fd：`Stop()` 先 join accept 线程再 `listen_socket_.Reset()`，否则 fd 号会被复用；
- worker 回收：`ReapWorkers()` 每 accept 一次调用，避免长跑攒 joinable 线程；
- 连接所有权：`SocketHandle` 独占，worker 退出时先从 `connections_` 里 `Release()` 再 close；
- 快照安装与正常复制：靠 `apply_latch_` 串行，收尾会重新检查 `last_index` 做幂等。

---

# 附录 J：错误语义与返回值约定

## J.1 `bool + std::string *error`

所有落盘函数都是这个约定：返回 false 时 `*error` 非空（允许传 nullptr 表示不关心）。
上层（`Apply/Propose/TakeSnapshot/RecoverFromWal`）把失败转成：
`persist_errors_++`、`reply.success=false`、或“拒绝启动”。

## J.2 哪些失败会累加 `persist_errors_`

| 位置 | 失败 |
|---|---|
| `Apply` | `RewindTo` 或 `AppendBatch` 失败 |
| `Propose` | `WalWriter::Append` 失败 |
| `TakeSnapshot` | `Serialize` / `Save` 失败 |
| `InstallSnapshotChunk` | 暂存写/读失败、`Save` 失败、`Restore` 失败 |
| `CompactWal` | `TruncateStorage` 失败 |
| `Vote` | `PersistHardStateLocked` 失败（不累加？它直接返回；`persist_errors_` 在 `PersistHardStateLocked` 里加） |

## J.3 RPC 返回 false 与 `reply.success=false` 的区别

- 传输层方法（`TcpTransport::SendAppendEntries` 等）返回 false = **网络/协议失败**，
  调用方当作丢包重试；
- `reply.success=false` = **对端收到了，但业务拒绝**（term 过期、日志不匹配、没多数派、磁盘失败）；
- 两者都不能当成“成功”。

## J.4 拒绝启动的条件

| 条件 | 位置 |
|---|---|
| WAL 目录不可创建 | `WalLog::Open` |
| 段头 magic/version 坏 | `ScanDirectory` |
| 中间段损坏 | `ScanSegmentFile`（`allow_truncate=false`）|
| 快照比 WAL base 旧 | `RecoverFromWal` |
| 快照 CRC/长度/目录名不一致 | `SnapshotStore::Load` |
| 状态机拒绝快照载荷 | `Restore` |
| hard state 读失败 | `LoadHardState` |
| 配置非法/目录不可写 | `ValidateConfig` |

## J.5 测试如何钉住这些语义

- `fault_injection_test`：append 失败不回 ACK、recover 失败拒启、快照失败不回收、
  安装失败不换日志；
- `crash_matrix_test`：fsync 前只丢正在写的一条、fsync 后一条不少；
- `wal_log_test`：中间段坏拒启、快照过旧拒启；
- `snapshot_state_test`：CRC 坏/缺 MANIFEST/目录名不匹配都拒绝加载。

---

# 附录 K：扩展指引（改这个项目时怎么下手）

## K.1 加一个新的 RPC

1. `MsgType` 加一个值（下一个是 16/17）；
2. 定义 `XxxRequest/XxxReply` 结构体（`tcp_transport.h`）；
3. 写 `EncodeXxx/DecodeXxx`（`ByteWriter/ByteReader`，末尾 `AtEnd()`）；
4. `ServeConnection` 加分支：解码 → 调服务端方法 → 编码回复；
5. `TcpTransport` 加客户端方法（`Connect` + `WriteFrame` + `ReadFrame` + `Reset()` on failure）；
6. 服务端方法里遵守锁顺序（需要 `latch_` 的短临界区，网络/磁盘在锁外）；
7. 测试：直接 `TcpTransport` 调，或起两个 `ReplicaServer`。

## K.2 加一个指标

1. `ReplicaServer` 加 `Counter/Gauge/Histogram` 成员（或在 `SetMetrics` 里用 lambda）；
2. `SetMetrics` 注册（名字带 `node` label）；
3. 更新点放在**状态改变处**（例如 `CompactWal` 里 `wal_compactions_total_.Inc()`）；
4. 测试：`metrics.Render()` 里断言字符串（`wal_log_test` 已经这么做）。

## K.3 改 WAL 段格式

1. 段头/记录头的 `version` 字段加值；
2. `ScanSegmentFile` 同时接受旧版本（读时分支），写时只写新版本；
3. 迁移：`replicationd --import-v1-snapshot` 是 v1→v2 的先例；段格式迁移要类似的一次性工具；
4. 测试：旧格式文件 + 新代码恢复；新格式 + 旧代码应“拒绝并给提示”。

## K.4 加一个状态机

1. 实现 `Apply/Serialize/Restore/Reset`，需要读就实现 `Query`；
2. 保证 `Apply` 确定性、`Serialize` 覆盖全量状态、`Restore` 失败不破坏当前状态；
3. 在 daemon 的 `--state-machine` 加一个分支；
4. 加测试：序列化-恢复闭环、同状态字节稳定、快照安装后继续 Apply。

---

# 附录 L：代码索引与测试索引

## L.1 主要函数 → 行号（当前版本）

| 文件 | 函数 | 行 |
|---|---|---|
| `wal_file.cpp` | `Open/AppendBatch/Sync/Recover/RewindTo` | 78/144/106/201/274 |
| `wal_writer.cpp` | `Submit/Loop/ResetAtBase/TruncateStorage` | 63/165/123/143 |
| `wal_log.cpp` | `Open/ScanDirectory/ScanSegmentFile` | 117/214/264 |
| | `AppendBatch/Rotate/Recover` | 418/467/481 |
| | `RewindTo/TruncateSegmentTo/Reset/TruncateBefore` | 503/567/606/624 |
| `snapshot_store.cpp` | `Save/ReadGeneration/Load` | 116/192/283 |
| `tcp_transport.cpp` | `RecoverFromWal/ApplyCommitted/TakeSnapshot` | 944/1065/1092 |
| | `SendSnapshotToPeer/InstallSnapshotChunk` | 1160/1274 |
| | `AdvanceCommitLocked/RaftLoop/StartElection` | 1655/1665/1708 |
| | `ReplicateOnce/Propose/Query` | 1787/1865/1930 |
| | `Vote/Apply` | 1994/2102 |
| `startup.cpp` | `ProbeWritableDirectory/ValidateConfig` | 39/75 |
| `log.cpp` | `Configure/Event` | 59/97 |

## L.2 测试文件 → 用例数（Linux 过滤集；Windows 上 POSIX-only 为空跑）

| 文件 | 数量 |
|---|---|
| `wal_file_test` / `wal_log_test` | 8 / 15 |
| `compaction_test` / `durability_test` / `snapshot_test` | 4 / 4 / 1 |
| `snapshot_state_test` / `chunked_snapshot_test` | 10 / 6（Windows 5） |
| `startup_test` / `fault_injection_test` | 6 / 4 |
| `crash_matrix_test` / `cluster_faults_test` / `append_batch_test` / `prevote_test` | 4 / 1 / 2 / 2（均 POSIX） |
| `linearizability_test` / `dst_test` | 7 / 8 |
| 其余（协议/选举/日志/指标/分区/并发等） | 见 `ctest -N` |

## L.3 脚本索引

| 脚本 | 作用 |
|---|---|
| `scripts/linux/ci.sh` | 全量 CI：build/unit/layer/docs/format/backup/PITR/chaos smoke/stress/ASan/TSan/UBSan/Valgrind/coverage |
| `scripts/linux/run_tests.sh` | 复制层测试 + demo |
| `scripts/linux/run_demo.sh` | 多进程 demo（可带 `--data-dir`） |
| `scripts/linux/verify_p4.sh` | SIGTERM/kill -9/滚动重启/备份恢复 |
| `scripts/linux/verify_p5.sh` | 故障注入 + 崩溃矩阵 + soak |

---

## 附：本文档与正文的对应关系

| 正文 | 附录 |
|---|---|
| §4 P0 | 附录 B |
| §5 P1 | 附录 C |
| §6 P2 | 附录 D |
| §7 P3 | 附录 E |
| §8 P4 | 附录 F |
| §9 P5 | 附录 G |
| §2 数据流/§15 讲法 | 附录 H（函数级时序） |
| §3.4 线程与锁 | 附录 I |
| §11 bug 清单/§13 边界 | 附录 J |

> 维护建议：改代码后优先更新“函数名 + 行为”，行号只在方便时同步；
> 新增测试时在 L.2/§12 两处都登记，避免数字漂移。

---
---

# 附录 M：逐小功能源码实现（P0–P5）

> 附录 A–L 是“按模块讲”，本附录是“**按小功能逐条展示真实代码片段**”：
> 每个条目 = 一个可独立讲清楚的小功能 + 对应源码 + 为什么这么写。
> 代码片段都从仓库里摘出，路径和行号是当前版本；**为便于阅读，部分片段省略了错误处理分支、
> 日志和断言**（省略号或注释标出），逻辑顺序不变；逐字确认时以仓库原文为准。
>
> D7 对 `src/replication` 做过一次 clang-format（C12），历史行号可能相对旧稿有小幅漂移；
> 查代码时优先按函数名/符号搜索，`scripts/lint_docs.py` 会校验符号存在（不校验精确行号）。

## M.1 P0：不丢数据

### M.1.1 记录头：24 字节、全小端

`src/replication/wal_file.cpp:165-177`

```cpp
std::array<char, kHeaderBytes> header{};
PutU32(header.data(), 0, kRecordMagic);              // 'WAL1'
header[4] = static_cast<char>(kRecordVersion);       // 1
PutU32(header.data(), 8, static_cast<uint32_t>(entry.term));
PutU64(header.data(), 12, static_cast<uint64_t>(entry.lsn));
PutU32(header.data(), 20, static_cast<uint32_t>(entry.payload.size()));
```

为什么手写 `PutU32/PutU64` 而不 `memcpy` 结构体：结构体有 padding，会把栈上的残留字节写进文件；
端序/对齐随编译器变，跨机器/跨编译器就坏了。手写小端是“文件格式”最便宜的稳定做法。

### M.1.2 一条记录的 CRC 覆盖范围

`src/replication/wal_file.cpp:172-178`

```cpp
const std::size_t record_start = buffer.size();
buffer.insert(buffer.end(), header.begin(), header.end());
buffer.insert(buffer.end(), entry.payload.begin(), entry.payload.end());
std::array<char, 4> crc_bytes{};
PutU32(crc_bytes.data(), 0, Crc32(buffer.data() + record_start, buffer.size() - record_start));
buffer.insert(buffer.end(), crc_bytes.begin(), crc_bytes.end());
```

CRC 覆盖“头 + payload”，不覆盖自己。恢复时先读头、再读 payload、再读 4B CRC，
`Crc32(header+payload)` 与文件里的 CRC 比对——不一致就截断，绝不把坏记录交给上层。

### M.1.3 一次 write + 一次 fsync

`src/replication/wal_file.cpp:180-189`

```cpp
if (!WriteExact(file_, buffer.data(), buffer.size()) || !Sync()) {
  *error = "write/fsync failed for " + path_;
  return false;
}
size_bytes_ += buffer.size();
record_count_ += entries.size();
last_lsn_ = entries.back().lsn;
```

整批记录先拼进一个 buffer，只 `write` 一次、`Sync()` 一次——这是组提交在“单文件层”的落点。
计数只在 fsync 成功后推进：失败时文件可能半写，但调用方不会被骗。

### M.1.4 `Sync()`：先 fflush 再 fsync，失败也要计数

`src/replication/wal_file.cpp:106-119`

```cpp
auto WalFile::Sync() -> bool {
  if (file_ == nullptr) return false;
  fsync_count_++;
  if (std::fflush(file_) != 0) return false;
#if defined(_WIN32)
  return _commit(_fileno(file_)) == 0;
#else
  return ::fsync(fileno(file_)) == 0;
#endif
}
```

`fsync_count_++` 放在真正调用前：统计的是“尝试次数”，排障时能区分“没调 fsync”和“调了但失败”。
`fflush` 必须在前：`fsync` 只保证内核缓冲落盘，不保证 stdio 缓冲已交给内核。

### M.1.5 恢复的四类截断点

`src/replication/wal_file.cpp:214-261`

```cpp
if (read_bytes == 0) break;                                  // 正好在记录边界
if (read_bytes != header.size()) { TruncateAt(offset); break; }   // 头部半条
if (GetU32(header.data(), 0) != kRecordMagic ||
    static_cast<uint8_t>(header[4]) != kRecordVersion) {     // magic/version 坏
  TruncateAt(offset); break;
}
const uint32_t payload_length = GetU32(header.data(), 20);
if (payload_length > kMaxPayloadBytes) { TruncateAt(offset); break; }
...
if (Crc32(record.data(), record.size()) != GetU32(crc_bytes.data(), 0)) {
  TruncateAt(offset); break;                                 // CRC 不匹配
}
```

`offset` 只在“这条记录完整通过校验”后才前进，所以每种截断都落在记录边界上，
下一次启动不会在坏记录中间继续解析。

### M.1.6 `RewindTo`：只扫头、只截断

`src/replication/wal_file.cpp:286-323`

```cpp
while (count < records) {
  std::array<char, kHeaderBytes> header{};
  if (std::fread(header.data(), 1, header.size(), file_) != header.size()) { ... return false; }
  ...
  const long next = std::ftell(file_) + static_cast<long>(payload_length) + 4;
  if (std::fseek(file_, next, SEEK_SET) != 0) { ... return false; }
  offset = static_cast<std::uint64_t>(next);
  count++;
}
if (!TruncateAt(offset)) { ... return false; }
record_count_ = count;
```

冲突回退只需要“保留前 N 条”，不需要读 payload/校验 CRC，所以只扫 24B 头跳到下一条；
`TruncateAt` 用 `_chsize_s`/`ftruncate`，然后把文件指针放回末尾。

### M.1.7 组提交的任务与等待协议

`src/replication/wal_writer.cpp:63-73`、`wal_writer.h`

```cpp
struct Task {
  std::vector<WalEntry> entries;
  bool rewind{false}; bool reset{false}; bool truncate{false};
  int base_index{-1}; int truncate_index{0}; std::size_t rewind_records{0};
  bool done{false}; bool ok{true}; std::string error;
};
```

```cpp
auto WalWriter::Submit(const std::shared_ptr<Task> &task) -> bool {
  { std::scoped_lock lock(mutex_); queue_.push_back(task); }
  cv_.notify_one();
  std::unique_lock<std::mutex> lock(mutex_);
  completion_cv_.wait(lock, [&task] { return task->done; });
  return task->ok;
}
```

调用方把任务入队后在 `completion_cv_` 上等 `done`；`wait` 会释放 `mutex_`，
所以 IO 线程可以继续取队列——这是“调用方不持有自己的锁等磁盘”的实现。

### M.1.8 合并窗口

`src/replication/wal_writer.cpp:165-177`

```cpp
std::unique_lock<std::mutex> lock(mutex_);
cv_.wait(lock, [this] { return stop_.load() || !queue_.empty(); });
if (queue_.empty() && stop_.load()) break;
cv_.wait_for(lock, std::chrono::microseconds(kGroupCommitWindowUs), [this] { return stop_.load(); });
batch.swap(queue_);
```

`kGroupCommitWindowUs = 500`（0.5ms）。第一个 wait 等“有活干”，第二个 wait_for 是合并窗口：
窗口内到达的任务会一起被 swap 出来，付一次 fsync。

### M.1.9 合并批次：一次 `AppendBatch`

`src/replication/wal_writer.cpp:190-210`

```cpp
if (!has_rewind) {
  std::vector<WalEntry> merged;
  std::size_t total = 0;
  for (const auto &task : batch) total += task->entries.size();
  merged.reserve(total);
  for (const auto &task : batch) merged.insert(merged.end(), task->entries.begin(), task->entries.end());
  const bool ok = file_->AppendBatch(merged, &failure);
  for (auto &task : batch) { task->ok = ok; if (!ok) task->error = failure; }
  if (ok) appended_records_ += merged.size();
}
```

N 个并发调用只有 1 次 write+fsync；失败时整批都标记失败（不能只让第一个失败、后面的假装成功）。

### M.1.10 含截断的任务必须串行

`src/replication/wal_writer.cpp:181-188, 211-246`

```cpp
bool has_rewind = false;
for (const auto &task : batch) {
  if (task->rewind || task->reset || task->truncate) { has_rewind = true; break; }
}
```

```cpp
if (task->reset) {
  if (task->base_index >= 0) file_->SetBaseIndex(task->base_index);
  task->ok = file_->Reset(&task->error);
  if (task->ok && !task->entries.empty()) task->ok = file_->AppendBatch(task->entries, &task->error);
} else if (task->truncate) {
  if (task->base_index >= 0) file_->SetBaseIndex(task->base_index);
  task->ok = file_->TruncateBefore(task->truncate_index, &task->error);
} else if (task->rewind) {
  task->ok = file_->RewindTo(task->rewind_records, &task->error);
}
```

截断类任务不能和普通 append 合并（顺序敏感）：它们按入队顺序逐个执行，且失败会传播给后续任务。

### M.1.11 `Apply`：任期、leader 认领、prev 检查

`src/replication/tcp_transport.cpp:2110-2143`

```cpp
if (request.term < current_term_) { reply.term = current_term_; return reply; }
if (request.term > current_term_) {
  current_term_ = request.term;
  if (!PersistHardStateLocked()) { reply.term = current_term_; return reply; }
}
role_ = Role::FOLLOWER;
leader_id_ = request.leader_id;
ResetElectionDeadlineLocked();
reply.term = current_term_;

const int last = log_.LastIndex();
if (request.prev_log_index > last) { reply.x_len = last + 1; return reply; }
if (request.prev_log_index >= log_.BaseIndex() &&
    log_.TermAt(request.prev_log_index) != request.prev_log_term) {
  const int x_term = log_.TermAt(request.prev_log_index);
  int x_index = request.prev_log_index;
  while (x_index > log_.BaseIndex() && log_.TermAt(x_index - 1) == x_term) x_index--;
  reply.x_term = x_term; reply.x_index = x_index; return reply;
}
```

`x_len` 是“我太短，从这条开始发”；`x_term/x_index` 是“这个 term 的第一条”，
让 leader 一次跳过整个冲突 term，而不是逐条退。

### M.1.12 `Apply`：冲突截断

`src/replication/tcp_transport.cpp:2145-2161`

```cpp
for (size_t i = 0; i < request.entries.size(); i++) {
  const int index = request.prev_log_index + 1 + static_cast<int>(i);
  if (index <= log_.BaseIndex()) continue;              // 已进快照，跳过
  const auto &entry = request.entries[i];
  if (index <= log_.LastIndex()) {
    if (log_.TermAt(index) != entry.term) {
      log_.TruncateFrom(index);                         // 冲突：从 index 截断
      truncated_at = index;
      log_.Append(entry);
    }
  } else {
    log_.Append(entry);
  }
}
```

截断只发生一次（第一个冲突点），之后都是追加；`truncated_at` 下面用于同步回退 WAL。

### M.1.13 `Apply`：要落盘的起点

`src/replication/tcp_transport.cpp:2163-2171`

```cpp
if (wal_writer_ != nullptr) {
  if (truncated_at > 0) rewind_records = truncated_at - 1;
  const int start_index = std::max(
      {(truncated_at > 0) ? truncated_at : persisted_index_ + 1, log_.BaseIndex() + 1});
  for (int index = start_index; index <= log_.LastIndex(); ++index) {
    to_persist.push_back(log_.EntryAt(index));
  }
}
```

三个下界取最大：冲突点、已持久化点 +1、快照 base +1。保证既不重复写已落盘记录，
也不写入已经被快照覆盖的旧记录；`rewind_records = truncated_at - 1` 是“保留多少条”。

### M.1.14 `Apply`：锁外落盘、锁内改状态、ACK 前 Apply

`src/replication/tcp_transport.cpp:2174-2204`

```cpp
if (wal_writer_ != nullptr) {
  bool ok = true;
  if (rewind_records >= 0) ok = wal_writer_->RewindTo(static_cast<std::size_t>(rewind_records), nullptr);
  if (ok && !to_persist.empty()) ok = wal_writer_->AppendBatch(to_persist, nullptr);
  if (!ok) { persist_errors_++; reply.success = false; return reply; }
}
{
  std::scoped_lock lock(latch_);
  if (wal_writer_ != nullptr) persisted_index_ = log_.LastIndex();
  if (request.leader_commit > commit_index_)
    commit_index_ = std::min(request.leader_commit, log_.LastIndex());
  reply.success = true;
  reply.match_index = log_.LastIndex();
}
ApplyCommitted();   // ACK 前把提交点交给状态机
return reply;
```

顺序就是“不丢数据”的完整证明：fsync 成功 → 才更新 persisted/commit → 才回 success；
而 `ApplyCommitted` 在返回前调用，保证客户端看到 success 时状态机已经可见。

### M.1.15 `Propose`：leader 检查与追加

`src/replication/tcp_transport.cpp:1869-1883`

```cpp
{
  std::scoped_lock lock(latch_);
  reply.term = current_term_;
  reply.leader_id = leader_id_;
  if (role_ != Role::LEADER) {
    append_rejects_total_.Inc();
    propose_latency_.Observe(...);
    return reply;
  }
  entry.term = current_term_;
  entry.lsn = lsn;
  entry.payload = payload;
  log_.Append(entry);
  reply.index = log_.LastIndex();
}
```

只有 leader 接受写；非 leader 直接返回 `success=false` + `leader_id`，客户端据此重定向。

### M.1.16 `Propose`：落盘前置与等待提交

`src/replication/tcp_transport.cpp:1885-1922`

```cpp
if (wal_writer_ != nullptr && !wal_writer_->Append(entry, nullptr)) {
  persist_errors_++;
  reply.success = false;
  return reply;
}
{ std::scoped_lock lock(latch_); persisted_index_ = std::max(persisted_index_, reply.index); }

const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
while (std::chrono::steady_clock::now() < deadline) {
  {
    std::scoped_lock lock(latch_);
    if (role_ != Role::LEADER) { ... return reply; }
    if (commit_index_ >= reply.index) {
      reply.success = true; appends_total_.Inc(); propose_latency_.Observe(...); break;
    }
  }
  ReplicateOnce();
  std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
if (committed) { ApplyCommitted(); return reply; }
```

先落盘再复制，再等多数派提交；每一轮都主动 `ReplicateOnce`，而不是等心跳。

### M.1.17 PreVote：不抬任期、不落盘

`src/replication/tcp_transport.cpp:1998-2009`

```cpp
if (request.pre_vote) {
  reply.term = current_term_;
  if (request.term < current_term_) return reply;
  const int last_index = log_.LastIndex();
  const int last_term = log_.LastTerm();
  reply.granted = request.last_log_term > last_term ||
                  (request.last_log_term == last_term && request.last_log_index >= last_index);
  return reply;
}
```

PreVote 只回答“如果你真来拉票我会不会投你”。它不改 `current_term_`/`voted_for_`，
所以一个网络抖动/分区恢复的旧节点不会靠抬任期把健康集群打散。

### M.1.18 正式投票：落盘成功才 `granted`

`src/replication/tcp_transport.cpp:2011-2047`

```cpp
if (request.term > current_term_) {
  current_term_ = request.term;
  voted_for_ = -1;
  if (!PersistHardStateLocked()) { reply.term = current_term_; return reply; }
}
...
if (!up_to_date) return reply;                       // §5.4.1 日志要够新
if (voted_for_ != -1 && voted_for_ != request.candidate_id) return reply;
const int previous_vote = voted_for_;
voted_for_ = request.candidate_id;
if (!PersistHardStateLocked()) {
  voted_for_ = previous_vote;                        // 落盘失败回滚，绝不假装投过
  return reply;
}
reply.granted = true;
```

关键：抬任期、记票都必须先 fsync；失败就回滚。否则重启后可能在同一任期投两次票，
选出两个 leader（选举安全被破坏）。

### M.1.19 选举：先落盘再拉票

`src/replication/tcp_transport.cpp:1716-1757`

```cpp
{
  std::scoped_lock lock(latch_);
  role_ = Role::CANDIDATE;
  ++current_term_;
  voted_for_ = id_;
  term = current_term_;
  last_index = log_.LastIndex();
  last_term = log_.LastTerm();
  if (!PersistHardStateLocked()) { role_ = Role::FOLLOWER; ResetElectionDeadlineLocked(); return false; }
  ResetElectionDeadlineLocked();
}
for (peer...) {
  RequestVoteRequest request{... pre_vote = false ...};
  if (!transport_->RequestVote(peer, request, &reply)) continue;
  if (reply.granted) votes++;
  else if (reply.term > term) { ...退位... return false; }
}
```

自己这一票在发请求前就落盘；拉票是串行的（节点数很小），失败当丢包跳过。

### M.1.20 提交规则：只提交当前任期

`src/replication/tcp_transport.cpp:1655-1663`

```cpp
void ReplicaServer::AdvanceCommitLocked() {
  const int candidate = MajorityIndexLocked();
  for (int index = candidate; index > commit_index_; --index) {
    if (log_.TermAt(index) == current_term_) {   // Raft §5.4.2
      commit_index_ = index;
      break;
    }
  }
}
```

`MajorityIndexLocked` 取各副本 match 的中位数；只有该位置的 term 是当前任期才提交。
P5 soak 里“kill leader 后 commit 落后于 acked 一条”就是这条规则的正确表现，
需要新 leader 提交一条当前任期记录（drain 提案）才能把旧任期尾部带进 commit。

### M.1.21 复制回复：三种快速回退

`src/replication/tcp_transport.cpp:1838-1854`

```cpp
if (reply.success) {
  match_index_[peer] = std::max(match_index_[peer], reply.match_index);
  next_index_[peer] = match_index_[peer] + 1;
} else if (reply.x_len > 0 && reply.x_term == 0) {
  next_index_[peer] = std::max(1, reply.x_len);                 // follower 太短
} else if (reply.x_term != 0) {
  int last_of_x_term = -1;
  for (int i = log_.LastIndex(); i > log_.BaseIndex(); --i)
    if (log_.TermAt(i) == reply.x_term) { last_of_x_term = i; break; }
  next_index_[peer] = std::max(1, last_of_x_term != -1 ? last_of_x_term + 1 : reply.x_index);
} else {
  next_index_[peer] = std::max(1, next_index_[peer] - 1);       // 普通退一步
}
```

一次回退可以跳过整个冲突 term（`last_of_x_term + 1`），而不是逐条递减，落后很多时追平快得多。

### M.1.22 v1 快照文件：头 + 条目 + 整文件 CRC

`src/replication/snapshot_file.cpp:107-133`

```cpp
std::array<char, kHeaderBytes> header{};
PutU32(header.data(), 0, kMagic);                    // 'SNP1'
header[4] = static_cast<char>(kVersion);
PutU32(header.data(), 8, static_cast<uint32_t>(last_index));
PutU32(header.data(), 12, static_cast<uint32_t>(last_term));
PutU32(header.data(), 16, static_cast<uint32_t>(entries.size()));
buffer.insert(buffer.end(), header.begin(), header.end());
for (const auto &entry : entries) { /* term4 | lsn8 | len4 | payload */ }
std::array<char, 4> crc_bytes{};
PutU32(crc_bytes.data(), 0, Crc32(buffer.data(), buffer.size()));
buffer.insert(buffer.end(), crc_bytes.begin(), crc_bytes.end());
```

v1 的“快照”就是日志前缀；`Recover` 时 `ResetToBase + Append(entries)`。
它只能证明链路可用，P3 换成状态机快照之后才真正节省空间（见 M.4）。

### M.1.23 去重（`ReplicatedWal` 路径）
`src/legacy/replication/replicated_wal.cpp:1067-1076`（P2-4 迁移后路径）

```cpp
if (dedup_enabled) {
  const auto client_it = dedup_.find(client_id);
  if (client_it != dedup_.end()) {
    const auto seq_it = client_it->second.find(seq);
    if (seq_it != client_it->second.end()) {
      dedup_hits_++;
      return seq_it->second;   // 重复请求：返回第一次的下标，不写第二条
    }
  }
}
```

入口 `AppendWithSeq(client_id, seq, ...)`；`Append(...)` 传 `-1,-1` 关闭。
注意：per-process 的 `ReplicaServer::Propose` 没有 client_id/seq，daemon 路径的幂等在上层。

### M.1.24 AppendEntries 分批：`FillAppendEntries`（A13 修复）

`src/replication/tcp_transport.cpp`（`FillAppendEntries`，约 528 行）

```cpp
void FillAppendEntries(const LogStore &log, int from_index, AppendEntriesRequest *request) {
  request->entries.clear();
  const int last = log.LastIndex();
  if (from_index > last) return;                                  // 心跳：没有要带的日志
  const std::size_t budget = kMaxBodyBytes - kAppendFrameReserveBytes;
  request->entries.reserve(std::min<std::size_t>(last - from_index + 1, kMaxEntriesPerRequest));
  std::size_t used = 0;
  for (int index = from_index; index <= last; ++index) {
    const auto &entry = log.EntryAt(index);
    const auto cost = kAppendEntryOverheadBytes + entry.payload.size();
    if (!request->entries.empty() &&
        (request->entries.size() >= kMaxEntriesPerRequest || used + cost > budget)) {
      break;                                                      // 装满一窗就停
    }
    request->entries.push_back(entry);
    used += cost;
  }
}
```

为什么必须分批：帧上限 8MiB、条目上限 4096 是 encode 端和 decode 端共同的硬约束。不分批时，
落后 >4096 条的 follower 会让 `EncodeAppendRequest` 在**发送端**失败；`ReplicateOnce` 把
`SendAppendEntries` 的 false 当网络失败、`next_index` 不前进 → **复制永久停滞**。
每轮发一窗，follower 的 `match_index` 推进后 `next` 前进，下一轮继续发下一窗。

回归：`append_batch_test`（5000 条小记录 + 10×900KiB 大记录；修复前永久停滞，修复后 388ms/571ms 追平）。

### M.1.25 两阶段选举：PreVote 预投票（选举不打断集群）

`src/replication/tcp_transport.cpp`（`StartElection`，约 1747 行）

```cpp
// 阶段 1：PreVote —— 不抬任期、不落盘、不记票
prevote_term = current_term_ + 1;                 // 只是"想抬到"的任期
last_index = log_.LastIndex();
last_term = log_.LastTerm();
ResetElectionDeadlineLocked();
for (peer...) {
  RequestVoteRequest request;
  request.term = prevote_term;
  request.pre_vote = true;                        // 对端只按日志新旧回答
  if (!transport_->RequestVote(peer, request, &reply)) continue;
  if (reply.granted) prevotes++;
}
if (prevotes < prevote_quorum) {                   // 预投票没过多：term 不变
  role_ = Role::FOLLOWER;
  ResetElectionDeadlineLocked();
  return false;
}
// 阶段 2：正式选举 —— 抬任期、投自己、先落盘、再拉票
++current_term_;
voted_for_ = id_;
PersistHardStateLocked();
```

为什么：只在“投票处理”里支持 PreVote 不够，主路径（`StartElection`）必须真的先发预投票。
否则拿不到多数派的节点（分区恢复/刚重启）每轮都会抬 term，一恢复通信就可能打断健康 leader。
回归：`prevote_test` 的 `FailedPreVoteDoesNotBumpTerm`（term 必须保持 0）和
`PreVoteRoundPrecedesRealVote`（假 peer 断言报文顺序 `pre_vote=true → false`）。

## M.2 P1：指标、HTTP、配置
### M.2.1 `Counter` / `Gauge`：两个原子量

`src/include/replication/metrics.h:25-43`

```cpp
class Counter {
 public:
  void Inc(std::uint64_t amount = 1) { value_.fetch_add(amount, std::memory_order_relaxed); }
  auto Value() const -> std::uint64_t { return value_.load(std::memory_order_relaxed); }
 private:
  std::atomic<std::uint64_t> value_{0};
};

class Gauge {
 public:
  void Set(std::int64_t value) { value_.store(value, std::memory_order_relaxed); }
  void Inc(std::int64_t amount = 1) { value_.fetch_add(amount, std::memory_order_relaxed); }
  auto Value() const -> std::int64_t { return value_.load(std::memory_order_relaxed); }
 private:
  std::atomic<std::int64_t> value_{0};
};
```

`relaxed` 足够：指标不需要和日志顺序同步，只需要“最终一致”。用原子而不是锁，是因为
热路径（每次 append）都会 `Inc`。

### M.2.2 `Histogram`：多一个 `+Inf` 桶

`src/replication/metrics.cpp:38-58`

```cpp
Histogram::Histogram(std::vector<double> buckets) : buckets_(std::move(buckets)) {
  std::sort(buckets_.begin(), buckets_.end());
  bucket_counts_ = std::vector<std::atomic<std::uint64_t>>(buckets_.size() + 1);  // +Inf
  for (auto &counter : bucket_counts_) counter.store(0, std::memory_order_relaxed);
}

void Histogram::Observe(double value) {
  std::size_t index = buckets_.size();                 // 默认落 +Inf
  for (std::size_t i = 0; i < buckets_.size(); ++i) {
    if (value <= buckets_[i]) { index = i; break; }
  }
  bucket_counts_[index].fetch_add(1, std::memory_order_relaxed);
  count_.fetch_add(1, std::memory_order_relaxed);
  sum_micros_.fetch_add(static_cast<std::int64_t>(value * 1e6), std::memory_order_relaxed);
}
```

`+1` 那个桶是修过的 bug：早期只分配 `buckets_.size()`，`+Inf` 写入越界，ASan 直接报
`heap-buffer-overflow`。`sum_micros_` 用整数微秒，避免浮点累加漂移。

### M.2.3 `MetricsRegistry::Render`

`src/replication/metrics.cpp:83-115`

```cpp
for (const auto &entry : entries_) {
  const auto labels = FormatLabels(entry.labels);
  switch (entry.kind) {
    case Entry::Kind::COUNTER:
      out << "# TYPE " << entry.name << " counter\n";
      out << entry.name << labels << " " << entry.counter->Value() << "\n";
      break;
    case Entry::Kind::GAUGE:
      out << "# TYPE " << entry.name << " gauge\n";
      out << entry.name << labels << " " << FormatDouble(entry.getter()) << "\n";
      break;
    case Entry::Kind::HISTOGRAM: /* 累计 bucket + _sum + _count */ break;
  }
}
```

GAUGE 每次渲染都调用 getter，所以可以把 `LastApplied()`、`wal_storage_->SizeBytes()`
这种现算的量注册成 gauge；注册表只存函数，不持有对象。

### M.2.4 `HttpServer::HandleOne`

`src/replication/http_server.cpp:163-201`

```cpp
while (request.size() < 8192) {
  const int n = RecvSome(connection, buffer, sizeof(buffer));
  if (n <= 0) break;
  request.append(buffer, static_cast<std::size_t>(n));
  if (request.find("\r\n\r\n") != std::string::npos) break;
}
std::string path = "/";
if (request.rfind("GET ", 0) == 0) {
  const auto space = request.find(' ', 4);
  if (space != std::string::npos) path = request.substr(4, space - 4);
}
HttpResponse response;
{
  std::scoped_lock lock(latch_);
  const auto it = routes_.find(path);
  if (it == routes_.end()) { response = {404, "not found\n"}; }
  else { response = it->second(); }
}
const std::string header = "HTTP/1.1 " + status_text + "\r\nContent-Type: text/plain; version=0.0.4\r\n"
                           "Content-Length: " + std::to_string(response.body.size()) +
                           "\r\nConnection: close\r\n\r\n";
return SendAll(connection, header + response.body);
```

极简 HTTP/1.1：只认 `GET`，只读头部，`Connection: close`。监控抓取不需要 keep-alive/分块传输。

### M.2.5 配置解析：未知 key 直接失败

`src/replication/config.cpp:84-107`

```cpp
const auto key = Trim(line.substr(0, equals));
const auto value = Trim(line.substr(equals + 1));
if (key == "node_id") { node_id = std::atoi(value.c_str()); }
else if (key == "port") { port = std::atoi(value.c_str()); }
...
else if (key == "election_timeout_ms") { election_timeout_ms = std::atoi(value.c_str()); }
else if (error != nullptr) {
  *error = "unknown config key: " + key;     // 拼错 key 不能静默生效
  return false;
}
```

`peers` 单独走 `ParsePeers`（`id:port,id:port,...`）；注释用 `#` 截掉。

### M.2.6 `SetMetrics`：注册与热路径埋点的分工

`src/replication/tcp_transport.cpp:1499-1545`

```cpp
const std::string node_label = "node=\"" + std::to_string(id_) + "\"";
metrics_->RegisterGauge("raft_term", node_label, [this] { return static_cast<double>(Term()); });
metrics_->RegisterGauge("raft_role", node_label, [this] { return static_cast<double>(GetRole()); });
metrics_->RegisterGauge("raft_commit_index", node_label, [this] { return static_cast<double>(CommitIndex()); });
metrics_->RegisterCounter("raft_appends_total", node_label, &appends_total_);
metrics_->RegisterHistogram("raft_propose_latency_seconds", node_label, &propose_latency_);
...
if (wal_storage_ != nullptr) {
  metrics_->RegisterGauge("wal_bytes", node_label,
                          [this] { return static_cast<double>(wal_storage_->SizeBytes()); });
  metrics_->RegisterGauge("wal_segments", node_label,
                          [this] { return static_cast<double>(wal_storage_->SegmentCount()); });
}
```

注册只在启动做一次；热路径只是 `appends_total_.Inc()` / `propose_latency_.Observe(...)` 两三条原子操作，
不在热路径做字符串拼接（label 在注册时就固定了）。

## M.3 P2：分段 WAL

### M.3.1 `WalStorage`：上层唯一依赖的接口

`src/include/replication/wal_storage.h`

```cpp
class WalStorage {
 public:
  virtual ~WalStorage() = default;
  virtual auto Append(const WalEntry &entry, std::string *error) -> bool = 0;
  virtual auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool = 0;
  virtual auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool = 0;
  virtual auto RewindTo(std::size_t records, std::string *error) -> bool = 0;
  virtual auto Reset(std::string *error) -> bool = 0;
  virtual auto SizeBytes() const -> std::uint64_t = 0;
  virtual auto RecordCount() const -> std::size_t = 0;
  virtual auto FsyncCount() const -> std::uint64_t = 0;
  virtual auto SegmentCount() const -> std::size_t { return 1; }
  virtual void SetBaseIndex(int index) {}
  virtual auto BaseIndex() const -> int { return 0; }
  virtual auto TruncateBefore(int index, std::string *error) -> bool { return true; }
};
```

`WalWriter` 只依赖这个接口，所以单文件/分段对上层透明；`SetBaseIndex/TruncateBefore/SegmentCount`
的默认实现让 `WalFile` 不用写空函数。

### M.3.2 `WalLog` 的段描述

`src/include/replication/wal_log.h`

```cpp
struct Segment {
  int start_index{0};     // 这一段的第 0 条记录的 Raft 下标
  std::size_t records{0};
  std::string path;
};
std::vector<Segment> segments_;   // 按 start_index 升序
int base_index_{0};
std::uint64_t segment_bytes_{64ULL * 1024 * 1024};
std::size_t segment_entries_{100000};
std::FILE *active_{nullptr};
std::uint64_t active_bytes_{0};
std::size_t active_records_{0};
std::atomic<std::uint64_t> tracked_bytes_{0};
std::atomic<std::size_t> tracked_segments_{0};
```

下标是隐式的：段内第 j 条 = `start_index + j`；`active_` 永远指向最后一段的末尾。

### M.3.3 `Open`：先目录、再 manifest、再扫描

`src/replication/wal_log.cpp:117-153`

```cpp
std::filesystem::create_directories(dir_, fs_error);
if (std::filesystem::exists(manifest_path_) && !LoadManifest(error)) return false;
if (!ScanDirectory(error)) return false;

total_records_ = 0;
for (const auto &segment : segments_) total_records_ += segment.records;
if (segments_.empty()) {
  if (!CreateSegment(base_index_ + 1, error)) return false;
} else if (!OpenActive(error)) {
  return false;
}
// 重算 tracked_bytes_/tracked_segments_ ...
return SaveManifest(error);
```

manifest 只提供 `base_index`；段列表以目录扫描为准。这样“manifest 写了一半就崩”不会让日志消失，
最坏是少一个 base（多恢复一些记录），由上层按 index 去重。

### M.3.4 `ScanDirectory`：只有最后一段允许截断

`src/replication/wal_log.cpp:232-260`

```cpp
for (std::size_t i = 0; i < files.size(); ++i) {
  ...
  if (GetU32(header, 0) != kSegmentMagic || static_cast<uint8_t>(header[4]) != kSegmentVersion) {
    *error = "bad segment header: " + path;
    return false;
  }
  Segment segment;
  segment.start_index = static_cast<int>(GetU32(header, 8));
  segment.path = path;
  const bool is_last = (i + 1 == files.size());
  if (!ScanSegmentFile(segment, nullptr, is_last, error)) return false;
  segments_.push_back(segment);
}
```

只有最后一段允许“坏尾截断”：中间段坏说明磁盘出过问题，必须拒绝启动，
否则会把一段日志当成“没写过”，恢复出的状态一定错。

### M.3.5 `ScanSegmentFile`：CRC 失败时截断或报错

`src/replication/wal_log.cpp:287-335`

```cpp
if (read_bytes != header.size() || GetU32(header.data(), 0) != kRecordMagic ||
    static_cast<uint8_t>(header[4]) != kRecordVersion) { truncated = true; break; }
const auto payload_length = GetU32(header.data(), 20);
if (payload_length > kMaxPayloadBytes) { truncated = true; break; }
...
if (Crc32(record.data(), record.size()) != GetU32(crc_bytes.data(), 0)) { truncated = true; break; }
...
if (truncated) {
  if (!allow_truncate) {
    *error = "corrupt segment " + segment.path;
    return false;
  }
  if (TruncateFile(file, offset)) { std::fflush(file); SyncFile(file); }
}
segment.records = count;
```

`offset` 只在完整记录后推进；允许截断时把文件截到最后一条完整记录，下次恢复从干净边界开始。

### M.3.6 `CreateSegment`：20B 段头

`src/replication/wal_log.cpp:361-380`

```cpp
std::array<char, kSegmentHeaderBytes> header{};
PutU32(header.data(), 0, kSegmentMagic);          // 'WLS1'
header[4] = static_cast<char>(kSegmentVersion);
PutU32(header.data(), 8, static_cast<uint32_t>(start_index));
PutU32(header.data(), 12, 0);                     // base_term（预留）
PutU32(header.data(), 16, Crc32(header.data(), 16));
const bool ok = std::fwrite(header.data(), 1, header.size(), file) == header.size() &&
                std::fflush(file) == 0 && SyncFile(file);
...
fsync_count_++;
segments_.push_back(segment);
tracked_bytes_ += kSegmentHeaderBytes;
tracked_segments_ = segments_.size();
return OpenActive(error);
```

段头带 start_index，恢复时不需要索引表；段头 fsync 成功后才加入 `segments_`。

### M.3.7 `AppendBatch`：懒切段

`src/replication/wal_log.cpp:425-432`

```cpp
for (const auto &entry : entries) {
  if (active_records_ >= segment_entries_ || active_bytes_ >= segment_bytes_) {
    if (!Rotate(error)) return false;
  }
  ...
}
```

切段发生在“写之前”：段满 → 先换新段 → 再写当前记录。这样不会出现“写完刚好满、下一个空段”
的空段，段数 = `ceil(条数/每段条数)`。

### M.3.8 每条记录 write + fsync

`src/replication/wal_log.cpp:439-462`

```cpp
std::vector<char> record(kRecordHeaderBytes + entry.payload.size() + 4);
PutU32(record.data(), 0, kRecordMagic);
record[4] = static_cast<char>(kRecordVersion);
PutU32(record.data(), 8, static_cast<uint32_t>(entry.term));
PutU64(record.data(), 12, static_cast<uint64_t>(entry.lsn));
PutU32(record.data(), 20, static_cast<uint32_t>(entry.payload.size()));
std::memcpy(record.data() + kRecordHeaderBytes, entry.payload.data(), entry.payload.size());
PutU32(record.data(), record.size() - 4, Crc32(record.data(), record.size() - 4));

if (std::fwrite(record.data(), 1, record.size(), active_) != record.size() ||
    std::fflush(active_) != 0 || !SyncFile(active_)) { ... return false; }
fsync_count_++;
active_bytes_ += record.size();
active_records_++;
total_records_++;
tracked_bytes_ += record.size();
segments_.back().records = active_records_;
```

记录格式与 v1 完全一致（24B 头 + payload + CRC），所以单文件/分段可以共用同一套编解码。

### M.3.9 `Rotate`

`src/replication/wal_log.cpp:467-479`

```cpp
auto WalLog::Rotate(std::string *error) -> bool {
  CloseActive();
  const auto &last = segments_.back();
  const int next_start = last.start_index + static_cast<int>(last.records);
  if (!CreateSegment(next_start, error)) return false;
  if (!SaveManifest(error)) return false;
  SyncDirectory(dir_);
  return true;
}
```

`next_start = 旧段起点 + 旧段条数`——隐式下标在这里闭环；manifest 和目录项都要落盘。

### M.3.10 `SaveManifest`：tmp + fsync + rename

`src/replication/wal_log.cpp:172-211`

```cpp
out << "version=1\n";
out << "base_index=" << base_index_ << "\n";
for (const auto &segment : segments_)
  out << "segment=" << segment.start_index << ":" << segment.path << "\n";
...
const bool synced = flushed && SyncFile(file);
std::fclose(file);
std::filesystem::remove(manifest_path_, ignored);          // Windows rename 不能覆盖
std::filesystem::rename(tmp_path, manifest_path_, ignored);
SyncDirectory(dir_);
return true;
```

只记 `base_index` 和段起点/路径；记录数恢复时重扫得到——避免“manifest 里的旧数字骗人”。

### M.3.11 `TruncateBefore`：整段删

`src/replication/wal_log.cpp:624-650`

```cpp
if (index > base_index_) base_index_ = index;      // 能回收 = 已进快照
if (segments_.size() <= 1) return SaveManifest(error);
std::vector<Segment> kept;
for (std::size_t i = 0; i < segments_.size(); ++i) {
  const bool is_active = (i + 1 == segments_.size());
  const int end_index = segment.start_index + static_cast<int>(segment.records) - 1;
  if (!is_active && end_index <= index) {
    const auto bytes = FileSize(segment.path);
    std::filesystem::remove(segment.path, ignored);
    tracked_bytes_ -= std::min<std::uint64_t>(tracked_bytes_.load(), bytes);
    total_records_ -= segment.records;
    continue;
  }
  kept.push_back(segment);
}
segments_ = std::move(kept);
tracked_segments_ = segments_.size();
return SaveManifest(error);
```

活动段永远保留（哪怕整体 ≤ index）；纯 unlink，不重写数据。

### M.3.12 `Reset`

`src/replication/wal_log.cpp:606-620`

```cpp
auto WalLog::Reset(std::string *error) -> bool {
  CloseActive();
  for (const auto &segment : segments_) std::filesystem::remove(segment.path, ignored);
  segments_.clear();
  total_records_ = 0;
  tracked_bytes_ = 0;
  tracked_segments_ = 0;
  if (!CreateSegment(base_index_ + 1, error)) return false;
  return SaveManifest(error);
}
```

`base_index_` 由调用方（`WalWriter::ResetAtBase` 的 reset 任务）先设置，所以新段从 `base+1` 开始。

### M.3.13 `RewindTo`：定位目标段

`src/replication/wal_log.cpp:503-565`

```cpp
if (records == 0) return Reset(error);
const int last_kept = base_index_ + static_cast<int>(records);
// 先扫一遍刷新每段 records
for (std::size_t i = 0; i < segments_.size(); ++i) {
  if (!ScanSegmentFile(segments_[i], nullptr, i + 1 == segments_.size(), error)) return false;
}
std::size_t target = segments_.size();
for (std::size_t i = 0; i < segments_.size(); ++i) {
  const int start = segments_[i].start_index;
  const int end = start + static_cast<int>(segments_[i].records) - 1;
  if (segments_[i].records > 0 && last_kept >= start && last_kept <= end) { target = i; break; }
}
...
CloseActive();
const auto keep = static_cast<std::size_t>(last_kept - segments_[target].start_index + 1);
if (!TruncateSegmentTo(segments_[target], keep, error)) return false;
for (std::size_t i = target + 1; i < segments_.size(); ++i) { /* unlink + 扣 tracked */ }
segments_.resize(target + 1);
...
if (!OpenActive(error)) return false;
return SaveManifest(error);
```

**只有目标段被截断**，它前面的段一个字节都不动；目标段之后的段整段删除。

### M.3.14 `TruncateSegmentTo`

`src/replication/wal_log.cpp:567-604`

```cpp
std::fseek(file, static_cast<long>(kSegmentHeaderBytes), SEEK_SET);
std::uint64_t offset = kSegmentHeaderBytes;
std::size_t count = 0;
while (count < keep) {
  std::array<char, kRecordHeaderBytes> header{};
  if (std::fread(header.data(), 1, header.size(), file) != header.size()) { ... return false; }
  const auto payload = GetU32(header.data(), 20);
  offset += header.size() + payload + 4;
  std::fseek(file, static_cast<long>(offset), SEEK_SET);
  count++;
}
const bool ok = TruncateFile(file, offset) && std::fflush(file) == 0 && SyncFile(file);
...
segment.records = keep;
```

只读 24B 头算偏移（不读 payload），`ftruncate` 到第 `keep` 条记录末尾，并 fsync。

### M.3.15 指标用的原子计数

`src/replication/wal_log.cpp:652`、`wal_log.h`

```cpp
auto WalLog::SizeBytes() const -> std::uint64_t {
  return tracked_bytes_.load(std::memory_order_relaxed);
}
```

`tracked_bytes_/tracked_segments_` 在 `Open/CreateSegment/AppendBatch/Rotate/Reset/TruncateBefore/
RewindTo/TruncateSegmentTo` 里维护，HTTP 线程读它们不需要锁（之前遍历 `segments_` 会和切段竞争）。

### M.3.16 `WalFile` 复用同一接口

`src/include/replication/wal_file.h`

```cpp
class WalFile : public WalStorage {
 public:
  auto Append(const WalEntry &entry, std::string *error) -> bool override;
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override;
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool override;
  auto RewindTo(std::size_t records, std::string *error) -> bool override;
  auto Reset(std::string *error) -> bool override;
  auto SizeBytes() const -> std::uint64_t override { return size_bytes_; }
  auto RecordCount() const -> std::size_t override { return record_count_; }
  auto FsyncCount() const -> std::uint64_t override { return fsync_count_.load(); }
};
```

单文件实现不重写 `SetBaseIndex/TruncateBefore/SegmentCount`——用接口默认值，GC 是 no-op，
压缩走 `Reset`。

## M.4 P3：状态机快照与分块安装

### M.4.1 `StateMachine` 接口

`src/include/replication/state_machine.h:40-66`

```cpp
class StateMachine {
 public:
  virtual ~StateMachine() = default;
  virtual void Apply(const WalEntry &entry) = 0;
  virtual auto Serialize(std::vector<char> *state) -> bool = 0;
  virtual auto Restore(const char *data, std::size_t size) -> bool = 0;
  virtual void Reset() = 0;
  virtual auto Query(const std::string &key, std::string *value) -> bool { return false; }
};
```

三条隐式契约：`Apply` 必须确定性、`Serialize` 必须覆盖全量状态、`Restore` 失败不能破坏当前状态。

### M.4.2 `LogPrefixStateMachine::Serialize`

`src/include/replication/state_machine.h:120-131`

```cpp
auto Serialize(std::vector<char> *state) -> bool override {
  state->clear();
  detail::SmPutU32(state, static_cast<uint32_t>(entries_.size()));
  for (const auto &entry : entries_) {
    detail::SmPutU32(state, static_cast<uint32_t>(entry.term));
    detail::SmPutU64(state, static_cast<uint64_t>(entry.lsn));
    detail::SmPutU32(state, static_cast<uint32_t>(entry.payload.size()));
    state->insert(state->end(), entry.payload.begin(), entry.payload.end());
  }
  return true;
}
```

格式：`count(4) + count × {term4 | lsn8 | len4 | payload}`。它是 v1 快照的“等价实现”，
快照大小 = 日志前缀大小，所以只能证明链路，不能证明压缩有效。

### M.4.3 `KvStateMachine::Apply`

`src/include/replication/state_machine.h:176-189`

```cpp
void Apply(const WalEntry &entry) override {
  const auto &payload = entry.payload;
  if (payload.empty()) return;
  if (payload[0] == '-') { data_.erase(payload.substr(1)); return; }   // -k 删除
  const auto equals = payload.find('=');
  if (equals == std::string::npos) { data_[payload] = ""; return; }    // 只有 key
  data_[payload.substr(0, equals)] = payload.substr(equals + 1);       // k=v
}
```

状态机把 `payload` 当作已序列化的业务记录；KV 只是一个可验证“快照大小由状态决定”的实现。

### M.4.4 `KvStateMachine::Serialize`：按 key 排序保证字节稳定

`src/include/replication/state_machine.h:193-204`

```cpp
state->clear();
detail::SmPutU32(state, static_cast<uint32_t>(data_.size()));
for (const auto &[key, value] : data_) {          // std::map 有序
  detail::SmPutU32(state, static_cast<uint32_t>(key.size()));
  state->insert(state->end(), key.begin(), key.end());
  detail::SmPutU32(state, static_cast<uint32_t>(value.size()));
  state->insert(state->end(), value.begin(), value.end());
}
```

同一状态 → 字节相同；这也是 E2E 里“两个副本同一 index 的 state_crc 完全一致”的原因。

### M.4.5 `SnapshotStore::Save`：原子发布一代

`src/replication/snapshot_store.cpp:141-189`

```cpp
const auto final_path = (path(dir_) / ("snap-" + std::to_string(last_index))).string();
const auto tmp_path = final_path + ".tmp";
std::filesystem::remove_all(tmp_path, fs_error);
std::filesystem::create_directories(tmp_path, fs_error);
...
WriteFileSynced(state_path, state.data(), state.size());
manifest << "version=2\n" << "last_index=" << last_index << "\n"
         << "last_term=" << last_term << "\n"
         << "state_bytes=" << state.size() << "\n"
         << "state_crc=" << HexCrc(crc) << "\n";
WriteFileSynced(manifest_path, text.data(), text.size());
SyncDirectory(tmp_path);
std::filesystem::remove_all(final_path, fs_error);
std::filesystem::rename(tmp_path, final_path, fs_error);
SyncDirectory(dir_);
CleanupOlderThan(Scan());
```

顺序：先写临时目录并逐文件 fsync → 目录 fsync → rename 原子出现 → 父目录 fsync → 清理旧代。
任何时刻磁盘上要么是旧代、要么是新代，不存在“半个快照”。

### M.4.6 `ReadGeneration`：逐项校验

`src/replication/snapshot_store.cpp:192-280`

```cpp
if (version != kManifestVersion) { *error = "unsupported snapshot manifest version"; return false; }
if (index != generation.index || index <= 0) { *error = "MANIFEST index does not match directory name"; ... }
if (!have_crc) { *error = "MANIFEST has no state_crc"; return false; }
...
if (FileSize(state_path) != state_bytes) { *error = "state.bin size does not match MANIFEST"; return false; }
...
if (Crc32(buffer.data(), buffer.size()) != expected_crc) { *error = "state.bin crc mismatch"; return false; }
```

目录名、MANIFEST 里的 index、state 长度、CRC 四者必须一致；否则这一代视为损坏。

### M.4.7 `Load`：只认最新一代

`src/replication/snapshot_store.cpp:283-294`

```cpp
std::scoped_lock lock(latch_);
const auto generations = Scan();
if (generations.empty()) { *error = "no snapshot generation in " + dir_; return false; }
// 只认最新一代：最新一代坏了就报错，绝不悄悄退回旧快照
return ReadGeneration(generations.back(), last_index, last_term, state, error);
```

为什么不退回旧代：旧快照后面的日志可能已经被 GC 删掉，退回去会装出一个“缺一段”的状态，
比明确报错更危险。

### M.4.8 `TakeSnapshot`：先落盘、再压缩、最后回收

`src/replication/tcp_transport.cpp:1092-1134`

```cpp
std::scoped_lock sm_lock(state_machine_latch_);        // 与 ApplyCommitted 互斥
{
  std::scoped_lock lock(latch_);
  up_to = last_applied_;
  if (up_to <= 0) return 0;
  if (up_to <= snapshot_store_->LatestIndex()) return up_to;   // 幂等
  term = up_to == log_.BaseIndex() ? 0 : log_.TermAt(up_to);
}
std::vector<char> state;
if (!state_machine_->Serialize(&state)) { persist_errors_++; return -1; }
if (!snapshot_store_->Save(up_to, term, state, &error)) { persist_errors_++; return -1; }
snapshot_index_ = up_to; snapshot_bytes_ = state.size(); snapshots_total_.Inc();
{ std::scoped_lock lock(latch_); log_.CompactTo(up_to); }      // 内存前缀
CompactWal(up_to);                                             // WAL 段
return up_to;
```

`sw` 锁保证不会拍到“Apply 一半”的状态；`CompactTo` 必须在快照落盘之后，
否则内存日志丢了、快照没写成，就永久丢前缀。

### M.4.9 leader 触发快照

`src/replication/tcp_transport.cpp:1804-1808`

```cpp
// follower 需要的位置已经被压进快照：逐条 AppendEntries 已经补不上了，只能整份状态传过去（分块）。
if (log_.BaseIndex() > 0 && next_index_[peer] <= log_.BaseIndex() && snapshot_store_ != nullptr) {
  need_snapshot.push_back(peer);
  continue;
}
```

触发条件是“对方需要的下一条 ≤ 我的 base”，即这条日志已经被压进快照、内存里也没有了。
没有条件里没有 `need_snapshot` 的话，落后太多的 follower 会永远在 AppendEntries 上打转。

### M.4.10 `LoadSnapshotForSend`：没有就现打一份

`src/replication/tcp_transport.cpp:1145-1158`

```cpp
if (snapshot_store_ == nullptr || state_machine_ == nullptr) return false;
if (snapshot_store_->LatestIndex() <= 0) {
  TakeSnapshot();      // 内部会停写、落盘、回收
}
if (snapshot_store_->LatestIndex() <= 0) return false;
std::string error;
return snapshot_store_->Load(index, term, state, &error);
```

leader 第一次遇到落后 follower 时可能还没有快照，这里懒生成一份。

### M.4.11 `SendSnapshotToPeer`：预算、续传、失败节流

`src/replication/tcp_transport.cpp:1201-1271`

```cpp
const auto total = static_cast<std::uint64_t>(state.size());
request.leader_id = id_; request.last_index = index; request.last_term = term; request.total_bytes = total;

int failures = 0, sent = 0;
const int budget = snapshot_chunk_budget_.load();           // 默认 8 块
while (offset < total && sent < budget) {
  const auto size = std::min<std::uint64_t>(kMaxSnapshotChunkBytes, total - offset);
  request.offset = offset;
  request.data.assign(state.begin() + offset, state.begin() + offset + size);
  request.chunk_crc = Crc32(request.data.data(), request.data.size());
  SnapshotChunkReply reply;
  if (!transport_->InstallSnapshotChunk(peer, request, &reply)) {
    snapshot_offset_[peer] = offset;
    last_snapshot_attempt_[peer] = std::chrono::steady_clock::now();
    return false;
  }
  if (!reply.success) {
    failures++;
    if (failures > 2) { snapshot_offset_[peer] = 0; last_snapshot_attempt_[peer] = now; return false; }
    offset = reply.next_offset <= total ? reply.next_offset : 0;
    continue;
  }
  offset = request.offset + size; sent++;
}
if (offset < total) { snapshot_offset_[peer] = offset; return false; }  // 预算用完，下轮续传
snapshot_offset_[peer] = 0; last_snapshot_attempt_[peer] = {};
match_index_[peer] = max(match_index_[peer], index); next_index_[peer] = max(next_index_[peer], index + 1);
```

三个细节：
1. 预算用完**不节流**，下一轮心跳继续（否则大快照会卡住心跳）；
2. 只有网络失败才记 500ms 节流时间，避免死节点拖慢每轮复制；
3. `next_offset` 用于续传（follower 重启/暂存丢失）。

### M.4.12 follower 校验块（阶段 1）

`src/replication/tcp_transport.cpp:1278-1309`

```cpp
std::scoped_lock lock(latch_);
reply.term = current_term_;
if (request.term < current_term_) return reply;              // 过期 leader
if (request.term > current_term_) { current_term_ = request.term; voted_for_ = -1;
  if (!PersistHardStateLocked()) return reply; }
role_ = Role::FOLLOWER; leader_id_ = request.leader_id; ResetElectionDeadlineLocked();

if (request.last_index <= log_.LastIndex()) {                // 幂等
  reply.success = true; reply.installed = true; reply.next_offset = request.total_bytes; return reply;
}
if (snapshot_store_ == nullptr || request.total_bytes == 0 ||
    request.offset + request.data.size() > request.total_bytes) return reply;
if (Crc32(request.data.data(), request.data.size()) != request.chunk_crc) return reply;  // 坏块
```

块 CRC 在落盘前校验：坏块不写 `.part`，等 leader 重传，不会因为一块坏而污染暂存文件。

### M.4.13 follower 暂存与续传（阶段 2）

`src/replication/tcp_transport.cpp:1311-1361`

```cpp
std::scoped_lock stage_lock(snapshot_stage_latch_);   // 只串行化"安装"本身
if (snapshot_stage_path_.empty() || snapshot_stage_index_ != request.last_index) {
  const auto path = (path(snapshot_store_->Directory()) /
                     ("incoming-" + std::to_string(request.last_index) + ".part")).string();
  std::FILE *file = std::fopen(path.c_str(), "wb");
  ...
  snapshot_stage_path_ = path; snapshot_stage_index_ = request.last_index; snapshot_stage_bytes_ = 0;
}
if (request.offset != snapshot_stage_bytes_) {
  reply.success = false; reply.next_offset = snapshot_stage_bytes_; return reply;   // 续传点
}
std::fopen(..., "r+b"); std::fseek(file, snapshot_stage_bytes_, SEEK_SET);
std::fwrite(request.data.data(), 1, request.data.size(), file); std::fflush(file);
snapshot_stage_bytes_ += request.data.size();
reply.success = true; reply.next_offset = snapshot_stage_bytes_;
if (snapshot_stage_bytes_ < request.total_bytes) return reply;
```

这段**不持 `apply_latch_`**：收块期间 AppendEntries 可以继续跑，停写窗口被压到最后一步。

### M.4.14 follower 收尾（阶段 3）

`src/replication/tcp_transport.cpp:1363-1423`

```cpp
// 读回整份 state
std::fread(state.data(), 1, state.size(), file);
if (!snapshot_store_->Save(request.last_index, request.last_term, state, &error)) { ... return reply; }

std::scoped_lock apply_lock(apply_latch_);          // 停写窗口只剩这里
{ std::scoped_lock lock(latch_);
  if (request.last_index <= log_.LastIndex()) {     // 安装期间被 AppendEntries 追上：幂等收尾
    std::filesystem::remove(snapshot_stage_path_, ignored);
    reply.success = true; reply.installed = true; return reply;
  } }
if (state_machine_ != nullptr) {
  std::scoped_lock sm_lock(state_machine_latch_);
  if (!state_machine_->Restore(state.data(), state.size())) { persist_errors_++; reply.success = false; return reply; }
}
{ std::scoped_lock lock(latch_);
  log_.ResetToBase(request.last_index, request.last_term);
  commit_index_ = persisted_index_ = last_applied_ = request.last_index;
  wal_base_index_ = snapshot_index_ = request.last_index;
  snapshot_bytes_ = state.size(); }
if (wal_writer_ != nullptr) wal_writer_->ResetAtBase(request.last_index, {}, nullptr);
```

先 `Save` 再换日志：即使换日志前崩溃，重启时“快照 index > WAL base”仍然一致，不会丢前缀。

### M.4.15 `RecoverFromWal`：v2 优先、旧快照守卫

`src/replication/tcp_transport.cpp:953-1014`

```cpp
if (snapshot_store_ != nullptr && state_machine_ != nullptr && snapshot_store_->LatestIndex() > 0) {
  std::vector<char> state;
  if (!snapshot_store_->Load(&base_index, &base_term, &state, error)) return false;
  { std::scoped_lock sm_lock(state_machine_latch_);
    if (!state_machine_->Restore(state.data(), state.size())) { *error = "state machine rejected snapshot payload"; return false; } }
  snapshot_index_ = base_index; snapshot_bytes_ = state.size();
} else if (snapshot_file_ != nullptr && snapshot_file_->Exists()) {
  /* v1：Read + 校验 entries.size()==last_index + 前缀重放 */
}
...
if (base_index < wal_storage_->BaseIndex()) {
  *error = "snapshot is older than the compacted wal (snapshot=..., wal=...)";
  return false;
}
wal_storage_->SetBaseIndex(base_index);
if (!wal_storage_->Recover(&tail, error)) return false;
{ std::scoped_lock lock(latch_);
  log_.ResetToBase(base_index, base_term); log_.Append(tail);
  persisted_index_ = base_index + tail.size();
  commit_index_ = base_index; last_applied_ = base_index; }
wal_base_index_ = base_index;
wal_writer_->Start(error);
```

v1 兼容路径在挂状态机时会用前缀重放补状态；`snapshot < wal base` 是“中段日志已删”的硬错误。

### M.4.16 `ApplyCommitted`：快照与 Apply 互斥

`src/replication/tcp_transport.cpp:1065-1090`

```cpp
std::scoped_lock sm_lock(state_machine_latch_);
std::vector<WalEntry> entries;
int target = 0;
{
  std::scoped_lock lock(latch_);
  target = commit_index_;
  if (target <= last_applied_) return;
  for (int index = last_applied_ + 1; index <= target; ++index) entries.push_back(log_.EntryAt(index));
}
for (const auto &entry : entries) state_machine_->Apply(entry);   // 锁外
{ std::scoped_lock lock(latch_); last_applied_ = std::max(last_applied_, target); }
```

`state_machine_latch_` 覆盖“取条目 → Apply → 推进 last_applied”，所以 `TakeSnapshot`
不会拍到一半；Apply 在 `latch_` 外，状态机慢不挡选举/心跳。

## M.5 P4：部署与运维

### M.5.1 `ProbeWritableDirectory`：不是只 `access()`

`src/replication/startup.cpp:39-73`

```cpp
std::filesystem::create_directories(path, fs_error);
if (fs_error) { *error = "cannot create directory: " + path; return false; }

const auto probe = (std::filesystem::path(path) / ".write_probe").string();
{
  std::ofstream out(probe, std::ios::binary | std::ios::trunc);
  if (!out) { *error = "directory not writable: " + path; return false; }
  out << "probe";
  if (!out) { *error = "write failed: " + path; return false; }
}
std::filesystem::remove(probe, fs_error);
return true;
```

目录存在 ≠ 可写（只读挂载、配额满、权限位不对）。真正写一个探针文件才能发现“起得来但写不了”。

### M.5.2 `ValidateConfig`：error / warning 分开

`src/replication/startup.cpp:75-148`（节选）

```cpp
if (config.node_id < 0) check.errors.push_back("node_id must be >= 0");
if (config.port <= 0 || config.port > 65535) check.errors.push_back("port must be in 1..65535");
if (config.metrics_port != 0 && config.metrics_port == config.port) {
  check.errors.push_back("metrics_port must differ from the raft port ...");
}
if (config.state_machine != "log" && config.state_machine != "kv") { ... }
if (config.snapshot_interval_ms > 0 && config.snapshot_dir.empty()) {
  check.errors.push_back("snapshot_interval_ms requires snapshot_dir");
}
...
if (!config.data_dir.empty()) {
  CheckDirectory(config.data_dir, "data_dir", &check);
  const auto space = std::filesystem::space(config.data_dir, fs_error);
  if (space.available < config.wal_segment_bytes * 2) {
    check.warnings.push_back("free disk space is below 2 * wal_segment_bytes");
  }
}
```

错误阻止启动（返回 2），警告只打印（例如选举超时小于 2×心跳、磁盘剩余不足两个段）。

### M.5.3 `--check-config` 分支

`tools/replicationd/replicationd.cpp:257-276`

```cpp
const auto check = bustub::replication::ValidateConfig(effective);
for (const auto &warning : check.warnings)
  std::fprintf(stderr, "replicationd: warning: %s\n", warning.c_str());
if (!check.Ok()) {
  for (const auto &issue : check.errors) std::fprintf(stderr, "replicationd: %s\n", issue.c_str());
  return 2;
}
if (check_config_only) {
  std::printf("replicationd: config ok (node=%d port=%d peers=%zu%s%s)\n", ...);
  return 0;
}
bustub::replication::Logger::Configure(log_json, id);
std::signal(SIGINT, HandleStopSignal);
std::signal(SIGTERM, HandleStopSignal);
```

`--check-config` 只校验不服务，适合 systemd `ExecStartPre` / K8s initContainer。

### M.5.4 `Logger::Event`：文本 / JSON 双模式

`src/replication/log.cpp:97-131`

```cpp
if (json_) {
  line << "{\"ts\":\"" << TimestampNow() << "\",\"level\":\"" << LevelName(level)
       << "\",\"node\":" << node_id_ << ",\"event\":\"" << Escape(event) << "\"";
  for (const auto &[key, value] : fields) {
    line << ",\"" << Escape(key) << "\":";
    bool numeric = !value.empty();
    for (const char ch : value)
      if ((ch < '0' || ch > '9') && ch != '-' && ch != '.') { numeric = false; break; }
    if (numeric) line << value; else line << "\"" << Escape(value) << "\"";
  }
  line << "}\n";
} else {
  line << TimestampNow() << " " << LevelName(level) << " node=" << node_id_ << " event=" << event;
  for (const auto &[key, value] : fields) line << " " << key << "=" << value;
  line << "\n";
}
std::fwrite(text.data(), 1, text.size(), stdout);   // 单次写，避免交错
std::fflush(stdout);
```

数字字段不加引号（Prometheus/日志系统按数值过滤），其余转义；`ts` 是 RFC3339 UTC 毫秒。

### M.5.5 信号处理：只碰 `sig_atomic_t`

`tools/replicationd/replicationd.cpp:42-47`

```cpp
volatile std::sig_atomic_t g_stop_requested = 0;
void HandleStopSignal(int /*signal*/) { g_stop_requested = 1; }
auto StopRequested() -> bool { return g_stop_requested != 0; }
```

信号处理函数里只置标志，不做锁/IO/日志（那些都不是 async-signal-safe）；真正的清理在主循环。

### M.5.6 自动快照线程

`tools/replicationd/replicationd.cpp:414-439`

```cpp
std::atomic<bool> snapshot_stop{false};
std::thread snapshot_thread;
if (snapshot_interval_ms > 0 && snapshot_store != nullptr) {
  snapshot_thread = std::thread([&snapshot_stop, snapshot_interval_ms, &server]() {
    while (!snapshot_stop.load()) {
      for (int slept = 0; slept < snapshot_interval_ms && !snapshot_stop.load(); slept += 50)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      if (snapshot_stop.load()) break;
      const int index = server.TakeSnapshot();
      if (index > 0) Logger::Event(kInfo, "snapshot", {{"index", std::to_string(index)}});
    }
  });
}
const auto stop_snapshot = [&]() {
  snapshot_stop = true;
  if (snapshot_thread.joinable()) snapshot_thread.join();
};
```

用 50ms 分片 sleep，停机时最多 50ms 就能退出；`TakeSnapshot` 内部处理锁/落盘/回收。

### M.5.7 统一停机 `shutdown`

`tools/replicationd/replicationd.cpp:441-452`

```cpp
const auto shutdown = [&](const char *reason) {
  Logger::Event(kInfo, "shutdown_begin",
                {{"reason", reason}, {"log", std::to_string(server.LogSize())},
                 {"commit", std::to_string(server.CommitIndex())}});
  stop_snapshot();
  server.Shutdown();
  Logger::Event(kInfo, "shutdown_complete", {});
  return 0;
};
```

无限模式和 idle 模式都走同一个 lambda：无论怎么退出，停机顺序都一致。

### M.5.8 `ReplicaServer::Shutdown`：三步收线程

`src/replication/tcp_transport.cpp:1610-1616`

```cpp
void ReplicaServer::Shutdown() {
  StopRaft();   // 先不再选举/发心跳
  Stop();       // 再关监听与连接（join worker）
  if (wal_writer_ != nullptr) {
    wal_writer_->Stop();   // 排空队列、join IO 线程
  }
}
```

顺序的意义：先停“会产生新写入”的线程，再等已有写入排空；反过来的话，`Stop()` 后 writer 关了，
还在路上的 AppendEntries 就没法落盘。

### M.5.9 `--bind`：默认回环，显式放开

`src/replication/tcp_transport.cpp:873-879`

```cpp
if (bind_address_ == "0.0.0.0" || bind_address_.empty()) {
  address.sin_addr.s_addr = htonl(INADDR_ANY);
} else if (inet_pton(AF_INET, bind_address_.c_str(), &address.sin_addr) != 1) {
  CloseSocket(listener);
  return false;   // 地址写错：启动失败，不要悄悄绑 0.0.0.0
}
```

默认 `127.0.0.1`；跨机必须显式 `--bind 0.0.0.0` 或内网地址，避免“以为只本机能连、实际暴露”。

### M.5.10 `--peers id:host:port` 解析

`tools/replicationd/replicationd.cpp:163-201`

```cpp
while (std::getline(stream, item, ',')) {
  std::vector<std::string> parts;   // 按 ':' 拆
  ...
  const int peer_id = std::atoi(parts[0].c_str());
  const std::string host = parts.size() >= 3 ? parts[1] : "127.0.0.1";
  const int peer_port = std::atoi(parts.back().c_str());
  cluster_ports[peer_id] = peer_port;
  peer_hosts[peer_id] = host;
}
cluster_ports[id] = port;
peer_hosts[id] = bind_address;
```

`id:port` 保持 loopback 兼容；`id:host:port` 支持 IP/DNS；自己的 host 用 `--bind` 的值。

### M.5.11 `Connect`：先字面量、再 DNS

`src/replication/tcp_transport.cpp`（`Connect`）

```cpp
sockaddr_in address{};
address.sin_family = AF_INET;
address.sin_port = htons(port);
if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1) {
  connection = ConnectSocket(address, kConnectTimeoutMs);
} else {
  addrinfo hints{}; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
  addrinfo *result = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &result) == 0 && result != nullptr) {
    auto *resolved = reinterpret_cast<sockaddr_in *>(result->ai_addr);
    resolved->sin_port = htons(port);
    connection = ConnectSocket(*resolved, kConnectTimeoutMs);
    freeaddrinfo(result);
  }
}
```

本机/测试用 IP 字面量（快、无 DNS 依赖）；K8s 里 peer 是 headless Service 域名，走 `getaddrinfo`。

### M.5.12 `raftctl`：外部观察者

`tools/raftctl/raftctl.cpp`

```cpp
auto FindLeader(const std::vector<Target> &targets) -> int {
  for (const auto &target : targets)
    if (target.reachable && target.stats.role == kRoleLeader) return target.port;
  return -1;
}
...
const int leader_port = FindLeader(QueryAll(&transport, ports));
...
for (int i = 0; i < count; i++) {
  ProposeReply reply;
  if (!transport.Propose(static_cast<int>(leader_index), payload, i + 1, &reply) || !reply.success) return 1;
  std::printf("committed index=%d\n", reply.index);
}
```

`--status/--leader/--propose/--query/--wait-log/--wait-leader`；P4/P5 演练全部靠它从进程外观察，
不依赖被测进程自己的日志。

### M.5.13 部署制品的关键几行

`deploy/systemd/replicationd.service`：

```ini
ExecStartPre=/usr/local/bin/replicationd --config /etc/replicationd/config --check-config
ExecStart=/usr/local/bin/replicationd --config /etc/replicationd/config --log-json
KillSignal=SIGTERM
TimeoutStopSec=30
Restart=always
ProtectSystem=strict
ReadWritePaths=/var/lib/replicationd
LimitNOFILE=65536
```

`deploy/k8s/statefulset.yaml` / `service.yaml`：

```yaml
# headless + 未就绪也可解析：节点起来前要能互相拉票
clusterIP: None
publishNotReadyAddresses: true
---
readinessProbe:
  httpGet: { path: /readyz, port: metrics }     # 有 leader 才 200
livenessProbe:
  httpGet: { path: /healthz, port: metrics }    # 进程活着
---
minAvailable: 2                                 # PDB：滚动/维护最多打掉 1 个
```

PVC 挂 `/var/lib/replicationd`，容器非 root + 只读根文件系统 + 去掉 capabilities；
启动命令用 `HOSTNAME` 最后一段做 id，peers 用 `replication-<i>.replication.<ns>.svc...`。

## M.6 P5：验证体系

### M.6.1 `FaultyWalStorage`：按次数注入

`src/replication/fault_injection.cpp:23-40`

```cpp
auto FaultyWalStorage::AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool {
  append_calls_++;
  if (plan_.crash_before_append_at > 0 && append_calls_ == plan_.crash_before_append_at) {
    std::_Exit(9);  // 模拟掉电：不 flush、不析构、不 close
  }
  if (plan_.fail_append_at > 0 && append_calls_ == plan_.fail_append_at) {
    injected_failures_++;
    *error = "injected append failure";
    return false;
  }
  const bool ok = inner_->AppendBatch(entries, error);
  if (plan_.crash_after_append_at > 0 && append_calls_ == plan_.crash_after_append_at) {
    std::_Exit(9);  // 记录已经 fsync：恢复后它必须还在
  }
  return ok;
}
```

按调用次数而不是概率：测试可复现，断言能钉死“第 3 次 append 失败”。`Recover/Reset/RewindTo` 同理。

### M.6.2 `crash_matrix_test`：fork + `_Exit`

`test/recovery/crash_matrix_test.cpp`

```cpp
const pid_t pid = ::fork();
if (pid == 0) {
  WalLog wal{dir};
  wal.SetSegmentLimits(1ULL << 20, segment_entries);
  std::string error;
  if (!wal.Open(&error)) ::_exit(10);
  FaultPlan plan;
  if (point == CrashPoint::kBeforeAppend) plan.crash_before_append_at = at;
  else plan.crash_after_append_at = at;
  FaultyWalStorage faulty{&wal, plan};
  for (int index = 1; index <= 10; index++)
    if (!faulty.Append(MakeEntry(index), &error)) ::_exit(11);
  ::_exit(0);
}
int status = 0; ::waitpid(pid, &status, 0);
return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
```

父进程要求退出码 9，然后重新 `Open + Recover`：fsync 前崩只丢正在写的一条，fsync 后崩一条不少；
每 2 条切段再跑一遍，覆盖“刚切完段/段写一半”。

### M.6.3 soak：持续写 + 轮换 kill -9

`scripts/linux/verify_p5.sh:87-130`（节选）

```bash
soak_end=$((SECONDS + SOAK_SECONDS))
while [[ $SECONDS -lt $soak_end ]]; do
  round=$((round + 1))
  if raftctl ... --propose "s$round" --count 3 >/dev/null 2>&1; then acked=$((acked + 3)); fi
  if ((round % 6 == 0)); then
    victim=$((round / 6 % 3))
    kill -9 "${PIDS[$victim]}" 2>/dev/null
    wait "${PIDS[$victim]}" 2>/dev/null
    start_node "$victim"
    PIDS[$victim]=$LAST_PID
    wait_leader 10000 || true
  fi
  # 每轮读 /proc/<pid>/status 的 VmRSS 和 /proc/<pid>/task 数量，记最大值
  sleep 0.2
done
```

失败不计入 acked（客户端没拿到 success 就不算），所以“已 ACK 的不丢”用 `min(commit) >= acked` 校验。

### M.6.4 drain 提案：Raft §5.4.2 的显式处理

`scripts/linux/verify_p5.sh:137-155`

```bash
# 新 leader 必须靠"当前任期的一条新记录"才能把旧任期的尾部一起带进 commit。
drain_deadline=$((SECONDS + 30))
while [[ $SECONDS -lt $drain_deadline ]]; do
  if raftctl ... --propose "drain" >/dev/null 2>&1; then
    acked=$((acked + 1)); break
  fi
  sleep 0.3
done
while [[ $SECONDS -lt $commit_deadline ]]; do
  c=$(min_commit)
  [[ -n "${c:-}" && "$c" -ge "$acked" ]] && break
  sleep 0.2
done
```

不是“修测试”，而是把 Raft 的提交语义显式化：没有当前任期的新条目，旧任期尾部不会被提交。

### M.6.5 `NetworkFaults` 与 `ShouldDrop`

`src/include/replication/tcp_transport.h`、`tcp_transport.cpp:2395-2420`

```cpp
struct NetworkFaults {
  bool partition{false};    // 100% 丢包
  int drop_every_nth{0};    // 每 N 个 RPC 丢 1 个
  int delay_ms{0};
};

auto TcpTransport::ShouldDrop(int peer) -> bool {
  NetworkFaults faults;
  {
    std::scoped_lock lock(fault_latch_);
    if (peer < 0 || peer >= static_cast<int>(faults_.size())) return false;
    faults = faults_[static_cast<std::size_t>(peer)];
    if (faults.partition) { dropped_++; return true; }
    if (faults.drop_every_nth > 0) {
      auto &counter = fault_counters_[static_cast<std::size_t>(peer)];
      counter++;
      if (counter % static_cast<std::uint64_t>(faults.drop_every_nth) == 0) { dropped_++; return true; }
    }
  }
  if (faults.delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(faults.delay_ms));
  return false;
}
```

按 peer 存、单向生效：A 配 `partition(B)` 只丢 A→B，B→A 要 B 自己配，所以能构造非对称分区。

### M.6.6 每个出站 RPC 都过 `ShouldDrop`

`src/replication/tcp_transport.cpp`（节选 `RequestVote` / `InstallSnapshotChunk`）

```cpp
auto TcpTransport::RequestVote(int follower, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool {
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) return false;
  if (ShouldDrop(follower)) return false;
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  ...
  SocketTimeoutScope timeout_scope{connection};
  SetSocketTimeouts(connection, kVoteTimeoutMs, kVoteTimeoutMs);
```

`SendAppendEntries/RequestVote/InstallSnapshot/InstallSnapshotChunk/Propose/Query/QueryStats` 七个入口
全部在 `Connect` 之前判断——不会漏掉某条路径导致“分区下仍有 RPC 穿过去”。

### M.6.7 `Query`：leader-only + 多数派在场 + 读点

`src/replication/tcp_transport.cpp:1930-1963`

```cpp
std::scoped_lock lock(latch_);
reply.term = current_term_; reply.leader_id = leader_id_;
if (request.term > current_term_) { current_term_ = request.term; voted_for_ = -1; PersistHardStateLocked(); }
if (role_ != Role::LEADER || state_machine_ == nullptr) return reply;
if (!cluster_ports_.empty()) {
  const auto now = std::chrono::steady_clock::now();
  int alive = 1;
  for (int peer...) if (now - last_ack_[peer] <= 2 * election_timeout) alive++;
  if (alive < cluster_ports_.size() / 2 + 1) return reply;   // 不能保证读到最新
}
read_index = commit_index_;
```

只有 leader 回答；最近 2×选举超时内见过多数派才允许读——否则宁可失败也不返回可能过期的值。
（严格 ReadIndex + 可选 leader lease：读时刻多数派心跳确认；lease 默认关闭，正文 §5.11 已说明边界。）

### M.6.8 `Query`：等状态机追上读点

`src/replication/tcp_transport.cpp:1965-1980`

```cpp
const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
while (std::chrono::steady_clock::now() < deadline) {
  if (LastApplied() >= read_index) break;
  std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
if (LastApplied() < read_index) return reply;   // 超时：失败也不返回旧值
std::scoped_lock sm_lock(state_machine_latch_);
reply.found = state_machine_->Query(request.key, &reply.value);
reply.success = true;
return reply;
```

读点取 `commit_index_`，等 `last_applied >= 读点`，再在状态机锁下读——和 `ApplyCommitted` 互斥。

### M.6.9 线性一致性检查器：候选与记忆化

`src/include/replication/linearizability.h`（2026-12-17 扩展）

```cpp
// 256 位 mask（array<uint64_t,4>）+ Status{ok,failed,unknown}
// 候选：未线性化且 start <= min(end of 未线性化)
// 读：op.value == 当前值；写：kOk 必须生效，kUnknown 可选“生效/跳过”，kFailed 跳过
// 失败按 (mask, value) 记忆化；未知读不进入有效历史
```

候选条件保证“线性化顺序不违背实时顺序”；`(mask, value)` 记忆化避免重复搜索；上限 **256** 个操作（4×`uint64_t` 位掩码），`kUnknown` 写有两条分支（生效/不生效），`kFailed` 和未知读被过滤。

### M.6.10 DST：事件队列与全序

`test/recovery/dst_sim.h`

```cpp
struct Event {
  enum class Kind { kTick, kDeliver };
  int64_t time{0};
  std::uint64_t seq{0};
  Kind kind{Kind::kTick};
  int node{0};
  SimMessage message;
};
struct EventGreater {
  auto operator()(const Event &a, const Event &b) const -> bool {
    return std::tie(a.time, a.seq) > std::tie(b.time, b.seq);
  }
};
std::priority_queue<Event, std::vector<Event>, EventGreater> queue_;
```

`(time, seq)` 全序 + 单线程消费 = 每次运行的事件交错完全由种子决定；
`RunUntilQuiet(ms)` 只推进虚拟时间，不 sleep。

### M.6.11 DST：每个节点的 Tick

`test/recovery/dst_sim.h:428-446`

```cpp
void Tick(int id) {
  auto &node = nodes_[id];
  if (!node.alive) return;
  if (node.role == SimRole::kLeader) {
    if (now_ >= node.heartbeat_deadline) {
      node.heartbeat_deadline = now_ + config_.heartbeat_ms;
      for (int peer = 0; peer < config_.nodes; peer++)
        if (peer != id) SendAppendEntries(id, peer);
    }
  } else if (now_ >= node.election_deadline) {
    StartElection(id);
  }
  Schedule(now_ + config_.tick_ms, Event::Kind::kTick, id, {});
}
```

把真实实现里的“RaftLoop 每 10ms 醒一次 + 心跳/选举检查”变成虚拟时间的事件。

### M.6.12 DST：先落盘再回 ACK

`test/recovery/dst_sim.h:599-620`

```cpp
int truncated_at = -1;
for (std::size_t i = 0; i < message.entries.size(); i++) {
  const int index = message.prev_index + 1 + static_cast<int>(i);
  const auto &entry = message.entries[i];
  if (index <= node.log.LastIndex()) {
    if (node.log.TermAt(index) != entry.term) {
      node.log.TruncateFrom(index);
      truncated_at = index;
      node.log.Append(entry);
    }
  } else {
    node.log.Append(entry);
  }
}
if (!message.entries.empty()) Persist(node);   // 先落盘再回 ACK
if (message.leader_commit > node.commit) node.commit = std::min(message.leader_commit, node.log.LastIndex());
ApplyCommitted(node);
reply.success = true;
```

`Persist(node)` 就是“把内存日志/term/vote 复制到 durable 字段”——模拟磁盘；它之后才 `reply.success`。

### M.6.13 DST：崩溃与 torn write

`test/recovery/dst_sim.h:125-160`

```cpp
void Crash(int id, bool torn_last_write = false) {
  auto &node = nodes_[id];
  if (!node.alive) return;
  node.alive = false;
  auto durable = node.durable_log;
  if (torn_last_write && !durable.empty()) durable.pop_back();   // 半条记录
  node.log.ResetToFull(durable);
  node.term = node.durable_term;
  node.voted_for = node.durable_vote;
  node.role = SimRole::kFollower;
  node.commit = 0; node.last_applied = 0;
  node.state_machine->Reset();
}
```

`Restart` 重新调度 Tick，并用 `event_count_` 重播种 RNG——同一事件序列下随机数也可复现。

### M.6.14 DST：提交规则与突变开关

`test/recovery/dst_sim.h:650-663`

```cpp
void AdvanceCommit(SimNode &node) {
  std::vector<int> matches;
  for (int peer = 0; peer < config_.nodes; peer++)
    matches.push_back(peer == node.id ? node.log.LastIndex() : node.match_index[peer]);
  std::sort(matches.begin(), matches.end(), std::greater<>());
  const int candidate = matches[static_cast<std::size_t>(config_.nodes / 2)];
  for (int index = candidate; index > node.commit; --index) {
    if (commit_anything_ || node.log.TermAt(index) == node.term) {   // 突变点
      node.commit = index;
      break;
    }
  }
  ApplyCommitted(node);
}
```

`SetCommitAnything(true)` 去掉“当前任期”条件；`dst_test` 用它在 80 个种子内必须抓到违规，
抓不到就说明不变量/故障组合太弱。

### M.6.15 DST：不变量与终态收敛

`test/recovery/dst_sim.h`

```cpp
// 选举安全
auto it = leaders_by_term_.find(node.term);
if (it == leaders_by_term_.end()) leaders_by_term_[node.term] = node.id;
else if (it->second != node.id) { *error = "two leaders in term " + ...; return false; }
```

```cpp
// 已提交一致性
auto it = committed_.find(index);
if (it == committed_.end()) committed_[index] = entry;
else if (it->second.term != entry.term || it->second.payload != entry.payload) {
  *error = "committed index " + ... + " differs between nodes"; return false;
}
```

`VerifyConvergence`：算 `min(commit)`，取第一个活节点做参考，逐条比较 `EntryAt(index)` 的 term/payload。

### M.6.16 DST：确定性摘要

`test/recovery/dst_sim.h:324`、`dst_test.cpp`

```cpp
auto StateDigest() const -> std::string {
  std::ostringstream out;
  for (const auto &node : nodes_) {
    if (!node.alive) continue;
    std::vector<char> state;
    node.state_machine->Serialize(&state);
    out << node.id << ":";
    for (const char ch : state) out << static_cast<int>(static_cast<unsigned char>(ch)) << ",";
    out << ";";
  }
  return out.str();
}
```

同种子跑两次，比较 `(EventCount, StateDigest)`：事件交错、随机数、消息顺序任何一处不确定都会露馅。

## M.7 功能 → 代码 → 测试对照（速查）

| 功能 | 主要代码 | 测试 |
|---|---|---|
| 记录格式/CRC/撕裂恢复 | `wal_file.cpp` | `wal_file_test` |
| 组提交 | `wal_writer.cpp` | `wal_file_test.GroupCommitBatchesFsyncs` |
| fsync-before-ACK | `tcp_transport.cpp:Apply` | `durability_test` |
| hard state | `hard_state.cpp` | `durability_test` |
| 选举/PreVote/CheckQuorum | `tcp_transport.cpp:StartElection/Vote/RaftLoop` | `election_test`、`symmetric_raft_test` |
| 提交规则 | `AdvanceCommitLocked` | `log_replication_test`、`dst_test` |
| 去重 | `src/legacy/replication/replicated_wal.cpp`（P2-4 迁移） | `idempotency_test` |
| 指标/HTTP/配置 | `metrics/http_server/config` | `metrics_test`、`startup_test` |
| 分段 WAL/切段/GC | `wal_log.cpp` | `wal_log_test`（15 项） |
| 段内回退 | `RewindTo/TruncateSegmentTo` | `wal_log_test.RewindToOnlyTruncatesAffectedSegment` |
| 状态机/v2 快照 | `state_machine.h`、`snapshot_store.cpp` | `snapshot_state_test`（10 项） |
| 快照生成/回收链 | `TakeSnapshot/CompactWal` | `snapshot_state_test`、`compaction_test` |
| 分块安装/续传 | `SendSnapshotToPeer/InstallSnapshotChunk` | `chunked_snapshot_test`（6 项） |
| 启动校验/JSON 日志/停机 | `startup/log/replicationd` | `startup_test`、`verify_p4.sh` |
| 跨机 bind/peers | `tcp_transport.cpp:Start/Connect`、daemon 解析 | `verify_p4.sh`（跨机未在 CI 覆盖） |
| 故障注入 | `fault_injection.cpp` | `fault_injection_test`（4 项） |
| 崩溃矩阵 | `FaultyWalStorage::_Exit` | `crash_matrix_test`（4 项，POSIX） |
| AppendEntries 分批 | `FillAppendEntries` | `append_batch_test`（2 项，POSIX） |
| 两阶段选举（PreVote） | `StartElection` 预投票轮 + `Vote` 的 pre_vote 分支 | `prevote_test`（2 项，POSIX） |
| soak/drain | `verify_p5.sh` | P5 演练（20s） |
| 网络故障/线性一致 | `NetworkFaults/ShouldDrop/Query` + `linearizability.h` | `cluster_faults_test`、`linearizability_test` |
| DST/突变校准 | `dst_sim.h`、`dst_test.cpp` | `dst_test`（8 项，40 种子） |

> 用法建议：讲项目时按“功能 → 这段代码 → 这个测试”三件套展开，每个 M.x 小节就是一个 1–2 分钟的讲解单元；
> 需要深挖时再跳到附录 A–L 里对应的模块章节。

---

# 附录 O：逐代码文件导读（功能串联）

附录 M 按“功能点”组织；如果想知道**每个文件在整条链路里的位置**（谁调它、它调谁、失败怎么传播），
看 [`代码文件导读-功能串联.md`](代码文件导读-功能串联.md)：

- 文件依赖总图 + 真实 include 边；
- 24 个文件逐个讲：职责、对外符号（带行号）、内部流程、上游/下游、测试；
- 三条纵向链路（写/恢复/快照生成与安装）的函数级串联；
- 文件 × 功能矩阵、改动影响面速查、符号索引。

建议顺序：先读 `tcp_transport`（Raft 主路径）→ `wal_writer` → `wal_log` → `replicationd`（装配），
其余文件按需查。

---

# 附录 P：Raft 操作时序图（代码级箭头）

[`时序图-Raft操作代码级.md`](时序图-Raft操作代码级.md) 用 Mermaid 时序图 + 编号代码顺序，
画了 13 个操作：客户端写、follower 收日志、leader 处理回复/快速回退、选举、PreVote
（ReplicatedWal 路径）、心跳/CheckQuorum、客户端读、生成快照、分块安装、启动恢复、组提交、
WAL 回收、SIGTERM 停机。每张图的箭头 = 真实函数/语句 + 行号，图下有逐条代码顺序和失败分支，
末尾附“一次写里所有 fsync 点”和“对账方法”。

---

# 附录 Q：实时演示载体（控制台 + 证据报告）

讲代码之外，还要能“当场演示”。载体是 [`展示载体-实时控制台.md`](展示载体-实时控制台.md)：

- **`tools/showcase/showcase.py`**：Python 标准库单文件，启动 3 个真实 `replicationd` 进程，
  抓 `/metrics`、调 `raftctl` 写日志/线性一致读、kill -9/SIGTERM，并生成 Markdown 报告；
- **`tools/showcase/index.html`**：单页控制台（无外部依赖），三节点卡片、log/commit 曲线、事件时间线；
- **`tools/lincheck/lincheck.cpp`**：线性一致性检查器 CLI，控制台的“一致性检查”按钮把并发写/读历史
  交给它判定，并跑一个**负例**（不可能成立的历史）证明检查器会拒绝；支持可选状态列 `ok/failed/unknown`、256 ops；
- **`tools/chaos-client` / `scripts/chaos/*` / `scripts/linux/verify_chaos.sh`**：进程级 TCP 代理、netns/tc netem、KV/SQL workload、SQL 去重与线性一致历史；详见 [混沌测试与线性一致性](混沌测试与线性一致性.md)；
- **`tools/raftctl`**：新增 `--query`（线性一致读）、`--isolate/--heal-all`（通过演示 RPC
  `kSetPeerFaults` 远程设置网络故障，双向丢包）；
- **`scripts/linux/showcase.sh`**：一键入口（缺二进制自动构建）；`--pin-cpus` 每个节点独占一个物理核，
  `scripts/linux/run_pinned_cluster.sh` 是“绑定 CPU 跑完整分布式剧本”的包装（报告里附
  `taskset -pc` / `ps -o psr` 证据：node0→cpu0(core0)、node1→cpu2(core1)、node2→cpu4(core2)）；
- 实测报告：[`../artifacts/showcase/report.md`](../artifacts/showcase/report.md)（最新为 **5 节点 + 5 个物理核**：
  ACK 60/60、快照 index=60、一致性检查线性一致✓、隔离 leader 后重选并恢复、kill leader 后 596ms 重选、
  124ms 追平；另有 N=1 / N=2 报告 `report-n1.md`、`report-n2.md`）；
- **节点数可配**：`--nodes N`（默认 3，支持 1/2/3/4/5…，quorum=⌊N/2⌋+1），控制台卡片/曲线/报告行数随 N 变化；
  实测 N=1、2、3、5 均能启动、写入、快照、一致性检查与停机（N=2 需先重启再选主，N<3 跳过网络分区演示）；
  控制台截图：[`../artifacts/showcase/console.png`](../artifacts/showcase/console.png)、
  [`../artifacts/showcase/console-failover.png`](../artifacts/showcase/console-failover.png)、
  [`../artifacts/showcase/console-consistency.png`](../artifacts/showcase/console-consistency.png)、
  [`../artifacts/showcase/console-partition.png`](../artifacts/showcase/console-partition.png)。

用法：`bash scripts/linux/showcase.sh`（浏览器操作）或 `--scenario`（无头跑完整剧本并导出报告）。

---

# 附录 R：优化评审（实际使用 + 代码整洁度）

[`优化评审-实际使用与代码整洁度.md`](优化评审-实际使用与代码整洁度.md) 是对当前代码的“下一步”评审：
按 实际使用（正确性/性能/安全/运维）与 代码整洁度（分层/重复/错误模型/测试）分组，给出
现状、影响、建议、验收与工作量，并区分“演示目标”和“真上线目标”的路线图。

最值得先做的三件事：
1. **WalLog 批量 fsync（已完成）**：`WalLog::AppendBatch` 已改为整批 buffer、段内一次 fsync（跨段每段一次）；下一步可做自适应组提交窗口或 `fdatasync` 评估；
2. **拆 `tcp_transport.cpp`（2925 行）+ 抽 `wal_record/file_util/raft_types`**：解决核心依赖测试 harness、
   记录格式 4 份实现的问题；
3. **安全/备份/读一致性的长周期项**：目标 B 短周期项已落地（严格 ReadIndex + 可选 lease、
   `--auth-token`、metrics 默认回环、故障 RPC 默认关闭、在线快照备份 MVP）；仍缺 mTLS、
   成员变更、PITR/连续归档、leader lease。详见
   [`目标B短周期落地-在线备份-认证-ReadIndex.md`](目标B短周期落地-在线备份-认证-ReadIndex.md)。

目标 A 的具体实施方案（任务拆分、代码草图、7 天排期、验收与回滚）见
[`方案A-整洁度与可观测性实施计划.md`](方案A-整洁度与可观测性实施计划.md)。
