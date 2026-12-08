//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// query_read_index_test.cpp
//
// Identification: test/replica/query_read_index_test.cpp
//
// 方向一 C3（W3 读一致性 / G11）：`RaftNode::Query` 成功路径必须回填
// `QueryReply.read_index`，否则客户端"两步 follower 读"会退化为不等待的陈旧读。
//
// 覆盖链路（docs/整合/32 §5.4）：
//   1. `QueryReplyExposesReadIndex`（G11 核心）：leader 的 Query 成功回复里
//      `read_index == commit_index > 0`；修复前该字段是默认 -1（用例必红）。
//   2. `QueryFailureKeepsReadIndexUnset`：非 leader / 被更高 term 打掉之后，
//      `success=false` 且 `read_index` 保持 -1——失败路径不得泄漏任何读点。
//   3. `LeaderReadIndexRequestCarriesReadIndex`：生产适配器 `ServerSqlConsensus`
//      + `SqlReplicaService`（request_read_index）把同一读点带给客户端（两步读的第 1 步）。
//   4. `FollowerTwoStepReadWaitsForLeaderReadIndex`：拿第 1 步的 read_index 作为
//      `min_apply_index` 去 follower 读：没追平时 `not_ready` + `applied_index`；
//      追平后 `stale=false`、`read_index == min_apply_index`（第 2 步用上了该值）。
//   5. `FollowerReadWithoutMinApplyIndexIsStale`：`min_apply_index=0` 必须显式
//      `stale=true`（锁定"没有读点就不冒充一致读"的边界）。
//
// 边界：不改 wire（`QueryReply.read_index` 字段早已存在）、不改 61 API；所有装配走
// ReplicaTestEnv（ReplicaBuilder），不依赖真实端口/进程。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "bustub_replica/replica_app.h"
#include "bustub_replica/sql_command.h"
#include "bustub_replica/sql_replica_service.h"
#include "bustub_replica/sql_state_machine.h"
#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/state_machine.h"
#include "replication/tcp_transport.h"
#include "../support/replica_test_env.h"

namespace bustub::replica {

using bustub::replica::test::ReplicaTestEnv;
using replication::KvStateMachine;
using replication::QueryReply;
using replication::QueryRequest;
using replication::ReplicaServer;
using replication::SqlReadPolicy;
using replication::WalEntry;

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_query_read_index_test" / name;
  std::error_code ignored;
  std::filesystem::remove_all(dir, ignored);
  std::filesystem::create_directories(dir, ignored);
  return dir.string();
}

template <typename Predicate>
auto WaitUntil(Predicate predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return predicate();
}

auto MakeEntry(int term, lsn_t lsn, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = lsn;
  entry.payload = payload;
  return entry;
}

auto MakeAppendEntries(int term, int prev_index, int prev_term, int commit, std::vector<WalEntry> entries)
    -> replication::AppendEntriesRequest {
  replication::AppendEntriesRequest request;
  request.term = term;
  request.leader_id = 5;
  request.prev_log_index = prev_index;
  request.prev_log_term = prev_term;
  request.leader_commit = commit;
  request.entries = std::move(entries);
  return request;
}

/** 找一个可用端口（与既有 snapshot/chunked 用例同法；follower 需要真实入站 socket 才能喂 AE）。 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 30; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

// ── leader 夹具：单节点（peers 只有自己）真实 RaftNode + KvStateMachine ─────────
// ReplicaTestEnv 默认注入 InMemoryRaftTransport / NullWalStorage，不占端口、不开 socket；
// StartRaft 后单节点会自己当选并提交 no-op，因此 Query/ReadIndex 走完整生产代码路径。
struct LeaderNode {
  KvStateMachine kv;  // 必须比 env 活得久（env 借用它）
  std::unique_ptr<ReplicaTestEnv> env;
  ReplicaServer *server{nullptr};
  bool raft_started{false};

  ~LeaderNode() {
    if (raft_started && server != nullptr) {
      server->StopRaft();
    }
  }

  auto Build() -> bool {
    env = std::make_unique<ReplicaTestEnv>(0, 1);
    env->Config().peers = std::vector<int>{1};  // 单节点：多数派 = 自己
    env->Config().election_timeout_ms = 40;
    env->Config().heartbeat_ms = 5;
    env->WithStateMachine(&kv);
    if (!env->Build()) {
      return false;
    }
    server = &env->Server();
    server->StartRaft();
    raft_started = true;
    return WaitUntil([this] { return server->GetRole() == replication::Role::LEADER; }, 5000) &&
           WaitUntil([this] { return server->CurrentTermCommitted(); }, 5000) &&
           WaitUntil([this] { return server->LastApplied() >= server->CommitIndex(); }, 5000);
  }

  auto Propose(const std::string &payload, lsn_t lsn) -> bool {
    return server->Propose(payload, lsn).success;
  }
};

// ── follower 夹具：单节点 ReplicaServer（不跑 Raft 线程），由测试用真实 socket 喂 AE ──
//
// 成员声明顺序 = 析构逆序契约：transport 先析构（它借用 server 的端口/连接），env 后析构。
struct FollowerNode {
  KvStateMachine kv;
  std::unique_ptr<ReplicaTestEnv> env;
  std::unique_ptr<replication::TcpTransport> transport;
  ReplicaServer *server{nullptr};
  int port{0};

  auto Build(int base_port) -> bool {
    port = PickFreePort(base_port);
    if (port <= 0) {
      return false;
    }
    env = std::make_unique<ReplicaTestEnv>(0, port);
    env->Config().peers = std::vector<int>{port};
    env->Config().election_timeout_ms = 2000;  // 不跑 raft 线程，仅避免任何超时副作用
    env->Config().heartbeat_ms = 500;
    env->WithStateMachine(&kv);
    if (!env->Build()) {
      return false;
    }
    server = &env->Server();
    if (!server->Start()) {
      return false;
    }
    transport = std::make_unique<replication::TcpTransport>(std::vector<int>{port});
    return true;
  }

  /** 模拟 leader 的入站 AppendEntries（走真实 socket + worker → ReplicaServer::Apply）。 */
  auto Append(const replication::AppendEntriesRequest &request) -> replication::AppendEntriesReply {
    replication::AppendEntriesReply reply;
    if (transport == nullptr || !transport->SendAppendEntries(0, request, &reply)) {
      reply.term = -1;
      reply.success = false;
    }
    return reply;
  }
};

auto MakeSqlStateMachine(const std::string &name) -> std::unique_ptr<SqlCommandStateMachine> {
  const auto db_path = (std::filesystem::path(TempDir(name)) / "bustub.db").string();
  return std::make_unique<SqlCommandStateMachine>(db_path, /*self_node=*/1);
}

/** 在 follower 侧 SQL 状态机里直接准备一张最小表（只为本用例的 SELECT 可执行）。 */
auto SeedTable(SqlCommandStateMachine *machine) -> bool {
  SqlCommand create;
  create.kind = SqlCommandKind::kSql;
  create.origin_node = 5;
  create.request_id = 1;
  create.sql = "CREATE TABLE t(id INT);";
  return machine->ExecuteLeaderSql(create).ok;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// G11 核心：leader Query 成功路径把 ReadIndex 读点回填进 reply.read_index
// ─────────────────────────────────────────────────────────────────────────────
TEST(QueryReadIndexTest, QueryReplyExposesReadIndex) {
  LeaderNode node;
  ASSERT_TRUE(node.Build()) << "单节点 leader 未能在 5s 内完成选举/提交 no-op";

  ASSERT_TRUE(node.Propose("a=1", 1));
  ASSERT_TRUE(node.Propose("b=2", 2));
  ASSERT_TRUE(WaitUntil([&node] { return node.server->LastApplied() >= node.server->CommitIndex(); }, 5000));

  const int commit_index = node.server->CommitIndex();
  ASSERT_GT(commit_index, 0);

  QueryRequest query;
  query.term = node.server->Term();
  query.key = "a";
  const QueryReply reply = node.server->Query(query);

  ASSERT_TRUE(reply.success) << "leader 的 ReadIndex 读应成功";
  EXPECT_TRUE(reply.found);
  EXPECT_EQ(reply.value, "1");
  // G11：修复前 read_index 保持默认 -1；修复后 == 本次确认的读点（commit_index）。
  EXPECT_GT(reply.read_index, 0) << "G11：QueryReply.read_index 必须回填（否则客户端两步 follower 读退化为陈旧读）";
  EXPECT_EQ(reply.read_index, commit_index) << "读点应等于多数派确认之后重新读取的 commit_index";

  // 单调读：再提交一条后读点不得回退（I10）。
  ASSERT_TRUE(node.Propose("c=3", 3));
  ASSERT_TRUE(WaitUntil([&node] { return node.server->LastApplied() >= node.server->CommitIndex(); }, 5000));
  const QueryReply again = node.server->Query(query);
  ASSERT_TRUE(again.success);
  EXPECT_GE(again.read_index, reply.read_index) << "读点必须单调不减";
}

// ─────────────────────────────────────────────────────────────────────────────
// 失败路径：非 leader / 被更高 term 打掉 → success=false 且 read_index 保持 -1
// ─────────────────────────────────────────────────────────────────────────────
TEST(QueryReadIndexTest, QueryFailureKeepsReadIndexUnset) {
  // 1) 非 leader：follower 直接拒绝；read_index 不得泄漏局部读点。
  FollowerNode follower;
  ASSERT_TRUE(follower.Build(21001));
  ASSERT_EQ(follower.server->GetRole(), replication::Role::FOLLOWER);
  QueryRequest query;
  query.term = follower.server->Term();
  query.key = "a";
  const QueryReply not_leader = follower.server->Query(query);
  EXPECT_FALSE(not_leader.success) << "非 leader 不能给出线性一致读";
  EXPECT_EQ(not_leader.read_index, -1) << "失败路径必须保持默认 -1（禁止泄漏读点）";

  // 2) leader 收到更高客户端 term：统一降级后读失败；read_index 同样保持 -1。
  LeaderNode leader;
  ASSERT_TRUE(leader.Build());
  ASSERT_TRUE(leader.Propose("a=1", 1));
  QueryRequest higher;
  higher.term = leader.server->Term() + 7;  // 触发 StepDownLocked（P0-1 统一降级）
  higher.key = "a";
  const QueryReply stepped_down = leader.server->Query(higher);
  EXPECT_FALSE(stepped_down.success) << "更高 term 的客户端读必须让 leader 降级并失败";
  EXPECT_EQ(stepped_down.read_index, -1) << "失败路径必须保持默认 -1";
}

// ─────────────────────────────────────────────────────────────────────────────
// 两步读第 1 步：leader 侧 request_read_index 通过 SqlReplicaService 把读点带给客户端
// ─────────────────────────────────────────────────────────────────────────────
TEST(QueryReadIndexTest, LeaderReadIndexRequestCarriesReadIndex) {
  LeaderNode node;
  ASSERT_TRUE(node.Build());
  for (int i = 1; i <= 3; i++) {
    ASSERT_TRUE(node.Propose("k" + std::to_string(i) + "=v" + std::to_string(i), i));
  }
  ASSERT_TRUE(WaitUntil([&node] { return node.server->LastApplied() >= node.server->CommitIndex(); }, 5000));

  auto sql_machine = MakeSqlStateMachine("leader_sql");
  ServerSqlConsensus consensus(node.server);  // 生产适配器：只转发 ReplicaServer
  SqlReplicaService service(sql_machine.get(), &consensus, SqlReplicaOptions{0});

  replication::SqlRequest index_request;
  index_request.request_id = 100;
  index_request.request_read_index = true;
  const auto reply = service.Handle(index_request);

  ASSERT_TRUE(reply.success) << reply.error;
  EXPECT_GT(reply.read_index, 0U) << "两步读第 1 步必须拿到正读点（G11 修复后）";
  EXPECT_EQ(static_cast<int>(reply.read_index), node.server->CommitIndex());
  EXPECT_GE(node.server->LastApplied(), static_cast<int>(reply.read_index)) << "读点必须已被状态机追上";
}

// ─────────────────────────────────────────────────────────────────────────────
// 两步读第 2 步：follower 用 min_apply_index 等待读点；追平后 stale=false
// ─────────────────────────────────────────────────────────────────────────────
TEST(QueryReadIndexTest, FollowerTwoStepReadWaitsForLeaderReadIndex) {
  // ── 第 1 步：leader 给出 read_index lo 和 hi 两个读点（3 条已提交）──
  LeaderNode leader;
  ASSERT_TRUE(leader.Build());
  for (int i = 1; i <= 3; i++) {
    ASSERT_TRUE(leader.Propose("k" + std::to_string(i) + "=v" + std::to_string(i), i));
  }
  ASSERT_TRUE(WaitUntil([&leader] { return leader.server->LastApplied() >= leader.server->CommitIndex(); }, 5000));

  auto leader_sql_machine = MakeSqlStateMachine("two_step_leader_sql");
  ServerSqlConsensus leader_consensus(leader.server);
  SqlReplicaService leader_service(leader_sql_machine.get(), &leader_consensus, SqlReplicaOptions{0});
  replication::SqlRequest index_request;
  index_request.request_id = 100;
  index_request.request_read_index = true;
  const auto index_reply = leader_service.Handle(index_request);
  ASSERT_TRUE(index_reply.success) << index_reply.error;
  ASSERT_GT(index_reply.read_index, 2U);
  const auto leader_read_index = index_reply.read_index;
  const auto read_point = static_cast<int>(leader_read_index);

  // ── follower：只 apply 前 2 条（落后于读点），本地 SQL 状态机准备一张表 ──
  FollowerNode follower;
  ASSERT_TRUE(follower.Build(21031));
  ASSERT_TRUE(follower
                  .Append(MakeAppendEntries(1, 0, 0, 2,
                                            {MakeEntry(1, 1, "a=1"), MakeEntry(1, 2, "b=2")}))
                  .success);
  ASSERT_EQ(follower.server->LastApplied(), 2);

  auto follower_sql_machine = MakeSqlStateMachine("two_step_follower_sql");
  ASSERT_TRUE(SeedTable(follower_sql_machine.get()));
  ServerSqlConsensus follower_consensus(follower.server);
  SqlReplicaService follower_service(follower_sql_machine.get(), &follower_consensus, SqlReplicaOptions{0});

  // 第 2 步：带 leader 读点去 follower 读；还没追平 → not_ready + applied_index（不是陈旧读）。
  replication::SqlRequest read;
  read.request_id = 101;
  read.sql = "SELECT * FROM t;";
  read.read_policy = SqlReadPolicy::kFollowerReadIndex;
  read.min_apply_index = leader_read_index;
  const auto not_ready = follower_service.Handle(read);
  EXPECT_FALSE(not_ready.success);
  EXPECT_TRUE(not_ready.not_ready) << "follower 未到读点时必须是 not_ready（可重试），不能冒充成功读";
  EXPECT_EQ(not_ready.applied_index, 2U);

  // 追平读点（follower 补齐到 leader 的读点并提交）。
  std::vector<WalEntry> catch_up;
  for (int index = 3; index <= read_point; index++) {
    catch_up.push_back(MakeEntry(1, index, "catch" + std::to_string(index) + "=1"));
  }
  ASSERT_TRUE(follower.Append(MakeAppendEntries(1, 2, 1, read_point, catch_up)).success);
  ASSERT_EQ(follower.server->LastApplied(), read_point);

  const auto ready = follower_service.Handle(read);
  ASSERT_TRUE(ready.success) << ready.error;
  EXPECT_FALSE(ready.stale) << "带有效读点的 follower 读不是陈旧读";
  EXPECT_EQ(ready.read_index, leader_read_index) << "第 2 步必须使用第 1 步拿到的读点";
  EXPECT_GE(ready.applied_index, leader_read_index);

  // 边界：没有读点（min_apply_index=0）时必须显式 stale=true，不得冒充一致读。
  replication::SqlRequest stale_read = read;
  stale_read.request_id = 102;
  stale_read.min_apply_index = 0;
  const auto stale = follower_service.Handle(stale_read);
  ASSERT_TRUE(stale.success) << stale.error;
  EXPECT_TRUE(stale.stale) << "min_apply_index=0 的 follower 读必须标记 stale（G11 退化形态）";
  EXPECT_EQ(stale.read_index, 0U) << "没有读点时不得回填伪读点";
}

}  // namespace bustub::replica
