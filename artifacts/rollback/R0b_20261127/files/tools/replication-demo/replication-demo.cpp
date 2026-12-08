//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replication-demo.cpp
//
// Identification: tools/replication-demo/replication-demo.cpp
//
// Multi-process demo: the BusTub process is the Raft leader; three `replicationd`
// processes are the followers (one process per port). WAL records are replicated
// over real TCP, a follower process is killed and restarted, and the demo checks
// that it catches up.
//
// Cluster: 4 replicas  = 1 leader (this process, id 0) + 3 followers (ids 1..3)
// Quorum  : 3 of 4     -> the leader can keep committing with one follower down.
//
// Build:  cmake --build build --target replicationd replication-demo
// Run:    build\bin\replication-demo.exe [--base-port 17301]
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

#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/config.h"
#include "recovery/log_manager.h"
#include "recovery/log_record.h"
#include "replication/replicated_wal.h"
#include "replication/tcp_transport.h"
#include "storage/disk/disk_manager.h"
#include "storage/table/tuple.h"
#include "type/value_factory.h"

namespace {

/** 副本编号：0 = 本进程（leader），1..3 = 三个 replicationd 进程。 */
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

auto SpawnDaemon(const std::filesystem::path &exe, int id, int port, int idle_ms, const DaemonOptions &options)
    -> ChildProcess {
  ChildProcess child;
  const auto extra = NodeArgs(options, id);
#if defined(_WIN32)
  std::string command = "\"" + exe.string() + "\" --id " + std::to_string(id) + " --port " + std::to_string(port) +
                        " --idle-ms " + std::to_string(idle_ms);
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
  std::vector<std::string> args{exe.string(), "--id", std::to_string(id), "--port", std::to_string(port), "--idle-ms",
                                std::to_string(idle_ms)};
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

auto MakeInsert(bustub::lsn_t prev_lsn, int32_t value, bustub::Schema *schema) -> std::unique_ptr<bustub::LogRecord> {
  std::vector<bustub::Value> values;
  values.emplace_back(bustub::ValueFactory::GetIntegerValue(value));
  bustub::Tuple tuple{values, schema};
  bustub::RID rid{0, static_cast<uint32_t>(value)};
  return std::make_unique<bustub::LogRecord>(1, prev_lsn, bustub::LogRecordType::INSERT, rid, tuple);
}

/** 向某个 follower 进程查询 log/commit（短连接，独立于 leader 的长连接）。 */
auto QueryOne(int port, int *log_size, int *commit_index) -> bool {
  bustub::replication::TcpTransport probe{std::vector<int>{port}};
  return probe.QueryStatus(0, log_size, commit_index);
}

void PrintStatus(const std::vector<int> &ports, const char *tag) {
  std::printf("[demo] %s:", tag);
  for (int id = 1; id < kNumReplicas; id++) {
    int log_size = -1;
    int commit_index = -1;
    if (QueryOne(ports[id], &log_size, &commit_index)) {
      std::printf(" replica%d(log=%d commit=%d)", id, log_size, commit_index);
    } else {
      std::printf(" replica%d(OFFLINE)", id);
    }
  }
  std::printf("\n");
  std::fflush(stdout);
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
      // 给了目录就用分段 WAL：每个 follower 一个 <dir>/replica-<id>/。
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

  // ports[0] 未使用（leader 在本进程内），ports[1..3] 对应三个 follower 进程
  std::vector<int> ports{0, base_port, base_port + 1, base_port + 2};
  std::vector<ChildProcess> children(kNumReplicas);

  std::printf("[demo] spawning 3 replicationd processes on ports %d..%d\n", ports[1], ports[3]);
  for (int id = 1; id < kNumReplicas; id++) {
    children[id] = SpawnDaemon(daemon, id, ports[id], 30000, options);
  }

  bool ready = true;
  for (int id = 1; id < kNumReplicas; id++) {
    const bool ok = bustub::replication::TcpTransport::Probe(ports[id], 5000);
    std::printf("[demo] replica %d ready on port %d: %s\n", id, ports[id], ok ? "yes" : "NO");
    ready = ready && ok;
  }
  if (!ready) {
    for (auto &child : children) {
      KillChild(&child);
    }
    return 1;
  }

  std::vector<bustub::Column> columns;
  columns.emplace_back("v", bustub::TypeId::INTEGER);
  bustub::Schema schema{columns};

  bustub::DiskManager disk_manager{"replication-demo.log"};
  bustub::LogManager log_manager{&disk_manager};
  bustub::replication::TcpTransport transport{ports};
  bustub::replication::ReplicatedWal wal{kNumReplicas};
  wal.SetRaftTransport(&transport);  // 复制走真实 socket，follower 在独立进程里
  log_manager.AttachReplicatedWal(&wal);
  transport.Warmup();

  std::printf("[demo] cluster: 1 leader (this process) + 3 follower processes, quorum = 3/4\n");

  // ---- 场景 A：正常复制 ----
  std::printf("\n[demo] === scenario A: replicate 50 records to the 3 processes ===\n");
  bustub::lsn_t last_lsn = bustub::INVALID_LSN;
  for (int32_t i = 0; i < 50; i++) {
    auto record = MakeInsert(last_lsn, i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
    if (last_lsn == bustub::INVALID_LSN) {
      std::fprintf(stderr, "[demo] append %d failed\n", i);
      break;
    }
  }
  std::printf("[demo] elected leader = %d (0 = this process), committed lsn = %d, socket round-trips = %d\n",
              wal.LeaderId(), static_cast<int>(wal.CommittedLsn()), transport.SendCount());
  PrintStatus(ports, "after A");

  // ---- 场景 B：杀掉一个 follower，继续提交（剩余 3/4 仍满足 quorum）----
  std::printf("\n[demo] === scenario B: kill replica 2, keep committing ===\n");
  KillChild(&children[2]);
  for (int32_t i = 0; i < 10; i++) {
    auto record = MakeInsert(last_lsn, 100 + i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
  }
  std::printf("[demo] committed lsn = %d\n", static_cast<int>(wal.CommittedLsn()));
  PrintStatus(ports, "after B");

  // ---- 场景 C：重启 follower，追上全部日志 ----
  std::printf("\n[demo] === scenario C: restart replica 2 and let it catch up ===\n");
  children[2] = SpawnDaemon(daemon, 2, ports[2], 30000, options);
  if (!bustub::replication::TcpTransport::Probe(ports[2], 5000)) {
    std::fprintf(stderr, "[demo] replica 2 failed to come back\n");
  }
  for (int32_t i = 0; i < 10; i++) {
    auto record = MakeInsert(last_lsn, 200 + i, &schema);
    last_lsn = log_manager.AppendLogRecord(record.get());
  }
  std::printf("[demo] committed lsn = %d\n", static_cast<int>(wal.CommittedLsn()));
  PrintStatus(ports, "after C");

  // ---- 汇总 ----
  std::printf("\n[demo] === summary ===\n");
  const int leader = wal.LeaderId();
  const int expected = wal.LogSize(leader);
  int all_ok = leader == 0 ? 1 : 0;
  for (int id = 1; id < kNumReplicas; id++) {
    int log_size = -1;
    int commit_index = -1;
    if (!QueryOne(ports[id], &log_size, &commit_index)) {
      std::printf("[demo] replica %d unreachable\n", id);
      all_ok = 0;
      continue;
    }
    std::printf("[demo] replica %d holds %d/%d entries (commit %d)\n", id, log_size, expected, commit_index);
    if (log_size != expected) {
      all_ok = 0;
    }
  }
  std::printf("[demo] %s\n", all_ok ? "PASS: all 3 follower processes agree with the leader"
                                    : "FAIL: cluster is inconsistent");

  for (auto &child : children) {
    KillChild(&child);
  }
  // replication-demo.log 的句柄仍被 DiskManager 持有，这里不删（下次运行覆盖）
  return all_ok ? 0 : 1;
}
