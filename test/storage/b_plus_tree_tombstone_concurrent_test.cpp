//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_tombstone_concurrent_test.cpp
//
// Concurrent tombstone tests covering the full NumTombs instantiation set
// (0, 1, 2, 3, -1).  Only public B+ tree / BPM APIs and public page accessors
// are used; -1 maps to a zero tombstone buffer in the current page layout and
// is checked as logically equivalent to the physical-delete mode.
//
//===----------------------------------------------------------------------===//

#include <atomic>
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

void JoinAll(std::vector<std::thread> *threads) {
  for (auto &thread : *threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

inline void AddScanFailure(FailureSink *sink, const std::string &label, size_t iter, std::optional<int64_t> start,
                           const std::string &diff) {
  std::ostringstream out;
  out << label << " iter=" << iter;
  if (start.has_value()) {
    out << " start=" << *start;
  }
  out << ": " << diff;
  sink->Add(out.str());
}

/**
 * All-capacities churn:
 *  - NumTombs in {0,1,2,3,-1};
 *  - 2 writers own disjoint non-anchor shards and mix Insert / Remove /
 *    duplicate Insert / Read-your-writes checks;
 *  - 2 readers read arbitrary keys (anchors exact; dynamic keys must be
 *    absent or return exactly one valid RID for that key);
 *  - 2 scanners read the whole tree/range concurrently and validate the weak
 *    cursor invariants plus permanent anchors;
 *  - 2 observers enforce IsEmpty()==false / root valid / anchors exact.
 *
 * At the end each writer's local model is merged with the anchor model and a
 * full quiescent CheckTree checks structure, tombstones, leaf chain and pins.
 */
template <ssize_t NumTombs>
void RunAllCapacitiesChurn() {
  PrintTestHeader("BPlusTreeTombstoneConcurrentTest.AllCapacitiesChurn<" +
                  std::to_string(static_cast<long long>(NumTombs)) + ">");
  IntTreeTestEnv env(48);
  IntBPlusTree<NumTombs> tree("tomb_churn", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);

  const int64_t key_count = 512;
  const int64_t anchor_stride = 16;
  const size_t kThreads = 8;
  const size_t writer_ops = ScaleTestOps(2200);
  const size_t reader_ops = ScaleTestOps(2500);
  const size_t scan_ops = ScaleTestOps(35);
  const size_t observer_ops = ScaleTestOps(1800);

  std::map<int64_t, RID> baseline;
  std::map<int64_t, RID> shard_models[2];
  std::vector<int64_t> shards[2];
  std::vector<int64_t> anchors;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed at key " << key;
    baseline.emplace(key, rid);
    if (key % anchor_stride == 0) {
      anchors.push_back(key);
    } else {
      const size_t shard = static_cast<size_t>((key / anchor_stride) % 2);
      shards[shard].push_back(key);
      shard_models[shard].emplace(key, rid);
    }
  }

  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, baseline, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  FailureSink failures;
  ProgressWatchdog watchdog(std::string("BPlusTreeTombstoneConcurrentTest.AllCapacitiesChurn<") +
                            std::to_string(static_cast<long long>(NumTombs)) +
                            "> seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < 2; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(writer + 401)));
      auto &local = shard_models[writer];
      const auto &shard = shards[writer];
      uint32_t next_version = 1;
      barrier.Wait();
      token.SetStage("mixed-churn");
      for (size_t op = 0; op < writer_ops; ++op) {
        const int64_t key = shard[static_cast<size_t>(rng.UniformBelow(shard.size()))];
        const uint64_t roll = rng.UniformBelow(100);
        auto local_it = local.find(key);
        if (roll < 45U) {
          if (local_it == local.end()) {
            const RID rid = MakeTestRid(key, next_version++);
            if (tree.Insert(MakeIntKey(key), rid)) {
              local.emplace(key, rid);
            } else {
              failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                           std::to_string(writer) + " Insert(absent " + std::to_string(key) + ") returned false");
            }
          } else if (tree.Insert(MakeIntKey(key), MakeTestRid(key, 0x7ffffff0U))) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                         std::to_string(writer) + " duplicate Insert(live " + std::to_string(key) +
                         ") returned true");
          }
        } else if (roll < 78U) {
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
              failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                           std::to_string(writer) + " GetValue(abs " + std::to_string(key) + ") wrong");
              break;
            }
          } else if (!found || result.size() != 1 || !(result[0] == local_it->second)) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                         std::to_string(writer) + " GetValue(present " + std::to_string(key) + ") mismatch");
            break;
          }
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t reader = 0; reader < 2; ++reader) {
    workers.emplace_back([&, reader] {
      auto token = watchdog.Register("reader-" + std::to_string(reader));
      TestRng rng(TestSeed() ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(reader + 411)));
      barrier.Wait();
      token.SetStage("GetValue");
      for (size_t op = 0; op < reader_ops; ++op) {
        const int64_t key = static_cast<int64_t>(rng.UniformBelow(static_cast<uint64_t>(key_count)));
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(key), &result);
        if (key % anchor_stride == 0) {
          const auto expected = baseline.find(key);
          if (!found || result.size() != 1 || !(result[0] == expected->second)) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                         std::to_string(reader) + " anchor " + std::to_string(key) + " not exact");
            break;
          }
        } else if (!found) {
          if (!result.empty()) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                         std::to_string(reader) + " false GetValue left non-empty result");
            break;
          }
        } else if (result.size() != 1 || result[0].GetPageId() != static_cast<page_id_t>(key) ||
                   result[0].GetSlotNum() >= 1000000U) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                       std::to_string(reader) + " invalid RID for key " + std::to_string(key));
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t scanner = 0; scanner < 2; ++scanner) {
    workers.emplace_back([&, scanner] {
      auto token = watchdog.Register("scanner-" + std::to_string(scanner));
      TestRng rng(TestSeed() ^ (0x94d049bb133111ebULL * static_cast<uint64_t>(scanner + 421)));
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
          AddScanFailure(&failures,
                         "tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " scanner-" +
                             std::to_string(scanner),
                         i, start_key, diff);
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t observer = 0; observer < 2; ++observer) {
    workers.emplace_back([&, observer] {
      auto token = watchdog.Register("observer-" + std::to_string(observer));
      TestRng rng(TestSeed() ^ (0xbf58476d1ce4e5b9ULL * static_cast<uint64_t>(observer + 431)));
      barrier.Wait();
      token.SetStage("IsEmpty/root/anchor");
      for (size_t op = 0; op < observer_ops; ++op) {
        if (tree.IsEmpty()) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " observer-" +
                       std::to_string(observer) + " IsEmpty() true with permanent anchors");
          break;
        }
        if (tree.GetRootPageId() == INVALID_PAGE_ID) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " observer-" +
                       std::to_string(observer) + " root INVALID with permanent anchors");
          break;
        }
        const int64_t anchor = anchors[static_cast<size_t>(rng.UniformBelow(anchors.size()))];
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(anchor), &result);
        if (!found || result.size() != 1 || !(result[0] == baseline.at(anchor))) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " observer-" +
                       std::to_string(observer) + " anchor " + std::to_string(anchor) + " not exact");
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  JoinAll(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();

  std::map<int64_t, RID> final_model;
  for (const int64_t anchor : anchors) {
    final_model.emplace(anchor, baseline.at(anchor));
  }
  for (const auto &[key, rid] : shard_models[0]) {
    final_model.emplace(key, rid);
  }
  for (const auto &[key, rid] : shard_models[1]) {
    final_model.emplace(key, rid);
  }
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, final_model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

TEST(BPlusTreeTombstoneConcurrentTest, AllCapacitiesChurn) {
  RunAllCapacitiesChurn<0>();
  RunAllCapacitiesChurn<1>();
  RunAllCapacitiesChurn<2>();
  RunAllCapacitiesChurn<3>();
  RunAllCapacitiesChurn<-1>();
}

/**
 * Fill tombstone queues and force physical eviction/rebalance under
 * concurrency.  Each writer removes its entire shard and then reinserts it
 * (with fresh RIDs), so every leaf/branch repeatedly crosses tombstone-queue
 * capacity and rebalance thresholds while readers/scanners run concurrently.
 */
template <ssize_t NumTombs>
void RunFullQueueEviction() {
  static_assert(NumTombs > 0, "tombstone-queue eviction test requires NumTombs > 0");
  PrintTestHeader("BPlusTreeTombstoneConcurrentTest.FullQueueEvictionRebalance<" +
                  std::to_string(static_cast<long long>(NumTombs)) + ">");
  IntTreeTestEnv env(48);
  IntBPlusTree<NumTombs> tree("tomb_full_queue", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);

  const int64_t key_count = 512;
  const int64_t anchor_stride = 16;
  const size_t kThreads = 8;
  const size_t cycles = ScaleTestOps(2);
  const size_t reader_ops = ScaleTestOps(3000);
  const size_t scan_ops = ScaleTestOps(40);
  const size_t observer_ops = ScaleTestOps(2000);

  std::map<int64_t, RID> baseline;
  std::map<int64_t, RID> shard_models[2];
  std::vector<int64_t> shards[2];
  std::vector<int64_t> anchors;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed at key " << key;
    baseline.emplace(key, rid);
    if (key % anchor_stride == 0) {
      anchors.push_back(key);
    } else {
      const size_t shard = static_cast<size_t>((key / anchor_stride) % 2);
      shards[shard].push_back(key);
      shard_models[shard].emplace(key, rid);
    }
  }
  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, baseline, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  FailureSink failures;
  ProgressWatchdog watchdog(std::string("BPlusTreeTombstoneConcurrentTest.FullQueueEvictionRebalance<") +
                            std::to_string(static_cast<long long>(NumTombs)) +
                            "> seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < 2; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(writer + 501)));
      auto &local = shard_models[writer];
      const auto &shard = shards[writer];
      local.clear();
      uint32_t next_version = 1;
      barrier.Wait();
      for (size_t cycle = 0; cycle < cycles; ++cycle) {
        token.SetStage("cycle-" + std::to_string(cycle) + "/remove-all");
        std::vector<int64_t> keys = shard;
        rng.Shuffle(&keys);
        for (const int64_t key : keys) {
          tree.Remove(MakeIntKey(key));
          local.erase(key);
          token.Tick();
        }
        token.SetStage("cycle-" + std::to_string(cycle) + "/insert-all");
        rng.Shuffle(&keys);
        for (const int64_t key : keys) {
          const RID rid = MakeTestRid(key, next_version++);
          if (tree.Insert(MakeIntKey(key), rid)) {
            local.emplace(key, rid);
          } else {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                         std::to_string(writer) + " cycle " + std::to_string(cycle) + " Insert(" +
                         std::to_string(key) + ") returned false after remove-all");
          }
          token.Tick();
        }
      }
      token.SetStage("done");
    });
  }

  for (size_t reader = 0; reader < 2; ++reader) {
    workers.emplace_back([&, reader] {
      auto token = watchdog.Register("reader-" + std::to_string(reader));
      TestRng rng(TestSeed() ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(reader + 511)));
      barrier.Wait();
      token.SetStage("GetValue");
      for (size_t op = 0; op < reader_ops; ++op) {
        const int64_t key = static_cast<int64_t>(rng.UniformBelow(static_cast<uint64_t>(key_count)));
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(key), &result);
        if (key % anchor_stride == 0) {
          const auto expected = baseline.find(key);
          if (!found || result.size() != 1 || !(result[0] == expected->second)) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                         std::to_string(reader) + " anchor " + std::to_string(key) + " not exact");
            break;
          }
        } else if (!found) {
          if (!result.empty()) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                         std::to_string(reader) + " false GetValue left non-empty result");
            break;
          }
        } else if (result.size() != 1 || result[0].GetPageId() != static_cast<page_id_t>(key) ||
                   result[0].GetSlotNum() >= 1000000U) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                       std::to_string(reader) + " invalid RID for key " + std::to_string(key));
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t scanner = 0; scanner < 2; ++scanner) {
    workers.emplace_back([&, scanner] {
      auto token = watchdog.Register("scanner-" + std::to_string(scanner));
      TestRng rng(TestSeed() ^ (0x94d049bb133111ebULL * static_cast<uint64_t>(scanner + 521)));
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
          AddScanFailure(&failures,
                         "tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " scanner-" +
                             std::to_string(scanner),
                         i, start_key, diff);
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t observer = 0; observer < 2; ++observer) {
    workers.emplace_back([&, observer] {
      auto token = watchdog.Register("observer-" + std::to_string(observer));
      TestRng rng(TestSeed() ^ (0xbf58476d1ce4e5b9ULL * static_cast<uint64_t>(observer + 531)));
      barrier.Wait();
      token.SetStage("IsEmpty/root/anchor");
      for (size_t op = 0; op < observer_ops; ++op) {
        if (tree.IsEmpty()) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " observer-" +
                       std::to_string(observer) + " IsEmpty() true with permanent anchors");
          break;
        }
        if (tree.GetRootPageId() == INVALID_PAGE_ID) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " observer-" +
                       std::to_string(observer) + " root INVALID with permanent anchors");
          break;
        }
        const int64_t anchor = anchors[static_cast<size_t>(rng.UniformBelow(anchors.size()))];
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(anchor), &result);
        if (!found || result.size() != 1 || !(result[0] == baseline.at(anchor))) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " observer-" +
                       std::to_string(observer) + " anchor " + std::to_string(anchor) + " not exact");
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  JoinAll(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();

  std::map<int64_t, RID> final_model;
  for (const int64_t anchor : anchors) {
    final_model.emplace(anchor, baseline.at(anchor));
  }
  for (const auto &[key, rid] : shard_models[0]) {
    final_model.emplace(key, rid);
  }
  for (const auto &[key, rid] : shard_models[1]) {
    final_model.emplace(key, rid);
  }
  ASSERT_EQ(final_model.size(), static_cast<size_t>(key_count));
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, final_model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

TEST(BPlusTreeTombstoneConcurrentTest, FullQueueEvictionRebalance) {
  RunFullQueueEviction<1>();
  RunFullQueueEviction<2>();
  RunFullQueueEviction<3>();
}

/**
 * Concurrent tombstones + iterators with a permanently deleted prefix.
 * Keys 0..199 are removed before the concurrent phase and are never
 * reinserted; keys 240..255 are permanent anchors; writers only churn
 * 200..239.  Every scan must never yield keys below 200, must skip all
 * tombstones from the dead prefix, and must include every anchor >= start.
 */
template <ssize_t NumTombs>
void RunTombstonesWithConcurrentIterator() {
  static_assert(NumTombs > 0, "tombstone iterator test requires NumTombs > 0");
  PrintTestHeader("BPlusTreeTombstoneConcurrentTest.TombstonesWithConcurrentIterator<" +
                  std::to_string(static_cast<long long>(NumTombs)) + ">");
  IntTreeTestEnv env(48);
  IntBPlusTree<NumTombs> tree("tomb_iterator", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);

  const int64_t key_count = 256;
  const int64_t fixed_deleted_end = 200;
  const size_t kThreads = 8;
  const size_t cycles = ScaleTestOps(3);
  const size_t scan_ops = ScaleTestOps(30);
  std::vector<int64_t> anchors;
  for (int64_t key = 240; key < key_count; ++key) {
    anchors.push_back(key);
  }

  std::map<int64_t, RID> baseline;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed at key " << key;
    baseline.emplace(key, rid);
  }
  for (int64_t key = 0; key < fixed_deleted_end; ++key) {
    tree.Remove(MakeIntKey(key));
    baseline.erase(key);
  }
  const auto prefix_report = CheckTree(tree, env.bpm_.get(), env.comparator_, baseline, "after-fixed-deletes");
  ASSERT_TRUE(prefix_report.ok()) << prefix_report.ToString();

  std::map<int64_t, RID> writer_models[4];
  FailureSink failures;
  ProgressWatchdog watchdog(std::string("BPlusTreeTombstoneConcurrentTest.TombstonesWithConcurrentIterator<") +
                            std::to_string(static_cast<long long>(NumTombs)) +
                            "> seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < 4; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      const int64_t base = 200 + static_cast<int64_t>(writer) * 10;
      const int64_t end = base + 10;
      uint32_t next_version = 1;
      barrier.Wait();
      for (size_t cycle = 0; cycle < cycles; ++cycle) {
        token.SetStage("cycle-" + std::to_string(cycle) + "/remove");
        for (int64_t key = base; key < end; ++key) {
          tree.Remove(MakeIntKey(key));
          writer_models[writer].erase(key);
          token.Tick();
        }
        token.SetStage("cycle-" + std::to_string(cycle) + "/insert");
        // Remove deleted base..end-1; reinsert exactly the same shard in reverse.
        for (int64_t key = end - 1; key >= base; --key) {
          const RID rid = MakeTestRid(key, next_version++);
          if (tree.Insert(MakeIntKey(key), rid)) {
            writer_models[writer][key] = rid;
          } else {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                         std::to_string(writer) + " Insert(" + std::to_string(key) + ") returned false after remove");
          }
          token.Tick();
        }
      }
      token.SetStage("done");
    });
  }

  for (size_t scanner = 0; scanner < 4; ++scanner) {
    workers.emplace_back([&, scanner] {
      auto token = watchdog.Register("scanner-" + std::to_string(scanner));
      TestRng rng(TestSeed() ^ (0xe7037ed1a0b428dbULL * static_cast<uint64_t>(scanner + 601)));
      barrier.Wait();
      for (size_t i = 0; i < scan_ops; ++i) {
        token.SetStage("weak-scan-" + std::to_string(i));
        token.Tick();
        std::optional<int64_t> start_key;
        if ((i + scanner) % 2U == 1U) {
          start_key = rng.UniformInt(-16, key_count + 16);
        }
        const auto scan = ScanTree(tree, start_key, static_cast<size_t>(key_count) * 4U + 1024U);
        // Keys 0..199 are permanently deleted; returning any of them is a
        // tombstone/leaf-chain bug, caught by min_allowed=200.
        const std::string diff =
            DiffWeakScan(scan, start_key.has_value(), start_key.value_or(0), 200, key_count - 1, anchors);
        if (!diff.empty()) {
          AddScanFailure(&failures,
                         "tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " scanner-" +
                             std::to_string(scanner),
                         i, start_key, diff);
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  JoinAll(&workers);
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
  ASSERT_EQ(final_model.size(), static_cast<size_t>(56));  // 40 mutable + 16 anchors
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, final_model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

TEST(BPlusTreeTombstoneConcurrentTest, TombstonesWithConcurrentIterator) {
  RunTombstonesWithConcurrentIterator<1>();
  RunTombstonesWithConcurrentIterator<2>();
  RunTombstonesWithConcurrentIterator<3>();
}

}  // namespace

}  // namespace bustub
