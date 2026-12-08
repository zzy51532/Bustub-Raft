//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_server_serve.cpp
//
// Identification: src/replication/replica_server_serve.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S3（49b §3.5）：ReplicaServer 服务线程 / 入站 RPC 分发（从 tcp_transport.cpp 拆出）。
// 3 个成员函数定义（Apply / ServeLoop / ServeConnection）逐字搬自拆分前 tcp_transport.cpp
// 第 735-1054 行；只改文件位置，不改函数体 / 锁序 / 调用点。
// 每连接一线程、认证、C6 协议协商入口、全部 RPC 分发都在这里。
//
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <algorithm>
#include <atomic>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <memory>  // NOLINT
#include <mutex>   // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <vector>

#include "replica_server_internal.h"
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
// P1-S3（49b §3.5）：从 tcp_transport.cpp 拆出；显式 using 保持原调用点逐字不变。
using tcp_internal::CloseSocket;
using tcp_internal::kAcceptPollMs;
using tcp_internal::kInvalidSocket;
using tcp_internal::kSocketTimeoutMs;
using tcp_internal::SetNoDelay;
using tcp_internal::SetSocketTimeouts;
using tcp_internal::Socket;
using tcp_internal::tls_server_thread;
using tcp_internal::WaitReadable;
// P1-S2（49b §3.4）：wire 符号在 tcp_internal；显式 using 保持原调用点逐字不变。
using tcp_internal::ByteWriter;
using tcp_internal::ConstantTimeEquals;
using tcp_internal::DecodeAppendRequest;
using tcp_internal::DecodeAuth;
using tcp_internal::DecodePeerFaults;
using tcp_internal::DecodePropose;
using tcp_internal::DecodeProtocolHello;
using tcp_internal::DecodeQuery;
using tcp_internal::DecodeRequestVote;
using tcp_internal::DecodeSnapshotChunk;
using tcp_internal::DecodeSnapshotRequest;
using tcp_internal::DecodeSqlRequest;
using tcp_internal::EncodeAppendReply;
using tcp_internal::EncodePeerFaultsReply;
using tcp_internal::EncodeProposeReply;
using tcp_internal::EncodeProtocolReply;
using tcp_internal::EncodeQueryReply;
using tcp_internal::EncodeReplicaStats;
using tcp_internal::EncodeRequestVoteReply;
using tcp_internal::EncodeSnapshotChunkReply;
using tcp_internal::EncodeSnapshotReply;
using tcp_internal::EncodeSqlReply;
using tcp_internal::EncodeTakeSnapshotReply;
using tcp_internal::MsgType;
using tcp_internal::ReadFrame;
using tcp_internal::WriteFrame;

//===----------------------------------------------------------------------===//
// ReplicaServer：服务线程 / 入站 RPC 分发
//===----------------------------------------------------------------------===//

// S5c：follower 侧 AppendEntries 方法体已迁到 RaftNode（RaftNode::AppendEntries；doc12 目标名），
// 锁结构（apply_latch_ 全程 / latch_ 短持 / 锁外 WAL 组提交 / 结尾 ApplyCommitted）逐字保留；
// 这里只保留一行转发，ServeConnection 的调用面与锁时序都不变。
auto ReplicaServer::Apply(const AppendEntriesRequest &request) -> AppendEntriesReply {
  return raft_node_.AppendEntries(request);
}

void ReplicaServer::ServeLoop() {
  tls_server_thread = this;  // B6/T05：标记线程归属（accept 线程不得回调 Stop/Shutdown）
  while (!stop_) {
    sockaddr_in peer{};
    int peer_length = sizeof(peer);
    const auto listener = static_cast<Socket>(listen_socket_.Get());
    if (listener == kInvalidSocket || !WaitReadable(listener, kAcceptPollMs)) {
      continue;  // 没有新连接：回到 while 顶部检查 stop_
    }
    Socket connection =
        accept(listener, reinterpret_cast<sockaddr *>(&peer), reinterpret_cast<socklen_t *>(&peer_length));
    if (connection == kInvalidSocket) {
      if (stop_) {
        break;
      }
      continue;
    }
    // 服务端连接也设超时：客户端半死时，读线程不会永久挂住。
    SetSocketTimeouts(connection, kSocketTimeoutMs, kSocketTimeoutMs);
    SetNoDelay(connection);

    // 背压：连接数超过上限时明确回 busy 再关闭，而不是无限 accept 之后把线程数撑爆。
    if (ConnectionCount() >= max_connections_.load()) {
      ByteWriter busy;
      busy.PutU8(1);  // reason: too many connections
      WriteFrame(connection, MsgType::kBusy, busy);
      rejected_++;
      rejected_total_.Inc();
      CloseSocket(connection);
      continue;
    }
    {
      std::scoped_lock lock(connections_latch_);
      connections_.emplace_back(static_cast<std::uintptr_t>(connection));
    }
    // 每个连接一个线程：leader 的长连接与状态查询的短连接互不阻塞。
    // 先把已经退出的 worker 收掉，否则状态查询跑一天就会攒下几万个 joinable 线程。
    ReapWorkers();
    auto done = std::make_shared<std::atomic<bool>>(false);
    workers_.push_back(Worker{std::thread([this, connection, done]() {
                                ServeConnection(static_cast<std::uintptr_t>(connection));
                                done->store(true);
                              }),
                              done});
  }
}

void ReplicaServer::ServeConnection(std::uintptr_t connection_value) {
  tls_server_thread = this;  // B6/T05：worker 线程不得回调本 server 的 Stop/StopRaft/Shutdown
  const auto connection = static_cast<Socket>(connection_value);
  std::string required_token;
  {
    std::scoped_lock lock(raft_node_.Latch());
    required_token = auth_token_;
  }
  if (!required_token.empty()) {
    MsgType type{};
    std::vector<char> body;
    std::string token;
    if (!ReadFrame(connection, &type, &body) || type != MsgType::kAuth || !DecodeAuth(body, &token) ||
        !ConstantTimeEquals(token, required_token)) {
      CloseSocket(connection);
      return;
    }
  }
  //===--------------------------------------------------------------------===//
  // C6：SQL RPC 协议会话状态（每个连接独立，worker 线程私有）
  //   - 没收到 kProtocolHello 的连接按 legacy v1 处理（旧 client 逐字节兼容）；
  //   - hello 成功后，后续 kSqlQuery 必须声明与协商版本一致，否则回明确错误并关连接。
  // 注意：Raft/控制面消息不经过这里，仍按原有固定编码，行为不变。
  //===--------------------------------------------------------------------===//
  std::uint32_t sql_session_version = kSqlRpcProtocolVersionV1;
  bool sql_protocol_negotiated = false;
  /** 给 kSqlQuery 写一个"明确错误"应答：encode_version 决定是否带 v2 尾字段。 */
  auto write_sql_error = [&](const std::string &error, std::uint32_t encode_version) -> bool {
    SqlReply error_reply;
    error_reply.success = false;
    error_reply.error = error;
    error_reply.protocol_version = encode_version;
    ByteWriter reply_body;
    EncodeSqlReply(error_reply, &reply_body);
    return WriteFrame(connection, MsgType::kSqlQueryReply, reply_body);
  };
  while (!stop_) {
    MsgType type{};
    std::vector<char> body;
    if (!ReadFrame(connection, &type, &body)) {
      break;  // 连接断开，或帧非法（magic/版本/长度超限）
    }
    requests_++;
    requests_total_.Inc();
    if (type == MsgType::kProtocolHello) {
      // C6：连接级版本协商。畸形 / 无交集 / 重复协商都回明确错误，然后关连接
      // （不能假装成功继续，否则后续 SqlRequest 的版本语义不可判定 = 静默错位）。
      ProtocolHelloRequest hello;
      ProtocolHelloReply hello_reply;
      hello_reply.server_min_version = kSqlRpcProtocolVersionMin;
      hello_reply.server_max_version = kSqlRpcProtocolVersionMax;
      if (!DecodeProtocolHello(body, &hello)) {
        hello_reply.ok = false;
        hello_reply.error = "malformed protocol hello frame: expect min_version(u32)+max_version(u32)";
      } else if (hello.min_version < kSqlRpcProtocolVersionMin || hello.min_version > hello.max_version) {
        hello_reply.ok = false;
        hello_reply.error = "invalid protocol version range: client [" + std::to_string(hello.min_version) + "," +
                            std::to_string(hello.max_version) + "], server [" +
                            std::to_string(kSqlRpcProtocolVersionMin) + "," +
                            std::to_string(kSqlRpcProtocolVersionMax) + "]";
      } else if (sql_protocol_negotiated) {
        hello_reply.ok = false;
        hello_reply.error =
            "duplicate protocol hello on one connection: already negotiated v" + std::to_string(sql_session_version);
      } else {
        const auto overlap_hi = std::min(hello.max_version, kSqlRpcProtocolVersionMax);
        if (overlap_hi < hello.min_version) {
          // server 区间与 client 区间无交集：明确报错，不猜测对方能接受哪个版本。
          hello_reply.ok = false;
          hello_reply.error = "no overlapping sql rpc protocol version: client [" + std::to_string(hello.min_version) +
                              "," + std::to_string(hello.max_version) + "], server [" +
                              std::to_string(kSqlRpcProtocolVersionMin) + "," +
                              std::to_string(kSqlRpcProtocolVersionMax) + "]";
        } else {
          // "server 返回 min"：取双方上界的较小值，且已保证落在 client 区间内。
          hello_reply.ok = true;
          hello_reply.agreed_version = overlap_hi;
          sql_session_version = overlap_hi;
          sql_protocol_negotiated = true;
        }
      }
      ByteWriter reply_body;
      EncodeProtocolReply(hello_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kProtocolReply, reply_body)) {
        break;
      }
      if (!hello_reply.ok) {
        break;  // 明确错误已送达；不继续用未知版本语义
      }
      continue;
    }
    if (type == MsgType::kStatusRequest) {
      const auto stats = Stats();
      ByteWriter reply;
      EncodeReplicaStats(stats, &reply);
      if (!WriteFrame(connection, MsgType::kStatusReply, reply)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kRequestVote) {
      RequestVoteRequest vote_request;
      if (!DecodeRequestVote(body, &vote_request)) {
        break;
      }
      const auto vote_reply = Vote(vote_request);
      ByteWriter reply_body;
      EncodeRequestVoteReply(vote_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kRequestVoteReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kInstallSnapshot) {
      SnapshotRequest snapshot;
      if (!DecodeSnapshotRequest(body, &snapshot)) {
        break;
      }
      const auto snapshot_reply = InstallSnapshot(snapshot);
      ByteWriter reply_body;
      EncodeSnapshotReply(snapshot_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kInstallSnapshotReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kInstallSnapshotChunk) {
      SnapshotChunkRequest chunk;
      if (!DecodeSnapshotChunk(body, &chunk)) {
        break;
      }
      const auto chunk_reply = InstallSnapshotChunk(chunk);
      ByteWriter reply_body;
      EncodeSnapshotChunkReply(chunk_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kInstallSnapshotChunkReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kPropose) {
      ProposeRequest propose;
      if (!DecodePropose(body, &propose)) {
        break;
      }
      const auto propose_reply = Propose(propose.payload, propose.lsn);
      ByteWriter reply_body;
      EncodeProposeReply(propose_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kProposeReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kQuery) {
      QueryRequest query;
      if (!DecodeQuery(body, &query)) {
        break;
      }
      const auto query_reply = Query(query);
      ByteWriter reply_body;
      EncodeQueryReply(query_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kQueryReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kSetPeerFaults) {
      PeerFaultsRequest faults;
      if (!DecodePeerFaults(body, &faults)) {
        break;
      }
      const auto faults_reply = SetPeerFaults(faults);
      ByteWriter reply_body;
      EncodePeerFaultsReply(faults_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kSetPeerFaultsReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kTakeSnapshot) {
      TakeSnapshotReply snapshot_reply;
      snapshot_reply.term = Term();
      snapshot_reply.index = TakeSnapshot();
      snapshot_reply.bytes = SnapshotBytes();
      snapshot_reply.success = snapshot_reply.index >= 0;
      ByteWriter reply_body;
      EncodeTakeSnapshotReply(snapshot_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kTakeSnapshotReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kSqlQuery) {
      // C6：版本判定规则（任何不匹配都必须回明确错误，禁止静默错位）：
      //   1) 未协商（老 client 或没发 hello）→ 只接受 legacy v1（缺失=1），回 legacy 应答；
      //   2) 已协商 vN → 请求声明版本必须恰好等于 N（v2 客户端一定带尾字段；缺失=1 说明
      //      对方以为是 v1，属于不匹配）；
      //   3) 请求体畸形 → 回 "malformed sql request" 错误后关连接。
      // 错误应答的编码版本用"本连接协商版本"（未协商=1），保证对方用同一套解码能读出 error。
      SqlRequest request;
      if (!DecodeSqlRequest(body, &request)) {
        // 畸形请求：给明确错误（老 client 解 legacy 应答也读得懂 error）；然后关连接。
        write_sql_error("malformed sql request frame: body does not match any supported layout", sql_session_version);
        break;
      }
      const auto encode_version = sql_protocol_negotiated ? sql_session_version : kSqlRpcProtocolVersionV1;
      if (!sql_protocol_negotiated && request.protocol_version != kSqlRpcProtocolVersionV1) {
        write_sql_error("sql rpc protocol version mismatch: request declares v" +
                            std::to_string(request.protocol_version) + " but this connection did not negotiate",
                        encode_version);
        break;
      }
      if (sql_protocol_negotiated && request.protocol_version != sql_session_version) {
        write_sql_error("sql rpc protocol version mismatch: negotiated v" + std::to_string(sql_session_version) +
                            " but request declares v" + std::to_string(request.protocol_version),
                        encode_version);
        break;
      }
      if (request.protocol_version < kSqlRpcProtocolVersionMin ||
          request.protocol_version > kSqlRpcProtocolVersionMax) {
        // 理论上前面两条已覆盖；保留为防御（未知版本绝不按当前语义执行）。
        write_sql_error("unsupported sql rpc protocol version " + std::to_string(request.protocol_version) +
                            " (supported [" + std::to_string(kSqlRpcProtocolVersionMin) + "," +
                            std::to_string(kSqlRpcProtocolVersionMax) + "])",
                        encode_version);
        break;
      }
      request.protocol_version = encode_version;  // handler 也能看到"本连接实际使用的版本"
      auto reply = HandleSql(request);
      reply.protocol_version = encode_version;
      ByteWriter reply_body;
      EncodeSqlReply(reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kSqlQueryReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type != MsgType::kAppendEntries) {
      break;  // 未知类型：不猜，直接关
    }
    AppendEntriesRequest request;
    if (!DecodeAppendRequest(body, &request)) {
      break;  // 畸形请求：关连接，绝不按声明去分配内存
    }

    const auto reply = Apply(request);
    ByteWriter reply_body;
    EncodeAppendReply(reply, &reply_body);
    if (!WriteFrame(connection, MsgType::kAppendReply, reply_body)) {
      break;
    }
  }
  // 连接结束：先把 fd 从 connections_ 里摘掉（Release 放弃所有权），再自己 close。
  // 少了这一步，SocketHandle 仍持有这个已经关掉的 fd 号：fd 号会被内核复用，
  // Stop() 再 close 一次就可能关掉别的线程刚建好的 socket（double close）。
  {
    std::scoped_lock lock(connections_latch_);
    for (auto it = connections_.begin(); it != connections_.end(); ++it) {
      if (it->Get() == connection_value) {
        it->Release();
        connections_.erase(it);
        break;
      }
    }
  }
  CloseSocket(connection);
}

}  // namespace bustub::replication
