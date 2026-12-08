// BusTub 手写题练习骨架 —— 待实现的实现文件
//
// 练习方式（强烈建议按这个顺序）：
//   1. 先不看任何参考，用 10 分钟写出伪代码注释（写在函数体里）
//   2. 再补成能编译的代码
//   3. 跑 build-and-run.ps1，让测试告诉你哪里错
//   4. 卡住了再看对应实现：注释里给了文件路径与行号
//
// 每个函数的面试时间预算：★ = 5 分钟   ★★ = 15 分钟   ★★★ = 30 分钟
#include "hw.h"

#include <algorithm>
#include <stdexcept>

namespace hw {

// 一个统一的"还没实现"异常，让测试能明确报出"TODO 未完成"
[[noreturn]] static void Todo(const char *who) { throw std::logic_error(std::string("TODO: ") + who); }

// ============================================================================
// 1. ★★ 线程安全 LRU 替换器   参考：src/buffer/lru_replacer.cpp（约 60 行）
// ============================================================================
LruReplacer::LruReplacer(size_t num_frames) { Todo("LruReplacer::LruReplacer"); }
LruReplacer::~LruReplacer() = default;

void LruReplacer::Pin(size_t frame_id) { Todo("LruReplacer::Pin"); }
void LruReplacer::Unpin(size_t frame_id, bool evictable) { Todo("LruReplacer::Unpin"); }
void LruReplacer::Remove(size_t frame_id) { Todo("LruReplacer::Remove"); }
auto LruReplacer::Evict() -> std::optional<size_t> { Todo("LruReplacer::Evict"); }
auto LruReplacer::Size() const -> size_t { Todo("LruReplacer::Size"); }

// ============================================================================
// 2. ★ 位图                     参考：hash_table_bucket_page.h:73 的 occupied_ 数组
// ============================================================================
Bitmap::Bitmap(size_t n) { Todo("Bitmap::Bitmap"); }
Bitmap::~Bitmap() = default;

void Bitmap::Set(size_t i) { Todo("Bitmap::Set"); }
void Bitmap::Clear(size_t i) { Todo("Bitmap::Clear"); }
auto Bitmap::Test(size_t i) const -> bool { Todo("Bitmap::Test"); }
auto Bitmap::Count() const -> size_t { Todo("Bitmap::Count"); }
auto Bitmap::NextClear(size_t from) const -> std::optional<size_t> { Todo("Bitmap::NextClear"); }

// ============================================================================
// 3. ★★ HyperLogLog             参考：src/primer/hyperloglog.cpp:40-80
// ============================================================================
HllSketch::HllSketch(int n_bits) { Todo("HllSketch::HllSketch"); }
HllSketch::~HllSketch() = default;

void HllSketch::Add(uint64_t hashed) { Todo("HllSketch::Add"); }
auto HllSketch::Estimate() const -> double { Todo("HllSketch::Estimate"); }

// ============================================================================
// 4. ★★ RAII 页守卫             参考：src/storage/page/page_guard.cpp:35-183
//    注意：析构函数与移动操作是 noexcept 的，里面不能抛异常（抛了就 std::terminate），
//          所以这三个桩先留空——你实现它们的时候也要保证"不抛"。
// ============================================================================
PageGuardLite::PageGuardLite(FrameSim *frame) { Todo("PageGuardLite::PageGuardLite"); }
PageGuardLite::~PageGuardLite() { /* TODO: 等价于 Drop()，但不能抛异常 */ }
PageGuardLite::PageGuardLite(PageGuardLite &&that) noexcept { (void)that; /* TODO */ }
auto PageGuardLite::operator=(PageGuardLite &&that) noexcept -> PageGuardLite & {
  (void)that;
  return *this; /* TODO */
}
void PageGuardLite::Drop() { Todo("PageGuardLite::Drop"); }
auto PageGuardLite::IsValid() const -> bool { Todo("PageGuardLite::IsValid"); }

// ============================================================================
// 5. ★★ 有界阻塞队列           参考：src/include/common/channel.h（约 40 行）
// ============================================================================
BlockingQueueInt::BlockingQueueInt(size_t cap) { Todo("BlockingQueueInt::BlockingQueueInt"); }
BlockingQueueInt::~BlockingQueueInt() = default;

void BlockingQueueInt::Put(int v) { Todo("BlockingQueueInt::Put"); }
auto BlockingQueueInt::Take() -> std::optional<int> { Todo("BlockingQueueInt::Take"); }
void BlockingQueueInt::Close() { Todo("BlockingQueueInt::Close"); }
auto BlockingQueueInt::Size() const -> size_t { Todo("BlockingQueueInt::Size"); }

// ============================================================================
// 6. ★★★ 可扩展哈希            参考：src/include/storage/page/extendible_htable_directory_page.h
// ============================================================================
ExtendibleHash::ExtendibleHash(size_t bucket_capacity) { Todo("ExtendibleHash::ExtendibleHash"); }
ExtendibleHash::~ExtendibleHash() = default;

void ExtendibleHash::Insert(int64_t key, int value) { Todo("ExtendibleHash::Insert"); }
auto ExtendibleHash::Get(int64_t key) -> std::optional<int> { Todo("ExtendibleHash::Get"); }
auto ExtendibleHash::GlobalDepth() const -> size_t { Todo("ExtendibleHash::GlobalDepth"); }

// ============================================================================
// 7. ★★★ 叶页 + 墓碑惰性删除   参考：b_plus_tree_leaf_page.cpp 的 Insert/Remove 分支
// ============================================================================
LeafPageLite::LeafPageLite(size_t capacity) { Todo("LeafPageLite::LeafPageLite"); }
LeafPageLite::~LeafPageLite() = default;

auto LeafPageLite::Insert(int64_t key) -> bool { Todo("LeafPageLite::Insert"); }
auto LeafPageLite::Delete(int64_t key) -> bool { Todo("LeafPageLite::Delete"); }
auto LeafPageLite::Lookup(int64_t key) -> bool { Todo("LeafPageLite::Lookup"); }
auto LeafPageLite::LiveCount() const -> size_t { Todo("LeafPageLite::LiveCount"); }
auto LeafPageLite::DistinctLiveKeys() const -> size_t { Todo("LeafPageLite::DistinctLiveKeys"); }

// ============================================================================
// 8. ★★ MVCC 可见性 + undo 重建 参考：update_executor / transaction_manager 的可见性判断
// ============================================================================
auto MvccVisible(int64_t ts, int64_t read_ts, int64_t txn_id) -> bool { Todo("MvccVisible"); }

auto ReadVisibleRow(const LatestRow &latest, const std::vector<UndoLogEntry> &undo_logs, int64_t read_ts,
                    int64_t txn_id) -> std::optional<std::vector<int64_t>> {
  Todo("ReadVisibleRow");
}

}  // namespace hw
