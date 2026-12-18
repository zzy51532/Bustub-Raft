//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_commands.cpp
//
// Identification: tools/raftctl/membership_commands.cpp
//
// M1/M2/M3 `raftctl` membership commands. The M3 remove/replace commands use an
// idempotent retry loop: if the RPC response is lost (e.g. the leader removed
// itself and stepped down), the client re-resolves the new leader or confirms
// the terminal membership state through --membership status.
//===----------------------------------------------------------------------===//

#include "membership_commands.h"

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdio>
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "replication/membership.h"
#include "replication/membership_capability.h"
#include "replication/membership_messages.h"
#include "replication/tcp_transport.h"

namespace bustub::raftctl {

using bustub::replication::DynamicTcpTransport;
using bustub::replication::MemberRole;
using bustub::replication::MembershipChangeReply;
using bustub::replication::MembershipChangeRequest;
using bustub::replication::MembershipConfig;
using bustub::replication::MembershipStatusReply;
using bustub::replication::ReplicaStats;

namespace {

constexpr int kRoleLeader = static_cast<int>(bustub::replication::Role::LEADER);

auto DecodeBlob(const std::vector<char> &blob, MembershipConfig *config) -> bool {
  if (blob.empty()) {
    return false;
  }
  std::string error;
  return bustub::replication::DecodeMembershipConfig(std::string(blob.begin(), blob.end()), config, &error);
}

auto PhaseName(bool have_latest, const MembershipConfig &latest, bool have_committed, const MembershipConfig &committed)
    -> const char * {
  if (!have_latest) {
    return "unknown";
  }
  if (latest.joint) {
    return (have_committed && committed.joint && committed.revision == latest.revision &&
            committed.index == latest.index)
               ? "joint_committed"
               : "joint";
  }
  if (have_committed && (committed.joint || committed.revision != latest.revision || committed.index != latest.index)) {
    return "pending";
  }
  return "simple";
}

auto JsonEscape(const std::string &text) -> std::string {
  std::string out;
  for (const char c : text) {
    if (c == '"' || c == '\\') {
      out += '\\';
      out += c;
    } else if (c == '\n') {
      out += "\\n";
    } else if (static_cast<unsigned char>(c) >= 0x20) {
      out += c;
    }
  }
  return out;
}

auto FormatIdsJson(const std::vector<int> &ids) -> std::string {
  std::string out = "[";
  for (std::size_t i = 0; i < ids.size(); i++) {
    out += (i == 0 ? "" : ",") + std::to_string(ids[i]);
  }
  out += "]";
  return out;
}

auto FormatConfigJson(const MembershipConfig *config) -> std::string {
  if (config == nullptr || config->Empty()) {
    return "null";
  }
  std::string out = "{\"revision\":" + std::to_string(config->revision) +
                    ",\"index\":" + std::to_string(config->index) + ",\"term\":" + std::to_string(config->term) +
                    ",\"parent_revision\":" + std::to_string(config->parent_revision) +
                    ",\"parent_index\":" + std::to_string(config->parent_index) +
                    ",\"joint\":" + (config->joint ? "true" : "false") + ",\"members\":[";
  for (std::size_t i = 0; i < config->members.size(); i++) {
    const auto &member = config->members[i];
    out += (i == 0 ? "" : ",") + std::string("{\"id\":") + std::to_string(member.id) + ",\"role\":\"" +
           (member.role == MemberRole::kVoter ? "voter" : "learner") + "\",\"host\":\"" +
           JsonEscape(member.endpoint.host) + "\",\"port\":" + std::to_string(member.endpoint.port) + "}";
  }
  out += "],\"old_voters\":" + FormatIdsJson(config->OldVoterIds()) +
         ",\"old_learners\":" + FormatIdsJson(config->OldLearnerIds()) +
         ",\"new_voters\":" + FormatIdsJson(config->NewVoterIds()) +
         ",\"new_learners\":" + FormatIdsJson(config->NewLearnerIds()) +
         ",\"voters\":" + FormatIdsJson(config->VoterIds()) + ",\"learners\":" + FormatIdsJson(config->LearnerIds()) +
         "}";
  return out;
}

void PrintMembershipStatusJson(const Endpoint &endpoint, const MembershipStatusReply &reply) {
  MembershipConfig latest;
  MembershipConfig committed;
  MembershipConfig applied;
  const bool have_latest = DecodeBlob(reply.latest_config, &latest);
  const bool have_committed = DecodeBlob(reply.committed_config, &committed);
  const bool have_applied = DecodeBlob(reply.applied_config, &applied);
  const bool retired = reply.retired || (reply.membership_enabled && have_latest && !latest.IsMember(reply.node_id) &&
                                         reply.role != kRoleLeader);
  std::string out =
      "{\"endpoint\":\"" + JsonEscape(EndpointLabel(endpoint)) + "\",\"node_id\":" + std::to_string(reply.node_id) +
      ",\"role\":" + std::to_string(reply.role) + ",\"term\":" + std::to_string(reply.term) +
      ",\"leader_id\":" + std::to_string(reply.leader_id) + ",\"leader_host\":\"" + JsonEscape(reply.leader_host) +
      "\",\"leader_port\":" + std::to_string(reply.leader_port) +
      ",\"membership_enabled\":" + (reply.membership_enabled ? "true" : "false") +
      ",\"retired\":" + (retired ? "true" : "false") + ",\"joiner\":" + (reply.joiner ? "true" : "false") +
      ",\"protocol_version\":" + std::to_string(reply.protocol_version) +
      ",\"min_protocol_version\":" + std::to_string(reply.min_protocol_version) +
      ",\"max_protocol_version\":" + std::to_string(reply.max_protocol_version) +
      ",\"capabilities\":" + std::to_string(reply.capabilities) +
      ",\"snapshot_envelope_version\":" + std::to_string(reply.snapshot_envelope_version) + ",\"phase\":\"" +
      PhaseName(have_latest, latest, have_committed, committed) +
      "\",\"has_pending_config\":" + (reply.has_pending_config ? "true" : "false") +
      ",\"pending_index\":" + std::to_string(reply.pending_index) +
      ",\"pending_term\":" + std::to_string(reply.pending_term) +
      ",\"log_last_index\":" + std::to_string(reply.log_last_index) +
      ",\"commit_index\":" + std::to_string(reply.commit_index) +
      ",\"last_applied\":" + std::to_string(reply.last_applied) +
      ",\"snapshot_index\":" + std::to_string(reply.snapshot_index) +
      ",\"latest\":" + FormatConfigJson(have_latest ? &latest : nullptr) +
      ",\"committed\":" + FormatConfigJson(have_committed ? &committed : nullptr) +
      ",\"applied\":" + FormatConfigJson(have_applied ? &applied : nullptr) + ",\"peers\":[";
  for (std::size_t i = 0; i < reply.peers.size(); i++) {
    const auto &peer = reply.peers[i];
    out += (i == 0 ? "" : ",") + std::string("{\"id\":") + std::to_string(peer.id) + ",\"role\":\"" +
           (peer.role == 0 ? "voter" : "learner") + "\",\"host\":\"" + JsonEscape(peer.host) +
           "\",\"port\":" + std::to_string(peer.port) + ",\"match_index\":" + std::to_string(peer.match_index) +
           ",\"next_index\":" + std::to_string(peer.next_index) +
           ",\"lag_entries\":" + std::to_string(peer.lag_entries) +
           ",\"last_ack_seconds\":" + std::to_string(peer.last_ack_seconds) + "}";
  }
  out += "],\"snapshot_unavailable_total\":" + std::to_string(reply.snapshot_unavailable_total) +
         ",\"snapshot_unavailable_reason\":\"" + JsonEscape(reply.snapshot_unavailable_reason) + "\"}";
  std::printf("%s\n", out.c_str());
}

void PrintConfigLine(const char *label, const std::vector<char> &blob) {
  MembershipConfig config;
  if (!DecodeBlob(blob, &config)) {
    std::printf("  %s: <unknown>\n", label);
    return;
  }
  std::printf("  %s: %s\n", label, bustub::replication::FormatMembershipConfig(config).c_str());
}

void PrintMembershipStatus(const Endpoint &endpoint, const MembershipStatusReply &reply) {
  MembershipConfig latest;
  MembershipConfig committed;
  MembershipConfig applied;
  const bool have_latest = DecodeBlob(reply.latest_config, &latest);
  const bool have_committed = DecodeBlob(reply.committed_config, &committed);
  const bool have_applied = DecodeBlob(reply.applied_config, &applied);
  const bool retired = reply.retired || (reply.membership_enabled && have_latest && !latest.IsMember(reply.node_id) &&
                                         reply.role != kRoleLeader);
  std::printf("endpoint=%s node=%d role=%d term=%d leader=%d membership=%s%s", EndpointLabel(endpoint).c_str(),
              reply.node_id, reply.role, reply.term, reply.leader_id, reply.membership_enabled ? "on" : "off",
              retired ? " retired=1" : "");
  if (reply.joiner) {
    std::printf(" joiner=1");
  }
  if (!reply.leader_host.empty() && reply.leader_port > 0) {
    std::printf(" leader_endpoint=%s:%d", reply.leader_host.c_str(), reply.leader_port);
  }
  std::printf("\n");
  PrintConfigLine("latest", reply.latest_config);
  PrintConfigLine("committed", reply.committed_config);
  PrintConfigLine("applied", reply.applied_config);
  {
    std::printf("  phase: %s\n", PhaseName(have_latest, latest, have_committed, committed));
    if (have_latest && latest.joint) {
      std::printf("  core: old_voters=%zu new_voters=%zu current_voters=%zu old_learners=%zu new_learners=%zu\n",
                  latest.OldVoterIds().size(), latest.NewVoterIds().size(), latest.VoterIds().size(),
                  latest.OldLearnerIds().size(), latest.NewLearnerIds().size());
    }
    if (retired) {
      std::printf("  membership: retired (node %d is not in the latest config)\n", reply.node_id);
    }
    (void)have_applied;
  }
  if (reply.protocol_version != 0) {
    std::printf("  capability: protocol=%u range=[%u,%u] capabilities=[%s] snapshot_envelope=%u joiner=%d\n",
                reply.protocol_version, reply.min_protocol_version, reply.max_protocol_version,
                bustub::replication::DescribeMembershipCapabilities(reply.capabilities).c_str(),
                reply.snapshot_envelope_version, reply.joiner ? 1 : 0);
  } else {
    std::printf("  capability: legacy (no capability announcement)\n");
  }
  if (retired) {
    std::printf("  retired: 1 (node %d is not in the latest config)\n", reply.node_id);
  } else if (reply.joiner) {
    std::printf("  joiner: 1 (waiting to be accepted into the cluster)\n");
  }
  if (reply.has_pending_config) {
    std::printf("  pending: index=%d term=%d\n", reply.pending_index, reply.pending_term);
  } else {
    std::printf("  pending: none\n");
  }
  std::printf("  state: log=%d commit=%d applied=%d snapshot=%d\n", reply.log_last_index, reply.commit_index,
              reply.last_applied, reply.snapshot_index);
  for (const auto &peer : reply.peers) {
    std::printf("  progress: id=%d role=%s endpoint=%s:%d match=%d next=%d lag=%d last_ack=%.3f\n", peer.id,
                peer.role == 0 ? "voter" : "learner", peer.host.c_str(), peer.port, peer.match_index, peer.next_index,
                peer.lag_entries, peer.last_ack_seconds);
  }
  if (reply.snapshot_unavailable_total > 0 || !reply.snapshot_unavailable_reason.empty()) {
    std::printf("  snapshot_unavailable: count=%llu reason=%s\n",
                static_cast<unsigned long long>(reply.snapshot_unavailable_total),
                reply.snapshot_unavailable_reason.c_str());
  }
}

auto ResolveLeaderOnce(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, Endpoint *leader) -> bool {
  for (const auto &endpoint : endpoints) {
    ReplicaStats stats;
    if (rpc->QueryStatsAt(endpoint.host, endpoint.port, &stats) && stats.role == kRoleLeader) {
      *leader = endpoint;
      return true;
    }
  }
  // If only followers were given, use the leader endpoint advertised by their status.
  for (const auto &endpoint : endpoints) {
    MembershipStatusReply status;
    if (rpc->MembershipStatusAt(endpoint.host, endpoint.port, &status) && status.success && status.leader_id >= 0 &&
        !status.leader_host.empty() && status.leader_port > 0) {
      leader->host = status.leader_host;
      leader->port = status.leader_port;
      return true;
    }
  }
  return false;
}

struct ObservedStatus {
  Endpoint endpoint;
  MembershipStatusReply reply;
  MembershipConfig latest;
  MembershipConfig committed;
  MembershipConfig applied;
  bool configs_ok{false};
  bool stable{false};
};

auto ObserveAll(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints) -> std::vector<ObservedStatus> {
  std::vector<ObservedStatus> observed;
  for (const auto &endpoint : endpoints) {
    ObservedStatus item;
    item.endpoint = endpoint;
    if (!rpc->MembershipStatusAt(endpoint.host, endpoint.port, &item.reply) || !item.reply.success) {
      continue;
    }
    item.configs_ok = DecodeBlob(item.reply.latest_config, &item.latest) &&
                      DecodeBlob(item.reply.committed_config, &item.committed) &&
                      DecodeBlob(item.reply.applied_config, &item.applied);
    if (item.configs_ok) {
      item.stable = !item.latest.joint && !item.committed.joint && !item.applied.joint &&
                    item.latest.revision == item.committed.revision && item.latest.index == item.committed.index &&
                    item.applied.revision == item.committed.revision && item.applied.index == item.committed.index &&
                    !item.reply.has_pending_config;
    }
    observed.push_back(std::move(item));
  }
  return observed;
}

auto HasIdsAbsent(const MembershipConfig &config, const std::vector<int> &removed_ids) -> bool {
  for (const int id : removed_ids) {
    if (config.IsMember(id)) {
      return false;
    }
  }
  return true;
}

auto HasAddedMembers(const MembershipConfig &config, const std::vector<int> &added_member_ids,
                     const std::vector<int> &added_voter_ids) -> bool {
  for (const int id : added_member_ids) {
    if (!config.IsMember(id)) {
      return false;
    }
  }
  for (const int id : added_voter_ids) {
    if (!config.IsVoter(id)) {
      return false;
    }
  }
  return true;
}

auto StatusMatchesTarget(const ObservedStatus &item, int min_revision, const std::vector<int> &removed_ids,
                         const std::vector<int> &added_member_ids, const std::vector<int> &added_voter_ids) -> bool {
  if (!item.configs_ok || !item.stable || item.committed.revision < min_revision) {
    return false;
  }
  return HasIdsAbsent(item.committed, removed_ids) &&
         HasAddedMembers(item.committed, added_member_ids, added_voter_ids);
}

auto WaitChangeStable(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, int min_revision,
                      const std::vector<int> &removed_ids, const std::vector<int> &added_member_ids,
                      const std::vector<int> &added_voter_ids, const std::chrono::steady_clock::time_point &deadline,
                      int *final_revision) -> bool {
  while (std::chrono::steady_clock::now() < deadline) {
    const auto observed = ObserveAll(rpc, endpoints);
    const ObservedStatus *reference = nullptr;
    for (const auto &item : observed) {
      if (!StatusMatchesTarget(item, min_revision, removed_ids, added_member_ids, added_voter_ids)) {
        continue;
      }
      if (reference == nullptr || item.committed.revision > reference->committed.revision) {
        reference = &item;
      }
    }
    if (reference != nullptr) {
      bool all_ok = true;
      for (const auto &item : observed) {
        if (!item.configs_ok || !reference->committed.IsMember(item.reply.node_id)) {
          continue;  // removed / retired / unreachable endpoints are not required to converge
        }
        if (!item.stable || item.committed.revision != reference->committed.revision ||
            item.committed.index != reference->committed.index) {
          all_ok = false;
          break;
        }
      }
      if (all_ok) {
        *final_revision = reference->committed.revision;
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

auto ConfirmTerminalState(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                          const std::vector<int> &removed_ids, const std::vector<int> &added_member_ids,
                          const std::vector<int> &added_voter_ids, MembershipStatusReply *confirmed, int *revision,
                          int *config_index) -> bool {
  const auto observed = ObserveAll(rpc, endpoints);
  for (const auto &item : observed) {
    if (!StatusMatchesTarget(item, 0, removed_ids, added_member_ids, added_voter_ids)) {
      continue;
    }
    *confirmed = item.reply;
    *revision = item.committed.revision;
    *config_index = item.committed.index;
    return true;
  }
  return false;
}

/**
 * Send one admin change with idempotent retries and status confirmation.
 *
 * Used by add-learner / promote / remove / replace. On transport failure or
 * not_leader/not_member (e.g. the target leader removed itself and stepped down
 * before replying), it re-resolves the leader, resends the idempotent request,
 * or confirms the terminal committed config via --membership status.
 */
auto ExecuteChange(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                   const MembershipChangeRequest &request, const char *op_name, const std::vector<int> &removed_ids,
                   const std::vector<int> &added_member_ids, const std::vector<int> &added_voter_ids, bool wait_change,
                   const std::chrono::steady_clock::time_point &deadline, MembershipChangeReply *out,
                   bool *confirmed_by_status, int *final_revision) -> bool {
  Endpoint target;
  bool have_target = false;
  std::string last_error = "no leader";
  *confirmed_by_status = false;
  *final_revision = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!have_target) {
      have_target = ResolveLeaderOnce(rpc, endpoints, &target);
    }
    bool uncertain = !have_target;
    if (have_target) {
      MembershipChangeReply reply;
      if (!rpc->MembershipChangeAt(target.host, target.port, request, &reply)) {
        last_error = "rpc_failed";
        have_target = false;
        uncertain = true;
      } else if (reply.success) {
        *out = reply;
        if (!wait_change) {
          *final_revision = reply.revision;
          return true;
        }
        int stable_revision = 0;
        if (!WaitChangeStable(rpc, endpoints, reply.revision, removed_ids, added_member_ids, added_voter_ids, deadline,
                              &stable_revision)) {
          std::fprintf(stderr, "raftctl: timed out waiting for %s to reach a stable simple config\n", op_name);
          return false;
        }
        *final_revision = stable_revision;
        return true;
      } else if (reply.error == "change_in_progress") {
        last_error = "change_in_progress";
        uncertain = true;  // a retry of our own lost request may be the pending change
      } else if (reply.error == "not_member") {
        last_error = "not_member";
        have_target = false;
        uncertain = true;
      } else if (reply.not_leader) {
        last_error = "not_leader";
        if (!reply.leader_host.empty() && reply.leader_port > 0) {
          target.host = reply.leader_host;
          target.port = reply.leader_port;
          have_target = true;
        } else {
          have_target = false;
        }
        uncertain = true;
      } else {
        std::fprintf(stderr, "raftctl: %s failed: %s\n", op_name, reply.error.c_str());
        return false;
      }
    }
    if (uncertain) {
      MembershipStatusReply confirmed;
      int confirmed_revision = 0;
      int confirmed_index = 0;
      if (ConfirmTerminalState(rpc, endpoints, removed_ids, added_member_ids, added_voter_ids, &confirmed,
                               &confirmed_revision, &confirmed_index)) {
        if (wait_change) {
          int stable_revision = 0;
          if (!WaitChangeStable(rpc, endpoints, confirmed_revision, removed_ids, added_member_ids, added_voter_ids,
                                deadline, &stable_revision)) {
            std::fprintf(stderr, "raftctl: timed out waiting for %s to reach a stable simple config\n", op_name);
            return false;
          }
          confirmed_revision = stable_revision;
        }
        out->success = true;
        out->term = confirmed.term;
        out->leader_id = confirmed.leader_id;
        out->leader_host = confirmed.leader_host;
        out->leader_port = confirmed.leader_port;
        out->revision = confirmed_revision;
        out->config_index = confirmed_index;
        out->already_member = true;
        *confirmed_by_status = true;
        *final_revision = confirmed_revision;
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  std::fprintf(stderr, "raftctl: %s failed: %s\n", op_name, last_error.c_str());
  return false;
}

}  // namespace

auto EndpointLabel(const Endpoint &endpoint) -> std::string {
  return endpoint.host + ":" + std::to_string(endpoint.port);
}

auto FindLeaderEndpoint(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                        const std::chrono::steady_clock::time_point &deadline, Endpoint *leader) -> bool {
  while (std::chrono::steady_clock::now() < deadline) {
    if (ResolveLeaderOnce(rpc, endpoints, leader)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

auto RunMembershipQuery(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, bool json) -> int {
  bool all_ok = true;
  for (const auto &endpoint : endpoints) {
    MembershipStatusReply reply;
    if (!rpc->MembershipStatusAt(endpoint.host, endpoint.port, &reply) || !reply.success) {
      if (json) {
        std::printf("{\"endpoint\":\"%s\",\"unreachable\":true}\n", JsonEscape(EndpointLabel(endpoint)).c_str());
      } else {
        std::printf("endpoint=%s unreachable\n", EndpointLabel(endpoint).c_str());
      }
      all_ok = false;
      continue;
    }
    if (json) {
      PrintMembershipStatusJson(endpoint, reply);
    } else {
      PrintMembershipStatus(endpoint, reply);
    }
  }
  return all_ok ? 0 : 1;
}

auto RunAddLearner(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, int learner_id,
                   const std::string &learner_host, int learner_port, bool wait_change,
                   const std::chrono::steady_clock::time_point &deadline) -> int {
  MembershipChangeRequest request;
  request.op = bustub::replication::kMembershipOpAddLearner;
  request.node_id = learner_id;
  request.host = learner_host;
  request.port = learner_port;
  MembershipChangeReply reply;
  bool confirmed = false;
  int final_revision = 0;
  if (!ExecuteChange(rpc, endpoints, request, "add-learner", {}, {learner_id}, {}, wait_change, deadline, &reply,
                     &confirmed, &final_revision)) {
    return 1;
  }
  std::printf("add-learner ok id=%d revision=%d config_index=%d already_member=%d%s\n", learner_id, reply.revision,
              reply.config_index, reply.already_member ? 1 : 0, confirmed ? " confirmed=1" : "");
  if (wait_change) {
    std::printf("change committed revision=%d\n", final_revision);
  }
  return 0;
}

auto RunPromote(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, const std::vector<int> &promote_ids,
                bool wait_change, const std::chrono::steady_clock::time_point &deadline) -> int {
  MembershipChangeRequest request;
  request.op = bustub::replication::kMembershipOpPromote;
  request.node_ids = promote_ids;
  request.node_id = promote_ids.size() == 1 ? promote_ids[0] : -1;
  MembershipChangeReply reply;
  bool confirmed = false;
  int final_revision = 0;
  if (!ExecuteChange(rpc, endpoints, request, "promote", {}, {}, promote_ids, wait_change, deadline, &reply, &confirmed,
                     &final_revision)) {
    return 1;
  }
  std::printf("promote ok ids=");
  for (std::size_t i = 0; i < promote_ids.size(); i++) {
    std::printf("%s%d", i == 0 ? "" : ",", promote_ids[i]);
  }
  std::printf(" revision=%d config_index=%d already_member=%d%s\n", reply.revision, reply.config_index,
              reply.already_member ? 1 : 0, confirmed ? " confirmed=1" : "");
  if (wait_change) {
    std::printf("change committed revision=%d\n", final_revision);
  }
  return 0;
}

auto RunRemove(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, const std::vector<int> &remove_ids,
               bool wait_change, const std::chrono::steady_clock::time_point &deadline) -> int {
  MembershipChangeRequest request;
  request.op = bustub::replication::kMembershipOpRemove;
  request.node_ids = remove_ids;
  request.node_id = remove_ids.size() == 1 ? remove_ids[0] : -1;
  MembershipChangeReply reply;
  bool confirmed = false;
  int final_revision = 0;
  if (!ExecuteChange(rpc, endpoints, request, "remove", remove_ids, {}, {}, wait_change, deadline, &reply, &confirmed,
                     &final_revision)) {
    return 1;
  }
  std::printf("remove ok ids=");
  for (std::size_t i = 0; i < remove_ids.size(); i++) {
    std::printf("%s%d", i == 0 ? "" : ",", remove_ids[i]);
  }
  std::printf(" revision=%d config_index=%d already_member=%d%s\n", reply.revision, reply.config_index,
              reply.already_member ? 1 : 0, confirmed ? " confirmed=1" : "");
  if (wait_change) {
    std::printf("change committed revision=%d\n", final_revision);
  }
  return 0;
}

auto RunReplace(DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, const std::vector<int> &old_ids,
                const std::vector<int> &new_ids, bool wait_change,
                const std::chrono::steady_clock::time_point &deadline) -> int {
  MembershipChangeRequest request;
  request.op = bustub::replication::kMembershipOpReplace;
  request.node_ids = old_ids;
  request.replace_ids = new_ids;
  MembershipChangeReply reply;
  bool confirmed = false;
  int final_revision = 0;
  if (!ExecuteChange(rpc, endpoints, request, "replace", old_ids, {}, new_ids, wait_change, deadline, &reply,
                     &confirmed, &final_revision)) {
    return 1;
  }
  std::printf("replace ok pairs=");
  for (std::size_t i = 0; i < old_ids.size(); i++) {
    std::printf("%s%d=%d", i == 0 ? "" : ",", old_ids[i], new_ids[i]);
  }
  std::printf(" revision=%d config_index=%d already_member=%d%s\n", reply.revision, reply.config_index,
              reply.already_member ? 1 : 0, confirmed ? " confirmed=1" : "");
  if (wait_change) {
    std::printf("change committed revision=%d\n", final_revision);
  }
  return 0;
}

}  // namespace bustub::raftctl
