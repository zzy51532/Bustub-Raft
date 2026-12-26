//===----------------------------------------------------------------------===//
//
//                         BusTub SQL replication replica
//
// options.cpp
//
// Identification: tools/bustub-replica/options.cpp
//
// Phase 5 S5：`main.cpp` 的 CLI 解析 / 默认路径 / `--check-config` 下沉（doc22 §7）。
// 既有 15 个 flag 的解析语义与旧 `main.cpp` 逐字一致（同名 flag 第一次出现生效、
// 未知参数忽略、缺失值回落默认值）。
//
//===----------------------------------------------------------------------===//

#include "options.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include "replication/startup.h"
#include "replication/version.h"

namespace bustub::replica {

namespace {

/** 与旧 main.cpp `CurrentProcessId()` 逐字一致。 */
auto CurrentProcessId() -> int {
#ifdef _WIN32
  return _getpid();
#else
  return static_cast<int>(getpid());
#endif
}

/**
 * 与旧 main.cpp `GetArg()` 逐字一致：`i + 1 < argc` 才取值（flag 在末尾 = 未提供），
 * 同名 flag 第一次出现生效。
 */
auto GetArg(int argc, char **argv, const std::string &name, std::string *value) -> bool {
  for (int i = 1; i + 1 < argc; i++) {
    if (argv[i] == name) {
      *value = argv[i + 1];
      return true;
    }
  }
  return false;
}

/** 与旧 main.cpp `GetIntArg()` 逐字一致（`std::atoi`，非法文本按 0 处理）。 */
auto GetIntArg(int argc, char **argv, const std::string &name, int fallback) -> int {
  std::string value;
  if (!GetArg(argc, argv, name, &value)) {
    return fallback;
  }
  return std::atoi(value.c_str());
}

/** 与旧 main.cpp `ParsePorts()` 逐字一致（逗号分隔，空项跳过）。 */
auto ParsePorts(const std::string &text) -> std::vector<int> {
  std::vector<int> ports;
  std::stringstream stream(text);
  std::string item;
  while (std::getline(stream, item, ',')) {
    if (!item.empty()) {
      ports.push_back(std::atoi(item.c_str()));
    }
  }
  return ports;
}

/** 是否有精确同名参数（旧 main 对 `--interactive/--serve` 的扫描方式）。 */
auto HasFlag(int argc, char **argv, const std::string &name) -> bool {
  for (int i = 1; i < argc; i++) {
    if (argv[i] == name) {
      return true;
    }
  }
  return false;
}

/** 默认数据根目录：`<cwd>/artifacts/sql-replica/node<id>`（旧 main 逐字一致）。 */
auto DefaultNodeRoot(const Options &options) -> std::filesystem::path {
  return std::filesystem::current_path() / "artifacts" / "sql-replica" / ("node" + std::to_string(options.id));
}

/** 建目录（旧 main 的 `create_directories` 副作用；失败交给 ValidateConfig 报错）。 */
void EnsureDirectory(const std::string &path) {
  if (path.empty()) {
    return;
  }
  std::error_code error;
  std::filesystem::create_directories(path, error);
}

}  // namespace

auto ParseOptions(int argc, char **argv, Options *options, std::string *error) -> bool {
  *options = Options{};
  std::string peers;

  // ── 取值型 flag：解析顺序与旧 main 的取值调用一致（互不影响）────────────────
  options->id = GetIntArg(argc, argv, "--id", 0);
  options->port = GetIntArg(argc, argv, "--port", 0);
  options->wait_ms = GetIntArg(argc, argv, "--wait-ms", 15000);
  options->metrics_port = GetIntArg(argc, argv, "--metrics-port", 0);
  // Phase 2B：可选事件驱动 SQL 入口（0 = 关闭；主端口路径逐字不变）。
  options->sql_ingress_port = GetIntArg(argc, argv, "--sql-ingress-port", 0);
  options->sql_ingress_workers = GetIntArg(argc, argv, "--sql-ingress-workers", 4);
  GetArg(argc, argv, "--peers", &peers);
  GetArg(argc, argv, "--db", &options->db_path);
  GetArg(argc, argv, "--raft-data", &options->raft_dir);
  GetArg(argc, argv, "--snapshot-dir", &options->snapshot_dir);
  GetArg(argc, argv, "--hard-state", &options->hard_state_path);
  GetArg(argc, argv, "--sql", &options->sql);
  GetArg(argc, argv, "--auth-token", &options->auth_token);
  GetArg(argc, argv, "--pid-file", &options->pid_file);
  GetArg(argc, argv, "--archive-dir", &options->archive_dir);
  // Phase 6 S5：对象存储归档（可选；空 = 关闭）。旧 15 个 flag 的解析顺序/语义不变。
  GetArg(argc, argv, "--object-store-uri", &options->object_store_uri);
  GetArg(argc, argv, "--archive-prefix", &options->archive_prefix);
  GetArg(argc, argv, "--join", &options->join_endpoint);
  GetArg(argc, argv, "--advertise-host", &options->advertise_host);

  // ── 布尔 flag（旧 main 同款整串精确匹配；新增 --check-config/--help/--version）──
  options->interactive = HasFlag(argc, argv, "--interactive");
  options->serve = HasFlag(argc, argv, "--serve");
  options->check_config = HasFlag(argc, argv, "--check-config");
  // Phase 7 P1：一次性归档触发（整串精确匹配，与既有布尔 flag 一致）。
  options->archive_now = HasFlag(argc, argv, "--archive-now");
  options->help = HasFlag(argc, argv, "--help") || HasFlag(argc, argv, "-h");
  options->version = HasFlag(argc, argv, "--version");
  options->membership_enabled = HasFlag(argc, argv, "--membership") || !options->join_endpoint.empty();

  // --help/--version：不要求端口/id 合法（与 replicationd 的扫描期处理一致）。
  if (options->help || options->version) {
    return true;
  }

  // ── 与旧 main 逐字一致的校验顺序/文案 ──────────────────────────────────────
  if (options->port <= 0) {
    if (error != nullptr) {
      *error = "--port is required";
    }
    return false;
  }
  options->ports = ParsePorts(peers);
  // 成员模式：空 --peers 是合法输入（无 --join = provisional 单节点；有 --join = 空配置入群），
  // 不能再合成为 {port}（否则 join 节点会错误地把自造单节点配置当成 bootstrap，id 越界）。
  // 非成员模式（默认静态路径）保持旧行为逐字不变。
  if (!options->membership_enabled && options->ports.empty()) {
    options->ports = {options->port};
  }
  const bool join_mode = options->membership_enabled && !options->join_endpoint.empty();
  const bool id_outside_peers = join_mode
                                    ? false
                                    : (options->membership_enabled && options->ports.empty()
                                           ? options->id < 0
                                           : options->id < 0 || options->id >= static_cast<int>(options->ports.size()));
  if (id_outside_peers) {
    if (error != nullptr) {
      *error = "--id must be within --peers";
    }
    return false;
  }
  if (!join_mode && options->id >= 0 && options->id < static_cast<int>(options->ports.size()) &&
      options->ports[static_cast<std::size_t>(options->id)] == 0) {
    options->ports[static_cast<std::size_t>(options->id)] = options->port;
  }
  // Phase 2B：可选 SQL 入口参数（显式传入时）必须落在合法范围，且不能与主端口冲突。
  if (options->sql_ingress_port < 0 || options->sql_ingress_port > 65535) {
    if (error != nullptr) {
      *error = "--sql-ingress-port must be in 0..65535";
    }
    return false;
  }
  if (options->sql_ingress_workers < 1 || options->sql_ingress_workers > 64) {
    if (error != nullptr) {
      *error = "--sql-ingress-workers must be in 1..64";
    }
    return false;
  }
  if (options->sql_ingress_port != 0 && options->sql_ingress_port == options->port) {
    if (error != nullptr) {
      *error = "--sql-ingress-port must differ from --port";
    }
    return false;
  }
  if (error != nullptr) {
    error->clear();
  }
  return true;
}

auto MakeReplicaConfig(const Options &options) -> replication::ReplicaConfig {
  replication::ReplicaConfig config;
  config.node_id = options.id;
  config.port = options.port;
  config.peers = options.ports;
  config.state_machine = "sql";
  config.metrics_port = options.metrics_port;
  config.sql_ingress_port = options.sql_ingress_port;
  config.sql_ingress_workers = options.sql_ingress_workers;
  config.auth_token = options.auth_token;
  config.archive_dir = options.archive_dir;
  // Phase 6 S5：可选对象存储归档（ValidateConfig 只校验格式；空 URI = 关闭）。
  config.object_store_uri = options.object_store_uri;
  config.archive_prefix = options.archive_prefix;
  config.membership_enabled = options.membership_enabled;
  config.join_endpoint = options.join_endpoint;
  config.advertise_host = options.advertise_host;

  const auto root = DefaultNodeRoot(options);
  config.db_path = options.db_path.empty() ? (root / "bustub.db").string() : options.db_path;
  config.data_dir = options.raft_dir.empty() ? (root / "raft").string() : options.raft_dir;
  config.snapshot_dir = options.snapshot_dir.empty() ? (root / "snap").string() : options.snapshot_dir;
  config.hard_state_path =
      options.hard_state_path.empty() ? (root / "hard_state.bin").string() : options.hard_state_path;

  // 旧 main 在启动前就建好这些目录（工具层策略；库层 Builder 不做隐式默认）。
  EnsureDirectory(std::filesystem::path(config.db_path).parent_path().string());
  EnsureDirectory(config.data_dir);
  EnsureDirectory(config.snapshot_dir);
  EnsureDirectory(std::filesystem::path(config.hard_state_path).parent_path().string());
  return config;
}

auto CheckConfig(const Options &options) -> int {
  const auto config = MakeReplicaConfig(options);
  const auto check = replication::ValidateConfig(config);
  const auto report = replication::FormatConfigCheck(check);
  if (!check.Ok()) {
    std::cerr << "bustub-replica: config invalid\n" << report;
    return 2;
  }
  if (!report.empty()) {
    std::cerr << report;  // warning：只提示，不影响退出码
  }
  std::cout << "bustub-replica: config ok (node=" << config.node_id << " port=" << config.port
            << " peers=" << config.peers.size() << " state_machine=" << config.state_machine;
  if (config.membership_enabled) {
    std::cout << " membership=on";
    if (!config.join_endpoint.empty()) {
      std::cout << " join=" << config.join_endpoint;
    } else if (config.peers.empty()) {
      std::cout << " bootstrap=single";
    } else {
      std::cout << " bootstrap=peers";
    }
    std::cout << " advertise_host=" << config.advertise_host;
  }
  std::cout << ")\n";
  return 0;
}

void WritePidFile(const Options &options) {
  if (options.pid_file.empty()) {
    return;
  }
  std::ofstream pid_output(options.pid_file, std::ios::trunc);
  if (pid_output) {
    pid_output << CurrentProcessId() << "\n";
  }
}

void PrintUsage(std::ostream &out) {
  out << "usage: bustub-replica --port <P> [options]\n"
         "  Runs one SQL replica (Raft + BusTub) on 127.0.0.1:<P>.\n"
         "  --id <N>             replica id within --peers (default 0)\n"
         "  --port <P>           Raft listen port (required; 1..65535)\n"
         "  --peers <list>       comma-separated raft ports, e.g. 28000,28001,28002 (default: self only)\n"
         "  --db <path>          BusTub database file (default artifacts/sql-replica/node<id>/bustub.db)\n"
         "  --raft-data <dir>    segmented WAL dir (default artifacts/sql-replica/node<id>/raft)\n"
         "  --snapshot-dir <dir> v2 snapshot dir (default artifacts/sql-replica/node<id>/snap)\n"
         "  --hard-state <path>  Raft term/votedFor file (default artifacts/sql-replica/node<id>/hard_state.bin)\n"
         "  --sql <stmt>         run one statement and exit\n"
         "  --interactive        read SQL statements from stdin\n"
         "  --serve              stay resident after stdin EOF (used by rebuild scripts)\n"
         "  --wait-ms <ms>       max time to wait for leader election (default 15000)\n"
         "  --metrics-port <p>   expose /metrics /healthz /readyz on this port (0 = off)\n"
         "  --sql-ingress-port <P>  optional event-driven SQL-only listener on P (0 = off; must differ from --port;\n"
         "                          Linux epoll reactor + bounded worker pool; Raft RPCs stay on --port)\n"
         "  --sql-ingress-workers <N>  SQL ingress worker threads, 1..64 (default 4)\n"
         "  --auth-token <s>     shared-secret RPC auth (empty = off)\n"
         "  --pid-file <path>    write the pid of this process\n"
         "  --archive-dir <dir>  archive WAL segments here\n"
         "  --object-store-uri <uri>  object store URI for snapshot/WAL archiving (file:///abs/root; empty = off)\n"
         "  --archive-prefix <p> object store key prefix for archives (default: none)\n"
         "  --archive-now        trigger one background-coordinator archive pass and exit (0 = ok, 1 = failed)\n"
         "  --membership         enable dynamic membership (simple/joint consensus, learner join, remove/replace;\n"
         "                       without --peers/--join bootstraps a provisional single-voter cluster)\n"
         "  --join <host:port>   learner join seed (implies --membership; starts with an empty config until accepted)\n"
         "  --advertise-host <h> host advertised in membership endpoints / Join (default 127.0.0.1)\n"
         "  --check-config       validate config/dirs and exit (0 = ok, 2 = invalid)\n"
         "  --version            print version and exit\n"
         "  --help, -h           print this help and exit\n";
}

void PrintVersion(std::ostream &out) {
  out << "bustub-replica " << replication::kReplicationVersion << " (protocol v" << replication::kProtocolVersion
      << ")\n";
}

}  // namespace bustub::replica
