//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// term_vote_lease_safety_test.cpp
//
// 方向一 C5：term / vote / lease 安全（docs/整合/33 C5、docs/整合/32 §5/§7、docs/整合/34 §6）。
//
// 覆盖（每条都能独立失败，断言对应"期望恢复状态/不变量"）：
//   1) 高 term 拉票 → leader 一步降级：role / leader / current_term_committed_ / lease 全收口，
//      且 (term, voted_for) 必须先落盘到 HST1 再回复 granted（I1/I4/I5）；
//   2) 投票落盘失败 → **不产生外部效果**：granted=false、内存 term 不超前磁盘、
//      leader 契约立即作废（I4 的失败方向）；
//   3) 时钟跳变 → lease 只会提前失效、绝不延长（单调钟口径 + drift 余量，R-INV-14）；
//   4) lease 边界：有效窗口 = lease_duration - max_clock_drift；不安全配置拒绝开启/运行期关闭；
//   5) 分区旧 leader → 严格 ReadIndex 失败、CheckQuorum 同 term 退位、读写都被拒（I1/I10）；
//   6) 重复投票幂等、同任期换候选人拒绝、更高任期重新投票（I5 一任期一票）；
//   7) ReadIndex 只接受 `reply.term == round_term && reply.success` 的 ACK：
//      伪造旧 term / success=false 的回包不得计入多数派确认（I10 / R-INV-11）；
//   8) A-1…A-4 apply/可见性崩溃点探针按指令边界触发（A-1 逐条 apply 之间、A-2、A-3、A-4）；
//   9) 配置层（startup::ValidateConfig）拒绝不安全 lease 配置（与运行期 setter 双层防线）。
//
// 装配说明（不依赖端口 / 真实 socket / WAL / SQL）：
//   - 直接构造 `RaftNode`（借用 LogStore + InMemoryRaftTransport + 真实临时 HST1 文件）；
//   - 线程只开 RaftLoop（StartRaft/StopRaft），fake peer 由 transport handler 提供；
//   - 单调钟用 test/support/faulty_clock.h 注入（`RaftTestHooks::monotonic_now` 的
//     raw fn+ctx），测试手动推进时间，因此 lease 边界/时钟跳变是**确定性**的、不 sleep
//     等过期；
//   - 崩溃点探针 / 落盘失败注入都走 `RaftTestHooks`（生产默认 nullptr，零行为变化）。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/config.h"
#include "replication/hard_state.h"
#include "replication/in_memory_raft_transport.h"
#include "replication/log_store.h"
#include "replication/raft_messages.h"
#include "replication/raft_node.h"
#include "replication/startup.h"
#include "replication/state_machine.h"
#include "replication/state_machine_host.h"
#include "replication/wal_entry.h"

#include "../support/faulty_clock.h"

namespace bustub::replication {

namespace {

using SteadyClock = std::chrono::steady_clock;
using replica::test::FaultyClock;

// ─────────────────────────────────────────────────────────────────────────────
// 探针记录器：崩溃点钩子是函数指针（不能捕获），用 TU 内静态指针转发。
// gtest 默认串行执行用例，所以这些全局量不需要跨用例并发保护。
// ─────────────────────────────────────────────────────────────────────────────

/** 记录探针触发顺序（"A1:index:applied" / "A2:target" / "A3:index" / "A4:success:index"）。 */
struct ProbeLog {
  std::mutex mutex;
  std::vector<std::string> events;

  void Add(const std::string &event) {
    std::scoped_lock lock(mutex);
    events.push_back(event);
  }

  auto Snapshot() -> std::vector<std::string> {
    std::scoped_lock lock(mutex);
    return events;
  }

  void Clear() {
    std::scoped_lock lock(mutex);
    events.clear();
  }
};

ProbeLog *g_probe{nullptr};
/** 方向一 C5：HST1 落盘失败的软故障注入开关（只在测试里打开）。 */
std::atomic<bool> g_fail_hard_state{false};

void HookMidApply(int index, int applied_in_batch) {
  if (g_probe != nullptr) {
    g_probe->Add("A1:" + std::to_string(index) + ":" + std::to_string(applied_in_batch));
  }
}

void HookAfterApplyBeforeLastApplied(int target) {
  if (g_probe != nullptr) {
    g_probe->Add("A2:" + std::to_string(target));
  }
}

void HookAfterApplyBeforeReply(int index) {
  if (g_probe != nullptr) {
    g_probe->Add("A3:" + std::to_string(index));
  }
}

void HookAfterApplyBeforeAck(bool success, int index) {
  if (g_probe != nullptr) {
    g_probe->Add("A4:" + std::string(success ? "1" : "0") + ":" + std::to_string(index));
  }
}

auto HookHardStateSaveFail(int /*term*/, int /*voted_for*/) -> bool { return g_fail_hard_state.load(); }

// ─────────────────────────────────────────────────────────────────────────────
// 小工具
// ─────────────────────────────────────────────────────────────────────────────

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
  while (SteadyClock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return predicate();
}

/** 读磁盘 HST1 的真实内容（重启视角）：用于断言"先落盘再产生外部效果"。 */
struct DiskHardState {
  bool ok{false};
  int term{0};
  int voted_for{0};
};

auto ReadDiskHardState(const std::string &path) -> DiskHardState {
  DiskHardState result;
  HardState state(path);
  std::string error;
  if (!state.Load(&error)) {
    return result;
  }
  result.ok = true;
  result.term = state.Term();
  result.voted_for = state.VotedFor();
  return result;
}

/** 生产装配里由 tcp_transport.cpp 提供的 fill_append_entries 的测试等价物（整段带上）。 */
void FillAppendEntriesForTest(const LogStore &log, int from_index, AppendEntriesRequest *request) {
  if (request == nullptr) {
    return;
  }
  request->entries.clear();
  const int last = log.LastIndex();
  for (int index = std::max(1, from_index); index <= last; ++index) {
    request->entries.push_back(log.EntryAt(index));
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// 装配：单机 RaftNode + 内存 transport + 临时 HST1 + 可注入单调钟
// ─────────────────────────────────────────────────────────────────────────────

struct HarnessOptions {
  int heartbeat_ms{5};
  int election_ms{60};
  int lease_ms{20};
  int drift_ms{10};
  bool lease_enabled{true};
};

/**
 * 只装配 RaftNode 需要的依赖：
 *   - LogStore：借用（内存日志，不落 WAL，测试只关心 term/vote/lease/apply 语义）；
 *   - HardState：真实临时文件（HST1），可重复读盘校验"先落盘"；
 *   - StateMachineHost + KvStateMachine：apply/ReadIndex 的真实承接方；
 *   - InMemoryRaftTransport：fake peer（在线/分区两种模式）；
 *   - monotonic_now：FaultyClock，测试手动推进（线程安全：一把小锁）。
 */
class NodeHarness {
 public:
  explicit NodeHarness(HarnessOptions options = HarnessOptions{}) : options_(options) {
    const auto tag = reinterpret_cast<std::uintptr_t>(this);
    dir_ = std::filesystem::temp_directory_path() / ("bustub_c5_tvl_" + std::to_string(tag));
    std::error_code error;
    std::filesystem::remove_all(dir_, error);
    std::filesystem::create_directories(dir_, error);

    hard_state_ = std::make_unique<HardState>((dir_ / "hard_state.bin").string());
    deps_.hard_state = hard_state_.get();
    deps_.state_machine_host = &host_;
    // 与生产装配一致：ReplicateOnce 需要它把 entries 组进 AppendEntries。
    deps_.fill_append_entries = &FillAppendEntriesForTest;
    // 方向一 C5：HST1 落盘失败的软故障注入（默认开关关闭 → 行为与生产一致）。
    deps_.test_hooks.hard_state_save_fail = &HookHardStateSaveFail;
    // 方向一 C5（P2-1a）：单调钟注入走 RaftTestHooks 的 raw fn+ctx（static thunk + this）。
    deps_.test_hooks.monotonic_now = &NodeHarness::ClockThunk;
    deps_.test_hooks.monotonic_now_ctx = this;
    ConfigurePeers();

    // 默认构造（RaftNode 拥有内部 log_），依赖在 StartRaft 之前经 Deps() 装配。
    // 注意：生产路径用 ReplicaServer 的 setter 装配同一份 deps_；这里等价于"装配期注入"。
    node_ = std::make_unique<RaftNode>();
    node_->Deps() = deps_;
    node_->SetNodeId(0);
    node_->SetHeartbeatMs(options_.heartbeat_ms);
    node_->SetElectionTimeoutMs(options_.election_ms);
    node_->SetLeaseDurationMs(options_.lease_ms);
    node_->SetMaxClockDriftMs(options_.drift_ms);
    node_->SetClusterPorts(Ports());
    {
      std::scoped_lock lock(node_->Latch());
      node_->SetTransportLocked(&transport_);
    }
    node_->SetLeaseReadEnabled(options_.lease_enabled);
  }

  ~NodeHarness() {
    if (node_ != nullptr) {
      node_->StopRaft();  // std::thread 成员析构前必须 join，否则 std::terminate
    }
    std::error_code error;
    std::filesystem::remove_all(dir_, error);
  }

  NodeHarness(const NodeHarness &) = delete;
  auto operator=(const NodeHarness &) -> NodeHarness & = delete;
  NodeHarness(NodeHarness &&) = delete;
  auto operator=(NodeHarness &&) -> NodeHarness & = delete;

  auto Node() -> RaftNode * { return node_.get(); }
  auto Transport() -> InMemoryRaftTransport * { return &transport_; }
  auto Host() -> StateMachineHost * { return &host_; }
  auto Machine() -> KvStateMachine * { return &machine_; }
  auto DiskPath() const -> const std::string & { return hard_state_->Path(); }
  auto Options() const -> const HarnessOptions & { return options_; }

  static auto Ports() -> std::vector<int> { return {19000, 19001, 19002}; }

  /** 推进注入的单调钟（只影响 lease / 选举 deadline / 心跳节流，不影响真实 sleep）。 */
  void Advance(std::chrono::milliseconds delta) {
    std::scoped_lock lock(clock_mutex_);
    clock_.AdvanceSteady(delta);
  }

  /**
   * 反复推进时钟直到 predicate 成立（真实 sleep 2ms 给 RaftLoop 线程跑）。
   * step 是每次推进的仿真时间；timeout 是真实时间上限。
   */
  auto AdvanceUntil(const std::function<bool()> &predicate, std::chrono::milliseconds step, int timeout_ms) -> bool {
    const auto deadline = SteadyClock::now() + std::chrono::milliseconds(timeout_ms);
    while (SteadyClock::now() < deadline) {
      if (predicate()) {
        return true;
      }
      Advance(step);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
  }

  /** fake peer 在线/分区切换（handler 内读原子量，因此可在 RaftLoop 运行时安全切换）。 */
  void SetPeersOnline(bool online) { peers_online_.store(online); }

  auto ReadDisk() -> DiskHardState { return ReadDiskHardState(DiskPath()); }

 private:
  /**
   * RaftTestHooks::monotonic_now 的 static thunk：ctx = this，锁内读 FaultyClock
   * （与改造前的 lambda 语义逐字等价：同一把 clock_mutex_、同一个 SteadyNow()）。
   */
  static auto ClockThunk(void *ctx) -> std::chrono::steady_clock::time_point {
    auto *self = static_cast<NodeHarness *>(ctx);
    std::scoped_lock lock(self->clock_mutex_);
    return self->clock_.SteadyNow();
  }

  void ConfigurePeers() {
    transport_.vote_handler = [this](int /*peer*/, const RequestVoteRequest &request, RequestVoteReply *reply) {
      if (!peers_online_.load() || reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->granted = true;
      return true;
    };
    transport_.append_handler = [this](int /*peer*/, const AppendEntriesRequest &request, AppendEntriesReply *reply) {
      if (!peers_online_.load() || reply == nullptr) {
        return false;
      }
      reply->term = request.term;
      reply->success = true;
      reply->match_index = request.prev_log_index + static_cast<int>(request.entries.size());
      return true;
    };
  }

  HarnessOptions options_;
  std::filesystem::path dir_;
  FaultyClock clock_;
  std::mutex clock_mutex_;
  std::atomic<bool> peers_online_{true};
  InMemoryRaftTransport transport_;
  KvStateMachine machine_;
  StateMachineHost host_{&machine_};
  std::unique_ptr<HardState> hard_state_;
  RaftDeps deps_;
  // 声明顺序保证 ctx 不悬空：node_ 声明在 clock_/clock_mutex_ 之后，逆序析构时先于
  // clock_ 销毁；deps_ 只借用 ctx，不拥有。
  std::unique_ptr<RaftNode> node_;
};

/**
 * 让单节点当选并提交当前任期 no-op（No-op 提交后 current_term_committed_/lease 才可能生效）。
 *
 * 两阶段选举、no-op 复制/提交、apply 都在 RaftLoop 里同步完成；这里推进时钟触发选举，
 * 观测到 LEADER 后 StopRaft，返回当选任期。返回 -1 = 没选上（用例里用 ASSERT_GT 报告）。
 */
auto MakeLeader(NodeHarness *harness) -> int {
  harness->Node()->StartRaft();
  if (!harness->AdvanceUntil([harness] { return harness->Node()->GetRole() == Role::LEADER; },
                             std::chrono::milliseconds(100), 5000)) {
    harness->Node()->StopRaft();
    return -1;
  }
  // join 前 StartElection 会跑完"no-op append + ReplicateOnce + ApplyCommitted"，
  // 所以 StopRaft 之后 leader 契约（当前任期已提交）已经完整建立。
  harness->Node()->StopRaft();
  return harness->Node()->Term();
}

/** 建一个日志条目（payload 是 KvStateMachine 的 k=v 格式）。 */
auto MakeEntry(int term, int index, const std::string &key, const std::string &value) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.index = index;
  entry.lsn = static_cast<lsn_t>(index);
  entry.payload = key + "=" + value;
  return entry;
}

/** 典型 leader 就绪断言：当选、当前任期已提交、lease 有效。 */
void AssertLeaderContractReady(NodeHarness *harness) {
  ASSERT_TRUE(harness->Node()->CurrentTermCommitted()) << "leader 上任 no-op 应已提交";
  ASSERT_TRUE(harness->Node()->LeaseValid()) << "lease 配置安全且已续约，应有效";
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// 用例
// ─────────────────────────────────────────────────────────────────────────────

class TermVoteLeaseSafetyTest : public ::testing::Test {
 protected:
  void TearDown() override {
    g_probe = nullptr;
    g_fail_hard_state.store(false);
  }
};

// 1) 配置层：startup::ValidateConfig 拒绝不安全 lease 配置（运行期 setter 另有用例）。
TEST_F(TermVoteLeaseSafetyTest, ConfigValidationRejectsUnsafeLease) {
  auto base = []() {
    ReplicaConfig config;
    config.node_id = 0;
    config.port = 19000;
    config.peers = {19000};
    config.state_machine = "log";
    config.lease_read = true;
    return config;
  };
  auto errors_of = [](const ReplicaConfig &config) {
    const auto check = ValidateConfig(config);
    std::string joined;
    for (const auto &error : check.errors) {
      joined += error + "\n";
    }
    return joined;
  };

  // 安全默认配置：150 + 20 + 20 = 190 < 300 —— 不得报 lease 错误。
  EXPECT_EQ(errors_of(base()), "") << "默认 lease 配置应通过 ValidateConfig";

  // ① L + drift + RTT_margin >= election_timeout：拒绝。
  {
    auto config = base();
    config.lease_duration_ms = 280;  // 280 + 20 + 20 = 320 >= 300
    EXPECT_NE(errors_of(config).find("unsafe lease config"), std::string::npos);
  }
  // ② 边界相等也必须拒绝（公式是严格小于）。
  {
    auto config = base();
    config.lease_duration_ms = 130;
    config.max_clock_drift_ms = 150;  // 130 + 150 + 20 = 300 == 300
    EXPECT_NE(errors_of(config).find("unsafe lease config"), std::string::npos);
  }
  // ③ 负漂移：拒绝。
  {
    auto config = base();
    config.max_clock_drift_ms = -5;
    EXPECT_NE(errors_of(config).find("max_clock_drift_ms must be >= 0"), std::string::npos);
  }
  // ④ lease 长度 < 1：拒绝（即使没开 lease_read 也是结构性错误）。
  {
    auto config = base();
    config.lease_read = false;
    config.lease_duration_ms = 0;
    EXPECT_NE(errors_of(config).find("lease_duration_ms must be >= 1"), std::string::npos);
  }
  // ⑤ 漂移吃掉安全预算：拒绝。
  {
    auto config = base();
    config.max_clock_drift_ms = 200;  // 150 + 200 + 20 = 370 >= 300
    EXPECT_NE(errors_of(config).find("unsafe lease config"), std::string::npos);
  }
}

// 2) 运行期：不安全配置下 SetLeaseReadEnabled 必须拒绝；改回安全也不会自动开启。
TEST_F(TermVoteLeaseSafetyTest, RuntimeLeaseEnableRejectsUnsafeConfig) {
  NodeHarness harness(HarnessOptions{5, 60, 20, 10, /*lease_enabled=*/false});
  ASSERT_GT(MakeLeader(&harness), 0);
  ASSERT_TRUE(harness.Node()->CurrentTermCommitted());
  EXPECT_FALSE(harness.Node()->LeaseValid()) << "lease 未开启时不得有效";

  // 不安全配置（20 + 10 + 5 = 35 >= 10）下尝试开启：必须拒绝。
  harness.Node()->SetElectionTimeoutMs(10);
  harness.Node()->SetLeaseReadEnabled(true);
  harness.Node()->SetElectionTimeoutMs(60);  // 改回安全配置（不得因此自动开启）

  // 再跑几轮心跳：若上面的 enable 被错误接受，lease 会被续约成"有效"。
  harness.Node()->StartRaft();
  const auto halted = harness.AdvanceUntil([] { return false; }, std::chrono::milliseconds(10), 300);
  harness.Node()->StopRaft();
  (void)halted;
  EXPECT_FALSE(harness.Node()->LeaseValid()) << "不安全配置下的 enable 必须被拒绝，恢复安全配置后也不得自动开启";
  EXPECT_EQ(harness.Node()->LeaseReads(), 0U) << "lease 关闭时不应出现 lease 快路径读";

  // 显式重新开启（此时配置安全）→ 下一轮心跳续约后 lease 有效。
  harness.Node()->SetLeaseReadEnabled(true);
  harness.Node()->StartRaft();
  ASSERT_TRUE(
      harness.AdvanceUntil([&harness] { return harness.Node()->LeaseValid(); }, std::chrono::milliseconds(10), 5000))
      << "配置安全且显式开启后，心跳续约应让 lease 有效";
  harness.Node()->StopRaft();
}

// 3) 高 term 拉票：leader 一步降级，且 (term, voted_for) 先落盘到 HST1 再回复 granted。
TEST_F(TermVoteLeaseSafetyTest, HigherTermVoteStepsDownLeaderAndPersistsBeforeReply) {
  NodeHarness harness;
  const int leader_term = MakeLeader(&harness);
  ASSERT_GT(leader_term, 0) << "单节点（fake peer 全票）应能当选";
  AssertLeaderContractReady(&harness);

  const auto disk_before = harness.ReadDisk();
  ASSERT_TRUE(disk_before.ok);
  EXPECT_EQ(disk_before.term, leader_term);
  EXPECT_EQ(disk_before.voted_for, 0) << "候选人先把自己的票落盘";
  EXPECT_EQ(harness.Node()->LogSize(), 1) << "leader 上任 no-op 应已进日志（诊断）";

  RequestVoteRequest vote;
  vote.term = leader_term + 1;
  vote.candidate_id = 2;
  vote.last_log_index = harness.Node()->LogSize();
  vote.last_log_term = harness.Node()->Log().LastTerm();  // 与本节点日志一样新 → 必须赞成
  vote.pre_vote = false;
  ASSERT_EQ(vote.last_log_term, leader_term) << "leader 的 no-op 应属于当前任期";

  const auto reply = harness.Node()->Vote(vote);
  EXPECT_TRUE(reply.granted) << "日志不落后且本任期没投过票，应当赞成";
  EXPECT_EQ(reply.term, leader_term + 1);

  // ---- 核心断言：抬 term 的同时必须完整降级（I1）----
  EXPECT_EQ(harness.Node()->Term(), leader_term + 1) << "更高 term 必须被接受";
  EXPECT_EQ(harness.Node()->GetRole(), Role::FOLLOWER) << "旧实现只改 term，role 仍是 LEADER";
  EXPECT_EQ(harness.Node()->LeaderId(), -1) << "只是被拉票，还没有新 leader 的心跳";
  EXPECT_FALSE(harness.Node()->CurrentTermCommitted()) << "新任期没提交过日志，不能再用于 ReadIndex/lease";
  EXPECT_FALSE(harness.Node()->LeaseValid()) << "term 变更必须让旧 lease 失效";

  // ---- 核心断言：外部效果（granted）之前必须已经落盘（I4）----
  const auto disk_after = harness.ReadDisk();
  ASSERT_TRUE(disk_after.ok);
  EXPECT_EQ(disk_after.term, leader_term + 1) << "回复 granted 前 HST1 必须已经有新 term";
  EXPECT_EQ(disk_after.voted_for, 2) << "回复 granted 前 HST1 必须已经记下投给谁";

  // 降级后的写/读必须被拒，且回复带正确的 (term, leader)。
  const auto propose = harness.Node()->Propose("x", 100);
  EXPECT_FALSE(propose.success) << "降级后不应再接受客户端写";
  EXPECT_EQ(propose.term, leader_term + 1);
  EXPECT_EQ(propose.leader_id, -1);

  QueryRequest query;
  query.key = "x";
  query.term = leader_term + 1;
  const auto query_reply = harness.Node()->Query(query);
  EXPECT_FALSE(query_reply.success) << "follower 不能给线性一致读";
  EXPECT_EQ(query_reply.read_index, -1) << "失败路径不得泄漏读点";
}

// 4) 投票落盘失败：不产生任何外部效果，内存 term 不超前磁盘。
TEST_F(TermVoteLeaseSafetyTest, VotePersistFailureGrantsNothing) {
  NodeHarness harness;
  ASSERT_EQ(harness.Node()->Term(), 0);

  g_fail_hard_state.store(true);
  RequestVoteRequest vote;
  vote.term = 5;
  vote.candidate_id = 1;
  vote.last_log_index = 0;
  vote.last_log_term = 0;
  vote.pre_vote = false;

  const auto reply = harness.Node()->Vote(vote);
  EXPECT_FALSE(reply.granted) << "投票记录没落盘，绝不能回复 granted=true";
  EXPECT_EQ(reply.term, 0) << "落盘失败时不得在回复里暴露未持久化的 term";
  EXPECT_EQ(harness.Node()->Term(), 0) << "内存 term 不得超前磁盘";
  EXPECT_GE(harness.Node()->PersistErrors(), 1);
  const auto disk_failed = harness.ReadDisk();
  ASSERT_TRUE(disk_failed.ok);
  EXPECT_EQ(disk_failed.term, 0) << "磁盘 HST1 必须保持旧 term";
  EXPECT_EQ(disk_failed.voted_for, -1) << "磁盘 HST1 不得记下一张没发出去的票";

  // 磁盘恢复后重试：同一个请求必须能正常投出去（失败是可恢复的，不污染状态）。
  g_fail_hard_state.store(false);
  const auto retry = harness.Node()->Vote(vote);
  EXPECT_TRUE(retry.granted);
  EXPECT_EQ(harness.Node()->Term(), 5);
  const auto disk_ok = harness.ReadDisk();
  ASSERT_TRUE(disk_ok.ok);
  EXPECT_EQ(disk_ok.term, 5);
  EXPECT_EQ(disk_ok.voted_for, 1);
}

// 5) leader 收到高 term 拉票但落盘失败：立即作废 leader 契约，但 term 不超前磁盘。
TEST_F(TermVoteLeaseSafetyTest, LeaderVotePersistFailureStepsDownWithoutAdvancingTerm) {
  NodeHarness harness;
  const int leader_term = MakeLeader(&harness);
  ASSERT_GT(leader_term, 0);
  AssertLeaderContractReady(&harness);

  g_fail_hard_state.store(true);
  RequestVoteRequest vote;
  vote.term = leader_term + 1;
  vote.candidate_id = 2;
  vote.last_log_index = harness.Node()->LogSize();
  vote.last_log_term = leader_term;
  vote.pre_vote = false;

  const auto reply = harness.Node()->Vote(vote);
  EXPECT_FALSE(reply.granted) << "没落盘就不投票";
  EXPECT_EQ(harness.Node()->Term(), leader_term) << "内存 term 不得超前磁盘（否则重启后会回到旧 term）";
  EXPECT_EQ(harness.Node()->GetRole(), Role::FOLLOWER) << "看到更高 term 后宁可不服务，也不能继续当旧 leader";
  EXPECT_EQ(harness.Node()->LeaderId(), -1);
  EXPECT_FALSE(harness.Node()->CurrentTermCommitted()) << "leader 契约必须整体作废";
  EXPECT_FALSE(harness.Node()->LeaseValid());
  EXPECT_GE(harness.Node()->PersistErrors(), 1);

  const auto disk = harness.ReadDisk();
  ASSERT_TRUE(disk.ok);
  EXPECT_EQ(disk.term, leader_term) << "磁盘 HST1 保持旧 term";
  EXPECT_EQ(disk.voted_for, 0) << "磁盘 HST1 仍是上一任期自己的票";

  // 故障恢复后，同一高 term 请求可以正常完成"抬 term + 记票"。
  g_fail_hard_state.store(false);
  vote.candidate_id = 3;
  const auto retry = harness.Node()->Vote(vote);
  EXPECT_TRUE(retry.granted);
  EXPECT_EQ(harness.Node()->Term(), leader_term + 1);
  const auto disk_ok = harness.ReadDisk();
  ASSERT_TRUE(disk_ok.ok);
  EXPECT_EQ(disk_ok.term, leader_term + 1);
  EXPECT_EQ(disk_ok.voted_for, 3);
}

// 6) 重复投票幂等；同任期不能改投；更高任期必须重新记票。
TEST_F(TermVoteLeaseSafetyTest, DuplicateVoteIsIdempotentButSameTermReVoteRejected) {
  NodeHarness harness;
  RequestVoteRequest vote;
  vote.term = 3;
  vote.candidate_id = 1;
  vote.last_log_index = 0;
  vote.last_log_term = 0;
  vote.pre_vote = false;

  const auto first = harness.Node()->Vote(vote);
  EXPECT_TRUE(first.granted);
  EXPECT_EQ(first.term, 3);
  auto disk = harness.ReadDisk();
  ASSERT_TRUE(disk.ok);
  EXPECT_EQ(disk.term, 3);
  EXPECT_EQ(disk.voted_for, 1);

  // 同一任期、同一候选人重复拉票（RPC 重试）：幂等赞成，不改状态。
  const auto duplicate = harness.Node()->Vote(vote);
  EXPECT_TRUE(duplicate.granted) << "同一任期同一候选人的重复拉票必须幂等赞成";
  EXPECT_EQ(duplicate.term, 3);
  disk = harness.ReadDisk();
  ASSERT_TRUE(disk.ok);
  EXPECT_EQ(disk.voted_for, 1);

  // 同一任期、另一个候选人：拒绝（一任期一票）。
  vote.candidate_id = 2;
  const auto other_candidate = harness.Node()->Vote(vote);
  EXPECT_FALSE(other_candidate.granted) << "同任期不能改投别人";
  EXPECT_EQ(other_candidate.term, 3);
  disk = harness.ReadDisk();
  ASSERT_TRUE(disk.ok);
  EXPECT_EQ(disk.voted_for, 1) << "被拒绝的请求不得改磁盘上的投票";

  // 更低 term 的拉票：拒绝，且不改变 term。
  vote.term = 2;
  vote.candidate_id = 3;
  const auto stale = harness.Node()->Vote(vote);
  EXPECT_FALSE(stale.granted);
  EXPECT_EQ(stale.term, 3);

  // 更高 term：清票后可以重新投（voted_for 属于任期）。
  vote.term = 4;
  vote.candidate_id = 1;
  const auto next_term = harness.Node()->Vote(vote);
  EXPECT_TRUE(next_term.granted);
  EXPECT_EQ(harness.Node()->Term(), 4);
  disk = harness.ReadDisk();
  ASSERT_TRUE(disk.ok);
  EXPECT_EQ(disk.term, 4);
  EXPECT_EQ(disk.voted_for, 1);
}

// 7) 正式选举的 term 抬升同样"先落盘"：HST1 失败时不得抬内存 term、不得对外拉票。
TEST_F(TermVoteLeaseSafetyTest, CandidateTermBumpPersistFailureKeepsTermAndDisk) {
  NodeHarness harness;
  const int disk_term_before = harness.ReadDisk().term;

  g_fail_hard_state.store(true);
  harness.Node()->StartRaft();
  // 每轮选举都会尝试落盘 (term+1, self)；注入失败后 persist_errors_ 增长。
  ASSERT_TRUE(harness.AdvanceUntil([&harness] { return harness.Node()->PersistErrors() >= 1; },
                                   std::chrono::milliseconds(100), 5000))
      << "选举的 hard-state 落盘失败应被观测到";
  harness.Node()->StopRaft();

  EXPECT_EQ(harness.Node()->Term(), 0) << "落盘失败时不得抬内存 term（否则重启后 term 回退）";
  EXPECT_EQ(harness.Node()->GetRole(), Role::FOLLOWER) << "没落盘的候选人不得继续以 candidate 身份拉票";
  const auto disk_failed = harness.ReadDisk();
  ASSERT_TRUE(disk_failed.ok);
  EXPECT_EQ(disk_failed.term, disk_term_before) << "磁盘 HST1 必须保持旧 term";
  EXPECT_EQ(disk_failed.voted_for, -1) << "磁盘 HST1 不得记下没落盘成功的自投票";

  // 磁盘恢复后重新选举：应正常抬到 term+1 并把自投票落盘。
  g_fail_hard_state.store(false);
  harness.Node()->StartRaft();
  ASSERT_TRUE(harness.AdvanceUntil([&harness] { return harness.Node()->GetRole() == Role::LEADER; },
                                   std::chrono::milliseconds(100), 5000));
  harness.Node()->StopRaft();
  const auto disk_ok = harness.ReadDisk();
  ASSERT_TRUE(disk_ok.ok);
  EXPECT_EQ(disk_ok.term, harness.Node()->Term());
  EXPECT_EQ(disk_ok.voted_for, 0) << "候选人自己的票必须先落盘再对外拉票";
  EXPECT_GT(harness.Node()->Term(), 0);
}

// 8) lease 边界：有效窗口 = lease_duration - max_clock_drift（可注入单调钟，确定性断言）。
TEST_F(TermVoteLeaseSafetyTest, LeaseValidUsesInjectedClockAndDriftBoundary) {
  NodeHarness harness(HarnessOptions{5, 60, 20, 10, true});
  ASSERT_GT(MakeLeader(&harness), 0);
  AssertLeaderContractReady(&harness);
  // MakeLeader 之后时钟冻结：最后一轮续约的 lease_expiry_ = now + 20ms。
  EXPECT_TRUE(harness.Node()->LeaseValid());

  // 漂移余量：now + drift < expiry ⇒ 有效窗口只有 20 - 10 = 10ms。
  harness.Advance(std::chrono::milliseconds(9));
  EXPECT_TRUE(harness.Node()->LeaseValid()) << "now + drift = 19ms < 20ms，仍在安全窗口内";
  harness.Advance(std::chrono::milliseconds(1));
  EXPECT_FALSE(harness.Node()->LeaseValid()) << "now + drift = 20ms 必须失效（漂移余量是硬边界）";

  // 再前进 1ms 也只可能更失效（单调钟不会回退）。
  harness.Advance(std::chrono::milliseconds(1));
  EXPECT_FALSE(harness.Node()->LeaseValid());
}

// 9) max_clock_drift 吃掉整个 lease 窗口时，lease 从一开始就不得报告"有效"。
TEST_F(TermVoteLeaseSafetyTest, LeaseNeverValidWhenDriftConsumesWindow) {
  // 20 + 20 + 5 = 45 < 60：配置"安全"（不会选出互相打架的 leader），但 drift == lease，
  // 本地时钟口径下已没有安全窗口 → LeaseValid 必须恒 false。
  NodeHarness harness(HarnessOptions{5, 60, 20, 20, true});
  ASSERT_GT(MakeLeader(&harness), 0);
  ASSERT_TRUE(harness.Node()->CurrentTermCommitted());
  EXPECT_FALSE(harness.Node()->LeaseValid()) << "drift 吃掉整个 lease 窗口后不得对外报告 lease 有效";

  // 严格 ReadIndex 仍应可用（lease 关闭只是失去快路径，不是失去读能力）。
  QueryRequest query;
  query.key = "missing";
  const auto reply = harness.Node()->Query(query);
  EXPECT_TRUE(reply.success) << "lease 无效时必须回退到严格 ReadIndex";
  EXPECT_GE(reply.read_index, 0);
}

// 10) 时钟跳变：向前跳变只会让 lease 提前失效，绝不能延长；读走严格 ReadIndex 回退。
TEST_F(TermVoteLeaseSafetyTest, ClockJumpOnlyShortensLease) {
  NodeHarness harness;
  ASSERT_GT(MakeLeader(&harness), 0);
  AssertLeaderContractReady(&harness);
  const auto lease_reads_before = harness.Node()->LeaseReads();
  const auto fallbacks_before = harness.Node()->LeaseFallbacks();

  // 单调钟向前跳 5s（远超 lease 窗口）：等价"本节点醒来发现时间已过去很久"，必须失效。
  harness.Advance(std::chrono::milliseconds(5000));
  EXPECT_FALSE(harness.Node()->LeaseValid()) << "单调钟向前跳变只可能让 lease 失效";

  // lease 失效后读必须回退到严格 ReadIndex（不是返回可能过期的 lease 快照）。
  QueryRequest query;
  query.key = "missing";
  const auto reply = harness.Node()->Query(query);
  EXPECT_TRUE(reply.success) << "fake peer 在线，严格 ReadIndex 应成功";
  EXPECT_GT(reply.read_index, 0);
  EXPECT_EQ(harness.Node()->LeaseReads(), lease_reads_before) << "跳变后不得再走 lease 快路径";
  EXPECT_GT(harness.Node()->LeaseFallbacks(), fallbacks_before) << "应记录一次 ReadIndex 回退";
}

// 11) 分区旧 leader：严格读先失败；CheckQuorum 同 term 退位；之后读写都被拒。
TEST_F(TermVoteLeaseSafetyTest, PartitionedOldLeaderStepsDownAndRejectsRequests) {
  NodeHarness harness;
  harness.Node()->StartRaft();
  ASSERT_TRUE(harness.AdvanceUntil([&harness] { return harness.Node()->GetRole() == Role::LEADER; },
                                   std::chrono::milliseconds(100), 5000));
  ASSERT_TRUE(harness.AdvanceUntil([&harness] { return harness.Node()->CurrentTermCommitted(); },
                                   std::chrono::milliseconds(10), 5000));
  ASSERT_TRUE(
      harness.AdvanceUntil([&harness] { return harness.Node()->LeaseValid(); }, std::chrono::milliseconds(10), 5000));
  const int leader_term = harness.Node()->Term();

  // 隔离所有出站方向（一个分区里的旧 leader）。
  harness.SetPeersOnline(false);
  const auto lease_reads_before = harness.Node()->LeaseReads();

  // 先等 lease 过期（now + drift >= expiry），确保读走严格 ReadIndex 而不是 lease 快路径。
  harness.Advance(std::chrono::milliseconds(10));
  ASSERT_FALSE(harness.Node()->LeaseValid());
  QueryRequest query;
  query.key = "k";
  const auto partitioned_read = harness.Node()->Query(query);
  EXPECT_FALSE(partitioned_read.success) << "失去多数派联系后严格 ReadIndex 必须失败，绝不能返回旧值";
  EXPECT_EQ(partitioned_read.read_index, -1) << "失败的读不得泄漏读点";
  EXPECT_EQ(harness.Node()->LeaseReads(), lease_reads_before) << "lease 过期后不得再走快路径";

  // 时间推进超过 CheckQuorum 宽限：旧 leader 必须同 term 退位（不抬 term）。
  harness.Advance(std::chrono::milliseconds(2000));
  ASSERT_TRUE(WaitUntil([&harness] { return harness.Node()->GetRole() == Role::FOLLOWER; }, 3000))
      << "CheckQuorum 失联后旧 leader 必须退位";
  EXPECT_EQ(harness.Node()->Term(), leader_term) << "同 term 退位不得抬 term";
  EXPECT_EQ(harness.Node()->LeaderId(), -1);
  EXPECT_FALSE(harness.Node()->CurrentTermCommitted()) << "退位后不得再声称本任期已提交";
  EXPECT_FALSE(harness.Node()->LeaseValid());

  const auto propose = harness.Node()->Propose("x", 1);
  EXPECT_FALSE(propose.success) << "退位后的旧 leader 不得再接受写";
  EXPECT_EQ(propose.term, leader_term);
  const auto read_after = harness.Node()->Query(query);
  EXPECT_FALSE(read_after.success) << "退位后不得再提供线性一致读";
  EXPECT_EQ(read_after.read_index, -1);
  harness.Node()->StopRaft();
}

// 12) ReadIndex 只接受 term==round_term && success 的 ACK：伪造回包不得计入多数派。
TEST_F(TermVoteLeaseSafetyTest, ReadIndexIgnoresStaleTermAndFailedAcks) {
  // lease 关闭 → 强制走严格 ReadIndex（否则 lease 快路径根本不会发心跳）。
  NodeHarness harness(HarnessOptions{5, 60, 20, 10, /*lease_enabled=*/false});
  ASSERT_GT(MakeLeader(&harness), 0);
  ASSERT_TRUE(harness.Node()->CurrentTermCommitted());
  ASSERT_FALSE(harness.Node()->LeaseValid());

  QueryRequest query;
  query.key = "missing";
  // 对照组：真实回包（term==round_term && success=true）→ ReadIndex 成功。
  const auto healthy = harness.Node()->Query(query);
  ASSERT_TRUE(healthy.success) << "正常回包下 ReadIndex 应成功（证明用例本身能读出结果）";
  ASSERT_GE(healthy.read_index, 1);

  // 场景 1：peer 回旧 term（term-1）但 success=true —— 不是"承认本 term 领导权"的证据。
  harness.Transport()->append_handler = [](int /*peer*/, const AppendEntriesRequest &request,
                                           AppendEntriesReply *reply) {
    if (reply == nullptr) {
      return false;
    }
    reply->term = request.term - 1;
    reply->success = true;
    return true;
  };
  const auto stale = harness.Node()->Query(query);
  EXPECT_FALSE(stale.success) << "R-INV-11：旧 term 的回包不能计入 ReadIndex 多数派确认";
  EXPECT_EQ(stale.read_index, -1);

  // 场景 2：peer 回同 term 但 success=false —— 心跳没被接受，同样不能算 ack。
  harness.Transport()->append_handler = [](int /*peer*/, const AppendEntriesRequest &request,
                                           AppendEntriesReply *reply) {
    if (reply == nullptr) {
      return false;
    }
    reply->term = request.term;
    reply->success = false;
    return true;
  };
  const auto failed = harness.Node()->Query(query);
  EXPECT_FALSE(failed.success) << "R-INV-11：success=false 的回包不能计入 ReadIndex 多数派确认";
  EXPECT_EQ(failed.read_index, -1);
}

// 13) A-1…A-4 崩溃点探针：apply / 可见性边界的指令顺序（follower AppendEntries 路径）。
TEST_F(TermVoteLeaseSafetyTest, ApplyCrashPointProbesFireAtInstructionBoundaries) {
  NodeHarness harness;
  ProbeLog probe;
  g_probe = &probe;
  auto &hooks = harness.Node()->Deps().test_hooks;
  hooks.mid_apply_batch = &HookMidApply;
  hooks.after_apply_before_last_applied = &HookAfterApplyBeforeLastApplied;
  hooks.after_apply_before_reply = &HookAfterApplyBeforeReply;
  hooks.after_apply_before_ack = &HookAfterApplyBeforeAck;

  AppendEntriesRequest request;
  request.term = 1;
  request.leader_id = 0;
  request.prev_log_index = 0;
  request.prev_log_term = 0;
  request.entries.push_back(MakeEntry(1, 1, "k1", "v1"));
  request.entries.push_back(MakeEntry(1, 2, "k2", "v2"));
  request.entries.push_back(MakeEntry(1, 3, "k3", "v3"));
  request.leader_commit = 3;

  const auto reply = harness.Node()->AppendEntries(request);
  ASSERT_TRUE(reply.success);
  ASSERT_EQ(reply.match_index, 3);

  // A-1：逐条 apply 之间各触发一次（第 1/2/3 条），A-2：批次完成、last_applied_ 未写回，
  // A-3：last_applied_ 已写回、reply 未发，A-4：ACK finalize 后即将 return。
  EXPECT_EQ(probe.Snapshot(), (std::vector<std::string>{"A1:1:1", "A1:2:2", "A1:3:3", "A2:3", "A3:3", "A4:1:3"}));

  // 探针没有改变正常语义：状态机/apply 点都已推进。
  EXPECT_EQ(harness.Node()->LastApplied(), 3);
  EXPECT_EQ(harness.Node()->CommitIndex(), 3);
  EXPECT_EQ(harness.Machine()->Get("k1"), "v1");
  EXPECT_EQ(harness.Machine()->Get("k3"), "v3");

  hooks.mid_apply_batch = nullptr;
  hooks.after_apply_before_last_applied = nullptr;
  hooks.after_apply_before_reply = nullptr;
  hooks.after_apply_before_ack = nullptr;
}

// 14) A-3/A-4：Propose 的 ACK 边界（apply 完成之后、reply 返回之前）同样有探针。
TEST_F(TermVoteLeaseSafetyTest, ProposeAckProbesFireAfterApply) {
  NodeHarness harness;
  ASSERT_GT(MakeLeader(&harness), 0);
  ASSERT_TRUE(harness.Node()->CurrentTermCommitted());

  ProbeLog probe;
  g_probe = &probe;
  auto &hooks = harness.Node()->Deps().test_hooks;
  hooks.after_apply_before_reply = &HookAfterApplyBeforeReply;
  hooks.after_apply_before_ack = &HookAfterApplyBeforeAck;

  const auto reply = harness.Node()->Propose("k=v", 77);
  ASSERT_TRUE(reply.success) << "leader 写应成功";
  ASSERT_GT(reply.index, 0);

  const auto events = probe.Snapshot();
  ASSERT_EQ(events.size(), 2U);
  EXPECT_EQ(events[0], "A3:" + std::to_string(reply.index)) << "A-3 = last_applied 已写回、reply 未发";
  EXPECT_EQ(events[1], "A4:1:" + std::to_string(reply.index)) << "A-4 = ACK 已 finalize、即将返回";
  EXPECT_EQ(harness.Machine()->Get("k"), "v");

  hooks.after_apply_before_reply = nullptr;
  hooks.after_apply_before_ack = nullptr;
}

}  // namespace bustub::replication
