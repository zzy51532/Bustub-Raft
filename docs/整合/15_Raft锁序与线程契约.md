# 15 Raft 锁序与线程契约（S4/S5 迁移前基线）

> **文档编号**：15（接续 [14_Phase4已完模块审核.md](14_Phase4已完模块审核.md)）
>
> **代码基线**：2026-11-26 / 27 的当前工作区（本仓不是 git 仓库，无法用 commit 锚定）。
> 核心文件与体量：`src/include/replication/tcp_transport.h`（650 行）、`src/replication/tcp_transport.cpp`（3423 行）、
> `state_machine_host.h/.cpp`（44/60 行）、`snapshot_service.h/.cpp`（102/346 行）。
> 本文所有行号都基于这一版；doc12/doc13 的行号在多数函数上比当前基线**早 10~20 行**（上游删掉了快照死字段），引用时以本文为准（差异见 §9.1）。
>
> **范围**：Raft 复制层的互斥量清单、加锁顺序、释放后重取路径、线程模型、已知 ABBA/自锁/竞态风险，
> 以及 **S4（状态/锁迁入）/S5（算法方法迁移）必须保持的 10 条契约** 与验收测试。
> 不涉及 SQL 状态机内部、`ReplicatedWal` 测试 harness 的第二套 Raft 实现、BusTub 内核锁。
>
> **本文只做文档，不改任何 `.h/.cpp`。** 文中的"现状 ✅/⚠/❌"是 2026-11-26 代码的静态审查结论；
> 凡是"建议修"都标注了应落在 S4a / S4b / S5b 的哪个 commit 边界。

---

## 0.0 Phase 4 最终状态回填（2026-11-27 20:40）

> 本文写于 Phase 4 执行前（2026-11-26），正文的"现状 / 未完成 / NO-GO"均为**当时快照**，不再是当前状态。
> Phase 4 的 RaftNode 拆分已于 2026-11-27 18:32 完成，19:51 全量 CI PASS；本节按最终状态回填，
> 与正文冲突时以本节与 [`20_Phase4完成报告.md`](20_Phase4完成报告.md) 为准。

| 项 | 最终状态 |
|---|---|
| S4a / S4b（`RaftCore` 聚合、所有权迁入 `RaftNode`） | ✅ 完成（R4b_after 16:21；证据 `artifacts/ci/t08_s4b`） |
| S5a（观测 / 配置 / lease） | ✅ 完成（16:45；`artifacts/ci/t10_s5a`） |
| S5b（持久化 / commit / apply / 日志 GC / v1 安装 / 恢复） | ✅ 完成（17:06；`artifacts/ci/t11_s5b`） |
| S5c（follower 入站 Vote / AppendEntries） | ✅ 完成（17:20；`artifacts/ci/t12_s5c`） |
| S5d（leader 循环 / 客户端路径 / Raft 线程启停） | ✅ 完成（17:44；`artifacts/ci/t13_s5d`） |
| S5e（删除 Facade 的 `raft_core_` 别名，19 个访问器 / 命令） | ✅ 完成（18:16；`artifacts/ci/t14_s5e`） |
| S6（`RaftCore` 解散 + friend / 私有转发删除 + 61 API 定版） | ✅ 完成（R6_after 18:32；`artifacts/ci/t16_s6`） |
| 最终文件行数 | `raft_node.h` **599** / `raft_node.cpp` **1557** / `tcp_transport.h` **660** / `tcp_transport.cpp` **2463**（合计 **5279**） |
| ReplicaServer 兼容公有 API | **61 个**（65 条声明含 ctor/dtor/拷贝禁止项；公有段去注释在 S6 前后逐字不变） |
| 单锁 / 单状态 | `RaftNode` 独占 **40 个** Raft 状态 / 锁 / 指标字段；全仓唯一 Raft 状态锁 `latch_`（沿用原 mutex 对象）；`RaftState` 单一真相；`ReplicaServer` 的 Raft 状态字段 = **0** |
| 测试 / coverage | 全量 CI **14/14 PASS**；**38 个 CI target / 213 用例**（base/ASan/TSan/UBSan 四构建 = 852 次执行，0 失败）；TSan **0 races**、ASan/UBSan/Valgrind **0**；coverage **79.9% 行（4264/5335）/ 92.0% 函数（389/423）** |

> **对本文的直接影响**：本文的 10 条 C15 契约已在 T05 以文件头段落形式落到 `tcp_transport.h`
> （C15-1…C15-10，`grep "C15-" src/include/replication/tcp_transport.h` 可复核），`raft_node.h` 字段注释
> 同步引用；S5a–S5e 每一步都做了 token 级等价校验（S5c/S5d/S5e 的 `verify_move.py` / `verify_*` 日志）。
> 文中"`apply_mutex_` 不存在 / `apply_latch_` 2 处"等 00:19 语句已被 T04 修复与后续迁移取代；
> 最终锁清单、锁序与"释放后重取"结构不变，证据见 `artifacts/ci/t14_s5e`、`t16_s6`。

## 0. 结论摘要

### 0.1 五条一句话结论

1. **锁的偏序目前是成立的，但只存在于 `tcp_transport.cpp` 的 93 处 `std::scoped_lock`（另加 `snapshot_service.cpp` 10 处、`state_machine_host.cpp` 8 处）的函数体里，头文件没有任何一处写清**
   （P0-2 新增的 `log_append_latch_` 连 doc13 的 §1.1 锁表都没收录）。S4a/S4b 的机械搬迁只要把某一段临界区包大一圈，
   就会从"能跑"直接变成"死锁"，且 Windows 上没有 TSan、现场只能看到挂起。
2. **当前唯一仍然活着的真实 ABBA 是 `SetMetrics` 与 `/metrics` scrape 的 registry ↔ `latch_` 交叉**
   （`tcp_transport.cpp:1664-1683` + `metrics.cpp:83-84` + `http_server.cpp:195-203`）；触发窗口在
   `bustub-replica/main.cpp:271-287`（先起 HTTP 再 `SetMetrics`）是真实存在的。
3. **`ReplicateOnce` 持 `latch_` 调 `SendToPeer` 是本项目第一号自锁红线**。当前代码是"锁外发送"
   （`tcp_transport.cpp:2068-2097` 的临界区在 2097 结束，快照发送循环在 2133-2138），**这是靠结构而不是靠类型保证的**；
   `SendToPeer` 内部会经 `SnapshotContext` 回调重入 `latch_`，而且每块 RPC 的默认 socket 超时是 3s。
4. **真正还没被锁覆盖的两条正确性缺口不是"死锁"而是"并发写状态"**：
   `R-SNAP-01`（v2 分块安装全程不碰 `apply_latch_`，可与 `Apply()` 交错）与
   `R-SNAP-10/R-INV-08`（`ApplyCommitted` 的"锁内取区间→锁外 Apply→锁内推进"没有 `apply_mutex_`，
   可并发重复 apply；`TakeSnapshot` 的标号与内容可能错位）。S5b 前必须拍板，不能在迁移时"顺手修"。
5. **S4/S5 的验收口径必须落在 Linux/WSL**：TSan 只在 Linux 可用；`multi_node_test`/`prevote_test`/分块快照集群用例
   是 POSIX-only；Windows 上 `chunked_snapshot_test` 有已知红（`B9`）。Windows 全绿不能作为 S4 的门禁。

### 0.2 与 S4/S5 门禁的关系

| 决策点 | 本文提供什么 | 还缺什么 |
|---|---|---|
| S4a（`RaftCore` 聚合 + 锁/字段同 commit） | 锁对象清单（§2）、偏序矩阵（§3）、释放后重取结构（§4） | B1：死字段/恒 0 指标已清（S3 完成），但 `SetMetrics` ABBA 未修 |
| S4b（所有权转给 `RaftNode`） | 线程所有权/生命周期契约（§5.5、C15-6） | `lifecycle_latch_` 还没落地（`R-TH-01/02`） |
| S5b（Apply/install 迁移） | 回调锁上下文（§3.4）、`apply_mutex_` 决策边界（C15-5） | `R-SNAP-01/04/07/10` 需先修，否则等于把隐式竞态搬进新类 |
| S5c/S5d（复制/Propose/Query 迁移） | 9 条"锁外调用/释放后重取"结构（§4）、阻塞上限（§5.3） | `ReplicateOnce` 的快照发送若挪进锁内即自锁（§6.2） |

---

## 1. 代码基线与对象/线程全景

### 1.1 参与对象

| 对象 | 定义 | 在锁序中的角色 |
|---|---|---|
| `ReplicaServer` | `tcp_transport.h:191-528` | Raft 状态的**唯一真相宿主**（`RaftState` + `LogStore` + commit/apply/peer 进度），5 把自有互斥量 |
| `TcpTransport` | `tcp_transport.h:531-648` | 出站 RPC 客户端；per-peer `locks_[N]` + `fault_latch_`，**无自有线程** |
| `StateMachineHost` | `state_machine_host.h:21-42` | 状态机叶子锁；只被 `apply_latch_`/`take_latch_`/`stage_latch_` 的外层包裹 |
| `SnapshotService` | `snapshot_service.h:55-100` | 快照 take/send/install；3 把锁：`take_latch_`/`snapshot_stage_latch_`/`send_latch_` |
| `WalWriter`（相邻） | `wal_writer.h:46-108` | 组提交 IO 线程，`Append` 阻塞到 fsync；被 `log_append_latch_`/`apply_latch_`/`take_latch_` 在锁内调用 |
| `SnapshotStore`（相邻） | `snapshot_store.h:40-94` | 世代目录；`SaveFromFile` 持自身 `latch_` 做文件 IO + fsync + rename |
| `MetricsRegistry`/`HttpServer`（相邻） | `metrics.h:83-96`、`http_server.h:31-64` | `Render` 持 registry 锁回调 gauge；HTTP handler 在 `latch_` 内执行 |
| `RaftNode`（S2 骨架） | `raft_node.h` | 目前**无锁、无线程**；头文件已写"未来唯一 Raft 锁"约定，S4 才接线 |

### 1.2 线程全景（速览；详细见 §5）

```text
                       ┌────────────────────────────── 进程（replicationd / bustub-replica / 测试）
                       │
  主线程 ──启动/配置──▶ ReplicaServer
                       │   ├─ thread_        ← ServeLoop（accept，20ms 轮询）
                       │   │    └─ workers_[N] ← 每条连接一个 worker（ServeConnection）
                       │   ├─ raft_thread_   ← RaftLoop（10ms：CheckQuorum / 心跳→ReplicateOnce / 超时→StartElection）
                       │   └─ 外部线程：WalWriter IO 线程、HttpServer 线程、自动快照线程（replicationd）、
                       │              txn_monitor（bustub-replica）、测试/raftctl 调用线程
                       │
  TcpTransport（无线程，共享）──▶ 对端 ReplicaServer::ServeConnection（socket 栈）
```

**跨线程共享点**：`ReplicaServer` 的全部成员（`latch_` 保护）＋ `TcpTransport` 的 `sockets_/locks_/faults_` ＋
`SnapshotService` 的进度向量 ＋ `MetricsRegistry` 的注册表。`ReplicaServer` 与 `TcpTransport` 之间**没有共享锁**，
只有"调用发生在谁持锁时"的时序关系（§3、§6）。

### 1.3 与 doc13 §1.1 的差异（重要）

doc13 的锁表写于 P0-2 之前，**已过时**：`ReplicaServer` 的 13 个快照死字段与 `snapshot_send_latch_`/`snapshot_take_latch_`/
`raft_snapshot_send_ratio` 已在 S3 删除（当前 `tcp_transport.h` 无这些符号）；P0-2 新增了 `log_append_latch_`。
本文 §2 是当前全量清单，请以本文为准。

---

## 2. 互斥量清单

### 2.1 三文件内的固定互斥量：10 把 + N 把

> N = `SetClusterPorts` 传入的端口表大小（= 集群节点数，`tcp_transport.cpp:1710-1719`）。

| # | 互斥量 | 定义 | 保护对象 | 获取点 | 嵌套行为 | 性质 |
|---|---|---|---|---|---|---|
| 1 | `ReplicaServer::latch_` | `tcp_transport.h:373` | `raft_state_`（role/term/voted_for/leader_id）、`log_`、`commit_index_`、`persisted_index_`、`last_applied_`、`cluster_ports_`、`next_index_/match_index_/last_ack_`、选举与 leader 时间戳、lease/`current_term_committed_`、`snapshot_store_`/`transport_`/`auth_token_` 指针 | cpp 中 **69 处** | 内层可取 `Logger::sink_latch_`；`SetMetrics` 里取 registry 锁（违规边，见 LK15-01）；**不得**取 §2.3 以外的任何锁 | 非递归；短临界区（有 fsync 例外，见 LK15-09） |
| 2 | `ReplicaServer::apply_latch_` | `tcp_transport.h:381` | 整条 follower `AppendEntries`（日志变更 + WAL 落盘顺序）与 v1 `InstallSnapshot` | 2 处：`Apply()`、`InstallSnapshot()` | 可再取 `latch_`、host 锁、WalWriter 内部锁 | 非递归；follower 侧最外层 |
| 3 | `ReplicaServer::log_append_latch_` | `tcp_transport.h:393` | leader 侧 `log_.Append` 与 `wal_writer_->Append` 的**入队顺序**（WAL 记录不带 index，P0-2） | 2 处：`StartElection()` no-op 段、`Propose()` | 可再取 `latch_`、WalWriter 内部锁 | 非递归；leader 侧最外层 |
| 4 | `ReplicaServer::stop_latch_` | `tcp_transport.h:451` | `stopped_` + `Stop()` 幂等 | 1 处：`Stop()` | Stop 持锁期间 join `thread_`/workers；**被 join 的线程不得回调 Stop/Shutdown** | 非递归；生命周期锁 |
| 5 | `ReplicaServer::connections_latch_` | `tcp_transport.h:462` | `connections_` 向量、worker 退出时摘除 fd | 5 处 | 叶子 | 短临界区 |
| 6 | `TcpTransport::locks_[i]`（vector，N 把） | `tcp_transport.h:639` | 第 i 个 peer 的 socket 句柄 + 一次 RPC 的完整 write→read | 11 处 | 叶子；**每线程只允许持 1 把**（`Connect` 期间也持有，见 LK15-10） | 非递归；per-peer |
| 7 | `TcpTransport::fault_latch_` | `tcp_transport.h:640` | `faults_`、`fault_counters_`、`dropped_` 递增的原子性 | 3 处 | 叶子（`ShouldDrop` 的 sleep 在锁外，2950-2952） | 短 |
| 8 | `StateMachineHost::latch_` | `state_machine_host.h:41` | 状态机 Apply/Query/Serialize/Restore/Reset 串行 | 8 处（host 的 8 个方法各 1） | 叶子；**从不反向取 Raft 锁** | 非递归 |
| 9 | `SnapshotService::take_latch_` | `snapshot_service.h:86` | `TakeSnapshot` 全程（读标号→序列化→落盘→回收 WAL） | 1 处（`snapshot_service.cpp:27`） | 内层经回调取 `latch_`；取 `SnapshotStore::latch_`、WalWriter 锁 | 外层；跨 fsync |
| 10 | `SnapshotService::snapshot_stage_latch_` | `snapshot_service.h:87` | 安装暂存文件（path/index/bytes） | 1 处（`snapshot_service.cpp:258`） | 内层取 `SnapshotStore::latch_`、host 锁、`latch_` | 外层；**跨文件 IO（可达秒级）** |
| 11 | `SnapshotService::send_latch_` | `snapshot_service.h:91` | per-peer 发送进度向量、500ms 节流时间戳 | 8 处（118/128/151/175/183/197/215/220） | **叶子：只在纯内存段持有，不跨 RPC/回调** | 短 |

**合计**：`ReplicaServer` 5 把、`TcpTransport` 2 类（`locks_` 是 N 实例）、`StateMachineHost` 1 把、`SnapshotService` 3 把
= **10 类固定互斥量 + N 把 per-peer 锁**。`std::scoped_lock` 在 `tcp_transport.cpp` 中共 **93 处**：
`latch_` 69、`locks_` 11、`connections_latch_` 5、`fault_latch_` 3、`apply_latch_` 2、`log_append_latch_` 2、`stop_latch_` 1。

**没有内部锁的相邻类（全部靠外部串行化）**：`RaftState`（`raft_state.h`，访问器无锁，必须持 `latch_`）、
`LogStore`（及其内部的 `Log`）、`HardState`、`WalStorage`/`WalLog`/`WalFile`、`SnapshotFile`、`SnapshotStore` 的
`Directory()` 常量访问器、`SocketHandle`（fd 生命周期靠 join 顺序，不靠锁）。改这些类的调用点时必须先确认调用方持锁。

### 2.2 非互斥同步原语（不要当成"没同步"）

| 原语 | 位置 | 语义 |
|---|---|---|
| `std::atomic<bool> stop_` / `raft_stop_` | `tcp_transport.h:450/486` | ServeLoop 20ms 轮询、RaftLoop 10ms 轮询的退出信号 |
| `std::atomic<int> persist_errors_`、`wal_base_index_` | `tcp_transport.h:395/397` | 失败计数/WAL 基准，读侧无锁 |
| `std::atomic<size_t> max_connections_`、`requests_`、`rejected_` | `tcp_transport.h:454-456` | 背压与状态计数 |
| `std::atomic<uint64_t> dropped_`、`std::atomic<int> sends_` | `tcp_transport.h:643/647` | 故障注入丢包数、发送数（多线程共用 transport，必须原子） |
| `SnapshotService` 的 `snapshot_index_/snapshot_bytes_/chunk_budget_` | `snapshot_service.h:92-94` | 发布位置与预算，读侧无锁 |
| `Counter`/`Histogram` 内部 | `metrics.h` | 原子计数，可跨线程 |
| `stopped_`（非原子） | `tcp_transport.h:452` | **只由 `stop_latch_` 保护**，不允许裸读 |
| `workers_`、`thread_`、`raft_thread_`、`listen_socket_`、`connections_` 的所有权 | `tcp_transport.h:449-470/459` | **靠线程 join 的 happens-before，不靠锁**（见 C15-6） |

### 2.3 相邻参与锁（不在三文件内，但参与偏序/ABBA）

| 锁 | 位置 | 与 Raft 锁的关系 |
|---|---|---|
| `MetricsRegistry::latch_` | `metrics.h:88` | `Register*`/`Render` 持它；`Render` 持锁回调 gauge → gauge 内取 `ReplicaServer::latch_` ⇒ **registry → `latch_`**；`SetMetrics` 持 `latch_` 调 `Register*` ⇒ **`latch_` → registry**（ABBA，LK15-01） |
| `HttpServer::latch_` | `http_server.h:61` | `HandleOne` **持锁执行 handler**（`http_server.cpp:195-203`）；`/metrics` → registry → `latch_`，`/readyz` → `latch_`。长临界区 |
| `WalWriter::mutex_` / `io_mutex_` | `wal_writer.h:103/107` | `Submit` 在 `completion_cv_` 上**阻塞等 fsync**（`wal_writer.cpp:63-73`）；任何"持 Raft 锁调 `Append/AppendBatch/RewindTo/ResetAtBase/TruncateStorage`"都会把该锁持有时间拉到 fsync 级 |
| `SnapshotStore::latch_` | `snapshot_store.h:93` | `SaveFromFile` 持锁做 ≤1MiB 拷贝 + fsync + rename（`snapshot_store.cpp:252-372`）；被 `take_latch_`/`stage_latch_` 内层持有 |
| `Logger::sink_latch_` | `log.h:58`（static 全局） | 任何持 Raft 锁打日志的路径都会取它；日志是叶子。**禁止自定义 sink 回调进 Raft 方法**（测试用 `SetSink` 时注意） |
| `FaultyRaftTransport::latch_` | `faulty_raft_transport.h:110` | 只在代理的 `ShouldDrop` 内取，`inner_` 调用在锁外；不与 Raft 锁交叉 |
| `ReplicatedWal::latch_`/`wal_flush_mutex_` | `replicated_wal.h:295/314` | **测试 harness 的第二套 Raft 实现，S4 范围外**，不参与生产锁序 |

### 2.4 已不存在/禁止再引用的锁（防误抄旧文档）

- `ReplicaServer::snapshot_send_latch_`、`snapshot_take_latch_`、`snapshot_stage_latch_`：**S3 已删**（当前头文件无此符号）。
- `ReplicaServer::snapshot_index_/snapshot_bytes_/snapshot_chunk_budget_/snapshot_offset_/...`：**S3 已删**，
  唯一真相在 `SnapshotService`（§2.1 #9-11）。
- `raft_snapshot_send_ratio` 指标：**已无任何引用**（全仓检索 `snapshot_send_ratio` 0 命中）。
- **`apply_mutex_` 不存在**：`tcp_transport.h:406-410` 还留着"串行化 Apply 和序列化状态机"的注释，但锁已经被删了。
  这是**文档缺陷**，S4a 改头文件注释时必须一并订正（不要在迁移时误以为它存在）。

---

## 3. 锁序（偏序）

### 3.1 合法嵌套矩阵

> 行 = 外层锁，列 = 内层锁（✓ = 有代码证据允许；✗ = 禁止；— = 当前无此路径）。
> 这张表就是 C15-2 的正文，S4a/S4b 期间应抄进 `raft_node.h`/`tcp_transport.h` 文件头注释。

| 外层 \ 内层 | `latch_` | host | store | wal | logger | registry | `locks_[i]` | connections | take/stage/send |
|---|---|---|---|---|---|---|---|---|---|
| `apply_latch_` | ✓ 2542 | ✓ 2640→1472 | — | ✓ 2613-2616 | ✓ | — | ✗ | — | ✗ |
| `log_append_latch_` | ✓ 2011/2166 | — | — | ✓ 2035/2184 | ✓ | — | ✗ | — | ✗ |
| `take_latch_` | ✓ 回调 29/36/74-79 | ✓ 44/51 | ✓ 33/47/59 | ✓ 77-79 | ✓ | — | — | — | — |
| `snapshot_stage_latch_` | ✓ 324-326→1181 | ✓ 307/315 | ✓ 302 | ✓ 1189 | ✓ | — | — | — | — |
| `send_latch_` | ✗（**必须是叶子**） | ✗ | ✗ | ✗ | — | — | — | — | — |
| `HttpServer::latch_` | ✓ handler（`/readyz`） | — | — | — | — | ✓ handler→Render | — | — | —（当前无 route 调快照） |
| `MetricsRegistry::latch_` | ✓ gauge lambda | — | — | — | — | —（不可重入） | — | — | — |
| `stop_latch_` | —（Stop 不取业务锁） | — | — | — | — | — | — | ✓ 1281 | — |
| `ReplicaServer::latch_` | —（不可重入） | ✗ | ✗ | ✗ | ✓ | ⚠ 1664 违规 | ✗ | — | ✗ |
| `locks_[i]` | ✗ | ✗ | ✗ | ✗ | — | — | ✗（禁止双持） | — | — |
| `fault_latch_` | ✗ | ✗ | ✗ | ✗ | — | — | ✗ | — | — |

**关键读法**：
- `latch_` 是 L1 的"业务中心锁"，但它**不是最外层**：`apply_latch_`/`log_append_latch_`/`take_latch_`/`stage_latch_`
  都在它外面，因此"持 `latch_` 再取它们"一律是自锁（非递归 `std::mutex`）。
- `locks_[i]`、`fault_latch_`、`connections_latch_`、`send_latch_`、`host` 锁都是**叶子**：不允许在它们里面再取任何 Raft 锁。
- 唯一的违规边是 `latch_ → registry`（`SetMetrics`），见 LK15-01。

### 3.2 有代码证据的合法链（8 条）

| # | 链 | 位置 | 说明 |
|---|---|---|---|
| 1 | `apply_latch_ → latch_ → logger` | `Apply()` 2535→2542；`Vote/StepDown` 内 2368 日志 | follower AE 的常规路径 |
| 2 | `apply_latch_ → host` | `Apply()` 2640 → `ApplyCommitted()` 1472 | **锁内取 entries、锁外 host Apply** 的边界见 §4 |
| 3 | `apply_latch_ → wal` | `Apply()` 2613-2616（`AppendBatch`） | 仍持 `apply_latch_`，但**不持 `latch_`** |
| 4 | `log_append_latch_ → latch_` | `StartElection()` 2009→2011；`Propose()` 2164→2166 | leader 写日志的嵌套顺序（P0-2 核心） |
| 5 | `log_append_latch_ → wal` | `StartElection()` 2035；`Propose()` 2184 | 入队顺序受保护 |
| 6 | `take_latch_ → latch_ / host / store / wal` | 回调 `29/36/74-79`、`44/51`、`33/47/59`、`77-79` | 快照"标号→序列化→落盘→回收"全程持 `take_latch_` |
| 7 | `snapshot_stage_latch_ → store/host/latch_/wal` | `InstallChunk()` 302/307→324→1181/1189 | 安装暂存全程持 stage 锁 |
| 8 | `HttpServer::latch_ → registry → latch_` | `http_server.cpp:195-203` → `metrics.cpp:84` → gauge（1605-1682） | HTTP 串行化 handler 的结果 |

### 3.3 禁止的反向边（7 条，全部会造成自锁/ABBA）

| # | 反向边 | 现实触发方式 | 后果 |
|---|---|---|---|
| F1 | `latch_ → apply_latch_` | 任何 `latch_` 临界区里调 `Apply()`/`InstallSnapshot()`；或 `ApplyCommitted()` 内部去取 `apply_latch_`（`Apply()` 2640 已经持着它） | 自锁（`std::mutex` 非递归）。迁移时最容易出现在"把 Apply 逻辑抽成 RaftNode 方法后在锁内复用" |
| F2 | `latch_ → log_append_latch_` | `latch_` 内调 `Propose()`/`StartElection()`；或把 leader 写日志抽成 `AppendLocked()` 后供两处复用 | 自锁；即使侥幸不重入，也会把 fsync 拉进 `latch_` |
| F3 | `latch_ → take/stage/send` | `latch_` 内调 `snapshot_service_->TakeSnapshot()/InstallChunk()/SendToPeer()`（**ReplicateOnce 的老写法就是这条**） | 自锁：service 回调 `last_applied/current_term/on_higher_term/install_base` 全部要 `latch_`（§3.4） |
| F4 | `latch_ → host` | `latch_` 内调 `state_machine_host_->ApplyBatch/Query/Serialize` | 当前不会死锁（host 不反取 `latch_`），但破坏 R-SNAP-10 的"快照不拍半批 apply"设计；且状态机慢时堵死心跳/选举 |
| F5 | `latch_ → locks_[i]`（transport） | 持 `latch_` 发 RPC | 长阻塞 + RPC 回包路径重取 `latch_` 的调用点（如 `StepDown`）→ 自锁；与 F3 等价 |
| F6 | service 锁 → 另一把 service 锁 | `take_latch_` 内调 `SendToPeer`（会取 `send_latch_`）、`stage_latch_` 内调 `TakeSnapshot`（会取 `take_latch_`） | take↔stage/send 交叉自锁；当前**没有任何路径**这么写，迁移时禁新增 |
| F7 | 两把 `locks_[i]` 嵌套 | 未来"并行广播但先锁 i 再锁 j"；不同线程顺序相反 | 经典 ABBA；当前 11 处全部单锁，契约保留 |

### 3.4 SnapshotContext 回调的锁上下文（13 个回调，全部转调 `ReplicaServer` 私有状态）

> `snapshot_service.h:23-37` 的 13 个 `std::function` 是"service 锁 → `latch_`"这条边唯一合法入口。
> 回调内再调 service 公有方法 = 自锁（F6）；回调内发 RPC/长 IO 会把 service 锁持有时间拉爆（LK15-07）。

| 回调 | 实现（cpp） | service 调用点 | 调用时 service 持锁 | 回调内取锁 | 备注/风险 |
|---|---|---|---|---|---|
| `last_applied` | 1118-1121 | `TakeSnapshot` 29 | `take_latch_` | `latch_` | 标号可能落后于实际内容（LK15-08） |
| `term_at` | 1122-1125 | `TakeSnapshot` 36 | `take_latch_` | `latch_` | `index == BaseIndex()` 时返回 0 |
| `base_index` | 1126-1129 | `TakeSnapshot` 36 | `take_latch_` | `latch_` | 只读 |
| `compact_raft_log` | 1130-1134 | `TakeSnapshot` 74-76 | `take_latch_` | `latch_` | 改 `log_`，**声明为不可失败**（返回 bool 但恒 true） |
| `compact_wal` | 1135 → 1427-1445 | `TakeSnapshot` 77-79 | `take_latch_` | WalWriter 内部（**阻塞**） | 失败只 `persist_errors_++`，不影响快照返回 |
| `current_term` | 1136-1139 | `SendToPeer` 169/188；`InstallChunk` 245 | 无（`send_latch_` 已释放） | `latch_` | 多次取值可能变化，只用于比较 |
| `node_id` | 1140 | `SendToPeer` 113 | 无 | 无 | 常量 |
| `peer_count` | 1141-1144 | `SendToPeer` 112-116 | 无 | `latch_` | 运行期 `SetClusterPorts` 会变 → 配置冻结（C15-8） |
| `on_higher_term` | 1145-1151 | `SendToPeer` 188-193 | 无 | `latch_` + `HardState::Save`（fsync） | 签名是 `void`，落盘失败被吞（doc14 B4），迁 RaftNode 时改 `bool` 要独立 commit |
| `on_snapshot_sent` | 1152-1159 | `SendToPeer` 225-227 | 无（发送完成、`send_latch_` 已释放） | `latch_` | 整份发完才回调，更新 match/next/last_ack |
| `adopt_leader` | 1160-1174 | `InstallChunk` 242（stage 锁之前） | 无 | `latch_` + fsync | **每块都调一次**；`term >= current` 时通常每块一次 hard-state fsync（R-SNAP-02） |
| `last_log_index` | 1175-1178 | `InstallChunk` 246 | 无 | `latch_` | TOCTOU：检查在 stage 之前（R-SNAP-01） |
| `install_base` | 1179-1191 | `InstallChunk` 324-326 | `snapshot_stage_latch_` | `latch_`；锁外 `wal_writer_->ResetAtBase`（返回值被忽略） | 无条件 `commit=applied=index`（R-SNAP-03）；S4 迁移头号 UAF/死锁源 |

**回调契约一句话**：*service 持锁时只允许回调"短临界区读写 `latch_`"；回调内不得调 service 公有方法、不得发 RPC、不得做与下标无关的文件 IO、不得长时间休眠。*

---

## 4. 释放后重取的路径（迁移时必须逐字保留）

> 这些"锁区间—锁外动作—重取锁"的三段结构是当前**没有死锁的唯一原因**。S4a/S4b 的"纯移动"原则要求
> 行级 diff 只允许改前缀（`raft_node_->`），**不允许把两个相邻区间合并**。

### 4.1 总表

| # | 路径 | 锁区间（第一次） | 锁外动作 | 重取锁区间 | 为何不能合并 |
|---|---|---|---|---|---|
| 1 | `ApplyCommitted` 1451-1475 | `latch_` 1459-1470：取 target、拷贝区间 | `host_->ApplyBatch(entries)` 1472 | `latch_` 1473-1474：`last_applied_ = max` | host Apply 可能秒级；且与 `take_latch_` 的快照必须"锁外 apply"才能不倒序 |
| 2 | `ReplicateOnce` 2057-2152 | `latch_` 2068-2097：组包、判快照 | 逐 peer RPC 2099-2103；**`SendSnapshotToPeer` 2133-2138** | 每回包 `latch_` 2104-2130；收尾 `latch_` 2140-2149（lease/AdvanceCommit） | 持锁发 RPC = 3s×N 停摆；`SendToPeer` 回调重入 `latch_` = 自锁（§6.2） |
| 3 | `Apply`（follower AE）2533-2642 | `latch_` 2542-2606：截断/追加、组 `to_persist` | `wal_writer_->RewindTo/AppendBatch` 2609-2626（仍持 `apply_latch_`） | `latch_` 2628-2638：persisted/commit/ACK | `latch_` 内 fsync 会让 Vote/心跳排队；`apply_latch_` 必须覆盖整条请求 |
| 4 | v1 `InstallSnapshot` 1541-1597 | `latch_` 1545-1559：幂等、`ResetToBase` | `snapshot_file_->Write` 1562-1569、`wal_writer_->ResetAtBase` 1570-1578 | `latch_` 1580-1587：persisted/applied/position；锁外 host 重建 1589-1594 | 文件 IO 不能进 `latch_` |
| 5 | `Query`（ReadIndex）2239-2357 | `latch_` 2248-2273：读 term/commit/日志尾/peers | 严格 ReadIndex 心跳 2277-2321 | 每回包 `latch_` 2303-2310、2313-2316；再确认 2323-2329；lease 再确认 2330-2340 | 持锁发心跳 = 3s；回包 higher-term 又要 `latch_` → 自锁 |
| 6 | `Propose` 2154-2237 | `log_append_latch_` 2164 → `latch_` 2166-2181：append+index | `wal_writer_->Append` 2184（**阻塞 fsync**，仍持 `log_append_latch_`） | `latch_` 2198-2200；等待循环每 1ms `latch_` 2206-2221 | WAL 入队必须与 log append 同序；把 WAL 挪进 `latch_` = 锁内 fsync |
| 7 | `StartElection` 1863-2055 | 4 段 `latch_`（1877/1912/1927/1943/1979/1994） | 两段 RPC（1892-1924 preVote、1962-1990 vote）；no-op 段 `wal_writer_->Append` 2035 | 各失败分支重取 `latch_`；no-op 失败 2041-2046 | 持锁拉票 = 200ms×N 且回包要 `latch_` |
| 8 | `TakeSnapshot` 23-87 | `take_latch_` 27 全程 | 经回调取 `latch_`/host/store/WAL（各自短临界区） | 回调内各次重取 | 把回调改成"长持 `latch_`"会打死快照之外的读路径 |
| 9 | `SendToPeer` 108-233 | `send_latch_` 8 个纯内存短段 | RPC 182、回调 169/188/225、文件读 172-179 | 各短段重取 | `send_latch_` 一旦跨 RPC → 与 `on_higher_term→latch_` 交叉 |

### 4.2 逐条结构（迁移时的"像素级"要求）

**（1）`ApplyCommitted`（1451-1475）**
- 锁内：`target = commit_index_`（1460）；`target <= last_applied_` 时**锁内早退**（1461-1463）；按 `(last_applied_, target]`
  逐条 `log_.EntryAt(index)` 拷贝并补 `entry.index = index`（1464-1469）。`entries` 是**值拷贝**，锁外使用安全。
- 锁外：`state_machine_host_->ApplyBatch(entries)`（1472，host 锁内）。
- 重取：`last_applied_ = std::max(last_applied_, target)`（1473-1474）。
- **已知缺口（LK15-08）**：两个调用方（raft 线程 `ReplicateOnce` 2151、客户端 `Propose` 2227、worker `Apply` 2640）
  可以同时通过 `target <= last_applied_` 判断并拷贝同一区间 → 同一批 entries 被 apply 两次。
  `max()` 回写不能消除重复。S5b 必须引入 `apply_mutex_`（或锁内 `applying_` 标记），且**新增锁必须排在本表已有边之外层**。

**（2）`ReplicateOnce`（2057-2152）**——S5c 迁移的模板
- 锁内组包：role/transport 检查（2069）、`last_round_`（2074）、per-peer 判定"日志已压进快照"（2081-2084）、
  `FillAppendEntries`（2094，**编码前组包也在锁内**，但真正的 frame 编码在 `TcpTransport::SendAppendEntries` 内、锁外）。
- 锁外逐 peer 发送（2099-2103）。
- 每回包重取 `latch_`（2104-2130）：higher-term → `StepDownLocked` 并 return；`round_acks`；`last_ack_`；`match/next`；
  `x_term` 回溯要扫 `log_`。
- 锁外快照发送（2133-2138）：**必须在任何锁区间之外**。
- 重取 `latch_`（2140-2149）：lease 续期条件、`AdvanceCommitLocked()`。
- 锁外 `ApplyCommitted()`（2151）。

**（3）`Apply`（2533-2642）**
- `apply_latch_`（2535）覆盖函数**全部**；`latch_`（2542-2606）只覆盖日志状态变更。
- `latch_` 内会调 `StepDownLocked`（2550，内部 fsync）与 `BecomeFollowerLocked`（2558）——这是 LK15-09 的例外之一。
- `to_persist` 在锁内组装（2596-2605），锁外组提交（2609-2626，仍持 `apply_latch_`）。
- 重取 `latch_` 写 `persisted_index_/commit_index_/reply`（2628-2638）。
- 函数尾部 `ApplyCommitted()`（2640）**在 `apply_latch_` 内**再进 `latch_`（1459）与 host 锁（1472）——所以
  **`ApplyCommitted` 绝不能自己取 `apply_latch_`**（F1）。

**（4）v1 `InstallSnapshot`（1541-1597）**
- `apply_latch_`（1542）全程；`latch_` 第一段（1545-1559）：term、完整前缀校验、幂等早退、`ResetToBase`、`commit_index_`。
- 锁外落盘：`SnapshotFile::Write`（1562-1569）、`wal_writer_->ResetAtBase`（1570-1578）。
- 重取 `latch_`（1580-1587）；锁外 host `Reset`+逐条 `Apply`（1589-1594，仍持 `apply_latch_`）。
- 与 v2 `InstallSnapshotChunk`（1537-1539 → service，不碰 `apply_latch_`）**不一致**（R-SNAP-01）。

**（5）`Query`（2239-2357）**
- 锁内读快照（2248-2273）；`peers = cluster_ports_`（2267）拷贝到局部后再出锁。
- 锁外 ReadIndex 心跳（2277-2321）；回包 higher-term 重取 `latch_` 并 `StepDownLocked`（2303-2310）；`last_ack_` 更新（2313-2316）。
- 再次确认（2323-2329 / 2330-2340）。
- 等待循环（2343-2352）：**每 1ms 调 `LastApplied()` → 取 `latch_`**，最多 2s；这是锁竞争热源（§4.4）。
- 锁外 host `Query`（2354）。

**（6）`Propose`（2154-2237）**
- `log_append_latch_`（2164）→ `latch_`（2166-2181）→ 释放 `latch_`、**仍持 `log_append_latch_`** 调
  `wal_writer_->Append`（2184，阻塞到 fsync；doc14 B5 的性能取舍，**不得为性能撤此锁**）。
- 释放 `log_append_latch_`；重取 `latch_` 写 `persisted_index_`（2198-2200）。
- 提交等待循环（2204-2224）：每 1ms 取 `latch_` 检查 role/commit，**锁外** `ReplicateOnce()`，sleep 1ms；deadline 10s（2202）。
- 成功：`ApplyCommitted()`（2227）后返回（保证调用方读到自己的写）；超时：重取 `latch_` 取 term/leader（2233-2236）。

**（7）`StartElection`（1863-2055）**
- 4 段 `latch_`：①1877-1885 preVote 参数+重置 deadline；②1912-1919 / 1927-1934 preVote 失败降级；
  ③1943-1959 抬 term/自投/`PersistHardStateLocked`（fsync）；④1979-1988 / 1994-2000 正式投票失败降级。
- 两段 RPC 全部在锁外（1892-1924、1962-1990），单 peer 最长 `kVoteTimeoutMs=200ms`。
- no-op 段（2002-2038）：`log_append_latch_`（2009）→ `latch_`（2011-2034）成为 leader/初始化 next/match/last_ack/append no-op
  → 释放 `latch_`、**仍持 `log_append_latch_`** 调 `wal_writer_->Append`（2035-2037）→ 失败重取 `latch_` 降级（2041-2046）。
- 末尾 `ReplicateOnce()`（2053）。

**（8）`TakeSnapshot`（23-87）**
- `take_latch_`（27）覆盖：`last_applied`（29）→ `term_at/base_index`（36）→ `SerializeToFile`（44）/`Serialize`（51）
  → `SaveFromFile/Save`（47/59）→ 发布 index/bytes（69-70）→ `compact_raft_log`（74-76）→ `compact_wal`（77-79，阻塞 WAL 回收）。
- 全部回调都是"短取 `latch_`/host/store/WAL 锁后立即释放"，**没有任何一个回调在 service 锁内跨 RPC**。

**（9）`SendToPeer`（108-233）**
- `send_latch_` 只包住：向量 resize（117-126）、500ms 节流判断（127-137）、读进度（150-158）、失败/未完成时写回进度（175/183/197/215）、完成时清零（220-224）。
- 锁外：`LoadForSend`（142，可能触发 `TakeSnapshot`）、文件读（172-179）、`transport_->InstallSnapshotChunk`（182）、
  `current_term`/`on_higher_term`/`on_snapshot_sent` 回调（169/188/225）。
- 完成后 `on_snapshot_sent`（225-227）与指标（228-231）都在 `send_latch_` 外。

### 4.3 为什么不能合并临界区（反例推演）

| 合并动作 | 死锁/故障链 | 结论 |
|---|---|---|
| 把 `ReplicateOnce` 的 2099-2138 包进一个 `latch_` | ① 持锁发 AE，对端半死 → 500ms×N；② 快照 peer 走 `SendSnapshotToPeer` → `LoadForSend` → 可能 `TakeSnapshot`（`take_latch_`）→ `context_.last_applied()` 取 `latch_` → **自锁**；③ 即使不触发 TakeSnapshot，`current_term`/`on_higher_term` 也会重取 `latch_`；④ 整轮期间心跳停 → CheckQuorum 退位 | **绝对禁止**（本项目头号红线） |
| 把 `ApplyCommitted` 改成整段持 `latch_` | host `ApplyBatch`（SQL 状态机可能秒级）在 `latch_` 内 → 心跳/选举/Vote 全部排队；且 `take_latch_` 的回调也在等 `latch_`，快照被拖慢；若 host 回调将来再取 `latch_` 即成环 | 需要 `apply_mutex_`，但**不是**把它并入 `latch_` |
| 把 `Propose` 的 `wal_writer_->Append` 挪进 `latch_` | 锁内 fsync；并发客户端全部串行；`log_append_latch_` 失去存在意义；重启后 index/payload 错位的风险回归 | 禁止；保持 `log_append_latch_ → latch_` 分工 |
| 把 `Query` 的心跳/等待循环放进 `latch_` | 持锁 3s + 回包 `StepDown` 重取 `latch_` → 自锁；且读路径会堵死写路径 | 禁止 |
| 把 `Stop()` 的 join 放进 `latch_` | join 等 worker，worker 可能正等 `latch_`（Propose/Query/AE）→ 自锁；与 `stop_latch_` 也重复 | 禁止 |

### 4.4 重取粒度与锁竞争热源

| 热源 | 节拍 | 影响 |
|---|---|---|
| `Propose` 提交等待 | **每 1ms** 取一次 `latch_`（2206），最长 10s | 多个客户端 Propose 并发时 `latch_` 争用上升；也解释了"Propose 多时心跳变慢" |
| `Query` ReadIndex 等待 | **每 1ms** 取 `LastApplied()`（2345），最长 2s | 同上 |
| `RaftLoop` | 10ms 一轮（1818），每轮短取 `latch_`（1825） | 基线开销 |
| 每连接 AE | 每帧一次 `apply_latch_` + 2 次 `latch_` | follower 单 leader 时应串行，多连接乱序时靠 `apply_latch_` |
| `/metrics` scrape | 每次 handler 持 registry 锁遍历所有指标，每个 gauge 短取 `latch_`（1605-1682） | registry 临界区长度 ≈ 指标数 × `latch_` 获取；与 LK15-01 叠加 |
| 日志 `Logger::Event` | 每次取 `sink_latch_`（全局） | 高频日志（`election_start`/`step_down`/`persist_fail`）会与所有持锁路径串行 |

---

## 5. 线程模型

### 5.1 线程清单

| 线程 | 创建点 | 循环/节拍 | 主要工作 | 持锁情况 | 阻塞上限 | 退出/join |
|---|---|---|---|---|---|---|
| 主线程 / 调用线程 | `main`、测试、`raftctl` | — | 装配、`Set*`、`Start`、控制调用 | 无（只调 setter/公有方法） | 取决于调用的方法 | 进程退出 |
| `ServeLoop`（`thread_`） | `Start()` 1240 | 20ms `WaitReadable` 轮询（`kAcceptPollMs=20`，2649） | accept、背压（2664-2672）、建 worker（2674-2685）、`ReapWorkers`（2679） | 短取 `connections_latch_`；不取 `latch_` | `accept`/轮询 20ms | `stop_`；`Stop()` join 1256-1258 |
| 每连接 worker（`workers_`） | 2681-2685 | 一帧一循环（2706-2841） | 消息分发：`kStatusRequest/kRequestVote/kInstallSnapshot/kInstallSnapshotChunk/kPropose/kQuery/kSetPeerFaults/kTakeSnapshot/kSqlQuery/kAppendEntries` | 视消息：`latch_`（Vote/Query/Propose/Stats）、`apply_latch_`+`latch_`（AE）、`stage_latch_`（install chunk）、`locks_[i]`（经 transport 回调） | `recv` 3s；Propose 10s；Query 2s；AE 组提交 fsync | 连接关闭/`stop_`；`Stop()` join 1272-1276；退出时先摘 `connections_` 再 close（2845-2855） |
| `RaftLoop`（`raft_thread_`） | `StartRaft()` 1763 | 10ms（1818） | CheckQuorum（1827-1849）、心跳→`ReplicateOnce`（1855）、超时→`StartElection`（1858） | 短取 `latch_`；RPC/快照发送时**不持** `latch_` | 单 peer AE 500ms；vote 200ms；快照发送见下 | `raft_stop_`；`StopRaft()` join 1768-1770 |
| WalWriter IO（`WalWriter::thread_`） | `RecoverFromWal` 1398 | 条件变量唤醒（`wal_writer.cpp:169`） | 组提交、fsync、rewind/truncate/reset | `mutex_`/`io_mutex_`；**不取任何 Raft 锁** | 文件 fsync | `wal_writer_->Stop()`（`Shutdown()` 1776-1778） |
| `HttpServer`（`thread_`） | `http_server.cpp:140` | 100ms `WaitReadable`（158） | 单连接**串行**处理；`HandleOne` 持 `latch_` 执行 handler（195-203） | `HttpServer::latch_` → registry → `latch_` | handler 时长（`/metrics` 渲染所有指标） | `stop_`；`Stop()` join 144-153 |
| 自动快照线程（`replicationd`） | `replicationd.cpp:473` | 50ms 粒度 sleep，每 `snapshot_interval_ms` 一次 | `server.TakeSnapshot()`（481） | 经回调取 `latch_`；持 `take_latch_` | 序列化 + fsync + WAL 回收（无硬上限） | `snapshot_stop`；join 489-494（**在 `server.Shutdown()` 之前**） |
| `txn_monitor`（`bustub-replica`） | `main.cpp:290` | 100ms（312） | `GetRole()`、leader 变化时 `server.Propose()`（305） | `latch_`（GetRole）、`log_append_latch_`+`latch_`（Propose） | Propose 10s | `txn_monitor_stop`；join 408-410（**在 `Shutdown()` 之前**） |
| 测试/控制线程 | 各测试 | — | 直接调 `ReplicaServer` 公有方法或用 `TcpTransport` 发 RPC | 视调用；`locks_[i]` | connect 500ms；RPC 3s；`ShouldDrop` delay | 由测试 join |
| 停机线程（信号/主线程） | `main` | — | `Shutdown()` | `stop_latch_`（Stop 内） | join 上限见 §5.3 | — |

### 5.1.1 五条主链路的线程归属（RaftLoop / Apply / Propose / Serve / HTTP）

| 链路 | 由谁驱动 | 入口/关键函数 | 持锁方式 | 阻塞/等待 | 说明 |
|---|---|---|---|---|---|
| **RaftLoop** | `raft_thread_`（1763） | `RaftLoop` 1816-1861 → `ReplicateOnce` 2057 / `StartElection` 1863 | 锁内组包/读回包；RPC 与快照发送在锁外（§4 #2/#7） | 单 peer AE 500ms、vote 200ms；快照发送最多 8×3s | 心跳/选举的唯一驱动者；**被快照发送拖住会停心跳**（LK15-16） |
| **Apply**（follower AE） | 每连接 worker 2681-2685 | `ServeConnection` 2835 → `Apply` 2533 → `ApplyCommitted` | `apply_latch_` 全程；`latch_` 仅日志段；WAL 组提交在 `latch_` 外（§4 #3） | WAL fsync；`ApplyCommitted`→host 状态机 | follower 只有一个 leader，`apply_latch_` 串行化整条请求；ACK 前必须已 apply |
| **Propose** | worker（`kPropose` 2767）/ `txn_monitor`（305）/ 测试直接调 | `Propose` 2154 → `ReplicateOnce` → `ApplyCommitted` | `log_append_latch_` → `latch_`；WAL fsync 在 `latch_` 外（§4 #6） | 最多 10s（1ms 轮询），并自己驱动 `ReplicateOnce` | 返回 success 前 `ApplyCommitted`，保证"读到自己写"；会占用 worker 线程最长 10s |
| **Serve** | `thread_`（1240）+ `workers_` | `ServeLoop` 2644 / `ServeConnection` 2689 | 无全局锁；短取 `connections_latch_`；按消息类型取业务锁 | `recv` 3s；背压阈值 `max_connections_` | 一条连接一个 worker；长连接与短查询互不阻塞；退出顺序见 C15-10 |
| **HTTP** | `HttpServer::thread_`（140） | `HandleOne` 170-211 → `/metrics` Render / `/readyz` LeaderId | `HttpServer::latch_` 持锁执行 handler → registry → `latch_` | handler 时长（渲染所有指标） | 单连接串行；**不能**在 handler 里做重活/调快照服务（LK15-01/HTTP 契约） |

> `Query`、`Vote`、`InstallSnapshotChunk` 也都在 worker 线程上处理（见 §5.1 的 worker 行），只是不单独列链路。

### 5.2 线程 × "允许持有的业务锁"矩阵

| 线程 | `latch_` | `apply_latch_` | `log_append_latch_` | `take/stage/send` | `locks_[i]` | registry/http |
|---|---|---|---|---|---|---|
| RaftLoop | ✓ 短 | ✗ | ✗ | ✗（发送只经 service 公有方法，锁外） | ✓（经 transport，锁外） | ✗ |
| 每连接 worker | ✓ 短 | ✓（仅 AE / v1 install） | ✗ | ✓（仅 InstallChunk，stage 锁；不持 `latch_`） | ✓（经 transport，锁外） | ✗ |
| `Propose` 调用方（worker/txn_monitor/测试） | ✓ 短 | ✗ | ✓ | ✗ | ✓（ReplicateOnce 内，锁外） | ✗ |
| `Query` 调用方（worker/测试） | ✓ 短 | ✗ | ✗ | ✗ | ✓（锁外） | ✗ |
| `Vote`（worker） | ✓（整段，含 2 次 fsync） | ✗ | ✗ | ✗ | ✗ | ✗ |
| 自动快照线程 | 经回调 ✓ 短 | ✗ | ✗ | ✓ `take_latch_` | ✗ | ✗ |
| HTTP 线程 | ✓（handler 内短暂） | ✗ | ✗ | ✗ | ✗ | ✓ `http → registry` |
| WalWriter IO | ✗ | ✗ | ✗ | ✗ | ✗ | ✗ |
| 主/停机线程 | ✓（getter） | ✗ | ✗ | ✗ | ✗ | ✗ |

> 读法：✓ = 该线程**可以作为外层**持有该锁；✗ = 不得作为外层。服务方法内部短暂获取的锁（例如 `SendSnapshotToPeer`
> 内部的 `send_latch_`、`Transport::SendAppendEntries` 内部的 `locks_[i]`）不算"线程持有"，但要遵守 §3 的偏序。

### 5.3 阻塞上限与"raft 线程被拖住"的定量分析

**常量（当前值，迁移时不得改，C15-10）**

| 常量 | 值 | 位置 |
|---|---|---|
| `kAcceptPollMs` | 20ms | `tcp_transport.cpp:245` |
| `kSocketTimeoutMs` | 3000ms（默认 recv/send） | `133` |
| `kConnectTimeoutMs` | 500ms | `136` |
| `kVoteTimeoutMs` | 200ms | `157` |
| `kAppendTimeoutMs` | 500ms | `160` |
| `heartbeat_ms_` / `election_timeout_ms_` | 50 / 300 | `tcp_transport.h:506-507` |
| lease duration / max clock drift | 150 / 20 | `tcp_transport.h:497-498` |
| RaftLoop 周期 | 10ms | `1818` |
| Propose deadline | 10s | `2202` |
| Query ReadIndex 等待 | 2s | `2343` |
| 快照分块 | 64 KiB/块、8 块/轮、500ms 节流 | `snapshot_service.cpp:18/21/134`、`snapshot_service.h:94` |
| CheckQuorum 宽限 | 3×election_timeout | `1838` |

**最坏阻塞（静态推算）**

- 单次 `ReplicateOnce`（raft 线程）：AE 超时 500ms/peer；快照 peer 走 `SendSnapshotToPeer`，每块 RPC 用默认
  **3000ms** 超时、每轮最多 8 块 → 最坏 **24s**（若 connect 直接失败则是 500ms 内快速返回）。
  期间 `RaftLoop` 不再发心跳；`last_ack_` 只在整份快照发完后由 `on_snapshot_sent` 更新（§3.4）→ 大快照/半死链路下
  可能导致 CheckQuorum 误退位（LK15-16）。
- `SendSnapshotToPeer` 首次进入时 `LoadForSend` 可能触发 `TakeSnapshot`（`snapshot_service.cpp:94`）：
  在 raft 线程里做"状态机序列化 + 快照落盘 + WAL 回收"，时长随状态机大小增长（无硬上限）。
- `StopRaft()`：等当前 RaftLoop 走完（选举轮 ≈ 2×(n-1)×200ms；或快照发送的秒级阻塞）→ `Shutdown` 可能几十秒。
- `Stop()`：join worker，worker 可能正卡在 `Propose` 10s / `Query` 2s / AE 3s 读超时里 → 最坏约 10s。
- `Vote()`：持 `latch_` 做 `StepDownLocked` 与投票两次 hard-state fsync（无常量上限，磁盘级）。
- `TakeSnapshot`：`take_latch_` 跨序列化 + store fsync + WAL truncate；`InstallChunk`：`stage_latch_` 跨 store fsync + host restore。
- `TcpTransport`：`Connect` 在 `locks_[i]` 内做最多 500ms 的 connect + 认证写（3s 超时）；一次 RPC 最坏 3.5s 持 peer 锁。

### 5.4 启动/停机顺序与配置冻结

**推荐启动顺序（`replicationd` 是正确参考，`replicationd.cpp:344-451`）**

```text
装配（SetStateMachine / SetSnapshotStore / SetWalStorage / SetSnapshotFile / SetHardState）
  → RecoverFromWal（1394-1402：快照恢复 + WAL 尾部 + 启动 WalWriter 线程）
  → LoadHardState
  → SetClusterPorts / SetTransport / 超时参数
  → Start()            ← 起 accept 线程，开始对外服务
  → StartRaft()        ← 起 raft 线程，开始选举
  → SetMetrics()       ← 注册指标（必须在 peer 表就绪后）
  → HttpServer::Start()← 最后起 HTTP（避免 /metrics 在注册中途渲染）
  → 自动快照线程（可选）
```

**`bustub-replica` 的顺序有偏差**：`main.cpp:266-287` 先 `Start`→`StartRaft`→起 HTTP→**再** `SetMetrics`（287）。
这个"HTTP 先于 SetMetrics"的窗口正是 LK15-01 的 ABBA 触发条件；`metrics_test` 用的是安全顺序（150 先 `SetMetrics`、152 才 `Start`），
所以现有测试**覆盖不到**这个窗口。修复方向二选一：① `SetMetrics` 在锁外注册（推荐，B1）；② 强制"HTTP 必须在 SetMetrics 之后启动"。

**停机顺序（两个 main 都正确）**

```text
外部会写日志的线程先停（replicationd: stop_snapshot 503；bustub-replica: txn_monitor join 408-410）
  → HttpServer::Stop()（bustub-replica 413 显式停；replicationd 依赖 http_server 先于 server 析构，
                        属于隐式顺序，S4b 的 ReplicaApp 应收口为显式 Stop）
  → ReplicaServer::Shutdown()（1773-1779：StopRaft → Stop → WalWriter::Stop）
      StopRaft：不再选举/心跳
      Stop    ：join accept → 关监听 fd → shutdown/join 所有 worker → 清 connections_
      WalWriter::Stop：排空队列、join IO 线程
```

**配置冻结矩阵**（S4b 应改为构造注入/Builder；在此之前只能靠调用者顺序）

| setter | 是否取锁 | 允许调用时机 | 迟调用后果 |
|---|---|---|---|
| `SetStateMachine` 1485-1491 | `latch_` | `Start` 前 | 替换 `state_machine_host_` 并裸指针交给 service；service 侧无锁 → UAF/race（LK15-13） |
| `SetSnapshotStore` 1477-1483 | `latch_` | `Start` 前 | 同上（`snapshot_service_->store_` 裸指针） |
| `SetTransport` 1721-1727 | `latch_` | `StartRaft` 前 | `StartElection` 在 1903/1973 **无锁读** `transport_`；`ReplicateOnce` 在 2069 持锁读 → 与写冲突 = data race |
| `SetClusterPorts` 1710-1719 | `latch_` | `StartRaft` 前 | 运行期改集群规模会 resize `next/match/last_ack`，与 RaftLoop/Query 的遍历竞态；quorum 突变 |
| `SetWalStorage` 1417-1423 | 无 | `RecoverFromWal` 前 | 替换 `wal_writer_`，与 Apply/Propose 的 WAL 调用 UAF |
| `SetSnapshotFile` 243 | 无 | `RecoverFromWal` 前 | v1 安装路径 UAF |
| `SetHardState` 283 | 无 | `StartRaft` 前 | `PersistHardStateLocked`（在 `latch_` 内）UAF |
| `SetSqlHandler` 249 | 无 | `Start` 前 | `HandleSql` 在 1506 **无锁读** `sql_handler_` → data race |
| `SetHeartbeatMs` / `SetElectionTimeoutMs` 326-327 | 无 | `StartRaft` 前 | RaftLoop 在 `latch_` 内读（1833/1847），与裸写冲突 = data race；时序突变 |
| `SetBindAddress` 319 | 无 | `Start` 前 | 只被 `Start` 读；迟调用无效 |
| `SetMaxConnections` 216 | atomic | 任意 | 安全 |
| `SetLeaseReadEnabled/Duration/MaxDrift` 1734-1750 | `latch_` | `Start` 前（运行期改动虽被锁保护，但会改变读路径语义） | 语义风险 |
| `SetSnapshotChunkBudget` 275 | atomic（service） | 任意 | 安全 |
| `SetMetrics` 1599-1684 | 无 lifecycle 锁；peer 段取 `latch_` | `SetClusterPorts` 后、HTTP 前（推荐） | ABBA（LK15-01）+ 指标 lambda 捕获 `this` 无注销（LK15-14） |
| `TcpTransport::SetPeerAddress` 2956-2962 | 无 | 任何 RPC 前 | `hosts_/ports_` 裸写，`Connect` 在 peer 锁内读 → data race |
| `TcpTransport::SetAuthToken` 572 | 无 | 任何 RPC 前 | `auth_token_` 裸写，`Connect` 在 peer 锁内读 → data race |
| `ReplicaServer::SetAuthToken` 1729 | `latch_` | `Start` 前 | 读侧 2693 也在 `latch_` 内，运行期改是安全的（但握手语义会变） |
| `SetFaultInjectionEnabled` 304 | 无 | `Start` 前 | `SetPeerFaults` 无锁读 |

### 5.5 线程契约（S4b 前必须显式化，对应 doc13 `R-TH-01/02/03/07`）

1. **`workers_` 只归 `ServeLoop` 线程**：push/erase 都在该线程；`Stop()` 在 join 之后才清空（1272-1286），
   靠 join 的 happens-before，不靠锁。任何"从别的线程遍历 `workers_`"都是 race。
2. **worker 退出顺序**：先 `Release()` 从 `connections_` 摘除、再 `CloseSocket`（2845-2855）；`Stop()` 先 `ShutdownSocket`
   唤醒阻塞的 worker、再 join、最后兜底清空（1261-1286）。这是 TSan 下验证过的顺序（注释 1253-1255、2842-2844）。
3. **`StartRaft`/`StopRaft` 无锁、不可并发/不可重入**（1758-1771）：两个线程同时 `StopRaft` = 双 join（UB）；
   两个线程同时 `StartRaft` = 对 joinable thread 赋值 = `std::terminate`。S4b 必须加 `lifecycle_latch_` + 状态枚举，
   且**线程字段与停止标志必须和线程所有权一起搬进 `RaftNode`**。
4. **`Start()` 只允许一次**；`Stop()` 后不可重启（`stop_`/`stopped_` 不复位，2645 会立刻退出 → 假成功）。
   现有测试是"杀节点→重建对象"，未覆盖同对象重启（doc13 R-TH-02）。
5. **`Shutdown()` 可重复调用**（`Stop`/`StopRaft`/`WalWriter::Stop` 都幂等），但**禁止在 worker/raft/快照/HTTP 线程内调用**
   （会 `stop_latch_` 自锁或 join 自己）；关机必须由主线程/控制线程做，且先停外部写线程。
6. **依赖对象生命周期**：`transport/hard_state/wal_storage/snapshot_store/host` 必须比 `ReplicaServer` 的全部线程活得久；
   `ReplicaServer::~ReplicaServer` 会 `Shutdown()`，但 `main` 的**早退路径**（例如 HTTP 绑定失败 return）会按声明逆序析构，
   可能在 server 之前析构 transport/hard_state → UAF（doc13 R-TH-07）。S4 后由 `RaftNode` 的 `RaftDeps` 注释 + 装配层 RAII 收口。
7. **`Shutdown` 期间仍可写**：没有 `stopping_` 标志，`Propose/Query/ReplicateOnce` 在 `StopRaft` 之后仍可能发 RPC、
   推进 commit（doc13 R-TH-03）。S4b 应先加 `stopping_` 或在 `StopRaft` 里降级 + 让 `Propose/Query` 快速失败。
8. **HTTP 线程只在 handler 内回调 Raft getter**（`/readyz` → `LeaderId`），不得在 handler 里做重活或调 `TakeSnapshot`；
   `SetMetrics` 必须早于 HTTP 启动（或修好 LK15-01 后锁外注册）。

---

## 6. 已知 ABBA / 自锁 / 竞态风险

> 级别沿用 doc13：P0 = 进 S4 前必须修；P1 = 进 S4a/4b 前必须修；P2 = 进 S5 前必须修；P3 = 记录。
> "现状"列：❌ 缺陷仍在；⚠ 部分存在/有正确写法但靠约定；✅ 已规避/已修；🔒 契约（当前正确，迁移时必须保持）。

### 6.1 风险总表

| ID | 级别 | 类型 | 位置 | 触发条件 | 现状 | S4/S5 处理 | 验收 |
|---|---|---|---|---|---|---|---|
| LK15-01 | **P0（B1）** | 真 ABBA | `SetMetrics` 1605-1683（peer 段 1664 持 `latch_` 注册）+ `metrics.cpp:83-84` Render 持 registry 锁回调 gauge + `http_server.cpp:195-203` | HTTP 已启动后并发 `/metrics` 与 `SetMetrics`（`bustub-replica/main.cpp:271-287` 就是这个顺序） | ❌ 仍存在。`metrics_test` 用安全顺序，覆盖不到 | 按 doc14 B1：`SetMetrics` 锁外注册；或强制 HTTP 晚于 SetMetrics | 新增 T-LK-01（HTTP 先行 + 并发 scrape，`timeout` 判挂起） |
| LK15-02 | **P0（迁移红线）** | 自锁（潜在） | `ReplicateOnce` 2067-2097 的锁区间 vs 2133-2138 的发送循环 | 把 `SendSnapshotToPeer` 放进任何 `latch_` 区间（历史/直觉写法） | ✅ 当前锁外发送（2097 已出锁）；纯靠结构 | S4a/S4b 逐字保持；禁止"顺手把快照发送移进锁内/重构到锁内 lambda" | T-LK-02 静态检查 + TSan |
| LK15-03 | P1 | 设计性重入 | `SnapshotService` 三把锁 → `SnapshotContext` 回调 → `latch_`（§3.4） | service 持锁期间回调取 `latch_` | 🔒 合法且必要；反向（`latch_`→service 锁）不存在 | 回调契约写进 `snapshot_service.h`/`raft_node.h`；禁止回调内调 service | 代码评审 + T-LK-03 |
| LK15-04 | P1 | 自锁（潜在） | `Apply()` 2535-2642 持 `apply_latch_` → `ApplyCommitted()` 2640 | `ApplyCommitted` 或其内部新增路径去取 `apply_latch_` | 🔒 当前不取（1459/1473 只取 `latch_`） | 迁移时若把 `ApplyCommitted` 抽成 RaftNode 私有方法，签名不得带"加 apply_latch_"语义 | 评审项 |
| LK15-05 | P1 | 自锁（潜在） | `log_append_latch_` 2009/2164 → `latch_` | `latch_` 临界区内调 `Propose()`/`StartElection()`/leader append 辅助函数 | 🔒 当前不调用 | 新增"leader append"辅助函数必须规定"调用方已持 `log_append_latch_`，未持 `latch_`" | 评审项 |
| LK15-06 | P1 | 交叉死锁（潜在） | `apply_latch_` 与 `log_append_latch_` 互不嵌套 | 未来把 Apply 路径与 Propose 路径合流（例如 follower 转 leader 后复用同一把日志锁），出现 `apply→log` 与 `log→apply` | 🔒 当前无交叉 | C15-5：保留两把外层锁，禁止合并/交叉 | 评审项 |
| LK15-07 | P1 | 竞态 | `InstallChunk`（`snapshot_service.cpp:236-344`）不碰 `apply_latch_`；`install_base` 无条件回退 commit/applied（`1179-1191`） | 快照安装期间同 leader 的 AE 从另一连接进来 → 提交点回退、重复 apply、match 虚高（R-SNAP-01/03） | ❌ 仍存在 | S5b 前修：`InstallChunk` 全程持 `apply_latch_`（注意外层是 `apply_latch_ → stage_latch_ → latch_`），`install_base` 改 `max()` + 失败回滚 | T-LK-04 并发安装/AE |
| LK15-08 | P1 | 竞态 | `ApplyCommitted` 三段结构（1451-1475）无公共互斥；`TakeSnapshot` 29 先读标号再序列化（`snapshot_service.cpp:27-47`） | leader 上 raft 线程 + 多客户端 Propose 并发调 `ApplyCommitted`；自动快照线程与 Apply 并发 | ❌ 仍存在（R-SNAP-10/R-INV-08） | S5b 前引入 `apply_mutex_`：`ApplyCommitted` 全程持、`TakeSnapshot` 持它完成"读标号+序列化"；**新锁不得制造反向边** | T-LK-05 快照标号/内容一致性 |
| LK15-09 | P1 | 长持锁 | `PersistHardStateLocked` 2359-2373 的 fsync 被 `Vote` 2457、`Apply` 2550（经 `StepDownLocked`）、`StartElection` 1953、`ReplicateOnce` 2107、`Query` 2306、`adopt_leader` 1173、`on_higher_term` 1149 在持 `latch_` 时调用 | 任一投票/降级/选举路径 | ⚠ 仍存在（R-LK-04）；性能取舍，不是死锁 | 不改结构（改=行为变化）；S4/S5 保留并在头文件标注"唯一历史例外"；S6 再评估锁外落盘 | 性能观测（非门禁） |
| LK15-10 | P1 | ABBA（潜在） | `TcpTransport::locks_[i]`：`Connect` 在锁内做 500ms connect + auth 写；11 处全部单锁 | 未来某路径同时持两把 `locks_`，且不同线程顺序相反 | 🔒 当前单锁 | C15-2/C15-10：禁止双持；批量发送必须逐 peer 加解锁或并发单锁 | 评审 + TSan |
| LK15-11 | P2/契约 | 长持锁（潜在） | `ShouldDrop` 的 `delay_ms` sleep 在 `fault_latch_` 外（2950-2952），且所有 RPC 在取 `locks_[i]` 前调用 `ShouldDrop`（如 3384/3392） | 若有人把 `ShouldDrop` 挪进 peer 锁 | 🔒 当前正确 | 保持"先注入判定、后取锁"的顺序 | 评审 |
| LK15-12 | P1 | 自锁/生命周期 | `Stop()` 持 `stop_latch_` join 线程（1247-1276）；`StartRaft/StopRaft` 无锁（1758-1771） | worker/raft/snapshot 线程回调 `Stop()/Shutdown()`；两线程并发 Start/Stop | ❌ 无防护（R-TH-01/02） | S4b 加 `lifecycle_latch_` + 状态枚举；禁止被 join 线程回调 | T-LK-06 |
| LK15-13 | P1 | 数据竞争/UAF | 运行期 setter：`transport_`（1903/1973 无锁读）、`state_machine_host_`（1452/1589 无锁读，且裸指针交给 service）、`sql_handler_`（1506 无锁读）、`TcpTransport::hosts_/ports_/auth_token_`、`heartbeat/election` 常量 | 在 `Start/StartRaft` 之后调用 setter | ⚠ 部分（`SetTransport/SetStateMachine/SetSnapshotStore` 取 `latch_`，但读侧没有；service 侧无锁） | C15-8：启动前冻结；S4b 构造注入 | TSan 定向用例（运行期 setter × 并发 RPC）当前预期红 |
| LK15-14 | P2 | 生命周期 | 指标 lambda 捕获 `this`（1605-1682）；registry 无注销；HTTP 先停靠调用者自觉 | Render 与 Shutdown 并发 | ⚠（R-TH-08） | C15-9：registry 生命周期包住 server + HTTP 先停；S5 引入注销句柄 | T-LK-01 子用例 |
| LK15-15 | P1 | 停机竞态 | `Shutdown` 无 `stopping_`；`Propose/Query/ReplicateOnce` 在 `StopRaft` 后仍可发 RPC/推进 commit/`ApplyCommitted` | 停机期间仍有客户端 Propose | ⚠（R-TH-03）；`Stop()` join 最坏 ~10s | S4b 加 `stopping_` 并在入口快速失败；`StopRaft` 顺带降级 | T-LK-06 |
| LK15-16 | P2（新观察） | 线程阻塞 | `ReplicateOnce` 在 **raft 线程**里调 `SendSnapshotToPeer`（2133-2138）→ 快照发送（8×64KiB，单块默认 3s 超时）+ `LoadForSend` 可能触发 `TakeSnapshot`（序列化/fsync/WAL 回收） | lagging follower + 大快照/半死链路 | ⚠ 现有设计把快照发送放在 raft 线程；常量推算最坏 24s 心跳停摆 | S5c/S5d 前评估：把快照发送移到独立线程/交给调用方驱动；迁移时至少保留"锁外发送"并加 `raft_stop_` 检查 | 压测：大快照 + 慢 follower 下的 CheckQuorum 稳定性 |

### 6.2 死锁链复盘 A：`ReplicateOnce` 持 `latch_` 调 `SendToPeer`（**迁移红线**）

```text
假设有人把 2133-2138 的快照发送循环移进 2068-2097 的 latch_ 临界区（"反正 need_snapshot 是锁内算出来的"）：

RaftLoop
 └─ ReplicateOnce
     └─ [持有 ReplicaServer::latch_]
         └─ snapshot_service_->SendToPeer(peer)
             ├─ LoadForSend → store_->LatestIndex()（store 锁，OK）
             │     └─ 若没有快照：TakeSnapshot() → take_latch_
             │           └─ context_.last_applied() → 取 ReplicaServer::latch_  ← 自锁（非递归 mutex）
             ├─ context_.current_term() → 取 latch_                              ← 自锁
             ├─ transport_->InstallSnapshotChunk(...) → locks_[peer]（3s 超时）
             ├─ reply.term 更高 → context_.on_higher_term() → StepDownLocked → 取 latch_  ← 自锁
             └─ 发完 → context_.on_snapshot_sent() → 取 latch_                    ← 自锁
```

**关键点**：
1. 这不是"可能偶发"的 ABBA，而是**确定性自锁**：只要 `SendToPeer` 在 `latch_` 内被调用，`last_applied`/`current_term`
   回调必然重入同一把非递归 mutex；Windows/Linux 都会挂死。注意：**同线程自锁 TSan 不一定报得出来**，
   现场表现是测试/进程永久挂起，所以必须靠静态检查 + `timeout` 兜底，不能只等 TSan。
2. 即使绕开回调（例如把 term 作为参数传入），**持锁发 RPC** 也会让 `RaftLoop` 心跳停 8×3s，CheckQuorum 退位；
   同时 `Propose`/`Query` 等 `latch_` 全部堵死。
3. 同理，`ReplicateOnce` 的 **AE 发送环节**（2099-2103）也在锁外；迁移时不要把"组包 + 发送"合并成一个"原子步骤"
   的直觉写成"锁内组装、锁内发送"。
4. **检查方法**：在 S4a/S4b 的 code review 中对着 diff 搜 `SendSnapshotToPeer|SendAppendEntries|transport_->|snapshot_service_->|state_machine_host_->`
   是否落在 `scoped_lock lock(latch_)` 的作用域内；T-LK-02 提供 grep 脚本草案。

### 6.3 死锁链复盘 B：`SetMetrics` ↔ `/metrics` scrape（现存活 ABBA）

```text
线程 A：bustub-replica 主线程                     线程 B：HttpServer 线程（/metrics）
SetMetrics(&metrics)                              HandleOne（http_server.cpp:195 持 HttpServer::latch_）
 ├─ 1605-1628 锁外注册若干 gauge/counter           └─ handler = metrics.Render()
 ├─ 1664 [取 ReplicaServer::latch_]                    └─ MetricsRegistry::Render 持 registry latch_（metrics.cpp:84）
 └─ 1665-1683 loop: metrics_->RegisterGauge(...)         └─ 遍历已注册 gauge → 回调 lambda
      └─ RegisterGauge 取 registry latch_  ← 等 B            └─ lambda 取 ReplicaServer::latch_（1605-1682）← 等 A
```

- **触发窗口真实存在**：`bustub-replica/main.cpp:271-286` 先 `http_server->Start()`，`:287` 才 `SetMetrics`。
  这中间如果有一个 `/metrics` 请求，且 A 已经注册了至少一个 gauge（1605 的 `raft_term` 等），就会死锁。
- `replicationd` 的顺序（433 `SetMetrics` → 445 HTTP）把窗口关上了，但这是**调用者约定**，代码没有强制。
- **修复（B1，S4 之前）**：`SetMetrics` 先把 peer 循环需要的数据取到局部（或把 peer 注册挪出 `latch_`），所有
  `Register*` 都在锁外调用；gauge lambda 保持"只读 + 短临界区"。修完后 T-LK-01 才能作为门禁。
- 注意 `MetricsRegistry::Render` 持 registry 锁**遍历并调用所有 gauge**，本身就是一个长临界区；S4 后如果
  `RaftNode` 的 gauge 更多，要保证每个 lambda 都只取 `latch_` 一次且不阻塞。

### 6.4 死锁链复盘 C：Stop/Shutdown 的 join 自锁

```text
若某个 worker 线程（例如 SQL handler 在停机时调用 server.Shutdown()）：
worker
 └─ Shutdown → StopRaft（join raft_thread_，OK）
             → Stop → [取 stop_latch_]（1247）
                 ├─ join ServeLoop（thread_）
                 ├─ join workers_（包含"自己"）     ← std::thread::join(self) = 死锁/异常
                 └─ 若自己已持 stop_latch_ 再被别的线程 join → 互相等待
```

- 契约：**`Stop()/Shutdown()` 只能由主线程/控制线程调用**；worker 内不得调用（当前无防护，LK15-12）。
- 另一条反例：`Stop()` 持 `stop_latch_` join 一个卡在 `Propose` 10s 轮询的 worker；若此时另一个线程也调 `Stop()`，
  它会阻塞在 `stop_latch_` 上最多 10s（幂等语义正确，但延迟放大）。
- `Shutdown` 的 `StopRaft` 先于 `Stop`：如果 raft 线程正卡在 `SendSnapshotToPeer`（最长 24s 推算），`StopRaft` 的 join
  会等它走完。这是 LK15-16 的停机侧代价。

### 6.5 竞态复盘 D：并发重复 apply / 快照标号（正确性，不是死锁）

- **并发重复 apply**：`ApplyCommitted`（1451-1475）在锁内判断 `target <= last_applied_` 并拷贝
  `(last_applied_, target]`，释放锁后才 `ApplyBatch`，最后 `max()` 写回。两个调用方（raft 线程 2151、客户端 Propose 2227、
  worker AE 2640）可同时进入 → 同一批 entries 被 apply 两次；对幂等状态机（KV `Put`）无害，对非幂等状态机（计数器/SQL 命令）
  就是错误。`last_applied_` 的 max 回写只保证标号单调，不消除重复。
- **快照标号/内容错位**：`TakeSnapshot` 在 29 读 `last_applied`，44/51 才序列化；中间 `ApplyCommitted` 可能在
  `ApplyBatch`（锁外）→ 快照可能包含 `up_to` 之后的条目，但 manifest 写的 index 是 `up_to`。重启时"快照标号 ≤ 内容实际进度"
  会重复重放 WAL 尾部（幂等状态机可容忍，否则错误）。
- **安装不串行**：`InstallChunk` 全程不取 `apply_latch_`，且 `install_base` 无条件 `commit=applied=index`（1183-1185），
  若期间 `Apply()` 已把 `commit_index_` 推得更高，会被回退（R-SNAP-01/03）。
- 这三条都属 `R-SNAP-10/R-INV-08/R-SNAP-01`，**S5b 前必须拍板**（doc14 B7）；迁移时"保持现状"不是可接受选项，
  但**也不能在 S4a/S4b 顺手改**——那会让"机械搬迁"变成不可二分的行为变化。

### 6.6 S4/S5 前检查清单（按文档顺序）

| 顺序 | 动作 | 对应 |
|---|---|---|
| 1 | 修 `SetMetrics` 锁外注册（B1） | LK15-01 |
| 2 | 把本文 §2/§3/§4 抄进 `tcp_transport.h`/`raft_node.h` 文件头；订正 406-410 的过期注释 | C15-1/2/3/4 |
| 3 | 给 `Start/Stop/StartRaft/StopRaft/Shutdown` 加 `lifecycle_latch_` + 状态（B6） | LK15-12 |
| 4 | 运行期 setter 冻结/断言（B6，注意 `chunked_snapshot_test.cpp:405` 有 Start 后 `SetTransport` 用法，不能只 assert） | LK15-13 |
| 5 | 写 T-LK-01/02/03 回归 | §8.5 |
| 6 | S5b 前：`apply_mutex_` 决策 + `install_base` 语义 + `InstallChunk` 串行化（B7） | LK15-07/08 |
| 7 | S5d 前：大快照/慢 follower 压测，决定快照发送是否移出 raft 线程 | LK15-16 |

---

## 7. S4/S5 迁移必须保持的 10 条契约

> 用法：S4a/S4b/S5a-S5e 每个子 commit 的 review 都对照这 10 条逐条打勾；
> 每条给出"契约 / 代码证据 / 违反现象 / 迁移动作 / 验收"。
> 与 doc12 §1.6 的 7 条不变量是超集关系（映射见 §9.2）。

### C15-1 唯一 Raft 锁对象与"字段+锁"原子搬迁

- **契约**：S4a/S4b 迁移 `latch_` 时必须是**同一个 mutex 对象换所有者**（`ReplicaServer::latch_` → `raft_core_.latch_`）；
  禁止"先加新锁、再删旧锁"的双锁窗口；状态字段与锁必须在同一个可编译 commit 内搬完；S4a 只允许"聚合 + 引用别名"，
  S4b 才换所有权（doc12 §4-R1）。
- **证据**：`tcp_transport.h:373`；当前全仓只有 `ReplicaServer` 一把 Raft 状态锁（69 处获取）。
- **违反现象**：两块内存各有一份 term/commit → 选主/提交错误；或 TSan 直接报 `latch_` 与旧字段的 race。
- **迁移动作**：S4a 用 `RaftCore &core_` + 字段引用别名；S4b 把 `core_` 改为 `RaftNode` 成员 + 删除 `ReplicaServer` 的字段别名（doc12 §4-R1 过渡态只允许 S4b–S5d 存在）。
- **验收**：TSan 全绿；`grep` 全仓只有一处 `mutex` 保护 `RaftState`。

### C15-2 锁偏序（4 条有序边 + 7 条禁止反向边）

- **契约**（写在 `raft_node.h` 文件头）：
  1. `apply_latch_ → latch_`（follower AE / v1 install）；
  2. `log_append_latch_ → latch_`（leader no-op / Propose）；
  3. service 锁（`take_latch_/stage_latch_/send_latch_`）`→ latch_`，仅经 `SnapshotContext` 回调；
  4. `latch_` 是"业务中心"但**不是最外层**：持 `latch_` 时只允许取 `Logger::sink_latch_`（以及 S4 前临时容忍的
     `SetMetrics` registry 边，修完 LK15-01 后也禁止）。
  **禁止反向边**：F1-F7（§3.3）。
- **证据**：§3.1 矩阵、§3.2 合法链、§3.4 回调表。
- **违反现象**：自锁（非递归 mutex）或 ABBA，Windows 上表现为偶发挂起、Linux TSan 报 `lock-order-inversion`。
- **迁移动作**：S4b 建议引入 debug 版 `LockLevel`（TLS 记录当前层级，`latch_` 获取时断言 level 单调）——只在 Debug 构建启用，零生产开销。
- **验收**：T-LK-02 静态检查 + TSan。

### C15-3 `latch_` 临界区禁止清单（含 2 条历史例外）

- **契约**：持 `latch_` 时禁止：任何 RPC/`transport_` 调用、`snapshot_service_` 调用、`state_machine_host_` 方法调用
  （`HasStateMachine()` 这种 inline 布尔读除外）、WAL 写入/写入型 WAL API、文件 IO、`std::this_thread::sleep`。
  **唯一历史例外**：`PersistHardStateLocked()` 的 fsync（被 Vote/StepDown/选举路径在锁内调用），
  以及 `Propose/StartElection` 在 **`log_append_latch_`**（不是 `latch_`）内等待 WAL 组提交（B5 性能取舍）。
- **证据**：`PersistHardStateLocked` 2359-2373；`Propose` 2184（`latch_` 已释放、`log_append_latch_` 仍持）；
  `Apply` 2609-2626（`latch_` 已释放、`apply_latch_` 仍持）。
- **违反现象**：锁内 fsync 让心跳/选举/Vote 全部排队（R-LK-04 放大）；锁内 RPC 直接自锁（F3/F5）。
- **迁移动作**：这两条例外要**原样保留并在头文件注释**；S6 再评估"锁外落盘"（那是行为变化，不能进 S4/S5 的纯移动）。
- **验收**：代码评审 + T-LK-02。

### C15-4 "释放后重取"结构逐字保留（§4 的 9 条路径）

- **契约**：§4.1 表中 9 条路径的"锁区间—锁外动作—重取"三段结构，S4a/S4b/S5 只允许改前缀（`raft_node_->`），
  不允许合并区间、不允许把锁外动作挪进锁内、不允许把重取提前。
- **证据**：§4.2 逐条行号。
- **违反现象**：§4.3 反例——死锁（F1/F2/F3/F5）或长时间停摆。
- **迁移动作**：逐字 diff；S5 每批 commit 后跑 TSan（doc12 §2.0 模板）。
- **验收**：TSan + T-LK-02 + 10 次 `ReplicateOnce` 压测无挂起。

### C15-5 `apply_latch_` / `log_append_latch_` 分工 + 快照串行化决策

- **契约**：
  1. 保留两把**互不嵌套**的外层锁：follower 的 `apply_latch_`、leader 的 `log_append_latch_`；禁止合并成一把
     "日志大锁"，也禁止 `apply_latch_` ↔ `log_append_latch_` 交叉。
  2. `ApplyCommitted` 不得取 `apply_latch_`（`Apply()` 已持有）；`ApplyCommitted` 若新增 `apply_mutex_`，
     顺序必须是 `apply_latch_ → apply_mutex_ → latch_`，且不得与 `TakeSnapshot` 的 `take_latch_` 形成环。
  3. S5b 之前必须拍板 `R-SNAP-01`：`InstallChunk` 全程持 `apply_latch_`（外层）→ `snapshot_stage_latch_` → `latch_`；
     `install_base` 改 `max()` 且失败可回滚。
- **证据**：`apply_latch_` 2535/1542；`log_append_latch_` 2009/2164；`install_base` 1179-1191。
- **违反现象**：v1/v2 安装互斥不一致（当前 R13 遗留）；提交点回退/重复 apply。
- **迁移动作**：S5b 单独 commit 实现，配 T-LK-04/T-LK-05；不可混进 S4 的机械 commit。
- **验收**：T-LK-04/05 + `snapshot_state_test`/`chunked_snapshot_test`。

### C15-6 线程所有权与生命周期

- **契约**：
  1. `raft_thread_`、`stop_/raft_stop_`、join/幂等逻辑必须**与线程所有权一起**搬进 `RaftNode`（S4b）；搬运时先补
     `lifecycle_latch_` + 状态机（Stopped/Starting/Running/Stopping），保证 Start/Stop/StartRaft/StopRaft/Shutdown
     幂等、不可并发、可以从错误中恢复（doc13 R-TH-01/02）。
  2. `Shutdown` 顺序保持：停外部写线程 → HTTP 停 → `StopRaft`（先不选举/心跳）→ `Stop`（join accept/worker）→ `WalWriter::Stop`（排空队列）。
     `replicationd` 目前依赖"`http_server` 先于 `server` 析构"的隐式顺序，S4b 的 `ReplicaApp` 应改为显式 `Stop`。
  3. 禁止在 worker/raft/快照/HTTP 线程内调 `Stop/Shutdown`。
  4. 依赖对象（transport/hard_state/wal/store/host）必须比 `RaftNode` 的所有线程活得久；S4b 起由 `RaftDeps` 的
     "借用指针 + 生命周期由装配者保证"注释 + `ReplicaApp` RAII 收口（doc13 R-TH-07）。
- **证据**：`Start` 1211-1242、`Stop` 1244-1287、`StartRaft` 1758-1764、`StopRaft` 1766-1771、`Shutdown` 1773-1779；
  `replicationd.cpp:489-507`、`bustub-replica/main.cpp:408-415`。
- **违反现象**：`std::terminate`（对 joinable thread 赋值/析构）、double join、UAF、停机 fd 复用（double close）。
- **迁移动作**：S4b 专属 commit；线程字段 + 生命周期锁 + 状态枚举一次搬完；`Start()` 保持"只允许一次"。
- **验收**：T-LK-06（并发 Stop/幂等/外部 setter）+ 进程级重启压测（`verify_p5.sh`）。

### C15-7 `SnapshotContext` 回调契约（13 个回调节点）

- **契约**：
  1. service 持锁时只回调"短临界区读写 `latch_`"；回调内禁止调 service 公有方法、发 RPC、长 IO、sleep（§3.4）。
  2. `adopt_leader` 保持"`term > current` 才 StepDown 清票；`term == current` 只 BecomeFollower + persist"（doc12 陷阱 1）；
     `on_higher_term` 保持"先比较再 StepDown"。
  3. 回调签名变更（`on_higher_term` void→bool、`adopt_leader` 失败时 `reply.term` 先赋值）是 doc14 B4 的行为修复，
     必须独立 commit + 独立测试，不得混进 S4/S5 的纯移动。
- **证据**：`snapshot_service.h:23-37`；实现 `tcp_transport.cpp:1116-1191`；调用点 §3.4 表。
- **违反现象**：自锁（回调内调 `TakeSnapshot`/`SendToPeer`）；快照 term 语义变化导致投票安全/降级遗漏。
- **迁移动作**：把 §3.4 表原样写进 `snapshot_service.h`/`raft_node.h` 回调注释；S4 时回调实现改调 `RaftNode` 方法，但锁上下文不变。
- **验收**：T-LK-03 + `cluster_faults_test`/`symmetric_raft_test`。

### C15-8 配置冻结与依赖注入

- **契约**：所有 setter（§5.4 表）在 `Start()/StartRaft()` 前完成；S4b 改为构造注入/Builder（doc10 §3.1）；
  在彻底改构造前，`ReplicaServer` 至少加 lifecycle 断言/日志告警。**注意不能 assert-only**：`chunked_snapshot_test.cpp:405`
  有 Start 后 `SetTransport` 的既有用法（doc14 B6），S4 前要先改测试或提供分阶段启动 API。
- **证据**：`SetStateMachine` 1485-1491（`state_machine_host_` 裸指针交给 service）；`SetTransport` 1721-1727；
  `StartElection` 1903/1973 无锁读 `transport_`；`HandleSql` 1506 无锁读 `sql_handler_`。
- **违反现象**：TSan data race；service 用旧 `host_` 指针 → UAF（R-LK-05）。
- **迁移动作**：S4b 的 `RaftDeps` 从 3 个依赖扩到 doc12 §1.4 的 6 个（transport/wal_writer/snapshot_service/…），
  全部构造时注入；delete/omit 运行期 setter。
- **验收**：T-LK-06 子用例（运行期 setter 当前预期红，修后绿）+ ASan。

### C15-9 指标/HTTP 与 Raft 锁的分离

- **契约**：
  1. `SetMetrics` 必须在 `latch_` 外调用 `Register*`（B1）；gauge lambda 只做只读、短临界区，不进入写路径、不发 RPC。
  2. `MetricsRegistry` 生命周期必须包住 `ReplicaServer`；`HttpServer` 必须在 `Shutdown` 之前停（两个 main 均已这样做，
     但要写成 `ReplicaApp` 的不变量）。
  3. HTTP handler 内不得做重活、不得调 `TakeSnapshot` 等服务方法。
- **证据**：`SetMetrics` 1599-1684；`metrics.cpp:66-84`；`http_server.cpp:195-203`；`bustub-replica/main.cpp:409-415`。
- **违反现象**：LK15-01 ABBA；Render 期间 `latch_` 争用；Shutdown 后 gauge 访问已析构对象。
- **迁移动作**：S4a 之前完成锁外注册；S5 后可给 `MetricsRegistry` 加 `UnregisterOwner` 句柄。
- **验收**：T-LK-01 + `metrics_test`。

### C15-10 时序常量、网络收尾与单 peer 锁

- **契约**：
  1. §5.3 常量表**逐字不变**（10ms/1ms/2s/10s/500ms/3×/200ms/500ms/3000ms/50ms/300ms/150ms/20ms/64KiB/8/500ms/20ms）。
  2. `TcpTransport` 每线程只持一把 `locks_[i]`；`ShouldDrop` 判定在取锁之前；`RecordRpc` 在锁外。
  3. `Stop()` 的 fd 收尾顺序：join accept → 关 listen fd → shutdown 唤醒 worker → join worker → 兜底清 `connections_`；
     worker 退出先摘 `connections_` 再 close。`SocketHandle` 的所有权只能由 worker/Stop 其中之一释放（禁止 double close）。
  4. `RaftTransport` 实现（TCP/InMemory/Faulty）必须满足"调用方不持 Raft 锁"；测试用的 handler 里直接调目标
     `ReplicaServer::Apply()` 是允许的（不同对象的锁），但不得回调**同一对象**的 Raft 方法。
- **证据**：`tcp_transport.cpp:245/133/136/157/160`；`SendAppendEntries` 3384-3400；`Stop` 1244-1287；worker 收尾 2845-2855；
  `in_memory_raft_transport.h` handler 注入。
- **违反现象**：时序敏感用例偶发失败（`LeaderNoopCommitsBeforeRead`）；TSan fd race；ABBA。
- **迁移动作**：纯移动 + 逐字 diff；S5d 后连续 10 次压测。
- **验收**：`tcp_robustness_test --gtest_repeat=10 --gtest_shuffle`、`multi_node_test` 10 次、`symmetric_raft_test`。

---

## 8. 验收测试

### 8.1 门禁总览

| 组 | 目的 | 命令（模板） | 通过判据 | 平台 |
|---|---|---|---|---|
| 构建 | 编译通过 | `cmake --build build -j8 --target <targets>`（Windows）/ `build-linux`（Linux） | 0 error | 两平台 |
| 单测 | 功能回归 | `./build/test/<target> --gtest_brief=1` | 全绿（Windows 已知红见 §8.7） | 两平台 |
| **TSan** | 锁序/数据竞争 | `build-tsan` + `TSAN_OPTIONS="halt_on_error=0"` 逐 target 跑 | **0 个 `WARNING: ThreadSanitizer`**（尤其 `lock-order-inversion`/`data race`） | **仅 Linux/WSL** |
| **多节点** | 真实 TCP 选主/复制/故障 | `symmetric_raft_test`、`multi_node_test`、`election/prevote/partition/cluster_faults`、`tcp_robustness --gtest_repeat=10`、`verify_p4.sh` | 全绿、无超时 | Linux（Windows 部分 skip） |
| **快照** | 快照/安装/恢复一致性 | `snapshot_test`、`snapshot_state_test`、`chunked_snapshot_test`、`compaction_test`、`crash_matrix_test`、`durability_test` | 全绿；快照下标/内容一致 | Linux（Windows 有已知红） |
| 定向锁序 | ABBA/自锁回归 | T-LK-01..06（§8.5，建议新增） | 无挂起、无 TSan 报告 | Linux |
| 压测 | 时序稳定 | `ci.sh --quick`、`verify_p5.sh`（soak） | 0 失败、线程数不增长 | Linux |

### 8.2 TSan（锁序/数据竞争）——S4/S5 每批必跑

```bash
# 1) 构造（与 scripts/linux/ci.sh:151-161 一致；RelWithDebInfo + 显式 -fsanitize=thread）
cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=thread"

# 2) 构建锁相关 target（S4 基线 + S5a-S5d 扩展）
cmake --build build-tsan -j"$(nproc)" --target \
  multi_node_test election_test replication_protocol_test \
  symmetric_raft_test snapshot_state_test chunked_snapshot_test \
  durability_test linearizability_test dst_test \
  replication_concurrency_test tcp_robustness_test metrics_test

# 3) 逐 target 跑，收集报告（halt_on_error=0 保证一次跑完所有 race）
for t in multi_node_test election_test replication_protocol_test \
         symmetric_raft_test snapshot_state_test chunked_snapshot_test \
         durability_test linearizability_test dst_test \
         replication_concurrency_test tcp_robustness_test metrics_test; do
  TSAN_OPTIONS="halt_on_error=0" "./build-tsan/test/$t" --gtest_brief=1 \
    >"/tmp/tsan_$t.log" 2>&1 || echo "FAILED $t"
done
grep -l "WARNING: ThreadSanitizer" /tmp/tsan_*.log && echo "RACE FOUND" || echo "TSAN CLEAN"
```

**判据**：
- 0 条 `WARNING: ThreadSanitizer: data race`；
- 0 条 `WARNING: ThreadSanitizer: lock-order-inversion`（TSan 会给出两条相反顺序的栈，是 ABBA 的机器证据）；
- 测试本身不能 hang：每个 target 外套 `timeout 300`，把"死锁"变成失败而不是 CI 卡死。
- **平台限制**：Windows/MinGW 无 TSan（doc12 R11），S4/S5 的锁验收必须落在 Linux/WSL。

### 8.3 多节点真实 TCP

| 用例 | 覆盖的契约/风险 | 备注 |
|---|---|---|
| `symmetric_raft_test`（3 节点真实 socket 选主/故障切换/重启追平） | C15-4/6，LK15-02 | Windows `GTEST_SKIP`（`symmetric_raft_test.cpp:74-76`） |
| `multi_node_test`（5 节点选主/两 follower 故障/失 quorum/ReadIndex 拒绝旧 leader/LeaderNoop/lease 回退） | C15-7/10，时序敏感 | **整文件 POSIX-only**（`multi_node_test.cpp:32`） |
| `election_test` / `prevote_test` | 选举/PreVote 的锁外 RPC 结构（C15-4） | `prevote_test` POSIX-only（假 peer raw socket） |
| `partition_test` / `cluster_faults_test` | 分区下 `StepDown`/lease/ReadIndex | |
| `replication_concurrency_test` | "状态查询不被慢 follower 阻塞"（C15-4/10） | POSIX-only（blackhole socket） |
| `tcp_robustness_test --gtest_repeat=10 --gtest_shuffle` | 连接/线程回收、Stop 幂等、fd 收尾（C15-10） | `ci.sh:130-131` |
| `verify_p4.sh <base_port>`（3 个 `replicationd` 进程 + raftctl 真集群） | 真实多进程选主/复制/快照/在线备份 | `scripts/linux/verify_p4.sh`；Linux |
| `verify_p5.sh <base_port>`（故障注入 + kill -9 + soak） | 停机/崩溃/重启/线程回收 | `SOAK_SECONDS=20`（CI 默认）/60（S4b 验收建议） |

**建议的 S4b 组合命令**：

```bash
./build-linux/test/symmetric_raft_test --gtest_brief=1
./build-linux/test/multi_node_test --gtest_brief=1
./build-linux/test/multi_node_test --gtest_repeat=10 --gtest_brief=1   # 时序敏感点
BUILD_DIR=$PWD/build-linux bash scripts/linux/verify_p4.sh 23000
BUILD_DIR=$PWD/build-linux SOAK_SECONDS=60 bash scripts/linux/verify_p5.sh 24000
```

### 8.4 快照

| 用例 | 覆盖 | 备注 |
|---|---|---|
| `snapshot_test`（v1 InstallSnapshot 恢复新 follower） | C15-4/5 | |
| `snapshot_state_test`（状态机序列化/世代/损坏拒绝/旧格式迁移） | C15-7 | Windows 可跑（不涉集群） |
| `chunked_snapshot_test`（分块安装/乱序续传/坏块拒绝/幂等/重启/集群内落后 follower） | C15-5，LK15-07/08 | 集群用例 POSIX-only（`:306`）；Windows 4/5 有已知红（B9） |
| `compaction_test`（快照后 WAL 回收/日志前缀压缩） | C15-5 | |
| `crash_matrix_test`（fsync 前/后 kill -9 恢复） | 持久化语义 | |
| `durability_test`（fsync-before-ACK / 投票持久化） | LK15-09 的语义正确性 | |
| `fault_injection_test`（快照/WAL 落盘失败不回 ACK、不回收日志） | 失败路径 | |

**必须断言的快照不变量**（S5b 验收）：
1. `snapshot.index <= last_applied`，且重启后 `snapshot.index <= commit_index`；
2. 同一 index 重复 take/install 幂等（不产生新世代、不重复 apply）；
3. 安装期间并发 AE 不得让 `commit_index_/last_applied_` 回退（T-LK-04）；
4. 快照 manifest 的 index/term/bytes/crc 与内容一致（T-LK-05）。

### 8.5 定向锁序回归（建议新增，挂在 CI 的"锁"分组）

| ID | 用例 | 复现/断言 | 当前预期 |
|---|---|---|---|
| **T-LK-01** | `SetMetrics` ↔ `/metrics` 并发 | 按 `bustub-replica/main.cpp:271-287` 的顺序：先 `HttpServer::Start`，再 `SetMetrics`，同时另一线程循环 `GET /metrics` 100 次；`timeout 60` 判失败 | **当前预期挂起（红）**；修 B1 后必须绿 |
| **T-LK-02** | 锁内禁止调用静态检查 | 脚本/grep：`ReplicateOnce`/`TakeSnapshot`/`Apply`/`Query` 的 `scoped_lock lock(latch_)` 作用域内不得出现 `SendSnapshotToPeer|SendAppendEntries|transport_->|snapshot_service_->|state_machine_host_->|wal_writer_->`（白名单：`PersistHardStateLocked`） | 当前应绿（作为回归护栏） |
| **T-LK-03** | SnapshotContext 回调不自锁 | 用 `InMemoryRaftTransport`/mock service 驱动 `TakeSnapshot`+`SendToPeer`，在回调里断言"当前线程未持 service 锁"（debug 计数） | 建议绿 |
| **T-LK-04** | 分块安装 vs 并发 AppendEntries | follower 正在 `InstallChunk` 时另一连接持续发 AE；断言 `commit_index_/last_applied_` 单调、match 不虚高 | **当前预期红**（R-SNAP-01），S5b 修后绿 |
| **T-LK-05** | 快照标号/内容一致性 | 自动快照与持续 Propose 并发 100 次；重启后断言"快照 index 对应的状态 == 重放 WAL 尾部后的状态" | **当前有概率红**（R-SNAP-10），S5b 修后绿 |
| **T-LK-06** | 生命周期/配置冻结 | ① 两线程并发 `Stop()`/`StartRaft()`（幂等/不 UB）；② worker 内调 `Shutdown()` 应被拒绝（当前无防护，先记录为红）；③ 运行期 `SetTransport/SetStateMachine/SetSqlHandler` × 并发 RPC（TSan） | 当前红/部分红；S4b 后绿 |

**T-LK-02 的 grep 草案**（可放进 `scripts/linux/ci.sh` 的 lint 阶段，未落地）：

```bash
# 近似检查：latch_ 临界区（从 scoped_lock lock(latch_) 到其所在块结束）里出现网络/服务调用即报警
# 精确实现建议用 clang-query/clang-tidy 的 cxxMemberCallExpr 匹配；这里先用行号区间白名单 + 人工 review。
grep -n "scoped_lock lock(latch_)" src/replication/tcp_transport.cpp
# 人工核对每个区间内是否出现：transport_-> / snapshot_service_-> / state_machine_host_-> / wal_writer_-> / SendSnapshotToPeer
```

### 8.6 验收记录模板

| 检查项 | 命令/证据 | 结果 | 平台 | 执行人/日期 |
|---|---|---|---|---|
| TSan（12 targets） | `build-tsan` + `grep WARNING` | 0 race / 0 hang | WSL Ubuntu | |
| 多节点（3/5 节点） | `symmetric_raft_test`、`multi_node_test`×10 | 全绿 | Linux | |
| 真实多进程 | `verify_p4.sh`、`verify_p5.sh SOAK_SECONDS=60` | 全绿 | Linux | |
| 快照 | `snapshot_state_test`、`chunked_snapshot_test`、`compaction_test` | 全绿 | Linux | |
| 定向锁序 | T-LK-01..06 | 修后全绿 | Linux | |
| Windows 构建 | `cmake --build build -j8 --target <targets>` | 0 error（已知红除外） | Windows | |
| 已知红登记 | B9（Windows chunked_snapshot 4/5） | 记录，不阻塞 | Windows | |

### 8.7 平台与已知红

1. **Windows**：无 TSan；`multi_node_test`/`prevote_test` 整文件 POSIX-only；`symmetric_raft_test`、`chunked_snapshot_test` 的集群用例
   `GTEST_SKIP`；`chunked_snapshot_test` 在本机有 4/5 失败（`B9`：`SnapshotStore::SaveFromFile` 对只读句柄 fsync 返回 EBADF）。
   → **Windows 全绿不能作为 S4 验收口径**（doc14 B3/B9）。
2. **WSL/Linux**：S4/S5 的唯一合法锁验收平台；注意 `build-tsan` 与 `build-linux` 分开，避免旧二进制。
3. **时序敏感用例**：`multi_node_test.LeaderNoopCommitsBeforeRead` 曾偶发超时（doc11 §7.3），S5d 后要求连续 10 次通过；
   不要为了让它在慢机器上过而改 `sleep_for` 常量（C15-10）。
4. **快照测试的内存/磁盘**：`chunked_snapshot_test` 会写世代目录，Windows 上记得清理；Linux CI 用 `mktemp`。

---

## 9. 与 doc12/13/14 的差异与同步项

### 9.1 事实更正（以本文/当前代码为准）

| 旧文档说法 | 当前事实 | 影响 |
|---|---|---|
| doc13 §1.1 锁表**不含 `log_append_latch_`** | P0-2 新增（`tcp_transport.h:393`），2 处获取 | S4a 迁移清单必须包含它；否则 leader 写日志顺序保护丢失 |
| doc13 §1.1 列出 `snapshot_send_latch_`/`snapshot_take_latch_`/`snapshot_stage_latch_` 在 `ReplicaServer` | **S3 已删除**，只剩 `SnapshotService` 的 3 把 | 不要按旧字段表迁移；C15-1 的"字段+锁"清单以 §2 为准 |
| doc13/doc12 说 `raft_snapshot_send_ratio` 恒 0 | 指标与相关死向量**已整体删除** | 无需再修；`SnapshotService` 里没有 `SendProgress`（该建议未落地，也不再需要） |
| doc13 §1.2 的行号（`Apply()` 2535、`InstallSnapshot()` 1544 等） | `Apply()` 恰好一致；`InstallSnapshot()` 当前是 1542；多数函数比 doc13 早 10~20 行 | 引用以本文 §4/附录 A 为准 |
| `tcp_transport.h:406-410` 注释"串行化 Apply 和 Serialize" | **该 mutex 已被删除**（R-SNAP-10 未修） | S4a 改注释时订正，避免误以为有 `apply_mutex_` |
| doc12 §1.6 "7 条锁序不变量" | 本文扩展为 **10 条契约**（新增 C15-5/8/9，其余合并/细化） | 见 §9.2 |

### 9.2 doc12 §1.6 → 本文 C15 映射

| doc12 §1.6 | 本文 |
|---|---|
| 1 `apply_latch_ → latch_` | C15-2 / C15-5 |
| 2 快照侧锁 → `latch_`（仅回调） | C15-2 / C15-7 |
| 3 `latch_` 内禁 RPC/WAL/fsync/host/snapshot/文件 IO | C15-3（含 2 条例外） |
| 4 host 锁与 `latch_` 不嵌套 + `ApplyCommitted` 三段结构 | C15-3 / C15-4 / C15-5 |
| 5 禁止 `latch_` → 快照锁 | C15-2（F3） |
| 6 Facade 不得持自己的锁再调 RaftNode | C15-1 / C15-6（S4b 装配层） |
| 7 指标 gauge 只读、不进入写路径 | C15-9 |
| （doc12 未覆盖） | C15-8 配置冻结 / C15-10 时序与网络收尾 |

### 9.3 待回填/待办（不属于本文交付，供 lead/后续步骤认领）

1. `00_总纲.md` 的文档索引只到 11，12-15 尚未登记（本文未改，避免越权）；建议 S6 文档收口时统一补。
2. doc13/doc14 的 P1 状态标记需要按 §6.1 更新（`R-LK-01` 的"文档化"部分由本文覆盖，头文件注释仍未落地；`R-LK-02` 已解决；`R-LK-03/04/05/06/07` 与 `R-TH-01/02/03/07` 仍在）。
3. 本文的 T-LK-01..06 尚未落地为代码；S4a 前至少落地 T-LK-01/02（成本最低、收益最高）。
4. B5（`log_append_latch_` 跨越阻塞 WAL）是**有意的性能取舍**：S4/S5 不得为吞吐撤锁；若要修，走 doc13 §3.2 方案 B
   （WAL 记录加 index），属独立任务并带磁盘格式版本号。

---

## 附录 A 行号索引速查（当前基线）

| 符号 | 位置 |
|---|---|
| `ReplicaServer` 构造 + SnapshotContext 13 回调 | `tcp_transport.cpp:1116-1203` |
| `Start` / `Stop` / `ConnectionCount` | `1211-1242` / `1244-1287` / `1289-1292` |
| `RecoverFromWal` / `LoadHardState` | `1294-1402` / `1404-1415` |
| `CompactWal` | `1427-1445` |
| `ApplyCommitted` | `1451-1475` |
| `SetSnapshotStore` / `SetStateMachine` / `TakeSnapshot` | `1477-1483` / `1485-1491` / `1493` |
| `HandleSql` | `1495-1512` |
| `LastApplied` / `CurrentTermCommitted` / `SnapshotIndex/Bytes` | `1514-1528` |
| `InstallSnapshot`（v1，持 `apply_latch_`） | `1541-1597` |
| `SetMetrics`（含 ABBA 边 1664-1683） | `1599-1684` |
| `SetClusterPorts` / `SetTransport` / lease setters | `1710-1750` |
| `StartRaft` / `StopRaft` / `Shutdown` | `1758-1764` / `1766-1771` / `1773-1779` |
| `AdvanceCommitLocked` / `RaftLoop` | `1804-1814` / `1816-1861` |
| `StartElection`（4 段锁 + 2 段 RPC + no-op） | `1863-2055` |
| `ReplicateOnce`（组包→锁外 RPC→锁外快照→重取） | `2057-2152` |
| `Propose` | `2154-2237` |
| `Query`（ReadIndex/lease 重取） | `2239-2357` |
| `PersistHardStateLocked` / `BecomeFollowerLocked` / `StepDownLocked` | `2359-2373` / `2394-2400` / `2402-2408` |
| `Vote`（整段持 `latch_` + 2 次 fsync） | `2410-2464` |
| `Stats` / `ReapWorkers` / getters | `2481-2531` |
| `Apply`（follower AE） | `2533-2642` |
| `ServeLoop` / `ServeConnection` | `2644-2687` / `2689-2856` |
| `TcpTransport` ctor / `RecordRpc` / fault 注入与 `ShouldDrop` | `2861-2869` / `2903-2914` / `2916-2954` |
| `Connect` / `Warmup` | `2964-3005` / `3007-3012` |
| `TcpTransport::Propose/Query/.../SendAppendEntries` | `3014-3421` |
| `StateMachineHost` 8 方法（各取 `latch_`） | `state_machine_host.cpp:11-58` |
| `SnapshotService::TakeSnapshot` / `LoadForSend` | `snapshot_service.cpp:23-87` / `89-106` |
| `SnapshotService::SendToPeer`（8 个 `send_latch_` 短段） | `108-233` |
| `SnapshotService::InstallChunk`（`stage_latch_` 258-340） | `236-344` |
| `WalWriter::Submit`（阻塞等 fsync） / `Stop` | `wal_writer.cpp:63-73` / `48-61` |
| `MetricsRegistry::Render` / `Register*` | `metrics.cpp:83-84` / `66-81` |
| `HttpServer::HandleOne`（持锁执行 handler） | `http_server.cpp:170-211` |

## 附录 B 术语

| 术语 | 含义 |
|---|---|
| **锁区间/临界区** | `std::scoped_lock` 的作用域（本仓全部用 RAII，没有手工 lock/unlock） |
| **释放后重取** | 同一线程先释放锁做阻塞工作（Apply/RPC/WAL），再重新获取写回状态；§4 的 9 条结构 |
| **锁外调用** | 在**任何** Raft 锁（含 `latch_`/`apply_latch_`/`log_append_latch_`/service 锁）之外调用 `transport_`/`snapshot_service_`/`state_machine_host_`/`wal_writer_` |
| **ABBA** | 两条线程以相反顺序获取同一对锁；本文特指 `latch_ ↔ MetricsRegistry::latch_` |
| **自锁** | 同一线程对非递归 `std::mutex` 重复加锁（`ReplicateOnce → SendToPeer → 回调 → latch_` 类） |
| **叶子锁** | 获取它之后不再获取任何其他锁的锁（`connections_latch_`/`locks_[i]`/`fault_latch_`/`send_latch_`/host） |
| **S4a/S4b/S5a-S5e** | doc12 的迁移步骤：S4a 聚合、S4b 所有权迁移、S5a-S5e 算法方法分批迁移 |
| **R-SNAP-01/03/04/07/10、R-LK-04..07、R-TH-01..08、R-INV-04/08** | doc13/doc14 的风险编号，本文 §6.1 给出当前状态 |
