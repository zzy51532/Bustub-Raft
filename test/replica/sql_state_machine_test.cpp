#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "bustub_replica/sql_command.h"
#include "bustub_replica/sql_state_machine.h"

namespace bustub::replica {
namespace {

auto MakeTempDb(const std::string &name) -> std::filesystem::path {
  const auto path = std::filesystem::temp_directory_path() / name;
  std::filesystem::remove_all(path);
  std::filesystem::create_directories(path);
  return path / "bustub.db";
}

auto MakeCommand(std::int64_t origin, std::uint64_t request_id, const std::string &sql) -> SqlCommand {
  SqlCommand command;
  command.origin_node = static_cast<std::int32_t>(origin);
  command.request_id = request_id;
  command.sql = sql;
  return command;
}

/** 显式 client 的命令：去重窗口按 client 隔离，id 只在同一 client 内单调。 */
auto MakeClientCommand(std::int64_t origin, std::uint64_t request_id, const std::string &client_id,
                       const std::string &sql) -> SqlCommand {
  auto command = MakeCommand(origin, request_id, sql);
  command.client_id = client_id;
  return command;
}

auto MakeTxnCommand(std::int64_t origin, std::uint64_t request_id, SqlTxnOp op, const std::string &txn_id,
                    const std::string &sql) -> SqlCommand {
  SqlCommand command;
  command.origin_node = static_cast<std::int32_t>(origin);
  command.request_id = request_id;
  command.txn_op = op;
  command.txn_id = txn_id;
  command.sql = sql;
  return command;
}

auto MakeFence(std::int64_t origin, const std::string &reason) -> SqlCommand {
  SqlCommand command;
  command.kind = SqlCommandKind::kFence;
  command.origin_node = static_cast<std::int32_t>(origin);
  command.sql = reason;
  return command;
}

void Apply(SqlCommandStateMachine *state_machine, const SqlCommand &command) {
  replication::WalEntry entry;
  entry.term = 1;
  entry.index = static_cast<int>(command.request_id);
  entry.payload = command.Encode();
  state_machine->Apply(entry);
}

auto CountRows(SqlCommandStateMachine *state_machine) -> std::size_t {
  const auto result = state_machine->ExecuteLocalSql("SELECT * FROM t;");
  if (!result.ok) {
    return 0;
  }
  std::size_t rows = 0;
  for (char character : result.output) {
    if (character == '\n') {
      rows++;
    }
  }
  return rows;
}

}  // namespace

TEST(SqlStateMachineTest, ApplyCommandsAndReadBack) {
  const auto db_path = MakeTempDb("bustub_sql_state_machine_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);

  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT, v INT);"));
  Apply(&state_machine, MakeCommand(1, 2, "INSERT INTO t VALUES (1, 10);"));

  const auto result = state_machine.ExecuteLocalSql("SELECT * FROM t;");
  ASSERT_TRUE(result.ok) << result.output;
  EXPECT_NE(result.output.find("1"), std::string::npos);
  EXPECT_NE(result.output.find("10"), std::string::npos);
}

TEST(SqlStateMachineTest, DuplicateApplyIsIdempotent) {
  const auto db_path = MakeTempDb("bustub_sql_duplicate_apply_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT, v INT);"));
  const auto insert = MakeCommand(1, 2, "INSERT INTO t VALUES (1, 10);");
  Apply(&state_machine, insert);
  Apply(&state_machine, insert);
  EXPECT_EQ(CountRows(&state_machine), 1U);
}

TEST(SqlStateMachineTest, LeaderDuplicateRequestUsesExecutedCache) {
  const auto db_path = MakeTempDb("bustub_sql_leader_dedup_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeCommand(0, 1, "CREATE TABLE t(id INT, v INT);")).ok);
  const auto insert = MakeCommand(0, 2, "INSERT INTO t VALUES (1, 10);");
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(insert).ok);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(insert).ok);
  EXPECT_EQ(CountRows(&state_machine), 1U);
}

TEST(SqlStateMachineTest, DedupWindowBoundsMemory) {
  const auto db_path = MakeTempDb("bustub_sql_dedup_window_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  state_machine.SetDedupWindowForTesting(8);
  // client "c1"：id 1 建表，id 2..31 是 30 条 INSERT（同一 client，id 连续，满足客户端契约）。
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeClientCommand(0, 1, "c1", "CREATE TABLE t(id INT);")).ok);
  std::vector<std::string> insert_outputs;
  for (std::uint64_t request_id = 2; request_id <= 31; request_id++) {
    const auto result = state_machine.ExecuteLeaderSql(
        MakeClientCommand(0, request_id, "c1", "INSERT INTO t VALUES (" + std::to_string(request_id) + ");"));
    ASSERT_TRUE(result.ok) << "id=" << request_id << ": " << result.output;
    insert_outputs.push_back(result.output);
  }
  EXPECT_EQ(CountRows(&state_machine), 30U);

  const auto stats = state_machine.DedupStatsForTesting("c1");
  EXPECT_EQ(stats.max_seq, 31U);
  EXPECT_GE(stats.watermark, 22U);
  EXPECT_LE(stats.recent_size, 8U);
  EXPECT_EQ(stats.expired_total, 0U);

  // 重试已收口的 id=1（建表）：只回“已执行”空输出，不重复执行（重复建表会 FENCE）。
  const auto expired_retry = state_machine.ExecuteLeaderSql(MakeClientCommand(0, 1, "c1", "CREATE TABLE t(id INT);"));
  EXPECT_TRUE(expired_retry.ok);
  EXPECT_TRUE(expired_retry.output.empty());
  EXPECT_FALSE(state_machine.Fenced());
  EXPECT_EQ(CountRows(&state_machine), 30U);
  EXPECT_EQ(state_machine.DedupStatsForTesting("c1").expired_total, 1U);

  // 窗口内重试 id=30：命中结果缓存（回放原输出），不走“已收口”分支。
  const auto cached_retry =
      state_machine.ExecuteLeaderSql(MakeClientCommand(0, 30, "c1", "INSERT INTO t VALUES (30);"));
  EXPECT_TRUE(cached_retry.ok);
  EXPECT_EQ(cached_retry.output, insert_outputs[30 - 2]);
  EXPECT_EQ(state_machine.DedupStatsForTesting("c1").expired_total, 1U);
  EXPECT_EQ(CountRows(&state_machine), 30U);
}

TEST(SqlStateMachineTest, DedupSnapshotKeepsWatermark) {
  const auto db_path = MakeTempDb("bustub_sql_dedup_snapshot_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  state_machine.SetDedupWindowForTesting(8);
  Apply(&state_machine, MakeClientCommand(0, 1, "c1", "CREATE TABLE t(id INT);"));
  for (std::uint64_t request_id = 2; request_id <= 21; request_id++) {
    Apply(&state_machine,
          MakeClientCommand(0, request_id, "c1", "INSERT INTO t VALUES (" + std::to_string(request_id) + ");"));
  }
  ASSERT_EQ(CountRows(&state_machine), 20U);
  const auto before = state_machine.DedupStatsForTesting("c1");
  ASSERT_GT(before.watermark, 0U);

  std::vector<char> snapshot;
  ASSERT_TRUE(state_machine.Serialize(&snapshot));
  const auto restored_path = MakeTempDb("bustub_sql_dedup_snapshot_test2");
  SqlCommandStateMachine restored(restored_path.string(), 0);
  ASSERT_TRUE(restored.Restore(snapshot.data(), snapshot.size()));

  // SQP6 必须把 watermark/recent 原样带过来，否则重启后窗口外的 id 会被重新执行。
  const auto after = restored.DedupStatsForTesting("c1");
  EXPECT_EQ(after.max_seq, before.max_seq);
  EXPECT_EQ(after.watermark, before.watermark);
  EXPECT_EQ(after.recent_size, before.recent_size);
  EXPECT_EQ(after.expired_total, 0U);

  // ResultForRequest 没有 client 维度：先扫 recent（精确输出），再退化为 watermark 命中。
  SqlExecutionResult cached_result;
  EXPECT_TRUE(restored.ResultForRequest(21, &cached_result));  // recent 命中
  EXPECT_TRUE(restored.ResultForRequest(5, &cached_result));   // 已收口：true + 空输出
  EXPECT_TRUE(cached_result.output.empty());
  EXPECT_FALSE(restored.ResultForRequest(30, &cached_result));  // 既没缓存也没收口

  // 重试已收口的 id=1（建表）：不重复执行（重复建表会 FENCE），行数不变。
  Apply(&restored, MakeClientCommand(0, 1, "c1", "CREATE TABLE t(id INT);"));
  EXPECT_FALSE(restored.Fenced());
  EXPECT_EQ(CountRows(&restored), 20U);
  EXPECT_EQ(restored.DedupStatsForTesting("c1").expired_total, 1U);

  // 恢复后新 id 正常执行，窗口还能继续推进。
  Apply(&restored, MakeClientCommand(0, 22, "c1", "INSERT INTO t VALUES (22);"));
  EXPECT_FALSE(restored.Fenced());
  EXPECT_EQ(CountRows(&restored), 21U);
}

TEST(SqlStateMachineTest, DedupClientIsolation) {
  const auto db_path = MakeTempDb("bustub_sql_dedup_client_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeClientCommand(0, 1, "setup", "CREATE TABLE t(id INT);")).ok);
  // 不同 client 的相同 request_id 是不同请求：两行都要插入（旧全局集合会吞掉第二次）。
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeClientCommand(0, 1, "c1", "INSERT INTO t VALUES (1);")).ok);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeClientCommand(0, 1, "c2", "INSERT INTO t VALUES (2);")).ok);
  EXPECT_EQ(CountRows(&state_machine), 2U);
  // 同一 client 的重试仍被窗口拦住。
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeClientCommand(0, 1, "c1", "INSERT INTO t VALUES (1);")).ok);
  EXPECT_EQ(CountRows(&state_machine), 2U);
}

TEST(SqlStateMachineTest, SnapshotRestoreKeepsRequestDedup) {
  const auto db_path = MakeTempDb("bustub_sql_snapshot_dedup_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeCommand(0, 1, "CREATE TABLE t(id INT, v INT);")).ok);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeCommand(0, 2, "INSERT INTO t VALUES (1, 10);")).ok);

  std::vector<char> snapshot;
  ASSERT_TRUE(state_machine.Serialize(&snapshot));

  const auto restored_path = MakeTempDb("bustub_sql_snapshot_dedup_test2");
  SqlCommandStateMachine restored(restored_path.string(), 0);
  ASSERT_TRUE(restored.Restore(snapshot.data(), snapshot.size()));
  ASSERT_TRUE(restored.ExecuteLeaderSql(MakeCommand(0, 2, "INSERT INTO t VALUES (2, 20);")).ok);
  EXPECT_EQ(CountRows(&restored), 1U);
}

TEST(SqlStateMachineTest, TransactionCommandsApplyInOrder) {
  const auto db_path = MakeTempDb("bustub_sql_txn_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT, v INT);"));
  Apply(&state_machine, MakeCommand(1, 2, "BEGIN;"));
  Apply(&state_machine, MakeCommand(1, 3, "INSERT INTO t VALUES (1, 10);"));
  Apply(&state_machine, MakeCommand(1, 4, "INSERT INTO t VALUES (2, 20);"));
  Apply(&state_machine, MakeCommand(1, 5, "COMMIT;"));
  EXPECT_EQ(CountRows(&state_machine), 2U);
}

TEST(SqlStateMachineTest, FenceStopsFurtherCommands) {
  const auto db_path = MakeTempDb("bustub_sql_fence_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeFence(1, "test fence"));
  EXPECT_TRUE(state_machine.Fenced());
  EXPECT_FALSE(state_machine.ExecuteLocalSql("SELECT 1;").ok);
  EXPECT_FALSE(state_machine.ExecuteLeaderSql(MakeCommand(0, 1, "CREATE TABLE t(id INT);")).ok);
}

TEST(SqlStateMachineTest, FileSnapshotStreamsDatabase) {
  const auto db_path = MakeTempDb("bustub_sql_file_snapshot_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT, v INT); CREATE INDEX idx_t_v ON t(v);"));
  Apply(&state_machine, MakeCommand(1, 2, "INSERT INTO t VALUES (1, 10);"));
  const auto snapshot_path = db_path.parent_path() / "snapshot.bin";
  ASSERT_TRUE(state_machine.SerializeToFile(snapshot_path.string()));
  ASSERT_GT(std::filesystem::file_size(snapshot_path), 0U);

  const auto restored_path = MakeTempDb("bustub_sql_file_snapshot_test2");
  SqlCommandStateMachine restored(restored_path.string(), 0);
  ASSERT_TRUE(restored.RestoreFromFile(snapshot_path.string()));
  const auto result = restored.ExecuteLocalSql("SELECT * FROM t WHERE v = 10;");
  ASSERT_TRUE(result.ok) << result.output;
  EXPECT_NE(result.output.find("10"), std::string::npos);
}

TEST(SqlStateMachineTest, SnapshotRestoreKeepsIndexes) {
  const auto db_path = MakeTempDb("bustub_sql_snapshot_index_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(
                  MakeCommand(0, 1, "CREATE TABLE t(id INT, v INT); CREATE INDEX idx_t_v ON t(v);"))
                  .ok);
  ASSERT_TRUE(state_machine.ExecuteLeaderSql(MakeCommand(0, 2, "INSERT INTO t VALUES (1, 10);")).ok);

  std::vector<char> snapshot;
  ASSERT_TRUE(state_machine.Serialize(&snapshot));
  const auto restored_path = MakeTempDb("bustub_sql_snapshot_index_test2");
  SqlCommandStateMachine restored(restored_path.string(), 0);
  ASSERT_TRUE(restored.Restore(snapshot.data(), snapshot.size()));
  const auto result = restored.ExecuteLocalSql("SELECT * FROM t WHERE v = 10;");
  ASSERT_TRUE(result.ok) << result.output;
  EXPECT_NE(result.output.find("10"), std::string::npos);
}

TEST(SqlStateMachineTest, SnapshotRestoreDoesNotClearFence) {
  const auto db_path = MakeTempDb("bustub_sql_fence_snapshot_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT);"));
  std::vector<char> snapshot;
  ASSERT_TRUE(state_machine.Serialize(&snapshot));

  state_machine.Fence("fence before snapshot restore");
  ASSERT_TRUE(state_machine.Fenced());
  ASSERT_TRUE(state_machine.Restore(snapshot.data(), snapshot.size()));
  EXPECT_TRUE(state_machine.Fenced());
  EXPECT_FALSE(state_machine.ExecuteLocalSql("SELECT 1;").ok);

  state_machine.Reset();
  EXPECT_FALSE(state_machine.Fenced());
  {
    SqlCommandStateMachine restarted(db_path.string(), 0);
    EXPECT_FALSE(restarted.Fenced());
  }
}

TEST(SqlStateMachineTest, TxnIdTracksBeginAndCommit) {
  const auto db_path = MakeTempDb("bustub_sql_txn_id_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT);"));
  Apply(&state_machine, MakeTxnCommand(1, 2, SqlTxnOp::kBegin, "txn-1", ""));
  EXPECT_EQ(state_machine.CurrentTxnId(), "txn-1");
  Apply(&state_machine, MakeTxnCommand(1, 3, SqlTxnOp::kNone, "txn-1", "INSERT INTO t VALUES (1);"));
  Apply(&state_machine, MakeTxnCommand(1, 4, SqlTxnOp::kCommit, "txn-1", ""));
  EXPECT_TRUE(state_machine.CurrentTxnId().empty());
}

TEST(SqlStateMachineTest, TxnAbortRollsBack) {
  const auto db_path = MakeTempDb("bustub_sql_txn_abort_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT);"));
  Apply(&state_machine, MakeTxnCommand(1, 2, SqlTxnOp::kBegin, "txn-abort", ""));
  Apply(&state_machine, MakeTxnCommand(1, 3, SqlTxnOp::kNone, "txn-abort", "INSERT INTO t VALUES (1);"));
  Apply(&state_machine, MakeTxnCommand(1, 4, SqlTxnOp::kAbort, "txn-abort", ""));
  EXPECT_TRUE(state_machine.CurrentTxnId().empty());
  EXPECT_EQ(CountRows(&state_machine), 0U);
}

TEST(SqlStateMachineTest, TwoTxnsAreIndependent) {
  const auto db_path = MakeTempDb("bustub_sql_two_txn_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT);"));
  Apply(&state_machine, MakeTxnCommand(1, 2, SqlTxnOp::kBegin, "txn-a", ""));
  Apply(&state_machine, MakeTxnCommand(1, 3, SqlTxnOp::kBegin, "txn-b", ""));
  Apply(&state_machine, MakeTxnCommand(1, 4, SqlTxnOp::kNone, "txn-a", "INSERT INTO t VALUES (1);"));
  Apply(&state_machine, MakeTxnCommand(1, 5, SqlTxnOp::kNone, "txn-b", "INSERT INTO t VALUES (2);"));
  Apply(&state_machine, MakeTxnCommand(1, 6, SqlTxnOp::kCommit, "txn-a", ""));
  Apply(&state_machine, MakeTxnCommand(1, 7, SqlTxnOp::kCommit, "txn-b", ""));
  EXPECT_EQ(CountRows(&state_machine), 2U);
}

TEST(SqlStateMachineTest, CompletedTxnStatusSurvivesSnapshot) {
  const auto db_path = MakeTempDb("bustub_sql_txn_status_snapshot_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT);"));
  Apply(&state_machine, MakeTxnCommand(1, 2, SqlTxnOp::kBegin, "txn-status", ""));
  Apply(&state_machine, MakeTxnCommand(1, 3, SqlTxnOp::kNone, "txn-status", "INSERT INTO t VALUES (1);"));
  Apply(&state_machine, MakeTxnCommand(1, 4, SqlTxnOp::kCommit, "txn-status", ""));
  std::vector<char> snapshot;
  ASSERT_TRUE(state_machine.Serialize(&snapshot));

  SqlCommandStateMachine restored(db_path.string(), 0);
  ASSERT_TRUE(restored.Restore(snapshot.data(), snapshot.size()));
  EXPECT_TRUE(restored.TxnCompleted("txn-status"));
  // 重试 COMMIT：completed 状态已进快照，不应报 transaction not found。
  Apply(&restored, MakeTxnCommand(1, 5, SqlTxnOp::kCommit, "txn-status", ""));
  EXPECT_EQ(CountRows(&restored), 1U);
}

TEST(SqlStateMachineTest, CommitRetryAfterCompletedIsIdempotent) {
  const auto db_path = MakeTempDb("bustub_sql_txn_retry_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT);"));
  Apply(&state_machine, MakeTxnCommand(1, 2, SqlTxnOp::kBegin, "txn-retry", ""));
  Apply(&state_machine, MakeTxnCommand(1, 3, SqlTxnOp::kNone, "txn-retry", "INSERT INTO t VALUES (1);"));
  Apply(&state_machine, MakeTxnCommand(1, 4, SqlTxnOp::kCommit, "txn-retry", ""));
  // 客户端超时后用新 request_id 重试同一条 COMMIT：不能重复提交/报错。
  Apply(&state_machine, MakeTxnCommand(1, 5, SqlTxnOp::kCommit, "txn-retry", ""));
  EXPECT_EQ(CountRows(&state_machine), 1U);
}

TEST(SqlStateMachineTest, LegacySqp3SnapshotRestores) {
  const auto db_path = MakeTempDb("bustub_sql_legacy_sqp3_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  Apply(&state_machine, MakeCommand(1, 1, "CREATE TABLE t(id INT, v INT);"));
  Apply(&state_machine, MakeCommand(1, 2, "INSERT INTO t VALUES (1, 10);"));
  std::vector<char> current;
  ASSERT_TRUE(state_machine.Serialize(&current));

  // 解析 SQP6: magic/version/client_count/(client_id,max_seq,watermark,recent_count,(req,out)*)*
  //            /completed_count/(txn,bool)*/db_size/DAT1
  auto get_u32 = [](const std::vector<char> &data, std::size_t *offset) {
    std::uint32_t value = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      value |= static_cast<std::uint32_t>(static_cast<std::uint8_t>(data[(*offset)++])) << shift;
    }
    return value;
  };
  auto get_u64 = [](const std::vector<char> &data, std::size_t *offset) {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(data[(*offset)++])) << shift;
    }
    return value;
  };
  std::size_t offset = 4;
  ASSERT_EQ(get_u32(current, &offset), 6U);
  const auto client_count = get_u32(current, &offset);
  for (std::uint32_t c = 0; c < client_count; c++) {
    const auto client_length = get_u32(current, &offset);
    offset += client_length;
    (void)get_u64(current, &offset);  // max_seq
    (void)get_u64(current, &offset);  // watermark
    const auto recent_count = get_u32(current, &offset);
    for (std::uint32_t r = 0; r < recent_count; r++) {
      (void)get_u64(current, &offset);
      const auto length = get_u32(current, &offset);
      offset += length;
    }
  }
  const auto completed_count = get_u32(current, &offset);
  for (std::uint32_t i = 0; i < completed_count; i++) {
    const auto length = get_u32(current, &offset);
    offset += length + 1;
  }
  const auto database_size = get_u64(current, &offset);
  ASSERT_EQ(offset + database_size, current.size());
  ASSERT_GE(database_size, 5U);
  ASSERT_EQ(std::memcmp(current.data() + offset, "DAT1", 4), 0);
  std::size_t dat = offset + 4;
  ASSERT_EQ(get_u32(current, &dat), 1U);
  const auto catalog_size = get_u32(current, &dat);
  std::vector<char> catalog(current.begin() + static_cast<std::ptrdiff_t>(dat),
                            current.begin() + static_cast<std::ptrdiff_t>(dat + catalog_size));
  dat += catalog_size;
  const auto db_size = get_u64(current, &dat);
  std::vector<char> db_bytes(current.begin() + static_cast<std::ptrdiff_t>(dat),
                             current.begin() + static_cast<std::ptrdiff_t>(dat + db_size));

  auto put_u32 = [](std::vector<char> *out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      out->push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
  };
  auto put_u64 = [](std::vector<char> *out, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      out->push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
  };
  std::vector<char> legacy = {'S', 'Q', 'P', '3'};
  put_u32(&legacy, 3);
  put_u32(&legacy, static_cast<std::uint32_t>(catalog.size()));
  legacy.insert(legacy.end(), catalog.begin(), catalog.end());
  put_u32(&legacy, 0);  // index DDL count
  put_u64(&legacy, static_cast<std::uint64_t>(db_bytes.size()));
  legacy.insert(legacy.end(), db_bytes.begin(), db_bytes.end());
  put_u32(&legacy, 0);  // request count
  put_u32(&legacy, 0);  // completed count

  const auto restored_path = MakeTempDb("bustub_sql_legacy_sqp3_test2");
  SqlCommandStateMachine restored(restored_path.string(), 0);
  ASSERT_TRUE(restored.Restore(legacy.data(), legacy.size()));
  const auto result = restored.ExecuteLocalSql("SELECT * FROM t;");
  ASSERT_TRUE(result.ok) << result.output;
  EXPECT_NE(result.output.find("10"), std::string::npos);
}

TEST(SqlStateMachineTest, FenceSurvivesRestartUntilReset) {
  const auto db_path = MakeTempDb("bustub_sql_fence_restart_test");
  {
    SqlCommandStateMachine state_machine(db_path.string(), 0);
    Apply(&state_machine, MakeFence(1, "persist fence"));
    EXPECT_TRUE(state_machine.Fenced());
  }
  {
    SqlCommandStateMachine restarted(db_path.string(), 0);
    EXPECT_TRUE(restarted.Fenced());
    restarted.Reset();
    EXPECT_FALSE(restarted.Fenced());
  }
}

TEST(SqlStateMachineTest, IgnoresEmptyNoopPayload) {
  const auto db_path = MakeTempDb("bustub_sql_noop_test");
  SqlCommandStateMachine state_machine(db_path.string(), 0);
  replication::WalEntry noop;
  noop.term = 1;
  state_machine.Apply(noop);
  SUCCEED();
}

}  // namespace bustub::replica
