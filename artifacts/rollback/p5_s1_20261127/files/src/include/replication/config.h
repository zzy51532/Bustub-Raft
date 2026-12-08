//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// config.h
//
// Identification: src/include/replication/config.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

namespace bustub::replication {

/**
 * replicationd 的配置文件（key = value，# 注释）。
 *
 * 为什么不是 JSON：本仓库没有 JSON 依赖，key=value 足够表达当前这些字段，
 * 解析器 20 行、可测、不会因为一个逗号启动失败；等字段多了再换。
 */
struct ReplicaConfig {
  int node_id{-1};
  int port{0};
  std::vector<int> peers;  // peers[id] = port
  std::string wal_path;
  /** 分段 WAL 目录（给了它就用 `wal-<start>.log` + CURRENT，忽略 wal_path）。 */
  std::string data_dir;
  /** 段大小上限（字节）：满了就切段，回收才有整段可删。 */
  int wal_segment_bytes{64 * 1024 * 1024};
  std::string hard_state_path;
  std::string snapshot_path;
  /** 快照目录（v2 世代目录）；给了它就用状态机快照，忽略 snapshot_path。 */
  std::string snapshot_dir;
  /** 状态机类型：`log`（状态=日志前缀，兼容）或 `kv`（payload = k=v / -k）。 */
  std::string state_machine{"log"};
  /** 自动打快照的间隔（毫秒，0 = 关）。 */
  int snapshot_interval_ms{0};
  int metrics_port{0};
  int election_timeout_ms{300};
  int heartbeat_ms{50};

  /** 读取并解析；文件不存在/格式错误返回 false 并填 error。 */
  auto LoadFromFile(const std::string &path, std::string *error) -> bool;
};

}  // namespace bustub::replication
