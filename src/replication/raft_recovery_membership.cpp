//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_recovery_membership.cpp
//
// Identification: src/replication/raft_recovery_membership.cpp
//
// M1 recovery helpers extracted from RecoverFromWal: restore v2 state + CONFIG
// (applied=committed=latest) or v1 log-prefix snapshot (config entries filtered
// out of the state machine and replayed into the config state).
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>  // NOLINT
#include <string>
#include <system_error>
#include <vector>

#include "raft_node_internal.h"
#include "replication/log.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_service.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"

namespace bustub::replication {

auto RaftNode::RestoreV2SnapshotForRecovery(const SnapshotSelection &selection, bool *state_restored,
                                            std::string *error) -> bool {
  const int base_index = selection.last_index;
  if (membership_enabled_) {
    if (!selection.has_config) {
      // M3 升级边界：成员模式下旧 v2 代（MANIFEST version=2，无 CONFIG）无法证明
      // 快照基座对应哪一份成员配置（状态已经压缩、日志前缀不再可得）；回退到
      // --peers/bootstrap 可能静默恢复出错误配置，因此显式 FENCE。
      return FailRecovery(
          "snapshot_config_fence: membership mode requires a CONFIG-carrying snapshot "
          "(legacy v2 snapshot without CONFIG rejected)",
          error);
    } else {
      std::string config_error;
      if (!AdoptRecoverySnapshotConfig(selection.config_path, base_index, &config_error)) {
        const std::string reason =
            config_error.rfind("bootstrap_conflict", 0) == 0 ? config_error : "snapshot_config_fence: " + config_error;
        return FailRecovery(reason, error);
      }
    }
  }
  const std::string &state_path = selection.state_path;
  std::uint64_t state_size = 0;
  if (deps_.state_machine_host->RestoreFromFile(state_path)) {
    std::error_code fs_error;
    state_size = static_cast<std::uint64_t>(std::filesystem::file_size(state_path, fs_error));
  } else {
    // 状态机不支持流式恢复（或流式失败）：整份读入，走 Restore(data,size) 兼容路径。
    std::ifstream fallback(state_path, std::ios::binary | std::ios::ate);
    if (!fallback) {
      return FailRecovery("snapshot_restore_fence: cannot open snapshot state file", error);
    }
    state_size = static_cast<std::uint64_t>(fallback.tellg());
    fallback.seekg(0);
    std::vector<char> state(static_cast<std::size_t>(state_size));
    if (state_size != 0 && !fallback.read(state.data(), static_cast<std::streamsize>(state_size))) {
      return FailRecovery("snapshot_restore_fence: cannot read snapshot state file", error);
    }
    if (!deps_.state_machine_host->Restore(state.data(), state.size())) {
      return FailRecovery(
          "snapshot_restore_fence: state machine rejected snapshot payload (index=" + std::to_string(base_index) + ")",
          error);
    }
  }
  if (deps_.snapshot_service != nullptr) {
    deps_.snapshot_service->SetPosition(base_index, state_size);
  }
  *state_restored = true;
  return true;
}

auto RaftNode::TryRestoreV1SnapshotForRecovery(int *base_index, int *base_term, bool *state_restored,
                                               std::string *error) -> bool {
  if (deps_.snapshot_file == nullptr || !deps_.snapshot_file->Exists()) {
    return true;
  }
  std::vector<WalEntry> entries;
  std::string v1_error;
  if (!deps_.snapshot_file->Read(base_index, base_term, &entries, &v1_error)) {
    return FailRecovery("snapshot_fence: " + v1_error, error);
  }
  if (static_cast<int>(entries.size()) != *base_index) {
    return FailRecovery("snapshot_fence: snapshot entry count does not match last_index", error);
  }
  // v1 快照存的是日志前缀：挂状态机时用前缀重放一遍（配置条目跳过，不进业务状态机）。
  if (deps_.state_machine_host != nullptr && deps_.state_machine_host->HasStateMachine()) {
    deps_.state_machine_host->Reset();
    raft_internal::ApplyEntriesToStateMachine(deps_.state_machine_host, entries);
    *state_restored = true;
    if (deps_.snapshot_service != nullptr) {
      deps_.snapshot_service->SetPosition(*base_index, 0);
    }
  }
  if (membership_enabled_) {
    std::scoped_lock lock(latch_);
    if (!RebuildConfigsFromV1PrefixLocked(entries, *base_index)) {
      return FailRecovery("membership_fence: v1 snapshot config chain invalid or missing bootstrap", error);
    }
  }
  return true;
}

}  // namespace bustub::replication
