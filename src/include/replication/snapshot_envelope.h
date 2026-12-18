//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_envelope.h
//
// Identification: src/include/replication/snapshot_envelope.h
//
// M1: versioned chunk stream envelope for config-carrying snapshots.
//
// The existing SnapshotChunkRequest layout (64 KiB chunks, offset, chunk_crc,
// resume) is NOT changed. In membership mode the chunk payload is a stream:
//   BSC2 | u16 version | u16 flags | i32 last_index | i32 last_term
//        | u32 config_bytes | u32 config_crc | u64 state_bytes
//        | CONFIG bytes | state.bin bytes
// Legacy (static) snapshots keep sending raw state.bin bytes, so old followers
// and old tests see byte-identical traffic. A membership-enabled follower rejects
// a stream without the envelope; an old follower fails the state machine restore
// on an envelope it cannot understand (never installs a half-configured snapshot).
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace bustub::replication {

inline constexpr char kSnapshotEnvelopeMagic[] = "BSC2";
inline constexpr std::uint16_t kSnapshotEnvelopeVersion = 1;
inline constexpr std::size_t kSnapshotEnvelopeHeaderBytes = 32;
inline constexpr std::uint32_t kSnapshotEnvelopeMaxConfigBytes = 8U * 1024U * 1024U;

struct SnapshotEnvelopeHeader {
  int last_index{0};
  int last_term{0};
  std::uint32_t config_bytes{0};
  std::uint32_t config_crc{0};
  std::uint64_t state_bytes{0};
};

/** Serialize the 32-byte envelope header. */
auto EncodeSnapshotEnvelopeHeader(const SnapshotEnvelopeHeader &header) -> std::string;
/** Decode + validate magic/version/flags and bounded sizes. */
auto DecodeSnapshotEnvelopeHeader(const char *data, std::size_t size, SnapshotEnvelopeHeader *header,
                                  std::string *error) -> bool;
/** Validate config CRC/decode/index <= last_index against the header. */
auto ValidateSnapshotEnvelope(const SnapshotEnvelopeHeader &header, const std::string &config, std::string *error)
    -> bool;
/** Whole-envelope parser (unit tests / small buffers): split config and state bytes. */
auto ParseSnapshotEnvelope(const std::string &envelope, SnapshotEnvelopeHeader *header, std::string *config,
                           std::string *state, std::string *error) -> bool;

/**
 * Streaming extraction of a staged `incoming-<N>.part` envelope: writes the state
 * suffix to `state_path` and returns the CONFIG bytes; validates everything.
 */
auto ExtractSnapshotEnvelopeFile(const std::string &envelope_path, const std::string &state_path, std::string *config,
                                 std::string *error) -> bool;

}  // namespace bustub::replication
