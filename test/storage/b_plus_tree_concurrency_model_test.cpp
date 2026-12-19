//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_concurrency_model_test.cpp
//
// Concurrent correctness tests with a sequential reference model.  These
// tests only use public B+ tree / BufferPoolManager APIs.  Worker threads
// report failures through FailureSink (never through gtest macros), and every
// worker registers with ProgressWatchdog so a deadlock exits non-zero with a
// stage/thread dump instead of hanging CI forever.
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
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
#include "test_util.h"

namespace bustub {

namespace {

void JoinAll(std::vector<std::thread> *threads) {
  for (auto &thread : *threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

/**
 * Read-only exactness: concurrent point lookups, full/range iterators,
 * IsEmpty, GetRootPageId and Begin(key) over an unchanging tree.
 */
TEST(BPlusTreeModelTest, ReadOnlyExactness) {
  PrintTestHeader("BPlusTreeModelTest.ReadOnlyExactness");
  IntTreeTestEnv env(64);
  IntBPlusTree<0> tree("model_readonly", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);

  const int64_t key_count = 2048;
  std::map<int64_t, RID> model;
  for (int64_t key = 0; key < key_count; ++key) {
    RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed at key " << key;
    model.emplace(key, rid);
  }
  const page_id_t initial_root = tree.GetRootPageId();
  ASSERT_NE(initial_root, INVALID_PAGE_ID);
  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  const size_t kThreads = 8;
  const size_t lookup_ops = ScaleTestOps(1200);
  const size_t scan_ops = ScaleTestOps(4);
  const size_t observer_ops = ScaleTestOps(1200);
  const size_t lower_bound_ops = ScaleTestOps(200);

  FailureSink failures;
  ProgressWatchdog watchdog("BPlusTreeModelTest.ReadOnlyExactness seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t tid = 0; tid < 4; ++tid) {
    workers.emplace_back([&, tid] {
      auto token = watchdog.Register("lookup-" + std::to_string(tid));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(tid + 1)));
      barrier.Wait();
      token.SetStage("GetValue");
      for (size_t i = 0; i < lookup_ops; ++i) {
        const int64_t key = static_cast<int64_t>(rng.UniformBelow(static_cast<uint64_t>(key_count)));
        std::vector<RID> result(1, RID(1234, 0xbeefU));  // must be cleared by GetValue
        const bool found = tree.GetValue(MakeIntKey(key), &result);
        const auto expected_it = model.find(key);
        if (expected_it == model.end() || !found || result.size() != 1 || !(result[0] == expected_it->second)) {
          std::ostringstream out;
          out << "lookup-" << tid << " GetValue(" << key << ") found=" << (found ? "true" : "false")
              << " size=" << result.size() << " got=" << (result.empty() ? std::string("<empty>") : RidToString(result[0]))
              << " expected=" << (expected_it == model.end() ? std::string("<absent>") : RidToString(expected_it->second));
          failures.Add(out.str());
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t tid = 0; tid < 2; ++tid) {
    workers.emplace_back([&, tid] {
      auto token = watchdog.Register("scan-" + std::to_string(tid));
      TestRng rng(TestSeed() ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(tid + 11)));
      barrier.Wait();
      for (size_t i = 0; i < scan_ops; ++i) {
        token.SetStage("stable-scan-" + std::to_string(i));
        token.Tick();
        std::optional<int64_t> start_key;
        if ((i + tid) % 2U == 1U) {
          start_key = rng.UniformInt(-32, key_count + 32);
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

  workers.emplace_back([&] {
    auto token = watchdog.Register("observer");
    barrier.Wait();
    token.SetStage("IsEmpty/GetRootPageId");
    for (size_t i = 0; i < observer_ops; ++i) {
      const bool is_empty = tree.IsEmpty();
      const page_id_t root = tree.GetRootPageId();
      if (is_empty) {
        failures.Add("observer: IsEmpty() returned true on a tree with 2048 permanent keys");
        break;
      }
      if (root != initial_root || root == INVALID_PAGE_ID) {
        failures.Add("observer: read-only root changed from " + std::to_string(initial_root) + " to " +
                     std::to_string(root));
        break;
      }
      token.Tick();
    }
    token.SetStage("done");
  });

  workers.emplace_back([&] {
    auto token = watchdog.Register("lower-bound");
    TestRng rng(TestSeed() ^ 0x123456789abcdef0ULL);
    barrier.Wait();
    token.SetStage("Begin(key)");
    for (size_t i = 0; i < lower_bound_ops; ++i) {
      const int64_t start_key = rng.UniformInt(-48, key_count + 48);
      token.Tick();
      const auto scan = ScanTree(tree, start_key, static_cast<size_t>(key_count) * 2U + 1024U);
      const std::string diff = DiffStableScan(scan, ExpectedFromModel(model, start_key));
      if (!diff.empty()) {
        failures.Add("lower-bound iter=" + std::to_string(i) + " start=" + std::to_string(start_key) + ": " + diff);
        break;
      }
      token.Tick();
    }
    token.SetStage("done");
  });

  JoinAll(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

/**
 * Disjoint-shard mixed read/write workload with permanent anchors:
 *  - two writers own disjoint key shards (so each writer's local model is
 *    exact) and mix Insert/Remove/resurrect/duplicate-insert/GetValue;
 *  - four readers read all keys concurrently; anchors must always be exact,
 *    dynamic keys must be absent or return one valid RID for that key;
 *  - two observers continuously check IsEmpty()==false and valid root.
 * After joining, the three partial models are merged into the exact final
 * oracle and CheckTree + full iterator verify the whole tree.
 */
TEST(BPlusTreeModelTest, DisjointMixedRWModel) {
  PrintTestHeader("BPlusTreeModelTest.DisjointMixedRWModel");
  IntTreeTestEnv env(64);
  IntBPlusTree<0> tree("model_disjoint_rw", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);

  const int64_t key_count = 1024;
  const int64_t anchor_stride = 16;
  const size_t kThreads = 8;
  const size_t writer_ops = ScaleTestOps(2200);
  const size_t reader_ops = ScaleTestOps(3000);
  const size_t observer_ops = ScaleTestOps(1600);

  std::map<int64_t, RID> baseline;
  std::vector<int64_t> anchors;
  std::vector<int64_t> shards[2];
  std::map<int64_t, RID> shard_models[2];
  for (int64_t key = 0; key < key_count; ++key) {
    RID rid = MakeTestRid(key);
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
  ASSERT_EQ(anchors.size() * 1U + shards[0].size() + shards[1].size(), static_cast<size_t>(key_count));

  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, baseline, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  FailureSink failures;
  ProgressWatchdog watchdog("BPlusTreeModelTest.DisjointMixedRWModel seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < 2; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(writer + 101)));
      auto &local = shard_models[writer];
      const auto &shard = shards[writer];
      uint32_t next_version = 1;
      barrier.Wait();
      token.SetStage("mixed-shard-ops");
      for (size_t op = 0; op < writer_ops; ++op) {
        const int64_t key = shard[static_cast<size_t>(rng.UniformBelow(shard.size()))];
        const uint64_t roll = rng.UniformBelow(100);
        auto local_it = local.find(key);
        if (roll < 45U) {
          if (local_it == local.end()) {
            const RID rid = MakeTestRid(key, next_version++);
            const bool inserted = tree.Insert(MakeIntKey(key), rid);
            if (!inserted) {
              failures.Add("writer-" + std::to_string(writer) + " Insert(missing key " + std::to_string(key) +
                           ") returned false");
            } else {
              local.emplace(key, rid);
            }
          } else {
            const RID duplicate_rid = MakeTestRid(key, 0x7ffffff0U);
            const bool inserted = tree.Insert(MakeIntKey(key), duplicate_rid);
            if (inserted) {
              failures.Add("writer-" + std::to_string(writer) + " duplicate Insert(live key " +
                           std::to_string(key) + ") returned true");
            }
          }
        } else if (roll < 80U) {
          tree.Remove(MakeIntKey(key));
          if (local_it != local.end()) {
            local.erase(local_it);
          }
        } else {
          // Read-your-writes check: only this writer mutates its shard.
          std::vector<RID> result(1, RID(4321, 0xbeefU));
          const bool found = tree.GetValue(MakeIntKey(key), &result);
          local_it = local.find(key);
          if (local_it == local.end()) {
            if (found || !result.empty()) {
              failures.Add("writer-" + std::to_string(writer) + " GetValue(absent " + std::to_string(key) +
                           ") found=" + (found ? "true" : "false") + " size=" + std::to_string(result.size()));
              break;
            }
          } else if (!found || result.size() != 1 || !(result[0] == local_it->second)) {
            failures.Add("writer-" + std::to_string(writer) + " GetValue(present " + std::to_string(key) +
                         ") did not match local model");
            break;
          }
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t reader = 0; reader < 4; ++reader) {
    workers.emplace_back([&, reader] {
      auto token = watchdog.Register("reader-" + std::to_string(reader));
      TestRng rng(TestSeed() ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(reader + 1)));
      barrier.Wait();
      token.SetStage("GetValue");
      for (size_t op = 0; op < reader_ops; ++op) {
        const int64_t key = static_cast<int64_t>(rng.UniformBelow(static_cast<uint64_t>(key_count)));
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(key), &result);
        if (key % anchor_stride == 0) {
          const auto expected_it = baseline.find(key);
          if (!found || result.size() != 1 || !(result[0] == expected_it->second)) {
            failures.Add("reader-" + std::to_string(reader) + " stable anchor " + std::to_string(key) +
                         " was not exact (found=" + (found ? "true" : "false") +
                         " size=" + std::to_string(result.size()) + ")");
            break;
          }
        } else if (!found) {
          if (!result.empty()) {
            failures.Add("reader-" + std::to_string(reader) + " GetValue(absent " + std::to_string(key) +
                         ") returned false but result size=" + std::to_string(result.size()));
            break;
          }
        } else if (result.size() != 1 || result[0].GetPageId() != static_cast<page_id_t>(key) ||
                   result[0].GetSlotNum() >= 1000000U) {
          failures.Add("reader-" + std::to_string(reader) + " GetValue(" + std::to_string(key) +
                       ") returned invalid RID " + (result.empty() ? std::string("<empty>") : RidToString(result[0])));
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
      TestRng rng(TestSeed() ^ (0x94d049bb133111ebULL * static_cast<uint64_t>(observer + 5)));
      barrier.Wait();
      token.SetStage("IsEmpty/GetRootPageId/anchor");
      for (size_t op = 0; op < observer_ops; ++op) {
        if (tree.IsEmpty()) {
          failures.Add("observer-" + std::to_string(observer) + " IsEmpty() returned true while anchors live");
          break;
        }
        const page_id_t root = tree.GetRootPageId();
        if (root == INVALID_PAGE_ID) {
          failures.Add("observer-" + std::to_string(observer) + " GetRootPageId() returned INVALID");
          break;
        }
        const int64_t anchor = anchors[static_cast<size_t>(rng.UniformBelow(anchors.size()))];
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(anchor), &result);
        const auto expected_it = baseline.find(anchor);
        if (!found || result.size() != 1 || !(result[0] == expected_it->second)) {
          failures.Add("observer-" + std::to_string(observer) + " anchor " + std::to_string(anchor) +
                       " changed during churn");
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

template <ssize_t NumTombs>
void RunSharedKeyWinnerPhases() {
  PrintTestHeader("BPlusTreeModelTest.SharedKeyWinnerPhases<" + std::to_string(static_cast<long long>(NumTombs)) + ">");
  IntTreeTestEnv env(48);
  IntBPlusTree<NumTombs> tree("model_shared_keys", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);

  const size_t kThreads = 8;
  const size_t key_count = 32;
  const size_t rounds = ScaleTestOps(6);
  const std::map<int64_t, RID> empty_model;
  TestBarrier barrier(kThreads);
  FailureSink failures;
  ProgressWatchdog watchdog("BPlusTreeModelTest.SharedKeyWinnerPhases seed=" + std::to_string(TestSeed()));

  std::vector<std::vector<uint8_t>> winner_rows(kThreads, std::vector<uint8_t>(key_count, 0));
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t tid = 0; tid < kThreads; ++tid) {
    workers.emplace_back([&, tid] {
      auto token = watchdog.Register("worker-" + std::to_string(tid));
      for (size_t round = 0; round < rounds; ++round) {
        token.SetStage("round-" + std::to_string(round) + "/insert");
        for (size_t key = 0; key < key_count; ++key) {
          const RID rid = MakeTestRid(static_cast<int64_t>(key), static_cast<uint32_t>(tid + 1));
          winner_rows[tid][key] = tree.Insert(MakeIntKey(static_cast<int64_t>(key)), rid) ? 1U : 0U;
          token.Tick();
        }
        barrier.Wait();
        if (tid == 0) {
          for (size_t key = 0; key < key_count; ++key) {
            size_t count = 0;
            for (size_t t = 0; t < kThreads; ++t) {
              count += winner_rows[t][key];
            }
            if (count != 1U) {
              failures.Add("round " + std::to_string(round) + " insert key " + std::to_string(key) +
                           " winners=" + std::to_string(count) + " (expected exactly 1)");
            }
          }
          token.Tick();
        }
        barrier.Wait();

        token.SetStage("round-" + std::to_string(round) + "/verify-insert");
        for (size_t key = 0; key < key_count; ++key) {
          size_t winner = kThreads;
          for (size_t t = 0; t < kThreads; ++t) {
            if (winner_rows[t][key] != 0U) {
              winner = t;
              break;
            }
          }
          std::vector<RID> result(1, RID(111, 0xbeefU));
          const bool found = tree.GetValue(MakeIntKey(static_cast<int64_t>(key)), &result);
          if (winner == kThreads || !found || result.size() != 1 ||
              !(result[0] == MakeTestRid(static_cast<int64_t>(key), static_cast<uint32_t>(winner + 1)))) {
            std::ostringstream out;
            out << "thread " << tid << " round " << round << " verify key " << key << " found="
                << (found ? "true" : "false") << " size=" << result.size() << " winner=" << winner;
            failures.Add(out.str());
          }
          token.Tick();
        }
        barrier.Wait();

        token.SetStage("round-" + std::to_string(round) + "/remove");
        for (size_t key = 0; key < key_count; ++key) {
          tree.Remove(MakeIntKey(static_cast<int64_t>(key)));
          token.Tick();
        }
        barrier.Wait();
        if (tid == 0) {
          for (size_t key = 0; key < key_count; ++key) {
            std::vector<RID> result(1, RID(111, 0xbeefU));
            const bool found = tree.GetValue(MakeIntKey(static_cast<int64_t>(key)), &result);
            if (found || !result.empty()) {
              failures.Add("round " + std::to_string(round) + " key " + std::to_string(key) +
                           " still present after concurrent duplicate Remove");
            }
          }
          if (!tree.IsEmpty()) {
            failures.Add("round " + std::to_string(round) + ": IsEmpty() false after deleting all keys");
          }
          const auto scan = ScanTree(tree, std::nullopt, 4096);
          if (!scan.ok || !scan.entries.empty()) {
            failures.Add("round " + std::to_string(round) + ": scan after removing all keys failed: " + scan.error +
                         " entries=" + std::to_string(scan.entries.size()));
          }
          const auto report = CheckTree(tree, env.bpm_.get(), env.comparator_, empty_model,
                                        "round-" + std::to_string(round) + "-empty");
          if (!report.ok()) {
            failures.Add("round " + std::to_string(round) + " empty CheckTree: " + report.ToString());
          }
          token.Tick();
        }
        barrier.Wait();

        token.SetStage("round-" + std::to_string(round) + "/reinsert");
        for (size_t key = 0; key < key_count; ++key) {
          const RID rid = MakeTestRid(static_cast<int64_t>(key), static_cast<uint32_t>(1000U + tid));
          winner_rows[tid][key] = tree.Insert(MakeIntKey(static_cast<int64_t>(key)), rid) ? 1U : 0U;
          token.Tick();
        }
        barrier.Wait();
        if (tid == 0) {
          for (size_t key = 0; key < key_count; ++key) {
            size_t count = 0;
            for (size_t t = 0; t < kThreads; ++t) {
              count += winner_rows[t][key];
            }
            if (count != 1U) {
              failures.Add("round " + std::to_string(round) + " reinsert key " + std::to_string(key) +
                           " winners=" + std::to_string(count) + " (expected exactly 1)");
            }
          }
          token.Tick();
        }
        barrier.Wait();

        token.SetStage("round-" + std::to_string(round) + "/verify-reinsert");
        for (size_t key = 0; key < key_count; ++key) {
          size_t winner = kThreads;
          for (size_t t = 0; t < kThreads; ++t) {
            if (winner_rows[t][key] != 0U) {
              winner = t;
              break;
            }
          }
          std::vector<RID> result(1, RID(111, 0xbeefU));
          const bool found = tree.GetValue(MakeIntKey(static_cast<int64_t>(key)), &result);
          if (winner == kThreads || !found || result.size() != 1 ||
              !(result[0] == MakeTestRid(static_cast<int64_t>(key), static_cast<uint32_t>(1000U + winner)))) {
            failures.Add("thread " + std::to_string(tid) + " round " + std::to_string(round) +
                         " verify reinsert key " + std::to_string(key) + " failed");
          }
          token.Tick();
        }
        barrier.Wait();

        token.SetStage("round-" + std::to_string(round) + "/cleanup");
        for (size_t key = 0; key < key_count; ++key) {
          tree.Remove(MakeIntKey(static_cast<int64_t>(key)));
          token.Tick();
        }
        barrier.Wait();
        if (tid == 0) {
          if (!tree.IsEmpty()) {
            failures.Add("round " + std::to_string(round) + ": IsEmpty() false after final cleanup");
          }
          const auto scan = ScanTree(tree, std::nullopt, 4096);
          if (!scan.ok || !scan.entries.empty()) {
            failures.Add("round " + std::to_string(round) + ": final scan not empty/ok: " + scan.error);
          }
          token.Tick();
        }
        barrier.Wait();
      }
      token.SetStage("done");
    });
  }

  JoinAll(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();
  const auto report = CheckTree(tree, env.bpm_.get(), env.comparator_, empty_model, "final");
  EXPECT_TRUE(report.ok()) << report.ToString();
}

TEST(BPlusTreeModelTest, SharedKeyWinnerPhases) {
  RunSharedKeyWinnerPhases<0>();
  RunSharedKeyWinnerPhases<2>();
}

/**
 * Root/header churn while two permanent anchor keys stay live:
 *  - four writers repeatedly insert and delete disjoint 64-key shards;
 *  - four observers concurrently require IsEmpty()==false and a non-INVALID
 *    root while anchors exist;
 *  - after the writers are done the anchors are removed and the empty-tree
 *    state must be observable (root INVALID for NumTombs=0, IsEmpty true,
 *    Begin()==End()).
 */
TEST(BPlusTreeModelTest, RootHeaderChurn) {
  PrintTestHeader("BPlusTreeModelTest.RootHeaderChurn");
  IntTreeTestEnv env(64);
  IntBPlusTree<0> tree("model_root_churn", env.header_page_id_, env.bpm_.get(), env.comparator_, 2, 3);

  const int64_t anchor_keys[] = {50, 51};
  std::map<int64_t, RID> anchor_model;
  for (const int64_t key : anchor_keys) {
    RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "anchor insert failed at " << key;
    anchor_model.emplace(key, rid);
  }

  const size_t kThreads = 8;
  const size_t kWriterThreads = 4;
  const size_t rounds = ScaleTestOps(2);
  const size_t keys_per_writer = 64;
  std::atomic<bool> done{false};
  std::atomic<size_t> remaining_writers{kWriterThreads};
  FailureSink failures;
  ProgressWatchdog watchdog("BPlusTreeModelTest.RootHeaderChurn seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < kWriterThreads; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      barrier.Wait();
      for (size_t round = 0; round < rounds; ++round) {
        token.SetStage("round-" + std::to_string(round) + "/insert");
        for (size_t i = 0; i < keys_per_writer; ++i) {
          const int64_t key = 1000 + static_cast<int64_t>(writer) * 500 + static_cast<int64_t>(i);
          const RID rid = MakeTestRid(key, static_cast<uint32_t>(round + 1));
          if (!tree.Insert(MakeIntKey(key), rid)) {
            failures.Add("writer-" + std::to_string(writer) + " round " + std::to_string(round) +
                         " Insert(" + std::to_string(key) + ") returned false after cleanup");
          }
          token.Tick();
        }
        token.SetStage("round-" + std::to_string(round) + "/remove");
        for (size_t i = 0; i < keys_per_writer; ++i) {
          const int64_t key = 1000 + static_cast<int64_t>(writer) * 500 + static_cast<int64_t>(i);
          tree.Remove(MakeIntKey(key));
          token.Tick();
        }
      }
      if (remaining_writers.fetch_sub(1) == 1) {
        done.store(true, std::memory_order_release);
      }
      token.SetStage("done");
    });
  }

  for (size_t observer = 0; observer < 4; ++observer) {
    workers.emplace_back([&, observer] {
      auto token = watchdog.Register("observer-" + std::to_string(observer));
      barrier.Wait();
      token.SetStage("IsEmpty/GetRootPageId/anchor");
      while (!done.load(std::memory_order_acquire)) {
        if (tree.IsEmpty()) {
          failures.Add("observer-" + std::to_string(observer) + " IsEmpty() true while anchors live");
          break;
        }
        if (tree.GetRootPageId() == INVALID_PAGE_ID) {
          failures.Add("observer-" + std::to_string(observer) + " root INVALID while anchors live");
          break;
        }
        const int64_t anchor = anchor_keys[observer % 2U];
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(anchor), &result);
        if (!found || result.size() != 1 || !(result[0] == anchor_model.at(anchor))) {
          failures.Add("observer-" + std::to_string(observer) + " anchor " + std::to_string(anchor) +
                       " not exact during root churn");
          break;
        }
        token.Tick();
        std::this_thread::yield();
      }
      token.SetStage("done");
    });
  }

  JoinAll(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();
  const auto anchored_report = CheckTree(tree, env.bpm_.get(), env.comparator_, anchor_model, "anchors-live");
  EXPECT_TRUE(anchored_report.ok()) << anchored_report.ToString();
  EXPECT_GE(anchored_report.root_depth, 1U);

  tree.Remove(MakeIntKey(anchor_keys[0]));
  tree.Remove(MakeIntKey(anchor_keys[1]));
  EXPECT_TRUE(tree.IsEmpty());
  EXPECT_EQ(tree.GetRootPageId(), INVALID_PAGE_ID);
  const auto empty_scan = ScanTree(tree, std::nullopt, 1024);
  EXPECT_TRUE(empty_scan.ok) << empty_scan.error;
  EXPECT_TRUE(empty_scan.entries.empty());
  const std::map<int64_t, RID> empty_model;
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, empty_model, "final-empty");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

}  // namespace

}  // namespace bustub
