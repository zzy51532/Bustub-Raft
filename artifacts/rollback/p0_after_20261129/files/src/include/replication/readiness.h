//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// readiness.h
//
// Identification: src/include/replication/readiness.h
//
// 方向一 P0-5（docs/整合/37 §2 P0-5）：统一 `/readyz` 语义的唯一判定。
//
// 背景：修复前两个入口语义不一致——
//   - `ReplicaBuilder`（owned-runtime，bustub-replica 生产路径）只看 SQL `Fenced()`，
//     follower 还没选主时也返回 200；
//   - `tools/replicationd` 只看 `LeaderId() >= 0`，SQL/安装快照 FENCE 的节点仍可能
//     返回 200。
// 本模块把契约收敛成一条：**进程存活 + 未 FENCE + Raft 已启动 + 有 leader/可服务**
// 全部成立才 ready（200），否则 503 并给出稳定原因。
//
// 分层：
//   - 本文件（replication 层）只做**纯判定**（`EvaluateReadiness`）+ Facade 内部只读
//     探针（`ProbeReplicaServer`，ReplicaServer 的 private friend；不新增任何公有 API，
//     61 兼容 API / 65 公有声明逐字不变）；
//   - `bustub_replica/replica_readiness.h` 把 ReplicaApp 生命周期与 SQL 状态机
//     FENCE 组合成本文件的输入，并注册 `/readyz` 路由；
//   - `ReplicaBuilder` 与 `tools/replicationd` 两个入口都调用同一个
//     `InstallReadinessRoute` / `EvaluateReadiness`，不允许各自手写判定。
//
// 原因优先级（稳定，便于告警分类）：进程不活 > FENCE > Raft 未启动 > 未选主。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>

namespace bustub::replication {

/** `/readyz` 判定失败原因（优先级见文件头）。 */
enum class ReadinessReason : std::uint8_t {
  kReady = 0,           ///< 四项全满足
  kProcessNotAlive = 1, ///< 进程不存活（能执行判定时通常不会出现）
  kFenced = 2,          ///< SQL FENCE 或 Raft 安装快照失败 fence
  kRaftNotStarted = 3,  ///< Raft 服务/选举循环尚未启动（或启动流程未完成）
  kNoLeader = 4,        ///< Raft 服务已启动但没有已知 leader（未选主/被动副本未连上 leader）
};

/** 原因 → 稳定短名（响应体 / 日志 / 测试断言用）。 */
auto ReadinessReasonName(ReadinessReason reason) -> const char *;

/**
 * `/readyz` 的四项输入（全部 true 才 ready）。
 *
 * 纯数据类型，不依赖任何运行时对象：单测可以直接覆盖 16 种组合。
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

  /** 200 = ready；503 = 未就绪（与修复前两个入口的失败码一致，K8s/脚本兼容）。 */
  auto HttpStatus() const -> int { return ready ? 200 : 503; }

  /** 响应体：`ready\n` / `fenced\n` / `raft not started\n` / `no leader\n` / `process not alive\n`。 */
  auto Body() const -> std::string { return std::string(ReadinessReasonName(reason)) + "\n"; }
};

/**
 * 唯一判定函数（Builder 与 replicationd 两个入口、以及单测都走这里）。
 *
 * 纯函数、无锁、无 IO；调用方只负责把运行时状态填进 `ReadinessInputs`。
 */
auto EvaluateReadiness(const ReadinessInputs &inputs) -> Readiness;

class ReplicaServer;

/**
 * Facade 内部只读探针的结果。
 *
 * 只暴露 `/readyz` 需要的三个布尔量；这是 ReplicaServer 的 friend 探针，
 * **不新增 ReplicaServer 公有声明**（tcp_transport.h 的 public 段零改动）。
 */
struct ReplicaProbeResult {
  bool fenced{false};       ///< `RaftNode::InstallFenced()`（安装快照失败 fence）
  bool raft_started{false}; ///< `RaftNode::RaftStarted()`（选举/心跳线程在跑）
  bool has_leader{false};   ///< `LeaderId() >= 0`
};

/**
 * 采集 Facade 的只读就绪信号。
 *
 * 调用方不得在 `ReplicaServer` 已 Shutdown/reset 之后调用（与其它只读 API 同一
 * 生命周期契约：server 存活期间才可用）。探针内部每次只读一个原子量/字段：
 * `RaftStarted()` 与 `InstallFenced()` 是 acquire load，`LeaderId()` 走 Raft 锁，
 * 与 `/readyz` 的低频轮询相称。
 */
auto ProbeReplicaServer(ReplicaServer &server) -> ReplicaProbeResult;

}  // namespace bustub::replication
