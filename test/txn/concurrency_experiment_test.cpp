//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// concurrency_experiment_test.cpp
//
// 并发能力实验台：不改任何被测代码，只用环境变量控制负载，
// 输出机器可读的 [EXP] / [CHECK] 行，便于脚本汇总成扩展性曲线。
//
// 环境变量：
//   EXP_THREADS  并发线程数（默认 8）
//   EXP_OPS      每线程操作数（默认 40）
//   EXP_ROWS     只读实验的预置行数（默认 2000）
//   EXP_KEYS     唯一键竞态实验的键数（默认 64）
//
// 运行（直接跑可执行文件，不要经 ctest，ctest 有 120s 超时）：
//   cd build/test
//   $env:EXP_THREADS='8'; $env:EXP_OPS='40'; .\concurrency_experiment_test.exe
//
// 说明：BusTubInstance(bpm_size) 用的是纯内存 DiskManager，且 enable_logging=false，
// 所以这里测到的是「闩 + MVCC + 提交串行化」的开销，不含磁盘 I/O 与 WAL。
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "catalog/catalog.h"
#include "common/bustub_instance.h"
#include "common/exception.h"
#include "common/macros.h"
#include "concurrency/transaction.h"
#include "fmt/core.h"
#include "storage/index/index.h"
#include "txn_common.h"  // NOLINT
#include "type/value_factory.h"

namespace bustub {

namespace {

auto EnvInt(const char *name, int default_value) -> int {
  const char *v = std::getenv(name);  // NOLINT
  if (v == nullptr || *v == '\0') {
    return default_value;
  }
  return std::atoi(v);  // NOLINT
}

auto NowMs() -> double {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/** 记录成功提交 / 失败回滚的操作数。 */
struct OpStats {
  std::atomic<long long> committed{0};
  std::atomic<long long> failed{0};
};

/** 只把结果收集到内存、不打印的 writer。 */
class CollectWriter : public ResultWriter {
 public:
  void WriteCell(const std::string &cell) override { row_.push_back(cell); }
  void WriteHeaderCell(const std::string &cell) override {}
  void BeginHeader() override {}
  void EndHeader() override {}
  void BeginRow() override { row_.clear(); }
  void EndRow() override {
    rows_.push_back(row_);
    row_.clear();
  }
  void BeginTable(bool simplified_output) override { rows_.clear(); }
  void EndTable() override {}

  std::vector<std::vector<std::string>> rows_;

 private:
  std::vector<std::string> row_;
};

/** 一次「开事务 → 执行一条 SQL → 提交或回滚」，返回是否成功提交。 */
auto RunOne(BusTubInstance &bustub, const std::string &sql, OpStats &stats, ResultWriter *writer = nullptr) -> bool {
  NoopWriter noop;
  auto *w = writer != nullptr ? writer : &noop;
  auto *txn = bustub.txn_manager_->Begin();
  auto ok = false;
  try {
    ok = bustub.ExecuteSqlTxn(sql, *w, txn);
  } catch (...) {
    ok = false;
  }
  if (ok) {
    try {
      if (bustub.txn_manager_->Commit(txn)) {
        stats.committed.fetch_add(1);
        return true;
      }
      stats.failed.fetch_add(1);
    } catch (...) {
      stats.failed.fetch_add(1);
    }
    return false;
  }
  stats.failed.fetch_add(1);
  try {
    bustub.txn_manager_->Abort(txn);
  } catch (...) {
    // 事务可能已经被回滚过，忽略
  }
  return false;
}

void Report(const char *workload, int threads, long long ops, const OpStats &stats, double elapsed_ms) {
  const auto committed = stats.committed.load();
  fmt::println(stdout, "[EXP] workload={} threads={} ops={} committed={} failed={} elapsed_ms={:.1f} tps={:.1f}",
               workload, threads, ops, committed, stats.failed.load(), elapsed_ms,
               static_cast<double>(committed) * 1000.0 / elapsed_ms);
}

void Check(const char *name, long long expected, long long actual) {
  fmt::println(stdout, "[CHECK] name={} expected={} actual={} status={}", name, expected, actual,
               expected == actual ? "PASS" : "FAIL");
}

/** 起 thread_cnt 个线程，各自执行 body(t) 一次。 */
template <typename F>
void RunThreads(int thread_cnt, F &&body) {
  std::vector<std::thread> threads;
  threads.reserve(thread_cnt);
  for (int t = 0; t < thread_cnt; t++) {
    threads.emplace_back([&body, t]() { body(t); });
  }
  for (auto &th : threads) {
    th.join();
  }
}

/** 直接遍历表堆，重点看"未删除槽位"的分布。
 *  校验失败时用它区分：可见行多了，是同一个 key 有多个未删除槽位（真·重复），
 *  还是版本标记错了（同一槽位多个版本）。 */
void DumpTableHeap(BusTubInstance &bustub, const char *table_name) {
  auto table_info = bustub.catalog_->GetTable(table_name);
  if (table_info == nullptr) {
    fmt::println(stdout, "[DUMP] table={} not found", table_name);
    return;
  }
  auto &schema = table_info->schema_;
  size_t physical = 0;
  size_t deleted = 0;
  std::map<int, std::vector<std::pair<RID, TupleMeta>>> live;
  auto iter = table_info->table_->MakeEagerIterator();
  while (!iter.IsEnd()) {
    auto [meta, tuple] = iter.GetTuple();
    auto rid = iter.GetRID();
    auto key = tuple.GetValue(&schema, 0);
    physical++;
    if (meta.is_deleted_) {
      deleted++;
    } else if (!key.IsNull()) {
      live[key.GetAs<int32_t>()].push_back({rid, meta});
    }
    ++iter;
  }
  fmt::println(stdout, "[DUMP] table={} physical_slots={} deleted_slots={} keys_with_live_rows={}", table_name,
               physical, deleted, live.size());
  const auto indexes = bustub.catalog_->GetTableIndexes(table_name);
  for (const auto &[key, rows] : live) {
    if (rows.size() <= 1) {
      continue;
    }
    for (const auto &[rid, meta] : rows) {
      fmt::println(stdout, "[DUMP] DUPLICATE-LIVE key={} rid={}/{} ts={} deleted={}", key, rid.GetPageId(),
                   rid.GetSlotNum(), meta.ts_, meta.is_deleted_);
    }
    // 再看索引里这个 key 有几个 RID：
    //   1 个 → 第二次插入把已有索引项覆盖了（说明走了"键已存在但被当成墓碑"的复用分支）
    //   2 个 → B+ 树真的接受了一个重复键（搜索路径没找到已有键）
    for (const auto &ii : indexes) {
      std::vector<Value> vals{ValueFactory::GetIntegerValue(key)};
      Tuple key_tuple(vals, &ii->key_schema_);
      std::vector<RID> rids;
      ii->index_->ScanKey(key_tuple, &rids, nullptr);
      fmt::println(stdout, "[DUMP] INDEX-ENTRIES key={} index={} count={}", key, ii->name_, rids.size());
      for (const auto &r : rids) {
        fmt::println(stdout, "[DUMP]   index_rid={}/{}", r.GetPageId(), r.GetSlotNum());
      }
    }
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// 实验 1：只读扩展性（读-读之间理论上不应该有冲突）
// ---------------------------------------------------------------------------
TEST(ConcurrencyExperimentTest, ReadOnlyScan) {  // NOLINT
  const auto threads = EnvInt("EXP_THREADS", 8);
  const auto ops = EnvInt("EXP_OPS", 40);
  const auto rows = EnvInt("EXP_ROWS", 2000);

  auto bustub = std::make_unique<BusTubInstance>();
  Execute(*bustub, "CREATE TABLE exp_read(a int primary key, b int)", false);
  {
    NoopWriter writer;
    auto *txn = bustub->txn_manager_->Begin();
    for (int i = 0; i < rows; i++) {
      bustub->ExecuteSqlTxn(fmt::format("INSERT INTO exp_read VALUES ({}, {})", i, i * 2), writer, txn);
    }
    bustub->txn_manager_->Commit(txn);
  }
  fmt::println(stdout, "[SETUP] workload=read-only-scan rows={} threads={} ops={}", rows, threads, ops);

  OpStats stats;
  const auto t0 = NowMs();
  RunThreads(threads, [&](int) {
    for (int i = 0; i < ops; i++) {
      RunOne(*bustub, "SELECT * FROM exp_read", stats);
    }
  });
  const auto elapsed = NowMs() - t0;

  Report("read-only-scan", threads, static_cast<long long>(threads) * ops, stats, elapsed);
  Check("read-only-scan.no-failure", 0, stats.failed.load());
}

// ---------------------------------------------------------------------------
// 实验 2：无冲突写扩展性（每个线程插自己的 key 区间）
// ---------------------------------------------------------------------------
TEST(ConcurrencyExperimentTest, DisjointInsert) {  // NOLINT
  const auto threads = EnvInt("EXP_THREADS", 8);
  const auto ops = EnvInt("EXP_OPS", 40);

  auto bustub = std::make_unique<BusTubInstance>();
  Execute(*bustub, "CREATE TABLE exp_ins(a int primary key, b int)", false);
  fmt::println(stdout, "[SETUP] workload=disjoint-insert threads={} ops={}", threads, ops);

  OpStats stats;
  const auto t0 = NowMs();
  RunThreads(threads, [&](int t) {
    for (int i = 0; i < ops; i++) {
      RunOne(*bustub, fmt::format("INSERT INTO exp_ins VALUES ({}, {})", t * ops + i, t), stats);
    }
  });
  const auto elapsed = NowMs() - t0;

  Report("disjoint-insert", threads, static_cast<long long>(threads) * ops, stats, elapsed);
  Check("disjoint-insert.no-failure", 0, stats.failed.load());
  Check("disjoint-insert.row-count", static_cast<long long>(threads) * ops,
        static_cast<long long>(TableHeapEntry(*bustub, bustub->catalog_->GetTable("exp_ins").get())));
}

// ---------------------------------------------------------------------------
// 实验 3：无冲突更新扩展性（每个线程改自己那一行）
// ---------------------------------------------------------------------------
TEST(ConcurrencyExperimentTest, DisjointUpdate) {  // NOLINT
  const auto threads = EnvInt("EXP_THREADS", 8);
  const auto ops = EnvInt("EXP_OPS", 40);

  auto bustub = std::make_unique<BusTubInstance>();
  Execute(*bustub, "CREATE TABLE exp_upd(a int primary key, b int)", false);
  for (int t = 0; t < threads; t++) {
    Execute(*bustub, fmt::format("INSERT INTO exp_upd VALUES ({}, 0)", t), false);
  }
  fmt::println(stdout, "[SETUP] workload=disjoint-update threads={} ops={}", threads, ops);

  OpStats stats;
  const auto t0 = NowMs();
  RunThreads(threads, [&](int t) {
    for (int i = 0; i < ops; i++) {
      RunOne(*bustub, fmt::format("UPDATE exp_upd SET b = b + 1 WHERE a = {}", t), stats);
    }
  });
  const auto elapsed = NowMs() - t0;

  Report("disjoint-update", threads, static_cast<long long>(threads) * ops, stats, elapsed);
  Check("disjoint-update.no-failure", 0, stats.failed.load());
}

// ---------------------------------------------------------------------------
// 实验 4：热点行写-写冲突（所有线程改同一行）
//   不变式：最终值 == 成功提交数（一次都不能丢更新）
// ---------------------------------------------------------------------------
TEST(ConcurrencyExperimentTest, HotRowUpdate) {  // NOLINT
  const auto threads = EnvInt("EXP_THREADS", 8);
  const auto ops = EnvInt("EXP_OPS", 40);

  auto bustub = std::make_unique<BusTubInstance>();
  Execute(*bustub, "CREATE TABLE exp_hot(a int primary key, b int)", false);
  Execute(*bustub, "INSERT INTO exp_hot VALUES (0, 0)", false);
  fmt::println(stdout, "[SETUP] workload=hot-row-update threads={} ops={}", threads, ops);

  global_disable_execution_exception_print.store(true);
  OpStats stats;
  const auto t0 = NowMs();
  RunThreads(threads, [&](int) {
    for (int i = 0; i < ops; i++) {
      RunOne(*bustub, "UPDATE exp_hot SET b = b + 1 WHERE a = 0", stats);
    }
  });
  const auto elapsed = NowMs() - t0;
  global_disable_execution_exception_print.store(false);

  Report("hot-row-update", threads, static_cast<long long>(threads) * ops, stats, elapsed);

  CollectWriter writer;
  bustub->ExecuteSql("SELECT b FROM exp_hot", writer);
  long long final_value = -1;
  if (!writer.rows_.empty() && !writer.rows_[0].empty()) {
    final_value = std::stoll(writer.rows_[0][0]);
  }
  Check("hot-row-update.no-lost-update", stats.committed.load(), final_value);
}

// ---------------------------------------------------------------------------
// 实验 5：唯一键并发插入竞态（同一批 key，每个 key 只能有一个赢家）
//   记账方式必须"每线程独立"，不能用共享原子量反推是哪个 key 赢了（会串台）
//   不变式：① 没有任何 key 被两个事务同时提交 ② 可见行数 == key 数
// ---------------------------------------------------------------------------
TEST(ConcurrencyExperimentTest, SameKeyInsertRace) {  // NOLINT
  const auto threads = EnvInt("EXP_THREADS", 8);
  const auto keys = EnvInt("EXP_KEYS", 64);
  const auto trials = EnvInt("EXP_TRIALS", 10);

  long long total_double_insert = 0;
  long long trials_with_double_insert = 0;
  long long total_committed = 0;
  long long total_attempts = 0;
  long long worst_visible_rows = 0;
  double total_ms = 0;

  for (int trial = 0; trial < trials; trial++) {
    auto bustub = std::make_unique<BusTubInstance>();
    Execute(*bustub, "CREATE TABLE exp_race(a int primary key, b int)", false);

    // result[t][k] = 线程 t 是否成功提交了 key k
    std::vector<std::vector<char>> result(threads, std::vector<char>(keys, 0));

    global_disable_execution_exception_print.store(true);
    OpStats stats;
    const auto t0 = NowMs();
    RunThreads(threads, [&](int t) {
      for (int k = 0; k < keys; k++) {
        result[t][k] = RunOne(*bustub, fmt::format("INSERT INTO exp_race VALUES ({}, {})", k, t), stats) ? 1 : 0;
      }
    });
    const auto elapsed = NowMs() - t0;
    global_disable_execution_exception_print.store(false);
    total_ms += elapsed;

    long long double_insert = 0;
    long long no_insert = 0;
    for (int k = 0; k < keys; k++) {
      int winners = 0;
      for (int t = 0; t < threads; t++) {
        winners += result[t][k];
      }
      if (winners > 1) {
        double_insert++;
      }
      if (winners == 0) {
        no_insert++;
      }
    }

    // 可见行数（走引擎查一遍，才是真正的"提交后的结果"）
    CollectWriter writer;
    (void)bustub->ExecuteSql("SELECT * FROM exp_race", writer);
    const auto visible = static_cast<long long>(writer.rows_.size());

    total_double_insert += double_insert;
    total_committed += stats.committed.load();
    total_attempts += static_cast<long long>(threads) * keys;
    worst_visible_rows = std::max(worst_visible_rows, visible);
    if (double_insert > 0 || visible != keys) {
      trials_with_double_insert++;
      fmt::println(stdout, "[DUMP-BEGIN] trial={} double_insert_keys={} visible_rows={} (expect {} rows for {} keys)",
                   trial + 1, double_insert, visible, keys, keys);
      DumpTableHeap(*bustub, "exp_race");
      fmt::println(stdout, "[DUMP-END]");
    }
    fmt::println(stdout,
                 "[TRIAL] workload=same-key-insert-race trial={} double_insert_keys={} no_winner_keys={} "
                 "visible_rows={} committed={} elapsed_ms={:.1f}",
                 trial + 1, double_insert, no_insert, visible, stats.committed.load(), elapsed);
  }

  fmt::println(stdout, "[EXP] workload=same-key-insert-race threads={} keys={} trials={} ops={} committed={} "
                       "double_insert_keys={} bad_trials={} elapsed_ms={:.1f}",
               threads, keys, trials, total_attempts, total_committed, total_double_insert, trials_with_double_insert,
               total_ms);
  Check("same-key-insert-race.no-double-insert", 0, total_double_insert);
  Check("same-key-insert-race.visible-rows-per-trial", keys, worst_visible_rows);
}

// ---------------------------------------------------------------------------
// 实验 6：缓冲池取页的并发扩展性（微基准，绕开 SQL 层）
//   EXP_PAGES=64 → 每个线程访问不同页（没有数据竞争）
//   EXP_PAGES=1  → 所有线程抢同一页（页级热点）
//   两者对比就能区分"全局锁造成的串行"和"页级竞争造成的串行"
// ---------------------------------------------------------------------------
TEST(ConcurrencyExperimentTest, BufferPoolFetchScalability) {  // NOLINT
  const auto threads = EnvInt("EXP_THREADS", 8);
  const auto ops = EnvInt("EXP_OPS", 20000);
  const auto pages = EnvInt("EXP_PAGES", 64);

  auto bustub = std::make_unique<BusTubInstance>(4096);
  std::vector<page_id_t> page_ids;
  page_ids.reserve(pages);
  for (int i = 0; i < pages; i++) {
    page_ids.push_back(bustub->buffer_pool_manager_->NewPage());
  }
  // 先把页都取一遍，避免把首次缺页算进并发阶段
  for (const auto pid : page_ids) {
    auto guard = bustub->buffer_pool_manager_->ReadPage(pid);
  }
  fmt::println(stdout, "[SETUP] workload=bpm-read-page pages={} threads={} ops={}", pages, threads, ops);

  OpStats stats;
  const auto t0 = NowMs();
  RunThreads(threads, [&](int t) {
    for (int i = 0; i < ops; i++) {
      const auto pid = page_ids[static_cast<size_t>((t * 7 + i) % pages)];
      auto guard = bustub->buffer_pool_manager_->ReadPage(pid);
      stats.committed.fetch_add(1);
    }
  });
  const auto elapsed = NowMs() - t0;

  Report(pages == 1 ? "bpm-read-page-hot" : "bpm-read-page-disjoint", threads, static_cast<long long>(threads) * ops,
         stats, elapsed);
}

}  // namespace bustub
