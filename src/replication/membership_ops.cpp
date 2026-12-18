//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_ops.cpp
//
// Identification: src/replication/membership_ops.cpp
//
// M3 configuration builders for remove / replace (pure functions, no IO).
// Kept in a separate translation unit so membership.cpp stays within the
// readability file-size gate.
//===----------------------------------------------------------------------===//

#include "replication/membership.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace bustub::replication {

namespace {

auto SetError(std::string *error, const std::string &message) -> bool {
  if (error != nullptr) {
    *error = message;
  }
  return false;
}

auto Contains(const std::vector<int> &ids, int id) -> bool {
  return std::find(ids.begin(), ids.end(), id) != ids.end();
}

void RemoveId(std::vector<int> *ids, int id) { ids->erase(std::remove(ids->begin(), ids->end(), id), ids->end()); }

void InitChildConfig(const MembershipConfig &parent, int index, int term, MembershipConfig *child) {
  *child = parent;
  child->revision = parent.revision + 1;
  child->index = index;
  child->term = term;
  child->parent_revision = parent.revision;
  child->parent_index = parent.index;
}

}  // namespace

auto MakeRemoveConfig(const MembershipConfig &stable, const std::vector<int> &remove_ids, int index, int term,
                      MembershipConfig *next, std::string *error) -> bool {
  if (next == nullptr) {
    return SetError(error, "null config output");
  }
  const MembershipConfig parent = NormalizeMembershipConfig(stable);
  if (!ValidateMembershipConfig(parent, error)) {
    return false;
  }
  if (parent.joint) {
    return SetError(error, "parent config must be stable simple");
  }
  if (remove_ids.empty()) {
    return SetError(error, "empty_remove_ids");
  }
  std::vector<int> targets = remove_ids;
  std::sort(targets.begin(), targets.end());
  targets.erase(std::unique(targets.begin(), targets.end()), targets.end());
  bool removes_voter = false;
  for (const int id : targets) {
    if (id < 0) {
      return SetError(error, "invalid_remove_target");
    }
    const auto *member = parent.Find(id);
    if (member == nullptr) {
      return SetError(error, "unknown_replica");
    }
    if (member->role == MemberRole::kVoter) {
      removes_voter = true;
    }
  }
  MembershipConfig result;
  InitChildConfig(parent, index, term, &result);
  if (!removes_voter) {
    // Learner-only removal: simple configuration, voter set unchanged.
    result.members.erase(
        std::remove_if(result.members.begin(), result.members.end(),
                       [&targets](const MembershipMember &member) { return Contains(targets, member.id); }),
        result.members.end());
    result.joint = false;
    result.next_voters.clear();
    result.next_learners.clear();
    result = NormalizeMembershipConfig(std::move(result));
    if (!ValidateMembershipConfig(result, error) || !ValidateLearnerOnlyChange(parent, result, error)) {
      return false;
    }
    *next = std::move(result);
    return true;
  }
  const auto old_voters = parent.VoterIds();
  if (targets.size() >= old_voters.size() &&
      std::all_of(old_voters.begin(), old_voters.end(), [&targets](int id) { return Contains(targets, id); })) {
    return SetError(error, "last_voter");
  }
  // Voter removal (optionally together with learners) is one joint transition.
  result.joint = true;
  result.next_voters = old_voters;
  result.next_learners = parent.LearnerIds();
  for (const int id : targets) {
    RemoveId(&result.next_voters, id);
    RemoveId(&result.next_learners, id);
  }
  result = NormalizeMembershipConfig(std::move(result));
  if (!ValidateMembershipConfig(result, error) || !ValidateJointChange(parent, result, error)) {
    return false;
  }
  *next = std::move(result);
  return true;
}

auto MakeReplaceJointConfig(const MembershipConfig &stable, const std::vector<int> &old_ids,
                            const std::vector<int> &new_ids, int index, int term, MembershipConfig *joint,
                            std::string *error) -> bool {
  if (joint == nullptr) {
    return SetError(error, "null config output");
  }
  const MembershipConfig parent = NormalizeMembershipConfig(stable);
  if (!ValidateMembershipConfig(parent, error)) {
    return false;
  }
  if (parent.joint) {
    return SetError(error, "parent config must be stable simple");
  }
  if (old_ids.empty() || old_ids.size() != new_ids.size()) {
    return SetError(error, "invalid_replace_pairs");
  }
  for (std::size_t i = 0; i < old_ids.size(); ++i) {
    const int old_id = old_ids[i];
    const int new_id = new_ids[i];
    if (old_id < 0 || new_id < 0 || old_id == new_id) {
      return SetError(error, "invalid_replace_target");
    }
    if (std::find(old_ids.begin(), old_ids.begin() + static_cast<std::ptrdiff_t>(i), old_id) !=
        old_ids.begin() + static_cast<std::ptrdiff_t>(i)) {
      return SetError(error, "duplicate_replace_source");
    }
    if (std::find(new_ids.begin(), new_ids.begin() + static_cast<std::ptrdiff_t>(i), new_id) !=
        new_ids.begin() + static_cast<std::ptrdiff_t>(i)) {
      return SetError(error, "duplicate_replace_target");
    }
    const auto *old_member = parent.Find(old_id);
    if (old_member == nullptr || old_member->role != MemberRole::kVoter) {
      return SetError(error, "old_not_voter");
    }
    const auto *new_member = parent.Find(new_id);
    if (new_member == nullptr) {
      return SetError(error, "unknown_replica");
    }
    if (new_member->role != MemberRole::kLearner) {
      return SetError(error, "new_already_voter");
    }
  }
  MembershipConfig result;
  InitChildConfig(parent, index, term, &result);
  result.joint = true;
  result.next_voters = parent.VoterIds();
  result.next_learners = parent.LearnerIds();
  for (std::size_t i = 0; i < old_ids.size(); ++i) {
    RemoveId(&result.next_voters, old_ids[i]);
    result.next_voters.push_back(new_ids[i]);
    RemoveId(&result.next_learners, new_ids[i]);
  }
  result = NormalizeMembershipConfig(std::move(result));
  if (!ValidateMembershipConfig(result, error) || !ValidateJointChange(parent, result, error)) {
    return false;
  }
  *joint = std::move(result);
  return true;
}

}  // namespace bustub::replication
