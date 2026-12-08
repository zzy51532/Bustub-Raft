//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_node_test.cpp
//
// Identification: test/replica/raft_node_test.cpp
//
// RaftNode S2 骨架的单测：覆盖三个纯函数 + 最小装配语义。
// 纯函数不依赖 ReplicaServer / 网络 / 线程，所以输入可以完全确定性地构造。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "replication/log_store.h"
#include "replication/raft_node.h"
#include "replication/wal_entry.h"

namespace bustub::replication {

namespace {

/** 造一条日志条目：纯函数只看 term / index，payload 不影响结果。 */
auto MakeEntry(int term, int index) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.index = index;
  entry.lsn = index;
  entry.payload = "p" + std::to_string(index);
  return entry;
}

/** 按 terms 造一个从 1 开始、未压缩的完整日志。terms[i] 对应逻辑下标 i+1。 */
auto MakeLog(const std::vector<int> &terms) -> LogStore {
  LogStore log;
  std::vector<WalEntry> entries;
  entries.reserve(terms.size());
  for (std::size_t i = 0; i < terms.size(); ++i) {
    entries.push_back(MakeEntry(terms[i], static_cast<int>(i) + 1));
  }
  log.ResetToFull(std::move(entries));
  return log;
}

auto MakeProgress(int commit_index, bool current_term_committed) -> CommitAdvance {
  CommitAdvance progress;
  progress.commit_index = commit_index;
  progress.current_term_committed = current_term_committed;
  return progress;
}

/** deadline 相对 now 的毫秒数（纯函数返回 time_point，测试只关心区间）。 */
auto DeadlineMs(std::chrono::steady_clock::time_point now, std::chrono::steady_clock::time_point deadline) -> long {
  return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

}  // namespace

//===----------------------------------------------------------------------===//
// MajorityIndex：多数派已复制到的最大下标
//===----------------------------------------------------------------------===//

// n == 0（没有 peer）：自己就是多数派 → 直接用本地 LastIndex。
TEST(RaftNodeTest, MajorityIndexWithEmptyPeersReturnsSelfLastIndex) {
  EXPECT_EQ(RaftNode::MajorityIndex(0, 42, {}), 42);
  EXPECT_EQ(RaftNode::MajorityIndex(3, 0, {}), 0);
}

// n == 1（单节点集群）：结果只取决于自己的 LastIndex，不受 match 槽位占位值影响。
TEST(RaftNodeTest, MajorityIndexSingleNodeReturnsSelfLastIndex) {
  EXPECT_EQ(RaftNode::MajorityIndex(0, 5, {0}), 5);
  EXPECT_EQ(RaftNode::MajorityIndex(0, 5, {99}), 5) << "自身进度以 self_last_index 为准，不用 match 里的值";
}

// n == 3、match 递减：降序第 1 个（0-based 下标 1）就是多数派可提交点。
TEST(RaftNodeTest, MajorityIndexThreeNodesPicksMedian) {
  EXPECT_EQ(RaftNode::MajorityIndex(0, 5, {5, 3, 1}), 3);
}

// n == 5、match 乱序：先排序再取中位，不能按下标顺序取。
TEST(RaftNodeTest, MajorityIndexHandlesUnsortedMatches) {
  // node 0：matches = [self=4, 9, 1, 7, 6] → 降序 [9,7,6,4,1] → 中位 6。
  EXPECT_EQ(RaftNode::MajorityIndex(0, 4, {0, 9, 1, 7, 6}), 6);
  // node 2：matches = [3, 1, self=8, 7, 2] → 降序 [8,7,3,2,1] → 中位 3。
  EXPECT_EQ(RaftNode::MajorityIndex(2, 8, {3, 1, 0, 7, 2}), 3);
}

// 自身下标来自 self_last_index，不能读 match_index[node_id]（该槽位不维护自身）。
TEST(RaftNodeTest, MajorityIndexUsesSelfLastIndexInsteadOfMatchSlot) {
  // matches = [self=7, 4, 2] → 降序 [7,4,2] → 中位 4；若误用 match[0]=0 会得到 2。
  EXPECT_EQ(RaftNode::MajorityIndex(0, 7, {0, 4, 2}), 4);
}

// n == 5：降序 0-based 下标 2（第 3 大）是多数派（3/5）位置。
TEST(RaftNodeTest, MajorityIndexFiveNodesUsesMiddleElement) {
  EXPECT_EQ(RaftNode::MajorityIndex(0, 9, {9, 7, 5, 3, 1}), 5);
}

// n == 4（偶数）：多数派要 3 个副本，取降序第 3 大（0-based 下标 2），不是 n/2=2 的"中间偏下"。
TEST(RaftNodeTest, MajorityIndexFourNodesNeedsThirdLargest) {
  // matches = [self=10, 6, 2, 4] → 降序 [10,6,4,2] → 下标 2 → 4。
  EXPECT_EQ(RaftNode::MajorityIndex(0, 10, {0, 6, 2, 4}), 4);
}

// 非 0 号节点当 leader：只把自己的槽位替换成 self_last_index，其余 peer 照用 match。
TEST(RaftNodeTest, MajorityIndexLeaderNotAtIndexZero) {
  // node=2 的 matches = [3, 1, self=9] → 降序 [9,3,1] → 中位 3。
  EXPECT_EQ(RaftNode::MajorityIndex(2, 9, {3, 1, 0}), 3);
}

//===----------------------------------------------------------------------===//
// AdvanceCommitIndex：只提交当前任期的条目
//===----------------------------------------------------------------------===//

// 候选条目就是当前任期的：commit 推进到候选，并把 current_term_committed 置真。
TEST(RaftNodeTest, AdvanceCommitIndexAdvancesOnCurrentTermEntry) {
  const auto log = MakeLog({1, 2, 2});
  const auto next = RaftNode::AdvanceCommitIndex(log, /*current_term=*/2, /*candidate=*/3, CommitAdvance{});
  EXPECT_EQ(next.commit_index, 3);
  EXPECT_TRUE(next.current_term_committed);
}

// 候选下标是旧任期：向下扫描找到当前任期条目再提交（Raft §5.4.2）。
TEST(RaftNodeTest, AdvanceCommitIndexScansDownToCurrentTermEntry) {
  const auto log = MakeLog({1, 2, 2, 3});
  // current_term=2、candidate=4：index 4 是 term 3，继续向下到 index 3（term 2）才算可提交。
  const auto next = RaftNode::AdvanceCommitIndex(log, 2, 4, CommitAdvance{});
  EXPECT_EQ(next.commit_index, 3);
  EXPECT_TRUE(next.current_term_committed);
}

// 候选范围内没有当前任期条目：commit 不动、flag 保持 false。
TEST(RaftNodeTest, AdvanceCommitIndexDoesNotCommitOldTermEntries) {
  const auto log = MakeLog({1, 1});
  const auto next = RaftNode::AdvanceCommitIndex(log, /*current_term=*/2, /*candidate=*/2, CommitAdvance{});
  EXPECT_EQ(next.commit_index, 0);
  EXPECT_FALSE(next.current_term_committed);
}

// candidate 落后于已知 commit：commit 不回退；flag 仍按已有 commit 的 term 重新判定。
TEST(RaftNodeTest, AdvanceCommitIndexNeverRegressesCommitIndex) {
  const auto log = MakeLog({1, 2, 1});
  const auto next = RaftNode::AdvanceCommitIndex(log, 2, /*candidate=*/1, MakeProgress(3, false));
  EXPECT_EQ(next.commit_index, 3);
  EXPECT_FALSE(next.current_term_committed) << "index 3 的 term=1 != current_term=2，不应置真";
}

// candidate == commit 时不会推进，但第二段仍会按当前 commit 判定 current_term_committed。
TEST(RaftNodeTest, AdvanceCommitIndexCandidateEqualsCommitStillChecksCurrentTerm) {
  const auto log = MakeLog({2});
  const auto next = RaftNode::AdvanceCommitIndex(log, 2, /*candidate=*/1, MakeProgress(1, false));
  EXPECT_EQ(next.commit_index, 1);
  EXPECT_TRUE(next.current_term_committed);
}

// commit 落在 base 上：base 之前的条目不在内存里，不能算"当前任期已提交"（必须严格大于 base）。
TEST(RaftNodeTest, AdvanceCommitIndexCommitAtBaseDoesNotMarkTermCommitted) {
  LogStore log;
  log.ResetToBase(5, 2);  // 快照覆盖到 index 5，base_term = 2 == current_term
  const auto next = RaftNode::AdvanceCommitIndex(log, /*current_term=*/2, /*candidate=*/5, MakeProgress(5, false));
  EXPECT_EQ(next.commit_index, 5);
  EXPECT_FALSE(next.current_term_committed);
}

// 与原 AdvanceCommitLocked 一致：本函数只置真、不清零（清零属于降级 / 重新选举路径）。
TEST(RaftNodeTest, AdvanceCommitIndexKeepsExistingTermCommittedFlag) {
  const auto log = MakeLog({1});
  const auto next = RaftNode::AdvanceCommitIndex(log, /*current_term=*/2, /*candidate=*/1, MakeProgress(1, true));
  EXPECT_EQ(next.commit_index, 1);
  EXPECT_TRUE(next.current_term_committed);
}

// 防御：candidate 超过本地日志末尾（follower 回包 match 虚高的历史缺陷）时不越界，
// 扫描起点夹到 LastIndex；正常输入（candidate <= LastIndex）下与原实现等价。
TEST(RaftNodeTest, AdvanceCommitIndexClampsCandidateToLocalLastIndex) {
  const auto log = MakeLog({1, 2});
  const auto next = RaftNode::AdvanceCommitIndex(log, 2, /*candidate=*/9, CommitAdvance{});
  EXPECT_EQ(next.commit_index, 2);
  EXPECT_TRUE(next.current_term_committed);
}

//===----------------------------------------------------------------------===//
// ResetElectionDeadline：带 id 偏置的随机选举超时
//===----------------------------------------------------------------------===//

// deadline 必须落在 [timeout + id*47, 2*timeout + id*47]（相对传入的 now）。
TEST(RaftNodeTest, ResetElectionDeadlineStaysInPerNodeWindow) {
  constexpr int kTimeoutMs = 300;
  const auto now = std::chrono::steady_clock::now();
  for (int node_id = 0; node_id < 5; ++node_id) {
    const int offset = node_id * 47;
    for (int attempt = 0; attempt < 100; ++attempt) {
      const auto deadline = RaftNode::ResetElectionDeadline(now, node_id, kTimeoutMs);
      const long ms = DeadlineMs(now, deadline);
      EXPECT_GE(ms, kTimeoutMs + offset) << "node=" << node_id << " attempt=" << attempt;
      EXPECT_LE(ms, 2 * kTimeoutMs + offset) << "node=" << node_id << " attempt=" << attempt;
    }
  }
}

// 固定偏置让不同节点的窗口错开：timeout=10ms 时 id 0/1/2 的区间分别是
// [10,20] / [57,67] / [104,114]，互不重叠。
TEST(RaftNodeTest, ResetElectionDeadlineOffsetSeparatesNodes) {
  constexpr int kTimeoutMs = 10;
  const auto now = std::chrono::steady_clock::now();
  std::vector<long> samples[3];
  for (int node_id = 0; node_id < 3; ++node_id) {
    for (int attempt = 0; attempt < 100; ++attempt) {
      samples[node_id].push_back(DeadlineMs(now, RaftNode::ResetElectionDeadline(now, node_id, kTimeoutMs)));
    }
  }
  for (int node_id = 0; node_id < 3; ++node_id) {
    const int offset = node_id * 47;
    for (const long ms : samples[node_id]) {
      EXPECT_GE(ms, kTimeoutMs + offset);
      EXPECT_LE(ms, 2 * kTimeoutMs + offset);
    }
  }
  // 相邻节点的采样区间不重叠。
  EXPECT_LT(*std::max_element(samples[0].begin(), samples[0].end()), *std::min_element(samples[1].begin(), samples[1].end()));
  EXPECT_LT(*std::max_element(samples[1].begin(), samples[1].end()), *std::min_element(samples[2].begin(), samples[2].end()));
}

// 区间内的取值必须真的随机：同一节点多次调用的 deadline 不能永远是同一个值。
TEST(RaftNodeTest, ResetElectionDeadlineIsRandomized) {
  const auto now = std::chrono::steady_clock::now();
  std::set<long> distinct;
  for (int attempt = 0; attempt < 200; ++attempt) {
    distinct.insert(DeadlineMs(now, RaftNode::ResetElectionDeadline(now, /*node_id=*/0, /*election_timeout_ms=*/300)));
  }
  EXPECT_GT(distinct.size(), 1U);
}

// 非法配置防御：timeout <= 0 退化为 [1,2]，node_id < 0 按 0 偏置，不产生非法随机区间。
TEST(RaftNodeTest, ResetElectionDeadlineClampsIllegalConfig) {
  const auto now = std::chrono::steady_clock::now();
  const long ms = DeadlineMs(now, RaftNode::ResetElectionDeadline(now, /*node_id=*/-3, /*election_timeout_ms=*/0));
  EXPECT_GE(ms, 1);
  EXPECT_LE(ms, 2);
}

//===----------------------------------------------------------------------===//
// 骨架装配：只持有状态集合 + 借用依赖
//===----------------------------------------------------------------------===//

// 默认状态：follower、term 0、commit / last_applied 0、per-peer 容器为空、依赖全空。
TEST(RaftNodeTest, DefaultsAreEmptyFollowerWithNoDeps) {
  LogStore log;
  RaftNode node(log);
  EXPECT_EQ(node.State().RoleValue(), Role::FOLLOWER);
  EXPECT_EQ(node.State().CurrentTerm(), 0);
  EXPECT_EQ(node.CommitIndex(), 0);
  EXPECT_EQ(node.LastApplied(), 0);
  EXPECT_TRUE(node.NextIndex().empty());
  EXPECT_TRUE(node.MatchIndex().empty());
  EXPECT_TRUE(node.LastAck().empty());
  EXPECT_EQ(node.Deps().wal_storage, nullptr);
  EXPECT_EQ(node.Deps().hard_state, nullptr);
  EXPECT_EQ(node.Deps().state_machine_host, nullptr);

  node.SetCommitIndex(7);
  node.SetLastApplied(3);
  EXPECT_EQ(node.CommitIndex(), 7);
  EXPECT_EQ(node.LastApplied(), 3);
}

// 日志是引用：外部写入对 RaftNode 立即可见（不拷贝、不拥有）。
TEST(RaftNodeTest, HoldsLogByReference) {
  LogStore log;
  RaftNode node(log);
  log.Append(MakeEntry(1, 1));
  EXPECT_EQ(node.Log().LastIndex(), 1);
  log.ResetToFull({MakeEntry(2, 1), MakeEntry(2, 2)});
  EXPECT_EQ(node.Log().LastIndex(), 2);
  EXPECT_EQ(node.Log().LastTerm(), 2);
}

// SetClusterSize 按 n 初始化 next / match / last_ack，与 SetClusterPorts 的初值语义一致。
TEST(RaftNodeTest, SetClusterSizeInitializesPeerProgress) {
  LogStore log;
  log.Append(MakeEntry(1, 1));
  log.Append(MakeEntry(1, 2));
  RaftNode node(log);
  node.SetClusterSize(3);
  ASSERT_EQ(node.NextIndex().size(), 3U);
  EXPECT_EQ(node.NextIndex()[0], 3) << "next = lastIndex + 1";
  EXPECT_EQ(node.NextIndex()[2], 3);
  ASSERT_EQ(node.MatchIndex().size(), 3U);
  EXPECT_EQ(node.MatchIndex()[1], 0) << "新集群的 match 从 0 开始";
  ASSERT_EQ(node.LastAck().size(), 3U);

  // 收缩再扩张后容器大小跟随 n，初值重新计算（lastIndex=2 → next=3）。
  node.SetClusterSize(1);
  EXPECT_EQ(node.NextIndex().size(), 1U);
  EXPECT_EQ(node.MatchIndex().size(), 1U);
  EXPECT_EQ(node.LastAck().size(), 1U);
  node.SetClusterSize(5);
  EXPECT_EQ(node.NextIndex().size(), 5U);
  EXPECT_EQ(node.NextIndex()[4], 3);
}

}  // namespace bustub::replication
