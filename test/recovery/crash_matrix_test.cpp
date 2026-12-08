//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crash_matrix_test.cpp
//
// 真崩溃（不是"返回 false"）：fork 出子进程，在指定位置直接 _Exit(9)，
// 跳过所有析构、flush、close，等价于 kill -9 / 掉电。
//
// 验证两条语义：
//   - 崩溃发生在 fsync 之前 → 这条记录可以丢，但前面已 fsync 的一条不能少；
//   - 崩溃发生在 fsync 之后 → 这条记录必须还在（否则 ACK 就是谎话）。
//
// 同时覆盖"段边界崩溃"：每 2 条切一段，在切段前后各崩一次。
//
// 只在 POSIX 上跑：需要 fork + waitpid。
//
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/fault_injection.h"
#include "replication/wal_log.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_crash_matrix_test" / name;
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto MakeEntry(int index) -> WalEntry {
  WalEntry entry;
  entry.term = 1;
  entry.lsn = index;
  entry.payload = "v" + std::to_string(index);
  return entry;
}

#if !defined(_WIN32)

enum class CrashPoint { kBeforeAppend, kAfterAppend };

/** fork 一个子进程：写 10 条，在第 `at` 次 append 的前/后直接 _Exit(9)。返回子进程退出码。 */
auto RunCrashChild(const std::string &dir, CrashPoint point, int at, std::size_t segment_entries) -> int {
  const pid_t pid = ::fork();
  if (pid == 0) {
    WalLog wal{dir};
    wal.SetSegmentLimits(1ULL << 20, segment_entries);
    std::string error;
    if (!wal.Open(&error)) {
      ::_exit(10);
    }
    FaultPlan plan;
    if (point == CrashPoint::kBeforeAppend) {
      plan.crash_before_append_at = at;
    } else {
      plan.crash_after_append_at = at;
    }
    FaultyWalStorage faulty{&wal, plan};
    for (int index = 1; index <= 10; index++) {
      if (!faulty.Append(MakeEntry(index), &error)) {
        ::_exit(11);
      }
    }
    ::_exit(0);  // 正常路径：说明崩溃点没触发
  }
  int status = 0;
  ::waitpid(pid, &status, 0);
  if (!WIFEXITED(status)) {
    return -1;
  }
  return WEXITSTATUS(status);
}

auto RecoveredCount(const std::string &dir, std::vector<WalEntry> *entries) -> bool {
  WalLog wal{dir};
  std::string error;
  if (!wal.Open(&error)) {
    return false;
  }
  if (!wal.Recover(entries, &error)) {
    return false;
  }
  return true;
}

#endif  // !defined(_WIN32)

}  // namespace

#if !defined(_WIN32)
TEST(CrashMatrixTest, CrashBeforeFsyncLosesOnlyTheInFlightRecord) {
  for (int at = 1; at <= 4; at++) {
    const auto dir = TempDir("before-" + std::to_string(at));
    ASSERT_EQ(RunCrashChild(dir, CrashPoint::kBeforeAppend, at, 1000), 9) << "child did not crash at " << at;
    std::vector<WalEntry> entries;
    ASSERT_TRUE(RecoveredCount(dir, &entries)) << "恢复必须成功（半条记录要能截掉）";
    ASSERT_EQ(static_cast<int>(entries.size()), at - 1) << "at=" << at << " 只能丢正在写的那一条";
    for (std::size_t i = 0; i < entries.size(); i++) {
      EXPECT_EQ(entries[i].payload, "v" + std::to_string(i + 1));
    }
  }
}

TEST(CrashMatrixTest, CrashAfterFsyncKeepsTheRecord) {
  for (int at = 1; at <= 4; at++) {
    const auto dir = TempDir("after-" + std::to_string(at));
    ASSERT_EQ(RunCrashChild(dir, CrashPoint::kAfterAppend, at, 1000), 9);
    std::vector<WalEntry> entries;
    ASSERT_TRUE(RecoveredCount(dir, &entries));
    ASSERT_EQ(static_cast<int>(entries.size()), at) << "已 fsync 的记录必须还在（at=" << at << "）";
    EXPECT_EQ(entries.back().payload, "v" + std::to_string(at));
  }
}

TEST(CrashMatrixTest, CrashAtSegmentBoundaryStillRecovers) {
  // 每 2 条切一段：崩在 3/4/5 正好覆盖"刚切完段""段写了一半"两种现场。
  for (int at = 3; at <= 5; at++) {
    {
      const auto dir = TempDir("boundary-before-" + std::to_string(at));
      ASSERT_EQ(RunCrashChild(dir, CrashPoint::kBeforeAppend, at, 2), 9);
      std::vector<WalEntry> entries;
      ASSERT_TRUE(RecoveredCount(dir, &entries));
      ASSERT_EQ(static_cast<int>(entries.size()), at - 1);
    }
    {
      const auto dir = TempDir("boundary-after-" + std::to_string(at));
      ASSERT_EQ(RunCrashChild(dir, CrashPoint::kAfterAppend, at, 2), 9);
      std::vector<WalEntry> entries;
      ASSERT_TRUE(RecoveredCount(dir, &entries));
      ASSERT_EQ(static_cast<int>(entries.size()), at);
    }
  }
}

TEST(CrashMatrixTest, NormalExitWritesAllTen) {
  const auto dir = TempDir("normal");
  ASSERT_EQ(RunCrashChild(dir, CrashPoint::kBeforeAppend, 0, 1000), 0);
  std::vector<WalEntry> entries;
  ASSERT_TRUE(RecoveredCount(dir, &entries));
  EXPECT_EQ(entries.size(), 10U);
}
#endif  // !defined(_WIN32)

}  // namespace bustub::replication
