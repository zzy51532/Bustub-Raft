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

//===----------------------------------------------------------------------===//
// SQL RPC 协议版本协商（方向一 C6）
//
// 背景：SQL RPC 体（SqlRequest/SqlReply）历史上没有版本字段，新旧 client/server
// 混跑时会因编解码字段不一致而"静默错位"（doc11 §7.1 的 G2 缺口）。C6 增加连接级
// 版本协商，同时保持 wire 既有字段顺序 / magic / 帧头版本（tcp_transport.cpp 的
// kProtocolVersion 仍是 3）完全不变：
//
//   v1 = legacy：没有 hello 握手；SqlRequest/SqlReply 体尾没有 protocol_version 字段。
//        旧 server / 旧 client 只认这一版，行为与 C6 之前逐字节一致。
//   v2 = negotiated：连接上先发 MsgType::kProtocolHello（client 声明支持区间
//        [min_version, max_version]），server 回 MsgType::kProtocolReply，其中
//        agreed_version = min(client.max_version, server.max_version)（即"server 返回
//        min"）。协商成功后 SqlRequest/SqlReply 在【体尾追加】u32 protocol_version。
//
// 兼容性（两个方向都必须是"读得懂就继续，读不懂就明确报错"，不允许静默错位）：
//   - 新 client → 老 server：老 server 不认识 kProtocolHello，按未知类型关连接；
//     client 检测到 hello 失败后重建连接并回退 v1（legacy 编码，老 server 逐字节兼容）。
//   - 老 client → 新 server：没有 hello，连接按 legacy v1 处理；新 server 解码
//     SqlRequest 时 protocol_version 缺失按 1 处理，并回 legacy 格式 SqlReply。
//   - 新 client → 新 server：双方 v2；请求/应答体尾都带 protocol_version，且两端都会
//     校验"声明版本 == 本连接协商版本"，不一致返回明确错误（见 tcp_transport.cpp）。
//===----------------------------------------------------------------------===//

/** SQL RPC 协议版本：v1 = legacy 无版本字段；v2 = 协商 + 体尾 protocol_version。 */
constexpr std::uint32_t kSqlRpcProtocolVersionV1 = 1;
constexpr std::uint32_t kSqlRpcProtocolVersionV2 = 2;
/** 本实现支持的版本区间（hello 里 client 发的是自己的区间，server 回的是交集的上界）。 */
constexpr std::uint32_t kSqlRpcProtocolVersionMin = kSqlRpcProtocolVersionV1;
constexpr std::uint32_t kSqlRpcProtocolVersionMax = kSqlRpcProtocolVersionV2;

/**
 * 连接级版本协商请求（MsgType::kProtocolHello，client → server）。
 * client 声明自己支持的闭区间 [min_version, max_version]。
 */
struct ProtocolHelloRequest {
  std::uint32_t min_version{kSqlRpcProtocolVersionMin};
  std::uint32_t max_version{kSqlRpcProtocolVersionMax};
};

/**
 * 连接级版本协商应答（MsgType::kProtocolReply，server → client）。
 *
 * ok=true 时 agreed_version = min(client.max_version, server.max_version)（双方区间的
 * 上界取小；"server 返回 min"），且保证落在 client 声明的区间内。
 * ok=false 时 agreed_version=0，error 给出明确原因（无交集/畸形请求/重复协商），
 * 调用方必须把 error 上报，不允许静默降级。
 */
struct ProtocolHelloReply {
  bool ok{false};
  std::uint32_t agreed_version{0};
  std::uint32_t server_min_version{kSqlRpcProtocolVersionMin};
  std::uint32_t server_max_version{kSqlRpcProtocolVersionMax};
  std::string error;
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
  /**
   * 协议版本（C6）：追加在结构体与编码体尾部，旧字段一个不挪。
   * 默认 1 = legacy（编码时不写尾字段，与 C6 之前逐字节一致）；>=2 时编码器在体尾
   * 追加 u32。解码器"有就读、没有就按 1"，因此新 server 能接受旧 client 的请求。
   * client 侧由 TcpTransport 按连接协商结果覆写（不允许调用方随手伪造）。
   */
  std::uint32_t protocol_version{kSqlRpcProtocolVersionV1};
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
  /**
   * 协议版本（C6）：追加在结构体与编码体尾部。server 按请求的（已校验）版本回填：
   * legacy 连接/请求回 1（不写尾字段，旧 client 的"读完必须到 body 尾"解码仍通过），
   * 协商 v2 连接回 2（体尾追加 u32）。解码器对缺失字段按 1 处理。
   */
  std::uint32_t protocol_version{kSqlRpcProtocolVersionV1};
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
