//===----------------------------------------------------------------------===//
//                         Snapshot service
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
 * 方向一 C4：快照/安装**指令边界**的测试探针标签（生产装配方不设置，默认 nullptr）。
 *
 * 标签与 docs/整合/34 §4/§5 的崩溃点一一对应：
 *   - `kTakeBeforeSerialize`   ：S-1，开始序列化 `take-<index>.bin` 之前；
 *   - `kTakeAfterSerialize`    ：S-1，`take-<index>.bin` 已完整写出、尚未 SaveFromFile；
 *   - `kTakePublished`         ：S-4，快照代已发布、`compact_raft_log`/`compact_wal` 尚未执行；
 *   - `kInstallStageStart`     ：I-1/I-2，分块 staging 建文件（stage 起点）；
 *   - `kInstallChunkWritten`   ：I-1，某一块已写入 `incoming-<index>.part`；
 *   - `kInstallBeforeRestore`  ：I-2，staging 已完整、restore 尚未调用；
 *   - `kInstallAfterRestore`   ：I-3，restore 已被接受、publish 尚未执行；
 *   - `kInstallAfterPublish`   ：I-4，快照代已 publish、install_base 尚未执行；
 *   - `kInstallAfterInstallBase`：I-6，install_base 已成功、reply 尚未发出。
 *
 * 探针只在 POSIX 真崩测试里被接到 `crash_point::Hit(...)`；生产代码只判断函数指针非空。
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
   * B4 残留收口：返回值是 hard state 的落盘结果。false 表示"降级没落盘"，
   * 调用方（SnapshotService::SendToPeer）必须计 persist_errors 并让本轮发送失败，
   * 不能假装已经完成降级（旧签名 void 把结果吞掉了）。
   */
  std::function<bool(int)> on_higher_term;
  std::function<void(int, int)> on_snapshot_sent;  // (peer, index)
  std::function<bool(int, int)> adopt_leader;      // (term, leader_id)
  std::function<int()> last_log_index;
  /**
   * 推进日志/WAL 的 base（安装快照收尾）。
   *
   * R-SNAP-03：返回值必须如实反映 WAL reset 是否成功。false = base 没有真正推进
   * （内存 base 也不许动），调用方必须 reply.success=false，让 leader 重试。
   */
  std::function<bool(int, int)> install_base;  // (last_index, last_term)
  /**
   * 把 `fn` 与状态机 apply 串行执行的守卫（R-SNAP-10，方案 a）。
   *
   * `TakeSnapshot` 的"读 last_applied/term → 序列化 → 落盘"必须在持有一把与
   * `RaftNode::ApplyCommitted` 相同的互斥量时完成，否则中间可能插入一批 apply：
   * 快照标号是 k、内容却是 k+1（甚至 k+n）的状态，"快照 = 某下标完整状态"契约被破坏，
   * 非幂等状态机（计数器 / UPDATE x=x+1）恢复后直接错。
   *
   * 实现约定（由装配方注入）：进入回调前取 apply_mutex_，返回前释放；`fn` 在锁内执行。
   * 回调内只允许做短临界区读写 + 序列化（`RaftNode::ApplyMutex()` 的借用访问器）。
   * 锁序固定为 `take_latch_ → apply_guard(apply_mutex_) → latch_ → StateMachineHost::latch_`，
   * 禁止反向（TakeSnapshot 已持 take_latch_，任何 apply 路径都不允许再取 take_latch_）。
   * nullptr = 未装配（独立单测/老装配），退化为原行为。
   */
  std::function<void(const std::function<void()> &)> apply_guard;
  /**
   * 方向一 C3/C4：查询本节点是否已进入"安装失败 fence"（由 RaftNode::InstallFenced 提供）。
   *
   * 语义：restore 之后 install_base 的 WAL reset 失败 = 内存状态机与磁盘 base 不自洽，
   * 节点只能重启恢复。fence 期间本服务必须拒绝继续产生/发布/发送快照（否则会把半安装
   * 状态序列化成一代"正式快照"，重启后按它恢复直接错）。nullptr = 未装配（视为未 fence）。
   */
  std::function<bool()> is_fenced;
  /**
   * 方向一 C4：S-1/S-4、I-1…I-6 崩溃点探针（默认 nullptr = 生产零行为变化）。
   *
   * 只允许测试装配方设置；回调在**调用方已持 apply_latch_ / take_latch_ 的短临界区**里执行，
   * 实现只允许记录或崩溃（不得重入 SnapshotService / RaftNode / 发起 RPC）。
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
 * install 侧（InstallChunk）的收尾顺序固定为：
 *   restore（先校验状态机能接受 payload）→ publish（SnapshotStore 落一代快照）→ install_base
 *   （最后才推进 log/WAL 的 base，因为它会 Reset WAL，是破坏性步骤）。
 * 这样 restore 失败不会在 store 里留下"装不上"的快照（R-SNAP-04），publish 失败时
 * base/WAL 也还没动；install_base 失败会被如实报错并计数（R-SNAP-03）。
 *
 * 回调锁上下文契约（R-SNAP-07，调用方/实现方都必须遵守）：
 *   - service 持 snapshot_stage_latch_ 时，回调只允许做"短临界区读写 ReplicaServer::latch_"
 *     （以及 install_base 内会阻塞的 WAL reset —— 它是唯一的例外，且必须在 latch_ 之外）；
 *   - 回调内不得再调用 SnapshotService 的公有方法、不得发起 RPC、不得长时间休眠。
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
   * follower 侧分块安装（P3-B）。
   *
   * R-SNAP-01 契约（调用方负责）：必须由 ReplicaServer::InstallSnapshotChunk 在 apply_latch_ 下调用
   * （与 v1 InstallSnapshot 一致）。这样本方法内的 RestoreFromFile / SaveFromFile / install_base
   * 与 follower 的 AppendEntries/Apply 不会交错，install_base 回调也只前进、不回退 commit/applied。
   * 调用方还须保证不会在本方法持 snapshot_stage_latch_ 时反向去取 apply_latch_（当前无此路径）。
   *
   * R-SNAP-02：adopt_leader 只在 stage 起点（offset == 0）或块 term 变化时调用；同 term 的
   * 后续块只做一次不落盘的 current_term() 比较。失败路径保证 reply.term 带出本节点当前 term
   * （B4 残留 / C5）。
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
   * R-SNAP-10：TakeSnapshot 的"读标号 + 序列化 + 落盘"主体（调用方持 take_latch_，可选 apply_guard）。
   * `saved_new` 只在真正写入了新一代快照时为 true；日志/ WAL 回收由 TakeSnapshot 在
   * apply_guard 之外按它判断（C15-2：持 apply_mutex_ 期间不做阻塞 IO）。
   */
  auto TakeSnapshotImpl(bool *saved_new) -> int;
  /** 方向一 C4：调用 `context_.test_stage`（默认 nullptr = 零行为变化）。 */
  void NotifyTestStage(SnapshotTestStage stage);
  std::mutex snapshot_stage_latch_;
  std::string snapshot_stage_path_;
  int snapshot_stage_index_{0};
  std::uint64_t snapshot_stage_bytes_{0};
  /**
   * R-SNAP-02：本 stage 已经成功 adopt 过的 term。
   *
   * 由调用方 apply_latch_ 串行化 InstallChunk，因此这里只需要 atomic 做跨线程可见性；
   * 同 term 的后续块不再重复调 adopt_leader（避免每块一次 hard-state fsync）。
   * -1 = 当前没有已 adopt 的 stage。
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
