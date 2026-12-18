//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_commands.h
//
// Identification: tools/raftctl/membership_commands.h
//
// M1/M2/M3 `raftctl` membership commands: --membership status, --add-learner,
// --promote, --remove and --replace. Kept in their own translation unit so the
// main CLI file stays compact; shared only by tools/raftctl.
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>  // NOLINT
#include <string>
#include <vector>

#include "replication/dynamic_tcp_transport.h"

namespace bustub::raftctl {

struct Endpoint {
  std::string host;
  int port{0};
};

auto EndpointLabel(const Endpoint &endpoint) -> std::string;

auto FindLeaderEndpoint(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                        const std::chrono::steady_clock::time_point &deadline, Endpoint *leader) -> bool;

auto RunMembershipQuery(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                        bool json = false) -> int;

auto RunAddLearner(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                   int learner_id, const std::string &learner_host, int learner_port, bool wait_change,
                   const std::chrono::steady_clock::time_point &deadline) -> int;

auto RunPromote(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                const std::vector<int> &promote_ids, bool wait_change,
                const std::chrono::steady_clock::time_point &deadline) -> int;

auto RunRemove(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
               const std::vector<int> &remove_ids, bool wait_change,
               const std::chrono::steady_clock::time_point &deadline) -> int;

auto RunReplace(bustub::replication::DynamicTcpTransport *rpc, const std::vector<Endpoint> &endpoints,
                const std::vector<int> &old_ids, const std::vector<int> &new_ids, bool wait_change,
                const std::chrono::steady_clock::time_point &deadline) -> int;

}  // namespace bustub::raftctl
