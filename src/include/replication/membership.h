//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership.h
//
// Identification: src/include/replication/membership.h
//
// M1/M2/M3 membership foundation: versioned configuration codec + validation.
//
// M2 adds joint consensus configurations:
//   simple C:      members (voters/learners) with joint=false
//   joint C_old,new: members = old core, next_voters/next_learners = new core,
//                     joint=true
// M3 generalizes the joint transition to removals and replacements:
//   - remove voter(s): new core = old core - removed ids (no voter demotion);
//   - replace old voter(s) with existing learners: new core swaps old -> new;
//   - remove learner(s): simple learner-only change (voters unchanged).
// Every new voter in a joint config must still come from the old core's learners;
// retained ids keep their endpoints; the target voter set is never empty.
// Simple configurations keep the exact M1 version-1 byte encoding. Joint
// configurations use codec version 2 (appends next_learners after next_voters);
// the decoder still accepts M1 version-1 blobs so old snapshots/logs replay.
//
// The configuration is the single source of truth and is persisted in two places:
//   - Raft log entries whose payload starts with the reserved prefix
//     (kMembershipEntryPrefix + encoded config);
//   - the CONFIG file of a config-carrying snapshot generation.
// HardState still only stores term + votedFor.
//
// WHY keep the config out of WalEntry: the WAL record format (WAL1/WALR) and the
// existing single-file WAL format must stay byte-for-byte compatible. A config is
// just an opaque log payload with a reserved prefix that clients cannot forge.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "replication/metrics.h"

namespace bustub::replication {

/** An advertised replica address (host name / IPv4 literal + TCP port). */
struct ReplicaEndpoint {
  std::string host;
  int port{0};

  auto operator==(const ReplicaEndpoint &other) const -> bool { return host == other.host && port == other.port; }
};

/** Member role. */
enum class MemberRole : std::uint8_t {
  kVoter = 0,
  kLearner = 1,
};

/** One member of a configuration. */
struct MembershipMember {
  int id{-1};
  MemberRole role{MemberRole::kVoter};
  ReplicaEndpoint endpoint;

  auto operator==(const MembershipMember &other) const -> bool {
    return id == other.id && role == other.role && endpoint == other.endpoint;
  }
};

/**
 * A Raft membership configuration (one revision).
 *
 * `index`/`term` identify the log entry that introduced the revision; a bootstrap
 * configuration uses index=0, term=0, revision=1 (it has no log entry).
 *
 * For a simple configuration: `members` is the current core, `joint=false`,
 * `next_voters`/`next_learners` are empty.
 * For a joint configuration (`C_old,new`): `members` is the OLD core,
 * `next_voters`/`next_learners` are the NEW core (ids refer to endpoints in
 * `members`), and `joint=true`. The new core is a subset of the old core:
 * promote moves a learner to voter, remove drops an id, replace does both;
 * `members` always keeps the full old core (including removed ids) so the old
 * side's quorum and endpoints stay defined during the joint phase.
 */
struct MembershipConfig {
  int revision{0};
  int index{0};
  int term{0};
  int parent_revision{0};
  int parent_index{0};
  std::vector<MembershipMember> members;  // canonical order: ascending id
  bool joint{false};
  std::vector<int> next_voters;
  std::vector<int> next_learners;

  auto Find(int id) const -> const MembershipMember *;
  /** True when `id` is a voter in the effective configuration (union for joint). */
  auto IsVoter(int id) const -> bool;
  /** True when `id` is a member that is not an effective voter. */
  auto IsLearner(int id) const -> bool;
  auto IsMember(int id) const -> bool;
  /** Effective voters: simple = voters; joint = union(old voters, new voters). */
  auto VoterIds() const -> std::vector<int>;
  /** Effective learners: members that are not effective voters. */
  auto LearnerIds() const -> std::vector<int>;
  /** All replica ids (old core for joint; equals new core for M2 promote). */
  auto ReplicaIds() const -> std::vector<int>;
  auto OldVoterIds() const -> std::vector<int>;
  auto OldLearnerIds() const -> std::vector<int>;
  auto NewVoterIds() const -> std::vector<int>;
  auto NewLearnerIds() const -> std::vector<int>;
  auto VoterCount() const -> int;
  auto Empty() const -> bool { return members.empty(); }
};

/**
 * M4 membership observability snapshot (gauges / structured logs; gathered in one
 * latch_ critical section so multi-field metrics are mutually consistent).
 */
struct MembershipMetrics {
  bool enabled{false};          ///< membership mode configured on this node
  bool retired{false};          ///< removed from latest config and no longer serving
  bool joiner{false};           ///< join seed configured, not yet accepted into the config
  bool joint{false};            ///< latest config is joint C_old,new
  bool joint_committed{false};  ///< committed joint waiting for / before C_new
  bool pending{false};          ///< any uncommitted / joint config transition in flight
  int config_revision{0};       ///< latest config revision
  int committed_revision{0};    ///< committed config revision
  int applied_revision{0};      ///< applied config revision
  int config_index{0};          ///< log index of the latest config revision
  int voters{0};                ///< effective voters (union for joint)
  int learners{0};              ///< effective learners
  int learner_lag_max{0};       ///< max (log last index - match index) over learners
  int snapshot_in_progress{0};  ///< peers whose next index fell into a compacted prefix (snapshot stream needed)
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
  /** M4: membership change outcomes / capability gate rejections. */
  Counter *membership_changes_total{nullptr};
  Counter *membership_change_failures_total{nullptr};
  Counter *membership_capability_rejects_total{nullptr};
  std::atomic<int> *persist_errors{nullptr};
};

/** Reserved payload prefix of a configuration log entry (6 bytes, binary). */
inline constexpr std::string_view kMembershipEntryPrefix{"\x00RCFG\x01", 6};

/** Codec format constants (versioned; anything else is rejected). */
inline constexpr char kMembershipConfigMagic[] = "BMC1";
/** Version written for simple configurations (byte-compatible with M1). */
inline constexpr std::uint16_t kMembershipConfigVersionSimple = 1;
/** Version written for joint configurations (adds next_learners). */
inline constexpr std::uint16_t kMembershipConfigVersionJoint = 2;
inline constexpr std::uint16_t kMembershipConfigVersion = kMembershipConfigVersionJoint;
inline constexpr std::uint16_t kMembershipFlagJoint = 1U << 0U;
inline constexpr std::size_t kMembershipMaxMembers = 4096;
inline constexpr std::size_t kMembershipMaxHostBytes = 253;

/** True when `payload` carries the reserved configuration prefix (must not come from Propose). */
auto IsMembershipEntryPayload(const std::string &payload) -> bool;

/**
 * Canonical encoding of one configuration (little-endian):
 *   magic "BMC1" | u16 version | u16 flags | i32 revision/index/term/parent_revision/parent_index
 *   | u32 member count | members{ i32 id, u8 role, u8 reserved, u16 host_len, host, i32 port }
 *   | u32 next_voter_count | next_voters[]
 *   [version 2 only] | u32 next_learner_count | next_learners[]
 *   | u32 crc32(all previous bytes).
 * Simple configs are encoded as version 1 (same bytes as M1); joint configs as
 * version 2. `members` are encoded in ascending id order; input is normalized
 * before encoding.
 */
auto EncodeMembershipConfig(const MembershipConfig &config) -> std::string;

/** Strict decode: magic/version/flags/CRC/bounds/semantic validation must all pass. */
auto DecodeMembershipConfig(const std::string &bytes, MembershipConfig *config, std::string *error) -> bool;

/** Structural validation (ids, endpoints, revision/parent fields, role, joint fields). */
auto ValidateMembershipConfig(const MembershipConfig &config, std::string *error) -> bool;

/**
 * Simple learner-only change: the voter set is unchanged; existing members keep
 * their role/endpoint; learners may be added or removed (at least one change).
 */
auto ValidateLearnerOnlyChange(const MembershipConfig &parent, const MembershipConfig &next, std::string *error)
    -> bool;

/**
 * M3 joint-change rules (stable simple parent -> joint C_old,new):
 *   - parent is a stable simple config; the joint's old core equals parent exactly;
 *   - new voters are a subset of the old core: retained old voters plus old
 *     learners promoted to voters (a voter is never demoted to learner);
 *   - new learners are old learners that were not promoted (voters can never be
 *     learners in the new core); removed old voters/learners simply disappear;
 *   - the new voter set is non-empty and the new core differs from the old core
 *     (no-op joint changes are rejected);
 *   - endpoints of retained ids are unchanged.
 */
auto ValidateJointChange(const MembershipConfig &parent, const MembershipConfig &joint, std::string *error) -> bool;

/**
 * M3 C_new completion rules (joint parent -> simple goal C_new):
 *   - next is simple and its member set is exactly the joint's new core
 *     (removed old-core ids are absent, roles follow next_voters/next_learners);
 *   - parent chain (revision/parent_revision/parent_index/index/term) is consistent;
 *   - retained ids keep their endpoints; roles match the joint's new core.
 */
auto ValidateJointNewChange(const MembershipConfig &joint, const MembershipConfig &next, std::string *error) -> bool;

/**
 * Build a joint configuration that promotes `promote_ids` (learners of `stable`,
 * already-voter ids are ignored) as one atomic change. Returns false with
 * "no_learners_to_promote" when none of the ids is a learner.
 */
auto MakeJointConfig(const MembershipConfig &stable, const std::vector<int> &promote_ids, int index, int term,
                     MembershipConfig *joint, std::string *error) -> bool;

/** Build the simple C_new that completes `joint` (roles from the new core, parent = joint). */
auto MakeNewConfigFromJoint(const MembershipConfig &joint, int index, int term, MembershipConfig *next,
                            std::string *error) -> bool;

/**
 * M3: build the configuration for a batch remove from stable simple `parent`.
 *
 * Every id in `remove_ids` must exist in `parent` (callers implement idempotent
 * "already absent" handling before calling). When only learners are removed the
 * result is a simple learner-only configuration; otherwise the result is a
 * single joint C_old,new with new.voters = old.voters - removed voters and
 * new.learners = old.learners - removed learners. Removing the last voter fails
 * with "last_voter"; voters are never retained as learners.
 */
auto MakeRemoveConfig(const MembershipConfig &stable, const std::vector<int> &remove_ids, int index, int term,
                      MembershipConfig *next, std::string *error) -> bool;

/**
 * M3: build a single joint C_old,new that replaces old voter(s) with learners
 * (old_ids[i] -> new_ids[i]): new.voters = old.voters - old_ids + new_ids;
 * new.learners = old.learners - new_ids. Each old id must be an old voter, each
 * new id an old learner; ids must be non-negative, distinct and old != new.
 */
auto MakeReplaceJointConfig(const MembershipConfig &stable, const std::vector<int> &old_ids,
                            const std::vector<int> &new_ids, int index, int term, MembershipConfig *joint,
                            std::string *error) -> bool;

/** Payload = reserved prefix + canonical config bytes. */
auto EncodeMembershipEntry(const MembershipConfig &config) -> std::string;
/** Decode a log payload; fails when the reserved prefix is missing or the config is invalid. */
auto DecodeMembershipEntry(const std::string &payload, MembershipConfig *config, std::string *error) -> bool;

/**
 * Advance a config cursor with one config log entry.
 *
 * `current` is the config known before this entry (may be empty when adopting the
 * first config on a joining node). When `current` is empty, the entry must be a
 * bootstrap child (parent_index == 0); otherwise the parent revision/index must
 * match exactly and the transition rule is enforced: simple->simple must be
 * learner-only (add/remove learners), simple->joint must be a valid
 * promote/remove/replace joint, joint->simple must be the matching C_new.
 */
auto AdvanceMembershipConfig(const MembershipConfig &current, const MembershipConfig &candidate, int entry_index,
                             int entry_term, MembershipConfig *next, std::string *error) -> bool;

/** Sort members by id and return the canonical form. */
auto NormalizeMembershipConfig(MembershipConfig config) -> MembershipConfig;

/** "host:port" helpers (IPv4 literal or host name; no IPv6 brackets in M1). */
auto FormatEndpoint(const ReplicaEndpoint &endpoint) -> std::string;
auto ParseHostPort(const std::string &text, std::string *host, int *port) -> bool;

/** One-line human readable description (CLI / logs). */
auto FormatMembershipConfig(const MembershipConfig &config) -> std::string;

// ===== Joint quorum helpers (pure functions; used by RaftNode and unit tests) =====

/**
 * Majority index for an explicit voter set: sort the per-voter match indexes
 * descending and take element n/2. `self_last_index` is used for `self_id` only
 * when self belongs to `voter_ids`; a member outside the set never contributes.
 * Returns 0 for an empty voter set.
 */
auto MajorityIndexForVoters(const std::vector<int> &voter_ids, int self_id, int self_last_index,
                            const std::vector<int> &match_index) -> int;

/**
 * Quorum candidate index for a configuration:
 *   simple: majorityIndex(voters)
 *   joint:  min(majorityIndex(old voters), majorityIndex(new voters))
 */
auto QuorumCandidateIndex(const MembershipConfig &config, int self_id, int self_last_index,
                          const std::vector<int> &match_index) -> int;

/**
 * True when the distinct granted/acked ids constitute a majority:
 *   simple: |acked ∩ voters| >= voters/2 + 1
 *   joint:  majority(old voters) AND majority(new voters), counted separately
 *           (never a majority of the union).
 */
auto HasVoterMajority(const MembershipConfig &config, const std::vector<int> &acked_ids) -> bool;

}  // namespace bustub::replication
