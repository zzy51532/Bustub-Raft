# ReplicaApp：启动、停止与生命周期

> 对应实现：[replica_app.h](../src/include/bustub_replica/replica_app.h)、[replica_app.cpp](../src/bustub_replica/replica_app.cpp)。
>
> 本文承接原先放在 `ReplicaApp` 类注释中的完整启动/停止顺序和所有权契约；头文件只保留摘要和本文链接。内容已按 2026-12-29 的当前实现核对。

## 1. 定位与对象边界

`ReplicaApp` 是 SQL 复制服务的 composition root：`ReplicaBuilder` 把已装配好的 `ReplicaServer` 交给它，由它统一管理启动顺序、失败回滚、外部线程停止与资源所有权。

- **借用视图** `ReplicaAppDependencies`：`state_machine`、`storage_engine`、`transport`、`snapshot_store`/`snapshot_file`、`hard_state`、外部 `metrics`、`http`、`sql_state_machine`、`sql_handler` 捕获的对象均由调用方保证活过 App（借用）；`WithOwnedRuntime()` 路径下，这些借用指针指向 App 自己的 `owned_runtime_`，由 App 保证它们晚于 `server_` 析构。
- **App 自有**：`ReplicaServer`（由 Builder 移交）、未显式提供外部 registry 时自建的 `MetricsRegistry`、`txn_monitor_` 线程，以及 `ReplicaOwnedRuntime` 内的 WAL/快照/transport/HTTP/SQL 服务。
- `metrics` 有两种来源：非空 = 外部 registry，Build 阶段已完成注册，App 不拥有；空 = App 自建，在 `Start()` 的阶段 4 注册。

## 2. 状态与一次性约束

- `Start()` 只能从 `kReady` 成功一次；其他状态（`kRunning`/`kStopped`/`kFailed` 等）一律拒绝并在 `error` 写入原因（`error` 可为 `nullptr`）。
- `kReady` 但没有 `server_` 时进入 `kFailed`；`Start()` 任一步失败或抛异常时，执行逆序回滚并进入 `kFailed`。
- 成功时进入 `kRunning`。`Stop()` 完成后进入 `kStopped`；`kStopped` 和 `kFailed` 都是终态，**不可再次 `Start()`**。
- `Start()`/`Stop()` 由 `lifecycle_latch_` 串行化；`Stop()` 幂等，重复调用或未启动就调用都安全。**禁止在 App 自己的线程中调用 `Stop()`**。

## 3. `Start()` 的固定顺序

`Start()` 的步骤及条件如下：

1. **前置检查与状态**：检查 `State() == kReady`、`server_ != nullptr`，进入 `kStarting`。若配置了 WAL timeline 路径，会先记录 `wal_timeline_config` 事件；该旁路事件失败或未启用不影响启动。
2. **`server_->Start()`**：建立监听/accept 路径；失败则回滚并进入 `kFailed`，错误写入绑定端口失败。
3. **`server_->StartRaft()`**：仅当 `deps_.start_raft == true` 时启动 Raft 循环；被动副本（外部 leader，仅接收 AppendEntries）设置为 `false`，不启动选举/心跳线程。该步骤没有失败返回路径，停机由 `server_->Shutdown()` 负责。
4. **`http->Start()`**：仅当 `deps_.http != nullptr`；失败则回滚并进入 `kFailed`。
5. **`server_->SetMetrics(deps_.metrics)`**：只调用一次；若 `metrics_registered_` 已为真或 `deps_.metrics == nullptr` 则跳过。外部 registry 在 Build 阶段已注册；自建 registry 在此阶段注册。该调用属于既有生命周期的一部分，因此 App 内部局部屏蔽了 `SetMetrics` 的弃用警告。
6. **归档调度器指标注册**：若 `archive_coordinator_ != nullptr` 且 `deps_.metrics != nullptr`，调用 `RegisterMetrics(deps_.metrics)`；必须在 `archive_coordinator_->Start()` 之前，保证从第一轮归档开始 `/metrics` 就能看到计数。该注册自身幂等，外部/自建 registry 两种分支都会接入。
7. **SQL 事务监控线程**：仅当 `config_.state_machine == "sql"` 且 `deps_.sql_state_machine != nullptr` 时调用 `StartTxnMonitor()`；线程以 100 ms 轮询，切主时中止旧事务。线程构造失败则回滚并进入 `kFailed`。
8. **归档调度器**：若 `archive_coordinator_ != nullptr`，最后调用 `archive_coordinator_->Start(error)`；失败则回滚并进入 `kFailed`。没有配置协调器时跳过。
9. 全部成功后将状态置为 `kRunning`。

固定顺序的原因：**依赖先启动、消费者后启动**——归档线程最后启动（它借用的 service/store 已就绪），HTTP 在 `server_` 之前停止（避免外部探针读到半关闭状态）。任一阶段失败或抛出异常时，失败路径与析构路径复用同一套清理逻辑，App 不会停在半启动状态。

## 4. `RollbackStart()` 的逆序回滚

`RollbackStart()` 是 `noexcept`，供启动失败/异常路径调用，按启动的逆序关闭已启动部分：

1. 如果 `archive_coordinator_ != nullptr`：调用 `archive_coordinator_->Stop(false)`（丢弃排队项，不跑最后一轮扫描，等待当前工作项结束）；
2. `StopTxnMonitor()`；
3. 如果 HTTP 已启动且 `deps_.http != nullptr`：调用 `http->Stop()`；
4. 如果 `server_ != nullptr`：调用 `server_->Shutdown()`。

回滚路径不执行 `server_.reset()`；server 对象保留到 `Stop()` 或析构阶段再释放。回滚过程中的任何异常都被吞掉，不能从 `noexcept` 路径逃逸。

## 5. `Stop()`、`Shutdown()` 与析构

`Stop()` 的顺序固定为：

1. 持 `lifecycle_latch_`；如果状态已经是 `kStopped` 直接返回；否则置为 `kStopping`。
2. **归档调度器**（若存在）：`archive_coordinator_->Stop(true)`（flush：排空队列、执行最后一轮扫描后 join）。它在析构顺序上先于 `archive_service_`，并且必须在 `server_` 之前停止。
3. **事务监控（txn monitor）**：`StopTxnMonitor()` 置停止标志并 join；必须在 `server_` 之前，因为线程会调用 `server_->GetRole()`/`Propose()`。
4. **HTTP**（若已启动且非空）：`http->Stop()`；必须在 `server_` 之前，且 registry 生命周期必须包住 server。
5. **ReplicaServer**：调用 `server_->Shutdown()`（停止 Raft/accept/worker/WalWriter），随后 `server_.reset()`；依赖对象此时仍存活。
6. 状态置为 `kStopped`，之后不可再 `Start()`。

`Shutdown()` 只是 `Stop()` 的兼容别名。`Stop()` 幂等；`Stop` 不可在 App 自己的线程内同步调用。

**析构函数**是 RAII 兜底：先调用 `Stop()`，再调用 `StopTxnMonitor()`，最后若 `server_ != nullptr` 则再次 `server_->Shutdown()` 并 `server_.reset()`。这覆盖了 `kNew`/`kBuilding` 等尚未交给调用方的对象，以及 Stop 中途异常时的残留资源。

## 6. 成员声明顺序与析构逆序

### 6.1 `ReplicaApp` 的成员

对生命周期有影响的成员按声明顺序为：

`config_` → `wal_timeline_path_` → `deps_` → `owned_metrics_` → `owned_runtime_` → `owned_object_store_` → `archive_service_` → `archive_coordinator_` → `server_` → `txn_monitor_`。

其后的 `state_`、`txn_monitor_stop_`、`metrics_registered_`、`http_started_`、`lifecycle_latch_` 为状态/同步成员，不拥有需要依赖顺序的资源（逆序析构时最先处理）。

C++ 按声明逆序析构，因此**析构顺序从先到后**为：

1. `txn_monitor_`（最先；Stop 已 join）；
2. `server_`（`ReplicaServer` 先于它借用的 runtime/对象存储/归档服务/指标等销毁）；
3. `archive_coordinator_`（借用 `archive_service_`，必须先于它析构；Stop 已先停）；
4. `archive_service_`（借用 `owned_object_store_`，必须先于存储析构）；
5. `owned_object_store_`；
6. `owned_runtime_`（WAL/快照/transport/HTTP/SQL 服务；必须晚于 `server_` 销毁）；
7. `owned_metrics_`（registry 的生命周期必须包住 `server_` 与 runtime 的 getter）；
8. `deps_`（借用视图，无所有权）；
9. `wal_timeline_path_`；
10. `config_`。

因此**成员声明顺序不可随意调整**；确需调整时，必须同步核对本节、各成员行内注释以及 `ReplicaOwnedRuntime` 的内部顺序。

### 6.2 `ReplicaOwnedRuntime` 的内部顺序

声明顺序为：`state_machine` → `storage_engine` → `snapshot_store` → `hard_state` → `tcp_transport` → `faulty_transport` → `dynamic_transport` → `http` → `sql_consensus` → `sql_service`。

析构按逆序：`sql_service` 最先（它借用 `state_machine` 与 `sql_consensus`）；之后依次是 `sql_consensus`、`http`、各 transport、`hard_state`、`snapshot_store`、`storage_engine`；`state_machine` 最后析构。`owned_runtime_` 必须晚于 `server_` 析构（`WithOwnedRuntime` 路径下 `deps_` 中的借用指针指向这里）；其中 `http` 会在 `owned_metrics_` 之前析构（registry 生命周期包住 HTTP 服务及其 getter）。该结构的成员声明顺序同样是**析构逆序契约**，不可随意调整。

## 7. `Run()` 的补充说明

`Run()` 负责 main 的三种运行模式（one-shot / interactive / serve）：要求状态为 `kRunning` 且 `state_machine == "sql"`，否则返回 2 并打印原因；one-shot 返回 0/1/2；interactive 返回最后一条语句的退出码；serve 阻塞到外部 `Stop()` 后返回 0。`Run()` 在调用线程同步执行；除 serve 的 `Running()` 轮询外，不要与 `Stop()` 并发（Stop 最后会 reset `server_`，main 的用法是 Run 阻塞、进程退出）。
