// 参考实现（8 题全解）——先自己写，卡住或写完之后再对照。
// 关键行都用 [关键] 标出来了，这些就是面试官真正在看的东西。
#include "hw.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace hw {

// ============================================================================
// 1. 线程安全 LRU
// ============================================================================
LruReplacer::LruReplacer(size_t num_frames) { (void)num_frames; }
LruReplacer::~LruReplacer() = default;

void LruReplacer::Pin(size_t frame_id) {
  std::scoped_lock lock(latch_);
  auto it = map_.find(frame_id);
  if (it != map_.end()) {
    // [关键] 被 pin 住的帧不可淘汰 ⇒ 从 LRU 链表摘掉（但 map 里也不留）
    lru_.erase(it->second);
    map_.erase(it);
  }
}

void LruReplacer::Unpin(size_t frame_id, bool evictable) {
  std::scoped_lock lock(latch_);
  if (!evictable) {
    return;  // 仍然被固定，不进可淘汰集合
  }
  if (map_.count(frame_id) != 0) {
    return;  // 已经在链表里，不要重复插入
  }
  // [关键] 新近使用 ⇒ 放到链表尾（MRU），前端才是淘汰候选
  lru_.push_back(frame_id);
  map_[frame_id] = std::prev(lru_.end());
}

void LruReplacer::Remove(size_t frame_id) {
  std::scoped_lock lock(latch_);
  auto it = map_.find(frame_id);
  if (it == map_.end()) {
    return;
  }
  lru_.erase(it->second);
  map_.erase(it);
}

auto LruReplacer::Evict() -> std::optional<size_t> {
  std::scoped_lock lock(latch_);
  if (lru_.empty()) {
    return std::nullopt;
  }
  size_t victim = lru_.front();  // [关键] 前端 = 最久未使用
  lru_.pop_front();
  map_.erase(victim);
  return victim;
}

auto LruReplacer::Size() const -> size_t {
  std::scoped_lock lock(latch_);
  return map_.size();
}

// ============================================================================
// 2. 位图
// ============================================================================
Bitmap::Bitmap(size_t n) : n_(n), words_((n + 63) / 64, 0) {}
Bitmap::~Bitmap() = default;

void Bitmap::Set(size_t i) {
  if (i >= n_) {
    return;
  }
  words_[i >> 6] |= (uint64_t{1} << (i & 63));  // [关键] 移位量必须 < 64
}

void Bitmap::Clear(size_t i) {
  if (i >= n_) {
    return;
  }
  words_[i >> 6] &= ~(uint64_t{1} << (i & 63));
}

auto Bitmap::Test(size_t i) const -> bool {
  if (i >= n_) {
    return false;
  }
  return (words_[i >> 6] & (uint64_t{1} << (i & 63))) != 0;
}

auto Bitmap::Count() const -> size_t {
  size_t total = 0;
  for (uint64_t w : words_) {
    total += static_cast<size_t>(__builtin_popcountll(w));  // [关键] popcount，不是逐位扫
  }
  return total;
}

auto Bitmap::NextClear(size_t from) const -> std::optional<size_t> {
  for (size_t i = from; i < n_; ++i) {
    if (!Test(i)) {
      return i;
    }
  }
  return std::nullopt;
}

// ============================================================================
// 3. HyperLogLog
// ============================================================================
HllSketch::HllSketch(int n_bits) : n_bits_(n_bits), buckets_(static_cast<size_t>(1) << n_bits, 0) {}
HllSketch::~HllSketch() = default;

void HllSketch::Add(uint64_t hashed) {
  const size_t m = buckets_.size();
  // [关键] 高 n_bits 位选桶（如果哈希只有 32 位有效位，这里就会全部落到 0 号桶）
  size_t idx = static_cast<size_t>(hashed >> (64 - n_bits_));
  idx = idx % m;
  // [关键·最容易写错的一步] 剩下 64-n_bits 位里，第一个 1 出现在第几位 ⇒ rho = 前导零个数 + 1
  //   注意：这里**不能**再减去 n_bits_（左移补进来的零不会被 clz 算进去，
  //        因为左移后原来的低位已经跑到最高位了）。我第一次就是多减了一次，
  //        结果 rho 变成 0 再转成 uint8_t 回绕成 255，估计值直接爆到 1e74。
  uint64_t rest = hashed << n_bits_;
  const int max_rho = 64 - n_bits_ + 1;
  int rho = max_rho;
  if (rest != 0) {
    rho = __builtin_clzll(rest) + 1;
  }
  rho = std::min(rho, max_rho);
  if (static_cast<uint8_t>(rho) > buckets_[idx]) {
    buckets_[idx] = static_cast<uint8_t>(rho);
  }
}

auto HllSketch::Estimate() const -> double {
  const double m = static_cast<double>(buckets_.size());
  double sum = 0.0;
  for (uint8_t v : buckets_) {
    sum += std::pow(2.0, -static_cast<double>(v));
  }
  if (sum == 0.0) {
    return 0.0;
  }
  constexpr double kAlpha = 0.79402;  // 课程用的常数
  return kAlpha * m * m / sum;
}

// ============================================================================
// 4. RAII 页守卫
// ============================================================================
PageGuardLite::PageGuardLite(FrameSim *frame) : frame_(frame), valid_(frame != nullptr) {
  if (frame_ == nullptr) {
    return;
  }
  frame_->pin_count.fetch_add(1);   // [关键] 构造即 pin
  frame_->evictable = false;
  frame_->latch.lock_shared();      // [关键] 取页闩（这里是共享读锁）
}

PageGuardLite::~PageGuardLite() { Drop(); }  // [关键] 析构兜底，且不抛异常

PageGuardLite::PageGuardLite(PageGuardLite &&that) noexcept : frame_(that.frame_), valid_(that.valid_) {
  that.frame_ = nullptr;  // [关键] 源对象必须失效，否则 double-unpin
  that.valid_ = false;
}

auto PageGuardLite::operator=(PageGuardLite &&that) noexcept -> PageGuardLite & {
  if (this == &that) {
    return *this;
  }
  Drop();  // [关键] 先释放自己持有的资源
  frame_ = that.frame_;
  valid_ = that.valid_;
  that.frame_ = nullptr;
  that.valid_ = false;
  return *this;
}

void PageGuardLite::Drop() {
  if (!valid_) {
    return;  // [关键] 幂等
  }
  frame_->latch.unlock_shared();
  if (frame_->pin_count.fetch_sub(1) == 1) {
    frame_->evictable = true;  // 最后一个 pin 走了，恢复可淘汰
  }
  frame_ = nullptr;
  valid_ = false;
}

auto PageGuardLite::IsValid() const -> bool { return valid_; }

// ============================================================================
// 5. 有界阻塞队列
// ============================================================================
BlockingQueueInt::BlockingQueueInt(size_t cap) : cap_(cap) {}
BlockingQueueInt::~BlockingQueueInt() = default;

void BlockingQueueInt::Put(int v) {
  std::unique_lock<std::mutex> lock(m_);
  // [关键] 条件变量必须配谓词：虚假唤醒 + 条件被别人改掉
  not_full_.wait(lock, [&] { return closed_ || q_.size() < cap_; });
  if (closed_) {
    return;  // 关闭后不再接受新数据，也绝不把调用者卡死
  }
  q_.push_back(v);
  lock.unlock();  // [关键] 尽量在锁外 notify
  not_empty_.notify_one();
}

auto BlockingQueueInt::Take() -> std::optional<int> {
  std::unique_lock<std::mutex> lock(m_);
  not_empty_.wait(lock, [&] { return closed_ || !q_.empty(); });
  if (q_.empty()) {
    return std::nullopt;  // 已关闭且空
  }
  int v = q_.front();
  q_.pop_front();
  lock.unlock();
  not_full_.notify_one();
  return v;
}

void BlockingQueueInt::Close() {
  {
    std::scoped_lock lock(m_);
    closed_ = true;
  }
  not_empty_.notify_all();  // [关键] 两种等待者都要唤醒
  not_full_.notify_all();
}

auto BlockingQueueInt::Size() const -> size_t {
  std::scoped_lock lock(m_);
  return q_.size();
}

// ============================================================================
// 6. 可扩展哈希
// ============================================================================
auto ExtendibleHash::Hash(int64_t key) -> uint64_t {
  uint64_t h = static_cast<uint64_t>(key) * 0x9E3779B97F4A7C15ULL;  // [关键] 乘法打散，别用线性哈希
  h ^= h >> 29;
  h *= 0xBF58476D1CE4E5B9ULL;
  h ^= h >> 32;
  return h;
}

ExtendibleHash::ExtendibleHash(size_t bucket_capacity) : capacity_(bucket_capacity), global_depth_(0) {
  auto b = std::make_shared<Bucket>();
  b->local_depth = 0;
  dir_.push_back(b);
}

ExtendibleHash::~ExtendibleHash() = default;

auto ExtendibleHash::GlobalDepth() const -> size_t { return global_depth_; }

void ExtendibleHash::Split(size_t dir_index) {
  auto old_bucket = dir_[dir_index];
  // [关键] 桶的位数用满了才翻倍目录
  if (old_bucket->local_depth == global_depth_) {
    const size_t old_size = dir_.size();
    dir_.resize(old_size * 2);
    for (size_t i = 0; i < old_size; ++i) {
      dir_[i + old_size] = dir_[i];
    }
    ++global_depth_;
  }
  const size_t new_ld = old_bucket->local_depth + 1;
  auto new_bucket = std::make_shared<Bucket>();
  new_bucket->local_depth = new_ld;
  old_bucket->local_depth = new_ld;

  // 按第 (new_ld - 1) 位把元素分到两个桶
  std::vector<std::pair<int64_t, int>> keep;
  for (const auto &kv : old_bucket->items) {
    if (((Hash(kv.first) >> (new_ld - 1)) & 1U) == 0) {
      keep.push_back(kv);
    } else {
      new_bucket->items.push_back(kv);
    }
  }
  old_bucket->items = std::move(keep);

  // 指向旧桶、且第 (new_ld-1) 位为 1 的目录项改指新桶
  for (size_t i = 0; i < dir_.size(); ++i) {
    if (dir_[i] == old_bucket && (((i >> (new_ld - 1)) & 1U) != 0)) {
      dir_[i] = new_bucket;
    }
  }
}

void ExtendibleHash::Insert(int64_t key, int value) {
  while (true) {
    const size_t mask = dir_.size() - 1;  // 目录大小是 2^gd
    size_t idx = static_cast<size_t>(Hash(key)) & mask;
    auto bucket = dir_[idx];
    bool replaced = false;
    for (auto &kv : bucket->items) {
      if (kv.first == key) {
        kv.second = value;  // 覆盖同一个键
        replaced = true;
        break;
      }
    }
    if (replaced) {
      return;
    }
    if (bucket->items.size() < capacity_) {
      bucket->items.emplace_back(key, value);
      return;
    }
    Split(idx);  // 桶满了 ⇒ 分裂，然后重试
  }
}

auto ExtendibleHash::Get(int64_t key) -> std::optional<int> {
  const size_t mask = dir_.size() - 1;
  size_t idx = static_cast<size_t>(Hash(key)) & mask;
  for (const auto &kv : dir_[idx]->items) {
    if (kv.first == key) {
      return kv.second;
    }
  }
  return std::nullopt;
}

// ============================================================================
// 7. 叶页 + 墓碑惰性删除
// ============================================================================
LeafPageLite::LeafPageLite(size_t capacity) : capacity_(capacity) {}
LeafPageLite::~LeafPageLite() = default;

auto LeafPageLite::Lookup(int64_t key) -> bool {
  for (size_t i = 0; i < keys_.size(); ++i) {
    if (tombstones_[i] == 0 && keys_[i] == key) {
      return true;
    }
  }
  return false;
}

auto LeafPageLite::Insert(int64_t key) -> bool {
  // [关键·这就是本项目那个并发缺陷的代码现场]
  // 顺序不能反：必须先确认"没有同键的活槽位"，再去复用墓碑槽位。
  // 反过来的话，删除 A 之后插入 A，会变成两个活槽位（或覆盖别人的槽位）。
  if (Lookup(key)) {
    return false;  // 键已存在（活槽位）
  }
  for (size_t i = 0; i < keys_.size(); ++i) {
    if (tombstones_[i] != 0) {  // 复用墓碑槽位
      keys_[i] = key;
      tombstones_[i] = 0;
      return true;
    }
  }
  if (keys_.size() >= capacity_) {
    return false;  // 页满
  }
  keys_.push_back(key);
  tombstones_.push_back(0);
  return true;
}

auto LeafPageLite::Delete(int64_t key) -> bool {
  for (size_t i = 0; i < keys_.size(); ++i) {
    if (tombstones_[i] == 0 && keys_[i] == key) {
      tombstones_[i] = 1;  // [关键] 只打墓碑，不真删（否则会移动其他槽位）
      return true;
    }
  }
  return false;
}

auto LeafPageLite::LiveCount() const -> size_t {
  size_t n = 0;
  for (char t : tombstones_) {
    if (t == 0) {
      ++n;
    }
  }
  return n;
}

auto LeafPageLite::DistinctLiveKeys() const -> size_t {
  std::set<int64_t> keys;
  for (size_t i = 0; i < keys_.size(); ++i) {
    if (tombstones_[i] == 0) {
      keys.insert(keys_[i]);
    }
  }
  return keys.size();
}

// ============================================================================
// 8. MVCC 可见性 + undo 重建
// ============================================================================
auto MvccVisible(int64_t ts, int64_t read_ts, int64_t txn_id) -> bool {
  // [关键] 自己事务的临时戳可见（临时戳 = txn_id，很大）；否则要求 ts <= 快照
  return ts == txn_id || ts <= read_ts;
}

auto ReadVisibleRow(const LatestRow &latest, const std::vector<UndoLogEntry> &undo_logs, int64_t read_ts,
                    int64_t txn_id) -> std::optional<std::vector<int64_t>> {
  std::vector<int64_t> values = latest.values;
  int64_t ts = latest.meta.ts;
  bool is_deleted = latest.meta.is_deleted;
  int32_t idx = latest.undo_head;

  while (!MvccVisible(ts, read_ts, txn_id)) {
    if (idx < 0) {
      return std::nullopt;  // [关键] 链走到头仍不可见 ⇒ 该行对快照不存在
    }
    const auto &log = undo_logs[static_cast<size_t>(idx)];
    for (const auto &patch : log.cols) {
      values[patch.first] = patch.second;  // [关键] 增量回滚：只改被覆盖的列
    }
    ts = log.ts;
    is_deleted = log.is_deleted;
    idx = log.prev;
  }
  if (is_deleted) {
    return std::nullopt;  // 可见版本是"已删除"
  }
  return values;
}

}  // namespace hw
