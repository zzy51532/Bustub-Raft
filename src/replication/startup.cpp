//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// startup.cpp
//
// Identification: src/replication/startup.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/startup.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "replication/membership.h"
#include "replication/object_store.h"

namespace bustub::replication {

namespace {

/** lease 公式里的固定 RTT 余量（与 `replicationd` 的 `rtt_margin_ms` 保持一致）。 */
constexpr int kLeaseRttMarginMs = 20;

auto ParentDirectory(const std::string &path) -> std::string {
  const auto slash = path.find_last_of("/\\");
  return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
}

void CheckDirectory(const std::string &path, const std::string &label, ConfigCheck *check) {
  std::string error;
  if (!ProbeWritableDirectory(path, &error)) {
    check->errors.push_back(label + ": " + error);
  }
}

/**
 * 纯 IPv4 字面量校验（等价 `inet_pton(AF_INET, ...)`，不引入平台 socket 依赖）。
 * 只收 `a.b.c.d` 十进制点分形式；拒绝空段、前导 0、非数字、>255。
 */
auto IsValidIpv4(const std::string &value) -> bool {
  int octets = 0;
  std::size_t pos = 0;
  while (true) {
    const auto dot = value.find('.', pos);
    const auto end = dot == std::string::npos ? value.size() : dot;
    if (end == pos) {
      return false;
    }
    if (end - pos > 1 && value[pos] == '0') {
      return false;
    }
    int octet = 0;
    for (std::size_t i = pos; i < end; i++) {
      if (value[i] < '0' || value[i] > '9') {
        return false;
      }
      octet = octet * 10 + (value[i] - '0');
      if (octet > 255) {
        return false;
      }
    }
    octets++;
    if (dot == std::string::npos) {
      break;
    }
    pos = dot + 1;
  }
  return octets == 4;
}

/**
 * lease 安全边界（T14 的前置条件）：`L + drift + RTT_margin < election_timeout`。
 * 打开 lease_read 时违反该不等式 = 允许旧 leader 在自己已不是 leader 的时间窗里返回读。
 */
void CheckLeaseSafety(const ReplicaConfig &config, ConfigCheck *check) {
  if (config.lease_duration_ms < 1) {
    check->errors.push_back("lease_duration_ms must be >= 1");
  }
  if (config.max_clock_drift_ms < 0) {
    check->errors.push_back("max_clock_drift_ms must be >= 0");
  }
  if (!config.lease_read) {
    return;
  }
  const long long lease_budget = static_cast<long long>(config.lease_duration_ms) +
                                 static_cast<long long>(config.max_clock_drift_ms) +
                                 static_cast<long long>(kLeaseRttMarginMs);
  if (lease_budget >= static_cast<long long>(config.election_timeout_ms)) {
    check->errors.push_back("unsafe lease config: lease_duration_ms (" + std::to_string(config.lease_duration_ms) +
                            ") + max_clock_drift_ms (" + std::to_string(config.max_clock_drift_ms) + ") + " +
                            std::to_string(kLeaseRttMarginMs) + " must be < election_timeout_ms (" +
                            std::to_string(config.election_timeout_ms) + ")");
  }
}

/** M1 成员模式 flag 校验（默认关闭；关闭时 join 地址没有意义）。 */
void CheckMembershipConfig(const ReplicaConfig &config, ConfigCheck *check) {
  if (!config.membership_enabled) {
    if (!config.join_endpoint.empty()) {
      check->errors.push_back("join_endpoint requires membership_enabled");
    }
    return;
  }
  std::string host;
  int port = 0;
  if (!config.join_endpoint.empty() && !ParseHostPort(config.join_endpoint, &host, &port)) {
    check->errors.push_back("join_endpoint must be host:port");
  }
  if (config.advertise_host.empty()) {
    check->errors.push_back("advertise_host must not be empty in membership mode");
  } else if (config.advertise_host.find_first_of(" \t\r\n/:") != std::string::npos) {
    check->errors.push_back("advertise_host must be a bare host name or IPv4 literal (no scheme, path or port)");
  }
  if (!config.join_endpoint.empty() && !config.peers.empty()) {
    check->errors.push_back("join_endpoint cannot be combined with peers (a joining node starts with an empty config)");
  }
  if (config.peers.empty() && config.join_endpoint.empty()) {
    check->warnings.push_back("membership mode without peers or join: bootstrapping a single-voter cluster");
  }
}

/** Phase 2B：可选 SQL 入口参数校验（默认关闭：sql_ingress_port=0 时 worker 数保持合法即可）。 */
void CheckSqlIngressConfig(const ReplicaConfig &config, ConfigCheck *check) {
  if (config.sql_ingress_port < 0 || config.sql_ingress_port > 65535) {
    check->errors.push_back("sql_ingress_port must be in 0..65535");
  }
  if (config.sql_ingress_port != 0 && config.sql_ingress_port == config.port) {
    check->errors.push_back("sql_ingress_port must differ from the raft port (SQL ingress needs its own listener)");
  }
  if (config.sql_ingress_workers < 1 || config.sql_ingress_workers > 64) {
    check->errors.push_back("sql_ingress_workers must be in 1..64");
  }
}

}  // namespace

auto ProbeWritableDirectory(const std::string &path, std::string *error) -> bool {
  if (path.empty()) {
    if (error != nullptr) {
      *error = "path is empty";
    }
    return false;
  }
  std::error_code fs_error;
  std::filesystem::create_directories(path, fs_error);
  if (fs_error) {
    if (error != nullptr) {
      *error = "cannot create directory: " + path;
    }
    return false;
  }
  const auto probe = (std::filesystem::path(path) / ".write_probe").string();
  {
    std::ofstream out(probe, std::ios::binary | std::ios::trunc);
    if (!out) {
      if (error != nullptr) {
        *error = "directory not writable: " + path;
      }
      return false;
    }
    out << "probe";
    if (!out) {
      if (error != nullptr) {
        *error = "write failed: " + path;
      }
      return false;
    }
  }
  std::filesystem::remove(probe, fs_error);
  return true;
}

auto ValidateConfig(const ReplicaConfig &config) -> ConfigCheck {
  ConfigCheck check;

  // ── 身份 / 端口 ──────────────────────────────────────────────
  if (config.node_id < 0) {
    check.errors.push_back("node_id must be >= 0");
  }
  CheckMembershipConfig(config, &check);
  CheckSqlIngressConfig(config, &check);
  if (config.port <= 0 || config.port > 65535) {
    check.errors.push_back("port must be in 1..65535");
  }
  if (config.metrics_port < 0 || config.metrics_port > 65535) {
    check.errors.push_back("metrics_port must be in 0..65535");
  }
  if (config.metrics_port != 0 && config.metrics_port == config.port) {
    check.errors.push_back("metrics_port must differ from the raft port (monitoring must not share the data path)");
  }
  // ── 网络 / 背压 ──────────────────────────────────────────────
  if (config.bind_address.empty()) {
    check.errors.push_back("bind_address must not be empty");
  } else if (!IsValidIpv4(config.bind_address)) {
    check.errors.push_back("bind_address must be 0.0.0.0 or a valid IPv4 address: " + config.bind_address);
  }
  if (config.metrics_bind.empty()) {
    check.errors.push_back("metrics_bind must not be empty");
  }
  if (config.max_connections < 1) {
    check.errors.push_back("max_connections must be >= 1");
  }
  if (config.snapshot_chunk_budget < 1) {
    check.errors.push_back("snapshot_chunk_budget must be >= 1");
  }

  // ── 状态机 / 快照 / WAL 参数 ────────────────────────────────
  if (config.state_machine != "log" && config.state_machine != "kv" && config.state_machine != "sql") {
    check.errors.push_back("state_machine must be 'log', 'kv' or 'sql'");
  }
  if (config.snapshot_interval_ms > 0 && config.snapshot_dir.empty()) {
    check.errors.push_back("snapshot_interval_ms requires snapshot_dir");
  }
  if (config.wal_segment_bytes <= 0) {
    check.errors.push_back("wal_segment_bytes must be positive");
  }

  // ── 时序 / lease ─────────────────────────────────────────────
  if (config.heartbeat_ms <= 0) {
    check.errors.push_back("heartbeat_ms must be positive");
  }
  if (config.election_timeout_ms <= 0) {
    check.errors.push_back("election_timeout_ms must be positive");
  }
  if (config.election_timeout_ms > 0 && config.heartbeat_ms > 0 &&
      static_cast<long long>(config.election_timeout_ms) < static_cast<long long>(config.heartbeat_ms) * 2) {
    check.warnings.push_back("election_timeout_ms < 2 * heartbeat_ms: leader may be falsely suspected");
  }
  CheckLeaseSafety(config, &check);
  // ── peers / peer_hosts（下标必须一一对应）────────────────────
  if (!config.peers.empty()) {
    const bool join_mode = config.membership_enabled && !config.join_endpoint.empty();
    if (!join_mode && config.node_id >= static_cast<int>(config.peers.size())) {
      check.errors.push_back("node_id is outside the peers list");
    }
    std::set<int> seen;
    for (std::size_t id = 0; id < config.peers.size(); id++) {
      const int peer_port = config.peers[id];
      if (peer_port <= 0 || peer_port > 65535) {
        check.errors.push_back("peers[" + std::to_string(id) + "] has an invalid port");
        continue;
      }
      if (!seen.insert(peer_port).second) {
        check.errors.push_back("duplicate peer port: " + std::to_string(peer_port));
      }
      if (static_cast<int>(id) == config.node_id && peer_port != config.port) {
        check.warnings.push_back("peers[node_id] does not match port (it will be overwritten by --port)");
      }
    }
  }
  if (config.peer_hosts.size() > config.peers.size()) {
    check.errors.push_back("peer_hosts has " + std::to_string(config.peer_hosts.size()) + " entries but peers has " +
                           std::to_string(config.peers.size()));
  }
  for (std::size_t host = 0; host < config.peer_hosts.size(); host++) {
    if (config.peer_hosts[host].empty()) {
      check.errors.push_back("peer_hosts[" + std::to_string(host) + "] must not be empty");
    }
  }
  if (config.auth_token.empty() && config.peers.size() > 1) {
    check.warnings.push_back("auth_token is empty with a multi-node peers list: RPCs are unauthenticated");
  }
  if (config.fault_injection_enabled) {
    check.warnings.push_back("fault_injection_enabled is for demo/test only: remote SetPeerFaults is allowed");
  }

  // ── 持久化 / 快照 / 归档 / SQL 目录 ─────────────────────────
  if (!config.data_dir.empty() && !config.wal_path.empty()) {
    check.warnings.push_back("data_dir takes precedence over wal_path (wal_path is ignored)");
  }
  if (!config.data_dir.empty()) {
    CheckDirectory(config.data_dir, "data_dir", &check);
    // 段写满就要切段：至少留 2 个段的空间，否则第一次切段就可能 ENOSPC。
    std::error_code fs_error;
    const auto space = std::filesystem::space(config.data_dir, fs_error);
    if (!fs_error && config.wal_segment_bytes > 0 &&
        space.available < static_cast<std::uintmax_t>(config.wal_segment_bytes) * 2) {
      check.warnings.push_back("free disk space is below 2 * wal_segment_bytes");
    }
  } else if (config.wal_path.empty()) {
    check.warnings.push_back("no --data-dir/--wal: running without persistence (test mode)");
  }

  if (!config.snapshot_dir.empty()) {
    CheckDirectory(config.snapshot_dir, "snapshot_dir", &check);
  } else if (!config.snapshot_path.empty()) {
    CheckDirectory(ParentDirectory(config.snapshot_path), "snapshot parent directory", &check);
  }

  if (!config.archive_dir.empty()) {
    CheckDirectory(config.archive_dir, "archive_dir", &check);
  }

  if (!config.hard_state_path.empty()) {
    CheckDirectory(ParentDirectory(config.hard_state_path), "hard_state parent directory", &check);
  }

  if (config.state_machine == "sql" && config.db_path.empty()) {
    check.errors.push_back("state_machine 'sql' requires db_path");
  }
  if (!config.db_path.empty()) {
    CheckDirectory(ParentDirectory(config.db_path), "db_path parent directory", &check);
  }

  // ── Phase 6：对象存储（可选；**只校验格式**，不探测目录、不做网络 IO）──────
  // 语义：空 URI = 关闭归档能力；非空必须是可解析的 file://（本 build 支持）或
  // s3://（语法合法，但 ObjectStore 工厂在本 build 显式 unsupported，失败发生在
  // ReplicaBuilder 创建 ObjectStore 时，不在本函数里做"实现可用性"判断）。
  if (!config.object_store_uri.empty()) {
    ObjectStoreUri parsed;
    std::string uri_error;
    if (!ParseObjectStoreUri(config.object_store_uri, &parsed, &uri_error)) {
      check.errors.push_back("object_store_uri is invalid: " + uri_error);
    }
  } else if (!config.archive_prefix.empty()) {
    check.warnings.push_back("archive_prefix is ignored without object_store_uri");
  }
  if (!config.archive_prefix.empty()) {
    std::string normalized_prefix;
    std::string prefix_error;
    if (!ValidateObjectKey(config.archive_prefix, &normalized_prefix, &prefix_error)) {
      check.errors.push_back("archive_prefix is invalid: " + prefix_error);
    }
  }
  return check;
}

auto FormatConfigCheck(const ConfigCheck &check) -> std::string {
  std::ostringstream out;
  for (const auto &warning : check.warnings) {
    out << "warning: " << warning << "\n";
  }
  for (const auto &error : check.errors) {
    out << "error: " << error << "\n";
  }
  return out.str();
}

}  // namespace bustub::replication
