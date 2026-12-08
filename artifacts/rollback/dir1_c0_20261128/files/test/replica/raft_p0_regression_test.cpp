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
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "replication/fault_injection.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "replication/wal_file.h"
// P4a：装配统一走 ReplicaBuilder（test/support/replica_test_env.h 暴露 Server/App/Transport），
// 不再直接调用 ReplicaServer 的 20 个 [[deprecated]] 配置 setter。
#include "../support/replica_test_env.h"

namespace bustub::replication {

using bustub::replica::test::ReplicaTestEnv;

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
 * P4a：leader/lease 时序在 Build 之前写进 ReplicaTestEnv 的配置。
 *
 * 旧写法是在 ReplicaServer 上逐个调用 SetElectionTimeoutMs/SetHeartbeatMs/
 * SetLeaseDurationMs/SetMaxClockDriftMs/SetLeaseReadEnabled；这些 setter 已标
 * [[deprecated]]，改由 ReplicaBuilder 的固定 setter 序列（doc22 §4.3 B7）统一装配。
 *
 * R-INV-14：lease 安全边界要求 lease_duration + max_clock_drift + RTT 上界 < election_timeout。
 * 这里沿用既有测试的安全组合 20 + 10 + 5 = 35ms；注意 ReplicaBuilder::Build 会调用
 * ValidateConfig，它按 20ms 的 RTT 余量校验（比 Raft 运行时的 heartbeat 余量更严格），
 * 因此 election_timeout 必须 > 50ms（本文件用 60ms）。
 */
void ConfigureLeaseLeader(ReplicaTestEnv *env, int election_timeout_ms) {
  env->Config().election_timeout_ms = election_timeout_ms;
  env->Config().heartbeat_ms = 5;
  env->Config().lease_duration_ms = 20;
  env->Config().max_clock_drift_ms = 10;
  env->Config().lease_read = true;
}

/**
 * 把 ReplicaServer 选成 leader 并等到"本任期 no-op 已提交 + lease 有效"。
 *
 * 所有"降级必须清契约"的断言都需要一个有效的 leader 契约作为对照：
 * 降级前 CurrentTermCommitted()/LeaseValid() 都为 true，降级后才可能观察到清理效果。
 * 返回 leader 的 term；任一前置条件不成立返回 -1（调用方用 ASSERT_GT 报告）。
 *
 * P4a：时序/transport 已在 Build 前配置好，本函数只负责 StartRaft + 等待。
 */
auto BringUpCommittedLeader(ReplicaTestEnv *env) -> int {
  auto &server = env->Server();
  server.StartRaft();
  if (!WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000)) {
    return -1;
  }
  if (!WaitUntil([&server] { return server.CurrentTermCommitted() && server.LeaseValid(); }, 5000)) {
    return -1;
  }
  return server.Term();
}

}  // namespace

// 核心回归：leader 在任期内收到更高 term 的 RequestVote，必须一步降级到位。
TEST(RaftP0RegressionTest, LeaderStepsDownOnHigherTermRequestVote) {
  const std::vector<int> ports{25401, 25402, 25403};  // 只有数量有意义：RPC 走内存 transport
  AlwaysOnlinePeers peers;
  ReplicaTestEnv env{0, ports[0]};
  env.Config().peers = ports;
  env.WithTransport(peers.Transport());
  // R-INV-14：安全 lease 配置：20 + 10 + 5 = 35ms < 60ms 选举超时。
  ConfigureLeaseLeader(&env, 60);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  // 只用内存 transport，不需要监听真实 socket，所以不调 Start()。
  server.StartRaft();

  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000))
      << "假 peer 全票通过，0 号节点应当选 leader，实际 role=" << RoleName(server.GetRole());
  ASSERT_EQ(server.LeaderId(), 0);
  // 证明 leader 确实是两阶段 RPC 选出来的，而不是测试直接摆出来的状态：
  // PreVote 问 2 个 peer + 正式投票问 2 个 peer = 至少 4 次；当选后要发 AppendEntries。
  //
  // 计数不能用 "WaitUntil(role==LEADER) 返回后立刻读"：StartElection() 先 SetRole(LEADER)，
  // 其后的 ReplicateOnce() 才做 append_calls++，存在"角色已可见、首轮 AppendEntries 尚未发出"
  // 的合法窗口（sanitizer 会把该窗口放大）。所以两个计数都用 WaitUntil 等；
  // 计数器本身已是 std::atomic（见 InMemoryRaftTransport），等待/读取不再是 data race。
  ASSERT_TRUE(WaitUntil([&peers] { return peers.Transport()->vote_calls.load() >= 4; }, 1000))
      << "两阶段选举至少应发出 4 次 RequestVote，实际 vote_calls=" << peers.Transport()->vote_calls.load();
  ASSERT_TRUE(WaitUntil([&peers] { return peers.Transport()->append_calls.load() > 0; }, 1000))
      << "当选 leader 后应发出首轮 AppendEntries，实际 append_calls=" << peers.Transport()->append_calls.load();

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
  // P4a：旧写法是裸 `ReplicaServer server{1, 25411}` + SetLeaseReadEnabled(true)。
  // ReplicaBuilder 要求状态机/WAL/transport 必填，这里用测试环境的内存替身（都不参与
  // 本用例断言），配置仍然是"term 0 的 follower"。peers 里必须出现 node_id=1 那一项
  // （否则 Build 的 ValidateConfig 会判越界）；本用例不 StartRaft，端口只占位。
  ReplicaTestEnv env{1, 25411};
  env.Config().peers = {25412, 25411};
  env.Config().lease_read = true;  // 打开 lease，保证 LeaseValid 检查的是"状态"而不是"开关"
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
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
  ReplicaTestEnv env{0, ports[0]};
  env.Config().peers = ports;
  env.WithTransport(peers.Transport());
  // P4a：旧写法用 50ms 选举超时；ReplicaBuilder::Build 的 ValidateConfig 按 20ms RTT 余量
  // 校验 lease 安全边界（20 + 10 + 20 = 50 不满足 < election_timeout），50ms 会被拒绝，
  // 因此改用 60ms（与文件其它用例一致）。CheckQuorum 宽限仍是 3×election_timeout。
  ConfigureLeaseLeader(&env, 60);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  const int leader_term = BringUpCommittedLeader(&env);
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
  ReplicaTestEnv env{0, port};
  env.Config().peers = ports;
  env.WithTransport(peers.Transport());
  ConfigureLeaseLeader(&env, 60);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "监听端口失败: " << port;
  const int leader_term = BringUpCommittedLeader(&env);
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
  ReplicaTestEnv env{0, port};
  env.Config().peers = ports;
  env.WithTransport(peers.Transport());
  ConfigureLeaseLeader(&env, 60);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(server.Start()) << "监听端口失败: " << port;
  const int leader_term = BringUpCommittedLeader(&env);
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
  // P4a：ReplicaTestEnv 默认在 Build 内执行 RecoverFromWal；先清掉上次运行残留的快照目录，
  // 避免恢复出一代旧状态影响本用例的 adopt 断言（旧写法不恢复，所以没这个问题）。
  std::filesystem::remove_all(snapshot_dir);
  SnapshotStore store{snapshot_dir.string()};
  LogPrefixStateMachine state_machine;
  ReplicaTestEnv env{0, ports[0]};
  env.Config().peers = ports;
  env.Config().state_machine = "log";
  env.WithTransport(peers.Transport());
  env.WithSnapshotStore(&store);
  env.WithStateMachine(&state_machine);
  ConfigureLeaseLeader(&env, 60);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  const int leader_term = BringUpCommittedLeader(&env);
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

//===----------------------------------------------------------------------===//
// P0/T09 定向测试（doc17 T09 C1–C4）：
//   T-03 并发 Propose + 重启对账（P0-2 / R-INV-05）
//   T-04 非幂等计数器 + 并发 apply（R-INV-08，exactly-once）
//   T-05 非幂等状态机 + 并发快照（R-SNAP-10）
//   T-15 单节点 + fake WAL 失败（R-INV-06 / R-INV-09）
// 这些路径此前没有任何覆盖；KV 幂等 + 串行 Propose 会把缺陷全部掩盖。
//===----------------------------------------------------------------------===//

namespace {

/** 非幂等状态机：每次 Apply 计数器 +1（重复/漏掉 apply 都会立刻暴露）。 */
class CounterStateMachine final : public StateMachine {
 public:
  void Apply(const WalEntry & /*entry*/) override {
    std::scoped_lock lock(latch_);
    counter_++;
  }

  auto Serialize(std::vector<char> *state) -> bool override {
    std::scoped_lock lock(latch_);
    state->clear();
    detail::SmPutU32(state, static_cast<std::uint32_t>(counter_));
    return true;
  }

  auto Restore(const char *data, std::size_t size) -> bool override {
    std::size_t offset = 0;
    std::uint32_t counter = 0;
    if (!detail::SmGetU32(data, size, &offset, &counter)) {
      return false;
    }
    std::scoped_lock lock(latch_);
    counter_ = static_cast<int>(counter);
    return true;
  }

  void Reset() override {
    std::scoped_lock lock(latch_);
    counter_ = 0;
  }

  auto Counter() -> int {
    std::scoped_lock lock(latch_);
    return counter_;
  }

 private:
  std::mutex latch_;
  int counter_{0};
};

/** 记录每次 Apply 的 payload 顺序（T-03 用来和 WAL 恢复出来的顺序逐条对账）。 */
class RecordingStateMachine final : public StateMachine {
 public:
  void Apply(const WalEntry &entry) override {
    std::scoped_lock lock(latch_);
    applied_.push_back(entry.payload);
  }

  auto Serialize(std::vector<char> *state) -> bool override {
    std::scoped_lock lock(latch_);
    state->clear();
    detail::SmPutU32(state, static_cast<std::uint32_t>(applied_.size()));
    for (const auto &payload : applied_) {
      detail::SmPutU32(state, static_cast<std::uint32_t>(payload.size()));
      state->insert(state->end(), payload.begin(), payload.end());
    }
    return true;
  }

  auto Restore(const char *data, std::size_t size) -> bool override {
    std::size_t offset = 0;
    std::uint32_t count = 0;
    if (!detail::SmGetU32(data, size, &offset, &count)) {
      return false;
    }
    std::vector<std::string> restored;
    for (std::uint32_t i = 0; i < count; i++) {
      std::uint32_t length = 0;
      if (!detail::SmGetU32(data, size, &offset, &length) || offset + length > size) {
        return false;
      }
      restored.emplace_back(data + offset, length);
      offset += length;
    }
    std::scoped_lock lock(latch_);
    applied_ = std::move(restored);
    return true;
  }

  void Reset() override {
    std::scoped_lock lock(latch_);
    applied_.clear();
  }

  auto Applied() -> std::vector<std::string> {
    std::scoped_lock lock(latch_);
    return applied_;
  }

 private:
  std::mutex latch_;
  std::vector<std::string> applied_;
};

/** P4a：单节点 leader 的集群 ports/transport/时序在 Build 之前写进 ReplicaTestEnv 配置。 */
void ConfigureSingleNode(ReplicaTestEnv *env, int port, int election_timeout_ms = 60) {
  env->Config().node_id = 0;
  env->Config().port = port;
  env->Config().peers = std::vector<int>{port};
  env->Config().election_timeout_ms = election_timeout_ms;
  env->Config().heartbeat_ms = 5;
}

/** 单节点 leader 启动：内存 transport 只为满足 StartElection 的前置条件（无真实 socket）。 */
auto StartSingleNode(ReplicaTestEnv *env) -> bool {
  auto &server = env->Server();
  server.StartRaft();
  return WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000);
}

}  // namespace

// T-03（doc17 T09 C4）：4 线程 × 200 条并发 Propose 全部成功后关停，
// 重读 WAL / 重启恢复必须与状态机 apply 顺序逐条一致（P0-2：内存日志顺序 == WAL 物理顺序）。
TEST(RaftP0RegressionTest, ConcurrentProposeKeepsWalOrderAcrossRestart) {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_t09_t03";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto wal_path = (dir / "wal.log").string();
  const int port = 25451;  // 只占位：出站 RPC 走内存 transport

  RecordingStateMachine machine;
  int applied_count = 0;
  {
    WalFile wal{wal_path};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    // 借用契约：wal / transport / machine 必须活过 env（env 拥有 App→Server）。
    InMemoryRaftTransport transport;
    ReplicaTestEnv env;
    ConfigureSingleNode(&env, port);
    env.WithStorageEngine(&wal).WithStateMachine(&machine).WithTransport(&transport);
    // P4a：ReplicaTestEnv 默认 WithRecovery(true)，Build 内先 RecoverFromWal（启动 WalWriter
    // IO 线程），否则 Propose/start 里的 Append 全部失败。
    ASSERT_TRUE(env.Build()) << env.Error();
    auto &server = env.Server();
    ASSERT_TRUE(StartSingleNode(&env)) << "单节点没有当选 leader";
    ASSERT_TRUE(WaitUntil([&server] { return server.CurrentTermCommitted(); }, 5000));

    constexpr int kThreads = 4;
    constexpr int kPerThread = 200;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; t++) {
      threads.emplace_back([&server, &failures, t] {
        for (int i = 0; i < kPerThread; i++) {
          const auto reply =
              server.Propose("t" + std::to_string(t) + "-" + std::to_string(i), t * kPerThread + i + 1);
          if (!reply.success) {
            failures.fetch_add(1);
          }
        }
      });
    }
    for (auto &thread : threads) {
      thread.join();
    }
    EXPECT_EQ(failures.load(), 0) << "并发 Propose 不能失败";
    ASSERT_TRUE(WaitUntil([&server] { return server.LastApplied() == server.CommitIndex(); }, 5000));
    applied_count = server.LastApplied();
    server.Shutdown();
  }

  // WAL 物理顺序 == 状态机 apply 顺序（恢复后 index→payload 不会错位）。
  WalFile reader{wal_path};
  std::string error;
  ASSERT_TRUE(reader.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reader.Recover(&entries, &error)) << error;
  const auto applied = machine.Applied();
  ASSERT_EQ(entries.size(), applied.size()) << "WAL 条数必须等于 apply 条数（含 no-op）";
  ASSERT_EQ(static_cast<int>(applied.size()), applied_count);
  for (std::size_t i = 0; i < entries.size(); i++) {
    EXPECT_EQ(entries[i].payload, applied[i]) << "WAL 第 " << i + 1 << " 条与 apply 顺序不一致";
  }

  // 恢复对账：新 server 从同一份 WAL 装回来的 LastIndex 必须与 apply 条数一致。
  WalFile reopened{wal_path};
  ASSERT_TRUE(reopened.Open(&error)) << error;
  // P4a：原来是裸 ReplicaServer + SetWalStorage + RecoverFromWal；改为 Builder 装配（默认
  // WithRecovery(true) 在 Build 内执行恢复），断言对象仍是装配出来的 ReplicaServer。
  ReplicaTestEnv restored_env;
  restored_env.Config().node_id = 0;
  restored_env.Config().port = port + 1;
  restored_env.Config().peers = std::vector<int>{port + 1};
  restored_env.WithStorageEngine(&reopened);
  ASSERT_TRUE(restored_env.Build()) << restored_env.Error();
  EXPECT_EQ(restored_env.Server().LogSize(), applied_count) << "重启后 LastIndex 与关停前不一致（WAL 少写/多写）";
  restored_env.Server().Shutdown();
}

// T-04（doc17 T09 C3）：非幂等计数器 + 4 线程并发 Propose：
// counter == CommitIndex() 且 LastApplied == CommitIndex（apply exactly-once）。
TEST(RaftP0RegressionTest, ConcurrentProposeAppliesExactlyOnce) {
  const int port = 25461;
  CounterStateMachine machine;
  InMemoryRaftTransport transport;
  ReplicaTestEnv env;
  ConfigureSingleNode(&env, port);
  env.WithStateMachine(&machine).WithTransport(&transport);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(StartSingleNode(&env));
  ASSERT_TRUE(WaitUntil([&server] { return server.CurrentTermCommitted(); }, 5000));

  constexpr int kThreads = 4;
  constexpr int kPerThread = 50;
  std::atomic<int> failures{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&server, &failures, t] {
      for (int i = 0; i < kPerThread; i++) {
        const auto reply = server.Propose("inc-" + std::to_string(t) + "-" + std::to_string(i), t * kPerThread + i + 1);
        if (!reply.success) {
          failures.fetch_add(1);
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }
  EXPECT_EQ(failures.load(), 0);
  ASSERT_TRUE(WaitUntil([&server] { return server.LastApplied() == server.CommitIndex(); }, 5000));
  EXPECT_EQ(server.LastApplied(), server.CommitIndex());
  EXPECT_EQ(machine.Counter(), server.CommitIndex())
      << "非幂等状态机的 Apply 次数必须等于提交下标：重复 apply 会多、漏 apply 会少";
  server.Shutdown();
}

// T-05（doc17 T09 C1）：非幂等状态机 + 后台持续 Propose，主线程并发 TakeSnapshot 10 次。
// 每次快照恢复到新状态机后的计数必须等于快照标号（标号落后于内容 = R-SNAP-10）。
TEST(RaftP0RegressionTest, ConcurrentSnapshotMatchesNonIdempotentState) {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_t09_t05";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  SnapshotStore store{(dir / "snap").string()};
  CounterStateMachine machine;
  InMemoryRaftTransport transport;
  ReplicaTestEnv env;
  ConfigureSingleNode(&env, 25471);
  env.WithStateMachine(&machine).WithSnapshotStore(&store).WithTransport(&transport);
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  ASSERT_TRUE(StartSingleNode(&env));
  ASSERT_TRUE(WaitUntil([&server] { return server.CurrentTermCommitted(); }, 5000));

  std::atomic<bool> stop{false};
  std::atomic<int> propose_failures{0};
  std::thread writer([&server, &stop, &propose_failures] {
    int i = 0;
    while (!stop.load()) {
      const auto reply = server.Propose("v", ++i);
      if (!reply.success) {
        propose_failures.fetch_add(1);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  for (int round = 0; round < 10; round++) {
    // 给后台写线程一点时间推进 last_applied，保证这轮快照是新一代。
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const int snapshot_index = server.TakeSnapshot();
    ASSERT_GE(snapshot_index, 1) << "round " << round << " TakeSnapshot 失败";
    int stored_index = 0;
    int stored_term = 0;
    std::vector<char> state;
    std::string error;
    ASSERT_TRUE(store.Load(&stored_index, &stored_term, &state, &error)) << error;
    EXPECT_EQ(stored_index, snapshot_index) << "round " << round << " 快照标号与 SnapshotService 返回不一致";
    CounterStateMachine restored;
    ASSERT_TRUE(restored.Restore(state.data(), state.size()));
    EXPECT_EQ(restored.Counter(), stored_index)
        << "round " << round << "：快照内容（计数器=" << restored.Counter() << "）与标号（" << stored_index
        << "）不一致 —— TakeSnapshot 没有和 apply 串行（R-SNAP-10）";
    EXPECT_EQ(server.SnapshotIndex(), stored_index);
  }

  stop.store(true);
  writer.join();
  EXPECT_EQ(propose_failures.load(), 0);
  server.Shutdown();
}

// T-15（doc17 T09 C2）：单节点 + 故障 WAL（第 2 次 AppendBatch 失败 = Propose 的落盘失败）。
// R-INV-09：self 进度只认 persisted_index_ → 未持久化条目不推进 commit；
// R-INV-06：失败必须回滚内存日志，且 Propose 不得返回成功。
TEST(RaftP0RegressionTest, SingleNodeCommitRequiresFsync) {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_t09_t15";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  const auto wal_path = (dir / "wal.log").string();
  const int port = 25481;

  WalFile inner{wal_path};
  std::string error;
  ASSERT_TRUE(inner.Open(&error)) << error;
  // 第 1 次 AppendBatch = 上任 no-op（必须成功，让 leader 契约生效）；
  // 第 2 次 = 下面 Propose 的追加（注入失败）。
  FaultPlan plan;
  plan.fail_append_at = 2;
  FaultyWalStorage faulty{&inner, plan};

  CounterStateMachine machine;
  InMemoryRaftTransport transport;
  ReplicaTestEnv env;
  ConfigureSingleNode(&env, port);
  env.WithStorageEngine(&faulty).WithStateMachine(&machine).WithTransport(&transport);
  // P4a：原 SetWalStorage/SetStateMachine/SetClusterPorts/SetTransport/时序 setter 由 Builder
  // 装配；默认 WithRecovery(true) 在 Build 内 RecoverFromWal（启动 WalWriter IO 线程）。
  ASSERT_TRUE(env.Build()) << env.Error();
  auto &server = env.Server();
  server.StartRaft();
  ASSERT_TRUE(WaitUntil([&server] { return server.GetRole() == Role::LEADER; }, 5000));
  ASSERT_TRUE(WaitUntil([&server] { return server.CurrentTermCommitted(); }, 5000))
      << "no-op 落盘成功后必须能提交（R-INV-09：self 进度用 persisted_index_）";

  const int committed_before = server.CommitIndex();
  const int log_before = server.LogSize();
  const auto reply = server.Propose("not-durable", 1);
  EXPECT_FALSE(reply.success) << "WAL fsync 失败时 Propose 不能返回成功";
  EXPECT_EQ(server.CommitIndex(), committed_before) << "未持久化条目不得推进 commit（R-INV-09）";
  EXPECT_EQ(server.LastApplied(), committed_before);
  EXPECT_EQ(server.LogSize(), log_before) << "R-INV-06：WAL 失败后内存日志必须回滚";
  EXPECT_EQ(server.PersistErrors(), 1);
  server.Shutdown();
}

}  // namespace bustub::replication
