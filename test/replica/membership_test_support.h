//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_test_support.h
//
// Identification: test/replica/membership_test_support.h
//
// membership joint-consensus 测试共享的测试替身：可脚本化的
// 单节点假 transport、记录型 / 可故障注入的 WAL 状态，以及用于
// 崩溃重启恢复测试的多节点持久化集群。
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <chrono>  // NOLINT
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>  // NOLINT
#include <set>
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/hard_state.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/membership.h"
#include "replication/membership_messages.h"
#include "replication/raft_node.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_file.h"
#include "replication/wal_writer.h"

namespace bustub::replication {
namespace {

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return predicate();
}

auto TempPath(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_membership_raft_test";
  std::error_code error;
  std::filesystem::create_directories(dir, error);
  return (dir / name).string();
}

auto BootstrapFor(const std::vector<int> &ids, int base_port) -> RaftNode::MembershipBootstrap {
  RaftNode::MembershipBootstrap bootstrap;
  for (const int id : ids) {
    bootstrap.members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", base_port + id}});
  }
  return bootstrap;
}

auto DecodeConfig(const std::vector<char> &blob) -> MembershipConfig {
  MembershipConfig config;
  std::string error;
  (void)DecodeMembershipConfig(std::string(blob.begin(), blob.end()), &config, &error);
  return config;
}

class InMemoryCluster {
 public:
  ~InMemoryCluster() {
    for (auto &node : nodes_) {
      node.node->StopRaft();
    }
  }

  void Add(int id, bool bootstrap_voter) {
    if (bootstrap_voter) {
      AddWithMembers(id, BootstrapFor({0, 1, 2}, 31000).members);
    } else {
      AddWithMembers(id, {});
    }
  }

  void AddWithMembers(int id, const std::vector<MembershipMember> &members) {
    auto node = std::make_unique<RaftNode>();
    node->SetNodeId(id);
    node->SetElectionTimeoutMs(80 + id * 5);
    node->SetHeartbeatMs(20);
    auto kv = std::make_unique<KvStateMachine>();
    auto host = std::make_unique<StateMachineHost>(kv.get());
    auto transport = std::make_unique<InMemoryRaftTransport>();
    transport->append_handler = [this, id](int peer, const AppendEntriesRequest &request, AppendEntriesReply *reply) {
      RaftNode *target = Find(peer);
      if (target == nullptr || IsBlocked(peer) || IsBlocked(id)) {
        return false;
      }
      *reply = target->AppendEntries(request);
      return true;
    };
    transport->vote_handler = [this, id](int peer, const RequestVoteRequest &request, RequestVoteReply *reply) {
      RaftNode *target = Find(peer);
      if (target == nullptr || IsBlocked(peer) || IsBlocked(id)) {
        return false;
      }
      *reply = target->Vote(request);
      return true;
    };
    node->SetTransportLocked(transport.get());
    node->Deps().fill_append_entries = [](const LogStore &log, int from_index, AppendEntriesRequest *request) {
      for (int index = from_index; index <= log.LastIndex() && request->entries.size() < 128; ++index) {
        request->entries.push_back(log.EntryAt(index));
      }
    };
    node->Deps().state_machine_host = host.get();
    RaftNode::MembershipBootstrap bootstrap;
    bootstrap.members = members;
    bootstrap.advertise_host = "127.0.0.1";
    bootstrap.advertise_port = 31000 + id;
    node->EnableMembership(bootstrap, nullptr);
    NodeEntry entry;
    entry.node = std::move(node);
    entry.transport = std::move(transport);
    entry.kv = std::move(kv);
    entry.host = std::move(host);
    by_id_[id] = entry.node.get();
    nodes_.push_back(std::move(entry));
  }

  void StartAll() {
    for (auto &entry : nodes_) {
      entry.node->StartRaft();
    }
  }

  auto Node(int id) -> RaftNode * { return Find(id); }

  auto Leader() -> RaftNode * {
    for (auto &entry : nodes_) {
      if (entry.node->GetRole() == Role::LEADER) {
        return entry.node.get();
      }
    }
    return nullptr;
  }

  void Block(int id, bool blocked) {
    std::scoped_lock lock(block_latch_);
    blocked_[id] = blocked;
  }

 private:
  struct NodeEntry {
    std::unique_ptr<RaftNode> node;
    std::unique_ptr<InMemoryRaftTransport> transport;
    std::unique_ptr<KvStateMachine> kv;
    std::unique_ptr<StateMachineHost> host;
  };

  auto Find(int id) -> RaftNode * {
    const auto it = by_id_.find(id);
    return it == by_id_.end() ? nullptr : it->second;
  }

  auto IsBlocked(int peer) -> bool {
    std::scoped_lock lock(block_latch_);
    const auto it = blocked_.find(peer);
    return it != blocked_.end() && it->second;
  }

  std::map<int, RaftNode *> by_id_;
  std::vector<NodeEntry> nodes_;
  std::mutex block_latch_;
  std::map<int, bool> blocked_;
};

/** 等到出现一个连续 stable_ms 都是 LEADER 的节点（避免把刚当选又因更高 term 退位的节点当稳定 leader）。 */
auto FindStableLeader(InMemoryCluster &cluster, int timeout_ms) -> RaftNode * {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  RaftNode *candidate = nullptr;
  auto since = std::chrono::steady_clock::now();
  while (std::chrono::steady_clock::now() < deadline) {
    RaftNode *current = cluster.Leader();
    if (current != candidate) {
      candidate = current;
      since = std::chrono::steady_clock::now();
    }
    if (candidate != nullptr && std::chrono::steady_clock::now() - since >= std::chrono::milliseconds(350)) {
      return candidate;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return nullptr;
}

/** 稳定的 simple bootstrap：voters {0,1,2} + learners {100,101}（rev1 index0）。 */
auto FiveMemberBootstrap(int base_port) -> std::vector<MembershipMember> {
  std::vector<MembershipMember> members;
  for (int id = 0; id < 3; id++) {
    members.push_back(MembershipMember{id, MemberRole::kVoter, ReplicaEndpoint{"127.0.0.1", base_port + id}});
  }
  for (const int id : {100, 101}) {
    members.push_back(MembershipMember{id, MemberRole::kLearner, ReplicaEndpoint{"127.0.0.1", base_port + id}});
  }
  return members;
}

auto StableSimpleConfig(int base_port) -> MembershipConfig {
  MembershipConfig config;
  config.revision = 1;
  config.index = 0;
  config.term = 0;
  config.members = FiveMemberBootstrap(base_port);
  return NormalizeMembershipConfig(config);
}

auto DecodeStatusConfig(const std::vector<char> &blob) -> MembershipConfig {
  MembershipConfig config;
  std::string error;
  const std::string bytes(blob.begin(), blob.end());
  if (!DecodeMembershipConfig(bytes, &config, &error)) {
    return MembershipConfig{};
  }
  return config;
}

auto DecodeConfigBlob(const std::vector<char> &blob) -> MembershipConfig {
  MembershipConfig config;
  std::string error;
  const std::string bytes(blob.begin(), blob.end());
  (void)DecodeMembershipConfig(bytes, &config, &error);
  return config;
}

/**
 * 由可脚本化的内存 transport 驱动的单个真实 RaftNode。用于
 * 确定性的 joint-quorum 测试：哪些 peer 同意 PreVote / 投票 / AppendEntries
 * ACK 可在运行时切换，不依赖真实选举时序。
 */
class FakeRaftNode {
 public:
  explicit FakeRaftNode(const MembershipConfig &bootstrap_config, int node_id = 0, int election_timeout_ms = 100,
                        int heartbeat_ms = 20) {
    node_->SetNodeId(node_id);
    node_->SetElectionTimeoutMs(election_timeout_ms);
    node_->SetHeartbeatMs(heartbeat_ms);
    node_->Deps().state_machine_host = host_.get();
    transport_.vote_handler = [this](int peer, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool {
      bool granted = false;
      {
        std::scoped_lock lock(mutex_);
        granted = request.pre_vote ? (prevote_peers_.count(peer) != 0) : (vote_peers_.count(peer) != 0);
      }
      // PreVote 回复绝不能携带看起来比 proposed term 更高的 term，
      // 否则 candidate 会把一次拒绝误认为来自更高 term 的 peer
      // 并提升自己的 term。
      reply->term = request.pre_vote ? 0 : request.term;
      reply->granted = granted;
      return true;
    };
    transport_.append_handler = [this](int peer, const AppendEntriesRequest &request,
                                       AppendEntriesReply *reply) -> bool {
      bool paused = false;
      bool ack = false;
      {
        std::scoped_lock lock(mutex_);
        paused = pause_acks_;
        ack = ack_peers_.count(peer) != 0;
      }
      if (paused || !ack) {
        return false;  // 丢弃 RPC：无 ACK，match / next 不推进
      }
      reply->term = request.term;
      reply->success = true;
      reply->match_index = request.prev_log_index + static_cast<int>(request.entries.size());
      reply->x_len = 0;
      reply->x_index = 0;
      reply->x_term = 0;
      return true;
    };
    node_->SetTransportLocked(&transport_);
    node_->Deps().fill_append_entries = [](const LogStore &log, int from_index, AppendEntriesRequest *request) {
      for (int index = from_index; index <= log.LastIndex() && request->entries.size() < 128; ++index) {
        request->entries.push_back(log.EntryAt(index));
      }
    };
    RaftNode::MembershipBootstrap bootstrap;
    bootstrap.members = bootstrap_config.members;
    bootstrap.advertise_host = "127.0.0.1";
    bootstrap.advertise_port = 31000 + node_id;
    node_->EnableMembership(bootstrap, nullptr);
  }
  ~FakeRaftNode() { Stop(); }

  void Start() { node_->StartRaft(); }
  void Stop() { node_->StopRaft(); }
  auto Node() -> RaftNode * { return node_.get(); }
  auto Status() -> MembershipStatusReply { return node_->HandleMembershipStatus(); }
  void EnableLease(int lease_ms = 30, int drift_ms = 5) {
    node_->SetLeaseDurationMs(lease_ms);
    node_->SetMaxClockDriftMs(drift_ms);
    node_->SetLeaseReadEnabled(true);
  }

  void SetPreVotePeers(std::set<int> peers) {
    std::scoped_lock lock(mutex_);
    prevote_peers_ = std::move(peers);
  }
  void SetVotePeers(std::set<int> peers) {
    std::scoped_lock lock(mutex_);
    vote_peers_ = std::move(peers);
  }
  void SetAckPeers(std::set<int> peers) {
    std::scoped_lock lock(mutex_);
    ack_peers_ = std::move(peers);
  }
  void SetPauseAcks(bool paused) {
    std::scoped_lock lock(mutex_);
    pause_acks_ = paused;
  }

  /**
   * 像来自假 leader 一样喂入一条脚本化的 joint config entry（用于在无真实 peer 的
   * 情况下把节点置入 "latest = joint, uncommitted" 状态）。
   */
  auto FeedConfigEntry(int index, int term, const MembershipConfig &candidate, int leader_commit = 0, int leader_id = 2)
      -> bool {
    AppendEntriesRequest request;
    request.term = term;
    request.leader_id = leader_id;
    request.prev_log_index = index - 1;
    request.prev_log_term = term;
    if (index > 1) {
      // 在这些测试中仅用于 index 1 处的首个 config entry。
      return false;
    }
    request.prev_log_term = 0;
    request.leader_commit = leader_commit;
    WalEntry entry;
    entry.index = index;
    entry.term = term;
    entry.payload = EncodeMembershipEntry(candidate);
    request.entries.push_back(entry);
    const auto reply = node_->AppendEntries(request);
    return reply.success;
  }

 private:
  std::unique_ptr<RaftNode> node_{std::make_unique<RaftNode>()};
  std::unique_ptr<KvStateMachine> kv_{std::make_unique<KvStateMachine>()};
  std::unique_ptr<StateMachineHost> host_{std::make_unique<StateMachineHost>(kv_.get())};
  InMemoryRaftTransport transport_;
  std::mutex mutex_;
  std::set<int> prevote_peers_;
  std::set<int> vote_peers_;
  std::set<int> ack_peers_;
  bool pause_acks_{false};
};

auto WaitForRole(RaftNode *node, Role role, int timeout_ms) -> bool {
  return WaitUntil([&] { return node->GetRole() == role; }, timeout_ms);
}

auto StatusIsStableSimple(const MembershipStatusReply &status, int expected_revision,
                          const std::vector<int> &expected_voters) -> bool {
  const auto latest = DecodeConfigBlob(status.latest_config);
  const auto committed = DecodeConfigBlob(status.committed_config);
  const auto applied = DecodeConfigBlob(status.applied_config);
  if (latest.Empty() || committed.Empty() || applied.Empty()) {
    return false;
  }
  if (latest.joint || committed.joint || applied.joint || latest.revision != expected_revision ||
      committed.revision != expected_revision || applied.revision != expected_revision ||
      latest.index != committed.index || applied.index != committed.index) {
    return false;
  }
  return latest.VoterIds() == expected_voters && committed.VoterIds() == expected_voters &&
         status.has_pending_config == false;
}

auto StatusIsStableSimpleWithMembers(const MembershipStatusReply &status, int expected_revision,
                                     const std::vector<int> &expected_voters, const std::vector<int> &expected_learners)
    -> bool {
  const auto latest = DecodeConfigBlob(status.latest_config);
  const auto committed = DecodeConfigBlob(status.committed_config);
  const auto applied = DecodeConfigBlob(status.applied_config);
  if (latest.Empty() || committed.Empty() || applied.Empty()) {
    return false;
  }
  if (latest.joint || committed.joint || applied.joint || latest.revision != expected_revision ||
      committed.revision != expected_revision || applied.revision != expected_revision ||
      latest.index != committed.index || applied.index != committed.index || status.has_pending_config) {
    return false;
  }
  return latest.VoterIds() == expected_voters && committed.VoterIds() == expected_voters &&
         applied.VoterIds() == expected_voters && latest.LearnerIds() == expected_learners &&
         committed.LearnerIds() == expected_learners && applied.LearnerIds() == expected_learners;
}

auto StatusIsRetired(const MembershipStatusReply &status) -> bool {
  if (!status.membership_enabled || status.role == static_cast<int>(Role::LEADER)) {
    return false;
  }
  const auto latest = DecodeConfigBlob(status.latest_config);
  return !latest.Empty() && !latest.IsMember(status.node_id);
}

/** 状态机测试替身：精确记录哪些 payload 被应用。 */
class RecordingStateMachine final : public StateMachine {
 public:
  void Apply(const WalEntry &entry) override { applied.push_back(entry); }
  auto Serialize(std::vector<char> *state) -> bool override {
    state->assign(1, 'r');
    return true;
  }
  auto Restore(const char *, std::size_t) -> bool override { return true; }
  void Reset() override { applied.clear(); }

  std::vector<WalEntry> applied;
};

/** WalStorage 测试替身：其 append 可被置为失败（WAL fsync 故障注入）。 */
class FlakyWalStorage final : public WalStorage {
 public:
  auto Append(const WalEntry &, std::string *error) -> bool override {
    if (fail_append_.load()) {
      if (error != nullptr) {
        *error = "injected append failure";
      }
      return false;
    }
    return true;
  }
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override {
    if (fail_append_.load()) {
      if (error != nullptr) {
        *error = "injected append failure";
      }
      return false;
    }
    return true;
  }
  auto Recover(std::vector<WalEntry> *entries, std::string *) -> bool override {
    entries->clear();
    return true;
  }
  auto RewindTo(std::size_t, std::string *) -> bool override { return true; }
  auto Reset(std::string *) -> bool override { return true; }
  auto SizeBytes() const -> std::uint64_t override { return 0; }
  auto RecordCount() const -> std::size_t override { return 0; }
  auto FsyncCount() const -> std::uint64_t override { return 0; }
  void SetFailAppend(bool fail) { fail_append_.store(fail); }

 private:
  std::atomic<bool> fail_append_{false};
};

/**
 * 使用真实 WAL + HardState 文件的多节点进程内集群，用于
 * 崩溃重启与恢复测试。节点按 generation 逐代替换；
 * 入站调用持有该 generation 的 shared_ptr，因此已崩溃节点绝不会在
 * 另一节点的 Raft 线程仍调用它时被销毁。
 */
class PersistentCluster {
 public:
  explicit PersistentCluster(const std::string &name, bool reset = true) {
    const auto dir = std::filesystem::temp_directory_path() / "bustub_membership_raft_test" / name;
    std::error_code error;
    if (reset) {
      std::filesystem::remove_all(dir, error);
    }
    std::filesystem::create_directories(dir, error);
    root_ = dir.string();
  }
  ~PersistentCluster() {
    std::vector<int> ids;
    {
      std::scoped_lock lock(map_latch_);
      for (const auto &entry : by_id_) {
        ids.push_back(entry.first);
      }
    }
    for (const int id : ids) {
      Crash(id);
    }
  }

  auto AddNode(int id, const std::vector<MembershipMember> &members, int initial_term = 0) -> bool {
    {
      std::scoped_lock lock(map_latch_);
      bootstrap_members_[id] = members;
    }
    if (initial_term > 0) {
      HardState hard_state(HardStatePath(id));
      std::string error;
      if (!hard_state.Save(initial_term, -1, &error)) {
        return false;
      }
    }
    auto generation = BuildGeneration(id, members);
    if (!generation) {
      return false;
    }
    std::scoped_lock lock(map_latch_);
    by_id_[id] = std::move(generation);
    return true;
  }

  void StartNode(int id) {
    auto generation = GetGeneration(id);
    if (generation) {
      generation->node->StartRaft();
    }
  }
  void StartAll() {
    std::vector<std::shared_ptr<Generation>> generations;
    {
      std::scoped_lock lock(map_latch_);
      for (auto &entry : by_id_) {
        generations.push_back(entry.second);
      }
    }
    for (auto &generation : generations) {
      generation->node->StartRaft();
    }
  }

  /** 模拟崩溃：从集群摘除、停止 Raft、排空入站调用、关闭 WAL。 */
  void Crash(int id) {
    std::shared_ptr<Generation> generation;
    {
      std::scoped_lock lock(map_latch_);
      const auto it = by_id_.find(id);
      if (it == by_id_.end()) {
        return;
      }
      generation = it->second;
      by_id_.erase(it);
    }
    generation->stopping = true;
    generation->node->StopRaft();
    while (generation->in_flight.load() > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    generation->writer->Stop();
    generation->wal->Close();
  }

  auto RestartNodeWithBootstrap(int id, const std::vector<MembershipMember> &members, bool start = true) -> bool {
    {
      std::scoped_lock lock(map_latch_);
      bootstrap_members_[id] = members;
    }
    auto generation = BuildGeneration(id, members);
    if (!generation) {
      return false;
    }
    {
      std::scoped_lock lock(map_latch_);
      by_id_[id] = generation;
    }
    if (start) {
      generation->node->StartRaft();
    }
    return true;
  }

  auto RestartNode(int id, bool start = true) -> bool {
    std::vector<MembershipMember> members;
    {
      std::scoped_lock lock(map_latch_);
      const auto it = bootstrap_members_.find(id);
      if (it == bootstrap_members_.end()) {
        return false;
      }
      members = it->second;
    }
    return RestartNodeWithBootstrap(id, members, start);
  }

  auto Node(int id) -> RaftNode * {
    auto generation = GetGeneration(id);
    return generation ? generation->node.get() : nullptr;
  }
  auto Status(int id) -> MembershipStatusReply {
    RaftNode *node = Node(id);
    return node != nullptr ? node->HandleMembershipStatus() : MembershipStatusReply{};
  }
  auto KvGet(int id, const std::string &key) -> std::string {
    auto generation = GetGeneration(id);
    return generation ? generation->kv->Get(key) : std::string{};
  }
  void Block(int id, bool blocked) {
    std::scoped_lock lock(map_latch_);
    blocked_[id] = blocked;
  }

  /** 以脚本化 leader 身份通过 AppendEntries 驱动节点（确定性的 WAL 内容）。 */
  auto ScriptAppend(int id, int leader_id, int term, const std::vector<std::string> &payloads, int leader_commit)
      -> bool {
    RaftNode *node = Node(id);
    if (node == nullptr) {
      return false;
    }
    AppendEntriesRequest request;
    request.term = term;
    request.leader_id = leader_id;
    request.prev_log_index = 0;
    request.prev_log_term = 0;
    request.leader_commit = leader_commit;
    int index = 1;
    for (const auto &payload : payloads) {
      WalEntry entry;
      entry.index = index;
      entry.term = term;
      entry.lsn = index - 1;
      entry.payload = payload;
      request.entries.push_back(std::move(entry));
      index++;
    }
    return node->AppendEntries(request).success;
  }

 private:
  struct Generation {
    int id{0};
    std::unique_ptr<RaftNode> node;
    std::unique_ptr<InMemoryRaftTransport> transport;
    std::unique_ptr<KvStateMachine> kv;
    std::unique_ptr<StateMachineHost> host;
    std::unique_ptr<WalFile> wal;
    std::unique_ptr<WalWriter> writer;
    std::unique_ptr<HardState> hard_state;
    std::atomic<bool> stopping{false};
    std::atomic<int> in_flight{0};
  };

  auto WalPath(int id) const -> std::string { return root_ + "/wal-" + std::to_string(id); }
  auto HardStatePath(int id) const -> std::string { return root_ + "/hs-" + std::to_string(id); }

  auto GetGeneration(int id) -> std::shared_ptr<Generation> {
    std::scoped_lock lock(map_latch_);
    const auto it = by_id_.find(id);
    return it == by_id_.end() ? nullptr : it->second;
  }

  auto AcquireTarget(int peer, int source) -> std::shared_ptr<Generation> {
    std::scoped_lock lock(map_latch_);
    const auto source_blocked = blocked_.find(source);
    if (source_blocked != blocked_.end() && source_blocked->second) {
      return nullptr;
    }
    const auto peer_blocked = blocked_.find(peer);
    if (peer_blocked != blocked_.end() && peer_blocked->second) {
      return nullptr;
    }
    const auto it = by_id_.find(peer);
    if (it == by_id_.end()) {
      return nullptr;
    }
    it->second->in_flight++;
    return it->second;
  }

  auto BuildGeneration(int id, const std::vector<MembershipMember> &members) -> std::shared_ptr<Generation> {
    auto generation = std::make_shared<Generation>();
    generation->id = id;
    generation->wal = std::make_unique<WalFile>(WalPath(id));
    std::string error;
    if (!generation->wal->Open(&error)) {
      std::fprintf(stderr, "PersistentCluster: open WAL failed for node %d: %s\n", id, error.c_str());
      return nullptr;
    }
    generation->writer = std::make_unique<WalWriter>(generation->wal.get());
    generation->hard_state = std::make_unique<HardState>(HardStatePath(id));
    generation->kv = std::make_unique<KvStateMachine>();
    generation->host = std::make_unique<StateMachineHost>(generation->kv.get());
    generation->node = std::make_unique<RaftNode>();
    generation->transport = std::make_unique<InMemoryRaftTransport>();
    RaftNode *node = generation->node.get();
    node->SetNodeId(id);
    node->SetElectionTimeoutMs(110 + id * 7);
    node->SetHeartbeatMs(20);
    generation->transport->append_handler = [this, id](int peer, const AppendEntriesRequest &request,
                                                       AppendEntriesReply *reply) -> bool {
      auto target = AcquireTarget(peer, id);
      if (!target) {
        return false;
      }
      *reply = target->node->AppendEntries(request);
      target->in_flight--;
      return true;
    };
    generation->transport->vote_handler = [this, id](int peer, const RequestVoteRequest &request,
                                                     RequestVoteReply *reply) -> bool {
      auto target = AcquireTarget(peer, id);
      if (!target) {
        return false;
      }
      *reply = target->node->Vote(request);
      target->in_flight--;
      return true;
    };
    node->Deps().fill_append_entries = [](const LogStore &log, int from_index, AppendEntriesRequest *request) {
      for (int index = from_index; index <= log.LastIndex() && request->entries.size() < 128; ++index) {
        request->entries.push_back(log.EntryAt(index));
      }
    };
    node->Deps().state_machine_host = generation->host.get();
    node->Deps().wal_storage = generation->wal.get();
    node->Deps().wal_writer = generation->writer.get();
    node->Deps().hard_state = generation->hard_state.get();
    node->Deps().stopping = &generation->stopping;
    node->SetTransportLocked(generation->transport.get());
    RaftNode::MembershipBootstrap bootstrap;
    bootstrap.members = members;
    bootstrap.advertise_host = "127.0.0.1";
    bootstrap.advertise_port = 31000 + id;
    node->EnableMembership(bootstrap, nullptr);
    if (!node->RecoverFromWal(&error)) {
      std::fprintf(stderr, "PersistentCluster: recovery failed for node %d: %s\n", id, error.c_str());
      return nullptr;
    }
    return generation;
  }

  std::string root_;
  std::mutex map_latch_;
  std::map<int, std::shared_ptr<Generation>> by_id_;
  std::map<int, std::vector<MembershipMember>> bootstrap_members_;
  std::map<int, bool> blocked_;
};

}  // namespace
}  // namespace bustub::replication
