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

#include <cstdlib>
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
    } else if (key == "state_machine") {
      state_machine = value;
    } else if (key == "snapshot_interval_ms") {
      snapshot_interval_ms = std::atoi(value.c_str());
    } else if (key == "metrics_port") {
      metrics_port = std::atoi(value.c_str());
    } else if (key == "election_timeout_ms") {
      election_timeout_ms = std::atoi(value.c_str());
    } else if (key == "heartbeat_ms") {
      heartbeat_ms = std::atoi(value.c_str());
    } else if (error != nullptr) {
      *error = "unknown config key: " + key;
      return false;
    }
  }
  return true;
}

}  // namespace bustub::replication
