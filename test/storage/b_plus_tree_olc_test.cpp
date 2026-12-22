//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_olc_test.cpp
//
// Tests for the opt-in OLC point-read prototype:
//   * FrameHeader seqlock-style versions and guard move/drop invariants
//   * optimistic pin-only read guards
//   * epoch-based deferred reclamation and slot exhaustion
//   * OLC retry/validation and crabbing fallback
//   * concurrent root churn with stable-key point reads
//   * tree retirement deferral until an epoch reader exits
//
// This mode is optimistic readers + pessimistic writers.  It is not a full
// OLC read/write index; see docs/B+树并发控制_LatchCrabbing实践.md.
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "buffer/epoch_reclaimer.h"
#include "gtest/gtest.h"
#include "storage/b_plus_tree_test_harness.h"
#include "storage/index/b_plus_tree.h"

namespace bustub {

namespace {

void SetEnvVar(const char *name, const char *value) {
#ifdef _WIN32
  _putenv_s(name, value);
#else
  setenv(name, value, 1);
#endif
}

void UnsetEnvVar(const char *name) {
#ifdef _WIN32
  _putenv_s(name, "");
#else
  unsetenv(name);
#endif
}

class ScopedEnv {
 public:
  ScopedEnv(const char *name, const char *value) : name_(name) {
    const char *old = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
    if (old != nullptr) {
      old_value_ = std::string(old);
    }
    SetEnvVar(name, value);
  }

  ~ScopedEnv() {
    if (old_value_.has_value()) {
      SetEnvVar(name_.c_str(), old_value_->c_str());
    } else {
      UnsetEnvVar(name_.c_str());
    }
  }

  ScopedEnv(const ScopedEnv &) = delete;
  auto operator=(const ScopedEnv &) -> ScopedEnv & = delete;

 private:
  std::string name_;
  std::optional<std::string> old_value_;
};

class Gate {
 public:
  void Wait() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait(lock, [this] { return open_; });
  }

  void Open() {
    std::lock_guard<std::mutex> lock(mu_);
    open_ = true;
    cv_.notify_all();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool open_{false};
};

class CountingDiskManager : public DiskManagerUnlimitedMemory {
 public:
  void DeletePage(page_id_t page_id) override {
    deletes_.fetch_add(1, std::memory_order_relaxed);
    DiskManagerUnlimitedMemory::DeletePage(page_id);
  }

  auto Deletes() const -> size_t { return deletes_.load(std::memory_order_relaxed); }

 private:
  std::atomic<size_t> deletes_{0};
};

auto OutMatches(const std::vector<RID> &out, const RID &expected) -> bool {
  return out.size() == 1 && out[0] == expected;
}

}  // namespace

TEST(BPlusTreeOlcTest, WriteGuardVersionParityAndHeaderVersion) {
  IntTreeTestEnv env(16);
  const page_id_t page_id = env.bpm_->NewPage();

  {
    auto initial = env.bpm_->CheckedOptimisticReadPage(page_id);
    ASSERT_TRUE(initial.has_value());
    EXPECT_EQ((initial->GetVersion() & 1ULL), 0ULL);
    initial->Drop();
  }

  WritePageGuard writer = env.bpm_->WritePage(page_id);
  const uint64_t odd_version = writer.GetVersion();
  EXPECT_EQ((odd_version & 1ULL), 1ULL);

  {
    auto probe = env.bpm_->CheckedOptimisticReadPage(page_id);
    ASSERT_TRUE(probe.has_value());
    EXPECT_EQ(probe->GetVersion(), odd_version);
    probe->Drop();
  }

  // Move construction/assignment transfer the open version hook exactly once.
  WritePageGuard moved = std::move(writer);
  writer.Drop();
  {
    auto probe = env.bpm_->CheckedOptimisticReadPage(page_id);
    ASSERT_TRUE(probe.has_value());
    EXPECT_EQ(probe->GetVersion(), odd_version);
    probe->Drop();
  }
  WritePageGuard assigned;
  assigned = std::move(moved);
  moved.Drop();
  {
    auto probe = env.bpm_->CheckedOptimisticReadPage(page_id);
    ASSERT_TRUE(probe.has_value());
    EXPECT_EQ(probe->GetVersion(), odd_version);
    probe->Drop();
  }
  assigned.Drop();
  const uint64_t stable_version = odd_version + 1;
  EXPECT_EQ((stable_version & 1ULL), 0ULL);
  {
    auto probe = env.bpm_->CheckedOptimisticReadPage(page_id);
    ASSERT_TRUE(probe.has_value());
    EXPECT_EQ(probe->GetVersion(), stable_version);
    probe->Drop();
  }
  // Repeated Drop must be a no-op and must not flip the version again.
  assigned.Drop();
  {
    auto probe = env.bpm_->CheckedOptimisticReadPage(page_id);
    ASSERT_TRUE(probe.has_value());
    EXPECT_EQ(probe->GetVersion(), stable_version);
    probe->Drop();
  }

  // The header page goes through the same WritePageGuard version hooks.
  {
    auto before = env.bpm_->CheckedOptimisticReadPage(env.header_page_id_);
    ASSERT_TRUE(before.has_value());
    const uint64_t header_before = before->GetVersion();
    EXPECT_EQ((header_before & 1ULL), 0ULL);
    before->Drop();

    auto header_writer = env.bpm_->WritePage(env.header_page_id_);
    const uint64_t header_odd = header_writer.GetVersion();
    EXPECT_EQ((header_odd & 1ULL), 1ULL);
    header_writer.Drop();
    auto after = env.bpm_->CheckedOptimisticReadPage(env.header_page_id_);
    ASSERT_TRUE(after.has_value());
    EXPECT_EQ(after->GetVersion(), header_odd + 1);
    EXPECT_EQ((after->GetVersion() & 1ULL), 0ULL);
    after->Drop();
  }

  const auto pin_count = env.bpm_->GetPinCount(page_id);
  ASSERT_TRUE(pin_count.has_value());
  EXPECT_EQ(*pin_count, 0ULL);
}

TEST(BPlusTreeOlcTest, OptimisticReadGuardMovesPinsAndInvalidPages) {
  IntTreeTestEnv env(16);
  const page_id_t page_id = env.bpm_->NewPage();

  {
    auto first = env.bpm_->CheckedOptimisticReadPage(page_id);
    ASSERT_TRUE(first.has_value());
    const auto pin_count = env.bpm_->GetPinCount(page_id);
    ASSERT_TRUE(pin_count.has_value());
    EXPECT_EQ(*pin_count, 1ULL);

    OptimisticReadPageGuard second = std::move(*first);
    first.reset();
    const auto after_move = env.bpm_->GetPinCount(page_id);
    ASSERT_TRUE(after_move.has_value());
    EXPECT_EQ(*after_move, 1ULL);
    EXPECT_EQ(second.GetPageId(), page_id);
    EXPECT_EQ((second.GetVersion() & 1ULL), 0ULL);
    second.Drop();
    second.Drop();
    const auto after_drop = env.bpm_->GetPinCount(page_id);
    ASSERT_TRUE(after_drop.has_value());
    EXPECT_EQ(*after_drop, 0ULL);
  }

  EXPECT_FALSE(env.bpm_->CheckedOptimisticReadPage(INVALID_PAGE_ID).has_value());
}

TEST(BPlusTreeOlcTest, EpochGuardNestedAndDeferredUntilExit) {
  std::vector<page_id_t> deleted;
  EpochReclaimer reclaimer([&](page_id_t page_id) {
    deleted.push_back(page_id);
    return true;
  });

  auto outer = reclaimer.TryEnter();
  ASSERT_TRUE(outer.has_value());
  auto nested = reclaimer.TryEnter();
  ASSERT_TRUE(nested.has_value());
  EXPECT_EQ(reclaimer.ActiveReaderCount(), 1ULL);

  reclaimer.Retire(7);
  reclaimer.TryReclaim();
  EXPECT_TRUE(deleted.empty());
  EXPECT_EQ(reclaimer.GetRetiredCount(), 1ULL);

  nested.reset();
  EXPECT_EQ(reclaimer.ActiveReaderCount(), 1ULL);
  reclaimer.TryReclaim();
  EXPECT_TRUE(deleted.empty());

  outer.reset();
  reclaimer.TryReclaim();
  EXPECT_EQ(deleted.size(), 1ULL);
  EXPECT_EQ(deleted[0], 7);
  EXPECT_EQ(reclaimer.ActiveReaderCount(), 0ULL);
  EXPECT_EQ(reclaimer.GetRetiredCount(), 0ULL);
}

TEST(BPlusTreeOlcTest, EpochReclaimerRetriesFailedDeleteCallback) {
  int calls = 0;
  std::vector<page_id_t> deleted;
  EpochReclaimer reclaimer([&](page_id_t page_id) {
    ++calls;
    if (calls == 1) {
      return false;
    }
    deleted.push_back(page_id);
    return true;
  });

  reclaimer.Retire(11);
  reclaimer.TryReclaim();
  EXPECT_EQ(calls, 1);
  EXPECT_TRUE(deleted.empty());
  EXPECT_EQ(reclaimer.GetRetiredCount(), 1ULL);

  reclaimer.TryReclaim();
  EXPECT_EQ(calls, 2);
  ASSERT_EQ(deleted.size(), 1ULL);
  EXPECT_EQ(deleted[0], 11);
  EXPECT_EQ(reclaimer.GetRetiredCount(), 0ULL);
}

TEST(BPlusTreeOlcTest, EpochReclaimerSlotExhaustionAndReuse) {
  std::atomic<int> deleted_count{0};
  EpochReclaimer reclaimer(
      [&](page_id_t) {
        deleted_count.fetch_add(1, std::memory_order_relaxed);
        return true;
      },
      2);

  Gate gate;
  std::atomic<int> entered{0};
  auto hold_slot = [&] {
    auto guard = reclaimer.TryEnter();
    if (guard.has_value()) {
      entered.fetch_add(1, std::memory_order_relaxed);
    }
    gate.Wait();
  };
  std::thread first(hold_slot);
  std::thread second(hold_slot);
  while (entered.load(std::memory_order_relaxed) < 2) {
    std::this_thread::yield();
  }
  EXPECT_EQ(reclaimer.ActiveReaderCount(), 2ULL);
  EXPECT_FALSE(reclaimer.TryEnter().has_value());

  reclaimer.Retire(42);
  reclaimer.TryReclaim();
  EXPECT_EQ(deleted_count.load(std::memory_order_relaxed), 0);
  EXPECT_EQ(reclaimer.GetRetiredCount(), 1ULL);

  gate.Open();
  first.join();
  second.join();
  reclaimer.TryReclaim();
  EXPECT_EQ(deleted_count.load(std::memory_order_relaxed), 1);
  EXPECT_EQ(reclaimer.ActiveReaderCount(), 0ULL);
  EXPECT_EQ(reclaimer.GetRetiredCount(), 0ULL);

  auto reused = reclaimer.TryEnter();
  EXPECT_TRUE(reused.has_value());
  reused.reset();
}

TEST(BPlusTreeOlcTest, BufferPoolDeleteFalseRetriesUntilPinReleased) {
  IntTreeTestEnv env(8);
  const page_id_t page_id = env.bpm_->NewPage();
  {
    auto writer = env.bpm_->WritePage(page_id);
    writer.Drop();
  }
  auto pin = env.bpm_->ReadPage(page_id);
  auto *reclaimer = env.bpm_->GetEpochReclaimer();
  ASSERT_NE(reclaimer, nullptr);

  reclaimer->Retire(page_id);
  reclaimer->TryReclaim();
  EXPECT_EQ(reclaimer->GetRetiredCount(), 1ULL);
  EXPECT_TRUE(env.bpm_->GetPinCount(page_id).has_value());

  pin.Drop();
  reclaimer->TryReclaim();
  EXPECT_EQ(reclaimer->GetRetiredCount(), 0ULL);
  EXPECT_FALSE(env.bpm_->GetPinCount(page_id).has_value());
}

TEST(BPlusTreeOlcTest, OlcRetriesThenSucceedsAfterVersionChange) {
  ScopedEnv mode("BUSTUB_BTREE_CONCURRENCY_MODE", "olc");
  ScopedEnv max_attempts("BUSTUB_OLC_MAX_ATTEMPTS", "1000000");
  IntTreeTestEnv env(64);
  IntBPlusTree<0> tree("olc_retry_then_success", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
  ASSERT_EQ(tree.GetConcurrencyMode(), IntBPlusTree<0>::ConcurrencyMode::kOlc);
  ASSERT_EQ(tree.GetOlcMaxAttempts(), 1000000);
  ASSERT_TRUE(tree.Insert(MakeIntKey(17), MakeTestRid(17)));

  // A held header write guard makes the in-memory header version odd. The OLC
  // reader must reject each attempt and retry; after the writer releases its
  // guard, a later attempt must succeed without falling back to crabbing.
  auto writer = env.bpm_->WritePage(env.header_page_id_);
  std::vector<RID> out;
  bool found = false;
  std::thread reader([&] { found = tree.GetValue(MakeIntKey(17), &out); });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (tree.GetOlcReadRetries() == 0 && tree.GetOlcReadFallbacks() == 0 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  writer.Drop();
  reader.join();

  EXPECT_TRUE(found);
  EXPECT_TRUE(OutMatches(out, MakeTestRid(17)));
  EXPECT_GE(tree.GetOlcReadRetries(), 1ULL);
  EXPECT_GE(tree.GetOlcReadAttempts(), 2ULL);
  EXPECT_EQ(tree.GetOlcReadFallbacks(), 0ULL);
}

TEST(BPlusTreeOlcTest, OlcFallsBackToCrabbingAfterMaxAttempts) {
  ScopedEnv mode("BUSTUB_BTREE_CONCURRENCY_MODE", "olc");
  ScopedEnv max_attempts("BUSTUB_OLC_MAX_ATTEMPTS", "2");
  IntTreeTestEnv env(64);
  IntBPlusTree<0> tree("olc_fallback", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
  ASSERT_EQ(tree.GetConcurrencyMode(), IntBPlusTree<0>::ConcurrencyMode::kOlc);
  ASSERT_EQ(tree.GetOlcMaxAttempts(), 2);
  ASSERT_TRUE(tree.Insert(MakeIntKey(23), MakeTestRid(23)));

  auto writer = env.bpm_->WritePage(env.header_page_id_);
  std::vector<RID> out;
  bool found = false;
  std::thread reader([&] { found = tree.GetValue(MakeIntKey(23), &out); });

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (tree.GetOlcReadFallbacks() == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
  // The fallback is now blocked in GetValueCrabbing on the header read latch.
  writer.Drop();
  reader.join();

  EXPECT_TRUE(found);
  EXPECT_TRUE(OutMatches(out, MakeTestRid(23)));
  EXPECT_EQ(tree.GetOlcReadAttempts(), 2ULL);
  EXPECT_EQ(tree.GetOlcReadRetries(), 2ULL);
  EXPECT_EQ(tree.GetOlcReadFallbacks(), 1ULL);
  auto header_probe = env.bpm_->CheckedOptimisticReadPage(env.header_page_id_);
  ASSERT_TRUE(header_probe.has_value());
  EXPECT_EQ((header_probe->GetVersion() & 1ULL), 0ULL);
}

TEST(BPlusTreeOlcTest, OlcReadsStableKeysDuringConcurrentRootChurn) {
  ScopedEnv mode("BUSTUB_BTREE_CONCURRENCY_MODE", "olc");
  IntTreeTestEnv env(512);
  IntBPlusTree<0> tree("olc_root_churn", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 3);
  ASSERT_EQ(tree.GetConcurrencyMode(), IntBPlusTree<0>::ConcurrencyMode::kOlc);

  constexpr int kStableKeys = 8;
  for (int key = 0; key < kStableKeys; ++key) {
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), MakeTestRid(key)));
  }

  std::atomic<bool> stop{false};
  std::atomic<uint64_t> failures{0};
  std::atomic<uint64_t> reads{0};
  std::vector<std::thread> readers;
  for (int t = 0; t < 3; ++t) {
    readers.emplace_back([&] {
      while (!stop.load(std::memory_order_relaxed)) {
        for (int key = 0; key < kStableKeys; ++key) {
          std::vector<RID> out;
          const bool found = tree.GetValue(MakeIntKey(key), &out);
          reads.fetch_add(1, std::memory_order_relaxed);
          if (!found || !OutMatches(out, MakeTestRid(key))) {
            failures.fetch_add(1, std::memory_order_relaxed);
          }
        }
        std::this_thread::yield();
      }
    });
  }

  // Auxiliary keys force root/internal/leaf splits and merges while the
  // persistent keys are never removed, so successful reads must always return
  // the original RIDs.
  for (int round = 0; round < 3; ++round) {
    for (int i = 0; i < 80; ++i) {
      const int key = 1000 + round * 100 + i;
      ASSERT_TRUE(tree.Insert(MakeIntKey(key), MakeTestRid(key)));
    }
    for (int i = 0; i < 80; ++i) {
      const int key = 1000 + round * 100 + i;
      tree.Remove(MakeIntKey(key));
    }
  }
  stop.store(true, std::memory_order_relaxed);
  for (auto &reader : readers) {
    reader.join();
  }

  EXPECT_EQ(failures.load(std::memory_order_relaxed), 0ULL);
  EXPECT_GT(reads.load(std::memory_order_relaxed), 0ULL);
  EXPECT_GT(tree.GetOlcReadAttempts(), 0ULL);
  for (int key = 0; key < kStableKeys; ++key) {
    std::vector<RID> out;
    ASSERT_TRUE(tree.GetValue(MakeIntKey(key), &out));
    EXPECT_TRUE(OutMatches(out, MakeTestRid(key)));
  }
  for (int round = 0; round < 3; ++round) {
    for (int i = 0; i < 80; i += 17) {
      const int key = 1000 + round * 100 + i;
      std::vector<RID> out;
      EXPECT_FALSE(tree.GetValue(MakeIntKey(key), &out));
      EXPECT_TRUE(out.empty());
    }
  }
}

TEST(BPlusTreeOlcTest, OlcRetirementsWaitForEpochReaderBeforeDelete) {
  ScopedEnv mode("BUSTUB_BTREE_CONCURRENCY_MODE", "olc");
  CountingDiskManager disk;
  BufferPoolManager bpm(256, &disk);
  auto schema = ParseCreateStatement("a bigint");
  IntTestComparator comparator(schema.get());
  const page_id_t header_id = bpm.NewPage();
  IntBPlusTree<0> tree("olc_epoch_reclaim", header_id, &bpm, comparator, 4, 3);
  ASSERT_EQ(tree.GetConcurrencyMode(), IntBPlusTree<0>::ConcurrencyMode::kOlc);

  for (int key = 0; key < 64; ++key) {
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), MakeTestRid(key)));
  }
  const size_t baseline_deletes = disk.Deletes();

  auto reader = bpm.GetEpochReclaimer()->TryEnter();
  ASSERT_TRUE(reader.has_value());
  for (int key = 0; key < 64; ++key) {
    tree.Remove(MakeIntKey(key));
  }

  // Merge/root-collapse retirements are queued, not deleted, while the epoch
  // reader is active.
  EXPECT_GT(bpm.GetEpochReclaimer()->GetRetiredCount(), 0ULL);
  EXPECT_EQ(disk.Deletes(), baseline_deletes);

  reader.reset();
  EXPECT_EQ(bpm.GetEpochReclaimer()->GetRetiredCount(), 0ULL);
  EXPECT_GT(disk.Deletes(), baseline_deletes);
}

}  // namespace bustub
