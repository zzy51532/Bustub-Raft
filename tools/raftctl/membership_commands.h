//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_commands.h
//
// Identification: tools/raftctl/membership_commands.h
//
// `raftctl` membership 命令：--membership status、--add-learner、
// --promote、--remove 和 --replace。放在独立编译单元中，
// 以保持主 CLI 文件紧凑；仅由 tools/raftctl 共享。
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
