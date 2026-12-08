# Raft 操作时序图 · 渲染版

> 每节一张 Mermaid 时序图，文档预览会直接把 ```mermaid 代码块渲染成 SVG。
> 内容由 [`时序图-Raft操作代码级.md`](时序图-Raft操作代码级.md) 抽取；箭头 = 代码函数/语句 + 行号，
> 逐条代码顺序与失败分支见原文每张图下面的编号列表。

## 图 1 · 客户端写（Propose，leader 侧完整路径）

```mermaid
sequenceDiagram
    autonumber
    participant C as Client/raftctl
    participant S as ReplicaServer(leader)
    participant Q as WalWriter
    participant IO as WalWriter::Loop
    participant W as WalStorage
    participant R as ReplicateOnce
    participant T as TcpTransport
    participant F as Follower ReplicaServer
    participant SM as StateMachine

    C->>S: Propose(payload,lsn) @1906
    S->>S: 锁内 role_==LEADER? log_.Append(entry) reply.index=LastIndex
    alt 不是 leader
        S-->>C: ProposeReply(success=false, leader_id)
    end
    S->>Q: wal_writer_->Append(entry) @75
    Q->>Q: Submit @63：queue_.push_back(task)； notify_one
    IO->>IO: Loop @165：cv.wait + 0.5ms 窗口 + batch.swap(queue_)
    IO->>W: AppendBatch(merged) @190-210
    W-->>IO: fsync 结果
    alt fsync 成功
        IO->>Q: task.ok=true, done=true； completion_cv.notify_all
        Q-->>S: Append 返回 true
    else fsync 失败
        IO->>Q: task.ok=false, done=true
        Q-->>S: false → persist_errors_++；reply.success=false 返回
    end
    S->>S: 锁内 persisted_index_=max(persisted_index_, reply.index)
    loop 截止 10s，每 1ms
        S->>R: ReplicateOnce() @1826
        R->>T: SendAppendEntries(peer) @2733
        T->>F: frame kAppendEntries（FillAppendEntries 分批）
        F->>F: Apply() @2143 → 落盘 → 更新 commit → ApplyCommitted
        F-->>T: kAppendReply(term, success, match, x_term/x_index/x_len)
        T-->>R: reply
        R->>S: 锁内 match/next 更新；AdvanceCommitLocked @1694
    end
    S->>SM: ApplyCommitted() @1104 → StateMachine::Apply @state_machine.h:44
    S-->>C: ProposeReply(success=true, index)
```

## 图 2 · follower 处理 AppendEntries（正常路径）

```mermaid
sequenceDiagram
    autonumber
    participant T as TcpTransport(leader)
    participant S as ReplicaServer(follower)
    participant HS as HardState
    participant W as WalWriter
    participant L as LogStore
    participant SM as StateMachine

    T->>S: Apply(request) @2143
    S->>S: apply_latch_（整条串行）
    S->>S: 锁内：term 检查；term 更高 → 先抬任期
    S->>HS: PersistHardStateLocked @2024 → HardState::Save @102
    S->>S: role_=FOLLOWER； leader_id_； ResetElectionDeadlineLocked
    S->>L: 检查 prev_log_index/term（LastIndex/TermAt）
    S->>L: 逐条：冲突 TruncateFrom(index)+Append；否则 Append
    S->>W: （锁外）RewindTo(truncated_at-1) / AppendBatch(to_persist) @79/100
    W-->>S: fsync 结果（失败 → persist_errors_++，reply.success=false）
    S->>S: 锁内 persisted_index_=LastIndex；commit=min(leader_commit,LastIndex)
    S->>SM: ApplyCommitted @1104 → Apply @44
    S-->>T: kAppendReply(term, success=true, match=LastIndex)
```

## 图 3 · leader 处理 AppendReply：成功与三种快速回退

```mermaid
sequenceDiagram
    autonumber
    participant T as TcpTransport
    participant R as ReplicateOnce
    participant S as ReplicaServer(leader)
    participant L as LogStore

    T-->>R: SendAppendEntries 返回 reply
    R->>S: 锁内：reply.term > current_term_?
    alt term 更高
        S->>S: current_term_=reply.term； voted_for_=-1； role=FOLLOWER； PersistHardStateLocked
    else term 相同
        S->>S: last_ack_[peer]=now
        alt reply.success
            S->>S: match=max(match,reply.match)； next=match+1
        else x_len>0 && x_term==0
            S->>S: next=max(1, x_len)
        else x_term!=0
            R->>L: TermAt(i) 从 LastIndex 往回找 x_term
            S->>S: next=last_of_x_term+1 或 x_index
        else 其他
            S->>S: next=max(1,next-1)
        end
    end
    R->>S: AdvanceCommitLocked @1694（多数派中位数，只提交当前任期）
    S->>S: 若 next<=BaseIndex 且 base>0 → need_snapshot（见 §8）
```

## 图 4 · 选举（ReplicaServer：两阶段 PreVote → 正式选举）

```mermaid
sequenceDiagram
    autonumber
    participant RL as RaftLoop
    participant S as ReplicaServer(candidate)
    participant T as TcpTransport
    participant P as Peer ReplicaServer
    participant HS as HardState

    RL->>S: 每 10ms 检查 @1704；now>=election_deadline
    S->>S: StartElection @1747：prevote_term=current_term_+1；重置选举超时
    S->>T: RequestVote(pre_vote=true, term=prevote_term) @2641
    T->>P: frame kRequestVote
    P->>P: Vote @2035 pre_vote 分支：不抬任期/不落盘/不记票，只比日志新旧
    P-->>T: kRequestVoteReply(granted, term)
    T-->>S: reply
    alt 预投票 < quorum
        S->>S: role=FOLLOWER；ResetElectionDeadline（term 保持不变）
    else 预投票 >= quorum
        S->>S: role=CANDIDATE； ++current_term_； voted_for_=id_
        S->>HS: PersistHardStateLocked @2024 → Save(term,vote) @102
        S->>S: ResetElectionDeadlineLocked @1667（随机 + id*47 偏移）
        S->>T: RequestVote(pre_vote=false) @2641
        T->>P: frame kRequestVote
        P->>P: Vote 正式分支：term 比较 / 日志新旧 / voted_for；落盘成功才 granted
        P-->>T: kRequestVoteReply(granted)
        T-->>S: reply
        S->>S: votes>=quorum → role=LEADER； next/match 初始化； last_ack 宽限
        S->>T: ReplicateOnce @1826（首轮心跳）
    end
```

## 图 5 · PreVote（ReplicatedWal / Vote 分支的真实用法）

```mermaid
sequenceDiagram
    autonumber
    participant RW as ReplicatedWal::ElectLeaderOverRpc
    participant T as TcpTransport
    participant P as Peer ReplicaServer
    participant HS as HardState

    RW->>RW: 读 local.term+1 / last_index / last_term
    RW->>T: RequestVote(pre_vote=true) @replicated_wal.cpp:183-190
    T->>P: frame kRequestVote
    P->>P: Vote @2035 pre_vote 分支：不抬任期、不落盘、不记票
    P-->>T: granted（只比日志新旧）
    T-->>RW: reply
    RW->>RW: grants>=Quorum？否 → reset_deadline + return -1
    RW->>RW: 正式：current_term=term； voted_for=local
    RW->>HS: HardState::Save @102
    RW->>T: RequestVote(pre_vote=false)
```

## 图 6 · 心跳与 CheckQuorum

```mermaid
sequenceDiagram
    autonumber
    participant RL as RaftLoop
    participant S as ReplicaServer
    participant T as TcpTransport
    participant P as Peer

    RL->>S: 每 10ms @1704
    alt role_==LEADER
        S->>S: 统计 last_ack_ 在 election_timeout 内的 peer
        S->>S: within_grace = now-leader_since < 3*election_timeout
        alt !within_grace && acks<quorum
            S->>S: role=FOLLOWER； leader_id=-1； ResetElectionDeadline
        else now-last_round >= heartbeat_ms
            S->>S: replicate=true
            S->>T: ReplicateOnce @1826
            T->>P: AppendEntries（可能为空心跳）
            P-->>T: kAppendReply（更新 last_ack_）
        end
    else 非 leader
        S->>S: now>=election_deadline → StartElection @1747
    end
```

## 图 7 · 客户端读（Query / 严格 ReadIndex；lease 可选）

```mermaid
sequenceDiagram
    autonumber
    participant C as Client/raftctl
    participant S as ReplicaServer(leader)
    participant SM as StateMachine
    participant L as LogStore

    C->>S: Query(key) @1971
    S->>S: 锁内：term 处理；role_==LEADER?；最近 2*election_timeout 多数派?
    alt 不是 leader / 没多数派 / 没状态机
        S-->>C: QueryReply(success=false, leader_id)
    end
    S->>S: read_index = commit_index_
    loop 最多 2s，每 1ms
        S->>S: LastApplied() >= read_index?
    end
    S->>SM: state_machine_latch_ → Query(key) @state_machine.h:233
    S-->>C: QueryReply(success=true, found, value)
```

## 图 8 · 生成快照（TakeSnapshot）

```mermaid
sequenceDiagram
    autonumber
    participant Caller as daemon 快照线程 / LoadSnapshotForSend
    participant S as ReplicaServer
    participant SM as StateMachine
    participant SS as SnapshotStore
    participant L as LogStore
    participant W as WalWriter
    participant WS as WalStorage

    Caller->>S: TakeSnapshot() @1131
    S->>S: state_machine_latch_；up_to=last_applied_；幂等检查
    S->>SS: LatestIndex() @296
    S->>SM: Serialize(&state) @47
    S->>SS: Save(up_to,term,state) @116（tmp→fsync→rename→保留2代）
    SS-->>S: ok
    S->>S: snapshot_index_/snapshot_bytes_/snapshots_total_
    S->>L: log_.CompactTo(up_to)
    S->>W: CompactWal(up_to) @1086 → TruncateStorage @143
    W->>WS: TruncateBefore(up_to) @wal_log.cpp:624（unlink 整段）
```

## 图 9 · 分块安装快照（落后 follower 追平）

```mermaid
sequenceDiagram
    autonumber
    participant LS as Leader ReplicaServer
    participant SS as SnapshotStore
    participant T as TcpTransport
    participant FS as Follower ReplicaServer
    participant FSS as Follower SnapshotStore
    participant SM as Follower StateMachine
    participant W as Follower WalWriter

    LS->>LS: ReplicateOnce @1826：next_index<=BaseIndex → need_snapshot
    LS->>SS: LoadSnapshotForSend @1184 → Load @283
    loop 每轮 budget 块（默认 8 × 64KiB）
        LS->>T: SendSnapshotToPeer @1199（offset+chunk_crc）
        T->>FS: InstallSnapshotChunk @tcp_transport:2608
        FS->>FS: 阶段1：latch_ 校验 term/幂等/范围/CRC
        FS->>FS: 阶段2：stage_latch_ 写 incoming-<last>.part
        FS-->>T: kInstallSnapshotChunkReply(success,installed,next_offset)
        T-->>LS: reply
    end
    T->>FS: 最后一块
    FS->>FSS: Save(last_index,last_term,state) @116
    FS->>SM: Restore(state) @50
    FS->>FS: 锁内 LogStore::ResetToBase；commit=persisted=last_applied=last_index
    FS->>W: ResetAtBase(last_index,{}) @123 → WalStorage::Reset @wal_log.cpp:606
    FS-->>T: installed=true
    T-->>LS: reply
    LS->>LS: match_index=last_index； next=last_index+1
```

## 图 10 · 启动恢复（daemon main → RecoverFromWal）

```mermaid
sequenceDiagram
    autonumber
    participant M as replicationd main
    participant V as startup/config
    participant SS as SnapshotStore
    participant SM as StateMachine
    participant HS as HardState
    participant S as ReplicaServer
    participant W as WalStorage
    participant WW as WalWriter
    participant L as LogStore

    M->>V: LoadFromFile + ValidateConfig @startup.cpp:75
    M->>M: --check-config 分支（只校验退出）
    M->>M: Logger::Configure + signal @45
    M->>SS: 创建 SnapshotStore（CleanupBroken）
    M->>SM: 创建 StateMachine（--state-machine）
    M->>W: 打开 WalStorage（WalLog@117 / WalFile@78）
    M->>S: SetWalStorage @1076
    S->>SS: LatestIndex @296 → Load @283
    S->>SM: Restore @50
    S->>S: 校验 base_index >= wal_storage_->BaseIndex()
    S->>W: SetBaseIndex(base)；Recover(tail) @wal_log.cpp:481 / wal_file.cpp:201
    S->>L: ResetToBase(base,term)；Append(tail)
    S->>S: persisted=base+tail； commit=base； last_applied=base
    S->>WW: Start() @32
    M->>HS: Load @74 → LoadHardState
    M->>S: SetClusterPorts/SetTransport；Start；StartRaft
    M->>S: SetMetrics； HTTP； 快照线程
```

## 图 11 · 组提交内部（WalWriter 线程视角）

```mermaid
sequenceDiagram
    autonumber
    participant C as 调用方(Apply/Propose/Reset/GC)
    participant W as WalWriter
    participant IO as Loop(IO线程)
    participant WS as WalStorage

    C->>W: Append/AppendBatch @75/79 → Submit @63
    W->>W: queue_.push_back(task)； cv_.notify_one
    W->>W: completion_cv_.wait(task->done)
    IO->>IO: cv_.wait(!queue_.empty || stop)
    IO->>IO: cv_.wait_for(500us 窗口)
    IO->>IO: batch.swap(queue_)
    alt 批内没有 rewind/reset/truncate
        IO->>WS: AppendBatch(merged) @190-210
        IO->>W: 全部 task.ok=结果； done=true； notify_all
    else 有截断类任务
        loop 按队列入队顺序
            IO->>WS: Reset / TruncateBefore / RewindTo / AppendBatch
            IO->>W: task.ok/error 更新（失败向后传播）
        end
        IO->>W: done=true； notify_all
    end
    W-->>C: Submit 返回 task.ok
```

## 图 12 · WAL 整段回收（CompactWal 链）

```mermaid
sequenceDiagram
    autonumber
    participant S as ReplicaServer
    participant W as WalWriter
    participant IO as Loop
    participant WL as WalLog
    participant FS as 文件系统

    S->>S: CompactWal(upto) @1086
    S->>W: TruncateStorage(upto) @143
    W->>W: Submit(task{truncate,base=upto,idx=upto})
    IO->>IO: 串行分支：SetBaseIndex(upto) + TruncateBefore(upto)
    IO->>WL: TruncateBefore @624
    WL->>WL: base_index=max(base,upto)
    loop 非活动段且 end<=upto
        WL->>FS: unlink(段文件)
        WL->>WL: total_records_/tracked_bytes_ 调整
    end
    WL->>FS: 写 CURRENT（tmp+fsync+rename+目录fsync）
    IO->>W: task.done
    W-->>S: ok
    S->>S: wal_base_index_=max(...)； wal_compactions_total_.Inc()
```

## 图 13 · SIGTERM 优雅停机

```mermaid
sequenceDiagram
    autonumber
    participant OS as 信号
    participant M as replicationd main
    participant ST as 快照线程
    participant S as ReplicaServer
    participant WW as WalWriter
    participant IO as Loop

    OS->>M: SIGTERM → HandleStopSignal @45 (g_stop_requested=1)
    M->>M: 主循环 StopRequested() → shutdown("signal") @443
    M->>ST: stop_snapshot @434：snapshot_stop=true； join
    M->>S: server.Shutdown() @1669
    S->>S: StopRaft() @1662（不再选举/心跳）
    S->>S: Stop() @933（关监听、join worker）
    S->>WW: wal_writer_->Stop() @48
    WW->>IO: stop_=true； cv_.notify_all
    IO->>IO: 处理完剩余队列 → break
    M->>M: Logger Event("shutdown_complete")； return 0
```
