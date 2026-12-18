//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_server_membership.cpp
//
// Identification: src/replication/replica_server_membership.cpp
//
// M1: private membership wiring for ReplicaServer (friend ReplicaBuilder) and the
// inbound dispatch of the new admin RPCs (kMembershipStatus / kMembershipChange /
// kJoin). Existing RPC branches in ServeConnection are untouched.
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "replication/config.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/membership.h"
#include "replication/membership_messages.h"
#include "replication/raft_node.h"
#include "socket_internal.h"
#include "wire_codec_internal.h"

namespace bustub::replication {
using tcp_internal::ByteWriter;
using tcp_internal::DecodeJoinRequest;
using tcp_internal::DecodeMembershipChangeRequest;
using tcp_internal::EncodeJoinReply;
using tcp_internal::EncodeMembershipChangeReply;
using tcp_internal::EncodeMembershipStatusReply;
using tcp_internal::MsgType;
using tcp_internal::Socket;
using tcp_internal::WriteFrame;

void ReplicaServer::ConfigureMembership(const ReplicaConfig &config, DynamicTcpTransport *transport) {
  RaftNode::MembershipBootstrap bootstrap;
  bootstrap.advertise_host = config.advertise_host.empty() ? "127.0.0.1" : config.advertise_host;
  bootstrap.advertise_port = config.port;
  const bool join_mode = !config.join_endpoint.empty();
  if (!config.join_endpoint.empty()) {
    std::string host;
    int port = 0;
    if (ParseHostPort(config.join_endpoint, &host, &port)) {
      bootstrap.join_host = host;
      bootstrap.join_port = port;
    }
  }
  // M4：join 节点从空配置开始（只记 join seed，不消费 --peers 合成 bootstrap 成员）；
  // 它在 Join 被 leader 接受、收到首个配置之前不竞选、不计入任何 quorum/复制目标。
  for (std::size_t id = 0; !join_mode && id < config.peers.size(); ++id) {
    if (config.peers[id] <= 0) {
      continue;
    }
    MembershipMember member;
    member.id = static_cast<int>(id);
    member.role = MemberRole::kVoter;
    member.endpoint.host =
        (id < config.peer_hosts.size() && !config.peer_hosts[id].empty()) ? config.peer_hosts[id] : "127.0.0.1";
    member.endpoint.port = config.peers[id];
    if (static_cast<int>(id) == config.node_id) {
      // 自己对外公布的是 advertise_host（不是 bind 0.0.0.0）。
      member.endpoint.host = bootstrap.advertise_host;
      member.endpoint.port = config.port;
    }
    bootstrap.members.push_back(std::move(member));
  }
  if (bootstrap.members.empty() && !join_mode && config.port > 0) {
    // 无 --peers 且无 --join：成员模式下的单节点 voter 集群（等价旧默认单节点语义）。
    // M3：这是 provisional bootstrap（explicit_bootstrap=false）；磁盘已有配置链/快照
    // CONFIG 时以恢复结果为准，磁盘没有任何配置证据时恢复 FENCE 而不是静默错配置。
    bootstrap.explicit_bootstrap = false;
    MembershipMember self;
    self.id = config.node_id;
    self.role = MemberRole::kVoter;
    self.endpoint.host = bootstrap.advertise_host;
    self.endpoint.port = config.port;
    bootstrap.members.push_back(std::move(self));
  }
  bootstrap.explicit_bootstrap = !join_mode && !config.peers.empty();
  raft_node_.EnableMembership(bootstrap, transport);
}

auto ReplicaServer::ServeMembershipRpc(std::uintptr_t connection_value, unsigned char raw_type,
                                       const std::vector<char> &body) -> bool {
  const auto connection = static_cast<Socket>(connection_value);
  const auto type = static_cast<MsgType>(raw_type);
  if (type == MsgType::kMembershipStatusRequest) {
    const auto reply = raft_node_.HandleMembershipStatus();
    ByteWriter reply_body;
    EncodeMembershipStatusReply(reply, &reply_body);
    return WriteFrame(connection, MsgType::kMembershipStatusReply, reply_body);
  }
  if (type == MsgType::kMembershipChangeRequest) {
    MembershipChangeRequest request;
    if (!DecodeMembershipChangeRequest(body, &request)) {
      return false;
    }
    const auto reply = raft_node_.HandleMembershipChange(request);
    ByteWriter reply_body;
    EncodeMembershipChangeReply(reply, &reply_body);
    return WriteFrame(connection, MsgType::kMembershipChangeReply, reply_body);
  }
  if (type != MsgType::kJoinRequest) {
    return false;
  }
  JoinRequest request;
  if (!DecodeJoinRequest(body, &request)) {
    return false;
  }
  const auto reply = raft_node_.HandleJoin(request);
  ByteWriter reply_body;
  EncodeJoinReply(reply, &reply_body);
  return WriteFrame(connection, MsgType::kJoinReply, reply_body);
}

}  // namespace bustub::replication
