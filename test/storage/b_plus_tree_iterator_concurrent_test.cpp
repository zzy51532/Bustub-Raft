//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_iterator_concurrent_test.cpp
//
// IndexIterator tests:
//  1. stable-state Begin()/Begin(k) exactness (including tombstones);
//  2. weak-consistency scans under concurrent structural churn and writers:
//     strictly increasing unique keys, no out-of-range/tombstone keys,
//     every permanent anchor >= start appears exactly once, bounded end;
//  3. a long-lived iterator pinning a leaf while writers merge that leaf;
//  4. empty/out-of-range/all-tombstone Begin/End edge behavior.
//
// The weak-cursor contract intentionally does not require a snapshot.  It
// does require that permanently live keys ahead of the cursor are never
// skipped and that scans always terminate.
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "gtest/gtest.h"
#include "storage/b_plus_tree_test_harness.h"
#include "storage/index/b_plus_tree.h"

namespace bustub {

namespace {

void JoinWorkers(std::vector<std::thread> *threads) {
  for (auto &thread : *threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

template <ssize_t NumTombs>
void ExpectStableRange(IntBPlusTree<NumTombs> &tree, const std::map<int64_t, RID> &model, int64_t start_key,
                       const std::string &label) {
  const auto scan = ScanTree(tree, start_key, std::max<size_t>(4096, model.size() * 2U + 1024U));
  const std::string diff = DiffStableScan(scan, ExpectedFromModel(model, start_key));
  EXPECT_TRUE(diff.empty()) << label << " start=" << start_key << ": " << diff;
}

/**
 * Stable scans with no writer.  Run for NumTombs=0 and NumTombs=2.  Keys that
 * are multiples of 7 are deleted before the concurrent readers begin; in the
 * tombstone mode they remain physically present and must be skipped.
 */
template <ssize_t NumTombs>
void RunStableScanExact() {
  PrintTestHeader("BPlusTreeIteratorConcurrentTest.StableScanExact<" +
                  std::to_string(static_cast<long long>(NumTombs)) + ">");
  IntTreeTestEnv env(64);
  IntBPlusTree<NumTombs> tree("iter_stable", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
  const int64_t key_count = 512;
  std::map<int64_t, RID> model;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed at key " << key;
    model.emplace(key, rid);
  }
  std::vector<int64_t> deleted_keys;
  for (int64_t key = 0; key < key_count; key += 7) {
    tree.Remove(MakeIntKey(key));
    model.erase(key);
    deleted_keys.push_back(key);
  }
  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  const size_t kThreads = 8;
  const size_t scans_per_thread = ScaleTestOps(10);
  FailureSink failures;
  ProgressWatchdog watchdog(std::string("BPlusTreeIteratorConcurrentTest.StableScanExact<") +
                            std::to_string(static_cast<long long>(NumTombs)) +
                            "> seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t tid = 0; tid < kThreads; ++tid) {
    workers.emplace_back([&, tid] {
      auto token = watchdog.Register("scan-" + std::to_string(tid));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(tid + 701)));
      barrier.Wait();
      for (size_t i = 0; i < scans_per_thread; ++i) {
        token.SetStage("scan-" + std::to_string(i));
        token.Tick();
        std::optional<int64_t> start_key;
        switch ((i + tid) % 3U) {
          case 0:
            start_key = std::nullopt;
            break;
          case 1:
            start_key = rng.UniformInt(-16, key_count + 16);
            break;
          default:
            start_key = deleted_keys[static_cast<size_t>(rng.UniformBelow(deleted_keys.size()))];
            break;
        }
        const auto scan = ScanTree(tree, start_key, static_cast<size_t>(key_count) * 2U + 1024U);
        const std::string diff = DiffStableScan(scan, ExpectedFromModel(model, start_key));
        if (!diff.empty()) {
          std::ostringstream out;
          out << "scan-" << tid << " iter=" << i;
          if (start_key.has_value()) {
            out << " start=" << *start_key;
          }
          out << ": " << diff;
          failures.Add(out.str());
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  JoinWorkers(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

TEST(BPlusTreeIteratorConcurrentTest, StableScanExact) {
  RunStableScanExact<0>();
  RunStableScanExact<2>();
}

/**
 * Concurrent structural churn: four writers churn disjoint non-anchor shards
 * with frequent remove/reinsert/duplicate operations while four scanner
 * threads repeatedly invoke Begin()/Begin(k).  Every anchor (every 8th key)
 * is live forever; every scan must return all anchors >= k exactly once,
 * strictly increasing/unique, within [0,511], with RIDs for the key.
 * After joining, the merged current model is checked exactly.
 */
TEST(BPlusTreeIteratorConcurrentTest, ScanDuringStructuralChurn) {
  PrintTestHeader("BPlusTreeIteratorConcurrentTest.ScanDuringStructuralChurn");
  IntTreeTestEnv env(64);
  IntBPlusTree<0> tree("iter_churn", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 3);
  const int64_t key_count = 512;
  const int64_t anchor_stride = 8;
  const size_t kThreads = 8;
  const size_t writer_ops = ScaleTestOps(1400);
  const size_t scan_ops = ScaleTestOps(80);

  std::map<int64_t, RID> baseline;
  std::map<int64_t, RID> writer_models[4];
  std::vector<int64_t> writer_keys[4];
  std::vector<int64_t> anchors;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed at key " << key;
    baseline.emplace(key, rid);
    if (key % anchor_stride == 0) {
      anchors.push_back(key);
    } else {
      const size_t writer = static_cast<size_t>((key / anchor_stride) % 4);
      writer_keys[writer].push_back(key);
      writer_models[writer].emplace(key, rid);
    }
  }
  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, baseline, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  FailureSink failures;
  ProgressWatchdog watchdog("BPlusTreeIteratorConcurrentTest.ScanDuringStructuralChurn seed=" +
                            std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < 4; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(writer + 801)));
      auto &local = writer_models[writer];
      const auto &keys = writer_keys[writer];
      uint32_t next_version = 1;
      barrier.Wait();
      token.SetStage("mixed-churn");
      for (size_t op = 0; op < writer_ops; ++op) {
        const int64_t key = keys[static_cast<size_t>(rng.UniformBelow(keys.size()))];
        const uint64_t roll = rng.UniformBelow(100);
        auto local_it = local.find(key);
        if (roll < 40U) {
          if (local_it == local.end()) {
            const RID rid = MakeTestRid(key, next_version++);
            if (tree.Insert(MakeIntKey(key), rid)) {
              local.emplace(key, rid);
            } else {
              failures.Add("writer-" + std::to_string(writer) + " Insert(absent " + std::to_string(key) +
                           ") returned false");
            }
          } else if (tree.Insert(MakeIntKey(key), MakeTestRid(key, 0x7ffffff0U))) {
            failures.Add("writer-" + std::to_string(writer) + " duplicate Insert(live " + std::to_string(key) +
                         ") returned true");
          }
        } else if (roll < 75U) {
          tree.Remove(MakeIntKey(key));
          if (local_it != local.end()) {
            local.erase(local_it);
          }
        } else {
          std::vector<RID> result(1, RID(4321, 0xbeefU));
          const bool found = tree.GetValue(MakeIntKey(key), &result);
          local_it = local.find(key);
          if (local_it == local.end()) {
            if (found || !result.empty()) {
              failures.Add("writer-" + std::to_string(writer) + " GetValue(absent " + std::to_string(key) +
                           ") wrong");
              break;
            }
          } else if (!found || result.size() != 1 || !(result[0] == local_it->second)) {
            failures.Add("writer-" + std::to_string(writer) + " GetValue(present " + std::to_string(key) +
                         ") mismatch");
            break;
          }
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t scanner = 0; scanner < 4; ++scanner) {
    workers.emplace_back([&, scanner] {
      auto token = watchdog.Register("scanner-" + std::to_string(scanner));
      TestRng rng(TestSeed() ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(scanner + 811)));
      barrier.Wait();
      for (size_t i = 0; i < scan_ops; ++i) {
        token.SetStage("weak-scan-" + std::to_string(i));
        token.Tick();
        std::optional<int64_t> start_key;
        if ((i + scanner) % 2U == 1U) {
          start_key = rng.UniformInt(-16, key_count + 16);
        }
        const auto scan = ScanTree(tree, start_key, static_cast<size_t>(key_count) * 4U + 1024U);
        const std::string diff =
            DiffWeakScan(scan, start_key.has_value(), start_key.value_or(0), 0, key_count - 1, anchors);
        if (!diff.empty()) {
          std::ostringstream out;
          out << "scanner-" << scanner << " iter=" << i;
          if (start_key.has_value()) {
            out << " start=" << *start_key;
          }
          out << ": " << diff;
          failures.Add(out.str());
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  JoinWorkers(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();

  std::map<int64_t, RID> final_model;
  for (const int64_t anchor : anchors) {
    final_model.emplace(anchor, baseline.at(anchor));
  }
  for (size_t writer = 0; writer < 4; ++writer) {
    for (const auto &[key, rid] : writer_models[writer]) {
      final_model.emplace(key, rid);
    }
  }
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, final_model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

/**
 * Long-lived iterator pinning a leaf while a writer deletes a prefix that
 * causes merging/rebalancing of that leaf.  The iterator started at Begin()
 * before the writer starts and is advanced while the writer runs.  Keys 6..15
 * are never deleted and must all appear in order; keys 0..5 may or may not
 * appear depending on the cursor's observation point.  A deadlock (iterator
 * waiting for a page held by the merger, or the merger waiting forever on the
 * iterator's read guard) is caught by the per-thread watchdog.
 */
TEST(BPlusTreeIteratorConcurrentTest, PinnedLeafUnderMerge) {
  PrintTestHeader("BPlusTreeIteratorConcurrentTest.PinnedLeafUnderMerge");
  IntTreeTestEnv env(32);
  IntBPlusTree<0> tree("iter_pin_merge", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
  const int64_t key_count = 16;
  const int64_t deleted_end = 6;
  std::map<int64_t, RID> baseline;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed at key " << key;
    baseline.emplace(key, rid);
  }
  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, baseline, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  FailureSink failures;
  ProgressWatchdog watchdog("BPlusTreeIteratorConcurrentTest.PinnedLeafUnderMerge seed=" +
                            std::to_string(TestSeed()));
  std::atomic<bool> writer_started{false};
  auto iterator = tree.Begin();
  ASSERT_FALSE(iterator.IsEnd());

  std::thread writer([&] {
    auto token = watchdog.Register("deleter");
    writer_started.store(true, std::memory_order_release);
    token.SetStage("remove 0..5 while iterator pins leftmost leaf");
    for (int64_t key = 0; key < deleted_end; ++key) {
      tree.Remove(MakeIntKey(key));
      token.Tick();
    }
    token.SetStage("done");
  });
  while (!writer_started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  // Give the writer a chance to reach the pinned leaf; correctness does not
  // depend on it actually blocking at this exact point.
  std::this_thread::sleep_for(std::chrono::milliseconds(20));

  ScanResult scan;
  scan.ok = false;
  scan.ended = false;
  {
    auto main_token = watchdog.Register("iterator-main");
    const auto end = tree.End();
    size_t steps = 0;
    bool scan_broken = false;
    while (iterator != end) {
      if (iterator.IsEnd()) {
        scan.error = "iterator IsEnd() but != End()";
        scan_broken = true;
        break;
      }
      if (steps >= 4096) {
        scan.error = "iterator exceeded 4096 steps";
        scan_broken = true;
        break;
      }
      auto entry = *iterator;
      scan.entries.emplace_back(entry.first.GetAsInteger(), entry.second);
      ++iterator;
      ++steps;
      main_token.Tick();
      if (steps <= 4U) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    if (!scan_broken) {
      scan.ended = iterator.IsEnd();
      scan.ok = scan.ended;
      if (!scan.ended) {
        scan.error = "iterator stopped but IsEnd() false";
      }
    }
    main_token.SetStage("done");
  }

  writer.join();

  const std::vector<int64_t> anchors = {6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  const std::string weak_diff = DiffWeakScan(scan, false, 0, 0, key_count - 1, anchors);
  EXPECT_TRUE(weak_diff.empty()) << weak_diff;
  EXPECT_TRUE(failures.ok()) << failures.Dump();

  std::map<int64_t, RID> final_model;
  for (int64_t key = deleted_end; key < key_count; ++key) {
    final_model.emplace(key, baseline.at(key));
  }
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, final_model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

template <ssize_t NumTombs>
void RunEmptyAndEdges() {
  PrintTestHeader("BPlusTreeIteratorConcurrentTest.EmptyAndLowerBoundEdges<" +
                  std::to_string(static_cast<long long>(NumTombs)) + ">");
  IntTreeTestEnv env(32);
  IntBPlusTree<NumTombs> tree("iter_edges", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
  const std::map<int64_t, RID> empty_model;

  // Empty tree.
  EXPECT_TRUE(tree.Begin().IsEnd());
  EXPECT_TRUE(tree.Begin(MakeIntKey(0)).IsEnd());
  EXPECT_TRUE(tree.Begin() == tree.End());
  EXPECT_TRUE(tree.Begin(MakeIntKey(12345)) == tree.End());
  const auto empty_scan = ScanTree(tree, std::nullopt, 1024);
  EXPECT_TRUE(empty_scan.ok) << empty_scan.error;
  EXPECT_TRUE(empty_scan.ended);
  EXPECT_TRUE(empty_scan.entries.empty());
  const auto empty_report = CheckTree(tree, env.bpm_.get(), env.comparator_, empty_model, "empty");
  EXPECT_TRUE(empty_report.ok()) << empty_report.ToString();

  // A small non-empty tree with a tombstone in the middle (mode 2 only).
  std::map<int64_t, RID> model;
  for (const int64_t key : {10, 20, 30}) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "insert failed at " << key;
    model.emplace(key, rid);
  }
  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();
  for (const int64_t start : {5, 10, 11, 20, 25, 30, 31}) {
    ExpectStableRange(tree, model, start, "edge-before-delete");
  }
  EXPECT_FALSE(tree.Begin() == tree.End());

  tree.Remove(MakeIntKey(20));
  model.erase(20);
  ExpectStableRange(tree, model, 20, "after-delete-mid");
  ExpectStableRange(tree, model, 21, "after-delete-mid");
  const auto scan_20 = ScanTree(tree, 20, 1024);
  ASSERT_TRUE(scan_20.ok) << scan_20.error;
  ASSERT_FALSE(scan_20.entries.empty());
  EXPECT_EQ(scan_20.entries.front().first, 30);
  EXPECT_TRUE(scan_20.entries.front().second == MakeTestRid(30));

  tree.Remove(MakeIntKey(10));
  tree.Remove(MakeIntKey(30));
  model.clear();
  EXPECT_TRUE(tree.IsEmpty());
  const auto final_scan = ScanTree(tree, std::nullopt, 1024);
  EXPECT_TRUE(final_scan.ok) << final_scan.error;
  EXPECT_TRUE(final_scan.ended);
  EXPECT_TRUE(final_scan.entries.empty());
  EXPECT_TRUE(tree.Begin().IsEnd());
  EXPECT_TRUE(tree.Begin(MakeIntKey(0)).IsEnd());
  EXPECT_TRUE(tree.Begin(MakeIntKey(100)).IsEnd());
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, empty_model, "all-deleted");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

TEST(BPlusTreeIteratorConcurrentTest, EmptyAndLowerBoundEdges) {
  RunEmptyAndEdges<0>();
  RunEmptyAndEdges<2>();
}

}  // namespace

}  // namespace bustub
