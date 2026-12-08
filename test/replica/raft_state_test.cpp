#include <gtest/gtest.h>

#include "replication/raft_state.h"

namespace bustub::replication {
namespace {

// 新构造的 RaftState 必须是 term 0 的 follower，且没有投票/leader 记录。
TEST(RaftStateTest, DefaultsAreFollower) {
  RaftState state;
  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 0);
  EXPECT_EQ(state.VotedFor(), -1);
  EXPECT_EQ(state.LeaderId(), -1);
}

// 四个 Set/Get 配对必须原样往返。
TEST(RaftStateTest, SetAndGetRoundTrip) {
  RaftState state;
  state.SetRole(Role::LEADER);
  state.SetCurrentTerm(7);
  state.SetVotedFor(3);
  state.SetLeaderId(3);
  EXPECT_EQ(state.RoleValue(), Role::LEADER);
  EXPECT_EQ(state.CurrentTerm(), 7);
  EXPECT_EQ(state.VotedFor(), 3);
  EXPECT_EQ(state.LeaderId(), 3);

  // 可以再改回 candidate，并把 vote/leader 重置为哨兵值。
  state.SetRole(Role::CANDIDATE);
  state.SetCurrentTerm(8);
  state.SetVotedFor(-1);
  state.SetLeaderId(-1);
  EXPECT_EQ(state.RoleValue(), Role::CANDIDATE);
  EXPECT_EQ(state.CurrentTerm(), 8);
  EXPECT_EQ(state.VotedFor(), -1);
  EXPECT_EQ(state.LeaderId(), -1);
}

// 每个 setter 只改自己对应的字段，不串改其它状态。
TEST(RaftStateTest, SettersOnlyTouchTheirOwnField) {
  RaftState state;
  state.SetVotedFor(2);
  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 0);
  EXPECT_EQ(state.LeaderId(), -1);

  state.SetLeaderId(5);
  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 0);
  EXPECT_EQ(state.VotedFor(), 2);

  state.SetCurrentTerm(9);
  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.VotedFor(), 2);
  EXPECT_EQ(state.LeaderId(), 5);

  state.SetRole(Role::CANDIDATE);
  EXPECT_EQ(state.CurrentTerm(), 9);
  EXPECT_EQ(state.VotedFor(), 2);
  EXPECT_EQ(state.LeaderId(), 5);
}

// 收到更高 term：变 follower、清掉自己投的票、记录新 term 与 leader。
TEST(RaftStateTest, StepDownClearsVoteAndUpdatesTermAndLeader) {
  RaftState state;
  state.SetRole(Role::LEADER);
  state.SetCurrentTerm(3);
  state.SetVotedFor(1);
  state.SetLeaderId(1);

  state.StepDown(5, 2);

  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 5);
  EXPECT_EQ(state.VotedFor(), -1);
  EXPECT_EQ(state.LeaderId(), 2);
}

// candidate 投给自己后 StepDown，同样必须清票并降为 follower。
TEST(RaftStateTest, StepDownClearsCandidateSelfVote) {
  RaftState state;
  state.SetRole(Role::CANDIDATE);
  state.SetCurrentTerm(4);
  state.SetVotedFor(3);

  state.StepDown(6, 0);

  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 6);
  EXPECT_EQ(state.VotedFor(), -1);
  EXPECT_EQ(state.LeaderId(), 0);
}

// 连续 StepDown：每次都按最新入参更新 term/leader，vote 保持清空、角色保持 follower。
TEST(RaftStateTest, RepeatedStepDownAppliesLatestTermAndLeader) {
  RaftState state;
  state.SetRole(Role::LEADER);
  state.SetCurrentTerm(2);
  state.SetVotedFor(0);

  state.StepDown(4, 1);
  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 4);
  EXPECT_EQ(state.VotedFor(), -1);
  EXPECT_EQ(state.LeaderId(), 1);

  state.StepDown(7, 2);
  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 7);
  EXPECT_EQ(state.VotedFor(), -1);
  EXPECT_EQ(state.LeaderId(), 2);

  // 同参数重复调用不改变可观察状态。
  state.StepDown(7, 2);
  EXPECT_EQ(state.RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(state.CurrentTerm(), 7);
  EXPECT_EQ(state.VotedFor(), -1);
  EXPECT_EQ(state.LeaderId(), 2);
}

// 落盘快照的默认值与初始状态一致：{0, -1}。
TEST(RaftStateTest, SnapshotHardStateDefaults) {
  const RaftState state;
  const auto snapshot = state.SnapshotHardState();
  EXPECT_EQ(snapshot.current_term, 0);
  EXPECT_EQ(snapshot.voted_for, -1);
}

// 快照必须反映最新的 term/vote；返回值是拷贝，后续改动不会回写已取的快照。
TEST(RaftStateTest, SnapshotHardStateReflectsTermAndVote) {
  RaftState state;
  state.SetCurrentTerm(4);
  state.SetVotedFor(2);

  const auto snapshot = state.SnapshotHardState();
  EXPECT_EQ(snapshot.current_term, 4);
  EXPECT_EQ(snapshot.voted_for, 2);

  state.SetCurrentTerm(9);
  state.SetVotedFor(5);
  EXPECT_EQ(snapshot.current_term, 4);
  EXPECT_EQ(snapshot.voted_for, 2);
}

// 快照是 const 只读操作，不改内部状态；StepDown 清票后快照应随之更新。
TEST(RaftStateTest, SnapshotHardStateIsReadOnlyAndSeesStepDown) {
  RaftState state;
  state.SetRole(Role::LEADER);
  state.SetCurrentTerm(3);
  state.SetVotedFor(1);

  const auto before = state.SnapshotHardState();
  EXPECT_EQ(before.current_term, 3);
  EXPECT_EQ(before.voted_for, 1);
  // 取快照不得改变内部状态。
  EXPECT_EQ(state.RoleValue(), Role::LEADER);
  EXPECT_EQ(state.CurrentTerm(), 3);
  EXPECT_EQ(state.VotedFor(), 1);

  state.StepDown(7, 2);
  const auto after = state.SnapshotHardState();
  EXPECT_EQ(after.current_term, 7);
  EXPECT_EQ(after.voted_for, -1);
}

}  // namespace
}  // namespace bustub::replication
