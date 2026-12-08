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

}  // namespace bustub::replication
