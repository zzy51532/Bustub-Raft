# 01c_legacy 函数说明

> 生成骨架 + 子代理逐条复核：共 54 个函数定义，覆盖 2 个文件。
>
> **状态：test-only、默认 OFF、生产不链接。** 本文件记录的是 `[[deprecated]]` 的 legacy 进程内 Raft harness（`ReplicatedWal`），仅供 `test/recovery/` 的 8 个 legacy 测试（35 用例）使用；构建开关 `BUSTUB_ENABLE_LEGACY_REPLICATION` 默认 `OFF`，生产 target `bustub` 不编译、不链接本实现，生产路径是 `ReplicaServer`/`RaftNode` + `ReplicaBuilder`/`ReplicaApp`。

## `src/include/legacy/replication/replicated_wal.h`

### `LastLogIndex`（第 93 行）

```cpp
auto LastLogIndex() const -> int
```

**作用**：ReplicaState 的便捷只读：返回 log.LastIndex()（最后一个逻辑下标，0=空日志）；legacy harness 的选举/复制比较用。
**输入**：无入参（ReplicaState 内的 log 已初始化）。
**输出**：返回 log.LastIndex()（0=空日志）。

### `LastLogTerm`（第 94 行）

```cpp
auto LastLogTerm() const -> int
```

**作用**：ReplicaState 的便捷只读：返回 log.LastTerm()（最后一条任期，空日志为 0）；用于 §5.4.1 up-to-date 判断。
**输入**：无入参。
**输出**：返回 log.LastTerm()（空日志为 0）。

### `deprecated`（第 153 行）

```cpp
class [[deprecated( "legacy in-process Raft harness: test-only; production uses ReplicaServer/ReplicaBuilder")]] ReplicatedWal : public ReplicatedLogPort
```

**作用**：[[deprecated]] 的 legacy 进程内 Raft harness 类定义：实现 ReplicatedLogPort，仅 test/recovery 的 8 个 legacy 测试（35 用例）使用。BUSTUB_ENABLE_LEGACY_REPLICATION 默认 OFF，生产 target bustub 不编译、不链接本类；生产路径是 ReplicaServer/RaftNode + ReplicaBuilder/ReplicaApp。

## `src/legacy/replication/replicated_wal.cpp`

### `ReplicatedWal::ReplicatedWal`（第 48 行）

```cpp
ReplicatedWal::ReplicatedWal(int num_replicas) : num_replicas_(num_replicas)
```

**作用**：构造 num_replicas（默认 3）个模拟副本：分配 next/match 下标数组、初始化 last_ack_ 与选举/心跳时间点；不启动线程（ticker 只在 SetRaftTransport 非空时启动），不做 IO。

### `ReplicatedWal::RandomElectionTimeout`（第 61 行）

```cpp
auto ReplicatedWal::RandomElectionTimeout() -> std::chrono::milliseconds
```

**作用**：返回 [election_timeout_ms_, 2×election_timeout_ms_) 的随机毫秒数（thread_local mt19937），用于错开选举；无失败路径。
**输入**：无入参；读 election_timeout_ms_（默认 300）。
**输出**：返回 [election_timeout_ms_, 2×election_timeout_ms_] 的随机毫秒数（含两端）。

### `ReplicatedWal::SetRaftTransport`（第 68 行）

```cpp
void ReplicatedWal::SetRaftTransport(RaftTransport *transport)
```

**作用**：设置出站 RaftTransport（借用指针，不拥有）：非空时重置选举 deadline 并启动 ticker 线程，nullptr 则停止 ticker；须在销毁 transport 前 Shutdown，否则 ticker 会访问已释放对象。
**输入**：transport 为出站 RaftTransport（借用、可为 nullptr）。
**输出**：无返回值；非空启动 ticker 线程，nullptr 停止 ticker。

### `ReplicatedWal::StartTicker`（第 83 行）

```cpp
void ReplicatedWal::StartTicker()
```

**作用**：启动后台 ticker 线程（已启动则 no-op）；线程每 10ms 检查心跳/选举，仅 TCP 模式需要，由 SetRaftTransport 调用。
**输入**：无入参；仅在 TCP 模式需要时调用。
**输出**：无返回值；ticker 线程启动（已启动则 no-op）。

### `ReplicatedWal::Shutdown`（第 91 行）

```cpp
void ReplicatedWal::Shutdown()
```

**作用**：停止 ticker 线程（等价 StopTicker）；不 join worker、不释放资源，须在销毁 TcpTransport 前调用。
**输入**：无入参。
**输出**：无返回值；ticker 线程停止并 join。

### `ReplicatedWal::StopTicker`（第 93 行）

```cpp
void ReplicatedWal::StopTicker()
```

**作用**：置 ticker_stop_ 并 join ticker 线程；幂等，重复调用安全。
**输入**：无入参。
**输出**：无返回值；ticker_stop_ 置位并 join 线程，幂等。

### `ReplicatedWal::LastAckAgeMs`（第 100 行）

```cpp
auto ReplicatedWal::LastAckAgeMs(int replica) -> long
```

**作用**：返回距最近一次收到该副本成功回复的毫秒数（CheckQuorum 用）；replica 下标非法返回 -1，内部加锁。
**输入**：replica 为副本下标。
**输出**：返回距最近一次成功回复的毫秒数；下标非法返回 -1。

### `ReplicatedWal::TickerLoop`（第 118 行）

```cpp
void ReplicatedWal::TickerLoop()
```

**作用**：ticker 线程主循环：每 10ms 醒一次，leader 检查多数派是否失联（失联则退位）并按 heartbeat_ms 发心跳，follower 选举超时则发起 RPC 选举；RPC/复制在锁外执行。
**输入**：无入参；线程由 StartTicker 启动，退出条件 ticker_stop_。
**输出**：无返回值；循环内按需发心跳/发起 RPC 选举。

### `ReplicatedWal::ElectLeaderOverRpc`（第 163 行）

```cpp
auto ReplicatedWal::ElectLeaderOverRpc() -> int
```

**作用**：TCP 模式选举：先 PreVote 探多数派，再抬 term、自投并把 term/vote 落盘，然后向存活副本发 RequestVote；拿到多数派成为副本 0 leader 并返回 0，失败/无 transport/未过半数返回 -1（重置选举 deadline）。
**输入**：无入参；须已 SetRaftTransport（transport 非空）。
**输出**：返回 0=当选副本 0 的 leader；-1=失败/无多数派/无 transport（仅 legacy 测试路径调用）。

### `ReplicatedWal::AliveCountLocked`（第 290 行）

```cpp
auto ReplicatedWal::AliveCountLocked() const -> int
```

**作用**：调用方持 latch_ 时统计 alive 副本数；供 Quorum 判断与 Append 超时前检查使用（无锁版本）。
**输入**：无入参；调用方须持 latch_。
**输出**：返回 alive 副本数。

### `ReplicatedWal::AliveCount`（第 300 行）

```cpp
auto ReplicatedWal::AliveCount() -> int
```

**作用**：加锁后返回存活副本数（alive=true 的副本个数）；测试/诊断用。
**输入**：无入参。
**输出**：返回 alive 副本数（内部加锁）。

### `ReplicatedWal::Elections`（第 305 行）

```cpp
auto ReplicatedWal::Elections() -> int
```

**作用**：返回累计选举次数（加锁读）；测试断言用。
**输入**：无入参；内部加锁读。
**输出**：返回累计选举次数。

### `ReplicatedWal::ReplicationRounds`（第 310 行）

```cpp
auto ReplicatedWal::ReplicationRounds() -> int
```

**作用**：返回累计 AppendEntries 轮次数（内存模式每次 ReplicateLocked、TCP 模式每次成功发送计一次）；衡量批处理效果。
**输入**：无入参；内部加锁读。
**输出**：返回累计 AppendEntries 轮次数。

### `ReplicatedWal::LeaderId`（第 315 行）

```cpp
auto ReplicatedWal::LeaderId() -> int
```

**作用**：返回当前 leader 的副本下标（-1=无 leader），加锁读；测试/诊断用。
**输入**：无入参；内部加锁读。
**输出**：返回 leader 下标（-1=无 leader）。

### `ReplicatedWal::CurrentTerm`（第 320 行）

```cpp
auto ReplicatedWal::CurrentTerm() -> int
```

**作用**：返回当前任期：有存活 leader 取 leader 的 term，否则取所有存活副本的最大 term；加锁读。
**输入**：无入参；内部加锁读。
**输出**：返回当前任期（有 leader 取 leader，否则取存活副本最大 term）。

### `ReplicatedWal::LogSize`（第 334 行）

```cpp
auto ReplicatedWal::LogSize(int replica) -> int
```

**作用**：返回副本 replica 的最后一个日志下标（注意不是条数），加锁；下标非法会越界，调用方须保证范围。
**输入**：replica 为副本下标（调用方保证合法）。
**输出**：返回该副本最后日志下标。

### `ReplicatedWal::CommitIndex`（第 339 行）

```cpp
auto ReplicatedWal::CommitIndex(int replica) -> int
```

**作用**：返回副本 replica 的 commit_index，加锁；下标非法会越界，调用方须保证范围。
**输入**：replica 为副本下标（调用方保证合法）。
**输出**：返回该副本 commit_index。

### `ReplicatedWal::CommittedLsnLocked`（第 344 行）

```cpp
auto ReplicatedWal::CommittedLsnLocked() -> lsn_t
```

**作用**：调用方持锁时计算所有存活副本已提交条目的最大 lsn（含已压缩前缀的 compacted_lsn）；供 WaitCommittedLsn/CommittedLsn 使用。
**输入**：无入参；调用方须持 latch_。
**输出**：返回存活副本已提交的最大 lsn（INVALID_LSN=没有）。

### `ReplicatedWal::CommittedLsn`（第 359 行）

```cpp
auto ReplicatedWal::CommittedLsn() -> lsn_t
```

**作用**：加锁返回所有存活副本已提交的最大 lsn（INVALID_LSN=没有）；实现 ReplicatedLogPort 的提交水位。
**输入**：无入参；内部加锁读。
**输出**：返回提交水位 lsn（内部加锁）。

### `ReplicatedWal::WaitCommittedLsn`（第 368 行）

```cpp
auto ReplicatedWal::WaitCommittedLsn(lsn_t lsn, int timeout_ms) -> bool
```

**作用**：阻塞等待提交水位 >= lsn，最多 timeout_ms 毫秒：lsn==INVALID_LSN 立即 true，超时返回 false；用 commit_cv_ 唤醒，等待期间持有 latch_。
**输入**：lsn 为等待目标，timeout_ms 为超时毫秒。
**输出**：返回 true=已提交（或 lsn 无效）；false=超时（仅 legacy 测试路径调用）。

### `ReplicatedWal::WorkerLoop`（第 383 行）

```cpp
void ReplicatedWal::WorkerLoop()
```

**作用**：异步模式后台线程：睡在 cv_ 上等 dirty_，醒后开 1ms 组提交窗口、必要时选举，再按 TCP/内存模式复制一轮并 FlushCommitted；stop_ 置位后退出。
**输入**：无入参；异步模式由 SetAsync 启动该线程。
**输出**：无返回值；循环处理提交队列直到 stop_ 置位。

### `ReplicatedWal::SetAsync`（第 422 行）

```cpp
void ReplicatedWal::SetAsync(bool async)
```

**作用**：切换同步/异步复制：异步时启动 worker 线程（Append 只入队立即返回），同步时置 stop_、唤醒并 join worker；同值重复调用直接返回。
**输入**：async=true 切异步，false 切同步。
**输出**：无返回值；启动/停止 worker 线程（同值重复调用 no-op）。

### `ReplicatedWal::~ReplicatedWal`（第 441 行）

```cpp
ReplicatedWal::~ReplicatedWal()
```

**作用**：析构：停 ticker → 置 stop_ 唤醒并 join worker → reset writer_（先停组提交线程，再让调用方关闭 WalFile）；不删除借用的 transport/wal_storage/hard_state。

### `ReplicatedWal::ElectLeaderLocked`（第 464 行）

```cpp
auto ReplicatedWal::ElectLeaderLocked() -> int
```

**作用**：调用方持锁时的进程内选举：挑日志最 up-to-date 的存活副本为候选，term 抬到 max+1 并自投，存活且日志不落后的副本投票；过半返回 leader 下标，否则 -1（elections_ 仍自增）。
**输入**：无入参；调用方须持 latch_。
**输出**：返回 leader 下标；无候选或未过半返回 -1。

### `ReplicatedWal::ReplicateLocked`（第 527 行）

```cpp
auto ReplicatedWal::ReplicateLocked(int leader, int follower) -> bool
```

**作用**：进程内 AppendEntries（调用方持锁）：先按 leader term 更新 follower term，再做日志匹配检查——prev 超出 follower 尾部则把 next 回退到 follower 末尾，term 冲突则按 XTerm/XIndex 快速回退；随后截断冲突后缀、追加缺失条目并传播 commitIndex。follower 不存活返回 false。
**输入**：leader/follower 为副本下标；调用方须持 latch_。
**输出**：返回 true=追加成功；false=follower 不存活或日志匹配失败（next 已回退，下一轮重试）。

### `ReplicatedWal::PrepareAppendLocked`（第 599 行）

```cpp
void ReplicatedWal::PrepareAppendLocked(int leader, int follower, PendingAppend *pending)
```

**作用**：调用方持锁：只读 leader 的 next_index/日志，把本轮 AppendEntries 的 prev 下标/term、leaderCommit、待发条目拷贝进 pending；不改 next/match，锁外发送期间日志继续追加是安全的。
**输入**：leader/follower 下标，pending 为输出缓冲；调用方须持 latch_。
**输出**：无返回值；pending 填入 prev 下标/term、leaderCommit 与待发条目。

### `ReplicatedWal::ApplyAppendReplyLocked`（第 619 行）

```cpp
void ReplicatedWal::ApplyAppendReplyLocked(PendingAppend *pending)
```

**作用**：调用方持锁应用发送结果：leader 换人或发送时 term 已过期则丢弃；回复 term 更高则降级并清 leader；成功则推进 match/next，失败按 XLen/XTerm/XIndex 快速回退，并刷新 last_ack_。
**输入**：pending 为已发送请求的快照；调用方须持 latch_。
**输出**：无返回值；按回复推进 match/next 或快速回退，回复 term 更高则降级，并更新 last_ack_。

### `ReplicatedWal::ReplicateRoundTcp`（第 665 行）

```cpp
void ReplicatedWal::ReplicateRoundTcp()
```

**作用**：一轮 TCP 复制：锁内为每个 follower 组包（前缀已压缩的改为发快照）→ 锁外真正 socket 往返 → 锁内应用回复、推进 commit 并唤醒等待者 → 锁外 FlushCommitted；网络失败等同丢包，下轮重试。
**输入**：无入参；须已 SetRaftTransport。
**输出**：无返回值；完成一轮发送、推进 commit 并 FlushCommitted。

### `ReplicatedWal::ReplicateRoundInMemoryLocked`（第 739 行）

```cpp
void ReplicatedWal::ReplicateRoundInMemoryLocked()
```

**作用**：调用方持锁的一轮全内存复制（测试用、无网络）：对每个存活 follower 调 ReplicateLocked，再 AdvanceCommitLocked 推进 leader commit。
**输入**：无入参；调用方须持 latch_。
**输出**：无返回值；对存活 follower 完成一轮内存复制并推进 commit。

### `ReplicatedWal::AdvanceCommitLocked`（第 752 行）

```cpp
void ReplicatedWal::AdvanceCommitLocked(int leader)
```

**作用**：调用方持锁推进 leader commitIndex：从日志尾部向前找“当前 term 且多数存活副本 match_index 已覆盖”的最高下标提交，并把新 commit 下发给所有存活副本。
**输入**：leader 为副本下标；调用方须持 latch_。
**输出**：无返回值；commitIndex 按多数派推进并下发给 follower。

### `ReplicatedWal::RecoverFromStorage`（第 782 行）

```cpp
auto ReplicatedWal::RecoverFromStorage(std::string *error) -> bool
```

**作用**：启动恢复：先读 SnapshotFile 前缀（1..S），再让 WalStorage 只返回 S 之后的尾部并校验条目数与 last_index 一致；把结果装进所有副本（ResetToBase+Append）、commit 推到末尾、persisted_index 置位、leader=-1。失败返回 false 并把原因写入 *error（可为 nullptr）。
**输入**：error 为可空错误输出。
**输出**：返回 true=恢复成功；false 时 *error 带原因（快照/段校验失败）。

### `ReplicatedWal::BuildSnapshotRequestLocked`（第 826 行）

```cpp
auto ReplicatedWal::BuildSnapshotRequestLocked(std::vector<WalEntry> *entries, int *last_index, int *last_term) -> bool
```

**作用**：调用方持锁构造快照请求：取 leader 已提交且内存里保留的前缀（base+1..commitIndex），输出 entries/last_index/last_term；无存活 leader 返回 false。
**输入**：entries/last_index/last_term 为输出参数；调用方须持 latch_。
**输出**：返回 true=已填快照内容；无存活 leader 返回 false。

### `ReplicatedWal::CreateSnapshot`（第 839 行）

```cpp
auto ReplicatedWal::CreateSnapshot() -> Snapshot
```

**作用**：构造 Snapshot（1..commitIndex）：base>0 且挂了 SnapshotFile 时先读回磁盘前缀再拼内存尾部；无 leader 或读失败返回空 Snapshot（last_index=0）。
**输入**：无入参。
**输出**：返回 Snapshot（last_index/term/entries）；无 leader 或读失败返回空 Snapshot。

### `ReplicatedWal::CompactCommitted`（第 866 行）

```cpp
auto ReplicatedWal::CompactCommitted() -> int
```

**作用**：把已提交前缀写进 SnapshotFile（已有 base 时合并旧前缀）、把内存日志 CompactTo(up_to)，并在组提交锁下用 WalWriter::ResetAtBase 只重写尾部；无快照文件/无 leader/无可压缩返回 -1，快照写失败返回 -1，WAL 重写失败还会计 persist_errors_。
**输入**：无入参；须挂 SnapshotFile。
**输出**：返回压缩到的下标；无快照文件/无 leader/无可压缩/写失败返回 -1。

### `ReplicatedWal::InMemoryLogSize`（第 934 行）

```cpp
auto ReplicatedWal::InMemoryLogSize() -> std::size_t
```

**作用**：返回本地副本（replicas_[0]）内存里保留的日志条数（压缩后应远小于 LogSize）；加锁读。
**输入**：无入参；内部加锁读。
**输出**：返回 replicas_[0] 内存日志条数。

### `ReplicatedWal::CompactedIndex`（第 940 行）

```cpp
auto ReplicatedWal::CompactedIndex() -> int
```

**作用**：返回本地副本内存日志的 base（已压缩前缀的最后下标）；加锁读，诊断用。
**输入**：无入参；内部加锁读。
**输出**：返回 replicas_[0] 的 base（已压缩前缀最后下标）。

### `ReplicatedWal::SendSnapshotTo`（第 945 行）

```cpp
auto ReplicatedWal::SendSnapshotTo(int follower) -> bool
```

**作用**：把当前快照通过 InstallSnapshot RPC 发给 follower：无 transport/下标非法返回 false，没有可发快照返回 true；回复 term 更高时更新本地 term 并落盘，成功后推进 match/next 与 last_ack_。
**输入**：follower 为目标副本下标。
**输出**：返回 true=发送成功或没有可发快照；false=无 transport/非法下标/RPC 失败。

### `ReplicatedWal::SetWalStorage`（第 978 行）

```cpp
void ReplicatedWal::SetWalStorage(WalStorage *wal_storage)
```

**作用**：挂上 WalStorage（借用指针，不拥有，须活过本对象）：先 reset 旧 writer，再新建 WalWriter 并 Start 组提交线程；nullptr 关闭持久化。析构时会先停 writer_，但底层文件仍由调用方关闭。
**输入**：wal_storage 为借用指针（可为 nullptr）。
**输出**：无返回值；非空时新建并启动 WalWriter 组提交线程。

### `ReplicatedWal::SetWalFile`（第 987 行）

```cpp
void ReplicatedWal::SetWalFile(WalFile *wal_file)
```

**作用**：兼容单文件实现：等价 SetWalStorage(wal_file)（WalFile 是 WalStorage 子类）。
**输入**：wal_file 为单文件后端（借用）。
**输出**：无返回值；等价 SetWalStorage(wal_file)。

### `ReplicatedWal::WalFsyncCount`（第 989 行）

```cpp
auto ReplicatedWal::WalFsyncCount() -> std::uint64_t
```

**作用**：返回组提交 writer 的 fsync 次数；没有 writer 时返回 0，加锁读。
**输入**：无入参；内部加锁读。
**输出**：返回 writer 的 fsync 次数（无 writer 为 0）。

### `ReplicatedWal::SnapshotPersistableLocked`（第 995 行）

```cpp
auto ReplicatedWal::SnapshotPersistableLocked(std::vector<WalEntry> *entries) -> int
```

**作用**：调用方持锁：收集 persisted_index_+1..commitIndex 之间尚未落盘的已提交条目追加到 entries，返回这批最后一个下标；没有可写的返回 -1。
**输入**：entries 为输出缓冲；调用方须持 latch_。
**输出**：返回这批最后一个下标；没有可写返回 -1。

### `ReplicatedWal::FlushCommitted`（第 1007 行）

```cpp
void ReplicatedWal::FlushCommitted()
```

**作用**：组提交落盘：在 wal_flush_mutex_ 下算“已提交未落盘”区间、锁外 AppendBatch 一次 fsync、成功后推进 persisted_index_；无 writer 直接返回，写失败计 persist_errors_ 且不推进。
**输入**：无入参；须已 SetWalStorage。
**输出**：无返回值；已提交未落盘条目落盘，失败计 persist_errors_。

### `ReplicatedWal::RestoreFrom`（第 1031 行）

```cpp
void ReplicatedWal::RestoreFrom(const std::vector<WalEntry> &entries)
```

**作用**：崩溃恢复：把给定 entries 作为完整日志装进所有副本（ResetToFull）、commit_index 置为末尾、persisted_index 同步、leader=-1 等待重新选举；不清 dedup_。
**输入**：entries 为完整日志。
**输出**：无返回值；所有副本日志被替换、commit 推到末尾、leader=-1。

### `ReplicatedWal::PersistErrors`（第 1045 行）

```cpp
auto ReplicatedWal::PersistErrors() -> int
```

**作用**：返回落盘失败次数（加锁读）；0=磁盘路径健康，>0 说明 fsync/write 出过错。
**输入**：无入参；内部加锁读。
**输出**：返回落盘失败次数。

### `ReplicatedWal::PersistedIndex`（第 1050 行）

```cpp
auto ReplicatedWal::PersistedIndex() -> int
```

**作用**：返回已落盘的最后一条日志下标（加锁读），恢复/诊断用。
**输入**：无入参；内部加锁读。
**输出**：返回已落盘最后一条日志下标。

### `ReplicatedWal::Append`（第 1055 行）

```cpp
auto ReplicatedWal::Append(const std::string &payload, lsn_t lsn) -> int
```

**作用**：同步模式（默认）追加一条 payload+lsn 并阻塞到多数派提交，返回日志下标，失败（无多数派/超时/无 leader）返回 -1；异步模式只入队并立即返回下标，持久性由 WaitCommittedLsn 观察。
**输入**：payload 为记录内容，lsn 为日志号（仅 legacy 测试路径调用）。
**输出**：返回日志下标；同步模式失败（无多数派/超时/无 leader）返回 -1，异步模式立即返回下标。

### `ReplicatedWal::AppendWithSeq`（第 1059 行）

```cpp
auto ReplicatedWal::AppendWithSeq(std::int64_t client_id, std::int64_t seq, const std::string &payload, lsn_t lsn) -> int
```

**作用**：带 (client_id,seq) 去重的幂等追加：重复提交直接返回第一次的日志下标且不写第二条；去重表在内存，重启后清空。
**输入**：client_id/seq 为去重键，payload 为记录内容，lsn 为日志号（仅 legacy 测试路径调用）。
**输出**：返回日志下标；重复请求返回首次下标，失败返回 -1。

### `ReplicatedWal::AppendInternal`（第 1064 行）

```cpp
auto ReplicatedWal::AppendInternal(const std::string &payload, lsn_t lsn, std::int64_t client_id, std::int64_t seq) -> int
```

**作用**：Append/AppendWithSeq 的共同实现：先去重表查重，必要时选举（TCP 模式在锁外走 RPC），锁内追加 WalEntry 后按 async_ 选择入队或循环复制直到提交/超时；返回下标或 -1。
**输入**：payload、lsn、client_id、seq（client_id/seq<0 表示不去重）。
**输出**：返回日志下标；失败（无多数派/超时/无 leader）返回 -1。

### `ReplicatedWal::KillReplica`（第 1169 行）

```cpp
void ReplicatedWal::KillReplica(int id)
```

**作用**：故障注入：把副本 id 标记为 dead、role 置 follower，若它是 leader 则清 leader_，并唤醒 worker；id 越界直接返回。
**输入**：id 为副本下标。
**输出**：无返回值；该副本标记 dead，若为 leader 则清 leader_。

### `ReplicatedWal::RestartReplica`（第 1183 行）

```cpp
void ReplicatedWal::RestartReplica(int id)
```

**作用**：故障注入：把副本 id 重新标记 alive（follower），唤醒 worker；不补日志，靠下一轮复制追赶。
**输入**：id 为副本下标。
**输出**：无返回值；该副本标记 alive（follower）。

### `ReplicatedWal::KillLeader`（第 1194 行）

```cpp
void ReplicatedWal::KillLeader()
```

**作用**：故障注入：把当前 leader 标记 dead 并清 leader_（无 leader 则只唤醒 worker），触发重新选举。
**输入**：无入参。
**输出**：无返回值；当前 leader 标记 dead 并清 leader_。
