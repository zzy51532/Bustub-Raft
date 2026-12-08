//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_leaf_page.cpp
//
// Identification: src/storage/page/b_plus_tree_leaf_page.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <sstream>

#include "common/exception.h"
#include "common/macros.h"
#include "common/rid.h"
#include "storage/page/b_plus_tree_leaf_page.h"

namespace bustub {

/*****************************************************************************
 * HELPER METHODS AND UTILITIES
 *****************************************************************************/

/**
 * @brief Init method after creating a new leaf page
 *
 * After creating a new leaf page from buffer pool, must call initialize method to set default values,
 * including set page type, set current size to zero, set page id/parent id, set
 * next page id and set max size.
 *
 * @param max_size Max size of the leaf node
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_LEAF_PAGE_TYPE::Init(int max_size) {
  SetPageType(IndexPageType::LEAF_PAGE);
  SetSize(0);
  SetMaxSize(max_size);
  next_page_id_ = INVALID_PAGE_ID;
  num_tombstones_ = 0;
  for (size_t i = 0; i < LEAF_PAGE_TOMB_CNT; i++) {
    tombstones_[i] = 0;
  }
}

/**
 * @brief Helper function for fetching tombstones of a page.
 * @return The last `NumTombs` keys with pending deletes in this page in order of recency (oldest at front).
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::GetTombstones() const -> std::vector<KeyType> {
  std::vector<KeyType> result;
  result.reserve(num_tombstones_);
  for (size_t i = 0; i < num_tombstones_; i++) {
    BUSTUB_ENSURE(tombstones_[i] < static_cast<size_t>(GetSize()), "leaf tombstone index is invalid");
    result.push_back(key_array_[tombstones_[i]]);
  }
  return result;
}

/**
 * Helper methods to set/get next page id
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::GetNextPageId() const -> page_id_t { return next_page_id_; }

FULL_INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_LEAF_PAGE_TYPE::SetNextPageId(page_id_t next_page_id) {
  next_page_id_ = next_page_id;
}

/*
 * Helper method to find and return the key associated with input "index" (a.k.a
 * array offset)
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::KeyAt(int index) const -> const KeyType & {
  BUSTUB_ENSURE(index >= 0 && index < GetSize(), "leaf page key index out of range");
  return key_array_[index];
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::ValueAt(int index) const -> const ValueType & {
  BUSTUB_ENSURE(index >= 0 && index < GetSize(), "leaf page value index out of range");
  return rid_array_[index];
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_LEAF_PAGE_TYPE::SetValueAt(int index, const ValueType &value) {
  BUSTUB_ENSURE(index >= 0 && index < GetSize(), "leaf page value index out of range");
  rid_array_[index] = value;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::KeyIndex(const KeyType &key, const KeyComparator &comparator) const -> int {
  int left = 0;
  int right = GetSize();
  while (left < right) {
    const int middle = left + (right - left) / 2;
    if (comparator(KeyAt(middle), key) < 0) {
      left = middle + 1;
    } else {
      right = middle;
    }
  }
  return left;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::IsTombstoned(int index) const -> bool {
  BUSTUB_ENSURE(index >= 0 && index < GetSize(), "leaf tombstone position out of range");
  for (size_t i = 0; i < num_tombstones_; i++) {
    if (tombstones_[i] == static_cast<size_t>(index)) {
      return true;
    }
  }
  return false;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::GetNumTombstones() const -> size_t { return num_tombstones_; }

FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::Insert(int index, const KeyType &key, const ValueType &value) -> bool {
  BUSTUB_ENSURE(index >= 0 && index <= GetSize(), "leaf insertion index out of range");
  if (index < GetSize()) {
    bool equal = false;
    // The caller supplies the lower-bound position. Equality is determined by
    // the caller's comparator, so a physical key match is handled by the
    // tree before reaching this method. This method always inserts a new slot.
    (void)equal;
  }
  BUSTUB_ENSURE(GetSize() < GetMaxSize(), "leaf page is full");
  for (int i = GetSize(); i > index; i--) {
    key_array_[i] = key_array_[i - 1];
    rid_array_[i] = rid_array_[i - 1];
  }
  for (size_t i = 0; i < num_tombstones_; i++) {
    if (tombstones_[i] >= static_cast<size_t>(index)) {
      tombstones_[i]++;
    }
  }
  key_array_[index] = key;
  rid_array_[index] = value;
  ChangeSizeBy(1);
  return true;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_LEAF_PAGE_TYPE::Append(const KeyType &key, const ValueType &value) {
  BUSTUB_ENSURE(GetSize() < LEAF_PAGE_SLOT_CNT, "leaf physical capacity exceeded");
  key_array_[GetSize()] = key;
  rid_array_[GetSize()] = value;
  ChangeSizeBy(1);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto B_PLUS_TREE_LEAF_PAGE_TYPE::MarkTombstone(int index) -> bool {
  BUSTUB_ENSURE(index >= 0 && index < GetSize(), "leaf tombstone position out of range");
  if (IsTombstoned(index)) {
    return false;
  }
  if constexpr (LEAF_PAGE_TOMB_CNT == 0) {
    RemoveAt(index);
    return true;
  }
  if (num_tombstones_ < LEAF_PAGE_TOMB_CNT) {
    tombstones_[num_tombstones_++] = static_cast<size_t>(index);
    return false;
  }

  const int oldest = static_cast<int>(tombstones_[0]);
  RemoveAt(oldest);
  if (index > oldest) {
    index--;
  }
  tombstones_[num_tombstones_++] = static_cast<size_t>(index);
  return true;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_LEAF_PAGE_TYPE::RemoveAt(int index) {
  BUSTUB_ENSURE(index >= 0 && index < GetSize(), "leaf removal index out of range");
  size_t write = 0;
  for (size_t read = 0; read < num_tombstones_; read++) {
    if (tombstones_[read] == static_cast<size_t>(index)) {
      continue;
    }
    tombstones_[write++] = tombstones_[read] > static_cast<size_t>(index) ? tombstones_[read] - 1
                                                                            : tombstones_[read];
  }
  num_tombstones_ = write;
  for (int i = index; i + 1 < GetSize(); i++) {
    key_array_[i] = key_array_[i + 1];
    rid_array_[i] = rid_array_[i + 1];
  }
  ChangeSizeBy(-1);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_LEAF_PAGE_TYPE::ClearTombstones() { num_tombstones_ = 0; }

FULL_INDEX_TEMPLATE_ARGUMENTS
void B_PLUS_TREE_LEAF_PAGE_TYPE::RemoveTombstoneAt(int index) {
  size_t write = 0;
  for (size_t read = 0; read < num_tombstones_; read++) {
    if (tombstones_[read] != static_cast<size_t>(index)) {
      tombstones_[write++] = tombstones_[read];
    }
  }
  num_tombstones_ = write;
}

template class BPlusTreeLeafPage<GenericKey<4>, RID, GenericComparator<4>>;

template class BPlusTreeLeafPage<GenericKey<8>, RID, GenericComparator<8>>;
template class BPlusTreeLeafPage<GenericKey<8>, RID, GenericComparator<8>, 3>;
template class BPlusTreeLeafPage<GenericKey<8>, RID, GenericComparator<8>, 2>;
template class BPlusTreeLeafPage<GenericKey<8>, RID, GenericComparator<8>, 1>;
template class BPlusTreeLeafPage<GenericKey<8>, RID, GenericComparator<8>, -1>;

template class BPlusTreeLeafPage<GenericKey<16>, RID, GenericComparator<16>>;

template class BPlusTreeLeafPage<GenericKey<32>, RID, GenericComparator<32>>;

template class BPlusTreeLeafPage<GenericKey<64>, RID, GenericComparator<64>>;
}  // namespace bustub
