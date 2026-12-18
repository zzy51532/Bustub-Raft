//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_envelope.cpp
//
// Identification: src/replication/snapshot_envelope.cpp
//
// M1 snapshot chunk-stream envelope codec (see snapshot_envelope.h).
//===----------------------------------------------------------------------===//

#include "replication/snapshot_envelope.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "replication/crc32.h"
#include "replication/membership.h"

namespace bustub::replication {

namespace {

class EnvelopeWriter {
 public:
  void PutU8(std::uint8_t value) { out_.push_back(static_cast<char>(value)); }
  void PutU16(std::uint16_t value) {
    PutU8(static_cast<std::uint8_t>(value & 0xFFU));
    PutU8(static_cast<std::uint8_t>((value >> 8U) & 0xFFU));
  }
  void PutU32(std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
      PutU8(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void PutI32(int value) { PutU32(static_cast<std::uint32_t>(value)); }
  void PutU64(std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
      PutU8(static_cast<std::uint8_t>((value >> shift) & 0xFFU));
    }
  }
  void PutBytes(const std::string &bytes) { out_.append(bytes); }
  auto Data() const -> const std::string & { return out_; }

 private:
  std::string out_;
};

class EnvelopeReader {
 public:
  EnvelopeReader(const char *data, std::size_t size) : data_(data), size_(size) {}
  auto GetU8(std::uint8_t *value) -> bool {
    if (offset_ + 1 > size_) {
      return false;
    }
    *value = static_cast<std::uint8_t>(data_[offset_++]);
    return true;
  }
  auto GetU16(std::uint16_t *value) -> bool {
    std::uint8_t low = 0;
    std::uint8_t high = 0;
    if (!GetU8(&low) || !GetU8(&high)) {
      return false;
    }
    *value = static_cast<std::uint16_t>(low | (static_cast<std::uint16_t>(high) << 8U));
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
  auto TakeBytes(std::size_t length, std::string *out) -> bool {
    if (offset_ + length > size_) {
      return false;
    }
    out->assign(data_ + offset_, length);
    offset_ += length;
    return true;
  }
  auto AtEnd() const -> bool { return offset_ == size_; }

 private:
  const char *data_;
  std::size_t size_;
  std::size_t offset_{0};
};

auto SetError(std::string *error, const std::string &message) -> bool {
  if (error != nullptr) {
    *error = message;
  }
  return false;
}

}  // namespace

auto EncodeSnapshotEnvelopeHeader(const SnapshotEnvelopeHeader &header) -> std::string {
  EnvelopeWriter writer;
  writer.PutBytes(std::string(kSnapshotEnvelopeMagic, 4));
  writer.PutU16(kSnapshotEnvelopeVersion);
  writer.PutU16(0);
  writer.PutI32(header.last_index);
  writer.PutI32(header.last_term);
  writer.PutU32(header.config_bytes);
  writer.PutU32(header.config_crc);
  writer.PutU64(header.state_bytes);
  return writer.Data();
}

auto DecodeSnapshotEnvelopeHeader(const char *data, std::size_t size, SnapshotEnvelopeHeader *header,
                                  std::string *error) -> bool {
  if (header == nullptr || data == nullptr || size < kSnapshotEnvelopeHeaderBytes) {
    return SetError(error, "snapshot envelope header is truncated");
  }
  EnvelopeReader reader{data, kSnapshotEnvelopeHeaderBytes};
  std::string magic;
  std::uint16_t version = 0;
  std::uint16_t flags = 0;
  SnapshotEnvelopeHeader parsed;
  if (!reader.TakeBytes(4, &magic) || magic != std::string(kSnapshotEnvelopeMagic, 4)) {
    return SetError(error, "bad snapshot envelope magic");
  }
  if (!reader.GetU16(&version) || version != kSnapshotEnvelopeVersion) {
    return SetError(error, "unsupported snapshot envelope version");
  }
  if (!reader.GetU16(&flags) || flags != 0) {
    return SetError(error, "unknown snapshot envelope flags");
  }
  if (!reader.GetI32(&parsed.last_index) || !reader.GetI32(&parsed.last_term) || !reader.GetU32(&parsed.config_bytes) ||
      !reader.GetU32(&parsed.config_crc) || !reader.GetU64(&parsed.state_bytes) || !reader.AtEnd()) {
    return SetError(error, "malformed snapshot envelope header");
  }
  if (parsed.last_index <= 0 || parsed.config_bytes == 0 || parsed.config_bytes > kSnapshotEnvelopeMaxConfigBytes) {
    return SetError(error, "snapshot envelope header has invalid sizes");
  }
  *header = parsed;
  return true;
}

auto ValidateSnapshotEnvelope(const SnapshotEnvelopeHeader &header, const std::string &config, std::string *error)
    -> bool {
  if (config.size() != header.config_bytes) {
    return SetError(error, "snapshot envelope CONFIG size mismatch");
  }
  if (Crc32(config.data(), config.size()) != header.config_crc) {
    return SetError(error, "snapshot envelope CONFIG crc mismatch");
  }
  MembershipConfig decoded;
  std::string decode_error;
  if (!DecodeMembershipConfig(config, &decoded, &decode_error)) {
    return SetError(error, "snapshot envelope CONFIG invalid: " + decode_error);
  }
  if (decoded.index > header.last_index) {
    return SetError(error, "snapshot envelope CONFIG index is newer than snapshot last_index");
  }
  return true;
}

auto ParseSnapshotEnvelope(const std::string &envelope, SnapshotEnvelopeHeader *header, std::string *config,
                           std::string *state, std::string *error) -> bool {
  SnapshotEnvelopeHeader parsed;
  if (!DecodeSnapshotEnvelopeHeader(envelope.data(), envelope.size(), &parsed, error)) {
    return false;
  }
  const std::uint64_t expected =
      static_cast<std::uint64_t>(kSnapshotEnvelopeHeaderBytes) + parsed.config_bytes + parsed.state_bytes;
  if (envelope.size() != expected) {
    return SetError(error, "snapshot envelope size does not match header");
  }
  const std::size_t config_offset = kSnapshotEnvelopeHeaderBytes;
  const std::string config_bytes = envelope.substr(config_offset, parsed.config_bytes);
  if (!ValidateSnapshotEnvelope(parsed, config_bytes, error)) {
    return false;
  }
  if (header != nullptr) {
    *header = parsed;
  }
  if (config != nullptr) {
    *config = config_bytes;
  }
  if (state != nullptr) {
    *state = envelope.substr(config_offset + parsed.config_bytes);
  }
  return true;
}

auto ExtractSnapshotEnvelopeFile(const std::string &envelope_path, const std::string &state_path, std::string *config,
                                 std::string *error) -> bool {
  std::ifstream input(envelope_path, std::ios::binary | std::ios::ate);
  if (!input) {
    return SetError(error, "cannot open staged snapshot envelope");
  }
  const auto total = static_cast<std::uint64_t>(input.tellg());
  input.seekg(0);
  if (total < kSnapshotEnvelopeHeaderBytes) {
    return SetError(error, "staged snapshot envelope is truncated");
  }
  std::vector<char> header_bytes(kSnapshotEnvelopeHeaderBytes);
  input.read(header_bytes.data(), static_cast<std::streamsize>(header_bytes.size()));
  if (input.gcount() != static_cast<std::streamsize>(header_bytes.size())) {
    return SetError(error, "cannot read snapshot envelope header");
  }
  SnapshotEnvelopeHeader header;
  if (!DecodeSnapshotEnvelopeHeader(header_bytes.data(), header_bytes.size(), &header, error)) {
    return false;
  }
  const std::uint64_t expected =
      static_cast<std::uint64_t>(kSnapshotEnvelopeHeaderBytes) + header.config_bytes + header.state_bytes;
  if (total != expected) {
    return SetError(error, "staged snapshot envelope size does not match header");
  }
  std::string config_bytes(header.config_bytes, '\0');
  input.read(config_bytes.data(), static_cast<std::streamsize>(config_bytes.size()));
  if (input.gcount() != static_cast<std::streamsize>(config_bytes.size()) ||
      !ValidateSnapshotEnvelope(header, config_bytes, error)) {
    return false;
  }
  std::ofstream output(state_path, std::ios::binary | std::ios::trunc);
  if (!output) {
    return SetError(error, "cannot create staged snapshot state file");
  }
  std::vector<char> buffer(1U << 20U);
  std::uint64_t remaining = header.state_bytes;
  while (remaining > 0) {
    const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), remaining));
    input.read(buffer.data(), static_cast<std::streamsize>(want));
    if (input.gcount() != static_cast<std::streamsize>(want)) {
      output.close();
      std::error_code ignored;
      std::filesystem::remove(state_path, ignored);
      return SetError(error, "short read while extracting snapshot state");
    }
    output.write(buffer.data(), static_cast<std::streamsize>(want));
    remaining -= want;
  }
  output.flush();
  if (!output) {
    output.close();
    std::error_code ignored;
    std::filesystem::remove(state_path, ignored);
    return SetError(error, "cannot write staged snapshot state file");
  }
  if (config != nullptr) {
    *config = std::move(config_bytes);
  }
  return true;
}

}  // namespace bustub::replication
