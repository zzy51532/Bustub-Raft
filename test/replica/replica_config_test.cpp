//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_config_test.cpp
//
// Phase 5 S2：ReplicaConfig 字段/默认值/新 key 解析 + ValidateConfig 校验规则。
//
// 测试边界：本文件只依赖 std::filesystem（不建 socket、不启动服务），
// 既能覆盖 `replicationd --check-config` 的既有语义（legacy key），也能覆盖
// Phase 5 新增的 13 个字段（doc22 §3.3/§3.4/§8.1）。
//
//===----------------------------------------------------------------------===//

#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "replication/config.h"
#include "replication/startup.h"

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_replica_config_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto ConfigPath(const std::string &dir, const std::string &name) -> std::string {
  return (std::filesystem::path(dir) / name).string();
}

void WriteFile(const std::string &path, const std::string &content) {
  std::ofstream out(path);
  out << content;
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

/** 三节点全字段合法配置（目录落在临时目录下；校验会创建并探测这些目录）。 */
auto MakeValidConfig(const std::string &dir) -> ReplicaConfig {
  ReplicaConfig config;
  config.node_id = 0;
  config.port = 7000;
  config.peers = {7000, 7001, 7002};
  config.peer_hosts = {"127.0.0.1", "127.0.0.1", "127.0.0.1"};
  config.auth_token = "shared-secret";
  config.data_dir = ConfigPath(dir, "wal");
  config.snapshot_dir = ConfigPath(dir, "snap");
  config.hard_state_path = ConfigPath(dir, "hs.bin");
  config.state_machine = "kv";
  config.snapshot_interval_ms = 1000;
  config.metrics_port = 9100;
  return config;
}

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 1. 默认值（doc22 §3.3：27 字段 = 14 旧 + 13 新）
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaConfigTest, DefaultsMatchDocumentedTable) {
  const ReplicaConfig config;

  // 14 个旧字段：默认值与 Phase 5 前一致（replicationd 兼容，doc22 §3.6）。
  EXPECT_EQ(config.node_id, -1);
  EXPECT_EQ(config.port, 0);
  EXPECT_TRUE(config.peers.empty());
  EXPECT_TRUE(config.wal_path.empty());
  EXPECT_TRUE(config.data_dir.empty());
  EXPECT_EQ(config.wal_segment_bytes, 64 * 1024 * 1024);
  EXPECT_TRUE(config.hard_state_path.empty());
  EXPECT_TRUE(config.snapshot_path.empty());
  EXPECT_TRUE(config.snapshot_dir.empty());
  EXPECT_EQ(config.state_machine, "log");
  EXPECT_EQ(config.snapshot_interval_ms, 0);
  EXPECT_EQ(config.metrics_port, 0);
  EXPECT_EQ(config.election_timeout_ms, 300);
  EXPECT_EQ(config.heartbeat_ms, 50);

  // 13 个 Phase 5 新字段。
  EXPECT_TRUE(config.peer_hosts.empty());
  EXPECT_EQ(config.bind_address, "127.0.0.1");
  EXPECT_TRUE(config.auth_token.empty());
  EXPECT_EQ(config.max_connections, 128);
  EXPECT_FALSE(config.fault_injection_enabled);
  EXPECT_TRUE(config.archive_dir.empty());
  EXPECT_TRUE(config.db_path.empty());
  EXPECT_EQ(config.snapshot_chunk_budget, 8);
  EXPECT_FALSE(config.lease_read);
  EXPECT_EQ(config.lease_duration_ms, 150);
  EXPECT_EQ(config.max_clock_drift_ms, 20);
  EXPECT_EQ(config.metrics_bind, "127.0.0.1");
  EXPECT_TRUE(config.object_store_uri.empty());
  EXPECT_TRUE(config.archive_prefix.empty());
}

// ────────────────────────────────────────────────────────────────────────────
// 2. key=value 解析：legacy key 全部保留（replicationd 现有配置不受影响）
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaConfigTest, LoadFromFileParsesLegacyKeys) {
  const auto dir = TempDir("legacy-keys");
  const auto path = ConfigPath(dir, "replication.conf");
  WriteFile(path, "# legacy keys\n"
                  "node_id = 2\n"
                  "port = 7002\n"
                  "peers = 0:7000,1:7001,2:7002\n"
                  "wal = " +
                      ConfigPath(dir, "wal.log") +
                      "\n"
                      "data_dir = " +
                      ConfigPath(dir, "wal") +
                      "\n"
                      "wal_segment_bytes = 1048576\n"
                      "hard_state = " +
                      ConfigPath(dir, "hs.bin") +
                      "\n"
                      "snapshot = " +
                      ConfigPath(dir, "snapshot.bin") +
                      "\n"
                      "snapshot_dir = " +
                      ConfigPath(dir, "snap") +
                      "\n"
                      "state_machine = kv\n"
                      "snapshot_interval_ms = 250\n"
                      "metrics_port = 9100\n"
                      "election_timeout_ms = 250\n"
                      "heartbeat_ms = 40\n");

  ReplicaConfig config;
  std::string error;
  ASSERT_TRUE(config.LoadFromFile(path, &error)) << error;
  EXPECT_EQ(config.node_id, 2);
  EXPECT_EQ(config.port, 7002);
  ASSERT_EQ(config.peers.size(), 3U);
  EXPECT_EQ(config.peers[0], 7000);
  EXPECT_EQ(config.peers[2], 7002);
  EXPECT_EQ(config.wal_path, ConfigPath(dir, "wal.log"));
  EXPECT_EQ(config.data_dir, ConfigPath(dir, "wal"));
  EXPECT_EQ(config.wal_segment_bytes, 1048576);
  EXPECT_EQ(config.hard_state_path, ConfigPath(dir, "hs.bin"));
  EXPECT_EQ(config.snapshot_path, ConfigPath(dir, "snapshot.bin"));
  EXPECT_EQ(config.snapshot_dir, ConfigPath(dir, "snap"));
  EXPECT_EQ(config.state_machine, "kv");
  EXPECT_EQ(config.snapshot_interval_ms, 250);
  EXPECT_EQ(config.metrics_port, 9100);
  EXPECT_EQ(config.election_timeout_ms, 250);
  EXPECT_EQ(config.heartbeat_ms, 40);
}

// ────────────────────────────────────────────────────────────────────────────
// 3. key=value 解析：13 个新 key
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaConfigTest, LoadFromFileParsesNewKeys) {
  const auto dir = TempDir("new-keys");
  const auto path = ConfigPath(dir, "replication.conf");
  WriteFile(path, "peer_hosts = 10.0.0.1, 10.0.0.2\n"
                  "bind_address = 0.0.0.0\n"
                  "auth_token = shared-secret\n"
                  "max_connections = 32\n"
                  "fault_injection = true\n"
                  "archive_dir = " +
                      ConfigPath(dir, "archive") +
                      "\n"
                      "db = " +
                      ConfigPath(dir, "node0.bustub.db") +
                      "\n"
                      "snapshot_chunk_budget = 4\n"
                      "lease_read = 1\n"
                      "lease_duration_ms = 120\n"
                      "max_clock_drift_ms = 10\n"
                      "metrics_bind = 0.0.0.0\n"
                      "object_store_uri = s3://bucket/prefix\n"
                      "archive_prefix = cluster-a/node-0\n");

  ReplicaConfig config;
  std::string error;
  ASSERT_TRUE(config.LoadFromFile(path, &error)) << error;
  EXPECT_EQ(config.peer_hosts, (std::vector<std::string>{"10.0.0.1", "10.0.0.2"}));
  EXPECT_EQ(config.bind_address, "0.0.0.0");
  EXPECT_EQ(config.auth_token, "shared-secret");
  EXPECT_EQ(config.max_connections, 32);
  EXPECT_TRUE(config.fault_injection_enabled);
  EXPECT_EQ(config.archive_dir, ConfigPath(dir, "archive"));
  EXPECT_EQ(config.db_path, ConfigPath(dir, "node0.bustub.db"));
  EXPECT_EQ(config.snapshot_chunk_budget, 4);
  EXPECT_TRUE(config.lease_read);
  EXPECT_EQ(config.lease_duration_ms, 120);
  EXPECT_EQ(config.max_clock_drift_ms, 10);
  EXPECT_EQ(config.metrics_bind, "0.0.0.0");
  EXPECT_EQ(config.object_store_uri, "s3://bucket/prefix");
  EXPECT_EQ(config.archive_prefix, "cluster-a/node-0");

  // bool 也接受 0/1/false（doc22 §3.6：bool 接受 0/1/true/false）。
  const auto bool_path = ConfigPath(dir, "bools.conf");
  WriteFile(bool_path, "lease_read = false\nfault_injection = 0\n");
  ReplicaConfig bools;
  ASSERT_TRUE(bools.LoadFromFile(bool_path, &error)) << error;
  EXPECT_FALSE(bools.lease_read);
  EXPECT_FALSE(bools.fault_injection_enabled);
}

// 字段名别名（`db_path` / `fault_injection_enabled`）同样可解析，方便嵌入式直接照字段名写。
TEST(ReplicaConfigTest, LoadFromFileAcceptsFieldNameAliases) {
  const auto dir = TempDir("aliases");
  const auto path = ConfigPath(dir, "aliases.conf");
  WriteFile(path, "db_path = " + ConfigPath(dir, "bustub.db") + "\nfault_injection_enabled = false\n");
  ReplicaConfig config;
  std::string error;
  ASSERT_TRUE(config.LoadFromFile(path, &error)) << error;
  EXPECT_EQ(config.db_path, ConfigPath(dir, "bustub.db"));
  EXPECT_FALSE(config.fault_injection_enabled);
}

TEST(ReplicaConfigTest, LoadFromFileRejectsUnknownKey) {
  const auto dir = TempDir("unknown-key");
  const auto path = ConfigPath(dir, "unknown.conf");
  WriteFile(path, "typo_key = 1\n");
  ReplicaConfig config;
  std::string error;
  EXPECT_FALSE(config.LoadFromFile(path, &error));
  EXPECT_NE(error.find("unknown config key"), std::string::npos) << error;
  EXPECT_NE(error.find("typo_key"), std::string::npos) << error;
}

TEST(ReplicaConfigTest, LoadFromFileRejectsInvalidBoolean) {
  const auto dir = TempDir("bad-bool");
  ReplicaConfig config;
  std::string error;
  for (const auto &[key, value] : {std::pair<std::string, std::string>{"lease_read", "maybe"},
                                   std::pair<std::string, std::string>{"fault_injection", "2"}}) {
    const auto path = ConfigPath(dir, key + ".conf");
    WriteFile(path, key + " = " + value + "\n");
    EXPECT_FALSE(config.LoadFromFile(path, &error));
    EXPECT_NE(error.find("invalid boolean value for " + key), std::string::npos) << error;
  }
}

// ────────────────────────────────────────────────────────────────────────────
// 4. 校验：合法配置 + 目录创建（沿用 startup_test 语义，证明 S2 未回退）
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaConfigValidationTest, AcceptsValidConfigAndCreatesDirectories) {
  const auto dir = TempDir("valid");
  const auto config = MakeValidConfig(dir);
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  EXPECT_TRUE(std::filesystem::exists(config.data_dir));
  EXPECT_TRUE(std::filesystem::exists(config.snapshot_dir));
  // 目录探测只建父目录，不应把 hard_state 文件本身建出来。
  EXPECT_TRUE(std::filesystem::exists(dir));
  EXPECT_FALSE(std::filesystem::exists(config.hard_state_path));
}

TEST(ReplicaConfigValidationTest, AcceptsMinimalSingleNodeLogConfig) {
  ReplicaConfig config;  // replicationd 的默认形态：单节点、log 状态机、无持久化
  config.node_id = 0;
  config.port = 7000;
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "without persistence"));
}

TEST(ReplicaConfigValidationTest, RejectsInvalidNodeIdPortAndLimits) {
  const auto dir = TempDir("invalid-identity");
  {
    auto config = MakeValidConfig(dir);
    config.node_id = -1;
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "node_id must be >= 0")) << FormatConfigCheck(check);
  }
  {
    auto config = MakeValidConfig(dir);
    config.port = 0;
    EXPECT_TRUE(HasError(ValidateConfig(config), "port must be in 1..65535"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.port = 65536;
    EXPECT_TRUE(HasError(ValidateConfig(config), "port must be in 1..65535"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.metrics_port = 70000;
    EXPECT_TRUE(HasError(ValidateConfig(config), "metrics_port must be in 0..65535"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.max_connections = 0;
    EXPECT_TRUE(HasError(ValidateConfig(config), "max_connections must be >= 1"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.snapshot_chunk_budget = -1;
    EXPECT_TRUE(HasError(ValidateConfig(config), "snapshot_chunk_budget must be >= 1"));
  }
}

TEST(ReplicaConfigValidationTest, RejectsDuplicatePeerPortsAndOutOfRangeNode) {
  const auto dir = TempDir("bad-peers");
  {
    auto config = MakeValidConfig(dir);
    config.peers = {7000, 7000, 7002};
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "duplicate peer port")) << FormatConfigCheck(check);
  }
  {
    auto config = MakeValidConfig(dir);
    config.node_id = 5;
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "node_id is outside the peers list")) << FormatConfigCheck(check);
  }
  {
    auto config = MakeValidConfig(dir);
    config.peers = {0, 7001, 7002};
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "peers[0] has an invalid port")) << FormatConfigCheck(check);
  }
}

TEST(ReplicaConfigValidationTest, RejectsMetricsPortEqualRaftPort) {
  const auto dir = TempDir("metrics-eq-port");
  auto config = MakeValidConfig(dir);
  config.metrics_port = config.port;
  const auto check = ValidateConfig(config);
  EXPECT_FALSE(check.Ok());
  EXPECT_TRUE(HasError(check, "metrics_port must differ from the raft port")) << FormatConfigCheck(check);
}

TEST(ReplicaConfigValidationTest, RejectsSqlWithoutDbPath) {
  const auto dir = TempDir("sql-no-db");
  auto config = MakeValidConfig(dir);
  config.state_machine = "sql";
  config.db_path.clear();
  const auto check = ValidateConfig(config);
  EXPECT_FALSE(check.Ok());
  EXPECT_TRUE(HasError(check, "state_machine 'sql' requires db_path")) << FormatConfigCheck(check);
}

TEST(ReplicaConfigValidationTest, AcceptsSqlWithWritableDbPath) {
  const auto dir = TempDir("sql-db");
  auto config = MakeValidConfig(dir);
  config.state_machine = "sql";
  config.db_path = ConfigPath(dir, "sql/bustub.db");
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(config.db_path).parent_path()));
}

// ────────────────────────────────────────────────────────────────────────────
// 5. lease 安全边界（T14 前置后为 error：lease + drift + 20 < election_timeout）
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaConfigValidationTest, RejectsUnsafeLeaseConfig) {
  const auto dir = TempDir("bad-lease");
  {
    auto config = MakeValidConfig(dir);
    config.lease_read = true;
    config.lease_duration_ms = 290;  // 290 + 20 + 20 = 330 >= 300
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "unsafe lease config")) << FormatConfigCheck(check);
  }
  {
    auto config = MakeValidConfig(dir);
    config.lease_read = true;
    config.lease_duration_ms = 260;  // 260 + 20 + 20 = 300，边界必须拒绝
    EXPECT_TRUE(HasError(ValidateConfig(config), "unsafe lease config"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.lease_duration_ms = 0;  // 结构性校验：即使没开 lease_read 也拒绝
    EXPECT_TRUE(HasError(ValidateConfig(config), "lease_duration_ms must be >= 1"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.max_clock_drift_ms = -1;
    EXPECT_TRUE(HasError(ValidateConfig(config), "max_clock_drift_ms must be >= 0"));
  }
}

TEST(ReplicaConfigValidationTest, AcceptsSafeLeaseConfigAtBoundary) {
  const auto dir = TempDir("safe-lease");
  auto config = MakeValidConfig(dir);
  config.lease_read = true;
  config.lease_duration_ms = 259;  // 259 + 20 + 20 = 299 < 300
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  EXPECT_FALSE(HasError(check, "unsafe lease config"));
}

// ────────────────────────────────────────────────────────────────────────────
// 6. 网络 / 目录 / Phase 6 预留 / 警告分离
// ────────────────────────────────────────────────────────────────────────────
TEST(ReplicaConfigValidationTest, RejectsInvalidBindAddressAndPeerHosts) {
  const auto dir = TempDir("bad-network");
  {
    auto config = MakeValidConfig(dir);
    config.bind_address.clear();
    EXPECT_TRUE(HasError(ValidateConfig(config), "bind_address must not be empty"));
  }
  for (const std::string bad : {"localhost", "256.1.1.1", "1.2.3", "1.2.3.4.5", "01.2.3.4", "::"}) {
    auto config = MakeValidConfig(dir);
    config.bind_address = bad;
    EXPECT_TRUE(HasError(ValidateConfig(config), "bind_address must be 0.0.0.0 or a valid IPv4 address"))
        << "bind_address = " << bad;
  }
  {
    auto config = MakeValidConfig(dir);
    config.bind_address = "0.0.0.0";  // 合法
    EXPECT_TRUE(ValidateConfig(config).Ok());
  }
  {
    auto config = MakeValidConfig(dir);
    config.metrics_bind.clear();
    EXPECT_TRUE(HasError(ValidateConfig(config), "metrics_bind must not be empty"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.peers = {7000, 7001};
    config.peer_hosts = {"127.0.0.1", "127.0.0.1", "127.0.0.1"};
    EXPECT_TRUE(HasError(ValidateConfig(config), "peer_hosts has 3 entries but peers has 2"));
  }
  {
    auto config = MakeValidConfig(dir);
    config.peer_hosts = {"127.0.0.1", "", "127.0.0.1"};
    EXPECT_TRUE(HasError(ValidateConfig(config), "peer_hosts[1] must not be empty"));
  }
}

TEST(ReplicaConfigValidationTest, ObjectStoreUriIsOptionalButFormatChecked) {
  const auto dir = TempDir("object-store");
  // Phase 6 S5：合法 URI = 可选配置（不再"非空即拒绝"）。
  {
    auto config = MakeValidConfig(dir);
    config.object_store_uri = "file:///tmp/bustub-object-store";
    const auto check = ValidateConfig(config);
    EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
    EXPECT_FALSE(HasError(check, "object_store_uri"));
  }
  // s3 语法合法：ValidateConfig 只校验格式（实现可用性由 Builder 的 ObjectStore 工厂判定）。
  {
    auto config = MakeValidConfig(dir);
    config.object_store_uri = "s3://bucket/prefix";
    const auto check = ValidateConfig(config);
    EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
  }
  // 非法 URI = error（保留 fail-fast，不静默忽略）。
  {
    auto config = MakeValidConfig(dir);
    config.object_store_uri = "file://relative/path";
    const auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "object_store_uri is invalid")) << FormatConfigCheck(check);
  }
  // archive_prefix 只校验格式；没有 URI 时被忽略并给 warning。
  {
    auto config = MakeValidConfig(dir);
    config.archive_prefix = "node-0/";
    auto check = ValidateConfig(config);
    EXPECT_FALSE(check.Ok());
    EXPECT_TRUE(HasError(check, "archive_prefix is invalid")) << FormatConfigCheck(check);

    config.archive_prefix = "cluster-a/node-0";
    check = ValidateConfig(config);
    EXPECT_TRUE(check.Ok()) << FormatConfigCheck(check);
    EXPECT_TRUE(HasWarning(check, "archive_prefix is ignored without object_store_uri"))
        << FormatConfigCheck(check);
  }
}

TEST(ReplicaConfigValidationTest, WarnsAboutLegacyCompatibilityRisks) {
  const auto dir = TempDir("warnings");
  auto config = MakeValidConfig(dir);
  config.wal_path = ConfigPath(dir, "wal.log");           // data_dir 与 wal 同时设置：data_dir 优先
  config.auth_token.clear();                              // 多节点但没开认证
  config.fault_injection_enabled = true;                  // 故障注入准入
  config.heartbeat_ms = 200;                              // election < 2 * heartbeat
  config.election_timeout_ms = 300;
  const auto check = ValidateConfig(config);
  EXPECT_TRUE(check.Ok()) << "warning 不能阻塞启动：" << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "data_dir takes precedence over wal_path")) << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "auth_token is empty with a multi-node peers list")) << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "fault_injection_enabled")) << FormatConfigCheck(check);
  EXPECT_TRUE(HasWarning(check, "election_timeout_ms < 2 * heartbeat_ms")) << FormatConfigCheck(check);
}

}  // namespace bustub::replication
