//===----------------------------------------------------------------------===//
//                         BusTub — src/include/bustub_replica/replica_readiness.h
// 定位：ReplicaApp 级别的 `/readyz` 装配（组合 App 生命周期 + SQL FENCE + Raft 探针，调用唯一判定并注册路由）。
// CONTRACT: ready = 进程存活 + 未 FENCE + Raft 已启动 + 有 leader/可服务；四项全真才 200，否则 503 + 稳定原因。
// WHY: Builder 的 owned-runtime 路径与 tools/replicationd 曾各自手写判定，出现 follower 未选主仍 200、FENCE 节点仍 200 的漂移。
// INVARIANT: FENCE（SQL 持久 FENCE 或安装快照失败 fence）优先于"未选主"；被动模式（start_raft=false）只要求 Start 成功。
// 生命周期：路由回调借用 `ReplicaApp*`；Stop 先停 HTTP 再 Shutdown/reset server，故 HTTP 在跑期间 App/server 都存活。
// 文档：docs/整合/37_未完成项优先级与执行计划.md §2（readyz 语义）。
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
 * 必须在 App Build 完成后、`App::Start()` 启动前调用（与其它路由的注册时机一致）；
 * `http == nullptr`（metrics_port=0）时为空操作。
 */
void InstallReadinessRoute(replication::HttpServer *http, ReplicaApp *app,
                           const SqlCommandStateMachine *sql_state_machine);

}  // namespace bustub::replica
