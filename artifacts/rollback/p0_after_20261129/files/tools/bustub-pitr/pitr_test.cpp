//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// pitr_test.cpp
//
// Identification: tools/bustub-pitr/pitr_test.cpp
//
// Phase 7 P2b：`bustub-pitr restore` 内核自测（不依赖 gtest、不启动 replicationd）。
//
// 覆盖（任务要求 + 与 scripts/linux/pitr_restore.sh 退出码对齐）：
//   1) --target-index 精确恢复：布局 snap/snap-<N>/、raft/CURRENT、WAL 区间
//      (snapshot, target]、hard_state term/voted_for、PITR_INFO/PITR_WAL_META；
//   2) --snapshot-index 只恢复快照（不重放 WAL）；
//   3) --snapshot-index 钉死 base + --target-index 重放；
//   4) --target-time：WalTimeline 时间→index（含"落在两条记录之间"）、
//      ISO-8601 UTC 参数解析；timeline 由**归档集合**提供（P0-2：
//      manifest 记录 size/crc/index_range/sha256，FetchFrom 校验后使用）；
//   5) 缺 timeline → 明确报错（退出码 3，消息含 timeline，不猜）；--timeline 本地
//      文件可兜底；timeline 损坏（校验和/结构）→ 3；timeline 对象缺失 → 3；
//      半上传（manifest 未发布）→ 明确拒绝；
//   6) 坏归档：WAL 段字节损坏 → 6；快照 state 损坏 → 3；WAL 归档缺失 → 5；
//      归档缺段 → 5；归档提前结束 → 7；
//   7) target == 快照 index → 4；对象存储 URI 不可用 → 2；
//   8) 输出目录非空策略：无 --force → 2（目录保持不动），--force → 0（只覆盖本工具产物）；
//      失败时不留下本次新建的半成品输出目录。
//
// 数据来源：测试自造。WAL 段由真实 `WalLog` 写出、快照由真实 `SnapshotArchiver`
// 上传到本地 `file://` 对象存储（ObjectStore + wal_archive::CopyTo），因此被测代码
// 走的是生产同一条 C++ 路径；CRC/段头/ARCHIVE_META/manifest 全部是真实字节。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "pitr_restore.h"

#include "replication/crc32.h"
#include "replication/file_util.h"
#include "replication/hard_state.h"
#include "replication/object_store.h"
#include "replication/snapshot_archiver.h"
#include "replication/wal_archive.h"
#include "replication/wal_entry.h"
#include "replication/wal_log.h"

namespace {

namespace fs = std::filesystem;

using bustub::pitr::ExitCode;
using bustub::pitr::RestoreOptions;
using bustub::pitr::RestoreReport;
using bustub::pitr::RunRestore;
using bustub::replication::Crc32;
using bustub::replication::HardState;
using bustub::replication::MakeObjectStore;
using bustub::replication::SnapshotArchiver;
using bustub::replication::SnapshotArchiverOptions;
using bustub::replication::WalEntry;
using bustub::replication::WalLog;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const std::string &message) {
  g_checks++;
  if (!condition) {
    g_failures++;
    std::printf("  [CHECK-FAIL] %s\n", message.c_str());
  }
}

auto PathJoin(const std::string &dir, const std::string &name) -> std::string {
  return (fs::path(dir) / name).string();
}

auto ReadText(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::in | std::ios::binary);
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

void WriteText(const std::string &path, const std::string &text) {
  std::ofstream output(path, std::ios::out | std::ios::binary | std::ios::trunc);
  output << text;
}

auto ParseFields(const std::string &text) -> std::map<std::string, std::string> {
  std::map<std::string, std::string> fields;
  std::istringstream input(text);
  std::string line;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    const auto equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    fields[line.substr(0, equals)] = line.substr(equals + 1);
  }
  return fields;
}

auto FieldEquals(const std::map<std::string, std::string> &fields, const std::string &key,
                 const std::string &expected) -> bool {
  const auto it = fields.find(key);
  return it != fields.end() && it->second == expected;
}

auto FieldIntValue(const std::map<std::string, std::string> &fields, const std::string &key, long long *value) -> bool {
  const auto it = fields.find(key);
  if (it == fields.end()) {
    return false;
  }
  char *end = nullptr;
  const long long parsed = std::strtoll(it->second.c_str(), &end, 10);
  if (end == nullptr || *end != '\0') {
    return false;
  }
  *value = parsed;
  return true;
}

auto FileExistsAt(const std::string &path) -> bool {
  std::error_code ignored;
  return fs::is_regular_file(fs::path(path), ignored);
}

auto DirectoryExistsAt(const std::string &path) -> bool {
  std::error_code ignored;
  return fs::is_directory(fs::path(path), ignored);
}

//===----------------------------------------------------------------------===//
// 夹具：真实 WalLog 段 + 真实 SnapshotStore v2 世代 + WalTimeline JSONL
//===----------------------------------------------------------------------===//

/** 每条记录的 Raft term（每 5 条前进 1），让 hard_state term 断言有意义。 */
auto TermFor(int index) -> int { return 1 + (index - 1) / 5; }

constexpr std::int64_t kTimelineBaseMs = 1700000000000LL;  // 2023-11-14T22:13:20Z

/** 时间线里 index 对应的 ts_ms（隔 1 秒一条）。 */
auto TimelineTs(int index) -> std::int64_t { return kTimelineBaseMs + static_cast<std::int64_t>(index) * 1000; }

struct Fixture {
  std::string root;
  std::string store_root;
  std::string store_uri;
  std::string source_wal_dir;
  std::string snapshot_store_dir;
  std::string timeline_path;
  std::string timeline_text;
  int snapshot_index{0};
  int snapshot_term{0};
  int wal_first{1};
  int wal_last{0};
  std::string prefix;  // Publish 时填
};

auto BuildFixture(const std::string &root, int snapshot_index, int wal_first, int wal_last) -> Fixture {
  Fixture fixture;
  fixture.root = root;
  fixture.store_root = PathJoin(root, "object-store");
  fixture.store_uri = fs::absolute(fs::path(fixture.store_root)).string();
  fixture.source_wal_dir = PathJoin(root, "source-wal");
  fixture.snapshot_store_dir = PathJoin(root, "snapshot-store");
  fixture.timeline_path = PathJoin(PathJoin(root, "timeline"), "wal_timeline.jsonl");
  fixture.snapshot_index = snapshot_index;
  fixture.snapshot_term = TermFor(snapshot_index);
  fixture.wal_first = wal_first;
  fixture.wal_last = wal_last;

  // 1) 真实 WalLog 写 WAL 段（start_index = wal_first）。
  {
    std::string error;
    WalLog wal(fixture.source_wal_dir);
    if (wal_first > 1) {
      wal.SetBaseIndex(wal_first - 1);
    }
    Check(wal.Open(&error), "fixture: WalLog::Open failed: " + error);
    std::vector<WalEntry> entries;
    for (int index = wal_first; index <= wal_last; index++) {
      WalEntry entry;
      entry.index = index;
      entry.term = TermFor(index);
      entry.lsn = static_cast<bustub::lsn_t>(index) * 100;
      entry.payload = "k" + std::to_string(index) + "=v" + std::to_string(index);
      entries.push_back(std::move(entry));
    }
    if (!entries.empty()) {
      Check(wal.AppendBatch(entries, &error), "fixture: WalLog::AppendBatch failed: " + error);
    }
  }

  // 2) 真实 SnapshotStore v2 布局：snap-<N>/{MANIFEST,state.bin}。
  {
    const auto generation = PathJoin(fixture.snapshot_store_dir, "snap-" + std::to_string(snapshot_index));
    std::error_code fs_error;
    fs::create_directories(fs::path(generation), fs_error);
    Check(!fs_error, "fixture: cannot create snapshot generation dir: " + fs_error.message());
    std::string state = "pitr-test-snapshot-state@" + std::to_string(snapshot_index);
    state.append(64, static_cast<char>('a' + (snapshot_index % 26)));
    const auto crc = Crc32(state.data(), state.size());
    char crc_text[16];
    std::snprintf(crc_text, sizeof(crc_text), "%08x", crc);
    std::ostringstream manifest;
    manifest << "version=2\n";
    manifest << "last_index=" << snapshot_index << "\n";
    manifest << "last_term=" << fixture.snapshot_term << "\n";
    manifest << "state_bytes=" << state.size() << "\n";
    manifest << "state_crc=" << crc_text << "\n";
    WriteText(PathJoin(generation, "MANIFEST"), manifest.str());
    WriteText(PathJoin(generation, "state.bin"), state);
  }

  // 3) WalTimeline JSONL（ts_ms 单调递增；时间线只描述 WAL 里真实存在的 index）。
  {
    std::ostringstream timeline;
    for (int index = wal_first; index <= wal_last; index++) {
      timeline << "{\"index\":" << index << ",\"term\":" << TermFor(index) << ",\"ts_ms\":" << TimelineTs(index)
               << "}\n";
    }
    fixture.timeline_text = timeline.str();
    std::error_code fs_error;
    fs::create_directories(fs::path(fixture.timeline_path).parent_path(), fs_error);
    WriteText(fixture.timeline_path, fixture.timeline_text);
  }
  return fixture;
}

/**
 * 把夹具发布到 file:// 对象存储的 `<prefix>/snapshots/... + <prefix>/wal/...`。
 *
 * 走生产同一条 C++ 路径：`SnapshotArchiver::ArchiveGeneration` +
 * `wal_archive::CopyTo`（P0-2：timeline 与 WAL 段同一次上传，manifest 记录
 * timeline 指纹并最后发布；不再"手工 Put" timeline）。
 */
auto PublishArchive(const Fixture &fixture, const std::string &prefix, bool with_wal, bool with_timeline,
                    std::string *error) -> bool {
  auto store = MakeObjectStore(fixture.store_uri, error);
  if (store == nullptr) {
    return false;
  }
  SnapshotArchiverOptions options;
  options.key_prefix = prefix;
  SnapshotArchiver archiver(fixture.snapshot_store_dir, store.get(), options);
  if (!archiver.ArchiveGeneration(fixture.snapshot_index, error)) {
    return false;
  }
  if (with_timeline && !with_wal) {
    *error = "test fixture: a timeline can only be published together with a WAL archive";
    return false;
  }
  if (with_wal) {
    const bool ok = with_timeline ? bustub::replication::wal_archive::CopyTo(
                                        fixture.source_wal_dir, fixture.timeline_path, store.get(), prefix + "/wal",
                                        error)
                                  : bustub::replication::wal_archive::CopyTo(fixture.source_wal_dir, store.get(),
                                                                             prefix + "/wal", error);
    if (!ok) {
      return false;
    }
  }
  return true;
}

auto MakeOptions(const Fixture &fixture, const std::string &prefix, const std::string &out_name) -> RestoreOptions {
  RestoreOptions options;
  options.object_store_uri = fixture.store_uri;
  options.archive_prefix = prefix;
  options.out_dir = PathJoin(fixture.root, out_name);
  options.state_machine = "kv";
  return options;
}

//===----------------------------------------------------------------------===//
// P0-2 辅助：归档 manifest 的 timeline 指纹 / 半上传注入
//===----------------------------------------------------------------------===//

/** 夹具 timeline 文本的期望指纹（与 CopyTo 写 manifest 的口径一致）。 */
struct TimelineFingerprint {
  std::uint64_t bytes{0};
  std::uint32_t crc32{0};
  std::string sha256;
  std::uint64_t records{0};
  int first_index{0};
  int last_index{0};
};

auto FingerprintOf(const std::string &timeline_text, int first_index, int last_index) -> TimelineFingerprint {
  TimelineFingerprint fingerprint;
  fingerprint.bytes = static_cast<std::uint64_t>(timeline_text.size());
  fingerprint.crc32 = Crc32(timeline_text.data(), timeline_text.size());
  fingerprint.sha256 = bustub::replication::wal_archive::Sha256Hex(timeline_text.data(), timeline_text.size());
  fingerprint.records = static_cast<std::uint64_t>(last_index - first_index + 1);
  fingerprint.first_index = first_index;
  fingerprint.last_index = last_index;
  return fingerprint;
}

/** 生成 manifest 的 `timeline=...` 行（与 `FormatManifest` 的字段顺序一致）。 */
auto FormatTimelineManifestLine(const TimelineFingerprint &fingerprint) -> std::string {
  char crc_text[16];
  std::snprintf(crc_text, sizeof(crc_text), "%08x", fingerprint.crc32);
  std::ostringstream out;
  out << "timeline=wal_timeline.jsonl bytes=" << fingerprint.bytes << " crc32=" << crc_text
      << " records=" << fingerprint.records << " first_index=" << fingerprint.first_index
      << " last_index=" << fingerprint.last_index << " sha256=" << fingerprint.sha256;
  return out.str();
}

/** 把 manifest 文本里的 `timeline=` 行替换成给的行（没有该行时追加在 total_bytes 之后）。 */
auto ReplaceManifestTimelineLine(const std::string &manifest_text, const std::string &new_line) -> std::string {
  std::istringstream input(manifest_text);
  std::ostringstream output;
  std::string line;
  bool replaced = false;
  while (std::getline(input, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.rfind("timeline=", 0) == 0) {
      output << new_line << "\n";
      replaced = true;
      continue;
    }
    output << line << "\n";
    if (!replaced && line.rfind("total_bytes=", 0) == 0 && manifest_text.find("timeline=") == std::string::npos) {
      output << new_line << "\n";
      replaced = true;
    }
  }
  return output.str();
}

/**
 * 对象存储装饰器：可按 key 后缀注入 `Put` 失败（模拟断网/半上传），其余操作全部
 * 委托真实 `LocalObjectStore`。用于验证"manifest 最后发布 → 半上传不发布"。
 */
class FailingManifestStore final : public bustub::replication::ObjectStore {
 public:
  FailingManifestStore(std::unique_ptr<bustub::replication::ObjectStore> inner, std::string fail_suffix)
      : inner_(std::move(inner)), fail_suffix_(std::move(fail_suffix)) {}

  auto Kind() const -> const char * override { return inner_->Kind(); }
  auto Uri() const -> const std::string & override { return inner_->Uri(); }
  auto Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool override {
    if (ShouldFail(key)) {
      if (error != nullptr) {
        *error = "io error: injected put failure (simulated connection loss): " + key;
      }
      return false;
    }
    return inner_->Put(key, data, size, error);
  }
  auto PutFile(const std::string &key, const std::string &local_path, bustub::replication::ObjectFileInfo *info,
               std::string *error) -> bool override {
    return inner_->PutFile(key, local_path, info, error);
  }
  auto Get(const std::string &key, std::string *data, std::string *error) const -> bool override {
    return inner_->Get(key, data, error);
  }
  auto GetFile(const std::string &key, const std::string &local_path, bustub::replication::ObjectFileInfo *info,
               std::string *error) const -> bool override {
    return inner_->GetFile(key, local_path, info, error);
  }
  auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool override {
    return inner_->Exists(key, exists, error);
  }
  auto List(const std::string &prefix, std::vector<bustub::replication::ObjectInfo> *objects, std::string *error) const
      -> bool override {
    return inner_->List(prefix, objects, error);
  }
  auto Delete(const std::string &key, std::string *error) -> bool override { return inner_->Delete(key, error); }

 private:
  auto ShouldFail(const std::string &key) const -> bool {
    return key.size() >= fail_suffix_.size() &&
           key.compare(key.size() - fail_suffix_.size(), fail_suffix_.size(), fail_suffix_) == 0;
  }

  std::unique_ptr<bustub::replication::ObjectStore> inner_;
  std::string fail_suffix_;
};

//===----------------------------------------------------------------------===//
// 断言
//===----------------------------------------------------------------------===//

auto ExpectedHardStateTerm(const Fixture &fixture, int target) -> int {
  int term = fixture.snapshot_term;
  for (int index = fixture.snapshot_index + 1; index <= target; index++) {
    // 只有真实存在的记录（>= wal_first）才参与 max；区间内缺失记录已由被测代码拒绝。
    if (index >= fixture.wal_first && index <= fixture.wal_last) {
      term = std::max(term, TermFor(index));
    }
  }
  return term;
}

/** 回读 `<out>/raft`：CURRENT.base_index、段连续性、记录 index 区间精确。 */
void CheckRestoredWal(const std::string &raft_dir, int snapshot_index, int first_expected, int last_expected) {
  const auto current_fields = ParseFields(ReadText(PathJoin(raft_dir, "CURRENT")));
  long long base = 0;
  Check(FieldIntValue(current_fields, "base_index", &base) && base == snapshot_index,
        "raft/CURRENT base_index must equal snapshot index=" + std::to_string(snapshot_index));

  std::vector<bustub::replication::wal_archive::SegmentInfo> segments;
  std::string error;
  if (first_expected > last_expected) {
    // 快照-only：只允许一个空的 WLS1 活动段（20B 段头，0 条记录）。
    std::error_code fs_error;
    int segment_count = 0;
    for (const auto &entry : fs::directory_iterator(fs::path(raft_dir), fs_error)) {
      const auto name = entry.path().filename().string();
      if (name.rfind("wal-", 0) != 0 || entry.path().extension() != ".log") {
        continue;
      }
      segment_count++;
      std::error_code size_error;
      const auto size = fs::file_size(entry.path(), size_error);
      Check(!size_error && size == bustub::replication::wal_archive::kSegmentHeaderBytes,
            "snapshot-only WAL segment must be header-only: " + name);
    }
    Check(segment_count == 1, "snapshot-only restore should leave exactly 1 empty active segment");
    return;
  }
  Check(bustub::replication::wal_archive::ListSegments(raft_dir, &segments, &error),
        "restored WAL must pass strict wal_archive scan: " + error);
  if (segments.empty()) {
    Check(false, "restored WAL has no segments");
    return;
  }
  Check(static_cast<int>(segments.front().start_index) == first_expected,
        "restored WAL first segment start=" + std::to_string(segments.front().start_index) +
            ", expected " + std::to_string(first_expected));
  Check(static_cast<int>(segments.back().last_index) == last_expected,
        "restored WAL last index=" + std::to_string(segments.back().last_index) +
            ", expected " + std::to_string(last_expected));
  std::vector<bustub::replication::wal_archive::RecordInfo> records;
  Check(bustub::replication::wal_archive::ScanRecords(raft_dir, first_expected, last_expected, &records, &error),
        "restored WAL must contain exactly the replayed index range: " + error);
  bool indexes_exact = records.size() == static_cast<std::size_t>(last_expected - first_expected + 1);
  for (std::size_t offset = 0; indexes_exact && offset < records.size(); offset++) {
    indexes_exact = records[offset].index == first_expected + static_cast<int>(offset);
  }
  Check(indexes_exact, "restored WAL record indexes must be exactly [" + std::to_string(first_expected) + ", " +
                           std::to_string(last_expected) + "]");
}

void CheckHardStateFile(const std::string &path, int expected_term) {
  Check(FileExistsAt(path), "hard_state must exist: " + path);
  HardState hard_state(path);
  std::string error;
  Check(hard_state.Load(&error), "hard_state must load: " + error);
  Check(hard_state.Term() == expected_term, "hard_state term=" + std::to_string(hard_state.Term()) + ", expected " +
                                                std::to_string(expected_term) + ": " + path);
  Check(hard_state.VotedFor() == -1, "hard_state voted_for must be -1: " + path);
  Check(hard_state.Term() >= 0, "hard_state term must not regress below 0: " + path);
}

/** 成功恢复后的完整布局断言（快照布局 / WAL / hard_state / 审计元数据）。 */
void CheckRestoredLayout(const Fixture &fixture, const RestoreOptions &options, const RestoreReport &report,
                         int expected_target, int expected_records, const std::string &expected_mode) {
  const auto out = options.out_dir;
  const auto snapshot_dir = PathJoin(PathJoin(out, "snap"), "snap-" + std::to_string(fixture.snapshot_index));
  Check(FileExistsAt(PathJoin(snapshot_dir, "MANIFEST")) && FileExistsAt(PathJoin(snapshot_dir, "state.bin")),
        "snapshot generation layout must stay snap-<N>/MANIFEST+state.bin");
  Check(!FileExistsAt(PathJoin(out, "snap/MANIFEST")) && !FileExistsAt(PathJoin(out, "snap/state.bin")),
        "snapshot must not be flattened into snap/");

  CheckRestoredWal(PathJoin(out, "raft"), fixture.snapshot_index, fixture.snapshot_index + 1,
                   fixture.snapshot_index + expected_records);
  const int expected_hard_state_term = ExpectedHardStateTerm(fixture, expected_target);
  CheckHardStateFile(PathJoin(out, "hard_state.bin"), expected_hard_state_term);
  CheckHardStateFile(PathJoin(PathJoin(out, "raft"), "hard_state.bin"), expected_hard_state_term);

  const auto info = ParseFields(ReadText(PathJoin(out, "PITR_INFO")));
  Check(FieldEquals(info, "restore_mode", expected_mode), "PITR_INFO restore_mode");
  Check(FieldEquals(info, "snapshot_index", std::to_string(fixture.snapshot_index)), "PITR_INFO snapshot_index");
  Check(FieldEquals(info, "target_index", std::to_string(expected_target)), "PITR_INFO target_index");
  Check(FieldEquals(info, "last_wal_index", std::to_string(expected_target)), "PITR_INFO last_wal_index");
  Check(FieldEquals(info, "records_replayed", std::to_string(expected_records)), "PITR_INFO records_replayed");
  Check(FieldEquals(info, "hard_state_term", std::to_string(expected_hard_state_term)),
        "PITR_INFO hard_state_term");
  Check(FieldEquals(info, "voted_for", "-1"), "PITR_INFO voted_for");
  Check(FieldEquals(info, "state_machine", "kv"), "PITR_INFO state_machine");
  Check(FieldEquals(info, "snapshot_term", std::to_string(report.snapshot_term)), "PITR_INFO snapshot_term");

  const auto wal_meta = ParseFields(ReadText(PathJoin(out, "PITR_WAL_META")));
  Check(FieldEquals(wal_meta, "last_wal_index", std::to_string(expected_target)), "PITR_WAL_META last_wal_index");
  Check(FieldEquals(wal_meta, "last_wal_term", std::to_string(report.target_term)),
        "PITR_WAL_META last_wal_term");
  Check(FieldEquals(wal_meta, "hard_state_term", std::to_string(expected_hard_state_term)),
        "PITR_WAL_META hard_state_term");
  long long segments_emitted = 0;
  Check(FieldIntValue(wal_meta, "segments_emitted", &segments_emitted) &&
            segments_emitted == report.segments_emitted,
        "PITR_WAL_META segments_emitted must match report");
}

/** 失败用例：退出码精确 + 不留下本次新建的半成品输出目录。 */
void CheckFailure(ExitCode actual, ExitCode expected, const std::string &error, const std::string &label,
                  const std::string &out_dir, bool expect_removed) {
  Check(actual == expected, label + ": exit code " + std::to_string(bustub::pitr::ExitCodeValue(actual)) +
                                " != expected " + std::to_string(bustub::pitr::ExitCodeValue(expected)) +
                                " (error: " + error + ")");
  if (expect_removed) {
    Check(!DirectoryExistsAt(out_dir) && !FileExistsAt(out_dir),
          label + ": failed restore must not leave a half-written output directory: " + out_dir);
  }
}

//===----------------------------------------------------------------------===//
// 用例
//===----------------------------------------------------------------------===//

void TestTargetIndexRestore(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-index", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-index", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  Check(code == ExitCode::kOk, "target-index restore should succeed: " + error);
  if (code == ExitCode::kOk) {
    Check(report.snapshot_index == 4 && report.snapshot_term == 1, "report snapshot index/term");
    Check(report.target_index == 8 && report.target_term == 2, "report target index/term");
    Check(report.records_replayed == 4, "report records_replayed");
    Check(report.hard_state_term == 2, "report hard_state_term");
    CheckRestoredLayout(fixture, options, report, 8, 4, "snapshot+truncated_wal");
  }
}

void TestSnapshotOnlyRestore(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-snapshot", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-snapshot", "out");
  options.has_snapshot_index = true;
  options.snapshot_index = 4;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  Check(code == ExitCode::kOk, "snapshot-only restore should succeed: " + error);
  if (code == ExitCode::kOk) {
    Check(report.restore_mode == "snapshot_only", "snapshot-only mode label");
    Check(report.target_index == 4 && report.records_replayed == 0 && report.segments_emitted == 0,
          "snapshot-only target/records/segments");
    CheckRestoredLayout(fixture, options, report, 4, 0, "snapshot_only");
  }
}

void TestPinnedSnapshotWithTarget(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-pinned", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-pinned", "out");
  options.has_snapshot_index = true;
  options.snapshot_index = 4;
  options.has_target_index = true;
  options.target_index = 6;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  Check(code == ExitCode::kOk, "pinned snapshot + target restore should succeed: " + error);
  if (code == ExitCode::kOk) {
    Check(report.records_replayed == 2, "pinned: records_replayed");
    CheckRestoredLayout(fixture, options, report, 6, 2, "snapshot+truncated_wal");
  }
}

void TestTargetEqualSnapshotRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-target-eq", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-target-eq", "out");
  options.has_target_index = true;
  options.target_index = 4;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kTargetNotAfterSnapshot, error, "target == snapshot", options.out_dir, true);
  Check(error.find("must be > snapshot index") != std::string::npos,
        "target<=snapshot error message should explain the constraint: " + error);
}

void TestTargetTimeRestore(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-time", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-time", "out");
  options.has_target_time = true;
  options.target_time_ms = TimelineTs(8);
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  Check(code == ExitCode::kOk, "target-time restore should succeed: " + error);
  if (code == ExitCode::kOk) {
    Check(report.target_index == 8, "target-time must resolve index 8");
    Check(report.timeline_used, "target-time must be resolved through WalTimeline");
    Check(report.resolved_time_ms == TimelineTs(8), "resolved timeline ts_ms");
    CheckRestoredLayout(fixture, options, report, 8, 4, "snapshot+truncated_wal");
    const auto info = ParseFields(ReadText(PathJoin(options.out_dir, "PITR_INFO")));
    Check(FieldEquals(info, "target_time_ms", std::to_string(TimelineTs(8))), "PITR_INFO target_time_ms");
    Check(FieldEquals(info, "resolved_target_time_ms", std::to_string(TimelineTs(8))),
          "PITR_INFO resolved_target_time_ms");
  }
}

void TestTargetTimeBetweenRecords(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-time-between", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-time-between", "out");
  options.has_target_time = true;
  options.target_time_ms = TimelineTs(6) + 500;  // 落在 index 6 与 7 之间 → 取 6
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  Check(code == ExitCode::kOk, "target-time between records should succeed: " + error);
  if (code == ExitCode::kOk) {
    Check(report.target_index == 6, "target-time between records must resolve to index 6");
    CheckRestoredLayout(fixture, options, report, 6, 2, "snapshot+truncated_wal");
  }
}

void TestMissingTimelineRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  // 有快照 + WAL，但故意不归档 timeline。
  const bool published = PublishArchive(fixture, "case-no-timeline", true, false, &error);
  Check(published, "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-no-timeline", "out");
  options.has_target_time = true;
  options.target_time_ms = TimelineTs(8);
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kArchiveInvalid, error, "missing timeline", options.out_dir, true);
  Check(error.find("timeline") != std::string::npos,
        "missing-timeline error must explicitly mention timeline: " + error);
  Check(error.find("refusing to guess") != std::string::npos,
        "missing-timeline error must say it refuses to guess: " + error);

  // --timeline 本地文件可以兜底（同一份时间线）。
  auto retry = options;
  retry.out_dir = PathJoin(root, "out-local-timeline");
  retry.timeline_path = fixture.timeline_path;
  RestoreReport retry_report;
  const auto retry_code = RunRestore(retry, &retry_report, &error);
  Check(retry_code == ExitCode::kOk, "--timeline local fallback should succeed: " + error);
  if (retry_code == ExitCode::kOk) {
    Check(retry_report.target_index == 8, "--timeline fallback resolved index");
  }
}

void TestCorruptTimelineRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-bad-timeline", true, true, &error), "publish archive: " + error);
  {
    auto store = MakeObjectStore(fixture.store_uri, &error);
    Check(store != nullptr, "open object store: " + error);
    const std::string corrupt = "{\"index\":4,\"term\":1,\"ts_ms\":1700000004000}\nthis-is-not-json\n";
    Check(store->Put("case-bad-timeline/wal/wal_timeline.jsonl", corrupt.data(), corrupt.size(), &error),
          "corrupt timeline upload: " + error);
  }
  auto options = MakeOptions(fixture, "case-bad-timeline", "out");
  options.has_target_time = true;
  options.target_time_ms = TimelineTs(8);
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kArchiveInvalid, error, "corrupt timeline", options.out_dir, true);
  Check(error.find("timeline") != std::string::npos, "corrupt-timeline error must mention timeline: " + error);

  // 变体：manifest 的 timeline 指纹被同步改成"与损坏字节一致"（模拟归档生成侧就
  // 带进来一份坏 JSONL）。FetchFrom 的校验和会通过，但严格 JSONL 校验必须拒绝。
  {
    auto store = MakeObjectStore(fixture.store_uri, &error);
    Check(store != nullptr, "open object store: " + error);
    const std::string corrupt = "{\"index\":4,\"term\":1,\"ts_ms\":1700000004000}\nthis-is-not-json\n";
    Check(store->Put("case-bad-timeline/wal/wal_timeline.jsonl", corrupt.data(), corrupt.size(), &error),
          "corrupt timeline upload (consistent variant): " + error);
    std::string manifest_text;
    Check(store->Get("case-bad-timeline/wal/wal_archive.manifest", &manifest_text, &error),
          "read manifest: " + error);
    auto fingerprint = FingerprintOf(corrupt, 4, 4);
    const auto rewritten = ReplaceManifestTimelineLine(manifest_text, FormatTimelineManifestLine(fingerprint));
    Check(rewritten != manifest_text, "manifest timeline line must be rewritten");
    Check(store->Put("case-bad-timeline/wal/wal_archive.manifest", rewritten.data(), rewritten.size(), &error),
          "rewrite manifest: " + error);
  }
  auto corrupt_options = MakeOptions(fixture, "case-bad-timeline", "out-consistent");
  corrupt_options.has_target_time = true;
  corrupt_options.target_time_ms = TimelineTs(8);
  RestoreReport corrupt_report;
  const auto corrupt_code = RunRestore(corrupt_options, &corrupt_report, &error);
  CheckFailure(corrupt_code, ExitCode::kArchiveInvalid, error, "structurally corrupt timeline",
               corrupt_options.out_dir, true);
  Check(error.find("timeline") != std::string::npos,
        "structurally corrupt timeline error must mention timeline: " + error);
  Check(error.find("corrupt") != std::string::npos,
        "structurally corrupt timeline error must say corrupt: " + error);
}

void TestArchiveManifestRecordsTimeline(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-manifest-timeline", true, true, &error), "publish archive: " + error);

  auto store = MakeObjectStore(fixture.store_uri, &error);
  Check(store != nullptr, "open object store: " + error);
  bool exists = false;
  Check(store->Exists("case-manifest-timeline/wal/wal_timeline.jsonl", &exists, &error),
        "stat archived timeline: " + error);
  Check(exists, "archived timeline object must exist");
  std::string manifest_text;
  Check(store->Get("case-manifest-timeline/wal/wal_archive.manifest", &manifest_text, &error),
        "read manifest: " + error);

  bustub::replication::wal_archive::Manifest manifest;
  Check(bustub::replication::wal_archive::ParseManifest(manifest_text, &manifest, &error),
        "parse manifest: " + error);
  Check(manifest.has_timeline, "manifest must record the archived timeline fingerprint");
  const auto expected = FingerprintOf(fixture.timeline_text, 1, 8);
  Check(manifest.timeline.file == "wal_timeline.jsonl", "manifest timeline file name");
  Check(manifest.timeline.bytes == expected.bytes, "manifest timeline bytes");
  Check(manifest.timeline.crc32 == expected.crc32, "manifest timeline crc32");
  Check(manifest.timeline.sha256 == expected.sha256, "manifest timeline sha256");
  Check(manifest.timeline.records == expected.records, "manifest timeline records");
  Check(manifest.timeline.first_index == expected.first_index, "manifest timeline first_index");
  Check(manifest.timeline.last_index == expected.last_index, "manifest timeline last_index");
  Check(manifest_text.find("timeline=wal_timeline.jsonl") != std::string::npos,
        "manifest text must contain the timeline line");
}

void TestMissingTimelineObjectRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-missing-timeline-object", true, true, &error),
        "publish archive: " + error);
  {
    auto store = MakeObjectStore(fixture.store_uri, &error);
    Check(store != nullptr, "open object store: " + error);
    Check(store->Delete("case-missing-timeline-object/wal/wal_timeline.jsonl", &error),
          "delete archived timeline: " + error);
  }
  auto options = MakeOptions(fixture, "case-missing-timeline-object", "out");
  options.has_target_time = true;
  options.target_time_ms = TimelineTs(8);
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kArchiveInvalid, error, "missing timeline object", options.out_dir, true);
  Check(error.find("timeline") != std::string::npos,
        "missing timeline object error must mention timeline: " + error);
  Check(error.find("missing") != std::string::npos || error.find("not found") != std::string::npos,
        "missing timeline object error must say it is missing: " + error);
}

void TestHalfUploadedArchiveRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;

  // 用生产同一条上传路径（ArchiveGeneration + CopyTo），只在 manifest 的 Put 上
  // 注入失败：段与 timeline 都会上传成功，但 manifest 不发布 = 归档集合不完整。
  {
    auto raw_store = MakeObjectStore(fixture.store_uri, &error);
    Check(raw_store != nullptr, "open object store: " + error);
    FailingManifestStore failing_store(std::move(raw_store), "/wal_archive.manifest");
    SnapshotArchiverOptions archive_options;
    archive_options.key_prefix = "case-half-upload";
    SnapshotArchiver archiver(fixture.snapshot_store_dir, &failing_store, archive_options);
    Check(archiver.ArchiveGeneration(fixture.snapshot_index, &error), "snapshot archive: " + error);
    const bool published = bustub::replication::wal_archive::CopyTo(
        fixture.source_wal_dir, fixture.timeline_path, &failing_store, "case-half-upload/wal", &error);
    Check(!published, "half-uploaded CopyTo must fail when the manifest Put is cut off");
    Check(error.find("manifest") != std::string::npos, "half-upload error must mention manifest: " + error);
  }

  // 未发布的集合 → PITR 明确拒绝（缺 manifest = 归档集合不完整）。
  auto options = MakeOptions(fixture, "case-half-upload", "out");
  options.has_target_time = true;
  options.target_time_ms = TimelineTs(8);
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kWalGap, error, "half-uploaded archive", options.out_dir, true);
  Check(error.find("manifest") != std::string::npos,
        "half-uploaded archive error must mention the missing manifest: " + error);

  // 清理半上传对象后按完整生产路径重发：target-time 恢复成功（证明失败原因是
  // "未发布"，而不是"数据不可用"）。
  {
    std::error_code ignored;
    fs::remove_all(fixture.store_root, ignored);
    fs::create_directories(fixture.store_root, ignored);
    Check(PublishArchive(fixture, "case-half-upload", true, true, &error), "republish archive: " + error);
  }
  auto retry = MakeOptions(fixture, "case-half-upload", "out-repaired");
  retry.has_target_time = true;
  retry.target_time_ms = TimelineTs(8);
  RestoreReport retry_report;
  const auto retry_code = RunRestore(retry, &retry_report, &error);
  Check(retry_code == ExitCode::kOk, "republished archive target-time restore: " + error);
  if (retry_code == ExitCode::kOk) {
    Check(retry_report.target_index == 8, "republished archive resolved target index");
    Check(retry_report.timeline_used, "republished archive must use the archived timeline");
    CheckRestoredLayout(fixture, retry, retry_report, 8, 4, "snapshot+truncated_wal");
  }
}

void TestBadWalArchiveRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-bad-wal", true, true, &error), "publish archive: " + error);
  // 破坏远端 WAL 段的段头字节（magic/CRC 覆盖区）。
  const auto segment =
      PathJoin(PathJoin(PathJoin(fixture.store_root, "case-bad-wal"), "wal"), "wal-000000001.log");
  auto data = ReadText(segment);
  Check(!data.empty(), "remote WAL segment should not be empty: " + segment);
  if (data.size() > 6) {
    data[5] = static_cast<char>(data[5] ^ 0xFF);
    WriteText(segment, data);
  }
  auto options = MakeOptions(fixture, "case-bad-wal", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kWalCorrupt, error, "corrupt WAL archive", options.out_dir, true);
}

void TestMissingWalArchiveIsGap(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  // 只归档快照，不归档 WAL。
  Check(PublishArchive(fixture, "case-no-wal", false, false, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-no-wal", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kWalGap, error, "missing WAL archive", options.out_dir, true);
}

void TestWalGapRejected(const std::string &root) {
  // 快照 index=4，WAL 归档从 index=7 开始 → (4, 8] 缺 5/6 两条 → 缺段(5)。
  const auto fixture = BuildFixture(root, 4, 7, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-gap", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-gap", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kWalGap, error, "WAL archive gap", options.out_dir, true);
  Check(error.find("gap") != std::string::npos, "WAL gap error must mention gap: " + error);
}

void TestWalEndsBeforeTargetRejected(const std::string &root) {
  // WAL 归档只到 index=6，target=8 → 提前结束(7)。
  const auto fixture = BuildFixture(root, 4, 1, 6);
  std::string error;
  Check(PublishArchive(fixture, "case-short", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-short", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kWalEndsBeforeTarget, error, "WAL ends before target", options.out_dir, true);
}

void TestBadSnapshotRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-bad-snapshot", true, true, &error), "publish archive: " + error);
  const auto state_path =
      PathJoin(PathJoin(PathJoin(PathJoin(fixture.store_root, "case-bad-snapshot"), "snapshots"), "snap-4"),
               "state.bin");
  auto state = ReadText(state_path);
  Check(!state.empty(), "remote snapshot state.bin should not be empty: " + state_path);
  if (!state.empty()) {
    state[0] = static_cast<char>(state[0] ^ 0xFF);
    WriteText(state_path, state);
  }
  auto options = MakeOptions(fixture, "case-bad-snapshot", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kArchiveInvalid, error, "corrupt snapshot state", options.out_dir, true);
}

void TestOutputDirectoryPolicy(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-force", true, true, &error), "publish archive: " + error);
  auto options = MakeOptions(fixture, "case-force", "out");
  options.has_target_index = true;
  options.target_index = 8;
  std::error_code fs_error;
  fs::create_directories(fs::path(options.out_dir), fs_error);
  WriteText(PathJoin(options.out_dir, "user-file.txt"), "keep me\n");

  RestoreReport report;
  auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kUsage, error, "non-empty output dir without --force", options.out_dir, false);
  Check(FileExistsAt(PathJoin(options.out_dir, "user-file.txt")),
        "failed restore must not delete the user's own file in a pre-existing output dir");

  options.force = true;
  RestoreReport forced_report;
  code = RunRestore(options, &forced_report, &error);
  Check(code == ExitCode::kOk, "--force restore should succeed: " + error);
  if (code == ExitCode::kOk) {
    CheckRestoredLayout(fixture, options, forced_report, 8, 4, "snapshot+truncated_wal");
    Check(FileExistsAt(PathJoin(options.out_dir, "user-file.txt")),
          "--force must only clean this tool's outputs, leaving other files alone");
  }
}

void TestUnsupportedObjectStoreRejected(const std::string &root) {
  RestoreOptions options;
  options.object_store_uri = "s3://bucket/prefix";
  options.archive_prefix = "x";
  options.out_dir = PathJoin(root, "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  std::string error;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kUsage, error, "unsupported object store URI", options.out_dir, true);
  Check(error.find("unusable") != std::string::npos,
        "unsupported object store error should explain the URI is unusable: " + error);
}

void TestCorruptArchiveMetaRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-bad-meta", true, true, &error), "publish archive: " + error);
  // P4c：破坏远端快照归档的提交标记（ARCHIVE_META version 不受支持）→ 必须拒绝恢复。
  const auto meta_path = PathJoin(
      PathJoin(PathJoin(PathJoin(fixture.store_root, "case-bad-meta"), "snapshots"), "snap-4"), "ARCHIVE_META");
  auto meta = ReadText(meta_path);
  const auto version_at = meta.find("version=1");
  Check(!meta.empty() && version_at != std::string::npos, "remote ARCHIVE_META should contain version=1");
  if (version_at != std::string::npos) {
    meta.replace(version_at, std::string("version=1").size(), "version=9");
    WriteText(meta_path, meta);
  }
  auto options = MakeOptions(fixture, "case-bad-meta", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kArchiveInvalid, error, "unsupported ARCHIVE_META version", options.out_dir, true);
}

void TestTamperedWalManifestRejected(const std::string &root) {
  const auto fixture = BuildFixture(root, 4, 1, 8);
  std::string error;
  Check(PublishArchive(fixture, "case-bad-manifest", true, true, &error), "publish archive: " + error);
  // P4c：远端 wal manifest 里**段**的 sha256 被改一位 → FetchFrom 的段校验必须失败（退出码 6）。
  // 注意：manifest 现在也记录 timeline 指纹，这里必须定位到 `segment=` 行之后的 sha256，
  // 否则会命中 timeline 的 sha256（那是"归档集合里的 timeline 损坏" = 退出码 3）。
  const auto manifest_path = PathJoin(PathJoin(PathJoin(fixture.store_root, "case-bad-manifest"), "wal"),
                                      "wal_archive.manifest");
  auto manifest = ReadText(manifest_path);
  const auto segment_at = manifest.find("segment=wal-");
  const auto sha_at = segment_at == std::string::npos
                          ? std::string::npos
                          : manifest.find("sha256=", segment_at);
  Check(!manifest.empty() && sha_at != std::string::npos,
        "remote wal manifest should contain a segment sha256=");
  if (sha_at != std::string::npos) {
    const auto hex_at = sha_at + std::string("sha256=").size();
    manifest[hex_at] = manifest[hex_at] == '0' ? '1' : '0';
    WriteText(manifest_path, manifest);
  }
  auto options = MakeOptions(fixture, "case-bad-manifest", "out");
  options.has_target_index = true;
  options.target_index = 8;
  RestoreReport report;
  const auto code = RunRestore(options, &report, &error);
  CheckFailure(code, ExitCode::kWalCorrupt, error, "tampered wal manifest", options.out_dir, true);
}

void TestParseTargetTime(const std::string &root) {
  (void)root;
  std::int64_t ts = 0;
  Check(bustub::pitr::ParseTargetTime("1704067200000", &ts) && ts == 1704067200000LL,
        "ParseTargetTime: plain milliseconds");
  Check(bustub::pitr::ParseTargetTime("2024-01-01T00:00:00Z", &ts) && ts == 1704067200000LL,
        "ParseTargetTime: ISO-8601 UTC seconds");
  Check(bustub::pitr::ParseTargetTime("2024-01-01T00:00:00.500Z", &ts) && ts == 1704067200500LL,
        "ParseTargetTime: ISO-8601 UTC with millis");
  Check(!bustub::pitr::ParseTargetTime("2024-01-01 00:00:00", &ts), "ParseTargetTime: reject local-time form");
  Check(!bustub::pitr::ParseTargetTime("not-a-time", &ts), "ParseTargetTime: reject garbage");
  Check(!bustub::pitr::ParseTargetTime("", &ts), "ParseTargetTime: reject empty");
}

struct TestCase {
  const char *name;
  void (*function)(const std::string &root);
};

}  // namespace

int main() {
  namespace fs = std::filesystem;
  std::error_code fs_error;
  const auto base = fs::temp_directory_path(fs_error) / "bustub_pitr_test";
  if (fs_error) {
    std::printf("pitr_test: cannot resolve temp directory: %s\n", fs_error.message().c_str());
    return 1;
  }
  fs::remove_all(base, fs_error);
  fs::create_directories(base, fs_error);
  if (fs_error) {
    std::printf("pitr_test: cannot create fixture base '%s': %s\n", base.string().c_str(),
                fs_error.message().c_str());
    return 1;
  }

  const TestCase tests[] = {
      {"target-index-restore", TestTargetIndexRestore},
      {"snapshot-only-restore", TestSnapshotOnlyRestore},
      {"pinned-snapshot-with-target", TestPinnedSnapshotWithTarget},
      {"target-equal-snapshot-rejected", TestTargetEqualSnapshotRejected},
      {"target-time-restore", TestTargetTimeRestore},
      {"target-time-between-records", TestTargetTimeBetweenRecords},
      {"missing-timeline-rejected", TestMissingTimelineRejected},
      {"corrupt-timeline-rejected", TestCorruptTimelineRejected},
      {"archive-manifest-records-timeline", TestArchiveManifestRecordsTimeline},
      {"missing-timeline-object-rejected", TestMissingTimelineObjectRejected},
      {"half-uploaded-archive-rejected", TestHalfUploadedArchiveRejected},
      {"bad-wal-archive-rejected", TestBadWalArchiveRejected},
      {"missing-wal-archive-is-gap", TestMissingWalArchiveIsGap},
      {"wal-gap-rejected", TestWalGapRejected},
      {"wal-ends-before-target-rejected", TestWalEndsBeforeTargetRejected},
      {"bad-snapshot-rejected", TestBadSnapshotRejected},
      {"bad-archive-meta-rejected", TestCorruptArchiveMetaRejected},
      {"tampered-wal-manifest-rejected", TestTamperedWalManifestRejected},
      {"output-directory-policy", TestOutputDirectoryPolicy},
      {"unsupported-object-store-rejected", TestUnsupportedObjectStoreRejected},
      {"parse-target-time", TestParseTargetTime},
  };

  int failed_cases = 0;
  for (const auto &test : tests) {
    const auto root = (base / test.name).string();
    fs::create_directories(root, fs_error);
    g_checks = 0;
    g_failures = 0;
    const auto started = std::chrono::steady_clock::now();
    test.function(root);
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    if (g_failures == 0) {
      std::printf("[PASS] %s (%d checks, %lld ms)\n", test.name, g_checks, static_cast<long long>(elapsed));
    } else {
      failed_cases++;
      std::printf("[FAIL] %s (%d/%d checks failed, %lld ms)\n", test.name, g_failures, g_checks,
                  static_cast<long long>(elapsed));
    }
  }

  const bool keep = std::getenv("BUSTUB_PITR_KEEP_FIXTURES") != nullptr;
  if (!keep) {
    fs::remove_all(base, fs_error);
  } else {
    std::printf("[fixtures] kept at %s\n", base.string().c_str());
  }

  if (failed_cases == 0) {
    std::printf("\nbustub-pitr-test PASSED: %zu/%zu cases\n", sizeof(tests) / sizeof(tests[0]),
                sizeof(tests) / sizeof(tests[0]));
    return 0;
  }
  std::printf("\nbustub-pitr-test FAILED: %d/%zu cases failed\n", failed_cases, sizeof(tests) / sizeof(tests[0]));
  return 1;
}
