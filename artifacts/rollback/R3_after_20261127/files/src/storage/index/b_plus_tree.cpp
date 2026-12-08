//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree.cpp
//
// Identification: src/storage/index/b_plus_tree.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <mutex>
#include <utility>

#include "storage/index/b_plus_tree.h"
#include "buffer/traced_buffer_pool_manager.h"
#include "common/trace.h"
#include "storage/index/b_plus_tree_debug.h"

namespace bustub {

namespace {

template <typename KeyType, typename ValueType>
struct LeafRecord {
  KeyType key;
  ValueType value;
  bool tombstone;
};

template <typename KeyType, typename ValueType>
struct LeafState {
  std::vector<LeafRecord<KeyType, ValueType>> records;
  std::vector<KeyType> tombstones;
  page_id_t next_page_id{INVALID_PAGE_ID};
};

template <typename KeyType, typename ValueType, typename KeyComparator, ssize_t NumTombs>
auto CollectLeafState(const BPlusTreeLeafPage<KeyType, ValueType, KeyComparator, NumTombs> *leaf)
    -> LeafState<KeyType, ValueType> {
  LeafState<KeyType, ValueType> state;
  state.next_page_id = leaf->GetNextPageId();
  state.records.reserve(static_cast<size_t>(leaf->GetSize()));
  for (int i = 0; i < leaf->GetSize(); i++) {
    state.records.push_back(
        LeafRecord<KeyType, ValueType>{leaf->KeyAt(i), leaf->ValueAt(i), leaf->IsTombstoned(i)});
  }
  if constexpr (NumTombs > 0) {
    state.tombstones = leaf->GetTombstones();
  }
  return state;
}

template <typename KeyType, typename KeyComparator>
auto KeysEqual(const KeyType &lhs, const KeyType &rhs, const KeyComparator &comparator) -> bool {
  return comparator(lhs, rhs) == 0;
}

template <typename KeyType, typename ValueType, typename KeyComparator, ssize_t NumTombs>
void RebuildLeafPage(BPlusTreeLeafPage<KeyType, ValueType, KeyComparator, NumTombs> *leaf,
                     const LeafState<KeyType, ValueType> &state, int max_size, const KeyComparator &comparator) {
  leaf->Init(max_size);
  leaf->SetNextPageId(state.next_page_id);

  for (const auto &record : state.records) {
    if constexpr (NumTombs <= 0) {
      if (record.tombstone) {
        continue;
      }
    }
    leaf->Append(record.key, record.value);
  }

  if constexpr (NumTombs > 0) {
    // Replaying the tombstone queue is intentional. If two pages are merged,
    // the queue can temporarily exceed the destination capacity; MarkTombstone
    // then applies the same oldest-first eviction rule as a normal delete.
    for (const auto &tombstone_key : state.tombstones) {
      const int index = leaf->KeyIndex(tombstone_key, comparator);
      if (index < leaf->GetSize() && KeysEqual(leaf->KeyAt(index), tombstone_key, comparator)) {
        leaf->MarkTombstone(index);
      }
    }
  }
}

template <typename KeyType, typename KeyComparator>
auto RemoveTombstoneKey(const std::vector<KeyType> &tombstones, const KeyType &key, const KeyComparator &comparator)
    -> std::vector<KeyType> {
  std::vector<KeyType> result;
  result.reserve(tombstones.size());
  bool removed = false;
  for (const auto &candidate : tombstones) {
    if (!removed && comparator(candidate, key) == 0) {
      removed = true;
      continue;
    }
    result.push_back(candidate);
  }
  return result;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
auto PartitionTombstones(const std::vector<KeyType> &tombstones,
                         const std::vector<LeafRecord<KeyType, ValueType>> &records, size_t begin, size_t end,
                         const KeyComparator &comparator) -> std::vector<KeyType> {
  std::vector<KeyType> result;
  for (const auto &tombstone : tombstones) {
    for (size_t i = begin; i < end; i++) {
      if (comparator(records[i].key, tombstone) == 0) {
        result.push_back(tombstone);
        break;
      }
    }
  }
  return result;
}

template <typename KeyType>
struct InternalEntry {
  KeyType key;
  page_id_t child;
};

template <typename KeyType, typename KeyComparator>
auto CollectInternalState(const BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator> *page)
    -> std::vector<InternalEntry<KeyType>> {
  std::vector<InternalEntry<KeyType>> entries;
  entries.reserve(static_cast<size_t>(page->GetSize()));
  for (int i = 0; i < page->GetSize(); i++) {
    entries.push_back(InternalEntry<KeyType>{page->KeyAt(i), page->ValueAt(i)});
  }
  return entries;
}

template <typename KeyType, typename KeyComparator>
void RebuildInternalPage(BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator> *page,
                         const std::vector<InternalEntry<KeyType>> &entries) {
  BUSTUB_ENSURE(!entries.empty(), "internal page must contain at least one child");
  page->SetSize(static_cast<int>(entries.size()));
  for (size_t i = 0; i < entries.size(); i++) {
    page->SetKeyAt(static_cast<int>(i), entries[i].key);
    page->SetValueAt(static_cast<int>(i), entries[i].child);
  }
}

}  // namespace

FULL_INDEX_TEMPLATE_ARGUMENTS
BPLUSTREE_TYPE::BPlusTree(std::string name, page_id_t header_page_id, BufferPoolManager *buffer_pool_manager,
                          const KeyComparator &comparator, int leaf_max_size, int internal_max_size,
                          bool init_empty)
    : bpm_(std::make_shared<TracedBufferPoolManager>(buffer_pool_manager)),
      index_name_(std::move(name)),
      comparator_(std::move(comparator)),
      leaf_max_size_(leaf_max_size),
      internal_max_size_(internal_max_size),
      header_page_id_(header_page_id) {
  if (init_empty) {
    WritePageGuard guard = bpm_->WritePage(header_page_id_);
    auto root_page = guard.AsMut<BPlusTreeHeaderPage>();
    root_page->root_page_id_ = INVALID_PAGE_ID;
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
BPLUSTREE_TYPE::BPlusTree(std::string name, page_id_t header_page_id, BufferPoolManager *buffer_pool_manager,
                          const KeyComparator &comparator, bool init_empty)
    : BPlusTree(std::move(name), header_page_id, buffer_pool_manager, comparator, LEAF_PAGE_SLOT_CNT,
                INTERNAL_PAGE_SLOT_CNT, init_empty) {}

/**
 * @brief Helper function to decide whether current b+tree is empty
 * @return Returns true if this B+ tree has no keys and values.
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmpty() const -> bool {
  std::shared_lock lock(tree_latch_);
  auto header_guard = bpm_->ReadPage(header_page_id_);
  const auto root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return true;
  }

  page_id_t page_id = root_page_id;
  while (page_id != INVALID_PAGE_ID) {
    auto guard = bpm_->ReadPage(page_id);
    auto page = guard.As<BPlusTreePage>();
    if (page->IsLeafPage()) {
      auto leaf = guard.template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();
      for (int i = 0; i < leaf->GetSize(); i++) {
        if (!leaf->IsTombstoned(i)) {
          return false;
        }
      }
      page_id = leaf->GetNextPageId();
    } else {
      auto internal = guard.template As<InternalPage>();
      BUSTUB_ENSURE(internal->GetSize() > 0, "internal root has no children");
      page_id = internal->ValueAt(0);
    }
  }
  return true;
}

/*****************************************************************************
 * SEARCH
 *****************************************************************************/
/**
 * @brief Return the only value that associated with input key
 *
 * This method is used for point query
 *
 * @param key input key
 * @param[out] result vector that stores the only value that associated with input key, if the value exists
 * @return : true means key exists
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValue(const KeyType &key, std::vector<ValueType> *result) -> bool {
  BUSTUB_TRACE_DETAIL_SCOPE("BPlusTree::GetValue(key={})", key.ToString());
  BUSTUB_ENSURE(result != nullptr, "GetValue requires a result vector");
  std::shared_lock lock(tree_latch_);
  result->clear();

  auto header_guard = bpm_->ReadPage(header_page_id_);
  const auto root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return false;
  }

  std::vector<page_id_t> path;
  const auto leaf_page_id = FindLeafPage(root_page_id, key, &path);
  if (leaf_page_id == INVALID_PAGE_ID) {
    return false;
  }
  auto leaf_guard = bpm_->ReadPage(leaf_page_id);
  auto leaf = leaf_guard.template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();
  const int index = leaf->KeyIndex(key, comparator_);
  if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0 || leaf->IsTombstoned(index)) {
    return false;
  }
  result->push_back(leaf->ValueAt(index));
  return true;
}

/*****************************************************************************
 * INSERTION
 *****************************************************************************/
/**
 * @brief Insert constant key & value pair into b+ tree
 *
 * if current tree is empty, start new tree, update root page id and insert
 * entry; otherwise, insert into leaf page.
 *
 * @param key the key to insert
 * @param value the value associated with key
 * @return: since we only support unique key, if user try to insert duplicate
 * keys return false; otherwise, return true.
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Insert(const KeyType &key, const ValueType &value) -> bool {
  BUSTUB_TRACE_DETAIL_SCOPE("BPlusTree::Insert(key={})", key.ToString());
  std::unique_lock lock(tree_latch_);

  auto header_guard = bpm_->ReadPage(header_page_id_);
  const auto root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  header_guard.Drop();

  if (root_page_id == INVALID_PAGE_ID) {
    const auto new_root_id = bpm_->NewPage();
    {
      auto root_guard = bpm_->WritePage(new_root_id);
      auto root = root_guard.template AsMut<B_PLUS_TREE_LEAF_PAGE_TYPE>();
      root->Init(leaf_max_size_);
      root->Insert(0, key, value);
    }
    auto header_write = bpm_->WritePage(header_page_id_);
    header_write.AsMut<BPlusTreeHeaderPage>()->root_page_id_ = new_root_id;
    return true;
  }

  std::vector<page_id_t> path;
  const auto leaf_page_id = FindLeafPage(root_page_id, key, &path);
  auto leaf_guard = bpm_->WritePage(leaf_page_id);
  auto leaf = leaf_guard.template AsMut<B_PLUS_TREE_LEAF_PAGE_TYPE>();
  const int index = leaf->KeyIndex(key, comparator_);

  if (index < leaf->GetSize() && comparator_(leaf->KeyAt(index), key) == 0) {
    if (!leaf->IsTombstoned(index)) {
      return false;
    }
    leaf->SetValueAt(index, value);
    leaf->RemoveTombstoneAt(index);
    return true;
  }

  if (leaf->GetSize() < leaf_max_size_) {
    leaf->Insert(index, key, value);
    // A new minimum key makes the separator in a non-leftmost parent stale
    // in the wrong direction, so repair just that separator.
    if (index == 0 && path.size() > 1) {
      const auto parent_id = path[path.size() - 2];
      auto parent_guard = bpm_->WritePage(parent_id);
      auto parent = parent_guard.template AsMut<InternalPage>();
      const int child_index = parent->ValueIndex(leaf_page_id);
      if (child_index > 0) {
        parent->SetKeyAt(child_index, key);
      }
    }
    return true;
  }

  auto old_state = CollectLeafState(leaf);
  old_state.records.insert(old_state.records.begin() + index, LeafRecord<KeyType, ValueType>{key, value, false});
  const size_t left_count = old_state.records.size() / 2;
  LeafState<KeyType, ValueType> left_state;
  LeafState<KeyType, ValueType> right_state;
  left_state.records.assign(old_state.records.begin(), old_state.records.begin() + left_count);
  right_state.records.assign(old_state.records.begin() + left_count, old_state.records.end());
  left_state.next_page_id = INVALID_PAGE_ID;
  right_state.next_page_id = old_state.next_page_id;
  left_state.tombstones = PartitionTombstones(old_state.tombstones, old_state.records, 0, left_count, comparator_);
  right_state.tombstones =
      PartitionTombstones(old_state.tombstones, old_state.records, left_count, old_state.records.size(), comparator_);

  // The old guard protects the original page while collecting the split
  // state. Drop it before reacquiring a write guard for the rebuilt left page.
  leaf_guard.Drop();
  const auto right_page_id = bpm_->NewPage();
  {
    auto left_write = bpm_->WritePage(leaf_page_id);
    auto right_write = bpm_->WritePage(right_page_id);
    auto left = left_write.template AsMut<B_PLUS_TREE_LEAF_PAGE_TYPE>();
    auto right = right_write.template AsMut<B_PLUS_TREE_LEAF_PAGE_TYPE>();
    left_state.next_page_id = right_page_id;
    RebuildLeafPage(left, left_state, leaf_max_size_, comparator_);
    RebuildLeafPage(right, right_state, leaf_max_size_, comparator_);
  }

  InsertIntoParent(path, leaf_page_id, right_state.records.front().key, right_page_id);
  return true;
}

/*****************************************************************************
 * REMOVE
 *****************************************************************************/
/**
 * @brief Delete key & value pair associated with input key
 * If current tree is empty, return immediately.
 * If not, User needs to first find the right leaf page as deletion target, then
 * delete entry from leaf page. Remember to deal with redistribute or merge if
 * necessary.
 *
 * @param key input key
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::Remove(const KeyType &key) {
  BUSTUB_TRACE_DETAIL_SCOPE("BPlusTree::Remove(key={})", key.ToString());
  std::unique_lock lock(tree_latch_);


  auto header_guard = bpm_->ReadPage(header_page_id_);
  const auto root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  header_guard.Drop();
  if (root_page_id == INVALID_PAGE_ID) {
    return;
  }

  std::vector<page_id_t> path;
  const auto leaf_page_id = FindLeafPage(root_page_id, key, &path);
  auto leaf_guard = bpm_->WritePage(leaf_page_id);
  auto leaf = leaf_guard.template AsMut<B_PLUS_TREE_LEAF_PAGE_TYPE>();
  const int index = leaf->KeyIndex(key, comparator_);
  if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0 || leaf->IsTombstoned(index)) {
    return;
  }

  const bool physically_removed = leaf->MarkTombstone(index);
  const bool is_root = path.size() == 1;
  const int leaf_size = leaf->GetSize();
  leaf_guard.Drop();


  if (!physically_removed) {
    return;
  }
  if (is_root) {
    if (leaf_size == 0) {
      auto header_write = bpm_->WritePage(header_page_id_);
      header_write.AsMut<BPlusTreeHeaderPage>()->root_page_id_ = INVALID_PAGE_ID;
    }
    return;
  }

  if (leaf_size < leaf_max_size_ / 2 + (leaf_max_size_ % 2)) {
    RebalanceAfterLeafDelete(path, leaf_page_id);
  }
}

/*****************************************************************************
 * INDEX ITERATOR
 *****************************************************************************/
/**
 * @brief Input parameter is void, find the leftmost leaf page first, then construct
 * index iterator
 *
 * You may want to implement this while implementing Task #3.
 *
 * @return : index iterator
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin() -> INDEXITERATOR_TYPE {
  std::shared_lock lock(tree_latch_);
  auto header_guard = bpm_->ReadPage(header_page_id_);
  page_id_t page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (page_id == INVALID_PAGE_ID) {
    return INDEXITERATOR_TYPE();
  }
  while (true) {
    auto guard = bpm_->ReadPage(page_id);
    auto page = guard.As<BPlusTreePage>();
    if (page->IsLeafPage()) {
      return INDEXITERATOR_TYPE(bpm_, page_id, 0);
    }
    page_id = guard.template As<InternalPage>()->ValueAt(0);
  }
}

/**
 * @brief Input parameter is low key, find the leaf page that contains the input key
 * first, then construct index iterator
 * @return : index iterator
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::Begin(const KeyType &key) -> INDEXITERATOR_TYPE {
  std::shared_lock lock(tree_latch_);
  auto header_guard = bpm_->ReadPage(header_page_id_);
  const auto root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return INDEXITERATOR_TYPE();
  }
  std::vector<page_id_t> path;
  const auto leaf_page_id = FindLeafPage(root_page_id, key, &path);
  auto guard = bpm_->ReadPage(leaf_page_id);
  const auto leaf = guard.template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();
  const int index = leaf->KeyIndex(key, comparator_);
  return INDEXITERATOR_TYPE(bpm_, leaf_page_id, index);
}

/**
 * @brief Input parameter is void, construct an index iterator representing the end
 * of the key/value pair in the leaf node
 * @return : index iterator
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::End() -> INDEXITERATOR_TYPE { return INDEXITERATOR_TYPE(); }

/**
 * @return Page id of the root of this tree
 *
 * You may want to implement this while implementing Task #3.
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageId() -> page_id_t {
  std::shared_lock lock(tree_latch_);
  auto guard = bpm_->ReadPage(header_page_id_);
  return guard.As<BPlusTreeHeaderPage>()->root_page_id_;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::FindLeafPage(page_id_t root_page_id, const KeyType &key, std::vector<page_id_t> *path)
    -> page_id_t {
  BUSTUB_ENSURE(path != nullptr, "FindLeafPage requires a path");
  path->clear();
  if (root_page_id == INVALID_PAGE_ID) {
    return INVALID_PAGE_ID;
  }

  page_id_t page_id = root_page_id;
  while (page_id != INVALID_PAGE_ID) {
    path->push_back(page_id);
    auto guard = bpm_->ReadPage(page_id);
    auto page = guard.As<BPlusTreePage>();
    if (page->IsLeafPage()) {
      return page_id;
    }
    auto internal = guard.template As<InternalPage>();
    page_id = internal->Lookup(key, comparator_);
  }
  return INVALID_PAGE_ID;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::InsertIntoParent(const std::vector<page_id_t> &path, page_id_t left_page_id,
                                       const KeyType &separator, page_id_t right_page_id) {
  BUSTUB_ENSURE(!path.empty(), "cannot insert a split page without a path");
  if (path.size() == 1) {
    const auto new_root_id = bpm_->NewPage();
    {
      auto root_guard = bpm_->WritePage(new_root_id);
      auto root = root_guard.template AsMut<InternalPage>();
      root->Init(internal_max_size_);
      root->PopulateNewRoot(left_page_id, separator, right_page_id);
    }
    auto header_guard = bpm_->WritePage(header_page_id_);
    header_guard.AsMut<BPlusTreeHeaderPage>()->root_page_id_ = new_root_id;
    return;
  }

  const auto parent_page_id = path[path.size() - 2];
  std::optional<InternalEntry<KeyType>> promoted;
  page_id_t new_right_page_id = INVALID_PAGE_ID;
  {
    auto parent_guard = bpm_->WritePage(parent_page_id);
    auto parent = parent_guard.template AsMut<InternalPage>();
    const int child_index = parent->ValueIndex(left_page_id);
    BUSTUB_ENSURE(child_index >= 0, "parent does not contain the split child");

    auto entries = CollectInternalState(parent);
    entries.insert(entries.begin() + child_index + 1, InternalEntry<KeyType>{separator, right_page_id});
    if (static_cast<int>(entries.size()) <= internal_max_size_) {
      RebuildInternalPage(parent, entries);
      return;
    }

    const size_t middle = entries.size() / 2;
    promoted = entries[middle];
    std::vector<InternalEntry<KeyType>> left_entries(entries.begin(), entries.begin() + middle);
    std::vector<InternalEntry<KeyType>> right_entries(entries.begin() + middle, entries.end());
    right_entries[0].key = KeyType{};
    RebuildInternalPage(parent, left_entries);

    new_right_page_id = bpm_->NewPage();
    auto right_guard = bpm_->WritePage(new_right_page_id);
    auto right = right_guard.template AsMut<InternalPage>();
    right->Init(internal_max_size_);
    RebuildInternalPage(right, right_entries);
  }

  std::vector<page_id_t> parent_path(path.begin(), path.end() - 1);
  InsertIntoParent(parent_path, parent_page_id, promoted->key, new_right_page_id);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RebalanceAfterLeafDelete(const std::vector<page_id_t> &path, page_id_t leaf_page_id) {
  BUSTUB_ENSURE(path.size() >= 2, "a root leaf cannot be rebalanced with siblings");
  const auto parent_page_id = path[path.size() - 2];
  const int leaf_min_size = (leaf_max_size_ + 1) / 2;
  page_id_t page_to_delete = INVALID_PAGE_ID;
  bool retry = false;

  {
    auto parent_guard = bpm_->WritePage(parent_page_id);
    auto parent = parent_guard.template AsMut<InternalPage>();
    const int child_index = parent->ValueIndex(leaf_page_id);
    BUSTUB_ENSURE(child_index >= 0, "parent does not contain the leaf");

    if (parent->GetSize() == 1) {
      // The internal parent has no leaf sibling left. Remove its only child
      // and let internal rebalancing merge the now-empty parent.
      parent->SetSize(0);
      page_to_delete = leaf_page_id;
    } else if (child_index > 0) {
      const auto left_page_id = parent->ValueAt(child_index - 1);
      auto left_guard = bpm_->WritePage(left_page_id);
      auto leaf_guard = bpm_->WritePage(leaf_page_id);
      auto left = left_guard.template AsMut<LeafPage>();
      auto leaf = leaf_guard.template AsMut<LeafPage>();
      if (left->GetSize() > leaf_min_size) {
        auto left_state = CollectLeafState(left);
        auto leaf_state = CollectLeafState(leaf);
        auto moved = left_state.records.back();
        left_state.records.pop_back();
        left_state.tombstones = RemoveTombstoneKey(left_state.tombstones, moved.key, comparator_);
        leaf_state.records.insert(leaf_state.records.begin(), moved);
        if (moved.tombstone) {
          leaf_state.tombstones.push_back(moved.key);
        }
        RebuildLeafPage(left, left_state, leaf_max_size_, comparator_);
        RebuildLeafPage(leaf, leaf_state, leaf_max_size_, comparator_);
        parent->SetKeyAt(child_index, leaf->KeyAt(0));
        retry = leaf->GetSize() < leaf_min_size;
      }
    }

    if (page_to_delete == INVALID_PAGE_ID && !retry && child_index + 1 < parent->GetSize()) {
      const auto right_page_id = parent->ValueAt(child_index + 1);
      auto right_guard = bpm_->WritePage(right_page_id);
      auto leaf_guard = bpm_->WritePage(leaf_page_id);
      auto right = right_guard.template AsMut<LeafPage>();
      auto leaf = leaf_guard.template AsMut<LeafPage>();
      if (right->GetSize() > leaf_min_size) {
        auto right_state = CollectLeafState(right);
        auto leaf_state = CollectLeafState(leaf);
        auto moved = right_state.records.front();
        right_state.records.erase(right_state.records.begin());
        right_state.tombstones = RemoveTombstoneKey(right_state.tombstones, moved.key, comparator_);
        leaf_state.records.push_back(moved);
        if (moved.tombstone) {
          leaf_state.tombstones.push_back(moved.key);
        }
        RebuildLeafPage(right, right_state, leaf_max_size_, comparator_);
        RebuildLeafPage(leaf, leaf_state, leaf_max_size_, comparator_);
        parent->SetKeyAt(child_index + 1, right->KeyAt(0));
        retry = leaf->GetSize() < leaf_min_size;
      }
    }

    if (retry) {
      // The tombstone queue may have physically removed another record while
      // rebuilding the borrower. Let the same routine retry with the new page
      // contents after releasing the sibling guards.
    } else if (page_to_delete == INVALID_PAGE_ID) {
      auto leaf_guard = bpm_->WritePage(leaf_page_id);
      auto leaf = leaf_guard.template AsMut<LeafPage>();
      if (leaf->GetSize() >= leaf_min_size) {
        return;
      }

      if (child_index > 0) {
        const auto left_page_id = parent->ValueAt(child_index - 1);
        auto left_guard = bpm_->WritePage(left_page_id);
        auto left = left_guard.template AsMut<LeafPage>();
        auto leaf_state = CollectLeafState(leaf);
        auto left_state = CollectLeafState(left);
        auto current_state = CollectLeafState(leaf);
        LeafState<KeyType, ValueType> merged_state;
        merged_state.records = left_state.records;
        merged_state.records.insert(merged_state.records.end(), current_state.records.begin(), current_state.records.end());
        merged_state.tombstones = left_state.tombstones;
        merged_state.tombstones.insert(merged_state.tombstones.end(), current_state.tombstones.begin(),
                                     current_state.tombstones.end());
        merged_state.next_page_id = leaf->GetNextPageId();
        RebuildLeafPage(left, merged_state, leaf_max_size_, comparator_);
        parent->RemoveAt(child_index);
        page_to_delete = leaf_page_id;
      } else {
        const auto right_page_id = parent->ValueAt(child_index + 1);
        auto right_guard = bpm_->WritePage(right_page_id);
        auto right = right_guard.template AsMut<LeafPage>();
        auto current_state = CollectLeafState(leaf);
        auto right_state = CollectLeafState(right);
        current_state.records.insert(current_state.records.end(), right_state.records.begin(), right_state.records.end());
        current_state.tombstones.insert(current_state.tombstones.end(), right_state.tombstones.begin(),
                                         right_state.tombstones.end());
        current_state.next_page_id = right_state.next_page_id;
        RebuildLeafPage(leaf, current_state, leaf_max_size_, comparator_);
        parent->RemoveAt(child_index + 1);
        page_to_delete = right_page_id;
      }
    }
  }

  if (retry) {
    RebalanceAfterLeafDelete(path, leaf_page_id);
    return;
  }

  if (page_to_delete != INVALID_PAGE_ID) {
    bpm_->DeletePage(page_to_delete);
    std::vector<page_id_t> parent_path(path.begin(), path.end() - 1);
    RebalanceInternal(parent_path, parent_path.back());
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RebalanceInternal(const std::vector<page_id_t> &path, page_id_t page_id) {
  BUSTUB_ENSURE(!path.empty() && path.back() == page_id, "invalid internal rebalance path");
  auto page_guard = bpm_->WritePage(page_id);
  auto page = page_guard.template AsMut<InternalPage>();
  const bool is_root = path.size() == 1;
  const int min_size = internal_max_size_ / 2;

  if (is_root) {
    if (page->GetSize() > 1) {
      return;
    }
    const page_id_t new_root_id = page->GetSize() == 1 ? page->ValueAt(0) : INVALID_PAGE_ID;
    page_guard.Drop();
    auto header_guard = bpm_->WritePage(header_page_id_);
    header_guard.AsMut<BPlusTreeHeaderPage>()->root_page_id_ = new_root_id;
    bpm_->DeletePage(page_id);
    return;
  }

  if (page->GetSize() >= min_size) {
    return;
  }

  const auto parent_id = path[path.size() - 2];
  page_guard.Drop();
  page_id_t page_to_delete = INVALID_PAGE_ID;
  bool retry = false;
  {
    auto parent_guard = bpm_->WritePage(parent_id);
    auto parent = parent_guard.template AsMut<InternalPage>();
    const int child_index = parent->ValueIndex(page_id);
    BUSTUB_ENSURE(child_index >= 0, "parent does not contain internal child");
    auto parent_entries = CollectInternalState(parent);

    if (child_index > 0) {
      const auto left_id = parent->ValueAt(child_index - 1);
      auto left_guard = bpm_->WritePage(left_id);
      auto target_guard = bpm_->WritePage(page_id);
      auto left = left_guard.template AsMut<InternalPage>();
      auto target = target_guard.template AsMut<InternalPage>();
      if (left->GetSize() > min_size) {
        auto left_entries = CollectInternalState(left);
        auto target_entries = CollectInternalState(target);
        const auto parent_separator = parent_entries[child_index].key;
        const auto moved = left_entries.back();
        left_entries.pop_back();
        target_entries.insert(target_entries.begin(), InternalEntry<KeyType>{KeyType{}, moved.child});
        target_entries[1].key = parent_separator;
        parent_entries[child_index].key = moved.key;
        RebuildInternalPage(left, left_entries);
        RebuildInternalPage(target, target_entries);
        RebuildInternalPage(parent, parent_entries);
        retry = target->GetSize() < min_size;
      }
    }

    if (!retry && child_index + 1 < parent->GetSize()) {
      const auto right_id = parent->ValueAt(child_index + 1);
      auto right_guard = bpm_->WritePage(right_id);
      auto target_guard = bpm_->WritePage(page_id);
      auto right = right_guard.template AsMut<InternalPage>();
      auto target = target_guard.template AsMut<InternalPage>();
      if (right->GetSize() > min_size) {
        auto right_entries = CollectInternalState(right);
        auto target_entries = CollectInternalState(target);
        const auto parent_separator = parent_entries[child_index + 1].key;
        const auto moved = right_entries.front();
        const auto new_right_separator = right_entries[1].key;
        right_entries.erase(right_entries.begin());
        right_entries[0].key = KeyType{};
        target_entries.push_back(InternalEntry<KeyType>{parent_separator, moved.child});
        parent_entries[child_index + 1].key = new_right_separator;
        RebuildInternalPage(right, right_entries);
        RebuildInternalPage(target, target_entries);
        RebuildInternalPage(parent, parent_entries);
        retry = target->GetSize() < min_size;
      }
    }

    if (!retry) {
      auto target_guard = bpm_->WritePage(page_id);
      auto target = target_guard.template AsMut<InternalPage>();
      if (target->GetSize() >= min_size) {
        return;
      }

      if (child_index > 0) {
        const auto left_id = parent->ValueAt(child_index - 1);
        auto left_guard = bpm_->WritePage(left_id);
        auto left = left_guard.template AsMut<InternalPage>();
        auto left_entries = CollectInternalState(left);
        auto target_entries = CollectInternalState(target);
        if (!target_entries.empty()) {
          left_entries.push_back(InternalEntry<KeyType>{parent_entries[child_index].key, target_entries[0].child});
          left_entries.insert(left_entries.end(), target_entries.begin() + 1, target_entries.end());
        }
        RebuildInternalPage(left, left_entries);
        parent->RemoveAt(child_index);
        page_to_delete = page_id;
      } else {
        const auto right_id = parent->ValueAt(child_index + 1);
        auto right_guard = bpm_->WritePage(right_id);
        auto right = right_guard.template AsMut<InternalPage>();
        auto target_entries = CollectInternalState(target);
        auto right_entries = CollectInternalState(right);
        if (!target_entries.empty()) {
          target_entries.push_back(
              InternalEntry<KeyType>{parent_entries[child_index + 1].key, right_entries[0].child});
          target_entries.insert(target_entries.end(), right_entries.begin() + 1, right_entries.end());
          RebuildInternalPage(target, target_entries);
          parent->RemoveAt(child_index + 1);
          page_to_delete = right_id;
        } else {
          auto parent_entries_after = CollectInternalState(parent);
          parent_entries_after.erase(parent_entries_after.begin() + child_index);
          if (!parent_entries_after.empty()) {
            parent_entries_after[0].key = KeyType{};
            RebuildInternalPage(parent, parent_entries_after);
          } else {
            parent->SetSize(0);
          }
          page_to_delete = page_id;
        }
      }
    }
  }

  if (retry) {
    RebalanceInternal(path, page_id);
    return;
  }
  if (page_to_delete != INVALID_PAGE_ID) {
    bpm_->DeletePage(page_to_delete);
    std::vector<page_id_t> parent_path(path.begin(), path.end() - 1);
    RebalanceInternal(parent_path, parent_path.back());
  }
}

template class BPlusTree<GenericKey<4>, RID, GenericComparator<4>>;

template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>, 3>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>, 2>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>, 1>;
template class BPlusTree<GenericKey<8>, RID, GenericComparator<8>, -1>;

template class BPlusTree<GenericKey<16>, RID, GenericComparator<16>>;

template class BPlusTree<GenericKey<32>, RID, GenericComparator<32>>;

template class BPlusTree<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
