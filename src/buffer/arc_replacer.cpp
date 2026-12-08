// :bustub-keep-private:
//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// arc_replacer.cpp
//
// Identification: src/buffer/arc_replacer.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "buffer/arc_replacer.h"
#include <algorithm>
#include <optional>
#include "common/config.h"
#include "common/macros.h"

namespace bustub {

ArcReplacer::ArcReplacer(size_t num_frames) : replacer_size_(num_frames) {}

/**
 * TODO(P1): Add implementation
 *
 * @brief Performs the Replace operation as described by the writeup
 * that evicts from either mfu_ or mru_ into its corresponding ghost list
 * according to balancing policy.
 *
 * If you wish to refer to the original ARC paper, please note that there are
 * two changes in our implementation:
 * 1. When the size of mru_ equals the target size, we don't check
 * the last access as the paper did when deciding which list to evict from.
 * This is fine since the original decision is stated to be arbitrary.
 * 2. Entries that are not evictable are skipped. If all entries from the desired side
 * (mru_ / mfu_) are pinned, we instead try victimize the other side (mfu_ / mru_),
 * and move it to its corresponding ghost list (mfu_ghost_ / mru_ghost_).
 *
 * @return frame id of the evicted frame, or std::nullopt if cannot evict
 */
auto ArcReplacer::Evict() -> std::optional<frame_id_t> {
  std::scoped_lock lock(latch_);
  if (curr_size_ == 0) {
    return std::nullopt;
  }

  // The ARC target p describes how many entries we prefer to keep in MRU.
  // When the sizes are equal, the project specification chooses MRU.
  const bool prefer_mru = mru_.size() >= mru_target_size_;

  auto evict_from_mru = [&]() -> std::optional<frame_id_t> {
    for (auto list_it = mru_.begin(); list_it != mru_.end(); ++list_it) {
      const frame_id_t frame_id = *list_it;
      const auto status_it = alive_map_.find(frame_id);
      BUSTUB_ENSURE(status_it != alive_map_.end(), "MRU list and alive map are inconsistent");
      if (!status_it->second->evictable_) {
        continue;
      }

      const auto status = status_it->second;
      const page_id_t page_id = status->page_id_;
      mru_.erase(list_it);
      alive_iterators_.erase(frame_id);
      alive_map_.erase(status_it);
      curr_size_--;

      status->arc_status_ = ArcStatus::MRU_GHOST;
      status->evictable_ = false;
      auto ghost_it = mru_ghost_.insert(mru_ghost_.end(), page_id);
      ghost_map_[page_id] = status;
      ghost_iterators_[page_id] = ghost_it;
      return frame_id;
    }
    return std::nullopt;
  };

  auto evict_from_mfu = [&]() -> std::optional<frame_id_t> {
    // MFU stores the most recently used entry at the front, so its oldest
    // entry (the replacement candidate) is at the back.
    for (auto list_it = mfu_.end(); list_it != mfu_.begin();) {
      --list_it;
      const frame_id_t frame_id = *list_it;
      const auto status_it = alive_map_.find(frame_id);
      BUSTUB_ENSURE(status_it != alive_map_.end(), "MFU list and alive map are inconsistent");
      if (!status_it->second->evictable_) {
        continue;
      }

      const auto status = status_it->second;
      const page_id_t page_id = status->page_id_;
      mfu_.erase(list_it);
      alive_iterators_.erase(frame_id);
      alive_map_.erase(status_it);
      curr_size_--;

      status->arc_status_ = ArcStatus::MFU_GHOST;
      status->evictable_ = false;
      auto ghost_it = mfu_ghost_.insert(mfu_ghost_.begin(), page_id);
      ghost_map_[page_id] = status;
      ghost_iterators_[page_id] = ghost_it;
      return frame_id;
    }
    return std::nullopt;
  };

  if (prefer_mru) {
    if (auto victim = evict_from_mru(); victim.has_value()) {
      return victim;
    }
    return evict_from_mfu();
  }
  if (auto victim = evict_from_mfu(); victim.has_value()) {
    return victim;
  }
  return evict_from_mru();
}

/**
 * TODO(P1): Add implementation
 *
 * @brief Record access to a frame, adjusting ARC bookkeeping accordingly
 * by bring the accessed page to the front of mfu_ if it exists in any of the lists
 * or the front of mru_ if it does not.
 *
 * Performs the operations EXCEPT REPLACE described in original paper, which is
 * handled by `Evict()`.
 *
 * Consider the following four cases, handle accordingly:
 * 1. Access hits mru_ or mfu_
 * 2/3. Access hits mru_ghost_ / mfu_ghost_
 * 4. Access misses all the lists
 *
 * This routine performs all changes to the four lists as preperation
 * for `Evict()` to simply find and evict a victim into ghost lists.
 *
 * Note that frame_id is used as identifier for alive pages and
 * page_id is used as identifier for the ghost pages, since page_id is
 * the unique identifier to the page after it's dead.
 * Using page_id for alive pages should be the same since it's one to one mapping,
 * but using frame_id is slightly more intuitive.
 *
 * @param frame_id id of frame that received a new access.
 * @param page_id id of page that is mapped to the frame.
 * @param access_type type of access that was received. This parameter is only needed for
 * leaderboard tests.
 */
void ArcReplacer::RecordAccess(frame_id_t frame_id, page_id_t page_id, [[maybe_unused]] AccessType access_type) {
  std::scoped_lock lock(latch_);
  if (replacer_size_ == 0) {
    return;
  }

  // A frame id normally disappears from alive_map_ before it is reused. The
  // cleanup below also makes this method robust to a caller reusing a frame id
  // directly.
  if (const auto alive_it = alive_map_.find(frame_id); alive_it != alive_map_.end()) {
    const auto status = alive_it->second;
    if (status->page_id_ == page_id) {
      if (status->arc_status_ == ArcStatus::MRU) {
        mru_.erase(alive_iterators_.at(frame_id));
        mfu_.push_front(frame_id);
        alive_iterators_[frame_id] = mfu_.begin();
        status->arc_status_ = ArcStatus::MFU;
      } else {
        mfu_.splice(mfu_.begin(), mfu_, alive_iterators_.at(frame_id));
        alive_iterators_[frame_id] = mfu_.begin();
      }
      return;
    }

    if (status->arc_status_ == ArcStatus::MRU) {
      mru_.erase(alive_iterators_.at(frame_id));
    } else {
      mfu_.erase(alive_iterators_.at(frame_id));
    }
    if (status->evictable_) {
      curr_size_--;
    }
    alive_iterators_.erase(frame_id);
    alive_map_.erase(alive_it);
  }

  if (const auto ghost_it = ghost_map_.find(page_id); ghost_it != ghost_map_.end()) {
    const auto status = ghost_it->second;
    if (status->arc_status_ == ArcStatus::MRU_GHOST) {
      const size_t b1 = mru_ghost_.size();
      const size_t b2 = mfu_ghost_.size();
      const size_t delta = std::max<size_t>(1, b2 / b1);
      mru_target_size_ = std::min(replacer_size_, mru_target_size_ + delta);
      mru_ghost_.erase(ghost_iterators_.at(page_id));
    } else {
      const size_t b1 = mru_ghost_.size();
      const size_t b2 = mfu_ghost_.size();
      const size_t delta = std::max<size_t>(1, b1 / b2);
      mru_target_size_ = (delta > mru_target_size_) ? 0 : mru_target_size_ - delta;
      mfu_ghost_.erase(ghost_iterators_.at(page_id));
    }
    ghost_iterators_.erase(page_id);
    ghost_map_.erase(ghost_it);

    auto status_alive = std::make_shared<FrameStatus>(page_id, frame_id, false, ArcStatus::MFU);
    mfu_.push_front(frame_id);
    alive_iterators_[frame_id] = mfu_.begin();
    alive_map_[frame_id] = std::move(status_alive);
    return;
  }

  // Case IV (a complete miss): keep the total history bounded by 2C. When
  // the MRU side plus its ghost is already full, discard its oldest ghost;
  // otherwise, a full history is trimmed from the MFU ghost side.
  if (mru_.size() + mru_ghost_.size() == replacer_size_) {
    if (mru_.size() < replacer_size_ && !mru_ghost_.empty()) {
      const page_id_t old_page = mru_ghost_.front();
      mru_ghost_.pop_front();
      ghost_iterators_.erase(old_page);
      ghost_map_.erase(old_page);
    }
  } else if (mru_.size() + mfu_.size() + mru_ghost_.size() + mfu_ghost_.size() >= 2 * replacer_size_ &&
             !mfu_ghost_.empty()) {
    const page_id_t old_page = mfu_ghost_.back();
    mfu_ghost_.pop_back();
    ghost_iterators_.erase(old_page);
    ghost_map_.erase(old_page);
  }

  auto status = std::make_shared<FrameStatus>(page_id, frame_id, false, ArcStatus::MRU);
  mru_.push_back(frame_id);
  alive_iterators_[frame_id] = std::prev(mru_.end());
  alive_map_[frame_id] = std::move(status);
}

/**
 * TODO(P1): Add implementation
 *
 * @brief Toggle whether a frame is evictable or non-evictable. This function also
 * controls replacer's size. Note that size is equal to number of evictable entries.
 *
 * If a frame was previously evictable and is to be set to non-evictable, then size should
 * decrement. If a frame was previously non-evictable and is to be set to evictable,
 * then size should increment.
 *
 * If frame id is invalid, throw an exception or abort the process.
 *
 * For other scenarios, this function should terminate without modifying anything.
 *
 * @param frame_id id of frame whose 'evictable' status will be modified
 * @param set_evictable whether the given frame is evictable or not
 */
void ArcReplacer::SetEvictable(frame_id_t frame_id, bool set_evictable) {
  std::scoped_lock lock(latch_);
  const auto it = alive_map_.find(frame_id);
  BUSTUB_ENSURE(it != alive_map_.end(), "frame id is not present in the ARC replacer");
  if (it->second->evictable_ == set_evictable) {
    return;
  }
  it->second->evictable_ = set_evictable;
  if (set_evictable) {
    curr_size_++;
  } else {
    curr_size_--;
  }
}

/**
 * TODO(P1): Add implementation
 *
 * @brief Remove an evictable frame from replacer.
 * This function should also decrement replacer's size if removal is successful.
 *
 * Note that this is different from evicting a frame, which always remove the frame
 * decided by the ARC algorithm.
 *
 * If Remove is called on a non-evictable frame, throw an exception or abort the
 * process.
 *
 * If specified frame is not found, directly return from this function.
 *
 * @param frame_id id of frame to be removed
 */
void ArcReplacer::Remove(frame_id_t frame_id) {
  std::scoped_lock lock(latch_);
  const auto it = alive_map_.find(frame_id);
  if (it == alive_map_.end()) {
    return;
  }
  BUSTUB_ENSURE(it->second->evictable_, "cannot remove a non-evictable frame");
  if (it->second->arc_status_ == ArcStatus::MRU) {
    mru_.erase(alive_iterators_.at(frame_id));
  } else {
    mfu_.erase(alive_iterators_.at(frame_id));
  }
  alive_iterators_.erase(frame_id);
  alive_map_.erase(it);
  curr_size_--;
}

/**
 * TODO(P1): Add implementation
 *
 * @brief Return replacer's size, which tracks the number of evictable frames.
 *
 * @return size_t
 */
auto ArcReplacer::Size() -> size_t {
  std::scoped_lock lock(latch_);
  return curr_size_;
}

}  // namespace bustub
