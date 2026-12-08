//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wal_archive_test.cpp
//
// Identification: test/replica/wal_archive_test.cpp
//
// Phase 6：WAL 归档读取/校验模块（`wal_archive`）的单元测试。
//
// 覆盖：
//   - 与真实 `WalLog` 的交叉测试：用 `WalLog` + `TruncateBefore` 生成归档段，
//     `ListSegments` 的字段（文件名/start/last/records/base_term/bytes/CRC32/SHA-256）
//     与真实文件逐项核对；`ScanRecords` 的 index/term/lsn/payload/偏移逐项核对；
//   - manifest：`CopyTo` 原子写本地清单 + 上传段和清单；`Verify` 校验清单与磁盘一致；
//   - 对象存储往返：`CopyTo` → `FetchFrom` 逐字节一致，远端损坏被 SHA-256 拒绝；
//   - 拒绝分支：段头 magic/version/段头 CRC/记录 CRC/半截段/半截记录/空段/
//     index 不连续/清单被篡改/清单过期；
//   - 空目录：合法空归档（0 段），但没有可复制/可扫描的内容。
//
// 说明：本测试只读/校验归档目录，不修改 `WalLog` 写路径与 disk 格式；
// `TruncateBefore` 只是"用真实写路径生产归档样本"的手段。
//
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "gtest/gtest.h"
#include "replication/byte_order.h"
#include "replication/crc32.h"
#include "replication/local_object_store.h"
#include "replication/object_store.h"
#include "replication/wal_archive.h"
#include "replication/wal_log.h"

namespace bustub::replication {

namespace {

namespace fs = std::filesystem;

auto ProcessId() -> unsigned long {
#if defined(_WIN32)
  return static_cast<unsigned long>(::_getpid());
#else
  return static_cast<unsigned long>(::getpid());
#endif
}

// 临时目录按进程隔离：同一二进制并行/重复跑时互不 remove_all。
auto TempRoot() -> const fs::path & {
  static const auto root =
      fs::temp_directory_path() / ("bustub_wal_archive_test_p" + std::to_string(ProcessId()));
  return root;
}

auto TempDir(const std::string &name) -> std::string {
  const auto dir = TempRoot() / name;
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  fs::create_directories(dir, ignored);
  return dir.string();
}

auto PathJoin(const std::string &dir, const std::string &name) -> std::string {
  return (fs::path(dir) / name).string();
}

/** 与 `WalLog` 的段命名一致：wal-<9 位零填充 start_index>.log。 */
auto SegmentName(int start_index) -> std::string {
  std::ostringstream name;
  name << wal_archive::kSegmentFilePrefix;
  name.width(9);
  name.fill('0');
  name << start_index;
  name << wal_archive::kSegmentFileSuffix;
  return name.str();
}

/** 与 `WalLog` 一致的整段文件 CRC32（用于核对 manifest 的 crc32 字段）。 */
auto FileCrc32(const std::string &path) -> std::uint32_t {
  std::ifstream input(path, std::ios::binary);
  const auto content = std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
  return Crc32(content.data(), content.size());
}

auto ReadAllBytes(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

auto WriteAllBytes(const std::string &path, const std::string &data) -> bool {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(data.data(), static_cast<std::streamsize>(data.size()));
  return static_cast<bool>(output);
}

auto FlipByteAt(const std::string &path, std::uint64_t offset) -> bool {
  std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
  if (!file) {
    return false;
  }
  file.seekg(static_cast<std::streamoff>(offset));
  char value = 0;
  if (!file.get(value)) {
    return false;
  }
  value = static_cast<char>(static_cast<unsigned char>(value) ^ 0xFFU);
  file.seekp(static_cast<std::streamoff>(offset));
  file.put(value);
  return static_cast<bool>(file);
}

/** 把绝对目录路径转成 file URI（Windows 盘符 → file:///C:/...；POSIX → file:///tmp/...）。 */
auto PathToFileUri(const std::string &path) -> std::string {
  const auto generic = fs::path(path).generic_string();
  if (generic.size() >= 2 && generic[1] == ':') {
    return "file:///" + generic;
  }
  return "file://" + generic;
}

auto MakeLocalStore(const std::string &root) -> std::unique_ptr<ObjectStore> {
  std::string error;
  auto store = MakeObjectStore(PathToFileUri(root), &error);
  EXPECT_NE(store, nullptr) << error;
  return store;
}

//===----------------------------------------------------------------------===//
// 用真实 WalLog 生产归档样本
//===----------------------------------------------------------------------===//

auto PayloadFor(int index) -> std::string { return "payload-" + std::to_string(index); }

auto TermFor(int index) -> int { return 1 + (index - 1) / 3; }

auto LsnFor(int index) -> lsn_t { return static_cast<lsn_t>(100 + index); }

auto MakeEntry(int index) -> WalEntry {
  WalEntry entry;
  entry.term = TermFor(index);
  entry.lsn = LsnFor(index);
  entry.payload = PayloadFor(index);
  return entry;
}

auto MakeEntries(int count) -> std::vector<WalEntry> {
  std::vector<WalEntry> entries;
  entries.reserve(static_cast<std::size_t>(count));
  for (int index = 1; index <= count; index++) {
    entries.push_back(MakeEntry(index));
  }
  return entries;
}

/** 一条记录在段文件里占的字节数（24B 头 + payload + 4B CRC）。 */
auto RecordBytes(int index) -> std::uint64_t {
  return 24 + static_cast<std::uint64_t>(PayloadFor(index).size()) + 4;
}

struct ArchiveFixture {
  std::string case_dir;
  std::string wal_dir;
  std::string archive_dir;
};

/**
 * 用真实 `WalLog` 写 `count` 条记录（每段 `per_segment` 条），再
 * `TruncateBefore(truncate_index)` 把"整段都 <= truncate_index 的非活动段"
 * 复制到 `archive_dir`（这就是生产环境的归档路径）。
 */
auto BuildArchive(const std::string &name, int count, std::size_t per_segment, int truncate_index) -> ArchiveFixture {
  ArchiveFixture fixture;
  fixture.case_dir = TempDir(name);
  fixture.wal_dir = PathJoin(fixture.case_dir, "wal");
  fixture.archive_dir = PathJoin(fixture.case_dir, "archive");
  std::error_code ignored;
  fs::create_directories(fixture.archive_dir, ignored);

  WalLog log{fixture.wal_dir};
  log.SetSegmentLimits(0, per_segment);
  log.SetArchiveDir(fixture.archive_dir);  // 生产路径：TruncateBefore 复制整段到归档目录
  std::string error;
  if (!log.Open(&error)) {
    ADD_FAILURE() << "WalLog::Open failed: " << error;
    return fixture;
  }
  const auto entries = MakeEntries(count);
  if (!log.AppendBatch(entries, &error)) {
    ADD_FAILURE() << "WalLog::AppendBatch failed: " << error;
    return fixture;
  }
  if (!log.TruncateBefore(truncate_index, &error)) {
    ADD_FAILURE() << "WalLog::TruncateBefore failed: " << error;
    return fixture;
  }
  return fixture;
}

/** 重写段头（magic/version/start/base_term 可指定，CRC 重新算对）用于字段级篡改。 */
auto RewriteSegmentHeader(const std::string &path, std::uint8_t version, std::uint32_t start_index,
                          std::uint32_t base_term) -> bool {
  auto content = ReadAllBytes(path);
  if (content.size() < wal_archive::kSegmentHeaderBytes) {
    return false;
  }
  char header[wal_archive::kSegmentHeaderBytes];
  bytes::PutU32(header, 0, wal_archive::kSegmentMagic);
  header[4] = static_cast<char>(version);
  header[5] = 0;
  header[6] = 0;
  header[7] = 0;
  bytes::PutU32(header, 8, start_index);
  bytes::PutU32(header, 12, base_term);
  bytes::PutU32(header, 16, Crc32(header, 16));
  content.replace(0, wal_archive::kSegmentHeaderBytes, std::string(header, wal_archive::kSegmentHeaderBytes));
  return WriteAllBytes(path, content);
}

auto ListOrEmpty(const std::string &dir) -> std::vector<wal_archive::SegmentInfo> {
  std::vector<wal_archive::SegmentInfo> segments;
  std::string error;
  EXPECT_TRUE(wal_archive::ListSegments(dir, &segments, &error)) << error;
  return segments;
}

//===----------------------------------------------------------------------===//
// 常量与 SHA-256
//===----------------------------------------------------------------------===//

TEST(WalArchiveTest, ReportDiskFormatConstants) {
  // 与 wal_log.cpp 的私有常量逐字节一致；这些数字是"不改 disk 格式"的硬约束。
  EXPECT_EQ(wal_archive::kSegmentMagic, 0x31534C57U);
  EXPECT_EQ(wal_archive::kSegmentVersion, 1);
  EXPECT_EQ(wal_archive::kSegmentHeaderBytes, 20U);
  EXPECT_EQ(wal_archive::kManifestFormat, 1U);
  EXPECT_STREQ(wal_archive::kManifestFileName, "wal_archive.manifest");
  EXPECT_STREQ(wal_archive::kSegmentFilePrefix, "wal-");
  EXPECT_STREQ(wal_archive::kSegmentFileSuffix, ".log");
}

TEST(WalArchiveTest, Sha256KnownVectors) {
  // FIPS 180-4 / NIST 测试向量：证明 manifest 的 sha256 不是"假哈希"。
  EXPECT_EQ(wal_archive::Sha256Hex("", 0),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(wal_archive::Sha256Hex("abc", 3),
            "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  const std::string long_vector = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
  EXPECT_EQ(wal_archive::Sha256Hex(long_vector.data(), long_vector.size()),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  const std::string million_a(1000000, 'a');
  EXPECT_EQ(wal_archive::Sha256Hex(million_a.data(), million_a.size()),
            "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  EXPECT_EQ(wal_archive::Sha256Hex("abc", 3), wal_archive::Sha256Hex(std::string("abc").data(), 3));
}

//===----------------------------------------------------------------------===//
// 读取真实 WalLog 归档
//===----------------------------------------------------------------------===//

TEST(WalArchiveTest, ListsRealWalLogArchivedSegments) {
  const auto fixture = BuildArchive("list_segments", 5, 2, 4);
  std::string error;
  std::vector<wal_archive::SegmentInfo> segments;
  ASSERT_TRUE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error)) << error;
  ASSERT_EQ(segments.size(), 2U);
  EXPECT_TRUE(error.empty());

  EXPECT_EQ(segments[0].file, SegmentName(1));
  EXPECT_EQ(segments[0].start_index, 1);
  EXPECT_EQ(segments[0].last_index, 2);
  EXPECT_EQ(segments[0].record_count, 2U);
  EXPECT_EQ(segments[0].base_term, 0U);
  EXPECT_EQ(segments[0].path, PathJoin(fixture.archive_dir, SegmentName(1)));
  EXPECT_EQ(segments[0].bytes, fs::file_size(segments[0].path));
  const auto first_segment_bytes = ReadAllBytes(segments[0].path);
  EXPECT_EQ(segments[0].sha256,
            wal_archive::Sha256Hex(first_segment_bytes.data(), first_segment_bytes.size()));
  EXPECT_EQ(segments[0].crc32, FileCrc32(segments[0].path));

  EXPECT_EQ(segments[1].file, SegmentName(3));
  EXPECT_EQ(segments[1].start_index, 3);
  EXPECT_EQ(segments[1].last_index, 4);
  EXPECT_EQ(segments[1].record_count, 2U);

  // 活动段（start_index=5）永远不会被归档：归档里只有已封存的两段。
  EXPECT_EQ(segments.back().last_index, 4);
  EXPECT_EQ(segments[0].sha256.size(), 64U);
}

TEST(WalArchiveTest, VerifyArchiveWithoutManifest) {
  const auto fixture = BuildArchive("verify_plain", 5, 2, 4);
  wal_archive::Manifest manifest;
  std::string error;
  ASSERT_TRUE(wal_archive::Verify(fixture.archive_dir, &manifest, &error)) << error;
  EXPECT_EQ(manifest.format, wal_archive::kManifestFormat);
  ASSERT_EQ(manifest.segments.size(), 2U);
  EXPECT_EQ(manifest.first_index, 1);
  EXPECT_EQ(manifest.last_index, 4);
  EXPECT_EQ(manifest.total_bytes, manifest.segments[0].bytes + manifest.segments[1].bytes);
  EXPECT_FALSE(fs::exists(PathJoin(fixture.archive_dir, wal_archive::kManifestFileName)));

  // 空 manifest 输出指针/输出路径的错误语义。
  EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, nullptr, &error));
}

TEST(WalArchiveTest, ScanRecordsByIndexRange) {
  const auto fixture = BuildArchive("scan_records", 5, 2, 4);

  std::vector<wal_archive::RecordInfo> records;
  std::string error;
  ASSERT_TRUE(wal_archive::ScanRecords(fixture.archive_dir, 1, 4, &records, &error)) << error;
  ASSERT_EQ(records.size(), 4U);
  for (std::size_t offset = 0; offset < records.size(); offset++) {
    const auto index = static_cast<int>(offset) + 1;
    EXPECT_EQ(records[offset].index, index);
    EXPECT_EQ(records[offset].term, TermFor(index));
    EXPECT_EQ(records[offset].lsn, LsnFor(index));
    EXPECT_EQ(records[offset].payload, PayloadFor(index));
    EXPECT_EQ(records[offset].payload_size, PayloadFor(index).size());
  }
  EXPECT_EQ(records[0].file, SegmentName(1));
  EXPECT_EQ(records[0].file_offset, 20U);
  EXPECT_EQ(records[1].file, SegmentName(1));
  EXPECT_EQ(records[1].file_offset, 20U + RecordBytes(1));
  EXPECT_EQ(records[2].file, SegmentName(3));
  EXPECT_EQ(records[2].file_offset, 20U);
  EXPECT_EQ(records[3].file_offset, 20U + RecordBytes(3));

  // 记录的 crc32 字段必须等于磁盘上存的 CRC。
  const auto first_segment = ReadAllBytes(PathJoin(fixture.archive_dir, SegmentName(1)));
  EXPECT_EQ(records[0].crc32, bytes::GetU32(first_segment.data(), 20 + 24 + PayloadFor(1).size()));
  EXPECT_NE(records[0].crc32, 0U);

  // 子区间（含只取一条）按 index 升序返回。
  std::vector<wal_archive::RecordInfo> sub_range;
  ASSERT_TRUE(wal_archive::ScanRecords(fixture.archive_dir, 2, 3, &sub_range, &error)) << error;
  ASSERT_EQ(sub_range.size(), 2U);
  EXPECT_EQ(sub_range[0].index, 2);
  EXPECT_EQ(sub_range[1].index, 3);
  std::vector<wal_archive::RecordInfo> single;
  ASSERT_TRUE(wal_archive::ScanRecords(fixture.archive_dir, 4, 4, &single, &error)) << error;
  ASSERT_EQ(single.size(), 1U);
  EXPECT_EQ(single[0].payload, PayloadFor(4));

  // 非法/越界区间：拒绝（不静默少读）。
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 0, 4, &sub_range, &error));
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 1, 5, &sub_range, &error));
  EXPECT_TRUE(error.find("not covered") != std::string::npos) << error;
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 3, 2, &sub_range, &error));
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 1, 4, nullptr, &error));
}

TEST(WalArchiveTest, EmptyArchiveDirectoryIsEmptyButValid) {
  const auto empty_dir = TempDir("empty_archive");
  std::string error;
  std::vector<wal_archive::SegmentInfo> segments;
  ASSERT_TRUE(wal_archive::ListSegments(empty_dir, &segments, &error)) << error;
  EXPECT_TRUE(segments.empty());

  wal_archive::Manifest manifest;
  ASSERT_TRUE(wal_archive::Verify(empty_dir, &manifest, &error)) << error;
  EXPECT_TRUE(manifest.segments.empty());
  EXPECT_EQ(manifest.first_index, 0);
  EXPECT_EQ(manifest.last_index, 0);
  EXPECT_EQ(manifest.total_bytes, 0U);

  std::vector<wal_archive::RecordInfo> records;
  EXPECT_FALSE(wal_archive::ScanRecords(empty_dir, 1, 1, &records, &error));
  EXPECT_TRUE(error.find("empty") != std::string::npos) << error;

  const auto store_root = TempDir("empty_archive_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  const auto output_dir = TempDir("empty_archive_fetch");
  EXPECT_FALSE(wal_archive::CopyTo(empty_dir, store.get(), "node-0/wal", &error));
  EXPECT_TRUE(error.find("empty") != std::string::npos) << error;
  // 空归档 + 空对象存储：FetchFrom 也失败（没有 manifest）。
  EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "node-0/wal", output_dir, &error));
  EXPECT_TRUE(error.find("not found") != std::string::npos) << error;

  // 不存在的目录不是"空归档"。
  EXPECT_FALSE(wal_archive::ListSegments(PathJoin(empty_dir, "missing"), &segments, &error));
}

TEST(WalArchiveTest, IgnoresUnrelatedFilesButRejectsBadSegmentName) {
  const auto fixture = BuildArchive("unrelated_files", 5, 2, 4);
  ASSERT_TRUE(WriteAllBytes(PathJoin(fixture.archive_dir, "CURRENT"), "version=1\nbase_index=4\n"));
  ASSERT_TRUE(WriteAllBytes(PathJoin(fixture.archive_dir, "notes.txt"), "not a segment"));
  EXPECT_EQ(ListOrEmpty(fixture.archive_dir).size(), 2U);

  // wal-* .log 命名空间内的坏名字会被拒绝（而不是被静默忽略）。
  const auto bad_name = PathJoin(fixture.archive_dir, "wal-not-a-number.log");
  ASSERT_TRUE(WriteAllBytes(bad_name, "garbage"));
  std::string error;
  std::vector<wal_archive::SegmentInfo> segments;
  EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error));
  EXPECT_TRUE(error.find("file name") != std::string::npos) << error;
  std::error_code ignored;
  fs::remove(bad_name, ignored);
  EXPECT_EQ(ListOrEmpty(fixture.archive_dir).size(), 2U);
}

//===----------------------------------------------------------------------===//
// 篡改/截断拒绝
//===----------------------------------------------------------------------===//

TEST(WalArchiveTest, RejectsBadSegmentMagic) {
  const auto fixture = BuildArchive("tamper_magic", 5, 2, 4);
  const auto segments = ListOrEmpty(fixture.archive_dir);
  ASSERT_EQ(segments.size(), 2U);
  ASSERT_TRUE(FlipByteAt(segments[0].path, 0));

  std::vector<wal_archive::SegmentInfo> listed;
  std::string error;
  EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("magic") != std::string::npos) << error;
  wal_archive::Manifest manifest;
  EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &manifest, &error));
}

TEST(WalArchiveTest, RejectsBadSegmentHeaderCrc) {
  const auto fixture = BuildArchive("tamper_header_crc", 5, 2, 4);
  const auto segments = ListOrEmpty(fixture.archive_dir);
  ASSERT_EQ(segments.size(), 2U);
  ASSERT_TRUE(FlipByteAt(segments[0].path, 16));  // header crc32 字段

  std::vector<wal_archive::SegmentInfo> listed;
  std::string error;
  EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("header crc") != std::string::npos) << error;
}

TEST(WalArchiveTest, RejectsBadSegmentHeaderFields) {
  const auto version_fixture = BuildArchive("tamper_version", 5, 2, 4);
  const auto version_segments = ListOrEmpty(version_fixture.archive_dir);
  ASSERT_EQ(version_segments.size(), 2U);
  ASSERT_TRUE(RewriteSegmentHeader(version_segments[0].path, 2, 1, 0));  // CRC 正确但 version 非法
  std::vector<wal_archive::SegmentInfo> listed;
  std::string error;
  EXPECT_FALSE(wal_archive::ListSegments(version_fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("version") != std::string::npos) << error;

  const auto start_fixture = BuildArchive("tamper_start", 5, 2, 4);
  const auto start_segments = ListOrEmpty(start_fixture.archive_dir);
  ASSERT_EQ(start_segments.size(), 2U);
  ASSERT_TRUE(RewriteSegmentHeader(start_segments[0].path, 1, 7, 0));  // CRC 正确但 start 与文件名不符
  EXPECT_FALSE(wal_archive::ListSegments(start_fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("does not match file name") != std::string::npos) << error;

  // 段头 CRC 正确、start_index 与文件名一致，但 base_term 被改：这是合法解析
  // （base_term 目前恒 0 但格式上允许非 0），不应导致读失败。
  const auto base_fixture = BuildArchive("tamper_base_term", 5, 2, 4);
  const auto base_segments = ListOrEmpty(base_fixture.archive_dir);
  ASSERT_EQ(base_segments.size(), 2U);
  ASSERT_TRUE(RewriteSegmentHeader(base_segments[0].path, 1, 1, 9));
  const auto after = ListOrEmpty(base_fixture.archive_dir);
  ASSERT_EQ(after.size(), 2U);
  EXPECT_EQ(after[0].base_term, 9U);
}

TEST(WalArchiveTest, RejectsTruncatedSegments) {
  const auto record_fixture = BuildArchive("truncate_record", 5, 2, 4);
  const auto record_segments = ListOrEmpty(record_fixture.archive_dir);
  ASSERT_EQ(record_segments.size(), 2U);
  const auto record_size = fs::file_size(record_segments[0].path);
  ASSERT_GT(record_size, 1U);
  std::error_code resize_error;
  fs::resize_file(record_segments[0].path, record_size - 1, resize_error);  // 削掉最后一条记录的 CRC 尾部
  ASSERT_FALSE(resize_error) << resize_error.message();
  std::vector<wal_archive::SegmentInfo> listed;
  std::string error;
  EXPECT_FALSE(wal_archive::ListSegments(record_fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("truncated record") != std::string::npos) << error;

  const auto header_fixture = BuildArchive("truncate_header", 5, 2, 4);
  const auto header_segments = ListOrEmpty(header_fixture.archive_dir);
  ASSERT_EQ(header_segments.size(), 2U);
  fs::resize_file(header_segments[0].path, 10, resize_error);  // 连段头都不完整
  ASSERT_FALSE(resize_error) << resize_error.message();
  EXPECT_FALSE(wal_archive::ListSegments(header_fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("truncated segment header") != std::string::npos) << error;
}

TEST(WalArchiveTest, RejectsBadRecordCrc) {
  const auto fixture = BuildArchive("tamper_record_crc", 5, 2, 4);
  const auto segments = ListOrEmpty(fixture.archive_dir);
  ASSERT_EQ(segments.size(), 2U);
  // 第一条记录 payload 的第一个字节：20（段头）+ 24（记录头）。
  ASSERT_TRUE(FlipByteAt(segments[0].path, 20 + 24));
  std::vector<wal_archive::SegmentInfo> listed;
  std::string error;
  EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("record crc") != std::string::npos) << error;
}

TEST(WalArchiveTest, RejectsIndexDiscontinuity) {
  // 8 条、每段 2 条 → 活动段是 start=7 的最后一段；TruncateBefore(6) 归档 1..6 共 3 段。
  const auto fixture = BuildArchive("gap", 8, 2, 6);
  const auto segments = ListOrEmpty(fixture.archive_dir);
  ASSERT_EQ(segments.size(), 3U);
  std::error_code ignored;
  fs::remove(segments[1].path, ignored);  // 中间段丢失 = 归档缺口

  std::vector<wal_archive::SegmentInfo> listed;
  std::string error;
  EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &listed, &error));
  EXPECT_TRUE(error.find("discontinuity") != std::string::npos) << error;
  wal_archive::Manifest manifest;
  EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &manifest, &error));
}

//===----------------------------------------------------------------------===//
// manifest 与对象存储往返
//===----------------------------------------------------------------------===//

TEST(WalArchiveTest, CopyToWritesManifestAndObjects) {
  const auto fixture = BuildArchive("copy_to", 5, 2, 4);
  const auto store_root = TempDir("copy_to_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  const std::string prefix = "node-0/wal";
  std::string error;
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), prefix, &error)) << error;

  // 本地 manifest 是原子写出来的清单文件。
  const auto manifest_path = PathJoin(fixture.archive_dir, wal_archive::kManifestFileName);
  ASSERT_TRUE(fs::exists(manifest_path));
  const auto manifest_text = ReadAllBytes(manifest_path);
  EXPECT_NE(manifest_text.find("format=1\n"), std::string::npos);
  EXPECT_NE(manifest_text.find("segment_count=2\n"), std::string::npos);
  EXPECT_NE(manifest_text.find("first_index=1\n"), std::string::npos);
  EXPECT_NE(manifest_text.find("last_index=4\n"), std::string::npos);
  EXPECT_NE(manifest_text.find("sha256="), std::string::npos);
  EXPECT_NE(manifest_text.find("segment=" + SegmentName(1) + " start_index=1 last_index=2 records=2"),
            std::string::npos);

  // 本地 manifest 与磁盘段一致：Verify 通过。
  wal_archive::Manifest local_manifest;
  ASSERT_TRUE(wal_archive::Verify(fixture.archive_dir, &local_manifest, &error)) << error;

  // 远端：段 + manifest 都在；段字节与本地一致。
  for (const auto &segment : local_manifest.segments) {
    const auto key = prefix + "/" + segment.file;
    bool exists = false;
    ASSERT_TRUE(store->Exists(key, &exists, &error)) << error;
    EXPECT_TRUE(exists);
    std::string remote_bytes;
    ASSERT_TRUE(store->Get(key, &remote_bytes, &error)) << error;
    EXPECT_EQ(remote_bytes, ReadAllBytes(segment.path));
  }
  bool manifest_exists = false;
  ASSERT_TRUE(store->Exists(prefix + "/" + wal_archive::kManifestFileName, &manifest_exists, &error)) << error;
  EXPECT_TRUE(manifest_exists);
  std::string remote_manifest;
  ASSERT_TRUE(store->Get(prefix + "/" + wal_archive::kManifestFileName, &remote_manifest, &error)) << error;
  EXPECT_EQ(remote_manifest, manifest_text);

  // 幂等：重复上传成功且对象不变。
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), prefix, &error)) << error;
  std::string remote_manifest_again;
  ASSERT_TRUE(store->Get(prefix + "/" + wal_archive::kManifestFileName, &remote_manifest_again, &error)) << error;
  EXPECT_EQ(remote_manifest_again, manifest_text);
}

TEST(WalArchiveTest, CopyFetchRoundTrip) {
  const auto fixture = BuildArchive("round_trip", 5, 2, 4);
  const auto store_root = TempDir("round_trip_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  const std::string prefix = "node-7/wal";
  std::string error;
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), prefix, &error)) << error;

  const auto fetched_dir = TempDir("round_trip_fetched");
  ASSERT_TRUE(wal_archive::FetchFrom(store.get(), prefix, fetched_dir, &error)) << error;

  // 1) 逐字节一致。
  const auto original = ListOrEmpty(fixture.archive_dir);
  const auto fetched = ListOrEmpty(fetched_dir);
  ASSERT_EQ(original.size(), fetched.size());
  for (std::size_t index = 0; index < original.size(); index++) {
    EXPECT_EQ(original[index].file, fetched[index].file);
    EXPECT_EQ(original[index].start_index, fetched[index].start_index);
    EXPECT_EQ(original[index].last_index, fetched[index].last_index);
    EXPECT_EQ(original[index].record_count, fetched[index].record_count);
    EXPECT_EQ(original[index].bytes, fetched[index].bytes);
    EXPECT_EQ(original[index].crc32, fetched[index].crc32);
    EXPECT_EQ(original[index].sha256, fetched[index].sha256);
    EXPECT_EQ(ReadAllBytes(original[index].path), ReadAllBytes(fetched[index].path));
  }
  EXPECT_TRUE(fs::exists(PathJoin(fetched_dir, wal_archive::kManifestFileName)));
  EXPECT_EQ(ReadAllBytes(PathJoin(fixture.archive_dir, wal_archive::kManifestFileName)),
            ReadAllBytes(PathJoin(fetched_dir, wal_archive::kManifestFileName)));

  // 2) 下载下来的目录能通过完整校验，记录内容一致。
  wal_archive::Manifest fetched_manifest;
  ASSERT_TRUE(wal_archive::Verify(fetched_dir, &fetched_manifest, &error)) << error;
  EXPECT_EQ(fetched_manifest.first_index, 1);
  EXPECT_EQ(fetched_manifest.last_index, 4);
  std::vector<wal_archive::RecordInfo> records;
  ASSERT_TRUE(wal_archive::ScanRecords(fetched_dir, 1, 4, &records, &error)) << error;
  ASSERT_EQ(records.size(), 4U);
  for (std::size_t offset = 0; offset < records.size(); offset++) {
    EXPECT_EQ(records[offset].payload, PayloadFor(static_cast<int>(offset) + 1));
  }

  // 3) 前缀为空时，对象键就是文件名。
  const auto flat_prefix_store_root = TempDir("round_trip_flat_store");
  auto flat_store = MakeLocalStore(flat_prefix_store_root);
  ASSERT_NE(flat_store, nullptr);
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, flat_store.get(), "", &error)) << error;
  bool exists = false;
  ASSERT_TRUE(flat_store->Exists(SegmentName(1), &exists, &error)) << error;
  EXPECT_TRUE(exists);
  const auto flat_fetched = TempDir("round_trip_flat_fetched");
  ASSERT_TRUE(wal_archive::FetchFrom(flat_store.get(), "", flat_fetched, &error)) << error;
  EXPECT_EQ(ListOrEmpty(flat_fetched).size(), 2U);
}

TEST(WalArchiveTest, FetchRejectsNonEmptyDirectory) {
  const auto fixture = BuildArchive("fetch_nonempty", 5, 2, 4);
  const auto store_root = TempDir("fetch_nonempty_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  std::string error;
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error)) << error;
  const auto fetched_dir = TempDir("fetch_nonempty_dir");
  ASSERT_TRUE(WriteAllBytes(PathJoin(fetched_dir, "junk.txt"), "junk"));
  EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "n/wal", fetched_dir, &error));
  EXPECT_TRUE(error.find("must be empty") != std::string::npos) << error;
}

TEST(WalArchiveTest, FetchRejectsCorruptedRemoteSegment) {
  const auto fixture = BuildArchive("fetch_corrupt", 5, 2, 4);
  const auto store_root = TempDir("fetch_corrupt_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  std::string error;
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error)) << error;

  // 直接篡改对象存储根目录里的段对象：GetFile 能取到，但 SHA-256 对不上 manifest。
  const auto remote_segment = PathJoin(PathJoin(PathJoin(store_root, "n"), "wal"), SegmentName(1));
  ASSERT_TRUE(fs::exists(remote_segment));
  ASSERT_TRUE(FlipByteAt(remote_segment, 20 + 24));

  const auto fetched_dir = TempDir("fetch_corrupt_dir");
  EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "n/wal", fetched_dir, &error));
  // 适配器在流式下载时就按 size/CRC32 拒绝；即使绕过，SHA-256 也会拒绝。
  EXPECT_TRUE(error.find("sha256") != std::string::npos || error.find("checksum") != std::string::npos ||
              error.find("integrity mismatch") != std::string::npos || error.find("crc32") != std::string::npos)
      << error;
}

TEST(WalArchiveTest, VerifyRejectsTamperedOrMalformedManifest) {
  const auto fixture = BuildArchive("manifest_tamper", 5, 2, 4);
  const auto store_root = TempDir("manifest_tamper_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  std::string error;
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error)) << error;
  const auto manifest_path = PathJoin(fixture.archive_dir, wal_archive::kManifestFileName);
  const auto original = ReadAllBytes(manifest_path);

  // 1) 篡改 sha256 的一个 hex 位：Verify 拒绝。
  auto tampered = original;
  const auto sha_position = tampered.find("sha256=");
  ASSERT_NE(sha_position, std::string::npos);
  const auto hex_position = sha_position + std::string("sha256=").size();
  tampered[hex_position] = tampered[hex_position] == '0' ? '1' : '0';
  ASSERT_TRUE(WriteAllBytes(manifest_path, tampered));
  wal_archive::Manifest manifest;
  EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &manifest, &error));
  EXPECT_TRUE(error.find("manifest mismatch") != std::string::npos) << error;

  // 2) 结构坏的 manifest：解析阶段就拒绝。
  ASSERT_TRUE(WriteAllBytes(manifest_path, "format=1\nsegment_count=2\nfirst_index=1\n"));
  EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &manifest, &error));
  EXPECT_TRUE(error.find("manifest") != std::string::npos) << error;

  ASSERT_TRUE(WriteAllBytes(manifest_path, original));
  ASSERT_TRUE(wal_archive::Verify(fixture.archive_dir, &manifest, &error)) << error;
}

TEST(WalArchiveTest, CopyRefreshesStaleManifest) {
  // 9 条、每段 3 条：活动段是 start=7 的那段；TruncateBefore(6) 归档 index 1..6。
  const auto fixture = BuildArchive("stale_manifest", 9, 3, 6);
  const auto store_root = TempDir("stale_manifest_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  std::string error;
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error)) << error;
  {
    wal_archive::Manifest manifest;
    ASSERT_TRUE(wal_archive::Verify(fixture.archive_dir, &manifest, &error)) << error;
    ASSERT_EQ(manifest.segments.size(), 2U);
    ASSERT_EQ(manifest.last_index, 6);
  }

  // 继续用真实 WalLog 写 + 归档一段：本地 manifest 变成"过期"。
  {
    WalLog log{fixture.wal_dir};
    log.SetSegmentLimits(0, 3);
    log.SetArchiveDir(fixture.archive_dir);
    ASSERT_TRUE(log.Open(&error)) << error;
    WalEntry entry_ten = MakeEntry(10);
    WalEntry entry_eleven = MakeEntry(11);
    ASSERT_TRUE(log.Append(entry_ten, &error)) << error;
    ASSERT_TRUE(log.Append(entry_eleven, &error)) << error;
    ASSERT_TRUE(log.TruncateBefore(9, &error)) << error;
  }
  {
    wal_archive::Manifest manifest;
    EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &manifest, &error));
    EXPECT_TRUE(error.find("manifest mismatch") != std::string::npos) << error;
  }

  // CopyTo 的职责之一就是刷新清单：再 Copy 一次后 Verify/Fetch 都通过，且覆盖 1..9。
  ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error)) << error;
  {
    wal_archive::Manifest manifest;
    ASSERT_TRUE(wal_archive::Verify(fixture.archive_dir, &manifest, &error)) << error;
    ASSERT_EQ(manifest.segments.size(), 3U);
    EXPECT_EQ(manifest.first_index, 1);
    EXPECT_EQ(manifest.last_index, 9);
  }
  const auto fetched_dir = TempDir("stale_manifest_fetched");
  ASSERT_TRUE(wal_archive::FetchFrom(store.get(), "n/wal", fetched_dir, &error)) << error;
  std::vector<wal_archive::RecordInfo> records;
  ASSERT_TRUE(wal_archive::ScanRecords(fetched_dir, 1, 9, &records, &error)) << error;
  EXPECT_EQ(records.size(), 9U);
  EXPECT_EQ(records.back().index, 9);
}

//===----------------------------------------------------------------------===//
// P4c：manifest 反序列化错误路径（表驱动，覆盖 ParseManifestText 每个拒绝分支）
//===----------------------------------------------------------------------===//

namespace {

/** 构造一段合法的 WLS1 段头（reserved 可指定，用于故障注入；CRC 总是重算正确）。 */
auto BuildSegmentHeader(std::uint32_t start_index, std::uint32_t base_term, char reserved = 0) -> std::string {
  std::string header(wal_archive::kSegmentHeaderBytes, '\0');
  bytes::PutU32(header.data(), 0, wal_archive::kSegmentMagic);
  header[4] = static_cast<char>(wal_archive::kSegmentVersion);
  header[5] = reserved;
  header[6] = 0;
  header[7] = 0;
  bytes::PutU32(header.data(), 8, start_index);
  bytes::PutU32(header.data(), 12, base_term);
  bytes::PutU32(header.data(), 16, Crc32(header.data(), 16));
  return header;
}

/** 原地改段头的 start_index（并重算段头 CRC）。 */
auto PatchHeaderStartIndex(const std::string &path, std::uint32_t start_index) -> bool {
  auto content = ReadAllBytes(path);
  if (content.size() < wal_archive::kSegmentHeaderBytes) {
    return false;
  }
  bytes::PutU32(content.data(), 8, start_index);
  bytes::PutU32(content.data(), 16, Crc32(content.data(), 16));
  return WriteAllBytes(path, content);
}

/** 在文件末尾追加原始字节（制造半截记录头等损坏样本）。 */
auto AppendBytes(const std::string &path, const std::string &extra) -> bool {
  std::ofstream output(path, std::ios::binary | std::ios::app);
  output.write(extra.data(), static_cast<std::streamsize>(extra.size()));
  return static_cast<bool>(output);
}

#if !defined(_WIN32)
auto ChmodPath(const std::string &path, mode_t mode) -> bool { return ::chmod(path.c_str(), mode) == 0; }
auto RunningAsRoot() -> bool { return ::geteuid() == 0; }
#endif

}  // namespace

TEST(WalArchiveTest, ParseManifestRejectsMalformedText) {
  const std::string sha = std::string(64, 'a');
  const std::string good_segment =
      "segment=wal-000000001.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 crc32=deadbeef sha256=" +
      sha + "\n";
  const std::string good_header =
      "format=1\nsegment_count=1\nfirst_index=1\nlast_index=3\ntotal_bytes=100\n";
  const std::string good_manifest = good_header + good_segment;

  // 先确认基线文本本身可解析（避免用例把"表本身写错"当成实现错误）。
  {
    wal_archive::Manifest manifest;
    std::string error;
    ASSERT_TRUE(wal_archive::ParseManifest(good_manifest, &manifest, &error)) << error;
    ASSERT_EQ(manifest.segments.size(), 1U);
    EXPECT_EQ(manifest.last_index, 3);
  }

  const std::vector<std::pair<std::string, std::string>> cases = {
      // 缺字段 / 空文本
      {"", "missing required fields"},
      {"format=1\n", "missing required fields"},
      // segment 行字段数 / 字段名 / 文件名
      {good_header + "segment=wal-000000001.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef\n",
       "bad segment line"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + " extra\n",
       "bad segment line"},
      {good_header + "segment=wal-000000001.log record=3 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment field"},
      {good_header + "segment=wal=000001.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment file name"},
      {good_header + "segment=wal-abc.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment file name"},
      {good_header + "segment=wal-1.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "non-canonical segment file name"},
      {good_header + "segment=wal-000000001.log start_index=0 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment start_index"},
      {good_header + "segment=wal-000000002.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "segment file name/start_index mismatch"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=x records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment last_index"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=3 records=0 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment records count"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=5 records=2 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "segment index range is inconsistent"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=3 records=3 base_term=z bytes=100 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment base_term"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=3 records=3 base_term=0 bytes=0 "
                     "crc32=deadbeef sha256=" + sha + "\n",
       "bad segment bytes"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=xyz sha256=" + sha + "\n",
       "bad segment crc32"},
      {good_header + "segment=wal-000000001.log start_index=1 last_index=3 records=3 base_term=0 bytes=100 "
                     "crc32=deadbeef sha256=abc\n",
       "bad segment sha256"},
      // 顶层字段：重复 / 非法 / 未知 / 无 '='
      {"format=1\nformat=1\nsegment_count=0\nfirst_index=0\nlast_index=0\ntotal_bytes=0\n", "duplicate format"},
      {"format=x\nsegment_count=0\nfirst_index=0\nlast_index=0\ntotal_bytes=0\n", "bad format value"},
      {good_header + "segment_count=1\n" + good_segment, "duplicate segment_count"},
      {"format=1\nsegment_count=x\nfirst_index=0\nlast_index=0\ntotal_bytes=0\n", "bad segment_count value"},
      {good_header + "first_index=1\n" + good_segment, "duplicate first_index"},
      {"format=1\nsegment_count=0\nfirst_index=x\nlast_index=0\ntotal_bytes=0\n", "bad first_index value"},
      {good_header + "last_index=3\n" + good_segment, "duplicate last_index"},
      {"format=1\nsegment_count=0\nfirst_index=0\nlast_index=x\ntotal_bytes=0\n", "bad last_index value"},
      {good_header + "total_bytes=100\n" + good_segment, "duplicate total_bytes"},
      {"format=1\nsegment_count=0\nfirst_index=0\nlast_index=0\ntotal_bytes=x\n", "bad total_bytes value"},
      {"format=1\nunknown_field=1\n", "unknown field"},
      {"format=1\ngarbage-line-without-equals\n", "bad field (expected key=value)"},
      // 结构自洽
      {"format=2\nsegment_count=0\nfirst_index=0\nlast_index=0\ntotal_bytes=0\n", "unsupported manifest format"},
      {"format=1\nsegment_count=2\nfirst_index=1\nlast_index=3\ntotal_bytes=100\n" + good_segment,
       "but lists"},
      {"format=1\nsegment_count=2\nfirst_index=1\nlast_index=6\ntotal_bytes=200\n" + good_segment +
           "segment=wal-000000005.log start_index=5 last_index=6 records=2 base_term=0 bytes=100 crc32=deadbeef "
           "sha256=" + sha + "\n",
       "manifest index discontinuity"},
      {"format=1\nsegment_count=0\nfirst_index=1\nlast_index=1\ntotal_bytes=0\n",
       "lists no segments but has a non-empty index range"},
      {"format=1\nsegment_count=1\nfirst_index=2\nlast_index=3\ntotal_bytes=100\n" + good_segment,
       "manifest first_index"},
      {"format=1\nsegment_count=1\nfirst_index=1\nlast_index=4\ntotal_bytes=100\n" + good_segment,
       "manifest last_index"},
      {"format=1\nsegment_count=1\nfirst_index=1\nlast_index=3\ntotal_bytes=999\n" + good_segment,
       "manifest total_bytes"},
  };

  for (std::size_t index = 0; index < cases.size(); ++index) {
    SCOPED_TRACE("case " + std::to_string(index) + ": " + cases[index].second);
    wal_archive::Manifest manifest;
    std::string error;
    EXPECT_FALSE(wal_archive::ParseManifest(cases[index].first, &manifest, &error));
    EXPECT_NE(error.find(cases[index].second), std::string::npos) << "got: " << error;
  }

  // 正向补充：CRLF、空行、空归档 manifest 都必须接受。
  {
    wal_archive::Manifest manifest;
    std::string error;
    std::string crlf;
    for (const char ch : good_manifest) {
      if (ch == '\n') {
        crlf += "\r\n";
      } else {
        crlf.push_back(ch);
      }
    }
    crlf.insert(0, "\r\n");
    EXPECT_TRUE(wal_archive::ParseManifest(crlf, &manifest, &error)) << error;
    EXPECT_TRUE(wal_archive::ParseManifest("format=1\nsegment_count=0\nfirst_index=0\nlast_index=0\ntotal_bytes=0\n",
                                           &manifest, &error))
        << error;
    EXPECT_TRUE(manifest.segments.empty());
  }
}

TEST(WalArchiveTest, ReadOnlyApisRejectBadArgumentsAndCorruptArchives) {
  const auto fixture = BuildArchive("readonly_args", 6, 3, 3);
  std::string error;

  // 输出指针为空：显式失败，不崩溃。
  EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 1, 3, nullptr, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;

  // 非目录 / 不存在 / 空归档。
  const auto file_path = PathJoin(fixture.case_dir, "not-a-dir.log");
  ASSERT_TRUE(WriteAllBytes(file_path, "x"));
  std::vector<wal_archive::SegmentInfo> segments;
  EXPECT_FALSE(wal_archive::ListSegments(file_path, &segments, &error));
  EXPECT_NE(error.find("not a directory"), std::string::npos) << error;
  const auto missing = PathJoin(fixture.case_dir, "missing-archive");
  EXPECT_FALSE(wal_archive::ListSegments(missing, &segments, &error));
  EXPECT_NE(error.find("does not exist"), std::string::npos) << error;

  // ScanRecords 的 index 区间契约。
  std::vector<wal_archive::RecordInfo> records;
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 0, 3, &records, &error));
  EXPECT_FALSE(error.empty());
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 3, 1, &records, &error));
  EXPECT_FALSE(error.empty());
  const auto empty_dir = TempDir("readonly_empty_archive");
  EXPECT_FALSE(wal_archive::ScanRecords(empty_dir, 1, 1, &records, &error));
  EXPECT_NE(error.find("empty"), std::string::npos) << error;
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 1, 99, &records, &error));
  EXPECT_NE(error.find("is not covered"), std::string::npos) << error;

  // 段损坏时 ScanRecords 失败且清空输出。
  ASSERT_EQ(ListOrEmpty(fixture.archive_dir).size(), 1U);
  const auto segment_path = PathJoin(fixture.archive_dir, SegmentName(1));
  ASSERT_TRUE(FlipByteAt(segment_path, 20 + 24));
  EXPECT_FALSE(wal_archive::ScanRecords(fixture.archive_dir, 1, 3, &records, &error));
  EXPECT_TRUE(records.empty());
  EXPECT_FALSE(error.empty());
}

TEST(WalArchiveTest, RejectsCorruptSegmentShapesAndSizes) {
  std::string error;
  std::vector<wal_archive::SegmentInfo> segments;

  // 1) reserved 非零。
  {
    const auto fixture = BuildArchive("corrupt_reserved", 6, 3, 3);
    const auto segment_path = PathJoin(fixture.archive_dir, SegmentName(1));
    ASSERT_TRUE(WriteAllBytes(segment_path, [&] {
      auto content = ReadAllBytes(segment_path);
      content[5] = 1;
      bytes::PutU32(content.data(), 16, Crc32(content.data(), 16));
      return content;
    }()));
    EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error));
    EXPECT_NE(error.find("reserved bytes must be zero"), std::string::npos) << error;
  }

  // 2) 空段（只有段头，没有记录）。
  {
    const auto dir = TempDir("corrupt_empty_segment");
    ASSERT_TRUE(WriteAllBytes(PathJoin(dir, SegmentName(1)), BuildSegmentHeader(1, 0)));
    EXPECT_FALSE(wal_archive::ListSegments(dir, &segments, &error));
    EXPECT_NE(error.find("empty segment"), std::string::npos) << error;
  }

  // 3) 段头 start_index == 0（文件名同样为 0 以绕过名字一致性检查）。
  {
    const auto dir = TempDir("corrupt_zero_start");
    const auto path = PathJoin(dir, SegmentName(0));
    ASSERT_TRUE(WriteAllBytes(path, BuildSegmentHeader(0, 0)));
    EXPECT_FALSE(wal_archive::ListSegments(dir, &segments, &error));
    EXPECT_NE(error.find("bad segment start_index"), std::string::npos) << error;
  }

  // 4) 尾部半截记录头。
  {
    const auto fixture = BuildArchive("corrupt_tail_header", 6, 3, 3);
    const auto segment_path = PathJoin(fixture.archive_dir, SegmentName(1));
    ASSERT_TRUE(AppendBytes(segment_path, "xyz"));
    EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error));
    EXPECT_NE(error.find("truncated record header"), std::string::npos) << error;
  }

  // 5) 记录头 magic 被破坏。
  {
    const auto fixture = BuildArchive("corrupt_record_header", 6, 3, 3);
    const auto segment_path = PathJoin(fixture.archive_dir, SegmentName(1));
    auto content = ReadAllBytes(segment_path);
    ASSERT_GT(content.size(), wal_archive::kSegmentHeaderBytes + 4);
    content[wal_archive::kSegmentHeaderBytes] = 0;
    ASSERT_TRUE(WriteAllBytes(segment_path, content));
    EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error));
    EXPECT_NE(error.find("bad record header"), std::string::npos) << error;
  }

  // 6) 段内 index 溢出 int32：把 start 挪到 int32 上限并保留多条记录。
  {
    const auto fixture = BuildArchive("corrupt_overflow", 6, 3, 3);
    const auto source_path = PathJoin(fixture.archive_dir, SegmentName(1));
    constexpr std::uint32_t kMaxSegmentStart = 2147483647U;
    const auto target_path = PathJoin(fixture.archive_dir, SegmentName(static_cast<int>(kMaxSegmentStart)));
    ASSERT_TRUE(fs::copy_file(source_path, target_path, fs::copy_options::overwrite_existing));
    ASSERT_TRUE(PatchHeaderStartIndex(target_path, kMaxSegmentStart));
    std::error_code ignored;
    fs::remove(source_path, ignored);
    EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error));
    EXPECT_NE(error.find("overflows int32"), std::string::npos) << error;
  }

  // 7) 段文件命名不合规（非 canonical / 非数字）。
  {
    const auto dir = TempDir("corrupt_names");
    ASSERT_TRUE(WriteAllBytes(PathJoin(dir, "wal-1.log"), BuildSegmentHeader(1, 0)));
    EXPECT_FALSE(wal_archive::ListSegments(dir, &segments, &error));
    EXPECT_NE(error.find("non-canonical segment file name"), std::string::npos) << error;
  }
  {
    const auto dir = TempDir("corrupt_names_non_numeric");
    ASSERT_TRUE(WriteAllBytes(PathJoin(dir, "wal-abcdefghi.log"), BuildSegmentHeader(1, 0)));
    EXPECT_FALSE(wal_archive::ListSegments(dir, &segments, &error));
    EXPECT_NE(error.find("bad segment file name"), std::string::npos) << error;
  }

  // 8) 目录里出现同名前缀的目录（不是 regular file）。
  {
    const auto dir = TempDir("corrupt_entry_directory");
    std::error_code ignored;
    ASSERT_TRUE(fs::create_directories(PathJoin(dir, SegmentName(1)), ignored));
    EXPECT_FALSE(wal_archive::ListSegments(dir, &segments, &error));
    EXPECT_NE(error.find("not a regular file"), std::string::npos) << error;
  }

  // 9) manifest 实测读取错误：manifest 是目录 / 超过大小上限。
  {
    const auto fixture = BuildArchive("corrupt_manifest_is_dir", 6, 3, 3);
    const auto manifest_path = PathJoin(fixture.archive_dir, wal_archive::kManifestFileName);
    std::error_code ignored;
    fs::remove(manifest_path, ignored);
    ASSERT_TRUE(fs::create_directories(manifest_path, ignored));
    wal_archive::Manifest manifest;
    EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &manifest, &error));
    EXPECT_FALSE(error.empty()) << "manifest 是目录时必须报读取错误";
  }
  {
    const auto fixture = BuildArchive("corrupt_manifest_large", 6, 3, 3);
    const auto manifest_path = PathJoin(fixture.archive_dir, wal_archive::kManifestFileName);
    std::string big(300ULL * 1024ULL, 'x');
    ASSERT_TRUE(WriteAllBytes(manifest_path, big));
    wal_archive::Manifest manifest;
    EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &manifest, &error));
    EXPECT_NE(error.find("larger than"), std::string::npos) << error;
  }
}

TEST(WalArchiveTest, CopyAndFetchRejectBadInputs) {
  const auto fixture = BuildArchive("copyfetch_errors", 6, 3, 3);
  std::string error;

  // CopyTo：空指针 / 空归档 / 非法 prefix。
  EXPECT_FALSE(wal_archive::CopyTo(fixture.archive_dir, nullptr, "n/wal", &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  const auto empty_dir = TempDir("copyfetch_empty");
  const auto store_root = TempDir("copyfetch_store");
  auto store = MakeLocalStore(store_root);
  ASSERT_NE(store, nullptr);
  EXPECT_FALSE(wal_archive::CopyTo(empty_dir, store.get(), "n/wal", &error));
  EXPECT_NE(error.find("nothing to copy"), std::string::npos) << error;
  EXPECT_FALSE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "../escape", &error));
  EXPECT_FALSE(error.empty());

  // CopyTo：上传失败（对象存储根是不可写路径 → PutFile 失败并透传）。
  const auto unusable_root = PathJoin(fixture.case_dir, "unusable-store-root-file");
  ASSERT_TRUE(WriteAllBytes(unusable_root, "x"));
  auto unusable_store = MakeLocalStore(unusable_root);
  ASSERT_NE(unusable_store, nullptr);
  EXPECT_FALSE(wal_archive::CopyTo(fixture.archive_dir, unusable_store.get(), "n/wal", &error));
  EXPECT_NE(error.find("cannot upload wal segment"), std::string::npos) << error;

  // FetchFrom：参数校验。
  const auto local_out = TempDir("copyfetch_out");
  EXPECT_FALSE(wal_archive::FetchFrom(nullptr, "n/wal", local_out, &error));
  EXPECT_NE(error.find("must not be null"), std::string::npos) << error;
  EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "n/wal", "", &error));
  EXPECT_NE(error.find("must not be empty"), std::string::npos) << error;
  EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "../escape", local_out, &error));
  const auto output_file = PathJoin(fixture.case_dir, "output-is-file");
  ASSERT_TRUE(WriteAllBytes(output_file, "x"));
  EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "n/wal", output_file, &error));
  EXPECT_NE(error.find("not a directory"), std::string::npos) << error;

  // FetchFrom：远端 manifest 缺失 / 损坏 / 无段。
  const auto remote_root = TempDir("copyfetch_remote");
  auto remote = MakeLocalStore(remote_root);
  ASSERT_NE(remote, nullptr);
  const auto manifest_key = std::string("n/wal/") + wal_archive::kManifestFileName;
  EXPECT_FALSE(wal_archive::FetchFrom(remote.get(), "n/wal", TempDir("copyfetch_no_manifest"), &error));
  EXPECT_NE(error.find("cannot fetch wal archive manifest"), std::string::npos) << error;

  ASSERT_TRUE(remote->Put(manifest_key, "garbage", 7, &error)) << error;
  EXPECT_FALSE(wal_archive::FetchFrom(remote.get(), "n/wal", TempDir("copyfetch_bad_manifest"), &error));
  EXPECT_NE(error.find("invalid remote wal archive manifest"), std::string::npos) << error;

  wal_archive::Manifest empty_manifest;
  const std::string empty_text = "format=1\nsegment_count=0\nfirst_index=0\nlast_index=0\ntotal_bytes=0\n";
  ASSERT_TRUE(remote->Put(manifest_key, empty_text.data(), empty_text.size(), &error)) << error;
  EXPECT_FALSE(wal_archive::FetchFrom(remote.get(), "n/wal", TempDir("copyfetch_empty_manifest"), &error));
  EXPECT_NE(error.find("lists no segments"), std::string::npos) << error;

  // FetchFrom：manifest 列了段但远端对象缺失。
  const std::string sha = std::string(64, '0');
  const std::string missing_segment_text =
      "format=1\nsegment_count=1\nfirst_index=1\nlast_index=1\ntotal_bytes=25\n"
      "segment=wal-000000001.log start_index=1 last_index=1 records=1 base_term=0 bytes=25 crc32=deadbeef sha256=" +
      sha + "\n";
  ASSERT_TRUE(remote->Put(manifest_key, missing_segment_text.data(), missing_segment_text.size(), &error)) << error;
  EXPECT_FALSE(wal_archive::FetchFrom(remote.get(), "n/wal", TempDir("copyfetch_missing_segment"), &error));
  EXPECT_NE(error.find("cannot download wal segment"), std::string::npos) << error;

  // FetchFrom：sha256 与 manifest 不一致（size/CRC32 都对得上，最后一道完整性校验拒绝）。
  const std::string fake_segment = BuildSegmentHeader(1, 0) + std::string("0123456789");
  const auto fake_sha_mismatch_text =
      "format=1\nsegment_count=1\nfirst_index=1\nlast_index=1\ntotal_bytes=" + std::to_string(fake_segment.size()) +
      "\n" + "segment=wal-000000001.log start_index=1 last_index=1 records=1 base_term=0 bytes=" +
      std::to_string(fake_segment.size()) + " crc32=" + [&] {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "%08x", Crc32(fake_segment.data(), fake_segment.size()));
        return std::string(buffer);
      }() + " sha256=" + sha + "\n";
  ASSERT_TRUE(remote->Put(manifest_key, fake_sha_mismatch_text.data(), fake_sha_mismatch_text.size(), &error))
      << error;
  ASSERT_TRUE(remote->Put("n/wal/wal-000000001.log", fake_segment.data(), fake_segment.size(), &error)) << error;
  EXPECT_FALSE(wal_archive::FetchFrom(remote.get(), "n/wal", TempDir("copyfetch_sha_mismatch"), &error));
  EXPECT_NE(error.find("sha256"), std::string::npos) << error;

  // FetchFrom：下载成功但最终 Verify 失败（段头 start_index 与文件名不一致）。
  const std::string mismatched_segment = BuildSegmentHeader(2, 0);
  const auto mismatched_text =
      "format=1\nsegment_count=1\nfirst_index=1\nlast_index=1\ntotal_bytes=" +
      std::to_string(mismatched_segment.size()) + "\n" +
      "segment=wal-000000001.log start_index=1 last_index=1 records=1 base_term=0 bytes=" +
      std::to_string(mismatched_segment.size()) + " crc32=" + [&] {
        char buffer[16];
        std::snprintf(buffer, sizeof(buffer), "%08x",
                      Crc32(mismatched_segment.data(), mismatched_segment.size()));
        return std::string(buffer);
      }() + " sha256=" +
      wal_archive::Sha256Hex(mismatched_segment.data(), mismatched_segment.size()) + "\n";
  ASSERT_TRUE(remote->Put(manifest_key, mismatched_text.data(), mismatched_text.size(), &error)) << error;
  const auto mismatched_key = "n/wal/wal-000000001.log";
  ASSERT_TRUE(remote->Put(mismatched_key, mismatched_segment.data(), mismatched_segment.size(), &error)) << error;
  EXPECT_FALSE(wal_archive::FetchFrom(remote.get(), "n/wal", TempDir("copyfetch_verify_fail"), &error));
  EXPECT_NE(error.find("failed verification"), std::string::npos) << error;
}

#if !defined(_WIN32)

TEST(WalArchiveTest, PosixPermissionFailuresAreReported) {
  if (RunningAsRoot()) {
    GTEST_SKIP() << "chmod 故障注入在 root 下无效";
  }
  std::vector<wal_archive::SegmentInfo> segments;
  std::string error;

  // 段文件不可读：ListSegments 的 fopen 失败路径。
  {
    const auto fixture = BuildArchive("posix_unreadable_segment", 6, 3, 3);
    const auto segment_path = PathJoin(fixture.archive_dir, SegmentName(1));
    ASSERT_TRUE(ChmodPath(segment_path, 0000));
    EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error));
    EXPECT_NE(error.find("cannot open file"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(segment_path, 0644));
  }

  // 归档目录不可读：目录迭代失败。
  {
    const auto fixture = BuildArchive("posix_unreadable_dir", 6, 3, 3);
    ASSERT_TRUE(ChmodPath(fixture.archive_dir, 0000));
    EXPECT_FALSE(wal_archive::ListSegments(fixture.archive_dir, &segments, &error));
    EXPECT_FALSE(error.empty());
    ASSERT_TRUE(ChmodPath(fixture.archive_dir, 0755));
  }

  // 本地 manifest 不可读：Verify 读取失败（file_size 正常、fopen 失败）。
  {
    const auto fixture = BuildArchive("posix_unreadable_manifest", 6, 3, 3);
    const auto store_root = TempDir("posix_unreadable_manifest_store");
    auto store = MakeLocalStore(store_root);
    ASSERT_NE(store, nullptr);
    // 先用 CopyTo 生成一份真实本地 manifest，再把权限改成不可读。
    ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error)) << error;
    const auto manifest_path = PathJoin(fixture.archive_dir, wal_archive::kManifestFileName);
    wal_archive::Manifest ignored;
    ASSERT_TRUE(wal_archive::Verify(fixture.archive_dir, &ignored, &error)) << error;
    ASSERT_TRUE(ChmodPath(manifest_path, 0000));
    EXPECT_FALSE(wal_archive::Verify(fixture.archive_dir, &ignored, &error));
    EXPECT_NE(error.find("cannot open file"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(manifest_path, 0644));
  }

  // CopyTo：归档目录只读 → 本地 manifest 原子写失败。
  {
    const auto fixture = BuildArchive("posix_copy_manifest_readonly", 6, 3, 3);
    const auto store_root = TempDir("posix_copy_manifest_store");
    auto store = MakeLocalStore(store_root);
    ASSERT_NE(store, nullptr);
    ASSERT_TRUE(ChmodPath(fixture.archive_dir, 0555));
    EXPECT_FALSE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error));
    EXPECT_NE(error.find("cannot write wal archive manifest atomically"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(fixture.archive_dir, 0755));
  }

  // FetchFrom：本地输出目录相关错误（父目录不可搜索 / 目录不可读 / 只读父目录下建子目录）。
  {
    const auto store_root = TempDir("posix_fetch_store");
    auto store = MakeLocalStore(store_root);
    ASSERT_NE(store, nullptr);
    const auto fixture = BuildArchive("posix_fetch_source", 6, 3, 3);
    ASSERT_TRUE(wal_archive::CopyTo(fixture.archive_dir, store.get(), "n/wal", &error)) << error;

    const auto sandbox = TempDir("posix_fetch_sandbox");
    const auto blocked = PathJoin(sandbox, "blocked");
    std::error_code ignored;
    ASSERT_TRUE(fs::create_directories(blocked, ignored));
    ASSERT_TRUE(ChmodPath(blocked, 0000));
    EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "n/wal", PathJoin(blocked, "out"), &error));
    EXPECT_FALSE(error.empty());
    ASSERT_TRUE(ChmodPath(blocked, 0755));

    const auto unreadable = PathJoin(sandbox, "unreadable");
    ASSERT_TRUE(fs::create_directories(unreadable, ignored));
    ASSERT_TRUE(ChmodPath(unreadable, 0000));
    EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "n/wal", unreadable, &error));
    EXPECT_NE(error.find("cannot inspect local output directory"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(unreadable, 0755));

    const auto readonly_parent = PathJoin(sandbox, "readonly");
    ASSERT_TRUE(fs::create_directories(readonly_parent, ignored));
    ASSERT_TRUE(ChmodPath(readonly_parent, 0555));
    EXPECT_FALSE(wal_archive::FetchFrom(store.get(), "n/wal", PathJoin(readonly_parent, "out"), &error));
    EXPECT_NE(error.find("cannot create local output directory"), std::string::npos) << error;
    ASSERT_TRUE(ChmodPath(readonly_parent, 0755));
  }
}

#endif  // !defined(_WIN32)

}  // namespace

}  // namespace bustub::replication
