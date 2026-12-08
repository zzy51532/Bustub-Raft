//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_readiness.h
//
// Identification: src/include/bustub_replica/replica_readiness.h
//
// 方向一 P0-5：ReplicaApp 级别的 `/readyz` 装配（统一判定 + 路由）。
//
// 契约（docs/整合/37 §2 P0-5）：ready = 进程存活 + 未 FENCE + Raft 已启动 + 有 leader/可服务。
//
// 本层职责只有两件：
//   1) 把 `ReplicaApp` 生命周期（`Running()`）+ SQL 状态机 `Fenced()` +
//      `replication::ProbeReplicaServer` 的 Raft 信号组合成
//      `replication::ReadinessInputs`，调用**唯一**判定函数
//      `replication::EvaluateReadiness`（纯函数，replication 层）；
//   2) 注册 `/readyz` 路由（`InstallReadinessRoute`），供 ReplicaBuilder 的
//      owned-runtime 路径与 `tools/replicationd` 两个入口共用——两个入口不允许
//      各自手写 "LeaderId()>=0" / "Fenced()" 判定。
//
// 语义细节（与 readiness.h 的输入一一对应）：
//   - process_alive：能执行 handler 即 true；`/healthz` 恒 200，二者不复用；
//   - fenced：`SqlCommandStateMachine::Fenced()`（持久 FENCE 文件）或
//     Raft `InstallFenced()`（安装快照 WAL reset 失败，重启前不可服务）；
//   - raft_started：主动模式要求 Raft 循环在跑（`ReplicaApp::Running()` 且
//     `RaftStarted()`）；被动模式（`WithStartRaft(false)`，外部 leader 只发
//     AppendEntries）要求 `Start()` 成功即可——被动副本本来就不跑选举循环；
//   - has_leader：`ReplicaServer::LeaderId() >= 0`。
//
// 路由回调捕获 `ReplicaApp*`（不拥有）：`ReplicaApp::Stop()` 的顺序是
// "先停 HTTP、再 Shutdown/reset server"（C15-9），HTTP 在跑期间 App 与 server 都
// 存活，因此指针生命周期安全。
//
//===----------------------------------------------------------------------===//

#pragma once

#include "replication/readiness.h"

namespace bustub::replication {
class HttpServer;
}  // namespace bustub::replication

namespace bustub::replica {

class ReplicaApp;
class SqlCommandStateMachine;

/**
 * 用 ReplicaApp 的实时状态计算 `/readyz` 判定（Builder / replicationd / 单测共用）。
 *
 * @param app                已 Build 的 App；`HasServer()==false`（Stop 之后）视为未启动。
 * @param sql_state_machine  SQL 状态机（非 SQL 模式传 nullptr；nullptr = 无 SQL FENCE 源）。
 * @return                   统一判定结果（200/503 + 稳定 body）。
 */
auto EvaluateReadiness(ReplicaApp &app, const SqlCommandStateMachine *sql_state_machine) -> replication::Readiness;

/**
 * 在 `http` 上注册 `/readyz` 路由（200 `ready`；503 `fenced` / `raft not started` /
 * `no leader`）。
 *
 * 必须在 App Build 之后、`App::Start()` 之前调用（与其它路由的注册时机一致）；
 * `http == nullptr`（metrics_port=0）时为空操作。
 */
void InstallReadinessRoute(replication::HttpServer *http, ReplicaApp *app,
                           const SqlCommandStateMachine *sql_state_machine);

}  // namespace bustub::replica
