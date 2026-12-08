//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// disk_extendible_hash_table.cpp
//
// Identification: src/container/disk/hash/disk_extendible_hash_table.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/exception.h"
#include "common/logger.h"
#include "common/macros.h"
#include "common/rid.h"
#include "common/util/hash_util.h"
#include "container/disk/hash/disk_extendible_hash_table.h"
#include "storage/index/hash_comparator.h"
#include "storage/page/extendible_htable_bucket_page.h"
#include "storage/page/extendible_htable_directory_page.h"
#include "storage/page/extendible_htable_header_page.h"
#include "storage/page/page_guard.h"

namespace bustub {

/**
 * @brief Creates a new DiskExtendibleHashTable.
 */
template <typename K, typename V, typename KC>
DiskExtendibleHashTable<K, V, KC>::DiskExtendibleHashTable(const std::string &name, BufferPoolManager *bpm,
                                                           const KC &cmp, const HashFunction<K> &hash_fn,
                                                           uint32_t header_max_depth, uint32_t directory_max_depth,
                                                           uint32_t bucket_max_size)
    : index_name_(name),
      bpm_(bpm),
      cmp_(cmp),
      hash_fn_(std::move(hash_fn)),
      header_max_depth_(header_max_depth),
      directory_max_depth_(directory_max_depth),
      bucket_max_size_(bucket_max_size) {
  // 1. 分配 header 页（新页全零，但数组必须由 Init 显式填 INVALID_PAGE_ID）
  header_page_id_ = bpm_->NewPage();
  // 2. 取写守卫并初始化 header 页；守卫析构时自动解 pin
  WritePageGuard header_guard = bpm_->WritePage(header_page_id_);
  auto *header = header_guard.AsMut<ExtendibleHTableHeaderPage>();
  header->Init(header_max_depth);
}

/*****************************************************************************
 * SEARCH
 *****************************************************************************/

/**
 * Get the value associated with a given key in the hash table.
 */
template <typename K, typename V, typename KC>
auto DiskExtendibleHashTable<K, V, KC>::GetValue(const K &key, std::vector<V> *result, Transaction *transaction) const
    -> bool {
  const uint32_t hash = Hash(key);

  ReadPageGuard header_guard = bpm_->ReadPage(header_page_id_);
  const auto *header = header_guard.As<ExtendibleHTableHeaderPage>();
  const uint32_t directory_idx = header->HashToDirectoryIndex(hash);
  const page_id_t directory_page_id = header->GetDirectoryPageId(directory_idx);
  if (directory_page_id == INVALID_PAGE_ID) {
    return false;
  }

  ReadPageGuard directory_guard = bpm_->ReadPage(directory_page_id);
  const auto *directory = directory_guard.As<ExtendibleHTableDirectoryPage>();
  const uint32_t bucket_idx = directory->HashToBucketIndex(hash);
  const page_id_t bucket_page_id = directory->GetBucketPageId(bucket_idx);
  if (bucket_page_id == INVALID_PAGE_ID) {
    return false;
  }

  ReadPageGuard bucket_guard = bpm_->ReadPage(bucket_page_id);
  const auto *bucket = bucket_guard.As<ExtendibleHTableBucketPage<K, V, KC>>();
  V value{};
  const bool found = bucket->Lookup(key, value, cmp_);
  if (found) {
    result->push_back(value);
  }
  return found;
}

/*****************************************************************************
 * INSERTION
 *****************************************************************************/

/**
 * Inserts a key-value pair into the hash table.
 */
template <typename K, typename V, typename KC>
auto DiskExtendibleHashTable<K, V, KC>::Insert(const K &key, const V &value, Transaction *transaction) -> bool {
  const uint32_t hash = Hash(key);

  WritePageGuard header_guard = bpm_->WritePage(header_page_id_);
  auto *header = header_guard.AsMut<ExtendibleHTableHeaderPage>();
  const uint32_t directory_idx = header->HashToDirectoryIndex(hash);
  const page_id_t directory_page_id = header->GetDirectoryPageId(directory_idx);
  if (directory_page_id == INVALID_PAGE_ID) {
    return InsertToNewDirectory(header, directory_idx, hash, key, value);
  }

  WritePageGuard directory_guard = bpm_->WritePage(directory_page_id);
  auto *directory = directory_guard.AsMut<ExtendibleHTableDirectoryPage>();
  const uint32_t bucket_idx = directory->HashToBucketIndex(hash);
  const page_id_t bucket_page_id = directory->GetBucketPageId(bucket_idx);
  if (bucket_page_id == INVALID_PAGE_ID) {
    return InsertToNewBucket(directory, bucket_idx, key, value);
  }

  WritePageGuard bucket_guard = bpm_->WritePage(bucket_page_id);
  auto *bucket = bucket_guard.AsMut<ExtendibleHTableBucketPage<K, V, KC>>();
  if (!bucket->IsFull()) {
    return bucket->Insert(key, value, cmp_);
  }

  // 桶已满：分裂；目录已达最大深度则插入失败
  // 分裂前先记录旧局部深度与掩码（UpdateDirectoryMapping 会改写深度）
  const uint32_t old_local_depth = directory->GetLocalDepth(bucket_idx);
  const uint32_t local_depth_mask = (1u << old_local_depth) - 1;
  uint32_t new_bucket_idx;
  if (old_local_depth < directory->GetGlobalDepth()) {
    // Case A: 局部深度 < 全局深度，本组有多个目录项，直接分裂，无需扩目录；
    // 新桶代表索引 = 翻转第 old_local_depth 位（与旧桶共享低 old_local_depth 位）
    new_bucket_idx = bucket_idx ^ (1u << old_local_depth);
  } else {
    // Case B: 局部深度 == 全局深度，需先翻倍目录；目录已达最大深度则插入失败
    if (directory->GetGlobalDepth() >= directory->GetMaxDepth()) {
      return false;
    }
    directory->IncrGlobalDepth();
    new_bucket_idx = bucket_idx + directory->Size() / 2;
  }

  // 分配新 bucket 页并初始化
  const page_id_t new_bucket_page_id = bpm_->NewPage();
  WritePageGuard new_bucket_guard = bpm_->WritePage(new_bucket_page_id);
  auto *new_bucket = new_bucket_guard.AsMut<ExtendibleHTableBucketPage<K, V, KC>>();
  new_bucket->Init(bucket_max_size_);

  // 迁移属于新桶的条目，并更新目录映射（两个桶的局部深度都变为 old_local_depth + 1）
  MigrateEntries(bucket, new_bucket, new_bucket_idx, local_depth_mask);
  UpdateDirectoryMapping(directory, new_bucket_idx, new_bucket_page_id, old_local_depth + 1, local_depth_mask);

  // 按 key 的 hash 第 old_local_depth 位路由到正确的桶重试插入
  if ((Hash(key) & (local_depth_mask + 1)) == (new_bucket_idx & (local_depth_mask + 1))) {
    return new_bucket->Insert(key, value, cmp_);
  }
  return bucket->Insert(key, value, cmp_);
}

template <typename K, typename V, typename KC>
auto DiskExtendibleHashTable<K, V, KC>::InsertToNewDirectory(ExtendibleHTableHeaderPage *header, uint32_t directory_idx,
                                                             uint32_t hash, const K &key, const V &value) -> bool {
  const page_id_t new_directory_page_id = bpm_->NewPage();
  WritePageGuard new_directory_guard = bpm_->WritePage(new_directory_page_id);
  auto *new_directory = new_directory_guard.AsMut<ExtendibleHTableDirectoryPage>();
  new_directory->Init(directory_max_depth_);

  header->SetDirectoryPageId(directory_idx, new_directory_page_id);

  return InsertToNewBucket(new_directory, new_directory->HashToBucketIndex(hash), key, value);
}

template <typename K, typename V, typename KC>
auto DiskExtendibleHashTable<K, V, KC>::InsertToNewBucket(ExtendibleHTableDirectoryPage *directory, uint32_t bucket_idx,
                                                          const K &key, const V &value) -> bool {
  const page_id_t new_bucket_page_id = bpm_->NewPage();
  WritePageGuard new_bucket_guard = bpm_->WritePage(new_bucket_page_id);
  auto *new_bucket = new_bucket_guard.AsMut<ExtendibleHTableBucketPage<K, V, KC>>();
  new_bucket->Init(bucket_max_size_);

  if (!new_bucket->Insert(key, value, cmp_)) {
    return false;
  }

  directory->SetBucketPageId(bucket_idx, new_bucket_page_id);
  directory->SetLocalDepth(bucket_idx, directory->GetGlobalDepth());
  return true;
}

template <typename K, typename V, typename KC>
void DiskExtendibleHashTable<K, V, KC>::UpdateDirectoryMapping(ExtendibleHTableDirectoryPage *directory,
                                                               uint32_t new_bucket_idx, page_id_t new_bucket_page_id,
                                                               uint32_t new_local_depth, uint32_t local_depth_mask) {
  const uint32_t split_bit_mask = local_depth_mask + 1;
  for (uint32_t idx = 0; idx < directory->Size(); idx++) {
    if ((idx & local_depth_mask) == (new_bucket_idx & local_depth_mask)) {
      directory->SetLocalDepth(idx, new_local_depth);
      if ((idx & split_bit_mask) == (new_bucket_idx & split_bit_mask)) {
        directory->SetBucketPageId(idx, new_bucket_page_id);
      }
    }
  }
}

/*****************************************************************************
 * REMOVE
 *****************************************************************************/

/**
 * Removes a key-value pair from the hash table.
 */
template <typename K, typename V, typename KC>
auto DiskExtendibleHashTable<K, V, KC>::Remove(const K &key, Transaction *transaction) -> bool {
  const uint32_t hash = Hash(key);

  ReadPageGuard header_guard = bpm_->ReadPage(header_page_id_);
  const auto *header = header_guard.As<ExtendibleHTableHeaderPage>();
  const uint32_t directory_idx = header->HashToDirectoryIndex(hash);
  const page_id_t directory_page_id = header->GetDirectoryPageId(directory_idx);
  if (directory_page_id == INVALID_PAGE_ID) {
    return false;
  }

  ReadPageGuard directory_guard = bpm_->ReadPage(directory_page_id);
  const auto *directory = directory_guard.As<ExtendibleHTableDirectoryPage>();
  const uint32_t bucket_idx = directory->HashToBucketIndex(hash);
  const page_id_t bucket_page_id = directory->GetBucketPageId(bucket_idx);
  if (bucket_page_id == INVALID_PAGE_ID) {
    return false;
  }

  WritePageGuard bucket_guard = bpm_->WritePage(bucket_page_id);
  auto *bucket = bucket_guard.AsMut<ExtendibleHTableBucketPage<K, V, KC>>();
  return bucket->Remove(key, cmp_);
}

template <typename K, typename V, typename KC>
void DiskExtendibleHashTable<K, V, KC>::MigrateEntries(ExtendibleHTableBucketPage<K, V, KC> *old_bucket,
                                                       ExtendibleHTableBucketPage<K, V, KC> *new_bucket,
                                                       uint32_t new_bucket_idx, uint32_t local_depth_mask) {
  const uint32_t split_bit_mask = local_depth_mask + 1;
  uint32_t old_size = old_bucket->Size();
  for (uint32_t i = 0; i < old_size; i++) {
    const K key = old_bucket->KeyAt(i);
    const V value = old_bucket->ValueAt(i);
    if ((Hash(key) & split_bit_mask) == (new_bucket_idx & split_bit_mask)) {
      new_bucket->Insert(key, value, cmp_);
      old_bucket->RemoveAt(i);
      i--;
      old_size--;
    }
  }
}

template class DiskExtendibleHashTable<int, int, IntComparator>;
template class DiskExtendibleHashTable<GenericKey<4>, RID, GenericComparator<4>>;
template class DiskExtendibleHashTable<GenericKey<8>, RID, GenericComparator<8>>;
template class DiskExtendibleHashTable<GenericKey<16>, RID, GenericComparator<16>>;
template class DiskExtendibleHashTable<GenericKey<32>, RID, GenericComparator<32>>;
template class DiskExtendibleHashTable<GenericKey<64>, RID, GenericComparator<64>>;
}  // namespace bustub
