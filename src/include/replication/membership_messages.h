//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_messages.h
//
// Identification: src/include/replication/membership_messages.h
//
// M1/M2/M3 membership admin messages (new MsgType values 25..30 appended only).
// Existing RPC structs, wire constants and the 61 ReplicaServer APIs are untouched.
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace bustub::replication {

/** MembershipChange operations. M2: kAddLearner/kPromote; M3: kRemove/kReplace. */
inline constexpr int kMembershipOpAddLearner = 1;
inline constexpr int kMembershipOpPromote = 2;
inline constexpr int kMembershipOpRemove = 3;
inline constexpr int kMembershipOpReplace = 4;

/** Joining replica -> seed/leader: "register ReplicaId + Endpoint as a learner". */
struct JoinRequest {
  int term{0};
  int node_id{-1};
  std::string host;
  int port{0};
  /**
   * M4 append-only capability announcement (see membership_capability.h).
   * An M1-M3 joiner sends none of these (all zero on the wire = legacy) and is
   * rejected by a new leader with `membership_capability_unavailable`.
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
  /** M4 capability block (append-only; all zero = legacy reply without the block). */
  std::uint32_t protocol_version{0};
  std::uint32_t min_protocol_version{0};
  std::uint32_t max_protocol_version{0};
  std::uint32_t capabilities{0};
  std::uint32_t snapshot_envelope_version{0};
};

/** raftctl --add-learner / admin request; always answered by the leader. */
struct MembershipChangeRequest {
  int term{0};
  int op{0};
  int node_id{-1};
  std::string host;
  int port{0};
  /**
   * M2: list of learners to promote as one joint change. Appended after `port`
   * on the wire only when non-empty (old/M1 messages without it still decode).
   * When empty, handlers fall back to the single `node_id`.
   *
   * M3: for kRemove this carries the ids to remove (after port on the wire);
   * for kReplace it carries the old voter ids (paired by index with
   * `replace_ids`). The single `node_id` is a fallback for one-element remove
   * requests, mirroring promote.
   */
  std::vector<int> node_ids;
  /**
   * M3: replacement target ids (new learners, paired with `node_ids` old
   * voters). Appended after the M2 node_ids block on the wire and only emitted
   * when non-empty, so M1/M2 messages remain byte-identical and decode unchanged.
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

/** Per-replica progress shown by --membership (leader's match/next/lag etc.). */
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
 * Full membership status snapshot.
 *
 * `latest_config` / `committed_config` / `applied_config` are canonical
 * EncodeMembershipConfig() blobs (empty when unknown, e.g. a joining node before
 * it received its first config). Clients decode them with the same codec.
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
   * M4 append-only capability / observability block. Decoders of M1-M3 replies
   * end up with all-zero protocol fields (legacy peer -> gate fails closed).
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
