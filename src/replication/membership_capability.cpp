//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_capability.cpp
//
// Identification: src/replication/membership_capability.cpp
//
// 成员能力协商 / 门禁（纯函数，无 IO、无锁）。
//===----------------------------------------------------------------------===//

#include "replication/membership_capability.h"

#include <cstdint>
#include <string>

namespace bustub::replication {
namespace {

auto SetError(std::string *error, const std::string &message) -> bool {
  if (error != nullptr) {
    *error = message;
  }
  return false;
}

}  // namespace

auto RequiredCapabilitiesForOp(int op) -> std::uint32_t {
  switch (op) {
    case kMembershipOpAddLearner:
      // 添加 learner 只追加一条简单配置条目，之后可能需要
      // 携带配置的 snapshot 来让该 learner 追平。
      return kMembershipCapConfig | kMembershipCapSnapshotConfig;
    case kMembershipOpPromote:
      return kMembershipCapConfig | kMembershipCapJoint | kMembershipCapSnapshotConfig;
    case kMembershipOpRemove:
    case kMembershipOpReplace:
      return kMembershipCapabilitiesCurrent;
    default:
      // 未知 op 会在门禁之前被拒绝；这里采取保守策略。
      return kMembershipCapabilitiesCurrent;
  }
}

auto RequiredJoinerCapabilities() -> std::uint32_t { return kMembershipCapabilitiesCurrent; }

auto DescribeMembershipCapabilities(std::uint32_t capabilities) -> std::string {
  struct Entry {
    std::uint32_t bit;
    const char *name;
  };
  static constexpr Entry kEntries[] = {
      {kMembershipCapConfig, "config"},
      {kMembershipCapJoint, "joint"},
      {kMembershipCapRemoveReplace, "remove_replace"},
      {kMembershipCapSnapshotConfig, "snapshot_config"},
      {kMembershipCapRetired, "retired"},
  };
  std::string out;
  for (const auto &entry : kEntries) {
    if ((capabilities & entry.bit) == 0) {
      continue;
    }
    if (!out.empty()) {
      out += ",";
    }
    out += entry.name;
  }
  if (out.empty()) {
    out = "none";
  }
  return out;
}

auto EvaluatePeerCapability(std::uint32_t protocol_version, std::uint32_t min_protocol_version,
                            std::uint32_t max_protocol_version, std::uint32_t capabilities,
                            std::uint32_t snapshot_envelope_version, const std::string &who, std::uint32_t required,
                            std::string *error) -> bool {
  if (protocol_version == 0) {
    return SetError(error, "membership_capability_unavailable: " + who +
                               " has no capability announcement (legacy binary; protocol_version=0)");
  }
  if (protocol_version < kMembershipProtocolVersionMin || protocol_version > kMembershipProtocolVersionMax) {
    return SetError(error, "unsupported_version: " + who + " protocol " + std::to_string(protocol_version) +
                               " outside [" + std::to_string(kMembershipProtocolVersionMin) + "," +
                               std::to_string(kMembershipProtocolVersionMax) + "]");
  }
  if (min_protocol_version == 0 || max_protocol_version == 0 || min_protocol_version > max_protocol_version) {
    return SetError(error, "membership_capability_unavailable: " + who + " invalid protocol range [" +
                               std::to_string(min_protocol_version) + "," + std::to_string(max_protocol_version) + "]");
  }
  if (min_protocol_version > kMembershipProtocolVersionMax || max_protocol_version < kMembershipProtocolVersionMin) {
    return SetError(error, "unsupported_version: " + who + " supports protocol [" +
                               std::to_string(min_protocol_version) + "," + std::to_string(max_protocol_version) +
                               "], this node supports [" + std::to_string(kMembershipProtocolVersionMin) + "," +
                               std::to_string(kMembershipProtocolVersionMax) + "]");
  }
  const std::uint32_t missing = required & ~capabilities;
  if (missing != 0) {
    return SetError(error, "membership_capability_unavailable: " + who + " missing capabilities [" +
                               DescribeMembershipCapabilities(missing) + "] (has [" +
                               DescribeMembershipCapabilities(capabilities) + "])");
  }
  if (snapshot_envelope_version < kMembershipSnapshotEnvelopeVersion) {
    return SetError(error, "membership_capability_unavailable: " + who +
                               " snapshot_envelope_version=" + std::to_string(snapshot_envelope_version) +
                               " requires " + std::to_string(kMembershipSnapshotEnvelopeVersion));
  }
  return true;
}

auto EvaluateStatusCapability(const MembershipStatusReply &status, const std::string &who, std::uint32_t required,
                              std::string *error) -> bool {
  return EvaluatePeerCapability(status.protocol_version, status.min_protocol_version, status.max_protocol_version,
                                status.capabilities, status.snapshot_envelope_version, who, required, error);
}

auto EvaluateJoinRequestCapability(const JoinRequest &request, const std::string &who, std::string *error) -> bool {
  if (request.protocol_version == 0) {
    return SetError(error, "membership_capability_unavailable: " + who +
                               " has no capability announcement (legacy binary; protocol_version=0)");
  }
  if (request.protocol_version < kMembershipProtocolVersionMin ||
      request.protocol_version > kMembershipProtocolVersionMax) {
    return SetError(error, "unsupported_version: " + who + " protocol " + std::to_string(request.protocol_version) +
                               " outside [" + std::to_string(kMembershipProtocolVersionMin) + "," +
                               std::to_string(kMembershipProtocolVersionMax) + "]");
  }
  const std::uint32_t missing = RequiredJoinerCapabilities() & ~request.capabilities;
  if (missing != 0) {
    return SetError(error, "membership_capability_unavailable: " + who + " missing capabilities [" +
                               DescribeMembershipCapabilities(missing) + "]");
  }
  if (request.snapshot_envelope_version < kMembershipSnapshotEnvelopeVersion) {
    return SetError(error, "membership_capability_unavailable: " + who +
                               " snapshot_envelope_version=" + std::to_string(request.snapshot_envelope_version) +
                               " requires " + std::to_string(kMembershipSnapshotEnvelopeVersion));
  }
  return true;
}

}  // namespace bustub::replication
