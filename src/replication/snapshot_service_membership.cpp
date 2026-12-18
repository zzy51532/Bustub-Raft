//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_service_membership.cpp
//
// Identification: src/replication/snapshot_service_membership.cpp
//
// M1 config-carrying snapshot send helpers (envelope prefix + chunk source).
// Static snapshots keep sending raw state.bin bytes (envelope_prefix empty).
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "replication/log.h"
#include "replication/snapshot_envelope.h"
#include "replication/snapshot_service.h"

namespace bustub::replication {

auto SnapshotService::MembershipMode() const -> bool {
  return static_cast<bool>(context_.membership_enabled) && context_.membership_enabled();
}

auto SnapshotService::BuildEnvelopePrefix(int peer, int index, int term, std::uint64_t state_size, std::string *prefix)
    -> bool {
  const auto unavailable = [this, peer](const std::string &reason) -> bool {
    if (context_.on_snapshot_unavailable) {
      context_.on_snapshot_unavailable(peer, reason);
    }
    return false;
  };
  if (store_ == nullptr) {
    return unavailable("snapshot_store_not_configured");
  }
  std::string config_path;
  std::uint64_t config_bytes = 0;
  std::uint32_t config_crc = 0;
  std::string error;
  if (!store_->LatestConfig(&config_path, &config_bytes, &config_crc, &error)) {
    return unavailable("snapshot_config_unavailable: " + error);
  }
  std::ifstream input(config_path, std::ios::binary);
  if (!input) {
    return unavailable("cannot open snapshot CONFIG");
  }
  std::string config(static_cast<std::size_t>(config_bytes), '\0');
  input.read(config.data(), static_cast<std::streamsize>(config.size()));
  if (input.gcount() != static_cast<std::streamsize>(config.size())) {
    return unavailable("short read on snapshot CONFIG");
  }
  SnapshotEnvelopeHeader header;
  header.last_index = index;
  header.last_term = term;
  header.config_bytes = static_cast<std::uint32_t>(config.size());
  header.config_crc = config_crc;
  header.state_bytes = state_size;
  if (!ValidateSnapshotEnvelope(header, config, &error)) {
    return unavailable("snapshot_envelope_invalid: " + error);
  }
  *prefix = EncodeSnapshotEnvelopeHeader(header) + config;
  return true;
}

auto SnapshotService::ReadSendChunk(std::ifstream &input, const std::string &prefix, std::uint64_t offset,
                                    std::size_t length, std::vector<char> *out) -> bool {
  out->resize(length);
  std::size_t from_prefix = 0;
  if (offset < prefix.size()) {
    from_prefix = static_cast<std::size_t>(std::min<std::uint64_t>(static_cast<std::uint64_t>(length),
                                                                   static_cast<std::uint64_t>(prefix.size()) - offset));
    std::memcpy(out->data(), prefix.data() + offset, from_prefix);
  }
  const auto from_state = length - from_prefix;
  if (from_state == 0) {
    return true;
  }
  const std::uint64_t state_offset = offset + from_prefix - prefix.size();
  input.clear();
  input.seekg(static_cast<std::streamoff>(state_offset));
  input.read(out->data() + from_prefix, static_cast<std::streamsize>(from_state));
  return input.gcount() == static_cast<std::streamsize>(from_state);
}

auto SnapshotService::HandleChunkFailure(int peer, int *failures, std::uint64_t next_offset, std::uint64_t total,
                                         std::uint64_t *offset) -> bool {
  (*failures)++;
  if (*failures > 2) {
    std::scoped_lock lock(send_latch_);
    snapshot_offset_[static_cast<std::size_t>(peer)] = 0;
    last_snapshot_attempt_[static_cast<std::size_t>(peer)] = std::chrono::steady_clock::now();
    return false;
  }
  *offset = next_offset <= total ? next_offset : 0;
  return true;
}

auto SnapshotService::HandleHigherTermReply(int reply_term) -> bool {
  bool stepped_down = true;
  if (context_.on_higher_term) {
    stepped_down = context_.on_higher_term(reply_term);
  }
  if (!stepped_down) {
    if (metrics_.persist_errors != nullptr) {
      (*metrics_.persist_errors)++;
    }
    Logger::Event(LogLevel::kError, "persist_fail",
                  {{"op", "snapshot_step_down"}, {"term", std::to_string(reply_term)}});
  }
  return stepped_down;
}

}  // namespace bustub::replication
