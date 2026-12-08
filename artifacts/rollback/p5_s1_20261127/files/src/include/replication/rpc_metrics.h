//===----------------------------------------------------------------------===//
//                         RPC kind + metrics port
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>

#include "replication/metrics.h"

namespace bustub::replication {

enum class RpcKind : std::uint8_t {
  kAppend = 0,
  kVote,
  kInstallSnapshot,
  kInstallChunk,
  kPropose,
  kQuery,
  kStats,
  kTakeSnapshot,
  kFaults,
  kSql,
  kCount,
};

inline constexpr std::size_t kRpcKindCount = static_cast<std::size_t>(RpcKind::kCount);

inline auto RpcKindName(RpcKind kind) -> const char * {
  switch (kind) {
    case RpcKind::kAppend:
      return "append_entries";
    case RpcKind::kVote:
      return "request_vote";
    case RpcKind::kInstallSnapshot:
      return "install_snapshot";
    case RpcKind::kInstallChunk:
      return "install_snapshot_chunk";
    case RpcKind::kPropose:
      return "propose";
    case RpcKind::kQuery:
      return "query";
    case RpcKind::kStats:
      return "status";
    case RpcKind::kTakeSnapshot:
      return "take_snapshot";
    case RpcKind::kFaults:
      return "peer_faults";
    case RpcKind::kSql:
      return "sql";
    case RpcKind::kCount:
      break;
  }
  return "unknown";
}

/** 传输实现可暴露 RPC 指标；非 TCP 实现可以返回 nullptr。 */
class RpcMetricsPort {
 public:
  virtual ~RpcMetricsPort() = default;
  virtual auto RpcCalls(RpcKind kind) const -> std::uint64_t = 0;
  virtual auto RpcErrors(RpcKind kind) const -> std::uint64_t = 0;
  virtual auto RpcCallsCounter(RpcKind kind) -> const Counter * = 0;
  virtual auto RpcErrorsCounter(RpcKind kind) -> const Counter * = 0;
  virtual auto RpcLatency(RpcKind kind) -> Histogram * = 0;
};

}  // namespace bustub::replication
