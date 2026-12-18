//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership.cpp
//
// Identification: src/replication/membership.cpp
//
// M1 membership configuration codec + validation. Pure functions (no IO, no lock).
//===----------------------------------------------------------------------===//

#include "replication/membership.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "replication/crc32.h"

namespace bustub::replication {

namespace {

auto SetError(std::string *error, const std::string &message) -> bool {
  if (error != nullptr) {
    *error = message;
  }
  return false;
}

/** Little-endian writer for the canonical config bytes. */
class ConfigWriter {
 public:
  void PutU8(std::uint8_t value) { out_.push_back(static_cast<char>(value)); }
  void PutU16(std::uint16_t value) {
    PutU8(static_cast<std::uint8_t>(value & 0xFFU));
    PutU8(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
  }
  void PutU32(std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      PutU8(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void PutI32(int value) { PutU32(static_cast<std::uint32_t>(value)); }
  void PutBytes(const std::string &bytes) { out_.append(bytes); }
  auto Data() const -> const std::string & { return out_; }

 private:
  std::string out_;
};

/** Bounds-checked little-endian reader; every failure leaves the output untouched. */
class ConfigReader {
 public:
  explicit ConfigReader(const std::string &bytes) : bytes_(bytes) {}

  auto GetU8(std::uint8_t *value) -> bool {
    if (offset_ + 1 > bytes_.size()) {
      return false;
    }
    *value = static_cast<std::uint8_t>(bytes_[offset_++]);
    return true;
  }
  auto GetU16(std::uint16_t *value) -> bool {
    std::uint8_t low = 0;
    std::uint8_t high = 0;
    if (!GetU8(&low) || !GetU8(&high)) {
      return false;
    }
    *value = static_cast<std::uint16_t>(low | (static_cast<std::uint16_t>(high) << 8U));
    return true;
  }
  auto GetU32(std::uint32_t *value) -> bool {
    std::uint32_t result = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      std::uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<std::uint32_t>(byte) << shift;
    }
    *value = result;
    return true;
  }
  auto GetI32(int *value) -> bool {
    std::uint32_t raw = 0;
    if (!GetU32(&raw)) {
      return false;
    }
    *value = static_cast<int>(static_cast<std::int32_t>(raw));
    return true;
  }
  auto TakeString(std::size_t length, std::string *out) -> bool {
    if (offset_ + length > bytes_.size()) {
      return false;
    }
    out->assign(bytes_, offset_, length);
    offset_ += length;
    return true;
  }
  auto Remaining() const -> std::size_t { return bytes_.size() - offset_; }

 private:
  const std::string &bytes_;
  std::size_t offset_{0};
};

auto EncodeMember(const MembershipMember &member, ConfigWriter *writer) -> bool {
  if (member.id < 0 || member.endpoint.host.empty() || member.endpoint.host.size() > kMembershipMaxHostBytes ||
      member.endpoint.port <= 0 || member.endpoint.port > 65535) {
    return false;
  }
  const auto role = static_cast<std::uint8_t>(member.role);
  if (role > static_cast<std::uint8_t>(MemberRole::kLearner)) {
    return false;
  }
  writer->PutI32(member.id);
  writer->PutU8(role);
  writer->PutU8(0);
  writer->PutU16(static_cast<std::uint16_t>(member.endpoint.host.size()));
  writer->PutBytes(member.endpoint.host);
  writer->PutI32(member.endpoint.port);
  return true;
}

auto DecodeMember(ConfigReader *reader, MembershipMember *member) -> bool {
  int id = -1;
  std::uint8_t role = 0;
  std::uint8_t reserved = 0;
  std::uint16_t host_length = 0;
  std::string host;
  int port = 0;
  if (!reader->GetI32(&id) || !reader->GetU8(&role) || !reader->GetU8(&reserved) || !reader->GetU16(&host_length)) {
    return false;
  }
  if (reserved != 0 || host_length == 0 || host_length > kMembershipMaxHostBytes ||
      !reader->TakeString(host_length, &host) || !reader->GetI32(&port)) {
    return false;
  }
  if (role > static_cast<std::uint8_t>(MemberRole::kLearner)) {
    return false;
  }
  member->id = id;
  member->role = static_cast<MemberRole>(role);
  member->endpoint.host = std::move(host);
  member->endpoint.port = port;
  return true;
}

auto ValidateMember(const MembershipMember &member, std::string *error) -> bool {
  if (member.id < 0) {
    return SetError(error, "member id must be >= 0");
  }
  const auto role = static_cast<std::uint8_t>(member.role);
  if (role > static_cast<std::uint8_t>(MemberRole::kLearner)) {
    return SetError(error, "invalid member role");
  }
  if (member.endpoint.host.empty() || member.endpoint.host.size() > kMembershipMaxHostBytes) {
    return SetError(error, "member endpoint host is empty or too long");
  }
  if (member.endpoint.port <= 0 || member.endpoint.port > 65535) {
    return SetError(error, "member endpoint port is out of range");
  }
  return true;
}

auto ValidateMembers(const MembershipConfig &config, int *voter_count, std::string *error) -> bool {
  int previous_id = -1;
  int voters = 0;
  for (const auto &member : config.members) {
    if (!ValidateMember(member, error)) {
      return false;
    }
    if (member.id <= previous_id) {
      return SetError(error, "members must be sorted by strictly ascending id");
    }
    previous_id = member.id;
    if (member.role == MemberRole::kVoter) {
      voters++;
    }
  }
  if (voters == 0) {
    return SetError(error, "configuration must contain at least one voter");
  }
  *voter_count = voters;
  return true;
}

auto ValidateHeader(const MembershipConfig &config, std::string *error) -> bool {
  if (config.revision < 1) {
    return SetError(error, "config revision must be >= 1");
  }
  if (config.index < 0 || config.parent_index < 0 || config.term < 0 || config.parent_revision < 0) {
    return SetError(error, "config index/term/parent fields must be non-negative");
  }
  if (config.parent_revision >= config.revision) {
    return SetError(error, "parent_revision must be smaller than revision");
  }
  if (config.index == 0) {
    if (config.revision != 1 || config.term != 0 || config.parent_index != 0 || config.parent_revision != 0) {
      return SetError(error, "bootstrap config must be revision=1 index=0 term=0 parent=0/0");
    }
    return true;
  }
  if (config.parent_index >= config.index) {
    return SetError(error, "parent_index must be smaller than index");
  }
  if (config.parent_index == 0 && config.parent_revision < 1) {
    return SetError(error, "config with parent_index=0 must reference a bootstrap parent");
  }
  return true;
}

auto SameIds(const std::vector<int> &lhs, const std::vector<int> &rhs) -> bool { return lhs == rhs; }

}  // namespace

auto MembershipConfig::Find(int id) const -> const MembershipMember * {
  for (const auto &member : members) {
    if (member.id == id) {
      return &member;
    }
  }
  return nullptr;
}

auto MembershipConfig::IsVoter(int id) const -> bool {
  const auto *member = Find(id);
  if (member == nullptr) {
    return false;
  }
  if (!joint) {
    return member->role == MemberRole::kVoter;
  }
  if (member->role == MemberRole::kVoter) {
    return true;
  }
  return std::find(next_voters.begin(), next_voters.end(), id) != next_voters.end();
}

auto MembershipConfig::IsLearner(int id) const -> bool { return IsMember(id) && !IsVoter(id); }

auto MembershipConfig::IsMember(int id) const -> bool { return Find(id) != nullptr; }

auto MembershipConfig::VoterIds() const -> std::vector<int> {
  std::vector<int> ids;
  for (const auto &member : members) {
    if (member.role == MemberRole::kVoter) {
      ids.push_back(member.id);
    }
  }
  if (joint) {
    ids.insert(ids.end(), next_voters.begin(), next_voters.end());
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  }
  return ids;
}

auto MembershipConfig::OldVoterIds() const -> std::vector<int> {
  std::vector<int> ids;
  for (const auto &member : members) {
    if (member.role == MemberRole::kVoter) {
      ids.push_back(member.id);
    }
  }
  return ids;
}

auto MembershipConfig::LearnerIds() const -> std::vector<int> {
  std::vector<int> ids;
  for (const auto &member : members) {
    if (member.role == MemberRole::kLearner && !IsVoter(member.id)) {
      ids.push_back(member.id);
    }
  }
  return ids;
}

auto MembershipConfig::OldLearnerIds() const -> std::vector<int> {
  std::vector<int> ids;
  for (const auto &member : members) {
    if (member.role == MemberRole::kLearner) {
      ids.push_back(member.id);
    }
  }
  return ids;
}

auto MembershipConfig::NewVoterIds() const -> std::vector<int> {
  if (!joint) {
    return OldVoterIds();
  }
  return next_voters;
}

auto MembershipConfig::NewLearnerIds() const -> std::vector<int> {
  if (!joint) {
    std::vector<int> ids;
    for (const auto &member : members) {
      if (member.role == MemberRole::kLearner) {
        ids.push_back(member.id);
      }
    }
    return ids;
  }
  return next_learners;
}

auto MembershipConfig::ReplicaIds() const -> std::vector<int> {
  std::vector<int> ids;
  ids.reserve(members.size());
  for (const auto &member : members) {
    ids.push_back(member.id);
  }
  return ids;
}

auto MembershipConfig::VoterCount() const -> int { return static_cast<int>(VoterIds().size()); }

auto NormalizeMembershipConfig(MembershipConfig config) -> MembershipConfig {
  std::sort(config.members.begin(), config.members.end(),
            [](const MembershipMember &lhs, const MembershipMember &rhs) { return lhs.id < rhs.id; });
  std::sort(config.next_voters.begin(), config.next_voters.end());
  config.next_voters.erase(std::unique(config.next_voters.begin(), config.next_voters.end()), config.next_voters.end());
  std::sort(config.next_learners.begin(), config.next_learners.end());
  config.next_learners.erase(std::unique(config.next_learners.begin(), config.next_learners.end()),
                             config.next_learners.end());
  return config;
}

auto IsMembershipEntryPayload(const std::string &payload) -> bool {
  return payload.size() >= kMembershipEntryPrefix.size() &&
         payload.compare(0, kMembershipEntryPrefix.size(), kMembershipEntryPrefix.data(),
                         kMembershipEntryPrefix.size()) == 0;
}

auto ValidateMembershipConfig(const MembershipConfig &config, std::string *error) -> bool {
  if (!ValidateHeader(config, error)) {
    return false;
  }
  int voter_count = 0;
  if (!ValidateMembers(config, &voter_count, error)) {
    return false;
  }
  if (!config.joint) {
    if (!config.next_voters.empty() || !config.next_learners.empty()) {
      return SetError(error, "next core must be empty for a non-joint config");
    }
    return true;
  }
  if (config.next_voters.empty()) {
    return SetError(error, "joint config requires at least one new voter");
  }
  const auto validate_set = [&](const std::vector<int> &ids, const char *label) -> bool {
    int previous = -1;
    for (const int id : ids) {
      if (id <= previous) {
        return SetError(error, std::string(label) + " must be sorted by strictly ascending id");
      }
      if (config.Find(id) == nullptr) {
        return SetError(error, std::string(label) + " contains an id not present in members");
      }
      previous = id;
    }
    return true;
  };
  if (!validate_set(config.next_voters, "next_voters") || !validate_set(config.next_learners, "next_learners")) {
    return false;
  }
  for (const int id : config.next_voters) {
    if (std::find(config.next_learners.begin(), config.next_learners.end(), id) != config.next_learners.end()) {
      return SetError(error, "next_voters and next_learners must be disjoint");
    }
  }
  // M2/M3 joint invariants:
  //   - a voter is never demoted to learner (old voter in next_learners);
  //   - old voters may leave the new core (remove/replace); old learners may be
  //     promoted, stay learners or be removed;
  //   - an id in the new core must exist in the old core (`members`), so any new
  //     voter necessarily comes from an old learner (VoterIds/disjoint checks);
  //   - retained ids keep their old endpoints (ids resolve to members).
  for (const auto &member : config.members) {
    const bool in_new_voters =
        std::find(config.next_voters.begin(), config.next_voters.end(), member.id) != config.next_voters.end();
    const bool in_new_learners =
        std::find(config.next_learners.begin(), config.next_learners.end(), member.id) != config.next_learners.end();
    if (member.role == MemberRole::kVoter && in_new_learners) {
      return SetError(error, "joint config cannot demote a voter to learner");
    }
    if (member.role == MemberRole::kLearner && in_new_voters && in_new_learners) {
      return SetError(error, "new core sides must be disjoint");
    }
  }
  return true;
}

auto ValidateLearnerOnlyChange(const MembershipConfig &parent, const MembershipConfig &next, std::string *error)
    -> bool {
  if (!ValidateMembershipConfig(parent, error) || !ValidateMembershipConfig(next, error)) {
    return false;
  }
  if (parent.joint || next.joint) {
    return SetError(error, "learner-only change requires simple configurations");
  }
  if (next.revision != parent.revision + 1) {
    return SetError(error, "config revision must increment by exactly one");
  }
  if (next.parent_revision != parent.revision || next.parent_index != parent.index) {
    return SetError(error, "config parent does not match the previous config");
  }
  if (next.index <= parent.index) {
    return SetError(error, "config index must advance past the parent index");
  }
  if (next.term < parent.term) {
    return SetError(error, "config term must not regress");
  }
  if (!SameIds(next.VoterIds(), parent.VoterIds())) {
    return SetError(error, "learner-only change must keep the voter set unchanged");
  }
  int added_learners = 0;
  int removed_learners = 0;
  for (const auto &member : next.members) {
    const auto *previous = parent.Find(member.id);
    if (previous == nullptr) {
      if (member.role != MemberRole::kLearner) {
        return SetError(error, "learner-only change may only add learners");
      }
      added_learners++;
      continue;
    }
    if (!(member == *previous)) {
      return SetError(error, "learner-only change cannot modify an existing member");
    }
  }
  for (const auto &member : parent.members) {
    if (member.role != MemberRole::kLearner) {
      continue;
    }
    if (next.Find(member.id) == nullptr) {
      removed_learners++;
    }
  }
  if (added_learners + removed_learners == 0) {
    return SetError(error, "learner-only change must add or remove at least one learner");
  }
  return true;
}

namespace {

auto ValidateTransitionHeader(const MembershipConfig &parent, const MembershipConfig &next, std::string *error)
    -> bool {
  if (next.revision != parent.revision + 1) {
    return SetError(error, "config revision must increment by exactly one");
  }
  if (next.parent_revision != parent.revision || next.parent_index != parent.index) {
    return SetError(error, "config parent does not match the previous config");
  }
  if (next.index <= parent.index) {
    return SetError(error, "config index must advance past the parent index");
  }
  if (next.term < parent.term) {
    return SetError(error, "config term must not regress");
  }
  return true;
}

}  // namespace

auto ValidateJointChange(const MembershipConfig &parent, const MembershipConfig &joint, std::string *error) -> bool {
  if (!ValidateMembershipConfig(parent, error) || !ValidateMembershipConfig(joint, error)) {
    return false;
  }
  if (parent.joint) {
    return SetError(error, "joint config can only follow a stable simple config");
  }
  if (!joint.joint) {
    return SetError(error, "target config must be a joint config");
  }
  if (!ValidateTransitionHeader(parent, joint, error)) {
    return false;
  }
  if (!(joint.members == parent.members)) {
    return SetError(error, "joint old core must equal the parent configuration");
  }
  if (!(joint.OldVoterIds() == parent.VoterIds())) {
    return SetError(error, "joint old voters must equal the parent voters");
  }
  if (joint.NewVoterIds().empty()) {
    return SetError(error, "joint config requires at least one new voter");
  }
  // The new core must be derivable from the old core: retained old voters stay
  // voters, newly added voters were old learners, new learners were old learners
  // (voter -> learner demotion is rejected by ValidateMembershipConfig).
  const auto old_voters = parent.VoterIds();
  const auto old_learners = parent.LearnerIds();
  for (const int id : joint.next_voters) {
    if (std::find(old_voters.begin(), old_voters.end(), id) == old_voters.end() &&
        std::find(old_learners.begin(), old_learners.end(), id) == old_learners.end()) {
      return SetError(error, "joint new voter must be an old voter or old learner");
    }
  }
  for (const int id : joint.next_learners) {
    if (std::find(old_learners.begin(), old_learners.end(), id) == old_learners.end()) {
      return SetError(error, "joint new learner must be an old learner");
    }
  }
  if (joint.OldVoterIds() == joint.next_voters && joint.OldLearnerIds() == joint.next_learners) {
    return SetError(error, "joint change must change voters or learners");
  }
  return true;
}

auto ValidateJointNewChange(const MembershipConfig &joint, const MembershipConfig &next, std::string *error) -> bool {
  if (!ValidateMembershipConfig(joint, error) || !ValidateMembershipConfig(next, error)) {
    return false;
  }
  if (!joint.joint) {
    return SetError(error, "C_new must follow a joint config");
  }
  if (next.joint) {
    return SetError(error, "C_new must be a simple config");
  }
  if (!ValidateTransitionHeader(joint, next, error)) {
    return false;
  }
  if (!(next.VoterIds() == joint.NewVoterIds())) {
    return SetError(error, "C_new voters must equal the joint new voters");
  }
  if (!(next.LearnerIds() == joint.NewLearnerIds())) {
    return SetError(error, "C_new learners must equal the joint new learners");
  }
  const std::size_t expected_members = joint.next_voters.size() + joint.next_learners.size();
  if (next.members.size() != expected_members) {
    return SetError(error, "C_new must contain exactly the joint new core");
  }
  for (const auto &member : next.members) {
    const auto *old_member = joint.Find(member.id);
    if (old_member == nullptr) {
      return SetError(error, "C_new cannot introduce a member absent from the joint config");
    }
    if (!(old_member->endpoint == member.endpoint)) {
      return SetError(error, "C_new must retain member endpoints from the joint config");
    }
    const MemberRole expected_role =
        std::find(joint.next_voters.begin(), joint.next_voters.end(), member.id) != joint.next_voters.end()
            ? MemberRole::kVoter
            : MemberRole::kLearner;
    if (member.role != expected_role) {
      return SetError(error, "C_new member role does not match the joint new core");
    }
  }
  return true;
}

auto MakeJointConfig(const MembershipConfig &stable, const std::vector<int> &promote_ids, int index, int term,
                     MembershipConfig *joint, std::string *error) -> bool {
  if (joint == nullptr) {
    return SetError(error, "null joint output");
  }
  const MembershipConfig parent = NormalizeMembershipConfig(stable);
  if (!ValidateMembershipConfig(parent, error)) {
    return false;
  }
  if (parent.joint) {
    return SetError(error, "parent config must be stable simple");
  }
  if (promote_ids.empty()) {
    return SetError(error, "empty_promote_ids");
  }
  std::vector<int> added;
  for (const int id : promote_ids) {
    if (id < 0) {
      return SetError(error, "invalid_promote_target");
    }
    const auto *member = parent.Find(id);
    if (member == nullptr) {
      return SetError(error, "unknown_replica");
    }
    if (member->role == MemberRole::kLearner) {
      added.push_back(id);
    }
  }
  std::sort(added.begin(), added.end());
  added.erase(std::unique(added.begin(), added.end()), added.end());
  if (added.empty()) {
    return SetError(error, "no_learners_to_promote");
  }
  MembershipConfig result = parent;
  result.revision = parent.revision + 1;
  result.index = index;
  result.term = term;
  result.parent_revision = parent.revision;
  result.parent_index = parent.index;
  result.joint = true;
  result.next_voters = parent.VoterIds();
  result.next_voters.insert(result.next_voters.end(), added.begin(), added.end());
  result = NormalizeMembershipConfig(std::move(result));
  result.next_learners.clear();
  for (const int id : parent.LearnerIds()) {
    if (std::find(result.next_voters.begin(), result.next_voters.end(), id) == result.next_voters.end()) {
      result.next_learners.push_back(id);
    }
  }
  result = NormalizeMembershipConfig(std::move(result));
  if (!ValidateMembershipConfig(result, error) || !ValidateJointChange(parent, result, error)) {
    return false;
  }
  *joint = std::move(result);
  return true;
}

auto MakeNewConfigFromJoint(const MembershipConfig &joint, int index, int term, MembershipConfig *next,
                            std::string *error) -> bool {
  if (next == nullptr) {
    return SetError(error, "null config output");
  }
  if (!ValidateMembershipConfig(joint, error)) {
    return false;
  }
  if (!joint.joint) {
    return SetError(error, "parent config must be joint");
  }
  MembershipConfig result;
  result.revision = joint.revision + 1;
  result.index = index;
  result.term = term;
  result.parent_revision = joint.revision;
  result.parent_index = joint.index;
  for (const auto &member : joint.members) {
    const bool voter =
        std::find(joint.next_voters.begin(), joint.next_voters.end(), member.id) != joint.next_voters.end();
    const bool learner =
        std::find(joint.next_learners.begin(), joint.next_learners.end(), member.id) != joint.next_learners.end();
    if (!voter && !learner) {
      continue;
    }
    MembershipMember updated = member;
    updated.role = voter ? MemberRole::kVoter : MemberRole::kLearner;
    result.members.push_back(std::move(updated));
  }
  result = NormalizeMembershipConfig(std::move(result));
  if (!ValidateMembershipConfig(result, error) || !ValidateJointNewChange(joint, result, error)) {
    return false;
  }
  *next = std::move(result);
  return true;
}

auto EncodeMembershipConfig(const MembershipConfig &config) -> std::string {
  const auto normalized = NormalizeMembershipConfig(config);
  // Simple configs keep the M1 version-1 layout byte-for-byte; joint configs use
  // version 2 which appends the new-core learner list after next_voters.
  const bool version2 = normalized.joint || !normalized.next_learners.empty();
  const std::uint16_t version = version2 ? kMembershipConfigVersionJoint : kMembershipConfigVersionSimple;
  ConfigWriter writer;
  for (const char c : std::string(kMembershipConfigMagic, 4)) {
    writer.PutU8(static_cast<std::uint8_t>(c));
  }
  writer.PutU16(version);
  writer.PutU16(normalized.joint ? kMembershipFlagJoint : 0);
  writer.PutI32(normalized.revision);
  writer.PutI32(normalized.index);
  writer.PutI32(normalized.term);
  writer.PutI32(normalized.parent_revision);
  writer.PutI32(normalized.parent_index);
  writer.PutU32(static_cast<std::uint32_t>(normalized.members.size()));
  for (const auto &member : normalized.members) {
    (void)EncodeMember(member, &writer);
  }
  writer.PutU32(static_cast<std::uint32_t>(normalized.next_voters.size()));
  for (const int id : normalized.next_voters) {
    writer.PutI32(id);
  }
  if (version2) {
    writer.PutU32(static_cast<std::uint32_t>(normalized.next_learners.size()));
    for (const int id : normalized.next_learners) {
      writer.PutI32(id);
    }
  }
  const std::string &body = writer.Data();
  const auto crc = Crc32(body.data(), body.size());
  writer.PutU32(crc);
  return writer.Data();
}

auto DecodeMembershipConfig(const std::string &bytes, MembershipConfig *config, std::string *error) -> bool {
  constexpr std::size_t kFixedHeader = 4 + 2 + 2 + 5 * 4 + 4;
  if (config == nullptr) {
    return SetError(error, "null config output");
  }
  if (bytes.size() < kFixedHeader + 4) {
    return SetError(error, "config bytes too short");
  }
  ConfigReader reader{bytes};
  std::string magic;
  std::uint16_t version = 0;
  std::uint16_t flags = 0;
  MembershipConfig parsed;
  std::uint32_t member_count = 0;
  std::uint32_t next_count = 0;
  if (!reader.TakeString(4, &magic) || magic != std::string(kMembershipConfigMagic, 4)) {
    return SetError(error, "bad config magic");
  }
  if (!reader.GetU16(&version) ||
      (version != kMembershipConfigVersionSimple && version != kMembershipConfigVersionJoint)) {
    return SetError(error, "unsupported config codec version");
  }
  if (!reader.GetU16(&flags) || (flags & static_cast<std::uint16_t>(~kMembershipFlagJoint)) != 0) {
    return SetError(error, "unknown config flags");
  }
  parsed.joint = (flags & kMembershipFlagJoint) != 0;
  if (parsed.joint && version < kMembershipConfigVersionJoint) {
    return SetError(error, "joint config requires codec version 2");
  }
  if (!reader.GetI32(&parsed.revision) || !reader.GetI32(&parsed.index) || !reader.GetI32(&parsed.term) ||
      !reader.GetI32(&parsed.parent_revision) || !reader.GetI32(&parsed.parent_index) ||
      !reader.GetU32(&member_count)) {
    return SetError(error, "truncated config header");
  }
  if (member_count == 0 || member_count > kMembershipMaxMembers) {
    return SetError(error, "invalid config member count");
  }
  for (std::uint32_t i = 0; i < member_count; i++) {
    MembershipMember member;
    if (!DecodeMember(&reader, &member)) {
      return SetError(error, "truncated or invalid config member");
    }
    parsed.members.push_back(std::move(member));
  }
  if (!reader.GetU32(&next_count) || next_count > kMembershipMaxMembers) {
    return SetError(error, "invalid next_voters count");
  }
  for (std::uint32_t i = 0; i < next_count; i++) {
    int id = -1;
    if (!reader.GetI32(&id)) {
      return SetError(error, "truncated next_voters");
    }
    parsed.next_voters.push_back(id);
  }
  if (version >= kMembershipConfigVersionJoint) {
    std::uint32_t next_learner_count = 0;
    if (!reader.GetU32(&next_learner_count) || next_learner_count > kMembershipMaxMembers) {
      return SetError(error, "invalid next_learners count");
    }
    for (std::uint32_t i = 0; i < next_learner_count; i++) {
      int id = -1;
      if (!reader.GetI32(&id)) {
        return SetError(error, "truncated next_learners");
      }
      parsed.next_learners.push_back(id);
    }
  }
  if (reader.Remaining() != 4) {
    return SetError(error, "config has trailing bytes or missing crc");
  }
  std::uint32_t stored_crc = 0;
  if (!reader.GetU32(&stored_crc)) {
    return SetError(error, "missing config crc");
  }
  const auto actual_crc = Crc32(bytes.data(), bytes.size() - 4);
  if (stored_crc != actual_crc) {
    return SetError(error, "config crc mismatch");
  }
  if (!ValidateMembershipConfig(parsed, error)) {
    return false;
  }
  *config = std::move(parsed);
  return true;
}

auto EncodeMembershipEntry(const MembershipConfig &config) -> std::string {
  std::string payload(kMembershipEntryPrefix);
  payload += EncodeMembershipConfig(config);
  return payload;
}

auto DecodeMembershipEntry(const std::string &payload, MembershipConfig *config, std::string *error) -> bool {
  if (!IsMembershipEntryPayload(payload)) {
    return SetError(error, "payload has no membership prefix");
  }
  return DecodeMembershipConfig(payload.substr(kMembershipEntryPrefix.size()), config, error);
}

auto AdvanceMembershipConfig(const MembershipConfig &current, const MembershipConfig &candidate, int entry_index,
                             int entry_term, MembershipConfig *next, std::string *error) -> bool {
  if (candidate.index != entry_index || candidate.term != entry_term) {
    return SetError(error, "config index/term does not match its log entry");
  }
  if (!ValidateMembershipConfig(candidate, error)) {
    return false;
  }
  if (current.Empty()) {
    if (candidate.parent_index != 0) {
      return SetError(error, "first config adopted by a joining node must have parent_index=0");
    }
    *next = candidate;
    return true;
  }
  if (candidate.joint) {
    if (!ValidateJointChange(current, candidate, error)) {
      return false;
    }
  } else if (current.joint) {
    if (!ValidateJointNewChange(current, candidate, error)) {
      return false;
    }
  } else if (!ValidateLearnerOnlyChange(current, candidate, error)) {
    return false;
  }
  *next = candidate;
  return true;
}

auto FormatEndpoint(const ReplicaEndpoint &endpoint) -> std::string {
  return endpoint.host + ":" + std::to_string(endpoint.port);
}

auto ParseHostPort(const std::string &text, std::string *host, int *port) -> bool {
  const auto colon = text.rfind(':');
  if (colon == std::string::npos || colon == 0 || colon + 1 >= text.size()) {
    return false;
  }
  const std::string port_text = text.substr(colon + 1);
  for (const char c : port_text) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  const int parsed_port = std::atoi(port_text.c_str());
  if (parsed_port <= 0 || parsed_port > 65535) {
    return false;
  }
  if (host != nullptr) {
    *host = text.substr(0, colon);
  }
  if (port != nullptr) {
    *port = parsed_port;
  }
  return true;
}

auto FormatMembershipConfig(const MembershipConfig &config) -> std::string {
  const auto format_ids = [&config](const std::vector<int> &ids) -> std::string {
    std::string out;
    bool first = true;
    for (const int id : ids) {
      const auto *member = config.Find(id);
      if (member == nullptr) {
        continue;
      }
      out += (first ? "" : ",") + std::to_string(id) + "@" + FormatEndpoint(member->endpoint);
      first = false;
    }
    return out;
  };
  std::string out = "revision=" + std::to_string(config.revision) + " index=" + std::to_string(config.index) +
                    " term=" + std::to_string(config.term) + " parent=" + std::to_string(config.parent_revision) + "/" +
                    std::to_string(config.parent_index) + " voters=" + format_ids(config.OldVoterIds()) +
                    " learners=" + format_ids(config.OldLearnerIds());
  if (!config.joint) {
    out += " phase=simple";
    return out;
  }
  out += " phase=joint";
  out += " old_voters=" + format_ids(config.OldVoterIds());
  out += " old_learners=" + format_ids(config.OldLearnerIds());
  out += " new_voters=" + format_ids(config.NewVoterIds());
  out += " new_learners=" + format_ids(config.NewLearnerIds());
  out += " current_voters=" + format_ids(config.VoterIds());
  out += " current_learners=" + format_ids(config.LearnerIds());
  return out;
}

auto MajorityIndexForVoters(const std::vector<int> &voter_ids, int self_id, int self_last_index,
                            const std::vector<int> &match_index) -> int {
  if (voter_ids.empty()) {
    return 0;
  }
  std::vector<int> matches;
  matches.reserve(voter_ids.size());
  for (const int id : voter_ids) {
    if (id == self_id) {
      matches.push_back(self_last_index);
    } else if (id >= 0 && static_cast<std::size_t>(id) < match_index.size()) {
      matches.push_back(match_index[static_cast<std::size_t>(id)]);
    } else {
      matches.push_back(0);
    }
  }
  std::sort(matches.begin(), matches.end(), std::greater<>());
  return matches[matches.size() / 2];
}

auto QuorumCandidateIndex(const MembershipConfig &config, int self_id, int self_last_index,
                          const std::vector<int> &match_index) -> int {
  if (!config.joint) {
    return MajorityIndexForVoters(config.VoterIds(), self_id, self_last_index, match_index);
  }
  const int old_candidate = MajorityIndexForVoters(config.OldVoterIds(), self_id, self_last_index, match_index);
  const int new_candidate = MajorityIndexForVoters(config.NewVoterIds(), self_id, self_last_index, match_index);
  return std::min(old_candidate, new_candidate);
}

auto HasVoterMajority(const MembershipConfig &config, const std::vector<int> &acked_ids) -> bool {
  const auto contains = [&acked_ids](int id) {
    return std::find(acked_ids.begin(), acked_ids.end(), id) != acked_ids.end();
  };
  const auto majority = [&contains](const std::vector<int> &voter_ids) -> bool {
    if (voter_ids.empty()) {
      return false;
    }
    int granted = 0;
    for (const int id : voter_ids) {
      if (contains(id)) {
        granted++;
      }
    }
    return granted >= static_cast<int>(voter_ids.size()) / 2 + 1;
  };
  if (config.joint) {
    return majority(config.OldVoterIds()) && majority(config.NewVoterIds());
  }
  return majority(config.VoterIds());
}

}  // namespace bustub::replication
