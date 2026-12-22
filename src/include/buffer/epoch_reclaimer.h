//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// epoch_reclaimer.h
//
// Identification: src/include/buffer/epoch_reclaimer.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <vector>

#include "common/config.h"

namespace bustub {

/**
 * @brief Epoch-based deferred reclamation for optimistic B+ tree readers.
 *
 * A reader enters an epoch guard before reading any tree page and keeps it until
 * it no longer needs any page ID that it observed. A writer that unlinks a page
 * retires the page ID instead of calling BufferPoolManager::DeletePage()
 * immediately. TryReclaim() advances the global epoch and invokes the configured
 * reclaim callback only for records whose retire epoch is older than every
 * active reader.
 *
 * This class deliberately has no dependency on BufferPoolManager; the buffer
 * pool supplies a callback that calls DeletePage(). If DeletePage() returns
 * false (for example because a latched reader still pins the frame), the record
 * is queued again for a later attempt.
 *
 * Guards are thread-affine: a guard must be destroyed on the thread that
 * created it. Slots are assigned lazily per thread; nested guards reuse the
 * outer slot. When all slots are occupied, TryEnter() returns std::nullopt and
 * the caller is expected to fall back to the latched read path.
 */
class EpochReclaimer {
 public:
  using ReclaimFn = std::function<bool(page_id_t)>;

  static constexpr uint32_t kDefaultSlots = 64;
  static constexpr uint64_t kNoActiveEpoch = std::numeric_limits<uint64_t>::max();

  class Guard {
   public:
    Guard() = default;
    Guard(const Guard &) = delete;
    auto operator=(const Guard &) -> Guard & = delete;
    Guard(Guard &&that) noexcept;
    auto operator=(Guard &&that) noexcept -> Guard &;
    ~Guard();

    void Drop();
    auto IsValid() const -> bool { return owner_ != nullptr; }
    auto GetSlot() const -> uint32_t { return slot_; }
    auto GetEpoch() const -> uint64_t { return epoch_; }

   private:
    friend class EpochReclaimer;
    Guard(EpochReclaimer *owner, uint32_t slot, uint64_t epoch)
        : owner_(owner), slot_(slot), epoch_(epoch) {}

    EpochReclaimer *owner_{nullptr};
    uint32_t slot_{0};
    uint64_t epoch_{0};
  };

  explicit EpochReclaimer(ReclaimFn reclaim_fn, uint32_t max_slots = kDefaultSlots);
  ~EpochReclaimer();
  EpochReclaimer(const EpochReclaimer &) = delete;
  auto operator=(const EpochReclaimer &) -> EpochReclaimer & = delete;

  auto TryEnter() -> std::optional<Guard>;
  void Retire(page_id_t page_id);
  void TryReclaim();

  auto GetRetiredCount() const -> size_t { return retired_count_.load(std::memory_order_acquire); }
  auto GetCurrentEpoch() const -> uint64_t { return global_epoch_.load(std::memory_order_acquire); }
  auto MaxSlots() const -> uint32_t { return max_slots_; }
  auto ActiveReaderCount() const -> size_t;

 private:
  friend class Guard;

  struct alignas(64) Slot {
    std::atomic<uint64_t> epoch{0};
  };

  struct ThreadLease {
    uint64_t instance_id;
    uint32_t slot;
    uint32_t depth;
    uint64_t epoch;
  };

  struct RetiredRecord {
    uint64_t retire_epoch;
    page_id_t page_id;
  };

  void Leave(uint32_t slot);

  uint32_t max_slots_;
  std::vector<Slot> slots_;
  mutable std::mutex slots_mutex_;
  std::atomic<uint64_t> global_epoch_{1};
  std::atomic<size_t> retired_count_{0};

  std::mutex retire_mutex_;
  std::vector<RetiredRecord> retired_;

  ReclaimFn reclaim_fn_;
  const uint64_t instance_id_;
  static std::atomic<uint64_t> next_instance_id_;
  static thread_local std::vector<ThreadLease> tls_leases_;
};

// Preferred descriptive names for callers/tests; the implementation lives in
// EpochReclaimer because the buffer pool owns its reclamation callback and
// frame lifetime. EpochManager is an equivalent alias for the planned role.
using EpochGuard = EpochReclaimer::Guard;
using EpochManager = EpochReclaimer;

}  // namespace bustub
