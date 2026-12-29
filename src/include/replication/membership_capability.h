//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_capability.h
//
// Identification: src/include/replication/membership_capability.h
//
// 成员能力协商 / 门禁（纯函数 + 常量）。
//
// 能力通告是追加在
// 成员管理消息（JoinRequest / JoinReply / MembershipStatusReply）末尾的
// 只追加（append-only）尾部块。
// 它不属于冻结的 Raft/SQL wire 协议：既有 MsgTypes、帧
// 头、ReplicaServer 公开 API 与 SQL SQP6 协议均未改动。
//
// 兼容规则：
//   - 新解码器接受不带该块的回复（protocol_version == 0），
//     并将其视为 legacy peer；能力门禁随后以
//     membership_capability_unavailable 失败关闭（fail-closed）；
//   - legacy 解码器拒绝尾部块（其解码器要求
//     body 结束），因此旧节点探测新 voter 时会遇到 RPC/解码
//     失败，并且同样失败关闭（它无法追加配置条目）。
//
// 滚动升级顺序：
//   1. 把当前每个 voter 的二进制替换为新版本（不做成员变更）；
//   2. 通过 raftctl 确认每个 voter 都报告新协议/能力；
//   3. 只有此后才能 add learners / promote / remove / replace / join。
// 一旦存在配置条目 / BSC2 snapshot，集群就无法回滚到
// legacy 二进制：旧节点既不应用配置条目，也不理解 CONFIG。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

#include "replication/membership_messages.h"
#include "replication/snapshot_envelope.h"

namespace bustub::replication {

/** 本二进制通告的成员管理协议版本。 */
inline constexpr std::uint32_t kMembershipProtocolVersion = 1;
inline constexpr std::uint32_t kMembershipProtocolVersionMin = 1;
inline constexpr std::uint32_t kMembershipProtocolVersionMax = 1;

/** 能力块携带的特性位（对端必须全部理解才能成为 peer）。 */
enum : std::uint32_t {
  /** 理解保留的配置日志条目（BMC1 v1 simple / v2 joint）。 */
  kMembershipCapConfig = 1U << 0U,
  /** 理解 joint consensus 的 quorum、commit 与自动 C_new。 */
  kMembershipCapJoint = 1U << 1U,
  /** 理解 remove / replace 与 leader 自移除后的 retirement。 */
  kMembershipCapRemoveReplace = 1U << 2U,
  /** 理解携带配置的 snapshot（BSC2 信封 + CONFIG 文件）。 */
  kMembershipCapSnapshotConfig = 1U << 3U,
  /** retired 隔离：移除后不再 campaign、vote、复制、read 或 write。 */
  kMembershipCapRetired = 1U << 4U,
};

/** 当前二进制通告的全部能力。 */
inline constexpr std::uint32_t kMembershipCapabilitiesCurrent = kMembershipCapConfig | kMembershipCapJoint |
                                                                kMembershipCapRemoveReplace |
                                                                kMembershipCapSnapshotConfig | kMembershipCapRetired;

/** 本二进制写入/接受的 snapshot 信封版本（BSC2 = 1）。 */
inline constexpr std::uint32_t kMembershipSnapshotEnvelopeVersion = kSnapshotEnvelopeVersion;

/** 对 `op` 的管理变更，每个当前 voter 必须具备的特性位。 */
auto RequiredCapabilitiesForOp(int op) -> std::uint32_t;

/** 加入 learner 必须具备的特性位（其 JoinRequest 通告）。 */
auto RequiredJoinerCapabilities() -> std::uint32_t;

/** 以逗号分隔的置位名称（用于错误消息）。 */
auto DescribeMembershipCapabilities(std::uint32_t capabilities) -> std::string;

/**
 * 将单个 peer 通告的能力值与 `required` 进行比对。
 *
 * `who` 是短标签，例如 "voter 1" / "learner 100" / "joiner 100"。
 * 在以下情况返回 false 并填充 `error`（fail-closed）：
 *   - protocol_version == 0：没有能力通告的 legacy 二进制；
 *   - 协议版本超出 [min, max] / 本二进制支持的范围；
 *   - 缺少某个必需的能力位；
 *   - snapshot 信封版本旧于 kMembershipSnapshotEnvelopeVersion。
 */
auto EvaluatePeerCapability(std::uint32_t protocol_version, std::uint32_t min_protocol_version,
                            std::uint32_t max_protocol_version, std::uint32_t capabilities,
                            std::uint32_t snapshot_envelope_version, const std::string &who, std::uint32_t required,
                            std::string *error) -> bool;

/** 对 MembershipStatusReply 做同样的评估（使用其通告的字段）。 */
auto EvaluateStatusCapability(const MembershipStatusReply &status, const std::string &who, std::uint32_t required,
                              std::string *error) -> bool;

/** 校验 JoinRequest 的通告（legacy 请求的 protocol_version 为 0）。 */
auto EvaluateJoinRequestCapability(const JoinRequest &request, const std::string &who, std::string *error) -> bool;

}  // namespace bustub::replication
