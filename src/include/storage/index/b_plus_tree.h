//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree.h
//
// Identification: src/include/storage/index/b_plus_tree.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

/**
 * b_plus_tree.h
 *
 * Implementation of simple b+ tree data structure where internal pages direct
 * the search and leaf pages contain actual data.
 * (1) We only support unique key
 * (2) support insert & remove
 * (3) The structure should shrink and grow dynamically
 * (4) Implement index iterator for range scan
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <deque>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <shared_mutex>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/macros.h"
#include "storage/index/index_iterator.h"
#include "storage/page/b_plus_tree_header_page.h"
#include "storage/page/b_plus_tree_internal_page.h"
#include "storage/page/b_plus_tree_leaf_page.h"
#include "storage/page/page_guard.h"

namespace bustub {

struct PrintableBPlusTree;

/**
 * @brief Definition of the Context class.
 *
 * Hint: This class is designed to help you keep track of the pages
 * that you're modifying or accessing.
 */
class Context {
 public:
  // When you insert into / remove from the B+ tree, store the write guard of header page here.
  // Remember to drop the header page guard and set it to nullopt when you want to unlock all.
  std::optional<WritePageGuard> header_page_{std::nullopt};

  // Save the root page id here so that it's easier to know if the current page is the root page.
  page_id_t root_page_id_{INVALID_PAGE_ID};

  // Store the write guards of the pages that you're modifying here.
  std::deque<WritePageGuard> write_set_;

  // You may want to use this when getting value, but not necessary.
  std::deque<ReadPageGuard> read_set_;

  auto IsRootPage(page_id_t page_id) -> bool { return page_id == root_page_id_; }
};

#define BPLUSTREE_TYPE BPlusTree<KeyType, ValueType, KeyComparator, NumTombs>

// Main class providing the API for the Interactive B+ Tree.
FULL_INDEX_TEMPLATE_ARGUMENTS_DEFN
class BPlusTree {
  using InternalPage = BPlusTreeInternalPage<KeyType, page_id_t, KeyComparator>;
  using LeafPage = BPlusTreeLeafPage<KeyType, ValueType, KeyComparator, NumTombs>;

 public:
  /**
   * @brief Selects how tree-wide structure is synchronized.
   *
   * kGlobalLock keeps the original single tree_latch_ implementation and is
   * useful as a baseline/fallback. kCrabbing uses per-page lock coupling and
   * defaults for all callers. kOlc is an opt-in experimental mode: GetValue()
   * uses optimistic point-read validation with crabbing fallback, while writes
   * and iterators remain latch-crabbing ("optimistic readers + pessimistic
   * writers"). It is not a full read/write OLC implementation.
   *
   * Intentional prototype boundary: atomic frame versions detect concurrent
   * modification, but ordinary page-payload reads/writes are still unsynchronized
   * in the C++ memory model and are not race-free under TSan. Do not describe
   * this mode as a TSan-clean OLC implementation.
   */
  enum class ConcurrencyMode { kGlobalLock, kCrabbing, kOlc };

  static constexpr int kOlcDefaultMaxAttempts = 8;

  explicit BPlusTree(std::string name, page_id_t header_page_id, BufferPoolManager *buffer_pool_manager,
                     const KeyComparator &comparator, int leaf_max_size = LEAF_PAGE_SLOT_CNT,
                     int internal_max_size = INTERNAL_PAGE_SLOT_CNT, bool init_empty = true);

  BPlusTree(std::string name, page_id_t header_page_id, BufferPoolManager *buffer_pool_manager,
            const KeyComparator &comparator, bool init_empty);
  ~BPlusTree();

  // Returns true if this B+ tree has no keys and values.
  auto IsEmpty() const -> bool;

  // Insert a key-value pair into this B+ tree.
  auto Insert(const KeyType &key, const ValueType &value) -> bool;

  // Remove a key and its value from this B+ tree.
  void Remove(const KeyType &key);

  // Return the value associated with a given key
  auto GetValue(const KeyType &key, std::vector<ValueType> *result) -> bool;

  // Return the page id of the root node
  auto GetRootPageId() -> page_id_t;
  auto GetHeaderPageId() const -> page_id_t { return header_page_id_; }

  // Index iterator
  auto Begin() -> INDEXITERATOR_TYPE;

  auto End() -> INDEXITERATOR_TYPE;

  auto Begin(const KeyType &key) -> INDEXITERATOR_TYPE;

  auto GetConcurrencyMode() const -> ConcurrencyMode { return concurrency_mode_; }

  // OLC point-read experiment counters (monotonic; mostly for tests/metrics).
  // BUSTUB_OLC_MAX_ATTEMPTS (positive; capped at 1000000) overrides the
  // per-read attempt budget; default is kOlcDefaultMaxAttempts (8). After the
  // budget is exhausted, GetValue() releases its epoch guard and falls back to
  // GetValueCrabbing().
  auto GetOlcMaxAttempts() const -> int { return olc_max_attempts_; }
  auto GetOlcReadAttempts() const -> uint64_t { return olc_read_attempts_.load(std::memory_order_relaxed); }
  auto GetOlcReadRetries() const -> uint64_t { return olc_read_retries_.load(std::memory_order_relaxed); }
  auto GetOlcReadFallbacks() const -> uint64_t { return olc_read_fallbacks_.load(std::memory_order_relaxed); }

  void Print(BufferPoolManager *bpm);

  void Draw(BufferPoolManager *bpm, const std::filesystem::path &outf);

  auto DrawBPlusTree() -> std::string;

  // read data from file and insert one by one
  void InsertFromFile(const std::filesystem::path &file_name);

  // read data from file and remove one by one
  void RemoveFromFile(const std::filesystem::path &file_name);

  void BatchOpsFromFile(const std::filesystem::path &file_name);

  // Do not change this type to a BufferPoolManager!
  std::shared_ptr<TracedBufferPoolManager> bpm_;

 private:
  struct WritePathEntry {
    page_id_t page_id;
    WritePageGuard guard;
  };
  using WritePath = std::deque<WritePathEntry>;

  // Legacy whole-tree-lock implementation (kGlobalLock), kept intact for
  // baseline comparisons and rollback.
  auto IsEmptyGlobal() const -> bool;
  auto GetValueGlobal(const KeyType &key, std::vector<ValueType> *result) -> bool;
  auto InsertGlobal(const KeyType &key, const ValueType &value) -> bool;
  void RemoveGlobal(const KeyType &key);
  auto BeginGlobal() -> INDEXITERATOR_TYPE;
  auto BeginGlobal(const KeyType &key) -> INDEXITERATOR_TYPE;
  auto GetRootPageIdGlobal() -> page_id_t;
  auto FindLeafPage(page_id_t root_page_id, const KeyType &key, std::vector<page_id_t> *path) -> page_id_t;
  void InsertIntoParent(const std::vector<page_id_t> &path, page_id_t left_page_id, const KeyType &separator,
                        page_id_t right_page_id);
  void RebalanceAfterLeafDelete(const std::vector<page_id_t> &path, page_id_t leaf_page_id);
  void RebalanceInternal(const std::vector<page_id_t> &path, page_id_t page_id);

  // Per-page latch-crabbing implementation (kCrabbing; kOlc writes/iterators
  // and the overflow/fallback path of OLC point reads use this too).
  auto IsEmptyCrabbing() const -> bool;
  auto GetValueCrabbing(const KeyType &key, std::vector<ValueType> *result) -> bool;
  auto GetValueOlc(const KeyType &key, std::vector<ValueType> *result) -> bool;
  auto InsertCrabbing(const KeyType &key, const ValueType &value) -> bool;
  void RemoveCrabbing(const KeyType &key);
  auto BeginCrabbing() -> INDEXITERATOR_TYPE;
  auto BeginCrabbing(const KeyType &key) -> INDEXITERATOR_TYPE;
  auto GetRootPageIdCrabbing() -> page_id_t;

  // In-place leaf fast paths. They only take a read lock on the leaf's parent
  // and release before falling back to the full write-crabbing path.
  auto TryInsertLeafLocal(const KeyType &key, const ValueType &value) -> std::optional<bool>;
  auto TryRemoveLeafLocal(const KeyType &key) -> std::optional<bool>;
  auto TryLeafLocalPrelude(const KeyType &key, bool *leaf_is_root, std::optional<ReadPageGuard> *parent_guard,
                           std::optional<ReadPageGuard> *header_guard) -> std::optional<WritePageGuard>;
  void PropagateSplit(WritePath &path, std::optional<WritePageGuard> &header_guard, page_id_t left_page_id,
                      const KeyType &separator, page_id_t right_page_id);
  void RebalanceLeaf(WritePath &path, std::optional<WritePageGuard> &header_guard, page_id_t leaf_page_id);
  void PropagateInternalUnderflow(WritePath &path, std::optional<WritePageGuard> &header_guard, page_id_t page_id);
  void RetirePage(page_id_t page_id);
  void RetryRetiredPages() const;
  void MaybeRetryRetiredPages() const;

  void ToGraph(page_id_t page_id, const BPlusTreePage *page, std::ofstream &out);

  void PrintTree(page_id_t page_id, const BPlusTreePage *page);

  auto ToPrintableBPlusTree(page_id_t root_id) -> PrintableBPlusTree;

  // member variable
  std::string index_name_;
  KeyComparator comparator_;
  std::vector<std::string> log;  // NOLINT
  int leaf_max_size_;
  int internal_max_size_;
  int internal_min_size_;
  page_id_t header_page_id_;
  EpochReclaimer *epoch_reclaimer_{nullptr};
  int olc_max_attempts_{kOlcDefaultMaxAttempts};
  ConcurrencyMode concurrency_mode_{ConcurrencyMode::kCrabbing};
  mutable std::shared_mutex tree_latch_;
  mutable std::mutex retired_pages_mutex_;
  mutable std::vector<page_id_t> retired_pages_;
  mutable std::atomic<size_t> retired_page_count_{0};
  mutable std::atomic<uint64_t> olc_read_attempts_{0};
  mutable std::atomic<uint64_t> olc_read_retries_{0};
  mutable std::atomic<uint64_t> olc_read_fallbacks_{0};
};

/**
 * @brief for test only. PrintableBPlusTree is a printable B+ tree.
 * We first convert B+ tree into a printable B+ tree and the print it.
 */
struct PrintableBPlusTree {
  int size_;
  std::string keys_;
  std::vector<PrintableBPlusTree> children_;

  /**
   * @brief BFS traverse a printable B+ tree and print it into
   * into out_buf
   *
   * @param out_buf
   */
  void Print(std::ostream &out_buf) {
    std::vector<PrintableBPlusTree *> que = {this};
    while (!que.empty()) {
      std::vector<PrintableBPlusTree *> new_que;

      for (auto &t : que) {
        int padding = (t->size_ - t->keys_.size()) / 2;
        out_buf << std::string(padding, ' ');
        out_buf << t->keys_;
        out_buf << std::string(padding, ' ');

        for (auto &c : t->children_) {
          new_que.push_back(&c);
        }
      }
      out_buf << "\n";
      que = new_que;
    }
  }
};

}  // namespace bustub
