# Raft 操作时序图（代码级箭头）

> 只想看渲染效果：打开 [`时序图-Raft操作代码级-渲染版.md`](时序图-Raft操作代码级-渲染版.md)，
> 文档预览会把 13 张图直接渲染成 SVG（本文件同样可渲染，只是中间夹着说明文字）。

> 每张图的**箭头不是抽象步骤，而是代码里的函数/语句**：箭头标签 = `函数名 @行号`（或关键语句），
> 图下面是**逐条代码顺序**（编号与图内 `autonumber` 对应），失败分支单独列。
> 行号以当前仓库为准，函数名是稳定锚点。
>
> 如果编辑器不渲染 Mermaid，直接看每张图下面的“代码级顺序”列表——信息量相同。
>
> 参与者的缩写：`RS`=ReplicaServer、`TT`=TcpTransport、`WW`=WalWriter、`WS`=WalStorage、
> `WL`=WalLog、`WF`=WalFile、`LS`=LogStore、`SM`=StateMachine、`SS`=SnapshotStore、
> `HS`=HardState、`SF`=SnapshotFile、`MR`=MetricsRegistry。

---

## 0. 先给一张“总表”：Raft 操作 → 入口函数 → 涉及文件

| 操作 | 入口（文件:函数@行） | 向下/向外调用的文件 |
|---|---|---|
| 客户端写 | `tcp_transport: ReplicaServer::Propose@1906` | WalWriter、WalStorage、TcpTransport、StateMachine |
| follower 收日志 | `tcp_transport: ReplicaServer::Apply@2143` | WalWriter、LogStore、StateMachine、HardState |
| leader 处理回复/回退 | `tcp_transport: ReplicateOnce@1826` + `AdvanceCommitLocked@1694` | TcpTransport、LogStore |
| 选举 | `tcp_transport: StartElection@1747`、`Vote@2035` | HardState、TcpTransport |
| 心跳/CheckQuorum | `tcp_transport: RaftLoop@1704` | ReplicateOnce、TcpTransport |
| 客户端读 | `tcp_transport: ReplicaServer::Query@1971` | StateMachine |
| 生成快照 | `tcp_transport: TakeSnapshot@1131` | StateMachine、SnapshotStore、LogStore、WalWriter |
| 安装快照 | `tcp_transport: SendSnapshotToPeer@1199` / `InstallSnapshotChunk@1313` | SnapshotStore、StateMachine、WalWriter |
| 启动恢复 | `tools/replicationd: main` → `RecoverFromWal@983` | SnapshotStore、StateMachine、WalStorage、HardState |
| 组提交 | `wal_writer: WalWriter::Loop@165` | WalStorage |
| WAL 回收 | `tcp_transport: CompactWal@1086` → `WalWriter::TruncateStorage@143` | WalStorage（WalLog::TruncateBefore@624） |
| 优雅停机 | `tools/replicationd: main` → `ReplicaServer::Shutdown@1669` | StopRaft/Stop/WalWriter::Stop |

---

## 1. 客户端写（Propose，leader 侧完整路径）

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

**代码级顺序（编号对应上图）：**

1. `ServeConnection@2293` 解码 `kPropose` → `Propose(payload,lsn) @1906`；
2. 锁内：`role_ != LEADER` 则 `append_rejects_total_.Inc()` 并返回（带 `leader_id`）；
3. 锁内：`log_.Append(entry)`；`reply.index = log_.LastIndex()`；
4. 锁外：`wal_writer_->Append(entry) @75`；
5. `WalWriter::Submit @63`：入队 + `notify_one`，随后在 `completion_cv_` 等 `task->done`；
6. `WalWriter::Loop @165`：`cv_.wait` → 0.5ms 合并窗口 → `batch.swap(queue_)`；
7. 普通批次：合并 entries → `file_->AppendBatch(merged) @190-210`；
8. `WalStorage::AppendBatch`：`WalLog::AppendBatch@459`（懒切段+整批 buffer，段内一次 fsync）或 `WalFile::AppendBatch@144`（一次 write+fsync）；
9. 成功：`task.done=true` + `completion_cv_.notify_all`；失败：整批 `ok=false`，上层 `persist_errors_++`；
10. 锁内：`persisted_index_ = max(persisted_index_, reply.index)`；
11. 10s 循环：`ReplicateOnce @1826` → `FillAppendEntries` → `TcpTransport::SendAppendEntries@2733`；
12. 对端 `ReplicaServer::Apply@2143`：`apply_latch_` 串行 → term/prev 检查 → 冲突截断 → 锁外 `WalWriter` 落盘 → commit → `ApplyCommitted@1104`；
13. 对端回 `kAppendReply`；leader 锁内：`reply.success` → `match=max; next=match+1`（或快速回退，见 §3）；`AdvanceCommitLocked @1694`；
14. leader 发现 `commit_index_ >= reply.index` → 退出循环；
15. `ApplyCommitted @1104`：`state_machine_latch_` → 取 `last_applied_+1..commit` → 锁外逐条 `StateMachine::Apply@44` → 推进 `last_applied_`；
16. 回 `kProposeReply`（`success/index/term/leader_id`）。

**失败分支**：非 leader（步骤 2）；fsync 失败（步骤 8→9）；10s 内没提交（返回 `success=false` + leader 提示，
客户端重试）；`ApplyCommitted` 不改变 reply 结果（提交后必应用，失败只影响状态机）。

---

## 2. follower 处理 AppendEntries（正常路径）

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

**代码级顺序：**

1. `TcpTransport::SendAppendEntries @2733` 发帧 → 对端 `ServeConnection@2293` → `Apply@2143`；
2. `apply_latch_`：整条请求串行（follower 只有一个 leader）；
3. 锁内：`request.term < current_term_` 拒绝；`>` 则先抬任期；
4. `PersistHardStateLocked @2024` → `HardState::Save@102`（失败直接返回，不处理日志）；
5. `role_=FOLLOWER`、`leader_id_=request.leader_id`、`ResetElectionDeadlineLocked@1667`；
6. `request.prev_log_index > LastIndex` → 回 `x_len=LastIndex+1`；
7. `prev_log_index >= BaseIndex && TermAt(prev) != prev_term` → 回 `x_term/x_index`（快速回退，见 §3）；
8. 逐条：`index <= BaseIndex` 跳过；已存在但 term 不同 → `log_.TruncateFrom(index)` + `Append`；
   不存在 → `Append`（`truncated_at` 记冲突点）；
9. `to_persist` 起点 = `max({truncated_at ? truncated_at : persisted_index_+1, BaseIndex+1})`；
10. 锁外：有冲突先 `wal_writer_->RewindTo(truncated_at-1)@100`，再 `AppendBatch(to_persist)@79`；
11. 失败：`persist_errors_++`、`reply.success=false`、返回；
12. 锁内：`persisted_index_=LastIndex()`；`commit_index_=min(leader_commit,LastIndex())`；
13. `ApplyCommitted@1104`：`StateMachine::Apply@44`（锁外 apply，锁内推进 `last_applied_`）；
14. 回 `kAppendReply(success=true, match=LastIndex())`。

---

## 3. leader 处理 AppendReply：成功与三种快速回退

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

**代码级顺序：**

1. `ReplicateOnce@1826` 锁内组包（`FillAppendEntries`），锁外 `SendAppendEntries@2733`；
2. 发送失败（transport false）→ `continue`（当丢包，下轮重试）；
3. 收到 reply，锁内：
   1. `reply.term > current_term_` → 退位 + `PersistHardStateLocked@2024` + 返回；
   2. `last_ack_[peer] = now`；
   3. `success`：`match_index_[peer]=max(...)`、`next_index_[peer]=match+1`；
   4. `x_len > 0 && x_term == 0`：`next = x_len`（follower 太短）；
   5. `x_term != 0`：从 `LogIndex` 往 `BaseIndex` 找该 term 的最后一条，`next=last_of_x_term+1`，
      找不到用 `x_index`；
   6. 其余：`next = max(1, next-1)`；
4. 循环外（或每轮）`AdvanceCommitLocked@1694`：`MajorityIndexLocked` 取 match 中位数，
   从 candidate 往 commit 找 `TermAt(index)==current_term_`；
5. 如果该 peer 的 `next_index_ <= log_.BaseIndex()` 且 `BaseIndex>0` 且有 `snapshot_store_`：
   本轮加入 `need_snapshot`，转 §8。

> 注：A13 之后，组包用 `FillAppendEntries` 按 `kMaxEntriesPerRequest(4096)` 和 8MiB−256KiB 预算切窗，
> 每轮只发一窗，follower 追平后下一轮继续。

---

## 4. 选举（ReplicaServer：两阶段 PreVote → 正式选举）

> 2026-11 修复后：`StartElection@1747` 先跑 **PreVote 轮次**（`pre_vote=true`，不抬任期、不落盘、
> 不记票），拿到多数派才进入正式选举。`Vote@2035` 的 `pre_vote` 分支负责回答预投票。
> 回归：`PreVoteTest.FailedPreVoteDoesNotBumpTerm` / `PreVoteTest.PreVoteRoundPrecedesRealVote`。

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

**代码级顺序：**

1. `RaftLoop@1704`：非 leader 且 `now >= election_deadline_` → `StartElection@1747`；
2. 锁内：`role_==LEADER` 直接返回；`prevote_term = current_term_ + 1`（只是“想抬到”的任期）；
   记 `last_index/last_term`；`ResetElectionDeadlineLocked@1667`；
3. **PreVote 轮**：对每个 peer 串行 `TcpTransport::RequestVote@2641`，`pre_vote=true`、
   `request.term=prevote_term`；
4. 对端 `Vote@2035` 的 pre_vote 分支：`reply.term=current_term_`；
   `request.term < current_term_` 直接拒绝；否则只按日志新旧给 `granted`，**不写盘、不记票**；
5. 预投票失败分支：
   - `reply.term >= prevote_term`：对端任期不低于“想抬到”的任期 → 若更高则对齐
     `current_term_`、`voted_for_=-1` 并落盘，退位、重置超时、返回；
   - `prevotes < quorum`：退位、重置超时、**term 不变**（核心收益）；
6. 预投票通过：`elections_total_.Inc()`；锁内 `role_=CANDIDATE`、`++current_term_`、
   `voted_for_=id_`；
7. `PersistHardStateLocked@2024`（失败则回退 FOLLOWER 并重置超时）；
8. **正式投票轮**：对每个 peer 发 `pre_vote=false`、`term=current_term_` 的 `RequestVote`；
   对端正式分支：term 比较 → 日志新旧 → `voted_for_` 冲突检查 → 先落盘再 `granted=true`；
9. `votes >= n/2+1` → 锁内 `role_=LEADER`、`leader_id_=id_`、`leader_since_`、
   `next_index_=LastIndex+1`、`match_index_=0`、`last_ack_` 宽限起点；
10. `ReplicateOnce@1826` 立即发首轮心跳。

**失败/分支**：预投票不够 → 不抬 term；对端任期更高 → 对齐并退位；正式票不够 → 退位重置超时；
拉票 RPC 失败 → 当丢包跳过（还能靠其余 peer 凑多数派）。

---

## 5. PreVote（ReplicatedWal / Vote 分支的真实用法）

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

**代码级顺序：**

1. `ReplicatedWal::ElectLeaderOverRpc@147`：锁内取 `term=current_term+1/last_index/last_term`；
2. `pre_vote_` 为真：逐个 peer 发 `pre_vote=true` 的 `RequestVote`；
3. 对端 `Vote@2035` 的 pre_vote 分支：`reply.term=current_term_`；
   `request.term < current_term_` 直接回；否则只按日志新旧给 `granted`，**不写盘、不记票**；
4. 若 `grants < Quorum()`：`reset_deadline()` 并返回 -1（不抬任期，不打断现有 leader）；
5. 预投票通过后：锁内 `current_term=term`、`voted_for=self`；
6. `hard_state_->Save(term, self)`；
7. 再发 `pre_vote=false` 的正式投票，后续同 §4 的计票/当选。

---

## 6. 心跳与 CheckQuorum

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

**代码级顺序：**

1. `RaftLoop@1704` 每 10ms 醒来（`sleep_for(10ms)`）；
2. leader 分支：遍历 `cluster_ports_`，`now - last_ack_[peer] <= election_timeout_ms_` 计 `acks`；
3. `within_grace = (now - leader_since_) < 3*election_timeout_ms_`；
4. `!within_grace && acks < quorum` → 主动退位（`role_=FOLLOWER; leader_id_=-1; ResetElectionDeadlineLocked`）；
5. 否则 `now - last_round_ >= heartbeat_ms_` → `replicate=true` → 锁外 `ReplicateOnce@1826`；
6. `ReplicateOnce` 组包发送；对端 `Apply` 回 `kAppendReply`；leader 收回复更新 `last_ack_`；
7. 非 leader 分支：`now >= election_deadline_` → `StartElection@1747`。

> 设计要点：宽限期取 3× 选举超时，是为了覆盖“首轮复制被死节点 RPC 超时拖住”的时间；
> `last_ack_` 在 `reply.success=false` 时也会更新（只要 transport 成功），用于“是否还能联系上多数派”。

---

## 7. 客户端读（Query / 简化 ReadIndex）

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

**代码级顺序：**

1. `ServeConnection@2293` 解码 `kQuery` → `Query@1971`；
2. 锁内：`reply.term/leader_id`；`request.term > current_term_` 先抬任期；
3. 锁内检查：`role_ != LEADER || state_machine_ == nullptr` → 返回失败；
4. 锁内：`cluster_ports_` 非空时，统计 `last_ack_` 在 `2*election_timeout` 内的 peer，
   不够多数派 → 返回失败（宁可失败不返回旧值）；
5. `read_index = commit_index_`（锁内）；
6. 锁外轮询 `LastApplied()`（1ms 间隔，最多 2s），直到 `>= read_index`；超时 → 返回失败；
7. `state_machine_latch_` 下 `StateMachine::Query@233`（`KvStateMachine` 返回 found/value）；
8. 回 `kQueryReply(success=true, found, value)`。

> 现状是**严格 ReadIndex**：读时刻向多数派发一轮空 AppendEntries 确认 leadership；旧 leader 分区时读失败。lease 是可选快路径（`--lease-read`，默认关闭，依赖有界时钟漂移）。
> 严格线性一致性需要补那一轮（见深水区题库 A12）。

---

## 8. 生成快照（TakeSnapshot）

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

**代码级顺序：**

1. `TakeSnapshot@1131`：没挂 `state_machine_`/`snapshot_store_` → -1；
2. `state_machine_latch_`（与 `ApplyCommitted` 互斥）；
3. 锁内：`up_to=last_applied_`；`<=0` 返回 0；`<=snapshot_store_->LatestIndex()@296` 幂等返回；
   `term = (up_to==BaseIndex) ? 0 : TermAt(up_to)`；
4. `StateMachine::Serialize@47`（失败 `persist_errors_++`，返回 -1）；
5. `SnapshotStore::Save@116`：`snap-<up_to>.tmp` → `state.bin` fsync → `MANIFEST` fsync →
   目录 fsync → rename → 父目录 fsync → `CleanupOlderThan(Scan())`；
6. 更新 `snapshot_index_/snapshot_bytes_`，`snapshots_total_.Inc()`；
7. 锁内 `log_.CompactTo(up_to)`（否则 leader 永远走 AppendEntries，不触发快照安装）；
8. `CompactWal(up_to)@1086`：`wal_writer_->TruncateStorage(up_to)@143` →
   队列任务 → `WalStorage::TruncateBefore@wal_log.cpp:624`（删 `end<=up_to` 的非活动段，
   `base_index=max(base,up_to)`，写 manifest）。

---

## 9. 分块安装快照（落后 follower 追平）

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

**代码级顺序：**

1. `ReplicateOnce@1826` 组包时：`log_.BaseIndex() > 0 && next_index_[peer] <= BaseIndex && snapshot_store_`
   → 放入 `need_snapshot`，跳过普通 AppendEntries；
2. `SendSnapshotToPeer@1199`：先查失败节流（500ms），`LoadSnapshotForSend@1184`（没快照先 `TakeSnapshot`）→
   `SnapshotStore::Load@283`；
3. 换代归零：`snapshot_send_index_[peer] != index` → `snapshot_offset_=0`；
4. 循环：64KiB 切片 + `chunk_crc` → `TcpTransport::InstallSnapshotChunk@2608`；
5. follower `InstallSnapshotChunk@1313` 阶段 1（`latch_`）：term 检查 → 幂等（`last_index<=LastIndex`）→
   范围检查 → `Crc32(data)==chunk_crc`；
6. 阶段 2（`snapshot_stage_latch_`）：新 index 建 `.part` → `request.offset != staged` 就回 `next_offset` →
   按偏移追加写 → `snapshot_stage_bytes_ += data.size()`；未收满则回 `success=true,installed=false`；
7. leader：预算用完 → 记 `snapshot_offset_` 返回（下轮续传）；网络失败 → 记失败时间节流；
8. 最后一块：follower 读回整份 state → `SnapshotStore::Save@116`（失败让 leader 从头重传）；
9. 停写窗口：`apply_latch_` → 再查 `last_index<=LastIndex`（安装期间被正常复制追上则幂等收尾）→
   `state_machine_latch_` → `StateMachine::Restore@50`；
10. 锁内：`LogStore::ResetToBase(last_index,last_term)`；`commit=persisted=last_applied=last_index`；
    `wal_base=snapshot_index=last_index`；
11. `wal_writer_->ResetAtBase(last_index,{})@123` → reset 任务 → `WalStorage::Reset@wal_log.cpp:606`
    （新段从 `last_index+1` 开始）；
12. 回 `installed=true`；leader 更新 `match_index=index, next=index+1`，并清 offset。

---

## 10. 启动恢复（daemon main → RecoverFromWal）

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

**代码级顺序：**

1. 第一遍 argv 找 `--config` → `ReplicaConfig::LoadFromFile@config.cpp:57`；第二遍解析命令行覆盖；
2. `--peers` 解析（`id:port` / `id:host:port`）；`--import-v1-snapshot` 分支（离线迁移，写完退出）；
3. `ValidateConfig@startup.cpp:75`（目录可写探测 `ProbeWritableDirectory@39`）；`--check-config` 结束；
4. `Logger::Configure`；`std::signal(SIGINT/SIGTERM, HandleStopSignal@45)`；
5. 创建 `SnapshotStore`（`CleanupBroken@329`）+ `StateMachine`；
6. 打开 `WalStorage`（`WalLog::Open@wal_log.cpp:117`：扫描目录/建段/写 manifest）；
7. `server.SetWalStorage@1076`（同时创建 `WalWriter`）；
8. `RecoverFromWal@983`：
   1. v2：`SnapshotStore::LatestIndex@296 > 0` → `Load@283`（`ReadGeneration@192` 校验）→
      `state_machine_latch_` → `StateMachine::Restore@50`；
   2. v1：`SnapshotFile::Read` → 校验 `entries.size()==last_index` → 前缀重放补状态；
   3. guard：`base_index < wal_storage_->BaseIndex()` → 拒绝启动；
   4. `SetBaseIndex(base)` → `Recover(tail)`（WalLog@481 跳过 `<=base`；WalFile@201 全量）；
   5. 锁内：`LogStore::ResetToBase(base,term)` + `Append(tail)`；`persisted=base+tail`；
      `commit=base`；`last_applied=base`；
   6. `wal_writer_->Start@32`（恢复完成后才启动组提交线程）；
9. `HardState::Load@74` → `LoadHardState@1063`（覆盖 `current_term/voted_for`）；
10. `SetClusterPorts/SetTransport/SetBindAddress/超时`；
11. `server.Start@900` → 对称模式 `StartRaft@1634`；
12. `SetMetrics@1538` → HTTP 启动 → 快照线程 @414；
13. 主循环（信号/idle）→ §12 停机。

---

## 11. 组提交内部（WalWriter 线程视角）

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

**代码级顺序：**

1. `Append@75/AppendBatch@79` → 构造 `Task` → `Submit@63`；
2. `Submit`：锁内 `queue_.push_back`，`cv_.notify_one`，然后在 `completion_cv_` 上等 `task->done`；
3. `Loop@165`：`cv_.wait` 等“有任务”；再 `cv_.wait_for(500us)` 等合并窗口；`batch.swap(queue_)`；
4. 检查批内是否有 `rewind/reset/truncate`：
   - 没有：合并所有 entries → `file_->AppendBatch(merged)`（一次 write+fsync）→ 所有 task 共享结果；
   - 有：按入队顺序逐个执行 `SetBaseIndex+Reset` / `TruncateBefore` / `RewindTo` / `AppendBatch`，
     失败向后续 task 传播；
5. 锁内：所有 task `done=true` → `completion_cv_.notify_all`；
6. 调用方 `Submit` 返回 `task->ok`；失败时上层 `persist_errors_++` 且不 ACK。

---

## 12. WAL 整段回收（CompactWal 链）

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

**代码级顺序：**

1. `CompactWal(upto)@1086`（`TakeSnapshot` 成功后才调用）；
2. `WalWriter::TruncateStorage(upto)@143`：构造 `truncate=true, truncate_index=upto, base_index=upto` 的任务；
3. `Submit` 入队；`Loop@165` 发现含截断 → 串行分支；
4. 先 `file_->SetBaseIndex(base_index)`（把“已进快照”的边界前移）；
5. `file_->TruncateBefore(upto)` → `WalLog::TruncateBefore@624`：
   - `base_index_=max(base_index_, upto)`；
   - 遍历段：非活动且 `end_index<=upto` → `unlink` + 扣 `tracked_bytes_/total_records_`；
   - 活动段永远保留；
6. `SaveManifest@172`：tmp → fsync → rename → 目录 fsync；
7. task 完成 → `CompactWal` 更新 `wal_base_index_` 与 `wal_compactions_total_`。

---

## 13. SIGTERM 优雅停机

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

**代码级顺序：**

1. `std::signal(SIGTERM, HandleStopSignal)`（`replicationd.cpp:45`）：handler 只置
   `volatile sig_atomic_t g_stop_requested=1`；
2. 主循环 `StopRequested()` 为真 → `shutdown("signal")@443`；
3. `stop_snapshot@434`：`snapshot_stop=true`，`join` 快照线程；
4. `server.Shutdown()@1669`：
   1. `StopRaft()@1662`：`raft_stop_=true`，join RaftLoop；
   2. `Stop()@933`：`stop_=true`，join accept 线程 → `listen_socket_.Reset()` → shutdown/join 所有 worker；
   3. `wal_writer_->Stop()@48`：`stop_=true` + notify，IO 线程处理完队列后退出并 join；
5. `Logger::Event("shutdown_complete")` → `return 0`。

> 顺序的意义：先停掉“会产生新写入”的线程（Raft/快照），再关连接，最后排空 writer；
> 已 ACK 的写入一定已经 fsync，所以 SIGTERM 后退出码 0 且不丢数据（P4 演练验证）。

---

## 14. 附：一次写里所有 fsync 点

| 顺序 | 位置 | 代码 | 作用 |
|---|---|---|---|
| 1 | leader WAL | `WalLog::AppendBatch@418` 每记录 `fflush+SyncFile`（`WalFile::AppendBatch@144` 一次批次 fsync） | 日志落盘 |
| 2 | follower WAL | `ReplicaServer::Apply` 锁外 `wal_writer_->AppendBatch` | follower 先落盘再 ACK |
| 3 | hard state | `HardState::Save@102`（投票/抬任期前） | 选举安全 |
| 4 | manifest | `WalLog::SaveManifest@172`（Open/Rotate/Reset/GC） | 段列表/GC 边界 |
| 5 | 快照 | `SnapshotStore::Save@116`（state.bin/MANIFEST/目录） | 快照原子发布 |
| 6 | v1 快照 | `SnapshotFile::Write@98` | 兼容路径 |

---

## 15. 附：时序图与代码的“对账”方法

1. 任意一张图，从**入口函数行号**跳到源码；
2. 顺箭头找到下一个函数，确认它确实在该函数体里被调用（不是文档臆想）；
3. 检查“失败分支”是否在源码里有对应 `if/return`；
4. 如果代码改了，优先改箭头上的**函数名**，行号可最后同步；
5. 想加新图：从入口函数开始，只画“跨函数/跨线程/跨进程”的箭头，函数内部的语句写进下面的顺序列表。
