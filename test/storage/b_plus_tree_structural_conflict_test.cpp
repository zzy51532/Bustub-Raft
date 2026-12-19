//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_structural_conflict_test.cpp
//
// Concurrent structural-conflict tests: multi-level split/merge/borrow,
// sibling and root-shrink races, small-BufferPoolManager eviction, and page
// pin/header boundary probes.  Only public B+ tree / BPM APIs are used.
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "gtest/gtest.h"
#include "storage/b_plus_tree_test_harness.h"
#include "storage/index/b_plus_tree.h"

namespace bustub {

namespace {

/**
 * Counts successful page deletions requested from the disk manager.  BusTub's
 * DiskManagerUnlimitedMemory::DeletePage is virtual, so overriding it records
 * exactly the allocations that the buffer pool actually released even though
 * the tree's allocated-page table is private.  BPlusTree only ever calls
 * DeletePage for retired tree pages (never the header or the test's probe IDs).
 */
class CountingDiskManager : public DiskManagerUnlimitedMemory {
 public:
  void DeletePage(page_id_t page_id) override {
    deleted_ids_.insert(page_id);
    DiskManagerUnlimitedMemory::DeletePage(page_id);
  }

  auto Deletes() const -> size_t { return deleted_ids_.size(); }

 private:
  std::unordered_set<page_id_t> deleted_ids_;
};

/**
 * Count reachable tree pages (root + descendants) through public page APIs.
 * Sets *ok to false if a duplicate page id/cycle is detected.
 */
auto CountReachableTreePages(BufferPoolManager *bpm, page_id_t header_id, bool *ok) -> size_t {
  page_id_t root = INVALID_PAGE_ID;
  {
    auto header_guard = bpm->ReadPage(header_id);
    root = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  }
  if (root == INVALID_PAGE_ID) {
    return 0;
  }

  std::vector<page_id_t> stack{root};
  std::unordered_set<page_id_t> seen;
  size_t count = 0;
  while (!stack.empty()) {
    const page_id_t page_id = stack.back();
    stack.pop_back();
    if (!seen.insert(page_id).second) {
      *ok = false;
      return count;
    }
    ++count;
    auto guard = bpm->ReadPage(page_id);
    const auto *base = guard.As<BPlusTreePage>();
    if (!base->IsLeafPage()) {
      const auto *internal = guard.As<IntBPlusTreeInternal>();
      for (int i = 0; i < internal->GetSize(); ++i) {
        stack.push_back(internal->ValueAt(i));
      }
    }
  }
  return count;
}

void JoinThreads(std::vector<std::thread> *threads) {
  for (auto &thread : *threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

auto OrderedShardKeys(size_t writer, size_t count, int mode, uint64_t seed) -> std::vector<int64_t> {
  std::vector<int64_t> order;
  order.reserve(count);
  const int64_t base = 10000 + static_cast<int64_t>(writer) * 1000;
  if (mode == 0) {
    for (size_t i = 0; i < count; ++i) {
      order.push_back(base + static_cast<int64_t>(i));
    }
  } else if (mode == 1) {
    for (size_t i = count; i > 0; --i) {
      order.push_back(base + static_cast<int64_t>(i - 1));
    }
  } else if (mode == 2) {
    size_t low = 0;
    size_t high = count;
    while (low < high) {
      order.push_back(base + static_cast<int64_t>(low++));
      if (low < high) {
        order.push_back(base + static_cast<int64_t>(--high));
      }
    }
  } else {
    for (size_t i = 0; i < count; ++i) {
      order.push_back(base + static_cast<int64_t>(i));
    }
    TestRng rng(seed);
    rng.Shuffle(&order);
  }
  return order;
}

auto ParseBpmSizes() -> std::vector<size_t> {
  std::vector<size_t> sizes;
  const char *raw = std::getenv("BTREE_BPM_SIZES");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr || *raw == '\0') {
    return {24, 32, 64};
  }
  std::set<size_t> unique_sizes;
  std::stringstream input(raw);
  std::string token;
  while (std::getline(input, token, ',')) {
    if (token.empty()) {
      continue;
    }
    char *end = nullptr;
    const unsigned long value = std::strtoul(token.c_str(), &end, 10);  // NOLINT(concurrency-mt-unsafe)
    // Values below 12 can be smaller than the concurrent pin footprint of a
    // multi-level tree, making BufferPoolManager::ReadPage abort.  Treat very
    // small override values as an ignored configuration error.
    if (end != token.c_str() && *end == '\0' && value >= 12UL && value <= 4096UL) {
      unique_sizes.insert(static_cast<size_t>(value));
    }
  }
  for (const size_t size : unique_sizes) {
    sizes.push_back(size);
  }
  if (sizes.empty()) {
    return {24, 32, 64};
  }
  return sizes;
}

auto FindLeftMostLeaf(BufferPoolManager *bpm, page_id_t root_id) -> page_id_t {
  page_id_t current = root_id;
  while (current != INVALID_PAGE_ID) {
    page_id_t next = current;
    bool leaf = false;
    {
      auto guard = bpm->ReadPage(current);
      const auto *page = guard.As<BPlusTreePage>();
      if (page->IsLeafPage()) {
        leaf = true;
      } else {
        const auto *internal = guard.As<IntBPlusTreeInternal>();
        next = internal->ValueAt(0);
      }
    }
    if (leaf) {
      return current;
    }
    current = next;
  }
  return INVALID_PAGE_ID;
}

/**
 * Multi-level split/merge/borrow with small fanout.  Eight writers insert
 * disjoint shards concurrently (four different orders: ascending, descending,
 * zigzag, seeded shuffle), check the tree at the quiescent post-insert point,
 * then concurrently remove all keys.  The post-insert CheckTree must show a
 * genuinely multi-level tree; the final CheckTree must show an empty tree.
 */
TEST(BPlusTreeStructuralTest, MultiLevelSplitMergeBorrow) {
  PrintTestHeader("BPlusTreeStructuralTest.MultiLevelSplitMergeBorrow");
  const size_t kThreads = 8;
  const size_t keys_per_shard = ScaleTestOps(48);
  const size_t kModes = 4;

  for (size_t mode = 0; mode < kModes; ++mode) {
    IntTreeTestEnv env(96);
    IntBPlusTree<0> tree("struct_split_merge", env.header_page_id_, env.bpm_.get(), env.comparator_, 2, 3);

    std::map<int64_t, RID> inserted_model;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    FailureSink failures;
    ProgressWatchdog watchdog("BPlusTreeStructuralTest.MultiLevelSplitMergeBorrow mode=" + std::to_string(mode) +
                              " seed=" + std::to_string(TestSeed()));
    TestBarrier barrier(kThreads);
    TreeCheckReport post_insert_report;

    for (size_t writer = 0; writer < kThreads; ++writer) {
      for (size_t i = 0; i < keys_per_shard; ++i) {
        const int64_t key = 10000 + static_cast<int64_t>(writer) * 1000 + static_cast<int64_t>(i);
        inserted_model.emplace(key, MakeTestRid(key));
      }
      workers.emplace_back([&, writer] {
        auto token = watchdog.Register("writer-" + std::to_string(writer));
        const std::vector<int64_t> insert_order =
            OrderedShardKeys(writer, keys_per_shard, static_cast<int>(mode),
                             TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(mode * 17U + writer + 1U)));
        std::vector<int64_t> remove_order = insert_order;
        if (mode == 2) {
          std::reverse(remove_order.begin(), remove_order.end());
        } else if (mode == 3) {
          TestRng rng(TestSeed() ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(writer + 71U)));
          rng.Shuffle(&remove_order);
        }
        barrier.Wait();
        token.SetStage("insert-mode-" + std::to_string(mode));
        for (const int64_t key : insert_order) {
          if (!tree.Insert(MakeIntKey(key), MakeTestRid(key))) {
            failures.Add("mode " + std::to_string(mode) + " writer " + std::to_string(writer) + " Insert(" +
                         std::to_string(key) + ") returned false");
          }
          token.Tick();
        }
        barrier.Wait();
        if (writer == 0) {
          token.SetStage("post-insert-CheckTree");
          post_insert_report = CheckTree(tree, env.bpm_.get(), env.comparator_, inserted_model,
                                         "mode-" + std::to_string(mode) + "-post-insert");
          token.Tick();
        }
        barrier.Wait();

        token.SetStage("remove-mode-" + std::to_string(mode));
        for (const int64_t key : remove_order) {
          tree.Remove(MakeIntKey(key));
          token.Tick();
        }
        barrier.Wait();
      });
    }

    JoinThreads(&workers);
    EXPECT_TRUE(failures.ok()) << failures.Dump() << "mode=" << mode;
    EXPECT_TRUE(post_insert_report.ok())
        << "mode=" << mode << " post-insert: " << post_insert_report.ToString();
    EXPECT_GE(post_insert_report.root_depth, 3U) << "mode=" << mode << " tree did not reach 3+ levels";
    const std::map<int64_t, RID> empty_model;
    const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, empty_model,
                                        "mode-" + std::to_string(mode) + "-final");
    EXPECT_TRUE(final_report.ok()) << "mode=" << mode << " final: " << final_report.ToString();
    EXPECT_TRUE(tree.IsEmpty());
  }
}

/**
 * Sibling borrow/merge and root shrink/grow under mixed concurrent churn.
 * Four writers own disjoint 64-key shards in adjacent key ranges; they remove
 * keys near both shard boundaries (the boundaries between shards are close
 * enough to share leaf parents/siblings), reinsert them, then remove the whole
 * shard.  Four observers keep checking the permanent anchors, IsEmpty() and
 * GetRootPageId() while root height shrinks and grows.
 */
TEST(BPlusTreeStructuralTest, SiblingAndRootShrinkRace) {
  PrintTestHeader("BPlusTreeStructuralTest.SiblingAndRootShrinkRace");
  IntTreeTestEnv env(64);
  IntBPlusTree<0> tree("struct_sibling_race", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 3);
  const size_t kThreads = 8;
  const size_t kMutators = 4;
  const size_t keys_per_shard = 64;
  const size_t rounds = ScaleTestOps(2);

  const std::vector<int64_t> anchors = {100, 101};
  std::map<int64_t, RID> anchor_model;
  for (const int64_t key : anchors) {
    RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "anchor insert failed at " << key;
    anchor_model.emplace(key, rid);
  }

  std::atomic<bool> done{false};
  std::atomic<size_t> remaining_mutators{kMutators};
  FailureSink failures;
  ProgressWatchdog watchdog("BPlusTreeStructuralTest.SiblingAndRootShrinkRace seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < kMutators; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("mutator-" + std::to_string(writer));
      barrier.Wait();
      const int64_t base = 1000 + static_cast<int64_t>(writer) * 1000;
      for (size_t round = 0; round < rounds; ++round) {
        token.SetStage("round-" + std::to_string(round) + "/insert");
        for (size_t i = 0; i < keys_per_shard; ++i) {
          const int64_t key = base + static_cast<int64_t>(i);
          if (!tree.Insert(MakeIntKey(key), MakeTestRid(key, static_cast<uint32_t>(round + 1)))) {
            failures.Add("mutator-" + std::to_string(writer) + " round " + std::to_string(round) + " Insert(" +
                         std::to_string(key) + ") returned false");
          }
          token.Tick();
        }

        token.SetStage("round-" + std::to_string(round) + "/remove-boundary");
        std::vector<int64_t> boundary_keys;
        for (size_t i = 0; i < keys_per_shard; ++i) {
          if (i < 4U || i + 4U >= keys_per_shard || i % 3U == 0U) {
            const int64_t key = base + static_cast<int64_t>(i);
            boundary_keys.push_back(key);
            tree.Remove(MakeIntKey(key));
            token.Tick();
          }
        }

        token.SetStage("round-" + std::to_string(round) + "/reinsert-boundary");
        for (const int64_t key : boundary_keys) {
          if (!tree.Insert(MakeIntKey(key), MakeTestRid(key, static_cast<uint32_t>(round + 1)))) {
            failures.Add("mutator-" + std::to_string(writer) + " round " + std::to_string(round) + " reinsert(" +
                         std::to_string(key) + ") returned false");
          }
          token.Tick();
        }

        token.SetStage("round-" + std::to_string(round) + "/remove-all");
        for (size_t i = 0; i < keys_per_shard; ++i) {
          tree.Remove(MakeIntKey(base + static_cast<int64_t>(i)));
          token.Tick();
        }
      }
      if (remaining_mutators.fetch_sub(1) == 1) {
        done.store(true, std::memory_order_release);
      }
      token.SetStage("done");
    });
  }

  for (size_t observer = 0; observer < 4; ++observer) {
    workers.emplace_back([&, observer] {
      auto token = watchdog.Register("observer-" + std::to_string(observer));
      TestRng rng(TestSeed() ^ (0x94d049bb133111ebULL * static_cast<uint64_t>(observer + 31)));
      barrier.Wait();
      token.SetStage("IsEmpty/GetRootPageId/anchor");
      while (!done.load(std::memory_order_acquire)) {
        if (tree.IsEmpty()) {
          failures.Add("observer-" + std::to_string(observer) + " IsEmpty() true while anchors live");
          break;
        }
        const page_id_t root = tree.GetRootPageId();
        if (root == INVALID_PAGE_ID) {
          failures.Add("observer-" + std::to_string(observer) + " root INVALID while anchors live");
          break;
        }
        const int64_t anchor = anchors[static_cast<size_t>(rng.UniformBelow(anchors.size()))];
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(anchor), &result);
        if (!found || result.size() != 1 || !(result[0] == anchor_model.at(anchor))) {
          failures.Add("observer-" + std::to_string(observer) + " anchor " + std::to_string(anchor) +
                       " changed under sibling churn");
          break;
        }
        token.Tick();
        std::this_thread::yield();
      }
      token.SetStage("done");
    });
  }

  JoinThreads(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();
  const auto anchored_report = CheckTree(tree, env.bpm_.get(), env.comparator_, anchor_model, "anchors-live");
  EXPECT_TRUE(anchored_report.ok()) << anchored_report.ToString();

  // Remove the permanent anchors to force the final root shrink/empty state.
  tree.Remove(MakeIntKey(anchors[0]));
  tree.Remove(MakeIntKey(anchors[1]));
  EXPECT_TRUE(tree.IsEmpty());
  EXPECT_EQ(tree.GetRootPageId(), INVALID_PAGE_ID);
  const std::map<int64_t, RID> empty_model;
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, empty_model, "final-empty");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

/**
 * Small BufferPoolManager sweep.  BPM sizes default to 24/32/64 (all safe for
 * the small-fanout tree used here) and can be overridden with
 * BTREE_BPM_SIZES=...; values below 12 are ignored because they can be
 * smaller than the maximum simultaneous pin footprint and would make the BPM
 * abort by design rather than test tree correctness.
 *
 * For each pool size the tree has far more pages than frames.  Writers
 * repeatedly remove and reinsert their disjoint shards while readers validate
 * GetValue results.  Thread count is reduced for the very small 24-frame pool
 * so that a correct implementation cannot exhaust frames merely because many
 * threads sit preempted while holding a path of guards: 24 frames uses one
 * writer + one reader; 32/64 frames use two writers + two readers.  At
 * quiescence CheckTree checks complete structure/model/pin state and the
 * report must show more pages than frames, proving eviction/frame reuse.
 */
TEST(BPlusTreeStructuralTest, SmallPoolEvictionAndReuse) {
  const auto bpm_sizes = ParseBpmSizes();
  PrintTestHeader("BPlusTreeStructuralTest.SmallPoolEvictionAndReuse",
                  "bpm_sizes=" + std::to_string(bpm_sizes.front()) + (bpm_sizes.size() > 1 ? ",..." : ""));

  const int64_t key_count = 512;
  const size_t writer_ops_rounds = ScaleTestOps(2);
  const size_t reader_ops = ScaleTestOps(3000);

  for (const size_t bpm_size : bpm_sizes) {
    const size_t writer_threads = bpm_size < 32 ? 1 : 2;
    const size_t reader_threads = bpm_size < 32 ? 1 : 2;
    const size_t kThreads = writer_threads + reader_threads;
    IntTreeTestEnv env(bpm_size);
    IntBPlusTree<0> tree("struct_small_pool", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
    std::map<int64_t, RID> model;
    for (int64_t key = 0; key < key_count; ++key) {
      RID rid = MakeTestRid(key);
      ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "preload failed key=" << key << " bpm=" << bpm_size;
      model.emplace(key, rid);
    }
    const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "preload");
    ASSERT_TRUE(preload_report.ok()) << preload_report.ToString() << " bpm=" << bpm_size;

    const size_t base_reads = tree.bpm_->GetReads();
    const size_t base_writes = tree.bpm_->GetWrites();
    FailureSink failures;
    ProgressWatchdog watchdog("BPlusTreeStructuralTest.SmallPoolEvictionAndReuse bpm=" + std::to_string(bpm_size) +
                              " seed=" + std::to_string(TestSeed()));
    TestBarrier barrier(kThreads);
    std::vector<std::thread> workers;
    workers.reserve(kThreads);

    for (size_t writer = 0; writer < writer_threads; ++writer) {
      workers.emplace_back([&, writer] {
        auto token = watchdog.Register("writer-" + std::to_string(writer));
        barrier.Wait();
        for (size_t round = 0; round < writer_ops_rounds; ++round) {
          token.SetStage("round-" + std::to_string(round) + "/remove");
          for (int64_t key = static_cast<int64_t>(writer); key < key_count;
               key += static_cast<int64_t>(writer_threads)) {
            tree.Remove(MakeIntKey(key));
            token.Tick();
          }
          token.SetStage("round-" + std::to_string(round) + "/insert");
          for (int64_t key = static_cast<int64_t>(writer); key < key_count;
               key += static_cast<int64_t>(writer_threads)) {
            if (!tree.Insert(MakeIntKey(key), MakeTestRid(key))) {
              failures.Add("bpm=" + std::to_string(bpm_size) + " writer " + std::to_string(writer) + " Insert(" +
                           std::to_string(key) + ") returned false after remove");
            }
            token.Tick();
          }
        }
        token.SetStage("done");
      });
    }

    for (size_t reader = 0; reader < reader_threads; ++reader) {
      workers.emplace_back([&, reader] {
        auto token = watchdog.Register("reader-" + std::to_string(reader));
        TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(reader + 301)));
        barrier.Wait();
        token.SetStage("GetValue");
        for (size_t op = 0; op < reader_ops; ++op) {
          const int64_t key = static_cast<int64_t>(rng.UniformBelow(static_cast<uint64_t>(key_count)));
          std::vector<RID> result(1, RID(4321, 0xbeefU));
          const bool found = tree.GetValue(MakeIntKey(key), &result);
          if (found) {
            if (result.size() != 1 || !(result[0] == MakeTestRid(key))) {
              failures.Add("bpm=" + std::to_string(bpm_size) + " reader-" + std::to_string(reader) +
                           " GetValue(" + std::to_string(key) + ") invalid result size=" +
                           std::to_string(result.size()));
              break;
            }
          } else if (!result.empty()) {
            failures.Add("bpm=" + std::to_string(bpm_size) + " reader-" + std::to_string(reader) + " GetValue(" +
                         std::to_string(key) + ") false with non-empty result");
            break;
          }
          token.Tick();
        }
        token.SetStage("done");
      });
    }

    JoinThreads(&workers);
    EXPECT_TRUE(failures.ok()) << failures.Dump() << "bpm=" << bpm_size;
    const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "final");
    EXPECT_TRUE(final_report.ok()) << final_report.ToString() << "bpm=" << bpm_size;
    EXPECT_GT(tree.bpm_->GetReads(), base_reads) << "bpm=" << bpm_size;
    EXPECT_GT(tree.bpm_->GetWrites(), base_writes) << "bpm=" << bpm_size;
    EXPECT_GT(final_report.reachable_pages, bpm_size) << "bpm=" << bpm_size << " did not exercise eviction";
    EXPECT_EQ(env.bpm_->Size(), bpm_size);
  }
}

/**
 * Page-reclamation regression: every page allocated to the tree must either
 * still be reachable from the header root or have actually reached
 * DiskManager::DeletePage.  This catches a missed RetirePage/deferred-delete
 * handoff that leaves a merged-away internal page allocated but unreachable
 * from the root (invisible to CheckTree, which only walks reachable pages).
 *
 * Mechanism (no private tree/BPM state needed):
 *  - CountingDiskManager counts real DeletePage calls;
 *  - a single BPM::NewPage() probe exposes the monotonic next-page-id counter,
 *    so total allocated ids = probe_id + 1;
 *  - tree.IsEmpty() drains any queued retired pages before accounting;
 *  - leak = total_ids - deleted_tree_pages - reachable_tree_pages - header - probes.
 *
 * Configuration and key set follow the W7 reproduction: leaf_max=4,
 * internal_max=4, NumTombs=0, 64 keys {1000, 1003, ..., 1189}; phase 0 uses
 * W7's seed 12345 with pure shuffled insert/remove order.  Phase 1 adds a
 * second seed and mixes shuffled/ascending/descending removal orders so both
 * left-sibling and right-sibling internal-merge directions are exercised.
 */
TEST(BPlusTreeStructuralTest, PageReclamationRegression) {
  PrintTestHeader("BPlusTreeStructuralTest.PageReclamationRegression");
  auto schema = ParseCreateStatement("a bigint");
  IntTestComparator comparator(schema.get());
  auto disk = std::make_unique<CountingDiskManager>();
  auto bpm = std::make_unique<BufferPoolManager>(256, disk.get());
  const page_id_t header_id = bpm->NewPage();
  IntBPlusTree<0> tree("page_reclaim", header_id, bpm.get(), comparator, 4, 4);

  std::vector<int64_t> base_keys;
  for (int64_t i = 0; i < 64; ++i) {
    base_keys.push_back(1000 + i * 3);
  }
  const size_t rounds_per_phase = ScaleTestOps(40);
  size_t probes = 0;

  // Returns true when the allocation accounting balances at this point.
  auto check_reclamation = [&](const std::string &where) -> bool {
    // Drains any retired pages queued while guards were still pinned.
    (void)tree.IsEmpty();
    const page_id_t probe_id = bpm->NewPage();
    ++probes;
    const size_t total_alloc = static_cast<size_t>(probe_id) + 1U;
    bool reachable_ok = true;
    const size_t reachable = CountReachableTreePages(bpm.get(), header_id, &reachable_ok);
    const size_t deleted = disk->Deletes();
    const long long leak = static_cast<long long>(total_alloc) - static_cast<long long>(deleted) -
                           static_cast<long long>(reachable) - 1LL - static_cast<long long>(probes);
    EXPECT_TRUE(reachable_ok) << where << ": cycle/duplicate while counting reachable pages";
    EXPECT_EQ(leak, 0LL) << where << ": allocated=" << total_alloc << " deleted=" << deleted
                         << " reachable=" << reachable << " header=1 probes=" << probes
                         << " (unreachable un-retired tree pages)";
    return reachable_ok && leak == 0;
  };

  for (size_t phase = 0; phase < 2; ++phase) {
    const uint64_t seed = phase == 0 ? 12345ULL : (0x9e3779b97f4a7c15ULL ^ TestSeed());
    TestRng rng(seed);
    PrintTestHeader("BPlusTreeStructuralTest.PageReclamationRegression.phase" + std::to_string(phase),
                    "seed=" + std::to_string(seed) + " rounds=" + std::to_string(rounds_per_phase));
    for (size_t round = 0; round < rounds_per_phase; ++round) {
      std::vector<int64_t> keys = base_keys;
      rng.Shuffle(&keys);
      std::vector<int64_t> live;
      live.reserve(keys.size());
      for (const int64_t key : keys) {
        ASSERT_TRUE(tree.Insert(MakeIntKey(key), MakeTestRid(key))) << "phase=" << phase << " round=" << round
                                                                      << " insert key=" << key;
        live.push_back(key);
      }
      ASSERT_FALSE(tree.IsEmpty());
      ASSERT_TRUE(check_reclamation("phase=" + std::to_string(phase) + " round=" + std::to_string(round) +
                                    " after-insert"));

      if (phase == 0 || round % 3U == 0U) {
        rng.Shuffle(&live);
      } else if (round % 3U == 1U) {
        std::sort(live.begin(), live.end());
      } else {
        std::sort(live.begin(), live.end(), std::greater<int64_t>());
      }
      for (const int64_t key : live) {
        tree.Remove(MakeIntKey(key));
      }
      live.clear();
      ASSERT_TRUE(tree.IsEmpty()) << "phase=" << phase << " round=" << round << " tree not empty after deleting all";
      ASSERT_EQ(tree.GetRootPageId(), INVALID_PAGE_ID) << "phase=" << phase << " round=" << round;
      ASSERT_TRUE(check_reclamation("phase=" + std::to_string(phase) + " round=" + std::to_string(round) +
                                    " after-empty")) << "page reclamation leak";
    }
  }
  EXPECT_EQ(bpm->Size(), 256U);
}

/**
 * Page-pin / header-write boundary probes.
 *
 * Phase 1: an external ReadPageGuard pins the leftmost leaf while a writer
 * removes a key that would underflow/merge that leaf.  The guard is released
 * after a short bounded delay; the writer must make progress and the final
 * tree must be valid with no residual pin.
 *
 * Phase 2: an external ReadPageGuard holds the header while a writer grows a
 * single leaf until the first root split must publish a new root in the
 * header.  After release the split must finish and the tree must be valid.
 *
 * The short sleeps only create contention; no assertion depends on the writer
 * actually reaching the lock while the guard is held.  Deadlock is caught by
 * the watchdog if a thread never completes after the guard is released.
 */
TEST(BPlusTreeStructuralTest, PinnedPageAndHeaderBoundary) {
  PrintTestHeader("BPlusTreeStructuralTest.PinnedPageAndHeaderBoundary");

  // Phase 1: pinned leaf + merge.
  {
    IntTreeTestEnv env(32);
    IntBPlusTree<0> tree("struct_pin_leaf", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
    std::map<int64_t, RID> model;
    for (int64_t key = 0; key <= 8; ++key) {
      RID rid = MakeTestRid(key);
      ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "phase1 preload failed at key " << key;
      model.emplace(key, rid);
    }
    const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "phase1-preload");
    ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();
    const page_id_t leftmost_leaf = FindLeftMostLeaf(env.bpm_.get(), tree.GetRootPageId());
    ASSERT_NE(leftmost_leaf, INVALID_PAGE_ID);

    std::atomic<bool> guard_acquired{false};
    std::atomic<bool> release_guard{false};
    FailureSink failures;
    ProgressWatchdog watchdog("BPlusTreeStructuralTest.PinnedPageAndHeaderBoundary phase1 seed=" +
                              std::to_string(TestSeed()));
    std::thread holder([&] {
      auto guard = env.bpm_->ReadPage(leftmost_leaf);
      guard_acquired.store(true, std::memory_order_release);
      while (!release_guard.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });
    while (!guard_acquired.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    std::thread remover([&] {
      auto token = watchdog.Register("remover");
      token.SetStage("Remove(0,1) while leftmost leaf pinned");
      tree.Remove(MakeIntKey(0));
      token.Tick();
      tree.Remove(MakeIntKey(1));
      token.Tick();
      token.SetStage("done");
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    release_guard.store(true, std::memory_order_release);
    holder.join();
    remover.join();
    EXPECT_TRUE(failures.ok()) << failures.Dump();

    model.erase(0);
    model.erase(1);
    const auto report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "phase1-post-merge");
    EXPECT_TRUE(report.ok()) << report.ToString();
  }

  // Phase 2: pinned header + first root split publishing a new root.
  {
    IntTreeTestEnv env(32);
    IntBPlusTree<0> tree("struct_pin_header", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
    std::map<int64_t, RID> model;
    std::atomic<bool> guard_acquired{false};
    std::atomic<bool> release_guard{false};
    FailureSink failures;
    ProgressWatchdog watchdog("BPlusTreeStructuralTest.PinnedPageAndHeaderBoundary phase2 seed=" +
                              std::to_string(TestSeed()));
    std::thread holder([&] {
      auto guard = env.bpm_->ReadPage(env.header_page_id_);
      guard_acquired.store(true, std::memory_order_release);
      while (!release_guard.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
    });
    while (!guard_acquired.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }

    std::thread inserter([&] {
      auto token = watchdog.Register("inserter");
      token.SetStage("inserting to force first root split");
      for (int64_t key = 0; key <= 8; ++key) {
        if (!tree.Insert(MakeIntKey(key), MakeTestRid(key))) {
          failures.Add("phase2 Insert(" + std::to_string(key) + ") returned false for a new key");
        }
        token.Tick();
      }
      token.SetStage("done");
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    release_guard.store(true, std::memory_order_release);
    holder.join();
    inserter.join();
    EXPECT_TRUE(failures.ok()) << failures.Dump();

    for (int64_t key = 0; key <= 8; ++key) {
      model.emplace(key, MakeTestRid(key));
    }
    const auto report = CheckTree(tree, env.bpm_.get(), env.comparator_, model, "phase2-post-root-split");
    EXPECT_TRUE(report.ok()) << report.ToString();
  }
}

}  // namespace

}  // namespace bustub
