//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raftctl.cpp
//
// Identification: tools/raftctl/raftctl.cpp
//
// 运维/演练用的小客户端：不启动任何服务，只通过 Raft 端口问状态、发提案、查成员。
// 旧 --port 模式（静态 TcpTransport）逐字保留；M1 新增 --endpoint host:port 模式、
// --membership 状态查询、--add-learner / --wait-change；M2 新增 --promote（joint
// consensus 两阶段提升，支持逗号分隔的多个 learner）。
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "membership_commands.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/membership.h"
#include "replication/membership_messages.h"
#include "replication/tcp_client_transport.h"
#include "replication/tcp_transport.h"

namespace {

constexpr int kRoleLeader = static_cast<int>(bustub::replication::Role::LEADER);
using bustub::raftctl::Endpoint;
using bustub::raftctl::EndpointLabel;
using bustub::raftctl::FindLeaderEndpoint;

struct EndpointTarget {
  Endpoint endpoint;
  bustub::replication::ReplicaStats stats;
  bool reachable{false};
};

void Usage() {
  std::printf(
      "usage: raftctl --port <P> [--port <P> ...] <command>\n"
      "       raftctl --endpoint <host:port> [--endpoint <host:port> ...] <command>\n"
      "  --status                 print one line per node (port role leader term log commit)\n"
      "  --leader                 print the leader's port / endpoint (exit 1 when there is none)\n"
      "  --propose <payload>      send a proposal to the leader (--count N for a batch)\n"
      "  --query <key>            linearizable read on the leader (k=v / -k payload state)\n"
      "  --snapshot               take a snapshot on the leader (backup trigger)\n"
      "  --auth-token <s>         shared-secret RPC auth (must match replicationd)\n"
      "  --isolate <id>           drop this node's traffic with every other node (both directions; --port mode)\n"
      "  --heal-all               clear all injected network faults on every node (--port mode)\n"
      "  --wait-log <N>           wait until every node has log >= N (--timeout-ms, default 10000)\n"
      "  --wait-leader            wait until some node reports LEADER\n"
      "  --membership             print latest/committed/applied membership config, phase, pending, capability,\n"
      "                           retired/joiner flags and per-peer match/lag\n"
      "  --json                   with --membership: print one JSON object per endpoint (JSON Lines)\n"
      "  --add-learner <id>       leader admin RPC: add learner <id> (requires --learner-endpoint)\n"
      "  --learner-endpoint <host:port>  advertised endpoint of the new learner\n"
      "  --promote <id[,id...]>   leader admin RPC: promote learner(s) via joint consensus (one change)\n"
      "  --remove <id[,id...]>    leader admin RPC: remove learner(s) or voter(s) (voters via joint consensus)\n"
      "  --replace <old>=<new>[,...]  leader admin RPC: replace voter(s) with caught-up learner(s) (one joint)\n"
      "  --wait-change            wait until the configuration change is committed everywhere reachable\n"
      "  --timeout-ms <T>         timeout for --wait-* / add-learner / promote / remove / replace (default 10000)\n");
}

struct Target {
  int port{0};
  bustub::replication::ReplicaStats stats;
  bool reachable{false};
};

auto QueryAll(bustub::replication::ClientTransport *transport, const std::vector<int> &ports) -> std::vector<Target> {
  std::vector<Target> targets;
  for (std::size_t i = 0; i < ports.size(); i++) {
    Target target;
    target.port = ports[i];
    target.reachable = transport->QueryStats(static_cast<int>(i), &target.stats);
    targets.push_back(target);
  }
  return targets;
}

auto FindLeader(const std::vector<Target> &targets) -> int {
  for (const auto &target : targets) {
    if (target.reachable && target.stats.role == kRoleLeader) {
      return target.port;
    }
  }
  return -1;
}

auto SetFaults(bustub::replication::ClientTransport *transport, int node, int peer, bool partition,
               std::uint64_t *dropped) -> bool {
  bustub::replication::PeerFaultsRequest request;
  request.peer = peer;
  request.partition = partition;
  bustub::replication::PeerFaultsReply reply;
  if (!transport->SetPeerFaults(node, request, &reply) || !reply.success) {
    return false;
  }
  if (dropped != nullptr) {
    *dropped = reply.dropped;
  }
  return true;
}

auto QueryAllEndpoints(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints)
    -> std::vector<EndpointTarget> {
  std::vector<EndpointTarget> targets;
  for (const auto &endpoint : endpoints) {
    EndpointTarget target;
    target.endpoint = endpoint;
    target.reachable = rpc->QueryStatsAt(endpoint.host, endpoint.port, &target.stats);
    targets.push_back(target);
  }
  return targets;
}

auto FindLeaderIndex(const std::vector<EndpointTarget> &targets) -> int {
  for (std::size_t i = 0; i < targets.size(); i++) {
    if (targets[i].reachable && targets[i].stats.role == kRoleLeader) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

auto RunEndpointMode(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints, bool status,
                     bool leader_only, bool wait_leader, int wait_log, bool has_propose,
                     const std::string &propose_payload, int count, bool take_snapshot, bool has_query,
                     const std::string &query_key, const std::chrono::steady_clock::time_point &deadline) -> int {
  if (wait_leader || wait_log >= 0) {
    while (std::chrono::steady_clock::now() < deadline) {
      const auto targets = QueryAllEndpoints(rpc, endpoints);
      const int leader_index = FindLeaderIndex(targets);
      if (wait_leader && leader_index >= 0) {
        std::printf("%s\n", EndpointLabel(endpoints[static_cast<std::size_t>(leader_index)]).c_str());
        return 0;
      }
      if (wait_log >= 0) {
        bool all_ready = leader_index >= 0;
        for (const auto &target : targets) {
          if (!target.reachable || target.stats.log_size < wait_log) {
            all_ready = false;
          }
        }
        if (all_ready) {
          std::printf("ok log>=%d\n", wait_log);
          return 0;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::fprintf(stderr, "raftctl: timed out\n");
    return 1;
  }
  if (has_propose) {
    Endpoint leader;
    if (!FindLeaderEndpoint(rpc, endpoints, deadline, &leader)) {
      std::fprintf(stderr, "raftctl: no leader\n");
      return 1;
    }
    for (int i = 0; i < count; i++) {
      bustub::replication::ProposeReply reply;
      const auto payload = propose_payload + (count > 1 ? "-" + std::to_string(i + 1) : "");
      if (!rpc->ProposeAt(leader.host, leader.port, payload, i + 1, &reply) || !reply.success) {
        std::fprintf(stderr, "raftctl: propose %d failed (term=%d leader=%d)\n", i + 1, reply.term, reply.leader_id);
        return 1;
      }
      std::printf("committed index=%d\n", reply.index);
    }
    return 0;
  }
  if (take_snapshot) {
    Endpoint leader;
    if (!FindLeaderEndpoint(rpc, endpoints, deadline, &leader)) {
      std::fprintf(stderr, "raftctl: snapshot failed: no leader\n");
      return 1;
    }
    bustub::replication::TakeSnapshotReply reply;
    if (!rpc->TakeSnapshotAt(leader.host, leader.port, &reply) || !reply.success) {
      std::fprintf(stderr, "raftctl: snapshot failed (term=%d index=%d)\n", reply.term, reply.index);
      return 1;
    }
    std::printf("snapshot index=%d bytes=%llu\n", reply.index, static_cast<unsigned long long>(reply.bytes));
    return 0;
  }
  if (has_query) {
    Endpoint leader;
    if (!FindLeaderEndpoint(rpc, endpoints, deadline, &leader)) {
      std::fprintf(stderr, "raftctl: no leader\n");
      return 1;
    }
    bustub::replication::QueryRequest request;
    request.key = query_key;
    bustub::replication::QueryReply reply;
    if (!rpc->QueryAt(leader.host, leader.port, request, &reply) || !reply.success) {
      std::fprintf(stderr, "raftctl: query failed (term=%d leader=%d)\n", reply.term, reply.leader_id);
      return 1;
    }
    std::printf("query key=%s found=%d value=%s\n", query_key.c_str(), reply.found ? 1 : 0, reply.value.c_str());
    return 0;
  }
  const auto targets = QueryAllEndpoints(rpc, endpoints);
  if (leader_only) {
    const int leader_index = FindLeaderIndex(targets);
    if (leader_index < 0) {
      std::fprintf(stderr, "raftctl: no leader\n");
      return 1;
    }
    std::printf("%s\n", EndpointLabel(targets[static_cast<std::size_t>(leader_index)].endpoint).c_str());
    return 0;
  }
  if (status) {
    for (const auto &target : targets) {
      if (!target.reachable) {
        std::printf("%s unreachable\n", EndpointLabel(target.endpoint).c_str());
        continue;
      }
      std::printf("%s role=%d leader=%d term=%d log=%d commit=%d\n", EndpointLabel(target.endpoint).c_str(),
                  target.stats.role, target.stats.leader_id, target.stats.term, target.stats.log_size,
                  target.stats.commit_index);
    }
    return 0;
  }
  return -1;
}

}  // namespace

auto ParseIdList(const std::string &text, const std::string &flag, std::vector<int> *ids) -> bool {
  std::size_t start = 0;
  while (true) {
    const std::size_t comma = text.find(',', start);
    const std::string token = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    if (token.empty()) {
      std::fprintf(stderr, "raftctl: %s requires a comma-separated list of replica ids\n", flag.c_str());
      return false;
    }
    for (const char c : token) {
      if (c < '0' || c > '9') {
        std::fprintf(stderr, "raftctl: invalid replica id in %s: %s\n", flag.c_str(), token.c_str());
        return false;
      }
    }
    ids->push_back(std::atoi(token.c_str()));
    if (comma == std::string::npos) {
      return true;
    }
    start = comma + 1;
  }
}

auto ParseReplacePairs(const std::string &text, std::vector<int> *old_ids, std::vector<int> *new_ids) -> bool {
  std::size_t start = 0;
  while (true) {
    const std::size_t comma = text.find(',', start);
    const std::string token = text.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    const std::size_t eq = token.find('=');
    if (token.empty() || eq == std::string::npos || eq == 0 || eq + 1 >= token.size() ||
        token.find('=', eq + 1) != std::string::npos) {
      std::fprintf(stderr, "raftctl: --replace requires <old>=<new> pairs separated by commas\n");
      return false;
    }
    std::vector<int> old_one;
    std::vector<int> new_one;
    if (!ParseIdList(token.substr(0, eq), "--replace", &old_one) ||
        !ParseIdList(token.substr(eq + 1), "--replace", &new_one)) {
      return false;
    }
    old_ids->push_back(old_one[0]);
    new_ids->push_back(new_one[0]);
    if (comma == std::string::npos) {
      return true;
    }
    start = comma + 1;
  }
}

auto main(int argc, char **argv) -> int {
  std::vector<int> ports;
  std::vector<Endpoint> endpoints;
  std::string propose_payload;
  bool has_propose = false;
  std::string query_key;
  bool has_query = false;
  bool take_snapshot = false;
  std::string auth_token;
  bool status = false;
  bool leader_only = false;
  bool wait_leader = false;
  int count = 1;
  int wait_log = -1;
  int timeout_ms = 10000;
  int isolate_node = -1;
  bool heal = false;
  bool membership = false;
  bool json_output = false;
  int add_learner = -1;
  bool has_promote = false;
  std::vector<int> promote_ids;
  bool has_remove = false;
  std::vector<int> remove_ids;
  bool has_replace = false;
  std::vector<int> replace_old_ids;
  std::vector<int> replace_new_ids;
  std::string learner_endpoint_text;
  bool wait_change = false;

  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    const auto next = [&]() -> const char * { return (i + 1 < argc) ? argv[++i] : nullptr; };
    if (arg == "--port") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      ports.push_back(std::atoi(value));
    } else if (arg == "--endpoint") {
      const char *value = next();
      Endpoint endpoint;
      if (value == nullptr || !bustub::replication::ParseHostPort(value, &endpoint.host, &endpoint.port)) {
        std::fprintf(stderr, "raftctl: --endpoint requires host:port\n");
        return 2;
      }
      endpoints.push_back(endpoint);
    } else if (arg == "--membership") {
      membership = true;
    } else if (arg == "--json") {
      json_output = true;
    } else if (arg == "--add-learner") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      add_learner = std::atoi(value);
    } else if (arg == "--promote") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      has_promote = true;
      if (!ParseIdList(value, "--promote", &promote_ids)) {
        return 2;
      }
    } else if (arg == "--remove") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      has_remove = true;
      if (!ParseIdList(value, "--remove", &remove_ids)) {
        return 2;
      }
    } else if (arg == "--replace") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      has_replace = true;
      if (!ParseReplacePairs(value, &replace_old_ids, &replace_new_ids)) {
        return 2;
      }
    } else if (arg == "--learner-endpoint") {
      const char *value = next();
      learner_endpoint_text = value == nullptr ? "" : value;
    } else if (arg == "--wait-change") {
      wait_change = true;
    } else if (arg == "--propose") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      propose_payload = value;
      has_propose = true;
    } else if (arg == "--count") {
      const char *value = next();
      count = value == nullptr ? 1 : std::atoi(value);
    } else if (arg == "--query") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      query_key = value;
      has_query = true;
    } else if (arg == "--snapshot") {
      take_snapshot = true;
    } else if (arg == "--auth-token") {
      const char *value = next();
      auth_token = value == nullptr ? "" : value;
    } else if (arg == "--isolate") {
      const char *value = next();
      isolate_node = value == nullptr ? -1 : std::atoi(value);
    } else if (arg == "--heal-all") {
      heal = true;
    } else if (arg == "--status") {
      status = true;
    } else if (arg == "--leader") {
      leader_only = true;
    } else if (arg == "--wait-leader") {
      wait_leader = true;
    } else if (arg == "--wait-log") {
      const char *value = next();
      wait_log = value == nullptr ? -1 : std::atoi(value);
    } else if (arg == "--timeout-ms") {
      const char *value = next();
      timeout_ms = value == nullptr ? 10000 : std::atoi(value);
    } else if (arg == "--help" || arg == "-h") {
      Usage();
      return 0;
    } else {
      std::fprintf(stderr, "raftctl: unknown argument: %s\n", arg.c_str());
      Usage();
      return 2;
    }
  }

  if (endpoints.empty()) {
    for (const int port : ports) {
      endpoints.push_back(Endpoint{"127.0.0.1", port});
    }
  }
  if (endpoints.empty()) {
    Usage();
    return 2;
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

  // ── M1/M2/M3：成员查询 / add-learner / promote / remove / replace ───────────
  const bool has_membership_command = membership || add_learner >= 0 || has_promote || has_remove || has_replace;
  if (has_membership_command) {
    const int command_count = (membership ? 1 : 0) + (add_learner >= 0 ? 1 : 0) + (has_promote ? 1 : 0) +
                              (has_remove ? 1 : 0) + (has_replace ? 1 : 0);
    if (command_count > 1) {
      std::fprintf(stderr,
                   "raftctl: use exactly one of --membership / --add-learner / --promote / --remove / --replace\n");
      return 2;
    }
    bustub::replication::DynamicTcpTransport rpc{0};
    if (!auth_token.empty()) {
      rpc.SetAuthToken(auth_token);
    }
    if (membership) {
      return RunMembershipQuery(&rpc, endpoints, json_output);
    }
    if (has_promote) {
      if (promote_ids.empty()) {
        std::fprintf(stderr, "raftctl: --promote requires at least one replica id\n");
        return 2;
      }
      return RunPromote(&rpc, endpoints, promote_ids, wait_change, deadline);
    }
    if (has_remove) {
      if (remove_ids.empty()) {
        std::fprintf(stderr, "raftctl: --remove requires at least one replica id\n");
        return 2;
      }
      return RunRemove(&rpc, endpoints, remove_ids, wait_change, deadline);
    }
    if (has_replace) {
      if (replace_old_ids.empty() || replace_old_ids.size() != replace_new_ids.size()) {
        std::fprintf(stderr, "raftctl: --replace requires <old>=<new> pairs\n");
        return 2;
      }
      return RunReplace(&rpc, endpoints, replace_old_ids, replace_new_ids, wait_change, deadline);
    }
    std::string learner_host;
    int learner_port = 0;
    if (!bustub::replication::ParseHostPort(learner_endpoint_text, &learner_host, &learner_port)) {
      std::fprintf(stderr, "raftctl: --add-learner requires --learner-endpoint host:port\n");
      return 2;
    }
    return RunAddLearner(&rpc, endpoints, add_learner, learner_host, learner_port, wait_change, deadline);
  }

  // ── M1：--endpoint 模式的既有命令 ───────────────────────────────────────────
  bool endpoint_mode = false;
  for (int i = 1; i < argc; i++) {
    if (std::string{argv[i]} == "--endpoint") {
      endpoint_mode = true;
      break;
    }
  }
  if (endpoint_mode) {
    bustub::replication::DynamicTcpTransport rpc{0};
    if (!auth_token.empty()) {
      rpc.SetAuthToken(auth_token);
    }
    const int rc = RunEndpointMode(&rpc, endpoints, status, leader_only, wait_leader, wait_log, has_propose,
                                   propose_payload, count, take_snapshot, has_query, query_key, deadline);
    if (rc >= 0) {
      return rc;
    }
    Usage();
    return 2;
  }

  // ── 旧 --port 模式（逐字保留原实现）──────────────────────────────────────────
  if (ports.empty()) {
    Usage();
    return 2;
  }
  bustub::replication::TcpTransport transport{ports};
  bustub::replication::TcpClientTransport client{&transport};
  if (!auth_token.empty()) {
    transport.SetAuthToken(auth_token);
  }

  if (isolate_node >= 0 || heal) {
    if (ports.size() < 2) {
      std::fprintf(stderr, "raftctl: --isolate/--heal-all need at least 2 nodes\n");
      return 2;
    }
    if (!heal && (isolate_node < 0 || isolate_node >= static_cast<int>(ports.size()))) {
      std::fprintf(stderr, "raftctl: invalid node id for --isolate: %d\n", isolate_node);
      return 2;
    }
    int ok = 0;
    int fail = 0;
    std::uint64_t dropped = 0;
    for (int node = 0; node < static_cast<int>(ports.size()); node++) {
      for (int peer = 0; peer < static_cast<int>(ports.size()); peer++) {
        if (peer == node) {
          continue;
        }
        bool do_partition = false;
        if (heal) {
          do_partition = false;
        } else if (node == isolate_node || peer == isolate_node) {
          do_partition = true;
        } else {
          continue;
        }
        std::uint64_t node_dropped = 0;
        if (SetFaults(&client, node, peer, do_partition, &node_dropped)) {
          ok++;
          dropped = std::max(dropped, node_dropped);
        } else {
          fail++;
        }
      }
    }
    if (heal) {
      std::printf("healed: %d rpc ok, %d failed, dropped_total=%llu\n", ok, fail,
                  static_cast<unsigned long long>(dropped));
    } else {
      std::printf("isolated node%d: %d rpc ok, %d failed, dropped_total=%llu\n", isolate_node, ok, fail,
                  static_cast<unsigned long long>(dropped));
    }
    return fail == 0 ? 0 : 1;
  }

  if (wait_leader || wait_log >= 0) {
    while (std::chrono::steady_clock::now() < deadline) {
      const auto targets = QueryAll(&client, ports);
      const int leader = FindLeader(targets);
      if (wait_leader && leader >= 0) {
        std::printf("%d\n", leader);
        return 0;
      }
      if (wait_log >= 0) {
        bool all_ready = leader >= 0;
        for (const auto &target : targets) {
          if (!target.reachable || target.stats.log_size < wait_log) {
            all_ready = false;
          }
        }
        if (all_ready) {
          std::printf("ok log>=%d\n", wait_log);
          return 0;
        }
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    std::fprintf(stderr, "raftctl: timed out after %d ms\n", timeout_ms);
    return 1;
  }

  if (has_propose) {
    const auto targets = QueryAll(&client, ports);
    const int leader_port = FindLeader(targets);
    if (leader_port < 0) {
      std::fprintf(stderr, "raftctl: no leader\n");
      return 1;
    }
    std::size_t leader_index = 0;
    for (std::size_t i = 0; i < ports.size(); i++) {
      if (ports[i] == leader_port) {
        leader_index = i;
      }
    }
    for (int i = 0; i < count; i++) {
      bustub::replication::ProposeReply reply;
      const auto payload = propose_payload + (count > 1 ? "-" + std::to_string(i + 1) : "");
      if (!client.Propose(static_cast<int>(leader_index), payload, i + 1, &reply) || !reply.success) {
        std::fprintf(stderr, "raftctl: propose %d failed (term=%d leader=%d)\n", i + 1, reply.term, reply.leader_id);
        return 1;
      }
      std::printf("committed index=%d\n", reply.index);
    }
    return 0;
  }

  if (take_snapshot) {
    const auto targets = QueryAll(&client, ports);
    int target_port = FindLeader(targets);
    int target_index = -1;
    for (std::size_t i = 0; i < targets.size(); i++) {
      if (targets[i].port == target_port) {
        target_index = static_cast<int>(i);
      }
    }
    if (target_index < 0) {
      for (std::size_t i = 0; i < targets.size(); i++) {
        if (targets[i].reachable) {
          target_index = static_cast<int>(i);
          break;
        }
      }
    }
    if (target_index < 0) {
      std::fprintf(stderr, "raftctl: snapshot failed: no reachable node\n");
      return 1;
    }
    bustub::replication::TakeSnapshotReply reply;
    if (!client.TakeSnapshot(target_index, &reply) || !reply.success) {
      std::fprintf(stderr, "raftctl: snapshot failed (term=%d index=%d)\n", reply.term, reply.index);
      return 1;
    }
    std::printf("snapshot index=%d bytes=%llu\n", reply.index, static_cast<unsigned long long>(reply.bytes));
    return 0;
  }

  if (has_query) {
    const auto targets = QueryAll(&client, ports);
    const int leader_port = FindLeader(targets);
    if (leader_port < 0) {
      std::fprintf(stderr, "raftctl: no leader\n");
      return 1;
    }
    std::size_t leader_index = 0;
    for (std::size_t i = 0; i < ports.size(); i++) {
      if (ports[i] == leader_port) {
        leader_index = i;
      }
    }
    bustub::replication::QueryRequest request;
    request.key = query_key;
    bustub::replication::QueryReply reply;
    if (!client.Query(static_cast<int>(leader_index), request, &reply) || !reply.success) {
      std::fprintf(stderr, "raftctl: query failed (term=%d leader=%d)\n", reply.term, reply.leader_id);
      return 1;
    }
    std::printf("query key=%s found=%d value=%s\n", query_key.c_str(), reply.found ? 1 : 0, reply.value.c_str());
    return 0;
  }

  const auto targets = QueryAll(&client, ports);
  if (leader_only) {
    const int leader = FindLeader(targets);
    if (leader < 0) {
      std::fprintf(stderr, "raftctl: no leader\n");
      return 1;
    }
    std::printf("%d\n", leader);
    return 0;
  }
  if (status) {
    for (const auto &target : targets) {
      if (!target.reachable) {
        std::printf("%d unreachable\n", target.port);
        continue;
      }
      std::printf("%d role=%d leader=%d term=%d log=%d commit=%d\n", target.port, target.stats.role,
                  target.stats.leader_id, target.stats.term, target.stats.log_size, target.stats.commit_index);
    }
    return 0;
  }
  Usage();
  return 2;
}
