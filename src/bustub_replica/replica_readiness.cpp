//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_readiness.cpp
//
// Identification: src/bustub_replica/replica_readiness.cpp
//
// 方向一 P0-5：ReplicaApp 级别 `/readyz` 装配实现（统一判定 + 路由注册）。
// 契约与语义见 replica_readiness.h 文件头。
//
//===----------------------------------------------------------------------===//

#include "bustub_replica/replica_readiness.h"

#include "bustub_replica/replica_app.h"
#include "bustub_replica/sql_state_machine.h"
#include "replication/http_server.h"
#include "replication/replica_probe.h"

namespace bustub::replica {

namespace {

/** 把 App 的实时状态翻译成 `ReadinessInputs`（唯一组装点）。 */
auto CollectReadinessInputs(ReplicaApp &app, const SqlCommandStateMachine *sql_state_machine)
    -> replication::ReadinessInputs {
  replication::ReadinessInputs inputs;
  // 能执行到这里 = 进程存活（HTTP 线程在跑）；`/healthz` 恒 200 单独表达同一事实。
  inputs.process_alive = true;
  if (!app.HasServer()) {
    // Stop 之后 server 已 reset：进程活着，但 Raft 服务/loop 均不再可服务。
    inputs.raft_started = false;
    return inputs;
  }
  const auto probe = replication::ProbeReplicaServer(app.Server());
  inputs.fenced = (sql_state_machine != nullptr && sql_state_machine->Fenced()) || probe.fenced;
  // 主动模式：必须 Start 全流程成功且选举/心跳循环在跑；
  // 被动模式（start_raft=false）：Start 成功即"Raft 入站服务已启动"，不要求选举循环。
  inputs.raft_started = app.Running() && (probe.raft_started || !app.Deps().start_raft);
  inputs.has_leader = probe.has_leader;
  return inputs;
}

}  // namespace

auto EvaluateReadiness(ReplicaApp &app, const SqlCommandStateMachine *sql_state_machine) -> replication::Readiness {
  return replication::EvaluateReadiness(CollectReadinessInputs(app, sql_state_machine));
}

void InstallReadinessRoute(replication::HttpServer *http, ReplicaApp *app,
                           const SqlCommandStateMachine *sql_state_machine) {
  if (http == nullptr || app == nullptr) {
    return;
  }
  http->Route("/readyz", [app, sql_state_machine]() {
    const auto readiness = EvaluateReadiness(*app, sql_state_machine);
    return replication::HttpResponse{readiness.HttpStatus(), readiness.Body()};
  });
}

}  // namespace bustub::replica
