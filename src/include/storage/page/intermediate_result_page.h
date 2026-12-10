//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// intermediate_result_page.h
//
// Identification: src/include/storage/page/intermediate_result_page.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/macros.h"
#include "storage/table/tuple.h"

namespace bustub {

/**
 * Page to hold the intermediate data for external merge sort and hash join.
 * Supports variable-length tuples.
 */
class IntermediateResultPage {
 public:
  static constexpr uint32_t HEADER_SIZE = sizeof(uint32_t) * 2;
  static constexpr uint32_t RECORD_HEADER_SIZE = sizeof(uint32_t) + sizeof(page_id_t) + sizeof(uint32_t);

  void Init() {
    num_tuples_ = 0;
    free_offset_ = HEADER_SIZE;
  }

  auto GetNumTuples() const -> uint32_t { return num_tuples_; }

  auto Insert(const Tuple &tuple) -> bool {
    const auto needed = RECORD_HEADER_SIZE + tuple.GetLength();
    if (free_offset_ + needed > BUSTUB_PAGE_SIZE) {
      return false;
    }
    auto *storage = reinterpret_cast<char *>(this) + free_offset_;
    const auto length = tuple.GetLength();
    std::memcpy(storage, &length, sizeof(length));
    storage += sizeof(length);
    const auto rid_page = tuple.GetRid().GetPageId();
    const auto rid_slot = tuple.GetRid().GetSlotNum();
    std::memcpy(storage, &rid_page, sizeof(rid_page));
    storage += sizeof(rid_page);
    std::memcpy(storage, &rid_slot, sizeof(rid_slot));
    storage += sizeof(rid_slot);
    std::memcpy(storage, tuple.GetData(), tuple.GetLength());
    free_offset_ += needed;
    num_tuples_++;
    return true;
  }

  auto GetTuple(uint32_t index) const -> Tuple {
    BUSTUB_ENSURE(index < num_tuples_, "intermediate result tuple index out of range");
    uint32_t offset = HEADER_SIZE;
    for (uint32_t i = 0; i < index; i++) {
      uint32_t length;
      std::memcpy(&length, reinterpret_cast<const char *>(this) + offset, sizeof(length));
      offset += RECORD_HEADER_SIZE + length;
    }
    const auto *storage = reinterpret_cast<const char *>(this) + offset;
    uint32_t length;
    std::memcpy(&length, storage, sizeof(length));
    storage += sizeof(length);
    page_id_t rid_page;
    uint32_t rid_slot;
    std::memcpy(&rid_page, storage, sizeof(rid_page));
    storage += sizeof(rid_page);
    std::memcpy(&rid_slot, storage, sizeof(rid_slot));
    storage += sizeof(rid_slot);
    return Tuple{RID{rid_page, rid_slot}, storage, length};
  }

 private:
  uint32_t num_tuples_{0};
  uint32_t free_offset_{HEADER_SIZE};
};

}  // namespace bustub
