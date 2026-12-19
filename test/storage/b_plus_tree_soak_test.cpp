//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_soak_test.cpp
//
// Optional short smoke / nightly soak.  Default duration is 1.5 seconds; set
// BTREE_SOAK_MS (e.g. 180000) for a longer nightly run.  BTREE_SOAK_TOMBS
// selects 0/1/2/3/-1 (default 2).  All workers have per-thread watchdog slots;
// a quiescent CheckTree verifies structure, tombstones, model and pins at the
// end.  Failures print seed/profile and are reproducible with BTREE_TEST_SEED.
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "gtest/gtest.h"
#include "storage/b_plus_tree_test_harness.h"
#include "storage/index/b_plus_tree.h"

namespace bustub {

namespace {

void JoinAll(std::vector<std::thread> *threads) {
  for (auto &thread : *threads) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

std::string SoakTombMode() {
  const char *raw = std::getenv("BTREE_SOAK_TOMBS");  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr || *raw == '\0') {
    return "2";
  }
  const std::string value(raw);
  if (value == "0" || value == "1" || value == "2" || value == "3" || value == "-1") {
    return value;
  }
  return "2";
}

template <ssize_t NumTombs>
void RunSoak() {
  constexpr uint64_t kDefaultSoakMs = 1500;
  const uint64_t soak_ms = std::max<uint64_t>(1, EnvU64("BTREE_SOAK_MS", kDefaultSoakMs));
  PrintTestHeader("BPlusTreeSoakTest.SeededMixedOperations<" +
                      std::to_string(static_cast<long long>(NumTombs)) + ">",
                  "soak_ms=" + std::to_string(soak_ms));

  IntTreeTestEnv env(64);
  IntBPlusTree<NumTombs> tree("soak", env.header_page_id_, env.bpm_.get(), env.comparator_, 4, 4);
  const int64_t key_count = 512;
  const int64_t anchor_stride = 16;
  const size_t kThreads = 8;

  std::map<int64_t, RID> baseline;
  std::map<int64_t, RID> writer_models[4];
  std::vector<int64_t> writer_keys[4];
  std::vector<int64_t> anchors;
  for (int64_t key = 0; key < key_count; ++key) {
    const RID rid = MakeTestRid(key);
    ASSERT_TRUE(tree.Insert(MakeIntKey(key), rid)) << "soak preload failed at key " << key;
    baseline.emplace(key, rid);
    if (key % anchor_stride == 0) {
      anchors.push_back(key);
    } else {
      const size_t writer = static_cast<size_t>((key / anchor_stride) % 4);
      writer_keys[writer].push_back(key);
      writer_models[writer].emplace(key, rid);
    }
  }
  const auto preload_report = CheckTree(tree, env.bpm_.get(), env.comparator_, baseline, "preload");
  ASSERT_TRUE(preload_report.ok()) << preload_report.ToString();

  const auto soak_duration = std::chrono::milliseconds(soak_ms);
  FailureSink failures;
  ProgressWatchdog watchdog(std::string("BPlusTreeSoakTest.SeededMixedOperations<") +
                            std::to_string(static_cast<long long>(NumTombs)) +
                            "> seed=" + std::to_string(TestSeed()) + " soak_ms=" + std::to_string(soak_ms));
  TestBarrier barrier(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t writer = 0; writer < 4; ++writer) {
    workers.emplace_back([&, writer] {
      auto token = watchdog.Register("writer-" + std::to_string(writer));
      TestRng rng(TestSeed() ^ (0x9e3779b97f4a7c15ULL * static_cast<uint64_t>(writer + 901)));
      auto &local = writer_models[writer];
      const auto &keys = writer_keys[writer];
      uint32_t next_version = 1;
      barrier.Wait();
      const auto deadline = std::chrono::steady_clock::now() + soak_duration;
      const auto expired = [&] { return std::chrono::steady_clock::now() >= deadline; };
      token.SetStage("soak-mixed-write");
      size_t op = 0;
      while (!expired()) {
        const int64_t key = keys[static_cast<size_t>(rng.UniformBelow(keys.size()))];
        const uint64_t roll = rng.UniformBelow(100);
        auto local_it = local.find(key);
        if (roll < 40U) {
          if (local_it == local.end()) {
            const RID rid = MakeTestRid(key, next_version++);
            if (tree.Insert(MakeIntKey(key), rid)) {
              local.emplace(key, rid);
            } else {
              failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                           std::to_string(writer) + " Insert(absent " + std::to_string(key) + ") returned false");
            }
          } else if (tree.Insert(MakeIntKey(key), MakeTestRid(key, 0x7ffffff0U))) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                         std::to_string(writer) + " duplicate Insert(live " + std::to_string(key) +
                         ") returned true");
          }
        } else if (roll < 72U) {
          tree.Remove(MakeIntKey(key));
          if (local_it != local.end()) {
            local.erase(local_it);
          }
        } else {
          std::vector<RID> result(1, RID(4321, 0xbeefU));
          const bool found = tree.GetValue(MakeIntKey(key), &result);
          local_it = local.find(key);
          if (local_it == local.end()) {
            if (found || !result.empty()) {
              failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                           std::to_string(writer) + " GetValue(absent " + std::to_string(key) + ") wrong");
              break;
            }
          } else if (!found || result.size() != 1 || !(result[0] == local_it->second)) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " writer-" +
                         std::to_string(writer) + " GetValue(present " + std::to_string(key) + ") mismatch");
            break;
          }
        }
        ++op;
        token.Tick();
      }
      token.SetStage("done ops=" + std::to_string(op));
    });
  }

  for (size_t reader = 0; reader < 2; ++reader) {
    workers.emplace_back([&, reader] {
      auto token = watchdog.Register("reader-" + std::to_string(reader));
      TestRng rng(TestSeed() ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(reader + 911)));
      barrier.Wait();
      const auto deadline = std::chrono::steady_clock::now() + soak_duration;
      const auto expired = [&] { return std::chrono::steady_clock::now() >= deadline; };
      token.SetStage("soak-GetValue");
      size_t op = 0;
      while (!expired()) {
        const int64_t key = static_cast<int64_t>(rng.UniformBelow(static_cast<uint64_t>(key_count)));
        std::vector<RID> result(1, RID(4321, 0xbeefU));
        const bool found = tree.GetValue(MakeIntKey(key), &result);
        if (key % anchor_stride == 0) {
          const auto expected = baseline.find(key);
          if (!found || result.size() != 1 || !(result[0] == expected->second)) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                         std::to_string(reader) + " anchor " + std::to_string(key) + " not exact");
            break;
          }
        } else if (!found) {
          if (!result.empty()) {
            failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                         std::to_string(reader) + " false GetValue left non-empty result");
            break;
          }
        } else if (result.size() != 1 || result[0].GetPageId() != static_cast<page_id_t>(key) ||
                   result[0].GetSlotNum() == 0x7ffffff0U) {
          failures.Add("tomb=" + std::to_string(static_cast<long long>(NumTombs)) + " reader-" +
                       std::to_string(reader) + " invalid RID for key " + std::to_string(key));
          break;
        }
        ++op;
        token.Tick();
      }
      token.SetStage("done ops=" + std::to_string(op));
    });
  }

  for (size_t scanner = 0; scanner < 2; ++scanner) {
    workers.emplace_back([&, scanner] {
      auto token = watchdog.Register("scanner-" + std::to_string(scanner));
      TestRng rng(TestSeed() ^ (0x94d049bb133111ebULL * static_cast<uint64_t>(scanner + 921)));
      barrier.Wait();
      const auto deadline = std::chrono::steady_clock::now() + soak_duration;
      const auto expired = [&] { return std::chrono::steady_clock::now() >= deadline; };
      token.SetStage("soak-scan");
      size_t op = 0;
      while (!expired()) {
        std::optional<int64_t> start_key;
        if ((op + scanner) % 2U == 1U) {
          start_key = rng.UniformInt(-16, key_count + 16);
        }
        const auto scan = ScanTree(tree, start_key, static_cast<size_t>(key_count) * 4U + 1024U);
        const std::string diff =
            DiffWeakScan(scan, start_key.has_value(), start_key.value_or(0), 0, key_count - 1, anchors);
        if (!diff.empty()) {
          std::ostringstream out;
          out << "tomb=" << static_cast<long long>(NumTombs) << " scanner-" << scanner << " op=" << op;
          if (start_key.has_value()) {
            out << " start=" << *start_key;
          }
          out << ": " << diff;
          failures.Add(out.str());
          break;
        }
        ++op;
        token.Tick();
      }
      token.SetStage("done ops=" + std::to_string(op));
    });
  }

  JoinAll(&workers);
  EXPECT_TRUE(failures.ok()) << failures.Dump();
  std::map<int64_t, RID> final_model;
  for (const int64_t anchor : anchors) {
    final_model.emplace(anchor, baseline.at(anchor));
  }
  for (size_t writer = 0; writer < 4; ++writer) {
    for (const auto &[key, rid] : writer_models[writer]) {
      final_model.emplace(key, rid);
    }
  }
  const auto final_report = CheckTree(tree, env.bpm_.get(), env.comparator_, final_model, "final");
  EXPECT_TRUE(final_report.ok()) << final_report.ToString();
}

TEST(BPlusTreeSoakTest, SeededMixedOperations) {
  const std::string mode = SoakTombMode();
  if (mode == "0") {
    RunSoak<0>();
  } else if (mode == "1") {
    RunSoak<1>();
  } else if (mode == "2") {
    RunSoak<2>();
  } else if (mode == "3") {
    RunSoak<3>();
  } else {
    RunSoak<-1>();
  }
}

}  // namespace

}  // namespace bustub
