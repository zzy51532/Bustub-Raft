//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// index_iterator.cpp
//
// Identification: src/storage/index/index_iterator.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

/**
 * index_iterator.cpp
 */
#include <cassert>

#include "storage/index/index_iterator.h"
#include "common/macros.h"

namespace bustub {

/**
 * @note you can change the destructor/constructor method here
 * set your own input parameters
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator() = default;

FULL_INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator(std::shared_ptr<TracedBufferPoolManager> bpm, page_id_t page_id, int index)
    : bpm_(std::move(bpm)), page_id_(page_id), index_(index) {
  if (page_id_ != INVALID_PAGE_ID) {
    guard_ = bpm_->ReadPage(page_id_);
    Normalize();
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::IndexIterator(std::shared_ptr<TracedBufferPoolManager> bpm, ReadPageGuard guard, int index)
    : bpm_(std::move(bpm)), guard_(std::move(guard)) {
  BUSTUB_ENSURE(guard_.has_value(), "constructed a B+Tree iterator with an invalid read guard");
  page_id_ = guard_->GetPageId();
  BUSTUB_ENSURE(page_id_ != INVALID_PAGE_ID, "constructed a B+Tree iterator with an invalid page id");
  index_ = index;
  Normalize();
}

FULL_INDEX_TEMPLATE_ARGUMENTS
INDEXITERATOR_TYPE::~IndexIterator() = default;  // NOLINT

FULL_INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::IsEnd() -> bool { return !guard_.has_value(); }

FULL_INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator*() -> std::pair<const KeyType &, const ValueType &> {
  BUSTUB_ENSURE(guard_.has_value(), "dereferenced an end B+Tree iterator");
  auto leaf = guard_->template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();
  return {leaf->KeyAt(index_), leaf->ValueAt(index_)};
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto INDEXITERATOR_TYPE::operator++() -> INDEXITERATOR_TYPE & {
  if (!guard_.has_value()) {
    return *this;
  }
  index_++;
  Normalize();
  return *this;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void INDEXITERATOR_TYPE::Normalize() {
  while (guard_.has_value()) {
    auto leaf = guard_->template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();
    while (index_ < leaf->GetSize() && leaf->IsTombstoned(index_)) {
      index_++;
    }
    if (index_ < leaf->GetSize()) {
      return;
    }

    const page_id_t next_page_id = leaf->GetNextPageId();
    if (next_page_id == INVALID_PAGE_ID) {
      guard_.reset();
      page_id_ = INVALID_PAGE_ID;
      index_ = 0;
      return;
    }
    auto next_guard = bpm_->ReadPage(next_page_id);
    page_id_ = next_page_id;
    index_ = 0;
    guard_ = std::move(next_guard);
  }
}

template class IndexIterator<GenericKey<4>, RID, GenericComparator<4>>;

template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>>;
template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>, 3>;
template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>, 2>;
template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>, 1>;
template class IndexIterator<GenericKey<8>, RID, GenericComparator<8>, -1>;

template class IndexIterator<GenericKey<16>, RID, GenericComparator<16>>;

template class IndexIterator<GenericKey<32>, RID, GenericComparator<32>>;

template class IndexIterator<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
