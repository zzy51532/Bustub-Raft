//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// tcp_transport.cpp
//
// Identification: src/replication/tcp_transport.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <algorithm>
#include <cassert>
#include <chrono>   // NOLINT
#include <cstring>  // memcpy
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>  // NOLINT

#include "replication/crc32.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"
#include "socket_internal.h"
#include "wire_codec_internal.h"

namespace bustub::replication {
// P1-S1（49b §3.3）：平台 socket 原语搬到 tcp_internal；显式 using 保持原调用点逐字不变。
using tcp_internal::CloseSocket;
using tcp_internal::ConnectSocket;
using tcp_internal::EnsureWinsock;
using tcp_internal::kAcceptPollMs;
using tcp_internal::kAppendTimeoutMs;
using tcp_internal::kConnectTimeoutMs;
using tcp_internal::kInvalidSocket;
using tcp_internal::kSocketTimeoutMs;
using tcp_internal::kVoteTimeoutMs;
using tcp_internal::RecvAll;
using tcp_internal::SendAll;
using tcp_internal::SetNoDelay;
using tcp_internal::SetSocketTimeouts;
using tcp_internal::ShutdownSocket;
using tcp_internal::Socket;
using tcp_internal::SocketTimeoutScope;
using tcp_internal::WaitReadable;
// P1-S2（49b §3.4）：wire 编解码（帧 + 42 组 Encode/Decode + FillAppendEntries）搬到
// tcp_internal；显式 using 保持原调用点逐字不变。
using tcp_internal::ByteWriter;
using tcp_internal::ConstantTimeEquals;
using tcp_internal::DecodeAppendReply;
using tcp_internal::DecodeAppendRequest;
using tcp_internal::DecodeAuth;
using tcp_internal::DecodePeerFaults;
using tcp_internal::DecodePeerFaultsReply;
using tcp_internal::DecodePropose;
using tcp_internal::DecodeProposeReply;
using tcp_internal::DecodeProtocolHello;
using tcp_internal::DecodeProtocolReply;
using tcp_internal::DecodeQuery;
using tcp_internal::DecodeQueryReply;
using tcp_internal::DecodeReplicaStats;
using tcp_internal::DecodeRequestVote;
using tcp_internal::DecodeRequestVoteReply;
using tcp_internal::DecodeSnapshotChunk;
using tcp_internal::DecodeSnapshotChunkReply;
using tcp_internal::DecodeSnapshotReply;
using tcp_internal::DecodeSnapshotRequest;
using tcp_internal::DecodeSqlReply;
using tcp_internal::DecodeSqlRequest;
using tcp_internal::DecodeTakeSnapshotReply;
using tcp_internal::EncodeAppendReply;
using tcp_internal::EncodeAppendRequest;
using tcp_internal::EncodeAuth;
using tcp_internal::EncodePeerFaults;
using tcp_internal::EncodePeerFaultsReply;
using tcp_internal::EncodePropose;
using tcp_internal::EncodeProposeReply;
using tcp_internal::EncodeProtocolHello;
using tcp_internal::EncodeProtocolReply;
using tcp_internal::EncodeQuery;
using tcp_internal::EncodeQueryReply;
using tcp_internal::EncodeReplicaStats;
using tcp_internal::EncodeRequestVote;
using tcp_internal::EncodeRequestVoteReply;
using tcp_internal::EncodeSnapshotChunk;
using tcp_internal::EncodeSnapshotChunkReply;
using tcp_internal::EncodeSnapshotReply;
using tcp_internal::EncodeSnapshotRequest;
using tcp_internal::EncodeSqlReply;
using tcp_internal::EncodeSqlRequest;
using tcp_internal::EncodeTakeSnapshotReply;
using tcp_internal::FillAppendEntries;
using tcp_internal::MsgType;
using tcp_internal::ReadFrame;
using tcp_internal::WriteFrame;

//===----------------------------------------------------------------------===//
// SocketHandle
//===----------------------------------------------------------------------===//

SocketHandle::~SocketHandle() { Reset(); }

SocketHandle::SocketHandle(SocketHandle &&other) noexcept : value_(other.Release()) {}

auto SocketHandle::operator=(SocketHandle &&other) noexcept -> SocketHandle & {
  if (this != &other) {
    Reset(other.Release());
  }
  return *this;
}

auto SocketHandle::Release() -> std::uintptr_t {
  const auto value = value_;
  value_ = 0;
  return value;
}

void SocketHandle::Reset(std::uintptr_t value) {
  if (value_ != 0) {
    CloseSocket(static_cast<Socket>(value_));
  }
  value_ = value;
}

//===----------------------------------------------------------------------===//
// TcpTransport
//===----------------------------------------------------------------------===//

TcpTransport::TcpTransport(std::vector<int> ports)
    : ports_(std::move(ports)),
      hosts_(ports_.size(), "127.0.0.1"),
      sockets_(ports_.size()),
      locks_(ports_.size()),
      sql_protocol_versions_(ports_.size(), 0),
      faults_(ports_.size()),
      fault_counters_(ports_.size(), 0) {
  EnsureWinsock();
}

TcpTransport::~TcpTransport() = default;

TcpTransport::RpcScope::~RpcScope() {
  const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
  transport_->RecordRpc(kind_, !failed_, elapsed);
}

auto TcpTransport::RpcCalls(RpcKind kind) const -> std::uint64_t {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? rpc_stats_[index].calls.Value() : 0;
}

auto TcpTransport::RpcErrors(RpcKind kind) const -> std::uint64_t {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? rpc_stats_[index].errors.Value() : 0;
}

auto TcpTransport::RpcCallsCounter(RpcKind kind) -> const Counter * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].calls : nullptr;
}

auto TcpTransport::RpcErrorsCounter(RpcKind kind) -> const Counter * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].errors : nullptr;
}

auto TcpTransport::RpcLatency(RpcKind kind) -> Histogram * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].latency : nullptr;
}

void TcpTransport::RecordRpc(RpcKind kind, bool ok, double seconds) {
  const auto index = static_cast<std::size_t>(kind);
  if (index >= rpc_stats_.size()) {
    return;
  }
  auto &stat = rpc_stats_[index];
  stat.calls.Inc();
  if (!ok) {
    stat.errors.Inc();
  }
  stat.latency.Observe(seconds);
}

void TcpTransport::SetNetworkFaults(int peer, const NetworkFaults &faults) {
  std::scoped_lock lock(fault_latch_);
  if (peer < 0 || peer >= static_cast<int>(faults_.size())) {
    return;
  }
  faults_[static_cast<std::size_t>(peer)] = faults;
}

void TcpTransport::ClearNetworkFaults() {
  std::scoped_lock lock(fault_latch_);
  std::fill(faults_.begin(), faults_.end(), NetworkFaults{});
}

auto TcpTransport::ShouldDrop(int peer) -> bool {
  NetworkFaults faults;
  {
    std::scoped_lock lock(fault_latch_);
    if (peer < 0 || peer >= static_cast<int>(faults_.size())) {
      return false;
    }
    faults = faults_[static_cast<std::size_t>(peer)];
    if (faults.partition) {
      dropped_++;
      return true;
    }
    if (faults.drop_every_nth > 0) {
      auto &counter = fault_counters_[static_cast<std::size_t>(peer)];
      counter++;
      if (counter % static_cast<std::uint64_t>(faults.drop_every_nth) == 0) {
        dropped_++;
        return true;
      }
    }
  }
  if (faults.delay_ms > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(faults.delay_ms));
  }
  return false;
}

void TcpTransport::SetPeerAddress(int node, std::string host, int port) {
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    return;
  }
  hosts_[static_cast<std::size_t>(node)] = std::move(host);
  ports_[static_cast<std::size_t>(node)] = port;
}

auto TcpTransport::Connect(int follower) -> std::uintptr_t {
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    return 0;
  }
  if (sockets_[follower].Valid()) {
    return sockets_[follower].Get();
  }
  const auto port = static_cast<uint16_t>(ports_[follower]);
  const auto &host = hosts_[follower];
  Socket connection = kInvalidSocket;
  // 优先按 IPv4 字面量解析；失败再走 getaddrinfo（K8s 里 peer 是 DNS 名）。
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1) {
    connection = ConnectSocket(address, kConnectTimeoutMs);
  } else {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) == 0 && result != nullptr) {
      auto *resolved = reinterpret_cast<sockaddr_in *>(result->ai_addr);
      resolved->sin_port = htons(port);
      connection = ConnectSocket(*resolved, kConnectTimeoutMs);
      freeaddrinfo(result);
    }
  }
  if (connection == kInvalidSocket) {
    return 0;
  }
  sockets_[follower].Reset(static_cast<std::uintptr_t>(connection));
  // C6：新连接上的 SQL 协议版本未知（0），首次 SqlQuery 时再协商；老连接复用已有结果。
  sql_protocol_versions_[follower] = 0;
  if (!auth_token_.empty()) {
    ByteWriter auth_body;
    EncodeAuth(auth_token_, &auth_body);
    if (!WriteFrame(connection, MsgType::kAuth, auth_body)) {
      sockets_[follower].Reset();
      return 0;
    }
  }
  return sockets_[follower].Get();
}

auto TcpTransport::EnsureSqlProtocolVersion(int node, std::uintptr_t connection_value, SqlReply *reply)
    -> std::uintptr_t {
  auto &version_slot = sql_protocol_versions_[static_cast<std::size_t>(node)];
  if (version_slot != 0) {
    return connection_value;  // 本连接已协商过（1=legacy 回退，2=v2）
  }
  const auto connection = static_cast<Socket>(connection_value);
  auto fail_with = [&](std::string message) -> std::uintptr_t {
    if (reply != nullptr) {
      reply->success = false;
      reply->error = std::move(message);
    }
    return 0;
  };

  ProtocolHelloRequest hello;
  hello.min_version = kSqlRpcProtocolVersionMin;
  hello.max_version = kSqlRpcProtocolVersionMax;
  ByteWriter hello_body;
  EncodeProtocolHello(hello, &hello_body);
  if (!WriteFrame(connection, MsgType::kProtocolHello, hello_body)) {
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with("protocol hello write failed: cannot start sql rpc protocol negotiation");
  }

  MsgType reply_type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &reply_type, &reply_body) || reply_type != MsgType::kProtocolReply) {
    // 老 server 不认识 kProtocolHello：按旧行为直接关连接。重建连接并回退 legacy v1
    // （v1 编码与 C6 之前逐字节一致，老 server 的严格解码可以继续工作）。
    sockets_[node].Reset();
    version_slot = 0;
    const auto reconnected = Connect(node);
    if (reconnected == 0) {
      return fail_with("protocol negotiation failed: legacy fallback reconnect failed");
    }
    version_slot = static_cast<int>(kSqlRpcProtocolVersionV1);
    return reconnected;
  }

  ProtocolHelloReply hello_reply;
  if (!DecodeProtocolReply(reply_body, &hello_reply)) {
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with("malformed protocol reply: server response is not a valid kProtocolReply body");
  }
  if (!hello_reply.ok) {
    // 新 server 明确拒绝（无交集/重复协商等）：直接上报，绝不静默降级成 v1。
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with(hello_reply.error.empty() ? std::string("protocol version mismatch: server rejected negotiation")
                                               : "protocol version mismatch: " + hello_reply.error);
  }
  if (hello_reply.agreed_version < hello.min_version || hello_reply.agreed_version > hello.max_version) {
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with("protocol version mismatch: server agreed v" + std::to_string(hello_reply.agreed_version) +
                     " outside client range [" + std::to_string(hello.min_version) + "," +
                     std::to_string(hello.max_version) + "]");
  }
  version_slot = static_cast<int>(hello_reply.agreed_version);
  return connection_value;
}

void TcpTransport::Warmup() {
  for (int follower = 0; follower < static_cast<int>(ports_.size()); ++follower) {
    std::scoped_lock lock(locks_[follower]);
    Connect(follower);
  }
}

auto TcpTransport::Propose(int node, const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kPropose};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ProposeRequest request;
  request.payload = payload;
  request.lsn = lsn;
  ByteWriter body;
  EncodePropose(request, &body);
  if (!WriteFrame(connection, MsgType::kPropose, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kProposeReply ||
      !DecodeProposeReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::Query(int node, const QueryRequest &request, QueryReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kQuery};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  EncodeQuery(request, &body);
  if (!WriteFrame(connection, MsgType::kQuery, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kQueryReply ||
      !DecodeQueryReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::SetPeerFaults(int node, const PeerFaultsRequest &request, PeerFaultsReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kFaults};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  EncodePeerFaults(request, &body);
  if (!WriteFrame(connection, MsgType::kSetPeerFaults, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kSetPeerFaultsReply ||
      !DecodePeerFaultsReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::InstallSnapshot(int follower, const SnapshotRequest &request, SnapshotReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kInstallSnapshot};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  if (!EncodeSnapshotRequest(request, &body)) {
    rpc_scope.Fail();
    return false;
  }
  if (!WriteFrame(connection, MsgType::kInstallSnapshot, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kInstallSnapshotReply ||
      !DecodeSnapshotReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::InstallSnapshotChunk(int follower, const SnapshotChunkRequest &request, SnapshotChunkReply *reply)
    -> bool {
  RpcScope rpc_scope{this, RpcKind::kInstallChunk};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  if (!EncodeSnapshotChunk(request, &body)) {
    rpc_scope.Fail();
    return false;
  }
  if (!WriteFrame(connection, MsgType::kInstallSnapshotChunk, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kInstallSnapshotChunkReply ||
      !DecodeSnapshotChunkReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::RequestVote(int follower, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kVote};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  SocketTimeoutScope timeout_scope{connection};
  SetSocketTimeouts(connection, kVoteTimeoutMs, kVoteTimeoutMs);

  ByteWriter body;
  EncodeRequestVote(request, &body);
  if (!WriteFrame(connection, MsgType::kRequestVote, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kRequestVoteReply ||
      !DecodeRequestVoteReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::TakeSnapshot(int node, TakeSnapshotReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kTakeSnapshot};
  if (node < 0 || node >= static_cast<int>(ports_.size()) || reply == nullptr) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  ByteWriter body;
  if (!WriteFrame(connection, MsgType::kTakeSnapshot, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kTakeSnapshotReply ||
      !DecodeTakeSnapshotReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::SqlQuery(int node, const SqlRequest &request, SqlReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kSql};
  if (node < 0 || node >= static_cast<int>(ports_.size()) || reply == nullptr) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  // C6：首次使用本连接前做版本协商；老 server 会回退 v1，新 server 协商 v2。
  // 回退路径会重建连接，因此必须使用返回的 socket，不能继续用上面的 socket_value。
  const auto negotiated_socket = EnsureSqlProtocolVersion(node, socket_value, reply);
  if (negotiated_socket == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto negotiated = sql_protocol_versions_[node];
  // 版本由连接协商决定；调用方填的 protocol_version 不参与编码（避免"声明一套、发另一套"）。
  SqlRequest effective_request = request;
  effective_request.protocol_version = static_cast<std::uint32_t>(negotiated);
  const auto connection = static_cast<Socket>(negotiated_socket);
  ByteWriter body;
  EncodeSqlRequest(effective_request, &body);
  if (!WriteFrame(connection, MsgType::kSqlQuery, body)) {
    sockets_[node].Reset();
    sql_protocol_versions_[node] = 0;
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kSqlQueryReply ||
      !DecodeSqlReply(reply_body, reply)) {
    sockets_[node].Reset();
    sql_protocol_versions_[node] = 0;
    rpc_scope.Fail();
    return false;
  }
  // C6：应答版本必须与本连接协商版本一致；否则明确报错（不静默使用错位解析结果）。
  if (static_cast<std::uint32_t>(negotiated) != reply->protocol_version) {
    reply->success = false;
    reply->error = "sql rpc protocol version mismatch: connection negotiated v" + std::to_string(negotiated) +
                   " but reply declares v" + std::to_string(reply->protocol_version);
    sockets_[node].Reset();
    sql_protocol_versions_[node] = 0;
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::QueryStats(int follower, ReplicaStats *stats) -> bool {
  RpcScope rpc_scope{this, RpcKind::kStats};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter request;
  if (!WriteFrame(connection, MsgType::kStatusRequest, request)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> body;
  if (!ReadFrame(connection, &type, &body) || type != MsgType::kStatusReply || !DecodeReplicaStats(body, stats)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::QueryStatus(int follower, int *log_size, int *commit_index) -> bool {
  ReplicaStats stats;
  if (!QueryStats(follower, &stats)) {
    return false;
  }
  if (log_size != nullptr) {
    *log_size = stats.log_size;
  }
  if (commit_index != nullptr) {
    *commit_index = stats.commit_index;
  }
  return true;
}

auto TcpTransport::Probe(int port, int timeout_ms) -> bool {
  EnsureWinsock();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Socket connection = ConnectSocket(address, 200);
    if (connection != kInvalidSocket) {
      CloseSocket(connection);
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

auto TcpTransport::SendAppendEntries(int follower, const AppendEntriesRequest &request, AppendEntriesReply *reply)
    -> bool {
  RpcScope rpc_scope{this, RpcKind::kAppend};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  ByteWriter body;
  if (!EncodeAppendRequest(request, &body)) {
    return false;  // 本地就拒绝，省得发一个对端必然拒绝的包
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  SocketTimeoutScope timeout_scope{connection};
  SetSocketTimeouts(connection, kAppendTimeoutMs, kAppendTimeoutMs);

  if (!WriteFrame(connection, MsgType::kAppendEntries, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kAppendReply) {
    sockets_[follower].Reset();  // 对端说 busy / 回了别的类型：这条连接不能复用
    rpc_scope.Fail();
    return false;
  }
  if (!DecodeAppendReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  sends_++;
  return true;
}

}  // namespace bustub::replication
