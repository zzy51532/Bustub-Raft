//===----------------------------------------------------------------------===//
// snapshot_service.h — 快照 take/send/load/install 的独立服务。
//
// WHY 独立服务：把快照 IO 从 Raft 状态机里拆出来，锁序与阻塞 IO 才可控；install 侧
//      顺序固定 restore → publish → install_base，破坏性最小的步骤在前。
// CONTRACT: 回调在调用方锁内执行，只允许短临界区；不得重入 SnapshotService/发起 RPC。
// 文档：docs/整合/34_崩溃矩阵与恢复语义.md §4/§5；32_系统SLO与一致性契约.md（SLO-C6）。
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "replication/metrics.h"
#include "replication/raft_transport.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine_host.h"

namespace bustub::replication {

/**
 * TEST HOOK: 快照/安装指令边界的崩溃点标签（生产装配方不设置，默认 nullptr）。
 *
 * kTake* 对应 S-1/S-4（序列化前后、代已发布）；kInstall* 对应 I-1…I-6（staging 建文件、
 * 块写入、restore 前后、publish 后、install_base 后）。语义映射见 docs/整合/34 §4/§5；
 * 只有 POSIX 真崩测试接到 crash_point，生产代码只判断函数指针非空。
 */
enum class SnapshotTestStage : int {
  kTakeBeforeSerialize = 1,
  kTakeAfterSerialize = 2,
  kTakePublished = 3,
  kInstallStageStart = 10,
  kInstallChunkWritten = 11,
  kInstallBeforeRestore = 12,
  kInstallAfterRestore = 13,
  kInstallAfterPublish = 14,
  kInstallAfterInstallBase = 15,
};

struct SnapshotContext {
  std::function<int()> last_applied;
  std::function<int(int)> term_at;
  std::function<int()> base_index;
  std::function<bool(int)> compact_raft_log;
  std::function<bool(int)> compact_wal;
  std::function<int()> current_term;
  std::function<int()> node_id;
  std::function<int()> peer_count;
  /**
   * 快照块回复里看到更高 term 时调用（抬 term + 降级 + fsync hard state）。
   *
   * CONTRACT: 返回值 = hard state 落盘结果。false = 降级没落盘，调用方必须计
   * persist_errors 并让本轮发送失败，不能假装降级已完成。
   */
  std::function<bool(int)> on_higher_term;
  std::function<void(int, int)> on_snapshot_sent;  // (peer, index)
  std::function<bool(int, int)> adopt_leader;      // (term, leader_id)
  std::function<int()> last_log_index;
  /**
   * 推进日志/WAL 的 base（安装快照收尾）。
   *
   * CONTRACT: 返回值必须如实反映 WAL reset 是否成功。false = base 没有真正推进
   * （内存 base 也不许动），调用方必须 reply.success=false，让 leader 重试。
   */
  std::function<bool(int, int)> install_base;  // (last_index, last_term)
  /**
   * 把 `fn` 与状态机 apply 串行执行的守卫（apply_guard）。
   *
   * WHY: `TakeSnapshot` 的"读 last_applied/term → 序列化 → 落盘"必须与 ApplyCommitted
   * 互斥，否则中间插入一批 apply，快照标号是 k、内容却是 k+n 的状态，"快照 = 某下标
   * 完整状态"契约被破坏，非幂等状态机恢复后直接错。
   *
   * CONTRACT: 进入回调前取 apply_mutex_，返回前释放，`fn` 在锁内执行；回调内只允许
   * 短临界区读写 + 序列化。锁序固定 `take_latch_ → apply_guard(apply_mutex_) → latch_
   * → StateMachineHost::latch_`，禁止反向。nullptr = 未装配（独立单测/老装配）。
   */
  std::function<void(const std::function<void()> &)> apply_guard;
  /**
   * 查询本节点是否已进入"安装失败 fence"（由 RaftNode::InstallFenced 提供）。
   *
   * WHY: restore 之后 install_base 的 WAL reset 失败 = 内存状态机与磁盘 base 不自洽，
   * 节点只能重启恢复；fence 期间必须拒绝继续产生/发布/发送快照，否则会把半安装状态
   * 序列化成"正式快照"，重启后按它恢复直接错。nullptr = 未装配（视为未 fence）。
   */
  std::function<bool()> is_fenced;
  /**
   * TEST HOOK: S-1/S-4、I-1…I-6 崩溃点探针（默认 nullptr = 生产零行为变化）。
   *
   * 回调在调用方已持 apply_latch_/take_latch_ 的短临界区内执行，只允许记录或崩溃
   * （不得重入 SnapshotService/RaftNode、不得发起 RPC）。
   */
  void (*test_stage)(SnapshotTestStage stage){nullptr};
};

struct SnapshotMetrics {
  Counter *snapshots_total{nullptr};
  Counter *snapshot_chunks_total{nullptr};
  Counter *snapshot_bytes_sent_total{nullptr};
  Histogram *snapshot_send_latency{nullptr};
  Counter *install_snapshots_total{nullptr};
  Histogram *install_snapshot_latency{nullptr};
  std::atomic<int> *persist_errors{nullptr};
};

/**
 * 快照 take/send/load/install 的独立服务。
 *
 * INVARIANT: install 收尾顺序固定 restore → publish → install_base（Reset WAL 是破坏性
 * 步骤，必须最后）；restore 失败不会在 store 留下装不上的快照，publish 失败时 base/WAL 未动。
 *
 * CONTRACT: 回调锁上下文——service 持 snapshot_stage_latch_ 时，回调只允许短临界区读写
 * ReplicaServer::latch_（install_base 内阻塞的 WAL reset 是唯一例外，且必须在 latch_
 * 之外）；回调内不得重入 SnapshotService、不得发起 RPC、不得长时间休眠。
 */
class SnapshotService {
 public:
  SnapshotService() = default;

  void SetStore(SnapshotStore *store) { store_ = store; }
  void SetHost(StateMachineHost *host) { host_ = host; }
  void SetTransport(RaftTransport *transport) { transport_ = transport; }
  void SetContext(SnapshotContext context) { context_ = std::move(context); }
  void SetMetrics(SnapshotMetrics metrics) { metrics_ = metrics; }
  void SetChunkBudget(int chunks);

  auto TakeSnapshot() -> int;
  auto SendToPeer(int peer) -> bool;
  auto LoadForSend(int *index, int *term, std::string *state_path, std::uint64_t *state_size) -> bool;
  /**
   * follower 侧分块安装。
   *
   * CONTRACT: 调用方必须持 apply_latch_（与 v1 InstallSnapshot 一致），使本方法内的
   * RestoreFromFile/SaveFromFile/install_base 与 follower 的 AppendEntries/Apply 不交错；
   * 也不得在本方法持 snapshot_stage_latch_ 时反向取 apply_latch_。
   *
   * INVARIANT: adopt_leader 只在 stage 起点（offset == 0）或块 term 变化时调用；同 term
   * 后续块只做一次不落盘的 current_term() 比较。失败路径保证 reply.term 带出当前 term。
   */
  auto InstallChunk(const SnapshotChunkRequest &request) -> SnapshotChunkReply;

  auto Index() const -> int { return snapshot_index_.load(); }
  auto Bytes() const -> std::uint64_t { return snapshot_bytes_.load(); }
  void SetPosition(int index, std::uint64_t bytes) {
    snapshot_index_ = index;
    snapshot_bytes_ = bytes;
  }
  auto Store() -> SnapshotStore * { return store_; }

 private:
  SnapshotStore *store_{nullptr};
  StateMachineHost *host_{nullptr};
  RaftTransport *transport_{nullptr};
  SnapshotContext context_;
  SnapshotMetrics metrics_;

  std::mutex take_latch_;
  /**
   * TakeSnapshot 的"读标号 + 序列化 + 落盘"主体（调用方持 take_latch_，可选 apply_guard）。
   *
   * `saved_new` 只在真正写入新一代时为 true：日志/WAL 回收由 TakeSnapshot 在 apply_guard
   * 之外按它判断（持 apply_mutex_ 期间不做阻塞 IO）。
   */
  auto TakeSnapshotImpl(bool *saved_new) -> int;
  /** TEST HOOK: 调用 `context_.test_stage`（默认 nullptr = 零行为变化）。 */
  void NotifyTestStage(SnapshotTestStage stage);
  std::mutex snapshot_stage_latch_;
  std::string snapshot_stage_path_;
  int snapshot_stage_index_{0};
  std::uint64_t snapshot_stage_bytes_{0};
  /**
   * 本 stage 已成功 adopt 的 term（由调用方 apply_latch_ 串行化 InstallChunk，本类只需
   * atomic 做跨线程可见性）；同 term 后续块不再重复 adopt_leader（避免每块一次 hard-state
   * fsync）。-1 = 当前没有已 adopt 的 stage。
   */
  std::atomic<int> snapshot_stage_adopted_term_{-1};
  std::mutex send_latch_;
  std::atomic<int> snapshot_index_{0};
  std::atomic<std::uint64_t> snapshot_bytes_{0};
  std::atomic<int> chunk_budget_{8};

  std::vector<std::uint64_t> snapshot_offset_;
  std::vector<int> snapshot_send_index_;
  std::vector<std::uint64_t> snapshot_send_total_bytes_;
  std::vector<std::chrono::steady_clock::time_point> last_snapshot_attempt_;
};

}  // namespace bustub::replication
