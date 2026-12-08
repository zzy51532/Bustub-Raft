#include <gtest/gtest.h>

#include <filesystem>
#include <memory>
#include <string>

#include "bustub_replica/sql_replica_service.h"
#include "bustub_replica/sql_state_machine.h"

namespace bustub::replica {
namespace {

class FakeConsensus final : public SqlConsensusPort {
 public:
  auto Propose(const std::string &payload, lsn_t lsn) -> replication::ProposeReply override {
    (void)payload;
    (void)lsn;
    replication::ProposeReply reply;
    reply.term = term;
    reply.success = leader;
    reply.index = 1;
    reply.leader_id = leader ? 0 : 1;
    return reply;
  }
  auto Query() -> replication::QueryReply override {
    replication::QueryReply reply;
    reply.term = term;
    reply.success = leader;
    reply.found = leader;
    reply.read_index = 1;
    reply.leader_id = leader ? 0 : 1;
    return reply;
  }
  auto Term() -> int override { return term; }
  auto LeaderId() -> int override { return leader ? 0 : 1; }
  auto LastApplied() -> int override { return 1; }
  auto IsLeader() -> bool override { return leader; }

  bool leader{true};
  int term{1};
};

auto MakeTempDb(const std::string &name) -> std::filesystem::path {
  const auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  std::filesystem::create_directories(path);
  return path / "bustub.db";
}

}  // namespace

TEST(SqlReplicaServiceTest, ExtractedServiceHandlesDdlAndInsert) {
  const auto db_path = MakeTempDb("bustub_sql_service_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  FakeConsensus consensus;
  SqlReplicaService service(&state_machine, &consensus, {0});

  replication::SqlRequest create;
  create.request_id = 1;
  create.sql = "CREATE TABLE t(id INT);";
  auto reply = service.Handle(create);
  ASSERT_TRUE(reply.success) << reply.error;

  replication::SqlRequest insert;
  insert.request_id = 2;
  insert.sql = "INSERT INTO t VALUES (1);";
  reply = service.Handle(insert);
  ASSERT_TRUE(reply.success) << reply.error;

  replication::SqlRequest select;
  select.request_id = 3;
  select.sql = "SELECT * FROM t;";
  reply = service.Handle(select);
  ASSERT_TRUE(reply.success) << reply.error;
  EXPECT_NE(reply.output.find("1"), std::string::npos);
}

TEST(SqlReplicaServiceTest, ExtractedServiceReturnsNotLeader) {
  const auto db_path = MakeTempDb("bustub_sql_service_not_leader_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  FakeConsensus consensus;
  consensus.leader = false;
  SqlReplicaService service(&state_machine, &consensus, {0});

  replication::SqlRequest request;
  request.request_id = 1;
  request.sql = "CREATE TABLE t(id INT);";
  const auto reply = service.Handle(request);
  EXPECT_FALSE(reply.success);
  EXPECT_TRUE(reply.not_leader);
}

}  // namespace bustub::replica
