//===----------------------------------------------------------------------===//
//                         BusTub — src/include/replication/replica_probe.h
// 定位：`/readyz` 的 Facade 内部只读探针（ReplicaServer 的 friend class，结果是纯数据）。
// WHY: P0-5 的探针原先是 friend 自由函数声明在 tcp_transport.h 私有段、实现留在 readiness.cpp，
//      纯判定层因此反向 include 640 行的 Facade 头；P2-2a（49c §3 方案 A2）把它收敛到独立文件，
//      依赖方向变为 probe → transport，且**不新增 ReplicaServer 公有 API**（61 兼容 API 冻结）。
// CONTRACT: 只能在 ReplicaServer 存活期间调用（与其它只读 API 同一生命周期契约：
//      server 已 Shutdown/reset 之后不可用）；每次 Collect() 只读原子量/字段，不改变任何状态。
// 文档：docs/整合/_drafts/49c_readability_p2.md §3；`/readyz` 语义见 replication/readiness.h。
//===----------------------------------------------------------------------===//

#pragma once

namespace bustub::replication {

class ReplicaServer;

/**
 * Facade 内部只读探针的结果。
 *
 * 只暴露 `/readyz` 需要的三个布尔量；纯数据类型，不依赖任何运行时对象。
 */
struct ReplicaProbeResult {
  bool fenced{false};        ///< `RaftNode::InstallFenced()`（安装快照失败 fence）
  bool raft_started{false};  ///< `RaftNode::RaftStarted()`（选举/心跳线程在跑）
  bool has_leader{false};    ///< `LeaderId() >= 0`
};

/**
 * ReplicaServer 的只读探针（ReplicaServer 的 friend class；不新增任何公有 API）。
 *
 * `Collect()` 内部每次只读一个原子量/字段：`RaftStarted()` 与 `InstallFenced()` 是
 * acquire load，`LeaderId()` 走 Raft 锁，与 `/readyz` 的低频轮询相称。
 */
class ReplicaProbe {
 public:
  /** 绑定 ReplicaServer 作只读探针；不注册回调、不改变服务状态。 */
  explicit ReplicaProbe(ReplicaServer &server) : server_(server) {}

  /** 采集 Facade 的三个只读就绪信号。 */
  auto Collect() const -> ReplicaProbeResult;

 private:
  ReplicaServer &server_;
};

/** 兼容入口：等价于 `ReplicaProbe(server).Collect()`（现调用方零改动）。 */
auto ProbeReplicaServer(ReplicaServer &server) -> ReplicaProbeResult;

}  // namespace bustub::replication
