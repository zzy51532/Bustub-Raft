// T05 probe A: WalWriter Submit/Stop race (old code could block forever / double-join).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "replication/wal_entry.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"

using namespace bustub::replication;
using Clock = std::chrono::steady_clock;

namespace {

auto ElapsedMs(Clock::time_point start) -> long {
  return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

class SlowStorage : public WalStorage {
 public:
  auto Append(const WalEntry &entry, std::string *error) -> bool override { return AppendBatch({entry}, error); }
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override {
    (void)error;
    std::this_thread::sleep_for(std::chrono::microseconds(300));
    appended_.fetch_add(entries.size());
    return true;
  }
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool override {
    (void)entries;
    (void)error;
    return true;
  }
  auto RewindTo(std::size_t records, std::string *error) -> bool override {
    (void)records;
    (void)error;
    return true;
  }
  auto Reset(std::string *error) -> bool override {
    (void)error;
    return true;
  }
  auto SizeBytes() const -> std::uint64_t override { return 0; }
  auto RecordCount() const -> std::size_t override { return appended_.load(); }
  auto FsyncCount() const -> std::uint64_t override { return 0; }

 private:
  std::atomic<std::size_t> appended_{0};
};

auto MakeEntry(int i) -> WalEntry {
  WalEntry entry;
  entry.term = 1;
  entry.lsn = i;
  entry.payload = "v" + std::to_string(i);
  return entry;
}

}  // namespace

int main() {
  int failures = 0;

  // ---- Case 1: readers keep Append()ing while Stop() runs. Old Submit could enqueue after
  // the IO thread had already exited -> task never done -> hang forever. We join with a
  // hard deadline here; the whole probe is additionally wrapped in `timeout` by the runner.
  {
    SlowStorage storage;
    WalWriter writer{&storage};
    std::string error;
    if (!writer.Start(&error)) {
      std::printf("CASE1 FAIL: Start: %s\n", error.c_str());
      return 1;
    }
    std::atomic<bool> go{true};
    std::atomic<int> rejected{0};
    std::atomic<int> accepted{0};
    std::vector<std::thread> producers;
    for (int t = 0; t < 8; t++) {
      producers.emplace_back([&, t] {
        int i = 0;
        while (go.load()) {
          if (writer.AppendBatch({MakeEntry(t * 100000 + i++)}, &error)) {
            accepted++;
          } else {
            rejected++;
          }
        }
      });
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    const auto start = Clock::now();
    writer.Stop();  // must return, must not deadlock with producers
    const long stop_ms = ElapsedMs(start);
    go = false;
    for (auto &th : producers) {
      th.join();
    }
    std::printf("CASE1 stop_ms=%ld accepted=%d rejected=%d\n", stop_ms, accepted.load(), rejected.load());
    if (stop_ms > 3000) {
      std::printf("CASE1 FAIL: Stop took %ldms\n", stop_ms);
      failures++;
    }
    // After Stop, all further appends must fail fast instead of hanging.
    const auto after = Clock::now();
    const bool ok = writer.AppendBatch({MakeEntry(1)}, &error);
    const long after_ms = ElapsedMs(after);
    std::printf("CASE1 after_stop_append ok=%d ms=%ld\n", ok ? 1 : 0, after_ms);
    if (ok || after_ms > 1000) {
      std::printf("CASE1 FAIL: append after stop\n");
      failures++;
    }
  }

  // ---- Case 2: concurrent Stop() from several threads (old code: double join = UB/abort).
  {
    SlowStorage storage;
    WalWriter writer{&storage};
    std::string error;
    if (!writer.Start(&error)) {
      std::printf("CASE2 FAIL: Start\n");
      return 1;
    }
    std::vector<std::thread> stoppers;
    for (int t = 0; t < 4; t++) {
      stoppers.emplace_back([&] { writer.Stop(); });
    }
    for (auto &th : stoppers) {
      th.join();
    }
    std::printf("CASE2 concurrent Stop returned\n");
  }

  // ---- Case 3: Stop() with nothing running is a no-op; Start after Stop is refused.
  {
    SlowStorage storage;
    WalWriter writer{&storage};
    writer.Stop();
    std::string error;
    const bool restarted = writer.Start(&error);
    std::printf("CASE3 stop-idle ok, restart_after_stop=%d\n", restarted ? 1 : 0);
    if (restarted) {
      std::printf("CASE3 FAIL: wal writer restarted after stop\n");
      failures++;
    }
  }

  std::printf(failures == 0 ? "PROBE_WAL: PASS\n" : "PROBE_WAL: FAIL\n");
  return failures == 0 ? 0 : 1;
}
