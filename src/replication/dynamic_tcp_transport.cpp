//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// dynamic_tcp_transport.cpp
//
// Identification: src/replication/dynamic_tcp_transport.cpp
//
// M1 dynamic outbound transport keyed by ReplicaId (see dynamic_tcp_transport.h).
//===----------------------------------------------------------------------===//

#include "replication/dynamic_tcp_transport.h"

#include <algorithm>
#include <atomic>  // NOLINT
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "replication/log.h"
#include "socket_internal.h"
#include "wire_codec_internal.h"

namespace bustub::replication {
using tcp_internal::ByteWriter;
using tcp_internal::CloseSocket;
using tcp_internal::ConnectSocket;
using tcp_internal::DecodeAppendReply;
using tcp_internal::DecodeAuth;
using tcp_internal::DecodeJoinReply;
using tcp_internal::DecodeMembershipChangeReply;
using tcp_internal::DecodeMembershipStatusReply;
using tcp_internal::DecodeProposeReply;
using tcp_internal::DecodeQueryReply;
using tcp_internal::DecodeReplicaStats;
using tcp_internal::DecodeRequestVoteReply;
using tcp_internal::DecodeSnapshotChunkReply;
using tcp_internal::DecodeSnapshotReply;
using tcp_internal::DecodeTakeSnapshotReply;
using tcp_internal::EncodeAppendRequest;
using tcp_internal::EncodeAuth;
using tcp_internal::EncodeJoinRequest;
using tcp_internal::EncodeMembershipChangeRequest;
using tcp_internal::EncodePropose;
using tcp_internal::EncodeQuery;
using tcp_internal::EncodeRequestVote;
using tcp_internal::EncodeSnapshotChunk;
using tcp_internal::EncodeSnapshotRequest;
using tcp_internal::EnsureWinsock;
using tcp_internal::kConnectTimeoutMs;
using tcp_internal::kInvalidSocket;
using tcp_internal::kSocketTimeoutMs;
using tcp_internal::MsgType;
using tcp_internal::ReadFrame;
using tcp_internal::SetSocketTimeouts;
using tcp_internal::Socket;
using tcp_internal::WriteFrame;

namespace {

constexpr int kAdminTimeoutMs = 15000;

auto ResolveAndConnect(const std::string &host, int port) -> Socket {
  const auto port16 = static_cast<uint16_t>(port);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port16);
  if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1) {
    return ConnectSocket(address, kConnectTimeoutMs);
  }
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *result = nullptr;
  if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr) {
    return kInvalidSocket;
  }
  auto *resolved = reinterpret_cast<sockaddr_in *>(result->ai_addr);
  resolved->sin_port = htons(port16);
  Socket connection = ConnectSocket(*resolved, kConnectTimeoutMs);
  freeaddrinfo(result);
  return connection;
}

auto SendAuth(Socket socket, const std::string &token) -> bool {
  ByteWriter body;
  EncodeAuth(token, &body);
  return WriteFrame(socket, MsgType::kAuth, body);
}

}  // namespace

struct DynamicTcpTransport::Impl {
  struct Slot {
    ~Slot() { CloseSocketLocked(); }
    void CloseSocketLocked() {
      if (socket != kInvalidSocket) {
        CloseSocket(socket);
        socket = kInvalidSocket;
      }
    }

    std::mutex latch;
    std::string host;
    int port{0};
    Socket socket{kInvalidSocket};
    NetworkFaults faults;
    std::uint64_t fault_counter{0};
  };

  explicit Impl(int self) : self_id(self) {}

  auto ShouldDropLocked(Slot *slot) -> bool {
    const auto faults = slot->faults;
    if (faults.partition) {
      dropped++;
      return true;
    }
    if (faults.drop_every_nth > 0) {
      slot->fault_counter++;
      if (slot->fault_counter % static_cast<std::uint64_t>(faults.drop_every_nth) == 0) {
        dropped++;
        return true;
      }
    }
    if (faults.delay_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(faults.delay_ms));
    }
    return false;
  }

  auto PeerRpc(int peer, MsgType request_type, const ByteWriter &body, MsgType reply_type,
               std::vector<char> *reply_body) -> bool {
    std::shared_ptr<Slot> slot;
    {
      std::scoped_lock lock(registry_latch);
      const auto it = slots.find(peer);
      if (it == slots.end()) {
        return false;
      }
      slot = it->second;
    }
    std::scoped_lock slot_lock(slot->latch);
    if (ShouldDropLocked(slot.get())) {
      return false;
    }
    if (slot->socket == kInvalidSocket) {
      const Socket connection = ResolveAndConnect(slot->host, slot->port);
      if (connection == kInvalidSocket) {
        return false;
      }
      SetSocketTimeouts(connection, kSocketTimeoutMs, kSocketTimeoutMs);
      if (!auth_token.empty() && !SendAuth(connection, auth_token)) {
        CloseSocket(connection);
        return false;
      }
      slot->socket = connection;
    }
    MsgType type{};
    const bool ok = WriteFrame(slot->socket, request_type, body) && ReadFrame(slot->socket, &type, reply_body) &&
                    type == reply_type;
    if (!ok) {
      slot->CloseSocketLocked();
    }
    return ok;
  }

  auto OneShotRpc(const std::string &host, int port, MsgType request_type, const ByteWriter &body, MsgType reply_type,
                  std::vector<char> *reply_body, int timeout_ms) -> bool {
    const Socket connection = ResolveAndConnect(host, port);
    if (connection == kInvalidSocket) {
      return false;
    }
    SetSocketTimeouts(connection, timeout_ms, timeout_ms);
    bool ok = auth_token.empty() || SendAuth(connection, auth_token);
    MsgType type{};
    if (ok) {
      ok = WriteFrame(connection, request_type, body) && ReadFrame(connection, &type, reply_body) && type == reply_type;
    }
    CloseSocket(connection);
    return ok;
  }

  void SyncEndpoints(const std::vector<MembershipMember> &members) {
    std::map<int, MembershipMember> wanted;
    for (const auto &member : members) {
      if (member.id != self_id && member.id >= 0 && member.endpoint.port > 0 && !member.endpoint.host.empty()) {
        wanted[member.id] = member;
      }
    }
    std::scoped_lock lock(registry_latch);
    for (auto it = slots.begin(); it != slots.end();) {
      const auto found = wanted.find(it->first);
      if (found == wanted.end()) {
        {
          std::scoped_lock slot_lock(it->second->latch);
          it->second->CloseSocketLocked();
        }
        it = slots.erase(it);
        continue;
      }
      const auto &endpoint = found->second.endpoint;
      if (it->second->host != endpoint.host || it->second->port != endpoint.port) {
        std::scoped_lock slot_lock(it->second->latch);
        it->second->CloseSocketLocked();
        it->second->host = endpoint.host;
        it->second->port = endpoint.port;
      }
      wanted.erase(found);
      ++it;
    }
    for (const auto &[id, member] : wanted) {
      auto slot = std::make_shared<Slot>();
      slot->host = member.endpoint.host;
      slot->port = member.endpoint.port;
      slots[id] = std::move(slot);
    }
  }

  int self_id{-1};
  mutable std::mutex registry_latch;
  std::string auth_token;
  std::map<int, std::shared_ptr<Slot>> slots;
  std::atomic<std::uint64_t> dropped{0};
};

DynamicTcpTransport::DynamicTcpTransport(int self_id) : impl_(std::make_unique<Impl>(self_id)) { EnsureWinsock(); }

DynamicTcpTransport::~DynamicTcpTransport() = default;

void DynamicTcpTransport::SetAuthToken(std::string token) {
  std::scoped_lock lock(impl_->registry_latch);
  impl_->auth_token = std::move(token);
}

void DynamicTcpTransport::SyncEndpoints(const std::vector<MembershipMember> &members) { impl_->SyncEndpoints(members); }

void DynamicTcpTransport::RemoveEndpoint(int id) {
  std::shared_ptr<Impl::Slot> slot;
  {
    std::scoped_lock lock(impl_->registry_latch);
    const auto it = impl_->slots.find(id);
    if (it == impl_->slots.end()) {
      return;
    }
    slot = it->second;
    impl_->slots.erase(it);
  }
  std::scoped_lock slot_lock(slot->latch);
  slot->CloseSocketLocked();
}

auto DynamicTcpTransport::SelfId() const -> int { return impl_->self_id; }

auto DynamicTcpTransport::EndpointCount() const -> std::size_t {
  std::scoped_lock lock(impl_->registry_latch);
  return impl_->slots.size();
}

auto DynamicTcpTransport::HasEndpoint(int id) const -> bool {
  std::scoped_lock lock(impl_->registry_latch);
  return impl_->slots.find(id) != impl_->slots.end();
}

void DynamicTcpTransport::SetNetworkFaults(int peer, const NetworkFaults &faults) {
  std::scoped_lock lock(impl_->registry_latch);
  const auto it = impl_->slots.find(peer);
  if (it == impl_->slots.end()) {
    return;
  }
  std::scoped_lock slot_lock(it->second->latch);
  it->second->faults = faults;
}

void DynamicTcpTransport::ClearNetworkFaults() {
  std::vector<std::shared_ptr<Impl::Slot>> snapshot;
  {
    std::scoped_lock lock(impl_->registry_latch);
    for (const auto &[id, slot] : impl_->slots) {
      snapshot.push_back(slot);
    }
  }
  for (const auto &slot : snapshot) {
    std::scoped_lock slot_lock(slot->latch);
    slot->faults = NetworkFaults{};
    slot->fault_counter = 0;
  }
}

auto DynamicTcpTransport::DroppedCount() const -> std::uint64_t { return impl_->dropped.load(); }

auto DynamicTcpTransport::SendAppendEntries(int peer, const AppendEntriesRequest &request, AppendEntriesReply *reply)
    -> bool {
  ByteWriter body;
  if (!EncodeAppendRequest(request, &body)) {
    return false;
  }
  std::vector<char> reply_body;
  return impl_->PeerRpc(peer, MsgType::kAppendEntries, body, MsgType::kAppendReply, &reply_body) &&
         DecodeAppendReply(reply_body, reply);
}

auto DynamicTcpTransport::RequestVote(int peer, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool {
  ByteWriter body;
  EncodeRequestVote(request, &body);
  std::vector<char> reply_body;
  return impl_->PeerRpc(peer, MsgType::kRequestVote, body, MsgType::kRequestVoteReply, &reply_body) &&
         DecodeRequestVoteReply(reply_body, reply);
}

auto DynamicTcpTransport::InstallSnapshot(int peer, const SnapshotRequest &request, SnapshotReply *reply) -> bool {
  ByteWriter body;
  if (!EncodeSnapshotRequest(request, &body)) {
    return false;
  }
  std::vector<char> reply_body;
  return impl_->PeerRpc(peer, MsgType::kInstallSnapshot, body, MsgType::kInstallSnapshotReply, &reply_body) &&
         DecodeSnapshotReply(reply_body, reply);
}

auto DynamicTcpTransport::InstallSnapshotChunk(int peer, const SnapshotChunkRequest &request, SnapshotChunkReply *reply)
    -> bool {
  ByteWriter body;
  if (!EncodeSnapshotChunk(request, &body)) {
    return false;
  }
  std::vector<char> reply_body;
  return impl_->PeerRpc(peer, MsgType::kInstallSnapshotChunk, body, MsgType::kInstallSnapshotChunkReply, &reply_body) &&
         DecodeSnapshotChunkReply(reply_body, reply);
}

auto DynamicTcpTransport::QueryStatsAt(const std::string &host, int port, ReplicaStats *stats) -> bool {
  ByteWriter body;
  std::vector<char> reply_body;
  return impl_->OneShotRpc(host, port, MsgType::kStatusRequest, body, MsgType::kStatusReply, &reply_body,
                           kSocketTimeoutMs) &&
         DecodeReplicaStats(reply_body, stats);
}

auto DynamicTcpTransport::MembershipStatusAt(const std::string &host, int port, MembershipStatusReply *reply) -> bool {
  ByteWriter body;
  std::vector<char> reply_body;
  return impl_->OneShotRpc(host, port, MsgType::kMembershipStatusRequest, body, MsgType::kMembershipStatusReply,
                           &reply_body, kSocketTimeoutMs) &&
         DecodeMembershipStatusReply(reply_body, reply);
}

auto DynamicTcpTransport::MembershipChangeAt(const std::string &host, int port, const MembershipChangeRequest &request,
                                             MembershipChangeReply *reply) -> bool {
  ByteWriter body;
  EncodeMembershipChangeRequest(request, &body);
  std::vector<char> reply_body;
  return impl_->OneShotRpc(host, port, MsgType::kMembershipChangeRequest, body, MsgType::kMembershipChangeReply,
                           &reply_body, kAdminTimeoutMs) &&
         DecodeMembershipChangeReply(reply_body, reply);
}

auto DynamicTcpTransport::JoinAt(const std::string &host, int port, const JoinRequest &request, JoinReply *reply)
    -> bool {
  ByteWriter body;
  EncodeJoinRequest(request, &body);
  std::vector<char> reply_body;
  return impl_->OneShotRpc(host, port, MsgType::kJoinRequest, body, MsgType::kJoinReply, &reply_body,
                           kAdminTimeoutMs) &&
         DecodeJoinReply(reply_body, reply);
}

auto DynamicTcpTransport::ProposeAt(const std::string &host, int port, const std::string &payload, lsn_t lsn,
                                    ProposeReply *reply) -> bool {
  ProposeRequest request;
  request.payload = payload;
  request.lsn = lsn;
  ByteWriter body;
  EncodePropose(request, &body);
  std::vector<char> reply_body;
  return impl_->OneShotRpc(host, port, MsgType::kPropose, body, MsgType::kProposeReply, &reply_body, kAdminTimeoutMs) &&
         DecodeProposeReply(reply_body, reply);
}

auto DynamicTcpTransport::QueryAt(const std::string &host, int port, const QueryRequest &request, QueryReply *reply)
    -> bool {
  ByteWriter body;
  EncodeQuery(request, &body);
  std::vector<char> reply_body;
  return impl_->OneShotRpc(host, port, MsgType::kQuery, body, MsgType::kQueryReply, &reply_body, kAdminTimeoutMs) &&
         DecodeQueryReply(reply_body, reply);
}

auto DynamicTcpTransport::TakeSnapshotAt(const std::string &host, int port, TakeSnapshotReply *reply) -> bool {
  ByteWriter body;
  std::vector<char> reply_body;
  return impl_->OneShotRpc(host, port, MsgType::kTakeSnapshot, body, MsgType::kTakeSnapshotReply, &reply_body,
                           kAdminTimeoutMs) &&
         DecodeTakeSnapshotReply(reply_body, reply);
}

}  // namespace bustub::replication
