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

namespace bustub::replication {

namespace {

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

  if (config.node_id < 0) {
    check.errors.push_back("node_id must be >= 0");
  }
  if (config.port <= 0 || config.port > 65535) {
    check.errors.push_back("port must be in 1..65535");
  }
  if (config.metrics_port < 0 || config.metrics_port > 65535) {
    check.errors.push_back("metrics_port must be in 0..65535");
  }
  if (config.metrics_port != 0 && config.metrics_port == config.port) {
    check.errors.push_back("metrics_port must differ from the raft port (monitoring must not share the data path)");
  }
  if (config.state_machine != "log" && config.state_machine != "kv") {
    check.errors.push_back("state_machine must be 'log' or 'kv'");
  }
  if (config.snapshot_interval_ms > 0 && config.snapshot_dir.empty()) {
    check.errors.push_back("snapshot_interval_ms requires snapshot_dir");
  }
  if (config.wal_segment_bytes <= 0) {
    check.errors.push_back("wal_segment_bytes must be positive");
  }
  if (config.election_timeout_ms > 0 && config.heartbeat_ms > 0 &&
      config.election_timeout_ms < config.heartbeat_ms * 2) {
    check.warnings.push_back("election_timeout_ms < 2 * heartbeat_ms: leader may be falsely suspected");
  }

  if (!config.peers.empty()) {
    if (config.node_id >= static_cast<int>(config.peers.size())) {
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

  if (!config.hard_state_path.empty()) {
    CheckDirectory(ParentDirectory(config.hard_state_path), "hard_state parent directory", &check);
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
