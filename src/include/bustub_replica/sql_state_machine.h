//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL command state machine
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "bustub_replica/sql_command.h"
#include "bustub_replica/sql_state_machine_port.h"
#include "bustub_replica/storage_engine.h"
#include "replication/state_machine.h"

namespace bustub::replica {

using SqlExecutionResult = SqlExecResult;

/**
 * 每个 client 的去重结果窗口大小（结果缓存条数的目标上界，见 GcDedupLocked）。
 * 生产固定为 4096，不做运行期配置——窗口必须是确定性常量，否则不同副本的 GC 水位会分叉。
 */
inline constexpr std::uint64_t kDedupWindow = 4096;

/**
 * 命令级 SQL 状态机：
 *   - payload = SqlCommand 编码；
 *   - Apply：把命令按 Raft 顺序执行到本地 BusTub；
 *   - Serialize/Restore：整库逻辑 checkpoint（CREATE TABLE / CREATE INDEX / INSERT）
 *     + per-client 有界 request_id 去重窗口（SQP6）。不再只存命令日志。
 *
 * 这是 MVP 路线；真正的 WAL 记录级复制需要扩展 BusTub LogRecord 的 index/catalog 字段。
 */
class SqlCommandStateMachine final : public replication::StateMachine, public SqlStateMachinePort {
 public:
  /** 建本地 BusTub 存储引擎并读 FENCE 文件；存在即保持 fenced。 */
  SqlCommandStateMachine(std::string db_path, int self_node);
  ~SqlCommandStateMachine() override = default;

  void Apply(const replication::WalEntry &entry) override;
  auto Query(const std::string &key, std::string *value) -> bool override;
  auto Serialize(std::vector<char> *state) -> bool override;
  auto SerializeToFile(const std::string &path) -> bool override;
  auto RestoreFromFile(const std::string &path) -> bool override;
  auto Restore(const char *data, std::size_t size) -> bool override;
  void Reset() override;

  /** 只读 SQL：leader 本地执行，不进入 Raft 日志。 */
  auto ExecuteLocalSql(const std::string &sql) -> SqlExecutionResult;

  /** leader 侧：执行一条已经提交的 SQL（命令日志由 Apply 负责记录）。 */
  auto ExecuteLeaderSql(const SqlCommand &command) -> SqlExecutionResult;

  /** commit 后执行失败：标记本副本不一致，拒绝继续服务。 */
  void Fence(const std::string &reason);

  /** 节点是否已 fence；为真时后续 SQL 请求一律拒绝执行。 */
  auto Fenced() const -> bool;
  /** 返回触发 fence 的原因文本；未 fence 时为空串。 */
  auto FenceReason() const -> std::string;

  auto DbPath() const -> const std::string & { return db_path_; }

  /** 当前 BusTub managed txn 的 id（无活动事务返回空）。 */
  auto CurrentTxnId() -> std::string;

  /** 切主时显式 abort 旧会话遗留的事务。 */
  void AbortOpenTxn();

  /** 显式事务（Step 2）：按逻辑 txn_id 管理本地 BusTub Transaction。 */
  auto BeginTxn(const std::string &txn_id) -> bool;
  auto HasTxn(const std::string &txn_id) const -> bool;
  /** 该事务是否已有终态（已提交或已中止），用于重试幂等判定。 */
  auto TxnCompleted(const std::string &txn_id) const -> bool;
  auto TxnStatus(const std::string &txn_id) const -> int;  // 0 unknown, 1 active, 2 committed, 3 aborted
  /** 绑定 client 到事务；id 为空或该 client 已绑别的事务时返回 false（SESSION_BUSY）。 */
  auto BeginSession(const std::string &client_id, const std::string &txn_id) -> bool;
  /** 查 client 当前绑定的事务 id；未绑定返回空串。 */
  auto SessionTxn(const std::string &client_id) const -> std::string;
  /** 按事务 id 清除全部 session 绑定；无对应绑定时不改动。 */
  auto EndSessionForTxn(const std::string &txn_id) -> void;
  /** 在指定事务内执行 SQL（可读写并改动存储状态）；已 fence 时直接返回失败。 */
  auto ExecuteTxnSql(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult;
  /** 回滚事务并记终态；已提交的返回 false，已回滚的重复调用返回 true。 */
  auto AbortTxn(const std::string &txn_id) -> bool;

  /** 读写一条已提交事务命令的结果（handler 用，不重复执行）。 */
  auto ResultForRequest(std::uint64_t request_id, SqlExecutionResult *result) const -> bool;
  /** 列出当前进行中的事务 id；无存储层时返回空表。 */
  auto ActiveTxnIds() const -> std::vector<std::string>;

  /**
   * 测试钩子：调整 per-client 去重窗口（仅测试用；请在灌请求之前调用）。
   * 生产路径永远用 kDedupWindow，避免各副本窗口不同导致 watermark 分叉。
   */
  void SetDedupWindowForTesting(std::uint64_t window);

  /** 测试钩子：观察某个 client 的去重/GC 状态（仅测试用）。 */
  struct DedupStats {
    std::uint64_t max_seq{0};        // 已执行的最大 request_id
    std::uint64_t watermark{0};      // <= watermark 的请求已收口（只回“已执行”空输出）
    std::size_t recent_size{0};      // 仍在结果缓存中的请求数
    std::uint64_t expired_total{0};  // 全状态机累计的“收口命中”次数
  };
  auto DedupStatsForTesting(const std::string &client_id) const -> DedupStats;

 private:
  /**
   * 一个 client 的去重窗口：
   *   - watermark 及以下的请求已收口，结果可能已被 GC，只能回“已执行”空输出；
   *   - (watermark, max_seq] 的结果缓存在 recent 里，正常是一条紧挨一条的连续区间。
   */
  struct ClientDedup {
    std::uint64_t max_seq{0};
    std::uint64_t watermark{0};
    std::unordered_map<std::uint64_t, std::string> recent;
  };

  /** 判定是否已有结论：true 表示不要执行（result 已填充）；false 表示需要执行。 */
  auto DedupHitLocked(const std::string &client_id, std::uint64_t request_id, SqlExecutionResult *result) -> bool;
  /** 成功执行后登记结果，并尝试按窗口回收。 */
  void RecordDedupResultLocked(const std::string &client_id, std::uint64_t request_id, const std::string &output);
  /** 确定性 GC：只有 (watermark, max_seq] 连续无空洞时才推进 watermark。 */
  void GcDedupLocked(ClientDedup *client);
  /** 旧快照迁移：把没有 client 维度的全局 request 表归到空 client。 */
  void AdoptLegacyRequestsLocked(const std::vector<std::pair<std::uint64_t, std::string>> &requests);

  auto BeginTxnLocked(const std::string &txn_id, timestamp_t read_ts) -> bool;
  auto BeginSessionLocked(const std::string &client_id, const std::string &txn_id) -> bool;
  void EndSessionForTxnLocked(const std::string &txn_id);
  auto ExecuteTxnSqlLocked(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult;
  auto CommitTxnLocked(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecutionResult;
  auto AbortTxnLocked(const std::string &txn_id) -> SqlExecutionResult;
  void AbortAllTxnsLocked();

  auto ExecuteLocked(const std::string &sql) -> SqlExecutionResult;
  void RecordCommandLocked(const SqlCommand &command);
  void FenceLocked(const std::string &reason);
  /** 写 SQP6 头（magic/version/per-client 去重窗口/completed_txns/db_size）；调用方须已持锁。 */
  void SerializeHeaderLocked(std::vector<char> *out, std::uint64_t database_size);

  /**
   * 快照恢复分派（实现见 sql_state_machine_snapshot.cpp）：Restore 只按 magic 选中一个 helper，
   * offset 已越过 magic。每个 helper 只解析一代格式，解析失败不改内存状态。
   */
  auto RestoreSqp6(const char *data, std::size_t size, std::size_t offset) -> bool;
  auto RestoreSqp3(const char *data, std::size_t size, std::size_t offset) -> bool;
  auto RestoreSqp4(const char *data, std::size_t size, std::size_t offset) -> bool;
  auto RestoreSqp5(const char *data, std::size_t size, std::size_t offset) -> bool;
  auto RestoreSqls2(const char *data, std::size_t size, std::size_t offset) -> bool;

  /**
   * 文件快照恢复（实现见 sql_state_machine_snapshot.cpp）：RestoreFromFile 只读前 4 字节分派。
   * SQP6/SQP5 按块流式恢复；更旧格式整份读回后交给 Restore。
   */
  auto RestoreFromFileSqp6(const std::string &path) -> bool;
  auto RestoreFromFileSqp5(const std::string &path) -> bool;
  auto RestoreFromFileLegacy(const std::string &path) -> bool;

  auto SnapshotFormatVersion() const -> std::uint32_t { return 6; }

  std::string db_path_;
  int self_node_;
  std::unique_ptr<StorageEngine> storage_;
  std::vector<SqlCommand> commands_;
  std::unordered_set<std::uint64_t> seen_requests_;
  std::unordered_map<std::string, ClientDedup> dedup_;  // client_id -> 有界去重窗口
  std::uint64_t dedup_window_{kDedupWindow};
  std::uint64_t dedup_expired_total_{0};
  std::unordered_map<std::string, bool> completed_txns_;   // true=committed, false=aborted
  std::unordered_map<std::string, std::string> sessions_;  // client_id -> active txn_id
  bool fenced_{false};
  std::string fence_reason_;
  mutable std::mutex mutex_;
};

}  // namespace bustub::replica
