//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// file_util_test.cpp
//
// Identification: test/recovery/file_util_test.cpp
//
// C4 回归：落盘公共件（file_util）。之前 SyncFile 重复 2 份、SyncDirectory 4 份、
// WriteFileSynced 内联在多处；这个测试钉住公共件的语义：
//   1) 原子写：写 tmp → fsync → rename → 父目录 fsync，读回内容一致、tmp 不残留；
//   2) 覆盖写：目标文件已存在时内容被完整替换；
//   3) 大小/截断/ReadExact/WriteExact 边界。
//
//===----------------------------------------------------------------------===//

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "gtest/gtest.h"
#include "replication/file_util.h"

namespace bustub::replication {

namespace {

auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / ("bustub_file_util_test_" + name);
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir.string();
}

auto ReadAll(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

}  // namespace

TEST(FileUtilTest, AtomicWritePublishesAndLeavesNoTmp) {
  const auto dir = TempDir("atomic");
  const auto path = dir + "/state.bin";
  const std::string payload = "hello-atomic-write";
  ASSERT_TRUE(file::WriteFileAtomic(path, payload.data(), payload.size()));
  EXPECT_EQ(ReadAll(path), payload);
  EXPECT_FALSE(std::filesystem::exists(path + ".tmp")) << "原子写成功时不应残留 .tmp";
}

TEST(FileUtilTest, AtomicOverwriteReplacesExistingFile) {
  const auto dir = TempDir("overwrite");
  const auto path = dir + "/CURRENT";
  ASSERT_TRUE(file::WriteFileAtomic(path, std::string("old-content")));
  ASSERT_TRUE(file::WriteFileAtomic(path, std::string("new-content")));
  EXPECT_EQ(ReadAll(path), "new-content");
}

TEST(FileUtilTest, SizeTruncateAndExactIo) {
  const auto dir = TempDir("io");
  const auto path = dir + "/wal.log";
  std::FILE *file = std::fopen(path.c_str(), "w+b");
  ASSERT_NE(file, nullptr);
  const std::array<char, 5> payload{'a', 'b', 'c', 'd', 'e'};
  ASSERT_TRUE(file::WriteExact(file, payload.data(), payload.size()));
  ASSERT_EQ(std::fflush(file), 0);
  EXPECT_EQ(file::FileSize(path), payload.size());

  std::array<char, 5> read_back{};
  ASSERT_EQ(std::fseek(file, 0, SEEK_SET), 0);
  ASSERT_TRUE(file::ReadExact(file, read_back.data(), read_back.size()));
  EXPECT_EQ(std::string(read_back.begin(), read_back.end()), "abcde");

  ASSERT_TRUE(file::TruncateFile(file, 2));
  ASSERT_EQ(std::fflush(file), 0);
  EXPECT_EQ(file::FileSize(path), 2U);
  ASSERT_EQ(std::fclose(file), 0);

  EXPECT_EQ(file::ParentDirectory(path), dir);
}

}  // namespace bustub::replication
