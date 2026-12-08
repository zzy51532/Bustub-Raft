//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replication-demo.cpp
//
// Identification: tools/replication-demo/replication-demo.cpp
//
// Multi-process demo（P4b 迁移版）：本进程是**客户端**；四个 `replicationd` 进程
// （ReplicaApp 工具路径，每个进程一个副本）组成自选举的 4 副本 Raft 集群。
//
//   - Cluster: 4 replicas（id 0..3），quorum = 3；
//   - Client : 本进程通过 ClientTransport（TcpClientTransport → TcpTransport）提交
//              WAL payload —— 与 bustub-sql-client / SqlReplicaService 使用同一个窄接口；
//   - 场景   : A) 正常复制 50 条；B) kill 一个 follower，仍可提交（3/4 满足 quorum）；
//              C) 重启该 follower，验证它追上全部日志并继续复制。
//
// P4b 迁移说明：旧版 demo 在**本进程内**构造 legacy 的进程内 Raft harness
// `ReplicatedWal`（现 [[deprecated]]、test-only，见 src/include/replication/replicated_wal.h），
// 再用 3 个 replicationd 当 follower。现在 demo 不再依赖任何 legacy 组件：
//   - leader 由 replicationd（ReplicaApp）自己选出来，不再是本进程里的模拟对象；
//   - 客户端提交/查询统一走 ClientTransport；
//   - 生产 target 与 demo 都不再链接 `bustub_legacy_replication`。
//
// Build:  cmake --build build --target replicationd replication-demo
// Run:    build/bin/replication-demo [--base-port 17301]
//
//===----------------------------------------------------------------------===//

#if defined(_WIN32)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "replication/client_messages.h"
#include "replication/client_transport.h"
#include "replication/raft_types.h"
#include "replication/tcp_client_transport.h"
#include "replication/tcp_transport.h"

namespace {

using bustub::replication::ClientTransport;
using bustub::replication::ProposeReply;
using bustub::replication::ReplicaStats;
using bustub::replication::Role;
using bustub::replication::TcpClientTransport;
using bustub::replication::TcpTransport;

/** 副本编号：0..3，每个副本是一个独立的 replicationd 进程。 */
constexpr int kNumReplicas = 4;

struct ChildProcess {
  bool valid{false};
#if defined(_WIN32)
  PROCESS_INFORMATION info{};
#else
  pid_t pid{-1};
#endif
};

auto ModulePath() -> std::filesystem::path {
#if defined(_WIN32)
  char buffer[MAX_PATH] = {0};
  GetModuleFileNameA(nullptr, buffer, MAX_PATH);
  return std::filesystem::path(buffer);
#else
  char buffer[4096] = {0};
  const auto len = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (len <= 0) {
    return {};
  }
  buffer[len] = '\0';
  return std::filesystem::path(buffer);
#endif
}

/** 每个 follower 进程的持久化选项（空 = 不落盘）。 */
struct DaemonOptions {
  std::string data_dir;
  std::string snapshot_dir;
  int snapshot_interval_ms{0};
  int segment_bytes{0};
};

/** 生成 "--flag value" 列表：每个节点一个子目录，互不干扰。 */
auto NodeArgs(const DaemonOptions &options, int id) -> std::vector<std::string> {
  std::vector<std::string> args;
  const std::string suffix = std::to_string(id);
  if (!options.data_dir.empty()) {
    args.push_back("--data-dir");
    args.push_back(options.data_dir + "/replica-" + suffix);
  }
  if (options.segment_bytes > 0) {
    args.push_back("--segment-bytes");
    args.push_back(std::to_string(options.segment_bytes));
  }
  if (!options.snapshot_dir.empty()) {
    args.push_back("--snapshot-dir");
    args.push_back(options.snapshot_dir + "/replica-" + suffix);
  }
  if (options.snapshot_interval_ms > 0) {
    args.push_back("--snapshot-interval-ms");
    args.push_back(std::to_string(options.snapshot_interval_ms));
  }
  return args;
}

/** 把集群端口表编码成 replicationd 的 `--peers id:port,...` 参数（对称 Raft）。 */
auto PeersList(const std::vector<int> &ports) -> std::string {
  std::string peers;
  for (int id = 0; id < static_cast<int>(ports.size()); id++) {
    if (!peers.empty()) {
      peers += ",";
    }
    peers += std::to_string(id) + ":" + std::to_string(ports[static_cast<std::size_t>(id)]);
  }
  return peers;
}

auto SpawnDaemon(const std::filesystem::path &exe, int id, int port, int idle_ms, const std::string &peers,
                 const DaemonOptions &options) -> ChildProcess {
  ChildProcess child;
  const auto extra = NodeArgs(options, id);
#if defined(_WIN32)
  std::string command = "\"" + exe.string() + "\" --id " + std::to_string(id) + " --port " + std::to_string(port) +
                        " --peers " + peers + " --idle-ms " + std::to_string(idle_ms);
  for (std::size_t i = 0; i + 1 < extra.size(); i += 2) {
    command += " " + extra[i] + " \"" + extra[i + 1] + "\"";
  }
  std::vector<char> command_buffer(command.begin(), command.end());
  command_buffer.push_back('\0');
  STARTUPINFOA startup{};
  startup.cb = sizeof(startup);
  child.valid = CreateProcessA(nullptr, command_buffer.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup,
                               &child.info) != 0;
  if (!child.valid) {
    std::fprintf(stderr, "[demo] failed to spawn: %s (error %lu)\n", command.c_str(), GetLastError());
  }
#else
  // POSIX：fork + execv。子进程 exec 失败时 _exit(127)，父进程靠后面的 Probe 发现。
  std::vector<std::string> args{exe.string(), "--id",     std::to_string(id), "--port", std::to_string(port),
                                "--peers", peers,       "--idle-ms",        std::to_string(idle_ms)};
  args.insert(args.end(), extra.begin(), extra.end());
  std::vector<char *> argv;
  argv.reserve(args.size() + 1);
  for (auto &arg : args) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);

  const pid_t pid = fork();
  if (pid == 0) {
    // 子进程：把 stdio 重定向到自己的日志文件。否则它继承父进程的 stdout 管道，
    // 父进程退出后管道仍然不关闭，调用方（脚本 / CI）会一直等下去。
    const std::string log_path = "replicationd-" + std::to_string(id) + ".log";
    const int log_fd = open(log_path.c_str(), O_CREAT | O_WRONLY | O_TRUNC, 0644);
    const int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      close(null_fd);
    }
    if (log_fd >= 0) {
      dup2(log_fd, STDOUT_FILENO);
      dup2(log_fd, STDERR_FILENO);
      if (log_fd > STDERR_FILENO) {
        close(log_fd);
      }
    }
    execv(exe.c_str(), argv.data());
    _exit(127);
  }
  if (pid < 0) {
    std::perror("[demo] fork failed");
    return child;
  }
  child.pid = pid;
  child.valid = true;
#endif
  return child;
}

void KillChild(ChildProcess *child) {
  if (!child->valid) {
    return;
  }
#if defined(_WIN32)
  TerminateProcess(child->info.hProcess, 0);
  WaitForSingleObject(child->info.hProcess, 3000);
  CloseHandle(child->info.hProcess);
  CloseHandle(child->info.hThread);
#else
  if (child->pid > 0) {
    kill(child->pid, SIGTERM);
    bool reaped = false;
    for (int i = 0; i < 30; ++i) {
      int status = 0;
      const pid_t r = waitpid(child->pid, &status, WNOHANG);
      if (r == child->pid || r < 0) {
        reaped = true;
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!reaped) {
      kill(child->pid, SIGKILL);
      int status = 0;
      waitpid(child->pid, &status, 0);
    }
  }
  child->pid = -1;
#endif
  child->valid = false;
}

/** 询问某个 replica 的 Raft 角色（ClientTransport 的 QueryStatus 不暴露 role，这里用 stats）。 */
auto ReplicaRole(TcpTransport *transport, int id) -> int {
  bustub::replication::ReplicaStats stats;
  if (!transport->QueryStats(id, &stats)) {
    return -1;
  }
  return stats.role;
}

auto IsLeader(TcpTransport *transport, int id) -> bool {
  return ReplicaRole(transport, id) == static_cast<int>(bustub::replication::Role::LEADER);
}

/** 等待并返回 leader id；超时返回 -1。 */
auto FindLeader(TcpTransport *transport, int timeout_ms) -> int {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    for (int id = 0; id < kNumReplicas; id++) {
      if (IsLeader(transport, id)) {
        return id;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return -1;
}

/**
 * 客户端提交一条记录：ClientTransport::Propose 只在 leader 上成功；leader 变了就重找。
 * 返回 true = 已提交（Propose 返回 success，语义是多数派已持久化）。
 */
auto ProposeRecord(TcpTransport *transport, bustub::replication::ClientTransport *client, const std::string &payload,
                   bustub::lsn_t lsn, int *leader) -> bool {
  for (int attempt = 0; attempt < 30; attempt++) {
    if (*leader < 0 || !IsLeader(transport, *leader)) {
      *leader = FindLeader(transport, 3000);
    }
    if (*leader >= 0) {
      bustub::replication::ProposeReply reply;
      if (client->Propose(*leader, payload, lsn, &reply) && reply.success) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return false;
}

void PrintStatus(TcpTransport *transport, const std::vector<int> &ports, const char *tag) {
  std::printf("[demo] %s:", tag);
  for (int id = 0; id < kNumReplicas; id++) {
    int log_size = -1;
    int commit_index = -1;
    if (transport->QueryStatus(id, &log_size, &commit_index)) {
      const char *role = IsLeader(transport, id) ? "leader" : "follower";
      std::printf(" replica%d(%s log=%d commit=%d)", id, role, log_size, commit_index);
    } else {
      std::printf(" replica%d(OFFLINE)", id);
    }
  }
  std::printf("\n");
  std::fflush(stdout);
}

/** 读 leader 当前的日志长度（也是"已提交 + no-op"后的应达下标）。 */
auto LeaderLogSize(TcpTransport *transport, int leader) -> int {
  bustub::replication::ReplicaStats stats;
  if (!transport->QueryStats(leader, &stats)) {
    return -1;
  }
  return stats.log_size;
}

/** 等若干个 replica 的日志长度都 >= target（leader 的日志长度）。 */
auto WaitForLogSize(TcpTransport *transport, const std::vector<int> &ids, int target, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    bool all = true;
    for (int id : ids) {
      int log_size = -1;
      int commit_index = -1;
      if (!transport->QueryStatus(id, &log_size, &commit_index) || log_size < target) {
        all = false;
        break;
      }
    }
    if (all) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

}  // namespace

auto main(int argc, char **argv) -> int {
#if !defined(_WIN32)
  // 对端进程被 kill 后再写 socket 会触发 SIGPIPE，默认动作是终止整个 demo。
  std::signal(SIGPIPE, SIG_IGN);
#endif

  int base_port = 17301;
  DaemonOptions options;
  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    if (arg == "--base-port" && i + 1 < argc) {
      base_port = std::atoi(argv[++i]);
    } else if (arg == "--data-dir" && i + 1 < argc) {
      // 给了目录就用分段 WAL：每个副本一个 <dir>/replica-<id>/。
      options.data_dir = argv[++i];
    } else if (arg == "--segment-bytes" && i + 1 < argc) {
      options.segment_bytes = std::atoi(argv[++i]);
    } else if (arg == "--snapshot-dir" && i + 1 < argc) {
      options.snapshot_dir = argv[++i];
    } else if (arg == "--snapshot-interval-ms" && i + 1 < argc) {
      options.snapshot_interval_ms = std::atoi(argv[++i]);
    } else if (arg == "--help" || arg == "-h") {
      std::printf(
          "usage: replication-demo [--base-port <P>] [--data-dir <dir>] [--segment-bytes <n>]\n"
          "                       [--snapshot-dir <dir>] [--snapshot-interval-ms <n>]\n");
      return 0;
    }
  }

  const std::filesystem::path daemon = ModulePath().parent_path() /
#if defined(_WIN32)
                                       "replicationd.exe";
#else
                                       "replicationd";
#endif
  if (!std::filesystem::exists(daemon)) {
    std::fprintf(stderr, "[demo] %s not found; build the `replicationd` target first\n", daemon.string().c_str());
    return 1;
  }

  // ports[id] = 该副本的监听端口（0..3 都是独立进程）。
  std::vector<int> ports;
  for (int id = 0; id < kNumReplicas; id++) {
    ports.push_back(base_port + id);
  }
  const std::string peers = PeersList(ports);
  std::vector<ChildProcess> children(kNumReplicas);

  std::printf("[demo] spawning %d replicationd processes on ports %d..%d\n", kNumReplicas, ports.front(), ports.back());
  for (int id = 0; id < kNumReplicas; id++) {
    children[id] = SpawnDaemon(daemon, id, ports[static_cast<std::size_t>(id)], 60000, peers, options);
  }

  bool ready = true;
  for (int id = 0; id < kNumReplicas; id++) {
    const bool ok = bustub::replication::TcpTransport::Probe(ports[static_cast<std::size_t>(id)], 10000);
    std::printf("[demo] replica %d ready on port %d: %s\n", id, ports[static_cast<std::size_t>(id)], ok ? "yes" : "NO");
    ready = ready && ok;
  }
  if (!ready) {
    for (auto &child : children) {
      KillChild(&child);
    }
    return 1;
  }

  // 客户端侧：TcpTransport 是真实 socket 的 ClientTransport 实现。
  bustub::replication::TcpTransport transport{ports};
  bustub::replication::TcpClientTransport client{&transport};

  int leader = FindLeader(&transport, 15000);
  if (leader < 0) {
    std::fprintf(stderr, "[demo] no leader elected within 15s\n");
    PrintStatus(&transport, ports, "diagnostics");
    for (auto &child : children) {
      KillChild(&child);
    }
    return 1;
  }
  std::printf("[demo] cluster: %d replicas (quorum = 3/%d), leader = replica%d\n", kNumReplicas, kNumReplicas, leader);

  // ---- 场景 A：正常复制 ----
  std::printf("\n[demo] === scenario A: replicate 50 records through ClientTransport ===\n");
  bustub::lsn_t lsn = 0;
  for (int value = 1; value <= 50; value++) {
    lsn++;
    if (!ProposeRecord(&transport, &client, "insert:" + std::to_string(value), lsn, &leader)) {
      std::fprintf(stderr, "[demo] propose %d failed\n", value);
      for (auto &child : children) {
        KillChild(&child);
      }
      return 1;
    }
  }
  const int after_a = LeaderLogSize(&transport, leader);
  const std::vector<int> all_ids{0, 1, 2, 3};
  const bool a_caught_up = WaitForLogSize(&transport, all_ids, after_a, 10000);
  std::printf("[demo] client proposals = 50, leader=replica%d log=%d, propose RPCs = %llu\n", leader, after_a,
              static_cast<unsigned long long>(transport.RpcCalls(bustub::replication::RpcKind::kPropose)));
  PrintStatus(&transport, ports, "after A");
  if (!a_caught_up) {
    std::fprintf(stderr, "[demo] followers did not catch up after scenario A\n");
  }

  // ---- 场景 B：杀掉一个 follower，继续提交（剩余 3/4 仍满足 quorum）----
  const int victim = (leader + 1) % kNumReplicas;
  std::printf("\n[demo] === scenario B: kill replica%d (follower), keep committing ===\n", victim);
  KillChild(&children[static_cast<std::size_t>(victim)]);
  for (int value = 51; value <= 60; value++) {
    lsn++;
    if (!ProposeRecord(&transport, &client, "insert:" + std::to_string(value), lsn, &leader)) {
      std::fprintf(stderr, "[demo] propose %d failed with one follower down\n", value);
      for (auto &child : children) {
        KillChild(&child);
      }
      return 1;
    }
  }
  const int after_b = LeaderLogSize(&transport, leader);
  std::vector<int> alive_ids;
  for (int id = 0; id < kNumReplicas; id++) {
    if (id != victim) {
      alive_ids.push_back(id);
    }
  }
  const bool b_caught_up = WaitForLogSize(&transport, alive_ids, after_b, 10000);
  std::printf("[demo] committed with 3/4 alive, leader log = %d\n", after_b);
  PrintStatus(&transport, ports, "after B");
  if (!b_caught_up) {
    std::fprintf(stderr, "[demo] alive followers did not catch up after scenario B\n");
  }

  // ---- 场景 C：重启 follower，追上全部日志 ----
  std::printf("\n[demo] === scenario C: restart replica%d and let it catch up ===\n", victim);
  children[static_cast<std::size_t>(victim)] = SpawnDaemon(daemon, victim, ports[static_cast<std::size_t>(victim)], 60000,
                                                           peers, options);
  if (!bustub::replication::TcpTransport::Probe(ports[static_cast<std::size_t>(victim)], 10000)) {
    std::fprintf(stderr, "[demo] replica%d failed to come back\n", victim);
  }
  const bool c_caught_up = WaitForLogSize(&transport, all_ids, after_b, 20000);
  for (int value = 61; value <= 70; value++) {
    lsn++;
    if (!ProposeRecord(&transport, &client, "insert:" + std::to_string(value), lsn, &leader)) {
      std::fprintf(stderr, "[demo] propose %d failed after restart\n", value);
      for (auto &child : children) {
        KillChild(&child);
      }
      return 1;
    }
  }
  const int after_c = LeaderLogSize(&transport, leader);
  const bool c_all = WaitForLogSize(&transport, all_ids, after_c, 20000);
  std::printf("[demo] leader log = %d\n", after_c);
  PrintStatus(&transport, ports, "after C");

  // ---- 汇总 ----
  std::printf("\n[demo] === summary ===\n");
  int all_ok = (leader >= 0 && IsLeader(&transport, leader) && c_caught_up && c_all) ? 1 : 0;
  for (int id = 0; id < kNumReplicas; id++) {
    int log_size = -1;
    int commit_index = -1;
    if (!transport.QueryStatus(id, &log_size, &commit_index)) {
      std::printf("[demo] replica %d unreachable\n", id);
      all_ok = 0;
      continue;
    }
    std::printf("[demo] replica %d holds %d/%d entries (commit %d)\n", id, log_size, after_c, commit_index);
    if (log_size != after_c) {
      all_ok = 0;
    }
  }
  std::printf("[demo] %s\n", all_ok ? "PASS: all 4 replica processes agree with the leader"
                                    : "FAIL: cluster is inconsistent");

  for (auto &child : children) {
    KillChild(&child);
  }
  return all_ok ? 0 : 1;
}
