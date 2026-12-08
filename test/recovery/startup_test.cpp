//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// startup_test.cpp
//
// 启动校验：配置错误必须在进程对外服务之前失败，而不是第一次写盘时才发现。
//
//===----------------------------------------------------------------------===//

#include <filesystem>
#include <fstream>
#include <string>

#include "gtest/gtest.h"
#include "replication/startup.h"

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_startup_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto MakeConfig(const std::string &dir) -> ReplicaConfig {
  ReplicaConfig config;
  config.node_id = 0;
  config.port = 7000;
  config.peers = {7000, 7001, 7002};
  config.data_dir = dir + "/wal";
  config.snapshot_dir = dir + "/snap";
  config.hard_state_path = dir + "/hs";
  config.state_machine = "kv";
  config.snapshot_interval_ms = 1000;
  config.metrics_port = 9100;
  return config;
}

auto HasError(const ConfigCheck &check, const std::string &needle) -> bool {
  for (const auto &error : check.errors) {
    if (error.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

auto HasWarning(const ConfigCheck &check, const std::string &needle) -> bool {
  for (const auto &warning : check.warnings) {
    if (warning.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST(StartupTest, AcceptsAValidConfigAndCreatesDirectories) {
  const auto dir = TempDir("valid");
  const auto config = MakeConfig(dir);
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  EXPECT_TRUE(std::filesystem::exists(config.data_dir));
  EXPECT_TRUE(std::filesystem::exists(config.snapshot_dir));
}

TEST(StartupTest, RejectsMonitoringOnTheRaftPort) {
  const auto dir = TempDir("metrics");
  auto config = MakeConfig(dir);
  config.metrics_port = config.port;
  const auto check = ValidateConfig(config);
  EXPECT_FALSE(check.Ok());
}

TEST(StartupTest, RejectsUnknownStateMachineAndMissingSnapshotDir) {
  const auto dir = TempDir("state-machine");
  auto config = MakeConfig(dir);
  config.state_machine = "b-tree";
  EXPECT_FALSE(ValidateConfig(config).Ok());

  auto config2 = MakeConfig(TempDir("no-snap-dir"));
  config2.snapshot_dir.clear();
  config2.snapshot_interval_ms = 5000;
  EXPECT_FALSE(ValidateConfig(config2).Ok()) << "自动快照没有目录时必须拒绝";
}

TEST(StartupTest, RejectsDuplicatePeerPortsAndOutOfRangeNode) {
  const auto dir = TempDir("peers");
  auto config = MakeConfig(dir);
  config.peers = {7000, 7000, 7002};
  EXPECT_FALSE(ValidateConfig(config).Ok());

  auto config2 = MakeConfig(TempDir("node-range"));
  config2.node_id = 5;
  EXPECT_FALSE(ValidateConfig(config2).Ok());
}

TEST(StartupTest, WarnsWhenElectionTimeoutIsTooCloseToHeartbeat) {
  const auto dir = TempDir("timing");
  auto config = MakeConfig(dir);
  config.heartbeat_ms = 200;
  config.election_timeout_ms = 300;
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok());
  EXPECT_FALSE(check.warnings.empty());
}

TEST(StartupTest, ProbeRejectsAPathThatIsAFile) {
  const auto dir = TempDir("probe");
  const auto file_path = (std::filesystem::path(dir) / "not-a-dir").string();
  {
    std::ofstream out(file_path);
    out << "x";
  }
  std::string error;
  EXPECT_FALSE(ProbeWritableDirectory(file_path, &error));
  EXPECT_FALSE(error.empty());
}

// ── Phase 5 S2：daemon 既有校验语义不回退，同时新字段也走同一入口 ──────────

TEST(StartupTest, AcceptsPhase5NetworkFieldsAndCreatesArchiveDbDirs) {
  const auto dir = TempDir("phase5-network");
  auto config = MakeConfig(dir);
  config.bind_address = "0.0.0.0";
  config.metrics_bind = "0.0.0.0";
  config.auth_token = "shared-secret";
  config.peer_hosts = {"127.0.0.1", "127.0.0.1", "127.0.0.1"};
  config.max_connections = 64;
  config.snapshot_chunk_budget = 4;
  config.archive_dir = dir + "/archive";
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  EXPECT_TRUE(std::filesystem::exists(config.archive_dir));
}

TEST(StartupTest, RejectsPhase5NetworkFieldViolations) {
  const auto dir = TempDir("phase5-bad-network");
  {
    auto config = MakeConfig(dir);
    config.bind_address = "localhost";
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "bind_address")) << FormatConfigCheck(check);
  }
  {
    auto config = MakeConfig(dir);
    config.peers = {7000};  // 单节点，但 peer_hosts 仍声明 2 项：下标越界
    config.peer_hosts = {"127.0.0.1", "127.0.0.1"};
    EXPECT_TRUE(HasError(ValidateConfig(config), "peer_hosts has"));
  }
  {
    auto config = MakeConfig(dir);
    config.max_connections = 0;
    EXPECT_TRUE(HasError(ValidateConfig(config), "max_connections must be >= 1"));
  }
}

TEST(StartupTest, RejectsPhase5SqlAndValidatesPhase6ObjectStoreFields) {
  const auto dir = TempDir("phase5-sql");
  {
    auto config = MakeConfig(dir);
    config.state_machine = "sql";  // SQL 状态机必须给出 db 路径
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "state_machine 'sql' requires db_path")) << FormatConfigCheck(check);
  }
  {
    auto config = MakeConfig(dir);
    config.state_machine = "sql";
    config.db_path = dir + "/sql/bustub.db";
    const auto check = ValidateConfig(config);
    EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
    EXPECT_TRUE(std::filesystem::exists(dir + "/sql"));
  }
  {
    // Phase 6 S5：object_store_uri 从"非空即 error"改为"合法可选配置"（只校验格式）。
    auto config = MakeConfig(dir);
    config.object_store_uri = "s3://bucket/prefix";
    const auto check = ValidateConfig(config);
    EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  }
  {
    // 非法 URI 仍然 fail-fast（不静默忽略）。
    auto config = MakeConfig(dir);
    config.object_store_uri = "file://relative/path";
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "object_store_uri is invalid")) << FormatConfigCheck(check);
  }
}

TEST(StartupTest, RejectsPhase5UnsafeLeaseConfig) {
  const auto dir = TempDir("phase5-lease");
  auto config = MakeConfig(dir);
  config.lease_read = true;
  config.lease_duration_ms = 150;
  config.max_clock_drift_ms = 20;  // 150 + 20 + 20 = 190 < 300：安全
  const auto safe = ValidateConfig(config);
  EXPECT_TRUE(safe.Ok()) << FormatConfigCheck(safe);

  config.lease_duration_ms = 280;  // 280 + 20 + 20 = 320 >= 300：不安全
  const auto check = ValidateConfig(config);
  EXPECT_FALSE(check.Ok());
  EXPECT_TRUE(HasError(check, "unsafe lease config")) << FormatConfigCheck(check);
}

TEST(StartupTest, NewWarningsDoNotBlockDaemonStartup) {
  const auto dir = TempDir("phase5-warnings");
  auto config = MakeConfig(dir);
  config.auth_token.clear();  // 多节点未开认证：只警告
  config.wal_path = dir + "/wal.log";
  config.fault_injection_enabled = true;
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "auth_token is empty")) << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "data_dir takes precedence over wal_path")) << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "fault_injection_enabled")) << FormatConfigCheck(check);
}

}  // namespace bustub::replication
