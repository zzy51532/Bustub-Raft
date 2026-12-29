//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership.h
//
// Identification: src/include/replication/membership.h
//
// 成员配置基础设施：带版本的编解码 + 校验。
//
// joint consensus 配置：
//   simple C：      members（voters/learners），joint=false
//   joint C_old,new：members = 旧核心，next_voters/next_learners = 新核心，
//                     joint=true
// joint 转换覆盖移除与替换：
//   - 移除 voter：新核心 = 旧核心 - 被移除的 id（不会将 voter 降级）；
//   - 用已有 learner 替换旧 voter：新核心将 old 换成 new；
//   - 移除 learner：仅 learner 的简单变更（voters 不变）。
// joint 配置中的每个新 voter 仍必须来自旧核心的 learner；
// 保留的 id 保持其 endpoint 不变；目标 voter 集合永不为空。
// 简单配置保持与 version 1 完全一致的字节编码。joint
// 配置使用 codec version 2（在 next_voters 之后追加 next_learners）；
// 解码器仍接受 version 1 的数据块，因此旧的 snapshot 和日志仍可回放。
//
// 配置是唯一事实源，持久化在两个位置：
//   - Raft 日志条目：其 payload 以保留前缀开头
//     （kMembershipEntryPrefix + 编码后的 config）；
//   - 携带 config 的 snapshot 代的 CONFIG 文件。
// HardState 仍然只存 term + votedFor。
//
// 为什么把 config 放在 WalEntry 之外：WAL 记录格式（WAL1/WALR）与
// 现有单文件 WAL 格式必须保持逐字节兼容。config 只是
// 带保留前缀的不透明日志 payload，客户端无法伪造。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "replication/metrics.h"

namespace bustub::replication {

/** 对外通告的副本地址（主机名 / IPv4 字面量 + TCP 端口）。 */
struct ReplicaEndpoint {
  std::string host;
  int port{0};

  auto operator==(const ReplicaEndpoint &other) const -> bool { return host == other.host && port == other.port; }
};

/** 成员角色。 */
enum class MemberRole : std::uint8_t {
  kVoter = 0,
  kLearner = 1,
};

/** 配置中的一个成员。 */
struct MembershipMember {
  int id{-1};
  MemberRole role{MemberRole::kVoter};
  ReplicaEndpoint endpoint;

  auto operator==(const MembershipMember &other) const -> bool {
    return id == other.id && role == other.role && endpoint == other.endpoint;
  }
};

/**
 * 一份 Raft 成员配置（一个 revision）。
 *
 * `index`/`term` 标识引入该 revision 的日志条目；bootstrap
 * 配置使用 index=0, term=0, revision=1（它没有对应日志条目）。
 *
 * 简单配置：`members` 是当前核心，`joint=false`，
 * `next_voters`/`next_learners` 为空。
 * joint 配置（`C_old,new`）：`members` 是旧核心，
 * `next_voters`/`next_learners` 是新核心（其中的 id 引用 `members`
 * 中的 endpoint），且 `joint=true`。新核心是旧核心的子集：
 * promote 将 learner 转为 voter，remove 删除一个 id，replace 同时做这两件事；
 * `members` 始终保留完整的旧核心（包括被移除的 id），
 * 以便 joint 阶段旧侧的 quorum 与 endpoint 保持有定义。
 */
struct MembershipConfig {
  int revision{0};
  int index{0};
  int term{0};
  int parent_revision{0};
  int parent_index{0};
  std::vector<MembershipMember> members;  // 规范顺序：id 升序
  bool joint{false};
  std::vector<int> next_voters;
  std::vector<int> next_learners;

  auto Find(int id) const -> const MembershipMember *;
  /** 当 `id` 是生效配置中的 voter（joint 时为并集）时返回 true。 */
  auto IsVoter(int id) const -> bool;
  /** 当 `id` 是成员但不是生效 voter 时返回 true。 */
  auto IsLearner(int id) const -> bool;
  auto IsMember(int id) const -> bool;
  /** 生效 voters：简单配置 = voters；joint = union(旧 voters, 新 voters)。 */
  auto VoterIds() const -> std::vector<int>;
  /** 生效 learners：不是生效 voter 的成员。 */
  auto LearnerIds() const -> std::vector<int>;
  /** 所有副本 id（joint 时为旧核心；promote 时等于新核心）。 */
  auto ReplicaIds() const -> std::vector<int>;
  auto OldVoterIds() const -> std::vector<int>;
  auto OldLearnerIds() const -> std::vector<int>;
  auto NewVoterIds() const -> std::vector<int>;
  auto NewLearnerIds() const -> std::vector<int>;
  auto VoterCount() const -> int;
  auto Empty() const -> bool { return members.empty(); }
};

/**
 * 成员可观测性快照（gauge / 结构化日志；在同一个
 * latch_ 临界区内采集，使多字段指标互相一致）。
 */
struct MembershipMetrics {
  bool enabled{false};          ///< 本节点配置的 membership 模式
  bool retired{false};          ///< 已从最新配置中移除且不再服务
  bool joiner{false};           ///< 已配置 join seed，但尚未被接纳入配置
  bool joint{false};            ///< 最新配置是 joint C_old,new
  bool joint_committed{false};  ///< 已提交的 joint，正在等待 / 尚未进入 C_new
  bool pending{false};          ///< 任意未提交 / joint 配置转换正在进行
  int config_revision{0};       ///< 最新配置 revision
  int committed_revision{0};    ///< 已提交配置 revision
  int applied_revision{0};      ///< 已应用配置 revision
  int config_index{0};          ///< 最新配置 revision 的日志 index
  int voters{0};                ///< 生效 voters（joint 时为并集）
  int learners{0};              ///< 生效 learners
  int learner_lag_max{0};       ///< learners 上最大的 (日志 last index - match index)
  int snapshot_in_progress{0};  ///< next index 落入已压缩前缀的 peer（需要 snapshot 流）
};

/**
 * Raft 指标对象的借用视图（RaftNode 常驻，指标对象不重建、地址稳定）。
 *
 * ReplicaServer::SetMetrics 与构造期 SnapshotMetrics 直接用这些指针注册——注册地址与 RaftNode
 * 成员的地址一致，指标句柄在节点生命周期内始终有效。
 */
struct RaftMetricRefs {
  Counter *appends_total{nullptr};
  Counter *append_rejects_total{nullptr};
  Counter *elections_total{nullptr};
  Counter *leader_changes_total{nullptr};
  Histogram *propose_latency{nullptr};
  Counter *wal_compactions_total{nullptr};
  Counter *propose_failures_total{nullptr};
  Histogram *wal_append_latency{nullptr};
  Counter *lease_renewals_total{nullptr};
  Counter *lease_reads_total{nullptr};
  Counter *readindex_fallbacks_total{nullptr};
  /** 成员变更结果 / 能力门禁拒绝。 */
  Counter *membership_changes_total{nullptr};
  Counter *membership_change_failures_total{nullptr};
  Counter *membership_capability_rejects_total{nullptr};
  std::atomic<int> *persist_errors{nullptr};
};

/** 配置日志条的保留 payload 前缀（6 字节，二进制）。 */
inline constexpr std::string_view kMembershipEntryPrefix{"\x00RCFG\x01", 6};

/** 编解码格式常量（带版本；其他值一律拒绝）。 */
inline constexpr char kMembershipConfigMagic[] = "BMC1";
/** 简单配置写入的版本（与 version 1 字节兼容）。 */
inline constexpr std::uint16_t kMembershipConfigVersionSimple = 1;
/** joint 配置写入的版本（增加 next_learners）。 */
inline constexpr std::uint16_t kMembershipConfigVersionJoint = 2;
inline constexpr std::uint16_t kMembershipConfigVersion = kMembershipConfigVersionJoint;
inline constexpr std::uint16_t kMembershipFlagJoint = 1U << 0U;
inline constexpr std::size_t kMembershipMaxMembers = 4096;
inline constexpr std::size_t kMembershipMaxHostBytes = 253;

/** 当 `payload` 携带保留的配置前缀时返回 true（不得由 Propose 产生）。 */
auto IsMembershipEntryPayload(const std::string &payload) -> bool;

/**
 * 单个配置的规范编码（小端序）：
 *   magic "BMC1" | u16 version | u16 flags | i32 revision/index/term/parent_revision/parent_index
 *   | u32 member count | members{ i32 id, u8 role, u8 reserved, u16 host_len, host, i32 port }
 *   | u32 next_voter_count | next_voters[]
 *   [仅 version 2] | u32 next_learner_count | next_learners[]
 *   | u32 crc32(前面所有字节).
 * 简单配置按 version 1 编码；joint 配置按
 * version 2 编码。`members` 按 id 升序编码；编码前会先
 * 规范化输入。
 */
auto EncodeMembershipConfig(const MembershipConfig &config) -> std::string;

/** 严格解码：magic/version/flags/CRC/bounds/语义校验必须全部通过。 */
auto DecodeMembershipConfig(const std::string &bytes, MembershipConfig *config, std::string *error) -> bool;

/** 结构校验（id、endpoint、revision/parent 字段、role、joint 字段）。 */
auto ValidateMembershipConfig(const MembershipConfig &config, std::string *error) -> bool;

/**
 * 简单 learner-only 变更：voter 集合不变；已有成员保持
 * 各自的 role/endpoint；learner 可增可删（至少有一处变更）。
 */
auto ValidateLearnerOnlyChange(const MembershipConfig &parent, const MembershipConfig &next, std::string *error)
    -> bool;

/**
 * joint 变更规则（稳定简单 parent -> joint C_old,new）：
 *   - parent 是稳定的简单配置；joint 的旧核心与 parent 完全一致；
 *   - 新 voters 是旧核心的子集：保留的旧 voters 加上
 *     被提升为 voters 的旧 learners（voter 永不降级为 learner）；
 *   - 新 learners 是未被提升的旧 learners（voters 永不
 *     成为新核心中的 learners）；被移除的旧 voters/learners 直接消失；
 *   - 新 voter 集合非空，且新核心与旧核心不同
 *     （no-op joint 变更会被拒绝）；
 *   - 保留 id 的 endpoint 不变。
 */
auto ValidateJointChange(const MembershipConfig &parent, const MembershipConfig &joint, std::string *error) -> bool;

/**
 * C_new 完成规则（joint parent -> 简单目标 C_new）：
 *   - next 是简单配置，且其成员集合恰为 joint 的新核心
 *     （被移除的旧核心 id 不出现，role 遵循 next_voters/next_learners）；
 *   - parent 链（revision/parent_revision/parent_index/index/term）一致；
 *   - 保留 id 的 endpoint 不变；role 与 joint 的新核心一致。
 */
auto ValidateJointNewChange(const MembershipConfig &joint, const MembershipConfig &next, std::string *error) -> bool;

/**
 * 构建一个 joint 配置，把 `promote_ids`（`stable` 的 learners，
 * 已是 voter 的 id 会被忽略）作为一次原子变更提升。若没有任何 id 是 learner，
 * 返回 false 并给出 "no_learners_to_promote"。
 */
auto MakeJointConfig(const MembershipConfig &stable, const std::vector<int> &promote_ids, int index, int term,
                     MembershipConfig *joint, std::string *error) -> bool;

/** 构建补全 `joint` 的简单 C_new（role 来自新核心，parent = joint）。 */
auto MakeNewConfigFromJoint(const MembershipConfig &joint, int index, int term, MembershipConfig *next,
                            std::string *error) -> bool;

/**
 * 从稳定的简单 `parent` 构建批量移除后的配置。
 *
 * `remove_ids` 中的每个 id 都必须存在于 `parent`（调用方在调用前
 * 实现幂等的 "already absent" 处理）。当只移除 learners 时，
 * 结果是简单的 learner-only 配置；否则结果是一次
 * joint C_old,new，其中 new.voters = old.voters - 被移除的 voters，
 * new.learners = old.learners - 被移除的 learners。移除最后一个 voter
 * 会以 "last_voter" 失败；voters 永不作为 learners 保留。
 */
auto MakeRemoveConfig(const MembershipConfig &stable, const std::vector<int> &remove_ids, int index, int term,
                      MembershipConfig *next, std::string *error) -> bool;

/**
 * 构建单个 joint C_old,new，用 learners 替换旧 voter
 * （old_ids[i] -> new_ids[i]）：new.voters = old.voters - old_ids + new_ids；
 * new.learners = old.learners - new_ids。每个 old id 必须是旧 voter，每个
 * new id 必须是旧 learner；id 必须非负、互不相同且 old != new。
 */
auto MakeReplaceJointConfig(const MembershipConfig &stable, const std::vector<int> &old_ids,
                            const std::vector<int> &new_ids, int index, int term, MembershipConfig *joint,
                            std::string *error) -> bool;

/** payload = 保留前缀 + 规范配置字节。 */
auto EncodeMembershipEntry(const MembershipConfig &config) -> std::string;
/** 解码日志 payload；保留前缀缺失或配置非法时失败。 */
auto DecodeMembershipEntry(const std::string &payload, MembershipConfig *config, std::string *error) -> bool;

/**
 * 用一条配置日志条推进配置游标。
 *
 * `current` 是该条目之前已知的配置（在加入节点采用
 * 首个配置时可为空）。当 `current` 为空时，该条目必须是
 * bootstrap 子配置（parent_index == 0）；否则 parent revision/index 必须
 * 完全匹配，并强制执行转换规则：simple->simple 必须是
 * learner-only（增删 learners），simple->joint 必须是有效的
 * promote/remove/replace joint，joint->simple 必须是匹配的 C_new。
 */
auto AdvanceMembershipConfig(const MembershipConfig &current, const MembershipConfig &candidate, int entry_index,
                             int entry_term, MembershipConfig *next, std::string *error) -> bool;

/** 按 id 排序成员并返回规范形式。 */
auto NormalizeMembershipConfig(MembershipConfig config) -> MembershipConfig;

/** "host:port" 辅助函数（IPv4 字面量或主机名；不支持 IPv6 方括号）。 */
auto FormatEndpoint(const ReplicaEndpoint &endpoint) -> std::string;
auto ParseHostPort(const std::string &text, std::string *host, int *port) -> bool;

/** 单行人类可读描述（CLI / 日志）。 */
auto FormatMembershipConfig(const MembershipConfig &config) -> std::string;

// ===== joint quorum 辅助函数（纯函数；供 RaftNode 与单元测试使用） =====

/**
 * 给定显式 voter 集合的多数派 index：按降序排列每个 voter 的
 * match index，取第 n/2 个元素。仅当 `self_id` 属于 `voter_ids` 时，
 * `self_last_index` 才用于 `self_id`；不在集合中的成员永不参与。
 * voter 集合为空时返回 0。
 */
auto MajorityIndexForVoters(const std::vector<int> &voter_ids, int self_id, int self_last_index,
                            const std::vector<int> &match_index) -> int;

/**
 * 配置的 quorum 候选 index：
 *   简单配置：majorityIndex(voters)
 *   joint：  min(majorityIndex(old voters), majorityIndex(new voters))
 */
auto QuorumCandidateIndex(const MembershipConfig &config, int self_id, int self_last_index,
                          const std::vector<int> &match_index) -> int;

/**
 * 当去重后的 granted/acked id 构成多数派时返回 true：
 *   simple: |acked ∩ voters| >= voters/2 + 1
 *   joint:  majority(old voters) AND majority(new voters)，两侧分别计数
 *           （绝不是并集的多数派）。
 */
auto HasVoterMajority(const MembershipConfig &config, const std::vector<int> &acked_ids) -> bool;

}  // namespace bustub::replication
