//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_file_test.cpp
//
// 落盘与恢复：WAL 的价值不在"写文件"，而在"崩了之后能恢复出一个前缀一致的状态"。
// 这里测四件事：
//   1) 写完能原样读回；
//   2) 尾巴只写了一半（崩溃现场）→ 截掉，前面的记录不受影响；
//   3) CRC 坏掉 → 从坏记录处截断，而不是把垃圾数据喂给上层；
//   4) 恢复后继续追加，仍然可读（说明文件位置/计数没乱）。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>  // NOLINT
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "gtest/gtest.h"
#include "legacy/replication/replicated_wal.h"
#include "replication/wal_file.h"
#include "replication/wal_writer.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>
#endif

// P4b：本文件的崩溃恢复用例用 legacy 的进程内 Raft harness `ReplicatedWal`
// （已标 [[deprecated]]：仅测试保留，生产 target 不链接）；它验证的是 WalFile 与
// ReplicatedWal 的恢复组合，无法机械迁移到 ReplicaServer 语义。因此在本 TU 内局部关闭
// deprecation 警告。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif

namespace bustub::replication {

namespace {

auto TempPath(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_wal_test";
  std::filesystem::create_directories(dir);
  const auto path = dir / name;
  std::filesystem::remove(path);  // 每个用例从干净文件开始
  return path.string();
}

auto MakeEntry(int term, lsn_t lsn, const std::string &payload) -> WalEntry {
  WalEntry entry;
  entry.term = term;
  entry.lsn = lsn;
  entry.payload = payload;
  return entry;
}

}  // namespace

TEST(WalFileTest, AppendAndRecoverRoundTrip) {
  const auto path = TempPath("roundtrip.wal");
  {
    WalFile file{path};
    std::string error;
    ASSERT_TRUE(file.Open(&error)) << error;
    for (int i = 1; i <= 100; i++) {
      ASSERT_TRUE(file.Append(MakeEntry(1, i, "payload-" + std::to_string(i)), &error)) << error;
    }
    EXPECT_EQ(file.RecordCount(), 100U);
    EXPECT_EQ(file.LastLsn(), 100);
    EXPECT_GT(file.SizeBytes(), 0U);
  }

  WalFile reopened{path};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 100U);
  EXPECT_EQ(entries.front().payload, "payload-1");
  EXPECT_EQ(entries.back().payload, "payload-100");
  EXPECT_EQ(entries.back().lsn, 100);
  EXPECT_EQ(reopened.LastLsn(), 100);
}

TEST(WalFileTest, TruncatedTailIsDropped) {
  const auto path = TempPath("truncated.wal");
  {
    WalFile file{path};
    std::string error;
    ASSERT_TRUE(file.Open(&error)) << error;
    for (int i = 1; i <= 10; i++) {
      ASSERT_TRUE(file.Append(MakeEntry(1, i, "entry"), &error)) << error;
    }
  }
  const auto full_size = std::filesystem::file_size(path);
  std::filesystem::resize_file(path, full_size - 5);  // 模拟写到一半断电

  WalFile file{path};
  std::string error;
  ASSERT_TRUE(file.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(file.Recover(&entries, &error)) << error;
  EXPECT_EQ(entries.size(), 9U) << "半条记录必须被丢掉";
  EXPECT_EQ(std::filesystem::file_size(path), file.SizeBytes()) << "恢复后文件应被截到最后一个完整记录的边界";

  // 再恢复一次必须稳定：截断后的文件不应该还能解析出第 10 条。
  std::vector<WalEntry> again;
  ASSERT_TRUE(file.Recover(&again, &error)) << error;
  EXPECT_EQ(again.size(), 9U);
}

TEST(WalFileTest, CorruptCrcIsDropped) {
  const auto path = TempPath("corrupt.wal");
  {
    WalFile file{path};
    std::string error;
    ASSERT_TRUE(file.Open(&error)) << error;
    for (int i = 1; i <= 5; i++) {
      ASSERT_TRUE(file.Append(MakeEntry(2, i, "abc"), &error)) << error;
    }
  }
  {
    std::fstream file{path, std::ios::binary | std::ios::in | std::ios::out};
    ASSERT_TRUE(file.good());
    file.seekp(-1, std::ios::end);
    char byte = 0;
    file.read(&byte, 1);
    byte = static_cast<char>(byte ^ 0x5A);
    file.seekp(-1, std::ios::end);
    file.write(&byte, 1);
  }

  WalFile file{path};
  std::string error;
  ASSERT_TRUE(file.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(file.Recover(&entries, &error)) << error;
  EXPECT_EQ(entries.size(), 4U) << "CRC 坏掉的记录连同它后面的一律不要";
}

TEST(WalFileTest, AppendAfterRecoveryStillWorks) {
  const auto path = TempPath("append_after_recover.wal");
  {
    WalFile file{path};
    std::string error;
    ASSERT_TRUE(file.Open(&error)) << error;
    ASSERT_TRUE(file.Append(MakeEntry(1, 1, "a"), &error));
    ASSERT_TRUE(file.Append(MakeEntry(1, 2, "b"), &error));
  }
  {
    WalFile file{path};
    std::string error;
    ASSERT_TRUE(file.Open(&error)) << error;
    std::vector<WalEntry> entries;
    ASSERT_TRUE(file.Recover(&entries, &error));
    ASSERT_EQ(entries.size(), 2U);
    ASSERT_TRUE(file.Append(MakeEntry(1, 3, "c"), &error)) << error;
  }
  WalFile file{path};
  std::string error;
  ASSERT_TRUE(file.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(file.Recover(&entries, &error));
  ASSERT_EQ(entries.size(), 3U);
  EXPECT_EQ(entries.back().payload, "c");
}

/**
 * 崩溃恢复（真 kill -9）：子进程不断追加并 fsync，父进程在半路把子进程杀掉，
 * 然后恢复文件。必须满足两条：
 *   1) 恢复出来的每一条都完整（CRC 通过、payload 与写入顺序一致）；
 *   2) 恢复出的是"前缀"，不会出现第 3 条之后又有第 5 条这种空洞。
 */
TEST(WalCrashTest, KillNineLeavesRecoverablePrefix) {
#if defined(_WIN32)
  GTEST_SKIP() << "fork/kill 只在 POSIX 上可用";
#else
  const auto path = TempPath("crash.wal");
  const pid_t child = ::fork();
  ASSERT_GE(child, 0) << "fork failed";
  if (child == 0) {
    WalFile file{path};
    std::string error;
    if (!file.Open(&error)) {
      ::_exit(2);
    }
    for (int i = 1; i <= 500; i++) {
      if (!file.Append(MakeEntry(1, i, "crash-" + std::to_string(i)), &error)) {
        ::_exit(3);
      }
    }
    ::_exit(0);
  }

  std::this_thread::sleep_for(std::chrono::milliseconds(20));  // 让子进程写一部分
  ::kill(child, SIGKILL);
  int status = 0;
  ::waitpid(child, &status, 0);

  WalFile file{path};
  std::string error;
  ASSERT_TRUE(file.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(file.Recover(&entries, &error)) << error;
  EXPECT_LE(entries.size(), 500U);
  for (std::size_t i = 0; i < entries.size(); i++) {
    EXPECT_EQ(entries[i].payload, "crash-" + std::to_string(i + 1)) << "第 " << i << " 条不连续";
    EXPECT_EQ(entries[i].lsn, static_cast<lsn_t>(i + 1));
  }
  EXPECT_EQ(file.RecordCount(), entries.size());
#endif
}

/** 进程内崩溃恢复：已提交的前缀能从磁盘装回 ReplicatedWal，并且还能继续 append。 */
TEST(WalCrashTest, ReplicatedWalRestoresCommittedPrefix) {
  const auto path = TempPath("restore.wal");
  {
    WalFile file{path};
    std::string error;
    ASSERT_TRUE(file.Open(&error)) << error;
    ReplicatedWal wal{3};
    wal.SetWalFile(&file);
    lsn_t lsn = 0;
    for (int i = 1; i <= 5; i++) {
      lsn = i;
      ASSERT_GE(wal.Append("rec-" + std::to_string(i), lsn), 0) << "append " << i;
    }
    EXPECT_EQ(file.RecordCount(), 5U) << "提交后必须已经在磁盘上";
    EXPECT_EQ(wal.PersistErrors(), 0);
    EXPECT_EQ(wal.PersistedIndex(), 5);
  }

  WalFile reopened{path};
  std::string error;
  ASSERT_TRUE(reopened.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reopened.Recover(&entries, &error)) << error;
  ASSERT_EQ(entries.size(), 5U);

  ReplicatedWal restored{3};
  restored.RestoreFrom(entries);
  EXPECT_EQ(restored.LogSize(0), 5);
  EXPECT_EQ(restored.CommitIndex(0), 5);
  EXPECT_EQ(restored.CommittedLsn(), 5);

  // 恢复之后继续写：下标必须接在 5 后面，而不是从 1 重来。
  const int next_index = restored.Append("rec-6", 6);
  EXPECT_EQ(next_index, 6);
  EXPECT_EQ(restored.LogSize(0), 6);
}

/** 组提交：并发写 200 条，fsync 次数必须远小于 200。 */
TEST(WalFileTest, GroupCommitBatchesFsyncs) {
  const auto path = TempPath("group_commit.wal");
  WalFile file{path};
  std::string error;
  ASSERT_TRUE(file.Open(&error)) << error;

  WalWriter writer{&file};
  ASSERT_TRUE(writer.Start(&error)) << error;

  constexpr int kThreads = 8;
  constexpr int kPerThread = 25;
  std::atomic<int> accepted{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; t++) {
    threads.emplace_back([&writer, &accepted, t]() {
      for (int i = 0; i < kPerThread; i++) {
        WalEntry entry;
        entry.term = 1;
        entry.lsn = static_cast<lsn_t>(t * kPerThread + i + 1);
        entry.payload = "g-" + std::to_string(entry.lsn);
        if (writer.Append(entry, nullptr)) {
          accepted++;
        }
      }
    });
  }
  for (auto &thread : threads) {
    thread.join();
  }

  EXPECT_EQ(accepted.load(), kThreads * kPerThread);
  EXPECT_EQ(writer.RecordsAppended(), static_cast<std::uint64_t>(kThreads * kPerThread));
  EXPECT_GT(writer.FsyncCount(), 0U);
  EXPECT_LT(writer.FsyncCount(), static_cast<std::uint64_t>(kThreads * kPerThread))
      << "组提交必须把多条记录合并进同一次 fsync";
  std::cout << "[GROUP-COMMIT] " << (kThreads * kPerThread) << " appends -> " << writer.FsyncCount() << " fsyncs"
            << std::endl;

  writer.Stop();

  WalFile reader{path};
  ASSERT_TRUE(reader.Open(&error)) << error;
  std::vector<WalEntry> entries;
  ASSERT_TRUE(reader.Recover(&entries, &error)) << error;
  EXPECT_EQ(entries.size(), static_cast<std::size_t>(kThreads * kPerThread));
}

/** 目录不是合法 WAL 文件：Open 必须失败而不是假装成功。 */
TEST(WalFileTest, OpenFailsForDirectoryPath) {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_wal_test" / "a-directory";
  std::filesystem::create_directories(dir);
  WalFile file{dir.string()};
  std::string error;
  EXPECT_FALSE(file.Open(&error));
  EXPECT_FALSE(error.empty());
}

/** 关掉之后还能 Append 就是 bug。 */
TEST(WalFileTest, AppendAfterCloseFails) {
  const auto path = TempPath("closed.wal");
  WalFile file{path};
  std::string error;
  ASSERT_TRUE(file.Open(&error)) << error;
  ASSERT_TRUE(file.Append(MakeEntry(1, 1, "a"), &error));
  file.Close();
  EXPECT_FALSE(file.Append(MakeEntry(1, 2, "b"), &error));
}

}  // namespace bustub::replication

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
