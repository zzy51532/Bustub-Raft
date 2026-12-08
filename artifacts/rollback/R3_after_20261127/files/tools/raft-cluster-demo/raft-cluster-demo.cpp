//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft-cluster-demo.cpp
//
// 对称 Raft 的多进程演示：三个 replicationd 进程，每个都是完整的 Raft 节点。
// 没有"leader 进程"——谁当 leader 由它们自己选举决定。
//
// 用法：raft-cluster-demo [--base-port N]
// 仅 POSIX（fork/exec + kill）；Windows 上打印提示并退出。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replication/tcp_transport.h"

#if defined(_WIN32)
auto main() -> int {
  std::printf("raft-cluster-demo: POSIX only (use symmetric_raft_test on Windows)\n");
  return 0;
}
#else

#include <csignal>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <filesystem>

namespace {

constexpr int kNodes = 3;
constexpr int kPortStride = 2;

auto SelfDirectory() -> std::string {
  char buffer[4096] = {0};
  const ssize_t length = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (length <= 0) {
    return ".";
  }
  std::string path{buffer};
  const auto slash = path.find_last_of('/');
  return slash == std::string::npos ? "." : path.substr(0, slash);
}

auto WaitPort(int port, int timeout_ms) -> bool {
  return bustub::replication::TcpTransport::Probe(port, timeout_ms);
}

struct Child {
  pid_t pid{-1};
  int id{0};
};

/** 0 = 不自动打快照；由环境变量 RAFT_DEMO_SNAPSHOT_MS 打开（用来演练落后节点追快照）。 */
int g_snapshot_interval_ms = 0;

auto Spawn(const std::string &daemon, int id, int port, const std::vector<int> &ports, const std::string &tmp_dir,
           bool fresh) -> pid_t {
  std::string peers;
  for (int i = 0; i < kNodes; i++) {
    if (i != 0) {
      peers += ",";
    }
    peers += std::to_string(i) + ":" + std::to_string(ports[i]);
  }
  // 每个节点一个分段 WAL 目录（产品化形态）；.wal 单文件已经是测试/兼容路径。
  const std::string data_dir = tmp_dir + "/node-" + std::to_string(id);
  const std::string hs = tmp_dir + "/node-" + std::to_string(id) + ".hs";
  const std::string snap_dir = tmp_dir + "/node-" + std::to_string(id) + ".snapdir";
  if (fresh) {
    std::filesystem::remove_all(data_dir);
    std::filesystem::remove(hs);
    std::filesystem::remove_all(snap_dir);
  }

  std::fflush(stdout);
  std::fflush(stderr);
  const pid_t pid = ::fork();
  if (pid != 0) {
    return pid;
  }
  // 子进程：把 stdout/stderr 写到日志文件，然后 exec replicationd。
  const std::string log = tmp_dir + "/node-" + std::to_string(id) + ".log";
  if (std::freopen(log.c_str(), "w", stdout) == nullptr) {
    ::_exit(2);
  }
  ::dup2(fileno(stdout), fileno(stderr));

  const std::string id_arg = std::to_string(id);
  const std::string port_arg = std::to_string(port);
  const std::string interval_arg = std::to_string(g_snapshot_interval_ms);
  if (g_snapshot_interval_ms > 0) {
    ::execl(daemon.c_str(), daemon.c_str(), "--id", id_arg.c_str(), "--port", port_arg.c_str(), "--peers",
            peers.c_str(), "--data-dir", data_dir.c_str(), "--hard-state", hs.c_str(), "--snapshot-dir",
            snap_dir.c_str(), "--snapshot-interval-ms", interval_arg.c_str(), static_cast<char *>(nullptr));
  } else {
    ::execl(daemon.c_str(), daemon.c_str(), "--id", id_arg.c_str(), "--port", port_arg.c_str(), "--peers",
            peers.c_str(), "--data-dir", data_dir.c_str(), "--hard-state", hs.c_str(), "--snapshot-dir",
            snap_dir.c_str(), static_cast<char *>(nullptr));
  }
  ::_exit(3);
}

void Kill(pid_t pid) {
  if (pid <= 0) {
    return;
  }
  ::kill(pid, SIGKILL);
  int status = 0;
  ::waitpid(pid, &status, 0);
}

/** 客户端：找到 leader 并提交；返回 index，失败返回 -1。 */
auto ProposeAny(bustub::replication::TcpTransport *transport, int start_node, const std::string &payload, bustub::lsn_t lsn,
                int *leader_out) -> int {
  int node = start_node;
  for (int attempt = 0; attempt < 100; attempt++) {
    bustub::replication::ProposeReply reply;
    if (!transport->Propose(node, payload, lsn, &reply)) {
      node = (node + 1) % kNodes;
      continue;
    }
    if (reply.success) {
      if (leader_out != nullptr) {
        *leader_out = node;
      }
      return reply.index;
    }
    if (reply.leader_id >= 0 && reply.leader_id < kNodes) {
      node = reply.leader_id;
    } else {
      node = (node + 1) % kNodes;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return -1;
}

auto LogSize(int port) -> int {
  bustub::replication::TcpTransport transport{std::vector<int>{port}};
  int log_size = -1;
  int commit = -1;
  if (!transport.QueryStatus(0, &log_size, &commit)) {
    return -1;
  }
  return log_size;
}

}  // namespace

auto main(int argc, char **argv) -> int {
  int base_port = 18601;
  for (int i = 1; i < argc; i++) {
    if (std::strcmp(argv[i], "--base-port") == 0 && i + 1 < argc) {
      base_port = std::atoi(argv[++i]);
    }
  }
  if (const char *interval = std::getenv("RAFT_DEMO_SNAPSHOT_MS"); interval != nullptr) {
    g_snapshot_interval_ms = std::atoi(interval);
  }

  const std::string daemon = SelfDirectory() + "/replicationd";
  if (::access(daemon.c_str(), X_OK) != 0) {
    std::fprintf(stderr, "raft-cluster-demo: cannot find %s\n", daemon.c_str());
    return 2;
  }

  const std::string tmp_dir = "/tmp/bustub-raft-cluster";
  std::filesystem::create_directories(tmp_dir);
  std::vector<int> ports;
  for (int i = 0; i < kNodes; i++) {
    ports.push_back(base_port + i * kPortStride);
  }

  std::printf("[cluster] spawning %d replicationd processes on ports %d..%d\n", kNodes, ports.front(), ports.back());
  std::vector<pid_t> pids;
  for (int i = 0; i < kNodes; i++) {
    pids.push_back(Spawn(daemon, i, ports[i], ports, tmp_dir, true));
  }
  for (int i = 0; i < kNodes; i++) {
    const bool ready = WaitPort(ports[i], 8000);
    std::printf("[cluster] node %d ready: %s\n", i, ready ? "yes" : "NO");
    if (!ready) {
      for (pid_t pid : pids) {
        Kill(pid);
      }
      return 1;
    }
  }

  bustub::replication::TcpTransport transport{ports};
  int leader = -1;
  int index = ProposeAny(&transport, 0, "warmup", 1, &leader);
  if (index < 0) {
    std::fprintf(stderr, "[cluster] no leader elected\n");
    for (pid_t pid : pids) {
      Kill(pid);
    }
    return 1;
  }
  std::printf("[cluster] elected leader = %d (this is the node that accepted the first proposal)\n", leader);

  // A) 50 条
  for (int i = 1; i <= 50; i++) {
    index = ProposeAny(&transport, leader, "rec-" + std::to_string(i), i + 1, &leader);
    if (index < 0) {
      std::fprintf(stderr, "[cluster] propose %d failed\n", i + 1);
      for (pid_t pid : pids) {
        Kill(pid);
      }
      return 1;
    }
  }
  std::printf("[cluster] after A: log sizes = %d / %d / %d\n", LogSize(ports[0]), LogSize(ports[1]), LogSize(ports[2]));

  // B) 杀掉一个非 leader 节点，继续提交
  int victim = (leader + 1) % kNodes;
  std::printf("[cluster] killing node %d\n", victim);
  Kill(pids[victim]);
  pids[victim] = -1;
  for (int i = 51; i <= 60; i++) {
    index = ProposeAny(&transport, leader, "rec-" + std::to_string(i), i + 1, &leader);
    if (index < 0) {
      std::fprintf(stderr, "[cluster] propose %d after kill failed\n", i + 1);
      return 1;
    }
  }
  std::printf("[cluster] after B: log sizes = %d / %d / %d\n", LogSize(ports[0]), LogSize(ports[1]), LogSize(ports[2]));

  // C) 重启该节点（同一个 WAL），再写 10 条，等它追平
  std::printf("[cluster] restarting node %d\n", victim);
  pids[victim] = Spawn(daemon, victim, ports[victim], ports, tmp_dir, false);
  if (!WaitPort(ports[victim], 8000)) {
    std::fprintf(stderr, "[cluster] restarted node did not come back\n");
    return 1;
  }
  for (int i = 61; i <= 70; i++) {
    index = ProposeAny(&transport, leader, "rec-" + std::to_string(i), i + 1, &leader);
    if (index < 0) {
      std::fprintf(stderr, "[cluster] propose %d after restart failed\n", i + 1);
      return 1;
    }
  }

  int final_sizes[kNodes] = {0, 0, 0};
  for (int attempt = 0; attempt < 200; attempt++) {
    bool ok = true;
    for (int i = 0; i < kNodes; i++) {
      final_sizes[i] = LogSize(ports[i]);
      if (final_sizes[i] < 71) {  // warmup + 70
        ok = false;
      }
    }
    if (ok) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  bool pass = true;
  for (int i = 0; i < kNodes; i++) {
    std::printf("[cluster] node %d holds %d entries\n", i, final_sizes[i]);
    if (final_sizes[i] < 71) {
      pass = false;
    }
  }

  for (pid_t pid : pids) {
    Kill(pid);
  }
  std::printf("[cluster] %s\n", pass ? "PASS: all 3 symmetric nodes agree" : "FAIL: log sizes diverged");
  return pass ? 0 : 1;
}

#endif
