//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raftctl.cpp
//
// Identification: tools/raftctl/raftctl.cpp
//
// 运维/演练用的小客户端：不启动任何服务，只通过 Raft 端口问状态、发提案。
// 之所以单独做成一个工具：P4 的验收（SIGTERM 不丢已 ACK 写、滚动升级、
// 备份恢复演练）需要一个"外部观察者"，不能复用被测进程自己的日志。
//
// 用法：
//   raftctl --port P [--port P ...] --status
//   raftctl --port P [--port P ...] --leader
//   raftctl --port P [--port P ...] --propose k=v [--count N]
//   raftctl --port P [--port P ...] --wait-log N [--timeout-ms T]
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replication/tcp_client_transport.h"
#include "replication/tcp_transport.h"

namespace {

constexpr int kRoleLeader = static_cast<int>(bustub::replication::Role::LEADER);

void Usage() {
  std::printf(
      "usage: raftctl --port <P> [--port <P> ...] <command>\n"
      "  --status                 print one line per node (port role leader term log commit)\n"
      "  --leader                 print the leader's port (exit 1 when there is none)\n"
      "  --propose <payload>      send a proposal to the leader (--count N for a batch)\n"
      "  --query <key>            linearizable read on the leader (k=v / -k payload state)\n"
      "  --snapshot               take a snapshot on the leader (backup trigger)\n"
      "  --auth-token <s>         shared-secret RPC auth (must match replicationd)\n"
      "  --isolate <id>           drop this node's traffic with every other node (both directions)\n"
      "  --heal-all               clear all injected network faults on every node\n"
      "  --wait-log <N>           wait until every node has log >= N (--timeout-ms, default 10000)\n"
      "  --wait-leader            wait until some node reports LEADER\n");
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

/** 让节点 `node` 修改它发往 `peer` 方向的网络故障（演示用）。 */
auto SetFaults(bustub::replication::ClientTransport *transport, int node, int peer, bool partition,
               std::uint64_t *dropped)
    -> bool {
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

}  // namespace

auto main(int argc, char **argv) -> int {
  std::vector<int> ports;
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

  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    const auto next = [&]() -> const char * { return (i + 1 < argc) ? argv[++i] : nullptr; };
    if (arg == "--port") {
      const char *value = next();
      if (value == nullptr) {
        return 2;
      }
      ports.push_back(std::atoi(value));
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

  if (ports.empty()) {
    Usage();
    return 2;
  }
  bustub::replication::TcpTransport transport{ports};
  bustub::replication::TcpClientTransport client{&transport};
  if (!auth_token.empty()) {
    transport.SetAuthToken(auth_token);
  }
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);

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
          continue;  // 只动与隔离节点相关的方向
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
