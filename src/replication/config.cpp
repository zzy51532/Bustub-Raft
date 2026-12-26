//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// config.cpp
//
// Identification: src/replication/config.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/config.h"

#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace bustub::replication {

namespace {

auto Trim(std::string value) -> std::string {
  const auto begin = value.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return "";
  }
  const auto end = value.find_last_not_of(" \t\r\n");
  return value.substr(begin, end - begin + 1);
}

auto ParsePeers(const std::string &value) -> std::vector<int> {
  std::vector<int> peers;
  std::stringstream stream{value};
  std::string item;
  while (std::getline(stream, item, ',')) {
    item = Trim(item);
    const auto colon = item.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const int id = std::atoi(item.substr(0, colon).c_str());
    const int port = std::atoi(item.substr(colon + 1).c_str());
    if (id < 0 || port <= 0) {
      continue;
    }
    if (id >= static_cast<int>(peers.size())) {
      peers.resize(static_cast<std::size_t>(id + 1), 0);
    }
    peers[static_cast<std::size_t>(id)] = port;
  }
  return peers;
}

/** `peer_hosts = host0,host1,...`：与 peers 同下标；保留空项，交给 ValidateConfig 报错。 */
auto ParsePeerHosts(const std::string &value) -> std::vector<std::string> {
  std::vector<std::string> hosts;
  if (Trim(value).empty()) {
    return hosts;
  }
  std::stringstream stream{value};
  std::string item;
  while (std::getline(stream, item, ',')) {
    hosts.push_back(Trim(item));
  }
  return hosts;
}

/** bool 接受 0/1/true/false（不区分大小写）；非法值返回 false。 */
auto ParseBool(const std::string &value, bool *out) -> bool {
  std::string lowered;
  lowered.reserve(value.size());
  for (const char c : value) {
    lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lowered == "1" || lowered == "true") {
    *out = true;
    return true;
  }
  if (lowered == "0" || lowered == "false") {
    *out = false;
    return true;
  }
  return false;
}

/** bool key helper：非法值写统一错误并返回 false。 */
auto ParseBoolField(const std::string &value, bool *field, const std::string &key, std::string *error) -> bool {
  if (!ParseBool(value, field)) {
    if (error != nullptr) {
      *error = "invalid boolean value for " + key + ": " + value;
    }
    return false;
  }
  return true;
}

}  // namespace

auto ReplicaConfig::LoadFromFile(const std::string &path, std::string *error) -> bool {
  std::ifstream input(path);
  if (!input) {
    if (error != nullptr) {
      *error = "cannot open config: " + path;
    }
    return false;
  }
  std::string line;
  int line_number = 0;
  while (std::getline(input, line)) {
    line_number++;
    const auto comment = line.find('#');
    if (comment != std::string::npos) {
      line = line.substr(0, comment);
    }
    line = Trim(line);
    if (line.empty()) {
      continue;
    }
    const auto equals = line.find('=');
    if (equals == std::string::npos) {
      if (error != nullptr) {
        *error = "bad config line " + std::to_string(line_number) + ": " + line;
      }
      return false;
    }
    const auto key = Trim(line.substr(0, equals));
    const auto value = Trim(line.substr(equals + 1));
    if (key == "node_id") {
      node_id = std::atoi(value.c_str());
    } else if (key == "port") {
      port = std::atoi(value.c_str());
    } else if (key == "peers") {
      peers = ParsePeers(value);
    } else if (key == "peer_hosts") {
      peer_hosts = ParsePeerHosts(value);
    } else if (key == "bind_address") {
      bind_address = value;
    } else if (key == "auth_token") {
      auth_token = value;
    } else if (key == "max_connections") {
      max_connections = std::atoi(value.c_str());
    } else if (key == "fault_injection" || key == "fault_injection_enabled") {
      if (!ParseBoolField(value, &fault_injection_enabled, key, error)) {
        return false;
      }
    } else if (key == "wal") {
      wal_path = value;
    } else if (key == "data_dir") {
      data_dir = value;
    } else if (key == "wal_segment_bytes") {
      wal_segment_bytes = std::atoi(value.c_str());
    } else if (key == "hard_state") {
      hard_state_path = value;
    } else if (key == "snapshot") {
      snapshot_path = value;
    } else if (key == "snapshot_dir") {
      snapshot_dir = value;
    } else if (key == "archive_dir") {
      archive_dir = value;
    } else if (key == "db" || key == "db_path") {
      db_path = value;
    } else if (key == "state_machine") {
      state_machine = value;
    } else if (key == "snapshot_interval_ms") {
      snapshot_interval_ms = std::atoi(value.c_str());
    } else if (key == "snapshot_chunk_budget") {
      snapshot_chunk_budget = std::atoi(value.c_str());
    } else if (key == "election_timeout_ms") {
      election_timeout_ms = std::atoi(value.c_str());
    } else if (key == "heartbeat_ms") {
      heartbeat_ms = std::atoi(value.c_str());
    } else if (key == "lease_read") {
      if (!ParseBoolField(value, &lease_read, key, error)) {
        return false;
      }
    } else if (key == "lease_duration_ms") {
      lease_duration_ms = std::atoi(value.c_str());
    } else if (key == "max_clock_drift_ms") {
      max_clock_drift_ms = std::atoi(value.c_str());
    } else if (key == "metrics_port") {
      metrics_port = std::atoi(value.c_str());
    } else if (key == "metrics_bind") {
      metrics_bind = value;
    } else if (key == "object_store_uri") {
      object_store_uri = value;
    } else if (key == "archive_prefix") {
      archive_prefix = value;
    } else if (key == "wal_timeline" || key == "wal_timeline_enabled") {
      if (!ParseBoolField(value, &wal_timeline_enabled, key, error)) {
        return false;
      }
    } else if (key == "wal_timeline_path") {
      wal_timeline_path = value;
    } else if (key == "wal_timeline_fsync") {
      if (!ParseBoolField(value, &wal_timeline_fsync, key, error)) {
        return false;
      }
    } else if (key == "membership" || key == "membership_enabled") {
      if (!ParseBoolField(value, &membership_enabled, key, error)) {
        return false;
      }
    } else if (key == "join" || key == "join_endpoint") {
      join_endpoint = value;
    } else if (key == "advertise_host") {
      advertise_host = value;
    } else if (key == "sql_ingress_port") {
      sql_ingress_port = std::atoi(value.c_str());
    } else if (key == "sql_ingress_workers") {
      sql_ingress_workers = std::atoi(value.c_str());
    } else {
      if (error != nullptr) {
        *error = "unknown config key: " + key;
      }
      return false;
    }
  }
  return true;
}

auto ResolveWalTimelinePath(const ReplicaConfig &config) -> std::string {
  if (!config.wal_timeline_enabled) {
    return "";
  }
  if (!config.wal_timeline_path.empty()) {
    return config.wal_timeline_path;
  }
  std::filesystem::path wal_dir;
  if (!config.data_dir.empty()) {
    wal_dir = config.data_dir;
  } else if (!config.wal_path.empty()) {
    // 单文件 WAL：时间线和它放同一目录（父目录为空 = 当前目录）。
    wal_dir = std::filesystem::path(config.wal_path).parent_path();
    if (wal_dir.empty()) {
      wal_dir = ".";
    }
  } else {
    return "";
  }
  return (wal_dir / "wal_timeline.jsonl").string();
}

}  // namespace bustub::replication
