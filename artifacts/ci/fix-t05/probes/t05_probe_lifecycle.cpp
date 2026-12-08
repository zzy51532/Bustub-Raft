// T05 probe B: ReplicaServer B6 lifecycle guarantees (idempotency, no restart,
// concurrent StartRaft/StopRaft/Shutdown, fast-fail during stopping).
#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/tcp_transport.h"
#include "replication/wal_log.h"

using namespace bustub::replication;
using Clock = std::chrono::steady_clock;

namespace {

int failures = 0;

auto ElapsedMs(Clock::time_point start) -> long {
  return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count());
}

auto PickPort(int base) -> int {
  for (int port = base; port < base + 40; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

void Check(bool ok, const char *what) {
  std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what);
  if (!ok) {
    failures++;
  }
}

}  // namespace

int main() {
  Logger::Configure(false, 0, LogLevel::kWarn);

  // ---- Case 1: Start() idempotent; second Start false; still serving; Stop->Start false.
  {
    const int port = PickPort(21100);
    if (port < 0) {
      std::printf("CASE1 SKIP: no free port\n");
      return 1;
    }
    std::printf("CASE1 double Start / restart-after-Stop (port=%d)\n", port);
    ReplicaServer server{0, port};
    Check(server.Start(), "first Start true");
    Check(!server.Start(), "second Start returns false (no terminate)");
    Check(TcpTransport::Probe(port, 500), "server still serving after duplicate Start");
    server.Stop();
    Check(!server.Start(), "Start after Stop refused");
    server.Stop();  // idempotent
    Check(true, "second Stop returns");
  }

  // ---- Case 2: concurrent StartRaft / StopRaft (old code: double join UB / terminate).
  {
    const int port = PickPort(21150);
    std::printf("CASE2 concurrent StartRaft/StopRaft (port=%d)\n", port);
    ReplicaServer server{1, port};
    server.SetClusterPorts({port});
    Check(server.Start(), "Start true");
    {
      std::vector<std::thread> starters;
      for (int i = 0; i < 8; i++) {
        starters.emplace_back([&server] { server.StartRaft(); });
      }
      for (auto &thread : starters) {
        thread.join();
      }
      Check(true, "8 concurrent StartRaft returned");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    {
      std::vector<std::thread> stoppers;
      const auto start = Clock::now();
      for (int i = 0; i < 8; i++) {
        stoppers.emplace_back([&server] { server.StopRaft(); });
      }
      for (auto &thread : stoppers) {
        thread.join();
      }
      Check(ElapsedMs(start) < 3000, "8 concurrent StopRaft returned quickly");
    }
    server.StartRaft();  // restart is allowed for StopRaft (tests depend on it)
    server.StopRaft();
    Check(true, "StartRaft after StopRaft works");
    server.Stop();
  }

  // ---- Case 3: concurrent Shutdown (old code: double join, possible UB); must be serialized.
  {
    const int port = PickPort(21200);
    std::printf("CASE3 4 concurrent Shutdown (port=%d)\n", port);
    ReplicaServer server{2, port};
    server.SetClusterPorts({port});
    Check(server.Start(), "Start true");
    server.StartRaft();
    const auto start = Clock::now();
    std::vector<std::thread> stoppers;
    for (int i = 0; i < 4; i++) {
      stoppers.emplace_back([&server] { server.Shutdown(); });
    }
    for (auto &thread : stoppers) {
      thread.join();
    }
    Check(ElapsedMs(start) < 5000, "4 concurrent Shutdown returned in <5s");
    server.Shutdown();  // idempotent third call
    Check(true, "repeated Shutdown returns");
  }

  // ---- Case 4: Propose fast-fail while stopping (must not wait 10s).
  {
    const int port = PickPort(21250);
    std::printf("CASE4 Propose fast-fail after Stop (port=%d)\n", port);
    ReplicaServer server{3, port};
    server.SetClusterPorts({port});
    Check(server.Start(), "Start true");
    server.Stop();  // stopping_ set
    const auto propose_start = Clock::now();
    const auto propose = server.Propose("x=1", 1);
    const long propose_ms = ElapsedMs(propose_start);
    Check(!propose.success && propose_ms < 500, "Propose fails fast during stopping");
    std::printf("  propose_ms=%ld\n", propose_ms);
  }

  // ---- Case 5: full Shutdown order with a real WalLog (WalWriter thread must be joined).
  {
    const std::string dir = "/tmp/t05_probe_wal_" + std::to_string(static_cast<long>(::getpid()));
    std::string error;
    WalLog wal{dir};
    Check(wal.Open(&error), "WalLog.Open");
    const int port = PickPort(21300);
    std::printf("CASE5 Shutdown order with WalWriter (port=%d)\n", port);
    ReplicaServer server{4, port};
    server.SetWalStorage(&wal);
    Check(server.RecoverFromWal(&error), "RecoverFromWal starts WalWriter");
    server.SetClusterPorts({port});
    Check(server.Start(), "Start true");
    server.StartRaft();
    const auto start = Clock::now();
    server.Shutdown();
    const long shutdown_ms = ElapsedMs(start);
    std::printf("  shutdown_ms=%ld\n", shutdown_ms);
    Check(shutdown_ms < 5000, "Shutdown with WalWriter returned in <5s");
    server.Shutdown();
    Check(true, "repeated Shutdown after WalWriter stop returns");
  }

  std::printf(failures == 0 ? "PROBE_LIFECYCLE: PASS\n" : "PROBE_LIFECYCLE: FAIL\n");
  return failures == 0 ? 0 : 1;
}
