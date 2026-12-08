// 参考实现的头文件（含数据成员选型）
//
// ⚠ 建议先自己写 src/ 下的版本，卡住或者写完之后再来看这里。
//    用法：pwsh -File build-and-run.ps1 -UseReference
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hw {

// 1. LRU：list（顺序）+ unordered_map（O(1) 定位）。list 上的迭代器在增删其他元素时稳定。
class LruReplacer {
 public:
  explicit LruReplacer(size_t num_frames);
  ~LruReplacer();
  void Pin(size_t frame_id);
  void Unpin(size_t frame_id, bool evictable = true);
  void Remove(size_t frame_id);
  auto Evict() -> std::optional<size_t>;
  auto Size() const -> size_t;

 private:
  mutable std::mutex latch_;
  std::list<size_t> lru_;                                            // 前端 = 最久未使用
  std::unordered_map<size_t, std::list<size_t>::iterator> map_;      // 只装"可淘汰"的帧
};

// 2. 位图：64 位一段，Count 用 popcount
class Bitmap {
 public:
  explicit Bitmap(size_t n);
  ~Bitmap();
  void Set(size_t i);
  void Clear(size_t i);
  auto Test(size_t i) const -> bool;
  auto Count() const -> size_t;
  auto NextClear(size_t from) const -> std::optional<size_t>;

 private:
  size_t n_{0};
  std::vector<uint64_t> words_;
};

// 3. HLL：桶里存"前导零个数 + 1"
class HllSketch {
 public:
  explicit HllSketch(int n_bits = 10);
  ~HllSketch();
  void Add(uint64_t hashed);
  auto Estimate() const -> double;

 private:
  int n_bits_;
  std::vector<uint8_t> buckets_;
};

// 4. RAII 守卫：持有帧指针 + 有效性标记
struct FrameSim {
  std::atomic<size_t> pin_count{0};
  std::shared_mutex latch;
  bool evictable{true};
};

class PageGuardLite {
 public:
  explicit PageGuardLite(FrameSim *frame);
  ~PageGuardLite();
  PageGuardLite(const PageGuardLite &) = delete;
  auto operator=(const PageGuardLite &) -> PageGuardLite & = delete;
  PageGuardLite(PageGuardLite &&that) noexcept;
  auto operator=(PageGuardLite &&that) noexcept -> PageGuardLite &;
  void Drop();
  auto IsValid() const -> bool;

 private:
  FrameSim *frame_{nullptr};
  bool valid_{false};
};

// 5. 有界阻塞队列：两个条件变量 + 关闭标记
class BlockingQueueInt {
 public:
  explicit BlockingQueueInt(size_t cap);
  ~BlockingQueueInt();
  void Put(int v);
  auto Take() -> std::optional<int>;
  void Close();
  auto Size() const -> size_t;

 private:
  mutable std::mutex m_;
  std::condition_variable not_full_;
  std::condition_variable not_empty_;
  std::deque<int> q_;
  size_t cap_;
  bool closed_{false};
};

// 6. 可扩展哈希：目录数组 + 桶（桶自己记 local_depth）
class ExtendibleHash {
 public:
  explicit ExtendibleHash(size_t bucket_capacity);
  ~ExtendibleHash();
  void Insert(int64_t key, int value);
  auto Get(int64_t key) -> std::optional<int>;
  auto GlobalDepth() const -> size_t;

 private:
  struct Bucket {
    size_t local_depth{0};
    std::vector<std::pair<int64_t, int>> items;
  };
  static auto Hash(int64_t key) -> uint64_t;
  void Split(size_t dir_index);

  size_t capacity_;
  size_t global_depth_{0};
  std::vector<std::shared_ptr<Bucket>> dir_;
};

// 7. 叶页 + 墓碑：keys_ 与 tombstones_ 平行数组
class LeafPageLite {
 public:
  explicit LeafPageLite(size_t capacity);
  ~LeafPageLite();
  auto Insert(int64_t key) -> bool;
  auto Delete(int64_t key) -> bool;
  auto Lookup(int64_t key) -> bool;
  auto LiveCount() const -> size_t;
  auto DistinctLiveKeys() const -> size_t;

 private:
  size_t capacity_;
  std::vector<int64_t> keys_;
  std::vector<char> tombstones_;  // 1 = 墓碑（已删除但槽位保留）
};

// 8. MVCC
struct TupleMetaLite {
  int64_t ts{0};
  bool is_deleted{false};
};

struct UndoLogEntry {
  int64_t ts{0};
  bool is_deleted{false};
  std::vector<std::pair<size_t, int64_t>> cols;
  int32_t prev{-1};
};

struct LatestRow {
  TupleMetaLite meta;
  std::vector<int64_t> values;
  int32_t undo_head{-1};
};

auto MvccVisible(int64_t ts, int64_t read_ts, int64_t txn_id) -> bool;
auto ReadVisibleRow(const LatestRow &latest, const std::vector<UndoLogEntry> &undo_logs, int64_t read_ts,
                    int64_t txn_id) -> std::optional<std::vector<int64_t>>;

}  // namespace hw
