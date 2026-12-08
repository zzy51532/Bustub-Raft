//===----------------------------------------------------------------------===//
//                         BusTub — src/include/replication/readiness.h
// 定位：`/readyz` 的唯一判定（纯函数 `EvaluateReadiness`），Builder 与 replicationd 共用。
// WHY: 两个入口曾各自手写判定，出现 follower 未选主仍 200、FENCE 节点仍 200 的语义漂移；收敛后不再分叉。
// CONTRACT: 进程存活 + 未 FENCE + Raft 已启动 + 有 leader/可服务，四项全真才 200，否则 503 + 稳定原因。
//      失败原因优先级固定：进程不活 > FENCE > Raft 未启动 > 未选主（便于告警分类）。
// 分层：本层只做纯判定（输入是纯数据）；`/readyz` 的 Facade 只读探针独立在 `replication/replica_probe.h`
//      （P2-2a，ReplicaServer 的 friend class），本层不再依赖 `tcp_transport.h`；
//      App 生命周期组合与路由注册在 `bustub_replica/replica_readiness.h`。
// 文档：docs/整合/37_未完成项优先级与执行计划.md §2。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace bustub::replication {

/** `/readyz` 判定失败原因（优先级见文件头）。 */
enum class ReadinessReason : std::uint8_t {
  kReady = 0,            ///< 四项全满足
  kProcessNotAlive = 1,  ///< 进程不存活（能执行判定时通常不会出现）
  kFenced = 2,           ///< SQL FENCE 或 Raft 安装快照失败 fence
  kRaftNotStarted = 3,   ///< Raft 服务/选举循环尚未启动（或启动流程未完成）
  kNoLeader = 4,         ///< Raft 服务已启动但没有已知 leader（未选主/被动副本未连上 leader）
};

/** 原因 → 稳定短名（响应体 / 日志 / 测试断言用）。 */
auto ReadinessReasonName(ReadinessReason reason) -> const char *;

/**
 * `/readyz` 的四项输入（全部 true 才 ready）。
 *
 * WHY: 判据收敛为四个布尔量——进程存活 / FENCE / Raft 已启动 / 有 leader——单测可穷举
 * 16 种组合，线上也能按同一优先级归因；纯数据类型不依赖任何运行时对象。
 */
struct ReadinessInputs {
  /** 进程存活：能执行 HTTP handler 即 true（`/healthz` 恒 200 的语义边界）。 */
  bool process_alive{true};
  /** 未 FENCE：SQL 状态机 FENCE 或 Raft 安装快照失败 fence。 */
  bool fenced{false};
  /**
   * Raft 已启动：
   *   - 主动模式（start_raft=true）= 选举/心跳循环正在运行；
   *   - 被动模式（start_raft=false，外部 leader 只发 AppendEntries）= ReplicaApp::Start
   *     全流程成功即可（被动副本本来就不跑选举循环，不能因此永远不 ready）。
   */
  bool raft_started{false};
  /** 有 leader/可服务：`LeaderId() >= 0`（主动/被动副本都靠 Raft 学习到 leader）。 */
  bool has_leader{false};
};

/** 统一判定结果：ready / 原因 / HTTP 状态码 / 稳定响应体。 */
struct Readiness {
  bool ready{false};
  ReadinessReason reason{ReadinessReason::kProcessNotAlive};

  /** 200 = ready；503 = 未就绪（与既有入口的失败码一致，K8s/脚本兼容）。 */
  auto HttpStatus() const -> int { return ready ? 200 : 503; }

  /** 响应体：`ready\n` / `fenced\n` / `raft not started\n` / `no leader\n` / `process not alive\n`。 */
  auto Body() const -> std::string { return std::string(ReadinessReasonName(reason)) + "\n"; }
};

/**
 * 唯一判定函数（Builder 与 replicationd 两个入口、以及单测都调用它）。
 *
 * 纯函数、无锁、无 IO；调用方只负责把运行时状态填进 `ReadinessInputs`。
 */
auto EvaluateReadiness(const ReadinessInputs &inputs) -> Readiness;

}  // namespace bustub::replication
