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
#include <cerrno>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

#include "storage/index/b_plus_tree.h"
#include "buffer/epoch_reclaimer.h"
#include "buffer/traced_buffer_pool_manager.h"
#include "common/trace.h"
#include "storage/index/b_plus_tree_debug.h"

namespace bustub {

namespace {

auto ParseConcurrencyMode() -> int {
  const char *raw = std::getenv("BUSTUB_BTREE_CONCURRENCY_MODE");  // NOLINT(concurrency-mt-unsafe)
  std::string value = raw == nullptr ? std::string{} : std::string{raw};
  std::transform(value.begin(), value.end(), value.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  if (value == "global") {
    return 0;
  }
  if (value == "olc") {
    return 2;
  }
  // Empty, "crabbing", or an unrecognized value uses the new default.
  return 1;
}

auto ParseOlcMaxAttempts() -> int {
  constexpr int kDefaultAttempts = 8;
  const char *raw = std::getenv("BUSTUB_OLC_MAX_ATTEMPTS");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr || *raw == '\0') {
    return kDefaultAttempts;
  }
  errno = 0;
  char *end = nullptr;
  const long parsed = std::strtol(raw, &end, 10);
  if (errno != 0 || end == raw || *end != '\0' || parsed <= 0) {
    return kDefaultAttempts;
  }
  constexpr long kLimit = 1000000;
  return static_cast<int>(std::min(parsed, kLimit));
}

struct alignas(64) OlcPageSnapshot {
  char bytes[BUSTUB_PAGE_SIZE];
};

auto SnapshotStablePage(OptimisticReadPageGuard &guard, OlcPageSnapshot *snapshot) -> std::optional<uint64_t> {
  const uint64_t start_version = guard.GetVersion();
  if ((start_version & 1ULL) != 0) {
    return std::nullopt;
  }
  // Only copy live bytes here. All page parsing happens on this aligned local
  // snapshot after the end version confirms that the copy was stable.
  std::memcpy(snapshot->bytes, guard.GetData(), BUSTUB_PAGE_SIZE);
  const uint64_t end_version = guard.GetVersion();
  if (end_version != start_version || (end_version & 1ULL) != 0) {
    return std::nullopt;
  }
  return start_version;
}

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
      internal_min_size_(internal_max_size >= 3 ? std::max(2, internal_max_size / 2) : internal_max_size / 2),
      header_page_id_(header_page_id),
      epoch_reclaimer_(buffer_pool_manager->GetEpochReclaimer()),
      olc_max_attempts_(ParseOlcMaxAttempts()),
      concurrency_mode_(static_cast<ConcurrencyMode>(ParseConcurrencyMode())) {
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

FULL_INDEX_TEMPLATE_ARGUMENTS
BPLUSTREE_TYPE::~BPlusTree() {
  if (concurrency_mode_ == ConcurrencyMode::kOlc) {
    if (epoch_reclaimer_ != nullptr) {
      epoch_reclaimer_->TryReclaim();
    }
  }
  if (retired_page_count_.load(std::memory_order_relaxed) != 0) {
    RetryRetiredPages();
  }
}

/**
 * @brief Helper function to decide whether current b+tree is empty
 * @return Returns true if this B+ tree has no keys and values.
 */
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmpty() const -> bool {
  if (concurrency_mode_ == ConcurrencyMode::kGlobalLock) {
    return IsEmptyGlobal();
  }
  MaybeRetryRetiredPages();
  return IsEmptyCrabbing();
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmptyGlobal() const -> bool {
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
  if (concurrency_mode_ == ConcurrencyMode::kGlobalLock) {
    return GetValueGlobal(key, result);
  }
  MaybeRetryRetiredPages();
  if (concurrency_mode_ == ConcurrencyMode::kOlc) {
    return GetValueOlc(key, result);
  }
  return GetValueCrabbing(key, result);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValueGlobal(const KeyType &key, std::vector<ValueType> *result) -> bool {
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
  if (concurrency_mode_ == ConcurrencyMode::kGlobalLock) {
    return InsertGlobal(key, value);
  }
  MaybeRetryRetiredPages();
  if (auto fast_result = TryInsertLeafLocal(key, value); fast_result.has_value()) {
    return *fast_result;
  }
  return InsertCrabbing(key, value);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::InsertGlobal(const KeyType &key, const ValueType &value) -> bool {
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
  right_state.tombstones = PartitionTombstones(old_state.tombstones, old_state.records, left_count, old_state.records.size(), comparator_);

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
  if (concurrency_mode_ == ConcurrencyMode::kGlobalLock) {
    RemoveGlobal(key);
    return;
  }
  MaybeRetryRetiredPages();
  if (auto fast_result = TryRemoveLeafLocal(key); fast_result.has_value()) {
    return;
  }
  RemoveCrabbing(key);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RemoveGlobal(const KeyType &key) {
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
  if (concurrency_mode_ == ConcurrencyMode::kGlobalLock) {
    return BeginGlobal();
  }
  MaybeRetryRetiredPages();
  return BeginCrabbing();
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::BeginGlobal() -> INDEXITERATOR_TYPE {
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
  if (concurrency_mode_ == ConcurrencyMode::kGlobalLock) {
    return BeginGlobal(key);
  }
  MaybeRetryRetiredPages();
  return BeginCrabbing(key);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::BeginGlobal(const KeyType &key) -> INDEXITERATOR_TYPE {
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
  if (concurrency_mode_ == ConcurrencyMode::kGlobalLock) {
    return GetRootPageIdGlobal();
  }
  MaybeRetryRetiredPages();
  return GetRootPageIdCrabbing();
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageIdGlobal() -> page_id_t {
  std::shared_lock lock(tree_latch_);
  auto guard = bpm_->ReadPage(header_page_id_);
  return guard.As<BPlusTreeHeaderPage>()->root_page_id_;
}

/*****************************************************************************
 * LATCH-CRABBING READ PATH
 *****************************************************************************/
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::IsEmptyCrabbing() const -> bool {
  auto header_guard = bpm_->ReadPage(header_page_id_);
  const page_id_t root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return true;
  }

  auto current_guard = bpm_->ReadPage(root_page_id);
  header_guard.Drop();
  while (!current_guard.template As<BPlusTreePage>()->IsLeafPage()) {
    const auto *internal = current_guard.template As<InternalPage>();
    BUSTUB_ENSURE(internal->GetSize() > 0, "internal page has no children");
    const page_id_t child_id = internal->ValueAt(0);
    auto child_guard = bpm_->ReadPage(child_id);
    current_guard = std::move(child_guard);
  }

  while (true) {
    auto *leaf = current_guard.template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();
    for (int i = 0; i < leaf->GetSize(); i++) {
      if (!leaf->IsTombstoned(i)) {
        return false;
      }
    }
    const page_id_t next_page_id = leaf->GetNextPageId();
    if (next_page_id == INVALID_PAGE_ID) {
      return true;
    }
    // Keep the current leaf guard until the next leaf is pinned and guarded.
    // Rebalance uses left-to-right sibling locks, so holding a leaf while
    // acquiring next_page_id follows the same lock order.
    auto next_guard = bpm_->ReadPage(next_page_id);
    current_guard = std::move(next_guard);
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValueCrabbing(const KeyType &key, std::vector<ValueType> *result) -> bool {
  result->clear();
  auto header_guard = bpm_->ReadPage(header_page_id_);
  const page_id_t root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return false;
  }

  auto current_guard = bpm_->ReadPage(root_page_id);
  header_guard.Drop();
  while (!current_guard.template As<BPlusTreePage>()->IsLeafPage()) {
    const auto *internal = current_guard.template As<InternalPage>();
    const page_id_t child_id = internal->Lookup(key, comparator_);
    auto child_guard = bpm_->ReadPage(child_id);
    current_guard = std::move(child_guard);
  }

  const auto *leaf = current_guard.template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();
  const int index = leaf->KeyIndex(key, comparator_);
  if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0 || leaf->IsTombstoned(index)) {
    return false;
  }
  result->push_back(leaf->ValueAt(index));
  return true;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetValueOlc(const KeyType &key, std::vector<ValueType> *result) -> bool {
  BUSTUB_ENSURE(result != nullptr, "GetValue requires a result vector");
  result->clear();
  if (epoch_reclaimer_ == nullptr) {
    // Without a reclaimer, OLC point reads fall back to the latched path, so no
    // optimistic reader can outlive RetirePage; retired pages are queued there
    // and deleted later by RetryRetiredPages.
    olc_read_fallbacks_.fetch_add(1, std::memory_order_relaxed);
    return GetValueCrabbing(key, result);
  }

  auto epoch_guard = epoch_reclaimer_->TryEnter();
  if (!epoch_guard.has_value()) {
    // All epoch slots are occupied. Do not block; fall back to the latched path.
    olc_read_fallbacks_.fetch_add(1, std::memory_order_relaxed);
    return GetValueCrabbing(key, result);
  }

  using PinnedPage = std::pair<OptimisticReadPageGuard, uint64_t>;
  for (int attempt = 0; attempt < olc_max_attempts_; ++attempt) {
    olc_read_attempts_.fetch_add(1, std::memory_order_relaxed);
    bool retry = false;
    bool found = false;
    std::optional<ValueType> value;

    {
      std::vector<PinnedPage> pinned;
      pinned.reserve(4);

      auto header_guard = bpm_->CheckedOptimisticReadPage(header_page_id_);
      if (!header_guard.has_value()) {
        retry = true;
      } else {
        OlcPageSnapshot header_snapshot;
        const auto header_version = SnapshotStablePage(*header_guard, &header_snapshot);
        if (!header_version.has_value()) {
          retry = true;
        } else {
          const auto *header = reinterpret_cast<const BPlusTreeHeaderPage *>(header_snapshot.bytes);
          page_id_t page_id = header->root_page_id_;
          pinned.emplace_back(std::move(*header_guard), *header_version);
          while (!retry && page_id != INVALID_PAGE_ID) {
            auto page_guard = bpm_->CheckedOptimisticReadPage(page_id);
            if (!page_guard.has_value()) {
              retry = true;
              break;
            }
            OlcPageSnapshot page_snapshot;
            const auto page_version = SnapshotStablePage(*page_guard, &page_snapshot);
            if (!page_version.has_value()) {
              retry = true;
              break;
            }
            const auto *page = reinterpret_cast<const BPlusTreePage *>(page_snapshot.bytes);
            if (page->GetSize() < 0 || page->GetSize() > page->GetMaxSize()) {
              retry = true;
              break;
            }
            if (!page->IsLeafPage()) {
              const auto *internal = reinterpret_cast<const InternalPage *>(page_snapshot.bytes);
              if (internal->GetSize() <= 0) {
                retry = true;
                break;
              }
              const page_id_t child = internal->Lookup(key, comparator_);
              if (child == INVALID_PAGE_ID) {
                retry = true;
                break;
              }
              pinned.emplace_back(std::move(*page_guard), *page_version);
              page_id = child;
              continue;
            }

            const auto *leaf = reinterpret_cast<const B_PLUS_TREE_LEAF_PAGE_TYPE *>(page_snapshot.bytes);
            const int size = leaf->GetSize();
            const int index = leaf->KeyIndex(key, comparator_);
            if (index >= 0 && index < size && comparator_(leaf->KeyAt(index), key) == 0 &&
                !leaf->IsTombstoned(index)) {
              found = true;
              value.emplace(leaf->ValueAt(index));
            } else {
              found = false;
              value.reset();
            }
            pinned.emplace_back(std::move(*page_guard), *page_version);
            page_id = INVALID_PAGE_ID;
          }
        }
      }

      if (!retry) {
        for (auto &entry : pinned) {
          const uint64_t current = entry.first.GetVersion();
          if ((current & 1ULL) != 0 || current != entry.second) {
            retry = true;
            break;
          }
        }
      }
      if (!retry) {
        // Linearization point: every header/path/leaf version recorded above was
        // still unchanged (and even) after the leaf value was copied.
        result->clear();
        if (found && value.has_value()) {
          result->push_back(*value);
        }
        return found;
      }
    }

    olc_read_retries_.fetch_add(1, std::memory_order_relaxed);
    std::this_thread::yield();
  }

  epoch_guard.reset();
  olc_read_fallbacks_.fetch_add(1, std::memory_order_relaxed);
  return GetValueCrabbing(key, result);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::BeginCrabbing() -> INDEXITERATOR_TYPE {
  auto header_guard = bpm_->ReadPage(header_page_id_);
  const page_id_t root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return INDEXITERATOR_TYPE();
  }

  auto current_guard = bpm_->ReadPage(root_page_id);
  header_guard.Drop();
  while (!current_guard.template As<BPlusTreePage>()->IsLeafPage()) {
    const auto *internal = current_guard.template As<InternalPage>();
    const page_id_t child_id = internal->ValueAt(0);
    auto child_guard = bpm_->ReadPage(child_id);
    current_guard = std::move(child_guard);
  }
  return INDEXITERATOR_TYPE(bpm_, std::move(current_guard), 0);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::BeginCrabbing(const KeyType &key) -> INDEXITERATOR_TYPE {
  auto header_guard = bpm_->ReadPage(header_page_id_);
  const page_id_t root_page_id = header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return INDEXITERATOR_TYPE();
  }

  auto current_guard = bpm_->ReadPage(root_page_id);
  header_guard.Drop();
  while (!current_guard.template As<BPlusTreePage>()->IsLeafPage()) {
    const auto *internal = current_guard.template As<InternalPage>();
    const page_id_t child_id = internal->Lookup(key, comparator_);
    auto child_guard = bpm_->ReadPage(child_id);
    current_guard = std::move(child_guard);
  }
  const int index = current_guard.template As<B_PLUS_TREE_LEAF_PAGE_TYPE>()->KeyIndex(key, comparator_);
  return INDEXITERATOR_TYPE(bpm_, std::move(current_guard), index);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::GetRootPageIdCrabbing() -> page_id_t {
  auto header_guard = bpm_->ReadPage(header_page_id_);
  return header_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
}

/*****************************************************************************
 * IN-PLACE LEAF FAST PATH
 *****************************************************************************/
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::TryLeafLocalPrelude(const KeyType &key, bool *leaf_is_root,
                                         std::optional<ReadPageGuard> *parent_guard,
                                         std::optional<ReadPageGuard> *header_guard) -> std::optional<WritePageGuard> {
  BUSTUB_ENSURE(leaf_is_root != nullptr && parent_guard != nullptr && header_guard != nullptr,
                "leaf fast path requires output pointers");
  *leaf_is_root = false;
  parent_guard->reset();
  header_guard->reset();

  auto hdr_guard = bpm_->ReadPage(header_page_id_);
  const page_id_t root_page_id = hdr_guard.As<BPlusTreeHeaderPage>()->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return std::nullopt;
  }

  auto current_guard = bpm_->ReadPage(root_page_id);
  if (current_guard.template As<BPlusTreePage>()->IsLeafPage()) {
    // Keep the header read latch: it prevents root replacement/removal while
    // we upgrade to the root leaf's write latch. Another leaf-local writer can
    // still run, but the leaf write latch serializes us.
    current_guard.Drop();
    auto leaf_guard = bpm_->WritePage(root_page_id);
    *leaf_is_root = true;
    *header_guard = std::move(hdr_guard);
    return leaf_guard;
  }
  hdr_guard.Drop();

  while (true) {
    const auto *internal = current_guard.template As<InternalPage>();
    const page_id_t child_id = internal->Lookup(key, comparator_);
    auto child_guard = bpm_->ReadPage(child_id);
    if (child_guard.template As<BPlusTreePage>()->IsLeafPage()) {
      // The parent read latch prevents this child from being merged/unlinked
      // while we drop its read guard and acquire its write guard.
      child_guard.Drop();
      auto leaf_guard = bpm_->WritePage(child_id);
      *parent_guard = std::move(current_guard);
      return leaf_guard;
    }
    current_guard = std::move(child_guard);
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::TryInsertLeafLocal(const KeyType &key, const ValueType &value) -> std::optional<bool> {
  bool leaf_is_root = false;
  std::optional<ReadPageGuard> parent_guard;
  std::optional<ReadPageGuard> header_guard;
  auto leaf_opt = TryLeafLocalPrelude(key, &leaf_is_root, &parent_guard, &header_guard);
  if (!leaf_opt.has_value()) {
    return std::nullopt;
  }
  auto leaf_guard = std::move(leaf_opt.value());
  const page_id_t leaf_id = leaf_guard.GetPageId();
  auto *leaf = leaf_guard.template AsMut<LeafPage>();
  const int index = leaf->KeyIndex(key, comparator_);

  if (index < leaf->GetSize() && comparator_(leaf->KeyAt(index), key) == 0) {
    if (!leaf->IsTombstoned(index)) {
      return false;
    }
    leaf->SetValueAt(index, value);
    leaf->RemoveTombstoneAt(index);
    return true;
  }

  if (leaf->GetSize() >= leaf_max_size_) {
    return std::nullopt;
  }

  if (index == 0 && !leaf_is_root) {
    BUSTUB_ENSURE(parent_guard.has_value(), "leaf fast path lost its parent guard");
    auto *parent = parent_guard->template As<InternalPage>();
    const int child_index = parent->ValueIndex(leaf_id);
    BUSTUB_ENSURE(child_index >= 0, "parent does not contain leaf");
    if (child_index > 0) {
      // Repairing a non-leading child's separator needs the parent write
      // latch; fall back rather than acquiring it out of order.
      return std::nullopt;
    }
  }

  leaf->Insert(index, key, value);
  return true;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::TryRemoveLeafLocal(const KeyType &key) -> std::optional<bool> {
  bool leaf_is_root = false;
  std::optional<ReadPageGuard> parent_guard;
  std::optional<ReadPageGuard> header_guard;
  auto leaf_opt = TryLeafLocalPrelude(key, &leaf_is_root, &parent_guard, &header_guard);
  if (!leaf_opt.has_value()) {
    return std::nullopt;
  }
  auto leaf_guard = std::move(leaf_opt.value());
  auto *leaf = leaf_guard.template AsMut<LeafPage>();
  const int index = leaf->KeyIndex(key, comparator_);
  if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0 || leaf->IsTombstoned(index)) {
    return true;
  }

  const int leaf_min_size = (leaf_max_size_ + 1) / 2;
  if (leaf_is_root) {
    if (leaf->GetSize() <= 1) {
      // The root leaf may become physically empty and require a header update.
      return std::nullopt;
    }
  } else if (leaf->GetSize() <= leaf_min_size) {
    // A physical tombstone eviction could underflow this leaf; let the full
    // path decide and rebalance under a write-latched parent.
    return std::nullopt;
  }

  leaf->MarkTombstone(index);
  return true;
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

/*****************************************************************************
 * LATCH-CRABBING WRITE PATH
 *****************************************************************************/
FULL_INDEX_TEMPLATE_ARGUMENTS
auto BPLUSTREE_TYPE::InsertCrabbing(const KeyType &key, const ValueType &value) -> bool {
  auto header_guard = std::optional<WritePageGuard>{bpm_->WritePage(header_page_id_)};
  auto *header = header_guard->AsMut<BPlusTreeHeaderPage>();
  const page_id_t root_page_id = header->root_page_id_;

  if (root_page_id == INVALID_PAGE_ID) {
    const page_id_t new_root_id = bpm_->NewPage();
    auto root_guard = bpm_->WritePage(new_root_id);
    auto *root = root_guard.template AsMut<LeafPage>();
    root->Init(leaf_max_size_);
    root->Insert(0, key, value);
    header->root_page_id_ = new_root_id;
    return true;
  }

  auto root_guard = bpm_->WritePage(root_page_id);
  const auto *root_base = root_guard.template As<BPlusTreePage>();
  const bool root_risky = root_base->IsLeafPage() ? root_base->GetSize() >= leaf_max_size_
                                                 : root_base->GetSize() >= internal_max_size_;
  WritePath path;
  path.push_back(WritePathEntry{root_page_id, std::move(root_guard)});
  if (!root_risky) {
    header_guard.reset();
  }

  // Descend while holding every ancestor that can still be affected by a
  // split. A safe internal child absorbs at most one propagated entry, so its
  // ancestors can be released immediately. For a leaf we keep the direct
  // parent until the leaf decision (separator repair may still be needed).
  while (true) {
    auto &current_entry = path.back();
    if (current_entry.guard.template As<BPlusTreePage>()->IsLeafPage()) {
      break;
    }
    auto *internal = current_entry.guard.template AsMut<InternalPage>();
    const page_id_t child_id = internal->Lookup(key, comparator_);
    auto child_guard = bpm_->WritePage(child_id);
    const auto *child_base = child_guard.template As<BPlusTreePage>();
    const bool child_is_leaf = child_base->IsLeafPage();
    if (!child_is_leaf && child_base->GetSize() < internal_max_size_) {
      path.clear();
      header_guard.reset();
    }
    path.push_back(WritePathEntry{child_id, std::move(child_guard)});
  }

  const page_id_t leaf_page_id = path.back().page_id;
  auto *leaf = path.back().guard.template AsMut<LeafPage>();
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
    if (index == 0 && path.size() > 1) {
      auto &parent_entry = path[path.size() - 2];
      auto *parent = parent_entry.guard.template AsMut<InternalPage>();
      const int child_index = parent->ValueIndex(leaf_page_id);
      BUSTUB_ENSURE(child_index >= 0, "parent does not contain leaf");
      if (child_index > 0) {
        parent->SetKeyAt(child_index, key);
      }
    }
    return true;
  }

  // Split the leaf while still holding its write latch; never drop/reacquire.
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

  const page_id_t right_page_id = bpm_->NewPage();
  auto right_guard = bpm_->WritePage(right_page_id);
  auto *right = right_guard.template AsMut<LeafPage>();
  left_state.next_page_id = right_page_id;
  RebuildLeafPage(leaf, left_state, leaf_max_size_, comparator_);
  RebuildLeafPage(right, right_state, leaf_max_size_, comparator_);
  const KeyType promoted_key = right_state.records.front().key;
  right_guard.Drop();  // Not linked yet.
  path.pop_back();     // Release leaf; direct parent (if any) is still held.
  PropagateSplit(path, header_guard, leaf_page_id, promoted_key, right_page_id);
  return true;
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::PropagateSplit(typename BPLUSTREE_TYPE::WritePath &path,
                                    std::optional<WritePageGuard> &header_guard, page_id_t left_page_id,
                                    const KeyType &separator, page_id_t right_page_id) {
  page_id_t left_id = left_page_id;
  page_id_t right_id = right_page_id;
  KeyType promoted_separator = separator;

  for (;;) {
    if (path.empty()) {
      // The old root was split; create and initialize a new root before
      // publishing it through the header page.
      BUSTUB_ENSURE(header_guard.has_value(), "root split requires header write guard");
      const page_id_t new_root_id = bpm_->NewPage();
      auto new_root_guard = bpm_->WritePage(new_root_id);
      auto *new_root = new_root_guard.template AsMut<InternalPage>();
      new_root->Init(internal_max_size_);
      new_root->PopulateNewRoot(left_id, promoted_separator, right_id);
      header_guard->AsMut<BPlusTreeHeaderPage>()->root_page_id_ = new_root_id;
      return;
    }

    auto &parent_entry = path.back();
    const page_id_t parent_id = parent_entry.page_id;
    auto *parent = parent_entry.guard.template AsMut<InternalPage>();
    const int child_index = parent->ValueIndex(left_id);
    BUSTUB_ENSURE(child_index >= 0, "parent does not contain split child");
    auto entries = CollectInternalState(parent);
    entries.insert(entries.begin() + child_index + 1, InternalEntry<KeyType>{promoted_separator, right_id});
    if (static_cast<int>(entries.size()) <= internal_max_size_) {
      RebuildInternalPage(parent, entries);
      return;
    }

    const size_t middle = entries.size() / 2;
    const InternalEntry<KeyType> promoted = entries[middle];
    std::vector<InternalEntry<KeyType>> left_entries(entries.begin(), entries.begin() + middle);
    std::vector<InternalEntry<KeyType>> right_entries(entries.begin() + middle, entries.end());
    right_entries[0].key = KeyType{};
    RebuildInternalPage(parent, left_entries);

    const page_id_t new_right_id = bpm_->NewPage();
    {
      auto new_right_guard = bpm_->WritePage(new_right_id);
      auto *new_right = new_right_guard.template AsMut<InternalPage>();
      new_right->Init(internal_max_size_);
      RebuildInternalPage(new_right, right_entries);
    }

    left_id = parent_id;
    right_id = new_right_id;
    promoted_separator = promoted.key;
    path.pop_back();
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RemoveCrabbing(const KeyType &key) {
  auto header_guard = std::optional<WritePageGuard>{bpm_->WritePage(header_page_id_)};
  auto *header = header_guard->AsMut<BPlusTreeHeaderPage>();
  const page_id_t root_page_id = header->root_page_id_;
  if (root_page_id == INVALID_PAGE_ID) {
    return;
  }

  auto root_guard = bpm_->WritePage(root_page_id);
  const auto *root_base = root_guard.template As<BPlusTreePage>();
  // Tombstone replay during a borrow/merge rebuild can physically evict more
  // records, so one Remove may merge more than one leaf sibling. Tiny internal
  // fanouts (max_size < 3) also have degenerate one-child internal nodes. In
  // those modes keep the whole write path (and header latch) so propagation is
  // never mistaken for a root collapse after ancestors were released.
  const bool retain_full_path = (NumTombs > 0) || (internal_max_size_ < 3);
  const bool root_risky = retain_full_path ||
                          (root_base->IsLeafPage() ? root_base->GetSize() <= 1 : root_base->GetSize() <= 2);
  WritePath path;
  path.push_back(WritePathEntry{root_page_id, std::move(root_guard)});
  if (!root_risky) {
    header_guard.reset();
  }

  while (true) {
    auto &current_entry = path.back();
    if (current_entry.guard.template As<BPlusTreePage>()->IsLeafPage()) {
      break;
    }
    auto *internal = current_entry.guard.template AsMut<InternalPage>();
    const page_id_t child_id = internal->Lookup(key, comparator_);
    auto child_guard = bpm_->WritePage(child_id);
    const auto *child_base = child_guard.template As<BPlusTreePage>();
    if (!retain_full_path) {
      if (!child_base->IsLeafPage() && child_base->GetSize() > internal_min_size_) {
        path.clear();
        header_guard.reset();
      }
    }
    path.push_back(WritePathEntry{child_id, std::move(child_guard)});
  }

  const page_id_t leaf_page_id = path.back().page_id;
  auto *leaf = path.back().guard.template AsMut<LeafPage>();
  const int index = leaf->KeyIndex(key, comparator_);
  if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0 || leaf->IsTombstoned(index)) {
    return;
  }

  const bool is_root = path.size() == 1;
  const bool physically_removed = leaf->MarkTombstone(index);
  const int leaf_size = leaf->GetSize();
  if (is_root) {
    if (leaf_size == 0) {
      BUSTUB_ENSURE(header_guard.has_value(), "root leaf removal requires header write guard");
      header_guard->AsMut<BPlusTreeHeaderPage>()->root_page_id_ = INVALID_PAGE_ID;
      const page_id_t old_root_id = path.back().page_id;
      path.clear();
      header_guard.reset();
      RetirePage(old_root_id);
    }
    return;
  }

  const int leaf_min_size = (leaf_max_size_ + 1) / 2;
  if (!physically_removed || leaf_size >= leaf_min_size) {
    return;
  }

  // Drop the leaf latch before borrowing/merging siblings; the parent write
  // latch remains held and prevents any intervening structural update.
  path.pop_back();
  RebalanceLeaf(path, header_guard, leaf_page_id);
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RebalanceLeaf(typename BPLUSTREE_TYPE::WritePath &path,
                                   std::optional<WritePageGuard> &header_guard, page_id_t leaf_page_id) {
  BUSTUB_ENSURE(!path.empty(), "leaf rebalance requires a held parent");
  const int leaf_min_size = (leaf_max_size_ + 1) / 2;
  page_id_t current_leaf_id = leaf_page_id;
  bool propagate_grandparent = false;
  int attempts = 0;

  for (;;) {
    BUSTUB_ENSURE(attempts++ < 100000, "leaf rebalance did not converge");
    BUSTUB_ENSURE(!path.empty(), "lost parent during leaf rebalance");
    auto *parent = path.back().guard.template AsMut<InternalPage>();
    BUSTUB_ENSURE(parent->GetSize() >= 1, "parent empty during leaf rebalance");
    int child_index = parent->ValueIndex(current_leaf_id);
    BUSTUB_ENSURE(child_index >= 0, "parent does not contain underfull leaf");

    if (parent->GetSize() == 1) {
      const page_id_t parent_id = path.back().page_id;
      if (path.size() == 1) {
        // Root internal with only this leaf child: promote the leaf instead of
        // clearing the parent and deleting the child (which would lose keys).
        BUSTUB_ENSURE(header_guard.has_value(), "root promotion requires header write guard");
        header_guard->AsMut<BPlusTreeHeaderPage>()->root_page_id_ = current_leaf_id;
        path.pop_back();
        header_guard.reset();
        RetirePage(parent_id);
        return;
      }

      // Small-fanout case: non-root parent has no leaf sibling to borrow or
      // merge with. Rebalance the parent with an internal sibling first, then
      // retry this leaf under the surviving/expanded parent.
      path.pop_back();  // Release parent; grandparent is now path.back().
      BUSTUB_ENSURE(!path.empty(), "non-root single-child parent lost grandparent");
      auto *grand = path.back().guard.template AsMut<InternalPage>();
      const int p_index = grand->ValueIndex(parent_id);
      BUSTUB_ENSURE(p_index >= 0, "grandparent does not contain single-child parent");
      const page_id_t left_id = p_index > 0 ? grand->ValueAt(p_index - 1) : INVALID_PAGE_ID;
      const page_id_t right_id = p_index + 1 < grand->GetSize() ? grand->ValueAt(p_index + 1) : INVALID_PAGE_ID;
      if (left_id == INVALID_PAGE_ID && right_id == INVALID_PAGE_ID) {
        if (path.size() == 1) {
          // Collapse a root that has only one internal child; then promote the
          // leaf (or collapse the promoted node) in the next iteration.
          BUSTUB_ENSURE(header_guard.has_value(), "root collapse requires header write guard");
          header_guard->AsMut<BPlusTreeHeaderPage>()->root_page_id_ = parent_id;
          const page_id_t old_root_id = path.back().page_id;
          path.pop_back();
          RetirePage(old_root_id);
          auto parent_guard = bpm_->WritePage(parent_id);
          path.push_back(WritePathEntry{parent_id, std::move(parent_guard)});
          propagate_grandparent = false;
          continue;
        }
        BUSTUB_ENSURE(false, "single-child internal chain cannot be rebalanced safely");
      }

      if (left_id != INVALID_PAGE_ID) {
        auto left_guard = bpm_->WritePage(left_id);
        auto parent_guard = bpm_->WritePage(parent_id);  // left -> parent
        auto *left = left_guard.template AsMut<InternalPage>();
        auto *single_parent = parent_guard.template AsMut<InternalPage>();
        if (left->GetSize() > internal_min_size_) {
          auto left_entries = CollectInternalState(left);
          auto parent_entries = CollectInternalState(single_parent);
          auto grand_entries = CollectInternalState(grand);
          const KeyType parent_separator = grand_entries[p_index].key;
          const auto moved = left_entries.back();
          left_entries.pop_back();
          parent_entries.insert(parent_entries.begin(), InternalEntry<KeyType>{KeyType{}, moved.child});
          parent_entries[1].key = parent_separator;
          grand_entries[p_index].key = moved.key;
          RebuildInternalPage(left, left_entries);
          RebuildInternalPage(single_parent, parent_entries);
          RebuildInternalPage(grand, grand_entries);
          path.push_back(WritePathEntry{parent_id, std::move(parent_guard)});
          continue;
        }

        // Prefer borrowing a subtree from the right sibling before merging.
        std::optional<WritePageGuard> right_guard;
        if (right_id != INVALID_PAGE_ID) {
          right_guard.emplace(bpm_->WritePage(right_id));
          auto *right = right_guard->template AsMut<InternalPage>();
          if (right->GetSize() > internal_min_size_) {
            auto parent_entries = CollectInternalState(single_parent);
            auto right_entries = CollectInternalState(right);
            auto grand_entries = CollectInternalState(grand);
            const KeyType parent_separator = grand_entries[p_index + 1].key;
            const auto moved = right_entries.front();
            const KeyType new_right_separator = right_entries[1].key;
            right_entries.erase(right_entries.begin());
            right_entries[0].key = KeyType{};
            parent_entries.push_back(InternalEntry<KeyType>{parent_separator, moved.child});
            grand_entries[p_index + 1].key = new_right_separator;
            RebuildInternalPage(right, right_entries);
            RebuildInternalPage(single_parent, parent_entries);
            RebuildInternalPage(grand, grand_entries);
            path.push_back(WritePathEntry{parent_id, std::move(parent_guard)});
            continue;
          }
        }

        // Merge the single-child parent into its left sibling (left survives).
        auto left_entries = CollectInternalState(left);
        auto parent_entries = CollectInternalState(single_parent);
        const KeyType parent_separator = grand->KeyAt(p_index);
        if (!parent_entries.empty()) {
          left_entries.push_back(InternalEntry<KeyType>{parent_separator, parent_entries[0].child});
          left_entries.insert(left_entries.end(), parent_entries.begin() + 1, parent_entries.end());
        }
        RebuildInternalPage(left, left_entries);
        grand->RemoveAt(p_index);
        parent_guard.Drop();
        path.push_back(WritePathEntry{left_id, std::move(left_guard)});
        propagate_grandparent = true;
        RetirePage(parent_id);
        continue;
      }

      // No left sibling; use the right sibling.
      BUSTUB_ENSURE(right_id != INVALID_PAGE_ID, "single-child parent has no sibling");
      auto parent_guard = bpm_->WritePage(parent_id);
      auto right_guard = bpm_->WritePage(right_id);  // parent -> right
      auto *single_parent = parent_guard.template AsMut<InternalPage>();
      auto *right = right_guard.template AsMut<InternalPage>();
      if (right->GetSize() > internal_min_size_) {
        auto parent_entries = CollectInternalState(single_parent);
        auto right_entries = CollectInternalState(right);
        auto grand_entries = CollectInternalState(grand);
        const KeyType parent_separator = grand_entries[p_index + 1].key;
        const auto moved = right_entries.front();
        const KeyType new_right_separator = right_entries[1].key;
        right_entries.erase(right_entries.begin());
        right_entries[0].key = KeyType{};
        parent_entries.push_back(InternalEntry<KeyType>{parent_separator, moved.child});
        grand_entries[p_index + 1].key = new_right_separator;
        RebuildInternalPage(right, right_entries);
        RebuildInternalPage(single_parent, parent_entries);
        RebuildInternalPage(grand, grand_entries);
        path.push_back(WritePathEntry{parent_id, std::move(parent_guard)});
        continue;
      }
      // Merge the right sibling into the single-child parent (parent survives).
      auto parent_entries = CollectInternalState(single_parent);
      auto right_entries = CollectInternalState(right);
      const KeyType parent_separator = grand->KeyAt(p_index + 1);
      parent_entries.push_back(InternalEntry<KeyType>{parent_separator, right_entries[0].child});
      parent_entries.insert(parent_entries.end(), right_entries.begin() + 1, right_entries.end());
      RebuildInternalPage(single_parent, parent_entries);
      grand->RemoveAt(p_index + 1);
      right_guard.Drop();
      path.push_back(WritePathEntry{parent_id, std::move(parent_guard)});
      propagate_grandparent = true;
      RetirePage(right_id);
      continue;
    }

    // Normal leaf rebalance with at least one leaf sibling.
    auto leaf_guard = bpm_->WritePage(current_leaf_id);
    auto *leaf = leaf_guard.template AsMut<LeafPage>();
    if (leaf->GetSize() >= leaf_min_size) {
      break;
    }

    // Try borrowing from the left sibling: left -> target.
    if (child_index > 0) {
      const page_id_t left_id = parent->ValueAt(child_index - 1);
      leaf_guard.Drop();
      auto left_guard = bpm_->WritePage(left_id);
      leaf_guard = bpm_->WritePage(current_leaf_id);
      auto *left = left_guard.template AsMut<LeafPage>();
      leaf = leaf_guard.template AsMut<LeafPage>();
      if (left->GetSize() > leaf_min_size) {
        auto left_state = CollectLeafState(left);
        auto leaf_state = CollectLeafState(leaf);
        const auto moved = left_state.records.back();
        left_state.records.pop_back();
        left_state.tombstones = RemoveTombstoneKey(left_state.tombstones, moved.key, comparator_);
        leaf_state.records.insert(leaf_state.records.begin(), moved);
        if (moved.tombstone) {
          leaf_state.tombstones.push_back(moved.key);
        }
        RebuildLeafPage(left, left_state, leaf_max_size_, comparator_);
        RebuildLeafPage(leaf, leaf_state, leaf_max_size_, comparator_);
        const KeyType new_first = leaf->KeyAt(0);
        parent->SetKeyAt(child_index, new_first);
        if (leaf->GetSize() >= leaf_min_size) {
          break;
        }
        // Tombstone replay physically evicted more records from the target;
        // retry while the parent write latch is still held.
        continue;
      }
      left_guard.Drop();
    }

    // Try borrowing from the right sibling: target -> right.
    if (child_index + 1 < parent->GetSize()) {
      const page_id_t right_id = parent->ValueAt(child_index + 1);
      auto right_guard = bpm_->WritePage(right_id);
      auto *right = right_guard.template AsMut<LeafPage>();
      if (right->GetSize() > leaf_min_size) {
        auto right_state = CollectLeafState(right);
        auto leaf_state = CollectLeafState(leaf);
        const auto moved = right_state.records.front();
        right_state.records.erase(right_state.records.begin());
        right_state.tombstones = RemoveTombstoneKey(right_state.tombstones, moved.key, comparator_);
        leaf_state.records.push_back(moved);
        if (moved.tombstone) {
          leaf_state.tombstones.push_back(moved.key);
        }
        RebuildLeafPage(right, right_state, leaf_max_size_, comparator_);
        RebuildLeafPage(leaf, leaf_state, leaf_max_size_, comparator_);
        const KeyType new_right_first = right->KeyAt(0);
        parent->SetKeyAt(child_index + 1, new_right_first);
        if (leaf->GetSize() >= leaf_min_size) {
          break;
        }
        continue;
      }
      right_guard.Drop();
    }

    // Neither sibling can lend: merge. Prefer merging the target into its
    // left sibling; otherwise merge the right sibling into the target.
    if (child_index > 0) {
      const page_id_t left_id = parent->ValueAt(child_index - 1);
      leaf_guard.Drop();
      auto left_guard = bpm_->WritePage(left_id);
      leaf_guard = bpm_->WritePage(current_leaf_id);
      auto *left = left_guard.template AsMut<LeafPage>();
      auto *target = leaf_guard.template AsMut<LeafPage>();
      auto left_state = CollectLeafState(left);
      auto target_state = CollectLeafState(target);
      LeafState<KeyType, ValueType> merged;
      merged.records = left_state.records;
      merged.records.insert(merged.records.end(), target_state.records.begin(), target_state.records.end());
      merged.tombstones = left_state.tombstones;
      merged.tombstones.insert(merged.tombstones.end(), target_state.tombstones.begin(), target_state.tombstones.end());
      merged.next_page_id = target_state.next_page_id;
      RebuildLeafPage(left, merged, leaf_max_size_, comparator_);
      parent->RemoveAt(child_index);
      const int survivor_size = left->GetSize();
      leaf_guard.Drop();
      left_guard.Drop();
      RetirePage(current_leaf_id);
      current_leaf_id = left_id;
      if (survivor_size < leaf_min_size) {
        continue;
      }
      break;
    }

    BUSTUB_ENSURE(child_index + 1 < parent->GetSize(), "underfull leaf has no merge sibling");
    {
      const page_id_t right_id = parent->ValueAt(child_index + 1);
      auto right_guard = bpm_->WritePage(right_id);  // target -> right
      auto *target = leaf_guard.template AsMut<LeafPage>();
      auto *right = right_guard.template AsMut<LeafPage>();
      auto target_state = CollectLeafState(target);
      auto right_state = CollectLeafState(right);
      target_state.records.insert(target_state.records.end(), right_state.records.begin(), right_state.records.end());
      target_state.tombstones.insert(target_state.tombstones.end(), right_state.tombstones.begin(),
                                     right_state.tombstones.end());
      target_state.next_page_id = right_state.next_page_id;
      RebuildLeafPage(target, target_state, leaf_max_size_, comparator_);
      parent->RemoveAt(child_index + 1);
      const int survivor_size = target->GetSize();
      leaf_guard.Drop();
      right_guard.Drop();
      RetirePage(right_id);
      if (survivor_size < leaf_min_size) {
        continue;
      }
      break;
    }
  }

  BUSTUB_ENSURE(!path.empty(), "leaf rebalance finished without a parent path");
  if (propagate_grandparent) {
    BUSTUB_ENSURE(path.size() >= 2, "deferred internal merge lost grandparent");
    auto *grand = path[path.size() - 2].guard.template As<InternalPage>();
    bool grand_needs_propagation = grand->GetSize() < internal_min_size_;
    if (internal_min_size_ <= 1 && path.size() == 2 && grand->GetSize() <= 1) {
      grand_needs_propagation = true;
    }
    if (!grand_needs_propagation) {
      return;
    }
    const page_id_t grand_id = path[path.size() - 2].page_id;
    path.pop_back();  // surviving parent is no longer the node to propagate
    path.pop_back();  // grandparent will be reacquired by PropagateInternalUnderflow
    PropagateInternalUnderflow(path, header_guard, grand_id);
  } else {
    const auto *parent = path.back().guard.template As<InternalPage>();
    bool parent_needs_propagation = parent->GetSize() < internal_min_size_;
    if (internal_min_size_ <= 1 && path.size() == 1 && parent->GetSize() <= 1) {
      parent_needs_propagation = true;
    }
    if (!parent_needs_propagation) {
      return;
    }
    const page_id_t parent_id = path.back().page_id;
    path.pop_back();
    PropagateInternalUnderflow(path, header_guard, parent_id);
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::PropagateInternalUnderflow(typename BPLUSTREE_TYPE::WritePath &path,
                                                std::optional<WritePageGuard> &header_guard, page_id_t page_id) {
  page_id_t current_id = page_id;
  int attempts = 0;
  for (;;) {
    BUSTUB_ENSURE(attempts++ < 100000, "internal rebalance did not converge");
    if (path.empty()) {
      // current_id is the root internal page. Collapse it if it has <= 1 child.
      auto root_guard = bpm_->WritePage(current_id);
      auto *root = root_guard.template AsMut<InternalPage>();
      if (root->GetSize() > 1) {
        return;
      }
      const page_id_t new_root_id = root->GetSize() == 1 ? root->ValueAt(0) : INVALID_PAGE_ID;
      BUSTUB_ENSURE(header_guard.has_value(), "root collapse requires header write guard");
      header_guard->AsMut<BPlusTreeHeaderPage>()->root_page_id_ = new_root_id;
      header_guard.reset();
      root_guard.Drop();
      RetirePage(current_id);
      return;
    }

    const page_id_t parent_id = path.back().page_id;
    auto *grand = path.back().guard.template AsMut<InternalPage>();
    const int target_index = grand->ValueIndex(current_id);
    BUSTUB_ENSURE(target_index >= 0, "grandparent does not contain internal child");
    const page_id_t left_id = target_index > 0 ? grand->ValueAt(target_index - 1) : INVALID_PAGE_ID;
    const page_id_t right_id =
        target_index + 1 < grand->GetSize() ? grand->ValueAt(target_index + 1) : INVALID_PAGE_ID;

    std::optional<WritePageGuard> left_guard;
    if (left_id != INVALID_PAGE_ID) {
      left_guard.emplace(bpm_->WritePage(left_id));
    }
    auto target_guard = bpm_->WritePage(current_id);
    std::optional<WritePageGuard> right_guard;
    if (right_id != INVALID_PAGE_ID) {
      right_guard.emplace(bpm_->WritePage(right_id));
    }
    auto *target = target_guard.template AsMut<InternalPage>();
    if (target->GetSize() >= internal_min_size_) {
      return;
    }
    InternalPage *left = left_guard.has_value() ? left_guard->template AsMut<InternalPage>() : nullptr;
    InternalPage *right = right_guard.has_value() ? right_guard->template AsMut<InternalPage>() : nullptr;

    if (left != nullptr && left->GetSize() > internal_min_size_) {
      auto left_entries = CollectInternalState(left);
      auto target_entries = CollectInternalState(target);
      auto grand_entries = CollectInternalState(grand);
      const KeyType parent_separator = grand_entries[target_index].key;
      const auto moved = left_entries.back();
      left_entries.pop_back();
      target_entries.insert(target_entries.begin(), InternalEntry<KeyType>{KeyType{}, moved.child});
      BUSTUB_ENSURE(target_entries.size() >= 2, "borrowed-left target has no parent separator slot");
      target_entries[1].key = parent_separator;
      grand_entries[target_index].key = moved.key;
      RebuildInternalPage(left, left_entries);
      RebuildInternalPage(target, target_entries);
      RebuildInternalPage(grand, grand_entries);
      if (target->GetSize() >= internal_min_size_) {
        return;
      }
      continue;
    }

    if (right != nullptr && right->GetSize() > internal_min_size_) {
      auto target_entries = CollectInternalState(target);
      auto right_entries = CollectInternalState(right);
      auto grand_entries = CollectInternalState(grand);
      const KeyType parent_separator = grand_entries[target_index + 1].key;
      const auto moved = right_entries.front();
      BUSTUB_ENSURE(right_entries.size() >= 2, "borrowed-right sibling has no separator");
      const KeyType new_right_separator = right_entries[1].key;
      right_entries.erase(right_entries.begin());
      right_entries[0].key = KeyType{};
      target_entries.push_back(InternalEntry<KeyType>{parent_separator, moved.child});
      grand_entries[target_index + 1].key = new_right_separator;
      RebuildInternalPage(right, right_entries);
      RebuildInternalPage(target, target_entries);
      RebuildInternalPage(grand, grand_entries);
      if (target->GetSize() >= internal_min_size_) {
        return;
      }
      continue;
    }

    if (left != nullptr) {
      // Merge target into left (left survives).
      auto left_entries = CollectInternalState(left);
      auto target_entries = CollectInternalState(target);
      const KeyType parent_separator = grand->KeyAt(target_index);
      if (!target_entries.empty()) {
        left_entries.push_back(InternalEntry<KeyType>{parent_separator, target_entries[0].child});
        left_entries.insert(left_entries.end(), target_entries.begin() + 1, target_entries.end());
      }
      RebuildInternalPage(left, left_entries);
      grand->RemoveAt(target_index);
      bool grand_needs_propagation = grand->GetSize() < internal_min_size_;
      if (internal_min_size_ <= 1 && path.size() == 1 && grand->GetSize() <= 1) {
        grand_needs_propagation = true;
      }
      target_guard.Drop();
      left_guard->Drop();
      if (right_guard.has_value()) {
        right_guard->Drop();
      }
      RetirePage(current_id);
      if (!grand_needs_propagation) {
        return;
      }
      path.pop_back();  // Drop grandparent guard; it becomes the next candidate.
      current_id = parent_id;
      continue;
    }

    if (right != nullptr) {
      // Merge right into target (target survives).
      auto target_entries = CollectInternalState(target);
      auto right_entries = CollectInternalState(right);
      const KeyType parent_separator = grand->KeyAt(target_index + 1);
      target_entries.push_back(InternalEntry<KeyType>{parent_separator, right_entries[0].child});
      target_entries.insert(target_entries.end(), right_entries.begin() + 1, right_entries.end());
      RebuildInternalPage(target, target_entries);
      grand->RemoveAt(target_index + 1);
      bool grand_needs_propagation = grand->GetSize() < internal_min_size_;
      if (internal_min_size_ <= 1 && path.size() == 1 && grand->GetSize() <= 1) {
        grand_needs_propagation = true;
      }
      right_guard->Drop();
      target_guard.Drop();
      if (left_guard.has_value()) {
        left_guard->Drop();
      }
      RetirePage(right_id);
      if (!grand_needs_propagation) {
        return;
      }
      path.pop_back();
      current_id = parent_id;
      continue;
    }

    // The candidate is the only child of its parent.
    BUSTUB_ENSURE(path.size() == 1, "single-child internal chain cannot be rebalanced safely");
    BUSTUB_ENSURE(header_guard.has_value(), "root collapse requires header write guard");
    header_guard->AsMut<BPlusTreeHeaderPage>()->root_page_id_ = current_id;
    const page_id_t old_root_id = parent_id;
    target_guard.Drop();
    path.pop_back();
    header_guard.reset();
    RetirePage(old_root_id);
    // current_id is now the root; the next iteration will collapse it further
    // if it has only one child.
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RetirePage(page_id_t page_id) {
  if (page_id == INVALID_PAGE_ID) {
    return;
  }
  if (concurrency_mode_ == ConcurrencyMode::kOlc) {
    if (epoch_reclaimer_ != nullptr) {
      // Never call BufferPoolManager::DeletePage() directly from the OLC path:
      // an epoch reader may still be traversing the unlinked page.
      epoch_reclaimer_->Retire(page_id);
      return;
    }
    // Without a reclaimer, GetValueOlc falls back to crabbing (no live optimistic
    // readers); queue the page for deletion by RetryRetiredPages instead of
    // deleting it directly from this retire path.
    std::lock_guard<std::mutex> lock(retired_pages_mutex_);
    retired_pages_.push_back(page_id);
    retired_page_count_.store(retired_pages_.size(), std::memory_order_relaxed);
    return;
  }
  if (!bpm_->DeletePage(page_id)) {
    std::lock_guard<std::mutex> lock(retired_pages_mutex_);
    retired_pages_.push_back(page_id);
    retired_page_count_.store(retired_pages_.size(), std::memory_order_relaxed);
    return;
  }
  if (retired_page_count_.load(std::memory_order_relaxed) != 0) {
    RetryRetiredPages();
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::RetryRetiredPages() const {
  std::vector<page_id_t> pending;
  {
    std::lock_guard<std::mutex> lock(retired_pages_mutex_);
    if (retired_pages_.empty()) {
      retired_page_count_.store(0, std::memory_order_relaxed);
      return;
    }
    pending.swap(retired_pages_);
    retired_page_count_.store(0, std::memory_order_relaxed);
  }

  std::vector<page_id_t> still_pending;
  for (const page_id_t page_id : pending) {
    if (!bpm_->DeletePage(page_id)) {
      still_pending.push_back(page_id);
    }
  }
  if (!still_pending.empty()) {
    std::lock_guard<std::mutex> lock(retired_pages_mutex_);
    retired_pages_.insert(retired_pages_.end(), still_pending.begin(), still_pending.end());
    retired_page_count_.store(retired_pages_.size(), std::memory_order_relaxed);
  }
}

FULL_INDEX_TEMPLATE_ARGUMENTS
void BPLUSTREE_TYPE::MaybeRetryRetiredPages() const {
  if (concurrency_mode_ == ConcurrencyMode::kOlc) {
    if (epoch_reclaimer_ != nullptr) {
      epoch_reclaimer_->TryReclaim();
    }
    if (retired_page_count_.load(std::memory_order_relaxed) == 0) {
      return;
    }
  }
  if (retired_page_count_.load(std::memory_order_relaxed) != 0) {
    RetryRetiredPages();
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
