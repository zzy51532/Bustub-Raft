//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wire_codec_internal.h
//
// Identification: src/replication/wire_codec_internal.h
//
// P1-S2（49b §3.4）：wire 编解码的内部声明层。
//
// 本文件只放跨 TU 共用的 wire 类型与声明：
//   - `MsgType`：帧类型编号（wire 字节级的唯一真源，编号只追加、既有 1..24 不动）；
//   - `ByteWriter`：小端写字节器（tcp_transport.cpp 组装 frame body 用）；
//   - 46 个 wire 函数声明：42 组 Encode/Decode + FillAppendEntries + 帧读写/常量时间比较。
// 实现（常量/帧格式/函数体）逐字放在 `wire_codec.cpp`；`ByteReader` 只被实现使用，
// 因此留在实现文件里，不进本头。
//
// 内部层：不属于 61 条兼容 API（`src/include/replication/tcp_transport.h` 零改动）。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "replication/client_messages.h"
#include "replication/log_store.h"
#include "replication/membership_messages.h"
#include "replication/raft_messages.h"
#include "socket_internal.h"

namespace bustub::replication::tcp_internal {

enum class MsgType : uint8_t {
  kAppendEntries = 1,
  kStatusRequest = 2,
  kAppendReply = 3,
  kStatusReply = 4,
  kBusy = 5,
  kRequestVote = 6,
  kRequestVoteReply = 7,
  kInstallSnapshot = 8,
  kInstallSnapshotReply = 9,
  kPropose = 10,
  kProposeReply = 11,
  kInstallSnapshotChunk = 12,
  kInstallSnapshotChunkReply = 13,
  kQuery = 14,
  kQueryReply = 15,
  kSetPeerFaults = 16,
  kSetPeerFaultsReply = 17,
  kAuth = 18,
  kTakeSnapshot = 19,
  kTakeSnapshotReply = 20,
  kSqlQuery = 21,
  kSqlQueryReply = 22,
  // C6：SQL RPC 版本协商（只追加新类型；既有 1..22 与帧头 kProtocolVersion=3 一个不动）。
  //   kProtocolHello = client 声明支持区间 [min,max]
  //   kProtocolReply = server 回交集上界（min(client.max, server.max)）或明确错误
  kProtocolHello = 23,
  kProtocolReply = 24,
  // M1：成员管理 RPC（只追加 25..30；既有 1..24 与帧头 kProtocolVersion=3 一个不动）。
  //   kMembershipStatusRequest -> kMembershipStatusReply
  //   kMembershipChangeRequest -> kMembershipChangeReply（--add-learner 等）
  //   kJoinRequest             -> kJoinReply（空盘 learner 注册）
  kMembershipStatusRequest = 25,
  kMembershipStatusReply = 26,
  kMembershipChangeRequest = 27,
  kMembershipChangeReply = 28,
  kJoinRequest = 29,
  kJoinReply = 30,
};

/** 只负责按小端写字节，不关心结构体布局。 */
class ByteWriter {
 public:
  void PutU8(uint8_t value) { buffer_.push_back(static_cast<char>(value)); }
  /** 追加 2 字节小端；不做容量检查，越界由调用方保证。 */
  void PutU16(uint16_t value) {
    PutU8(static_cast<uint8_t>(value & 0xFFU));
    PutU8(static_cast<uint8_t>((value >> 8U) & 0xFFU));
  }
  /** 追加 4 字节小端（长度、term、逻辑下标等字段）。 */
  void PutU32(uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      PutU8(static_cast<uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void PutI32(int32_t value) { PutU32(static_cast<uint32_t>(value)); }
  /** 追加 8 字节小端（lsn 等 64 位字段）。 */
  void PutU64(uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      PutU8(static_cast<uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void PutI64(int64_t value) { PutU64(static_cast<uint64_t>(value)); }
  void PutBytes(const char *data, size_t length) { buffer_.insert(buffer_.end(), data, data + length); }

  auto Data() const -> const std::vector<char> & { return buffer_; }
  auto Size() const -> size_t { return buffer_.size(); }

 private:
  std::vector<char> buffer_;
};

// ── wire 函数声明（42 组 Encode/Decode + FillAppendEntries + 帧读写/常量时间比较）──
// 函数体逐字在 wire_codec.cpp；调用方 tcp_transport.cpp 通过显式 using 保持原调用点不变。
auto WriteFrame(Socket socket, MsgType type, const ByteWriter &body) -> bool;
auto ReadFrame(Socket socket, MsgType *type, std::vector<char> *body) -> bool;
auto EncodeAppendRequest(const AppendEntriesRequest &request, ByteWriter *body) -> bool;
auto DecodeAppendRequest(const std::vector<char> &body, AppendEntriesRequest *request) -> bool;
auto ConstantTimeEquals(std::string_view lhs, std::string_view rhs) -> bool;
auto FillAppendEntries(const LogStore &log, int from_index, AppendEntriesRequest *request) -> void;
auto EncodeAppendReply(const AppendEntriesReply &reply, ByteWriter *body) -> void;
auto DecodeAppendReply(const std::vector<char> &body, AppendEntriesReply *reply) -> bool;
auto EncodeSnapshotRequest(const SnapshotRequest &request, ByteWriter *body) -> bool;
auto DecodeSnapshotRequest(const std::vector<char> &body, SnapshotRequest *request) -> bool;
auto EncodeSnapshotReply(const SnapshotReply &reply, ByteWriter *body) -> void;
auto DecodeSnapshotReply(const std::vector<char> &body, SnapshotReply *reply) -> bool;
auto EncodeSnapshotChunk(const SnapshotChunkRequest &request, ByteWriter *body) -> bool;
auto DecodeSnapshotChunk(const std::vector<char> &body, SnapshotChunkRequest *request) -> bool;
auto EncodeSnapshotChunkReply(const SnapshotChunkReply &reply, ByteWriter *body) -> void;
auto DecodeSnapshotChunkReply(const std::vector<char> &body, SnapshotChunkReply *reply) -> bool;
auto EncodeQuery(const QueryRequest &request, ByteWriter *body) -> void;
auto DecodeQuery(const std::vector<char> &body, QueryRequest *request) -> bool;
auto EncodeQueryReply(const QueryReply &reply, ByteWriter *body) -> void;
auto DecodeQueryReply(const std::vector<char> &body, QueryReply *reply) -> bool;
auto EncodePeerFaults(const PeerFaultsRequest &request, ByteWriter *body) -> void;
auto DecodePeerFaults(const std::vector<char> &body, PeerFaultsRequest *request) -> bool;
auto EncodePeerFaultsReply(const PeerFaultsReply &reply, ByteWriter *body) -> void;
auto DecodePeerFaultsReply(const std::vector<char> &body, PeerFaultsReply *reply) -> bool;
auto EncodeAuth(const std::string &token, ByteWriter *body) -> void;
auto DecodeAuth(const std::vector<char> &body, std::string *token) -> bool;
auto EncodeTakeSnapshotReply(const TakeSnapshotReply &reply, ByteWriter *body) -> void;
auto DecodeTakeSnapshotReply(const std::vector<char> &body, TakeSnapshotReply *reply) -> bool;
auto EncodeProtocolHello(const ProtocolHelloRequest &request, ByteWriter *body) -> void;
auto DecodeProtocolHello(const std::vector<char> &body, ProtocolHelloRequest *request) -> bool;
auto EncodeProtocolReply(const ProtocolHelloReply &reply, ByteWriter *body) -> void;
auto DecodeProtocolReply(const std::vector<char> &body, ProtocolHelloReply *reply) -> bool;
auto EncodeSqlRequest(const SqlRequest &request, ByteWriter *body) -> void;
auto DecodeSqlRequest(const std::vector<char> &body, SqlRequest *request) -> bool;
auto EncodeSqlReply(const SqlReply &reply, ByteWriter *body) -> void;
auto DecodeSqlReply(const std::vector<char> &body, SqlReply *reply) -> bool;
auto EncodePropose(const ProposeRequest &request, ByteWriter *body) -> void;
auto DecodePropose(const std::vector<char> &body, ProposeRequest *request) -> bool;
auto EncodeProposeReply(const ProposeReply &reply, ByteWriter *body) -> void;
auto DecodeProposeReply(const std::vector<char> &body, ProposeReply *reply) -> bool;
auto EncodeReplicaStats(const ReplicaStats &stats, ByteWriter *body) -> void;
auto DecodeReplicaStats(const std::vector<char> &body, ReplicaStats *stats) -> bool;
auto EncodeRequestVote(const RequestVoteRequest &request, ByteWriter *body) -> void;
auto DecodeRequestVote(const std::vector<char> &body, RequestVoteRequest *request) -> bool;
auto EncodeRequestVoteReply(const RequestVoteReply &reply, ByteWriter *body) -> void;
auto DecodeRequestVoteReply(const std::vector<char> &body, RequestVoteReply *reply) -> bool;
// M1 membership messages (implementation lives in membership_wire.cpp).
auto EncodeJoinRequest(const JoinRequest &request, ByteWriter *body) -> void;
auto DecodeJoinRequest(const std::vector<char> &body, JoinRequest *request) -> bool;
auto EncodeJoinReply(const JoinReply &reply, ByteWriter *body) -> void;
auto DecodeJoinReply(const std::vector<char> &body, JoinReply *reply) -> bool;
auto EncodeMembershipChangeRequest(const MembershipChangeRequest &request, ByteWriter *body) -> void;
auto DecodeMembershipChangeRequest(const std::vector<char> &body, MembershipChangeRequest *request) -> bool;
auto EncodeMembershipChangeReply(const MembershipChangeReply &reply, ByteWriter *body) -> void;
auto DecodeMembershipChangeReply(const std::vector<char> &body, MembershipChangeReply *reply) -> bool;
auto EncodeMembershipStatusReply(const MembershipStatusReply &reply, ByteWriter *body) -> void;
auto DecodeMembershipStatusReply(const std::vector<char> &body, MembershipStatusReply *reply) -> bool;

}  // namespace bustub::replication::tcp_internal
