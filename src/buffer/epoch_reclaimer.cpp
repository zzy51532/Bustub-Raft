//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// epoch_reclaimer.cpp
//
// Identification: src/buffer/epoch_reclaimer.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "buffer/epoch_reclaimer.h"

#include <algorithm>
#include <utility>

#include "common/macros.h"

namespace bustub {

std::atomic<uint64_t> EpochReclaimer::next_instance_id_{1};
thread_local std::vector<EpochReclaimer::ThreadLease> EpochReclaimer::tls_leases_;

EpochReclaimer::EpochReclaimer(ReclaimFn reclaim_fn, uint32_t max_slots)
    : max_slots_(std::max<uint32_t>(1, max_slots)),
      slots_(max_slots_),
      reclaim_fn_(std::move(reclaim_fn)),
      instance_id_(next_instance_id_.fetch_add(1, std::memory_order_relaxed)) {}  // NOLINT

EpochReclaimer::~EpochReclaimer() = default;

EpochReclaimer::Guard::Guard(Guard &&that) noexcept
    : owner_(that.owner_), slot_(that.slot_), epoch_(that.epoch_) {
  that.owner_ = nullptr;
  that.slot_ = 0;
  that.epoch_ = 0;
}

auto EpochReclaimer::Guard::operator=(Guard &&that) noexcept -> Guard & {
  if (this == &that) {
    return *this;
  }
  Drop();
  owner_ = that.owner_;
  slot_ = that.slot_;
  epoch_ = that.epoch_;
  that.owner_ = nullptr;
  that.slot_ = 0;
  that.epoch_ = 0;
  return *this;
}

EpochReclaimer::Guard::~Guard() { Drop(); }

void EpochReclaimer::Guard::Drop() {
  if (owner_ == nullptr) {
    return;
  }
  auto *owner = owner_;
  owner->Leave(slot_);
  owner_ = nullptr;
  slot_ = 0;
  epoch_ = 0;
}

auto EpochReclaimer::TryEnter() -> std::optional<Guard> {
  auto &leases = tls_leases_;
  ThreadLease *lease = nullptr;
  for (auto &entry : leases) {
    if (entry.instance_id == instance_id_) {
      lease = &entry;
      break;
    }
  }

  if (lease != nullptr && lease->depth > 0) {
    ++lease->depth;
    return Guard(this, lease->slot, lease->epoch);
  }

  uint32_t slot_index = max_slots_;
  uint64_t entered_epoch = 0;
  {
    std::lock_guard<std::mutex> lock(slots_mutex_);
    if (lease != nullptr && slots_[lease->slot].epoch.load(std::memory_order_relaxed) == 0) {
      slot_index = lease->slot;
    } else {
      for (uint32_t i = 0; i < max_slots_; ++i) {
        if (slots_[i].epoch.load(std::memory_order_relaxed) == 0) {
          slot_index = i;
          break;
        }
      }
    }
    if (slot_index == max_slots_) {
      return std::nullopt;
    }
    entered_epoch = global_epoch_.load(std::memory_order_acquire);
    slots_[slot_index].epoch.store(entered_epoch, std::memory_order_release);
  }

  if (lease == nullptr) {
    leases.push_back(ThreadLease{instance_id_, slot_index, 1, entered_epoch});
  } else {
    lease->slot = slot_index;
    lease->depth = 1;
    lease->epoch = entered_epoch;
  }
  return Guard(this, slot_index, entered_epoch);
}

void EpochReclaimer::Leave(uint32_t slot) {
  for (auto &lease : tls_leases_) {
    if (lease.instance_id != instance_id_ || lease.slot != slot) {
      continue;
    }
    BUSTUB_ENSURE(lease.depth > 0, "epoch guard left an inactive reader slot");
    --lease.depth;
    if (lease.depth == 0) {
      slots_[slot].epoch.store(0, std::memory_order_release);
      if (retired_count_.load(std::memory_order_acquire) != 0) {
        TryReclaim();
      }
    }
    return;
  }
  BUSTUB_ENSURE(false, "epoch guard left without a registered reader slot");
}

auto EpochReclaimer::ActiveReaderCount() const -> size_t {
  size_t active = 0;
  for (const auto &slot : slots_) {
    if (slot.epoch.load(std::memory_order_acquire) != 0) {
      ++active;
    }
  }
  return active;
}

void EpochReclaimer::Retire(page_id_t page_id) {
  if (page_id == INVALID_PAGE_ID) {
    return;
  }
  std::lock_guard<std::mutex> lock(retire_mutex_);
  const uint64_t retire_epoch = global_epoch_.load(std::memory_order_acquire);
  retired_.push_back(RetiredRecord{retire_epoch, page_id});
  retired_count_.store(retired_.size(), std::memory_order_release);
}

void EpochReclaimer::TryReclaim() {
  std::vector<RetiredRecord> ready;
  {
    // Serialize epoch entry, epoch advancement and the active-reader scan while
    // holding both locks in one fixed order (slots_mutex_ -> retire_mutex_).
    std::lock_guard<std::mutex> slots_lock(slots_mutex_);
    std::lock_guard<std::mutex> retire_lock(retire_mutex_);
    if (retired_.empty()) {
      return;
    }

    // Advance the global epoch before taking the active-epoch snapshot. A new
    // reader entering after this point cannot have observed a page retired in
    // the previous epoch; readers already active keep their older epoch.
    global_epoch_.fetch_add(1, std::memory_order_acq_rel);
    uint64_t min_active = kNoActiveEpoch;
    for (const auto &slot : slots_) {
      const uint64_t active_epoch = slot.epoch.load(std::memory_order_acquire);
      if (active_epoch != 0 && active_epoch < min_active) {
        min_active = active_epoch;
      }
    }

    std::vector<RetiredRecord> still_retired;
    still_retired.reserve(retired_.size());
    for (const auto &record : retired_) {
      if (record.retire_epoch < min_active) {
        ready.push_back(record);
      } else {
        still_retired.push_back(record);
      }
    }
    retired_.swap(still_retired);
    retired_count_.store(retired_.size(), std::memory_order_release);
  }

  if (ready.empty()) {
    return;
  }

  std::vector<RetiredRecord> failed;
  failed.reserve(ready.size());
  for (const auto &record : ready) {
    if (!reclaim_fn_ || !reclaim_fn_(record.page_id)) {
      failed.push_back(record);
    }
  }
  if (!failed.empty()) {
    std::lock_guard<std::mutex> retire_lock(retire_mutex_);
    retired_.insert(retired_.end(), failed.begin(), failed.end());
    retired_count_.store(retired_.size(), std::memory_order_release);
  }
}

}  // namespace bustub
