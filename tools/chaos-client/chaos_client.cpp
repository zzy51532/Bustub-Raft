//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// chaos_client.cpp
//
// Identification: tools/chaos-client/chaos_client.cpp
//
// 混沌负载客户端。复用 TcpTransport/TcpClientTransport
// （真实 wire 协议），由并发 writer 与 reader 线程驱动同一个 key "k"。
// 支持两种模式：
//   * --mode kv（默认）：
//       写入：Propose 载荷 "k=c<writer>-<seq>"，值在进程内唯一；
//       读取：Query("k")（在 leader 上做线性一致读）。
//   * --mode sql（bustub-replica，真实 TCP）：
//       register: write = UPDATE kv SET v='<value>' WHERE k=1,
//                 read  = SELECT v FROM kv WHERE k=1;
//       dedup（--sql-workload dedup）：每个操作都是
//                 INSERT INTO dedup VALUES (<request_id>, '<v>')，其中
//                 唯一的 request_id 同时是主键。重试复用
//                 相同的 (client_id, request_id, sql)，因此已提交但超时的写入
//                 由服务端去重，而不是被应用两次。--sql-replay N 用原 request_id
//                 重发 N 个已成功的请求，--sql-verify 运行
//                 最终 SELECT（例如 SELECT COUNT(*) FROM dedup）。
//     SQL register 负载需要固定宽度的初始值，因为
//     BusTub 原地 UPDATE 拒绝元组大小变化（"Tuple size mismatch"）：
//     生成的值是 "c<writer>-<seq>"，用 'x' 填充到与 --initial 相同的长度
//     （例如 --initial init00000000）。
//       orders（--sql-workload orders --order-plan FILE）：FILE 是一个 CSV，表头必须精确为
//                 "event_id,order_id,order_kind,channel,amount"，其后
//                 每个逻辑写事件一行整数。plan 必须
//                 非空，每行必须恰好包含 5 个整数，且
//                 event_id 值必须唯一。plan 第 `i` 行是一个
//                 由 writer `i % writers` 处理的逻辑 INSERT：
//                   INSERT INTO order_events VALUES
//                       (<event_id>, <order_id>, <order_kind>, <channel>, <amount>)
//                 其中 request_id = event_id，并使用本进程的 client_id，因此
//                 重试（以及 --sql-replay）会重发完全相同的
//                 (client_id, request_id, sql)，由服务端去重，
//                 而不是产生第二行。--ops 被忽略
//                 （写入次数就是 plan 行数），--initial
//                 不使用。--sql-setup 在写入前运行一次，
//                 --sql-verify 在末尾运行，与其他 SQL 负载相同。
//                 当 --readers R > 0 时，R 个 reader 线程与
//                 writer 并发运行，交替发出只读查询
//                   SELECT COUNT(*) FROM order_events
//                   SELECT SUM(amount) FROM order_events
//                 走 leader read-index 重试路径。所有 writer
//                 线程结束后，每个 reader 在退出前各执行一次最终 COUNT
//                 和一次最终 SUM 观测。reader
//                 观测追加到 reads.jsonl（每个观测一个 JSON 对象，
//                 包含 reader、seq、kind、phase、status、attempts、
//                 node、port、term、read_index、start_ns、end_ns、client_id、
//                 request_id、sql、sql_output、value 和 error）；只有查询成功
//                 且输出解析为整数时，value 才是
//                 整数（空表的 SUM 是 NULL -> null）。
//                 reader 从不写入 history.jsonl；summary.json 保留
//                 既有写入字段，并增加 order_plan_rows 以及
//                 reader_observations / reader_ok / reader_failed /
//                 reader_unknown / reader_retries / reader_max_attempts /
//                 reader_final_count_ok / reader_final_sum_ok。
//   * --hosts h0,h1,... 覆盖各节点 host（默认 127.0.0.1），以便
//     客户端访问运行在网络命名空间中的节点（--network netns）。
//
// 每个逻辑操作恰好产生一行 JSONL（history.jsonl），包含
// 单调的 start/end 时间戳、最终状态、attempts 以及应答的节点。一个逻辑操作的重试
// （leader 发现、显式 not_leader 拒绝、传输错误）只增加 `attempts`，绝不
// 追加第二条 history 行。
//
// history.txt 是扩展的 lincheck 格式（向后兼容）：
//   W <value> <start_ms> <end_ms>                       （ok 写入）
//   W <value> <start_ms> <end_ms> failed|unknown        （failed/unknown 写入）
//   R <value> <start_ms> <end_ms>                       （ok 读取；"~" = 空）
// 状态为 failed/unknown 的读取没有观测值，不会写入
// history.txt（它们保留在 history.jsonl 中用于统计）。failed 写入
// 确定未生效（仅限显式的服务端拒绝）；
// unknown 写入可能生效也可能未生效（至少一次尝试
// 遇到传输错误/超时）。无故障时所有写入和读取都是
// ok，history.txt 逐字节保持旧的四列格式。
//
// 每个逻辑操作的失败处理：
//   * not_leader（ProposeReply/QueryReply success=false）、连接错误和
//     超时会使缓存的 leader 失效，重新发现 leader 并重试，
//     直到单操作 deadline（从操作开始计时的 --timeout-ms）。
//   * 最终状态：成功为 "ok"；若任意一次尝试以
//     传输错误/超时结束且没有任何尝试成功，则为 "unknown"（写入可能
//     已提交）；若每次尝试都是显式的服务端拒绝
//     （或从未触达 leader），则为 "failed"。
//
// 用法：
//   chaos-client --ports P0,P1,P2 --writers W --readers R --ops N --out-dir DIR
//                [--seed S] [--timeout-ms T] [--initial VALUE]
//                [--op-delay-ms D] [--key k] [--hosts H0,H1,H2]
//                [--mode kv|sql] [--sql-workload register|dedup|orders]
//                [--order-plan FILE] [--sql-setup STMT]...
//                [--sql-verify SQL] [--sql-replay N]
//                [--sql-ingress-ports I0,I1,...]
//
// 退出码：所有操作结束时为 0（含 unknown/failed，见
// 统计），参数错误/致命 I/O 错误为 2。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>  // NOLINT
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>  // NOLINT
#include <unordered_set>
#include <utility>
#include <vector>

#include "replication/client_messages.h"
#include "replication/client_transport.h"
#include "replication/tcp_client_transport.h"
#include "replication/tcp_transport.h"

namespace {

using Clock = std::chrono::steady_clock;
using bustub::replication::ClientTransport;
using bustub::replication::ProposeReply;
using bustub::replication::QueryReply;
using bustub::replication::QueryRequest;
using bustub::replication::ReplicaStats;
using bustub::replication::SqlReadPolicy;
using bustub::replication::SqlReply;
using bustub::replication::SqlRequest;
using bustub::replication::TcpClientTransport;
using bustub::replication::TcpTransport;

constexpr int kRoleLeader = static_cast<int>(bustub::replication::Role::LEADER);
constexpr int kRetryBackoffMs = 10;
constexpr int kDiscoveryPollMs = 20;

auto NowNs() -> int64_t {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

void Usage() {
  std::fprintf(stderr,
               "usage: chaos-client --ports P0,P1[,P2...] --writers W --readers R --ops N --out-dir DIR\n"
               "                    [--seed S] [--timeout-ms T] [--initial VALUE]\n"
               "                    [--op-delay-ms D] [--key k]\n"
               "  --ports        Raft node ports in node-id order (node-id i = index i)\n"
               "  --writers      number of writer threads (>= 0)\n"
               "  --readers      number of reader threads (>= 0); in orders mode they alternate\n"
               "                 COUNT(*)/SUM(amount) while writers run, then observe one final COUNT\n"
               "                 and one final SUM each (0 disables reader threads and reads.jsonl stays empty)\n"
               "  --ops          total logical operations (writes + reads, >= 1); with both writers and\n"
               "                 readers present the kind sequence is ceil(ops/2) writes + floor(ops/2)\n"
               "                 reads shuffled deterministically from --seed.  Ignored by\n"
               "                 --sql-workload orders, where the order plan rows are the writes\n"
               "  --out-dir      writes history.jsonl, history.txt and summary.json here; orders mode\n"
               "                 also writes reads.jsonl (reader observations)\n"
               "  --seed         RNG seed for the write/read kind interleaving (default 7)\n"
               "  --timeout-ms   per-operation retry deadline in ms (default 5000); an in-flight RPC\n"
               "                 is bounded by TcpTransport's own socket timeout and is not preempted\n"
               "  --initial      value of key k before the run, used for lincheck --initial (default \"\");\n"
               "                 not used by --sql-workload orders\n"
               "  --op-delay-ms  think time per thread between its consecutive operations (default 0);\n"
               "                 applies to writers and to orders reader threads\n"
               "  --key          key to use in kv mode (default k)\n"
               "  --hosts        comma-separated per-node hosts matching --ports (default 127.0.0.1)\n"
               "  --mode         kv (default) or sql\n"
               "  --sql-setup    SQL statement run once before the workload (repeatable; sql mode only)\n"
               "  --sql-workload sql workload: register (default: UPDATE/SELECT kv), dedup (INSERT dedup)\n"
               "                 or orders (INSERT order_events from --order-plan; --ops is ignored)\n"
               "  --order-plan   CSV for --sql-workload orders: header\n"
               "                 event_id,order_id,order_kind,channel,amount followed by integer rows;\n"
               "                 one row = one logical INSERT, writer index = row_index %% writers,\n"
               "                 request_id = event_id\n"
               "  --sql-verify   read-only SQL query run after the workload; result written to verification.json\n"
               "  --sql-replay   re-send the first N successful SQL writes with the same request_id (dedup check)\n"
               "  --sql-ingress-ports  optional comma-separated SQL endpoint ports matching --ports (one per node,\n"
               "                 each different from the node's --ports entry). Leader discovery/QueryStats stays\n"
               "                 on --ports; SQL RPCs (--sql-setup, writes/readers, --sql-replay, --sql-verify)\n"
               "                 use a second transport to these ports and result/observation \"port\" records\n"
               "                 the SQL endpoint used. Requires --mode sql\n");
}

auto ParseInt64(const std::string &text, int64_t *out) -> bool {
  if (text.empty()) {
    return false;
  }
  errno = 0;
  char *end = nullptr;
  const long long value = std::strtoll(text.c_str(), &end, 10);
  if (errno != 0 || end == text.c_str() || *end != '\0') {
    return false;
  }
  *out = static_cast<int64_t>(value);
  return true;
}

struct Options {
  std::vector<int> ports;
  std::vector<int> sql_ingress_ports;
  int writers{2};
  int readers{2};
  int ops{100};
  std::string ops_raw;   // 命令行给出的 --ops 原值（延迟校验）
  bool ops_valid{true};  // --ops 能否解析为 [1, 10000000] 内的整数
  std::string out_dir;
  std::uint64_t seed{7};
  int timeout_ms{5000};
  std::string initial;
  std::string key{"k"};
  int op_delay_ms{0};
  std::string mode{"kv"};
  std::vector<std::string> hosts;
  std::vector<std::string> sql_setup;
  std::string sql_workload{"register"};
  std::string order_plan;
  std::string sql_verify;
  int sql_replay{0};
};

auto ParsePorts(const std::string &text, std::vector<int> *ports) -> bool {
  std::stringstream stream{text};
  std::string item;
  while (std::getline(stream, item, ',')) {
    int64_t value = 0;
    if (!ParseInt64(item, &value) || value <= 0 || value > 65535) {
      return false;
    }
    ports->push_back(static_cast<int>(value));
  }
  return !ports->empty();
}

auto ParseOptions(int argc, char **argv, Options *options) -> bool {
  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      Usage();
      std::exit(0);
    }
    if (i + 1 >= argc) {
      std::fprintf(stderr, "chaos-client: missing value for %s\n", arg.c_str());
      return false;
    }
    const std::string value = argv[++i];
    int64_t number = 0;
    if (arg == "--ports") {
      if (!ParsePorts(value, &options->ports)) {
        std::fprintf(stderr, "chaos-client: invalid --ports value: %s\n", value.c_str());
        return false;
      }
    } else if (arg == "--sql-ingress-ports") {
      if (!ParsePorts(value, &options->sql_ingress_ports)) {
        std::fprintf(stderr, "chaos-client: invalid --sql-ingress-ports value: %s\n", value.c_str());
        return false;
      }
    } else if (arg == "--writers") {
      if (!ParseInt64(value, &number) || number < 0 || number > 100000) {
        std::fprintf(stderr, "chaos-client: invalid --writers value: %s\n", value.c_str());
        return false;
      }
      options->writers = static_cast<int>(number);
    } else if (arg == "--readers") {
      if (!ParseInt64(value, &number) || number < 0 || number > 100000) {
        std::fprintf(stderr, "chaos-client: invalid --readers value: %s\n", value.c_str());
        return false;
      }
      options->readers = static_cast<int>(number);
    } else if (arg == "--ops") {
      // 所有参数解析完后再校验：orders 负载会忽略 --ops，
      // 因此越界值不应拒绝 orders 模式。
      options->ops_raw = value;
      options->ops_valid = ParseInt64(value, &number) && number >= 1 && number <= 10000000;
      if (options->ops_valid) {
        options->ops = static_cast<int>(number);
      }
    } else if (arg == "--out-dir") {
      options->out_dir = value;
    } else if (arg == "--seed") {
      if (value.empty()) {
        return false;
      }
      errno = 0;
      char *end = nullptr;
      const unsigned long long parsed = std::strtoull(value.c_str(), &end, 10);
      if (errno != 0 || end == value.c_str() || *end != '\0') {
        std::fprintf(stderr, "chaos-client: invalid --seed value: %s\n", value.c_str());
        return false;
      }
      options->seed = static_cast<std::uint64_t>(parsed);
    } else if (arg == "--timeout-ms") {
      if (!ParseInt64(value, &number) || number < 1 || number > 86400000) {
        std::fprintf(stderr, "chaos-client: invalid --timeout-ms value: %s\n", value.c_str());
        return false;
      }
      options->timeout_ms = static_cast<int>(number);
    } else if (arg == "--initial") {
      options->initial = value;
    } else if (arg == "--key") {
      options->key = value;
    } else if (arg == "--op-delay-ms") {
      if (!ParseInt64(value, &number) || number < 0 || number > 3600000) {
        std::fprintf(stderr, "chaos-client: invalid --op-delay-ms value: %s\n", value.c_str());
        return false;
      }
      options->op_delay_ms = static_cast<int>(number);
    } else if (arg == "--hosts") {
      std::stringstream host_stream{value};
      std::string item;
      while (std::getline(host_stream, item, ',')) {
        if (item.empty() || item.find_first_of(" \t\r\n") != std::string::npos) {
          std::fprintf(stderr, "chaos-client: invalid --hosts value: %s\n", value.c_str());
          return false;
        }
        options->hosts.push_back(item);
      }
    } else if (arg == "--mode") {
      if (value != "kv" && value != "sql") {
        std::fprintf(stderr, "chaos-client: --mode must be kv or sql, got: %s\n", value.c_str());
        return false;
      }
      options->mode = value;
    } else if (arg == "--sql-setup") {
      if (value.empty()) {
        std::fprintf(stderr, "chaos-client: --sql-setup must not be empty\n");
        return false;
      }
      options->sql_setup.push_back(value);
    } else if (arg == "--sql-workload") {
      if (value != "register" && value != "dedup" && value != "orders") {
        std::fprintf(stderr, "chaos-client: --sql-workload must be register, dedup or orders, got: %s\n",
                     value.c_str());
        return false;
      }
      options->sql_workload = value;
    } else if (arg == "--order-plan") {
      if (value.empty()) {
        std::fprintf(stderr, "chaos-client: --order-plan must not be empty\n");
        return false;
      }
      options->order_plan = value;
    } else if (arg == "--sql-verify") {
      if (value.empty()) {
        std::fprintf(stderr, "chaos-client: --sql-verify must not be empty\n");
        return false;
      }
      options->sql_verify = value;
    } else if (arg == "--sql-replay") {
      if (!ParseInt64(value, &number) || number < 0 || number > 100000) {
        std::fprintf(stderr, "chaos-client: invalid --sql-replay value: %s\n", value.c_str());
        return false;
      }
      options->sql_replay = static_cast<int>(number);
    } else {
      std::fprintf(stderr, "chaos-client: unknown argument: %s\n", arg.c_str());
      return false;
    }
  }
  const bool orders_workload = options->mode == "sql" && options->sql_workload == "orders";
  if (!options->ops_valid && !orders_workload) {
    std::fprintf(stderr, "chaos-client: invalid --ops value: %s\n", options->ops_raw.c_str());
    return false;
  }
  if (options->ports.empty()) {
    std::fprintf(stderr, "chaos-client: --ports is required\n");
    return false;
  }
  if (options->writers + options->readers <= 0) {
    std::fprintf(stderr, "chaos-client: need at least one writer or reader\n");
    return false;
  }
  if (options->out_dir.empty()) {
    std::fprintf(stderr, "chaos-client: --out-dir is required\n");
    return false;
  }
  if (options->key.empty() || options->key.find('=') != std::string::npos ||
      options->key.find_first_of(" \t\r\n") != std::string::npos) {
    std::fprintf(stderr, "chaos-client: --key must be non-empty without '=' or whitespace\n");
    return false;
  }
  if (!options->hosts.empty() && options->hosts.size() != options->ports.size()) {
    std::fprintf(stderr, "chaos-client: --hosts needs one host per --ports entry (%zu hosts, %zu ports)\n",
                 options->hosts.size(), options->ports.size());
    return false;
  }
  if (!options->sql_ingress_ports.empty()) {
    if (options->mode != "sql") {
      std::fprintf(stderr, "chaos-client: --sql-ingress-ports requires --mode sql\n");
      return false;
    }
    if (options->sql_ingress_ports.size() != options->ports.size()) {
      std::fprintf(stderr,
                   "chaos-client: --sql-ingress-ports needs exactly one port per --ports entry (%zu ingress, "
                   "%zu main)\n",
                   options->sql_ingress_ports.size(), options->ports.size());
      return false;
    }
    for (std::size_t i = 0; i < options->ports.size(); i++) {
      if (options->sql_ingress_ports[i] == options->ports[i]) {
        std::fprintf(stderr, "chaos-client: --sql-ingress-ports entry %zu equals --ports (%d)\n", i,
                     options->ports[i]);
        return false;
      }
    }
  }
  if (options->mode == "kv") {
    if (!options->sql_setup.empty() || options->sql_workload != "register" || !options->order_plan.empty() ||
        !options->sql_verify.empty() || options->sql_replay != 0) {
      std::fprintf(stderr,
                   "chaos-client: SQL options (--sql-setup/--sql-workload/--order-plan/--sql-verify/--sql-replay) "
                   "require --mode sql\n");
      return false;
    }
  } else {
    if (options->writers <= 0) {
      std::fprintf(stderr, "chaos-client: --mode sql needs --writers >= 1\n");
      return false;
    }
    if (options->sql_workload == "register" && options->initial.empty()) {
      std::fprintf(stderr,
                   "chaos-client: --mode sql (register) needs a non-empty fixed-width --initial "
                   "(e.g. init00000000); the initial row value must match the UPDATE value width\n");
      return false;
    }
    if (options->sql_workload == "orders") {
      if (options->order_plan.empty()) {
        std::fprintf(stderr, "chaos-client: --sql-workload orders needs --order-plan FILE\n");
        return false;
      }
    } else if (!options->order_plan.empty()) {
      std::fprintf(stderr, "chaos-client: --order-plan requires --sql-workload orders\n");
      return false;
    }
  }
  return true;
}

auto JsonEscape(const std::string &text) -> std::string {
  std::string out;
  out.reserve(text.size() + 8);
  for (const char raw : text) {
    const auto c = static_cast<unsigned char>(raw);
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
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
        if (c < 0x20) {
          char buffer[8];
          std::snprintf(buffer, sizeof(buffer), "\\u%04x", static_cast<unsigned int>(c));
          out += buffer;
        } else {
          out.push_back(raw);
        }
    }
  }
  return out;
}

struct OpSpec {
  int op_id{0};
  bool is_write{false};
  int worker_index{0};          // 写入时为 writer 下标，读取时为 reader 下标
  std::string value;            // 写入的候选值（"c<writer>-<seq>"）
  std::string payload;          // 写入时经 Propose 发送的 "key=value"
  std::string sql;              // 本逻辑操作在 SQL 模式下的语句
  std::string client_id;        // SQL 模式 client id（重试间保持不变）
  std::uint64_t request_id{0};  // SQL 模式 request id（重试间保持不变）
};

struct OpResult {
  int op_id{0};
  std::string status;  // ok | failed | unknown
  int attempts{0};
  int node{-1};
  int port{-1};
  int term{0};
  int index{-1};
  bool found{false};
  int read_index{-1};
  bool has_value{false};
  std::string value;  // 读取结果
  int64_t start_ns{0};
  int64_t end_ns{0};
  bool ambiguous{false};
  std::string error;
  std::string sql_output;  // SQL 模式下原始的 SqlReply.output
};

auto ToJsonLine(const OpSpec &spec, const OpResult &result, bool sql_mode) -> std::string {
  std::ostringstream out;
  out << "{";
  out << "\"op_id\":" << result.op_id;
  out << ",\"thread\":\"" << (spec.is_write ? "writer-" : "reader-") << spec.worker_index << "\"";
  out << ",\"kind\":\"" << (spec.is_write ? "write" : "read") << "\"";
  if (spec.is_write) {
    out << ",\"value\":\"" << JsonEscape(spec.value) << "\"";
  } else if (result.has_value) {
    out << ",\"value\":\"" << JsonEscape(result.value) << "\"";
  } else {
    out << ",\"value\":null";
  }
  out << ",\"status\":\"" << result.status << "\"";
  out << ",\"attempts\":" << result.attempts;
  out << ",\"node\":" << result.node;
  out << ",\"port\":" << result.port;
  out << ",\"term\":" << result.term;
  if (spec.is_write) {
    out << ",\"index\":" << result.index;
  } else {
    out << ",\"found\":" << (result.found ? "true" : "false");
    out << ",\"read_index\":" << result.read_index;
  }
  out << ",\"start_ns\":" << result.start_ns;
  out << ",\"end_ns\":" << result.end_ns;
  out << ",\"error\":\"" << JsonEscape(result.error) << "\"";
  if (sql_mode) {
    out << ",\"client_id\":\"" << JsonEscape(spec.client_id) << "\"";
    out << ",\"request_id\":" << spec.request_id;
    out << ",\"sql\":\"" << JsonEscape(spec.sql) << "\"";
    if (!result.sql_output.empty()) {
      out << ",\"sql_output\":\"" << JsonEscape(result.sql_output) << "\"";
    }
  }
  out << "}";
  return out.str();
}

auto HistoryLine(const OpSpec &spec, const OpResult &result, int64_t origin_ns) -> std::string {
  const int64_t start_ms = std::max<int64_t>(0, (result.start_ns - origin_ns) / 1000000);
  const int64_t end_ms = std::max<int64_t>(0, (result.end_ns - origin_ns) / 1000000);
  const std::string &value = spec.is_write ? spec.value : result.value;
  std::string line = std::string(spec.is_write ? "W " : "R ") + (value.empty() ? std::string{"~"} : value) + " " +
                     std::to_string(start_ms) + " " + std::to_string(end_ms);
  if (spec.is_write && result.status != "ok") {
    line += " " + result.status;  // 扩展的 lincheck 状态列：failed | unknown
  }
  return line;
}

/** 写入总是进入 history.txt（ok / failed / unknown）；只有 ok 的读取才是观测。 */
auto IncludeInHistory(const OpSpec &spec, const OpResult &result) -> bool {
  return spec.is_write || result.status == "ok";
}

struct SharedState {
  std::atomic<int> leader{-1};
  std::mutex discovery_mu;
  std::atomic<int> round_robin{0};
};

void InvalidateLeader(SharedState *shared, int node) {
  int expected = node;
  shared->leader.compare_exchange_strong(expected, -1);
}

/** 对所有节点扫一遍 QueryStats；返回某个 LEADER 的节点下标，找不到返回 -1。 */
auto FindLeaderOnce(ClientTransport *client, int node_count, SharedState *shared) -> int {
  const int start = shared->round_robin.fetch_add(1, std::memory_order_relaxed) % node_count;
  for (int offset = 0; offset < node_count; offset++) {
    const int node = (start + offset) % node_count;
    ReplicaStats stats;
    if (client->QueryStats(node, &stats) && stats.role == kRoleLeader) {
      return node;
    }
  }
  return -1;
}

/**
 * 返回缓存的 leader 或发现一个 leader，轮询直到 `deadline_ns`。
 * 同一时刻只执行一轮发现扫描；等待者复用其结果。
 */
auto GetLeader(ClientTransport *client, int node_count, SharedState *shared, int64_t deadline_ns) -> int {
  const int cached = shared->leader.load(std::memory_order_relaxed);
  if (cached >= 0) {
    return cached;
  }
  std::unique_lock<std::mutex> lock(shared->discovery_mu);
  const int recheck = shared->leader.load(std::memory_order_relaxed);
  if (recheck >= 0) {
    return recheck;
  }
  for (;;) {
    const int found = FindLeaderOnce(client, node_count, shared);
    if (found >= 0) {
      shared->leader.store(found, std::memory_order_relaxed);
      return found;
    }
    if (NowNs() >= deadline_ns) {
      return -1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kDiscoveryPollMs));
  }
}

/** --sql-workload orders 的 reader 聚合计数器（由 RunContext::reads_mu 保护）。 */
struct ReaderStats {
  int64_t observations{0};
  int64_t ok{0};
  int64_t failed{0};
  int64_t unknown{0};
  int64_t retries{0};
  int max_attempts{0};
  int64_t final_count_ok{0};
  int64_t final_sum_ok{0};
};

struct RunContext {
  ClientTransport *client{nullptr};
  ClientTransport *sql_client{nullptr};  // --sql-ingress-ports 的可选第二 transport（null 表示复用 client）
  int node_count{0};
  std::vector<int> ports;
  std::vector<int> sql_ports;            // 每个节点的 SQL endpoint，用于结果/观测的 "port"（空表示使用 ports）
  SharedState shared;
  std::string key;
  int timeout_ms{5000};
  int op_delay_ms{0};
  int64_t origin_ns{0};
  bool sql_mode{false};
  std::string client_id;       // 本进程的基础 client id
  std::string read_client_id;  // 只读 SQL client id（register 读取 / orders reader）
  std::ofstream jsonl;
  std::ofstream history;
  std::ofstream reads_jsonl;  // orders 模式：reader 观测
  std::mutex out_mu;
  std::mutex reads_mu;
  std::vector<OpResult> results;
  ReaderStats reader_stats;
};

/** 单列 SELECT 输出第 0 行第 0 个字段（"value\t\n" -> "value"）。 */
auto ParseSqlValue(const std::string &output) -> std::string {
  const auto line_end = output.find('\n');
  std::string line = output.substr(0, line_end == std::string::npos ? output.size() : line_end);
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }
  const auto tab = line.find('\t');
  if (tab != std::string::npos) {
    line.resize(tab);
  }
  return line;
}

auto ParseSqlInteger(const std::string &output, bool *ok) -> int64_t {
  const std::string text = ParseSqlValue(output);
  errno = 0;
  char *end = nullptr;
  const long long value = std::strtoll(text.c_str(), &end, 10);
  *ok = !text.empty() && errno == 0 && end != text.c_str() && *end == '\0';
  return *ok ? static_cast<int64_t>(value) : std::numeric_limits<int64_t>::min();
}

/** --order-plan CSV 的一行：一个逻辑 order_events INSERT 事件。 */
struct OrderEventRow {
  int64_t event_id{0};
  int64_t order_id{0};
  int64_t order_kind{0};
  int64_t channel{0};
  int64_t amount{0};
};

constexpr const char *kOrderPlanHeader = "event_id,order_id,order_kind,channel,amount";
constexpr std::size_t kMaxOrderPlanRows = 10000000;  // 与 --ops 相同的上限

auto TrimOrderPlanField(const std::string &field) -> std::string {
  std::size_t begin = 0;
  std::size_t end = field.size();
  while (begin < end && (field[begin] == ' ' || field[begin] == '\t')) {
    begin++;
  }
  while (end > begin && (field[end - 1] == ' ' || field[end - 1] == '\t')) {
    end--;
  }
  return field.substr(begin, end - begin);
}

/**
 * 解析一个 CSV 整数字段：可选符号后跟十进制数字，此外别无他物
 * （先去首尾空格/制表符）。值通过 std::to_string(int64_t) 以规范十进制形式
 * 插入 SQL。
 */
auto ParseOrderPlanInteger(const std::string &field, int64_t *out) -> bool {
  const std::string text = TrimOrderPlanField(field);
  if (text.empty()) {
    return false;
  }
  const std::size_t first_digit = (text[0] == '+' || text[0] == '-') ? 1 : 0;
  if (first_digit == text.size()) {
    return false;
  }
  for (std::size_t i = first_digit; i < text.size(); i++) {
    if (text[i] < '0' || text[i] > '9') {
      return false;
    }
  }
  return ParseInt64(text, out);
}

/**
 * 加载并校验 --order-plan CSV：
 *   表头：event_id,order_id,order_kind,channel,amount   （必须精确匹配，容忍 CRLF 与 UTF-8 BOM）
 *   行：   每行恰好 5 个整数；忽略空行；event_id 唯一；至少 1 行数据。
 * 失败时返回 false 并给出人类可读的原因（包含从 1 开始的行号）。
 */
auto LoadOrderPlan(const std::string &path, std::vector<OrderEventRow> *rows, std::string *error) -> bool {
  std::ifstream in{path};
  if (!in.is_open()) {
    *error = "cannot open file";
    return false;
  }
  std::string line;
  int64_t line_no = 0;
  bool header_seen = false;
  std::unordered_set<int64_t> seen_event_ids;
  while (std::getline(in, line)) {
    line_no++;
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (!header_seen) {
      if (line_no == 1 && line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
          static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
        line.erase(0, 3);  // 容忍表头前的 UTF-8 BOM
      }
      if (line != kOrderPlanHeader) {
        *error = "line " + std::to_string(line_no) + ": expected header " + kOrderPlanHeader;
        return false;
      }
      header_seen = true;
      continue;
    }
    if (TrimOrderPlanField(line).empty()) {
      continue;  // 容忍空行（包括末尾换行）
    }
    std::vector<std::string> fields;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= line.size(); i++) {
      if (i == line.size() || line[i] == ',') {
        fields.push_back(line.substr(start, i - start));
        start = i + 1;
      }
    }
    if (fields.size() != 5) {
      *error = "line " + std::to_string(line_no) + ": expected 5 comma-separated integers, got " +
               std::to_string(fields.size()) + " field(s)";
      return false;
    }
    static constexpr const char *kFieldNames[5] = {"event_id", "order_id", "order_kind", "channel", "amount"};
    int64_t values[5] = {0, 0, 0, 0, 0};
    for (std::size_t i = 0; i < 5; i++) {
      if (!ParseOrderPlanInteger(fields[i], &values[i])) {
        *error = "line " + std::to_string(line_no) + ": " + kFieldNames[i] +
                 " is not an integer: " + TrimOrderPlanField(fields[i]);
        return false;
      }
    }
    OrderEventRow row;
    row.event_id = values[0];
    row.order_id = values[1];
    row.order_kind = values[2];
    row.channel = values[3];
    row.amount = values[4];
    if (!seen_event_ids.insert(row.event_id).second) {
      *error = "line " + std::to_string(line_no) + ": duplicate event_id " + std::to_string(row.event_id);
      return false;
    }
    rows->push_back(row);
    if (rows->size() > kMaxOrderPlanRows) {
      *error = "too many rows (max " + std::to_string(kMaxOrderPlanRows) + ")";
      return false;
    }
  }
  if (in.bad()) {
    *error = "I/O error while reading file";
    return false;
  }
  if (!header_seen) {
    *error = "missing header " + std::string{kOrderPlanHeader};
    return false;
  }
  if (rows->empty()) {
    *error = "plan has no data rows";
    return false;
  }
  return true;
}

/** 一行 plan 对应的 SQL：五个数值，无额外列。 */
auto OrderInsertSql(const OrderEventRow &row) -> std::string {
  return "INSERT INTO order_events VALUES (" + std::to_string(row.event_id) + ", " + std::to_string(row.order_id) +
         ", " + std::to_string(row.order_kind) + ", " + std::to_string(row.channel) + ", " +
         std::to_string(row.amount) + ")";
}

struct SqlCallResult {
  bool success{false};
  bool rejected{false};
  bool ambiguous{false};
  int attempts{0};
  int node{-1};
  int term{0};
  std::uint64_t read_index{0};
  std::uint64_t applied_index{0};
  std::string output;
  std::string error;
};

/**
 * 通过缓存或重新发现的 leader 发出一次 SQL RPC，直到成功、收到显式且确定性的
 * 服务端拒绝（例如节点被 fence），或到达 deadline。not_leader /
 * not_ready 应答会重试，并跟随其中的 leader hint。
 */
void ExecuteSqlRetrying(RunContext *ctx, const SqlRequest &request, int64_t deadline_ns, SqlCallResult *out) {
  *out = SqlCallResult{};
  for (;;) {
    const int leader = GetLeader(ctx->client, ctx->node_count, &ctx->shared, deadline_ns);
    if (leader < 0) {
      if (out->error.empty()) {
        out->error = "no_leader";
      }
      break;
    }
    if (NowNs() >= deadline_ns) {
      if (out->error.empty()) {
        out->error = "timeout";
      }
      break;
    }
    out->attempts++;
    SqlReply reply;
    ClientTransport *sql_client = ctx->sql_client != nullptr ? ctx->sql_client : ctx->client;
    const bool transport_ok = sql_client->SqlQuery(leader, request, &reply);
    if (transport_ok) {
      out->node = leader;
      out->term = reply.term;
      out->read_index = reply.read_index;
      out->applied_index = reply.applied_index;
      if (reply.success) {
        out->success = true;
        out->output = reply.output;
        out->error.clear();
        return;
      }
      if (reply.not_leader || reply.not_ready) {
        out->error = reply.not_leader ? "not_leader" : "not_ready";
        const int hint = reply.leader_id;
        if (hint >= 0 && hint < ctx->node_count && hint != leader) {
          ctx->shared.leader.store(hint, std::memory_order_relaxed);
        } else {
          InvalidateLeader(&ctx->shared, leader);
        }
      } else {
        // 显式、确定性的服务端拒绝：重试无济于事。
        out->rejected = true;
        out->error = reply.error.empty() ? "sql_rejected" : reply.error;
        return;
      }
    } else {
      out->ambiguous = true;
      out->node = leader;
      out->error = "transport_error";
      InvalidateLeader(&ctx->shared, leader);
    }
    if (NowNs() + static_cast<int64_t>(kRetryBackoffMs) * 1000000LL >= deadline_ns) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(kRetryBackoffMs));
  }
}

auto ExecuteSqlOp(RunContext *ctx, const OpSpec &spec) -> OpResult {
  OpResult result;
  result.op_id = spec.op_id;
  result.start_ns = NowNs();
  const int64_t deadline_ns = result.start_ns + static_cast<int64_t>(ctx->timeout_ms) * 1000000LL;
  SqlRequest request;
  request.request_id = spec.request_id;
  request.client_id = spec.client_id;
  request.sql = spec.sql;
  request.read_policy = SqlReadPolicy::kLeaderReadIndex;
  SqlCallResult call;
  ExecuteSqlRetrying(ctx, request, deadline_ns, &call);
  result.end_ns = NowNs();
  result.attempts = call.attempts;
  result.node = call.node;
  result.port = call.node >= 0 ? ctx->sql_ports[static_cast<std::size_t>(call.node)] : -1;
  result.term = call.term;
  result.ambiguous = call.ambiguous;
  result.error = call.error;
  result.sql_output = call.output;
  result.read_index = static_cast<int>(call.read_index);
  if (call.success) {
    result.status = "ok";
    if (!spec.is_write) {
      result.value = ParseSqlValue(call.output);
      result.has_value = true;
      result.found = true;
    }
  } else {
    result.status = call.ambiguous ? "unknown" : "failed";
  }
  return result;
}

auto ExecuteOp(RunContext *ctx, const OpSpec &spec) -> OpResult {
  if (ctx->sql_mode) {
    return ExecuteSqlOp(ctx, spec);
  }
  OpResult result;
  result.op_id = spec.op_id;
  result.start_ns = NowNs();
  const int64_t deadline_ns = result.start_ns + static_cast<int64_t>(ctx->timeout_ms) * 1000000LL;
  std::string last_error;

  if (spec.is_write) {
    const auto lsn = static_cast<bustub::lsn_t>(spec.op_id + 1);
    for (;;) {
      const int leader = GetLeader(ctx->client, ctx->node_count, &ctx->shared, deadline_ns);
      if (leader < 0) {
        if (last_error.empty()) {
          last_error = "no_leader";
        }
        break;
      }
      if (NowNs() >= deadline_ns) {
        if (last_error.empty()) {
          last_error = "timeout";
        }
        break;
      }
      result.attempts++;
      ProposeReply reply;
      const bool transport_ok = ctx->client->Propose(leader, spec.payload, lsn, &reply);
      if (transport_ok) {
        result.term = reply.term;
        if (reply.success) {
          result.status = "ok";
          result.node = leader;
          result.port = ctx->ports[leader];
          result.index = reply.index;
          break;
        }
        last_error = "not_leader";
        InvalidateLeader(&ctx->shared, leader);
      } else {
        result.ambiguous = true;
        last_error = "transport_error";
        InvalidateLeader(&ctx->shared, leader);
      }
      if (NowNs() + static_cast<int64_t>(kRetryBackoffMs) * 1000000LL >= deadline_ns) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(kRetryBackoffMs));
    }
  } else {
    QueryRequest request;
    request.key = ctx->key;
    for (;;) {
      const int leader = GetLeader(ctx->client, ctx->node_count, &ctx->shared, deadline_ns);
      if (leader < 0) {
        if (last_error.empty()) {
          last_error = "no_leader";
        }
        break;
      }
      if (NowNs() >= deadline_ns) {
        if (last_error.empty()) {
          last_error = "timeout";
        }
        break;
      }
      result.attempts++;
      QueryReply reply;
      const bool transport_ok = ctx->client->Query(leader, request, &reply);
      if (transport_ok) {
        result.term = reply.term;
        if (reply.success) {
          result.status = "ok";
          result.node = leader;
          result.port = ctx->ports[leader];
          result.found = reply.found;
          result.value = reply.found ? reply.value : std::string{};
          result.has_value = true;
          result.read_index = reply.read_index;
          break;
        }
        last_error = "not_leader";
        InvalidateLeader(&ctx->shared, leader);
      } else {
        result.ambiguous = true;
        last_error = "transport_error";
        InvalidateLeader(&ctx->shared, leader);
      }
      if (NowNs() + static_cast<int64_t>(kRetryBackoffMs) * 1000000LL >= deadline_ns) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(kRetryBackoffMs));
    }
  }

  result.end_ns = NowNs();
  if (result.status.empty()) {
    result.status = result.ambiguous ? "unknown" : "failed";
    result.error = last_error.empty() ? "timeout" : last_error;
  }
  return result;
}

void RunWorker(int worker_index, bool is_write, const std::vector<int> &op_ids, const std::vector<OpSpec> &specs,
               RunContext *ctx) {
  bool first = true;
  for (const int op_id : op_ids) {
    if (!first && ctx->op_delay_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(ctx->op_delay_ms));
    }
    first = false;
    const OpSpec &spec = specs[static_cast<std::size_t>(op_id)];
    const OpResult result = ExecuteOp(ctx, spec);
    {
      std::lock_guard<std::mutex> lock(ctx->out_mu);
      ctx->results[static_cast<std::size_t>(op_id)] = result;
      ctx->jsonl << ToJsonLine(spec, result, ctx->sql_mode) << "\n";
      ctx->jsonl.flush();
      if (IncludeInHistory(spec, result)) {
        ctx->history << HistoryLine(spec, result, ctx->origin_ns) << "\n";
        ctx->history.flush();
      }
    }
  }
}

/** orders 模式 reader 线程做出的一次只读聚合观测。 */
struct ReaderObservation {
  int reader{0};
  int64_t seq{0};
  bool is_sum{false};
  bool final_phase{false};
  std::string status;  // ok | failed | unknown
  int attempts{0};
  int node{-1};
  int port{-1};
  int term{0};
  int64_t read_index{0};
  int64_t start_ns{0};
  int64_t end_ns{0};
  std::string client_id;
  std::uint64_t request_id{0};
  std::string sql;
  std::string sql_output;
  bool has_value{false};
  int64_t value{0};
  std::string error;
};

/** reads.jsonl 的一行；64 位整数（value、request_id、时间戳）完整打印。 */
auto ReaderObservationToJson(const ReaderObservation &obs) -> std::string {
  std::ostringstream out;
  out << "{";
  out << "\"reader\":" << obs.reader;
  out << ",\"seq\":" << obs.seq;
  out << ",\"kind\":\"" << (obs.is_sum ? "sum" : "count") << "\"";
  out << ",\"phase\":\"" << (obs.final_phase ? "final" : "live") << "\"";
  out << ",\"status\":\"" << obs.status << "\"";
  out << ",\"attempts\":" << obs.attempts;
  out << ",\"node\":" << obs.node;
  out << ",\"port\":" << obs.port;
  out << ",\"term\":" << obs.term;
  out << ",\"read_index\":" << obs.read_index;
  out << ",\"start_ns\":" << obs.start_ns;
  out << ",\"end_ns\":" << obs.end_ns;
  out << ",\"client_id\":\"" << JsonEscape(obs.client_id) << "\"";
  out << ",\"request_id\":" << obs.request_id;
  out << ",\"sql\":\"" << JsonEscape(obs.sql) << "\"";
  out << ",\"sql_output\":\"" << JsonEscape(obs.sql_output) << "\"";
  out << ",\"value\":";
  if (obs.has_value) {
    out << obs.value;
  } else {
    out << "null";
  }
  out << ",\"error\":\"" << JsonEscape(obs.error) << "\"";
  out << "}";
  return out.str();
}

/** 向 reads.jsonl 追加一条观测，并更新 reader 汇总计数器。 */
void RecordReaderObservation(RunContext *ctx, const ReaderObservation &obs) {
  const std::string line = ReaderObservationToJson(obs);
  std::lock_guard<std::mutex> lock(ctx->reads_mu);
  ctx->reads_jsonl << line << "\n";
  ctx->reads_jsonl.flush();
  ReaderStats &stats = ctx->reader_stats;
  stats.observations++;
  if (obs.status == "ok") {
    stats.ok++;
  } else if (obs.status == "unknown") {
    stats.unknown++;
  } else {
    stats.failed++;
  }
  stats.retries += std::max(0, obs.attempts - 1);
  stats.max_attempts = std::max(stats.max_attempts, obs.attempts);
  if (obs.final_phase && obs.status == "ok") {
    if (obs.is_sum) {
      stats.final_sum_ok++;
    } else {
      stats.final_count_ok++;
    }
  }
}

/**
 * 通过既有的重试 SQL RPC 路径执行一次只读聚合查询
 * （leader read index，本次逻辑读取使用新的稳定 request id）。
 * 只有服务端回复成功时读取才是 "ok"；"unknown" 表示至少一次尝试
 * 因传输错误/超时结束且没有成功，"failed" 表示每次尝试
 * 都是显式服务端拒绝（或从未触达 leader）。
 * 只有解析为整数的 ok 输出才会设置 `value`。
 */
auto ExecuteOrdersRead(RunContext *ctx, int reader_index, int64_t seq, bool is_sum, bool final_phase,
                       std::atomic<std::uint64_t> *next_read_request_id) -> ReaderObservation {
  ReaderObservation obs;
  obs.reader = reader_index;
  obs.seq = seq;
  obs.is_sum = is_sum;
  obs.final_phase = final_phase;
  obs.sql = is_sum ? "SELECT SUM(amount) FROM order_events" : "SELECT COUNT(*) FROM order_events";
  obs.client_id = ctx->read_client_id;
  obs.request_id = next_read_request_id->fetch_add(1, std::memory_order_relaxed);
  obs.start_ns = NowNs();
  const int64_t deadline_ns = obs.start_ns + static_cast<int64_t>(ctx->timeout_ms) * 1000000LL;

  SqlRequest request;
  request.request_id = obs.request_id;
  request.client_id = obs.client_id;
  request.sql = obs.sql;
  request.read_policy = SqlReadPolicy::kLeaderReadIndex;
  SqlCallResult call;
  ExecuteSqlRetrying(ctx, request, deadline_ns, &call);

  obs.end_ns = NowNs();
  obs.attempts = call.attempts;
  obs.node = call.node;
  obs.port = call.node >= 0 ? ctx->sql_ports[static_cast<std::size_t>(call.node)] : -1;
  obs.term = call.term;
  obs.read_index = static_cast<int64_t>(call.read_index);
  obs.sql_output = call.output;
  obs.error = call.error;
  if (call.success) {
    obs.status = "ok";
    bool parsed = false;
    const int64_t value = ParseSqlInteger(call.output, &parsed);
    if (parsed) {
      obs.has_value = true;
      obs.value = value;
    }
    obs.error.clear();
  } else {
    obs.status = call.ambiguous ? "unknown" : "failed";
    if (obs.error.empty()) {
      obs.error = call.ambiguous ? "transport_error" : "sql_failed";
    }
  }
  return obs;
}

/**
 * orders 模式 reader 循环。只要还有 writer 在运行，就交替执行
 * COUNT(*) / SUM(amount) 实时观测；一旦 writers_done 被置位
 * （在所有 writer 线程 join 之后），总是先发出一次最终 COUNT(*)，
 * 再一次最终 SUM(amount)，因此每个 reader 的最终观测都包含
 * 全部已完成的写入。每次读取都在 ExecuteSqlRetrying 内受
 * --timeout-ms 约束，所以即使 writer 失败或超时，reader 也能退出。
 */
void RunOrdersReader(int reader_index, RunContext *ctx, const std::atomic<bool> *writers_done,
                     std::atomic<std::uint64_t> *next_read_request_id) {
  int64_t seq = 0;
  bool next_is_sum = false;
  while (!writers_done->load(std::memory_order_acquire)) {
    const ReaderObservation obs = ExecuteOrdersRead(ctx, reader_index, seq++, next_is_sum, false, next_read_request_id);
    RecordReaderObservation(ctx, obs);
    next_is_sum = !next_is_sum;
    if (ctx->op_delay_ms > 0 && !writers_done->load(std::memory_order_acquire)) {
      std::this_thread::sleep_for(std::chrono::milliseconds(ctx->op_delay_ms));
    }
  }
  for (int final_round = 0; final_round < 2; final_round++) {
    const bool is_sum = final_round == 1;
    const ReaderObservation obs = ExecuteOrdersRead(ctx, reader_index, seq++, is_sum, true, next_read_request_id);
    RecordReaderObservation(ctx, obs);
    if (final_round == 0 && ctx->op_delay_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(ctx->op_delay_ms));
    }
  }
}

auto GeneratedValue(int writer, int seq) -> std::string {
  return "c" + std::to_string(writer) + "-" + std::to_string(seq);
}

/** SQL register 值：生成值用 'x' 填充到 --initial 的固定宽度。 */
auto SqlRegisterValue(int writer, int seq, const std::string &initial) -> std::string {
  std::string value = GeneratedValue(writer, seq);
  if (value.size() < initial.size()) {
    value.append(initial.size() - value.size(), 'x');
  }
  return value;
}

/** 当 `initial` 精确符合我们使用的某个 writer 的 "c<writer>-<seq>" 形式时返回 true。 */
auto CollidesWithGenerated(const std::string &initial, int writers) -> bool {
  if (initial.size() < 4 || initial[0] != 'c') {
    return false;
  }
  const auto dash = initial.find('-');
  if (dash == std::string::npos || dash <= 1 || dash + 1 >= initial.size()) {
    return false;
  }
  for (std::size_t i = 1; i < initial.size(); i++) {
    if (i == dash) {
      continue;
    }
    if (initial[i] < '0' || initial[i] > '9') {
      return false;
    }
  }
  int64_t writer = 0;
  int64_t seq = 0;
  if (!ParseInt64(initial.substr(1, dash - 1), &writer) || !ParseInt64(initial.substr(dash + 1), &seq)) {
    return false;
  }
  return writer >= 0 && writer < writers && seq >= 0;
}

}  // namespace

auto main(int argc, char **argv) -> int {
  Options options;
  if (!ParseOptions(argc, argv, &options)) {
    Usage();
    return 2;
  }
  try {
    const int node_count = static_cast<int>(options.ports.size());
    const bool sql_mode = options.mode == "sql";
    const bool dedup_mode = sql_mode && options.sql_workload == "dedup";
    const bool orders_mode = sql_mode && options.sql_workload == "orders";
    const bool register_mode = sql_mode && options.sql_workload == "register";

    // --sql-workload orders：在触碰任何输出文件或副本之前
    // 先加载并校验事件 plan。plan 行就是逻辑写入，因此
    // --ops 被忽略，total_ops 为 plan 长度。
    std::vector<OrderEventRow> order_plan;
    if (orders_mode) {
      std::string plan_error;
      if (!LoadOrderPlan(options.order_plan, &order_plan, &plan_error)) {
        std::fprintf(stderr, "chaos-client: invalid --order-plan %s: %s\n", options.order_plan.c_str(),
                     plan_error.c_str());
        return 2;
      }
    }
    const int total_ops = orders_mode ? static_cast<int>(order_plan.size()) : options.ops;

    // 拒绝与生成的写入值冲突的 --initial 值：
    // 否则 lincheck 基于值的推理会产生歧义。
    // orders 负载从不生成值，因此那里不使用 --initial。
    if (!orders_mode && !options.initial.empty() &&
        CollidesWithGenerated(options.initial, std::max(options.writers, 1))) {
      std::fprintf(stderr, "chaos-client: --initial must differ from generated values like %s\n",
                   options.initial.c_str());
      return 2;
    }
    if (register_mode) {
      // BusTub 的原地 UPDATE 拒绝元组大小变化，因此每个生成的
      // register 值必须与 --initial 宽度完全一致。
      const std::string max_value = GeneratedValue(std::max(options.writers - 1, 0), total_ops);
      if (max_value.size() > options.initial.size()) {
        std::fprintf(stderr,
                     "chaos-client: --initial length %zu is too short for fixed-width SQL values like %s; use a "
                     "longer --initial\n",
                     options.initial.size(), max_value.c_str());
        return 2;
      }
    }

    const std::filesystem::path out_dir = std::filesystem::path{options.out_dir};
    std::error_code ec;
    std::filesystem::create_directories(out_dir, ec);
    if (ec || !std::filesystem::is_directory(out_dir)) {
      std::fprintf(stderr, "chaos-client: cannot create out-dir %s: %s\n", options.out_dir.c_str(),
                   ec ? ec.message().c_str() : "not a directory");
      return 2;
    }

    // 决定每个逻辑槽位的写/读类型。当两种角色都存在时，
    // 混合比例为 ceil(N/2) 次写入 + floor(N/2) 次读取，按 seed 洗牌。
    // orders 负载没有逐槽位类型：每个 plan 行是一次 INSERT，
    // 其聚合读取由专用 reader 线程发出。
    std::vector<int> kinds;
    if (!orders_mode) {
      kinds.assign(static_cast<std::size_t>(total_ops), 0);
      if (dedup_mode) {
        std::fill(kinds.begin(), kinds.end(), 1);  // 每个操作都是 INSERT
      } else if (options.writers > 0 && options.readers > 0) {
        const int write_count = (total_ops + 1) / 2;
        for (int i = 0; i < write_count; i++) {
          kinds[static_cast<std::size_t>(i)] = 1;
        }
        std::mt19937_64 rng{options.seed};
        std::shuffle(kinds.begin(), kinds.end(), rng);
      } else if (options.writers > 0) {
        std::fill(kinds.begin(), kinds.end(), 1);
      }
    }

    std::random_device random_device;
    const std::string client_id = "chaos-" +
                                  std::to_string(static_cast<long long>(Clock::now().time_since_epoch().count())) +
                                  "-" + std::to_string(static_cast<unsigned>(random_device()));
    const std::string read_client_id = client_id + "-r";
    const std::string setup_client_id = client_id + "-setup";
    std::uint64_t next_write_request_id = 0;
    std::uint64_t next_read_request_id = 0;

    std::vector<OpSpec> specs(static_cast<std::size_t>(total_ops));
    std::vector<std::vector<int>> writer_ops(static_cast<std::size_t>(options.writers));
    std::vector<std::vector<int>> reader_ops(static_cast<std::size_t>(options.readers));
    std::vector<int> write_seq(static_cast<std::size_t>(options.writers), 0);
    if (orders_mode) {
      // orders：plan 第 `op_id` 行是一个逻辑 INSERT，由 writer
      // `op_id % writers` 处理。request_id = event_id，且 client_id 对整个进程
      // 固定，因此每次重试（以及 --sql-replay）都重发完全相同的
      // (client_id, request_id, sql) 三元组，服务端据此去重，
      // 而不是插入第二行。
      for (int op_id = 0; op_id < total_ops; op_id++) {
        const OrderEventRow &row = order_plan[static_cast<std::size_t>(op_id)];
        const int writer = op_id % options.writers;
        OpSpec spec;
        spec.op_id = op_id;
        spec.is_write = true;
        spec.worker_index = writer;
        spec.value = "e" + std::to_string(row.event_id);
        spec.client_id = client_id;
        spec.request_id = static_cast<std::uint64_t>(row.event_id);
        spec.sql = OrderInsertSql(row);
        writer_ops[static_cast<std::size_t>(writer)].push_back(op_id);
        specs[static_cast<std::size_t>(op_id)] = spec;
      }
    } else {
      int next_write = 0;
      int next_read = 0;
      for (int op_id = 0; op_id < total_ops; op_id++) {
        OpSpec spec;
        spec.op_id = op_id;
        if (kinds[static_cast<std::size_t>(op_id)] != 0) {
          const int writer = next_write % options.writers;
          next_write++;
          spec.is_write = true;
          spec.worker_index = writer;
          if (dedup_mode) {
            // 唯一的逻辑 request id 同时用作 `dedup` 的主键。
            spec.value = "d" + std::to_string(op_id);
            spec.client_id = client_id;
            spec.request_id = ++next_write_request_id;
            spec.sql = "INSERT INTO dedup VALUES (" + std::to_string(spec.request_id) + ", '" + spec.value + "')";
          } else if (sql_mode) {
            spec.value = SqlRegisterValue(writer, write_seq[static_cast<std::size_t>(writer)]++, options.initial);
            spec.client_id = client_id;
            spec.request_id = ++next_write_request_id;
            spec.sql = "UPDATE kv SET v='" + spec.value + "' WHERE k=1";
          } else {
            spec.value = GeneratedValue(writer, write_seq[static_cast<std::size_t>(writer)]++);
            spec.payload = options.key + "=" + spec.value;
          }
          writer_ops[static_cast<std::size_t>(writer)].push_back(op_id);
        } else {
          const int reader = next_read % options.readers;
          next_read++;
          spec.is_write = false;
          spec.worker_index = reader;
          if (sql_mode) {
            spec.client_id = read_client_id;
            spec.request_id = ++next_read_request_id;
            spec.sql = "SELECT v FROM kv WHERE k=1";
          }
          reader_ops[static_cast<std::size_t>(reader)].push_back(op_id);
        }
        specs[static_cast<std::size_t>(op_id)] = spec;
      }
    }

    TcpTransport transport{options.ports};
    for (std::size_t i = 0; i < options.hosts.size(); i++) {
      transport.SetPeerAddress(static_cast<int>(i), options.hosts[i], options.ports[i]);
    }
    TcpClientTransport client{&transport};

    // 可选的 SQL ingress endpoint：仅在给出 --sql-ingress-ports 时
    // 构造，因此默认路径保持与之前完全相同的单一 transport。
    std::unique_ptr<TcpTransport> ingress_transport;
    std::unique_ptr<TcpClientTransport> ingress_client;
    if (!options.sql_ingress_ports.empty()) {
      ingress_transport = std::make_unique<TcpTransport>(options.sql_ingress_ports);
      for (std::size_t i = 0; i < options.hosts.size(); i++) {
        ingress_transport->SetPeerAddress(static_cast<int>(i), options.hosts[i], options.sql_ingress_ports[i]);
      }
      ingress_client = std::make_unique<TcpClientTransport>(ingress_transport.get());
    }

    RunContext ctx;
    ctx.client = &client;
    ctx.sql_client = ingress_client.get();
    ctx.node_count = node_count;
    ctx.ports = options.ports;
    ctx.sql_ports = ingress_client ? options.sql_ingress_ports : options.ports;
    ctx.key = options.key;
    ctx.timeout_ms = options.timeout_ms;
    ctx.op_delay_ms = options.op_delay_ms;
    ctx.sql_mode = sql_mode;
    ctx.client_id = client_id;
    ctx.read_client_id = read_client_id;
    ctx.results.resize(static_cast<std::size_t>(total_ops));
    ctx.jsonl.open(out_dir / "history.jsonl", std::ios::out | std::ios::trunc);
    ctx.history.open(out_dir / "history.txt", std::ios::out | std::ios::trunc);
    if (!ctx.jsonl.is_open() || !ctx.history.is_open()) {
      std::fprintf(stderr, "chaos-client: cannot open history files in %s\n", options.out_dir.c_str());
      return 2;
    }
    if (orders_mode) {
      // orders 模式始终存在（--readers 0 时为空）。
      ctx.reads_jsonl.open(out_dir / "reads.jsonl", std::ios::out | std::ios::trunc);
      if (!ctx.reads_jsonl.is_open()) {
        std::fprintf(stderr, "chaos-client: cannot open reads.jsonl in %s\n", options.out_dir.c_str());
        return 2;
      }
    }

    // SQL setup 语句在任何负载线程启动前，经正常的重试 SQL RPC 路径
    // 运行一次。它们使用专用 client id，以便
    // 负载的 request_id 序列从 1 开始保持连续。
    std::uint64_t next_setup_request_id = 0;
    std::size_t setup_done = 0;
    for (const std::string &statement : options.sql_setup) {
      SqlRequest request;
      request.request_id = ++next_setup_request_id;
      request.client_id = setup_client_id;
      request.sql = statement;
      request.read_policy = SqlReadPolicy::kLeaderReadIndex;
      const int64_t deadline_ns = NowNs() + static_cast<int64_t>(std::max(options.timeout_ms * 3, 15000)) * 1000000LL;
      SqlCallResult call;
      ExecuteSqlRetrying(&ctx, request, deadline_ns, &call);
      if (!call.success) {
        std::fprintf(stderr, "chaos-client: sql setup statement %zu failed: %s (attempts=%d, output=%s)\n",
                     setup_done + 1, call.error.c_str(), call.attempts, call.output.c_str());
        return 2;
      }
      setup_done++;
      std::fprintf(stderr, "chaos-client: sql setup statement %zu ok (attempts=%d, node=%d)\n", setup_done,
                   call.attempts, call.node);
    }

    ctx.origin_ns = NowNs();

    const int64_t wall_start_ns = ctx.origin_ns;
    // orders 模式：reader 与 writer 并发运行，一旦 `writers_done` 置位
    // （所有 writer 线程 join 之后）就停止。它们先被
    // 启动，以便即使很短的写入 plan 也能获得实时观测。
    std::atomic<bool> writers_done{false};
    std::atomic<std::uint64_t> next_reader_request_id{1};
    std::vector<std::thread> threads;
    std::vector<std::thread> order_reader_threads;
    threads.reserve(static_cast<std::size_t>(options.writers + (orders_mode ? 0 : options.readers)));
    if (orders_mode) {
      order_reader_threads.reserve(static_cast<std::size_t>(options.readers));
      for (int r = 0; r < options.readers; r++) {
        order_reader_threads.emplace_back([&ctx, &writers_done, &next_reader_request_id, r]() {
          RunOrdersReader(r, &ctx, &writers_done, &next_reader_request_id);
        });
      }
    }
    for (int w = 0; w < options.writers; w++) {
      threads.emplace_back([&ctx, &specs, &writer_ops, w]() {
        RunWorker(w, true, writer_ops[static_cast<std::size_t>(w)], specs, &ctx);
      });
    }
    if (!orders_mode) {
      for (int r = 0; r < options.readers; r++) {
        threads.emplace_back([&ctx, &specs, &reader_ops, r]() {
          RunWorker(r, false, reader_ops[static_cast<std::size_t>(r)], specs, &ctx);
        });
      }
    }
    for (auto &thread : threads) {
      thread.join();
    }
    if (orders_mode) {
      writers_done.store(true, std::memory_order_release);
      for (auto &thread : order_reader_threads) {
        thread.join();
      }
    }
    const int64_t wall_end_ns = NowNs();
    ctx.jsonl.flush();
    ctx.history.flush();
    if (orders_mode) {
      ctx.reads_jsonl.flush();
    }
    const bool incremental_ok = ctx.jsonl.good() && ctx.history.good() && (!orders_mode || ctx.reads_jsonl.good());
    ctx.jsonl.close();
    ctx.history.close();
    if (orders_mode) {
      ctx.reads_jsonl.close();
    }
    if (!incremental_ok) {
      std::fprintf(stderr, "chaos-client: error while writing history/reads files\n");
      return 2;
    }

    // SQL 负载后检查：用原始 (client_id, request_id, sql) 重放成功的写入，
    // 以检验服务端去重，然后运行
    // 可选的校验查询（例如 SELECT COUNT(*) FROM dedup）。
    int replay_requested = 0;
    int replay_successes = 0;
    int replay_attempts_total = 0;
    std::vector<std::string> replay_items;
    if (sql_mode && options.sql_replay > 0) {
      for (int op_id = 0; op_id < total_ops && replay_requested < options.sql_replay; op_id++) {
        const OpSpec &spec = specs[static_cast<std::size_t>(op_id)];
        const OpResult &result = ctx.results[static_cast<std::size_t>(op_id)];
        if (!spec.is_write || result.status != "ok") {
          continue;
        }
        replay_requested++;
        SqlRequest request;
        request.request_id = spec.request_id;
        request.client_id = spec.client_id;
        request.sql = spec.sql;
        request.read_policy = SqlReadPolicy::kLeaderReadIndex;
        const int64_t deadline_ns = NowNs() + static_cast<int64_t>(std::max(options.timeout_ms * 3, 15000)) * 1000000LL;
        SqlCallResult call;
        ExecuteSqlRetrying(&ctx, request, deadline_ns, &call);
        replay_attempts_total += call.attempts;
        if (call.success) {
          replay_successes++;
        }
        std::ostringstream item;
        item << "{\"op_id\":" << spec.op_id << ",\"client_id\":\"" << JsonEscape(spec.client_id) << "\""
             << ",\"request_id\":" << spec.request_id << ",\"sql\":\"" << JsonEscape(spec.sql) << "\""
             << ",\"success\":" << (call.success ? "true" : "false") << ",\"attempts\":" << call.attempts
             << ",\"node\":" << call.node << ",\"term\":" << call.term << ",\"output\":\"" << JsonEscape(call.output)
             << "\",\"error\":\"" << JsonEscape(call.error) << "\"}";
        replay_items.push_back(item.str());
      }
    }
    bool verify_attempted = false;
    bool verify_success = false;
    bool verify_integer = false;
    int verify_attempts = 0;
    int verify_node = -1;
    int64_t verify_value = 0;
    std::string verify_output;
    std::string verify_error;
    if (sql_mode && !options.sql_verify.empty()) {
      verify_attempted = true;
      SqlRequest request;
      request.request_id = ++next_setup_request_id;
      request.client_id = setup_client_id;
      request.sql = options.sql_verify;
      request.read_policy = SqlReadPolicy::kLeaderReadIndex;
      const int64_t deadline_ns = NowNs() + static_cast<int64_t>(std::max(options.timeout_ms * 3, 15000)) * 1000000LL;
      SqlCallResult call;
      ExecuteSqlRetrying(&ctx, request, deadline_ns, &call);
      verify_attempts = call.attempts;
      verify_node = call.node;
      verify_success = call.success;
      verify_output = call.output;
      verify_error = call.error;
      if (call.success) {
        verify_value = ParseSqlInteger(call.output, &verify_integer);
      }
    }

    // 按 op_id 顺序确定性地重写两份输出（上面的增量
    // 文件供 scripts/chaos/run_chaos.py 等实时观察者使用）。
    const std::filesystem::path jsonl_tmp = out_dir / "history.jsonl.tmp";
    const std::filesystem::path history_tmp = out_dir / "history.txt.tmp";
    std::ofstream jsonl_out{jsonl_tmp, std::ios::out | std::ios::trunc};
    std::ofstream history_out{history_tmp, std::ios::out | std::ios::trunc};
    if (!jsonl_out.is_open() || !history_out.is_open()) {
      std::fprintf(stderr, "chaos-client: cannot open temporary output files in %s\n", options.out_dir.c_str());
      return 2;
    }
    int ok = 0;
    int failed = 0;
    int unknown = 0;
    int writes_total = 0;
    int writes_ok = 0;
    int reads_total = 0;
    int reads_ok = 0;
    int64_t retries = 0;
    int ops_with_retries = 0;
    int max_attempts = 0;
    for (int op_id = 0; op_id < total_ops; op_id++) {
      const OpSpec &spec = specs[static_cast<std::size_t>(op_id)];
      const OpResult &result = ctx.results[static_cast<std::size_t>(op_id)];
      jsonl_out << ToJsonLine(spec, result, sql_mode) << "\n";
      if (IncludeInHistory(spec, result)) {
        history_out << HistoryLine(spec, result, ctx.origin_ns) << "\n";
      }
      if (result.status == "ok") {
        ok++;
      } else if (result.status == "unknown") {
        unknown++;
      } else {
        failed++;
      }
      if (spec.is_write) {
        writes_total++;
        if (result.status == "ok") {
          writes_ok++;
        }
      } else {
        reads_total++;
        if (result.status == "ok") {
          reads_ok++;
        }
      }
      retries += std::max(0, result.attempts - 1);
      if (result.attempts > 1) {
        ops_with_retries++;
      }
      max_attempts = std::max(max_attempts, result.attempts);
    }
    jsonl_out.close();
    history_out.close();
    if (!jsonl_out.good() || !history_out.good()) {
      std::fprintf(stderr, "chaos-client: error while writing final history files\n");
      return 2;
    }
    std::filesystem::rename(jsonl_tmp, out_dir / "history.jsonl");
    std::filesystem::rename(history_tmp, out_dir / "history.txt");

    const int64_t elapsed_ms = (wall_end_ns - wall_start_ns) / 1000000;
    std::ostringstream summary;
    summary << "{\n";
    summary << "  \"ops\": " << total_ops << ",\n";
    summary << "  \"total\": " << total_ops << ",\n";
    summary << "  \"ok\": " << ok << ",\n";
    summary << "  \"failed\": " << failed << ",\n";
    summary << "  \"unknown\": " << unknown << ",\n";
    summary << "  \"writes_total\": " << writes_total << ",\n";
    summary << "  \"writes_ok\": " << writes_ok << ",\n";
    summary << "  \"reads_total\": " << reads_total << ",\n";
    summary << "  \"reads_ok\": " << reads_ok << ",\n";
    summary << "  \"retries\": " << retries << ",\n";
    summary << "  \"ops_with_retries\": " << ops_with_retries << ",\n";
    summary << "  \"max_attempts\": " << max_attempts << ",\n";
    summary << "  \"writers\": " << options.writers << ",\n";
    summary << "  \"readers\": " << options.readers << ",\n";
    summary << "  \"seed\": " << options.seed << ",\n";
    summary << "  \"key\": \"" << JsonEscape(options.key) << "\",\n";
    summary << "  \"initial\": \"" << JsonEscape(options.initial) << "\",\n";
    summary << "  \"timeout_ms\": " << options.timeout_ms << ",\n";
    summary << "  \"op_delay_ms\": " << options.op_delay_ms << ",\n";
    summary << "  \"origin_ns\": " << ctx.origin_ns << ",\n";
    summary << "  \"start_ns\": " << wall_start_ns << ",\n";
    summary << "  \"end_ns\": " << wall_end_ns << ",\n";
    summary << "  \"elapsed_ms\": " << elapsed_ms;
    if (sql_mode) {
      summary << ",\n  \"mode\": \"sql\"";
      summary << ",\n  \"sql_workload\": \"" << JsonEscape(options.sql_workload) << "\"";
      summary << ",\n  \"client_id\": \"" << JsonEscape(client_id) << "\"";
      summary << ",\n  \"setup_statements\": " << setup_done;
      summary << ",\n  \"sql_replay_requested\": " << replay_requested;
      summary << ",\n  \"sql_replay_successes\": " << replay_successes;
      summary << ",\n  \"sql_verify_attempted\": " << (verify_attempted ? "true" : "false");
      summary << ",\n  \"sql_verify_success\": " << (verify_success ? "true" : "false");
    }
    if (orders_mode) {
      // 上面的既有写入字段描述 plan INSERT
      // （history.jsonl）；下面的 reader_* 字段描述 reads.jsonl。
      summary << ",\n  \"order_plan\": \"" << JsonEscape(options.order_plan) << "\"";
      summary << ",\n  \"order_plan_rows\": " << total_ops;
      summary << ",\n  \"reader_observations\": " << ctx.reader_stats.observations;
      summary << ",\n  \"reader_ok\": " << ctx.reader_stats.ok;
      summary << ",\n  \"reader_failed\": " << ctx.reader_stats.failed;
      summary << ",\n  \"reader_unknown\": " << ctx.reader_stats.unknown;
      summary << ",\n  \"reader_retries\": " << ctx.reader_stats.retries;
      summary << ",\n  \"reader_max_attempts\": " << ctx.reader_stats.max_attempts;
      summary << ",\n  \"reader_final_count_ok\": " << ctx.reader_stats.final_count_ok;
      summary << ",\n  \"reader_final_sum_ok\": " << ctx.reader_stats.final_sum_ok;
    }
    summary << "\n";
    summary << "}\n";
    {
      std::ofstream summary_out{out_dir / "summary.json", std::ios::out | std::ios::trunc};
      summary_out << summary.str();
      summary_out.close();
      if (!summary_out.good()) {
        std::fprintf(stderr, "chaos-client: cannot write summary.json\n");
        return 2;
      }
    }
    if (sql_mode) {
      std::ostringstream verification;
      verification << "{\n";
      verification << "  \"mode\": \"sql\",\n";
      verification << "  \"sql_workload\": \"" << JsonEscape(options.sql_workload) << "\",\n";
      verification << "  \"client_id\": \"" << JsonEscape(client_id) << "\",\n";
      verification << "  \"setup\": {\"statements\": " << setup_done << ", \"ok\": true},\n";
      verification << "  \"replay\": {\"requested\": " << replay_requested << ", \"successes\": " << replay_successes
                   << ", \"attempts\": " << replay_attempts_total << ", \"items\": [";
      for (std::size_t i = 0; i < replay_items.size(); i++) {
        verification << (i == 0 ? "" : ", ") << replay_items[i];
      }
      verification << "]},\n";
      verification << "  \"verify\": {\"sql\": \"" << JsonEscape(options.sql_verify)
                   << "\", \"attempted\": " << (verify_attempted ? "true" : "false")
                   << ", \"success\": " << (verify_success ? "true" : "false") << ", \"attempts\": " << verify_attempts
                   << ", \"node\": " << verify_node << ", \"output\": \"" << JsonEscape(verify_output)
                   << "\", \"error\": \"" << JsonEscape(verify_error)
                   << "\", \"integer\": " << (verify_integer ? "true" : "false") << ", \"value\": ";
      if (verify_integer) {
        verification << verify_value;
      } else {
        verification << "null";
      }
      verification << "}\n";
      verification << "}\n";
      std::ofstream verification_out{out_dir / "verification.json", std::ios::out | std::ios::trunc};
      verification_out << verification.str();
      verification_out.close();
      if (!verification_out.good()) {
        std::fprintf(stderr, "chaos-client: cannot write verification.json\n");
        return 2;
      }
    }

    std::printf(
        "chaos-client: ops=%d ok=%d failed=%d unknown=%d retries=%lld ops_with_retries=%d writes_ok=%d reads_ok=%d "
        "elapsed_ms=%lld",
        total_ops, ok, failed, unknown, static_cast<long long>(retries), ops_with_retries, writes_ok, reads_ok,
        static_cast<long long>(elapsed_ms));
    if (sql_mode) {
      std::printf(" mode=sql workload=%s replay=%d/%d verify=%s", options.sql_workload.c_str(), replay_successes,
                  replay_requested, verify_attempted ? (verify_success ? "ok" : "failed") : "none");
    }
    if (orders_mode) {
      std::printf(" order_rows=%d reader_observations=%lld reader_ok=%lld", total_ops,
                  static_cast<long long>(ctx.reader_stats.observations), static_cast<long long>(ctx.reader_stats.ok));
    }
    std::printf("\n");
    std::fflush(stdout);
    return 0;
  } catch (const std::exception &error) {
    std::fprintf(stderr, "chaos-client: fatal: %s\n", error.what());
    return 2;
  }
}
