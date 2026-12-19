//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// b_plus_tree_test_harness.h
//
// Shared helpers for the concurrent B+ tree tests.  The harness deliberately
// uses only public B+ tree / BufferPoolManager APIs and the public page layout
// accessors.  It does not depend on the tree's private member names or lock
// types, so the same checks can run against the old tree_latch implementation
// and against the latch-crabbing / optimistic implementation.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "common/config.h"
#include "common/rid.h"
#include "storage/disk/disk_manager_memory.h"
#include "storage/index/b_plus_tree.h"
#include "storage/index/generic_key.h"
#include "storage/page/b_plus_tree_header_page.h"
#include "storage/page/b_plus_tree_internal_page.h"
#include "storage/page/b_plus_tree_leaf_page.h"
#include "storage/page/b_plus_tree_page.h"
#include "test_util.h"  // NOLINT

namespace bustub {

using IntTestKey = GenericKey<8>;
using IntTestComparator = GenericComparator<8>;

template <ssize_t NumTombs>
using IntBPlusTree = BPlusTree<GenericKey<8>, RID, GenericComparator<8>, NumTombs>;

template <ssize_t NumTombs>
using IntBPlusTreeLeaf = BPlusTreeLeafPage<GenericKey<8>, RID, GenericComparator<8>, NumTombs>;

using IntBPlusTreeInternal = BPlusTreeInternalPage<GenericKey<8>, page_id_t, GenericComparator<8>>;

/**
 * The sequential oracle used by the model tests: live key -> expected RID.
 * Keys are int64_t because all tests use GenericKey<8> populated with
 * SetFromInteger and compare keys via GetAsInteger/comparator.
 */
using ReferenceModel = std::map<int64_t, RID>;

/**
 * Owns the schema, disk manager, buffer pool and header page for one tree.
 * Declare this before the tree so the tree is destroyed first.
 */
struct IntTreeTestEnv {
  explicit IntTreeTestEnv(size_t bpm_size)
      : bpm_size_(bpm_size),
        schema_(ParseCreateStatement("a bigint")),
        comparator_(schema_.get()),
        disk_(std::make_unique<DiskManagerUnlimitedMemory>()),
        bpm_(std::make_unique<BufferPoolManager>(bpm_size_, disk_.get())),
        header_page_id_(bpm_->NewPage()) {}

  size_t bpm_size_;
  std::unique_ptr<Schema> schema_;
  IntTestComparator comparator_;
  std::unique_ptr<DiskManagerUnlimitedMemory> disk_;
  std::unique_ptr<BufferPoolManager> bpm_;
  page_id_t header_page_id_;
};

inline auto MakeIntKey(int64_t key) -> GenericKey<8> {
  GenericKey<8> out;
  out.SetFromInteger(key);
  return out;
}

inline auto MakeTestRid(int64_t key, uint32_t version = 0) -> RID {
  return RID(static_cast<page_id_t>(key), version);
}

inline auto RidToString(const RID &rid) -> std::string {
  std::ostringstream out;
  out << rid.GetPageId() << "/" << rid.GetSlotNum();
  return out.str();
}

inline auto SteadyNowMs() -> uint64_t {
  return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count());
}

inline auto EnvU64(const char *name, uint64_t fallback) -> uint64_t {
  const char *raw = std::getenv(name);  // NOLINT(concurrency-mt-unsafe)
  if (raw == nullptr || *raw == '\0') {
    return fallback;
  }
  char *end = nullptr;
  errno = 0;
  const unsigned long long parsed = std::strtoull(raw, &end, 10);  // NOLINT(concurrency-mt-unsafe)
  if (errno != 0 || end == raw || *end != '\0') {
    return fallback;
  }
  return static_cast<uint64_t>(parsed);
}

inline auto TestSeed() -> uint64_t {
  // Fixed by default so every failure is reproducible.  Override with
  // BTREE_TEST_SEED=<n>; the effective seed is printed by PrintTestHeader().
  return EnvU64("BTREE_TEST_SEED", 20261218ULL);
}

inline auto TestProfile() -> std::string {
  const char *raw = std::getenv("BTREE_TEST_PROFILE");  // NOLINT(concurrency-mt-unsafe)
  return (raw == nullptr || *raw == '\0') ? std::string("ci") : std::string(raw);
}

inline auto ScaleTestOps(size_t base) -> size_t {
  const std::string profile = TestProfile();
  if (profile == "nightly" || profile == "weekly") {
    return base * 4;
  }
  if (profile == "smoke") {
    return std::max<size_t>(1, base / 2);
  }
  return base;
}

inline auto WatchdogTimeoutMs() -> uint64_t {
  return EnvU64("BTREE_WATCHDOG_MS", 30000ULL);
}

inline void PrintTestHeader(const std::string &name, const std::string &extra = "") {
  std::cerr << "[BTREE-TEST] name=" << name << " seed=" << TestSeed() << " profile=" << TestProfile()
            << " watchdog_ms=" << WatchdogTimeoutMs();
  if (!extra.empty()) {
    std::cerr << " " << extra;
  }
  std::cerr << std::endl;
}

/**
 * Deterministic small PRNG wrapper.  std::uniform_int_distribution is
 * deliberately avoided so the same seed yields the same sequence across
 * standard-library implementations (the tiny modulo bias is irrelevant here).
 */
class TestRng {
 public:
  explicit TestRng(uint64_t seed = TestSeed()) : state_(seed == 0 ? 0x9e3779b97f4a7c15ULL : seed) {}

  auto NextU64() -> uint64_t {
    state_ += 0x9e3779b97f4a7c15ULL;
    uint64_t z = state_;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  auto UniformBelow(uint64_t bound) -> uint64_t { return bound == 0 ? 0 : NextU64() % bound; }

  auto UniformInt(int64_t low, int64_t high) -> int64_t {
    if (high <= low) {
      return low;
    }
    const uint64_t span = static_cast<uint64_t>(high - low) + 1ULL;
    return low + static_cast<int64_t>(UniformBelow(span));
  }

  auto Chance(uint32_t numerator, uint32_t denominator = 100) -> bool {
    return UniformBelow(denominator) < numerator;
  }

  template <typename T>
  void Shuffle(std::vector<T> *items) {
    for (size_t i = items->size(); i > 1; --i) {
      const size_t j = static_cast<size_t>(UniformBelow(i));
      std::swap((*items)[i - 1], (*items)[j]);
    }
  }

 private:
  uint64_t state_;
};

/** Reusable barrier for a fixed number of participating test threads. */
class TestBarrier {
 public:
  explicit TestBarrier(size_t parties) : parties_(parties) {}

  void Wait() {
    if (parties_ <= 1) {
      return;
    }
    std::unique_lock<std::mutex> lock(mutex_);
    const uint64_t generation = generation_;
    if (++arrived_ == parties_) {
      arrived_ = 0;
      ++generation_;
      cv_.notify_all();
      return;
    }
    cv_.wait(lock, [&] { return generation_ != generation; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  const size_t parties_;
  size_t arrived_{0};
  uint64_t generation_{0};
};

/** Thread-safe collection of test errors; workers must not call gtest ASSERT/EXPECT directly. */
class FailureSink {
 public:
  void Add(const std::string &message) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++count_;
    if (messages_.size() < 64) {
      messages_.push_back(message);
    }
  }

  auto ok() const -> bool {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_ == 0;
  }

  auto Count() const -> size_t {
    std::lock_guard<std::mutex> lock(mutex_);
    return count_;
  }

  auto Dump() const -> std::string {
    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream out;
    out << "seed=" << TestSeed() << " profile=" << TestProfile() << " worker failures=" << count_ << "\n";
    for (const auto &message : messages_) {
      out << "  " << message << "\n";
    }
    if (count_ > messages_.size()) {
      out << "  ... " << (count_ - messages_.size()) << " more failures suppressed\n";
    }
    return out.str();
  }

 private:
  mutable std::mutex mutex_;
  size_t count_{0};
  std::vector<std::string> messages_;
};

/**
 * Per-thread watchdog.
 *
 * Every participating worker holds a WatchdogToken and calls Tick() after
 * completing at least one observable operation.  If any registered thread
 * makes no progress for timeout_ms, the monitor writes diagnostics and exits
 * with status 2.  _Exit is intentional: a deadlocked process must not be able
 * to hang an outer CI timeout, and gtest must observe a non-zero exit.
 */
class ProgressWatchdog {
 public:
  class Token {
   public:
    Token() = default;
    Token(const Token &) = delete;
    auto operator=(const Token &) -> Token & = delete;
    Token(Token &&other) noexcept : owner_(other.owner_), id_(other.id_) {
      other.owner_ = nullptr;
      other.id_ = 0;
    }
    auto operator=(Token &&other) noexcept -> Token & {
      if (this != &other) {
        if (owner_ != nullptr) {
          owner_->UnregisterThread(id_);
        }
        owner_ = other.owner_;
        id_ = other.id_;
        other.owner_ = nullptr;
        other.id_ = 0;
      }
      return *this;
    }
    ~Token() {
      if (owner_ != nullptr) {
        owner_->UnregisterThread(id_);
      }
    }

    void Tick() {
      if (owner_ != nullptr) {
        owner_->Tick(id_);
      }
    }

    void SetStage(const std::string &stage) {
      if (owner_ != nullptr) {
        owner_->SetStage(id_, stage);
      }
    }

   private:
    friend class ProgressWatchdog;
    Token(ProgressWatchdog *owner, size_t id) : owner_(owner), id_(id) {}
    ProgressWatchdog *owner_{nullptr};
    size_t id_{0};
  };

  explicit ProgressWatchdog(std::string label, uint64_t timeout_ms = WatchdogTimeoutMs())
      : label_(std::move(label)), timeout_ms_(timeout_ms == 0 ? 30000ULL : timeout_ms) {
    slots_ = std::make_unique<Slot[]>(kMaxThreads);
    monitor_ = std::thread([this] { Monitor(); });
  }

  ProgressWatchdog(const ProgressWatchdog &) = delete;
  auto operator=(const ProgressWatchdog &) -> ProgressWatchdog & = delete;

  ~ProgressWatchdog() {
    stop_.store(true, std::memory_order_release);
    cv_.notify_all();
    if (monitor_.joinable()) {
      monitor_.join();
    }
  }

  auto Register(const std::string &name) -> Token {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_count_ >= kMaxThreads) {
      std::cerr << "[BTREE-WATCHDOG] too many registered threads (max " << kMaxThreads << ")" << std::endl;
      std::abort();
    }
    const size_t id = slot_count_++;
    slots_[id].name = name;
    slots_[id].stage.clear();
    slots_[id].last_tick_ms.store(SteadyNowMs(), std::memory_order_relaxed);
    slots_[id].active = true;
    return Token(this, id);
  }

 private:
  static constexpr size_t kMaxThreads = 64;

  struct Slot {
    Slot() : name(), stage(), last_tick_ms(0), active(false) {}
    std::string name;
    std::string stage;
    std::atomic<uint64_t> last_tick_ms;
    bool active;
  };

  void Tick(size_t id) {
    if (id < kMaxThreads) {
      slots_[id].last_tick_ms.store(SteadyNowMs(), std::memory_order_relaxed);
    }
  }

  void SetStage(size_t id, const std::string &stage) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id < slot_count_) {
      slots_[id].stage = stage;
    }
  }

  void UnregisterThread(size_t id) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (id < slot_count_) {
      slots_[id].active = false;
    }
  }

  void Monitor() {
    while (true) {
      std::unique_lock<std::mutex> lock(mutex_);
      if (cv_.wait_for(lock, std::chrono::milliseconds(50), [&] { return stop_.load(std::memory_order_acquire); })) {
        return;
      }
      const uint64_t now = SteadyNowMs();
      for (size_t i = 0; i < slot_count_; ++i) {
        const auto &slot = slots_[i];
        if (!slot.active) {
          continue;
        }
        const uint64_t last = slot.last_tick_ms.load(std::memory_order_relaxed);
        if (now <= last || now - last <= timeout_ms_) {
          continue;
        }
        std::ostringstream out;
        out << "\n[BTREE-WATCHDOG] TIMEOUT label=" << label_ << " seed=" << TestSeed()
            << " elapsed_without_progress_ms=" << (now - last) << " timeout_ms=" << timeout_ms_ << "\n";
        for (size_t j = 0; j < slot_count_; ++j) {
          const auto &candidate = slots_[j];
          if (!candidate.active) {
            continue;
          }
          const uint64_t candidate_last = candidate.last_tick_ms.load(std::memory_order_relaxed);
          out << "  thread=" << candidate.name << " idle_ms=" << (now > candidate_last ? now - candidate_last : 0)
              << " stage=\"" << candidate.stage << "\"\n";
        }
        lock.unlock();
        std::cerr << out.str();
        std::cerr.flush();
        std::_Exit(2);
      }
    }
  }

  std::string label_;
  uint64_t timeout_ms_;
  std::atomic<bool> stop_{false};
  std::mutex mutex_;
  std::condition_variable cv_;
  size_t slot_count_{0};
  std::unique_ptr<Slot[]> slots_;
  std::thread monitor_;
};

struct ScanResult {
  bool ok{false};
  bool ended{false};
  std::string error;
  std::vector<std::pair<int64_t, RID>> entries;
};

/**
 * Copy one iterator scan into (key, RID) pairs.  It never retains the
 * references returned by operator* across an increment, and it bounds the
 * number of steps so a broken leaf chain/iterator fails rather than hangs.
 */
template <ssize_t NumTombs>
auto ScanTree(IntBPlusTree<NumTombs> &tree, std::optional<int64_t> start_key = std::nullopt,
              size_t max_entries = 200000) -> ScanResult {
  ScanResult result;
  try {
    auto end = tree.End();
    auto iter = start_key.has_value() ? tree.Begin(MakeIntKey(*start_key)) : tree.Begin();
    size_t steps = 0;
    while (iter != end) {
      if (iter.IsEnd()) {
        result.error = "iterator says IsEnd() but does not compare equal to End()";
        return result;
      }
      if (steps >= max_entries) {
        result.error = "scan exceeded max_entries=" + std::to_string(max_entries);
        return result;
      }
      auto entry = *iter;
      result.entries.emplace_back(entry.first.GetAsInteger(), entry.second);
      ++iter;
      ++steps;
    }
    result.ended = iter.IsEnd();
    if (!result.ended) {
      result.error = "iterator stopped at End() but IsEnd() is false";
      return result;
    }
    result.ok = true;
  } catch (const std::exception &ex) {
    result.error = std::string("scan threw std::exception: ") + ex.what();
  } catch (...) {
    result.error = "scan threw an unknown exception";
  }
  return result;
}

inline auto ExpectedFromModel(const ReferenceModel &model, std::optional<int64_t> start_key = std::nullopt)
    -> std::vector<std::pair<int64_t, RID>> {
  std::vector<std::pair<int64_t, RID>> expected;
  auto it = start_key.has_value() ? model.lower_bound(*start_key) : model.begin();
  for (; it != model.end(); ++it) {
    expected.emplace_back(it->first, it->second);
  }
  return expected;
}

/** Exact comparison for stable (quiescent) scans.  Returns an empty string on success. */
inline auto DiffStableScan(const ScanResult &scan, const std::vector<std::pair<int64_t, RID>> &expected)
    -> std::string {
  if (!scan.ok) {
    return "scan error: " + scan.error;
  }
  if (scan.entries.size() != expected.size()) {
    return "scan size=" + std::to_string(scan.entries.size()) + " expected=" + std::to_string(expected.size());
  }
  for (size_t i = 0; i < expected.size(); ++i) {
    if (scan.entries[i].first != expected[i].first || !(scan.entries[i].second == expected[i].second)) {
      std::ostringstream out;
      out << "entry[" << i << "] got (" << scan.entries[i].first << "," << RidToString(scan.entries[i].second)
          << ") expected (" << expected[i].first << "," << RidToString(expected[i].second) << ")";
      return out.str();
    }
  }
  return "";
}

/**
 * Checks a scan made under concurrent modification against the weak-cursor
 * contract (see the test file descriptions):
 *  - terminates normally and yields strictly increasing, unique keys;
 *  - every key is in [min_allowed, max_allowed] and its RID page id encodes
 *    the key (the tests only ever write MakeTestRid(key, version));
 *  - for range scans, every key is >= start_key;
 *  - every permanent anchor >= start (or all anchors for a full scan)
 *    appears exactly once.
 *
 * `anchors` must be sorted ascending.  Dynamic keys may be absent or present.
 */
inline auto DiffWeakScan(const ScanResult &scan, bool has_start, int64_t start_key, int64_t min_allowed,
                         int64_t max_allowed, const std::vector<int64_t> &anchors) -> std::string {
  if (!scan.ok) {
    return "scan error: " + scan.error;
  }
  size_t anchor_pos = 0;
  while (anchor_pos < anchors.size() && has_start && anchors[anchor_pos] < start_key) {
    ++anchor_pos;
  }
  for (size_t i = 0; i < scan.entries.size(); ++i) {
    const auto &[key, rid] = scan.entries[i];
    if (i > 0 && scan.entries[i - 1].first >= key) {
      return "keys not strictly increasing at index " + std::to_string(i) + " (" +
             std::to_string(scan.entries[i - 1].first) + " then " + std::to_string(key) + ")";
    }
    if (has_start && key < start_key) {
      return "range scan returned key " + std::to_string(key) + " < start " + std::to_string(start_key);
    }
    if (key < min_allowed || key > max_allowed) {
      return "scan returned out-of-domain key " + std::to_string(key);
    }
    if (rid.GetPageId() != static_cast<page_id_t>(key)) {
      return "scan returned RID " + RidToString(rid) + " for key " + std::to_string(key);
    }
    if (anchor_pos < anchors.size() && key == anchors[anchor_pos]) {
      ++anchor_pos;
    }
  }
  if (anchor_pos != anchors.size()) {
    return "scan missed permanent anchor " + std::to_string(anchors[anchor_pos]);
  }
  return "";
}

struct TreeCheckReport {
  std::string context;
  size_t root_depth{0};
  size_t internal_pages{0};
  size_t leaf_pages{0};
  size_t reachable_pages{0};
  size_t live_keys{0};
  size_t tombstones{0};
  size_t oversized_pages{0};
  size_t error_count{0};
  std::vector<std::string> errors;

  auto ok() const -> bool { return error_count == 0; }

  auto ToString() const -> std::string {
    std::ostringstream out;
    out << "seed=" << TestSeed() << " ";
    if (!context.empty()) {
      out << "context=" << context << " ";
    }
    out << "depth=" << root_depth << " leaves=" << leaf_pages << " internals=" << internal_pages
        << " reachable=" << reachable_pages << " live=" << live_keys << " tombstones=" << tombstones
        << " oversized(max_size overage)=" << oversized_pages << " errors=" << error_count << "\n";
    for (const auto &error : errors) {
      out << "  - " << error << "\n";
    }
    if (error_count > errors.size()) {
      out << "  ... " << (error_count - errors.size()) << " more errors suppressed\n";
    }
    return out.str();
  }
};

/**
 * Quiescent structural / model / API / pin checker.
 *
 * IMPORTANT: call this only when no concurrent tree operation is in flight
 * (all workers joined, or all workers paused at a barrier after releasing
 * their page guards).  It reads pages and calls public tree APIs without
 * taking the tree's internal locks itself.
 *
 * What it validates:
 *  - header/root sanity, root reachability, DFS parent uniqueness and cycles;
 *  - internal separator ordering and lower/upper-bound routing for every child;
 *  - leaf physical-key ordering, bounds, minimum/maximum occupancy;
 *  - all reachable leaves equal the forward leaf chain, with no cycles;
 *  - tombstone count/capacity, unique valid tombstone indices and no
 *    tombstoned/live double accounting;
 *  - logical model equality, GetValue semantics, IsEmpty, full scan and
 *    representative range scans;
 *  - no residual pin on any reachable page or the header (if still resident).
 *
 * Limitation: with only public BPM APIs there is no way to enumerate pages
 * that are allocated but no longer reachable from root.  Tests that need to
 * prove orphan-page reclamation require a page-allocation/delete spy; the
 * standard B+ tree tests here at least check every reachable page and pin.
 */
template <ssize_t NumTombs>
auto CheckTree(IntBPlusTree<NumTombs> &tree, BufferPoolManager *bpm, const IntTestComparator &comparator,
               const ReferenceModel &model, const std::string &context = "") -> TreeCheckReport {
  TreeCheckReport report;
  report.context = context;
  auto add_error = [&](const std::string &message) {
    ++report.error_count;
    if (report.errors.size() < 48) {
      report.errors.push_back(message);
    }
  };

  if (bpm == nullptr) {
    add_error("BufferPoolManager is null");
    return report;
  }

  const page_id_t header_page_id = tree.GetHeaderPageId();
  if (header_page_id == INVALID_PAGE_ID) {
    add_error("header page id is INVALID");
    return report;
  }

  page_id_t header_root = INVALID_PAGE_ID;
  try {
    auto header_guard = bpm->ReadPage(header_page_id);
    header_root = header_guard.template As<BPlusTreeHeaderPage>()->root_page_id_;
  } catch (const std::exception &ex) {
    add_error(std::string("failed to read header page: ") + ex.what());
    return report;
  } catch (...) {
    add_error("failed to read header page (unknown exception)");
    return report;
  }

  try {
    if (tree.GetRootPageId() != header_root) {
      add_error("GetRootPageId()=" + std::to_string(tree.GetRootPageId()) + " differs from header root=" +
                std::to_string(header_root));
    }
  } catch (const std::exception &ex) {
    add_error(std::string("GetRootPageId() threw: ") + ex.what());
  }

  auto check_pin_zero = [&](page_id_t page_id) {
    const auto pins = bpm->GetPinCount(page_id);
    if (pins.has_value() && *pins != 0) {
      add_error("page " + std::to_string(page_id) + " still has pin_count=" + std::to_string(*pins) +
                " (iterator/guard leaked?)");
    }
  };

  if (header_root == INVALID_PAGE_ID) {
    if (!model.empty()) {
      add_error("header root is INVALID but model has " + std::to_string(model.size()) + " live keys");
    }
    try {
      if (!tree.IsEmpty()) {
        add_error("header root is INVALID but IsEmpty() returns false");
      }
    } catch (const std::exception &ex) {
      add_error(std::string("IsEmpty() threw: ") + ex.what());
    }
    const auto scan = ScanTree(tree, std::nullopt, 2048);
    if (!scan.ok) {
      add_error("empty-tree scan failed: " + scan.error);
    } else if (!scan.entries.empty()) {
      add_error("header root is INVALID but Begin() yielded " + std::to_string(scan.entries.size()) + " entries");
    }
    return report;
  }

  // Physical page capacities, computed from the public page format constants.
  constexpr size_t kKeyBytes = sizeof(GenericKey<8>);
  constexpr size_t kRidBytes = sizeof(RID);
  constexpr size_t kTombCapacity = (NumTombs < 0) ? 0U : static_cast<size_t>(NumTombs);
  constexpr size_t kLeafPhysicalCap =
      (static_cast<size_t>(BUSTUB_PAGE_SIZE) - LEAF_PAGE_HEADER_SIZE - sizeof(size_t) - kTombCapacity * sizeof(size_t)) /
      (kKeyBytes + kRidBytes);
  constexpr size_t kInternalPhysicalCap =
      (static_cast<size_t>(BUSTUB_PAGE_SIZE) - INTERNAL_PAGE_HEADER_SIZE) / (kKeyBytes + sizeof(page_id_t));

  struct Frame {
    page_id_t page_id;
    bool is_root;
    std::optional<IntTestKey> lower;  // inclusive; nullopt = -infinity
    std::optional<IntTestKey> upper;  // exclusive; nullopt = +infinity
    size_t depth;
  };

  std::vector<Frame> stack;
  stack.push_back(Frame{header_root, true, std::nullopt, std::nullopt, 1});
  std::unordered_set<page_id_t> visited;
  std::unordered_set<page_id_t> child_seen;
  std::vector<page_id_t> dfs_leaves;
  std::vector<int64_t> tombstone_probe_keys;
  std::map<int64_t, RID> actual;
  size_t processed_nodes = 0;

  while (!stack.empty()) {
    Frame frame = stack.back();
    stack.pop_back();

    if (frame.page_id == INVALID_PAGE_ID) {
      add_error("encountered INVALID_PAGE_ID while traversing from root");
      continue;
    }
    if (!visited.insert(frame.page_id).second) {
      add_error("page " + std::to_string(frame.page_id) + " reachable more than once (cycle or duplicate child)");
      continue;
    }
    if (++processed_nodes > 1000000) {
      add_error("traversal exceeded 1000000 nodes; aborting structural check");
      break;
    }
    ++report.reachable_pages;
    report.root_depth = std::max(report.root_depth, frame.depth);

    // The guard is intentionally scoped to this iteration; no parent guard is
    // held while reading/pushing children.
    std::vector<Frame> children;
    {
      auto guard = bpm->ReadPage(frame.page_id);
      const auto *base = guard.template As<BPlusTreePage>();

      if (base->IsLeafPage()) {
        const auto *leaf = guard.template As<IntBPlusTreeLeaf<NumTombs>>();
        ++report.leaf_pages;
        dfs_leaves.push_back(frame.page_id);
        const int size = leaf->GetSize();

        if (size < 0 || static_cast<size_t>(size) > kLeafPhysicalCap) {
          add_error("leaf " + std::to_string(frame.page_id) + " has invalid size=" + std::to_string(size) +
                    " physical_cap=" + std::to_string(kLeafPhysicalCap));
          continue;
        }
        if (size == 0) {
          add_error("reachable leaf " + std::to_string(frame.page_id) + " has size 0");
          continue;
        }
        if (!frame.is_root && size < leaf->GetMinSize()) {
          add_error("non-root leaf " + std::to_string(frame.page_id) + " underfull size=" + std::to_string(size) +
                    " min=" + std::to_string(leaf->GetMinSize()));
        }
        if (size > leaf->GetMaxSize()) {
          ++report.oversized_pages;
        }

        for (int i = 0; i < size; ++i) {
          if (i > 0 && comparator(leaf->KeyAt(i - 1), leaf->KeyAt(i)) >= 0) {
            add_error("leaf " + std::to_string(frame.page_id) + " keys not strictly increasing at index " +
                      std::to_string(i));
          }
          if (frame.lower.has_value() && comparator(leaf->KeyAt(i), *frame.lower) < 0) {
            add_error("leaf " + std::to_string(frame.page_id) + " key " +
                      std::to_string(leaf->KeyAt(i).GetAsInteger()) + " below separator lower bound");
          }
          if (frame.upper.has_value() && comparator(leaf->KeyAt(i), *frame.upper) >= 0) {
            add_error("leaf " + std::to_string(frame.page_id) + " key " +
                      std::to_string(leaf->KeyAt(i).GetAsInteger()) + " at/above separator upper bound");
          }
        }

        const size_t num_tombs = leaf->GetNumTombstones();
        const auto tomb_keys = leaf->GetTombstones();
        if (num_tombs != tomb_keys.size()) {
          add_error("leaf " + std::to_string(frame.page_id) + " GetNumTombstones()=" + std::to_string(num_tombs) +
                    " differs from GetTombstones().size()=" + std::to_string(tomb_keys.size()));
        }
        if (kTombCapacity == 0) {
          if (num_tombs != 0 || !tomb_keys.empty()) {
            add_error("leaf " + std::to_string(frame.page_id) + " has tombstones=" + std::to_string(num_tombs) +
                      " in NumTombs=" + std::to_string(static_cast<long long>(NumTombs)) + " (must be 0)");
          }
        } else if (num_tombs > kTombCapacity || num_tombs > static_cast<size_t>(size)) {
          add_error("leaf " + std::to_string(frame.page_id) + " tombstone count=" + std::to_string(num_tombs) +
                    " exceeds capacity=" + std::to_string(kTombCapacity));
        }

        std::set<int> tomb_indices;
        std::unordered_set<int64_t> seen_tomb_keys;
        for (const auto &tomb_key : tomb_keys) {
          const int64_t tomb_int = tomb_key.GetAsInteger();
          tombstone_probe_keys.push_back(tomb_int);
          if (!seen_tomb_keys.insert(tomb_int).second) {
            add_error("leaf " + std::to_string(frame.page_id) + " has duplicate tombstone key " +
                      std::to_string(tomb_int));
          }
          int matched_index = -1;
          for (int i = 0; i < size; ++i) {
            if (comparator(leaf->KeyAt(i), tomb_key) == 0) {
              matched_index = i;
              break;
            }
          }
          if (matched_index < 0) {
            add_error("leaf " + std::to_string(frame.page_id) + " tombstone key " + std::to_string(tomb_int) +
                      " is not a physical key in that leaf");
          } else {
            if (!tomb_indices.insert(matched_index).second) {
              add_error("leaf " + std::to_string(frame.page_id) + " has multiple tombstones for physical index " +
                        std::to_string(matched_index));
            }
            if (!leaf->IsTombstoned(matched_index)) {
              add_error("leaf " + std::to_string(frame.page_id) + " GetTombstones() key " +
                        std::to_string(tomb_int) + " does not report IsTombstoned()");
            }
          }
        }

        for (int i = 0; i < size; ++i) {
          const bool marked = leaf->IsTombstoned(i);
          if (marked != (tomb_indices.count(i) != 0)) {
            add_error("leaf " + std::to_string(frame.page_id) + " IsTombstoned(" + std::to_string(i) +
                      ") disagrees with GetTombstones()");
          }
          if (marked) {
            ++report.tombstones;
            continue;
          }
          const int64_t key = leaf->KeyAt(i).GetAsInteger();
          const RID value = leaf->ValueAt(i);
          if (!actual.emplace(key, value).second) {
            add_error("duplicate live key " + std::to_string(key) + " across reachable leaves");
          }
        }
      } else {
        const auto *internal = guard.template As<IntBPlusTreeInternal>();
        ++report.internal_pages;
        const int size = internal->GetSize();
        if (size <= 0 || static_cast<size_t>(size) > kInternalPhysicalCap) {
          add_error("internal page " + std::to_string(frame.page_id) + " has invalid size=" + std::to_string(size) +
                    " physical_cap=" + std::to_string(kInternalPhysicalCap));
          continue;
        }
        if (frame.is_root) {
          if (size < 2) {
            add_error("root internal page " + std::to_string(frame.page_id) + " has only " + std::to_string(size) +
                      " child(ren); root shrink did not complete");
          }
        } else if (size < internal->GetMinSize()) {
          add_error("non-root internal page " + std::to_string(frame.page_id) + " underfull size=" +
                    std::to_string(size) + " min=" + std::to_string(internal->GetMinSize()));
        }
        if (size > internal->GetMaxSize()) {
          ++report.oversized_pages;
        }

        std::vector<page_id_t> child_ids(static_cast<size_t>(size));
        std::vector<IntTestKey> separators(static_cast<size_t>(size));
        for (int i = 0; i < size; ++i) {
          child_ids[static_cast<size_t>(i)] = internal->ValueAt(i);
          if (i > 0) {
            separators[static_cast<size_t>(i)] = internal->KeyAt(i);
          }
        }
        for (int i = 1; i < size; ++i) {
          const auto &separator = separators[static_cast<size_t>(i)];
          if (i >= 2 && comparator(separators[static_cast<size_t>(i - 1)], separator) >= 0) {
            add_error("internal page " + std::to_string(frame.page_id) + " separators not strictly increasing at " +
                      std::to_string(i));
          }
          if (frame.lower.has_value() && comparator(separator, *frame.lower) < 0) {
            add_error("internal page " + std::to_string(frame.page_id) + " separator " + std::to_string(i) +
                      " below parent lower bound");
          }
          if (frame.upper.has_value() && comparator(separator, *frame.upper) >= 0) {
            add_error("internal page " + std::to_string(frame.page_id) + " separator " + std::to_string(i) +
                      " at/above parent upper bound");
          }
        }

        for (int i = 0; i < size; ++i) {
          const page_id_t child_id = child_ids[static_cast<size_t>(i)];
          if (child_id == INVALID_PAGE_ID) {
            add_error("internal page " + std::to_string(frame.page_id) + " has INVALID child at index " +
                      std::to_string(i));
            continue;
          }
          if (child_id == frame.page_id) {
            add_error("internal page " + std::to_string(frame.page_id) + " points to itself");
            continue;
          }
          if (!child_seen.insert(child_id).second) {
            add_error("child page " + std::to_string(child_id) + " is referenced by more than one parent/entry");
          }
          std::optional<IntTestKey> child_lower = frame.lower;
          std::optional<IntTestKey> child_upper = frame.upper;
          if (i > 0) {
            child_lower = separators[static_cast<size_t>(i)];
          }
          if (i + 1 < size) {
            child_upper = separators[static_cast<size_t>(i + 1)];
          }
          if (child_lower.has_value() && child_upper.has_value() &&
              comparator(*child_lower, *child_upper) >= 0) {
            add_error("child " + std::to_string(child_id) + " has empty/invalid key range");
          }
          children.push_back(Frame{child_id, false, child_lower, child_upper, frame.depth + 1});
        }
      }
    }

    // Reverse push so child 0 (leftmost) is visited first.
    for (auto it = children.rbegin(); it != children.rend(); ++it) {
      stack.push_back(*it);
    }
  }

  report.live_keys = actual.size();

  // Leaf chain must match the DFS leaf order exactly.
  std::vector<page_id_t> chain;
  if (!dfs_leaves.empty()) {
    std::unordered_set<page_id_t> chain_seen;
    page_id_t current = dfs_leaves.front();
    const size_t chain_limit = dfs_leaves.size() + report.reachable_pages + 16;
    while (current != INVALID_PAGE_ID) {
      if (chain.size() > chain_limit) {
        add_error("leaf chain did not terminate within " + std::to_string(chain_limit) + " steps");
        break;
      }
      if (!chain_seen.insert(current).second) {
        add_error("leaf chain contains a cycle at page " + std::to_string(current));
        break;
      }
      chain.push_back(current);
      if (visited.find(current) == visited.end()) {
        add_error("leaf chain page " + std::to_string(current) + " is not reachable from root");
      }
      auto guard = bpm->ReadPage(current);
      const auto *base = guard.template As<BPlusTreePage>();
      if (!base->IsLeafPage()) {
        add_error("leaf chain reached non-leaf page " + std::to_string(current));
        break;
      }
      current = guard.template As<IntBPlusTreeLeaf<NumTombs>>()->GetNextPageId();
    }
  }
  if (chain != dfs_leaves) {
    add_error("leaf chain differs from DFS leaf order (chain size=" + std::to_string(chain.size()) +
              " dfs size=" + std::to_string(dfs_leaves.size()) + ")");
  }

  // Pin check: GetPinCount returns nullopt for an evicted page (no pin);
  // any resident page with a non-zero count is a leaked guard/iterator.
  check_pin_zero(header_page_id);
  for (const page_id_t page_id : visited) {
    check_pin_zero(page_id);
  }

  // Logical model comparison.
  if (actual.size() != model.size()) {
    add_error("live key count=" + std::to_string(actual.size()) + " differs from model size=" +
              std::to_string(model.size()));
  }
  size_t printed_diffs = 0;
  for (const auto &[key, expected_rid] : model) {
    const auto it = actual.find(key);
    if (it == actual.end()) {
      if (printed_diffs++ < 8) {
        add_error("model key " + std::to_string(key) + " is missing from tree");
      }
    } else if (!(it->second == expected_rid)) {
      if (printed_diffs++ < 8) {
        add_error("model key " + std::to_string(key) + " expected RID " + RidToString(expected_rid) + " got " +
                  RidToString(it->second));
      }
    }
  }
  for (const auto &[key, rid] : actual) {
    if (model.find(key) == model.end()) {
      if (printed_diffs++ < 8) {
        add_error("unexpected live key " + std::to_string(key) + " with RID " + RidToString(rid));
      }
    }
  }
  if (printed_diffs > 8) {
    add_error("... " + std::to_string(printed_diffs - 8) + " additional model differences suppressed");
  }

  // Public point-query semantics.
  const RID sentinel_rid(-2147483647, 0xdeadbeefU);
  bool is_empty_result = false;
  try {
    is_empty_result = tree.IsEmpty();
  } catch (const std::exception &ex) {
    add_error(std::string("IsEmpty() threw: ") + ex.what());
  }
  if (is_empty_result != model.empty()) {
    add_error(std::string("IsEmpty()=") + (is_empty_result ? "true" : "false") + " but model.empty()=" +
              (model.empty() ? "true" : "false"));
  }

  size_t api_errors = 0;
  for (const auto &[key, expected_rid] : model) {
    std::vector<RID> result(1, sentinel_rid);
    const bool found = tree.GetValue(MakeIntKey(key), &result);
    if (!found || result.size() != 1 || !(result[0] == expected_rid)) {
      if (api_errors++ < 8) {
        add_error("GetValue(" + std::to_string(key) + ") wrong: found=" + (found ? "true" : "false") +
                  " size=" + std::to_string(result.size()) +
                  (result.empty() ? "" : " rid=" + RidToString(result[0])) + " expected=" + RidToString(expected_rid));
      }
    }
  }
  if (api_errors > 8) {
    add_error("... " + std::to_string(api_errors - 8) + " additional GetValue(present) failures suppressed");
  }

  size_t absent_errors = 0;
  auto check_absent = [&](int64_t key, const char *reason) {
    if (model.find(key) != model.end()) {
      return;
    }
    std::vector<RID> result(1, sentinel_rid);
    const bool found = tree.GetValue(MakeIntKey(key), &result);
    if (found || !result.empty()) {
      if (absent_errors++ < 8) {
        add_error(std::string("GetValue(") + std::to_string(key) + ") expected absent (" + reason + "), got found=" +
                  (found ? "true" : "false") + " size=" + std::to_string(result.size()) +
                  (result.empty() ? "" : " rid=" + RidToString(result[0])));
      }
    }
  };
  for (const int64_t key : tombstone_probe_keys) {
    check_absent(key, "tombstoned key");
  }
  if (!model.empty()) {
    const int64_t min_key = model.begin()->first;
    const int64_t max_key = model.rbegin()->first;
    if (min_key > (std::numeric_limits<int64_t>::min)()) {
      check_absent(min_key - 1, "below min key");
    }
    if (max_key < (std::numeric_limits<int64_t>::max)()) {
      check_absent(max_key + 1, "above max key");
    }
  }
  for (int64_t probe = -2; probe < 32; ++probe) {
    check_absent(probe, "missing probe key");
  }
  if (absent_errors > 8) {
    add_error("... " + std::to_string(absent_errors - 8) + " additional GetValue(absent) failures suppressed");
  }

  // Full scan and representative range scans in the quiescent state.
  const size_t max_scan_entries = std::max<size_t>(4096, model.size() * 4 + 1024);
  {
    const auto scan = ScanTree(tree, std::nullopt, max_scan_entries);
    const std::string diff = DiffStableScan(scan, ExpectedFromModel(model));
    if (!diff.empty()) {
      add_error("full iterator scan: " + diff);
    }
  }
  if (!model.empty()) {
    const int64_t first_key = model.begin()->first;
    const auto first_expected = ExpectedFromModel(model, first_key);
    const auto first_scan = ScanTree(tree, first_key, max_scan_entries);
    const std::string first_diff = DiffStableScan(first_scan, first_expected);
    if (!first_diff.empty()) {
      add_error("Begin(min_key) scan: " + first_diff);
    }

    auto middle = model.begin();
    std::advance(middle, static_cast<long>(model.size() / 2));
    const auto middle_expected = ExpectedFromModel(model, middle->first);
    const auto middle_scan = ScanTree(tree, middle->first, max_scan_entries);
    const std::string middle_diff = DiffStableScan(middle_scan, middle_expected);
    if (!middle_diff.empty()) {
      add_error("Begin(middle_key) scan: " + middle_diff);
    }
  }

  // Re-check pins after all scans (iterators are destroyed on return).
  check_pin_zero(header_page_id);
  for (const page_id_t page_id : visited) {
    check_pin_zero(page_id);
  }

  return report;
}

}  // namespace bustub
