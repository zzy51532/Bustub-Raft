//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_capability.h
//
// Identification: src/include/replication/membership_capability.h
//
// M4 membership capability negotiation / gate (pure functions + constants).
//
// The capability announcement is an append-only trailing block on the M1-M3
// membership admin messages (JoinRequest / JoinReply / MembershipStatusReply).
// It is NOT part of the frozen Raft/SQL wire protocol: existing MsgTypes, frame
// headers, the 61 ReplicaServer APIs and the SQL SQP6 protocol are untouched.
//
// Compatibility rules:
//   - a new decoder accepts replies without the block (protocol_version == 0)
//     as a legacy peer; the capability gate then fails closed with
//     membership_capability_unavailable;
//   - an old (M1-M3) decoder rejects the trailing block (its decoder requires
//     end-of-body), so an old node probing a new voter sees an RPC/decode
//     failure and ALSO fails closed (it cannot append a config entry).
//
// Rolling upgrade order (see docs/动态成员变更.md):
//   1. replace every current voter binary with the new one (no membership change);
//   2. confirm every voter reports the new protocol/capabilities via raftctl;
//   3. only then add learners / promote / remove / replace / join.
// Once a config entry / BSC2 snapshot exists the cluster cannot roll back to a
// legacy binary: old nodes neither apply config entries nor understand CONFIG.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

#include "replication/membership_messages.h"
#include "replication/snapshot_envelope.h"

namespace bustub::replication {

/** Membership admin protocol version announced by this binary (M4). */
inline constexpr std::uint32_t kMembershipProtocolVersion = 1;
inline constexpr std::uint32_t kMembershipProtocolVersionMin = 1;
inline constexpr std::uint32_t kMembershipProtocolVersionMax = 1;

/** Feature bits carried by the capability block (must be understood to be a peer). */
enum : std::uint32_t {
  /** Understands reserved config log entries (BMC1 v1 simple / v2 joint). */
  kMembershipCapConfig = 1U << 0U,
  /** Understands joint consensus quorum, commit and automatic C_new. */
  kMembershipCapJoint = 1U << 1U,
  /** Understands remove / replace and leader self-removal retirement. */
  kMembershipCapRemoveReplace = 1U << 2U,
  /** Understands config-carrying snapshots (BSC2 envelope + CONFIG file). */
  kMembershipCapSnapshotConfig = 1U << 3U,
  /** Retired isolation: no campaign, vote, replication, read or write after removal. */
  kMembershipCapRetired = 1U << 4U,
};

/** Everything an M4 binary advertises. */
inline constexpr std::uint32_t kMembershipCapabilitiesCurrent = kMembershipCapConfig | kMembershipCapJoint |
                                                                kMembershipCapRemoveReplace |
                                                                kMembershipCapSnapshotConfig | kMembershipCapRetired;

/** Snapshot envelope version this binary writes/accepts (BSC2 = 1). */
inline constexpr std::uint32_t kMembershipSnapshotEnvelopeVersion = kSnapshotEnvelopeVersion;

/** Required feature bits of every current voter for an admin change of `op`. */
auto RequiredCapabilitiesForOp(int op) -> std::uint32_t;

/** Required feature bits of a joining learner (its JoinRequest announcement). */
auto RequiredJoinerCapabilities() -> std::uint32_t;

/** Comma separated names of the set bits (for error messages). */
auto DescribeMembershipCapabilities(std::uint32_t capabilities) -> std::string;

/**
 * Evaluate one peer's announced capability values against `required`.
 *
 * `who` is a short label such as "voter 1" / "learner 100" / "joiner 100".
 * Returns false and fills `error` (fail-closed) when:
 *   - protocol_version == 0: legacy binary without capability announcement;
 *   - protocol version outside [min, max] / this binary's supported range;
 *   - a required capability bit is missing;
 *   - snapshot envelope version is older than kMembershipSnapshotEnvelopeVersion.
 */
auto EvaluatePeerCapability(std::uint32_t protocol_version, std::uint32_t min_protocol_version,
                            std::uint32_t max_protocol_version, std::uint32_t capabilities,
                            std::uint32_t snapshot_envelope_version, const std::string &who, std::uint32_t required,
                            std::string *error) -> bool;

/** Same evaluation for a MembershipStatusReply (uses its announced fields). */
auto EvaluateStatusCapability(const MembershipStatusReply &status, const std::string &who, std::uint32_t required,
                              std::string *error) -> bool;

/** Validate a JoinRequest's announcement (legacy requests have protocol_version 0). */
auto EvaluateJoinRequestCapability(const JoinRequest &request, const std::string &who, std::string *error) -> bool;

}  // namespace bustub::replication
