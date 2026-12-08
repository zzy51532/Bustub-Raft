//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replicated_wal.cpp
//
// Identification: src/legacy/replication/replicated_wal.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
// ── LEGACY（2026-11-30）：本文件是 [[deprecated]] 的进程内 Raft harness 实现，不是生产路径 ──
// 生产 = RaftNode + TcpTransport + WalWriter（见 src/replication/raft_node.cpp / wal_writer.cpp）。
// 本 TU 只被独立静态库 bustub_legacy_replication 编译，只有 test/recovery 的 legacy 回归链接它；
// 生产 target bustub 不编译、不链接（见 src/CMakeLists.txt 与 src/replication/CMakeLists.txt）。
// 读代码请跳过本文件；历史与迁移说明：docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md。

#include "legacy/replication/replicated_wal.h"

#include <random>
#include <utility>

#include "replication/hard_state.h"
#include "replication/snapshot_file.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

// P4b：本 TU 定义的是 [[deprecated]] 的 legacy harness 自身，类名在成员定义中必然出现；
// 这是"实现自己的 deprecated 类"的唯一合法现场，局部关闭告警（不扩散到其它 TU）。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif

namespace bustub::replication {

namespace {
/** TCP 模式下，本进程固定代表副本 0（其余副本是独立进程）。 */
constexpr int kLocalReplica = 0;
}  // namespace

ReplicatedWal::ReplicatedWal(int num_replicas) : num_replicas_(num_replicas) {
  replicas_.resize(num_replicas_);
  for (auto &replica : replicas_) {
    replica.next_index.assign(num_replicas_, 1);
    replica.match_index.assign(num_replicas_, 0);
  }
  const auto now = std::chrono::steady_clock::now();
  last_ack_.assign(num_replicas_, now);
  election_deadline_ = now + RandomElectionTimeout();
  leader_since_ = now;
  last_round_ = now;
}

auto ReplicatedWal::RandomElectionTimeout() -> std::chrono::milliseconds {
  // 随机化超时是避免"同时掉线、同时选举"打成平票的基本手段。
  static thread_local std::mt19937 rng{std::random_device{}()};
  std::uniform_int_distribution<int> dist(election_timeout_ms_, election_timeout_ms_ * 2);
  return std::chrono::milliseconds(dist(rng));
}

void ReplicatedWal::SetRaftTransport(RaftTransport *transport) {
  {
    std::scoped_lock lock(latch_);
    transport_ = transport;
    if (transport_ != nullptr) {
      election_deadline_ = std::chrono::steady_clock::now() + RandomElectionTimeout();
    }
  }
  if (transport != nullptr) {
    StartTicker();
  } else {
    StopTicker();
  }
}

void ReplicatedWal::StartTicker() {
  if (ticker_.joinable()) {
    return;
  }
  ticker_stop_ = false;
  ticker_ = std::thread([this]() { TickerLoop(); });
}

void ReplicatedWal::Shutdown() { StopTicker(); }

void ReplicatedWal::StopTicker() {
  ticker_stop_ = true;
  if (ticker_.joinable()) {
    ticker_.join();
  }
}

auto ReplicatedWal::LastAckAgeMs(int replica) -> long {
  std::scoped_lock lock(latch_);
  if (replica < 0 || replica >= static_cast<int>(last_ack_.size())) {
    return -1;
  }
  return static_cast<long>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - last_ack_[replica])
          .count());
}

/**
 * 心跳 + 选举 + CheckQuorum 的定时器。
 *
 * 每 10ms 醒一次：
 *   - leader：多数派最近还有回应吗？没有就退位（CheckQuorum）；
 *             距离上一次复制超过 heartbeat_ms 就发一轮空 AppendEntries 当心跳；
 *   - follower：选举超时到了就发起 RPC 选举。
 */
void ReplicatedWal::TickerLoop() {
  while (!ticker_stop_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (ticker_stop_.load()) {
      break;
    }

    bool heartbeat = false;
    bool elect = false;
    {
      std::scoped_lock lock(latch_);
      const auto now = std::chrono::steady_clock::now();
      if (leader_ == kLocalReplica && replicas_[kLocalReplica].alive) {
        int acks = 1;
        for (int i = 0; i < num_replicas_; i++) {
          if (i == leader_ || !replicas_[i].alive) {
            continue;
          }
          if (now - last_ack_[i] <= std::chrono::milliseconds(election_timeout_ms_)) {
            acks++;
          }
        }
        const bool within_grace = (now - leader_since_) < std::chrono::milliseconds(election_timeout_ms_);
        if (!within_grace && acks < Quorum()) {
          // CheckQuorum：多数派失联，旧 leader 必须退位，避免继续提供陈旧读。
          leader_ = -1;
          replicas_[kLocalReplica].role = Role::FOLLOWER;
          election_deadline_ = now + RandomElectionTimeout();
        } else if (now - last_round_ >= std::chrono::milliseconds(heartbeat_ms_)) {
          heartbeat = true;
        }
      } else if (now >= election_deadline_) {
        elect = true;
      }
    }

    if (heartbeat) {
      ReplicateRoundTcp();
    }
    if (elect) {
      ElectLeaderOverRpc();
    }
  }
}

auto ReplicatedWal::ElectLeaderOverRpc() -> int {
  if (transport_ == nullptr) {
    return -1;
  }
  const auto reset_deadline = [this]() {
    std::scoped_lock lock(latch_);
    election_deadline_ = std::chrono::steady_clock::now() + RandomElectionTimeout();
  };

  int term = 0;
  int last_index = 0;
  int last_term = 0;
  {
    std::scoped_lock lock(latch_);
    if (!replicas_[kLocalReplica].alive) {
      return -1;
    }
    const auto &local = replicas_[kLocalReplica];
    term = local.current_term + 1;
    last_index = local.LastLogIndex();
    last_term = local.LastLogTerm();
  }

  // PreVote：先问"我有没有可能拿到多数派"，拿到才真正抬任期。
  if (pre_vote_) {
    int grants = 1;
    for (int i = 0; i < num_replicas_; i++) {
      if (i == kLocalReplica) {
        continue;
      }
      {
        std::scoped_lock lock(latch_);
        if (!replicas_[i].alive) {
          continue;
        }
      }
      RequestVoteRequest request;
      request.term = term;
      request.candidate_id = kLocalReplica;
      request.last_log_index = last_index;
      request.last_log_term = last_term;
      request.pre_vote = true;
      RequestVoteReply reply;
      if (!transport_->RequestVote(i, request, &reply)) {
        continue;
      }
      if (reply.granted) {
        grants++;
      } else if (reply.term >= term) {
        reset_deadline();
        return -1;  // 有人任期更高：别打断它
      }
    }
    if (grants < Quorum()) {
      reset_deadline();
      return -1;
    }
  }

  // 正式投票：先把自己的 term/vote 落盘，再发 RequestVote。
  {
    std::scoped_lock lock(latch_);
    auto &local = replicas_[kLocalReplica];
    local.current_term = term;
    local.voted_for = kLocalReplica;
    if (hard_state_ != nullptr && !hard_state_->Save(term, kLocalReplica, nullptr)) {
      reset_deadline();
      return -1;
    }
  }

  int votes = 1;
  for (int i = 0; i < num_replicas_; i++) {
    if (i == kLocalReplica) {
      continue;
    }
    {
      std::scoped_lock lock(latch_);
      if (!replicas_[i].alive) {
        continue;
      }
    }
    RequestVoteRequest request;
    request.term = term;
    request.candidate_id = kLocalReplica;
    request.last_log_index = last_index;
    request.last_log_term = last_term;
    request.pre_vote = false;
    RequestVoteReply reply;
    if (!transport_->RequestVote(i, request, &reply)) {
      continue;
    }
    if (reply.granted) {
      votes++;
    } else if (reply.term > term) {
      std::scoped_lock lock(latch_);
      replicas_[kLocalReplica].current_term = reply.term;
      if (hard_state_ != nullptr) {
        hard_state_->Save(reply.term, -1, nullptr);
      }
      election_deadline_ = std::chrono::steady_clock::now() + RandomElectionTimeout();
      return -1;
    }
  }

  if (votes < Quorum()) {
    reset_deadline();
    return -1;
  }

  {
    std::scoped_lock lock(latch_);
    auto &local = replicas_[kLocalReplica];
    local.role = Role::LEADER;
    leader_ = kLocalReplica;
    for (int i = 0; i < num_replicas_; ++i) {
      local.next_index[i] = local.LastLogIndex() + 1;
      local.match_index[i] = 0;
    }
    leader_since_ = std::chrono::steady_clock::now();
    last_round_ = leader_since_;
    last_ack_[kLocalReplica] = leader_since_;
    elections_++;
  }
  return kLocalReplica;
}

auto ReplicatedWal::AliveCountLocked() const -> int {
  int alive = 0;
  for (const auto &replica : replicas_) {
    if (replica.alive) {
      alive++;
    }
  }
  return alive;
}

auto ReplicatedWal::AliveCount() -> int {
  std::scoped_lock lock(latch_);
  return AliveCountLocked();
}

auto ReplicatedWal::Elections() -> int {
  std::scoped_lock lock(latch_);
  return elections_;
}

auto ReplicatedWal::ReplicationRounds() -> int {
  std::scoped_lock lock(latch_);
  return replicate_rounds_;
}

auto ReplicatedWal::LeaderId() -> int {
  std::scoped_lock lock(latch_);
  return leader_;
}

auto ReplicatedWal::CurrentTerm() -> int {
  std::scoped_lock lock(latch_);
  if (leader_ >= 0 && replicas_[leader_].alive) {
    return replicas_[leader_].current_term;
  }
  int term = 0;
  for (const auto &replica : replicas_) {
    if (replica.alive) {
      term = std::max(term, replica.current_term);
    }
  }
  return term;
}

auto ReplicatedWal::LogSize(int replica) -> int {
  std::scoped_lock lock(latch_);
  return replicas_[replica].LastLogIndex();
}

auto ReplicatedWal::CommitIndex(int replica) -> int {
  std::scoped_lock lock(latch_);
  return replicas_[replica].commit_index;
}

auto ReplicatedWal::CommittedLsnLocked() -> lsn_t {
  lsn_t max_lsn = INVALID_LSN;
  for (const auto &replica : replicas_) {
    if (!replica.alive) {
      continue;
    }
    // 前缀可能已经被压缩掉了，它最后一条的 lsn 单独记在 compacted_lsn 里。
    max_lsn = std::max(max_lsn, replica.compacted_lsn);
    for (int index = std::max(1, replica.log.BaseIndex() + 1); index <= replica.commit_index; ++index) {
      max_lsn = std::max(max_lsn, replica.log.EntryAt(index).lsn);
    }
  }
  return max_lsn;
}

auto ReplicatedWal::CommittedLsn() -> lsn_t {
  std::scoped_lock lock(latch_);
  return CommittedLsnLocked();
}

/**
 * Block until the entry carrying `lsn` is committed on a majority.
 * In synchronous mode this is already true when Append returns, so it is cheap.
 */
auto ReplicatedWal::WaitCommittedLsn(lsn_t lsn, int timeout_ms) -> bool {
  if (lsn == INVALID_LSN) {
    return true;
  }
  std::unique_lock<std::mutex> lock(latch_);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (CommittedLsnLocked() < lsn) {
    if (commit_cv_.wait_until(lock, deadline) == std::cv_status::timeout && CommittedLsnLocked() < lsn) {
      return false;
    }
  }
  return true;
}

/** Background worker for asynchronous mode: batch-replicate pending entries and advance commit. */
void ReplicatedWal::WorkerLoop() {
  std::unique_lock<std::mutex> lock(latch_);
  while (!stop_) {
    // 没活就睡在条件变量上（不空转）；有 Append 进来后，只等一个 1ms 的
    // group-commit 窗口，把窗口内的多条记录合并进同一轮复制。
    cv_.wait(lock, [this] { return stop_ || dirty_; });
    if (stop_) {
      break;
    }
    cv_.wait_for(lock, std::chrono::milliseconds(1), [this] { return stop_; });
    if (stop_) {
      break;
    }
    dirty_ = false;

    if (leader_ < 0 || !replicas_[leader_].alive) {
      leader_ = -1;
      if (ElectLeaderLocked() < 0) {
        continue;
      }
    }
    const bool use_tcp = (transport_ != nullptr);

    // 复制期间不持锁：TCP 发送由 ReplicateRoundTcp 自己"加锁组包 → 放锁发送 → 加锁应用"。
    lock.unlock();
    if (use_tcp) {
      ReplicateRoundTcp();
    } else {
      {
        std::scoped_lock inner(latch_);
        ReplicateRoundInMemoryLocked();
        commit_cv_.notify_all();
      }
      FlushCommitted();
    }
    lock.lock();
  }
}

void ReplicatedWal::SetAsync(bool async) {
  std::unique_lock<std::mutex> lock(latch_);
  if (async == async_) {
    return;
  }
  async_ = async;
  if (async_) {
    stop_ = false;
    worker_ = std::thread([this]() { WorkerLoop(); });
    return;
  }
  stop_ = true;
  lock.unlock();
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
}

ReplicatedWal::~ReplicatedWal() {
  StopTicker();
  {
    std::scoped_lock lock(latch_);
    stop_ = true;
  }
  cv_.notify_all();
  if (worker_.joinable()) {
    worker_.join();
  }
  writer_.reset();  // 先停组提交线程，再让调用方关闭 WalFile
}

/**
 * Elect a leader among the live replicas.
 *
 * The candidate is the live replica whose log is the most up-to-date
 * (§5.4.1 ordering: higher last term wins, then longer log). It bumps the term
 * to max(term)+1, votes for itself, and every live voter grants the vote iff
 * the candidate's log is at least as up-to-date as its own. A majority wins.
 *
 * Caller must hold latch_.
 */
auto ReplicatedWal::ElectLeaderLocked() -> int {
  int candidate = -1;
  for (int i = 0; i < num_replicas_; ++i) {
    if (!replicas_[i].alive) {
      continue;
    }
    if (candidate == -1 || replicas_[i].LastLogTerm() > replicas_[candidate].LastLogTerm() ||
        (replicas_[i].LastLogTerm() == replicas_[candidate].LastLogTerm() &&
         replicas_[i].LastLogIndex() > replicas_[candidate].LastLogIndex())) {
      candidate = i;
    }
  }
  if (candidate == -1) {
    return -1;
  }

  int max_term = 0;
  for (const auto &replica : replicas_) {
    max_term = std::max(max_term, replica.current_term);
  }

  auto &cand = replicas_[candidate];
  cand.current_term = max_term + 1;
  cand.voted_for = candidate;

  int votes = 1;  // vote for self
  for (int i = 0; i < num_replicas_; ++i) {
    if (i == candidate || !replicas_[i].alive) {
      continue;
    }
    auto &voter = replicas_[i];
    if (voter.current_term < cand.current_term) {
      voter.current_term = cand.current_term;
      voter.voted_for = -1;
    }
    const bool up_to_date = cand.LastLogTerm() > voter.LastLogTerm() ||
                            (cand.LastLogTerm() == voter.LastLogTerm() && cand.LastLogIndex() >= voter.LastLogIndex());
    if (up_to_date) {
      voter.voted_for = candidate;
      votes++;
    }
  }

  elections_++;
  if (votes < Quorum()) {
    return -1;
  }

  leader_ = candidate;
  cand.role = Role::LEADER;
  for (int i = 0; i < num_replicas_; ++i) {
    cand.next_index[i] = cand.LastLogIndex() + 1;
    cand.match_index[i] = 0;
  }
  return candidate;
}

/**
 * In-memory AppendEntries: `leader` 和 `follower` 的日志都在本进程里，
 * 直接改结构，不涉及网络。TCP 模式走 Prepare/Apply 两阶段（见下）。
 *
 * Caller must hold latch_.
 */
auto ReplicatedWal::ReplicateLocked(int leader, int follower) -> bool {
  auto &ldr = replicas_[leader];
  auto &fol = replicas_[follower];

  if (!fol.alive) {
    return false;
  }

  replicate_rounds_++;  // 批量效果指标：一次 round 可以携带多条未复制条目

  // Any leader with a higher term forces the follower to adopt that term.
  if (ldr.current_term > fol.current_term) {
    fol.current_term = ldr.current_term;
    fol.voted_for = -1;
  }

  int next = ldr.next_index[follower];
  next = std::max(1, std::min(next, ldr.LastLogIndex() + 1));
  const int prev = next - 1;

  // Log matching check: the follower must have an entry at `prev` with the
  // leader's term for that index.
  if (prev > fol.LastLogIndex()) {
    // Follower's log is too short: jump to its end (XLen).
    ldr.next_index[follower] = fol.LastLogIndex() + 1;
    return false;
  }
  if (fol.log.TermAt(prev) != ldr.log.TermAt(prev)) {
    // Term conflict: back off (XTerm/XIndex fast backoff, then fall back to a
    // plain decrement for terms the leader does not know about).
    const int x_term = fol.log.TermAt(prev);
    int x_index = prev;
    while (x_index > fol.log.BaseIndex() + 1 && fol.log.TermAt(x_index - 1) == x_term) {
      x_index--;
    }
    int last_of_x_term = -1;
    for (int i = ldr.LastLogIndex(); i > ldr.log.BaseIndex(); --i) {
      if (ldr.log.TermAt(i) == x_term) {
        last_of_x_term = i;
        break;
      }
    }
    ldr.next_index[follower] = (last_of_x_term != -1) ? last_of_x_term + 1 : x_index;
    return false;
  }

  // Append (and truncate on conflict), exactly like the paper's AppendEntries.
  for (int index = next; index <= ldr.LastLogIndex(); ++index) {
    if (index <= fol.LastLogIndex()) {
      if (fol.log.TermAt(index) != ldr.log.TermAt(index)) {
        fol.log.TruncateFrom(index);
        fol.log.Append(ldr.log.EntryAt(index));
      }
    } else {
      fol.log.Append(ldr.log.EntryAt(index));
    }
  }
  if (fol.current_term < ldr.current_term) {
    fol.current_term = ldr.current_term;
  }
  ldr.match_index[follower] = ldr.LastLogIndex();
  ldr.next_index[follower] = ldr.match_index[follower] + 1;

  // Propagate the commit index (AppendEntries carries leaderCommit).
  fol.commit_index = std::max(fol.commit_index, std::min(ldr.commit_index, fol.LastLogIndex()));
  return true;
}

/**
 * 锁内：把这一轮要发的 AppendEntries 内容拷出来。
 * 只读 replicas_，不改 next/match，所以在锁外发送期间日志继续追加是安全的。
 */
void ReplicatedWal::PrepareAppendLocked(int leader, int follower, PendingAppend *pending) {
  auto &ldr = replicas_[leader];
  pending->leader = leader;
  pending->follower = follower;
  pending->leader_term = ldr.current_term;

  const int next = std::max(1, std::min(ldr.next_index[follower], ldr.LastLogIndex() + 1));
  const int prev = next - 1;
  pending->prev_log_index = prev;
  pending->prev_log_term = ldr.log.TermAt(prev);
  pending->leader_commit = ldr.commit_index;
  pending->entries = ldr.log.Slice(next, ldr.LastLogIndex());
}

/**
 * 锁内：应用回复。两处校验防止"过期回复"污染状态：
 *   - leader 可能已经换人（leader_ != pending->leader）；
 *   - 任期可能已经变了（ldr.current_term != pending->leader_term）。
 * 任一不满足就丢弃这次回复——Raft 会在新任期重发。
 */
void ReplicatedWal::ApplyAppendReplyLocked(PendingAppend *pending) {
  if (leader_ < 0 || pending->leader != leader_) {
    return;
  }
  auto &ldr = replicas_[pending->leader];
  if (ldr.current_term != pending->leader_term) {
    return;
  }
  if (pending->reply_term > ldr.current_term) {
    ldr.current_term = pending->reply_term;
    ldr.voted_for = -1;
    ldr.role = Role::FOLLOWER;
    leader_ = -1;
    return;
  }
  const int follower = pending->follower;
  last_ack_[follower] = std::chrono::steady_clock::now();
  if (pending->reply_success) {
    ldr.match_index[follower] = std::max(ldr.match_index[follower], pending->match_index);
    ldr.next_index[follower] = ldr.match_index[follower] + 1;
    return;
  }
  // 快速回退（XTerm/XIndex/XLen 三 Case）
  if (pending->x_len > 0 && pending->x_term == 0) {
    ldr.next_index[follower] = pending->x_len;
  } else if (pending->x_term != 0) {
    int last_of_x_term = -1;
    for (int i = ldr.LastLogIndex(); i > ldr.log.BaseIndex(); --i) {
      if (ldr.log.TermAt(i) == pending->x_term) {
        last_of_x_term = i;
        break;
      }
    }
    ldr.next_index[follower] = (last_of_x_term != -1) ? last_of_x_term + 1 : pending->x_index;
  }
  if (ldr.next_index[follower] < 1) {
    ldr.next_index[follower] = 1;
  }
}

/**
 * 一轮 TCP 复制：锁内组包 → 锁外发送 → 锁内应用 + 推进 commit。
 *
 * 这是"把网络 IO 移出锁"的核心：发送期间不持 latch_，慢节点只拖慢它自己的
 * 那一轮，不会卡住其他线程的 Append / 状态查询。
 */
void ReplicatedWal::ReplicateRoundTcp() {
  std::vector<PendingAppend> pending;
  std::vector<int> need_snapshot;
  {
    std::scoped_lock lock(latch_);
    if (transport_ == nullptr || leader_ < 0 || !replicas_[leader_].alive) {
      return;
    }
    for (int follower = 0; follower < num_replicas_; ++follower) {
      if (follower == leader_ || !replicas_[follower].alive) {
        continue;
      }
      // follower 需要的条目已经被压缩进快照：只能整份发快照，不能逐条 AppendEntries。
      if (replicas_[leader_].log.BaseIndex() > 0 &&
          replicas_[leader_].next_index[follower] <= replicas_[leader_].log.BaseIndex()) {
        need_snapshot.push_back(follower);
        continue;
      }
      PendingAppend snapshot;
      PrepareAppendLocked(leader_, follower, &snapshot);
      pending.push_back(std::move(snapshot));
    }
  }

  for (int follower : need_snapshot) {
    SendSnapshotTo(follower);
  }

  {
    std::scoped_lock lock(latch_);
    last_round_ = std::chrono::steady_clock::now();
  }

  // ---- 锁外：真正的 socket 往返 ----
  for (auto &item : pending) {
    AppendEntriesRequest request;
    request.term = item.leader_term;
    request.leader_id = item.leader;
    request.prev_log_index = item.prev_log_index;
    request.prev_log_term = item.prev_log_term;
    request.leader_commit = item.leader_commit;
    request.entries = item.entries;

    AppendEntriesReply reply;
    item.ok = transport_->SendAppendEntries(item.follower, request, &reply);
    if (item.ok) {
      item.reply_term = reply.term;
      item.reply_success = reply.success;
      item.x_term = reply.x_term;
      item.x_index = reply.x_index;
      item.x_len = reply.x_len;
      item.match_index = reply.match_index;
    }
  }

  {
    // ---- 锁内：应用回复、推进 commit ----
    std::scoped_lock lock(latch_);
    for (auto &item : pending) {
      if (!item.ok) {
        continue;  // 网络失败等同丢包，下一轮重试
      }
      replicate_rounds_++;
      ApplyAppendReplyLocked(&item);
    }
    if (leader_ >= 0 && replicas_[leader_].alive) {
      AdvanceCommitLocked(leader_);
    }
    commit_cv_.notify_all();
  }
  FlushCommitted();  // 锁外组提交：fsync 不再挡住复制主路径
}

/** 一轮全内存复制（测试用，不涉及网络）。Caller must hold latch_. */
void ReplicatedWal::ReplicateRoundInMemoryLocked() {
  if (leader_ < 0 || !replicas_[leader_].alive) {
    return;
  }
  for (int follower = 0; follower < num_replicas_; ++follower) {
    if (follower != leader_ && replicas_[follower].alive) {
      ReplicateLocked(leader_, follower);
    }
  }
  AdvanceCommitLocked(leader_);
}

/** Advance the leader's commitIndex once a majority of live replicas has an entry. Caller holds latch_. */
void ReplicatedWal::AdvanceCommitLocked(int leader) {
  auto &ldr = replicas_[leader];
  for (int index = ldr.LastLogIndex(); index > ldr.commit_index; --index) {
    // Only entries from the leader's current term may be committed directly.
    if (ldr.log.TermAt(index) != ldr.current_term) {
      continue;
    }
    int count = 1;  // the leader itself
    for (int i = 0; i < num_replicas_; ++i) {
      if (i == leader || !replicas_[i].alive) {
        continue;
      }
      if (ldr.match_index[i] >= index) {
        count++;
      }
    }
    if (count >= Quorum()) {
      ldr.commit_index = index;
      break;
    }
  }
  // Push the new commit index to every live follower so that its state machine
  // (and CommittedLsn()) observes committed entries too.
  for (auto &replica : replicas_) {
    if (replica.alive) {
      replica.commit_index = std::max(replica.commit_index, std::min(ldr.commit_index, replica.LastLogIndex()));
    }
  }
}

auto ReplicatedWal::RecoverFromStorage(std::string *error) -> bool {
  std::vector<WalEntry> snapshot_entries;
  std::vector<WalEntry> wal_entries;
  int base_index = 0;
  int base_term = 0;

  if (snapshot_file_ != nullptr && snapshot_file_->Exists()) {
    if (!snapshot_file_->Read(&base_index, &base_term, &snapshot_entries, error)) {
      return false;
    }
  }
  if (wal_storage_ != nullptr) {
    // 让分段后端知道快照覆盖到哪：它只返回 base+1 之后的尾部。
    if (base_index < wal_storage_->BaseIndex()) {
      if (error != nullptr) {
        *error = "snapshot is older than the compacted wal";
      }
      return false;
    }
    wal_storage_->SetBaseIndex(base_index);
    if (!wal_storage_->Recover(&wal_entries, error)) {
      return false;
    }
  }
  if (base_index > 0 && static_cast<int>(snapshot_entries.size()) != base_index) {
    if (error != nullptr) {
      *error = "snapshot entry count does not match last_index";
    }
    return false;
  }

  std::scoped_lock lock(latch_);
  for (auto &replica : replicas_) {
    replica.log.ResetToBase(base_index, base_term);
    replica.log.Append(wal_entries);
    replica.compacted_lsn = snapshot_entries.empty() ? INVALID_LSN : snapshot_entries.back().lsn;
    // leader 的 WAL 只持久化已提交条目，所以恢复出来的尾部也是已提交的。
    replica.commit_index = replica.log.LastIndex();
  }
  persisted_index_ = base_index + static_cast<int>(wal_entries.size());
  leader_ = -1;  // 恢复后重新选主
  return true;
}

auto ReplicatedWal::BuildSnapshotRequestLocked(std::vector<WalEntry> *entries, int *last_index, int *last_term)
    -> bool {
  if (leader_ < 0 || !replicas_[leader_].alive) {
    return false;
  }
  const auto &ldr = replicas_[leader_];
  const int up_to = std::min(ldr.commit_index, ldr.LastLogIndex());
  *last_index = up_to;
  *last_term = up_to > 0 ? ldr.log.TermAt(up_to) : 0;
  *entries = ldr.log.Slice(ldr.log.BaseIndex() + 1, up_to);  // 只取内存里的尾部
  return true;
}

auto ReplicatedWal::CreateSnapshot() -> Snapshot {
  Snapshot snapshot;
  int base = 0;
  {
    std::scoped_lock lock(latch_);
    if (leader_ < 0 || !replicas_[leader_].alive) {
      return snapshot;
    }
    base = replicas_[leader_].log.BaseIndex();
    if (!BuildSnapshotRequestLocked(&snapshot.entries, &snapshot.last_index, &snapshot.last_term)) {
      return snapshot;
    }
  }
  if (base > 0 && snapshot_file_ != nullptr) {
    // 前缀已经压缩进快照文件：把它读回来拼在尾部前面。
    std::vector<WalEntry> prefix;
    int file_index = 0;
    int file_term = 0;
    if (!snapshot_file_->Read(&file_index, &file_term, &prefix, nullptr)) {
      return Snapshot{};
    }
    prefix.insert(prefix.end(), snapshot.entries.begin(), snapshot.entries.end());
    snapshot.entries = std::move(prefix);
  }
  return snapshot;
}

auto ReplicatedWal::CompactCommitted() -> int {
  if (snapshot_file_ == nullptr) {
    return -1;
  }
  std::vector<WalEntry> prefix;
  int up_to = 0;
  int up_to_term = 0;
  int base = 0;
  {
    std::scoped_lock lock(latch_);
    if (leader_ < 0 || !replicas_[leader_].alive) {
      return -1;
    }
    auto &ldr = replicas_[leader_];
    base = ldr.log.BaseIndex();
    up_to = std::min(ldr.commit_index, ldr.LastLogIndex());
    if (up_to <= base) {
      return -1;
    }
    prefix = ldr.log.Slice(base + 1, up_to);
    up_to_term = ldr.log.TermAt(up_to);
  }
  if (base > 0) {
    std::vector<WalEntry> old_prefix;
    int file_index = 0;
    int file_term = 0;
    if (!snapshot_file_->Read(&file_index, &file_term, &old_prefix, nullptr)) {
      return -1;
    }
    old_prefix.insert(old_prefix.end(), prefix.begin(), prefix.end());
    prefix.swap(old_prefix);
  }
  if (!snapshot_file_->Write(up_to, up_to_term, prefix, nullptr)) {
    return -1;
  }
  {
    std::scoped_lock lock(latch_);
    auto &ldr = replicas_[leader_];
    ldr.compacted_lsn = prefix.empty() ? ldr.compacted_lsn : prefix.back().lsn;
    ldr.log.CompactTo(up_to);
  }

  // WAL 截断：快照已经覆盖 1..up_to，WAL 只保留 up_to 之后的尾部。
  // 这样磁盘占用不再随写入线性增长，重启时也只需要读快照 + 小尾部。
  if (writer_ != nullptr) {
    // 与 FlushCommitted 串行：否则"算完尾部、还没 Reset"的窗口里，
    // 另一个线程可能把同一段尾部再追加一遍。
    std::scoped_lock flush(wal_flush_mutex_);
    std::vector<WalEntry> tail;
    int tail_end = 0;
    {
      std::scoped_lock lock(latch_);
      auto &ldr = replicas_[leader_];
      tail_end = ldr.LastLogIndex();
      tail = ldr.log.Slice(up_to + 1, tail_end);
    }
    // 只重写尾部：快照覆盖的旧段整段丢弃，不重写、不复制。
    if (!writer_->ResetAtBase(up_to, tail, nullptr)) {
      std::scoped_lock lock(latch_);
      persist_errors_++;
      return -1;
    }
    std::scoped_lock lock(latch_);
    persisted_index_ = tail_end;
  }
  return up_to;
}

auto ReplicatedWal::InMemoryLogSize() -> std::size_t {
  std::scoped_lock lock(latch_);
  // 恢复之后 leader_ 还是 -1，所以这里看本地副本，而不是 leader。
  return replicas_.empty() ? 0 : replicas_[0].log.Size();
}

auto ReplicatedWal::CompactedIndex() -> int {
  std::scoped_lock lock(latch_);
  return replicas_.empty() ? 0 : replicas_[0].log.BaseIndex();
}

auto ReplicatedWal::SendSnapshotTo(int follower) -> bool {
  if (transport_ == nullptr || follower < 0 || follower >= num_replicas_) {
    return false;
  }
  const auto snapshot = CreateSnapshot();
  if (snapshot.last_index <= 0) {
    return true;  // 没有可发的
  }
  SnapshotRequest request;
  request.last_index = snapshot.last_index;
  request.last_term = snapshot.last_term;
  request.entries = snapshot.entries;

  SnapshotReply reply;
  if (!transport_->InstallSnapshot(follower, request, &reply)) {
    return false;
  }
  std::scoped_lock lock(latch_);
  if (reply.term > replicas_[kLocalReplica].current_term) {
    replicas_[kLocalReplica].current_term = reply.term;
    if (hard_state_ != nullptr) {
      hard_state_->Save(reply.term, -1, nullptr);
    }
  }
  if (!reply.success) {
    return false;
  }
  replicas_[kLocalReplica].match_index[follower] = snapshot.last_index;
  replicas_[kLocalReplica].next_index[follower] = snapshot.last_index + 1;
  last_ack_[follower] = std::chrono::steady_clock::now();
  return true;
}

void ReplicatedWal::SetWalStorage(WalStorage *wal_storage) {
  wal_storage_ = wal_storage;
  writer_.reset();
  if (wal_storage_ != nullptr) {
    writer_ = std::make_unique<WalWriter>(wal_storage_);
    writer_->Start(nullptr);
  }
}

void ReplicatedWal::SetWalFile(WalFile *wal_file) { SetWalStorage(wal_file); }

auto ReplicatedWal::WalFsyncCount() -> std::uint64_t {
  std::scoped_lock lock(latch_);
  return writer_ == nullptr ? 0 : writer_->FsyncCount();
}

/** 取"已提交但未落盘"的日志副本；返回这批的最后一个下标（-1 = 没有要写的）。 */
auto ReplicatedWal::SnapshotPersistableLocked(std::vector<WalEntry> *entries) -> int {
  if (leader_ < 0 || !replicas_[leader_].alive) {
    return -1;
  }
  const auto &ldr = replicas_[leader_];
  const int up_to = std::min(ldr.commit_index, ldr.LastLogIndex());
  for (int index = std::max(persisted_index_ + 1, ldr.log.BaseIndex() + 1); index <= up_to; ++index) {
    entries->push_back(ldr.log.EntryAt(index));
  }
  return entries->empty() ? -1 : up_to;
}

void ReplicatedWal::FlushCommitted() {
  if (writer_ == nullptr) {
    return;
  }
  // 见成员注释：这一段必须整体串行，否则同一区间会被写两遍。
  std::scoped_lock flush(wal_flush_mutex_);
  std::vector<WalEntry> entries;
  int up_to = -1;
  {
    std::scoped_lock lock(latch_);
    up_to = SnapshotPersistableLocked(&entries);
  }
  if (up_to < 0) {
    return;
  }
  if (!writer_->AppendBatch(entries, nullptr)) {
    std::scoped_lock lock(latch_);
    persist_errors_++;
    return;
  }
  std::scoped_lock lock(latch_);
  persisted_index_ = std::max(persisted_index_, up_to);
}

void ReplicatedWal::RestoreFrom(const std::vector<WalEntry> &entries) {
  std::scoped_lock lock(latch_);
  for (auto &replica : replicas_) {
    replica.log.ResetToFull(entries);
    replica.compacted_lsn = INVALID_LSN;
    replica.commit_index = static_cast<int>(entries.size());
    if (!entries.empty()) {
      replica.current_term = std::max(replica.current_term, entries.back().term);
    }
  }
  persisted_index_ = static_cast<int>(entries.size());
  leader_ = -1;  // 恢复后重新选主，由第一次 Append/worker 触发
}

auto ReplicatedWal::PersistErrors() -> int {
  std::scoped_lock lock(latch_);
  return persist_errors_;
}

auto ReplicatedWal::PersistedIndex() -> int {
  std::scoped_lock lock(latch_);
  return persisted_index_;
}

auto ReplicatedWal::Append(const std::string &payload, lsn_t lsn) -> int {
  return AppendInternal(payload, lsn, -1, -1);
}

auto ReplicatedWal::AppendWithSeq(std::int64_t client_id, std::int64_t seq, const std::string &payload, lsn_t lsn)
    -> int {
  return AppendInternal(payload, lsn, client_id, seq);
}

auto ReplicatedWal::AppendInternal(const std::string &payload, lsn_t lsn, std::int64_t client_id, std::int64_t seq)
    -> int {
  const bool dedup_enabled = client_id >= 0 && seq >= 0;
  if (transport_ != nullptr) {
    bool need_election = false;
    {
      std::scoped_lock lock(latch_);
      need_election = leader_ < 0 || !replicas_[leader_].alive;
    }
    if (need_election) {
      ElectLeaderOverRpc();
    }
  }

  int index = -1;
  {
    std::scoped_lock lock(latch_);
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

    if (leader_ < 0 || !replicas_[leader_].alive) {
      leader_ = -1;
      if (transport_ != nullptr) {
        return -1;  // TCP 模式的选举已经在锁外走过 RPC，这里还没选出来就是没有多数派
      }
      if (ElectLeaderLocked() < 0) {
        return -1;  // no majority, no leader
      }
    }

    auto &ldr = replicas_[leader_];
    WalEntry entry;
    entry.term = ldr.current_term;
    entry.lsn = lsn;
    entry.payload = payload;
    ldr.log.Append(entry);
    index = ldr.LastLogIndex();

    if (async_) {
      // 异步模式（提交队列）：只入队并唤醒 worker，worker 在 1ms 窗口后批量复制。
      // 代价：Append 不再代表 durable，且提交延迟最多增加一个窗口（1ms）。
      dirty_ = true;
      cv_.notify_one();
      if (dedup_enabled) {
        dedup_[client_id][seq] = index;
      }
      return index;
    }
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
  while (true) {
    if (transport_ != nullptr) {
      ReplicateRoundTcp();  // 锁内组包 → 锁外发送 → 锁内应用（内部已组提交）
    } else {
      {
        std::scoped_lock lock(latch_);
        ReplicateRoundInMemoryLocked();
      }
      FlushCommitted();
    }

    bool committed = false;
    {
      std::scoped_lock lock(latch_);
      if (leader_ < 0 || !replicas_[leader_].alive) {
        return -1;
      }
      committed = replicas_[leader_].commit_index >= index;
      if (!committed && AliveCountLocked() < Quorum()) {
        return -1;  // cannot promise durability without a majority
      }
    }
    if (committed) {
      // 再发一轮，把刚推进的 leaderCommit 顺带传给 follower
      // （真实 Raft 由下一次心跳携带 leaderCommit 完成这件事）。
      if (transport_ != nullptr) {
        ReplicateRoundTcp();
      } else {
        {
          std::scoped_lock lock(latch_);
          ReplicateRoundInMemoryLocked();
        }
        FlushCommitted();
      }
      if (dedup_enabled) {
        std::scoped_lock lock(latch_);
        dedup_[client_id][seq] = index;
      }
      return index;
    }
    if (std::chrono::steady_clock::now() > deadline) {
      return -1;
    }
  }
}

void ReplicatedWal::KillReplica(int id) {
  std::scoped_lock lock(latch_);
  if (id < 0 || id >= num_replicas_) {
    return;
  }
  replicas_[id].alive = false;
  replicas_[id].role = Role::FOLLOWER;
  if (leader_ == id) {
    leader_ = -1;
  }
  dirty_ = true;
  cv_.notify_one();
}

void ReplicatedWal::RestartReplica(int id) {
  std::scoped_lock lock(latch_);
  if (id < 0 || id >= num_replicas_) {
    return;
  }
  replicas_[id].alive = true;
  replicas_[id].role = Role::FOLLOWER;
  dirty_ = true;
  cv_.notify_one();
}

void ReplicatedWal::KillLeader() {
  std::scoped_lock lock(latch_);
  if (leader_ >= 0) {
    replicas_[leader_].alive = false;
    replicas_[leader_].role = Role::FOLLOWER;
    leader_ = -1;
  }
  dirty_ = true;
  cv_.notify_one();
}

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
