//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// btree_bench.cpp
//
// Identification: tools/btree_bench/btree_bench.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// Reproducible concurrent B+Tree benchmark harness.
//
// This file intentionally only uses the public BPlusTree/BufferPoolManager API.
// It exercises point lookups, inserts, removes (including tombstone resurrect
// and duplicate-insert paths), and range scans concurrently.
//
// Key-space plan
// --------------
// * Keys are integers in [0, keys). Every key is initially inserted with
//   RID(page_id=key, slot_num=key).
// * Anchor keys (key % 16 == 0) are never modified. Point reads and scans must
//   always find them with their initial RID.
// * hot_live keys (up to 8 non-anchor keys near the top of the domain) are
//   never deleted. Writers hammer them with duplicate Insert calls (which must
//   return false), while readers require the initial RID.
// * hot_churn keys (up to 8 further non-anchor keys) are shared only by
//   --distribution hotspot writers. Those writers race Remove/Insert on these
//   keys, so readers may observe either absence or a legal RID shape.
// * All remaining keys are regular. For non-hotspot distributions, write
//   threads partition regular_keys into disjoint contiguous ownership chunks
//   and maintain a local model of each key (live-initial / live-alt / absent).
//   The model is verified after every round with point lookups and a full
//   iterator walk. This is deliberately outside the timed region.
//
// Distribution semantics
// ----------------------
// * uniform:     uniform key over the whole domain (writers: within shard)
// * zipf:        Zipf(1/(rank+1)^s) over the whole domain (writers: rank in
//                their owned regular-key shard); --zipf-s controls s.
// * sequential:  per-role-thread sequential cursors over the key domain; for
//                scans the cursor advances by scan_length (or keys/16).
// * hotspot:     readers/scans draw from hot_live/hot_churn. Writers hammer
//                shared hot_live duplicate inserts and race on hot_churn keys.
//                Regular keys are left untouched in this distribution.
//
// Validation and failure reporting
// --------------------------------
// All RID/key/order checks and terminal reconciliation are performed by the
// harness. An unexpected result is recorded with the round, stream seed, and
// key; the process writes JSON (if requested) and exits non-zero. Latency is
// measured with steady_clock::now() around the public operation and validation
// code, using a thread-local log-linear histogram (four sub-buckets per
// octave; percentile estimates are bucket midpoints). Timing/validation
// overhead is therefore included and the reported percentiles are approximate;
// max is exact. Histogram memory is O(threads), not O(ops).
//
// Concurrency mode
// ----------------
// --concurrency-mode sets BUSTUB_BTREE_CONCURRENCY_MODE before constructing
// the tree. If omitted, the inherited environment is left untouched and its
// raw value is reported. Setting the environment is cooperative: the tree
// implementation decides what an unknown/unset value means.
//
// --pin-cpus is accepted for command-line compatibility but is not applied by
// this harness; use an external taskset/cpuset wrapper if CPU pinning is
// desired. This is reported explicitly in JSON metadata.
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "buffer/buffer_pool_manager.h"
#include "common/config.h"
#include "common/rid.h"
#include "fmt/format.h"
#include "storage/disk/disk_manager_memory.h"
#include "storage/index/b_plus_tree.h"
#include "storage/index/generic_key.h"
#include "test_util.h"  // NOLINT

namespace bustub {
namespace {

using Clock = std::chrono::steady_clock;
using Key = GenericKey<8>;
using BenchValue = RID;
using Comparator = GenericComparator<8>;

constexpr const char *kConcurrencyEnv = "BUSTUB_BTREE_CONCURRENCY_MODE";
constexpr uint64_t kAnchorStride = 16;
constexpr size_t kMaxStoredErrors = 64;
constexpr size_t kLatencyBuckets = 257;

// ---------------------------------------------------------------------------
// Deterministic RNG (SplitMix64), independent of <random> distributions.
// ---------------------------------------------------------------------------

class Rng {
 public:
  explicit Rng(uint64_t seed = 0) : state_(seed) {}

  static auto Mix(uint64_t z) -> uint64_t {
    z += 0x9e3779b97f4a7c15ULL;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  auto Next() -> uint64_t {
    state_ += 0x9e3779b97f4a7c15ULL;
    uint64_t z = state_;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  // Unbiased-ish bounded draw using rejection; fine for benchmark workloads.
  auto Below(size_t bound) -> size_t {
    if (bound <= 1) {
      return 0;
    }
    const uint64_t b = static_cast<uint64_t>(bound);
    const uint64_t threshold = (0ULL - b) % b;
    while (true) {
      const uint64_t r = Next();
      if (r >= threshold) {
        return static_cast<size_t>(r % b);
      }
    }
  }

  auto UnitDouble() -> double {
    // 53 random bits mapped into [0, 1).
    return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0);
  }

 private:
  uint64_t state_;
};

auto RoundSeed(uint64_t base_seed, size_t round) -> uint64_t {
  return Rng::Mix(base_seed ^ (0xd1b54a32d192ed03ULL * static_cast<uint64_t>(round + 1)));
}

auto StreamSeed(uint64_t round_seed, uint64_t stream) -> uint64_t {
  return Rng::Mix(round_seed + 0x9e3779b97f4a7c15ULL * (stream + 1));
}

auto MakeRandomSeed() -> uint64_t {
  std::random_device rd;
  uint64_t a = static_cast<uint64_t>(rd());
  uint64_t b = static_cast<uint64_t>(rd());
  uint64_t c = static_cast<uint64_t>(rd());
  const uint64_t t = static_cast<uint64_t>(Clock::now().time_since_epoch().count());
  return Rng::Mix((a << 32) ^ b ^ (c << 17) ^ t);
}

// ---------------------------------------------------------------------------
// Small parsing / formatting helpers.
// ---------------------------------------------------------------------------

auto ParseU64(const std::string &text, uint64_t *out) -> bool {
  if (out == nullptr || text.empty()) {
    return false;
  }
  uint64_t value = 0;
  for (const char ch : text) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10ULL) {
      return false;
    }
    value = value * 10ULL + digit;
  }
  *out = value;
  return true;
}

auto ParseU64HexOrDec(const std::string &text, uint64_t *out) -> bool {
  if (out == nullptr || text.empty()) {
    return false;
  }
  if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
    uint64_t value = 0;
    for (size_t i = 2; i < text.size(); ++i) {
      const char ch = text[i];
      uint64_t digit = 0;
      if (ch >= '0' && ch <= '9') {
        digit = static_cast<uint64_t>(ch - '0');
      } else if (ch >= 'a' && ch <= 'f') {
        digit = static_cast<uint64_t>(ch - 'a' + 10);
      } else if (ch >= 'A' && ch <= 'F') {
        digit = static_cast<uint64_t>(ch - 'A' + 10);
      } else {
        return false;
      }
      if (value > (std::numeric_limits<uint64_t>::max() - digit) / 16ULL) {
        return false;
      }
      value = value * 16ULL + digit;
    }
    *out = value;
    return true;
  }
  return ParseU64(text, out);
}

auto ParseInt(const std::string &text, int *out) -> bool {
  if (out == nullptr || text.empty()) {
    return false;
  }
  size_t pos = 0;
  bool neg = false;
  if (text[0] == '-' || text[0] == '+') {
    neg = text[0] == '-';
    pos = 1;
    if (pos == text.size()) {
      return false;
    }
  }
  uint64_t magnitude = 0;
  if (!ParseU64(text.substr(pos), &magnitude)) {
    return false;
  }
  if (neg) {
    if (magnitude > static_cast<uint64_t>(std::numeric_limits<int>::max()) + 1ULL) {
      return false;
    }
    *out = static_cast<int>(-static_cast<int64_t>(magnitude));
  } else {
    if (magnitude > static_cast<uint64_t>(std::numeric_limits<int>::max())) {
      return false;
    }
    *out = static_cast<int>(magnitude);
  }
  return true;
}

auto ParseDouble(const std::string &text, double *out) -> bool {
  if (out == nullptr || text.empty()) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const double value = std::strtod(text.c_str(), &end);
  if (errno != 0 || end == text.c_str() || *end != '\0' || !std::isfinite(value)) {
    return false;
  }
  *out = value;
  return true;
}

auto FormatDouble(double value, int precision = 6) -> std::string {
  if (!std::isfinite(value)) {
    value = 0.0;
  }
  std::ostringstream out;
  out << std::fixed << std::setprecision(precision) << value;
  return out.str();
}

auto Hex64(uint64_t value) -> std::string { return fmt::format("0x{:016x}", value); }

auto JsonEscape(const std::string &text) -> std::string {
  std::string out;
  out.reserve(text.size() + 8);
  for (const unsigned char ch : text) {
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (ch < 0x20) {
          out += fmt::format("\\u{:04x}", static_cast<unsigned int>(ch));
        } else {
          out.push_back(static_cast<char>(ch));
        }
        break;
    }
  }
  return out;
}

void WriteJsonString(std::ostream &os, const std::string &text) { os << '"' << JsonEscape(text) << '"'; }

auto NowNs() -> int64_t {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

auto UtcNow() -> std::string {
  const std::time_t now = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &now);
#else
  gmtime_r(&now, &tm);
#endif
  char buffer[32];
  if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
    return "unknown";
  }
  return std::string(buffer);
}

auto RunCommandFirstLine(const std::string &command) -> std::string {
#ifdef _WIN32
  FILE *pipe = _popen(command.c_str(), "r");
#else
  FILE *pipe = popen(command.c_str(), "r");
#endif
  if (pipe == nullptr) {
    return "unknown";
  }
  char buffer[512];
  std::string line;
  if (std::fgets(buffer, sizeof(buffer), pipe) != nullptr) {
    line = buffer;
  }
#ifdef _WIN32
  _pclose(pipe);
#else
  pclose(pipe);
#endif
  while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
    line.pop_back();
  }
  return line.empty() ? "unknown" : line;
}

auto GetEnvString(const char *name) -> std::string {
  const char *value = std::getenv(name);
  return value == nullptr ? std::string() : std::string(value);
}

auto SetEnvString(const char *name, const std::string &value) -> bool {
#ifdef _WIN32
  return _putenv_s(name, value.c_str()) == 0;
#else
  return setenv(name, value.c_str(), 1) == 0;
#endif
}

auto ShellQuote(const std::string &arg) -> std::string {
  std::string out = "'";
  for (const char ch : arg) {
    if (ch == '\'') {
      out += "'\\''";
    } else {
      out.push_back(ch);
    }
  }
  out += "'";
  return out;
}

auto JoinCommand(const std::vector<std::string> &args) -> std::string {
  std::string out;
  for (size_t i = 0; i < args.size(); ++i) {
    if (i != 0) {
      out += ' ';
    }
    out += ShellQuote(args[i]);
  }
  return out;
}

// ---------------------------------------------------------------------------
// Zipf CDF sampler.
// ---------------------------------------------------------------------------

class ZipfSampler {
 public:
  ZipfSampler(size_t count, double s) : cdf_(count, 0.0) {
    double sum = 0.0;
    for (size_t i = 0; i < count; ++i) {
      double weight = 1.0;
      if (s != 0.0) {
        weight = std::pow(static_cast<double>(i + 1), -s);
      }
      sum += weight;
      cdf_[i] = sum;
    }
    if (cdf_.empty()) {
      return;
    }
    if (sum <= 0.0 || !std::isfinite(sum)) {
      // Degenerate fallback: uniform CDF.
      for (size_t i = 0; i < count; ++i) {
        cdf_[i] = static_cast<double>(i + 1);
      }
    }
  }

  auto Sample(Rng &rng) const -> size_t {
    if (cdf_.empty()) {
      return 0;
    }
    const double target = rng.UnitDouble() * cdf_.back();
    const auto it = std::upper_bound(cdf_.begin(), cdf_.end(), target);
    if (it == cdf_.end()) {
      return cdf_.size() - 1;
    }
    return static_cast<size_t>(it - cdf_.begin());
  }

 private:
  std::vector<double> cdf_;
};

// ---------------------------------------------------------------------------
// Key classes and key plan.
// ---------------------------------------------------------------------------

enum class KeyClass : uint8_t { Regular = 0, Anchor = 1, HotLive = 2, HotChurn = 3 };

auto KeyClassJsonName(KeyClass cls) -> const char * {
  switch (cls) {
    case KeyClass::Regular:
      return "regular";
    case KeyClass::Anchor:
      return "anchor";
    case KeyClass::HotLive:
      return "hot_live";
    case KeyClass::HotChurn:
      return "hot_churn";
  }
  return "unknown";
}

struct KeyPlan {
  size_t keys = 0;
  std::vector<KeyClass> classes;
  std::vector<int64_t> regular_keys;
  std::vector<int64_t> hot_live_keys;
  std::vector<int64_t> hot_churn_keys;
  size_t anchor_count = 0;
};

auto BuildKeyPlan(size_t keys) -> KeyPlan {
  KeyPlan plan;
  plan.keys = keys;
  plan.classes.assign(keys, KeyClass::Regular);

  for (size_t key = 0; key < keys; key += static_cast<size_t>(kAnchorStride)) {
    plan.classes[key] = KeyClass::Anchor;
    ++plan.anchor_count;
  }

  size_t hot_count = keys / 32;
  if (hot_count < 1) {
    hot_count = 1;
  }
  if (hot_count > 8) {
    hot_count = 8;
  }

  for (int64_t key = static_cast<int64_t>(keys) - 1;
       key >= 0 && plan.hot_live_keys.size() < hot_count; --key) {
    const size_t idx = static_cast<size_t>(key);
    if (plan.classes[idx] == KeyClass::Regular) {
      plan.classes[idx] = KeyClass::HotLive;
      plan.hot_live_keys.push_back(key);
    }
  }
  std::reverse(plan.hot_live_keys.begin(), plan.hot_live_keys.end());

  for (int64_t key = static_cast<int64_t>(keys) - 1;
       key >= 0 && plan.hot_churn_keys.size() < hot_count; --key) {
    const size_t idx = static_cast<size_t>(key);
    if (plan.classes[idx] == KeyClass::Regular) {
      plan.classes[idx] = KeyClass::HotChurn;
      plan.hot_churn_keys.push_back(key);
    }
  }
  std::reverse(plan.hot_churn_keys.begin(), plan.hot_churn_keys.end());

  for (size_t key = 0; key < keys; ++key) {
    if (plan.classes[key] == KeyClass::Regular) {
      plan.regular_keys.push_back(static_cast<int64_t>(key));
    }
  }
  return plan;
}

auto MakeKey(int64_t key) -> Key {
  Key out;
  out.SetFromInteger(key);
  return out;
}

auto InitialRid(int64_t key) -> RID {
  return RID(static_cast<page_id_t>(key), static_cast<uint32_t>(key));
}

auto AltRid(int64_t key, size_t keys) -> RID {
  return RID(static_cast<page_id_t>(key),
             static_cast<uint32_t>(static_cast<uint64_t>(key) + static_cast<uint64_t>(keys)));
}

auto ExpectedRid(int64_t key, size_t keys, uint8_t state) -> RID {
  if (state == 2) {
    return AltRid(key, keys);
  }
  return InitialRid(key);
}

auto ValidMutableRid(int64_t key, const RID &rid, size_t keys) -> bool {
  if (rid.GetPageId() != static_cast<page_id_t>(key)) {
    return false;
  }
  const uint32_t slot = rid.GetSlotNum();
  const uint32_t initial_slot = static_cast<uint32_t>(key);
  const uint32_t alt_slot = static_cast<uint32_t>(static_cast<uint64_t>(key) + static_cast<uint64_t>(keys));
  return slot == initial_slot || slot == alt_slot;
}

auto RidToString(const RID &rid) -> std::string {
  return fmt::format("(page={},slot={})", rid.GetPageId(), rid.GetSlotNum());
}

// ---------------------------------------------------------------------------
// Roles, rules, CLI and resolved config.
// ---------------------------------------------------------------------------

enum class Role { Read = 0, Write = 1, Scan = 2 };

auto RoleName(Role role) -> const char * {
  switch (role) {
    case Role::Read:
      return "read";
    case Role::Write:
      return "write";
    case Role::Scan:
      return "scan";
  }
  return "unknown";
}

struct RoleCounts {
  size_t read = 0;
  size_t write = 0;
  size_t scan = 0;

  auto Total() const -> size_t { return read + write + scan; }
};

struct RoundRules {
  bool regular_writers = false;
  bool hotspot_writers = false;

  auto AnyWriters() const -> bool { return regular_writers || hotspot_writers; }

  auto IsMutableKey(KeyClass cls) const -> bool {
    if (!AnyWriters()) {
      return false;
    }
    if (cls == KeyClass::HotChurn) {
      return hotspot_writers;
    }
    if (cls == KeyClass::Regular) {
      return regular_writers;
    }
    return false;
  }
};

struct CliOptions {
  bool help = false;
  std::string workload = "mixed";
  std::string distribution = "uniform";
  std::string seed = "1";
  std::string concurrency_mode;
  std::string json_path;
  std::string build_type;
  std::string git_head;
  uint64_t duration_ms = 5000;
  uint64_t warmup_ms = 1000;
  uint64_t repeats = 1;
  uint64_t threads = 6;
  std::optional<int> read_ratio;
  std::optional<int> scan_ratio;
  uint64_t keys = 100000;
  uint64_t bpm_size = 1024;
  int tombstones = 0;
  uint64_t scan_length = 256;
  double zipf_s = 1.0;
  int leaf_max_size = 0;
  int internal_max_size = 0;
  bool pin_cpus = false;
};

struct BenchConfig {
  std::string workload;
  std::string distribution;
  std::string concurrency_mode_cli;
  std::string json_path;
  std::string build_type;
  std::string git_head_override;
  uint64_t duration_ms = 5000;
  uint64_t warmup_ms = 1000;
  size_t repeats = 1;
  uint64_t base_seed = 1;
  bool seed_random = false;
  size_t threads = 6;
  int read_ratio = 0;
  int write_ratio = 0;
  int scan_ratio = 0;
  RoleCounts roles;
  size_t keys = 100000;
  size_t bpm_size = 1024;
  int tombstones = 0;
  int tombstones_effective = 0;
  size_t scan_length = 256;
  double zipf_s = 1.0;
  int leaf_max_size = 0;      // 0 means library default; resolved later per NumTombs.
  int internal_max_size = 0;  // 0 means library default; resolved later.
  bool pin_cpus = false;
  std::string seed_spec = "1";
};

auto AllocateRoles(size_t threads, int read_pct, int write_pct, int scan_pct) -> RoleCounts {
  struct Item {
    Role role;
    int pct;
    size_t count;
    uint64_t rem;
    size_t order;
  };
  std::array<Item, 3> items = {{{Role::Read, read_pct, 0, 0, 0},
                                {Role::Write, write_pct, 0, 0, 1},
                                {Role::Scan, scan_pct, 0, 0, 2}}};
  size_t used = 0;
  for (auto &item : items) {
    const uint64_t product = static_cast<uint64_t>(threads) * static_cast<uint64_t>(item.pct);
    item.count = static_cast<size_t>(product / 100ULL);
    item.rem = product % 100ULL;
    used += item.count;
  }
  size_t left = threads - used;
  std::array<size_t, 3> order = {0, 1, 2};
  std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    if (items[a].rem != items[b].rem) {
      return items[a].rem > items[b].rem;
    }
    return items[a].order < items[b].order;
  });
  for (size_t i = 0; i < left; ++i) {
    items[order[i % 3]].count++;
  }
  RoleCounts counts;
  for (const auto &item : items) {
    switch (item.role) {
      case Role::Read:
        counts.read = item.count;
        break;
      case Role::Write:
        counts.write = item.count;
        break;
      case Role::Scan:
        counts.scan = item.count;
        break;
    }
  }
  return counts;
}

auto IsKnownWorkload(const std::string &workload) -> bool {
  return workload == "mixed" || workload == "read-only" || workload == "read_only" || workload == "scan" ||
         workload == "write-heavy" || workload == "write_heavy" || workload == "write-only" || workload == "write_only";
}

auto IsKnownDistribution(const std::string &distribution) -> bool {
  return distribution == "uniform" || distribution == "zipf" || distribution == "hotspot" ||
         distribution == "sequential";
}

auto IsKnownConcurrencyMode(const std::string &mode) -> bool {
  return mode == "global" || mode == "crabbing" || mode == "olc";
}

auto PrintUsage(std::ostream &os) -> void {
  os << R"(bustub-btree-bench: reproducible concurrent B+Tree benchmark

Usage:
  bustub-btree-bench [options]

Measurement:
  --duration-ms N        measured duration per repeat in ms (default 5000)
  --duration N           alias for --duration-ms (legacy compatibility)
  --warmup-ms N          warmup duration per repeat in ms (default 1000)
  --repeats N            independent repeats, each with a fresh tree (default 1)
  --seed S               base seed (decimal/0x-hex or "random"; default 1)
                         actual seed is printed and stored in JSON
  --threads N            total worker threads (default 6)
  --workload W           mixed | read-only | scan | write-heavy | write-only
                         (default mixed)
  --read-ratio R         read thread percentage 0..100 (overrides workload preset)
  --scan-ratio R         scan thread percentage 0..100 (overrides workload preset)
                         write percentage is 100-read_ratio-scan_ratio
  --distribution D       uniform | zipf | hotspot | sequential (default uniform)
  --zipf-s S             Zipf exponent s in 1/(rank+1)^s (default 1.0)
  --scan-length N        max entries per timed scan invocation; 0 = scan to End
                         (default 256)
  --pin-cpus             accepted for CLI compatibility; not applied by harness
                         (use taskset externally); reported in JSON

Tree / environment:
  --keys N               key-space size [0,N) (default 100000, minimum 8)
  --bpm-size N           BufferPoolManager frame count (default 1024, min 16)
  --tombstones T         0 | 1 | 2 | 3 | -1 (default 0; -1 maps to capacity 0)
  --leaf-max-size N      leaf max size; 0 = template LEAF_PAGE_SLOT_CNT default
  --internal-max-size N  internal max size; 0 = library default
  --concurrency-mode M   global | crabbing | olc; sets BUSTUB_BTREE_CONCURRENCY_MODE
                         before tree creation. If omitted, inherited env is kept.

Output / metadata:
  --json PATH            write JSON report to PATH; "-" writes JSON to stdout
                         and moves the human summary to stderr
  --build-type TEXT      build type string to record (otherwise compile probe)
  --git-head TEXT        git HEAD override (otherwise `git rev-parse HEAD`)
  -h, --help             show this help and exit

Workloads:
  mixed          read=67, write=33, scan=0 by default
  read-only      read=100
  scan           scan=100
  write-heavy    read=20, write=80
  write-only     write=100
Explicit --read-ratio/--scan-ratio override the preset; write gets the remainder.

Key-space model:
  All keys start live with RID(key,key). Anchor keys (key%16==0) and hot_live
  keys are never modified; strict reads must return RID(key,key). hot_churn keys
  are raced by hotspot writers and may be absent or hold RID(key,key) or
  RID(key,key+keys). Regular keys are partitioned across non-hotspot writers,
  which track insert/delete/resurrect/duplicate-insert expectations. After
  every successful round the harness verifies all keys with point lookups and
  a full Begin()/++ iterator walk (outside timing).

Latency:
  steady_clock::now() around the public operation plus harness validation;
  thread-local log-linear histograms (4 sub-buckets/octave, approximate
  percentiles from bucket midpoints; max exact). Overhead is included.

Examples:
  bustub-btree-bench --duration-ms 5000 --warmup-ms 1000 --repeats 3 \
    --threads 8 --workload mixed --read-ratio 70 --scan-ratio 10 \
    --distribution zipf --zipf-s 1.1 --keys 100000 --bpm-size 1024 \
    --tombstones 0 --seed 42 --json baseline.json
  bustub-btree-bench --duration 10000 --workload scan --distribution sequential \
    --threads 4 --scan-length 256 --concurrency-mode crabbing --json scan.json
)";
}

auto ParseCli(int argc, char **argv, CliOptions *opts, std::string *error) -> bool {
  if (opts == nullptr || error == nullptr) {
    return false;
  }
  CliOptions out;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "-h" || arg == "--help") {
      out.help = true;
      *opts = out;
      return true;
    }
    if (arg == "--pin-cpus") {
      out.pin_cpus = true;
      continue;
    }

    std::string key = arg;
    std::string value;
    bool has_value = false;
    const size_t eq = arg.find('=');
    if (eq != std::string::npos) {
      key = arg.substr(0, eq);
      value = arg.substr(eq + 1);
      has_value = true;
    }

    auto NeedValue = [&](std::string *dst) -> bool {
      if (!has_value) {
        if (i + 1 >= argc) {
          *error = fmt::format("option {} requires a value", key);
          return false;
        }
        value = argv[++i];
      }
      *dst = value;
      return true;
    };

    std::string raw;
    uint64_t u64 = 0;
    int i32 = 0;
    double dbl = 0.0;

    if (key == "--duration-ms" || key == "--duration") {
      if (!NeedValue(&raw) || !ParseU64(raw, &u64)) {
        *error = fmt::format("invalid {} value '{}'", key, raw);
        return false;
      }
      out.duration_ms = u64;
    } else if (key == "--warmup-ms") {
      if (!NeedValue(&raw) || !ParseU64(raw, &u64)) {
        *error = fmt::format("invalid --warmup-ms value '{}'", raw);
        return false;
      }
      out.warmup_ms = u64;
    } else if (key == "--repeats") {
      if (!NeedValue(&raw) || !ParseU64(raw, &u64)) {
        *error = fmt::format("invalid --repeats value '{}'", raw);
        return false;
      }
      out.repeats = u64;
    } else if (key == "--threads") {
      if (!NeedValue(&raw) || !ParseU64(raw, &u64)) {
        *error = fmt::format("invalid --threads value '{}'", raw);
        return false;
      }
      out.threads = u64;
    } else if (key == "--seed") {
      if (!NeedValue(&raw)) {
        return false;
      }
      out.seed = raw;
    } else if (key == "--workload") {
      if (!NeedValue(&raw)) {
        return false;
      }
      out.workload = raw;
    } else if (key == "--distribution") {
      if (!NeedValue(&raw)) {
        return false;
      }
      out.distribution = raw;
    } else if (key == "--read-ratio") {
      if (!NeedValue(&raw) || !ParseInt(raw, &i32)) {
        *error = fmt::format("invalid --read-ratio value '{}'", raw);
        return false;
      }
      out.read_ratio = i32;
    } else if (key == "--scan-ratio") {
      if (!NeedValue(&raw) || !ParseInt(raw, &i32)) {
        *error = fmt::format("invalid --scan-ratio value '{}'", raw);
        return false;
      }
      out.scan_ratio = i32;
    } else if (key == "--keys") {
      if (!NeedValue(&raw) || !ParseU64(raw, &u64)) {
        *error = fmt::format("invalid --keys value '{}'", raw);
        return false;
      }
      out.keys = u64;
    } else if (key == "--bpm-size") {
      if (!NeedValue(&raw) || !ParseU64(raw, &u64)) {
        *error = fmt::format("invalid --bpm-size value '{}'", raw);
        return false;
      }
      out.bpm_size = u64;
    } else if (key == "--tombstones") {
      if (!NeedValue(&raw) || !ParseInt(raw, &i32)) {
        *error = fmt::format("invalid --tombstones value '{}'", raw);
        return false;
      }
      out.tombstones = i32;
    } else if (key == "--scan-length") {
      if (!NeedValue(&raw) || !ParseU64(raw, &u64)) {
        *error = fmt::format("invalid --scan-length value '{}'", raw);
        return false;
      }
      out.scan_length = u64;
    } else if (key == "--zipf-s") {
      if (!NeedValue(&raw) || !ParseDouble(raw, &dbl)) {
        *error = fmt::format("invalid --zipf-s value '{}'", raw);
        return false;
      }
      out.zipf_s = dbl;
    } else if (key == "--leaf-max-size") {
      if (!NeedValue(&raw) || !ParseInt(raw, &i32)) {
        *error = fmt::format("invalid --leaf-max-size value '{}'", raw);
        return false;
      }
      out.leaf_max_size = i32;
    } else if (key == "--internal-max-size") {
      if (!NeedValue(&raw) || !ParseInt(raw, &i32)) {
        *error = fmt::format("invalid --internal-max-size value '{}'", raw);
        return false;
      }
      out.internal_max_size = i32;
    } else if (key == "--concurrency-mode") {
      if (!NeedValue(&raw)) {
        return false;
      }
      out.concurrency_mode = raw;
    } else if (key == "--json") {
      if (!NeedValue(&raw)) {
        return false;
      }
      out.json_path = raw;
    } else if (key == "--build-type") {
      if (!NeedValue(&raw)) {
        return false;
      }
      out.build_type = raw;
    } else if (key == "--git-head") {
      if (!NeedValue(&raw)) {
        return false;
      }
      out.git_head = raw;
    } else if (key == "--pin-cpus") {
      // --pin-cpus=true/false form.
      if (!has_value) {
        out.pin_cpus = true;
      } else if (value == "true" || value == "1") {
        out.pin_cpus = true;
      } else if (value == "false" || value == "0") {
        out.pin_cpus = false;
      } else {
        *error = fmt::format("invalid --pin-cpus value '{}'", value);
        return false;
      }
    } else {
      *error = fmt::format("unknown option or positional argument '{}'", arg);
      return false;
    }
  }
  *opts = out;
  return true;
}

auto ResolveConfig(const CliOptions &in, BenchConfig *out, std::string *error) -> bool {
  if (out == nullptr || error == nullptr) {
    return false;
  }
  BenchConfig cfg;
  cfg.workload = in.workload;
  cfg.distribution = in.distribution;
  cfg.concurrency_mode_cli = in.concurrency_mode;
  cfg.json_path = in.json_path;
  cfg.build_type = in.build_type;
  cfg.git_head_override = in.git_head;
  cfg.duration_ms = in.duration_ms;
  cfg.warmup_ms = in.warmup_ms;
  cfg.repeats = in.repeats;
  cfg.threads = static_cast<size_t>(in.threads);
  cfg.keys = static_cast<size_t>(in.keys);
  cfg.bpm_size = static_cast<size_t>(in.bpm_size);
  cfg.tombstones = in.tombstones;
  cfg.scan_length = static_cast<size_t>(in.scan_length);
  cfg.zipf_s = in.zipf_s;
  cfg.leaf_max_size = in.leaf_max_size;
  cfg.internal_max_size = in.internal_max_size;
  cfg.pin_cpus = in.pin_cpus;
  cfg.seed_spec = in.seed;

  if (!IsKnownWorkload(cfg.workload)) {
    *error = fmt::format("unknown --workload '{}'", cfg.workload);
    return false;
  }
  if (cfg.workload == "read_only") {
    cfg.workload = "read-only";
  } else if (cfg.workload == "write_heavy") {
    cfg.workload = "write-heavy";
  } else if (cfg.workload == "write_only") {
    cfg.workload = "write-only";
  }
  if (!IsKnownDistribution(cfg.distribution)) {
    *error = fmt::format("unknown --distribution '{}'", cfg.distribution);
    return false;
  }
  if (!cfg.concurrency_mode_cli.empty() && !IsKnownConcurrencyMode(cfg.concurrency_mode_cli)) {
    *error = fmt::format("unknown --concurrency-mode '{}' (expected global|crabbing|olc)", cfg.concurrency_mode_cli);
    return false;
  }
  if (cfg.duration_ms == 0 || cfg.duration_ms > 86400000ULL) {
    *error = "--duration-ms must be in [1, 86400000]";
    return false;
  }
  if (cfg.warmup_ms > 86400000ULL) {
    *error = "--warmup-ms must be in [0, 86400000]";
    return false;
  }
  if (cfg.repeats == 0 || cfg.repeats > 1000) {
    *error = "--repeats must be in [1, 1000]";
    return false;
  }
  if (in.threads == 0 || in.threads > 1024) {
    *error = "--threads must be in [1, 1024]";
    return false;
  }
  if (in.keys < 8 || in.keys > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
    *error = "--keys must be in [8, INT32_MAX]";
    return false;
  }
  if (in.bpm_size < 16 || in.bpm_size > 10000000ULL) {
    *error = "--bpm-size must be in [16, 10000000]";
    return false;
  }
  if (cfg.tombstones != -1 && cfg.tombstones != 0 && cfg.tombstones != 1 && cfg.tombstones != 2 &&
      cfg.tombstones != 3) {
    *error = "--tombstones must be one of 0, 1, 2, 3, -1";
    return false;
  }
  cfg.tombstones_effective = cfg.tombstones < 0 ? 0 : cfg.tombstones;
  if (cfg.leaf_max_size != 0 && cfg.leaf_max_size < 2) {
    *error = "--leaf-max-size must be 0 or >= 2";
    return false;
  }
  if (cfg.internal_max_size != 0 && cfg.internal_max_size < 2) {
    *error = "--internal-max-size must be 0 or >= 2";
    return false;
  }
  constexpr int kPhysicalInternalSlots =
      (BUSTUB_PAGE_SIZE - 12) / static_cast<int>(sizeof(GenericKey<8>) + sizeof(page_id_t));
  if (cfg.internal_max_size > kPhysicalInternalSlots) {
    *error = fmt::format("--internal-max-size {} exceeds internal page physical capacity {}", cfg.internal_max_size,
                         kPhysicalInternalSlots);
    return false;
  }
  const int effective_tombs = cfg.tombstones_effective;
  constexpr int kKeyValueBytes = static_cast<int>(sizeof(GenericKey<8>) + sizeof(RID));
  const int physical_leaf_slots =
      (BUSTUB_PAGE_SIZE - 16 - static_cast<int>(sizeof(size_t)) - effective_tombs * static_cast<int>(sizeof(size_t))) /
      kKeyValueBytes;
  if (cfg.leaf_max_size > physical_leaf_slots) {
    *error = fmt::format("--leaf-max-size {} exceeds leaf page physical capacity {} for tombstones={}",
                         cfg.leaf_max_size, physical_leaf_slots, effective_tombs);
    return false;
  }
  if (!(cfg.zipf_s >= 0.0 && cfg.zipf_s <= 10.0)) {
    *error = "--zipf-s must be in [0, 10]";
    return false;
  }
  if (in.scan_length > 100000000ULL) {
    *error = "--scan-length is unreasonably large";
    return false;
  }

  int read_pct = 67;
  int scan_pct = 0;
  if (cfg.workload == "mixed") {
    read_pct = 67;
    scan_pct = 0;
  } else if (cfg.workload == "read-only") {
    read_pct = 100;
    scan_pct = 0;
  } else if (cfg.workload == "scan") {
    read_pct = 0;
    scan_pct = 100;
  } else if (cfg.workload == "write-heavy") {
    read_pct = 20;
    scan_pct = 0;
  } else if (cfg.workload == "write-only") {
    read_pct = 0;
    scan_pct = 0;
  }
  if (in.read_ratio.has_value()) {
    read_pct = in.read_ratio.value();
  }
  if (in.scan_ratio.has_value()) {
    scan_pct = in.scan_ratio.value();
  }
  if (read_pct < 0 || read_pct > 100 || scan_pct < 0 || scan_pct > 100 || read_pct + scan_pct > 100) {
    *error = fmt::format("invalid thread ratios: read={} scan={} (must be 0..100 and sum <= 100)", read_pct, scan_pct);
    return false;
  }
  const int write_pct = 100 - read_pct - scan_pct;
  cfg.read_ratio = read_pct;
  cfg.scan_ratio = scan_pct;
  cfg.write_ratio = write_pct;
  cfg.roles = AllocateRoles(cfg.threads, read_pct, write_pct, scan_pct);

  if (in.seed == "random") {
    cfg.seed_random = true;
    cfg.base_seed = MakeRandomSeed();
  } else if (!ParseU64HexOrDec(in.seed, &cfg.base_seed)) {
    *error = fmt::format("invalid --seed '{}' (expected decimal/0x-hex or 'random')", in.seed);
    return false;
  }
  *out = cfg;
  return true;
}

// ---------------------------------------------------------------------------
// Latency histogram and operation counters.
// ---------------------------------------------------------------------------

class LatencyHistogram {
 public:
  struct Percentiles {
    uint64_t count = 0;
    uint64_t p50 = 0;
    uint64_t p95 = 0;
    uint64_t p99 = 0;
    uint64_t max = 0;
  };

  void Observe(uint64_t latency_ns) {
    counts_[BucketIndex(latency_ns)]++;
    if (latency_ns > max_ns_) {
      max_ns_ = latency_ns;
    }
  }

  void Add(const LatencyHistogram &other) {
    for (size_t i = 0; i < kLatencyBuckets; ++i) {
      counts_[i] += other.counts_[i];
    }
    if (other.max_ns_ > max_ns_) {
      max_ns_ = other.max_ns_;
    }
  }

  auto Count() const -> uint64_t {
    uint64_t total = 0;
    for (const uint64_t c : counts_) {
      total += c;
    }
    return total;
  }

  auto GetPercentiles() const -> Percentiles {
    Percentiles out;
    out.count = Count();
    out.max = max_ns_;
    out.p50 = Percentile(50.0, out.count);
    out.p95 = Percentile(95.0, out.count);
    out.p99 = Percentile(99.0, out.count);
    return out;
  }

 private:
  static auto Msb(uint64_t v) -> int {
#if defined(__GNUC__) || defined(__clang__)
    return 63 - __builtin_clzll(v);
#else
    int msb = 0;
    while ((v >>= 1) != 0) {
      ++msb;
    }
    return msb;
#endif
  }

  static auto BucketIndex(uint64_t latency_ns) -> size_t {
    if (latency_ns == 0) {
      return 0;
    }
    const int msb = Msb(latency_ns);
    int sub = 0;
    if (msb >= 2) {
      sub = static_cast<int>((latency_ns >> static_cast<unsigned>(msb - 2)) & 3ULL);
    }
    return 1U + static_cast<size_t>(msb) * 4U + static_cast<size_t>(sub);
  }

  static void BucketRange(size_t index, uint64_t *low, uint64_t *high) {
    if (index == 0) {
      *low = 0;
      *high = 0;
      return;
    }
    const size_t raw = index - 1;
    const int msb = static_cast<int>(raw / 4);
    const int sub = static_cast<int>(raw % 4);
    if (msb == 0) {
      *low = 1;
      *high = 1;
      return;
    }
    if (msb == 1) {
      *low = 2;
      *high = 3;
      return;
    }
    const int shift = msb - 2;
    const uint64_t width = 1ULL << static_cast<unsigned>(shift);
    *low = (4ULL + static_cast<uint64_t>(sub)) * width;
    *high = *low + width - 1ULL;
  }

  auto Percentile(double p, uint64_t total) const -> uint64_t {
    if (total == 0) {
      return 0;
    }
    double rank_d = (p / 100.0) * static_cast<double>(total);
    uint64_t rank = static_cast<uint64_t>(std::ceil(rank_d));
    if (rank < 1) {
      rank = 1;
    }
    if (rank > total) {
      rank = total;
    }
    uint64_t cumulative = 0;
    for (size_t i = 0; i < kLatencyBuckets; ++i) {
      cumulative += counts_[i];
      if (cumulative >= rank) {
        uint64_t low = 0;
        uint64_t high = 0;
        BucketRange(i, &low, &high);
        return low + (high - low) / 2ULL;
      }
    }
    return max_ns_;
  }

  std::array<uint64_t, kLatencyBuckets> counts_{};
  uint64_t max_ns_ = 0;
};

struct OpCounters {
  uint64_t read_calls = 0;
  uint64_t read_true = 0;
  uint64_t read_false = 0;
  uint64_t read_mutable_true = 0;
  uint64_t read_mutable_false = 0;

  uint64_t write_calls = 0;
  uint64_t write_insert_calls = 0;
  uint64_t write_insert_true = 0;
  uint64_t write_insert_false = 0;
  uint64_t write_remove_calls = 0;
  uint64_t write_expected_true = 0;
  uint64_t write_expected_true_ok = 0;
  uint64_t write_expected_true_fail = 0;
  uint64_t write_expected_false = 0;
  uint64_t write_expected_false_ok = 0;
  uint64_t write_expected_false_fail = 0;
  uint64_t write_unconstrained_inserts = 0;
  uint64_t write_unconstrained_insert_true = 0;
  uint64_t write_unconstrained_insert_false = 0;

  uint64_t scan_calls = 0;
  uint64_t scan_entries = 0;
  uint64_t scan_reached_end = 0;
  uint64_t scan_reached_limit = 0;

  auto TotalOps() const -> uint64_t { return read_calls + write_calls + scan_calls; }

  void Add(const OpCounters &o) {
    read_calls += o.read_calls;
    read_true += o.read_true;
    read_false += o.read_false;
    read_mutable_true += o.read_mutable_true;
    read_mutable_false += o.read_mutable_false;
    write_calls += o.write_calls;
    write_insert_calls += o.write_insert_calls;
    write_insert_true += o.write_insert_true;
    write_insert_false += o.write_insert_false;
    write_remove_calls += o.write_remove_calls;
    write_expected_true += o.write_expected_true;
    write_expected_true_ok += o.write_expected_true_ok;
    write_expected_true_fail += o.write_expected_true_fail;
    write_expected_false += o.write_expected_false;
    write_expected_false_ok += o.write_expected_false_ok;
    write_expected_false_fail += o.write_expected_false_fail;
    write_unconstrained_inserts += o.write_unconstrained_inserts;
    write_unconstrained_insert_true += o.write_unconstrained_insert_true;
    write_unconstrained_insert_false += o.write_unconstrained_insert_false;
    scan_calls += o.scan_calls;
    scan_entries += o.scan_entries;
    scan_reached_end += o.scan_reached_end;
    scan_reached_limit += o.scan_reached_limit;
  }
};

struct Metrics {
  OpCounters ops;
  LatencyHistogram read_latency;
  LatencyHistogram write_latency;
  LatencyHistogram scan_latency;

  void Add(const Metrics &o) {
    ops.Add(o.ops);
    read_latency.Add(o.read_latency);
    write_latency.Add(o.write_latency);
    scan_latency.Add(o.scan_latency);
  }
};

// ---------------------------------------------------------------------------
// Error log and reusable barrier.
// ---------------------------------------------------------------------------

enum class ErrorPhase : size_t { Setup = 0, Warmup = 1, Measure = 2, Verify = 3 };

auto ErrorPhaseName(ErrorPhase phase) -> const char * {
  switch (phase) {
    case ErrorPhase::Setup:
      return "setup";
    case ErrorPhase::Warmup:
      return "warmup";
    case ErrorPhase::Measure:
      return "measure";
    case ErrorPhase::Verify:
      return "verify";
  }
  return "unknown";
}

class ErrorLog {
 public:
  ErrorLog() {
    for (auto &count : counts_) {
      count.store(0, std::memory_order_relaxed);
    }
  }

  void Record(ErrorPhase phase, const std::string &message) {
    counts_[static_cast<size_t>(phase)].fetch_add(1, std::memory_order_relaxed);
    any_.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(mutex_);
    if (messages_.size() < kMaxStoredErrors) {
      messages_.push_back(fmt::format("[{}] {}", ErrorPhaseName(phase), message));
    } else if (messages_.size() == kMaxStoredErrors) {
      messages_.push_back("[errors truncated; further validation messages dropped]");
    }
  }

  auto HasError() const -> bool { return any_.load(std::memory_order_acquire); }

  auto Count(ErrorPhase phase) const -> uint64_t {
    return counts_[static_cast<size_t>(phase)].load(std::memory_order_relaxed);
  }

  auto Total() const -> uint64_t {
    uint64_t sum = 0;
    for (const auto &count : counts_) {
      sum += count.load(std::memory_order_relaxed);
    }
    return sum;
  }

  auto Snapshot() const -> std::vector<std::string> {
    std::lock_guard<std::mutex> lock(mutex_);
    return messages_;
  }

 private:
  mutable std::mutex mutex_;
  std::array<std::atomic<uint64_t>, 4> counts_;
  std::atomic<bool> any_{false};
  std::vector<std::string> messages_;
};

class Barrier {
 public:
  explicit Barrier(size_t parties) : parties_(parties), remaining_(parties), generation_(0) {}

  void Wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    const size_t gen = generation_;
    if (--remaining_ == 0) {
      remaining_ = parties_;
      ++generation_;
      cv_.notify_all();
      return;
    }
    cv_.wait(lock, [this, gen] { return generation_ != gen; });
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  size_t parties_;
  size_t remaining_;
  size_t generation_;
};

// ---------------------------------------------------------------------------
// Per-thread and per-round result structures.
// ---------------------------------------------------------------------------

struct ThreadSpec {
  Role role = Role::Read;
  size_t role_index = 0;
  size_t global_index = 0;
  size_t reg_begin = 0;
  size_t reg_end = 0;
};

struct RoundEnv {
  const BenchConfig *cfg = nullptr;
  const KeyPlan *plan = nullptr;
  const RoleCounts *roles = nullptr;
  RoundRules rules;
  const ZipfSampler *global_zipf = nullptr;
  uint64_t round_seed = 0;
};

struct WorkerState {
  Role role;
  size_t role_index;
  size_t global_index;
  Rng rng;

  uint64_t sequential_cursor = 0;
  uint64_t scan_cursor = 0;
  uint64_t scan_counter = 0;

  uint64_t write_seq = 0;
  size_t reg_begin = 0;
  size_t reg_end = 0;
  std::vector<uint8_t> writer_states;  // 0=absent, 1=initial live, 2=alt live
  std::vector<size_t> absent_indices;  // local offsets into writer_states
  size_t live_count = 0;
  std::unique_ptr<ZipfSampler> writer_zipf;

  std::vector<RID> read_result;
  uint64_t warmup_ops = 0;

  WorkerState(Role role_in, size_t role_index_in, size_t global_index_in, uint64_t seed)
      : role(role_in), role_index(role_index_in), global_index(global_index_in), rng(seed) {
    read_result.reserve(2);
  }
};

struct ThreadResult {
  Role role = Role::Read;
  size_t role_index = 0;
  size_t global_index = 0;

  Metrics metrics;
  uint64_t warmup_ops = 0;
  int64_t measured_begin_ns = 0;
  int64_t measured_end_ns = 0;

  size_t regular_begin = 0;
  std::vector<uint8_t> final_states;
};

struct VerifyStats {
  bool performed = false;
  bool passed = false;
  double elapsed_ms = 0.0;
  uint64_t iterator_entries = 0;
  uint64_t point_checks = 0;
  uint64_t expected_live_nonchurn = 0;
  uint64_t failures = 0;
};

struct RoundResult {
  size_t round = 0;
  uint64_t round_seed = 0;
  bool passed = false;
  double prefill_ms = 0.0;
  uint64_t warmup_ops = 0;
  uint64_t elapsed_ns = 0;
  Metrics metrics;
  VerifyStats verify;
  std::array<uint64_t, 4> failures_by_phase = {0, 0, 0, 0};
  uint64_t total_failures = 0;
  std::vector<std::string> errors;
};

struct RunMetadata {
  std::string git_head;
  std::string git_head_source;
  std::string build_type;
  std::string build_type_source;
  std::string compiler;
  std::string os;
  unsigned hardware_threads = 0;
  std::string timestamp_utc;
  std::string concurrency_mode_cli;
  std::string concurrency_mode_env;
  bool pin_cpus_requested = false;
};

// ---------------------------------------------------------------------------
// Worker key selection.
// ---------------------------------------------------------------------------

auto SampleGlobalReadKey(const RoundEnv &env, WorkerState &state) -> int64_t {
  const BenchConfig &cfg = *env.cfg;
  const KeyPlan &plan = *env.plan;
  const size_t keys = plan.keys;

  if (cfg.distribution == "sequential") {
    const uint64_t key = state.sequential_cursor % static_cast<uint64_t>(keys);
    state.sequential_cursor = (state.sequential_cursor + 1ULL) % static_cast<uint64_t>(keys);
    return static_cast<int64_t>(key);
  }
  if (cfg.distribution == "zipf" && env.global_zipf != nullptr) {
    return static_cast<int64_t>(env.global_zipf->Sample(state.rng));
  }
  if (cfg.distribution == "hotspot" && !plan.hot_live_keys.empty() && !plan.hot_churn_keys.empty()) {
    if ((state.rng.Next() & 1ULL) == 0) {
      return plan.hot_live_keys[state.rng.Below(plan.hot_live_keys.size())];
    }
    return plan.hot_churn_keys[state.rng.Below(plan.hot_churn_keys.size())];
  }
  return static_cast<int64_t>(state.rng.Below(keys));
}

auto SampleScanStartKey(const RoundEnv &env, WorkerState &state) -> int64_t {
  const BenchConfig &cfg = *env.cfg;
  const KeyPlan &plan = *env.plan;
  const size_t keys = plan.keys;

  if (cfg.distribution == "sequential") {
    const int64_t key = static_cast<int64_t>(state.scan_cursor % static_cast<uint64_t>(keys));
    size_t step = cfg.scan_length;
    if (step == 0) {
      step = keys / 16;
      if (step == 0) {
        step = 1;
      }
    }
    state.scan_cursor =
        (state.scan_cursor + static_cast<uint64_t>(step)) % static_cast<uint64_t>(keys);
    return key;
  }
  if (cfg.distribution == "zipf" && env.global_zipf != nullptr) {
    return static_cast<int64_t>(env.global_zipf->Sample(state.rng));
  }
  if (cfg.distribution == "hotspot" && !plan.hot_live_keys.empty() && !plan.hot_churn_keys.empty()) {
    if ((state.rng.Next() & 1ULL) == 0) {
      return plan.hot_live_keys[state.rng.Below(plan.hot_live_keys.size())];
    }
    return plan.hot_churn_keys[state.rng.Below(plan.hot_churn_keys.size())];
  }
  return static_cast<int64_t>(state.rng.Below(keys));
}

// Returns a local index into writer_states whose value is non-zero.
// Caller guarantees live_count > 0.
auto ChooseWriterLiveIndex(const RoundEnv &env, WorkerState &state) -> size_t {
  const BenchConfig &cfg = *env.cfg;
  const size_t n = state.writer_states.size();
  if (n == 0) {
    return 0;
  }
  if (cfg.distribution == "sequential") {
    for (size_t attempt = 0; attempt < n; ++attempt) {
      const size_t idx = static_cast<size_t>(state.sequential_cursor % static_cast<uint64_t>(n));
      state.sequential_cursor = (state.sequential_cursor + 1ULL) % static_cast<uint64_t>(n);
      if (state.writer_states[idx] != 0) {
        return idx;
      }
    }
    return 0;
  }
  if (cfg.distribution == "zipf" && state.writer_zipf != nullptr) {
    size_t candidate = 0;
    for (int attempt = 0; attempt < 12; ++attempt) {
      candidate = state.writer_zipf->Sample(state.rng);
      if (state.writer_states[candidate] != 0) {
        return candidate;
      }
    }
    for (size_t step = 0; step < n; ++step) {
      const size_t idx = (candidate + step) % n;
      if (state.writer_states[idx] != 0) {
        return idx;
      }
    }
    return candidate;
  }
  // uniform (or any fallback) within this writer's shard.
  size_t candidate = 0;
  for (int attempt = 0; attempt < 12; ++attempt) {
    candidate = state.rng.Below(n);
    if (state.writer_states[candidate] != 0) {
      return candidate;
    }
  }
  for (size_t step = 0; step < n; ++step) {
    const size_t idx = (candidate + step) % n;
    if (state.writer_states[idx] != 0) {
      return idx;
    }
  }
  return candidate;
}

// ---------------------------------------------------------------------------
// Validation helpers.
// ---------------------------------------------------------------------------

auto ValidatePointRead(const RoundEnv &env, const WorkerState &state, int64_t key, bool found,
                       const std::vector<RID> &values, ErrorPhase phase, ErrorLog &errors) -> bool {
  const KeyPlan &plan = *env.plan;
  const size_t keys = plan.keys;
  const KeyClass cls = plan.classes[static_cast<size_t>(key)];
  const bool mutable_key = env.rules.IsMutableKey(cls);

  if (!found) {
    if (!mutable_key) {
      errors.Record(phase, fmt::format("role={} thread={} key={} class={} GetValue returned false for immutable key",
                                       RoleName(state.role), state.global_index, key, KeyClassJsonName(cls)));
      return false;
    }
    return true;
  }

  if (values.size() != 1) {
    errors.Record(phase, fmt::format("role={} thread={} key={} class={} GetValue returned {} values (expected 1)",
                                     RoleName(state.role), state.global_index, key, KeyClassJsonName(cls),
                                     values.size()));
    return false;
  }
  const RID &rid = values[0];
  if (mutable_key) {
    if (!ValidMutableRid(key, rid, keys)) {
      errors.Record(phase,
                    fmt::format("role={} thread={} key={} class={} GetValue returned malformed RID {}",
                                RoleName(state.role), state.global_index, key, KeyClassJsonName(cls),
                                RidToString(rid)));
      return false;
    }
    return true;
  }
  const RID expected = InitialRid(key);
  if (rid.GetPageId() != expected.GetPageId() || rid.GetSlotNum() != expected.GetSlotNum()) {
    errors.Record(phase, fmt::format("role={} thread={} key={} class={} immutable RID {} != expected {}",
                                     RoleName(state.role), state.global_index, key, KeyClassJsonName(cls),
                                     RidToString(rid), RidToString(expected)));
    return false;
  }
  return true;
}

auto ValidateScanEntry(const RoundEnv &env, const WorkerState &state, int64_t key, const RID &rid,
                       bool have_previous, int64_t previous_key, int64_t lower_bound, ErrorPhase phase,
                       ErrorLog &errors) -> bool {
  const KeyPlan &plan = *env.plan;
  const size_t keys = plan.keys;
  if (key < 0 || static_cast<uint64_t>(key) >= static_cast<uint64_t>(keys)) {
    errors.Record(phase, fmt::format("role=scan thread={} iterator key {} out of range [0,{})",
                                     state.global_index, key, keys));
    return false;
  }
  if (key < lower_bound) {
    errors.Record(phase, fmt::format("role=scan thread={} iterator key {} precedes lower bound {}", state.global_index,
                                     key, lower_bound));
    return false;
  }
  if (have_previous && key <= previous_key) {
    errors.Record(phase, fmt::format("role=scan thread={} iterator keys not strictly increasing: {} after {}",
                                     state.global_index, key, previous_key));
    return false;
  }
  const KeyClass cls = plan.classes[static_cast<size_t>(key)];
  const bool mutable_key = env.rules.IsMutableKey(cls);
  if (mutable_key) {
    if (!ValidMutableRid(key, rid, keys)) {
      errors.Record(phase, fmt::format("role=scan thread={} key={} class={} iterator returned malformed RID {}",
                                       state.global_index, key, KeyClassJsonName(cls), RidToString(rid)));
      return false;
    }
    return true;
  }
  const RID expected = InitialRid(key);
  if (rid.GetPageId() != expected.GetPageId() || rid.GetSlotNum() != expected.GetSlotNum()) {
    errors.Record(phase, fmt::format("role=scan thread={} key={} class={} immutable RID {} != expected {}",
                                     state.global_index, key, KeyClassJsonName(cls), RidToString(rid),
                                     RidToString(expected)));
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Single operations.
// ---------------------------------------------------------------------------

template <typename TreeT>
auto DoRead(TreeT &tree, const RoundEnv &env, WorkerState &state, Metrics *metrics, ErrorPhase phase,
            ErrorLog &errors) -> bool {
  const KeyPlan &plan = *env.plan;
  const int64_t key = SampleGlobalReadKey(env, state);
  Key key_obj = MakeKey(key);
  state.read_result.clear();
  const bool found = tree.GetValue(key_obj, &state.read_result);
  const KeyClass cls = plan.classes[static_cast<size_t>(key)];
  const bool mutable_key = env.rules.IsMutableKey(cls);

  if (metrics != nullptr) {
    metrics->ops.read_calls++;
    if (found) {
      metrics->ops.read_true++;
    } else {
      metrics->ops.read_false++;
    }
    if (mutable_key) {
      if (found) {
        metrics->ops.read_mutable_true++;
      } else {
        metrics->ops.read_mutable_false++;
      }
    }
  }
  return ValidatePointRead(env, state, key, found, state.read_result, phase, errors);
}

enum class WriteAction { DeleteLive = 0, InsertAbsent = 1, DuplicateLive = 2 };

constexpr std::array<WriteAction, 8> kWritePattern = {WriteAction::DeleteLive,    WriteAction::DeleteLive,
                                                      WriteAction::InsertAbsent, WriteAction::DuplicateLive,
                                                      WriteAction::DeleteLive,    WriteAction::InsertAbsent,
                                                      WriteAction::InsertAbsent, WriteAction::DuplicateLive};

template <typename TreeT>
auto DoWrite(TreeT &tree, const RoundEnv &env, WorkerState &state, Metrics *metrics, ErrorPhase phase,
             ErrorLog &errors) -> bool {
  const KeyPlan &plan = *env.plan;
  WriteAction action = kWritePattern[static_cast<size_t>(state.write_seq % kWritePattern.size())];
  state.write_seq++;

  if (env.rules.hotspot_writers) {
    if (action == WriteAction::DuplicateLive) {
      const int64_t key = plan.hot_live_keys[state.rng.Below(plan.hot_live_keys.size())];
      Key key_obj = MakeKey(key);
      RID alt = AltRid(key, plan.keys);
      const bool inserted = tree.Insert(key_obj, alt);
      if (metrics != nullptr) {
        metrics->ops.write_calls++;
        metrics->ops.write_insert_calls++;
        if (inserted) {
          metrics->ops.write_insert_true++;
        } else {
          metrics->ops.write_insert_false++;
        }
        metrics->ops.write_expected_false++;
        if (!inserted) {
          metrics->ops.write_expected_false_ok++;
        } else {
          metrics->ops.write_expected_false_fail++;
        }
      }
      if (inserted) {
        errors.Record(phase,
                      fmt::format("role=write thread={} duplicate Insert on hot_live key {} returned true "
                                  "(expected false)",
                                  state.global_index, key));
        return false;
      }
      return true;
    }

    if (action == WriteAction::DeleteLive) {
      const int64_t key = plan.hot_churn_keys[state.rng.Below(plan.hot_churn_keys.size())];
      Key key_obj = MakeKey(key);
      tree.Remove(key_obj);
      if (metrics != nullptr) {
        metrics->ops.write_calls++;
        metrics->ops.write_remove_calls++;
      }
      return true;
    }

    // InsertAbsent maps to an unconstrained Insert on a shared hot_churn key.
    const int64_t key = plan.hot_churn_keys[state.rng.Below(plan.hot_churn_keys.size())];
    Key key_obj = MakeKey(key);
    RID alt = AltRid(key, plan.keys);
    const bool inserted = tree.Insert(key_obj, alt);
    if (metrics != nullptr) {
      metrics->ops.write_calls++;
      metrics->ops.write_insert_calls++;
      if (inserted) {
        metrics->ops.write_insert_true++;
      } else {
        metrics->ops.write_insert_false++;
      }
      metrics->ops.write_unconstrained_inserts++;
      if (inserted) {
        metrics->ops.write_unconstrained_insert_true++;
      } else {
        metrics->ops.write_unconstrained_insert_false++;
      }
    }
    return true;
  }

  // Non-hotspot writers exclusively own regular_keys[reg_begin, reg_end).
  if (state.live_count == 0 && action != WriteAction::InsertAbsent) {
    action = WriteAction::InsertAbsent;
  }
  if (action == WriteAction::InsertAbsent && state.absent_indices.empty()) {
    action = WriteAction::DuplicateLive;
  }
  if (action == WriteAction::DuplicateLive && state.live_count == 0) {
    action = WriteAction::InsertAbsent;
  }

  if (action == WriteAction::DeleteLive) {
    const size_t local_idx = ChooseWriterLiveIndex(env, state);
    const int64_t key = plan.regular_keys[state.reg_begin + local_idx];
    Key key_obj = MakeKey(key);
    tree.Remove(key_obj);
    state.writer_states[local_idx] = 0;
    state.live_count--;
    state.absent_indices.push_back(local_idx);
    if (metrics != nullptr) {
      metrics->ops.write_calls++;
      metrics->ops.write_remove_calls++;
    }
    return true;
  }

  if (action == WriteAction::DuplicateLive) {
    const size_t local_idx = ChooseWriterLiveIndex(env, state);
    const int64_t key = plan.regular_keys[state.reg_begin + local_idx];
    Key key_obj = MakeKey(key);
    RID alt = AltRid(key, plan.keys);
    const bool inserted = tree.Insert(key_obj, alt);
    if (metrics != nullptr) {
      metrics->ops.write_calls++;
      metrics->ops.write_insert_calls++;
      if (inserted) {
        metrics->ops.write_insert_true++;
      } else {
        metrics->ops.write_insert_false++;
      }
      metrics->ops.write_expected_false++;
      if (!inserted) {
        metrics->ops.write_expected_false_ok++;
      } else {
        metrics->ops.write_expected_false_fail++;
      }
    }
    if (inserted) {
      errors.Record(phase,
                    fmt::format("role=write thread={} duplicate Insert on owned live key {} returned true "
                                "(expected false)",
                                state.global_index, key));
      return false;
    }
    return true;
  }

  // InsertAbsent: resurrect/insert an owned key that the local model marks absent.
  const size_t pick = state.rng.Below(state.absent_indices.size());
  const size_t local_idx = state.absent_indices[pick];
  state.absent_indices[pick] = state.absent_indices.back();
  state.absent_indices.pop_back();
  const int64_t key = plan.regular_keys[state.reg_begin + local_idx];
  Key key_obj = MakeKey(key);
  RID alt = AltRid(key, plan.keys);
  const bool inserted = tree.Insert(key_obj, alt);
  if (metrics != nullptr) {
    metrics->ops.write_calls++;
    metrics->ops.write_insert_calls++;
    if (inserted) {
      metrics->ops.write_insert_true++;
    } else {
      metrics->ops.write_insert_false++;
    }
    metrics->ops.write_expected_true++;
    if (inserted) {
      metrics->ops.write_expected_true_ok++;
    } else {
      metrics->ops.write_expected_true_fail++;
    }
  }
  if (!inserted) {
    state.writer_states[local_idx] = 0;
    state.absent_indices.push_back(local_idx);
    errors.Record(phase,
                  fmt::format("role=write thread={} Insert on owned absent/tombstoned key {} returned false "
                              "(expected true)",
                              state.global_index, key));
    return false;
  }
  state.writer_states[local_idx] = 2;
  state.live_count++;
  return true;
}

template <typename TreeT>
auto DoScan(TreeT &tree, const RoundEnv &env, WorkerState &state, Metrics *metrics, ErrorPhase phase,
            ErrorLog &errors) -> bool {
  const BenchConfig &cfg = *env.cfg;
  const KeyPlan &plan = *env.plan;
  const size_t keys = plan.keys;

  const uint64_t scan_index = state.scan_counter++;
  const bool use_begin = (scan_index % 8ULL == 0ULL);
  int64_t start_key = 0;
  if (!use_begin) {
    start_key = SampleScanStartKey(env, state);
  }
  if (metrics != nullptr) {
    metrics->ops.scan_calls++;
  }

  bool ok = true;
  uint64_t entries = 0;
  bool reached_end = false;
  bool reached_limit = false;
  bool have_previous = false;
  int64_t previous_key = 0;
  const uint64_t scan_length = cfg.scan_length;
  const int64_t lower_bound = use_begin ? 0 : start_key;

  auto iter = [&]() {
    if (use_begin) {
      return tree.Begin();
    }
    return tree.Begin(MakeKey(start_key));
  }();
  auto end = tree.End();

  while (iter != end) {
    const auto entry = *iter;
    const int64_t key = entry.first.GetAsInteger();
    const RID rid = entry.second;
    if (!ValidateScanEntry(env, state, key, rid, have_previous, previous_key, lower_bound, phase, errors)) {
      ok = false;
      break;
    }
    have_previous = true;
    previous_key = key;
    ++entries;
    if (entries > static_cast<uint64_t>(keys)) {
      errors.Record(phase, fmt::format("role=scan thread={} iterator yielded more than keys={} entries "
                                       "(non-terminating or duplicate keys)",
                                       state.global_index, keys));
      ok = false;
      break;
    }
    if (scan_length > 0 && entries >= static_cast<uint64_t>(scan_length)) {
      reached_limit = true;
      break;
    }
    ++iter;
  }
  if (ok && !reached_limit && iter == end) {
    reached_end = true;
  }

  if (metrics != nullptr) {
    metrics->ops.scan_entries += entries;
    if (ok) {
      if (reached_end) {
        metrics->ops.scan_reached_end++;
      } else if (reached_limit) {
        metrics->ops.scan_reached_limit++;
      }
    }
  }
  return ok;
}

template <typename TreeT>
auto ExecuteOne(TreeT &tree, const RoundEnv &env, WorkerState &state, Metrics *metrics, ErrorPhase phase,
                ErrorLog &errors) -> bool {
  switch (state.role) {
    case Role::Read:
      return DoRead(tree, env, state, metrics, phase, errors);
    case Role::Write:
      return DoWrite(tree, env, state, metrics, phase, errors);
    case Role::Scan:
      return DoScan(tree, env, state, metrics, phase, errors);
  }
  return false;
}

template <typename TreeT>
void RunWarmup(TreeT &tree, const RoundEnv &env, WorkerState &state, ErrorLog &errors, uint64_t *warmup_ops) {
  if (env.cfg->warmup_ms == 0) {
    return;
  }
  const int64_t duration_ns = static_cast<int64_t>(env.cfg->warmup_ms * 1000000ULL);
  const int64_t deadline = NowNs() + duration_ns;
  while (!errors.HasError()) {
    if (NowNs() >= deadline) {
      break;
    }
    const bool ok = ExecuteOne(tree, env, state, nullptr, ErrorPhase::Warmup, errors);
    (*warmup_ops)++;
    if (!ok) {
      break;
    }
  }
}

template <typename TreeT>
void RunMeasured(TreeT &tree, const RoundEnv &env, WorkerState &state, Metrics *metrics, ErrorLog &errors) {
  const int64_t duration_ns = static_cast<int64_t>(env.cfg->duration_ms * 1000000ULL);
  const int64_t start_ns = NowNs();
  const int64_t deadline = start_ns + duration_ns;
  while (!errors.HasError()) {
    const int64_t t0 = NowNs();
    if (t0 >= deadline) {
      break;
    }
    const bool ok = ExecuteOne(tree, env, state, metrics, ErrorPhase::Measure, errors);
    const int64_t t1 = NowNs();
    const uint64_t elapsed_ns = t1 >= t0 ? static_cast<uint64_t>(t1 - t0) : 0ULL;
    switch (state.role) {
      case Role::Read:
        metrics->read_latency.Observe(elapsed_ns);
        break;
      case Role::Write:
        metrics->write_latency.Observe(elapsed_ns);
        break;
      case Role::Scan:
        metrics->scan_latency.Observe(elapsed_ns);
        break;
    }
    if (!ok) {
      break;
    }
  }
}

// ---------------------------------------------------------------------------
// Terminal reconciliation (outside the timed region).
// ---------------------------------------------------------------------------

template <typename TreeT>
auto VerifyRound(TreeT &tree, const RoundEnv &env, const std::vector<ThreadResult> &results, ErrorLog &errors)
    -> VerifyStats {
  VerifyStats stats;
  stats.performed = true;
  const KeyPlan &plan = *env.plan;
  const size_t keys = plan.keys;
  const auto start = Clock::now();

  auto finish = [&]() -> VerifyStats {
    stats.failures = errors.Count(ErrorPhase::Verify);
    stats.passed = stats.failures == 0;
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
    stats.elapsed_ms = static_cast<double>(elapsed) / 1000.0;
    return stats;
  };

  std::vector<uint8_t> expected_state(keys, 1);
  if (env.rules.regular_writers) {
    size_t covered = 0;
    for (const auto &res : results) {
      if (res.role != Role::Write || res.final_states.empty()) {
        continue;
      }
      for (size_t i = 0; i < res.final_states.size(); ++i) {
        const size_t global_idx = res.regular_begin + i;
        if (global_idx >= plan.regular_keys.size()) {
          errors.Record(ErrorPhase::Verify,
                        fmt::format("writer state coverage overflow: global_idx={} regular_keys={}", global_idx,
                                    plan.regular_keys.size()));
          return finish();
        }
        const uint8_t state = res.final_states[i];
        if (state > 2) {
          errors.Record(ErrorPhase::Verify,
                        fmt::format("writer state has invalid value {} for key {}", state,
                                    plan.regular_keys[global_idx]));
          return finish();
        }
        expected_state[static_cast<size_t>(plan.regular_keys[global_idx])] = state;
      }
      covered += res.final_states.size();
    }
    if (covered != plan.regular_keys.size()) {
      errors.Record(ErrorPhase::Verify,
                    fmt::format("writer state coverage mismatch: covered={} regular_keys={}", covered,
                                plan.regular_keys.size()));
      return finish();
    }
  }

  for (size_t key = 0; key < keys; ++key) {
    const KeyClass cls = plan.classes[key];
    if (!(env.rules.hotspot_writers && cls == KeyClass::HotChurn) && expected_state[key] != 0) {
      stats.expected_live_nonchurn++;
    }
  }

  // Point lookup reconciliation for every key.
  std::vector<RID> values;
  values.reserve(2);
  for (size_t idx = 0; idx < keys; ++idx) {
    const int64_t key = static_cast<int64_t>(idx);
    Key key_obj = MakeKey(key);
    values.clear();
    const bool found = tree.GetValue(key_obj, &values);
    stats.point_checks++;
    if (found && values.size() != 1) {
      errors.Record(ErrorPhase::Verify,
                    fmt::format("point key={} GetValue returned {} values (expected 1)", key, values.size()));
      return finish();
    }
    const KeyClass cls = plan.classes[idx];
    const bool unconstrained = env.rules.hotspot_writers && cls == KeyClass::HotChurn;
    if (unconstrained) {
      if (found && !ValidMutableRid(key, values[0], keys)) {
        errors.Record(ErrorPhase::Verify,
                      fmt::format("point key={} class=hot_churn returned malformed RID {}", key,
                                  RidToString(values[0])));
        return finish();
      }
      continue;
    }
    const uint8_t state = expected_state[idx];
    const bool expected_present = state != 0;
    if (found != expected_present) {
      errors.Record(ErrorPhase::Verify,
                    fmt::format("point key={} class={} expected_present={} (state={}) but GetValue returned {}",
                                key, KeyClassJsonName(cls), expected_present, static_cast<int>(state), found));
      return finish();
    }
    if (found) {
      const RID expected = ExpectedRid(key, keys, state);
      if (values[0].GetPageId() != expected.GetPageId() || values[0].GetSlotNum() != expected.GetSlotNum()) {
        errors.Record(ErrorPhase::Verify,
                      fmt::format("point key={} class={} state={} returned RID {} != expected {}", key,
                                  KeyClassJsonName(cls), static_cast<int>(state), RidToString(values[0]),
                                  RidToString(expected)));
        return finish();
      }
    }
  }

  // Full iterator walk: termination, strict ordering, bounds, RID legality/model.
  auto iter = tree.Begin();
  auto end = tree.End();
  bool have_previous = false;
  int64_t previous_key = 0;
  while (iter != end) {
    const auto entry = *iter;
    const int64_t key = entry.first.GetAsInteger();
    const RID rid = entry.second;
    stats.iterator_entries++;
    if (stats.iterator_entries > static_cast<uint64_t>(keys)) {
      errors.Record(ErrorPhase::Verify,
                    fmt::format("iterator yielded more than keys={} entries (non-terminating or duplicate keys)", keys));
      return finish();
    }
    if (key < 0 || static_cast<uint64_t>(key) >= static_cast<uint64_t>(keys)) {
      errors.Record(ErrorPhase::Verify, fmt::format("iterator key {} out of range [0,{})", key, keys));
      return finish();
    }
    if (have_previous && key <= previous_key) {
      errors.Record(ErrorPhase::Verify,
                    fmt::format("iterator keys not strictly increasing: {} after {}", key, previous_key));
      return finish();
    }
    const KeyClass cls = plan.classes[static_cast<size_t>(key)];
    const bool unconstrained = env.rules.hotspot_writers && cls == KeyClass::HotChurn;
    if (unconstrained) {
      if (!ValidMutableRid(key, rid, keys)) {
        errors.Record(ErrorPhase::Verify,
                      fmt::format("iterator key={} class=hot_churn returned malformed RID {}", key,
                                  RidToString(rid)));
        return finish();
      }
    } else {
      const uint8_t state = expected_state[static_cast<size_t>(key)];
      if (state == 0) {
        errors.Record(ErrorPhase::Verify,
                      fmt::format("iterator returned key={} class={} which the model expects absent", key,
                                  KeyClassJsonName(cls)));
        return finish();
      }
      const RID expected = ExpectedRid(key, keys, state);
      if (rid.GetPageId() != expected.GetPageId() || rid.GetSlotNum() != expected.GetSlotNum()) {
        errors.Record(ErrorPhase::Verify,
                      fmt::format("iterator key={} class={} state={} returned RID {} != expected {}", key,
                                  KeyClassJsonName(cls), static_cast<int>(state), RidToString(rid),
                                  RidToString(expected)));
        return finish();
      }
    }
    have_previous = true;
    previous_key = key;
    ++iter;
  }
  return finish();
}

// ---------------------------------------------------------------------------
// Tree creation and one full repeat.
// ---------------------------------------------------------------------------

template <ssize_t NumTombs>
constexpr auto EffectiveTombCapacity() -> int {
  return NumTombs < 0 ? 0 : static_cast<int>(NumTombs);
}

// Matches the BPlusTree constructor's default leaf_max_size = LEAF_PAGE_SLOT_CNT
// in BPlusTree's template scope (KeyType=GenericKey<8>, ValueType=RID).
template <ssize_t NumTombs>
constexpr auto DefaultLeafMaxForBench() -> int {
  const int tombs = EffectiveTombCapacity<NumTombs>();
  const int bytes = static_cast<int>(sizeof(GenericKey<8>) + sizeof(RID));
  return (BUSTUB_PAGE_SIZE - 16 - static_cast<int>(sizeof(size_t)) -
          tombs * static_cast<int>(sizeof(size_t))) /
         bytes;
}

// Matches the BPlusTree constructor's default internal_max_size = INTERNAL_PAGE_SLOT_CNT
// as expanded in BPlusTree's class template scope (ValueType=RID, not page_id_t).
constexpr auto DefaultInternalMaxForBench() -> int {
  return (BUSTUB_PAGE_SIZE - 12) /
         static_cast<int>(sizeof(GenericKey<8>) + sizeof(RID));
}

template <ssize_t NumTombs>
auto MakeBenchTree(const BenchConfig &cfg, page_id_t header_page_id, BufferPoolManager *bpm,
                   const Comparator &comparator) -> std::unique_ptr<BPlusTree<Key, BenchValue, Comparator, NumTombs>> {
  using TreeT = BPlusTree<Key, BenchValue, Comparator, NumTombs>;
  const int leaf_max =
      cfg.leaf_max_size > 0 ? cfg.leaf_max_size : DefaultLeafMaxForBench<NumTombs>();
  const int internal_max =
      cfg.internal_max_size > 0 ? cfg.internal_max_size : DefaultInternalMaxForBench();
  return std::make_unique<TreeT>("foo_pk", header_page_id, bpm, comparator, leaf_max, internal_max, true);
}

auto BuildThreadSpecs(const BenchConfig &cfg, const RoundRules &rules, const KeyPlan &plan)
    -> std::vector<ThreadSpec> {
  std::vector<ThreadSpec> specs;
  specs.reserve(cfg.roles.Total());
  size_t global_index = 0;

  for (size_t i = 0; i < cfg.roles.read; ++i) {
    ThreadSpec spec;
    spec.role = Role::Read;
    spec.role_index = i;
    spec.global_index = global_index++;
    specs.push_back(spec);
  }
  for (size_t i = 0; i < cfg.roles.write; ++i) {
    ThreadSpec spec;
    spec.role = Role::Write;
    spec.role_index = i;
    spec.global_index = global_index++;
    if (!rules.hotspot_writers && cfg.roles.write > 0) {
      const size_t regular_count = plan.regular_keys.size();
      spec.reg_begin = regular_count * i / cfg.roles.write;
      spec.reg_end = regular_count * (i + 1) / cfg.roles.write;
    }
    specs.push_back(spec);
  }
  for (size_t i = 0; i < cfg.roles.scan; ++i) {
    ThreadSpec spec;
    spec.role = Role::Scan;
    spec.role_index = i;
    spec.global_index = global_index++;
    specs.push_back(spec);
  }
  return specs;
}

template <ssize_t NumTombs>
auto RunRound(const RoundEnv &env, size_t round_index, uint64_t round_seed) -> RoundResult {
  const BenchConfig &cfg = *env.cfg;
  const KeyPlan &plan = *env.plan;
  const RoleCounts &roles = *env.roles;

  RoundResult result;
  result.round = round_index;
  result.round_seed = round_seed;
  ErrorLog errors;

  try {
    if (roles.write > 0 && !env.rules.hotspot_writers && plan.regular_keys.size() < roles.write) {
      errors.Record(ErrorPhase::Setup,
                    fmt::format("not enough regular keys ({}) for {} write threads; increase --keys",
                                plan.regular_keys.size(), roles.write));
    } else {
      auto disk_manager = std::make_unique<DiskManagerUnlimitedMemory>();
      auto bpm = std::make_unique<BufferPoolManager>(cfg.bpm_size, disk_manager.get());
      const page_id_t header_page_id = bpm->NewPage();
      auto key_schema = ParseCreateStatement("a bigint");
      Comparator comparator(key_schema.get());
      auto tree = MakeBenchTree<NumTombs>(cfg, header_page_id, bpm.get(), comparator);

      const auto prefill_start = Clock::now();
      for (size_t k = 0; k < cfg.keys; ++k) {
        const int64_t key = static_cast<int64_t>(k);
        Key key_obj = MakeKey(key);
        RID rid = InitialRid(key);
        if (!tree->Insert(key_obj, rid)) {
          errors.Record(ErrorPhase::Setup, fmt::format("prefill Insert key={} returned false", key));
          break;
        }
      }
      const auto prefill_end = Clock::now();
      result.prefill_ms =
          static_cast<double>(
              std::chrono::duration_cast<std::chrono::microseconds>(prefill_end - prefill_start).count()) /
          1000.0;

      if (!errors.HasError()) {
        const std::vector<ThreadSpec> specs = BuildThreadSpecs(cfg, env.rules, plan);
        std::vector<ThreadResult> results(specs.size());
        Barrier barrier(specs.size() + 1);
        std::vector<std::thread> threads;
        threads.reserve(specs.size());

        for (size_t ti = 0; ti < specs.size(); ++ti) {
          threads.emplace_back([&, ti]() {
            const ThreadSpec &spec = specs[ti];
            ThreadResult &out = results[ti];
            out.role = spec.role;
            out.role_index = spec.role_index;
            out.global_index = spec.global_index;

            std::unique_ptr<WorkerState> state;
            bool setup_ok = true;
            try {
              state = std::make_unique<WorkerState>(spec.role, spec.role_index, spec.global_index,
                                                    StreamSeed(env.round_seed, ti));
              state->reg_begin = spec.reg_begin;
              state->reg_end = spec.reg_end;
              if (spec.role == Role::Read && cfg.distribution == "sequential" && roles.read > 0) {
                state->sequential_cursor =
                    (static_cast<uint64_t>(spec.role_index) * static_cast<uint64_t>(plan.keys) /
                     static_cast<uint64_t>(roles.read)) %
                    static_cast<uint64_t>(plan.keys);
              }
              if (spec.role == Role::Scan && cfg.distribution == "sequential" && roles.scan > 0) {
                state->scan_cursor =
                    (static_cast<uint64_t>(spec.role_index) * static_cast<uint64_t>(plan.keys) /
                     static_cast<uint64_t>(roles.scan)) %
                    static_cast<uint64_t>(plan.keys);
              }
              if (spec.role == Role::Write && !env.rules.hotspot_writers) {
                const size_t owned = spec.reg_end - spec.reg_begin;
                if (owned == 0) {
                  errors.Record(ErrorPhase::Setup,
                                fmt::format("write thread {} has empty regular-key shard", ti));
                  setup_ok = false;
                } else {
                  state->writer_states.assign(owned, 1);
                  state->live_count = owned;
                  if (cfg.distribution == "zipf") {
                    state->writer_zipf = std::make_unique<ZipfSampler>(owned, cfg.zipf_s);
                  }
                }
              }
            } catch (const std::exception &ex) {
              errors.Record(ErrorPhase::Setup,
                            fmt::format("thread {} setup exception: {}", ti, ex.what()));
              setup_ok = false;
            } catch (...) {
              errors.Record(ErrorPhase::Setup, fmt::format("thread {} setup exception: unknown", ti));
              setup_ok = false;
            }

            // Warmup phase start barrier; every worker always participates.
            barrier.Wait();
            if (setup_ok && state && !errors.HasError() && cfg.warmup_ms > 0) {
              try {
                RunWarmup(*tree, env, *state, errors, &out.warmup_ops);
              } catch (const std::exception &ex) {
                errors.Record(ErrorPhase::Warmup,
                              fmt::format("thread {} warmup exception: {}", ti, ex.what()));
              } catch (...) {
                errors.Record(ErrorPhase::Warmup, fmt::format("thread {} warmup exception: unknown", ti));
              }
            }

            // Warmup end / measured start barrier.
            barrier.Wait();
            out.measured_begin_ns = NowNs();
            if (setup_ok && state && !errors.HasError()) {
              try {
                RunMeasured(*tree, env, *state, &out.metrics, errors);
              } catch (const std::exception &ex) {
                errors.Record(ErrorPhase::Measure,
                              fmt::format("thread {} measured-phase exception: {}", ti, ex.what()));
              } catch (...) {
                errors.Record(ErrorPhase::Measure,
                              fmt::format("thread {} measured-phase exception: unknown", ti));
              }
            }
            out.measured_end_ns = NowNs();

            if (setup_ok && state && spec.role == Role::Write && !env.rules.hotspot_writers) {
              try {
                out.regular_begin = state->reg_begin;
                out.final_states = std::move(state->writer_states);
              } catch (const std::exception &ex) {
                errors.Record(ErrorPhase::Setup,
                              fmt::format("thread {} final-state move exception: {}", ti, ex.what()));
              } catch (...) {
                errors.Record(ErrorPhase::Setup,
                              fmt::format("thread {} final-state move exception: unknown", ti));
              }
            }
          });
        }

        // Coordinator participates in the same two barriers.
        barrier.Wait();
        barrier.Wait();
        for (auto &thread : threads) {
          thread.join();
        }

        bool have_time = false;
        int64_t min_begin_ns = 0;
        int64_t max_end_ns = 0;
        for (const auto &res : results) {
          result.metrics.Add(res.metrics);
          result.warmup_ops += res.warmup_ops;
          if (res.measured_begin_ns > 0 && res.measured_end_ns >= res.measured_begin_ns) {
            if (!have_time) {
              min_begin_ns = res.measured_begin_ns;
              max_end_ns = res.measured_end_ns;
              have_time = true;
            } else {
              if (res.measured_begin_ns < min_begin_ns) {
                min_begin_ns = res.measured_begin_ns;
              }
              if (res.measured_end_ns > max_end_ns) {
                max_end_ns = res.measured_end_ns;
              }
            }
          }
        }
        result.elapsed_ns =
            (have_time && max_end_ns > min_begin_ns) ? static_cast<uint64_t>(max_end_ns - min_begin_ns) : 0ULL;

        if (!errors.HasError()) {
          result.verify = VerifyRound(*tree, env, results, errors);
        } else {
          result.verify.performed = false;
          result.verify.passed = false;
        }
      }
    }
  } catch (const std::exception &ex) {
    result.verify.performed = false;
    result.verify.passed = false;
    errors.Record(ErrorPhase::Setup, fmt::format("round exception: {}", ex.what()));
  } catch (...) {
    result.verify.performed = false;
    result.verify.passed = false;
    errors.Record(ErrorPhase::Setup, "round exception: unknown");
  }

  for (size_t i = 0; i < 4; ++i) {
    result.failures_by_phase[i] = errors.Count(static_cast<ErrorPhase>(i));
  }
  if (result.verify.performed) {
    result.verify.failures = result.failures_by_phase[static_cast<size_t>(ErrorPhase::Verify)];
    result.verify.passed = result.verify.failures == 0;
  }
  result.total_failures = errors.Total();
  result.errors = errors.Snapshot();
  result.passed = result.total_failures == 0 && result.verify.performed && result.verify.passed;
  return result;
}

// ---------------------------------------------------------------------------
// Summary statistics and output.
// ---------------------------------------------------------------------------

struct SeriesStats {
  double min = 0.0;
  double median = 0.0;
  double max = 0.0;
};

auto ComputeSeriesStats(const std::vector<double> &values) -> SeriesStats {
  SeriesStats stats;
  if (values.empty()) {
    return stats;
  }
  std::vector<double> sorted = values;
  std::sort(sorted.begin(), sorted.end());
  stats.min = sorted.front();
  stats.max = sorted.back();
  const size_t n = sorted.size();
  if ((n % 2) == 1) {
    stats.median = sorted[n / 2];
  } else {
    stats.median = (sorted[n / 2 - 1] + sorted[n / 2]) / 2.0;
  }
  return stats;
}

void WriteSeriesStatsJson(std::ostream &os, const std::vector<double> &values) {
  const SeriesStats stats = ComputeSeriesStats(values);
  os << "{\"median\":" << FormatDouble(stats.median) << ",\"min\":" << FormatDouble(stats.min)
     << ",\"max\":" << FormatDouble(stats.max) << ",\"values\":[";
  for (size_t i = 0; i < values.size(); ++i) {
    if (i != 0) {
      os << ',';
    }
    os << FormatDouble(values[i]);
  }
  os << "]}";
}

auto RatePerSecond(uint64_t count, uint64_t elapsed_ns) -> double {
  if (elapsed_ns == 0) {
    return 0.0;
  }
  return static_cast<double>(count) * 1000000000.0 / static_cast<double>(elapsed_ns);
}

auto BuildJsonReport(const BenchConfig &cfg, const RunMetadata &meta, const KeyPlan &plan,
                     const std::vector<RoundResult> &rounds,
                     const std::vector<std::string> &resolved_argv) -> std::string {
  std::ostringstream os;
  os << "{\n";
  os << "  \"schema\": \"bustub-btree-bench/v1\",\n";
  os << "  \"metadata\": {\n";
  os << "    \"tool\": \"bustub-btree-bench\",\n";
  os << "    \"git_head\": ";
  WriteJsonString(os, meta.git_head);
  os << ",\n";
  os << "    \"git_head_source\": ";
  WriteJsonString(os, meta.git_head_source);
  os << ",\n";
  os << "    \"build_type\": ";
  WriteJsonString(os, meta.build_type);
  os << ",\n";
  os << "    \"build_type_source\": ";
  WriteJsonString(os, meta.build_type_source);
  os << ",\n";
  os << "    \"compiler\": ";
  WriteJsonString(os, meta.compiler);
  os << ",\n";
  os << "    \"cxx_standard\": 201703,\n";
  os << "    \"os\": ";
  WriteJsonString(os, meta.os);
  os << ",\n";
  os << "    \"hardware_threads\": " << meta.hardware_threads << ",\n";
  os << "    \"timestamp_utc\": ";
  WriteJsonString(os, meta.timestamp_utc);
  os << ",\n";
  os << "    \"concurrency_mode_cli\": ";
  WriteJsonString(os, meta.concurrency_mode_cli);
  os << ",\n";
  os << "    \"concurrency_mode_env\": ";
  WriteJsonString(os, meta.concurrency_mode_env);
  os << ",\n";
  os << "    \"concurrency_mode_env_name\": ";
  WriteJsonString(os, kConcurrencyEnv);
  os << ",\n";
  os << "    \"latency_method\": \"steady_clock::now around public operation plus validation; "
        "thread-local log-linear histogram with 4 sub-buckets per octave; percentiles are bucket-midpoint "
        "estimates, max is exact; timing/validation overhead included\",\n";
  os << "    \"pin_cpus\": {\"requested\": " << (cfg.pin_cpus ? "true" : "false")
     << ", \"applied\": false, \"note\": \"not applied by harness; use external taskset/cpuset\"}\n";
  os << "  },\n";

  os << "  \"config\": {\n";
  os << "    \"workload\": ";
  WriteJsonString(os, cfg.workload);
  os << ",\n";
  os << "    \"threads_total\": " << cfg.threads << ",\n";
  os << "    \"role_threads\": {\"read\": " << cfg.roles.read << ", \"write\": " << cfg.roles.write
     << ", \"scan\": " << cfg.roles.scan << "},\n";
  os << "    \"ratios_percent\": {\"read\": " << cfg.read_ratio << ", \"write\": " << cfg.write_ratio
     << ", \"scan\": " << cfg.scan_ratio << "},\n";
  os << "    \"distribution\": ";
  WriteJsonString(os, cfg.distribution);
  os << ",\n";
  os << "    \"zipf_s\": " << FormatDouble(cfg.zipf_s) << ",\n";
  os << "    \"keys\": " << cfg.keys << ",\n";
  os << "    \"bpm_size\": " << cfg.bpm_size << ",\n";
  os << "    \"tombstones_requested\": " << cfg.tombstones << ",\n";
  os << "    \"tombstones_effective_capacity\": " << cfg.tombstones_effective << ",\n";
  os << "    \"leaf_max_size\": " << cfg.leaf_max_size << ",\n";
  os << "    \"internal_max_size\": " << cfg.internal_max_size << ",\n";
  os << "    \"duration_ms_per_round\": " << cfg.duration_ms << ",\n";
  os << "    \"warmup_ms_per_round\": " << cfg.warmup_ms << ",\n";
  os << "    \"repeats\": " << cfg.repeats << ",\n";
  os << "    \"base_seed\": \"" << cfg.base_seed << "\",\n";
  os << "    \"base_seed_hex\": \"" << Hex64(cfg.base_seed) << "\",\n";
  os << "    \"seed_spec\": ";
  WriteJsonString(os, cfg.seed_spec);
  os << ",\n";
  os << "    \"seed_was_random\": " << (cfg.seed_random ? "true" : "false") << ",\n";
  os << "    \"scan_length\": " << cfg.scan_length << ",\n";
  os << "    \"key_plan\": {\n";
  os << "      \"anchor_stride\": " << kAnchorStride << ",\n";
  os << "      \"anchor_count\": " << plan.anchor_count << ",\n";
  os << "      \"regular_count\": " << plan.regular_keys.size() << ",\n";
  os << "      \"hot_live_count\": " << plan.hot_live_keys.size() << ",\n";
  os << "      \"hot_live_keys\": [";
  for (size_t i = 0; i < plan.hot_live_keys.size(); ++i) {
    if (i != 0) {
      os << ", ";
    }
    os << plan.hot_live_keys[i];
  }
  os << "],\n";
  os << "      \"hot_churn_count\": " << plan.hot_churn_keys.size() << ",\n";
  os << "      \"hot_churn_keys\": [";
  for (size_t i = 0; i < plan.hot_churn_keys.size(); ++i) {
    if (i != 0) {
      os << ", ";
    }
    os << plan.hot_churn_keys[i];
  }
  os << "],\n";
  os << "      \"regular_writers\": " << (cfg.roles.write > 0 && cfg.distribution != "hotspot" ? "true" : "false")
     << ",\n";
  os << "      \"hotspot_writers\": " << (cfg.roles.write > 0 && cfg.distribution == "hotspot" ? "true" : "false")
     << ",\n";
  os << "      \"writer_ownership\": \"non-hotspot writers own disjoint contiguous slices of regular_keys; "
        "hotspot writers hammer shared hot_live duplicate inserts and race on shared hot_churn Remove/Insert; "
        "regular keys are untouched in hotspot mode\"\n";
  os << "    }\n";
  os << "  },\n";

  os << "  \"rounds\": [\n";
  for (size_t ri = 0; ri < rounds.size(); ++ri) {
    const RoundResult &rr = rounds[ri];
    const OpCounters &ops = rr.metrics.ops;
    const auto read_p = rr.metrics.read_latency.GetPercentiles();
    const auto write_p = rr.metrics.write_latency.GetPercentiles();
    const auto scan_p = rr.metrics.scan_latency.GetPercentiles();
    const double elapsed_sec = static_cast<double>(rr.elapsed_ns) / 1000000000.0;
    const double elapsed_ms = static_cast<double>(rr.elapsed_ns) / 1000000.0;

    os << "    {\n";
    os << "      \"round\": " << rr.round << ",\n";
    os << "      \"seed\": \"" << rr.round_seed << "\",\n";
    os << "      \"seed_hex\": \"" << Hex64(rr.round_seed) << "\",\n";
    os << "      \"passed\": " << (rr.passed ? "true" : "false") << ",\n";
    os << "      \"setup\": {\"prefill_ms\": " << FormatDouble(rr.prefill_ms, 3)
       << ", \"failures\": " << rr.failures_by_phase[static_cast<size_t>(ErrorPhase::Setup)] << "},\n";
    os << "      \"warmup\": {\"requested_ms\": " << cfg.warmup_ms << ", \"operations\": " << rr.warmup_ops
       << ", \"validation_failures\": " << rr.failures_by_phase[static_cast<size_t>(ErrorPhase::Warmup)]
       << "},\n";
    os << "      \"measurement\": {\n";
    os << "        \"elapsed_ns\": " << rr.elapsed_ns << ",\n";
    os << "        \"elapsed_ms\": " << FormatDouble(elapsed_ms, 3) << ",\n";
    os << "        \"elapsed_sec\": " << FormatDouble(elapsed_sec) << ",\n";
    os << "        \"validation_failures\": "
       << rr.failures_by_phase[static_cast<size_t>(ErrorPhase::Measure)] << ",\n";
    os << "        \"operations\": {\n";
    os << "          \"total_ops\": " << ops.TotalOps() << ",\n";
    os << "          \"read_ops\": " << ops.read_calls << ",\n";
    os << "          \"read_true\": " << ops.read_true << ",\n";
    os << "          \"read_false\": " << ops.read_false << ",\n";
    os << "          \"read_mutable_true\": " << ops.read_mutable_true << ",\n";
    os << "          \"read_mutable_false\": " << ops.read_mutable_false << ",\n";
    os << "          \"write_ops\": " << ops.write_calls << ",\n";
    os << "          \"write_insert_ops\": " << ops.write_insert_calls << ",\n";
    os << "          \"write_insert_true\": " << ops.write_insert_true << ",\n";
    os << "          \"write_insert_false\": " << ops.write_insert_false << ",\n";
    os << "          \"write_remove_ops\": " << ops.write_remove_calls << ",\n";
    os << "          \"write_expected_true\": " << ops.write_expected_true << ",\n";
    os << "          \"write_expected_true_ok\": " << ops.write_expected_true_ok << ",\n";
    os << "          \"write_expected_true_fail\": " << ops.write_expected_true_fail << ",\n";
    os << "          \"write_expected_false\": " << ops.write_expected_false << ",\n";
    os << "          \"write_expected_false_ok\": " << ops.write_expected_false_ok << ",\n";
    os << "          \"write_expected_false_fail\": " << ops.write_expected_false_fail << ",\n";
    os << "          \"write_unconstrained_inserts\": " << ops.write_unconstrained_inserts << ",\n";
    os << "          \"write_unconstrained_insert_true\": " << ops.write_unconstrained_insert_true << ",\n";
    os << "          \"write_unconstrained_insert_false\": " << ops.write_unconstrained_insert_false << ",\n";
    os << "          \"scan_ops\": " << ops.scan_calls << ",\n";
    os << "          \"scan_entries\": " << ops.scan_entries << ",\n";
    os << "          \"scan_reached_end\": " << ops.scan_reached_end << ",\n";
    os << "          \"scan_reached_limit\": " << ops.scan_reached_limit << "\n";
    os << "        },\n";
    os << "        \"throughput_ops_per_sec\": {\n";
    os << "          \"total\": " << FormatDouble(RatePerSecond(ops.TotalOps(), rr.elapsed_ns)) << ",\n";
    os << "          \"read\": " << FormatDouble(RatePerSecond(ops.read_calls, rr.elapsed_ns)) << ",\n";
    os << "          \"write\": " << FormatDouble(RatePerSecond(ops.write_calls, rr.elapsed_ns)) << ",\n";
    os << "          \"scan\": " << FormatDouble(RatePerSecond(ops.scan_calls, rr.elapsed_ns)) << ",\n";
    os << "          \"scan_entries\": " << FormatDouble(RatePerSecond(ops.scan_entries, rr.elapsed_ns)) << "\n";
    os << "        },\n";
    os << "        \"latency_ns\": {\n";
    os << "          \"read\": {\"count\": " << read_p.count << ", \"p50\": " << read_p.p50
       << ", \"p95\": " << read_p.p95 << ", \"p99\": " << read_p.p99 << ", \"max\": " << read_p.max << "},\n";
    os << "          \"write\": {\"count\": " << write_p.count << ", \"p50\": " << write_p.p50
       << ", \"p95\": " << write_p.p95 << ", \"p99\": " << write_p.p99 << ", \"max\": " << write_p.max << "},\n";
    os << "          \"scan\": {\"count\": " << scan_p.count << ", \"p50\": " << scan_p.p50
       << ", \"p95\": " << scan_p.p95 << ", \"p99\": " << scan_p.p99 << ", \"max\": " << scan_p.max << "}\n";
    os << "        }\n";
    os << "      },\n";
    os << "      \"verification\": {\"performed\": " << (rr.verify.performed ? "true" : "false")
       << ", \"passed\": " << (rr.verify.passed ? "true" : "false")
       << ", \"elapsed_ms\": " << FormatDouble(rr.verify.elapsed_ms, 3)
       << ", \"iterator_entries\": " << rr.verify.iterator_entries
       << ", \"point_checks\": " << rr.verify.point_checks
       << ", \"expected_live_nonchurn\": " << rr.verify.expected_live_nonchurn
       << ", \"validation_failures\": " << rr.verify.failures << "},\n";
    os << "      \"error_counts\": {\"total\": " << rr.total_failures
       << ", \"setup\": " << rr.failures_by_phase[static_cast<size_t>(ErrorPhase::Setup)]
       << ", \"warmup\": " << rr.failures_by_phase[static_cast<size_t>(ErrorPhase::Warmup)]
       << ", \"measurement\": " << rr.failures_by_phase[static_cast<size_t>(ErrorPhase::Measure)]
       << ", \"verification\": " << rr.failures_by_phase[static_cast<size_t>(ErrorPhase::Verify)] << "},\n";
    os << "      \"errors\": [";
    for (size_t ei = 0; ei < rr.errors.size(); ++ei) {
      if (ei != 0) {
        os << ", ";
      }
      WriteJsonString(os, rr.errors[ei]);
    }
    os << "]\n";
    os << "    }" << (ri + 1 < rounds.size() ? "," : "") << "\n";
  }
  os << "  ],\n";

  std::vector<double> elapsed_ms_values;
  std::vector<double> total_rates;
  std::vector<double> read_rates;
  std::vector<double> write_rates;
  std::vector<double> scan_rates;
  std::vector<double> scan_entry_rates;
  std::vector<double> lat_read_p50;
  std::vector<double> lat_read_p95;
  std::vector<double> lat_read_p99;
  std::vector<double> lat_read_max;
  std::vector<double> lat_write_p50;
  std::vector<double> lat_write_p95;
  std::vector<double> lat_write_p99;
  std::vector<double> lat_write_max;
  std::vector<double> lat_scan_p50;
  std::vector<double> lat_scan_p95;
  std::vector<double> lat_scan_p99;
  std::vector<double> lat_scan_max;
  size_t rounds_passed = 0;
  uint64_t total_failures = 0;
  for (const auto &rr : rounds) {
    if (rr.passed) {
      rounds_passed++;
    }
    total_failures += rr.total_failures;
    elapsed_ms_values.push_back(static_cast<double>(rr.elapsed_ns) / 1000000.0);
    total_rates.push_back(RatePerSecond(rr.metrics.ops.TotalOps(), rr.elapsed_ns));
    read_rates.push_back(RatePerSecond(rr.metrics.ops.read_calls, rr.elapsed_ns));
    write_rates.push_back(RatePerSecond(rr.metrics.ops.write_calls, rr.elapsed_ns));
    scan_rates.push_back(RatePerSecond(rr.metrics.ops.scan_calls, rr.elapsed_ns));
    scan_entry_rates.push_back(RatePerSecond(rr.metrics.ops.scan_entries, rr.elapsed_ns));
    const auto rp = rr.metrics.read_latency.GetPercentiles();
    const auto wp = rr.metrics.write_latency.GetPercentiles();
    const auto sp = rr.metrics.scan_latency.GetPercentiles();
    lat_read_p50.push_back(static_cast<double>(rp.p50));
    lat_read_p95.push_back(static_cast<double>(rp.p95));
    lat_read_p99.push_back(static_cast<double>(rp.p99));
    lat_read_max.push_back(static_cast<double>(rp.max));
    lat_write_p50.push_back(static_cast<double>(wp.p50));
    lat_write_p95.push_back(static_cast<double>(wp.p95));
    lat_write_p99.push_back(static_cast<double>(wp.p99));
    lat_write_max.push_back(static_cast<double>(wp.max));
    lat_scan_p50.push_back(static_cast<double>(sp.p50));
    lat_scan_p95.push_back(static_cast<double>(sp.p95));
    lat_scan_p99.push_back(static_cast<double>(sp.p99));
    lat_scan_max.push_back(static_cast<double>(sp.max));
  }
  const bool all_passed = rounds_passed == rounds.size() && !rounds.empty();

  os << "  \"summary\": {\n";
  os << "    \"rounds\": " << rounds.size() << ",\n";
  os << "    \"rounds_passed\": " << rounds_passed << ",\n";
  os << "    \"all_rounds_passed\": " << (all_passed ? "true" : "false") << ",\n";
  os << "    \"total_validation_failures\": " << total_failures << ",\n";
  os << "    \"elapsed_ms\": ";
  WriteSeriesStatsJson(os, elapsed_ms_values);
  os << ",\n";
  os << "    \"throughput_ops_per_sec\": {\n";
  os << "      \"total\": ";
  WriteSeriesStatsJson(os, total_rates);
  os << ",\n      \"read\": ";
  WriteSeriesStatsJson(os, read_rates);
  os << ",\n      \"write\": ";
  WriteSeriesStatsJson(os, write_rates);
  os << ",\n      \"scan\": ";
  WriteSeriesStatsJson(os, scan_rates);
  os << ",\n      \"scan_entries\": ";
  WriteSeriesStatsJson(os, scan_entry_rates);
  os << "\n    },\n";
  os << "    \"latency_ns\": {\n";
  os << "      \"read\": {\n";
  os << "        \"p50\": ";
  WriteSeriesStatsJson(os, lat_read_p50);
  os << ",\n        \"p95\": ";
  WriteSeriesStatsJson(os, lat_read_p95);
  os << ",\n        \"p99\": ";
  WriteSeriesStatsJson(os, lat_read_p99);
  os << ",\n        \"max\": ";
  WriteSeriesStatsJson(os, lat_read_max);
  os << "\n      },\n";
  os << "      \"write\": {\n";
  os << "        \"p50\": ";
  WriteSeriesStatsJson(os, lat_write_p50);
  os << ",\n        \"p95\": ";
  WriteSeriesStatsJson(os, lat_write_p95);
  os << ",\n        \"p99\": ";
  WriteSeriesStatsJson(os, lat_write_p99);
  os << ",\n        \"max\": ";
  WriteSeriesStatsJson(os, lat_write_max);
  os << "\n      },\n";
  os << "      \"scan\": {\n";
  os << "        \"p50\": ";
  WriteSeriesStatsJson(os, lat_scan_p50);
  os << ",\n        \"p95\": ";
  WriteSeriesStatsJson(os, lat_scan_p95);
  os << ",\n        \"p99\": ";
  WriteSeriesStatsJson(os, lat_scan_p99);
  os << ",\n        \"max\": ";
  WriteSeriesStatsJson(os, lat_scan_max);
  os << "\n      }\n";
  os << "    }\n";
  os << "  },\n";

  os << "  \"reproduce\": {\n";
  os << "    \"argv\": [";
  for (size_t i = 0; i < resolved_argv.size(); ++i) {
    if (i != 0) {
      os << ", ";
    }
    WriteJsonString(os, resolved_argv[i]);
  }
  os << "],\n";
  os << "    \"command\": ";
  WriteJsonString(os, JoinCommand(resolved_argv));
  os << ",\n";
  os << "    \"base_seed\": \"" << cfg.base_seed << "\",\n";
  os << "    \"base_seed_hex\": \"" << Hex64(cfg.base_seed) << "\",\n";
  os << "    \"concurrency_mode_env_name\": ";
  WriteJsonString(os, kConcurrencyEnv);
  os << ",\n";
  os << "    \"concurrency_mode_env\": ";
  WriteJsonString(os, meta.concurrency_mode_env);
  os << "\n  }\n";
  os << "}\n";
  return os.str();
}

void PrintHumanReport(const BenchConfig &cfg, const RunMetadata &meta, const KeyPlan &plan,
                      const std::vector<RoundResult> &rounds,
                      const std::vector<std::string> &resolved_argv, std::ostream &os) {
  os << fmt::format(
      "[info] schema=bustub-btree-bench/v1 workload={} distribution={} keys={} threads={} "
      "(read={},write={},scan={}; ratios={}/{}/{}) bpm={} tombstones={} (effective_capacity={}) "
      "leaf_max={} internal_max={} seed={} repeats={}\n",
      cfg.workload, cfg.distribution, cfg.keys, cfg.threads, cfg.roles.read, cfg.roles.write, cfg.roles.scan,
      cfg.read_ratio, cfg.write_ratio, cfg.scan_ratio, cfg.bpm_size, cfg.tombstones, cfg.tombstones_effective,
      cfg.leaf_max_size, cfg.internal_max_size, cfg.base_seed, cfg.repeats);
  os << fmt::format(
      "[info] duration_ms={} warmup_ms={} scan_length={} zipf_s={:.3f} git_head={} build_type={} "
      "concurrency_mode_env={} (cli={}) pin_cpus={} (not applied)\n",
      cfg.duration_ms, cfg.warmup_ms, cfg.scan_length, cfg.zipf_s, meta.git_head, meta.build_type,
      meta.concurrency_mode_env.empty() ? "unset" : meta.concurrency_mode_env,
      meta.concurrency_mode_cli.empty() ? "unset" : meta.concurrency_mode_cli,
      cfg.pin_cpus ? "requested" : "off");
  os << fmt::format("[info] reproduce={}\n", JoinCommand(resolved_argv));
  os << fmt::format(
      "[info] key_plan regular={} anchors={} hot_live={} hot_churn={} regular_writers={} hotspot_writers={}\n",
      plan.regular_keys.size(), plan.anchor_count, plan.hot_live_keys.size(), plan.hot_churn_keys.size(),
      cfg.roles.write > 0 && cfg.distribution != "hotspot" ? "true" : "false",
      cfg.roles.write > 0 && cfg.distribution == "hotspot" ? "true" : "false");

  for (const auto &rr : rounds) {
    const OpCounters &ops = rr.metrics.ops;
    const auto rp = rr.metrics.read_latency.GetPercentiles();
    const auto wp = rr.metrics.write_latency.GetPercentiles();
    const auto sp = rr.metrics.scan_latency.GetPercentiles();
    const double elapsed_ms = static_cast<double>(rr.elapsed_ns) / 1000000.0;
    os << fmt::format(
        "[round {}] passed={} seed={} elapsed_ms={:.3f} ops={} ops_per_sec={:.3f} "
        "(read={:.3f} write={:.3f} scan={:.3f} scan_entries={:.3f})\n",
        rr.round, rr.passed ? "true" : "false", rr.round_seed, elapsed_ms, ops.TotalOps(),
        RatePerSecond(ops.TotalOps(), rr.elapsed_ns), RatePerSecond(ops.read_calls, rr.elapsed_ns),
        RatePerSecond(ops.write_calls, rr.elapsed_ns), RatePerSecond(ops.scan_calls, rr.elapsed_ns),
        RatePerSecond(ops.scan_entries, rr.elapsed_ns));
    os << fmt::format(
        "        read(ops/true/false/mut_true/mut_false)={}/{}/{}/{}/{} "
        "write(ops/insert_true/insert_false/remove/exp_true_ok_fail/exp_false_ok_fail)="
        "{}/{}/{}/{}/{}/{}/{}/{} "
        "scan(ops/entries/end/limit)={}/{}/{}/{}\n",
        ops.read_calls, ops.read_true, ops.read_false, ops.read_mutable_true, ops.read_mutable_false,
        ops.write_calls, ops.write_insert_true, ops.write_insert_false, ops.write_remove_calls,
        ops.write_expected_true_ok, ops.write_expected_true_fail, ops.write_expected_false_ok,
        ops.write_expected_false_fail, ops.scan_calls, ops.scan_entries, ops.scan_reached_end,
        ops.scan_reached_limit);
    os << fmt::format(
        "        latency_ns p50/p95/p99/max read={}/{}/{}/{} write={}/{}/{}/{} scan={}/{}/{}/{} "
        "verify(performed/passed/ms/points/entries)={}/{}/{:.3f}/{}/{} warmup_ops={} errors={}\n",
        rp.p50, rp.p95, rp.p99, rp.max, wp.p50, wp.p95, wp.p99, wp.max, sp.p50, sp.p95, sp.p99, sp.max,
        rr.verify.performed ? "true" : "false", rr.verify.passed ? "true" : "false", rr.verify.elapsed_ms,
        rr.verify.point_checks, rr.verify.iterator_entries, rr.warmup_ops, rr.total_failures);
    for (const auto &err : rr.errors) {
      os << "        " << err << "\n";
    }
  }
  size_t passed = 0;
  for (const auto &rr : rounds) {
    if (rr.passed) {
      passed++;
    }
  }
  os << fmt::format("[summary] rounds={} passed={} all_rounds_passed={}\n", rounds.size(), passed,
                    passed == rounds.size() && !rounds.empty() ? "true" : "false");
}

auto DefaultBuildTypeProbe() -> std::string {
#if defined(NDEBUG) && defined(__OPTIMIZE__)
  return "unknown(release-like: NDEBUG+__OPTIMIZE__; pass --build-type to confirm)";
#elif defined(NDEBUG)
  return "unknown(NDEBUG without __OPTIMIZE__; pass --build-type)";
#else
  return "unknown(unoptimized-like: no NDEBUG; pass --build-type to confirm)";
#endif
}

auto CompilerProbe() -> std::string {
#if defined(__clang__)
  return fmt::format("clang {}", __clang_version__);
#elif defined(__GNUC__)
  return fmt::format("gcc {}", __VERSION__);
#elif defined(_MSC_VER)
  return fmt::format("msvc {}", _MSC_VER);
#else
  return "unknown";
#endif
}

auto OsProbe() -> std::string {
#if defined(_WIN32)
  return "windows";
#elif defined(__linux__)
  return "linux";
#elif defined(__APPLE__)
  return "macos";
#else
  return "other";
#endif
}

template <ssize_t NumTombs>
auto ExecuteBenchmark(const BenchConfig &cfg, const KeyPlan &plan, const RunMetadata &meta,
                      const std::vector<std::string> &resolved_argv) -> int {
  BenchConfig effective = cfg;
  effective.leaf_max_size =
      cfg.leaf_max_size > 0 ? cfg.leaf_max_size : DefaultLeafMaxForBench<NumTombs>();
  effective.internal_max_size =
      cfg.internal_max_size > 0 ? cfg.internal_max_size : DefaultInternalMaxForBench();

  RoundRules rules;
  if (cfg.roles.write > 0) {
    if (cfg.distribution == "hotspot") {
      rules.hotspot_writers = true;
    } else {
      rules.regular_writers = true;
    }
  }

  std::unique_ptr<ZipfSampler> zipf;
  if (cfg.distribution == "zipf") {
    zipf = std::make_unique<ZipfSampler>(plan.keys, cfg.zipf_s);
  }

  RoundEnv env;
  env.cfg = &effective;
  env.plan = &plan;
  env.roles = &cfg.roles;
  env.rules = rules;
  env.global_zipf = zipf.get();

  std::vector<RoundResult> rounds;
  rounds.reserve(cfg.repeats);
  for (size_t round = 0; round < cfg.repeats; ++round) {
    const uint64_t seed = RoundSeed(cfg.base_seed, round);
    env.round_seed = seed;
    rounds.push_back(RunRound<NumTombs>(env, round, seed));
  }

  const std::string json = BuildJsonReport(effective, meta, plan, rounds, resolved_argv);
  std::ostream &human = effective.json_path == "-" ? std::cerr : std::cout;
  PrintHumanReport(effective, meta, plan, rounds, resolved_argv, human);

  bool failed = false;
  for (const auto &round : rounds) {
    if (!round.passed) {
      failed = true;
    }
  }

  if (!effective.json_path.empty()) {
    if (effective.json_path == "-") {
      std::cout << json;
      std::cout.flush();
      if (!std::cout) {
        std::cerr << "[error] failed to write JSON to stdout\n";
        return 1;
      }
    } else {
      std::ofstream out(effective.json_path, std::ios::out | std::ios::trunc | std::ios::binary);
      if (!out) {
        std::cerr << fmt::format("[error] cannot open --json output '{}'\n", effective.json_path);
        return 1;
      }
      out << json;
      out.flush();
      if (!out) {
        std::cerr << fmt::format("[error] failed while writing --json output '{}'\n", effective.json_path);
        return 1;
      }
    }
  }
  return failed ? 1 : 0;
}

}  // namespace
}  // namespace bustub

auto main(int argc, char **argv) -> int {
  using namespace bustub;

  CliOptions cli;
  std::string error;
  if (!ParseCli(argc, argv, &cli, &error)) {
    std::cerr << fmt::format("[error] {}\n", error);
    std::cerr << "Use --help for usage.\n";
    return 2;
  }
  if (cli.help) {
    PrintUsage(std::cout);
    return 0;
  }

  BenchConfig cfg;
  if (!ResolveConfig(cli, &cfg, &error)) {
    std::cerr << fmt::format("[error] {}\n", error);
    std::cerr << "Use --help for usage.\n";
    return 2;
  }

  const KeyPlan plan = BuildKeyPlan(cfg.keys);
  if (cfg.roles.write > 0 && cfg.distribution != "hotspot" && plan.regular_keys.size() < cfg.roles.write) {
    std::cerr << fmt::format(
        "[error] not enough regular keys ({}) for {} write threads for --keys {}; increase --keys or reduce "
        "write threads\n",
        plan.regular_keys.size(), cfg.roles.write, cfg.keys);
    return 2;
  }
  if (cfg.distribution == "hotspot" && (plan.hot_live_keys.empty() || plan.hot_churn_keys.empty())) {
    std::cerr << fmt::format("[error] hotspot distribution requires non-empty hot_live and hot_churn sets; "
                             "increase --keys (currently {})\n",
                             cfg.keys);
    return 2;
  }

  if (!cfg.concurrency_mode_cli.empty()) {
    if (!SetEnvString(kConcurrencyEnv, cfg.concurrency_mode_cli)) {
      std::cerr << fmt::format("[error] failed to set {}={}\n", kConcurrencyEnv, cfg.concurrency_mode_cli);
      return 2;
    }
  }

  // Build a reproduction argv with --seed random replaced by the actual seed.
  std::vector<std::string> resolved_argv;
  resolved_argv.reserve(static_cast<size_t>(argc) + 2);
  for (int i = 0; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--seed") {
      resolved_argv.push_back(arg);
      if (i + 1 < argc) {
        resolved_argv.push_back(std::to_string(cfg.base_seed));
        ++i;
      }
    } else if (arg.rfind("--seed=", 0) == 0) {
      resolved_argv.push_back("--seed=" + std::to_string(cfg.base_seed));
    } else {
      resolved_argv.push_back(arg);
    }
  }

  RunMetadata meta;
  if (!cfg.git_head_override.empty()) {
    meta.git_head = cfg.git_head_override;
    meta.git_head_source = "cli";
  } else {
    meta.git_head = RunCommandFirstLine("git rev-parse HEAD");
    meta.git_head_source = "git rev-parse HEAD";
  }
  if (!cfg.build_type.empty()) {
    meta.build_type = cfg.build_type;
    meta.build_type_source = "cli";
  } else {
    meta.build_type = DefaultBuildTypeProbe();
    meta.build_type_source = "compile-time-NDEBUG-probe";
  }
  meta.compiler = CompilerProbe();
  meta.os = OsProbe();
  meta.hardware_threads = std::thread::hardware_concurrency();
  meta.timestamp_utc = UtcNow();
  meta.concurrency_mode_cli = cfg.concurrency_mode_cli;
  meta.concurrency_mode_env = GetEnvString(kConcurrencyEnv);
  meta.pin_cpus_requested = cfg.pin_cpus;

  try {
    switch (cfg.tombstones) {
      case -1:
        return ExecuteBenchmark<-1>(cfg, plan, meta, resolved_argv);
      case 0:
        return ExecuteBenchmark<0>(cfg, plan, meta, resolved_argv);
      case 1:
        return ExecuteBenchmark<1>(cfg, plan, meta, resolved_argv);
      case 2:
        return ExecuteBenchmark<2>(cfg, plan, meta, resolved_argv);
      case 3:
        return ExecuteBenchmark<3>(cfg, plan, meta, resolved_argv);
      default:
        std::cerr << fmt::format("[error] unsupported --tombstones {}\n", cfg.tombstones);
        return 2;
    }
  } catch (const std::exception &ex) {
    std::cerr << fmt::format("[fatal] {}\n[reproduce] {}\n", ex.what(), JoinCommand(resolved_argv));
    return 1;
  } catch (...) {
    std::cerr << fmt::format("[fatal] unknown exception\n[reproduce] {}\n", JoinCommand(resolved_argv));
    return 1;
  }
}
