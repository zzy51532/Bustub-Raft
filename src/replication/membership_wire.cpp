//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_wire.cpp
//
// Identification: src/replication/membership_wire.cpp
//
// M1 membership admin message codecs. Kept out of wire_codec.cpp so the frozen
// frame format/constants and the existing 42 codec pairs stay byte-identical.
//===----------------------------------------------------------------------===//

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "wire_codec_internal.h"

namespace bustub::replication::tcp_internal {

namespace {

constexpr std::uint32_t kMaxWireStringBytes = 1U * 1024U * 1024U;
constexpr std::uint32_t kMaxWirePeers = 4096;

class WireReader {
 public:
  explicit WireReader(const std::vector<char> &body) : body_(body) {}

  auto GetU8(std::uint8_t *value) -> bool {
    if (offset_ + 1 > body_.size()) {
      return false;
    }
    *value = static_cast<std::uint8_t>(body_[offset_++]);
    return true;
  }
  auto GetU16(std::uint16_t *value) -> bool {
    std::uint8_t low = 0;
    std::uint8_t high = 0;
    if (!GetU8(&low) || !GetU8(&high)) {
      return false;
    }
    *value = static_cast<std::uint16_t>(static_cast<std::uint16_t>(low) |
                                        static_cast<std::uint16_t>(static_cast<std::uint16_t>(high) << 8U));
    return true;
  }
  auto GetU32(std::uint32_t *value) -> bool {
    std::uint32_t result = 0;
    for (int shift = 0; shift < 32; shift += 8) {
      std::uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<std::uint32_t>(byte) << shift;
    }
    *value = result;
    return true;
  }
  auto GetI32(int *value) -> bool {
    std::uint32_t raw = 0;
    if (!GetU32(&raw)) {
      return false;
    }
    *value = static_cast<int>(static_cast<std::int32_t>(raw));
    return true;
  }
  auto GetU64(std::uint64_t *value) -> bool {
    std::uint64_t result = 0;
    for (int shift = 0; shift < 64; shift += 8) {
      std::uint8_t byte = 0;
      if (!GetU8(&byte)) {
        return false;
      }
      result |= static_cast<std::uint64_t>(byte) << shift;
    }
    *value = result;
    return true;
  }
  auto GetBool(bool *value) -> bool {
    std::uint8_t raw = 0;
    if (!GetU8(&raw) || raw > 1) {
      return false;
    }
    *value = raw != 0;
    return true;
  }
  auto GetDouble(double *value) -> bool {
    std::uint64_t raw = 0;
    if (!GetU64(&raw)) {
      return false;
    }
    std::memcpy(value, &raw, sizeof(raw));
    return true;
  }
  auto GetString(std::string *value) -> bool {
    std::uint32_t length = 0;
    if (!GetU32(&length) || length > kMaxWireStringBytes || offset_ + length > body_.size()) {
      return false;
    }
    value->assign(body_.data() + offset_, length);
    offset_ += length;
    return true;
  }
  auto GetBytes(std::vector<char> *value) -> bool {
    std::uint32_t length = 0;
    if (!GetU32(&length) || length > kMaxWireStringBytes || offset_ + length > body_.size()) {
      return false;
    }
    value->assign(body_.begin() + static_cast<std::ptrdiff_t>(offset_),
                  body_.begin() + static_cast<std::ptrdiff_t>(offset_ + length));
    offset_ += length;
    return true;
  }
  auto AtEnd() const -> bool { return offset_ == body_.size(); }

 private:
  const std::vector<char> &body_;
  std::size_t offset_{0};
};

void PutString(const std::string &value, ByteWriter *body) {
  body->PutU32(static_cast<std::uint32_t>(value.size()));
  body->PutBytes(value.data(), value.size());
}

void PutBytes(const std::vector<char> &value, ByteWriter *body) {
  body->PutU32(static_cast<std::uint32_t>(value.size()));
  body->PutBytes(value.data(), value.size());
}

void PutDouble(double value, ByteWriter *body) {
  std::uint64_t raw = 0;
  std::memcpy(&raw, &value, sizeof(raw));
  body->PutU64(raw);
}

auto GetLeaderFields(WireReader *reader, int *leader_id, std::string *leader_host, int *leader_port) -> bool {
  return reader->GetI32(leader_id) && reader->GetString(leader_host) && reader->GetI32(leader_port);
}

void PutLeaderFields(int leader_id, const std::string &leader_host, int leader_port, ByteWriter *body) {
  body->PutI32(leader_id);
  PutString(leader_host, body);
  body->PutI32(leader_port);
}

// M4: append-only capability block (shared layout by JoinReply / MembershipStatusReply;
// JoinRequest sends the same 5 u32 values followed by two zero flag bytes). A block is
// emitted only when `protocol_version != 0`; legacy peers therefore see the exact M1-M3
// bytes, and new encoders can still produce legacy-format replies for tests.
constexpr std::uint32_t kCapabilityBlockVersion = 1;

struct CapabilityBlock {
  std::uint32_t protocol_version{0};
  std::uint32_t min_protocol_version{0};
  std::uint32_t max_protocol_version{0};
  std::uint32_t capabilities{0};
  std::uint32_t snapshot_envelope_version{0};
  std::uint8_t retired{0};
  std::uint8_t joiner{0};
};

void PutCapabilityBlock(const CapabilityBlock &block, ByteWriter *body) {
  body->PutU32(kCapabilityBlockVersion);
  body->PutU32(block.protocol_version);
  body->PutU32(block.min_protocol_version);
  body->PutU32(block.max_protocol_version);
  body->PutU32(block.capabilities);
  body->PutU32(block.snapshot_envelope_version);
  body->PutU8(block.retired);
  body->PutU8(block.joiner);
  body->PutU16(0);
}

auto GetCapabilityBlock(WireReader *reader, CapabilityBlock *block) -> bool {
  std::uint32_t block_version = 0;
  std::uint16_t reserved = 0;
  if (!reader->GetU32(&block_version) || block_version != kCapabilityBlockVersion) {
    return false;
  }
  if (!reader->GetU32(&block->protocol_version) || !reader->GetU32(&block->min_protocol_version) ||
      !reader->GetU32(&block->max_protocol_version) || !reader->GetU32(&block->capabilities) ||
      !reader->GetU32(&block->snapshot_envelope_version) || !reader->GetU8(&block->retired) ||
      !reader->GetU8(&block->joiner) || !reader->GetU16(&reserved) || reserved != 0 || block->retired > 1 ||
      block->joiner > 1) {
    return false;
  }
  return true;
}

}  // namespace

auto EncodeJoinRequest(const JoinRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.term);
  body->PutI32(request.node_id);
  PutString(request.host, body);
  body->PutI32(request.port);
  if (request.protocol_version != 0) {
    CapabilityBlock block;
    block.protocol_version = request.protocol_version;
    block.min_protocol_version = request.protocol_version;
    block.max_protocol_version = request.protocol_version;
    block.capabilities = request.capabilities;
    block.snapshot_envelope_version = request.snapshot_envelope_version;
    PutCapabilityBlock(block, body);
  }
}

auto DecodeJoinRequest(const std::vector<char> &body, JoinRequest *request) -> bool {
  WireReader reader{body};
  request->protocol_version = 0;
  request->capabilities = 0;
  request->snapshot_envelope_version = 0;
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->node_id) || !reader.GetString(&request->host) ||
      !reader.GetI32(&request->port)) {
    return false;
  }
  if (reader.AtEnd()) {
    return true;  // M1-M3 JoinRequest: no capability announcement
  }
  CapabilityBlock block;
  if (!GetCapabilityBlock(&reader, &block) || !reader.AtEnd()) {
    return false;
  }
  request->protocol_version = block.protocol_version;
  request->capabilities = block.capabilities;
  request->snapshot_envelope_version = block.snapshot_envelope_version;
  return true;
}

auto EncodeJoinReply(const JoinReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.not_leader ? 1 : 0);
  body->PutU8(reply.already_member ? 1 : 0);
  body->PutU8(0);
  PutLeaderFields(reply.leader_id, reply.leader_host, reply.leader_port, body);
  body->PutI32(reply.revision);
  body->PutI32(reply.config_index);
  PutString(reply.error, body);
  if (reply.protocol_version != 0) {
    CapabilityBlock block;
    block.protocol_version = reply.protocol_version;
    block.min_protocol_version = reply.min_protocol_version;
    block.max_protocol_version = reply.max_protocol_version;
    block.capabilities = reply.capabilities;
    block.snapshot_envelope_version = reply.snapshot_envelope_version;
    PutCapabilityBlock(block, body);
  }
}

auto DecodeJoinReply(const std::vector<char> &body, JoinReply *reply) -> bool {
  WireReader reader{body};
  std::uint8_t reserved = 0;
  reply->protocol_version = 0;
  reply->min_protocol_version = 0;
  reply->max_protocol_version = 0;
  reply->capabilities = 0;
  reply->snapshot_envelope_version = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetBool(&reply->success) || !reader.GetBool(&reply->not_leader) ||
      !reader.GetBool(&reply->already_member) || !reader.GetU8(&reserved) || reserved != 0 ||
      !GetLeaderFields(&reader, &reply->leader_id, &reply->leader_host, &reply->leader_port) ||
      !reader.GetI32(&reply->revision) || !reader.GetI32(&reply->config_index) || !reader.GetString(&reply->error)) {
    return false;
  }
  if (reader.AtEnd()) {
    return true;  // legacy reply
  }
  CapabilityBlock block;
  if (!GetCapabilityBlock(&reader, &block) || !reader.AtEnd()) {
    return false;
  }
  reply->protocol_version = block.protocol_version;
  reply->min_protocol_version = block.min_protocol_version;
  reply->max_protocol_version = block.max_protocol_version;
  reply->capabilities = block.capabilities;
  reply->snapshot_envelope_version = block.snapshot_envelope_version;
  return true;
}

auto EncodeMembershipChangeRequest(const MembershipChangeRequest &request, ByteWriter *body) -> void {
  body->PutI32(request.term);
  body->PutI32(request.op);
  body->PutI32(request.node_id);
  PutString(request.host, body);
  body->PutI32(request.port);
  // M2: append-only promote id list. When empty we emit the exact M1 bytes so
  // existing messages remain byte-identical; decoders accept both forms.
  if (!request.node_ids.empty() || !request.replace_ids.empty()) {
    body->PutU32(static_cast<std::uint32_t>(request.node_ids.size()));
    for (const int id : request.node_ids) {
      body->PutI32(id);
    }
  }
  // M3: append-only replace target list (paired with node_ids = old ids).
  if (!request.replace_ids.empty()) {
    body->PutU32(static_cast<std::uint32_t>(request.replace_ids.size()));
    for (const int id : request.replace_ids) {
      body->PutI32(id);
    }
  }
}

auto DecodeMembershipChangeRequest(const std::vector<char> &body, MembershipChangeRequest *request) -> bool {
  WireReader reader{body};
  request->node_ids.clear();
  request->replace_ids.clear();
  if (!reader.GetI32(&request->term) || !reader.GetI32(&request->op) || !reader.GetI32(&request->node_id) ||
      !reader.GetString(&request->host) || !reader.GetI32(&request->port)) {
    return false;
  }
  if (reader.AtEnd()) {
    return true;
  }
  std::uint32_t count = 0;
  if (!reader.GetU32(&count) || count > kMaxWirePeers) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; i++) {
    int id = -1;
    if (!reader.GetI32(&id)) {
      return false;
    }
    request->node_ids.push_back(id);
  }
  if (reader.AtEnd()) {
    return true;  // M1/M2 request without the M3 replace list
  }
  std::uint32_t replace_count = 0;
  if (!reader.GetU32(&replace_count) || replace_count > kMaxWirePeers) {
    return false;
  }
  for (std::uint32_t i = 0; i < replace_count; i++) {
    int id = -1;
    if (!reader.GetI32(&id)) {
      return false;
    }
    request->replace_ids.push_back(id);
  }
  return reader.AtEnd();
}

auto EncodeMembershipChangeReply(const MembershipChangeReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(reply.not_leader ? 1 : 0);
  body->PutU8(reply.already_member ? 1 : 0);
  body->PutU8(0);
  PutLeaderFields(reply.leader_id, reply.leader_host, reply.leader_port, body);
  body->PutI32(reply.revision);
  body->PutI32(reply.config_index);
  PutString(reply.error, body);
}

auto DecodeMembershipChangeReply(const std::vector<char> &body, MembershipChangeReply *reply) -> bool {
  WireReader reader{body};
  std::uint8_t reserved = 0;
  if (!reader.GetI32(&reply->term) || !reader.GetBool(&reply->success) || !reader.GetBool(&reply->not_leader) ||
      !reader.GetBool(&reply->already_member) || !reader.GetU8(&reserved) || reserved != 0 ||
      !GetLeaderFields(&reader, &reply->leader_id, &reply->leader_host, &reply->leader_port) ||
      !reader.GetI32(&reply->revision) || !reader.GetI32(&reply->config_index) || !reader.GetString(&reply->error)) {
    return false;
  }
  return reader.AtEnd();
}

auto EncodeMembershipStatusReply(const MembershipStatusReply &reply, ByteWriter *body) -> void {
  body->PutI32(reply.term);
  body->PutU8(reply.success ? 1 : 0);
  body->PutU8(0);
  body->PutU8(0);
  body->PutU8(0);
  body->PutI32(reply.node_id);
  body->PutI32(reply.role);
  PutLeaderFields(reply.leader_id, reply.leader_host, reply.leader_port, body);
  body->PutU8(reply.membership_enabled ? 1 : 0);
  body->PutU8(reply.has_pending_config ? 1 : 0);
  body->PutU8(0);
  body->PutU8(0);
  body->PutI32(reply.pending_index);
  body->PutI32(reply.pending_term);
  body->PutI32(reply.log_last_index);
  body->PutI32(reply.commit_index);
  body->PutI32(reply.last_applied);
  body->PutI32(reply.snapshot_index);
  PutBytes(reply.latest_config, body);
  PutBytes(reply.committed_config, body);
  PutBytes(reply.applied_config, body);
  body->PutU64(reply.snapshot_unavailable_total);
  PutString(reply.snapshot_unavailable_reason, body);
  body->PutU32(static_cast<std::uint32_t>(reply.peers.size()));
  for (const auto &peer : reply.peers) {
    body->PutI32(peer.id);
    body->PutI32(peer.role);
    PutString(peer.host, body);
    body->PutI32(peer.port);
    body->PutI32(peer.match_index);
    body->PutI32(peer.next_index);
    body->PutI32(peer.lag_entries);
    PutDouble(peer.last_ack_seconds, body);
  }
  if (reply.protocol_version != 0) {
    CapabilityBlock block;
    block.protocol_version = reply.protocol_version;
    block.min_protocol_version = reply.min_protocol_version;
    block.max_protocol_version = reply.max_protocol_version;
    block.capabilities = reply.capabilities;
    block.snapshot_envelope_version = reply.snapshot_envelope_version;
    block.retired = reply.retired ? 1 : 0;
    block.joiner = reply.joiner ? 1 : 0;
    PutCapabilityBlock(block, body);
  }
}

auto DecodeMembershipStatusReply(const std::vector<char> &body, MembershipStatusReply *reply) -> bool {
  WireReader reader{body};
  std::uint8_t b0 = 0;
  std::uint8_t b1 = 0;
  std::uint8_t b2 = 0;
  std::uint8_t flags = 0;
  std::uint8_t extra = 0;
  reply->protocol_version = 0;
  reply->min_protocol_version = 0;
  reply->max_protocol_version = 0;
  reply->capabilities = 0;
  reply->snapshot_envelope_version = 0;
  reply->retired = false;
  reply->joiner = false;
  if (!reader.GetI32(&reply->term) || !reader.GetBool(&reply->success) || !reader.GetU8(&b0) || !reader.GetU8(&b1) ||
      !reader.GetU8(&b2) || b0 != 0 || b1 != 0 || b2 != 0) {
    return false;
  }
  if (!reader.GetI32(&reply->node_id) || !reader.GetI32(&reply->role) ||
      !GetLeaderFields(&reader, &reply->leader_id, &reply->leader_host, &reply->leader_port) ||
      !reader.GetBool(&reply->membership_enabled) || !reader.GetBool(&reply->has_pending_config) ||
      !reader.GetU8(&flags) || !reader.GetU8(&extra) || flags != 0 || extra != 0 ||
      !reader.GetI32(&reply->pending_index) || !reader.GetI32(&reply->pending_term) ||
      !reader.GetI32(&reply->log_last_index) || !reader.GetI32(&reply->commit_index) ||
      !reader.GetI32(&reply->last_applied) || !reader.GetI32(&reply->snapshot_index) ||
      !reader.GetBytes(&reply->latest_config) || !reader.GetBytes(&reply->committed_config) ||
      !reader.GetBytes(&reply->applied_config) || !reader.GetU64(&reply->snapshot_unavailable_total) ||
      !reader.GetString(&reply->snapshot_unavailable_reason)) {
    return false;
  }
  std::uint32_t peer_count = 0;
  if (!reader.GetU32(&peer_count) || peer_count > kMaxWirePeers) {
    return false;
  }
  reply->peers.clear();
  for (std::uint32_t i = 0; i < peer_count; i++) {
    PeerProgress peer;
    if (!reader.GetI32(&peer.id) || !reader.GetI32(&peer.role) || !reader.GetString(&peer.host) ||
        !reader.GetI32(&peer.port) || !reader.GetI32(&peer.match_index) || !reader.GetI32(&peer.next_index) ||
        !reader.GetI32(&peer.lag_entries) || !reader.GetDouble(&peer.last_ack_seconds)) {
      return false;
    }
    reply->peers.push_back(std::move(peer));
  }
  if (reader.AtEnd()) {
    return true;  // M1-M3 reply without the capability block
  }
  CapabilityBlock block;
  if (!GetCapabilityBlock(&reader, &block) || !reader.AtEnd()) {
    return false;
  }
  reply->protocol_version = block.protocol_version;
  reply->min_protocol_version = block.min_protocol_version;
  reply->max_protocol_version = block.max_protocol_version;
  reply->capabilities = block.capabilities;
  reply->snapshot_envelope_version = block.snapshot_envelope_version;
  reply->retired = block.retired != 0;
  reply->joiner = block.joiner != 0;
  return true;
}

}  // namespace bustub::replication::tcp_internal
