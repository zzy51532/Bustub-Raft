//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_types.h
//
// Identification: src/include/replication/raft_types.h
//
// Raft 的基础类型。之前 `Role` 定义在 `replicated_wal.h`（进程内集群模拟/测试 harness）里，
// 导致 tcp_transport.h、wal_file.h、snapshot_file.h 等生产代码为了一个枚举反向依赖 harness。
// 这里把基础类型独立出来，core 只依赖 raft_types.h，不再依赖 replicated_wal.h。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>

namespace bustub::replication {

/** Raft role of a replica. */
enum class Role : std::uint8_t { FOLLOWER = 0, CANDIDATE = 1, LEADER = 2 };

/** 日志/指标/CLI 共用的角色名；未知值返回 "UNKNOWN"。 */
inline auto RoleName(Role role) -> const char * {
  switch (role) {
    case Role::FOLLOWER:
      return "FOLLOWER";
    case Role::CANDIDATE:
      return "CANDIDATE";
    case Role::LEADER:
      return "LEADER";
  }
  return "UNKNOWN";
}

}  // namespace bustub::replication
