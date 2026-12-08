//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// dst_sim.h
//
// Identification: test/recovery/dst_sim.h
//
// 确定性模拟测试（DST）的 Raft 模拟器：
//   - 单线程：所有"并发"都变成事件队列；
//   - 虚拟时钟：每个事件有自己的时间，不 sleep、不依赖真实调度；
//   - 虚拟网络：可丢包、可延迟、可单向分区（矩阵）；
//   - 虚拟磁盘：fsync 语义被简化为"立即持久"，崩溃可注入"丢最后一条"（torn write）；
//   - 种子驱动：同一个种子 → 完全相同的事件序列（可复现）。
//
// 它模拟的是**协议状态机**，不是 socket 实现：真实 TcpTransport/线程路径由
// P4/P5 的进程级测试覆盖。DST 补的是"任意交错 + 可复现"这一层。
//
// 为控制体积，这里没有实现快照/PreVote/CheckQuorum：只保留
// 选举、日志复制、多数派提交、崩溃恢复、分区。设计文档 §5.12 写明了这个边界。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <queue>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "replication/log_store.h"
#include "replication/state_machine.h"
#include "replication/wal_entry.h"

namespace bustub::replication::dst {

enum class SimRole { kFollower, kCandidate, kLeader };

struct SimConfig {
  int nodes{3};
  int64_t tick_ms{5};
  int64_t heartbeat_ms{30};
  int64_t election_min_ms{120};
  int64_t election_max_ms{240};
  int64_t rpc_delay_ms{4};
  double drop_probability{0.0};  // 每条消息独立丢包
  std::size_t max_events{2000000};
};

struct SimMessage {
  enum class Type { kAppendEntries, kAppendReply, kRequestVote, kVoteReply };

  Type type{Type::kAppendEntries};
  int from{0};
  int to{0};
  int term{0};
  int leader_id{0};
  int prev_index{0};
  int prev_term{0};
  int leader_commit{0};
  std::vector<WalEntry> entries;
  bool success{false};
  int match_index{0};
  int x_term{0};
  int x_index{0};
  int x_len{0};
  bool granted{false};
};

struct SimNode {
  int id{0};
  bool alive{true};
  SimRole role{SimRole::kFollower};
  int term{0};
  int voted_for{-1};
  int leader_id{-1};
  LogStore log;
  int commit{0};
  int last_applied{0};
  std::map<int, int> next_index;
  std::map<int, int> match_index;
  int64_t election_deadline{0};
  int64_t heartbeat_deadline{0};

  // 持久化状态（模拟磁盘）：崩溃后从它恢复
  std::vector<WalEntry> durable_log;
  int durable_term{0};
  int durable_vote{-1};

  std::unique_ptr<KvStateMachine> state_machine;
  std::mt19937_64 rng;
};

/** 把日志条目转成 KvStateMachine 能消化的 payload（模拟客户端写的是 "k=value"）。 */
inline auto ToEntry(int term, int index, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = index;
  entry.payload = payload;
  return entry;
}

class Simulator {
 public:
  Simulator(SimConfig config, std::uint64_t seed) : config_(config), seed_(seed) {
    for (int id = 0; id < config_.nodes; id++) {
      SimNode node;
      node.id = id;
      node.rng.seed(seed_ * 1000003ULL + static_cast<std::uint64_t>(id) * 7919ULL + 17ULL);
      node.state_machine = std::make_unique<KvStateMachine>();
      nodes_.push_back(std::move(node));
      Schedule(0, Event::Kind::kTick, id, {});
    }
  }

  // ---- 故障注入 ----
  void Crash(int id, bool torn_last_write = false) {
    auto &node = nodes_[id];
    if (!node.alive) {
      return;
    }
    node.alive = false;
    // 崩溃：内存里的日志、任期、票全部丢掉，只剩"已经落盘"的部分。
    auto durable = node.durable_log;
    if (torn_last_write && !durable.empty()) {
      durable.pop_back();  // 模拟最后一条只写了一半：恢复时被截掉
    }
    node.log.ResetToFull(durable);
    node.term = node.durable_term;
    node.voted_for = node.durable_vote;
    node.role = SimRole::kFollower;
    node.leader_id = -1;
    node.commit = 0;
    node.last_applied = 0;
    node.state_machine->Reset();
  }

  void Restart(int id) {
    auto &node = nodes_[id];
    if (node.alive) {
      return;
    }
    node.alive = true;
    node.role = SimRole::kFollower;
    node.leader_id = -1;
    node.commit = 0;
    node.last_applied = 0;
    ResetElectionDeadline(node);
    node.rng.seed(seed_ * 1000003ULL + static_cast<std::uint64_t>(id) * 7919ULL +
                  static_cast<std::uint64_t>(event_count_) + 23ULL);
    Schedule(now_, Event::Kind::kTick, id, {});
  }

  /** 单向分区：from 发往 to 的消息全部丢弃。 */
  void Partition(int from, int to) { cut_[Coord(from, to)] = true; }
  void Heal(int from, int to) { cut_[Coord(from, to)] = false; }
  void HealAll() { cut_.clear(); }
  auto IsCut(int from, int to) const -> bool {
    const auto it = cut_.find(Coord(from, to));
    return it != cut_.end() && it->second;
  }

  void SetDropProbability(double probability) { config_.drop_probability = probability; }

  /**
   * 突变开关（只给测试用）：把"只能提交当前任期的条目"这条规则关掉，
   * 用来证明 DST 真能抓到经典的 Raft 提交 bug（否则测试只是自娱自乐）。
   */
  void SetCommitAnything(bool value) { commit_anything_ = value; }

  // ---- 客户端 ----
  /** 找到当前 leader 并追加一条，返回 (leader, index)；没有 leader 返回 {-1,-1}。 */
  auto Propose(const std::string &payload) -> std::pair<int, int> {
    const int leader = FindLeader();
    if (leader < 0) {
      return {-1, -1};
    }
    auto &node = nodes_[leader];
    WalEntry entry = ToEntry(node.term, node.log.LastIndex() + 1, payload);
    node.log.Append(entry);
    node.durable_log = node.log.Slice(1, node.log.LastIndex());
    node.durable_term = node.term;
    node.durable_vote = node.voted_for;
    const int index = node.log.LastIndex();
    node.match_index[leader] = index;
    node.next_index[leader] = index + 1;
    for (int peer = 0; peer < config_.nodes; peer++) {
      if (peer != leader) {
        SendAppendEntries(leader, peer);
      }
    }
    AdvanceCommit(node);
    return {leader, index};
  }

  virtual ~Simulator() = default;

  auto FindLeader() -> int {
    int leader = -1;
    int best_term = -1;
    for (auto &node : nodes_) {
      if (node.alive && node.role == SimRole::kLeader && node.term > best_term) {
        best_term = node.term;
        leader = node.id;
      }
    }
    return leader;
  }

  auto Now() const -> int64_t { return now_; }
  auto EventCount() const -> std::uint64_t { return event_count_; }

  /** 跑到事件队列为空（或超过 max_events）；返回是否还有事件没处理。 */
  auto RunUntilQuiet(int64_t max_virtual_ms = 60000) -> bool {
    const auto deadline = now_ + max_virtual_ms;
    while (!queue_.empty() && event_count_ < config_.max_events) {
      const auto time = queue_.top().time;
      if (time > deadline) {
        break;
      }
      auto event = queue_.top();
      queue_.pop();
      now_ = std::max(now_, event.time);
      event_count_++;
      Dispatch(event);
      if (!CheckInvariants(&last_error_)) {
        return false;
      }
    }
    return queue_.empty();
  }

  // ---- 不变量 ----
  auto CheckInvariants(std::string *error) -> bool {
    // 1) 选举安全：同一个任期最多一个 leader。
    for (const auto &node : nodes_) {
      if (!node.alive || node.role != SimRole::kLeader) {
        continue;
      }
      auto it = leaders_by_term_.find(node.term);
      if (it == leaders_by_term_.end()) {
        leaders_by_term_[node.term] = node.id;
      } else if (it->second != node.id) {
        if (error != nullptr) {
          *error = "two leaders in term " + std::to_string(node.term);
        }
        return false;
      }
    }
    // 2) 已提交一致性：同一个 index 被提交的值必须相同。
    for (const auto &node : nodes_) {
      if (!node.alive) {
        continue;
      }
      for (int index = node.log.BaseIndex() + 1; index <= node.commit; index++) {
        const auto entry = node.log.EntryAt(index);
        auto it = committed_.find(index);
        if (it == committed_.end()) {
          committed_[index] = entry;
        } else if (it->second.term != entry.term || it->second.payload != entry.payload) {
          if (error != nullptr) {
            *error = "committed index " + std::to_string(index) + " differs between nodes";
          }
          return false;
        }
      }
    }
    return true;
  }

  /** 终态检查：活着的节点在 min(commit) 之前日志必须逐条相同，且状态机一致。 */
  auto VerifyConvergence(std::string *error) -> bool {
    int min_commit = INT32_MAX;
    for (const auto &node : nodes_) {
      if (node.alive) {
        min_commit = std::min(min_commit, node.commit);
      }
    }
    if (min_commit == INT32_MAX) {
      if (error != nullptr) {
        *error = "no alive node";
      }
      return false;
    }
    const auto *reference = &nodes_[FirstAlive()];
    for (const auto &node : nodes_) {
      if (!node.alive) {
        continue;
      }
      for (int index = 1; index <= min_commit; index++) {
        if (index > node.log.LastIndex() || index > reference->log.LastIndex()) {
          if (error != nullptr) {
            *error = "missing log entry at " + std::to_string(index);
          }
          return false;
        }
        const auto a = node.log.EntryAt(index);
        const auto b = reference->log.EntryAt(index);
        if (a.term != b.term || a.payload != b.payload) {
          if (error != nullptr) {
            *error = "log divergence at index " + std::to_string(index) + " between node " +
                     std::to_string(node.id) + " and " + std::to_string(reference->id);
          }
          return false;
        }
      }
    }
    return true;
  }

  auto LastError() const -> const std::string & { return last_error_; }
  auto NodeCount() const -> int { return config_.nodes; }
  auto Nodes() -> std::vector<SimNode> & { return nodes_; }
  auto Config() const -> const SimConfig & { return config_; }
  /** 只在测试里用：强制把某个节点的状态机重新应用一遍（用于校验确定性）。 */
  auto StateDigest() const -> std::string {
    std::ostringstream out;
    for (const auto &node : nodes_) {
      if (!node.alive) {
        continue;
      }
      std::vector<char> state;
      node.state_machine->Serialize(&state);
      out << node.id << ":";
      for (const char ch : state) {
        out << static_cast<int>(static_cast<unsigned char>(ch)) << ",";
      }
      out << ";";
    }
    return out.str();
  }

 private:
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

  auto Coord(int from, int to) const -> int { return from * 16 + to; }
  auto FirstAlive() const -> int {
    for (const auto &node : nodes_) {
      if (node.alive) {
        return node.id;
      }
    }
    return 0;
  }

  void Schedule(int64_t time, Event::Kind kind, int node, const SimMessage &message) {
    Event event;
    event.time = std::max(time, now_);
    event.seq = seq_++;
    event.kind = kind;
    event.node = node;
    event.message = message;
    queue_.push(event);
  }

  void ResetElectionDeadline(SimNode &node) {
    std::uniform_int_distribution<int64_t> dist(config_.election_min_ms, config_.election_max_ms);
    node.election_deadline = now_ + dist(node.rng);
  }

  auto ShouldDrop(int from, int to) -> bool {
    if (IsCut(from, to)) {
      return true;
    }
    if (config_.drop_probability <= 0.0) {
      return false;
    }
    std::uniform_real_distribution<double> dist(0.0, 1.0);
    return dist(nodes_[from].rng) < config_.drop_probability;
  }

  void Send(int from, int to, const SimMessage &message) {
    if (!nodes_[from].alive || !nodes_[to].alive) {
      return;
    }
    if (ShouldDrop(from, to)) {
      return;
    }
    Schedule(now_ + config_.rpc_delay_ms, Event::Kind::kDeliver, to, message);
  }

  void Dispatch(const Event &event) {
    if (event.kind == Event::Kind::kTick) {
      Tick(event.node);
      return;
    }
    if (!nodes_[event.node].alive) {
      return;
    }
    const auto &message = event.message;
    switch (message.type) {
      case SimMessage::Type::kAppendEntries:
        HandleAppendEntries(event.node, message);
        break;
      case SimMessage::Type::kAppendReply:
        HandleAppendReply(event.node, message);
        break;
      case SimMessage::Type::kRequestVote:
        HandleRequestVote(event.node, message);
        break;
      case SimMessage::Type::kVoteReply:
        HandleVoteReply(event.node, message);
        break;
    }
  }

  void Tick(int id) {
    auto &node = nodes_[id];
    if (!node.alive) {
      return;
    }
    if (node.role == SimRole::kLeader) {
      if (now_ >= node.heartbeat_deadline) {
        node.heartbeat_deadline = now_ + config_.heartbeat_ms;
        for (int peer = 0; peer < config_.nodes; peer++) {
          if (peer != id) {
            SendAppendEntries(id, peer);
          }
        }
      }
    } else if (now_ >= node.election_deadline) {
      StartElection(id);
    }
    Schedule(now_ + config_.tick_ms, Event::Kind::kTick, id, {});
  }

  void Persist(SimNode &node) {
    node.durable_log = node.log.Slice(1, node.log.LastIndex());
    node.durable_term = node.term;
    node.durable_vote = node.voted_for;
  }

  void BecomeLeader(int id) {
    auto &node = nodes_[id];
    node.role = SimRole::kLeader;
    node.leader_id = id;
    const int last = node.log.LastIndex();
    for (int peer = 0; peer < config_.nodes; peer++) {
      node.next_index[peer] = last + 1;
      node.match_index[peer] = (peer == id) ? last : 0;
    }
    node.heartbeat_deadline = now_;
    leaders_by_term_[node.term] = id;
  }

  void StartElection(int id) {
    auto &node = nodes_[id];
    node.role = SimRole::kCandidate;
    node.term++;
    node.voted_for = id;
    Persist(node);
    ResetElectionDeadline(node);
    if (config_.nodes == 1) {
      BecomeLeader(id);  // 单节点：自己就是多数派
      return;
    }
    for (int peer = 0; peer < config_.nodes; peer++) {
      if (peer == id) {
        continue;
      }
      SimMessage message;
      message.type = SimMessage::Type::kRequestVote;
      message.from = id;
      message.to = peer;
      message.term = node.term;
      message.prev_index = node.log.LastIndex();
      message.prev_term = node.log.LastTerm();
      Send(id, peer, message);
    }
  }

  void HandleRequestVote(int id, const SimMessage &message) {
    auto &node = nodes_[id];
    SimMessage reply;
    reply.type = SimMessage::Type::kVoteReply;
    reply.from = id;
    reply.to = message.from;
    reply.term = node.term;
    if (message.term < node.term) {
      reply.granted = false;
      Send(id, message.from, reply);
      return;
    }
    if (message.term > node.term) {
      node.term = message.term;
      node.voted_for = -1;
      node.role = SimRole::kFollower;
      Persist(node);
    }
    const int last_term = node.log.LastTerm();
    const int last_index = node.log.LastIndex();
    const bool up_to_date = message.prev_term > last_term ||
                            (message.prev_term == last_term && message.prev_index >= last_index);
    if (up_to_date && (node.voted_for == -1 || node.voted_for == message.from)) {
      node.voted_for = message.from;
      Persist(node);
      ResetElectionDeadline(node);
      reply.granted = true;
    }
    reply.term = node.term;
    Send(id, message.from, reply);
  }

  void HandleVoteReply(int id, const SimMessage &message) {
    auto &node = nodes_[id];
    if (node.role != SimRole::kCandidate || message.term != node.term) {
      return;
    }
    if (!message.granted) {
      return;
    }
    voted_for_us_.insert({node.term, message.from});
    int votes = 1;
    for (int peer = 0; peer < config_.nodes; peer++) {
      if (peer != id && voted_for_us_.find({node.term, peer}) != voted_for_us_.end()) {
        votes++;
      }
    }
    if (votes >= config_.nodes / 2 + 1) {
      BecomeLeader(id);
    }
  }

  void SendAppendEntries(int from, int to) {
    auto &node = nodes_[from];
    const int next = std::max(1, std::min(node.next_index[to], node.log.LastIndex() + 1));
    SimMessage message;
    message.type = SimMessage::Type::kAppendEntries;
    message.from = from;
    message.to = to;
    message.term = node.term;
    message.leader_id = from;
    message.prev_index = next - 1;
    message.prev_term = node.log.TermAt(next - 1);
    message.leader_commit = node.commit;
    message.entries = node.log.Slice(next, node.log.LastIndex());
    Send(from, to, message);
  }

  void HandleAppendEntries(int id, const SimMessage &message) {
    auto &node = nodes_[id];
    SimMessage reply;
    reply.type = SimMessage::Type::kAppendReply;
    reply.from = id;
    reply.to = message.from;
    reply.term = node.term;
    if (message.term < node.term) {
      reply.success = false;
      Send(id, message.from, reply);
      return;
    }
    // 合法的 leader：认领并重置选举计时。
    node.term = message.term;
    node.role = SimRole::kFollower;
    node.leader_id = message.leader_id;
    node.voted_for = -1;
    Persist(node);
    ResetElectionDeadline(node);
    reply.term = node.term;

    if (message.prev_index > node.log.LastIndex()) {
      reply.x_len = node.log.LastIndex() + 1;
      Send(id, message.from, reply);
      return;
    }
    if (message.prev_index >= node.log.BaseIndex() &&
        node.log.TermAt(message.prev_index) != message.prev_term) {
      reply.x_term = node.log.TermAt(message.prev_index);
      int x_index = message.prev_index;
      while (x_index > node.log.BaseIndex() && node.log.TermAt(x_index - 1) == reply.x_term) {
        x_index--;
      }
      reply.x_index = x_index;
      Send(id, message.from, reply);
      return;
    }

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
    if (!message.entries.empty()) {
      Persist(node);  // 先落盘再回 ACK
    }
    if (message.leader_commit > node.commit) {
      node.commit = std::min(message.leader_commit, node.log.LastIndex());
    }
    ApplyCommitted(node);
    reply.success = true;
    reply.match_index = node.log.LastIndex();
    Send(id, message.from, reply);
  }

  void HandleAppendReply(int id, const SimMessage &message) {
    auto &node = nodes_[id];
    if (node.role != SimRole::kLeader || message.term != node.term) {
      return;
    }
    if (message.success) {
      node.match_index[message.from] = std::max(node.match_index[message.from], message.match_index);
      node.next_index[message.from] = node.match_index[message.from] + 1;
    } else if (message.x_len > 0 && message.x_term == 0) {
      node.next_index[message.from] = std::max(1, message.x_len);
    } else if (message.x_term != 0) {
      int last_of_x_term = -1;
      for (int i = node.log.LastIndex(); i > node.log.BaseIndex(); --i) {
        if (node.log.TermAt(i) == message.x_term) {
          last_of_x_term = i;
          break;
        }
      }
      node.next_index[message.from] = std::max(1, last_of_x_term != -1 ? last_of_x_term + 1 : message.x_index);
    } else {
      node.next_index[message.from] = std::max(1, node.next_index[message.from] - 1);
    }
    AdvanceCommit(node);
  }

  void AdvanceCommit(SimNode &node) {
    std::vector<int> matches;
    for (int peer = 0; peer < config_.nodes; peer++) {
      matches.push_back(peer == node.id ? node.log.LastIndex() : node.match_index[peer]);
    }
    std::sort(matches.begin(), matches.end(), std::greater<>());
    const int candidate = matches[static_cast<std::size_t>(config_.nodes / 2)];
    for (int index = candidate; index > node.commit; --index) {
      if (commit_anything_ || node.log.TermAt(index) == node.term) {
        node.commit = index;
        break;
      }
    }
    ApplyCommitted(node);
  }

  void ApplyCommitted(SimNode &node) {
    while (node.last_applied < node.commit) {
      node.last_applied++;
      node.state_machine->Apply(node.log.EntryAt(node.last_applied));
      auto it = committed_.find(node.last_applied);
      if (it != committed_.end()) {
        const auto &entry = node.log.EntryAt(node.last_applied);
        if (it->second.term != entry.term || it->second.payload != entry.payload) {
          last_error_ = "state machine safety violated at index " + std::to_string(node.last_applied);
        }
      }
    }
  }

  SimConfig config_;
  std::uint64_t seed_;
  std::vector<SimNode> nodes_;
  std::priority_queue<Event, std::vector<Event>, EventGreater> queue_;
  std::uint64_t seq_{0};
  std::uint64_t event_count_{0};
  int64_t now_{0};
  std::map<int, int> leaders_by_term_;
  std::map<int, WalEntry> committed_;
  std::map<int, bool> cut_;
  std::set<std::pair<int, int>> voted_for_us_;  // (term, voter) → 收到过的赞成票
  std::string last_error_;
  bool commit_anything_{false};
};

}  // namespace bustub::replication::dst
