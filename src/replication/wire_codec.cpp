//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// wire_codec.cpp
//
// Identification: src/replication/wire_codec.cpp
//
// P1-S2（49b §3.4）：wire 编解码实现（帧头 + 42 组 Encode/Decode + FillAppendEntries）。
//
// 本文件的常量块、ByteReader、以及全部函数体逐字来自拆分前的 tcp_transport.cpp；
// 声明（MsgType / ByteWriter / 46 个函数）在 wire_codec_internal.h，两者同属
// `bustub::replication::tcp_internal`。帧格式（magic/version/type/reserved/body_len/body）
// 与 wire 常量一个字节都没动。
//
//===----------------------------------------------------------------------===//

#include "wire_codec_internal.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>  // NOLINT  // memcpy
#include <string>
#include <string_view>
#include <vector>

#include "replication/client_messages.h"
#include "replication/log_store.h"
#include "replication/raft_messages.h"
#include "socket_internal.h"

namespace bustub::replication::tcp_internal {

//===----------------------------------------------------------------------===//
// Wire format v2：显式小端编码，结构体不再直接上网络
//===----------------------------------------------------------------------===//
//
// frame := magic(4) | version(1) | type(1) | reserved(2) | body_len(4) | body
//   所有整数都是小端；body 的格式由 type 决定。
//
// 为什么不再 memcpy 结构体：
//   1) 结构体有 padding，会把栈上的残留字节发出去（Valgrind 报过 840 次未初始化）；
//   2) 端序、对齐、编译器 ABI 任何一个变了，两端就对不上；
//   3) 没有长度上限，一个损坏的包头就能让对端按 INT_MAX 分配内存（OOM）。
// 版本号的作用是让"协议不兼容"快速失败，而不是解析出一堆垃圾再崩在别处。

constexpr uint32_t kMagic = 0x314C5242;  // 内存里是小端：'B' 'R' 'L' '1'
constexpr uint8_t kProtocolVersion = 3;

constexpr size_t kFrameHeaderBytes = 12;
constexpr uint32_t kMaxBodyBytes = 8U * 1024U * 1024U;     // 单帧上限 8 MiB
constexpr uint32_t kMaxEntriesPerRequest = 4096;           // 单次 AppendEntries 的条目上限
constexpr uint32_t kMaxPayloadBytes = 1U * 1024U * 1024U;  // 单条 payload 上限 1 MiB
/** 分块快照的单块上限：一块一次 RPC，64 KiB 在"往返次数"和"单帧大小"之间折中。 */
constexpr uint32_t kMaxSnapshotChunkBytes = 64U * 1024U;

/**
 * AppendEntries 分批用到的两个量：
 *   - 每条 entry 的编码开销 = term(4) + lsn(8) + len(4)；
 *   - 帧里除 entries 之外的固定字段约 24B，再留 256KiB 余量（避免压在 8MiB 边界上）。
 */
constexpr std::size_t kAppendEntryOverheadBytes = 16;
constexpr std::size_t kAppendFrameReserveBytes = 256U * 1024U;

/** 只负责按小端读字节；越界时返回 false，绝不越界访问。 */
class ByteReader {
 public:
  ByteReader(const char *data, size_t size) : data_(data), size_(size) {}

  auto GetU8(uint8_t *value) -> bool {
    if (offset_ + 1 > size_) {
      return false;
    }
    *value = static_cast<uint8_t>(data_[offset_]);
    offset_ += 1;
    return true;
  }

  auto GetU16(uint16_t *value) -> bool {
    uint8_t low = 0;
    uint8_t high = 0;
    if (!GetU8(&low) || !GetU8(&high)) {
      return false;
    }
    *value = static_cast<uint16_t>(low | (static_cast<uint16_t>(high) << 8U));
    return true;
  }

  auto GetU32(uint32_t *value) -> bool {
    uint32_t result = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<uint32_t>(byte) << shift;
    }
    *value = result;
    return true;
  }

  auto GetI32(int32_t *value) -> bool {
    uint32_t raw = 0;
    if (!GetU32(&raw)) {
      return false;
    }
    *value = static_cast<int32_t>(raw);
    return true;
  }

  auto GetU64(uint64_t *value) -> bool {
    uint64_t result = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<uint64_t>(byte) << shift;
    }
    *value = result;
    return true;
  }

  auto GetI64(int64_t *value) -> bool {
    uint64_t raw = 0;
    if (!GetU64(&raw)) {
      return false;
    }
    *value = static_cast<int64_t>(raw);
    return true;
  }

  auto GetBytes(char *out, size_t length) -> bool {
    if (offset_ + length > size_) {
      return false;
    }
    std::memcpy(out, data_ + offset_, length);
    offset_ += length;
    return true;
  }

  auto Remaining() const -> size_t { return size_ - offset_; }
  auto AtEnd() const -> bool { return offset_ == size_; }

 private:
  const char *data_;
  size_t size_;
  size_t offset_{0};
};

auto WriteFrame(Socket socket, MsgType type, const ByteWriter &body) -> bool {
  ByteWriter frame;
  frame.PutU32(kMagic);
  frame.PutU8(kProtocolVersion);
  frame.PutU8(static_cast<uint8_t>(type));
  frame.PutU16(0);
  frame.PutU32(static_cast<uint32_t>(body.Size()));
  frame.PutBytes(body.Data().data(), body.Size());
  return SendAll(socket, frame.Data().data(), frame.Size());
}

/**
 * 读一帧。返回 false 表示连接断开、magic/版本不匹配、或帧长度超限。
 * 无论是哪种，调用方都只应该关掉这条连接，而不是尝试"猜"剩下的字节。
 */
auto ReadFrame(Socket socket, MsgType *type, std::vector<char> *body) -> bool {
  char header[kFrameHeaderBytes];
  if (!RecvAll(socket, header, sizeof(header))) {
    return false;
  }
  ByteReader reader{header, sizeof(header)};
  uint32_t magic = 0;
  uint8_t version = 0;
  uint8_t raw_type = 0;
  uint16_t reserved = 0;
  uint32_t body_length = 0;
  if (!reader.GetU32(&magic) || !reader.GetU8(&version) || !reader.GetU8(&raw_type) || !reader.GetU16(&reserved) ||
      !reader.GetU32(&body_length)) {
    return false;
  }
  if (magic != kMagic || version != kProtocolVersion) {
    return false;  // 协议不兼容：立刻失败，别解析
  }
  if (body_length > kMaxBodyBytes) {
    return false;  // 长度上限：防止对端让我们分配几个 GB
  }
  body->assign(body_length, 0);
  if (body_length != 0 && !RecvAll(socket, body->data(), body_length)) {
    return false;
  }
  *type = static_cast<MsgType>(raw_type);
  return true;
}

auto EncodeAppendRequest(const AppendEntriesRequest &request, ByteWriter *body) -> bool {
  if (request.entries.size() > kMaxEntriesPerRequest) {
    return false;
  }
  body->PutI32(request.term);
  body->PutI32(request.leader_id);
  body->PutI32(request.prev_log_index);
  body->PutI32(request.prev_log_term);
  body->PutI32(request.leader_commit);
  body->PutU32(static_cast<uint32_t>(request.entries.size()));
  for (const auto &entry : request.entries) {
    if (entry.payload.size() > kMaxPayloadBytes) {
      return false;
    }
    body->PutI32(entry.term);
    body->PutI64(entry.lsn);
    body->PutU32(static_cast<uint32_t>(entry.payload.size()));
    body->PutBytes(entry.payload.data(), entry.payload.size());
  }
  return body->Size() <= kMaxBodyBytes;
}

auto DecodeAppendRequest(const std::vector<char> &body, AppendEntriesRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t num_entries = 0;
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->leader_id) ||
      !reader.GetI32(&request->prev_log_index) || !reader.GetI32(&request->prev_log_term) ||
      !reader.GetI32(&request->leader_commit) || !reader.GetU32(&num_entries)) {
    return false;
  }
  if (num_entries > kMaxEntriesPerRequest) {
    return false;  // 声明了 40 亿条：拒绝，而不是 resize 到 OOM
  }
  request->entries.resize(num_entries);
  for (auto &entry : request->entries) {
    uint32_t payload_length = 0;
    int64_t lsn_raw = 0;  // 线上是 int64，本地 lsn_t 是 int32：显式收窄，别让隐式转换吞掉高位
    if (!reader.GetI32(&entry.term) || !reader.GetI64(&lsn_raw) || !reader.GetU32(&payload_length)) {
      return false;
    }
    entry.lsn = static_cast<lsn_t>(lsn_raw);
    if (payload_length > kMaxPayloadBytes) {
      return false;
    }
    entry.payload.resize(payload_length);
    if (payload_length != 0 && !reader.GetBytes(entry.payload.data(), payload_length)) {
      return false;
    }
  }
  return reader.AtEnd();  // 多出来的尾巴说明帧和声明不一致
}

/**
 * 填一帧 AppendEntries 的 entries：条目数 ≤ kMaxEntriesPerRequest，编码后 body ≤ 8MiB。
 *
 * 为什么必须分批：一帧装不下时 EncodeAppendRequest 会返回 false，传输层把它当"网络失败"，
 * ReplicateOnce 不推进 next_index —— 落后超过 4096 条（或 payload 撑爆 8MiB）的 follower
 * 会永久追不上。分批后每轮发一窗，follower 逐窗追上。
 */
/** 常量时间比较，避免 token 认证被逐字节计时侧信道。 */
auto ConstantTimeEquals(std::string_view lhs, std::string_view rhs) -> bool {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  unsigned char diff = 0;
  for (std::size_t i = 0; i < lhs.size(); ++i) {
    diff = static_cast<unsigned char>(diff | (static_cast<unsigned char>(lhs[i]) ^ static_cast<unsigned char>(rhs[i])));
  }
  return diff == 0;
}

auto FillAppendEntries(const LogStore &log, int from_index, AppendEntriesRequest *request) -> void {
  request->entries.clear();
  const int last = log.LastIndex();
  if (from_index > last) {
    return;  // 心跳：没有要带的日志
  }
  const std::size_t frame_budget = kMaxBodyBytes > kAppendFrameReserveBytes
                                       ? static_cast<std::size_t>(kMaxBodyBytes) - kAppendFrameReserveBytes
                                       : static_cast<std::size_t>(kMaxBodyBytes);
  const auto pending = static_cast<std::size_t>(last - from_index + 1);
  request->entries.reserve(std::min<std::size_t>(pending, kMaxEntriesPerRequest));

  std::size_t used = 0;
  for (int index = from_index; index <= last; ++index) {
    const auto &entry = log.EntryAt(index);
    const auto cost = kAppendEntryOverheadBytes + entry.payload.size();
    if (!request->entries.empty() && (request->entries.size() >= kMaxEntriesPerRequest || used + cost > frame_budget)) {
      break;
    }
    request->entries.push_back(entry);
    used += cost;
  }
}

auto EncodeAppendReply(const AppendEntriesReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutI32(reply.x_term);
  body->PutI32(reply.x_index);
  body->PutI32(reply.x_len);
  body->PutI32(reply.match_index);
}

auto DecodeAppendReply(const std::vector<char> &body, AppendEntriesReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success) || !reader.GetI32(&reply->x_term) ||
      !reader.GetI32(&reply->x_index) || !reader.GetI32(&reply->x_len) || !reader.GetI32(&reply->match_index)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeSnapshotRequest(const SnapshotRequest &request, ByteWriter *body) -> bool {
  if (request.entries.size() > kMaxEntriesPerRequest) {
    return false;
  }
  body->PutI32(request.last_index);
  body->PutI32(request.last_term);
  body->PutU32(static_cast<uint32_t>(request.entries.size()));
  for (const auto &entry : request.entries) {
    if (entry.payload.size() > kMaxPayloadBytes) {
      return false;
    }
    body->PutI32(entry.term);
    body->PutI64(entry.lsn);
    body->PutU32(static_cast<uint32_t>(entry.payload.size()));
    body->PutBytes(entry.payload.data(), entry.payload.size());
  }
  return body->Size() <= kMaxBodyBytes;
}

auto DecodeSnapshotRequest(const std::vector<char> &body, SnapshotRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t count = 0;
  if (!reader.GetI32(&request->last_index) || !reader.GetI32(&request->last_term) || !reader.GetU32(&count)) {
    return false;
  }
  if (count > kMaxEntriesPerRequest) {
    return false;
  }
  request->entries.resize(count);
  for (auto &entry : request->entries) {
    uint32_t payload_length = 0;
    int64_t lsn_raw = 0;
    if (!reader.GetI32(&entry.term) || !reader.GetI64(&lsn_raw) || !reader.GetU32(&payload_length)) {
      return false;
    }
    if (payload_length > kMaxPayloadBytes) {
      return false;
    }
    entry.lsn = static_cast<lsn_t>(lsn_raw);
    entry.payload.resize(payload_length);
    if (payload_length != 0 && !reader.GetBytes(entry.payload.data(), payload_length)) {
      return false;
    }
  }
  return reader.AtEnd();
}

auto EncodeSnapshotReply(const SnapshotReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
}

auto DecodeSnapshotReply(const std::vector<char> &body, SnapshotReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeSnapshotChunk(const SnapshotChunkRequest &request, ByteWriter *body) -> bool {
  if (request.data.size() > kMaxSnapshotChunkBytes) {
    return false;
  }
  body->PutI32(request.term);
  body->PutI32(request.leader_id);
  body->PutI32(request.last_index);
  body->PutI32(request.last_term);
  body->PutU64(request.total_bytes);
  body->PutU64(request.offset);
  body->PutU32(request.chunk_crc);
  body->PutU32(static_cast<uint32_t>(request.data.size()));
  if (!request.data.empty()) {
    body->PutBytes(request.data.data(), request.data.size());
  }
  return body->Size() <= kMaxBodyBytes;
}

auto DecodeSnapshotChunk(const std::vector<char> &body, SnapshotChunkRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t chunk_crc = 0;
  uint32_t length = 0;
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->leader_id) || !reader.GetI32(&request->last_index) ||
      !reader.GetI32(&request->last_term) || !reader.GetU64(&request->total_bytes) ||
      !reader.GetU64(&request->offset) || !reader.GetU32(&chunk_crc) || !reader.GetU32(&length)) {
    return false;
  }
  if (length > kMaxSnapshotChunkBytes) {
    return false;
  }
  request->chunk_crc = chunk_crc;
  request->data.resize(length);
  if (length != 0 && !reader.GetBytes(request->data.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeSnapshotChunkReply(const SnapshotChunkReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.installed ? 1 : 0);
  body->PutU64(reply.next_offset);
}

auto DecodeSnapshotChunkReply(const std::vector<char> &body, SnapshotChunkReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  uint8_t installed = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success) || !reader.GetU8(&installed) ||
      !reader.GetU64(&reply->next_offset)) {
    return false;
  }
  reply->success = success != 0;
  reply->installed = installed != 0;
  return reader.AtEnd();
}

auto EncodeQuery(const QueryRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.term);
  body->PutU32(static_cast<uint32_t>(request.key.size()));
  if (!request.key.empty()) {
    body->PutBytes(request.key.data(), request.key.size());
  }
}

auto DecodeQuery(const std::vector<char> &body, QueryRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t length = 0;
  if (!reader.GetI32(&request->term) || !reader.GetU32(&length) || length > kMaxPayloadBytes) {
    return false;
  }
  request->key.resize(length);
  if (length != 0 && !reader.GetBytes(request->key.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeQueryReply(const QueryReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutI32(reply.leader_id);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.found ? 1 : 0);
  body->PutI32(reply.read_index);
  body->PutU32(static_cast<uint32_t>(reply.value.size()));
  if (!reply.value.empty()) {
    body->PutBytes(reply.value.data(), reply.value.size());
  }
}

auto DecodeQueryReply(const std::vector<char> &body, QueryReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  uint8_t found = 0;
  uint32_t length = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetI32(&reply->leader_id) || !reader.GetU8(&success) ||
      !reader.GetU8(&found) || !reader.GetI32(&reply->read_index) || !reader.GetU32(&length) ||
      length > kMaxPayloadBytes) {
    return false;
  }
  reply->success = success != 0;
  reply->found = found != 0;
  reply->value.resize(length);
  if (length != 0 && !reader.GetBytes(reply->value.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodePeerFaults(const PeerFaultsRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.peer);
  body->PutU8(request.partition ? 1 : 0);
  body->PutI32(request.drop_every_nth);
  body->PutI32(request.delay_ms);
}

auto DecodePeerFaults(const std::vector<char> &body, PeerFaultsRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t partition = 0;
  if (!reader.GetI32(&request->peer) || !reader.GetU8(&partition) || !reader.GetI32(&request->drop_every_nth) ||
      !reader.GetI32(&request->delay_ms)) {
    return false;
  }
  request->partition = partition != 0;
  return reader.AtEnd();
}

auto EncodePeerFaultsReply(const PeerFaultsReply &reply, ByteWriter *body) -> void {
  body->PutU8(reply.success ? 1 : 0);
  body->PutU64(reply.dropped);
}

auto DecodePeerFaultsReply(const std::vector<char> &body, PeerFaultsReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetU8(&success) || !reader.GetU64(&reply->dropped)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeAuth(const std::string &token, ByteWriter *body) -> void {
  body->PutU32(static_cast<uint32_t>(token.size()));
  body->PutBytes(token.data(), token.size());
}

auto DecodeAuth(const std::vector<char> &body, std::string *token) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint32_t size = 0;
  if (!reader.GetU32(&size) || size > 4096) {
    return false;
  }
  std::string value(size, '\0');
  if (size > 0 && !reader.GetBytes(value.data(), size)) {
    return false;
  }
  *token = std::move(value);
  return reader.AtEnd();
}

auto EncodeTakeSnapshotReply(const TakeSnapshotReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutI32(reply.index);
  body->PutU64(reply.bytes);
  body->PutU8(reply.success ? 1 : 0);
}

auto DecodeTakeSnapshotReply(const std::vector<char> &body, TakeSnapshotReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  int32_t term = 0;
  int32_t index = 0;
  uint8_t success = 0;
  if (!reader.GetI32(&term) || !reader.GetI32(&index) || !reader.GetU64(&reply->bytes) || !reader.GetU8(&success)) {
    return false;
  }
  reply->term = term;
  reply->index = index;
  reply->success = success != 0;
  return reader.AtEnd();
}

//===----------------------------------------------------------------------===//
// C6：SQL RPC 协议版本协商的编解码
//===----------------------------------------------------------------------===//
//
// 协商消息只走 MsgType::kProtocolHello / kProtocolReply（新类型），不改变任何既有帧：
//   hello  body := min_version(u32) | max_version(u32)
//   reply  body := ok(u8) | agreed_version(u32) | server_min(u32) | server_max(u32)
//                  | error_len(u32) | error(...)
// 约定 agreed_version = min(client.max_version, server.max_version)，且必须落在 client
// 声明的 [min,max] 内；无交集时 ok=0 并把原因写进 error（不允许静默降级）。
//
// SqlRequest/SqlReply 的 protocol_version 是【体尾追加】的 u32：
//   - 编码：protocol_version >= 2 才写，v1 编码与 C6 之前逐字节一致；
//   - 解码：体尾没有该字段按 1 处理（新 server 读旧 client 的请求）；有则必须是
//     完整的 u32（多/少字节都算畸形帧，返回 false，绝不猜）。

auto EncodeProtocolHello(const ProtocolHelloRequest &request, ByteWriter *body) -> void {
  body->PutU32(request.min_version);
  body->PutU32(request.max_version);
}

auto DecodeProtocolHello(const std::vector<char> &body, ProtocolHelloRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  if (!reader.GetU32(&request->min_version) || !reader.GetU32(&request->max_version)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeProtocolReply(const ProtocolHelloReply &reply, ByteWriter *body) -> void {
  body->PutU8(reply.ok ? 1 : 0);
  body->PutU32(reply.agreed_version);
  body->PutU32(reply.server_min_version);
  body->PutU32(reply.server_max_version);
  body->PutU32(static_cast<uint32_t>(reply.error.size()));
  if (!reply.error.empty()) {
    body->PutBytes(reply.error.data(), reply.error.size());
  }
}

auto DecodeProtocolReply(const std::vector<char> &body, ProtocolHelloReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t ok = 0;
  uint32_t error_length = 0;
  if (!reader.GetU8(&ok) || !reader.GetU32(&reply->agreed_version) || !reader.GetU32(&reply->server_min_version) ||
      !reader.GetU32(&reply->server_max_version) || !reader.GetU32(&error_length) || error_length > 4096) {
    return false;
  }
  reply->ok = ok != 0;
  reply->error.resize(error_length);
  if (error_length != 0 && !reader.GetBytes(reply->error.data(), error_length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeSqlRequest(const SqlRequest &request, ByteWriter *body) -> void {
  body->PutU64(request.request_id);
  body->PutU8(request.allow_follower_read ? 1 : 0);
  body->PutU8(request.request_read_index ? 1 : 0);
  body->PutU8(request.request_txn_status ? 1 : 0);
  body->PutU8(static_cast<std::uint8_t>(request.read_policy));
  body->PutU64(request.min_apply_index);
  body->PutU32(static_cast<uint32_t>(request.client_id.size()));
  if (!request.client_id.empty()) {
    body->PutBytes(request.client_id.data(), request.client_id.size());
  }
  body->PutU32(static_cast<uint32_t>(request.txn_id.size()));
  if (!request.txn_id.empty()) {
    body->PutBytes(request.txn_id.data(), request.txn_id.size());
  }
  body->PutU32(static_cast<uint32_t>(request.sql.size()));
  if (!request.sql.empty()) {
    body->PutBytes(request.sql.data(), request.sql.size());
  }
  // C6：v2 才在体尾追加版本；v1 编码与旧格式逐字节一致（旧 server 的严格解码可通过）。
  if (request.protocol_version >= kSqlRpcProtocolVersionV2) {
    body->PutU32(request.protocol_version);
  }
}

auto DecodeSqlRequest(const std::vector<char> &body, SqlRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t allow_follower = 0;
  uint8_t request_read_index = 0;
  uint8_t request_txn_status = 0;
  uint8_t read_policy = 0;
  uint32_t length = 0;
  uint32_t txn_length = 0;
  uint32_t client_length = 0;
  if (!reader.GetU64(&request->request_id) || !reader.GetU8(&allow_follower) || !reader.GetU8(&request_read_index) ||
      !reader.GetU8(&request_txn_status) || !reader.GetU8(&read_policy) || !reader.GetU64(&request->min_apply_index) ||
      !reader.GetU32(&client_length) || client_length > 4096) {
    return false;
  }
  request->allow_follower_read = allow_follower != 0;
  request->request_read_index = request_read_index != 0;
  request->request_txn_status = request_txn_status != 0;
  if (read_policy > static_cast<std::uint8_t>(SqlReadPolicy::kFollowerReadIndex)) {
    return false;
  }
  request->read_policy = static_cast<SqlReadPolicy>(read_policy);
  request->client_id.resize(client_length);
  if (client_length != 0 && !reader.GetBytes(request->client_id.data(), client_length)) {
    return false;
  }
  if (!reader.GetU32(&txn_length) || txn_length > 4096) {
    return false;
  }
  request->txn_id.resize(txn_length);
  if (txn_length != 0 && !reader.GetBytes(request->txn_id.data(), txn_length)) {
    return false;
  }
  if (!reader.GetU32(&length) || length > kMaxPayloadBytes) {
    return false;
  }
  request->sql.resize(length);
  if (length != 0 && !reader.GetBytes(request->sql.data(), length)) {
    return false;
  }
  // C6：体尾可选 protocol_version；缺失 = 1（兼容旧 client / legacy 请求）。
  if (reader.AtEnd()) {
    request->protocol_version = kSqlRpcProtocolVersionV1;
    return true;
  }
  uint32_t version = 0;
  if (!reader.GetU32(&version)) {
    return false;  // 尾部残缺：畸形帧，不猜
  }
  request->protocol_version = version;
  return reader.AtEnd();
}

auto EncodeSqlReply(const SqlReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutI32(reply.leader_id);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.not_leader ? 1 : 0);
  body->PutU8(reply.not_ready ? 1 : 0);
  body->PutU8(reply.stale ? 1 : 0);
  body->PutI32(reply.txn_status);
  body->PutU64(reply.read_index);
  body->PutU64(reply.applied_index);
  body->PutU32(static_cast<uint32_t>(reply.txn_id.size()));
  if (!reply.txn_id.empty()) {
    body->PutBytes(reply.txn_id.data(), reply.txn_id.size());
  }
  body->PutU32(static_cast<uint32_t>(reply.output.size()));
  if (!reply.output.empty()) {
    body->PutBytes(reply.output.data(), reply.output.size());
  }
  body->PutU32(static_cast<uint32_t>(reply.error.size()));
  if (!reply.error.empty()) {
    body->PutBytes(reply.error.data(), reply.error.size());
  }
  // C6：只有协商 v2 的应答才追加版本；legacy 应答保持旧字节，旧 client 的
  // "读完必须到 body 尾" 解码仍通过（老 client ↔ 新 server 兼容的关键）。
  if (reply.protocol_version >= kSqlRpcProtocolVersionV2) {
    body->PutU32(reply.protocol_version);
  }
}

auto DecodeSqlReply(const std::vector<char> &body, SqlReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  uint8_t not_leader = 0;
  uint8_t not_ready = 0;
  uint8_t stale = 0;
  int32_t txn_status = 0;
  uint32_t output_length = 0;
  uint32_t error_length = 0;
  uint32_t txn_length = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetI32(&reply->leader_id) || !reader.GetU8(&success) ||
      !reader.GetU8(&not_leader) || !reader.GetU8(&not_ready) || !reader.GetU8(&stale) || !reader.GetI32(&txn_status) ||
      !reader.GetU64(&reply->read_index) || !reader.GetU64(&reply->applied_index) || !reader.GetU32(&txn_length) ||
      txn_length > 4096) {
    return false;
  }
  reply->success = success != 0;
  reply->not_leader = not_leader != 0;
  reply->not_ready = not_ready != 0;
  reply->stale = stale != 0;
  reply->txn_status = txn_status;
  reply->txn_id.resize(txn_length);
  if (txn_length != 0 && !reader.GetBytes(reply->txn_id.data(), txn_length)) {
    return false;
  }
  if (!reader.GetU32(&output_length) || output_length > kMaxPayloadBytes) {
    return false;
  }
  reply->output.resize(output_length);
  if (output_length != 0 && !reader.GetBytes(reply->output.data(), output_length)) {
    return false;
  }
  if (!reader.GetU32(&error_length) || error_length > kMaxPayloadBytes) {
    return false;
  }
  reply->error.resize(error_length);
  if (error_length != 0 && !reader.GetBytes(reply->error.data(), error_length)) {
    return false;
  }
  // C6：体尾可选 protocol_version；缺失 = 1（旧 server / legacy 应答）。
  if (reader.AtEnd()) {
    reply->protocol_version = kSqlRpcProtocolVersionV1;
    return true;
  }
  uint32_t version = 0;
  if (!reader.GetU32(&version)) {
    return false;
  }
  reply->protocol_version = version;
  return reader.AtEnd();
}

auto EncodePropose(const ProposeRequest &request, ByteWriter *body) -> void {
  body->PutI64(static_cast<int64_t>(request.lsn));
  body->PutU32(static_cast<uint32_t>(request.payload.size()));
  body->PutBytes(request.payload.data(), request.payload.size());
}

auto DecodePropose(const std::vector<char> &body, ProposeRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  int64_t lsn_raw = 0;
  uint32_t length = 0;
  if (!reader.GetI64(&lsn_raw) || !reader.GetU32(&length)) {
    return false;
  }
  if (length > kMaxPayloadBytes) {
    return false;
  }
  request->lsn = static_cast<lsn_t>(lsn_raw);
  request->payload.resize(length);
  if (length != 0 && !reader.GetBytes(request->payload.data(), length)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeProposeReply(const ProposeReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutI32(reply.index);
  body->PutI32(reply.leader_id);
}

auto DecodeProposeReply(const std::vector<char> &body, ProposeReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t success = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&success) || !reader.GetI32(&reply->index) ||
      !reader.GetI32(&reply->leader_id)) {
    return false;
  }
  reply->success = success != 0;
  return reader.AtEnd();
}

auto EncodeReplicaStats(const ReplicaStats &stats, ByteWriter *body) -> void {
  body->PutI32(stats.log_size);
  body->PutI32(stats.commit_index);
  body->PutI32(stats.term);
  body->PutU32(stats.connections);
  body->PutU64(stats.requests);
  body->PutU64(stats.rejected);
  body->PutU64(stats.uptime_ms);
  body->PutI32(stats.leader_id);
  body->PutI32(stats.role);
}

auto DecodeReplicaStats(const std::vector<char> &body, ReplicaStats *stats) -> bool {
  ByteReader reader{body.data(), body.size()};
  if (!reader.GetI32(&stats->log_size) || !reader.GetI32(&stats->commit_index) || !reader.GetI32(&stats->term) ||
      !reader.GetU32(&stats->connections) || !reader.GetU64(&stats->requests) || !reader.GetU64(&stats->rejected) ||
      !reader.GetU64(&stats->uptime_ms)) {
    return false;
  }
  // 尾部字段容忍缺失：滚动升级期间新旧版本会混跑，状态查询不能因此失败。
  stats->leader_id = -1;
  stats->role = -1;
  if (reader.Remaining() >= 8) {
    if (!reader.GetI32(&stats->leader_id) || !reader.GetI32(&stats->role)) {
      return false;
    }
  }
  return true;
}

auto EncodeRequestVote(const RequestVoteRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.term);
  body->PutI32(request.candidate_id);
  body->PutI32(request.last_log_index);
  body->PutI32(request.last_log_term);
  body->PutU8(request.pre_vote ? 1 : 0);
}

auto DecodeRequestVote(const std::vector<char> &body, RequestVoteRequest *request) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t pre_vote = 0;
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->candidate_id) ||
      !reader.GetI32(&request->last_log_index) || !reader.GetI32(&request->last_log_term) || !reader.GetU8(&pre_vote)) {
    return false;
  }
  request->pre_vote = pre_vote != 0;
  return reader.AtEnd();
}

auto EncodeRequestVoteReply(const RequestVoteReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.granted ? 1 : 0);
}

auto DecodeRequestVoteReply(const std::vector<char> &body, RequestVoteReply *reply) -> bool {
  ByteReader reader{body.data(), body.size()};
  uint8_t granted = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetU8(&granted)) {
    return false;
  }
  reply->granted = granted != 0;
  return reader.AtEnd();
}

}  // namespace bustub::replication::tcp_internal
