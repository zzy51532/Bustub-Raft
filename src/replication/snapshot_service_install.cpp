//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// snapshot_service_install.cpp
//
// Identification: src/replication/snapshot_service_install.cpp
//
// M1: extracted InstallChunk finalization (restore -> publish -> install_base)
// with config-carrying snapshot support. Static behavior stays identical.
//===----------------------------------------------------------------------===//

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "replication/log.h"
#include "replication/raft_messages.h"
#include "replication/snapshot_service.h"

namespace bustub::replication {

void SnapshotService::ClearSnapshotStage() {
  std::error_code ignored;
  if (!snapshot_stage_path_.empty()) {
    std::filesystem::remove(snapshot_stage_path_, ignored);
    std::filesystem::remove(snapshot_stage_path_ + ".state", ignored);
  }
  snapshot_stage_path_.clear();
  snapshot_stage_index_ = 0;
  snapshot_stage_bytes_ = 0;
  snapshot_stage_adopted_term_.store(-1);
}

auto SnapshotService::FinalizeInstall(const SnapshotChunkRequest &request, const std::string &state_path,
                                      const std::string &config, bool with_config) -> SnapshotChunkReply {
  // 收尾段（R-SNAP-03 + R-SNAP-04）：整段都在调用方的 apply_latch_ 下。
  // 顺序固定为 restore -> publish -> install_base；带 CONFIG 的成员模式把状态机与配置
  // 绑定在同一代快照上（CONFIG 随 publish 一起原子发布，install_base_with_config 成功
  // 之后才在内存里切换三态配置；WAL reset 失败仍按原语义 FENCE）。
  const auto started = std::chrono::steady_clock::now();
  SnapshotChunkReply reply;
  reply.term = context_.current_term ? context_.current_term() : request.term;
  std::vector<char> previous_state;
  const bool have_previous_state = host_->Serialize(&previous_state);
  const auto count_install_failure = [this] {
    if (metrics_.persist_errors != nullptr) {
      (*metrics_.persist_errors)++;
    }
  };
  const auto rollback_state_machine = [this, &previous_state, have_previous_state] {
    if (have_previous_state) {
      (void)host_->Restore(previous_state.data(), previous_state.size());
    }
  };
  std::string error;
  bool restored = host_->RestoreFromFile(state_path);
  if (!restored) {
    std::ifstream fallback(state_path, std::ios::binary | std::ios::ate);
    if (fallback) {
      const auto size = static_cast<std::size_t>(fallback.tellg());
      fallback.seekg(0);
      std::vector<char> bytes(size);
      if (size != 0 && fallback.read(bytes.data(), static_cast<std::streamsize>(size))) {
        restored = host_->Restore(bytes.data(), bytes.size());
      }
    }
  }
  if (!restored) {
    rollback_state_machine();
    count_install_failure();
    Logger::Event(LogLevel::kError, "install_fail",
                  {{"stage", "restore"}, {"index", std::to_string(request.last_index)}});
    ClearSnapshotStage();
    reply.success = false;
    return reply;
  }
  NotifyTestStage(SnapshotTestStage::kInstallAfterRestore);
  const std::vector<char> config_bytes(config.begin(), config.end());
  const bool published = with_config ? store_->SaveFromFileWithConfig(request.last_index, request.last_term, state_path,
                                                                      config_bytes, &error)
                                     : store_->SaveFromFile(request.last_index, request.last_term, state_path, &error);
  if (!published) {
    rollback_state_machine();
    count_install_failure();
    Logger::Event(LogLevel::kError, "install_fail",
                  {{"stage", "publish"}, {"index", std::to_string(request.last_index)}, {"error", error}});
    ClearSnapshotStage();
    reply.success = false;
    return reply;
  }
  NotifyTestStage(SnapshotTestStage::kInstallAfterPublish);
  if (with_config) {
    // M-5：CONFIG 已随快照代原子发布，install_base（状态机/WAL base 切换）尚未发生。
    NotifyTestStage(SnapshotTestStage::kInstallConfigPublished);
  }
  const bool base_installed =
      with_config
          ? (static_cast<bool>(context_.install_base_with_config) &&
             context_.install_base_with_config(request.last_index, request.last_term, config))
          : (static_cast<bool>(context_.install_base) && context_.install_base(request.last_index, request.last_term));
  if (!base_installed) {
    Logger::Event(LogLevel::kError, "install_fail",
                  {{"stage", "install_base"}, {"index", std::to_string(request.last_index)}});
    ClearSnapshotStage();
    reply.success = false;
    return reply;
  }
  NotifyTestStage(SnapshotTestStage::kInstallAfterInstallBase);
  SetPosition(request.last_index, request.total_bytes);
  if (metrics_.install_snapshots_total != nullptr) {
    metrics_.install_snapshots_total->Inc();
  }
  if (metrics_.install_snapshot_latency != nullptr) {
    metrics_.install_snapshot_latency->Observe(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
  }
  ClearSnapshotStage();
  reply.success = true;
  reply.installed = true;
  reply.next_offset = request.total_bytes;
  return reply;
}

}  // namespace bustub::replication
