//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// txn_index_crabbing_test.cpp
//
// A lightweight adapter-level test for the BPlusTreeIndex wrapper.  The
// production wrapper currently ignores the Transaction * argument and
// delegates to a NumTombs=0 B+ tree; this test exercises InsertEntry,
// DeleteEntry, ScanKey, GetBeginIterator/GetEndIterator concurrently while
// keeping the SQL/MVCC transaction tests as separate regressions.
//
// Only public Index APIs are used.  A direct adapter test catches wrapper or
// iterator regressions without depending on the full SQL execution stack; the
// existing txn_index_test / txn_index_concurrent_test remain the SQL-level
// transaction gate.
//
//===----------------------------------------------------------------------===//

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "gtest/gtest.h"
#include "storage/b_plus_tree_test_harness.h"
#include "storage/index/b_plus_tree_index.h"
#include "storage/index/index_iterator.h"
#include "storage/table/tuple.h"
#include "type/value_factory.h"

namespace bustub {

namespace {

void JoinWorkers(std::vector<std::thread> *threads) {
  for (auto &thread : *threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

auto MakeKeyTuple(int64_t key, Schema *key_schema) -> Tuple {
  std::vector<Value> values;
  values.push_back(ValueFactory::GetBigIntValue(key));
  return Tuple(std::move(values), key_schema);
}

auto ScanAdapterIndex(BPlusTreeIndex<GenericKey<8>, RID, GenericComparator<8>> &index, size_t max_entries)
    -> ScanResult {
  ScanResult result;
  size_t steps = 0;
  try {
    auto end = index.GetEndIterator();
    auto iter = index.GetBeginIterator();
    while (iter != end) {
      if (iter.IsEnd()) {
        result.error = "adapter iterator IsEnd() but != End()";
        return result;
      }
      if (steps >= max_entries) {
        result.error = "adapter scan exceeded max_entries";
        return result;
      }
      auto entry = *iter;
      result.entries.emplace_back(entry.first.GetAsInteger(), entry.second);
      ++iter;
      ++steps;
    }
    result.ended = iter.IsEnd();
    if (!result.ended) {
      result.error = "adapter iterator stopped but IsEnd() false";
      return result;
    }
    result.ok = true;
  } catch (const std::exception &ex) {
    result.error = std::string("adapter scan threw: ") + ex.what();
  } catch (...) {
    result.error = "adapter scan threw unknown exception";
  }
  return result;
}

/**
 * Four writers repeatedly remove/reinsert disjoint mutable key ranges through
 * BPlusTreeIndex::DeleteEntry/InsertEntry while two readers call ScanKey and
 * two scanners walk GetBeginIterator..GetEndIterator.  Keys 248..255 are
 * permanent anchors used to validate scans during churn; the final full scan
 * is compared byte-for-byte (key + RID) with the merged exact model.
 */
TEST(TxnIndexCrabbingTest, AdapterConcurrentOps) {
  PrintTestHeader("TxnIndexCrabbingTest.AdapterConcurrentOps");
  auto schema = ParseCreateStatement("a bigint");
  auto disk = std::make_unique<DiskManagerUnlimitedMemory>();
  auto bpm = std::make_unique<BufferPoolManager>(64, disk.get());
  auto metadata = std::make_unique<IndexMetadata>("adapter_pk", "adapter_table", schema.get(),
                                                  std::vector<uint32_t>{0}, true);
  BPlusTreeIndex<GenericKey<8>, RID, GenericComparator<8>> index(std::move(metadata), bpm.get());
  Schema *key_schema = index.GetKeySchema();
  ASSERT_NE(key_schema, nullptr);

  const int64_t key_count = 256;
  const int64_t mutable_end = 248;
  const size_t kThreads = 8;
  const size_t writer_cycles = ScaleTestOps(2);
  const size_t reader_ops = ScaleTestOps(2500);
  const size_t scan_ops = ScaleTestOps(40);

  std::map<int64_t, RID> baseline;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(index.InsertEntry(MakeKeyTuple(key, key_schema), rid, nullptr))
        << "adapter preload failed at key " << key;
    baseline.emplace(key, rid);
  }

  std::vector<int64_t> writer_keys[4];
  std::map<int64_t, RID> writer_models[4];
  for (int64_t key = 0; key < mutable_end; ++key) {
    const size_t writer = static_cast<size_t>(key % 4);
    writer_keys[writer].push_back(key);
  }
  std::vector<int64_t> anchors;
  for (int64_t key = mutable_end; key < key_count; ++key) {
    anchors.push_back(key);
  }

  FailureSink failures;
  ProgressWatchdog watchdog("TxnIndexCrabbingTest.AdapterConcurrentOps seed=" + std::to_string(TestSeed()));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < 4; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      uint32_t next_version = 1;
      auto &local = writer_models[writer];
      const auto &keys = writer_keys[writer];
      barrier.Wait();
      for (size_t cycle = 0; cycle < writer_cycles; ++cycle) {
        token.SetStage("cycle-" + std::to_string(cycle) + "/delete");
        for (const int64_t key : keys) {
          index.DeleteEntry(MakeKeyTuple(key, key_schema), MakeTestRid(key), nullptr);
          local.erase(key);
          token.Tick();
        }
        token.SetStage("cycle-" + std::to_string(cycle) + "/insert");
        for (const int64_t key : keys) {
          const RID rid = MakeTestRid(key, next_version++);
          if (index.InsertEntry(MakeKeyTuple(key, key_schema), rid, nullptr)) {
            local[key] = rid;
          } else {
            failures.Add("writer-" + std::to_string(writer) + " InsertEntry(" + std::to_string(key) +
                         ") returned false after DeleteEntry");
          }
          token.Tick();
        }
      }
      token.SetStage("done");
    });
  }

  for (size_t reader = 0; reader < 2; ++reader) {
    workers.emplace_back([&, reader] {
      auto token = watchdog.Register("reader-" + std::to_string(reader));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(reader + 1001)));
      barrier.Wait();
      token.SetStage("ScanKey");
      for (size_t op = 0; op < reader_ops; ++op) {
        const int64_t key = static_cast<int64_t>(rng.UniformBelow(static_cast<uint64_t>(key_count)));
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        index.ScanKey(MakeKeyTuple(key, key_schema), &result, nullptr);
        if (key >= mutable_end) {
          const auto expected = baseline.find(key);
          if (result.size() != 1 || !(result[0] == expected->second)) {
            failures.Add("reader-" + std::to_string(reader) + " anchor " + std::to_string(key) +
                         " ScanKey mismatch size=" + std::to_string(result.size()));
            break;
          }
        } else if (!result.empty()) {
          if (result.size() != 1 || result[0].GetPageId() != static_cast<page_id_t>(key) ||
              result[0].GetSlotNum() >= 1000000U) {
            failures.Add("reader-" + std::to_string(reader) + " dynamic ScanKey(" + std::to_string(key) +
                         ") returned invalid result size=" + std::to_string(result.size()));
            break;
          }
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  for (size_t scanner = 0; scanner < 2; ++scanner) {
    workers.emplace_back([&, scanner] {
      auto token = watchdog.Register("scanner-" + std::to_string(scanner));
      barrier.Wait();
      for (size_t i = 0; i < scan_ops; ++i) {
        token.SetStage("adapter-scan-" + std::to_string(i));
        token.Tick();
        const auto scan = ScanAdapterIndex(index, static_cast<size_t>(key_count) * 4U + 1024U);
        const std::string diff = DiffWeakScan(scan, false, 0, 0, key_count - 1, anchors);
        if (!diff.empty()) {
          failures.Add("scanner-" + std::to_string(scanner) + " iter=" + std::to_string(i) + ": " + diff);
          break;
        }
        token.Tick();
      }
      token.SetStage("done");
    });
  }

  JoinWorkers(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();
  const auto final_scan = ScanAdapterIndex(index, static_cast<size_t>(key_count) * 2U + 1024U);
  std::map<int64_t, RID> final_model;
  for (int64_t key = mutable_end; key < key_count; ++key) {
    final_model.emplace(key, baseline.at(key));
  }
  for (size_t writer = 0; writer < 4; ++writer) {
    for (const auto &[key, rid] : writer_models[writer]) {
      final_model.emplace(key, rid);
    }
  }
  ASSERT_EQ(final_model.size(), static_cast<size_t>(key_count));
  const std::string diff = DiffStableScan(final_scan, ExpectedFromModel(final_model));
  EXPECT_TRUE(diff.empty()) << diff;

  // Point-check the final state through the same adapter.
  for (const auto &[key, rid] : final_model) {
    std::vector<RID> result(1, RID(4321, 0xbeefU));
    index.ScanKey(MakeKeyTuple(key, key_schema), &result, nullptr);
    if (result.size() != 1 || !(result[0] == rid)) {
      failures.Add("final ScanKey(" + std::to_string(key) + ") size=" + std::to_string(result.size()));
      break;
    }
  }
  EXPECT_TRUE(failures.ok()) << failures.Dump();
}

}  // namespace

}  // namespace bustub
