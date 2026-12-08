//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// client_messages.h
//
// Identification: src/include/replication/client_messages.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

#include "common/config.h"

namespace bustub::replication {

/**
 * 客户端/控制面 RPC 的消息结构（Propose/Query/SQL/管理与观测）。
 *
 * T06 从 tcp_transport.h 抽出（doc12 步骤 2、doc14 §8-B2）：client_transport.h、
 * sql_replica_service.h 只需要这些消息类型，不应为了它们 include 整个
 * ReplicaServer/TcpTransport 头，否则会形成"消息消费方 → 传输实现"的反向依赖。
 * 字段顺序、默认值与迁移前逐字一致，wire 编解码（tcp_transport.cpp 的
 * Encode 与 Decode 函数）未做任何修改。
 *
 * Raft 复制面 RPC（AppendEntries/RequestVote/Snapshot*）在 raft_messages.h；
 * 本头文件不依赖 Raft 状态，只用到 lsn_t（common/config.h）。
 */

/** 客户端写请求：把一条记录提交给当前 leader。 */
struct ProposeRequest {
  std::string payload;
  lsn_t lsn{INVALID_LSN};
};

struct ProposeReply {
  int term{0};
  bool success{false};
  int index{-1};
  int leader_id{-1};
};

/** 线性一致性读：只由 leader 回答，且要等 state machine 追上读点。 */
struct QueryRequest {
  int term{0};
  std::string key;
};

struct QueryReply {
  int term{0};
  bool success{false};
  bool found{false};
  std::string value;
  int leader_id{-1};
  int read_index{-1};
};

/**
 * 演示/测试用：让收到请求的节点修改自己 transport 上“发往某个 peer 方向”的故障注入。
 * 只影响该节点的出站 RPC；调用方（raftctl/控制台）到该节点的入站连接不受影响，方便恢复。
 */
struct PeerFaultsRequest {
  int peer{-1};
  bool partition{false};
  int drop_every_nth{0};
  int delay_ms{0};
};

struct PeerFaultsReply {
  bool success{false};
  std::uint64_t dropped{0};  // 该 transport 累计被注入丢掉的 RPC 数
};

/** 管理 RPC：让目标节点立刻打一代快照（在线备份用），返回 index/bytes。 */
struct TakeSnapshotReply {
  int term{0};
  int index{0};
  std::uint64_t bytes{0};
  bool success{false};
};

/** SQL 查询/写入 RPC（bustub-replica 用；普通 Raft 不依赖它）。 */
enum class SqlReadPolicy : std::uint8_t {
  kLeaderReadIndex = 0,   // 默认：leader + 严格 ReadIndex
  kLeaderStale = 1,       // 显式旧读
  kFollowerReadIndex = 2, // follower + min_apply_index
};

struct SqlRequest {
  std::uint64_t request_id{0};
  bool allow_follower_read{false};
  bool request_read_index{false};
  bool request_txn_status{false};
  SqlReadPolicy read_policy{SqlReadPolicy::kLeaderReadIndex};
  std::uint64_t min_apply_index{0};
  std::string client_id;
  std::string txn_id;
  std::string sql;
};

struct SqlReply {
  bool success{false};
  bool not_leader{false};
  bool not_ready{false};
  bool stale{false};
  int leader_id{-1};
  int term{0};
  std::uint64_t read_index{0};
  std::uint64_t applied_index{0};
  int txn_status{0};
  std::string txn_id;
  std::string output;
  std::string error;
};

/** 服务端自报的状态（观测用：日志/提交/任期 + 连接与请求计数 + 运行时长）。 */
struct ReplicaStats {
  int log_size{0};
  int commit_index{0};
  int term{0};
  std::uint32_t connections{0};
  std::uint64_t requests{0};
  std::uint64_t rejected{0};
  std::uint64_t uptime_ms{0};
  // v4 追加字段：老节点不返回时保持 -1（解码器对尾部字段是"有就读、没有就默认"）。
  int leader_id{-1};
  int role{-1};  // 0 follower / 1 candidate / 2 leader
};

}  // namespace bustub::replication
