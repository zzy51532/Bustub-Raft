//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_messages.h
//
// Identification: src/include/replication/membership_messages.h
//
// 成员管理消息（仅追加新的 MsgType 值 25..30）。
// 既有 RPC 结构体、wire 常量与 ReplicaServer 公开 API 均未改动。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace bustub::replication {

/** MembershipChange 操作：kAddLearner/kPromote、kRemove/kReplace。 */
inline constexpr int kMembershipOpAddLearner = 1;
inline constexpr int kMembershipOpPromote = 2;
inline constexpr int kMembershipOpRemove = 3;
inline constexpr int kMembershipOpReplace = 4;

/** 加入的副本 -> seed/leader："将 ReplicaId + Endpoint 注册为 learner"。 */
struct JoinRequest {
  int term{0};
  int node_id{-1};
  std::string host;
  int port{0};
  /**
   * 只追加的能力通告（见 membership_capability.h）。
   * legacy joiner 不会发送这些字段（wire 上全零 = legacy），
   * 新 leader 会以 `membership_capability_unavailable` 拒绝它。
   */
  std::uint32_t protocol_version{0};
  std::uint32_t capabilities{0};
  std::uint32_t snapshot_envelope_version{0};
};

struct JoinReply {
  int term{0};
  bool success{false};
  bool not_leader{false};
  bool already_member{false};
  int leader_id{-1};
  std::string leader_host;
  int leader_port{0};
  int revision{0};
  int config_index{0};
  std::string error;
  /** 能力块（只追加；全零 = 不带该块的 legacy 回复）。 */
  std::uint32_t protocol_version{0};
  std::uint32_t min_protocol_version{0};
  std::uint32_t max_protocol_version{0};
  std::uint32_t capabilities{0};
  std::uint32_t snapshot_envelope_version{0};
};

/** raftctl --add-learner / 管理请求；始终由 leader 应答。 */
struct MembershipChangeRequest {
  int term{0};
  int op{0};
  int node_id{-1};
  std::string host;
  int port{0};
  /**
   * 作为一次 joint 变更提升的 learner 列表。仅在非空时才在 wire 上
   * 追加到 `port` 之后（不带该字段的 legacy 消息仍可解码）。
   * 为空时，处理函数回退到单个 `node_id`。
   *
   * 对 kRemove，这里携带要移除的 id（在 wire 上位于 port 之后）；
   * 对 kReplace，这里携带旧 voter id（按下标与
   * `replace_ids` 配对）。单个 `node_id` 是单元素 remove
   * 请求的回退，与 promote 一致。
   */
  std::vector<int> node_ids;
  /**
   * 替换目标 id（新 learner，与 `node_ids` 中的旧
   * voter 配对）。在 wire 上追加到 node_ids 块之后，且仅在
   * 非空时发出，因此 legacy 消息保持逐字节一致并可原样解码。
   */
  std::vector<int> replace_ids;
};

struct MembershipChangeReply {
  int term{0};
  bool success{false};
  bool not_leader{false};
  bool already_member{false};
  int leader_id{-1};
  std::string leader_host;
  int leader_port{0};
  int revision{0};
  int config_index{0};
  std::string error;
};

/** --membership 显示的每个副本进度（leader 的 match/next/lag 等）。 */
struct PeerProgress {
  int id{-1};
  int role{0};  // 0 = voter, 1 = learner
  std::string host;
  int port{0};
  int match_index{0};
  int next_index{0};
  int lag_entries{0};
  double last_ack_seconds{-1.0};
};

/**
 * 完整成员状态快照。
 *
 * `latest_config` / `committed_config` / `applied_config` 是规范的
 * EncodeMembershipConfig() 数据块（未知时为空，例如加入中的节点
 * 在收到首个配置之前）。客户端用同一个 codec 解码。
 */
struct MembershipStatusReply {
  int term{0};
  bool success{false};
  int node_id{-1};
  int role{0};
  int leader_id{-1};
  std::string leader_host;
  int leader_port{0};
  bool membership_enabled{false};
  std::vector<char> latest_config;
  std::vector<char> committed_config;
  std::vector<char> applied_config;
  bool has_pending_config{false};
  int pending_index{0};
  int pending_term{0};
  int log_last_index{0};
  int commit_index{0};
  int last_applied{0};
  int snapshot_index{0};
  std::vector<PeerProgress> peers;
  std::uint64_t snapshot_unavailable_total{0};
  std::string snapshot_unavailable_reason;
  /**
   * 只追加的能力 / 可观测性块。解码 legacy 回复时，
   * 所有协议字段得到全零值（legacy peer -> 门禁失败关闭）。
   */
  std::uint32_t protocol_version{0};
  std::uint32_t min_protocol_version{0};
  std::uint32_t max_protocol_version{0};
  std::uint32_t capabilities{0};
  std::uint32_t snapshot_envelope_version{0};
  bool retired{false};
  bool joiner{false};
};

}  // namespace bustub::replication
