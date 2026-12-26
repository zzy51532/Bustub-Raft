//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// chaos_client.cpp
//
// Identification: tools/chaos-client/chaos_client.cpp
//
// Week-1/3 chaos workload client.  It reuses TcpTransport/TcpClientTransport
// (the real wire protocol) and drives one key "k" from concurrent writer and
// reader threads.  Two modes are supported:
//   * --mode kv (default):
//       write: Propose payload "k=c<writer>-<seq>" with a process-unique value;
//       read:  Query("k") (linearizable read on the leader).
//   * --mode sql (bustub-replica, real TCP):
//       register: write = UPDATE kv SET v='<value>' WHERE k=1,
//                 read  = SELECT v FROM kv WHERE k=1;
//       dedup (--sql-workload dedup): every op is
//                 INSERT INTO dedup VALUES (<request_id>, '<v>') where the
//                 unique request_id is also the primary key.  Retries reuse the
//                 same (client_id, request_id, sql), so a write that committed
//                 but timed out is deduplicated by the server instead of being
//                 applied twice.  --sql-replay N re-sends N already successful
//                 requests with their original request_id and --sql-verify runs
//                 a final SELECT (e.g. SELECT COUNT(*) FROM dedup).
//     The SQL register workload needs a fixed-width initial value because the
//     BusTub in-place UPDATE rejects tuple size changes ("Tuple size mismatch"):
//     generated values are "c<writer>-<seq>" padded with 'x' to the same length
//     as --initial (e.g. --initial init00000000).
//       orders (--sql-workload orders --order-plan FILE): FILE is a CSV with
//                 the exact header
//                 "event_id,order_id,order_kind,channel,amount" followed by
//                 one integer row per logical write event.  The plan must be
//                 non-empty, every row must contain exactly 5 integers and
//                 event_id values must be unique.  Plan row `i` is one
//                 logical INSERT handled by writer `i % writers`:
//                   INSERT INTO order_events VALUES
//                       (<event_id>, <order_id>, <order_kind>, <channel>, <amount>)
//                 with request_id = event_id and this process's client_id, so
//                 retry attempts (and --sql-replay) re-send the exact same
//                 (client_id, request_id, sql) and are deduplicated server-side
//                 instead of creating a second row.  --ops is ignored (the
//                 write count is the number of plan rows) and --initial is
//                 unused.  --sql-setup runs once before the writes and
//                 --sql-verify runs at the end as in the other SQL workloads.
//                 With --readers R > 0, R reader threads run concurrently with
//                 the writers and alternately issue the read-only queries
//                   SELECT COUNT(*) FROM order_events
//                   SELECT SUM(amount) FROM order_events
//                 through the leader read-index retry path.  After all writer
//                 threads have finished, every reader performs one final COUNT
//                 and one final SUM observation before exiting.  Reader
//                 observations are appended to reads.jsonl (one JSON object per
//                 observation, with reader, seq, kind, phase, status, attempts,
//                 node, port, term, read_index, start_ns, end_ns, client_id,
//                 request_id, sql, sql_output, value and error); a value is an
//                 integer only when the query succeeded and its output parsed
//                 as an integer (the SUM of an empty table is NULL -> null).
//                 Readers are never added to history.jsonl; summary.json keeps
//                 the existing write fields and adds order_plan_rows plus
//                 reader_observations / reader_ok / reader_failed /
//                 reader_unknown / reader_retries / reader_max_attempts /
//                 reader_final_count_ok / reader_final_sum_ok.
//   * --hosts h0,h1,... overrides the per-node host (default 127.0.0.1) so the
//     client can reach nodes running in network namespaces (--network netns).
//
// Every logical operation produces exactly one JSONL line (history.jsonl) with
// monotonic start/end timestamps, its final status, attempts and the node that
// answered.  Retries of one logical operation (leader discovery, explicit
// not_leader rejections, transport errors) only increase `attempts`; they never
// add a second history line.
//
// history.txt is the extended lincheck format (backward compatible):
//   W <value> <start_ms> <end_ms>                       (ok write)
//   W <value> <start_ms> <end_ms> failed|unknown        (failed/unknown write)
//   R <value> <start_ms> <end_ms>                       (ok read; "~" = empty)
// Reads with status failed/unknown have no observation value and are omitted
// from history.txt (they stay in history.jsonl for statistics).  failed writes
// are known not to have taken effect (explicit server rejections only);
// unknown writes may or may not have taken effect (a transport error/timeout
// happened on at least one attempt).  Under no faults all writes and reads are
// ok and history.txt is byte-for-byte the old four-column format.
//
// Failure handling per logical operation:
//   * not_leader (ProposeReply/QueryReply success=false), connection errors and
//     timeouts invalidate the cached leader, re-discover the leader and retry
//     until the per-operation deadline (--timeout-ms from the operation start).
//   * final status: "ok" on success; "unknown" if any attempt ended in a
//     transport error/timeout and no attempt succeeded (the write may have
//     committed); "failed" if every attempt was an explicit server rejection
//     (or no leader was ever reached).
//
// Usage:
//   chaos-client --ports P0,P1,P2 --writers W --readers R --ops N --out-dir DIR
//                [--seed S] [--timeout-ms T] [--initial VALUE]
//                [--op-delay-ms D] [--key k] [--hosts H0,H1,H2]
//                [--mode kv|sql] [--sql-workload register|dedup|orders]
//                [--order-plan FILE] [--sql-setup STMT]...
//                [--sql-verify SQL] [--sql-replay N]
//                [--sql-ingress-ports I0,I1,...]
//
// Exit code: 0 when every operation finished (unknown/failed included, see
// stats), 2 on argument/fatal I/O errors.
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
  std::string ops_raw;   // --ops as given on the command line (for deferred validation)
  bool ops_valid{true};  // --ops parses as an integer in [1, 10000000]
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
      // Validated after all arguments are parsed: --ops is ignored by the
      // orders workload, so an out-of-range value must not reject orders mode.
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
  int worker_index{0};          // writer index for writes, reader index for reads
  std::string value;            // candidate value ("c<writer>-<seq>") for writes
  std::string payload;          // "key=value" sent through Propose for writes
  std::string sql;              // SQL mode statement for this logical operation
  std::string client_id;        // SQL mode client id (fixed across retries)
  std::uint64_t request_id{0};  // SQL mode request id (fixed across retries)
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
  std::string value;  // read result
  int64_t start_ns{0};
  int64_t end_ns{0};
  bool ambiguous{false};
  std::string error;
  std::string sql_output;  // raw SqlReply.output in SQL mode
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
    line += " " + result.status;  // extended lincheck status column: failed | unknown
  }
  return line;
}

/** Writes are always part of history.txt (ok / failed / unknown); only ok reads are observations. */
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

/** One sweep of QueryStats over all nodes; returns a LEADER's node index or -1. */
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
 * Return the cached leader or discover one, polling until `deadline_ns`.
 * A single discovery sweep is serialized; waiters reuse the result.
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

/** Aggregate reader counters for --sql-workload orders (guarded by RunContext::reads_mu). */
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
  ClientTransport *sql_client{nullptr};  // optional second transport for --sql-ingress-ports (null => client)
  int node_count{0};
  std::vector<int> ports;
  std::vector<int> sql_ports;            // SQL endpoint per node for result/observation "port" (empty => ports)
  SharedState shared;
  std::string key;
  int timeout_ms{5000};
  int op_delay_ms{0};
  int64_t origin_ns{0};
  bool sql_mode{false};
  std::string client_id;       // base client id of this process
  std::string read_client_id;  // read-only SQL client id (register reads / orders readers)
  std::ofstream jsonl;
  std::ofstream history;
  std::ofstream reads_jsonl;  // orders mode: reader observations
  std::mutex out_mu;
  std::mutex reads_mu;
  std::vector<OpResult> results;
  ReaderStats reader_stats;
};

/** Field 0 of line 0 of a single-column SELECT output ("value\t\n" -> "value"). */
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

/** One row of an --order-plan CSV: one logical order_events INSERT event. */
struct OrderEventRow {
  int64_t event_id{0};
  int64_t order_id{0};
  int64_t order_kind{0};
  int64_t channel{0};
  int64_t amount{0};
};

constexpr const char *kOrderPlanHeader = "event_id,order_id,order_kind,channel,amount";
constexpr std::size_t kMaxOrderPlanRows = 10000000;  // same cap as --ops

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
 * Parse one CSV integer field: optional sign followed by decimal digits and
 * nothing else (after trimming surrounding spaces/tabs).  Values are inserted
 * into SQL in canonical decimal form via std::to_string(int64_t).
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
 * Load and validate an --order-plan CSV:
 *   header: event_id,order_id,order_kind,channel,amount   (exact, CRLF and UTF-8 BOM tolerated)
 *   rows:   exactly 5 integers each; blank lines are ignored; event_id is unique; >= 1 data row.
 * On failure returns false with a human-readable reason (including the 1-based line number).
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
        line.erase(0, 3);  // tolerate a UTF-8 BOM in front of the header
      }
      if (line != kOrderPlanHeader) {
        *error = "line " + std::to_string(line_no) + ": expected header " + kOrderPlanHeader;
        return false;
      }
      header_seen = true;
      continue;
    }
    if (TrimOrderPlanField(line).empty()) {
      continue;  // tolerate blank lines (including the trailing newline)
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

/** SQL for one plan row: five numeric values, no extra columns. */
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
 * Issue one SQL RPC through the cached/rediscovered leader until success, an explicit
 * deterministic server rejection (e.g. node fenced), or the deadline.  not_leader /
 * not_ready replies are retried and their leader hint is followed.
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
        // Explicit, deterministic server-side rejection: retrying cannot help.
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

/** One read-only aggregate observation made by an orders-mode reader thread. */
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

/** reads.jsonl line; 64-bit integers (value, request_id, timestamps) are printed in full. */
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

/** Append one observation to reads.jsonl and update the reader summary counters. */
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
 * Execute one read-only aggregate query through the existing retrying SQL RPC
 * path (leader read index, fresh stable request id for this logical read).
 * A read is "ok" only when the server replied success; "unknown" means at
 * least one attempt ended in a transport error/timeout without success, and
 * "failed" means every attempt was an explicit server rejection (or no leader
 * was reached).  `value` is set only for ok outputs that parse as an integer.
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
 * Orders-mode reader loop.  While any writer is still running it alternates
 * COUNT(*) / SUM(amount) live observations; once writers_done is set (after
 * every writer thread was joined) it always issues one final COUNT(*) followed
 * by one final SUM(amount), so the last observations of every reader include
 * all completed writes.  Each read is bounded by --timeout-ms inside
 * ExecuteSqlRetrying, so a reader exits even when writers failed or timed out.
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

/** SQL register value: generated value padded with 'x' to the fixed width of --initial. */
auto SqlRegisterValue(int writer, int seq, const std::string &initial) -> std::string {
  std::string value = GeneratedValue(writer, seq);
  if (value.size() < initial.size()) {
    value.append(initial.size() - value.size(), 'x');
  }
  return value;
}

/** True when `initial` has the exact form "c<writer>-<seq>" for a writer we use. */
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

    // --sql-workload orders: load and validate the event plan before touching
    // any output file or replica.  The plan rows are the logical writes, so
    // --ops is ignored and total_ops is the plan length.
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

    // Refuse an --initial value that collides with one of our generated write
    // values: lincheck's value-based reasoning would be ambiguous otherwise.
    // The orders workload never generates values, so --initial is unused there.
    if (!orders_mode && !options.initial.empty() &&
        CollidesWithGenerated(options.initial, std::max(options.writers, 1))) {
      std::fprintf(stderr, "chaos-client: --initial must differ from generated values like %s\n",
                   options.initial.c_str());
      return 2;
    }
    if (register_mode) {
      // BusTub's in-place UPDATE rejects tuple size changes, so every generated
      // register value must have exactly the same width as --initial.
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

    // Decide the write/read kind of every logical slot.  With both roles
    // present the mix is ceil(N/2) writes + floor(N/2) reads, shuffled by seed.
    // The orders workload has no per-slot kinds: every plan row is one INSERT
    // and its aggregate reads are issued by dedicated reader threads.
    std::vector<int> kinds;
    if (!orders_mode) {
      kinds.assign(static_cast<std::size_t>(total_ops), 0);
      if (dedup_mode) {
        std::fill(kinds.begin(), kinds.end(), 1);  // every op is an INSERT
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
      // orders: plan row `op_id` is one logical INSERT handled by writer
      // `op_id % writers`.  request_id = event_id and client_id is fixed for
      // the whole process, so every retry (and --sql-replay) re-sends the
      // identical (client_id, request_id, sql) triple and the server dedups it
      // instead of inserting a second row.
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
            // The unique logical request id doubles as the primary key of `dedup`.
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

    // Optional SQL ingress endpoint: only constructed when --sql-ingress-ports is
    // given, so the default path keeps a single transport exactly as before.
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
      // Always present for orders mode (empty when --readers 0).
      ctx.reads_jsonl.open(out_dir / "reads.jsonl", std::ios::out | std::ios::trunc);
      if (!ctx.reads_jsonl.is_open()) {
        std::fprintf(stderr, "chaos-client: cannot open reads.jsonl in %s\n", options.out_dir.c_str());
        return 2;
      }
    }

    // SQL setup statements run once through the normal retrying SQL RPC path
    // before any workload thread starts.  They use a dedicated client id so the
    // workload's request_id sequence stays contiguous from 1.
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
    // Orders mode: readers run concurrently with the writers and stop once
    // `writers_done` is set (after every writer thread has been joined).  They
    // are spawned first so even a very short write plan gets live observations.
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

    // SQL post-workload checks: replay successful writes with their original
    // (client_id, request_id, sql) to exercise server-side dedup, then run the
    // optional verification query (e.g. SELECT COUNT(*) FROM dedup).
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

    // Rewrite both outputs deterministically in op_id order (the incremental
    // files above exist for live observers such as scripts/chaos/run_chaos.py).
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
      // The existing write fields above describe the plan INSERTs
      // (history.jsonl); the reader_* fields below describe reads.jsonl.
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
