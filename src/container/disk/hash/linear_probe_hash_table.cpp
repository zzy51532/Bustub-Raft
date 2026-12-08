//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// linear_probe_hash_table.cpp
//
// Identification: src/container/disk/hash/linear_probe_hash_table.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "common/exception.h"
#include "common/logger.h"
#include "common/macros.h"
#include "common/rid.h"
#include "container/disk/hash/linear_probe_hash_table.h"

namespace bustub {

/**
 * Creates a new LinearProbeHashTable
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
HASH_TABLE_TYPE::LinearProbeHashTable(const std::string &name, BufferPoolManager *buffer_pool_manager,
                                      const KeyComparator &comparator, size_t num_buckets,
                                      HashFunction<KeyType> hash_fn)
    : buffer_pool_manager_(buffer_pool_manager), comparator_(comparator), hash_fn_(std::move(hash_fn)) {
  // 1. 分配 header 页并登记页号（新页全零：size_/next_ind_/lsn_ 均为 0）
  header_page_id_ = buffer_pool_manager_->NewPage();
  WritePageGuard header_guard = buffer_pool_manager_->WritePage(header_page_id_);
  auto *header_page = header_guard.AsMut<HashTableHeaderPage>();
  header_page->SetPageId(header_page_id_);

  // 2. 创建初始 block 页（occupied_/readable_ 全零 = 全空槽）
  const size_t num_blocks = (num_buckets + BLOCK_ARRAY_SIZE - 1) / BLOCK_ARRAY_SIZE;
  CreateNewBlockPages(header_page, num_blocks);
}

/*****************************************************************************
 * SEARCH
 *****************************************************************************/

/**
 * Performs a point query on the hash table.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_TYPE::GetValue(Transaction *transaction, const KeyType &key, std::vector<ValueType> *result) -> bool {
  table_latch_.RLock();

  WritePageGuard header_guard = buffer_pool_manager_->WritePage(header_page_id_);
  auto *header_page = header_guard.AsMut<HashTableHeaderPage>();
  const size_t num_buckets = header_page->NumBlocks() * BLOCK_ARRAY_SIZE;
  bool found = false;
  if (num_buckets > 0) {
    const size_t start = hash_fn_.GetHash(key) % num_buckets;
    for (size_t step = 0; step < num_buckets; step++) {
      const size_t current = (start + step) % num_buckets;
      const size_t block_index = current / BLOCK_ARRAY_SIZE;
      const size_t slot = current % BLOCK_ARRAY_SIZE;

      ReadPageGuard block_guard = buffer_pool_manager_->ReadPage(header_page->GetBlockPageId(block_index));
      const auto *block = block_guard.As<HASH_TABLE_BLOCK_TYPE>();
      if (!block->IsOccupied(slot)) {
        break;  // 探测链结束：其后不可能再有匹配记录
      }
      if (block->IsReadable(slot) && comparator_(block->KeyAt(slot), key) == 0) {
        result->push_back(block->ValueAt(slot));
        found = true;
      }
    }
  }

  table_latch_.RUnlock();
  return found;
}

/*****************************************************************************
 * INSERTION
 *****************************************************************************/

/**
 * Inserts a key-value pair into the hash table.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_TYPE::Insert(Transaction *transaction, const KeyType &key, const ValueType &value) -> bool {
  table_latch_.RLock();

  WritePageGuard header_guard = buffer_pool_manager_->WritePage(header_page_id_);
  auto *header_page = header_guard.AsMut<HashTableHeaderPage>();
  const size_t num_buckets = header_page->NumBlocks() * BLOCK_ARRAY_SIZE;
  if (num_buckets == 0) {
    table_latch_.RUnlock();
    Resize(1);
    return Insert(transaction, key, value);
  }

  const size_t start = hash_fn_.GetHash(key) % num_buckets;
  for (size_t step = 0; step < num_buckets; step++) {
    const size_t current = (start + step) % num_buckets;
    const size_t block_index = current / BLOCK_ARRAY_SIZE;
    const size_t slot = current % BLOCK_ARRAY_SIZE;

    WritePageGuard block_guard = buffer_pool_manager_->WritePage(header_page->GetBlockPageId(block_index));
    auto *block = block_guard.AsMut<HASH_TABLE_BLOCK_TYPE>();
    if (!block->IsOccupied(slot)) {
      if (block->Insert(slot, key, value)) {
        header_page->SetSize(header_page->GetSize() + 1);
        table_latch_.RUnlock();
        return true;
      }
    } else if (block->IsReadable(slot) && comparator_(block->KeyAt(slot), key) == 0 &&
               block->ValueAt(slot) == value) {
      table_latch_.RUnlock();
      return false;
    }
  }

  table_latch_.RUnlock();
  Resize(num_buckets);
  return Insert(transaction, key, value);
}

/*****************************************************************************
 * REMOVE
 *****************************************************************************/

/**
 * Deletes the associated value for the given key.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_TYPE::Remove(Transaction *transaction, const KeyType &key, const ValueType &value) -> bool {
  table_latch_.RLock();

  WritePageGuard header_guard = buffer_pool_manager_->WritePage(header_page_id_);
  auto *header_page = header_guard.AsMut<HashTableHeaderPage>();
  const size_t num_buckets = header_page->NumBlocks() * BLOCK_ARRAY_SIZE;
  if (num_buckets == 0) {
    table_latch_.RUnlock();
    return false;
  }

  const size_t start = hash_fn_.GetHash(key) % num_buckets;
  for (size_t step = 0; step < num_buckets; step++) {
    const size_t current = (start + step) % num_buckets;
    const size_t block_index = current / BLOCK_ARRAY_SIZE;
    const size_t slot = current % BLOCK_ARRAY_SIZE;

    WritePageGuard block_guard = buffer_pool_manager_->WritePage(header_page->GetBlockPageId(block_index));
    auto *block = block_guard.AsMut<HASH_TABLE_BLOCK_TYPE>();
    if (!block->IsOccupied(slot)) {
      break;
    }
    if (block->IsReadable(slot) && comparator_(block->KeyAt(slot), key) == 0 && block->ValueAt(slot) == value) {
      block->Remove(slot);
      header_page->SetSize(header_page->GetSize() - 1);
      table_latch_.RUnlock();
      return true;
    }
  }

  table_latch_.RUnlock();
  return false;
}

/*****************************************************************************
 * RESIZE
 *****************************************************************************/

/**
 * Resizes the table to at least twice the initial size provided.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void HASH_TABLE_TYPE::Resize(size_t initial_size) {
  table_latch_.WLock();

  WritePageGuard old_header_guard = buffer_pool_manager_->WritePage(header_page_id_);
  auto *old_header_page = old_header_guard.AsMut<HashTableHeaderPage>();
  const size_t old_num_buckets = old_header_page->NumBlocks() * BLOCK_ARRAY_SIZE;

  if (old_num_buckets < 2 * initial_size) {
    const size_t new_num_buckets = 2 * initial_size == 0 ? 2 : 2 * initial_size;
    const size_t new_num_blocks = (new_num_buckets + BLOCK_ARRAY_SIZE - 1) / BLOCK_ARRAY_SIZE;

    const page_id_t new_header_page_id = buffer_pool_manager_->NewPage();
    WritePageGuard new_header_guard = buffer_pool_manager_->WritePage(new_header_page_id);
    auto *new_header_page = new_header_guard.AsMut<HashTableHeaderPage>();
    new_header_page->SetPageId(new_header_page_id);
    new_header_page->SetSize(0);
    CreateNewBlockPages(new_header_page, new_num_blocks);

    for (size_t i = 0; i < old_header_page->NumBlocks(); i++) {
      const page_id_t old_block_page_id = old_header_page->GetBlockPageId(i);
      ReadPageGuard old_block_guard = buffer_pool_manager_->ReadPage(old_block_page_id);
      const auto *old_block = old_block_guard.As<HASH_TABLE_BLOCK_TYPE>();
      for (size_t slot = 0; slot < BLOCK_ARRAY_SIZE; slot++) {
        if (old_block->IsReadable(slot)) {
          ResizeInsert(new_header_page, old_block->KeyAt(slot), old_block->ValueAt(slot));
        }
      }
    }

    DeleteBlockPages(old_header_page);

    const page_id_t old_header_page_id = header_page_id_;
    header_page_id_ = new_header_page_id;

    old_header_guard.Drop();
    buffer_pool_manager_->DeletePage(old_header_page_id);
  }

  table_latch_.WUnlock();
}

/*****************************************************************************
 * GETSIZE
 *****************************************************************************/

/**
 * Gets the size of the hash table
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_TYPE::GetSize() -> size_t {
  table_latch_.RLock();
  ReadPageGuard header_guard = buffer_pool_manager_->ReadPage(header_page_id_);
  const auto *header_page = header_guard.As<HashTableHeaderPage>();
  const size_t size = header_page->GetSize();
  table_latch_.RUnlock();
  return size;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void HASH_TABLE_TYPE::CreateNewBlockPages(HashTableHeaderPage *header_page, size_t num_blocks) {
  for (size_t i = 0; i < num_blocks; i++) {
    const page_id_t block_page_id = buffer_pool_manager_->NewPage();
    header_page->AddBlockPageId(block_page_id);
  }
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void HASH_TABLE_TYPE::DeleteBlockPages(HashTableHeaderPage *old_header_page) {
  for (size_t i = 0; i < old_header_page->NumBlocks(); i++) {
    buffer_pool_manager_->DeletePage(old_header_page->GetBlockPageId(i));
  }
}

template <typename KeyType, typename ValueType, typename KeyComparator>
void HASH_TABLE_TYPE::ResizeInsert(HashTableHeaderPage *header_page, const KeyType &key, const ValueType &value) {
  const size_t num_buckets = header_page->NumBlocks() * BLOCK_ARRAY_SIZE;
  const size_t start = hash_fn_.GetHash(key) % num_buckets;
  for (size_t step = 0; step < num_buckets; step++) {
    const size_t current = (start + step) % num_buckets;
    const size_t block_index = current / BLOCK_ARRAY_SIZE;
    const size_t slot = current % BLOCK_ARRAY_SIZE;

    WritePageGuard block_guard = buffer_pool_manager_->WritePage(header_page->GetBlockPageId(block_index));
    auto *block = block_guard.AsMut<HASH_TABLE_BLOCK_TYPE>();
    if (!block->IsOccupied(slot) && block->Insert(slot, key, value)) {
      header_page->SetSize(header_page->GetSize() + 1);
      return;
    }
  }
}

// 以下三个函数在守卫式 BufferPoolManager 下无法安全返回裸指针；
// 提供仅保证链接的 abort 桩（公有函数从不调用它们）。
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_TYPE::GetHeaderPage() -> HashTableHeaderPage * {
  BUSTUB_ASSERT(false, "GetHeaderPage is not supported with guard-based BufferPoolManager");
  return nullptr;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_TYPE::GetBlockPage(page_id_t block_page_id) -> HASH_TABLE_BLOCK_TYPE * {
  BUSTUB_ASSERT(false, "GetBlockPage is not supported with guard-based BufferPoolManager");
  return nullptr;
}

template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_TYPE::GetValueLatchFree(Transaction *transaction, const KeyType &key, std::vector<ValueType> *result)
    -> bool {
  return GetValue(transaction, key, result);
}

template class LinearProbeHashTable<int, int, IntComparator>;

template class LinearProbeHashTable<GenericKey<4>, RID, GenericComparator<4>>;
template class LinearProbeHashTable<GenericKey<8>, RID, GenericComparator<8>>;
template class LinearProbeHashTable<GenericKey<16>, RID, GenericComparator<16>>;
template class LinearProbeHashTable<GenericKey<32>, RID, GenericComparator<32>>;
template class LinearProbeHashTable<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
