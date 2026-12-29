//===----------------------------------------------------------------------===//
//                         BusTub replication: SQL replica service
//===----------------------------------------------------------------------===//

#include "bustub_replica/sql_replica_service.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <thread>

#include "bustub_replica/sql_command.h"
#include "replication/log.h"

namespace bustub::replica {
namespace {

auto FirstKeyword(const std::string &sql) -> std::string {
  std::size_t begin = 0;
  while (begin < sql.size() && std::isspace(static_cast<unsigned char>(sql[begin])) != 0) {
    begin++;
  }
  std::size_t end = begin;
  while (end < sql.size() && std::isalpha(static_cast<unsigned char>(sql[end])) != 0) {
    end++;
  }
  std::string keyword{sql.substr(begin, end - begin)};
  std::transform(keyword.begin(), keyword.end(), keyword.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return keyword;
}

}  // namespace

SqlReplicaService::SqlReplicaService(SqlStateMachinePort *state_machine, SqlConsensusPort *consensus,
                                     SqlReplicaOptions options)
    : state_machine_(state_machine), consensus_(consensus), options_(options) {}

void SqlReplicaService::RegisterMetrics(replication::MetricsRegistry *metrics, int node) {
  const auto label = "node=\"" + std::to_string(node) + "\"";
  metrics->RegisterCounter("sql_select_total", label, &metrics_.select_total);
  metrics->RegisterCounter("sql_write_total", label, &metrics_.write_total);
  metrics->RegisterCounter("sql_error_total", label, &metrics_.error_total);
  metrics->RegisterCounter("sql_fence_total", label, &metrics_.fence_total);
  metrics->RegisterCounter("sql_follower_read_total", label, &metrics_.follower_read_total);
  metrics->RegisterCounter("sql_follower_not_ready_total", label, &metrics_.follower_not_ready_total);
  metrics->RegisterCounter("sql_leader_read_index_total", label, &metrics_.leader_read_index_total);
  metrics->RegisterCounter("sql_stale_read_total", label, &metrics_.stale_read_total);
  metrics->RegisterHistogram("sql_request_seconds", label, &metrics_.latency);
}

void SqlReplicaService::Finish(bool ok, bool read_only, const std::chrono::steady_clock::time_point &started) {
  if (ok) {
    if (read_only) {
      metrics_.select_total.Inc();
    } else {
      metrics_.write_total.Inc();
    }
  } else {
    metrics_.error_total.Inc();
  }
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::duration<double>>(std::chrono::steady_clock::now() - started).count();
  metrics_.latency.Observe(elapsed);
}

auto SqlReplicaService::Handle(const replication::SqlRequest &request) -> replication::SqlReply {
  replication::SqlReply reply;
  reply.term = consensus_->Term();
  reply.leader_id = consensus_->LeaderId();
  // request_read_index 是两步读的取读点请求，不执行 SQL；它和只读 SQL 一起按读请求统计。
  const bool read_only = request.request_read_index || IsReadOnlySql(request.sql);
  if (state_machine_->Fenced()) {
    metrics_.fence_total.Inc();
    reply.error = "node fenced: " + state_machine_->FenceReason();
    return reply;
  }
  const auto request_started = std::chrono::steady_clock::now();
  auto finish = [&](bool ok) { Finish(ok, read_only, request_started); };

  if (request.request_txn_status) {
    if (request.txn_id.empty()) {
      reply.error = "txn_id required";
      finish(false);
      return reply;
    }
    reply.success = true;
    reply.txn_id = request.txn_id;
    reply.txn_status = state_machine_->TxnStatus(request.txn_id);
    finish(true);
    return reply;
  }

  const auto keyword = FirstKeyword(request.sql);
  const bool begin_txn = keyword == "BEGIN" || keyword == "START";
  const bool commit_txn = keyword == "COMMIT";
  const bool abort_txn = keyword == "ABORT" || keyword == "ROLLBACK";

  if (begin_txn) {
    if (request.txn_id.empty() || request.client_id.empty()) {
      reply.error = "BEGIN requires client_id and txn_id";
      finish(false);
      return reply;
    }
    if (!state_machine_->BeginSession(request.client_id, request.txn_id)) {
      reply.error = "SESSION_BUSY";
      finish(false);
      return reply;
    }
    SqlCommand txn_command;
    txn_command.origin_node = options_.self_node;
    txn_command.request_id = request.request_id;
    txn_command.client_id = request.client_id;
    txn_command.txn_op = SqlTxnOp::kBegin;
    txn_command.txn_id = request.txn_id;
    const auto payload = txn_command.Encode();
    if (payload.empty()) {
      reply.error = "txn begin encode failed";
      finish(false);
      return reply;
    }
    const auto proposed = consensus_->Propose(payload, INVALID_LSN);
    reply.term = proposed.term;
    reply.leader_id = proposed.leader_id;
    if (!proposed.success) {
      reply.not_leader = true;
      finish(false);
      return reply;
    }
    const auto result = state_machine_->ExecuteLeaderSql(txn_command);
    reply.success = result.ok;
    reply.output = result.output;
    reply.error = result.ok ? "" : result.output;
    reply.txn_id = result.ok ? request.txn_id : "";
    finish(result.ok);
    return reply;
  }

  if (commit_txn || abort_txn) {
    if (request.txn_id.empty() ||
        (!state_machine_->HasTxn(request.txn_id) && !state_machine_->TxnCompleted(request.txn_id)) ||
        (!request.client_id.empty() && !state_machine_->SessionTxn(request.client_id).empty() &&
         state_machine_->SessionTxn(request.client_id) != request.txn_id)) {
      reply.error = "TXN_MISMATCH";
      finish(false);
      return reply;
    }
    SqlCommand txn_command;
    txn_command.origin_node = options_.self_node;
    txn_command.request_id = request.request_id;
    txn_command.client_id = request.client_id;
    txn_command.txn_op = commit_txn ? SqlTxnOp::kCommit : SqlTxnOp::kAbort;
    txn_command.txn_id = request.txn_id;
    const auto payload = txn_command.Encode();
    if (payload.empty()) {
      reply.error = "txn finish encode failed";
      finish(false);
      return reply;
    }
    const auto proposed = consensus_->Propose(payload, INVALID_LSN);
    reply.term = proposed.term;
    reply.leader_id = proposed.leader_id;
    if (!proposed.success) {
      reply.not_leader = true;
      finish(false);
      return reply;
    }
    const auto result = state_machine_->ExecuteLeaderSql(txn_command);
    reply.success = result.ok;
    reply.output = result.output;
    reply.error = result.ok ? "" : result.output;
    finish(result.ok);
    return reply;
  }

  if (!request.txn_id.empty()) {
    if (!state_machine_->HasTxn(request.txn_id) ||
        (!request.client_id.empty() && state_machine_->SessionTxn(request.client_id) != request.txn_id)) {
      reply.error = "TXN_MISMATCH";
      finish(false);
      return reply;
    }
    if (IsReadOnlySql(request.sql)) {
      const auto result = state_machine_->ExecuteLocalSql(request.sql);
      reply.success = result.ok;
      reply.output = result.output;
      reply.error = result.ok ? "" : result.output;
      reply.txn_id = request.txn_id;
      reply.applied_index = static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied()));
      finish(result.ok);
      return reply;
    }
    SqlCommand txn_command;
    txn_command.origin_node = options_.self_node;
    txn_command.request_id = request.request_id;
    txn_command.client_id = request.client_id;
    txn_command.txn_id = request.txn_id;
    txn_command.sql = request.sql;
    const auto payload = txn_command.Encode();
    if (payload.empty()) {
      reply.error = "txn sql encode failed";
      finish(false);
      return reply;
    }
    const auto proposed = consensus_->Propose(payload, INVALID_LSN);
    reply.term = proposed.term;
    reply.leader_id = proposed.leader_id;
    if (!proposed.success) {
      reply.not_leader = true;
      finish(false);
      return reply;
    }
    const auto result = state_machine_->ExecuteLeaderSql(txn_command);
    reply.success = result.ok;
    reply.output = result.output;
    reply.error = result.ok ? "" : result.output;
    reply.txn_id = request.txn_id;
    finish(result.ok);
    return reply;
  }

  // 两步读的第 1 步：只向共识层取读点并返回 read_index/applied_index，不执行 SQL；
  // 客户端拿这个读点后再做第 2 步的 follower 读。
  if (request.request_read_index) {
    const auto query_reply = consensus_->Query();
    reply.term = query_reply.term;
    reply.leader_id = query_reply.leader_id;
    reply.success = query_reply.success;
    reply.read_index = static_cast<std::uint64_t>(std::max(0, query_reply.read_index));
    reply.applied_index = static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied()));
    if (!query_reply.success) {
      reply.not_leader = !query_reply.found;
    }
    finish(query_reply.success);
    return reply;
  }

  if (IsReadOnlySql(request.sql)) {
    // Follower 读不走共识读：min_apply_index>0 时轮询等待本地 apply 追平
    // （最多 2 秒，每 10 ms 一次），超时返回 not_ready；未给读点则本地执行并标 stale。
    const bool follower_policy =
        request.read_policy == replication::SqlReadPolicy::kFollowerReadIndex || request.min_apply_index > 0;
    if (follower_policy) {
      if (request.min_apply_index > 0) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied())) < request.min_apply_index &&
               std::chrono::steady_clock::now() < deadline) {
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      }
      if (request.min_apply_index > 0 &&
          static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied())) < request.min_apply_index) {
        reply.not_ready = true;
        reply.applied_index = static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied()));
        reply.error = "follower not caught up";
        metrics_.follower_not_ready_total.Inc();
        finish(false);
        return reply;
      }
      if (request.min_apply_index > 0) {
        reply.read_index = request.min_apply_index;
      }
      const auto result = state_machine_->ExecuteLocalSql(request.sql);
      reply.success = result.ok;
      reply.output = result.output;
      reply.error = result.ok ? "" : result.output;
      reply.applied_index = static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied()));
      reply.txn_id = state_machine_->CurrentTxnId();
      if (request.min_apply_index > 0 && result.ok) {
        metrics_.follower_read_total.Inc();
      } else if (result.ok) {
        reply.stale = true;
        metrics_.stale_read_total.Inc();
      }
      finish(result.ok);
      return reply;
    }

    // 显式旧读：不取 ReadIndex，直接执行本地状态机并在回复中标记 stale。
    if (request.read_policy == replication::SqlReadPolicy::kLeaderStale) {
      const auto result = state_machine_->ExecuteLocalSql(request.sql);
      reply.success = result.ok;
      reply.output = result.output;
      reply.error = result.ok ? "" : result.output;
      reply.stale = true;
      reply.applied_index = static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied()));
      reply.txn_id = state_machine_->CurrentTxnId();
      metrics_.stale_read_total.Inc();
      finish(result.ok);
      return reply;
    }

    // Query 返回后复核领导权和 term：等待期间本节点可能已被新 leader 取代；
    // 过期的读点不能当作当前 leader 的成功读。
    const auto query_reply = consensus_->Query();
    if (!query_reply.success || !consensus_->IsLeader() || consensus_->Term() != query_reply.term) {
      reply.term = query_reply.term;
      reply.leader_id = query_reply.leader_id;
      reply.not_leader = true;
      reply.error = "read index unavailable";
      finish(false);
      return reply;
    }
    reply.read_index = static_cast<std::uint64_t>(std::max(0, query_reply.read_index));
    const auto result = state_machine_->ExecuteLocalSql(request.sql);
    reply.success = result.ok;
    reply.output = result.output;
    reply.error = result.ok ? "" : result.output;
    reply.applied_index = static_cast<std::uint64_t>(std::max(0, consensus_->LastApplied()));
    reply.txn_id = state_machine_->CurrentTxnId();
    if (result.ok) {
      metrics_.leader_read_index_total.Inc();
    }
    finish(result.ok);
    return reply;
  }
  SqlCommand command;
  command.origin_node = options_.self_node;
  command.request_id = request.request_id;
  command.client_id = request.client_id;
  command.sql = request.sql;
  const auto payload = command.Encode();
  if (payload.empty()) {
    reply.error = "sql command encode failed";
    return reply;
  }
  const auto proposed = consensus_->Propose(payload, INVALID_LSN);
  reply.term = proposed.term;
  reply.leader_id = proposed.leader_id;
  if (!proposed.success) {
    reply.not_leader = true;
    finish(false);
    return reply;
  }
  const auto result = state_machine_->ExecuteLeaderSql(command);
  reply.success = result.ok;
  reply.output = result.output;
  reply.error = result.ok ? "" : result.output;
  reply.txn_id = state_machine_->CurrentTxnId();
  finish(result.ok);
  // Propose 已返回成功但本机 leader 执行失败：本机已被 FENCE，不能向客户端报成功；
  // 再尝试提交一条 kFence 日志，让 follower 按同一日志顺序也进入 FENCE。
  if (!result.ok) {
    SqlCommand fence;
    fence.kind = SqlCommandKind::kFence;
    fence.origin_node = options_.self_node;
    fence.request_id = request.request_id;
    fence.sql = result.output;
    const auto fence_payload = fence.Encode();
    if (!fence_payload.empty()) {
      (void)consensus_->Propose(fence_payload, INVALID_LSN);
    }
  }
  return reply;
}

}  // namespace bustub::replica
