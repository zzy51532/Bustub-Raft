# 面试讲解稿 · Raft 操作时序图（13 张图，每张 3–5 分钟）

> 配套文件：[时序图-Raft操作代码级.md](时序图-Raft操作代码级.md)
> 用法：每节是一段**可以直接照着讲的口述稿**，括号里是节奏提示，不是要念出来的内容。
> 时间标注：**3 分钟版**=只讲主线 + 一个设计点；**5 分钟版**=补失败分支 + 主动抛一个权衡。

## 使用说明（先看这段）

1. **不要背箭头**。面试官要听的是「为什么是这个顺序」，不是「第 7 步调了什么函数」。
2. 每张图都按同一个骨架讲：**入口 → 关键顺序 → 为什么不能换 → 失败时怎么办**。
3. 讲之前先报一句坐标：「这个操作入口在 `tcp_transport` 的 `Propose@1906`，往下会穿过 WAL、传输、状态机三层」。有了坐标，后面的细节才站得住。
4. 被追问代码细节时，先说函数名，再说行为；**行号可以说「以当前仓库为准」**，别硬背。

---

## 图 1 · 客户端写（Propose，leader 侧完整路径）

**一句话定位**：面试官问「一条写请求在你们系统里怎么走完的」「你怎么保证不丢数据」，就用这张。

### 讲稿（5 分钟，约 1100 字）

（开场，30 秒）一次客户端写在代码里有四个阶段：**入口校验 → 本地 WAL 落盘 → 复制到多数派 → 应用状态机并回复**。入口是 `ReplicaServer::Propose@1906`，由 `ServeConnection@2293` 解码 `kPropose` 后调用。

（第一阶段，40 秒）进 `Propose` 先拿锁做两件事：确认自己还是 leader，然后把 entry 追加到内存日志 `log_.Append(entry)`，并把 `reply.index` 记成 `LastIndex()`。如果这时候发现 `role_ != LEADER`，我会立刻 `append_rejects_total_` 计数加一，直接返回失败并带上我认识的 `leader_id`——**快速失败，让客户端去重定向，而不是把请求挂在这里等**。

（第二阶段，60 秒）注意：`log_.Append` 只是内存索引，**真正落盘要等 WAL**。所以锁外调用 `wal_writer_->Append@75`，它内部是 `Submit@63`：把任务塞进队列、`notify_one`，然后**调用线程自己在 `completion_cv_` 上等 `done`**。这里的设计是「同步语义、异步实现」：调用方看起来是阻塞的，但后台 `WalWriter::Loop@165` 会用 **0.5 毫秒的合并窗口**把并发进来的写攒成一批，一次 `write + fsync` 全刷下去——这就是组提交，N 个并发写只付一次 fsync 的代价。fsync 成功就把所有任务标 `ok=true` 并广播；失败就整批 `ok=false`，上层 `persist_errors_` 加一并返回 `success=false`。

（第三阶段，60 秒）只有落盘成功、`persisted_index_` 推进之后，才进入复制循环：最长 10 秒、每 1 毫秒调一次 `ReplicateOnce@1826`。它按 `FillAppendEntries` 的预算组包——单请求最多 4096 条、8 MiB 减 256 KiB——然后 `SendAppendEntries@2733` 发出去。follower 侧走 `Apply@2143`，先落盘再回 `kAppendReply`。leader 收到回复后在锁内更新 `match_index_` 和 `next_index_`，再调 `AdvanceCommitLocked@1694`：**取多数派 match 的中位数作为候选提交点，并且只提交当前任期的条目**——这一条是 Raft 论文里 Figure 8 那个约束，不能省。

（第四阶段，40 秒）提交点推进后，`ApplyCommitted@1104` 在 `state_machine_latch_` 下取出 `last_applied_+1 .. commit_index_` 这段区间，**锁外**逐条调 `StateMachine::Apply@44`，回来再在锁内推进 `last_applied_`。最后回 `kProposeReply(success, index, term, leader_id)`。

（收尾，30 秒）这张图最重要的不是流程，而是**顺序不可交换**：必须先 WAL fsync 再复制。如果先复制再落盘，一个已经「提交」的条目可能在 leader 崩溃后消失，新 leader 就可能覆盖已提交数据。第二点是失败要说实话——fsync 失败就是 `success=false`，不能 ACK 一个没落盘的写。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

再补两个能体现工程感的点。一是**组提交的收益是量级的**：本地 SSD 上一次 fsync 大约零点几到一毫秒，100 个并发写如果不合并就是 100 次 fsync，延迟和 IOPS 都会被吃光；合并成一批只付一次，吞吐直接上一个台阶。二是**可观测性**：这条路径上我留了两个计数器，`append_rejects_total_` 只统计「我不是 leader」，`persist_errors_` 只统计「落盘失败」，两者语义完全不同——运维看到前者说明该重定向，看到后者说明磁盘有问题，一眼能分清。另外 `reply` 里带 `index` 不只是给客户端看进度，它让客户端在重试时能判断「我上次那条到底进没进日志」。

### 面试官可能追问

- **为什么合并窗口是 0.5ms？** 这是吞吐和延迟的折中：窗口越大批次越大、fsync 次数越少，但单次写延迟越高。0.5ms 在本地盘上能把批量效应吃出来，又不明显伤尾延迟。
- **10 秒复制超时到了怎么办？** 返回 `success=false` 并提示 leader 信息，由客户端重试。**不返回模糊状态**——不能告诉客户端「可能成功了」。
- **`ApplyCommitted` 失败会影响 reply 吗？** 不会。提交一旦达成，回复就是成功；状态机应用失败属于另一类故障，只影响读到的状态，不影响「这条日志是否已提交」。
- **为什么不直接把 entry 交给 WAL 线程就返回？** 那就变成异步写，客户端拿到的 success 没有落盘保证，宕机会丢已 ACK 的数据。

---

## 图 2 · follower 处理 AppendEntries（正常路径）

**一句话定位**：面试官问「follower 收到日志之后怎么保证和 leader 一致」，或者想看你**对 term 和持久化顺序的理解**。

### 讲稿（4 分钟，约 950 字）

（开场，30 秒）follower 的入口是 `ReplicaServer::Apply@2143`，由传输层 `ServeConnection` 分发过来。第一件事是拿 `apply_latch_`，**整条请求串行处理**——因为 follower 同时只应该有一个 leader 在推日志，串行化换来的是实现简单和状态一致。

（核心顺序，90 秒）进来先在锁内做 term 比较：请求 term 比我小，直接拒；比我大，先把任期抬上去。**抬任期必须落盘**，所以调 `PersistHardStateLocked@2024` → `HardState::Save@102`，而且**这一步失败就直接返回，后面一条日志都不处理**。这是选举安全的基础：如果我答应了更高任期却没记住，重启后可能又给旧 term 投票。

任期处理完，把 `role_` 设成 FOLLOWER、记下 `leader_id_`、`ResetElectionDeadlineLocked@1667` 重置选举超时——这就是「心跳续命」。

（一致性检查，60 秒）然后做日志匹配检查，两层：`prev_log_index > LastIndex`，说明我太短，回 `x_len = LastIndex+1` 告诉 leader 我的实际长度；如果 `prev_log_index` 在我日志范围内但 `TermAt(prev)` 不等于 `prev_term`，说明这里分叉了，回 `x_term/x_index`。这两个字段就是 leader 侧快速回退的依据（图 3 会讲）。

（写入，60 秒）逐条处理：`index <= BaseIndex` 的跳过（已经进快照了）；已存在但 term 不同，就 `log_.TruncateFrom(index)` 再 `Append`，同时记下 `truncated_at`；不存在就直接 `Append`。然后**锁外**做持久化，起点是 `max(truncated_at 或 persisted_index_+1, BaseIndex+1)`；如果发生过截断，要**先 `RewindTo(truncated_at-1)` 再 `AppendBatch`**——内存日志和 WAL 必须对齐，不能出现「内存里截断了、WAL 里还留着旧后缀」。

（提交与应用，40 秒）持久化成功后在锁内把 `persisted_index_` 设成 `LastIndex()`，`commit_index_ = min(leader_commit, LastIndex)`——**取小的那个**，leader 说提交到 100 但我只有 80，我最多提交到 80。最后 `ApplyCommitted@1104` 应用，回 `kAppendReply(success=true, match=LastIndex())`。

（收尾，20 秒）这张图的三个顺序点：**先落 hard state 再动日志**、**先截断 WAL 再追加**、**commit 取 min 而不是照抄**。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

可以把 `to_persist` 的起点再讲细一点，这是这段代码里最容易写错的一行：如果发生过截断，起点是 `truncated_at`（从冲突点重写）；如果没冲突，起点是 `persisted_index_ + 1`（只补新的）；两者都不能低于 `BaseIndex + 1`（已经进快照的部分不能再写回去）。这三者取 max，就是那行 `max({...})` 的含义。还有一点值得主动说：`ApplyCommitted` 里状态机的 `Apply` 是在**锁外**做的，锁只用来推进 `last_applied_`。这样设计是因为状态机执行可能很慢（比如 KV 的写），如果持锁执行，所有复制请求都会被卡住。

### 面试官可能追问

- **`apply_latch_` 会不会成为瓶颈？** 会串行化，但 follower 的日志只来自一个 leader，本来就是串行语义；真正的并发压力在 leader 侧的复制。
- **为什么 term 抬升要落盘，日志却可以稍后落盘？** term 和 vote 决定「谁能当选」，丢一次就可能双主；日志丢了最多是回退重传，安全性由「先落盘再 ACK」保证。
- **截断时内存和 WAL 谁先？** 内存日志先改（锁内），WAL 在锁外补齐，中间靠 `RewindTo` 把偏移退回去，保证重启后 WAL 回放出来的和内存一致。

---

## 图 3 · leader 处理 AppendReply：成功与三种快速回退

**一句话定位**：这是最能体现「你读过 Raft 论文还是只抄了伪代码」的一张图。核心是**回退不要一条一条退**。

### 讲稿（4 分钟，约 1000 字）

（开场，40 秒）leader 发完 AppendEntries，在 `ReplicateOnce@1826` 里同步等 reply。收到之后锁内先看一件事：**reply 的 term 是不是比我大**。大就说明我已经过时了——立刻 `current_term_ = reply.term`、`voted_for_ = -1`、退成 FOLLOWER，并且 `PersistHardStateLocked` 落盘。这是 Raft 里唯一的「无条件退位」路径。

（成功路径，30 秒）term 相同的话，先无条件更新 `last_ack_[peer] = now`——注意**即使 success=false 也更新**，因为 `last_ack_` 衡量的是「我还能不能联系上这个节点」，不是「它日志跟没跟上」。这条在后面 CheckQuorum（图 6）里会用到。

（三种回退，90 秒）然后分情况：

**第一种**，`success=true`：`match_index_[peer] = max(match, reply.match)`，`next_index_[peer] = match + 1`。

**第二种**，`x_len > 0 && x_term == 0`：这说明 follower 的日志**比我以为的短**，它把自己的 `LastIndex+1` 告诉我了。那我就直接 `next = x_len`，**一步跳到位**，不用逐条减一。

**第三种**，`x_term != 0`：这是 Raft 论文里的经典优化。follower 告诉我「在 index 这个位置我的 term 是 x_term」，那我不需要一条一条退，而是**从 `LastIndex` 往回找 term 等于 x_term 的最后一条**，把 `next` 设成它的下一条；如果我的日志里压根没有这个 term，就退回 `x_index`。这样一次 RPC 能跨过一整个任期的分歧段。

**兜底**：其他情况才 `next = max(1, next - 1)`，逐条退。

（提交推进，60 秒）每轮结束调 `AdvanceCommitLocked@1694`：用 `MajorityIndexLocked` 取所有 peer match 的中位数当候选，然后**从这个候选往回找第一个 `TermAt(index) == current_term_` 的位置**才真正提交。这个「只提交当前任期」的检查就是 Figure 8 那个坑——如果不检查，一个旧任期的条目可能被多数派复制但最终被覆盖。

（收尾，40 秒）最后还有一个伏笔：如果发现 `next_index_ <= log_.BaseIndex()` 而且 `BaseIndex > 0`、本地有快照，这一轮就不发普通 AppendEntries 了，改成标记 `need_snapshot`，走图 9 的分块安装。**因为那段日志已经被快照压缩掉了，我根本没有数据可以发。**

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

补充两个设计细节。一是 `next_index_` 和 `last_ack_` 是**两个独立的量**：前者回答「我该从哪开始发」，后者回答「我最近还能联系上它吗」。把它们混成一个字段是常见错误，会导致要么回退策略失效、要么 CheckQuorum 误判。二是组包预算为什么是**两个上限**：`kMaxEntriesPerRequest` 是 4096 条，限制的是条数——避免单次请求的解析和校验开销过大；`8MiB - 256KiB` 限制的是字节——避免单帧过大导致内存峰值和分片重传代价。只设一个都不够：只限条数，大条目会撑爆内存；只限字节，小条目会退化成几万条一帧。

### 面试官可能追问

- **为什么不能只做逐条回退？** 一个任期可能差几万条，逐条退要几万次 RPC，恢复时间不可接受。第二种和第三种回退都是一次 RPC 跨段。
- **中位数为什么能代表多数派？** 把 N 个节点的 match 排序取第 N/2 个，这个位置至少被 N/2+1 个节点拥有。
- **`last_ack_` 在失败回复时也更新，会不会误判？** 不会。它衡量连通性，日志是否一致由 match/next 单独跟踪。

---

## 图 4 · 选举（两阶段：PreVote → 正式选举）

**一句话定位**：面试官问「你怎么防止分区节点回来捣乱」「为什么你们的选举不是直接拉票」，这张图就是答案。

### 讲稿（5 分钟，约 1100 字）

（开场，40 秒）选举的驱动是 `RaftLoop@1704`，它每 10 毫秒醒一次，非 leader 且 `now >= election_deadline_` 就调 `StartElection@1747`。这里有一个 2026-11 的修复：**正式投票之前先跑一轮 PreVote**。

（PreVote，90 秒）`StartElection` 进来先算 `prevote_term = current_term_ + 1`——注意这只是「我想抬到的任期」，**还没有真的抬**。然后对每个 peer 发 `RequestVote`，带 `pre_vote = true`。对端走 `Vote@2035` 的 pre_vote 分支，这个分支只做一件事：**比日志新旧**。它不抬任期、不落盘、不记票，回复里只带 `granted` 和我当前的 term。

这一步的收益是关键：**一个被网络分区隔离很久的节点，回来时 term 可能落后很多，但它不会立刻用一个更大的 term 打断健康的 leader**。没有 PreVote 的话，它一发 RequestVote，所有人都抬任期、leader 被迫退位，集群白抖一次。有了 PreVote，它先问一圈「我够格吗」，不够格就自己回去重设超时、**term 一点没变**。我为此写了两个回归测试：`PreVoteTest.FailedPreVoteDoesNotBumpTerm` 和 `PreVoteRoundPrecedesRealVote`。

（正式选举，70 秒）预投票拿到多数派，才真正进入选举：锁内 `role_ = CANDIDATE`、`++current_term_`、`voted_for_ = id_`，然后 **`PersistHardStateLocked@2024` 落盘**——**先落盘、再拉票**，这个顺序是选举安全的核心：如果我投给自己却没记住，重启后可能又给别人的同任期投票，导致一个任期两个 leader。落盘失败就直接退回 FOLLOWER。

接着发第二轮 `RequestVote`，`pre_vote = false`、`term = current_term_`。对端正式分支的判定是三步：term 比较 → 日志新旧比较 → `voted_for_` 冲突检查，**并且落盘成功才回 granted**。

（当选，60 秒）票数到 `n/2+1` 就在锁内切 LEADER：设 `leader_id_`、`leader_since_`、`next_index_ = LastIndex+1`、`match_index_ = 0`，并给 `last_ack_` 一个宽限起点（图 6 要用）。然后**立刻调 `ReplicateOnce` 发首轮心跳**，抢占权威、压住其他节点的选举超时。

（失败分支，40 秒）三种：预投票里如果发现对端 term 已经不低于我的 `prevote_term`，说明有更新的节点，我直接对齐任期、清空 vote、落盘退位；预投票不够票，退位重置超时、**term 不变**；正式票不够，退位重置超时。拉票 RPC 失败当丢包跳过——只要其余 peer 能凑出多数派就不影响当选。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

把 `prevote_term` 和 `current_term` 的区别讲透：`prevote_term` 只是「我打算抬到多少」，它在预投票期间**不写盘、不广播、不改变任何持久状态**；只有预投票拿到多数派，才真正执行 `++current_term_` 并落盘。所以一个被分区很久的节点，无论发起多少次预投票失败，它的 `current_term` 都不会变——这正是 PreVote 想解决的「term 膨胀」。另外可以提一下 `RaftLoop` 用 10 毫秒轮询而不是纯事件驱动：实现简单、可预测，代价是选举和心跳的精度受 tick 限制（心跳间隔必须远大于 10ms 才有意义）。

### 面试官可能追问

- **PreVote 会不会让选举变慢？** 多一轮 RPC，但只在真选举时付；换来的是避免「无谓的任期膨胀和 leader 抖动」，净收益是正向的。
- **为什么选举超时要加随机偏移？** 代码里是「随机 + `id * 47` 偏移」，避免同批启动的节点同时超时、反复分裂投票。
- **分区节点回来时 PreVote 具体挡了什么？** 挡的是「用一个更大的 term 强制全员抬任期」。它只有拿到多数派的预投票才有资格抬 term。

---

## 图 5 · PreVote（ReplicatedWal 侧的同一协议）

**一句话定位**：这是图 4 的**第二个实现位置**。面试官如果问「同一套协议你们是不是只有一处实现」，这张图用来证明「协议逻辑被两种封装复用」。

### 讲稿（3 分钟，约 800 字）

（开场，40 秒）先说清楚为什么会有两张 PreVote 图：项目里有两层封装。上面一层是 `ReplicaServer`，面向 Raft 集群（图 4）；下面一层是 `ReplicatedWal`，是一个可独立使用的复制日志库，它自己也要能选主。两者共享的是**对端那一段逻辑**——`Vote@2035` 的 pre_vote 分支，只有一份。

（这条路径，80 秒）`ReplicatedWal::ElectLeaderOverRpc@147` 进来先在锁内取三样东西：`term = current_term + 1`、`last_index`、`last_term`。然后如果 `pre_vote_` 打开，就逐个 peer 发 `pre_vote = true` 的 `RequestVote`。

对端的处理和图 4 完全一样：先比 term，`request.term < current_term_` 直接拒；否则**只按日志新旧决定 granted**，不抬任期、不写盘、不记票。

（关键分支，50 秒）如果 `grants < Quorum()`，就 `reset_deadline()` 然后返回 -1。请注意这两步的含义：**不抬任期**（所以不会打断现有 leader）、**重置选举超时**（所以自己不会马上再来一次）。这两条合起来就是「我认输，但我不捣乱」。

（通过之后，50 秒）预投票够了，才在锁内把 `current_term = term`、`voted_for = self`，然后 `HardState::Save@102` 落盘，再发 `pre_vote = false` 的正式投票。后面的计票和当选流程就和图 4 一样了。

（收尾，20 秒）讲这张图的价值不在于细节重复，而在于说明一件事：**PreVote 不是一个补丁，而是协议层的语义**。所以它在两个封装里都要有，而对端的判定逻辑被抽成同一段代码，避免两处行为漂移。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

为什么值得有两层封装：`ReplicaServer` 面向的是「完整 Raft 集群」，带网络、带状态机、带客户端协议；`ReplicatedWal` 面向的是「可嵌入的复制日志」，可以被别的系统当库用，不需要 KV 状态机。两层共用同一套对端判定（`Vote@2035`），好处是**协议语义只有一处实现**——如果哪天要修选举安全的 bug，不会出现「改了一层忘了另一层」的情况。测试上也是两条路径分别覆盖：集群层用端到端的多节点测试，库层用单进程多实例的模拟网络。

如果面试官追问性能，可以补一句：预投票是一轮并行 RPC，**只在真正要选举时才付，稳态零成本**——正常心跳和日志复制路径完全不经过 PreVote。这也是它敢默认开启的原因。另外，预投票失败时我们只重置 deadline、不广播任何东西，对集群其他节点**完全无感**——故障演练里可以直接观测到 term 不增长，这是最直观的验证方式。

### 面试官可能追问

- **为什么库层也要 PreVote，不是外层做了就够？** 因为库可以被单独使用（不经 `ReplicaServer`），选主逻辑必须自洽。
- **两处实现会不会不一致？** 对端判定（`Vote@2035`）是共享的；发起侧只是入口不同，参数语义一致。

---

## 图 6 · 心跳与 CheckQuorum

**一句话定位**：面试官问「leader 怎么知道自己已经失去多数派」「脑裂怎么防」，这张图回答「**leader 会主动退位**」。

### 讲稿（4 分钟，约 950 字）

（开场，40 秒）`RaftLoop@1704` 每 10 毫秒醒一次，分两个分支。非 leader 分支只看一件事：`now >= election_deadline_` 就发起选举（图 4）。leader 分支才是这张图的内容。

（活跃度统计，60 秒）leader 先做一次「点名」：遍历 `cluster_ports_`，统计有多少 peer 的 `last_ack_[peer]` 落在 `election_timeout_ms_` 之内，得到 `acks`。注意 `last_ack_` 是**只要传输成功就更新**的，包括对端回 `success=false` 的情况——因为它衡量的是连通性，不是日志进度。

（宽限期，70 秒）然后算 `within_grace = (now - leader_since_) < 3 * election_timeout_ms_`。这个 3 倍宽限期是有原因的：**刚当选时首轮复制可能被一个死节点的 RPC 超时拖住**，如果不给宽限，新 leader 会立刻误判自己失去多数派然后退位，集群永远选不出稳定 leader。

（主动退位，60 秒）如果 `!within_grace && acks < quorum`，就主动退位：`role_ = FOLLOWER`、`leader_id_ = -1`、`ResetElectionDeadlineLocked`。这一步的意义是防脑裂：一个被分区隔离的旧 leader，它还能接客户端请求，但已经联系不上多数派了——**它必须自己让位，否则就可能对着旧状态继续服务，返回脏读**。

（心跳，50 秒）如果没退位，再看 `now - last_round_ >= heartbeat_ms_`，到期就把 `replicate = true`，锁外调 `ReplicateOnce@1826`。这一轮可能是空的 AppendEntries，也可能带日志——**心跳和日志复制走的是同一条路径**，不需要单独的 RPC 类型。

（收尾，40 秒）这张图可以和读路径（图 7）对照着讲：CheckQuorum 是「leader 自己退出」，ReadIndex 是「leader 在读之前确认自己还有权威」。两个方向，一个目的——**不允许旧 leader 给出可能过时的答案**。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

几个参数关系值得说清楚：`heartbeat_ms_` 必须显著小于 `election_timeout_ms_`，经验上是三分之一到五分之一，否则 follower 会在收到下一次心跳之前就超时发起选举，集群会不停抖动。CheckQuorum 的代价是**可能误退位**——网络短暂抖动导致 acks 一时不够，leader 就退了，集群要重新选一次。缓解手段就是那个 3 倍宽限期：给刚当选的 leader 一段「还没稳定」的时间，不要立刻判它失格。退位之后也不是永久退出：一旦收到新 leader 的 AppendEntries，它会以 follower 身份重新加入。

参数上还有个细节：`last_round_` 和 `last_ack_` 是两套独立时间戳，前者控制心跳节流（避免 10ms tick 每次都发包），后者控制活性判定。分开之后，心跳频率和活性窗口可以独立调整，不会改一个牵连另一个。

### 面试官可能追问

- **为什么是 3 倍选举超时？** 要覆盖「首轮复制被死节点 RPC 超时阻塞」的最坏时间。太小会误退位，太大会让分区 leader 存活过久。
- **退位之后已经在途的写怎么办？** 那些写没有拿到 success，客户端会重试；已经在旧 leader 落盘但未提交的条目，会在新 leader 上任后被截断。
- **心跳间隔和选举超时的关系？** 心跳必须显著小于选举超时，否则 follower 会在收到心跳前就超时发起选举。

---

## 图 7 · 客户端读（Query / 严格 ReadIndex）

**一句话定位**：面试官问「你们读是不是线性一致的」「为什么读也要走 Raft」，这张图是核心。**读不是免费的**。

### 讲稿（4 分钟，约 1000 字）

（开场，40 秒）读请求入口是 `ReplicaServer::Query@1971`，由 `ServeConnection@2293` 解码 `kQuery` 后调用。很多人以为读可以直接查状态机，我们不是——这里做的是**严格 ReadIndex**。

（三道门，80 秒）锁内先过三道检查：

第一，term 处理，请求 term 比我大就先抬任期。第二，`role_ != LEADER` 或者 `state_machine_ == nullptr`，直接返回失败并带 `leader_id`——**不是 leader 就不给读**。第三道最关键：如果 `cluster_ports_` 非空，统计 `last_ack_` 落在 `2 * election_timeout` 内的 peer，**不够多数派就返回失败**。

第三道门的含义要说清楚：这是在读之前向多数派确认「我还是不是合法 leader」。一个被分区的旧 leader，它本地状态机可能落后很多，如果直接读，就会返回**已经过时的值**。所以我们宁可读失败，也不返回旧值——这是可用性和线性一致性的取舍，我们选了正确性。

（等状态机追上，70 秒）确认权威之后，锁内取 `read_index = commit_index_`，然后**锁外**轮询 `LastApplied()`，每 1 毫秒一次、最多 2 秒，直到 `LastApplied >= read_index`。为什么必须等：`commit_index_` 表示「多数派已经持久化」，但状态机可能还没应用到这个位置，**直接读会读到旧值**。这就是 ReadIndex 的标准做法：先把读点钉在一个确定的位置，再等状态机追上。

（执行，40 秒）追上了就在 `state_machine_latch_` 下调 `StateMachine::Query@233`，`KvStateMachine` 返回 `found/value`，然后回 `kQueryReply`。注意加的是状态机锁，不是全局锁——写路径应用时也拿这把锁，所以读不会看到「应用到一半」的中间状态。

（收尾，50 秒）两个诚实的补充。第一，**严格 ReadIndex 是有代价的**：每次读要一轮多数派往返，延迟比本地读高。第二，我们留了一个 `--lease-read` 的快路径，基于租约，**默认关闭**，因为它依赖有界时钟漂移——机器时钟一飘就可能破坏一致性，所以不敢默认开。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

把三个时间参数讲清楚：多数派活性窗口用 `2 * election_timeout`，比选举超时宽一点，避免边缘抖动就拒读；等状态机追平的轮询是 1 毫秒一次、最多 2 秒，1ms 是为了控制「commit 了但还没 apply」的空窗，2 秒是上限——超过说明状态机严重落后（比如刚装完快照），这时候失败比给旧值好。至于 `--lease-read` 为什么默认关：租约的正确性依赖「各节点时钟漂移有界」这个物理假设，虚拟化和容器环境下这个假设经常不成立，一旦时钟跳变，租约可能被两个 leader 同时认为有效，直接破坏线性一致性。所以它只作为可选的快路径存在。

### 面试官可能追问

- **为什么不用 lease 默认开？** 租约正确性依赖「时钟漂移有界」这个物理假设，在虚拟化/容器环境下这个假设经常不成立。
- **2 秒超时到了怎么办？** 返回失败。这时候状态机可能正在追赶（比如刚装完快照），让客户端重试比返回可能过时的值安全。
- **读会不会被写饿死？** 状态机锁是短持有（只覆盖 Query 本身），应用路径在锁外做实际 apply，所以不会长时间占用。

---

## 图 8 · 生成快照（TakeSnapshot）

**一句话定位**：面试官问「日志无限增长怎么办」「快照怎么保证原子」，这张图讲**多级 fsync 换来的原子发布**。

### 讲稿（4 分钟，约 950 字）

（开场，40 秒）`TakeSnapshot@1131` 通常由 daemon 的快照线程周期性调用，也会被 `LoadSnapshotForSend` 按需触发。没挂状态机或快照存储就直接返回 -1。

（取一致点，60 秒）第一步是拿 `state_machine_latch_`——这把锁和 `ApplyCommitted` 互斥，所以**拿到的状态一定是「应用到某一条日志为止」的一致快照**，不会拍到一半应用的状态。锁内取 `up_to = last_applied_`，然后做幂等检查：`up_to <= 0` 返回 0；`up_to <= snapshot_store_->LatestIndex()` 说明已经有了更新的快照，直接返回。这个幂等很重要，快照线程可能被重复触发。

（序列化与落盘，90 秒）接着 `StateMachine::Serialize` 把状态序列化，然后 `SnapshotStore::Save@116`。这里是这张图的技术核心，**写入顺序是**：先写 `snap-<up_to>.tmp`，把 `state.bin` fsync，再 fsync `MANIFEST`，再 fsync 目录，然后 `rename` 成正式文件名，**最后再 fsync 父目录**，再清理旧代（保留 2 代）。

为什么要这么多 fsync：rename 本身不是持久化操作，目录项也要落盘；如果只 fsync 文件不 fsync 目录，掉电后可能出现「文件内容在、但目录里看不到」或者反过来。**目标是：崩溃后要么看到完整旧快照，要么看到完整新快照，绝不会看到半份**。

（压缩日志，70 秒）快照存好之后还有两步，很多人会漏：一是锁内 `log_.CompactTo(up_to)`，把内存日志的前缀丢掉；二是 `CompactWal(up_to)@1086` → `WalWriter::TruncateStorage@143` → `WalStorage::TruncateBefore`，删掉已经进快照的 WAL 段。

这里有个容易踩的坑值得主动说：**如果只做快照不压缩日志，leader 就永远走 AppendEntries，不会触发快照安装**——因为 follower 落后时 `next_index_ <= BaseIndex` 这个条件永远不会成立，`BaseIndex` 一直是 0。

（收尾，30 秒）最后更新 `snapshot_index_`、`snapshot_bytes_`，`snapshots_total_` 计数加一。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

补充快照的两个触发时机：一是 daemon 的快照线程按周期/按日志量触发，二是 `LoadSnapshotForSend` 在需要给落后 follower 发快照时按需触发（如果本地还没有快照就先打一个）。代价方面：保留 2 代意味着磁盘上最多同时存在两份完整状态，如果状态很大（比如几百 MB），这是实实在在的空间开销，所以清理策略要跟上。还有一个隐含影响：`Serialize` 是在 `state_machine_latch_` 下做的，序列化期间应用路径会被挡住，所以状态越大、快照瞬间的应用延迟抖动越明显——这是「一致快照」必须付的代价。如果状态机支持增量导出，序列化时间还能压下来；目前是整份序列化，属于已知的可优化点。

### 面试官可能追问

- **快照期间写请求会被阻塞吗？** 取一致点和应用互斥，但序列化本身在锁内的时间要控制；实际影响是「快照瞬间的应用延迟略微上升」。
- **保留 2 代是为了什么？** 上一代快照作为兜底：新一代写坏或校验失败时还能回退。
- **`up_to == BaseIndex` 时 term 为什么取 0？** 那个位置本身已经是基线的起点，没有对应的日志条目可查 term。

---

## 图 9 · 分块安装快照（落后 follower 追平）

**一句话定位**：面试官问「一个挂了很久的节点怎么追上来」「快照传输怎么防错」，这张图讲**分块 + CRC + 两阶段写入 + 停写窗口**。

### 讲稿（5 分钟，约 1100 字）

（开场，50 秒）触发条件是图 3 那个伏笔：leader 组包时发现 `log_.BaseIndex() > 0 && next_index_[peer] <= BaseIndex` 且本地有快照——**这段日志已经被压缩掉了，没有数据可发**，于是标记 `need_snapshot`。

（准备，50 秒）leader 侧先查失败节流（500 毫秒内不重试），然后 `LoadSnapshotForSend@1184`：没有快照就先 `TakeSnapshot`，再 `SnapshotStore::Load@283` 读出整份状态。如果快照换代了，把该 peer 的 `snapshot_offset_` 归零，从头传。

（分块传输，90 秒）然后是分块循环：每次切 64 KiB，带 `chunk_crc`，走 `InstallSnapshotChunk@2608`。每轮有预算，默认 8 块也就是 512 KiB，**传完预算就记下 offset 返回，下一轮续传**——不长时间占住复制线程。

follower 侧接收分两个阶段，这个设计要讲清楚：

**阶段一**在 `latch_` 下做四项校验：term 检查、幂等检查（`last_index <= LastIndex` 说明已经被正常复制追上了，直接收尾）、范围检查、`Crc32(data) == chunk_crc`。**任何一项不过就拒绝**，不会写半块进去。

**阶段二**在 `snapshot_stage_latch_` 下写 `.part` 文件：新 index 就先建文件；如果 `request.offset != staged`（顺序不对，比如重传），就回 `next_offset` 让 leader 对齐；否则按偏移追加，累加 `snapshot_stage_bytes_`。没收到最后一块就回 `success=true, installed=false`——**表示「这块我收下了，但还没装完」**。

（安装，90 秒）收到最后一块才真正安装，而且这里有个**停写窗口**，顺序不能错：先拿 `apply_latch_`（挡住正常的 AppendEntries），再复查一次 `last_index <= LastIndex`（万一安装期间正常复制已经追上来了，就幂等收尾），然后 `state_machine_latch_` 下 `StateMachine::Restore@50`。

接着锁内做三件事：`LogStore::ResetToBase(last_index, last_term)`、把 `commit = persisted = last_applied = last_index`、更新 `wal_base = snapshot_index = last_index`。最后 `wal_writer_->ResetAtBase@123` → `WalStorage::Reset@606`，**让 WAL 从 `last_index+1` 开始新段**。

（收尾，50 秒）回 `installed=true`，leader 更新 `match_index = index`、`next = index+1`，清掉 offset。

三个关键点总结：**CRC 保证块内容正确**、**两阶段写入保证不会把半份快照当成完整快照**、**停写窗口保证安装期间不会有新日志插进来导致状态错乱**。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

参数背后的考虑：块大小 64 KiB 是「单帧开销」和「重传代价」的折中——块太大，丢一块要重传很多；块太小，每块的协议头和校验开销占比升高。每轮预算 8 块（512 KiB）是为了**不让复制线程被一个大快照长时间独占**，传完就回主循环，正常日志复制还能插进来。失败节流 500 毫秒是为了避免网络抖动时疯狂重试把带宽打满。另外要说清楚 CRC32 的定位：它只能**检错不能纠错**，所以块坏了只能重传，靠 offset 对齐来恢复；真正保证「不会装半份」的是两阶段写入加上 `last_index` 的完整性检查。

### 面试官可能追问

- **为什么先写 `.part` 再 rename，而不是直接写目标文件？** 中断时留下的是 `.part`，不会被误认成有效快照；完成才原子发布。
- **传输中断了怎么办？** offset 保留在 leader 侧，下一轮从断点续传；CRC 保证已收的块没坏。
- **安装期间这个 follower 能服务吗？** 不能，`apply_latch_` 被占着，它既不能应用新日志也不能读一致数据，属于明确的不可用窗口。

---

## 图 10 · 启动恢复（daemon main → RecoverFromWal）

**一句话定位**：面试官问「进程重启后怎么保证不丢已提交的数据」「你们的恢复顺序是什么」，这张图是**持久化设计的验收点**。

### 讲稿（5 分钟，约 1050 字）

（开场，50 秒）恢复这条路径从 `replicationd` 的 `main` 开始，`RecoverFromWal@983` 是核心。我要讲的重点不是「调了哪些函数」，而是**顺序为什么是这样**。

（启动前，70 秒）先解析配置：第一遍 argv 找 `--config` 交给 `ReplicaConfig::LoadFromFile`，第二遍解析命令行覆盖——**命令行优先于配置文件**。然后解析 `--peers`，支持 `id:port` 和 `id:host:port` 两种写法。接着 `ValidateConfig@75` 做目录可写探测（`ProbeWritableDirectory@39`），`--check-config` 到这就退出，不启动服务。

然后装日志、注册信号：`std::signal(SIGINT/SIGTERM, HandleStopSignal)`——handler 里只置一个 `volatile sig_atomic_t` 标志（图 13 讲为什么）。

（三件套，60 秒）接下来创建三样东西：`SnapshotStore`（先 `CleanupBroken` 清掉上次写坏的临时文件）、`StateMachine`（由 `--state-machine` 指定）、`WalStorage`（`WalLog::Open` 会扫描目录、建段、写 manifest）。然后 `SetWalStorage@1076`，同时创建 `WalWriter`。

（恢复主体，120 秒）`RecoverFromWal@983` 分四步，顺序不能换：

**第一步，先恢复状态机**。v2 格式看 `SnapshotStore::LatestIndex > 0` 就 `Load`（`ReadGeneration@192` 做校验），然后在 `state_machine_latch_` 下 `StateMachine::Restore`。v1 格式走 `SnapshotFile::Read`，还要校验 `entries.size() == last_index`，不匹配就用前缀重放补状态——这是兼容老数据的路径。

**第二步，一个 guard**：`base_index < wal_storage_->BaseIndex()` 就**拒绝启动**。这个检查防的是「快照比 WAL 还旧」这种不可能自愈的损坏，宁可起不来也不要带着错乱状态对外服务。

**第三步，回放 WAL 尾**。`SetBaseIndex(base)` 之后 `Recover(tail)`：`WalLog` 会跳过 `<= base` 的段（已经进快照了），`WalFile` 是全量回放。然后锁内 `LogStore::ResetToBase(base, term)` 加 `Append(tail)`，把 `persisted = base + tail`、**`commit = base`**、`last_applied = base`。

这里有个必须点出来的设计：**`commit` 只恢复到 `base`，不是恢复到 `persisted`**。因为 WAL 里那些 `> base` 的条目只是「我收到并落盘了」，但我无法证明它们被多数派确认过——可能是崩溃前 leader 刚发过来、还没提交的。Raft 的规则是：**未确认提交的条目可以回放但不能当作已提交**，所以它们进日志、等新 leader 的心跳来推进 commit。

**第四步，`wal_writer_->Start@32`**。注意是**恢复完成后才启动组提交线程**——如果先启动，后台线程可能和回放并发写，破坏恢复出来的状态。

（收尾，80 秒）然后 `HardState::Load@74` → `LoadHardState@1063` 覆盖 `current_term` 和 `voted_for`（这两个必须从磁盘恢复，否则可能重复投票）。接着 `SetClusterPorts/SetTransport/SetBindAddress` 和超时，`server.Start@900` → `StartRaft@1634`，最后 `SetMetrics@1538`、启动 HTTP 和快照线程。

一句话总结这张图：**先状态机、再 WAL、最后线程；commit 只恢复到 base**。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

几点补充。一是**v1/v2 兼容不是历史包袱而是迁移能力**：v2 是当前的快照格式（带 MANIFEST 和代次校验），v1 是早期的单文件格式，保留读取路径是为了让老数据能直接升级，另外还有 `--import-v1-snapshot` 这条离线迁移通道，导入完就退出。二是那个 guard（`base_index < wal_storage_->BaseIndex()` 就拒绝启动）宁可让服务起不来——因为这种状态无法自愈，带病启动会把错乱状态对外服务。三是恢复耗时：大状态机 `Restore` 加 WAL 回放可能到秒级，所以部署时启动探针要给足超时，`--check-config` 可以用来做「配置正确性」的前置检查，不占端口。

### 面试官可能追问

- **为什么先恢复快照再回放 WAL，不能反过来？** WAL 回放要基于快照的基线，`BaseIndex` 之前的内容只能来自快照。
- **回放时遇到不完整的尾部记录怎么办？** 停在最后一个完整记录，不完整的那截丢弃——这正是 WAL 需要 CRC 和长度前缀的原因。
- **`--check-config` 有什么用？** 部署前/容器启动探针用：只校验配置和目录权限，不占端口、不建连接。

---

## 图 11 · 组提交内部（WalWriter 线程视角）

**一句话定位**：面试官问「你们的吞吐怎么优化」「N 个并发写要几次 fsync」，这张图是**性能设计的正面回答**。

### 讲稿（3.5 分钟，约 900 字）

（开场，40 秒）这是 WAL 写入的内部视角。`WalWriter` 对外只有几个入口：`Append@75`、`AppendBatch@79`、`TruncateStorage`、`ResetAtBase`，它们全部走 `Submit@63`。

（提交侧，60 秒）`Submit` 做三件事：锁内 `queue_.push_back(task)`、`cv_.notify_one`、然后**在 `completion_cv_` 上等自己的 `task->done`**。所以对调用方来说这是同步接口，但内部是异步执行——这个分离是组提交的前提。

（IO 侧，80 秒）`Loop@165` 醒来分两步：先 `cv_.wait` 等「队列非空」，再 `cv_.wait_for(500 微秒)` 等一个**合并窗口**，然后 `batch.swap(queue_)`。这 500 微秒就是「让更多写攒进来」的代价——用一点点延迟换 fsync 次数。

（两条分支，90 秒）拿到一批任务后要看内容：

**如果批里没有截断类任务**（rewind / reset / truncate），就把所有 entries 合并，一次 `file_->AppendBatch(merged)`——**一次 write + 一次 fsync**，然后这批所有 task 共享同一个结果。这就是组提交的收益：100 个并发写只付 1 次 fsync。

**如果批里有截断类任务**，就不能合并了，必须**按入队顺序串行执行**：`SetBaseIndex + Reset`、`TruncateBefore`、`RewindTo`、`AppendBatch` 依次来，而且**失败要向后传播**——前面一个截断失败了，后面依赖它的 append 也不能算成功。

为什么必须分开：截断类操作改变的是**偏移语义**（base index、文件尾部位置），普通 append 是「往尾部追加」。把两者混在一批里合并写，偏移会算错，轻则数据错位重则 WAL 损坏。

（收尾，50 秒）最后锁内把所有 task 标 `done=true`、`completion_cv_.notify_all`，调用方被唤醒后返回 `task->ok`。失败时上层 `persist_errors_` 加一，**并且不 ACK**——这一点和安全性直接相关。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

两个条件变量的分工值得说：`cv_` 是「生产者叫醒 IO 线程」，`completion_cv_` 是「IO 线程叫醒所有等待的调用方」，用两把通知通道是为了避免惊群——如果共用一个，每次入队都会把所有等待者唤醒一次。另外 `Stop()` 的语义是**排空而不是丢弃**：置位 `stop_` 之后 IO 线程会把队列里剩下的任务处理完再退出，这样停机不会丢已经进队的写。失败传播也要讲：批内某个 task 失败时，后续依赖它的 task 会被标记为失败，不会出现「前面截断失败了、后面 append 还以为成功」的情况。

还有个隐含的反压机制值得说：`queue_` 本身没有容量上限，但因为每个 `Submit` 都在同步等自己的 `done`，队列长度天然被「并发请求数」限制住——调用方不返回就不会再发下一个，所以不会无限堆积。

### 面试官可能追问

- **500 微秒怎么定的？** 经验值：足够让同一批并发请求汇合，又不会让单写延迟明显变差。可以按盘型和负载调。
- **组提交会不会影响持久性？** 不会。一批里所有 task 要么都成功（同一 fsync），要么都失败，不存在「部分持久」。
- **为什么截断不能和 append 合并？** 截断改变 base/偏移，append 依赖偏移，合并后无法保证每条记录的落点正确。

---

## 图 12 · WAL 整段回收（CompactWal 链）

**一句话定位**：面试官问「WAL 会不会无限增长」「删日志会不会删错」，这张图讲**回收的安全边界**。

### 讲稿（3 分钟，约 850 字）

（开场，40 秒）WAL 回收只在一个时机触发：**`TakeSnapshot` 成功之后**（图 8 的第二步）。顺序很关键——先有快照，才有资格丢日志；反过来就会丢数据。

（调用链，60 秒）`CompactWal(upto)@1086` 拿到快照点，调 `WalWriter::TruncateStorage(upto)@143`，它构造一个 `truncate=true, truncate_index=upto, base_index=upto` 的任务丢进队列。`Loop` 看到批里有截断，走图 11 说的串行分支。

（执行，80 秒）串行分支第一步是 `file_->SetBaseIndex(base_index)`——**先把「已进快照」的边界前移**，再 `TruncateBefore(upto)`。顺序不能反：先移边界，后面的段判断才知道哪些是可以删的。

`WalLog::TruncateBefore@624` 做三件事：`base_index_ = max(base_index_, upto)`；遍历段文件，**只删「非活动段」且 `end_index <= upto` 的段**（`unlink` 掉并扣减 `tracked_bytes_` 和 `total_records_`）；**活动段永远保留**。

（关键约束，60 秒）「活动段永远保留」这条要主动讲：活动段是当前正在写的那个文件，它的 `end_index` 可能大于 `upto`，里面还有没进快照的条目。如果把它删了，那些条目就丢了——**丢的是可能还没提交但已经 ACK 给 leader 的数据**，重启后 follower 会回退，虽然 Raft 能靠重传修回来，但代价是大量重传，而且极端情况下可能丢一条已经提交的记录。

（收尾，50 秒）最后 `SaveManifest@172` 把新的段列表落盘，写入顺序还是 tmp → fsync → rename → 目录 fsync，和快照一样是原子发布。返回后 `CompactWal` 更新 `wal_base_index_` 并给 `wal_compactions_total_` 计数加一。

一句话：**快照先行、边界先移、活动段不删、manifest 原子写**。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

为什么 manifest 必须原子写：段列表是 WAL 的**唯一真相**——哪些段存在、base 在哪、当前活动段是哪个，全靠它。如果 manifest 写一半断电，重启时就不知道哪些段可信，可能把已删的段当存在（读失败）或把存在的段当已删（丢数据）。所以写入走 tmp → fsync → rename → 目录 fsync 这一套。`tracked_bytes_` 和 `total_records_` 的维护也不只是统计：它们是磁盘占用和回收进度的观测依据，没有这两个数就说不清「WAL 到底占了多少、回收了多少」。最后一层张力：回收太激进，落后 follower 就得走快照（重）；回收太保守，磁盘会满。折中就是「只在快照成功后回收、且只删非活动段」。

另外一点容易被忽略：回收任务走的是 WalWriter 的同一条串行队列，和截断类操作一起排，所以它**不会和正在进行的 append 抢写偏移**；代价是一次大批量回收会让后续写多等一小会儿，这也是把它做成异步任务而不是同步删除的原因。

### 面试官可能追问

- **为什么不能按时间删，只能按索引删？** 时间不能证明「这段日志已经进快照了」，索引可以。
- **回收失败会怎样？** 只是空间没释放，不影响正确性；下次快照会再触发一次。
- **删段时正在读这段的 follower 怎么办？** 那正是图 9 的场景：它的 `next_index <= BaseIndex`，leader 会改发快照而不是日志。

---

## 图 13 · SIGTERM 优雅停机

**一句话定位**：面试官问「你怎么验证不丢数据」「停机顺序为什么重要」，这张图是**可运维性的证明**，也是压轴。

### 讲稿（3.5 分钟，约 900 字）

（开场，40 秒）停机看起来简单，但它是最能暴露设计问题的场景：顺序错一步就可能丢已 ACK 的数据。

（信号处理，50 秒）`std::signal(SIGTERM, HandleStopSignal@45)`，handler 里**只做一件事**：置 `volatile sig_atomic_t g_stop_requested = 1`。为什么这么克制——信号处理器里能安全调用的函数非常有限，加锁、分配内存、写日志都可能死锁或崩溃。所以它只置标志，真正的清理回到主循环做。

（主循环，50 秒）主循环检测到 `StopRequested()` 就调 `shutdown("signal")@443`。

（停机顺序，120 秒）接下来是这张图的核心，**顺序是**：

**第一，先停快照线程**（`stop_snapshot@434`）：置 `snapshot_stop = true` 然后 `join`。快照线程会写磁盘，不能让它和其他线程抢着写。

**第二，`server.Shutdown()@1669` 内部再分三步**：

- `StopRaft()@1662`：置 `raft_stop_ = true`，join `RaftLoop`。**先停 Raft**，因为它是「新写入」的源头——选举、心跳、复制都在这条线程上。
- `Stop()@933`：置 `stop_ = true`，join accept 线程，`listen_socket_.Reset()` 关监听，再 shutdown/join 所有 worker。**再关连接**，这样不会再有新的客户端请求进来。
- 最后 `wal_writer_->Stop()@48`：置 `stop_ = true`、`notify_all`，IO 线程**把队列里剩下的任务处理完**才退出并 join。

（为什么这个顺序，80 秒）逻辑是三层收敛：**先停「产生写入」的（Raft/快照），再停「接收请求」的（监听/worker），最后排空「执行写入」的（WalWriter）**。

反过来会怎样：如果先停 WalWriter，之后 Raft 还可能因为收到 reply 去推进 commit、或者 worker 还在处理请求，那些写就会失败或丢失；如果先关连接但 Raft 还在跑，它可能选主、复制，产生没人负责的写入。

（收尾，50 秒）最后 `Logger::Event("shutdown_complete")` 然后 `return 0`。**退出码 0 是有意义的**：它代表「所有已 ACK 的写入都已经 fsync 落盘，没有待处理数据」。这一点在 P4 的崩溃注入演练里验证过——SIGTERM 后重启，已 ACK 的写一条不少。

（**加时段**：接在上面之后继续讲，可讲满 5 分钟）

为什么 handler 里只用 `volatile sig_atomic_t`：信号是异步打断的，handler 执行时主线程可能正持着某把锁，如果 handler 里去拿锁、malloc、或者写日志，就可能死锁或重入崩溃。所以只置一个标志，把复杂度留给主循环。join 顺序同样是为了避免死锁：如果先 join worker 再停 Raft，worker 可能在等 Raft 的回复，而 Raft 又在等 worker 释放的东西，互相等。最后是验证手段：光看代码不足以证明不丢数据，要用崩溃注入——写到一半发 SIGTERM 或 SIGKILL，重启后逐条比对已 ACK 的写是否都在。这也是我们 P4 演练做的事，结论是 SIGTERM 后退出码 0 且数据完整。

### 面试官可能追问

- **为什么不在信号处理器里直接清理？** 异步信号安全限制；handler 里加锁可能和主线程死锁。
- **停机慢会不会被容器 SIGKILL 杀掉？** 会，所以停机流程要快：排空队列而不是无限等待，必要时给个上限。
- **怎么验证「不丢数据」？** 崩溃注入：写到一半发 SIGTERM/SIGKILL，重启后比对已 ACK 的写是否都在。

---

## 附 A · 5 分钟把 13 张图串成一条线（开场用）

面试官说「介绍一下你这个项目」时，先讲这条线，再按需展开某张图：

> 我做的是一个基于 BusTub 的复制层，核心是 Raft 加自定义 WAL。一条写请求进来（图 1）：先在 leader 侧做 WAL 组提交落盘（图 11），再复制到多数派（图 2、图 3），拿到多数派后推进 commit 并应用状态机。读走严格 ReadIndex（图 7）：先向多数派确认权威，再等状态机追到读点。集群靠两阶段 PreVote 选举（图 4、图 5），leader 用心跳加 CheckQuorum 自我退位（图 6）来防脑裂。日志会无限增长，所以周期性打快照（图 8）并回收 WAL（图 12）；落后太多的节点走分块快照安装（图 9）追平。进程重启时按「快照 → WAL → 线程」的顺序恢复，commit 只恢复到 base（图 10）；收到 SIGTERM 时按「停写入源 → 关连接 → 排空 writer」的顺序停机（图 13），保证退出码 0 且不丢已 ACK 的数据。

## 附 B · 怎么练（时间控制）

1. **先掐表讲一遍不看稿**，录音。3 分钟讲不完的，说明主线没抓住。
2. **每张图只留 3 个关键词**写在便签上：入口函数、一个顺序约束、一个失败分支。其余全部现场组织。
3. **3 分钟版**：入口 → 主路径三步 → 一个「为什么不能换顺序」。
4. **5 分钟版**：加失败分支 + 主动抛一个权衡（例如「严格 ReadIndex 牺牲了读延迟换线性一致」）。
5. **准备一个「我不知道」的答案**：被问到没实现的部分（比如 lease read 的时钟漂移细节），说「这块我们只做了可选开关、默认关闭，因为依赖时钟有界这个假设，没有在生产验证过」——**诚实比编造加分**。

## 附 C · 跨图高频追问速查

| 追问 | 一句话答案 | 对应图 |
|---|---|---|
| 为什么先落盘再复制？ | 否则已提交条目可能被新 leader 覆盖 | 1 |
| 为什么 commit 只恢复到 base？ | WAL 尾部条目无法证明被多数派确认 | 10 |
| 回退为什么要跳着退？ | 逐条退要几万次 RPC，跨任期跳退一次搞定 | 3 |
| PreVote 解决什么？ | 防止落后节点用大 term 打断健康 leader | 4 |
| leader 怎么发现自己失去多数派？ | CheckQuorum：acks 不够且过了 3 倍宽限期就主动退位 | 6 |
| 读为什么不能直接查状态机？ | 旧 leader 可能返回过时值；要 ReadIndex + 等 apply | 7 |
| 快照为什么要多次 fsync？ | rename 不持久化目录项，保证崩溃后只有完整快照 | 8 |
| 快照传输怎么防错？ | 64KiB 分块 + CRC + 两阶段写入 + 停写窗口 | 9 |
| N 个并发写几次 fsync？ | 1 次（0.5ms 合并窗口 + 批量 AppendBatch） | 11 |
| WAL 回收的安全边界？ | 只在快照成功后、只删非活动段、只删 end<=upto | 12 |
| 停机顺序为什么重要？ | 先停写入源，再关连接，最后排空 writer | 13 |
