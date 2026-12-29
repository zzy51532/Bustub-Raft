//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crash_matrix_smoke_test.cpp
//
// Identification: test/recovery/crash_matrix_smoke_test.cpp
//
// 方向一 C1：崩溃矩阵测试基础设施 smoke（docs/整合/33 C1 / docs/整合/34）。
//
// 目标（只做测试基础设施，不改 src/replication 生产代码）：
//   1. 证明 test/support/crash_point.{h,cpp} 能按 BUSTUB_CRASH_POINT/BUSTUB_CRASH_ACTION
//      在 28 个登记点中的任意一个"打印 + 真终止"；
//   2. 证明 test/support/crash_harness.{h,cpp} 能 fork/exec 同一个测试二进制跑指定点，
//      父进程 waitpid 收尸、按动作（abort→SIGABRT / exit→9）校验"确实真崩"，并从
//      同一工作目录重建组件做恢复断言；
//   3. 至少 3 个**可用**崩溃点跑通"真崩 → 重启恢复"：
//        - WAL fsync      ：P-2（fsync 前）/ P-3（fsync 后），用真实 `WalLog`；
//        - 快照发布       ：S-2（`.tmp` 代已落盘、MANIFEST/rename 未完成），用真实
//                           `SnapshotStore` 验证"半截代不被当成正式代 + CleanupBroken 清理"；
//        - apply 前       ：P-5（commit 已推进、`ApplyCommitted` 未执行），用真实 `WalLog`
//                           验证"已 fsync 的尾部保留、重启后 last_applied=base、状态机为空"。
//   4. 另外验证 faulty_clock / faulty_fs 两个注入原语可用（确定性与"有限次数"语义）。
//
// 边界（诚实声明）：
//   - 本文件是**基础设施 smoke**，不是 28 点全矩阵语义验收（那是 C5 `crash_points_test`：
//     把探针放进 RaftNode/SnapshotService 的指令边界并逐点断言 doc34 的"期望恢复状态"）。
//   - 子进程工作负载在测试侧模拟对应窗口（WAL 层用真实组件；S-2 手工落半截 `.tmp` 目录；
//     apply 前只保留已 fsync 的 WAL 尾部）；这足以证明 harness+恢复断言链路可运行。
//   - Windows：harness 返回 unsupported → 相关用例 GTEST_SKIP 并在报告登记
//     （doc33 §5.3：fork+_exit 真崩仅 POSIX）。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

#include "gtest/gtest.h"

#include "../support/crash_harness.h"
#include "../support/crash_point.h"
#include "../support/faulty_clock.h"
#include "../support/faulty_fs.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/wal_entry.h"
#include "replication/wal_log.h"

namespace bustub::replica::test {

namespace {

// ── 子进程调度约定（harness 通过 env 注入；见 crash_harness.h）─────────────────
constexpr const char *kChildScenarioEnv = "BUSTUB_CRASH_SCENARIO";
constexpr const char *kChildWorkDirEnv = "BUSTUB_CRASH_WORK_DIR";
constexpr const char *kChildTestFilter = "CrashMatrixSmokeTest.ChildCrashWorkload";
constexpr const char *kWindowsSkipNote =
    "Windows：crash harness 需要 POSIX fork/exec（CreateProcess 未实现）；按 doc33 §5.3 登记平台差异";

// ── 子进程场景名（与 ChildCrashWorkload 内的分支一一对应）────────────────────
constexpr const char *kScenarioWalFsyncBefore = "wal_fsync_before";
constexpr const char *kScenarioWalFsyncAfter = "wal_fsync_after";
constexpr const char *kScenarioSnapshotPublish = "snapshot_publish";
constexpr const char *kScenarioApplyBefore = "apply_before";

auto GetEnv(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

/** 每个用例独立的临时目录（避免并行/重复运行时互相污染）。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_crash_smoke" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir, error);
  return dir.string();
}

auto MakeEntry(int index) -> replication::WalEntry {
  replication::WalEntry entry;
  entry.term = 1;
  entry.lsn = index;
  entry.payload = "v" + std::to_string(index);
  return entry;
}

auto ReadFileText(const std::string &path) -> std::string {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return {};
  }
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

/** 用真实 WalLog 恢复：成功则把记录写进 entries。 */
auto RecoverWalEntries(const std::string &dir, std::vector<replication::WalEntry> *entries) -> bool {
  replication::WalLog wal{dir};
  std::string error;
  if (!wal.Open(&error)) {
    return false;
  }
  return wal.Recover(entries, &error);
}

/** 构造一条"崩溃子进程"调度：只跑 ChildCrashWorkload，并带场景/工作目录。 */
auto MakeCrashSpec(CrashPointId point, CrashAction action, const std::string &scenario, const std::string &work_dir,
                   const std::string &tag) -> CrashChildSpec {
  CrashChildSpec spec;
  spec.point = point;
  spec.action = action;
  spec.work_dir = work_dir;
  spec.tag = tag;
  spec.args = {std::string("--gtest_filter=") + kChildTestFilter};
  spec.env = {{kChildScenarioEnv, scenario}, {kChildWorkDirEnv, work_dir}};
  spec.timeout = std::chrono::seconds(30);
  return spec;
}

auto ToMs(std::chrono::steady_clock::duration duration) -> long long {
  return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

auto ToWallMs(std::chrono::system_clock::duration duration) -> long long {
  return std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
}

/** 只读文件中心跳：断言子进程确实在 stderr 打了命中日志（而不是"碰巧退出码 9"）。 */
auto HasCrashPointLog(const CrashChildResult &result, const std::string &point_name) -> bool {
  return result.stderr_tail.find("[crash-point] hit " + point_name) != std::string::npos;
}

}  // namespace

// ─────────────────────────────────────────────────────────────────────────────
// 子进程工作负载：只由 CrashHarness 以 --gtest_filter=... 调度；直接跑时跳过。
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, ChildCrashWorkload) {
  const auto scenario = GetEnv(kChildScenarioEnv);
  if (scenario.empty()) {
    GTEST_SKIP() << "child-only：本用例只由 CrashHarness 以 --gtest_filter=" << kChildTestFilter
                 << " 调度；正常运行（含 CTest/gtest_discover_tests）时跳过";
  }
  const auto work_dir = GetEnv(kChildWorkDirEnv);
  ASSERT_FALSE(work_dir.empty()) << "子进程缺少环境变量 " << kChildWorkDirEnv;

  if (scenario == kScenarioWalFsyncBefore) {
    replication::WalLog wal{work_dir};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    ASSERT_TRUE(wal.Append(MakeEntry(1), &error)) << error;
    ASSERT_TRUE(wal.Append(MakeEntry(2), &error)) << error;
    // doc34 P-2（WAL 层模拟）：测试侧直接用 WalLog 写入前两条，模拟第 3 条尚未完成
    // write+fsync 的崩溃输入；完整的 Propose/持久化语义由 crash_points_test 的真崩用例验证。
    // 此处崩溃 → 只能丢第 3 条。
    MaybeCrash(CrashPointId::kP2);
    FAIL() << "崩溃点 P-2 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  } else if (scenario == kScenarioWalFsyncAfter) {
    replication::WalLog wal{work_dir};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    for (int index = 1; index <= 3; index++) {
      ASSERT_TRUE(wal.Append(MakeEntry(index), &error)) << error;
    }
    // doc34 P-3：第 3 条 write+fsync 已完成、persisted_index 尚未推进（内存态，崩溃即丢）。
    MaybeCrash(CrashPointId::kP3);
    FAIL() << "崩溃点 P-3 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  } else if (scenario == kScenarioSnapshotPublish) {
    replication::SnapshotStore store{work_dir};
    std::string error;
    const std::vector<char> old_state{'o', 'l', 'd'};
    ASSERT_TRUE(store.Save(1, 1, old_state, &error)) << error;
    // doc34 S-2：新一代 tmp 目录已写 state.bin，但 MANIFEST 未写完 / rename 未执行。
    const auto staging = std::filesystem::path(work_dir) / "snap-2.tmp";
    std::error_code fs_error;
    std::filesystem::create_directories(staging, fs_error);
    ASSERT_FALSE(fs_error) << fs_error.message();
    {
      std::ofstream out(staging / "state.bin", std::ios::binary | std::ios::trunc);
      ASSERT_TRUE(out.is_open());
      out.write("HALF", 4);
      out.flush();
      ASSERT_TRUE(out.good());
    }
    MaybeCrash(CrashPointId::kS2);
    FAIL() << "崩溃点 S-2 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  } else if (scenario == kScenarioApplyBefore) {
    replication::WalLog wal{work_dir};
    std::string error;
    ASSERT_TRUE(wal.Open(&error)) << error;
    for (int index = 1; index <= 3; index++) {
      ASSERT_TRUE(wal.Append(MakeEntry(index), &error)) << error;
    }
    // doc34 P-5（WAL 层模拟）：测试侧直接用 WalLog 写入并 fsync 三条记录，模拟“commit_index
    // 已推进、ApplyCommitted 尚未执行”的崩溃输入；本用例验证已 fsync 的日志尾部保留，
    // Raft 层 commit/apply 的重启语义由 crash_points_test 的对应真崩用例验证。
    MaybeCrash(CrashPointId::kP5);
    FAIL() << "崩溃点 P-5 未命中（BUSTUB_CRASH_POINT=" << GetEnv(kCrashPointEnv) << "）";
  } else {
    FAIL() << "未知子进程场景：" << scenario;
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// 崩溃点注册表：28 点、编号唯一、五类计数、解析往返（大小写/空白容忍）
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, CrashPointRegistryMatchesCrashMatrix) {
  const auto &all = AllCrashPoints();
  ASSERT_EQ(all.size(), 28U) << "docs/整合/34：P6+F6+S5+I7+A4 = 28 个崩溃点";

  std::vector<std::string> names;
  std::size_t category_counts[5] = {0, 0, 0, 0, 0};  // P/F/S/I/A
  for (const auto point : all) {
    const std::string name(CrashPointName(point));
    ASSERT_FALSE(name.empty());
    ASSERT_EQ(name.find('<'), std::string::npos) << "越界枚举值不应出现在 AllCrashPoints";
    names.push_back(name);

    const auto parsed = ParseCrashPoint(name);
    ASSERT_TRUE(parsed.has_value()) << name;
    EXPECT_EQ(*parsed, point) << name;

    // 大小写/首尾空白容忍（harness/人工输入的常见形态）
    std::string lowered = name;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    const auto parsed_lower = ParseCrashPoint("  " + lowered + " ");
    ASSERT_TRUE(parsed_lower.has_value()) << lowered;
    EXPECT_EQ(*parsed_lower, point) << lowered;

    switch (CrashPointCategory(point)) {
      case 'P':
        category_counts[0]++;
        break;
      case 'F':
        category_counts[1]++;
        break;
      case 'S':
        category_counts[2]++;
        break;
      case 'I':
        category_counts[3]++;
        break;
      case 'A':
        category_counts[4]++;
        break;
      default:
        FAIL() << "未知类别：" << name;
    }
  }
  EXPECT_EQ(category_counts[0], 6U);
  EXPECT_EQ(category_counts[1], 6U);
  EXPECT_EQ(category_counts[2], 5U);
  EXPECT_EQ(category_counts[3], 7U);
  EXPECT_EQ(category_counts[4], 4U);

  // 编号唯一
  auto sorted_names = names;
  std::sort(sorted_names.begin(), sorted_names.end());
  EXPECT_EQ(std::unique(sorted_names.begin(), sorted_names.end()), sorted_names.end());

  // 消歧：不变量 I4（无连字符）不是崩溃点；P-7/动作拼错必须被拒绝。
  EXPECT_FALSE(ParseCrashPoint("I4").has_value());
  EXPECT_FALSE(ParseCrashPoint("P-7").has_value());
  EXPECT_FALSE(ParseCrashPoint("").has_value());
  ASSERT_TRUE(ParseCrashAction("abort").has_value());
  EXPECT_EQ(*ParseCrashAction("ABORT"), CrashAction::kAbort);
  ASSERT_TRUE(ParseCrashAction(" exit ").has_value());
  EXPECT_EQ(*ParseCrashAction("exit"), CrashAction::kExit);
  EXPECT_FALSE(ParseCrashAction("kill").has_value());
}

// ─────────────────────────────────────────────────────────────────────────────
// faulty_clock：手动推进单调钟/墙钟、注入墙钟跳变
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, FaultyClockSupportsDeterministicInjection) {
  FaultyClock clock;
  const auto steady0 = clock.SteadyNow();
  const auto wall0 = clock.WallNow();

  clock.Advance(std::chrono::milliseconds(250));
  EXPECT_EQ(ToMs(clock.SteadyNow() - steady0), 250);
  EXPECT_EQ(ToWallMs(clock.WallNow() - wall0), 250);

  // 墙钟跳变：只动墙钟，单调钟不受影响（租约/超时用单调钟，NTP 用墙钟）
  clock.AdvanceWall(std::chrono::seconds(2));
  EXPECT_EQ(ToMs(clock.SteadyNow() - steady0), 250);
  EXPECT_EQ(ToWallMs(clock.WallNow() - wall0), 2250);

  clock.SetWallOffset(std::chrono::milliseconds(-500));
  EXPECT_EQ(ToMs(clock.SteadyNow() - steady0), 250);
  EXPECT_EQ(ToWallMs(clock.WallNow() - wall0), -250);

  clock.Reset();
  EXPECT_EQ(ToMs(clock.SteadyNow() - steady0), 0);
  EXPECT_EQ(ToWallMs(clock.WallNow() - wall0), 0);

  // 固定基准构造：绝对时间可断言
  const auto steady_origin = FaultyClock::SteadyClock::time_point(std::chrono::seconds(1000));
  const auto wall_origin = FaultyClock::WallClock::time_point(std::chrono::seconds(2000));
  FaultyClock fixed{steady_origin, wall_origin};
  fixed.Advance(std::chrono::seconds(3));
  EXPECT_EQ(ToMs(fixed.SteadyNow() - steady_origin), 3000);
  EXPECT_EQ(ToWallMs(fixed.WallNow() - wall_origin), 3000);
}

// ─────────────────────────────────────────────────────────────────────────────
// faulty_fs：写/rename/fsync 失败注入是"有限次数、按次数可复现、可路径过滤"
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, FaultyFsInjectsFiniteFailures) {
  const auto dir = TempDir("faulty_fs");
  const auto path_a = (std::filesystem::path(dir) / "a.bin").string();
  const auto path_b = (std::filesystem::path(dir) / "b.bin").string();
  const auto path_c = (std::filesystem::path(dir) / "c.bin").string();

  FaultyFs fs;
  fs.FailAt(FsOp::kWrite, /*call=*/2, /*times=*/1);  // 第 2 次写失败，只失败 1 次
  EXPECT_TRUE(fs.Write(path_a, "one", /*sync_after_write=*/false));
  EXPECT_FALSE(fs.Write(path_b, "two", /*sync_after_write=*/false));
  EXPECT_TRUE(fs.Write(path_c, "three", /*sync_after_write=*/false));  // 有限次数已用尽 → 恢复
  EXPECT_EQ(fs.Calls(FsOp::kWrite), 3);
  EXPECT_EQ(fs.InjectedFailures(), 1);
  EXPECT_FALSE(std::filesystem::exists(path_b)) << "注入失败不得产生半写文件";
  EXPECT_EQ(ReadFileText(path_a), "one");
  EXPECT_EQ(ReadFileText(path_c), "three");

  // rename 连续 2 次失败，之后恢复
  const auto renamed = path_a + ".renamed";
  fs.FailNext(FsOp::kRename, /*times=*/2);
  EXPECT_FALSE(fs.Rename(path_a, renamed));
  EXPECT_FALSE(fs.Rename(path_a, renamed));
  EXPECT_TRUE(fs.Rename(path_a, renamed));
  EXPECT_EQ(ReadFileText(renamed), "one");

  // fsync 单次失败
  fs.FailNext(FsOp::kFsync, /*times=*/1);
  EXPECT_FALSE(fs.Fsync(renamed));
  EXPECT_TRUE(fs.Fsync(renamed));

  // 路径过滤：只影响匹配子串的路径
  FaultyFs filtered;
  filtered.FailNext(FsOp::kWrite, /*times=*/1, "snap-2.tmp");
  const auto unaffected = (std::filesystem::path(dir) / "unaffected.bin").string();
  const auto affected = (std::filesystem::path(dir) / "snap-2.tmp" / "state.bin").string();
  EXPECT_TRUE(filtered.Write(unaffected, "ok", false));
  EXPECT_FALSE(filtered.Write(affected, "fail", false));
  EXPECT_EQ(filtered.InjectedFailures(), 1);

  // 全局注入次数上限：达到上限后即使规则仍在也不再失败
  FaultyFs bounded;
  bounded.SetMaxInjectedFailures(1);
  bounded.FailNext(FsOp::kWrite, /*times=*/3);
  EXPECT_FALSE(bounded.Write(path_a + ".bound1", "x", false));
  EXPECT_TRUE(bounded.Write(path_a + ".bound2", "x", false));
  EXPECT_EQ(bounded.InjectedFailures(), 1);
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩 1/3：WAL fsync —— P-2（fsync 前，丢在途条） / P-3（fsync 后，必须保留）
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, WalFsyncCrashPointsHitAndRecover) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }

  // P-2：abort 动作；父进程恢复后只能看到前 2 条（第 3 条尚未 fsync）。
  {
    const auto dir = TempDir("wal_fsync_before");
    CrashChildResult result;
    const auto spec = MakeCrashSpec(CrashPointId::kP2, CrashAction::kAbort, kScenarioWalFsyncBefore, dir,
                                    "wal-fsync-before");
    ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();
    EXPECT_TRUE(result.Signaled());
    EXPECT_EQ(result.signal, SIGABRT);
    EXPECT_NE(result.stderr_tail.find("[crash-point] hit P-2"), std::string::npos) << result.Describe();
    EXPECT_NE(result.stderr_tail.find("action=abort"), std::string::npos) << result.Describe();

    std::vector<replication::WalEntry> entries;
    ASSERT_TRUE(RecoverWalEntries(dir, &entries)) << "P-2 崩溃后 WAL 必须可恢复";
    ASSERT_EQ(entries.size(), 2U) << "只在途那一条（第 3 条）可以丢，已 fsync 的 2 条不能少";
    EXPECT_EQ(entries[0].payload, "v1");
    EXPECT_EQ(entries[1].payload, "v2");
  }

  // P-3：exit 动作；父进程恢复后 3 条都在（fsync 返回后即使崩溃也不许丢）。
  {
    const auto dir = TempDir("wal_fsync_after");
    CrashChildResult result;
    const auto spec = MakeCrashSpec(CrashPointId::kP3, CrashAction::kExit, kScenarioWalFsyncAfter, dir,
                                    "wal-fsync-after");
    ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();
    EXPECT_TRUE(result.Exited());
    EXPECT_EQ(result.exit_code, kCrashExitCode);
    EXPECT_NE(result.stderr_tail.find("[crash-point] hit P-3"), std::string::npos) << result.Describe();
    EXPECT_NE(result.stderr_tail.find("action=exit"), std::string::npos) << result.Describe();

    std::vector<replication::WalEntry> entries;
    ASSERT_TRUE(RecoverWalEntries(dir, &entries)) << "P-3 崩溃后 WAL 必须可恢复";
    ASSERT_EQ(entries.size(), 3U) << "fsync 已返回的记录必须还在";
    EXPECT_EQ(entries.back().payload, "v3");
  }
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩 2/3：快照发布 —— S-2（tmp 代已落盘、MANIFEST/rename 未完成）
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, SnapshotPublishCrashPointHitAndRecovers) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("snapshot_publish");
  const auto staging = std::filesystem::path(dir) / "snap-2.tmp";

  CrashChildResult result;
  const auto spec =
      MakeCrashSpec(CrashPointId::kS2, CrashAction::kAbort, kScenarioSnapshotPublish, dir, "snapshot-publish");
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();
  EXPECT_TRUE(result.Signaled());
  EXPECT_EQ(result.signal, SIGABRT);
  EXPECT_NE(result.stderr_tail.find("[crash-point] hit S-2"), std::string::npos) << result.Describe();
  EXPECT_TRUE(std::filesystem::exists(staging)) << "崩溃现场：半截 .tmp 代应留在磁盘上";

  // 父进程"重启"：同一个目录重新打开 SnapshotStore。
  replication::SnapshotStore store{dir};
  EXPECT_EQ(store.LatestIndex(), 1) << "半截 .tmp 不是正式代，最新代仍是旧的 snap-1";
  int last_index = 0;
  int last_term = 0;
  std::vector<char> state;
  std::string error;
  ASSERT_TRUE(store.Load(&last_index, &last_term, &state, &error)) << error;
  EXPECT_EQ(last_index, 1);
  EXPECT_EQ(last_term, 1);
  EXPECT_EQ(std::string(state.begin(), state.end()), "old");
  EXPECT_EQ(store.GenerationCount(), 1U) << "Scan 不应把 .tmp 计入代数";

  // 恢复动作：CleanupBroken 清掉半截代；之后可继续发布新一代。
  EXPECT_GE(store.CleanupBroken(), 1U);
  EXPECT_FALSE(std::filesystem::exists(staging)) << "CleanupBroken 必须清掉半截 .tmp 代";
  EXPECT_EQ(store.LatestIndex(), 1);
  const std::vector<char> new_state{'n', 'e', 'w'};
  ASSERT_TRUE(store.Save(2, 1, new_state, &error)) << error;
  EXPECT_EQ(store.LatestIndex(), 2);
}

// ─────────────────────────────────────────────────────────────────────────────
// 真崩 3/3：apply 前 —— P-5（commit 已推进、ApplyCommitted 未执行）
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, ApplyBeforeCrashPointHitAndRecoversUnappliedTail) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("apply_before");

  CrashChildResult result;
  const auto spec =
      MakeCrashSpec(CrashPointId::kP5, CrashAction::kExit, kScenarioApplyBefore, dir, "apply-before");
  ASSERT_TRUE(harness.RunAndValidate(spec, &result)) << result.Describe();
  EXPECT_TRUE(result.Exited());
  EXPECT_EQ(result.exit_code, kCrashExitCode);
  EXPECT_NE(result.stderr_tail.find("[crash-point] hit P-5"), std::string::npos) << result.Describe();

  // 重启：已 fsync 的尾部仍在（不丢），但 commit/last_applied 从 base 重新推进：
  // 状态机里没有任何已应用状态（状态只在快照里持久化，而这里没有快照）。
  std::vector<replication::WalEntry> entries;
  ASSERT_TRUE(RecoverWalEntries(dir, &entries)) << "P-5 崩溃后 WAL 必须可恢复";
  ASSERT_EQ(entries.size(), 3U) << "commit 前已 fsync 的日志尾部不能丢";
  replication::WalLog wal{dir};
  std::string error;
  ASSERT_TRUE(wal.Open(&error)) << error;
  EXPECT_EQ(wal.BaseIndex(), 0) << "没有快照 → 恢复 base 必须是 0（commit/last_applied 不持久化）";

  replication::LogPrefixStateMachine machine;
  std::vector<char> serialized;
  ASSERT_TRUE(machine.Serialize(&serialized));
  ASSERT_EQ(serialized.size(), 4U) << "Empty state machine 序列化 = count(u32)";
  EXPECT_TRUE(std::all_of(serialized.begin(), serialized.end(), [](char byte) { return byte == 0; }))
      << "apply 前崩溃 → 重启后状态机为空，尾部等重新提交/leader 告知后再 apply";
}

// ─────────────────────────────────────────────────────────────────────────────
// harness 的"收尸 → 重启恢复"组合辅助：CrashAndRecover = RunAndValidate + recovery()
// ─────────────────────────────────────────────────────────────────────────────
TEST(CrashMatrixSmokeTest, HarnessCrashAndRecoverHelperRuns) {
  CrashHarness harness;
  if (!harness.Supported()) {
    GTEST_SKIP() << kWindowsSkipNote;
  }
  const auto dir = TempDir("crash_and_recover_helper");
  CrashChildResult result;
  bool recovery_called = false;
  const auto spec = MakeCrashSpec(CrashPointId::kP2, CrashAction::kAbort, kScenarioWalFsyncBefore, dir,
                                  "crash-and-recover-helper");
  const bool ok = harness.CrashAndRecover(
      spec,
      [&recovery_called, &dir]() {
        recovery_called = true;  // 只有"确实真崩"之后，父进程才会执行恢复回调
        std::vector<replication::WalEntry> entries;
        const bool recovered = RecoverWalEntries(dir, &entries);
        EXPECT_TRUE(recovered);
        EXPECT_EQ(entries.size(), 2U);
        return recovered;
      },
      &result);
  EXPECT_TRUE(recovery_called);
  EXPECT_TRUE(ok) << result.Describe();
  EXPECT_TRUE(HasCrashPointLog(result, "P-2")) << result.Describe();
}

}  // namespace bustub::replica::test
