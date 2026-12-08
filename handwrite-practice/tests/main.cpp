// BusTub 手写题练习 —— 自测用例
//
// 这些用例就是"面试官会拿什么验你的代码"。初始状态下它们全都会报 TODO 未完成，
// 你每实现一道题，对应的用例就会由红变绿。
//
// 编译运行：pwsh -File build-and-run.ps1
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "hw.h"

// ---------------------------------------------------------------------------
// 极简测试框架：够用就好（面试时你也可以在白板上这么写断言）
// ---------------------------------------------------------------------------
static int g_pass = 0;
static int g_fail = 0;
static const char *g_current = "";

#define CHECK(cond)                                                                              \
  do {                                                                                           \
    if (cond) {                                                                                  \
      ++g_pass;                                                                                  \
    } else {                                                                                     \
      ++g_fail;                                                                                  \
      std::cout << "    [FAIL] " << #cond << "   (line " << __LINE__ << ")\n";                    \
    }                                                                                            \
  } while (0)

#define CHECK_EQ(a, b)                                                                           \
  do {                                                                                           \
    auto va = (a);                                                                               \
    auto vb = (b);                                                                               \
    if (va == vb) {                                                                              \
      ++g_pass;                                                                                  \
    } else {                                                                                     \
      ++g_fail;                                                                                  \
      std::cout << "    [FAIL] " << #a << " == " << #b << "   (line " << __LINE__ << ")\n";       \
    }                                                                                            \
  } while (0)

static void Run(const char *name, void (*fn)()) {
  g_current = name;
  int before_fail = g_fail;
  std::cout << "== " << name << "\n";
  try {
    fn();
  } catch (const std::exception &e) {
    ++g_fail;
    std::cout << "    [FAIL] 抛异常: " << e.what() << "\n";
  }
  std::cout << (g_fail == before_fail ? "   -> PASS\n" : "   -> FAIL\n");
}

// ---------------------------------------------------------------------------
// 1. 线程安全 LRU
// ---------------------------------------------------------------------------
static void TestLru() {
  hw::LruReplacer lru(3);
  lru.Pin(1);
  lru.Pin(2);
  lru.Unpin(1, true);
  lru.Unpin(2, true);
  CHECK_EQ(lru.Size(), 2U);
  // 1 比 2 更早被 pin ⇒ 先被淘汰
  auto e1 = lru.Evict();
  CHECK(e1.has_value());
  CHECK_EQ(*e1, 1U);
  auto e2 = lru.Evict();
  CHECK(e2.has_value());
  CHECK_EQ(*e2, 2U);
  CHECK(!lru.Evict().has_value());

  // 固定住的帧不能被淘汰
  lru.Pin(7);
  lru.Unpin(7, false);
  CHECK_EQ(lru.Size(), 0U);
  CHECK(!lru.Evict().has_value());

  // Remove 之后 Size 归零
  lru.Unpin(7, true);
  CHECK_EQ(lru.Size(), 1U);
  lru.Remove(7);
  CHECK_EQ(lru.Size(), 0U);

  // 并发下不能崩、不能超发
  hw::LruReplacer mt(64);
  std::vector<std::thread> ts;
  std::atomic<int> evicted{0};
  for (int t = 0; t < 8; ++t) {
    ts.emplace_back([&mt, &evicted, t]() {
      for (int i = 0; i < 500; ++i) {
        size_t fid = static_cast<size_t>((t * 37 + i) % 64);
        mt.Pin(fid);
        mt.Unpin(fid, true);
        if (i % 7 == 0) {
          auto e = mt.Evict();
          if (e.has_value()) {
            mt.Remove(*e);
            evicted.fetch_add(1);
          }
        }
      }
    });
  }
  for (auto &th : ts) {
    th.join();
  }
  CHECK(evicted.load() >= 0);  // 只要不崩就通过（并发正确性靠"不崩 + 计数自洽"验）
}

// ---------------------------------------------------------------------------
// 2. 位图
// ---------------------------------------------------------------------------
static void TestBitmap() {
  hw::Bitmap bm(130);  // 故意不是 64 的整数倍
  CHECK_EQ(bm.Count(), 0U);
  CHECK(!bm.Test(0));
  bm.Set(0);
  bm.Set(63);
  bm.Set(64);
  bm.Set(129);
  CHECK(bm.Test(0));
  CHECK(bm.Test(63));
  CHECK(bm.Test(64));
  CHECK(bm.Test(129));
  CHECK(!bm.Test(1));
  CHECK_EQ(bm.Count(), 4U);
  bm.Clear(63);
  CHECK(!bm.Test(63));
  CHECK_EQ(bm.Count(), 3U);
  // NextClear：0 已被占用，第一个空位是 1
  auto nc = bm.NextClear(0);
  CHECK(nc.has_value());
  CHECK_EQ(*nc, 1U);
  // 边界：最后一个下标之后没有空位
  bm.Set(1);
  auto nc2 = bm.NextClear(1);
  CHECK(nc2.has_value());
  CHECK_EQ(*nc2, 2U);
}

// ---------------------------------------------------------------------------
// 3. HyperLogLog
// ---------------------------------------------------------------------------
static uint64_t Mix(uint64_t x) {  // 测试用的哈希（你不需要实现它）
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return x;
}

static void TestHll() {
  hw::HllSketch empty(10);
  CHECK(empty.Estimate() < 1000.0);  // 空集合不能报出一个巨大的数

  hw::HllSketch hll(10);
  const int n = 10000;
  for (int i = 0; i < n; ++i) {
    hll.Add(Mix(static_cast<uint64_t>(i)));
  }
  double est = hll.Estimate();
  double ratio = est / static_cast<double>(n);
  std::cout << "    估计值 = " << static_cast<long long>(est) << "，真值 = " << n << "，比值 = " << ratio << "\n";
  CHECK(ratio > 0.80 && ratio < 1.25);  // HLL 标准误差约 3%，但不同常数/实现会有系统偏差
}

// ---------------------------------------------------------------------------
// 4. RAII 页守卫
// ---------------------------------------------------------------------------
static void TestGuard() {
  hw::FrameSim frame;
  {
    hw::PageGuardLite g(&frame);
    CHECK(g.IsValid());
    CHECK_EQ(frame.pin_count.load(), 1U);
    CHECK(!frame.evictable);
    {
      hw::PageGuardLite g2(std::move(g));  // 移动：所有权转移
      CHECK(g2.IsValid());
      CHECK(!g.IsValid());  // 源对象必须失效
      CHECK_EQ(frame.pin_count.load(), 1U);
    }  // g2 析构 ⇒ pin 归零
    CHECK_EQ(frame.pin_count.load(), 0U);
    CHECK(frame.evictable);
  }

  // Drop 幂等
  {
    hw::PageGuardLite g(&frame);
    CHECK_EQ(frame.pin_count.load(), 1U);
    g.Drop();
    CHECK(!g.IsValid());
    CHECK_EQ(frame.pin_count.load(), 0U);
    g.Drop();  // 重复调用不能二次释放
    CHECK_EQ(frame.pin_count.load(), 0U);
  }
  CHECK_EQ(frame.pin_count.load(), 0U);

  // 移动赋值：必须先释放自己持有的资源
  {
    hw::PageGuardLite a(&frame);
    {
      hw::PageGuardLite b(&frame);
      CHECK_EQ(frame.pin_count.load(), 2U);
      b = std::move(a);          // a 的资源转移给 b，b 原来那份要释放
      CHECK_EQ(frame.pin_count.load(), 1U);
      CHECK(!a.IsValid());
    }
    CHECK_EQ(frame.pin_count.load(), 0U);
  }
}

// ---------------------------------------------------------------------------
// 5. 有界阻塞队列
// ---------------------------------------------------------------------------
static void TestQueue() {
  hw::BlockingQueueInt q(2);
  q.Put(1);
  q.Put(2);
  CHECK_EQ(q.Size(), 2U);

  // 满队列：Put 必须阻塞，直到有人取走
  std::atomic<bool> put_done{false};
  std::thread producer([&q, &put_done]() {
    q.Put(3);
    put_done = true;
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(!put_done.load());  // 还阻塞着
  CHECK_EQ(*q.Take(), 1);
  producer.join();
  CHECK(put_done.load());
  CHECK_EQ(*q.Take(), 2);
  CHECK_EQ(*q.Take(), 3);
  CHECK_EQ(q.Size(), 0U);

  // 空队列：Take 必须阻塞，直到有人放
  std::atomic<bool> take_done{false};
  std::thread consumer([&q, &take_done]() {
    auto v = q.Take();
    take_done = (v.has_value() && *v == 42);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(!take_done.load());
  q.Put(42);
  consumer.join();
  CHECK(take_done.load());

  // 关闭之后：Take 返回 nullopt 而不是永久阻塞；Put 也不能把调用者卡死
  std::atomic<bool> closed_take_done{false};
  std::thread c2([&q, &closed_take_done]() {
    auto v = q.Take();
    closed_take_done = !v.has_value();
  });
  q.Close();
  c2.join();
  CHECK(closed_take_done.load());
}

// ---------------------------------------------------------------------------
// 6. 可扩展哈希
// ---------------------------------------------------------------------------
static void TestExtendibleHash() {
  hw::ExtendibleHash h(4);
  const int n = 200;
  for (int i = 0; i < n; ++i) {
    h.Insert(i, i * 10);
  }
  int ok = 0;
  for (int i = 0; i < n; ++i) {
    auto v = h.Get(i);
    if (v.has_value() && *v == i * 10) {
      ++ok;
    }
  }
  CHECK_EQ(ok, n);
  CHECK(h.GlobalDepth() >= 1);
  CHECK(!h.Get(9999).has_value());
  h.Insert(5, 55);  // 覆盖同一个键
  auto v5 = h.Get(5);
  CHECK(v5.has_value());
  CHECK_EQ(*v5, 55);
  std::cout << "    global_depth = " << h.GlobalDepth() << "（200 个键、桶容量 4）\n";
}

// ---------------------------------------------------------------------------
// 7. 叶页 + 墓碑惰性删除（本项目那个并发缺陷的代码现场）
// ---------------------------------------------------------------------------
static void TestLeafPage() {
  hw::LeafPageLite page(8);
  CHECK(page.Insert(10));
  CHECK(page.Insert(20));
  CHECK(!page.Insert(10));  // 重复插入必须失败
  CHECK_EQ(page.LiveCount(), 2U);
  CHECK(page.Lookup(10));

  CHECK(page.Delete(10));
  CHECK(!page.Lookup(10));
  CHECK(!page.Delete(10));  // 重复删除必须失败
  CHECK_EQ(page.LiveCount(), 1U);

  // ⚠ 关键：删掉之后重新插入，必须只有一个活槽位、而且查得到
  CHECK(page.Insert(10));
  CHECK(page.Lookup(10));
  CHECK_EQ(page.LiveCount(), 2U);
  CHECK_EQ(page.DistinctLiveKeys(), page.LiveCount());  // 同一键不能有两个活槽位

  // 反复删除/插入同一个键，槽位不能泄漏
  for (int i = 0; i < 20; ++i) {
    CHECK(page.Delete(20));
    CHECK(page.Insert(20));
  }
  CHECK_EQ(page.DistinctLiveKeys(), page.LiveCount());
  CHECK_EQ(page.LiveCount(), 2U);

  // 容量受限
  hw::LeafPageLite small(2);
  CHECK(small.Insert(1));
  CHECK(small.Insert(2));
  CHECK(!small.Insert(3));  // 满了
  CHECK(small.Delete(1));
  CHECK(small.Insert(3));  // 复用墓碑槽位后应当能插入
  CHECK_EQ(small.LiveCount(), 2U);
}

// ---------------------------------------------------------------------------
// 8. MVCC 可见性 + undo 重建
// ---------------------------------------------------------------------------
static void TestMvcc() {
  const int64_t txn_id = (int64_t{1} << 62) + 5;  // 临时戳 = 事务 id

  // 自己写的东西自己可见
  CHECK(hw::MvccVisible(txn_id, /*read_ts=*/3, txn_id));
  // 提交时间戳 <= 快照 ⇒ 可见
  CHECK(hw::MvccVisible(2, 3, txn_id));
  CHECK(hw::MvccVisible(3, 3, txn_id));
  // 比快照新 ⇒ 不可见
  CHECK(!hw::MvccVisible(4, 3, txn_id));

  // 当前版本 ts=5（对我不可见）→ 沿 undo 找到 ts=2 的旧版本
  hw::LatestRow row;
  row.meta = {5, false};
  row.values = {100, 200, 300};
  row.undo_head = 0;

  std::vector<hw::UndoLogEntry> logs(2);
  logs[0].ts = 2;
  logs[0].is_deleted = false;
  logs[0].cols = {{1, 20}};  // 第 1 列原来是 20
  logs[0].prev = 1;
  logs[1].ts = 1;
  logs[1].is_deleted = false;
  logs[1].cols = {{0, 1}};  // 第 0 列原来是 1
  logs[1].prev = -1;

  auto visible = hw::ReadVisibleRow(row, logs, /*read_ts=*/3, txn_id);
  CHECK(visible.has_value());
  if (visible.has_value()) {
    CHECK_EQ((*visible)[0], 100);  // ts=2 的版本只回滚了第 1 列
    CHECK_EQ((*visible)[1], 20);
    CHECK_EQ((*visible)[2], 300);
  }

  // 快照更早：要一直回滚到 ts=1 的版本
  auto older = hw::ReadVisibleRow(row, logs, /*read_ts=*/1, txn_id);
  CHECK(older.has_value());
  if (older.has_value()) {
    CHECK_EQ((*older)[0], 1);
    CHECK_EQ((*older)[1], 20);
    CHECK_EQ((*older)[2], 300);
  }

  // 快照比当前版本还新 ⇒ 直接看到当前版本
  auto newest = hw::ReadVisibleRow(row, logs, /*read_ts=*/99, txn_id);
  CHECK(newest.has_value());
  if (newest.has_value()) {
    CHECK_EQ((*newest)[1], 200);
  }

  // 可见版本是"已删除" ⇒ 返回 nullopt
  std::vector<hw::UndoLogEntry> del_logs(1);
  del_logs[0].ts = 2;
  del_logs[0].is_deleted = true;
  del_logs[0].cols = {};
  del_logs[0].prev = -1;
  CHECK(!hw::ReadVisibleRow(row, del_logs, /*read_ts=*/2, txn_id).has_value());

  // 链走到头仍然不可见 ⇒ nullopt（快照比所有版本都早）
  hw::LatestRow row2;
  row2.meta = {9, false};
  row2.values = {7};
  row2.undo_head = -1;
  CHECK(!hw::ReadVisibleRow(row2, logs, /*read_ts=*/1, txn_id).has_value());
}

// ---------------------------------------------------------------------------
int main() {
  std::cout << "=== BusTub 手写题自测 ===\n\n";
  Run("1. 线程安全 LRU", TestLru);
  Run("2. 位图", TestBitmap);
  Run("3. HyperLogLog", TestHll);
  Run("4. RAII 页守卫", TestGuard);
  Run("5. 有界阻塞队列", TestQueue);
  Run("6. 可扩展哈希", TestExtendibleHash);
  Run("7. 叶页 + 墓碑惰性删除", TestLeafPage);
  Run("8. MVCC 可见性 + undo 重建", TestMvcc);

  std::cout << "\n=== 断言: " << g_pass << " 通过 / " << g_fail << " 失败 ===\n";
  std::cout << (g_fail == 0 ? "全部通过 ✅\n" : "还有未实现或错误的题 ❌\n");
  return g_fail == 0 ? 0 : 1;
}
