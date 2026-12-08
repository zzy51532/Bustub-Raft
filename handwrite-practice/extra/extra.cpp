// 补充手写题的参考实现（6 道）——不依赖 hw.h，自成一体。
//
//   SpscRing         单生产者单消费者无锁环形队列（acquire/release + 缓存行填充）
//   UpdateIfMatch    用 CAS 做"检查并更新"（对应 UpdateTupleAndUndoLink）
//   Buffer           Rule of 5 + copy-and-swap（对应 Value）
//   MiniShared       简版 shared_ptr（控制块 + 原子引用计数）
//   TopKSmallest     堆求最小 K 个（n 大时退化成排序的判据）
//   ExternalMergeSort 外部归并排序（切 run → 排序 → K 路归并）
//
// 编译运行：pwsh -File run-extra.ps1
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <queue>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// ============================================================================
// 1. SPSC 无锁环形队列 —— N 必须是 2 的幂；牺牲一个槽位区分"满"和"空"
// ============================================================================
template <typename T, size_t N>
class SpscRing {
  static_assert((N & (N - 1)) == 0, "N 必须是 2 的幂（用位掩码取模）");

 public:
  auto TryPush(const T &v) -> bool {
    const size_t tail = tail_.load(std::memory_order_relaxed);  // 只有生产者写 tail_
    const size_t next = (tail + 1) & (N - 1);
    // [关键] 读 head_ 用 acquire：确保能看到消费者释放出来的槽位
    if (next == head_.load(std::memory_order_acquire)) {
      return false;  // 满
    }
    buf_[tail] = v;
    // [关键] 写 tail_ 用 release：先写数据，再发布索引
    tail_.store(next, std::memory_order_release);
    return true;
  }

  auto TryPop(T *out) -> bool {
    const size_t head = head_.load(std::memory_order_relaxed);  // 只有消费者写 head_
    if (head == tail_.load(std::memory_order_acquire)) {
      return false;  // 空
    }
    *out = buf_[head];
    head_.store((head + 1) & (N - 1), std::memory_order_release);
    return true;
  }

  auto Capacity() const -> size_t { return N - 1; }

 private:
  // [关键] 两个索引分到不同缓存行，避免伪共享（false sharing）
  alignas(64) std::atomic<size_t> head_{0};
  alignas(64) std::atomic<size_t> tail_{0};
  alignas(64) T buf_[N]{};
};

// ============================================================================
// 2. CAS 检查并更新 —— 对应项目里 UpdateTupleAndUndoLink 的 expected_ts 校验
// ============================================================================
struct VersionedCell {
  std::atomic<int64_t> ts{0};
  std::atomic<int64_t> payload{0};
};

// 只有当 ts 仍等于 expected_ts 时才更新（抢到"更新权"），否则失败让调用者重试
auto UpdateIfMatch(VersionedCell &cell, int64_t expected_ts, int64_t new_payload, int64_t new_ts) -> bool {
  int64_t expected = expected_ts;
  // [关键] compare_exchange 用默认的 seq_cst 就够；追求性能可以用 acq_rel
  if (!cell.ts.compare_exchange_strong(expected, new_ts)) {
    return false;  // 别人先改了 ⇒ 调用者应该重新读一遍再试
  }
  cell.payload.store(new_payload, std::memory_order_release);
  return true;
}

// ============================================================================
// 3. Rule of 5 + copy-and-swap —— 对应 Value（union + 裸指针那套）
// ============================================================================
class Buffer {
 public:
  explicit Buffer(size_t n) : size_(n), data_(n != 0 ? new char[n] : nullptr) {}
  Buffer() : Buffer(0) {}

  // 深拷贝
  Buffer(const Buffer &that) : size_(that.size_), data_(that.size_ != 0 ? new char[that.size_] : nullptr) {
    std::copy(that.data_, that.data_ + size_, data_);
  }
  // [关键] 移动必须 noexcept：否则 vector 扩容时会退化成拷贝
  Buffer(Buffer &&that) noexcept : size_(that.size_), data_(that.data_) {
    that.size_ = 0;
    that.data_ = nullptr;
  }
  // [关键] 传值 + swap = copy-and-swap：一次同时覆盖拷贝赋值与移动赋值，
  //        并且天然满足"强异常安全"（拷贝在进函数前完成）和自赋值安全
  auto operator=(Buffer that) -> Buffer & {
    Swap(that);
    return *this;
  }
  ~Buffer() { delete[] data_; }

  void Swap(Buffer &that) noexcept {
    std::swap(size_, that.size_);
    std::swap(data_, that.data_);
  }
  auto Size() const -> size_t { return size_; }
  auto Data() -> char * { return data_; }

 private:
  size_t size_{0};
  char *data_{nullptr};
};

// ============================================================================
// 4. 简版 shared_ptr —— 控制块 + 原子引用计数
// ============================================================================
template <typename T>
class MiniShared {
 public:
  explicit MiniShared(T *p) : cb_(new ControlBlock{p, 1}) {}
  MiniShared() = default;

  MiniShared(const MiniShared &that) : cb_(that.cb_) {
    if (cb_ != nullptr) {
      cb_->count.fetch_add(1, std::memory_order_relaxed);
    }
  }
  auto operator=(const MiniShared &that) -> MiniShared & {
    if (this != &that) {
      Release();  // [关键] 先放掉自己那份，再接管新的
      cb_ = that.cb_;
      if (cb_ != nullptr) {
        cb_->count.fetch_add(1, std::memory_order_relaxed);
      }
    }
    return *this;
  }
  MiniShared(MiniShared &&that) noexcept : cb_(that.cb_) { that.cb_ = nullptr; }
  ~MiniShared() { Release(); }

  auto operator*() const -> T & { return *cb_->ptr; }
  auto operator->() const -> T * { return cb_->ptr; }
  auto UseCount() const -> long { return cb_ != nullptr ? cb_->count.load() : 0; }
  explicit operator bool() const { return cb_ != nullptr; }

 private:
  struct ControlBlock {
    T *ptr;
    std::atomic<long> count;
  };

  void Release() {
    if (cb_ == nullptr) {
      return;
    }
    // [关键] fetch_sub 返回旧值：等于 1 说明我是最后一个持有者
    if (cb_->count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
      delete cb_->ptr;
      delete cb_;
    }
    cb_ = nullptr;
  }

  ControlBlock *cb_{nullptr};
};

template <typename T, typename... Args>
auto MakeMiniShared(Args &&...args) -> MiniShared<T> {
  return MiniShared<T>(new T(std::forward<Args>(args)...));
}

// ============================================================================
// 5. 堆求最小 K 个
// ============================================================================
auto TopKSmallest(const std::vector<int64_t> &v, size_t k) -> std::vector<int64_t> {
  if (k == 0) {
    return {};
  }
  // [关键] 求最小 K 个要用**大顶堆**（堆顶是当前 K 个里最大的），比它小就替换
  std::priority_queue<int64_t> heap;
  for (int64_t x : v) {
    if (heap.size() < k) {
      heap.push(x);
    } else if (x < heap.top()) {
      heap.pop();
      heap.push(x);
    }
  }
  std::vector<int64_t> out;
  out.reserve(heap.size());
  while (!heap.empty()) {
    out.push_back(heap.top());
    heap.pop();
  }
  std::reverse(out.begin(), out.end());
  return out;
}

// "n 很大时堆反而更慢"的判据：这里给一个简单的自适应切换阈值
auto TopKAdaptive(const std::vector<int64_t> &v, size_t k) -> std::vector<int64_t> {
  // 经验值：K 超过总量的一半时，直接排序更快（堆要频繁 sift，且缓存不友好）
  if (k * 2 > v.size()) {
    std::vector<int64_t> all = v;
    std::sort(all.begin(), all.end());
    all.resize(std::min(k, all.size()));
    return all;
  }
  return TopKSmallest(v, k);
}

// ============================================================================
// 6. 外部归并排序（内存版模拟：run 用 vector 代替落盘的 IntermediateResultPage）
// ============================================================================
auto ExternalMergeSort(const std::vector<int64_t> &input, size_t run_limit) -> std::vector<int64_t> {
  if (input.empty() || run_limit == 0) {
    return {};
  }
  // ① 切 run + 内存排序（真实实现这里会把 run 写进 IntermediateResultPage 落盘）
  std::vector<std::vector<int64_t>> runs;
  for (size_t i = 0; i < input.size(); i += run_limit) {
    const size_t end = std::min(i + run_limit, input.size());
    std::vector<int64_t> run(input.begin() + static_cast<long>(i), input.begin() + static_cast<long>(end));
    std::stable_sort(run.begin(), run.end());
    runs.push_back(std::move(run));
  }
  // ② K 路归并：小顶堆里放 (值, 第几个 run, 该 run 内的下标)
  using Node = std::tuple<int64_t, size_t, size_t>;
  std::priority_queue<Node, std::vector<Node>, std::greater<>> pq;
  for (size_t r = 0; r < runs.size(); ++r) {
    if (!runs[r].empty()) {
      pq.emplace(runs[r][0], r, 0);
    }
  }
  std::vector<int64_t> out;
  out.reserve(input.size());
  while (!pq.empty()) {
    auto [val, r, pos] = pq.top();
    pq.pop();
    out.push_back(val);
    if (pos + 1 < runs[r].size()) {
      pq.emplace(runs[r][pos + 1], r, pos + 1);
    }
  }
  // [关键·项目里踩过的坑] runs 必须活到归并结束——真实实现里 Iterator 持有指向 run 的指针，
  //                     让 run 提前出作用域就是"小数据过、大数据崩"
  return out;
}

// ============================================================================
// 自测
// ============================================================================
static int g_fail = 0;
static int g_pass = 0;

#define CHECK(cond)                                                                    \
  do {                                                                                 \
    if (cond) {                                                                        \
      ++g_pass;                                                                        \
    } else {                                                                           \
      ++g_fail;                                                                        \
      std::printf("    [FAIL] %s (line %d)\n", #cond, __LINE__);                        \
    }                                                                                  \
  } while (0)

static void TestSpsc() {
  SpscRing<int, 8> ring;  // 可用容量 7
  CHECK(ring.Capacity() == 7);
  for (int i = 0; i < 7; ++i) {
    CHECK(ring.TryPush(i));
  }
  CHECK(!ring.TryPush(99));  // 满
  int got = -1;
  for (int i = 0; i < 7; ++i) {
    CHECK(ring.TryPop(&got));
    CHECK(got == i);  // FIFO
  }
  CHECK(!ring.TryPop(&got));  // 空

  // 跨线程：producer 推 0..9999，consumer 全部收到且顺序正确
  SpscRing<int, 1024> big;
  std::atomic<bool> ok{true};
  std::thread producer([&big, &ok]() {
    for (int i = 0; i < 10000; ++i) {
      while (!big.TryPush(i)) {
        std::this_thread::yield();
      }
    }
  });
  std::thread consumer([&big, &ok]() {
    int expect = 0;
    while (expect < 10000) {
      int v = 0;
      if (big.TryPop(&v)) {
        if (v != expect) {
          ok = false;
        }
        ++expect;
      } else {
        std::this_thread::yield();
      }
    }
  });
  producer.join();
  consumer.join();
  CHECK(ok.load());
}

static void TestCas() {
  VersionedCell cell;
  cell.ts.store(1);
  cell.payload.store(10);
  CHECK(UpdateIfMatch(cell, 1, 20, 2));   // ts 匹配 ⇒ 更新成功
  CHECK(cell.payload.load() == 20);
  CHECK(cell.ts.load() == 2);
  CHECK(!UpdateIfMatch(cell, 1, 30, 3));  // ts 已被改 ⇒ 失败，调用者应重试
  CHECK(cell.payload.load() == 20);
}

static void TestBuffer() {
  // 编译期验证：可移动、移动不抛、不可平凡拷贝
  static_assert(std::is_nothrow_move_constructible_v<Buffer>);
  static_assert(!std::is_trivially_copyable_v<Buffer>);

  Buffer a(4);
  a.Data()[0] = 'x';
  Buffer b = a;                 // 深拷贝
  CHECK(b.Size() == 4);
  CHECK(b.Data() != a.Data());
  CHECK(b.Data()[0] == 'x');
  Buffer c(std::move(a));       // 移动
  CHECK(c.Size() == 4);
  CHECK(a.Size() == 0);         // 源对象被置空
  CHECK(a.Data() == nullptr);
  c = c;                        // 自赋值必须安全
  CHECK(c.Size() == 4);
  Buffer d(2);
  d = c;                        // 拷贝赋值（走 copy-and-swap）
  CHECK(d.Size() == 4);
  CHECK(d.Data()[0] == 'x');
}

static void TestMiniShared() {
  auto p = MakeMiniShared<int>(5);
  CHECK(p.UseCount() == 1);
  CHECK(*p == 5);
  {
    auto q = p;
    CHECK(p.UseCount() == 2);
    CHECK(q.UseCount() == 2);
    *q = 7;
    CHECK(*p == 7);             // 共享同一个对象
  }
  CHECK(p.UseCount() == 1);     // 离开作用域后计数回落，对象没被销毁
  CHECK(*p == 7);
  auto r = std::move(p);
  CHECK(r.UseCount() == 1);
  CHECK(!p);                    // 移动后源对象为空
}

static void TestTopK() {
  std::vector<int64_t> v;
  for (int i = 100; i >= 1; --i) {
    v.push_back(i);             // 100..1 乱序（其实是逆序）
  }
  auto k5 = TopKSmallest(v, 5);
  CHECK(k5.size() == 5);
  CHECK((k5 == std::vector<int64_t>{1, 2, 3, 4, 5}));
  CHECK(TopKSmallest(v, 0).empty());
  CHECK(TopKSmallest(v, 200).size() == 100);  // k 大于总量
  CHECK((TopKAdaptive(v, 60) == TopKSmallest(v, 60)));  // 自适应路径结果一致
}

static void TestExternalSort() {
  std::vector<int64_t> v;
  for (int i = 0; i < 1000; ++i) {
    v.push_back((i * 7919) % 1000);  // 伪随机
  }
  auto sorted = ExternalMergeSort(v, 32);  // 32 个元素一个 run ⇒ 约 31 路归并
  CHECK(sorted.size() == v.size());
  CHECK(std::is_sorted(sorted.begin(), sorted.end()));
  auto expect = v;
  std::sort(expect.begin(), expect.end());
  CHECK(sorted == expect);
  CHECK(ExternalMergeSort({}, 16).empty());
  CHECK(ExternalMergeSort({5, 4, 3}, 1).size() == 3);  // run_limit=1 ⇒ 退化成 3 路归并
}

int main() {
  std::printf("=== 补充手写题自测 ===\n\n");
  std::printf("1. SPSC 无锁环形队列\n");
  TestSpsc();
  std::printf("2. CAS 检查并更新\n");
  TestCas();
  std::printf("3. Rule of 5 + copy-and-swap\n");
  TestBuffer();
  std::printf("4. 简版 shared_ptr\n");
  TestMiniShared();
  std::printf("5. 堆求最小 K 个\n");
  TestTopK();
  std::printf("6. 外部归并排序\n");
  TestExternalSort();
  std::printf("\n=== 断言: %d 通过 / %d 失败 ===\n", g_pass, g_fail);
  std::printf("%s\n", g_fail == 0 ? "全部通过" : "有失败");
  return g_fail == 0 ? 0 : 1;
}
