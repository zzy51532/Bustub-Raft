//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// extendible_htable_directory_page.cpp
//
// Identification: src/storage/page/extendible_htable_directory_page.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "storage/page/extendible_htable_directory_page.h"

#include <algorithm>
#include <unordered_map>

#include "common/config.h"
#include "common/logger.h"

namespace bustub {

/**
 * After creating a new directory page from buffer pool, must call initialize
 * method to set default values
 * @param max_depth Max depth in the directory page
 */
void ExtendibleHTableDirectoryPage::Init(uint32_t max_depth) {
  max_depth_ = max_depth;
  global_depth_ = 0;
  for (uint32_t i = 0; i < HTABLE_DIRECTORY_ARRAY_SIZE; i++) {
    local_depths_[i] = 0;
    bucket_page_ids_[i] = INVALID_PAGE_ID;
  }
}

/**
 * Get the bucket index that the key is hashed to
 *
 * @param hash the hash of the key
 * @return bucket index current key is hashed to
 */
auto ExtendibleHTableDirectoryPage::HashToBucketIndex(uint32_t hash) const -> uint32_t {
  return hash & GetGlobalDepthMask();
}

/**
 * Lookup a bucket page using a directory index
 *
 * @param bucket_idx the index in the directory to lookup
 * @return bucket page_id corresponding to bucket_idx
 */
auto ExtendibleHTableDirectoryPage::GetBucketPageId(uint32_t bucket_idx) const -> page_id_t {
  return bucket_page_ids_[bucket_idx];
}

/**
 * Updates the directory index using a bucket index and page_id
 *
 * @param bucket_idx directory index at which to insert page_id
 * @param bucket_page_id page_id to insert
 */
void ExtendibleHTableDirectoryPage::SetBucketPageId(uint32_t bucket_idx, page_id_t bucket_page_id) {
  bucket_page_ids_[bucket_idx] = bucket_page_id;
}

/**
 * Gets the split image of an index
 *
 * @param bucket_idx the directory index for which to find the split image
 * @return the directory index of the split image
 **/
auto ExtendibleHTableDirectoryPage::GetSplitImageIndex(uint32_t bucket_idx) const -> uint32_t {
  return bucket_idx ^ (1 << (local_depths_[bucket_idx] - 1));
}

/**
 * Get the global depth of the hash table directory
 *
 * @return the global depth of the directory
 */
auto ExtendibleHTableDirectoryPage::GetGlobalDepth() const -> uint32_t {
  return global_depth_;
}

/**
 * Get the max depth of the hash table directory
 *
 * @return the max depth of the directory
 */
auto ExtendibleHTableDirectoryPage::GetMaxDepth() const -> uint32_t {
  return max_depth_;
}

/**
 * Increment the global depth of the directory
 */
void ExtendibleHTableDirectoryPage::IncrGlobalDepth() {
  assert(global_depth_ < max_depth_ && "cannot increase global depth beyond max depth");
  for (uint32_t i = 0; i < static_cast<uint32_t>(0x1 << global_depth_); i++) {
    bucket_page_ids_[static_cast<uint32_t>(0x1 << global_depth_) + i] = bucket_page_ids_[i];
    local_depths_[static_cast<uint32_t>(0x1 << global_depth_) + i] = local_depths_[i];
  }
  global_depth_++;
}

/**
 * Decrement the global depth of the directory
 */
void ExtendibleHTableDirectoryPage::DecrGlobalDepth() {
  assert(global_depth_ > 0 && "cannot decrease global depth below 0");
  global_depth_--;
}

/**
 * @return true if the directory can be shrunk
 */
auto ExtendibleHTableDirectoryPage::CanShrink() -> bool {
  if (global_depth_ == 0) {
    return false;
  }
  for (uint32_t i = 0; i < static_cast<uint32_t>(0x1 << (global_depth_ - 1)); i++) {
    if (local_depths_[i] == global_depth_) {
      return false;
    }
  }
  return true;
}

/**
 * @return the current directory size
 */
auto ExtendibleHTableDirectoryPage::Size() const -> uint32_t {
  return static_cast<uint32_t>(0x1 << global_depth_);
}

/**
 * @return the max directory size
 */
auto ExtendibleHTableDirectoryPage::MaxSize() const -> uint32_t {
  return static_cast<uint32_t>(0x1 << max_depth_);
}

/**
 * Gets the local depth of the bucket at bucket_idx
 *
 * @param bucket_idx the bucket index to lookup
 * @return the local depth of the bucket at bucket_idx
 */
auto ExtendibleHTableDirectoryPage::GetLocalDepth(uint32_t bucket_idx) const -> uint32_t {
  return local_depths_[bucket_idx];
}

/**
 * Set the local depth of the bucket at bucket_idx to local_depth
 *
 * @param bucket_idx bucket index to update
 * @param local_depth new local depth
 */
void ExtendibleHTableDirectoryPage::SetLocalDepth(uint32_t bucket_idx, uint8_t local_depth) {
  local_depths_[bucket_idx] = local_depth;
}

/**
 * Increment the local depth of the bucket at bucket_idx
 * @param bucket_idx bucket index to increment
 */
void ExtendibleHTableDirectoryPage::IncrLocalDepth(uint32_t bucket_idx) {
  local_depths_[bucket_idx]++;
}

/**
 * Decrement the local depth of the bucket at bucket_idx
 * @param bucket_idx bucket index to decrement
 */
void ExtendibleHTableDirectoryPage::DecrLocalDepth(uint32_t bucket_idx) {
  local_depths_[bucket_idx]--;
}

/**
 * GetGlobalDepthMask - returns a mask of global_depth 1's and the rest 0's.
 */
auto ExtendibleHTableDirectoryPage::GetGlobalDepthMask() const -> uint32_t {
  return (1 << global_depth_) - 1;
}

/**
 * GetLocalDepthMask - same as global depth mask, except it uses the local depth.
 */
auto ExtendibleHTableDirectoryPage::GetLocalDepthMask(uint32_t bucket_idx) const -> uint32_t {
  return (1 << local_depths_[bucket_idx]) - 1;
}

}  // namespace bustub
