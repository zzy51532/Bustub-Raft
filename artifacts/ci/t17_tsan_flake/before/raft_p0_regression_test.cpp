//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_p0_regression_test.cpp
//
// Identification: test/replica/raft_p0_regression_test.cpp
//
// P0 回归：leader 收到更高 term 的 RequestVote 必须完整降级。
//
// 背景：Vote() 曾经只改 current_term_/voted_for_，不降级 role_/leader_id_、
// 不清 current_term_committed_、不失效 lease。被分区隔离的旧 leader 收到新
// leader 的拉票后 term 变高却仍是 LEADER，恢复网络后还能以新 term 发
// AppendEntries，让 follower 截断并覆盖新 leader 已提交的条目，直接违反
// Election Safety。
//
// 用例：
//   1) LeaderStepsDownOnHigherTermRequestVote：用 InMemoryRaftTransport 让
//      ReplicaServer 当选 leader，确认 lease 可用后注入更高 term 的 RequestVote，
//      断言 role→FOLLOWER、leader_id=-1、term 抬高、lease 失效、后续 Propose 失败。
//   2) HigherTermVoteOnFollowerKeepsNoLeader：兜底断言（不依赖"先构造出 leader"）：
//      普通 follower 收到更高 term 投票后 role 仍是 FOLLOWER、leader 仍是 -1，
//      Propose 失败、lease 不可用。
//
// 以下 4 个用例专门覆盖 doc14 §3.5 / 审核 B4（R-INV-04）里"没走 StepDownLocked
// 的 7 条手写降级路径"中此前完全没有回归测试的几条（修复前它们都不断言失败）：
//   3) CheckQuorumStepDownClearsTermCommitment：CheckQuorum 同 term 退位后
//      current_term_committed_/lease 必须清零（路径 #1）。
//   4) SameTermAppendEntriesStepsDownLeaderAndClearsCommit：同 term AE 让 leader
//      退位后必须清 leader 契约（路径 #7；走真实 socket 进 Apply()）。
//   5) HigherTermAppendEntriesStepsDownAndClearsCommit：更高 term AE 的
//      Apply() 路径同样必须一步降级到位。
//   6) SnapshotAdoptSameTermClearsLeaderContract：同 term 快照 adopt 让 leader
//      退位后必须清 leader 契约（路径 #8）。
// 契约不变量：只要 role != LEADER，CurrentTermCommitted() 就必须是 false。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <filesystem>
#include <functional>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"

namespace bustub::replication {

namespace {

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

/**
 * 三节点单进程集群里的"假 peer"：两个 handler 都回成功，模拟 1/2 号节点始终在线。
 *
 * - vote_handler：PreVote 和正式投票都赞成，这样 0 号节点能走完两阶段选举当选；
 * - append_handler：接受任何 AppendEntries，并按"收到几条就 match 到 prev+len"回报，
 *   这样 leader 上任后的 no-op 才能被多数派提交，current_term_committed_/lease
 *   才会真正生效（否则后半段 LeaseValid 的前置条件不成立）。
 */
class AlwaysOnlinePeers {
 public:
  AlwaysOnlinePeers() {
    transport_.vote_handler = [](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->granted = true;
      return true;
    };
    transport_.append_handler = [](int /*peer*/, const AppendEntriesRequest &request, AppendEntriesReply *reply) {
      if (reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->success = true;
      reply->match_index = request.prev_log_index + static_cast<int>(request.entries.size());
      return true;
    };
  }

  auto Transport() -> InMemoryRaftTransport * { return &transport_; }

 private:
  InMemoryRaftTransport transport_;
};

/**
 * 可随时"断网"的假 peer：online=true 时全票赞成 / 接受日志；false 时所有 RPC 直接失败。
 * 用于验证 CheckQuorum 退位（leader 出站全丢 → 收不到多数派 ACK）。
 */
class PartitionablePeers {
 public:
  PartitionablePeers() {
    transport_.vote_handler = [this](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) {
      if (!online_.load() || reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->granted = true;
      return true;
    };
    transport_.append_handler = [this](int /*peer*/, const AppendEntriesRequest &request, AppendEntriesReply *reply) {
      if (!online_.load() || reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->success = true;
      reply->match_index = request.prev_log_index + static_cast<int>(request.entries.size());
      return true;
    };
  }

  auto Transport() -> InMemoryRaftTransport * { return &transport_; }
  void SetOnline(bool online) { online_.store(online); }

 private:
  InMemoryRaftTransport transport_;
  std::atomic<bool> online_{true};
};

/** 在 [base_port, base_port+40) 里找一个能真实 bind 的端口（TcpTransport 用例需要）。 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/**
 * 把 ReplicaServer 选成 leader 并等到"本任期 no-op 已提交 + lease 有效"。
 *
 * 所有"降级必须清契约"的断言都需要一个有效的 leader 契约作为对照：
 * 降级前 CurrentTermCommitted()/LeaseValid() 都为 true，降级后才可能观察到清理效果。
 * 返回 leader 的 term；任一前置条件不成立返回 -1（调用方用 ASSERT_GT 报告）。
 */
auto BringUpCommittedLeader(ReplicaServer *server, InMemoryRaftTransport *transport, int election_timeout_ms)
    -> int {
  server->SetTransport(transport);
  server->SetElectionTimeoutMs(election_timeout_ms);
  server->SetHeartbeatMs(10);
  server->SetLeaseReadEnabled(true);
  server->SetLeaseDurationMs(500);
  server->SetMaxClockDriftMs(10);
  server->StartRaft();
  if (!WaitUntil([server] { return server->GetRole() == Role::LEADER; }, 5000)) {
    return -1;
  }
  if (!WaitUntil([server] { return server->CurrentTermCommitted() && server->LeaseValid(); }, 5000)) {
    return -1;
  }
  return server->Term();
}

}  // namespace

// 核心回归：leader 在任期内收到更高 term 的 RequestVote，必须一步降级到位。
TEST(RaftP0RegressionTest, LeaderStepsDownOnHigherTermRequestVote) {
  const std::vector<int> ports{25401, 25402, 25403};  // 只有数量有意义：RPC 走内存 transport
  AlwaysOnlinePeers peers;
  ReplicaServer server{0, ports[0]};
  server.SetClusterPorts(ports);
  server.SetTransport(peers.Transport());
  server.SetElectionTimeoutMs(60);
  server.SetHeartbeatMs(10);
  server.SetLeaseReadEnabled(true);
  server.SetLeaseDurationMs(500);
  server.SetMaxClockDriftMs(10);
  // 只用内存 transport，不需要监听真实 socket，所以不调 Start()。
  server.StartRaft();

  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000))
      << "假 peer 全票通过，0 号节点应当选 leader，实际 role=" << RoleName(server.GetRole());
  ASSERT_EQ(server.LeaderId(), 0);
  // 证明 leader 确实是两阶段 RPC 选出来的，而不是测试直接摆出来的状态：
  // PreVote 问 2 个 peer + 正式投票问 2 个 peer = 至少 4 次；当选后要发 AppendEntries。
  EXPECT_GE(peers.Transport()->vote_calls, 4);
  EXPECT_GT(peers.Transport()->append_calls, 0);

  // 等 leader 把上任 no-op 提交到多数派，lease 才可能有效——这是下面
  // "注入前 lease=true、注入后 lease=false" 对照断言的前置条件。
  ASSERT_TRUE(WaitUntil([&server] { return server.LeaseValid(); }, 5000))
      << "leader 提交 no-op 后 lease 应可用（否则后面的 LeaseValid 断言没有说服力）";
  ASSERT_TRUE(server.CurrentTermCommitted());
  const int leader_term = server.Term();
  ASSERT_GT(leader_term, 0);

  // 注入前 leader 必须能正常提交，证明确实是"活着"的 leader 而不是构造假象。
  const auto before = server.Propose("before", 1);
  ASSERT_TRUE(before.success) << "注入前 Propose 失败：term=" << before.term
                              << " leader_id=" << before.leader_id;

  // 冻结后台 raft 循环：只停选举/心跳定时器，不改内存里的 role/term。
  // 这样注入后的状态不会被下一轮选举/心跳覆盖，断言确定可复现。
  server.StopRaft();
  ASSERT_EQ(server.GetRole(), Role::LEADER) << "StopRaft 不得改变角色";

  // 注入"更高 term 的 RequestVote"：等价于被隔离的旧 leader 收到新 leader 的拉票。
  RequestVoteRequest vote;
  vote.term = leader_term + 1;
  vote.candidate_id = 2;
  vote.last_log_index = 1000;
  vote.last_log_term = vote.term;  // 候选人日志比本地新，必须拿到赞成票
  vote.pre_vote = false;
  const auto reply = server.Vote(vote);

  EXPECT_TRUE(reply.granted) << "日志不落后且本任期没投过票，应当赞成";
  EXPECT_EQ(reply.term, vote.term);

  // ---- 核心回归断言：抬 term 的同时必须完整降级 ----
  EXPECT_EQ(server.Term(), vote.term) << "更高 term 必须被接受";
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER) << "旧实现只改 term，role 仍是 LEADER";
  EXPECT_EQ(server.LeaderId(), -1) << "旧实现 leader_id 还指向自己（或旧 leader）";
  EXPECT_FALSE(server.LeaseValid()) << "旧实现 lease 仍然有效，会继续应答本地快照读";
  EXPECT_FALSE(server.CurrentTermCommitted()) << "新任期没提交过日志，不能再用于 ReadIndex/lease";

  // ---- 后续写必须被拒，且拒绝回复里带正确的 (term, leader=-1) ----
  const auto after = server.Propose("after", 2);
  EXPECT_FALSE(after.success) << "降级后不应再接受客户端写";
  EXPECT_EQ(after.term, vote.term);
  EXPECT_EQ(after.leader_id, -1);

  // Propose 失败不能把降级后的状态改回去。
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(server.LeaderId(), -1);
  EXPECT_FALSE(server.LeaseValid());
}

// 兜底用例：不依赖"先构造出 leader"，直接验证 Vote 返回后的可观测状态。
TEST(RaftP0RegressionTest, HigherTermVoteOnFollowerKeepsNoLeader) {
  // 不配集群、不配 transport：构造出来就是 term 0 的 follower。
  ReplicaServer server{1, 25411};
  server.SetLeaseReadEnabled(true);  // 打开 lease，保证 LeaseValid 检查的是"状态"而不是"开关"
  ASSERT_EQ(server.GetRole(), Role::FOLLOWER);
  ASSERT_EQ(server.LeaderId(), -1);

  RequestVoteRequest vote;
  vote.term = 3;
  vote.candidate_id = 0;
  vote.last_log_index = 10;
  vote.last_log_term = 3;
  vote.pre_vote = false;
  const auto reply = server.Vote(vote);

  EXPECT_TRUE(reply.granted);
  EXPECT_EQ(reply.term, 3);
  EXPECT_EQ(server.Term(), 3);
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(server.LeaderId(), -1) << "只是被拉票，还没收到新 leader 的心跳，leader 仍是未知(-1)";
  EXPECT_FALSE(server.LeaseValid());

  const auto propose = server.Propose("x", 1);
  EXPECT_FALSE(propose.success) << "follower 不应接受客户端写";
  EXPECT_EQ(propose.term, 3);
  EXPECT_EQ(propose.leader_id, -1);
}

// ---------------------------------------------------------------------------
// 以下用例覆盖 §3.5 / 审核 B4（R-INV-04）里"未走 StepDownLocked"的降级路径。
// ---------------------------------------------------------------------------

// doc14 §3.5 第 1 条：CheckQuorum 超时退位是同 term 降级。
// 修复前只 SetRole(FOLLOWER)+失效 lease，current_term_committed_ 残留 true，
// follower 仍对外报告"本任期已提交"。
TEST(RaftP0RegressionTest, CheckQuorumStepDownClearsTermCommitment) {
  const std::vector<int> ports{25751, 25752, 25753};
  PartitionablePeers peers;
  ReplicaServer server{0, ports[0]};
  server.SetClusterPorts(ports);
  const int leader_term = BringUpCommittedLeader(&server, peers.Transport(), 50);
  ASSERT_GT(leader_term, 0) << "假 peer 全在线时 0 号节点应当选 leader 并提交 no-op";
  ASSERT_EQ(server.LeaderId(), 0);

  // leader 出站 RPC 全部失败：两个 peer 都不再回 ACK，CheckQuorum 必须在
  // 宽限期（3 × election_timeout）后让它退位。
  peers.SetOnline(false);
  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() != Role::LEADER; }, 5000))
      << "多数派失联后 CheckQuorum 没有让 leader 退位";
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER);
  EXPECT_EQ(server.Term(), leader_term) << "同 term 退位不应改 term";
  EXPECT_EQ(server.LeaderId(), -1);
  EXPECT_FALSE(server.CurrentTermCommitted()) << "CheckQuorum 退位必须清 current_term_committed_";
  EXPECT_FALSE(server.LeaseValid());

  // 退位后 PreVote 一直拿不到多数派：不能靠失败选举把自己的 term 抬起来。
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(server.Term(), leader_term) << "PreVote 无多数派不应抬 term";
  EXPECT_FALSE(server.CurrentTermCommitted());
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER);

  server.StopRaft();
}

// doc14 §3.5 第 7 条：同 term 的 AppendEntries 让 leader 退位也是"同 term 降级"。
// Apply() 是 RPC 入口的私有实现，这里用真实 socket 发一条线上报文走到它。
TEST(RaftP0RegressionTest, SameTermAppendEntriesStepsDownLeaderAndClearsCommit) {
  const int port = PickFreePort(25851);
  ASSERT_GT(port, 0) << "找不到可监听的端口";
  const std::vector<int> ports{port, port + 1, port + 2};  // 后两个只占位：出站 RPC 走内存 transport
  AlwaysOnlinePeers peers;
  ReplicaServer server{0, port};
  server.SetClusterPorts(ports);
  ASSERT_TRUE(server.Start()) << "监听端口失败: " << port;
  const int leader_term = BringUpCommittedLeader(&server, peers.Transport(), 60);
  ASSERT_GT(leader_term, 0);
  const int last_index = server.LogSize();
  server.StopRaft();  // 冻结后台循环，避免心跳/选举覆盖注入后的状态
  ASSERT_EQ(server.GetRole(), Role::LEADER);

  TcpTransport client{ports};
  AppendEntriesRequest request;
  request.term = leader_term;  // 同 term：模拟"同任期另一个 leader"（Raft 只能按规则退位）
  request.leader_id = 2;
  request.prev_log_index = last_index;
  request.prev_log_term = leader_term;
  AppendEntriesReply reply;
  ASSERT_TRUE(client.SendAppendEntries(0, request, &reply)) << "同 term AE 没有到达 leader 的监听端口";

  EXPECT_TRUE(reply.success);
  EXPECT_EQ(reply.term, leader_term) << "同 term AE 不应改任期";
  EXPECT_EQ(server.Term(), leader_term);
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER) << "leader 收到同 term AE 必须退位";
  EXPECT_EQ(server.LeaderId(), 2);
  EXPECT_FALSE(server.CurrentTermCommitted()) << "同 term 退位后不得再报告本任期已提交";
  EXPECT_FALSE(server.LeaseValid());

  const auto propose = server.Propose("after", 1);
  EXPECT_FALSE(propose.success);
  EXPECT_EQ(propose.term, leader_term);
  EXPECT_EQ(propose.leader_id, 2);
}

// "Append 更高 term"路径：Apply() 抬 term 必须一步降级到位。
TEST(RaftP0RegressionTest, HigherTermAppendEntriesStepsDownAndClearsCommit) {
  const int port = PickFreePort(25951);
  ASSERT_GT(port, 0) << "找不到可监听的端口";
  const std::vector<int> ports{port, port + 1, port + 2};
  AlwaysOnlinePeers peers;
  ReplicaServer server{0, port};
  server.SetClusterPorts(ports);
  ASSERT_TRUE(server.Start()) << "监听端口失败: " << port;
  const int leader_term = BringUpCommittedLeader(&server, peers.Transport(), 60);
  ASSERT_GT(leader_term, 0);
  const int last_index = server.LogSize();
  server.StopRaft();
  ASSERT_EQ(server.GetRole(), Role::LEADER);

  TcpTransport client{ports};
  AppendEntriesRequest request;
  request.term = leader_term + 1;  // 新 leader 的任期
  request.leader_id = 2;
  request.prev_log_index = last_index;
  request.prev_log_term = leader_term;
  AppendEntriesReply reply;
  ASSERT_TRUE(client.SendAppendEntries(0, request, &reply));

  EXPECT_EQ(reply.term, leader_term + 1);
  EXPECT_EQ(server.Term(), leader_term + 1) << "更高 term 必须被接受";
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER) << "抬 term 必须同时降级";
  EXPECT_EQ(server.LeaderId(), 2);
  EXPECT_FALSE(server.CurrentTermCommitted()) << "新任期没提交过日志，不能再用于 ReadIndex/lease";
  EXPECT_FALSE(server.LeaseValid());

  const auto propose = server.Propose("after", 1);
  EXPECT_FALSE(propose.success);
  EXPECT_EQ(propose.term, leader_term + 1);
  EXPECT_EQ(propose.leader_id, 2);
}

// 同 term 快照 adopt 也是"同 term 降级"：旧 adopt_leader 只改 role/leader/lease，
// 不清 current_term_committed_。InstallSnapshotChunk 需要同时挂 store + 状态机
// 才会进入 adopt_leader 前置检查；last_index <= 本地 LastIndex 时只走幂等分支，不写盘。
TEST(RaftP0RegressionTest, SnapshotAdoptSameTermClearsLeaderContract) {
  const std::vector<int> ports{26051, 26052, 26053};
  AlwaysOnlinePeers peers;
  const auto snapshot_dir = std::filesystem::temp_directory_path() / "bustub_raft_p0_regression_snap";
  SnapshotStore store{snapshot_dir.string()};
  LogPrefixStateMachine state_machine;
  ReplicaServer server{0, ports[0]};
  server.SetClusterPorts(ports);
  server.SetSnapshotStore(&store);
  server.SetStateMachine(&state_machine);
  const int leader_term = BringUpCommittedLeader(&server, peers.Transport(), 60);
  ASSERT_GT(leader_term, 0);
  server.StopRaft();
  ASSERT_EQ(server.GetRole(), Role::LEADER);

  SnapshotChunkRequest chunk;
  chunk.term = leader_term;  // 同 term adopt
  chunk.leader_id = 2;
  chunk.last_index = 0;  // <= 本地 LastIndex：只验证 adopt 的 term/角色契约
  chunk.last_term = leader_term;
  const auto reply = server.InstallSnapshotChunk(chunk);

  EXPECT_EQ(reply.term, leader_term);
  EXPECT_EQ(server.Term(), leader_term) << "同 term adopt 不应抬任期";
  EXPECT_EQ(server.GetRole(), Role::FOLLOWER) << "adopt 同 term leader 必须降级";
  EXPECT_EQ(server.LeaderId(), 2);
  EXPECT_FALSE(server.CurrentTermCommitted()) << "adopt 路径也必须清 current_term_committed_";
  EXPECT_FALSE(server.LeaseValid());
}

}  // namespace bustub::replication
