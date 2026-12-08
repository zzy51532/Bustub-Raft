//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// hash_table_directory_page.cpp
//
// Identification: src/storage/page/hash_table_directory_page.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "storage/page/hash_table_directory_page.h"
#include <algorithm>
#include <unordered_map>
#include "common/logger.h"

namespace bustub {

/**
 * @return the page ID of this page
 */
auto HashTableDirectoryPage::GetPageId() const -> page_id_t { return page_id_; }

/**
 * Sets the page ID of this page
 *
 * @param page_id the page id to which to set the page_id_ field
 */
void HashTableDirectoryPage::SetPageId(bustub::page_id_t page_id) { page_id_ = page_id; }

/**
 * @return the lsn of this page
 */
auto HashTableDirectoryPage::GetLSN() const -> lsn_t { return lsn_; }

/**
 * Sets the LSN of this page
 *
 * @param lsn the log sequence number to which to set the lsn field
 */
void HashTableDirectoryPage::SetLSN(lsn_t lsn) { lsn_ = lsn; }

/**
 * Get the global depth of the hash table directory
 *
 * @return the global depth of the directory
 */
auto HashTableDirectoryPage::GetGlobalDepth() -> uint32_t { return global_depth_; }

/**
 * GetGlobalDepthMask - returns a mask of global_depth 1's and the rest 0's.
 */
auto HashTableDirectoryPage::GetGlobalDepthMask() -> uint32_t { return (1 << global_depth_) - 1; }

/**
 * Increment the global depth of the directory
 */
void HashTableDirectoryPage::IncrGlobalDepth() {
  for (uint32_t i = 0; i < static_cast<uint32_t>(0x1 << global_depth_); i++) {
    bucket_page_ids_[static_cast<uint32_t>(0x1 << global_depth_) + i] = bucket_page_ids_[i];
    local_depths_[static_cast<uint32_t>(0x1 << global_depth_) + i] = local_depths_[i];
  }
  global_depth_++;
}

/**
 * Decrement the global depth of the directory
 */
void HashTableDirectoryPage::DecrGlobalDepth() {
  assert(global_depth_ > 0 && "cannot decrease global depth below 0");
  global_depth_--;
}

/**
 * Lookup a bucket page using a directory index
 *
 * @param bucket_idx the index in the directory to lookup
 * @return bucket page_id corresponding to bucket_idx
 */
auto HashTableDirectoryPage::GetBucketPageId(uint32_t bucket_idx) -> page_id_t {
  return bucket_page_ids_[bucket_idx];
}

/**
 * Updates the directory index using a bucket index and page_id
 *
 * @param bucket_idx directory index at which to insert page_id
 * @param bucket_page_id page_id to insert
 */
void HashTableDirectoryPage::SetBucketPageId(uint32_t bucket_idx, page_id_t bucket_page_id) {
  bucket_page_ids_[bucket_idx] = bucket_page_id;
}

/**
 * @return the current directory size
 */
auto HashTableDirectoryPage::Size() -> uint32_t { return static_cast<uint32_t>(0x1 << global_depth_); }

/**
 * @return true if the directory can be shrunk
 */
auto HashTableDirectoryPage::CanShrink() -> bool {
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
 * Gets the local depth of the bucket at bucket_idx
 *
 * @param bucket_idx the bucket index to lookup
 * @return the local depth of the bucket at bucket_idx
 */
auto HashTableDirectoryPage::GetLocalDepth(uint32_t bucket_idx) -> uint32_t {
  return local_depths_[bucket_idx];
}

/**
 * Set the local depth of the bucket at bucket_idx to local_depth
 *
 * @param bucket_idx bucket index to update
 * @param local_depth new local depth
 */
void HashTableDirectoryPage::SetLocalDepth(uint32_t bucket_idx, uint8_t local_depth) {
  local_depths_[bucket_idx] = local_depth;
}

/**
 * Increment the local depth of the bucket at bucket_idx
 * @param bucket_idx bucket index to increment
 */
void HashTableDirectoryPage::IncrLocalDepth(uint32_t bucket_idx) { local_depths_[bucket_idx]++; }

/**
 * Decrement the local depth of the bucket at bucket_idx
 * @param bucket_idx bucket index to decrement
 */
void HashTableDirectoryPage::DecrLocalDepth(uint32_t bucket_idx) { local_depths_[bucket_idx]--; }

/**
 * Gets the high bit corresponding to the bucket's local depth.
 *
 * @param bucket_idx bucket index to lookup
 * @return the high bit corresponding to the bucket's local depth
 */
auto HashTableDirectoryPage::GetLocalHighBit(uint32_t bucket_idx) -> uint32_t {
  return 1 << (local_depths_[bucket_idx] - 1);
}

/**
 * GetLocalDepthMask - same as global depth mask, except it uses the local depth.
 */
auto HashTableDirectoryPage::GetLocalDepthMask(uint32_t bucket_idx) -> uint32_t {
  return (1 << local_depths_[bucket_idx]) - 1;
}

/**
 * Gets the split image of an index
 *
 * @param bucket_idx the directory index for which to find the split image
 * @return the directory index of the split image
 **/
auto HashTableDirectoryPage::GetSplitImageIndex(uint32_t bucket_idx) -> uint32_t {
  return bucket_idx ^ GetLocalHighBit(bucket_idx);
}

/**
 * VerifyIntegrity - Use this for debugging but **DO NOT CHANGE**
 */
void HashTableDirectoryPage::VerifyIntegrity() {
  //  build maps of {bucket_page_id : pointer_count} and {bucket_page_id : local_depth}
  std::unordered_map<page_id_t, uint32_t> page_id_to_count = std::unordered_map<page_id_t, uint32_t>();
  std::unordered_map<page_id_t, uint32_t> page_id_to_ld = std::unordered_map<page_id_t, uint32_t>();

  //  verify for each bucket_page_id, pointer
  for (uint32_t curr_idx = 0; curr_idx < Size(); curr_idx++) {
    page_id_t curr_page_id = bucket_page_ids_[curr_idx];
    uint32_t curr_ld = local_depths_[curr_idx];
    assert(curr_ld <= global_depth_);

    ++page_id_to_count[curr_page_id];

    if (page_id_to_ld.count(curr_page_id) > 0 && curr_ld != page_id_to_ld[curr_page_id]) {
      uint32_t old_ld = page_id_to_ld[curr_page_id];
      LOG_WARN("Verify Integrity: curr_local_depth: %u, old_local_depth %u, for page_id: %u", curr_ld, old_ld,
               curr_page_id);
      PrintDirectory();
      assert(curr_ld == page_id_to_ld[curr_page_id]);
    } else {
      page_id_to_ld[curr_page_id] = curr_ld;
    }
  }

  auto it = page_id_to_count.begin();

  while (it != page_id_to_count.end()) {
    page_id_t curr_page_id = it->first;
    uint32_t curr_count = it->second;
    uint32_t curr_ld = page_id_to_ld[curr_page_id];
    uint32_t required_count = 0x1 << (global_depth_ - curr_ld);

    if (curr_count != required_count) {
      LOG_WARN("Verify Integrity: curr_count: %u, required_count %u, for page_id: %u", curr_count, required_count,
               curr_page_id);
      PrintDirectory();
      assert(curr_count == required_count);
    }
    it++;
  }
}

/**
 * Prints the current directory
 */
void HashTableDirectoryPage::PrintDirectory() {
  LOG_DEBUG("======== DIRECTORY (global_depth_: %u) ========", global_depth_);
  LOG_DEBUG("| bucket_idx | page_id | local_depth |");
  for (uint32_t idx = 0; idx < static_cast<uint32_t>(0x1 << global_depth_); idx++) {
    LOG_DEBUG("|      %u     |     %u     |     %u     |", idx, bucket_page_ids_[idx], local_depths_[idx]);
  }
  LOG_DEBUG("================ END DIRECTORY ================");
}

}  // namespace bustub
