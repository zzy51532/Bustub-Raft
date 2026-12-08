//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// raft_read.cpp
//
// Identification: src/replication/raft_read.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S6（49b §3.8）：RaftNode 的读路径（从 raft_node.cpp 拆出）。
// Query 成员函数定义（153 行）逐字搬自拆分前 raft_node.cpp 第 895-1047 行：
//   ReadIndex 心跳 / lease 快路径 / last_applied 等待 / read_index 回填。
// 只改文件位置，不改函数体 / 锁序 / 租约判定 / 回填语义；lease 配置与校验方法留在
// raft_node.cpp（49b §2.3：观测 / 配置 / lease 归 raft_node.cpp）。
//
//===----------------------------------------------------------------------===//

#include "replication/raft_node.h"

#include <atomic>  // NOLINT
#include <chrono>
#include <mutex>   // NOLINT
#include <thread>  // NOLINT
#include <vector>

#include "replication/client_messages.h"
#include "replication/raft_messages.h"
#include "replication/raft_transport.h"
#include "replication/state_machine_host.h"

namespace bustub::replication {

auto RaftNode::Query(const QueryRequest &request) -> QueryReply {
  QueryReply reply;
  // 方向一 C3/C4：安装失败已 fence（内存状态机可能已是新快照、base 未推进）。
  // 不读、不返回任何状态；失败保持 read_index=-1（不得泄漏读点）。
  if (install_fenced_.load(std::memory_order_acquire)) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }
  // T05/C15-6：停机中快速失败——不发 ReadIndex 心跳、不等 2s 的状态机追平。
  if (deps_.stopping != nullptr && deps_.stopping->load()) {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    return reply;
  }
  int term = 0;
  int read_index = 0;
  int last_index = 0;
  int last_term = 0;
  bool lease_fast = false;
  std::vector<int> peers;
  {
    std::scoped_lock lock(latch_);
    reply.term = raft_state_.CurrentTerm();
    reply.leader_id = raft_state_.LeaderId();
    if (request.term > raft_state_.CurrentTerm()) {
      // P0-1：客户端带来的更高任期同样走统一降级（role / lease / committed 一起收口）。
      (void)StepDownLocked(request.term, -1);
      reply.term = raft_state_.CurrentTerm();
    }
    if (raft_state_.RoleValue() != Role::LEADER || deps_.state_machine_host == nullptr ||
        !deps_.state_machine_host->HasStateMachine()) {
      return reply;  // 只有 leader 能给出线性一致读
    }
    if (!current_term_committed_) {
      return reply;  // no-op 还没提交：commit_index 可能不含上一任期已提交的条目
    }
    term = raft_state_.CurrentTerm();
    read_index = commit_index_;
    last_index = log_.LastIndex();
    last_term = log_.LastTerm();
    peers = cluster_ports_;
    // R-INV-14：lease 快路径同样要求安全边界成立（运行期配置改动不能留下"仍有效"的假象）。
    // 方向一 C5：判定统一走 LeaseValidLocked —— 单调钟可注入 + max_clock_drift 到期余量。
    if (LeaseValidLocked()) {
      lease_fast = true;
      lease_reads_total_.Inc();
    }
  }

  // 严格 ReadIndex：在**读时刻**向多数派发一轮空 AppendEntries，确认自己仍是 term 的 leader。
  // lease 有效时走快路径（不发 RPC）；lease 失效/未开启时走回退路径。
  //
  // R-INV-12（心跳语义）：本函数发的空 AppendEntries 把 `prev_log_index` 设成本 leader 当前的
  // 日志末尾、`leader_commit` 设成当前 commit。对日志落后的 follower 它必然回 `x_len/x_term`
  // （success=false）——这条心跳是**任期探针**：只用来确认多数派仍然承认本 term 的 leader，
  // **不要求** follower 已经包含读点条目。因此读点取"多数派确认之后"的 `commit_index_`
  // （下方重新读取），而不是 follower 回包里的任何下标。
  if (peers.size() > 1 && !lease_fast) {
    if (lease_read_enabled_) {
      readindex_fallbacks_total_.Inc();
    }
    if (transport_ == nullptr) {
      reply.term = term;
      return reply;
    }
    int acks = 1;  // 自己
    for (int peer = 0; peer < static_cast<int>(peers.size()); ++peer) {
      // R-INV-13：无效 peer 的唯一判据是"peer == 自己"，不再用端口号 <= 0 当 sentinel
      // （端口合法值/其它 sentinel 会让 quorum 计算静默失效）。
      if (peer == node_id_) {
        continue;
      }
      AppendEntriesRequest heartbeat;
      heartbeat.term = term;
      heartbeat.leader_id = node_id_;
      heartbeat.prev_log_index = last_index;
      heartbeat.prev_log_term = last_term;
      heartbeat.leader_commit = read_index;
      AppendEntriesReply heartbeat_reply;
      if (!transport_->SendAppendEntries(peer, heartbeat, &heartbeat_reply)) {
        continue;
      }
      if (heartbeat_reply.term > term) {
        // 有更高任期：立即退位，读失败。
        std::scoped_lock lock(latch_);
        if (raft_state_.CurrentTerm() < heartbeat_reply.term) {
          // P0-1：统一降级（清票 + 失效 lease + 清 current_term_committed_ + 落盘）。
          (void)StepDownLocked(heartbeat_reply.term, -1);
        }
        reply.term = raft_state_.CurrentTerm();
        reply.leader_id = raft_state_.LeaderId();
        return reply;
      }
      // R-INV-11：严格 ReadIndex 的 ack 条件 = `reply.term == term && reply.success`。
      //   - 旧 term 回包（term 更小）不是"承认本任期领导权"（协议上只依赖实现细节才不出现，
      //     不能把它当 ack，否则被伪造/延迟回包就能骗出一次线性一致读）；
      //   - success=false 表示 follower 没有接受心跳（落后/正在被别的 leader 覆盖），
      //     同样不能算当前 term 的多数派确认。
      if (heartbeat_reply.term != term || !heartbeat_reply.success) {
        continue;
      }
      acks++;
      std::scoped_lock lock(latch_);
      if (peer < static_cast<int>(last_ack_.size())) {
        last_ack_[peer] = MonotonicNow();
      }
    }
    // R-INV-15：quorum 判据统一走同一个 helper（角色/term 也在 helper 内复核，
    // 等价于分别比较 acks 与 role/term，但阈值只有一处定义）。
    std::scoped_lock lock(latch_);
    if (!QuorumAckedInCurrentTermLocked(term, acks) || !current_term_committed_) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    read_index = commit_index_;
  } else if (lease_fast) {
    // lease 在读开始后可能刚好过期/被更高 term 打断：重新确认（同一条 LeaseValidLocked 判据）。
    std::scoped_lock lock(latch_);
    if (raft_state_.CurrentTerm() != term || !LeaseValidLocked()) {
      reply.term = raft_state_.CurrentTerm();
      reply.leader_id = raft_state_.LeaderId();
      return reply;
    }
    read_index = commit_index_;
  }

  // ReadIndex 的等待部分：状态机必须至少应用到读点，否则可能读到旧值。
  // 停机中直接退出等待（失败返回），不让 Shutdown 的 worker join 等满 2s。
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
  while (!(deps_.stopping != nullptr && deps_.stopping->load()) && std::chrono::steady_clock::now() < deadline) {
    if (LastApplied() >= read_index) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  if ((deps_.stopping != nullptr && deps_.stopping->load()) || LastApplied() < read_index) {
    return reply;  // 超时/停机：宁可失败也不返回可能过期的值
  }

  reply.found = deps_.state_machine_host->Query(request.key, &reply.value);
  reply.success = true;
  // 方向一 C3（G11）：把本次线性一致读的 ReadIndex 读点回填给调用方。`QueryReply.read_index`
  // 是 wire 里**已有**的字段（tcp_transport 的编解码早已逐字节包含它），因此本修复不改 wire；
  // 客户端"两步 follower 读"（先向 leader 取 read_index，再让 follower 等 min_apply_index）
  // 依赖它——旧实现只把读点放在局部变量里，客户端拿到 0 就退化成不等待的陈旧读。
  // 失败路径一律保持默认 -1：不得把局部读点/旧读点泄漏给"没读成功"的请求。
  reply.read_index = read_index;
  return reply;
}

}  // namespace bustub::replication
