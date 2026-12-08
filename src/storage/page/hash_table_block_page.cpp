//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hash_table_block_page.cpp
//
// Identification: src/storage/page/hash_table_block_page.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "storage/page/hash_table_block_page.h"
#include "common/logger.h"
#include "storage/index/generic_key.h"

namespace bustub {

/**
 * Gets the key at an index in the block.
 *
 * @param bucket_ind the index in the block to get the key at
 * @return key at index bucket_ind of the block
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::KeyAt(slot_offset_t bucket_ind) const -> KeyType {
  return array_[bucket_ind].first;
}

/**
 * Gets the value at an index in the block.
 *
 * @param bucket_ind the index in the block to get the value at
 * @return value at index bucket_ind of the block
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::ValueAt(slot_offset_t bucket_ind) const -> ValueType {
  return array_[bucket_ind].second;
}

/**
 * Attempts to insert a key and value into an index in the block.
 * The insert is thread safe. It uses compare and swap to claim the index,
 * and then writes the key and value into the index, and then marks the
 * index as readable.
 *
 * @param bucket_ind index to write the key and value to
 * @param key key to insert
 * @param value value to insert
 * @return If the value is inserted successfully, it returns true. If the
 * index is marked as occupied before the key and value can be inserted,
 * Insert returns false.
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::Insert(slot_offset_t bucket_ind, const KeyType &key, const ValueType &value) -> bool {
  char expected = 0;
  char desired = 1;
  if (occupied_[bucket_ind / 8].compare_exchange_strong(expected, desired)) {
    array_[bucket_ind] = std::make_pair(key, value);
    readable_[bucket_ind / 8].fetch_or(static_cast<char>(1 << (bucket_ind % 8)));
    return true;
  }
  return false;
}

/**
 * Removes a key and value at index.
 *
 * @param bucket_ind ind to remove the value
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void HASH_TABLE_BLOCK_TYPE::Remove(slot_offset_t bucket_ind) {
  readable_[bucket_ind / 8].fetch_and(static_cast<char>(~(1 << (bucket_ind % 8))));
}

/**
 * Returns whether or not an index is occupied (key/value pair or tombstone)
 *
 * @param bucket_ind index to look at
 * @return true if the index is occupied, false otherwise
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::IsOccupied(slot_offset_t bucket_ind) const -> bool {
  return (occupied_[bucket_ind / 8].load(std::memory_order_relaxed) & (1 << (bucket_ind % 8))) != 0;
}

/**
 * Returns whether or not an index is readable (valid key/value pair)
 *
 * @param bucket_ind index to look at
 * @return true if the index is readable, false otherwise
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::IsReadable(slot_offset_t bucket_ind) const -> bool {
  return (readable_[bucket_ind / 8].load(std::memory_order_relaxed) & (1 << (bucket_ind % 8))) != 0;
}

/**
 * Scan the block and collect values that have the matching key
 *
 * @return true if at least one key matched
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::GetValue(KeyType key, KeyComparator cmp, std::vector<ValueType> *result) -> bool {
  bool found = false;
  for (slot_offset_t i = 0; i < BLOCK_ARRAY_SIZE; i++) {
    if (IsReadable(i) && cmp(KeyAt(i), key) == 0) {
      result->push_back(ValueAt(i));
      found = true;
    }
  }
  return found;
}

/**
 * Attempts to insert a key and value in the block.
 *
 * @param key key to insert
 * @param value value to insert
 * @return true if inserted, false if duplicate KV pair or block is full
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::Insert(KeyType key, ValueType value, KeyComparator cmp) -> bool {
  for (slot_offset_t i = 0; i < BLOCK_ARRAY_SIZE; i++) {
    if (IsReadable(i) && cmp(KeyAt(i), key) == 0 && ValueAt(i) == value) {
      return false;
    }
  }
  for (slot_offset_t i = 0; i < BLOCK_ARRAY_SIZE; i++) {
    if (Insert(i, key, value)) {
      return true;
    }
  }
  return false;
}

/**
 * Removes a key and value.
 *
 * @return true if removed, false if not found
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::Remove(KeyType key, ValueType value, KeyComparator cmp) -> bool {
  for (slot_offset_t i = 0; i < BLOCK_ARRAY_SIZE; i++) {
    if (IsReadable(i) && cmp(KeyAt(i), key) == 0 && ValueAt(i) == value) {
      Remove(i);
      return true;
    }
  }
  return false;
}

/**
 * @return the number of readable elements, i.e. current size
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::NumReadable() -> uint32_t {
  uint32_t num = 0;
  for (slot_offset_t i = 0; i < BLOCK_ARRAY_SIZE; i++) {
    if (IsReadable(i)) {
      num++;
    }
  }
  return num;
}

/**
 * @return whether the block is full
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::IsFull() -> bool {
  for (slot_offset_t i = 0; i < BLOCK_ARRAY_SIZE; i++) {
    if (!IsOccupied(i)) {
      return false;
    }
  }
  return true;
}

/**
 * @return whether the block is empty
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
auto HASH_TABLE_BLOCK_TYPE::IsEmpty() -> bool {
  for (slot_offset_t i = 0; i < BLOCK_ARRAY_SIZE; i++) {
    if (IsReadable(i)) {
      return false;
    }
  }
  return true;
}

/**
 * Prints the block's occupancy information
 */
template <typename KeyType, typename ValueType, typename KeyComparator>
void HASH_TABLE_BLOCK_TYPE::PrintBucket() {
  uint32_t size = 0;
  uint32_t taken = 0;
  uint32_t free = 0;
  for (size_t bucket_idx = 0; bucket_idx < BLOCK_ARRAY_SIZE; bucket_idx++) {
    if (!IsOccupied(bucket_idx)) {
      break;
    }
    size++;
    if (IsReadable(bucket_idx)) {
      taken++;
    } else {
      free++;
    }
  }
  LOG_INFO("Block Capacity: %lu, Size: %u, Taken: %u, Free: %u", BLOCK_ARRAY_SIZE, size, taken, free);
}

// DO NOT REMOVE ANYTHING BELOW THIS LINE
template class HashTableBlockPage<int, int, IntComparator>;
template class HashTableBlockPage<GenericKey<4>, RID, GenericComparator<4>>;
template class HashTableBlockPage<GenericKey<8>, RID, GenericComparator<8>>;
template class HashTableBlockPage<GenericKey<16>, RID, GenericComparator<16>>;
template class HashTableBlockPage<GenericKey<32>, RID, GenericComparator<32>>;
template class HashTableBlockPage<GenericKey<64>, RID, GenericComparator<64>>;

}  // namespace bustub
