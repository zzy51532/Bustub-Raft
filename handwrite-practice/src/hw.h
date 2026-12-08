// BusTub 手写题练习骨架 —— 接口声明
//
// 用法：把 hw.cpp 里每个 `throw std::logic_error("TODO")` 换成你的实现；
//       需要私有成员时，直接在下面每个类的 `private:` 区里加。
//       改完跑 `pwsh -File build-and-run.ps1`，测试会告诉你哪里不对。
//
// 规矩（也是面试规矩）：先写注释版伪代码 → 再写代码 → 最后自己加断言。
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace hw {

// ============================================================================
// 1. 线程安全 LRU 替换器（对应 src/buffer/lru_replacer.cpp）
//    面试问法："写一个线程安全的 LRU 缓存/替换器，Get/Put/Evict 都 O(1)。"
//    关键：std::list + unordered_map<Key, list::iterator>；迭代器在 list 上稳定。
// ============================================================================
class LruReplacer {
 public:
  explicit LruReplacer(size_t num_frames);
  ~LruReplacer();

  // 命中：把 frame_id 移到 MRU 端
  void Pin(size_t frame_id);
  // 取消固定；evictable=true 时进入可淘汰集合
  void Unpin(size_t frame_id, bool evictable = true);
  // 从替换器里彻底移除
  void Remove(size_t frame_id);
  // 淘汰一个可淘汰的帧（LRU 端）；没有则返回 nullopt
  auto Evict() -> std::optional<size_t>;
  // 当前可淘汰的帧数
  auto Size() const -> size_t;

 private:
  // TODO: 你的成员变量 + 一把锁
};

// ============================================================================
// 2. 位图（对应页里的 occupied_/readable_，hash_table_bucket_page.h:73）
//    面试问法："实现一个位图，set/clear/test/count，count 要 O(1) 均摊?"
//    注意：移位量必须 < 64；Count 用 popcount 而不是逐位扫。
// ============================================================================
class Bitmap {
 public:
  explicit Bitmap(size_t n);
  ~Bitmap();

  void Set(size_t i);
  void Clear(size_t i);
  auto Test(size_t i) const -> bool;
  // 置位的个数
  auto Count() const -> size_t;
  // 从 from 开始第一个为 0 的下标；没有则 nullopt
  auto NextClear(size_t from) const -> std::optional<size_t>;

 private:
  // TODO
};

// ============================================================================
// 3. HyperLogLog（对应 src/primer/hyperloglog.cpp）
//    面试问法："讲一下 HLL 并写出来。"——只要求 Add / Estimate 两个函数。
//    输入已经是 64 位哈希（哈希函数不用你写）。
// ============================================================================
class HllSketch {
 public:
  explicit HllSketch(int n_bits = 10);
  ~HllSketch();

  // 用哈希值的高 n_bits 位选桶，低位的"前导零个数 + 1"更新桶
  void Add(uint64_t hashed);
  // 经典 HLL 估计式（含 0.79402 这个修正常数）
  auto Estimate() const -> double;

 private:
  // TODO
};

// ============================================================================
// 4. RAII 页守卫（对应 src/include/storage/page/page_guard.h）
//    面试问法："写一个 RAII 守卫：构造获取资源、析构释放、禁拷贝、可移动、支持提前释放。"
//    关键：Drop() 幂等；移动后源对象失效；移动构造 noexcept。
// ============================================================================
struct FrameSim {
  std::atomic<size_t> pin_count{0};
  std::shared_mutex latch;
  bool evictable{true};
};

class PageGuardLite {
 public:
  // 构造：pin +1、置 evictable=false、取共享锁
  explicit PageGuardLite(FrameSim *frame);
  // 析构：等价于 Drop()
  ~PageGuardLite();

  PageGuardLite(const PageGuardLite &) = delete;
  auto operator=(const PageGuardLite &) -> PageGuardLite & = delete;
  PageGuardLite(PageGuardLite &&that) noexcept;
  auto operator=(PageGuardLite &&that) noexcept -> PageGuardLite &;

  // 幂等：重复调用、或对无效守卫调用都必须安全
  void Drop();
  auto IsValid() const -> bool;

 private:
  // TODO
};

// ============================================================================
// 5. 有界阻塞队列（对应 src/include/common/channel.h + DiskScheduler）
//    面试问法："生产者-消费者队列，满时阻塞、空时阻塞、能关闭并唤醒所有等待者。"
//    关键：条件变量必须配谓词；Close 后 Take 返回 nullopt 而不是永久阻塞。
// ============================================================================
class BlockingQueueInt {
 public:
  explicit BlockingQueueInt(size_t cap);
  ~BlockingQueueInt();

  void Put(int v);                       // 队满则阻塞，直到有空位或已关闭
  auto Take() -> std::optional<int>;     // 队空则阻塞；已关闭且空则 nullopt
  void Close();                          // 唤醒所有等待者
  auto Size() const -> size_t;

 private:
  // TODO
};

// ============================================================================
// 6. 可扩展哈希（对应 src/include/storage/page/extendible_htable_*）
//    面试问法："讲一下可扩展哈希，然后写 Insert 和 Get。"
//    关键：global_depth / local_depth；桶溢出时 ld<gd 只分裂桶，ld==gd 才翻倍目录。
// ============================================================================
class ExtendibleHash {
 public:
  explicit ExtendibleHash(size_t bucket_capacity);
  ~ExtendibleHash();

  void Insert(int64_t key, int value);
  auto Get(int64_t key) -> std::optional<int>;
  auto GlobalDepth() const -> size_t;

 private:
  // TODO
};

// ============================================================================
// 7. 叶页 + 墓碑惰性删除（对应 b_plus_tree_leaf_page.cpp 的墓碑复用分支）
//    面试问法："删除只打墓碑，插入时优先复用墓碑槽位——写出来。"
//    ⚠ 这道题就是本项目那个并发缺陷的代码现场：
//       复用墓碑槽位时必须确认"这个槽位对应的键已经被删掉了"，
//       否则同一个键会出现两个活槽位（测试里专门检查这一点）。
// ============================================================================
class LeafPageLite {
 public:
  explicit LeafPageLite(size_t capacity);
  ~LeafPageLite();

  auto Insert(int64_t key) -> bool;   // 键已存在（活槽位）则返回 false，不插入
  auto Delete(int64_t key) -> bool;   // 打墓碑；键不存在返回 false
  auto Lookup(int64_t key) -> bool;   // 只认活槽位
  auto LiveCount() const -> size_t;   // 活槽位数量（不含墓碑）
  auto DistinctLiveKeys() const -> size_t;  // 不同键的活槽位数量（应恒等于 LiveCount）

 private:
  // TODO
};

// ============================================================================
// 8. MVCC 可见性 + undo 重建（对应 transaction_manager 的可见性判断）
//    面试问法："给定当前行、undo 链和快照时间戳，返回可见的行内容。"
//    规则：自己事务的临时戳可见；ts <= read_ts 可见；否则沿 undo 链往前找。
//    ⚠ 临时戳是 txn_id（很大，>= 1<<62），不是提交时间戳。
// ============================================================================
struct TupleMetaLite {
  int64_t ts{0};
  bool is_deleted{false};
};

// 一条 undo：它"恢复出来"的那个版本的 ts、删除标记，以及被覆盖列的旧值
struct UndoLogEntry {
  int64_t ts{0};
  bool is_deleted{false};
  std::vector<std::pair<size_t, int64_t>> cols;  // (列下标, 旧值)
  int32_t prev{-1};                              // 更早的 undo 下标，-1 = 链到头
};

// 当前（最新）版本
struct LatestRow {
  TupleMetaLite meta;
  std::vector<int64_t> values;
  int32_t undo_head{-1};
};

auto MvccVisible(int64_t ts, int64_t read_ts, int64_t txn_id) -> bool;

// 返回对 read_ts 可见的那一版行内容；不可见或可见版本是删除 ⇒ nullopt
auto ReadVisibleRow(const LatestRow &latest, const std::vector<UndoLogEntry> &undo_logs, int64_t read_ts,
                    int64_t txn_id) -> std::optional<std::vector<int64_t>>;

}  // namespace hw
