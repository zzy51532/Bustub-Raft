# RaftNode 风险审查

> 时间：2026-11-26。范围：`src/include/replication/tcp_transport.h`、`src/replication/tcp_transport.cpp` 中 `ReplicaServer` 的字段/方法（即将抽成 `RaftNode` 的部分，见 `11_Phase1-6检查与剩余问题.md` §4.3），以及 `raft_state.h`、`snapshot_service.h/.cpp`、`state_machine_host.h/.cpp`。
> 方法：**只读静态审查**。为确认语义另外读了 `log_store.h`、`wal_writer.cpp`、`hard_state.cpp`、`metrics.h/.cpp`、`startup.cpp`、`tools/bustub-replica/main.cpp` 与相关测试；**未修改任何源文件，未编译、未跑测试**。
> 风险级别：**P0** = 违反 Raft 安全性/可能丢已提交数据，抽取前必须修；**P1** = 并发/生命周期/契约缺陷，本轮应修；**P2** = 防御性/可观测/性能，建议修；**P3** = 记录，不阻塞。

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

> **对本文的直接影响**：§0 的 P0/P1 风险清单与 §5 的验收/回滚点写于修复前。最终闭合情况：
> P0（R-INV-01/05）✅ 关闭；R-SNAP-01/02/03/04、R-LK-02/03、R-TH-01/02/03/04/07、R-INV-02/03/04/08 ✅ 关闭；
> R-SNAP-07 ✅ 契约文档化；仍开放：R-SNAP-05/06/10、R-INV-06/09、R-INV-11..15（T09/T14 未执行，见 doc20 §6）。
> 文中"抽取 RaftNode 之前先修 P0"的建议已在 S4 前执行（T04/T05/T06 + T05T/BL）。

## 0. 结论（先看这一页）

- 当前实现的**基础路径是对的**：投票前 fsync、PreVote 不改状态、no-op 提交后才允许 ReadIndex、分块快照有 CRC/续传、Shutdown 顺序（Raft→连接→WAL）方向正确。已有 171 用例与 TSan 0 的基线。
- 但**并发与异常路径没有被同一套不变量收口**：`latch_` 之外有 3 条会改日志/提交点的线程（客户端 Propose、follower Apply、快照 install），而 `apply_latch_` 只覆盖其中一条；这直接产生 2 个 P0 与 1 组 P1。
- 抽取 `RaftNode`（Phase 4 收尾）之前建议先修 P0 + 与抽取强耦合的 P1，否则会把"隐式锁序 + 隐式线程契约"搬进新类，之后更难修。

| ID | 级别 | 主题 | 位置 | 影响 |
|---|---|---|---|---|
| R-INV-01 | **P0** | `Vote()` 抬 term 不降级 → 同任期双 leader | `tcp_transport.cpp:2427-2439` | 旧 leader 可用新 term 发 AppendEntries/提交，可覆盖已提交条目 |
| R-INV-05 | **P0** | 并发 Propose/no-op 的 `log_` 顺序与 WAL 入队顺序可交换 | `tcp_transport.cpp:2213/2218`、`2065/2072`、`wal_writer.cpp:63-73` | 重启后逻辑下标重排；同 term 冲突检测（只比 term）无法发现 → 日志分叉 |
| R-SNAP-01 | **P1** | 分块 install 不与 AppendEntries/Apply 串行（v1 有 `apply_latch_`，v2 没有） | `tcp_transport.cpp:1539-1541`、`snapshot_service.cpp:236-344` | 可能丢弃已 ACK 的日志条目 |
| R-INV-08 | **P1** | `ApplyCommitted()` 无串行；`last_applied_` 读→apply→写回可被插入 | `tcp_transport.cpp:1455-1479`，调用点 `2193/2260/2640` | 同一批 entries 重复 Apply；`LastApplied` 抖动 |
| R-INV-14 | **P1** | lease 安全参数未校验，`max_clock_drift_ms_` 是死配置 | `tcp_transport.cpp:1751-1767`、`1769-1773` | 配置错即违反 lease 安全性 |
| R-SNAP-10 | **P1** | 快照标号 `up_to` 可能落后于被序列化的实际状态 | `snapshot_service.cpp:27-44`、`tcp_transport.cpp:1476-1478` | "快照 = 某下标完整状态"契约被破坏；非幂等状态机会错 |
| R-LK-02 | **P1** | SnapshotService 抽走后 `ReplicaServer` 仍留一份同名锁/字段（死代码 + 死指标） | `tcp_transport.h:467-491`、`1685-1695` | 下一步极易锁错/读错状态 |
| R-LK-03 | **P1** | `SetMetrics` 锁序反转（`latch_` → registry）与 scrape（registry → `latch_`）ABBA | `tcp_transport.cpp:1666-1696`、`metrics.cpp:66-84`、`main.cpp:271-287` | 启动窗口内 /metrics 可死锁 |
| R-TH-03/04 | **P1** | Shutdown 期间 Propose 仍在复制；`WalWriter::Submit` 与 Stop 竞态会永久挂起 | `tcp_transport.cpp:1790-1796`、`wal_writer.cpp:63-73` | 停机耗时最长约 10s，或 hang 不返回 |
| R-TH-07 | **P1** | 注入对象析构顺序契约未代码化；`main.cpp` 启动失败早退会跳过 Shutdown | `tcp_transport.cpp:1209-1213`、`main.cpp:210-287/415` | 退出路径 UAF |
| R-INV-02 | **P1** | `Apply()` 抬 term 不清 `voted_for_`（三处 term 变更逻辑不一致） | `tcp_transport.cpp:2543-2559` | 旧任期的票被当成本任期票；重启后 hard state 语义脏 |
| R-INV-03 | **P1** | `RaftState` 只双写 `role_`，term/vote/leader 从未同步 | `tcp_transport.h:526`、14 处 `SetRole` | 抽取后若改读 `RaftState` 得到假状态 |
| R-SNAP-03/04 | **P1** | install 的 WAL reset 失败被忽略；store 先 publish 后 restore，失败留半安装 | `tcp_transport.cpp:1192-1194`、`snapshot_service.cpp:302-326` | 重启后 snapshot/WAL base 不一致 |
| R-SNAP-07 | **P1** | 快照回调在 service 锁内取 `latch_`，回调契约未文档化 | `snapshot_service.cpp:27-79/242-326` | 抽 RaftNode 时自死锁 |
| R-TH-01/02 | **P1** | Start/StartRaft 无幂等/无互斥；`Start()` 第二次调用直接 terminate | `tcp_transport.cpp:1215-1246`、`1775-1788` | 生命周期不可重入、不可重启 |
| R-LK-05 | **P1** | 运行期 setter 可替换 `state_machine_host_`/`snapshot_store_`/`transport_` | `tcp_transport.cpp:1481-1495/1738-1744` | 与快照线程并发时 UAF |

其余 P2/P3 分散在各节，§3.6 有不变量总对照表，§5 给出可执行验收测试与分步回滚点。

---

## 1. 锁顺序（`latch_` / `apply_latch_` / `state_machine_host_` / `snapshot_service_`）

### 1.1 锁清单（当前真实存在的锁）

| 锁 | 位置 | 保护对象 | 谁持有 |
|---|---|---|---|
| `latch_` | `tcp_transport.h:439` | `role_`/`current_term_`/`voted_for_`/`leader_id_`、`log_`、`commit_index_`/`last_applied_`、`cluster_ports_`/`next_index_`/`match_index_`/`last_ack_`、lease 字段、`wal_base_index_` | 几乎所有 `ReplicaServer` 方法 |
| `apply_latch_` | `tcp_transport.h:449` | 整条 follower `AppendEntries`（log 变更 + WAL 落盘顺序），以及 v1 `InstallSnapshot` | `Apply()`（2535）、`InstallSnapshot()`（1544） |
| `stop_latch_` | `tcp_transport.h:497` | `Stop()` 幂等 | `Stop()`（1251） |
| `connections_latch_` | `tcp_transport.h:508` | `connections_`/worker 摘除 | ServeLoop/Stop/worker |
| `snapshot_send_latch_` | `tcp_transport.h:479` | **只剩** metric 用的 `snapshot_offset_`/`snapshot_send_total_bytes_`（无人写入） | metric lambda（1686） |
| `snapshot_take_latch_`/`snapshot_stage_latch_`/`snapshot_stage_*` | `tcp_transport.h:485-491` | **死字段**：快照逻辑已迁至 `SnapshotService`，cpp 中零引用 | 无 |
| `StateMachineHost::latch_` | `state_machine_host.h:41` | 状态机 Apply/Query/Serialize/Restore | host 的 8 个方法 |
| `SnapshotService::take_latch_`/`snapshot_stage_latch_`/`send_latch_` | `snapshot_service.h:86-91` | TakeSnapshot / install staging / per-peer 发送进度 | SnapshotService 方法 |

### 1.2 实际观察到的加锁顺序（有代码证据的路径）

按"先取得 → 后取得"列出，箭头左侧先持有：

| 路径 | 证据 | 结论 |
|---|---|---|
| `apply_latch_` → `latch_` | `Apply()` 2535→2542；`InstallSnapshot()` 1544→1548 | 存在 |
| `apply_latch_` → `StateMachineHost::latch_` | `Apply()` 持 `apply_latch_` 到函数末尾，2640 调 `ApplyCommitted()`，1476 调 `ApplyBatch` | 存在（隐含） |
| `SnapshotService::take_latch_` → `latch_` | `TakeSnapshot()` 27 持锁；29 `context_.last_applied()`；74-79 `compact_raft_log/compact_wal` | 存在 |
| `SnapshotService::take_latch_` → host `latch_` | 27 持锁；44 `SerializeToFile`、51 `Serialize` | 存在 |
| `SnapshotService::snapshot_stage_latch_` → `latch_` | `InstallChunk()` 258 持锁；324-326 `install_base`（内部 1183 取 `latch_`） | 存在 |
| `SnapshotService::snapshot_stage_latch_` → host `latch_` | 258 持锁；307/315 `RestoreFromFile/Restore` | 存在 |
| `latch_` → host `latch_` | **未发现**：`ApplyCommitted()` 1474-1476 先释放再 Apply；`InstallSnapshot()` 1591/ `Query()` 2393 都在锁外；`ApplyCommitted` 1477 是在 host 调用返回后重取 | 单向性成立 |
| host `latch_` → 任何 service 锁 | 未发现 | 单向性成立 |
| `latch_` → `take_latch_`/`stage_latch_` | 未发现：wrapper `TakeSnapshot()` 1497、`SendSnapshotToPeer()` 1537、`InstallSnapshotChunk()` 1540 都不持 `latch_` | 成立，但**纯属约定** |

**结论**：当前全局偏序可归纳为

```text
L0: {SnapshotService::take_latch_, SnapshotService::snapshot_stage_latch_,
     SnapshotService::send_latch_, apply_latch_}   // 互不嵌套
L1: ReplicaServer::latch_
L2: StateMachineHost::latch_                        // 叶子
只允许 L0 -> L1 -> L2
```

现在**没有发现环**，但这个偏序靠三处"释放后重取/锁外调用"维持（`ApplyCommitted` 1474-1477、`InstallSnapshot` 1546-1591、`Query` 2291-2393），头文件里没有任何注释写明。抽取 `RaftNode` 时只要有一步把 `latch_` 包到外面，就会立刻死锁（`std::mutex` 非递归）。

### 1.3 锁相关风险

**R-LK-01（P1）锁层级未文档化，抽取时三个高危动作。**
- `TakeSnapshot()` 若在 `RaftNode` 里改成"持 `latch_` 再调 `snapshot_service_->TakeSnapshot()`" → L1→L0，而 service 内部回调 `last_applied` 又要 L1 → 自死锁。
- 若为修 R-INV-08/R-SNAP-10 让 `ApplyCommitted` 持 `latch_` 跨 `ApplyBatch` → 次序变为 L1→L2；同时 `InstallChunk`（L0→L2）与 `TakeSnapshot`（L0→L2）必须保证持 L1 的线程不会反向要 L0。目前成立，但需要显式约束。
- `SnapshotContext` 回调（`Context` 见 `snapshot_service.h:23-37`）被 service 在持 L0 时调用（29/36/74-79/169/242/246/324）；若回调实现里再去调 service（如 `TakeSnapshot` 里 `compact_wal` → `ReplicaServer::CompactWal` 1431-1449 只碰 WAL，安全），或回调改为 RaftNode 方法后顺手再取 service → 死锁。
- **建议**：把 §1.2 的偏序写进 `tcp_transport.h`/新 `raft_node.h` 顶部，`SnapshotContext` 每个字段注明"调用时持哪把锁、回调内允许取哪些锁、禁止回调 service"。

**R-LK-02（P1）重复锁/重复字段导致"锁错对象 + 死指标"。**
- `ReplicaServer` 仍保留 SnapshotService 已接管的字段：`snapshot_index_`（h:467）、`snapshot_bytes_`（h:468）、`snapshot_offset_`（h:474）、`snapshot_send_index_`（h:475）、`snapshot_send_total_bytes_`（h:477）、`last_snapshot_attempt_`（h:478）、`snapshot_chunk_budget_`（h:480）、`snapshot_take_latch_`（h:488）、`snapshot_stage_latch_`/`snapshot_stage_*`（h:485-491）。cpp 中除 `SetClusterPorts`（1730-1733）的 assign 外**无人写入**，`snapshot_index_`/`snapshot_bytes_`/`snapshot_chunk_budget_`/`snapshot_take_latch_`/`snapshot_stage_*` **零引用**。
- 唯一"还活着"的读取是 `raft_snapshot_send_ratio` gauge（1685-1695）：它读的是 `ReplicaServer` 这份死向量 → **指标恒 0**；而且 metric 读用 `snapshot_send_latch_`，`SetClusterPorts` 写用 `latch_`，同一数据被两把锁保护（若运行期再调 `SetClusterPorts` 就是数据竞争）。
- **建议**：抽 RaftNode 时先删这批死字段，把 `snapshot_send_ratio` 指标移到 `SnapshotService`（它已有 per-peer 进度与 `send_latch_`）。

**R-LK-03（P1）`SetMetrics` 与 /metrics scrape 的 ABBA 死锁。**
- `SetMetrics()` 1666 持 `latch_`，随后 1667-1696 调 `metrics_->RegisterGauge/RegisterCounter/RegisterHistogram`；`MetricsRegistry::Register*` 与 `Render` 都取 registry 自己的 `latch_`（`metrics.cpp:66-80`、83-84）。
- `Render()` 持 registry 锁回调 gauge lambda（1607-1695 的 lambda 全部取 `latch_`）→ **registry → `latch_`**；`SetMetrics` → **`latch_` → registry**。经典 ABBA。
- 触发窗口是真实存在的：`main.cpp` 先 `http_server->Start()`（282）再 `server.SetMetrics(&metrics)`（287）；这中间任何一次 `/metrics` 请求都会死锁。运行期若再注册指标同理。
- **建议**：`SetMetrics` 先在 `latch_` 内把需要读的值取成局部量，释放锁后再 `Register*`；或规定 metrics 只在 `Start()` 前注册，并用断言保证 `/metrics` 未开。

**R-LK-04（P2）`latch_` 内做 fsync。** `PersistHardStateLocked()`（2398-2408）在持 `latch_` 时调 `HardState::Save`（`hard_state.cpp:65-83`：tmp+fsync+rename+fsync dir）。`Vote()` 2457、`Apply()` 2549、`StartElection()` 1989、`ReplicateOnce()` 2149、`Query()` 2288 都在锁内 fsync。后果：Raft 心跳/选举/复制全部被一次磁盘 fsync 阻塞，`Vote` 的 RPC 等待也拉长；不是死锁但放大了锁竞争。**建议**：锁内只取 `RaftState::SnapshotHardState()`（`raft_state.h:32-50` 已为此设计），锁外落盘，成功后再校验 term 未变（失败回滚见 `Vote()` 2455-2460 的正确做法）。

**R-LK-05（P1）运行期 setter 与后台线程无互斥。** `SetStateMachine()`（1489-1495）在持 `latch_` 时 `make_unique<StateMachineHost>` 替换旧对象并把裸指针 `state_machine_host_.get()` 交给 `snapshot_service_->SetHost()`；`SnapshotService::host_` 是裸指针（`snapshot_service.h:81`），`SetHost` 不取 service 锁。若此时 `TakeSnapshot`/`InstallChunk` 正在用旧指针 → UAF。`SetSnapshotStore`（1481-1487）、`SetTransport`（1738-1744）同理。**建议**：配置冻结在 `Start()`；setter 加 lifecycle 断言（见 §2.5），抽取后改为构造注入（doc 10 §3.1 的 Builder 方向）。

**R-LK-06（P1）`apply_latch_` 语义只覆盖 follower 的 `AppendEntries`。** 头文件注释写的是"串行化整条 AppendEntries（follower 只有一个 leader）"（h:449），但 leader 侧的 `Propose`（2196-2270）与 no-op 追加（2044-2083）完全不受它保护，而它们同样"改 `log_` + 追加 WAL"。这是 R-INV-05 的锁层根因：**需要一把"日志 append + WAL append"原子区间锁**，而不是只锁 follower 路径。

**R-LK-07（P1）快照互斥不完整。** `TakeSnapshot` 在 29 读 `last_applied`、44/51 才序列化，中间没有与 `ApplyCommitted` 共用的互斥；`ApplyCommitted` 的 apply（1476）与 `last_applied_` 回写（1477-1478）都在 `latch_` 外。→ 快照标号落后于实际状态（R-SNAP-10）。**建议**：新增 `apply_mutex_`（或复用改造后的 `apply_latch_`）：`ApplyCommitted` 与 `TakeSnapshot` 都持它；`TakeSnapshot` 在持锁期间读 `(last_applied, term)` 并序列化，保证标号与内容一致。注意不要让 `Apply()` 持着 `apply_latch_` 再进 `apply_mutex_`（现在的 `Apply` 已在 `apply_latch_` 内调 `ApplyCommitted`，改造时必须明确嵌套方向）。

---

## 2. 线程生命周期：`StartRaft` / `StopRaft` / `Shutdown`

### 2.1 线程清单

| 线程 | 创建点 | 退出条件 | 谁 join |
|---|---|---|---|
| `thread_`（`ServeLoop`） | `Start()` 1244 | `stop_` + `kAcceptPollMs=20`（244、2649） | `Stop()` 1260 |
| 每连接 worker | ServeLoop 2681 | 连接关闭 / `stop_` / 读失败 | `Stop()` 1276 |
| `raft_thread_`（`RaftLoop`） | `StartRaft()` 1780 | `raft_stop_` + 10ms 轮询（1849-1853） | `StopRaft()` 1786 |
| `WalWriter::thread_`（组提交 IO） | `RecoverFromWal` → `wal_writer_->Start`（1402） | `WalWriter::Stop()`（`wal_writer.cpp:48-61`） | 同左 |
| 外部：HTTP /metrics、txn_monitor、SQL 客户端 | `main.cpp:282/290` | 各自 stop | `main.cpp:408-415`（在 `server.Shutdown()` 之前） |

### 2.2 启动顺序（现状）

`main.cpp` 的顺序是**正确**的参考：注入 WAL/快照/状态机/HardState → `RecoverFromWal`（248）→ `LoadHardState`（259）→ `SetClusterPorts`（264）→ `SetTransport`（265）→ `Start()`（266）→ `StartRaft()`（270）→ 起 HTTP（282）→ `SetMetrics`（287）。

风险在于**顺序没有任何强制**：`StartRaft()` 不检查 `Start()`/`SetTransport`/`RecoverFromWal` 是否完成（1775-1781）。未 `SetTransport` 时 `StartElection` 在 1897-1899 直接返回 false，且**不重置 `election_deadline_`**（只有 1909-1918 的正式路径里 reset），于是 `RaftLoop` 每 10ms 空转一次 `StartElection` 直到 transport 就位；若 `SetClusterPorts` 也未调用（它会在 1735 设 deadline），`election_deadline_` 是 epoch 默认值（h:530），启动即进入选举。

### 2.3 停机顺序（现状正确，但只覆盖了一部分线程）

`Shutdown()` 1790-1796：`StopRaft()`（先停选举/心跳）→ `Stop()`（关监听、唤醒并 join 所有 worker）→ `wal_writer_->Stop()`（排空队列、join IO 线程）。`~ReplicaServer()` 1212 兜底调 `Shutdown()`。`Stop()`/`Shutdown()`/`WalWriter::Stop()` 的二次调用都是幂等的（`stop_latch_`/`stopped_`/`running_`）。这部分是正向证据，应保留。

### 2.4 生命周期风险

**R-TH-01（P1）`StartRaft`/`StopRaft` 无互斥。** 1775-1788 只用 `raft_thread_.joinable()` 做判断，没有锁：两个线程同时 `StopRaft()` → 都对同一 `std::thread` 调 `join()`（UB）；两个线程同时 `StartRaft()` → 都看到 `!joinable` 然后都赋值（对 joinable 的 thread 赋值 = `std::terminate`）。`Stop()` 有 `stop_latch_` 而 Raft 线程没有，这个不对称本身就是隐患。**建议**：一把 `lifecycle_latch_` 覆盖 `Start/Stop/StartRaft/StopRaft/Shutdown`，外加状态枚举。

**R-TH-02（P1）`Start()` 不可重入、不可重启，且失败是静默的。**
- 第二次 `Start()`：`thread_` 仍 joinable，1244 的 `thread_ = std::thread(...)` → `std::terminate`；同时 1242 的 `listen_socket_.Reset()` 会先关掉旧 fd。
- `Stop()` 把 `stop_=true`、`stopped_=true`（1255-1256）后不复位；再次 `Start()` 返回 **true**，但新 `ServeLoop` 立刻因 `stop_` 退出（2645）→ **假成功**。
- 现有测试"杀节点→重建对象"能过（`chunked_snapshot_test.cpp:392-406`），但那是新建对象；同对象 restart 没有保障。
- **建议**：明确 `Start()` 只允许一次、`StartRaft/StopRaft` 允许在 `Start()` 之后重启（现在测试只依赖这一条）；`Start()` 返回 bool 并加状态断言；`stopped_` 不可逆。

**R-TH-03（P1）Shutdown 期间仍会写日志/推进 commit。** 1791 的注释声称"先不再选举/发心跳，避免停机过程中还把日志写出去"，但 `StopRaft()` 只停 `raft_thread_`：
- 客户端的 `Propose()` 线程仍在 2237-2257 的循环里直接调 `ReplicateOnce()`（2196-2257），而 `role_` 仍是 `LEADER`、`transport_` 仍非空（2105）→ 继续发 RPC、推进 commit、调 `ApplyCommitted`（2193）。
- `Query()` 的严格 ReadIndex 也会继续发心跳（2310-2360）。
- 没有 `shutting_down_` 标志，也没有把 `role_` 置 follower。
- 另一个代价：`Stop()` 要 join worker，而 worker 可能正卡在 `Propose` 的 **10s** 等待（2235）里；`Shutdown()` 最坏约 10s 才返回。
- **建议**：`Shutdown` 第一步原子置 `stopping_=true`；`Propose`/`Query`/`Vote`/`ApplyCommitted`/`ReplicateOnce` 入口检查并快速失败；`StopRaft` 顺带 `role_=FOLLOWER; InvalidateLeaseLocked()`；把 `Propose` 的 10s 等待改成可中断（检查 `stopping_`）。

**R-TH-04（P1）`WalWriter::Submit` 与 `Stop()` 竞态会永久挂起。** `AppendBatch` 先查 `running_`（`wal_writer.cpp:83`）再 `Submit`（89-91）；`Submit` 把 task 塞队列后在 `completion_cv_` 上**无超时**等待 `task->done`（63-73）。若 `Stop()` 在"检查通过"和"入队"之间把 IO 线程停掉，任务永远没人处理 → 调用线程永久 hang。`Shutdown` 的约定是"返回后不会再有任何后台线程碰 WAL"，但没有"返回后外部不得再调 Propose"的保护；`main` 的 txn_monitor 在 Shutdown 前 join（408-411）是正确用法，代码却没有任何约束或断言。**建议**：`Submit` 在入队后检查 `running_`/`stop_` 并在停止时直接返回 false（或 `Loop` 退出前 drain 队列 + 设置所有 pending task 失败）；`Shutdown` 前置条件写进注释/断言。

**R-TH-05（P2）`StopRaft` 可能阻塞数秒。** `raft_thread_.join()` 需等 `RaftLoop` 走完当前 `StartElection` 的串行 RPC 轮（1925-2030），每个半死 peer 最长 `kSocketTimeoutMs=3000`（131）。分区场景下 `StopRaft` 可能卡 3s+，直接放大 `Shutdown` 时间。**建议**：RPC 侧传入可中断标志，或在 `StartElection` 每轮检查 `raft_stop_`。

**R-TH-06（P2）`StartRaft` 不重置选举 deadline。** 见 §2.2。**建议**：`StartRaft` 内在锁内调 `ResetElectionDeadlineLocked()`（1808-1819）。

**R-TH-07（P1）依赖对象析构顺序契约未代码化；`main.cpp` 的早退路径会 UAF。**
- `~ReplicaServer()` 里 `Shutdown()` 会 join 线程（1209-1213）；被 join 的线程可能仍在 `PersistHardStateLocked`（写 `HardState`）、`wal_writer_->Append`（写 `WalStorage`）、`SendSnapshotToPeer`（用 `RaftTransport`）。
- `main.cpp` 只在一个正常退出点调 `server.Shutdown()`（415）。若在 `StartRaft()`（270）之后、415 之前早退——例如 HTTP 端口绑定失败 `return 1`（282-285）——局部对象按声明逆序析构：`hard_state`（253）→ `snapshot_store`（243）→ `wal_log`（234）→ `faulty_transport`/`transport`（221-222）……最后才轮到 `server`（210）。此时 Raft 线程还活着，会访问已析构对象 → UAF。
- 测试里常见写法是 `HardState hs; ReplicaServer server;`（hs 先声明 → server 先析构），是安全的；但这是**调用者必须记住的契约**。
- **建议**：`ReplicaServer` 自己在 `Start()/StartRaft()` 成功后注册 RAII/atexit 式清理，或者在 `main` 用 scope guard 保证任何 return 前 `Shutdown()`；抽取 `ReplicaApp` 时把依赖所有权交给 app（Phase 5）。

**R-TH-08（P2）指标 lambda 捕获 `this` 且无法注销。** `SetMetrics` 注册的 gauge/直方图 lambda 捕获 `this`（1601-1697，另 1730-1733 的 peer 向量），注册表不持有 Server 生命周期信息。`main` 靠"先停 http（412-414）再 Shutdown（415）"规避，但代码没有约束；`Render` 与 `Shutdown` 并发时 getter 会取 `latch_`，安全窗口纯靠时序。**建议**：`MetricsRegistry` 增加 `UnregisterOwner`/句柄，或规定 registry 生命周期必须包住 server 且 http 先停（写进 `ReplicaConfig` 文档/断言）。

### 2.5 建议的生命周期状态机

```cpp
enum class Lifecycle { kCreated, kRunning, kRaftRunning, kStopping, kStopped };
// Start():        kCreated -> kRunning，只允许一次
// StartRaft():    kRunning -> kRaftRunning，可在 StopRaft 后重入（测试依赖）
// StopRaft():     kRaftRunning -> kRunning
// Shutdown():     任意非 kStopped -> kStopping -> kStopped，幂等
// 所有 setter:    仅 kCreated 阶段允许，否则返回 false/断言
// 所有 RPC 入口:  kStopping/kStopped 立即返回 not_ready/not_leader
```

抽取后的 `RaftNode::Start/Stop` 应该是**幂等且可重启**的（至少 `Stop→Start` 在 transport 仍有效时可用），并把"谁先 setup 谁后 start"变成构造函数参数而不是 setter。

---

## 3. Raft 不变量（term / vote / no-op / commit / ReadIndex / lease）

### 3.1 term 变更点总表（这是不一致的根源）

| # | 位置 | 场景 | 抬 term | 清 `voted_for_` | 降级 follower | 清 `leader_id_` | 失效 lease | 重置选举 deadline | 清 `current_term_committed_` | fsync |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 | `Vote()` 2431-2439 | 收到更高 term 拉票 | ✅ | ✅ | ❌ | ❌ | ❌ | ❌ | ❌ | ✅ |
| 2 | `Apply()` 2547-2559 | 收到更高 term AE | ✅ | ❌ | ✅ | ✅(设 leader) | ✅ | ✅ | ❌ | ✅ |
| 3 | `ReplicateOnce()` 2141-2151 | AE 回复更高 term | ✅ | ✅ | ✅ | ✅ | ✅(重复两次 2146/2148) | ✅ | ❌ | ✅ |
| 4 | `Query()` 2336-2347 | ReadIndex 心跳回复更高 term | ✅ | ✅ | ✅ | ✅ | ✅(重复两次) | ❌ | ❌ | ✅ |
| 5 | `StartElection()` 1946-1958 | PreVote 回复更高 term | ✅ | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ | ✅ |
| 6 | `StartElection()` 2017-2028 | 正式投票回复更高 term | ✅ | ✅ | ✅ | ❌ | ✅ | ❌ | ❌ | ✅ |
| 7 | `on_higher_term` 回调 1143-1154 | 快照块回复更高 term | ✅ | ✅ | ✅ | ✅ | ✅ | ❌ | ❌ | ✅ |
| 8 | `adopt_leader` 回调 1163-1178 | 收到快照块 | ✅(仅更高) | ✅(仅更高) | ✅ | ✅(设 leader) | ✅ | ✅ | ❌ | ✅(每块) |

**R-INV-01（P0）第 1 行：`Vote()` 抬 term 不降级 → 同任期双 leader，可覆盖已提交条目。**

代码（2431-2439）在 `request.term > current_term_` 时只做三件事：`current_term_ = request.term; voted_for_ = -1; PersistHardStateLocked();`——**没有把 `role_` 置 FOLLOWER、没有清 `leader_id_`、没有失效 lease、没有重置选举 deadline、没有清 `current_term_committed_`**。

可复现场景（3 节点）：
1. A 是 term 5 的 leader，被分区（出站丢包，入站仍通——`SetPeerFaults` 只影响出站，见 `tcp_transport.h:138-141`）。
2. B/C 选出新 leader C（term 6）；C 的 `RequestVote(term=6)` 到达 A。A 走 2431-2439：**term 变 6，但 A 仍是 `role_ == LEADER`，`leader_id_ == A`，`current_term_committed_` 仍为 true**。
3. 网络恢复、C 尚未发第一个 AE 的窗口里，A 以 term 6 继续 `ReplicateOnce` 发 `AppendEntries`。B/C 收到 term==自己 current_term 的 AE，`Apply()` 2555 直接接受并把 `leader_id_` 改为 A（Raft 对同 term 的 AE 无法区分"合法 leader"）。
4. C 在 term 6 已提交的 index 若与 A 本地日志同 index 但 term 不同，A 的 AE 会让 follower 走冲突截断（2567-2589）→ **已提交条目被覆盖**，这是 Raft 安全性的直接违反。

即使不发生覆盖，A 也能在 term 6 **未赢得选举**的情况下推进 commit（`AdvanceCommitLocked` 只要求 majority match + 当前 term，1835-1846），破坏 Election Safety。

**修法**：抽一个 `StepDownLocked(term, leader_id)`，语义 = `RaftState::StepDown`（`raft_state.h:63-68`）**加**：`raft_state_.SetRole(FOLLOWER)`、`InvalidateLeaseLocked()`、`current_term_committed_ = false`、`ResetElectionDeadlineLocked()`、`PersistHardStateLocked()`，并返回 persist 结果（失败则不回复 granted）。§3.1 表里 1/2/3/4/5/6/7 全部改为调它。注意 `current_term_committed_` 目前在"降级"路径从不复位（只有 2052 当选时置 false），对外 `CurrentTermCommitted()`（1523-1526）会向测试/调用方报告 follower 的过期 true——这是 R-INV-04。

**R-INV-02（P1）第 2 行：`Apply()` 抬 term 不清票。** 2547-2553 只改 term + fsync，`voted_for_` 保留上一任期的值。Raft 的 `votedFor` 是**按任期**的字段，抬任期后旧票没有意义；保留它会：
- 在 `Apply()` 刚抬完 term、leader 立刻挂掉的竞态里，拒绝同任期合法候选人的拉票（2450-2452）→ 选举推迟（活性）；
- 把"旧任期票 + 新任期 term"写进 HardState（2457-2460 会 save 这对组合），重启后语义无法解释。
**修法**：并入 `StepDownLocked`，`Apply()` 中清零。

**R-INV-03（P1）`RaftState` 双写只同步了 `role_`。** `tcp_transport.h:526` 声明 `RaftState raft_state_`；全文件 14 处 `SetRole`（1149/1173/1873/1952/1965/1983/1991/2021/2036/2050/2076/2145/2341/2556），但 **`SetCurrentTerm`/`SetVotedFor`/`SetLeaderId` 一次都没有调用**，`StepDown` 也零调用（`raft_state.h:63`）。头文件注释（h:525）说"Step 2 双写：role_ 的写入点同步 SetRole；读取仍走 role_，等 Step 3 再切换"——但 term/vote/leader 三个字段的迁移根本没开始。
**风险**：抽取 `RaftNode` 时如果顺手把 getter 切到 `RaftState`，会读到 0/-1 的假状态；`RaftStateTest` 单测全绿（只测类本身）会给出虚假信心。
**建议**：二选一——本轮把四个字段全部双写（persist 前用 `SnapshotHardState()`），或**在这次抽取里直接删掉 `raft_state_`**，避免两套真相。推荐后者；删除是纯内部改动，不碰 wire/disk。

**R-INV-04（P2）状态残留。** `current_term_committed_` 只在 2052（当选）置 false，降级路径不复位；`lease_*` 依赖 `LeaseValid()` 的 `role_ == LEADER` 才碰不到，但 `CurrentTermCommitted()` 是公开 getter（h:332，`multi_node_test.cpp:302` 在用），follower 上可能返回 true。`leader_id_` 在 §3.1 表 6 的路径（正式投票遇到更高 term）也没清。**建议**：并入 `StepDownLocked`；`CurrentTermCommitted()` 加 `role_ == LEADER` 条件。

### 3.2 no-op 与 WAL 顺序

**R-INV-05（P0）并发 Propose/no-op 的 `log_` 顺序与 WAL 入队顺序可交换。**

代码事实链：
1. leader 的 `Propose()` 在 `latch_` 内 `log_.Append(entry)`（2213），**释放锁后**才 `wal_writer_->Append(entry)`（2218）。no-op 同理：2047-2071 在锁内 append，2072 在锁外写 WAL。
2. `WalWriter` 的顺序保证是"**按入队顺序**落盘"（`wal_writer.h:43-44`），而入队顺序 = `Submit()` 抢 `mutex_` 的顺序（`wal_writer.cpp:63-71`），与 `log_` 的顺序**无关**。
3. 并发是真实存在的：每个连接一个 worker（`ServeLoop` 2681），`kPropose` 在 worker 里直接调 `Propose`（2762-2767）；`main.cpp` 的 txn_monitor 线程也在调 `server.Propose`（305）；多个客户端连接/HTTP SQL 入口可以同时在各自 worker 里发起写。即 **leader 上 `Propose` 天然多线程**。
4. WAL 记录**不含 Raft index**：`wal_record.h:25` 的头是 `magic/version/term/lsn/len`，恢复时 `persisted_index_ = base_index + tail.size()`（1393），逻辑下标完全由**文件中的物理顺序**决定（`EntryAt` 的下标在 `ApplyCommitted` 1470-1471 才赋值）。

后果：线程 T1 先拿到 `log_` 的 index 5（命令 A），T2 后拿到 index 6（命令 B），但 T2 先入 WAL 队列 → WAL 里 B 在前。两者都成功提交并回 ACK 后，如果节点崩溃重启：
- 恢复出的日志 index 5 = B、index 6 = A（与已提交/已 Apply 的顺序相反）；
- 更糟的是 A、B 同一 term，follower/leader 的冲突检测**只比较 term**（`Apply()` 2586 `log_.TermAt(index) != entry.term`）→ 同 term 不同 payload 的分叉**不会被发现**，直接违反 Raft Log Matching 的隐含前提（同 index+term 必同 entry）。

这条与 doc 11 §7.3 记录的 "`LeaderNoopCommitsBeforeRead` 偶发超时" 属于同一类（no-op 与客户端写并发时状态机/提交点抖动），建议优先排查。

**修法**：leader 侧需要一把覆盖"`log_.Append` + `wal_writer_->Append`"的锁。三个选项：
- A（最小改动）：新增 `log_append_latch_`，覆盖 leader 的"`log_.Append` + `wal_writer_->Append`"区间（**不能直接复用 `apply_latch_`**：`Apply()` 已持有它并在内部调 `ApplyCommitted`，leader 写路径再加会重入；把 `apply_latch_`（follower 整条请求）与 `log_append_latch_`（仅 append+WAL）拆成两把）；
- B（更彻底）：WAL 记录增加 index 字段（换 magic/version，保留旧格式兼容读），恢复时按 index 校验/重排；
- C：`WalWriter` 的 `Append` 接受调用方序号并在 IO 线程校验顺序（不改磁盘格式，但只覆盖同进程）。
推荐 A + B 的兼容读作为长期方案；A 可以立刻修，磁盘格式不变（回滚容易）。

**R-INV-06（P2）no-op WAL 失败不回滚内存日志。** 2072-2083 在 `wal_writer_->Append(noop_entry)` 失败时把 `role_` 置回 follower、`leader_id_=-1`，但 **no-op 仍留在 `log_` 里**（2065 已 append）。此后恢复出的 WAL 比内存 log 少一条，重启前后 `LastIndex` 不一致。**建议**：失败分支 `log_.TruncateFrom(noop_index)`；`Propose` 的 WAL 失败分支（2222-2229）同理（见 R-INV-09）。

### 3.3 commit 与 apply

**R-INV-08（P1）`ApplyCommitted()` 没有串行化 → 重复 apply。**
- 代码 1455-1479：在 `latch_` 内读 `target = commit_index_`、`last_applied_` 并拷贝 `(last_applied_, target]` 的 entries；**释放锁**后 `state_machine_host_->ApplyBatch(entries)`（1476）；再取锁 `last_applied_ = max(...)`（1477-1478）。
- 两个线程同时进入：都读到 `last_applied_ = k`、`target = T`，就会**各自 Apply 同一批 (k, T]**。`StateMachineHost::ApplyBatch` 只保证互斥（`state_machine_host.cpp:11-19`），不做去重。
- 调用点：`ReplicateOnce()` 2193（raft 线程**和**每个客户端 `Propose` 线程都会调）、`Propose()` 2260、`Apply()` 2640（worker）。`apply_latch_` 只覆盖 `Apply()`（2535），管不住前两条。
- 现状被掩盖：`KvStateMachine::Apply` 是 last-writer-wins（`state_machine.h:188-203`），`KvStateMachine`/`SqlCommandStateMachine` 都有 request_id 去重（`sql_state_machine_test.cpp` 的 `DuplicateApplyIsIdempotent`）；但这是状态机的性质，不是 Raft 的保证。换成非幂等状态机（计数器/`UPDATE x=x+1` 类命令）立刻出错。
**修法**：与 R-LK-07 一起引入 `apply_mutex_`：`ApplyCommitted` 全程持锁（读 target→apply→写回 last_applied_ 在同一个临界区）；`TakeSnapshot` 也持这把锁完成"读标号 + 序列化"；`Apply()` 的 `apply_latch_` 与 `apply_mutex_` 的嵌套方向要固定（建议 `apply_latch_` → `apply_mutex_`，并去掉 `Apply()` 里对 `ApplyCommitted` 的隐式持锁依赖）。

**R-INV-09（P1）commit 把 leader 自身的"内存 LastIndex"当作已持久。**
- `MajorityIndexLocked()` 1829 对 `id_` 用 `log_.LastIndex()`；`Propose` 先 append 到 `log_`（2213）再写 WAL（2218），而 WAL 失败只返回失败、**不回滚 `log_`**（2222-2229）。`persisted_index_` 只在 2232/2631 写入，**没有任何读取点**参与 commit/apply 判定。
- 单节点集群（`cluster_ports_.size() <= 1` → 1823-1825 直接返回 LastIndex）会在一批 entry 尚未 fsync 时就被 `AdvanceCommitLocked` 提交并 Apply → 对外"已提交"的数据在崩溃后可能丢失（单节点没有别的副本兜底）。
- 多节点场景通常安全（多数派已持久），但语义仍应是"self 的 match ≤ persisted_index_"。**建议**：self 的 match 用 `persisted_index_`；`Propose` 的 WAL 失败分支回滚 `log_`（与 R-INV-06 一起）；单节点路径加 fsync-before-commit 断言/测试。

**R-INV-07（P2）`AdvanceCommitLocked` 缺边界 clamp，且 follower 的 `match_index` 语义非标准。**
- 1836-1842 `for (int index = candidate; index > commit_index_; --index) { if (log_.TermAt(index) == current_term_) ... }`；`LogStore::TermAt`（`log_store.h:56-64`）对 `index > LastIndex()` 会做 `entries_[index - base_index_ - 1]` **越界访问**（没有 clamp）。
- `candidate` 来自 `MajorityIndexLocked()`（1821-1833），它把 `match_index_[peer]` 和 self `LastIndex()` 排序取中位；而 `match_index_` 来自 follower 回包的 `reply.match_index = log_.LastIndex()`（Apply 2627-2637）——**follower 自己日志的末尾**，可能超过 leader 的 LastIndex（follower 有更长的未提交尾巴时）。标准 Raft 回包应是 `prev_log_index + entries.size()`。
- 在正确实现下中位数不应超过 leader 自身 LastIndex（否则多数派有 leader 不知道的条目，与 Leader Completeness 矛盾），所以现在大概率不可达；但一旦 R-INV-01/05 破坏不变量，这里就是内存越界。
**修法**：`candidate = std::min(candidate, log_.LastIndex())`；回包改标准 match；`TermAt` 加 `assert(index <= LastIndex())` 或在调用处 guard。

**R-INV-10（P2）commit 推进依赖轮询。** `ReplicateOnce` 只在 RaftLoop 每 10ms（1849-1850）或 heartbeat、或客户端 `Propose` 循环（2255）里被调用；没有"收到多数派 ACK 立即唤醒 commit"的机制。`ApplyCommitted` 也是拉模式。→ 提交/应用延迟抖动，长尾取决于轮询；doc 11 的 no-op 偶发超时属于这类。**建议**：`ReplicateOnce` 收到成功 ACK 后直接 `AdvanceCommitLocked()+ApplyCommitted()`（在锁内推进 commit，锁外 apply）；或引入条件变量。

### 3.4 ReadIndex

**R-INV-11（P2）ack 判定只看 term。** `Query()` 2320-2356：任何 `SendAppendEntries` 成功且 `reply.term <= term` 的 peer 都 `acks++`（2153-2155 的 lease 轮次同理）。严格 ReadIndex 需要多数派在当前 term **确认领导权**；`reply.success == false` 时 follower 虽然"看到了 term"，但它可能日志落后、甚至正在被别的 leader 覆盖，语义上不等价于确认。更严重的是 `reply.term < term` 也被计为 ack（2320-2356 没排除）——虽然 `Apply()` 的路径保证 follower 收到更高 term 会先抬 term 再回包，理论上不会出现 `<`，但这是**依赖实现细节而非协议**。**建议**：ack 条件改为 `reply.term == term`；`reply.success == false` 不计入（或单独用于日志回退）。

**R-INV-12（P3）ReadIndex 心跳把 `prev_log_index` 设为 leader 的 `last_index`。** 2324-2329 发空 AppendEntries 时 `prev_log_index = last_index(leader 末尾)`、`leader_commit = read_index`。对日志落后的 follower 必然回 `x_len`（2563-2565），但 leader 仍把它当 ack——作为"term 探针"可以接受，但注释应写清：**ReadIndex 只验证多数派承认本 term，读点取确认之后的 `commit_index_`（2368）**，不验证 follower 已含读点。

**R-INV-13（P3）`peers[peer] <= 0` 过滤。** 2321 用"端口号 ≤ 0"表示无效 peer，与 `SetClusterPorts` 注释"自己那一项可以留空"（h:361-362）耦合；一旦端口合法值为 0 或想用别的 sentinel 就会静默跳过 peer，影响 quorum 计算。**建议**：统一用 `peer == id_` 判断。

### 3.5 lease

**R-INV-14（P1）lease 安全参数完全未校验，`max_clock_drift_ms_` 是死配置。**
- `SetMaxClockDriftMs()`（1764-1767）只赋值；全文件**没有任何读取**（grep 验证：仅 h:541 声明 + cpp:1766 写入）。
- `SetLeaseReadEnabled()`（1751-1757）只翻转开关，不检查"`lease_duration + clock_drift + RTT < election_timeout`"，也不检查 `heartbeat_ms_`/`election_timeout_ms_`。
- `LeaseValid()`（1769-1773）只查 `role_ == LEADER && current_term_committed_ && lease_term_ == current_term_ && now < lease_expiry_`。
- 结果：非法配置（例如 `SetLeaseDurationMs(400)` + 默认 `election_timeout_ms=300`）下，lease 读可以返回过期值——直接违反线性一致性。
- 启动侧已有先例：`startup.cpp:99-101` 对 `election_timeout < 2*heartbeat` 发 warning。**建议**：在 `SetLeaseReadEnabled/StartRaft` 校验 `lease_duration_ms_ + max_clock_drift_ms_ + heartbeat_ms_ < election_timeout_ms_`，不满足直接拒绝开启（返回 bool）并打日志；`LeaseValid()` 加同样的运行时断言。

**R-INV-15（P2）三套"多数派确认"语义不同源。** lease 续约（2185-2189，用本轮 `round_acks`）、check-quorum（1859-1871，用 `last_ack_` 时间窗）、ReadIndex（2320-2360，用 RPC ack 数）各自实现，且都把"收到 term ≤ 当前 term 的回包"当确认。R-INV-01 的降级缺失会同时污染三者。**建议**：抽一个 `QuorumAckedInCurrentTermLocked(term)` predicate，三处共用。

**R-INV-16（P2，与 R-INV-01 同根）lease 失效点漏 `Vote()` 路径。** 2457 之后 `lease_term_` 仍是旧 term，`LeaseValid()` 的比较会兜住（不会误用），但在 A 仍然 `role_ == LEADER` 的窗口里，`ReplicateOnce` 2185 的续约条件用 `current_term_ == round_term` 会把 **lease 续约到新 term**——A 在 term 6 从未赢得选举，却能续 lease 并给本地读。修复 R-INV-01（降级 + `InvalidateLeaseLocked`）后自然消失；在此之前 lease 读不可信。

**R-INV-17（P3）election 细节。** `ResetElectionDeadlineLocked()`（1808-1819）用 `id_ * 47` 的确定性偏置 + thread_local RNG：N=5 时 id 大的节点窗口最多后移 188ms，随机性仍在但不同节点不是同分布；`StartElection` 的每次 abort 都正确 reset（1945-1957/1963-1972/2033-2041）；PreVote 不改对端状态（2414-2424）✅。记录即可。

### 3.6 不变量对照表

| 不变量 | 现状 | 证据 | 覆盖测试 | 缺口 |
|---|---|---|---|---|
| Election Safety（每 term 至多一个 leader） | ❌ 被 R-INV-01 破坏 | 2431-2439 | `election_test`、`prevote_test`（覆盖不到"leader 直接收高 term 拉票"） | 无 |
| Leader Append-Only | ✅（leader 不截断自己的 log） | 2201-2214、2578-2594 只作用于 follower | `log_store_test` | — |
| Log Matching（同 index+term 同 entry） | ⚠️ 被 R-INV-05 破坏（同 term 重排无法发现） | 2586 只比 term | 无并发写测试 | 无 |
| Leader Completeness / 已提交不丢 | ⚠️ 受 R-INV-01/05、R-SNAP-01 威胁 | — | `cluster_faults_test`、`dst_test`（propose 串行） | 并发/快照与 AE 交错 |
| 投票先落盘再回复 | ✅ | 2454-2461 | `durability_test.VotePersistsTermAndVoteBeforeReply`、`VoteSurvivesKillNine` | — |
| 抬 term 先落盘再回复 | ✅（但缺降级，见 R-INV-01） | 2435-2439 | `durability_test.AppendEntriesTermIsPersisted` | 降级断言 |
| 新 leader 先提交本 term no-op 才可读 | ✅ | 2052、2294 | `multi_node_test.LeaderNoopCommitsBeforeRead` | 偶发超时（R-INV-10） |
| commit 只提交本 term 条目 | ✅ | 1837-1841 | `log_replication_test` | clamp（R-INV-07） |
| Apply exactly-once、按 index 顺序 | ❌ 重复 apply | 1455-1479 | KV 幂等掩盖 | 非幂等状态机测试缺失 |
| ReadIndex 多数派确认 | ⚠️ 只按 term 判 ack | 2320-2356 | `multi_node_test.ReadIndexRejectsStaleLeaderAfterPartition` | 伪造 term/`success=false` 的用例 |
| lease 安全性 | ❌ 参数不校验 | 1751-1773、死配置 541 | `multi_node_test.LeaseReadFastPathAndPartitionFallback`（只测行为） | 参数边界测试 |
| 快照 = 某下标完整状态 | ⚠️ 标号可能落后 | `snapshot_service.cpp:27-44`、1476-1478 | `snapshot_state_test`、`chunked_snapshot_test`（KV 幂等） | 非幂等状态机测试 |

---

## 4. snapshot install 回调

### 4.1 `SnapshotContext` 回调清单（`snapshot_service.h:23-37`，实现在 `tcp_transport.cpp:1114-1207` 的构造函数里）

| 回调 | 实现 | service 调用点 | 调用时 service 持锁 | 副作用/落盘 | 风险 |
|---|---|---|---|---|---|
| `last_applied` | 1116-1119 | `TakeSnapshot` 29 | `take_latch_` | 读 `latch_` | R-SNAP-10 |
| `term_at` | 1120-1123 | `TakeSnapshot` 36 | `take_latch_` | 读 `latch_`；`index < base` 时返回 0 | R-SNAP-09 |
| `base_index` | 1124-1127 | `TakeSnapshot` 36 | `take_latch_` | 读 `latch_` | — |
| `compact_raft_log` | 1128-1132 | `TakeSnapshot` 74-76 | `take_latch_` | 持 `latch_` 改 `log_`（前缀压缩），**不可失败** | R-SNAP-10 相关 |
| `compact_wal` | 1133 → 1431-1449 | `TakeSnapshot` 77-79 | `take_latch_` | **阻塞**（`wal_writer_->TruncateStorage` 走组提交队列），失败只 `persist_errors_++` | 锁内阻塞 fsync |
| `current_term` | 1134-1137 | `SendToPeer` 169/188/245 | 无（瞬时） | 读 `latch_` | 多次取值可能变化，仅用于比较 |
| `node_id` | 1138 | `SendToPeer` 114 | 无 | — | — |
| `peer_count` | 1139-1142 | `SendToPeer` 112-119 | 无 | 读 `latch_` | `cluster_ports_` 运行期可变 |
| `on_higher_term` | 1143-1154 | `SendToPeer` 188-193 | 无（发送循环之间） | 抬 term/清票/降级/失效 lease/`HardState::Save`，**忽略落盘失败** | R-INV-01 同族；失败静默 |
| `on_snapshot_sent` | 1155-1162 | `SendToPeer` 225-227 | 无 | 持 `latch_` 更新 `match_index_/next_index_/last_ack_` | 只在整份发完后调用，语义正确 |
| `adopt_leader` | 1163-1178 | `InstallChunk` 242 | 无（stage 锁之前） | 抬 term/清票/降级/设 leader/重置 deadline/**无条件 `HardState::Save`（每块）** | R-SNAP-02 |
| `last_log_index` | 1179-1182 | `InstallChunk` 246 | 无 | 读 `latch_` | 检查在 staging 之前（TOCTOU，见 R-SNAP-01） |
| `install_base` | 1183-1195 | `InstallChunk` 324-326 | `snapshot_stage_latch_` | 持 `latch_` 改 `log_`/`commit_index_`/`persisted_index_`/`last_applied_`/`wal_base_index_`；**锁外** `wal_writer_->ResetAtBase(...)`，**返回值被忽略** | R-SNAP-03 |

### 4.2 `InstallChunk` 时序（`snapshot_service.cpp:236-344`）

```text
InstallChunk(request)
  ├─ 参数/依赖检查（store_、host_、adopt_leader、last_log_index）      239-241  (不持锁)
  ├─ adopt_leader(request.term, leader_id)                          242-244  -> 可能 HardState::Save（每块！）
  ├─ reply.term = current_term()                                    245
  ├─ if last_index <= last_log_index(): 直接 installed=true 返回     246-251  (幂等路径)
  ├─ 校验 total_bytes/offset/CRC                                    252-257
  ├─ [stage_latch_]                                                 258
  │    ├─ stage 文件按 last_index 命名/重置                          259-273
  │    ├─ offset 连续性检查（不连续回 next_offset）                  274-278
  │    ├─ fopen r+b / fseek / fwrite / fflush / fclose              279-294
  │    └─ 非最后一块：return success + next_offset                  295-300
  ├─ store_->SaveFromFile(last_index, last_term, stage_path)        302-306  (先 publish)
  ├─ host_->RestoreFromFile / Restore fallback                      307-323
  ├─ install_base(last_index, last_term)                            324-326  -> latch_ 状态推进 + WAL ResetAtBase
  ├─ SetPosition / 指标 / 删 stage 文件                              327-339
  └─ return success+installed
```

### 4.3 install 相关风险

**R-SNAP-01（P1，可升级 P0）分块 install 不与 `AppendEntries`/`Apply` 串行。**
- v1 `ReplicaServer::InstallSnapshot()` 明确持有 `apply_latch_`（1544）；v2 分块路径在重构后变成 `snapshot_service_->InstallChunk(request)`（1539-1541），**整条路径不碰 `apply_latch_`**——这是重构引入的不一致。
- 竞争窗口：`InstallChunk` 在 246 用 `last_log_index()` 判断"本地日志是否已覆盖快照"，随后写 stage 文件（可能几十 ms~秒级），再走 `SaveFromFile`/`Restore` 才到 `install_base`（324-326）。窗口内同一 leader 的 `AppendEntries` 从另一条连接进来，`Apply()`（2535 持 `apply_latch_`）追加并 WAL 落盘 index > snapshot index 的条目、回 ACK 并推进本地 `commit_index_`。
- 后果 1（提交点回退）：`install_base`（1183-1191）**无条件** `commit_index_ = index; last_applied_ = index;`，即使当前 `commit_index_` 已经更大 → `commit_index_`/`last_applied_` 回退，破坏"提交点/应用点单调"；随后 `ApplyCommitted` 会把 `(index, 旧 commit]` 的条目再 apply 一遍（重复 apply，与 R-INV-08 叠加）。
- 后果 2（ACK 被抹掉 + match 虚高）：`log_.ResetToBase(snapshot_index)` 丢弃刚 ACK 的 `(snapshot_index, ...]` 条目；leader 的 `match_index_` 因 ACK 前移后不会再发快照。好在 follower 下一次 AE 会因 `prev_log_index > last` 回 `x_len`（2563-2565），leader 会按 x_len 回退 `next_index_` 重发——**这不是永久丢失，但存在"match 虚高"窗口**：该窗口内 `AdvanceCommitLocked` 的 `MajorityIndexLocked` 会用虚高的 match 判定多数派，若 leader 在窗口内崩溃，被判定为"多数派已有"的条目可能实际只有一个副本 → 丢已提交数据（Raft 安全性）。
- **修法**：`InstallChunk` 全程（从 `last_log_index` 检查到 `install_base` 完成）持有 `apply_latch_`；或引入 `installing_snapshot_` 标志让 `Apply()` 拒绝/等待；`install_base` 改为 `commit_index_ = max(commit_index_, index)`、`last_applied_ = max(last_applied_, index)`；install 成功后让 leader 主动把该 peer 的 `match_index_` 归零/重探，消除虚高窗口。

**R-SNAP-02（P2）`adopt_leader` 每块都落盘 hard state，且失败回包不带 term。**
- 1163-1178 在所有 chunk 上执行（`InstallChunk` 242 在 CRC/offset 校验之前），末尾 `return PersistHardStateLocked()` 无条件 fsync → 1MB 快照（64KB/块）约 16 次 hard-state fsync；重复/乱序/恶意块都能触发（无认证时是 DoS 放大点）。
- `adopt_leader` 返回 false（term 不够新）时，`InstallChunk` 直接 `return reply`（243），此时 `reply.term` 还是默认 **0**（245 才赋值）→ sender 学不到 follower 的更高 term，只能靠重试/超时，速率受限（`last_snapshot_attempt_` 500ms 门控）。
- **建议**：`adopt_leader` 只在 `offset == 0` 或 term 变化时调用；失败时先把 `reply.term = current_term()` 再返回。

**R-SNAP-03（P1）`install_base` 忽略 WAL reset 失败。** 1192-1194 调 `wal_writer_->ResetAtBase(index, {}, nullptr)`，返回值被丢弃（`wal_writer.cpp:123-141` 失败返回 false，`nullptr` error 被吞）；`persist_errors_` 不计数。后果：快照 store 已 publish（302）、内存 base 已推进（1183-1191），但 WAL 还是旧的 → 重启时 `RecoverFromWal` 1377-1383 可能报 "snapshot is older than the compacted wal" 或按旧 base 重放产生重复 apply。**建议**：检查返回值，失败时 `persist_errors_++`、回滚内存 base（或把 `reply.success=false` 并让上层重试）；测试见 §5.2 T-07。

**R-SNAP-04（P1）store 先 publish，restore/install 后做，失败留"半安装"。** 顺序 302（SaveFromFile）→ 307/315（host Restore）→ 324（install_base）。若 Restore 失败（状态机拒绝该 payload，319-323 只清 stage_path），store 里已经有新 base 的快照，但内存/日志/状态机都没装。重启时 `RecoverFromWal` 1308-1352 会拿这份"新快照"去恢复状态机；若状态机再次拒绝，启动失败（1312-1318/1344-1348 直接 return false），即**节点变得无法启动**（需要人工删快照目录）。**建议**：install 顺序改为 "restore 到临时状态机/或先校验 → install_base → 最后 publish"；或让 `SnapshotStore` 支持两阶段提交/失败回滚（保留上一代）。

**R-SNAP-05（P2）staging 只按 `last_index` 做键。** 259-273：`snapshot_stage_index_ != request.last_index` 就清空重建。同 term 两个 leader（R-INV-01 可造成）或旧 leader 的重发包会互相重置 stage → 反复 `next_offset=0` 的活锁/带宽浪费。**建议**：键改为 `(term, last_index)`；term 变化时清理旧 `.part`。

**R-SNAP-06（P3）早退 `installed=true` 的语义。** 246-251 用 `last_log_index() >= last_index` 判"已追上"，不看 `last_applied`，也不做任何状态机动作。这个语义对"leader 继续发 AE 让 follower 自行 apply"是成立的，但需要注释说明：leader 侧 `on_snapshot_sent` 只在完整发送后调用（225），两者依赖不同判据，不要混用。

**R-SNAP-07（P1）回调锁内重入/嵌套契约缺失（抽 RaftNode 的头号死锁源）。** §4.1 的多数回调在 service 持 `take_latch_`/`snapshot_stage_latch_` 时被调用，内部又取 `latch_`；`install_base` 还会在持 service 锁时做**阻塞的** WAL Submit（1192）。目前安全是因为"回调只取 `latch_`、不再回调 service"。抽取时必须把这条写死，否则：
- `RaftNode::TakeSnapshot()` 若先取 `latch_` 再调 service → `latch_`→`take_latch_`；service 回调又要 `latch_` → 自死锁；
- 回调里若再调 `SnapshotService`（例如想更新发送进度）→ service 锁重入死锁；
- `compact_wal` 在 `take_latch_` 内阻塞在 fsync 队列上 → 其他 snapshot 操作全部排队。
**建议**：把 `SnapshotContext` 的每个字段在头文件里标注"调用时持 service 锁 / 回调允许的锁级别 / 是否允许阻塞 IO"，并优先改为 doc 10 §3.2 的显式端口（`SnapshotInstaller`/`SnapshotBackend`）。

**R-SNAP-08（P2）install 失败不计数，发送进度指标恒 0。** `TakeSnapshot` 失败会 `persist_errors`（52-54、62-64），`InstallChunk` 的 `SaveFromFile/Restore` 失败（302-306、319-323）不计数 → 备份/告警看不到 install 病理；`raft_snapshot_send_ratio` 读死向量恒 0（1685-1695，见 R-LK-02）。**建议**：统一走 `persist_errors`/新增 `snapshot_install_failures`；指标移到 SnapshotService。

**R-SNAP-09（P2）快照 term 分两次取，可能得到 0。** `TakeSnapshot` 29 取 `last_applied`、36 才取 `term_at(up_to)`；两次取锁之间若发生 `install_base`（把 base 推进到 > up_to），`term_at` 的实现（1120-1123：`log_.BaseIndex() == index ? 0 : log_.TermAt(index)`）对 `index < base` 返回 **0**（`log_store.h:57-58`）→ 快照 manifest 的 term=0；后续 InstallSnapshot 的 `prev_log_term` / 日志比较会用到这个 term，可能造成安装方拒绝或错误截断。**建议**：一次锁内返回 `(index, term)` 元组；`term_at` 对 `< base` 断言/返回错误而不是 0。

**R-SNAP-10（P1）快照标号可能落后于实际被序列化的状态。**
- `TakeSnapshot` 在 29 读 `up_to = last_applied()`，在 44/51 才序列化；`ApplyCommitted`（1455-1479）在 `latch_` 外 apply、之后才回写 `last_applied_`（1477-1478）。
- 交错：线程 A 的 `ApplyCommitted` 已 `ApplyBatch((k, T])` 但还没回写 `last_applied_`；线程 B 的 `TakeSnapshot` 读到 `last_applied_ = k`，随后 `Serialize` 拿到的是 **T 时刻的状态** → 快照标号 k，内容却是 k..T 都已应用。
- 恢复语义：`RecoverFromWal` 以 base=k 恢复状态机（已是 T 的状态），再从 WAL 重放 (k, T] → **重复 apply**。KV/带 request_id 去重的 SQL 状态机掩盖了它；非幂等状态机直接状态错误；即使幂等，`SnapshotStore` 的 manifest index 与实际内容语义不符，与 R-SNAP-09 的 term 组合可能产生"快照 term/index 不匹配"的后续问题。
- **修法**：与 R-INV-08 共用 `apply_mutex_`；`TakeSnapshot` 在锁内完成"读 (last_applied, term) → 序列化"。代价是 apply 被序列化延长，可接受（快照是低频操作）；若不可接受，则改为"apply 前先在 `latch_` 内预占 applied_hi，序列化后写回"的双游标方案。

### 4.4 建议的 RaftNode ↔ SnapshotService 契约（抽取时按此实现）

```cpp
// RaftNode 侧（Leader）
auto TakeSnapshot() -> int;                 // 内部保证 (index, term) 与状态一致；失败返回 -1 并计数
auto OnSnapshotSendProgress(int peer, int index) -> void;   // 完整安装后才调用（对应 on_snapshot_sent）
auto OnHigherTermFromPeer(int term) -> bool;                 // 合并到 StepDownLocked，失败不许静默

// SnapshotService 侧（Follower）
auto InstallChunk(const SnapshotChunkRequest&) -> SnapshotChunkReply;  // 全程持 apply 互斥
// 契约：
// 1) service 在持自身锁时只会调用“只取 L1/L2、不回调 service、不做无界阻塞 IO”的回调；
// 2) install 的 state 推进（install_base）失败必须返回 false，且不得先 publish 快照；
// 3) 所有 *Locked 语义的回调必须由调用方持 L1（latch_）。
```

---

## 5. 建议的验收测试与回滚点

### 5.1 现有基线（可以用作回归参照）

- 171 用例（143 复制层 + 28 SQL，doc 11 §8）；CI 14 阶段 PASS、TSan 0、coverage 79.0% 行。
- CI 单测目标清单在 `scripts/linux/ci.sh:30`（`TARGETS=(...)`），阶段：构建 → 单测 → layer check → docs check → format check → 在线备份 → p4 drills → ASan → TSan → UBSan → Valgrind → coverage → 压测。**抽取前后都用同一脚本**做门禁。
- 与本审查强相关的现有用例：`multi_node_test`（5 个，含 `ReadIndexRejectsStaleLeaderAfterPartition`、`LeaderNoopCommitsBeforeRead`、`LeaseReadFastPathAndPartitionFallback`）、`durability_test`（6 个）、`dst_test`（8 个）、`chunked_snapshot_test`（6 个）、`election_test`（4 个）、`prevote_test`（2 个）、`cluster_faults_test`、`crash_matrix_test`（4 个）、`fault_injection_test`（4 个）。
- 注意：现有 `dst_test`/`multi_node_test` 的 `Propose` 都是**串行**调用；KV 状态机幂等、SQL 状态机有 request_id 去重——这三点会掩盖 R-INV-05/08、R-SNAP-10。新测试必须避开这三个"安全垫"。

### 5.2 必补测试（每条对应一个风险 ID）

| ID | 测试文件/用例建议 | 构造 | 断言（当前实现预期） |
|---|---|---|---|
| T-01 | `election_test.HigherTermVoteStepsDownLeader`（或新 `raft_invariant_test.cpp`） | 3 节点；节点 A 当选 leader 后，用 `TcpTransport`/直连 socket 向 A 的监听端口发 `RequestVote{term=A.term+1, candidate=B}`（模拟分区期间的 inbound 拉票） | 500ms 内 A：`GetRole()==FOLLOWER`、`LeaderId()==-1`、`CurrentTermCommitted()==false`、`LeaseValid()==false`；（**当前会红**）再补：B 在更高 term 提交值后，A 恢复网络不得覆盖该值（读回旧值即失败） |
| T-02 | `durability_test.HigherTermAppendEntriesClearsVote` | 单节点 follower：先 `Vote(term=T, candidate=1)`（断言 granted），再 `Apply(AppendEntries{term=T+1})`，然后读 `HardState` 文件里的 `voted_for` | `voted_for == -1`（**当前会红**：Apply 2547-2553 不清票） |
| T-03 | `log_replication_test.ConcurrentProposeKeepsWalOrder` | 单节点 leader + WalLog；4 线程各 `Propose("t<i>-<j>")` 共 1000 条，全部 `success` 后 `Shutdown`，用新 `ReplicaServer` + `RecoverFromWal` 恢复；状态机记录 Apply 顺序 | 恢复后的 index→payload 与首次 Apply 顺序一致；循环 `--gtest_repeat=10` 提高命中率（**当前会偶发红**） |
| T-04 | 新 `state_machine_test.ApplyCommittedExactlyOnce` | 非幂等计数器状态机（每次 Apply `++`），多线程并发 `Propose` 各 50 条 | `counter == CommitIndex()` 且 `LastApplied == CommitIndex`（**当前会红**） |
| T-05 | `snapshot_state_test.SnapshotIndexMatchesNonIdempotentState` | 非幂等状态机；后台线程持续 Propose，主线程并发 `TakeSnapshot` 10 次 | 每次快照恢复到新 server 后的状态 == 原 server 在该 index 的状态；`SnapshotIndex()` 与状态内部计数一致（**当前会偶发红**） |
| T-06 | 扩 `chunked_snapshot_test.InstallChunkConcurrentWithAppendEntries` | follower 落后（base 已被 leader 压缩），`SetSnapshotChunkBudget(1)`；同时 leader 持续发普通 AE（另一连接）；循环 20 轮 | 最终 follower 的 `LogSize >= leader 已提交下界`；不出现 `LogSize` 回退；leader `match_index` 不虚高（用 `PeerMatchIndex` 观测） |
| T-07 | 扩 `fault_injection_test.InstallChunkResetWalFailure` | fake `WalStorage` 让 `Truncate/Reset` 失败（现有 fault_injection 已有注入点） | `InstallSnapshotChunk(...).success == false` 且 `PersistErrors() > 0`（**当前会红**：1192-1194 忽略失败） |
| T-08 | 新 `chunked_snapshot_test.InstallChunkHardStateFsyncBudget` | 统计 `HardState` 写次数（包装文件路径/看 mtime 或注入计数） | 1MB 快照的 hard-state 写次数 ≤ 2（**当前 16 次左右会红**） |
| T-09 | 扩 `multi_node_test.LeaseRejectsUnsafeConfig` | `SetElectionTimeoutMs(300)` + `SetLeaseDurationMs(400)` + `SetLeaseReadEnabled(true)` | 开启被拒绝或 `LeaseValid()` 恒 false（**当前会红**） |
| T-10 | `multi_node_test.ReadIndexRequiresCurrentTermAck` | `FaultyRaftTransport` 让一个 peer 返回 `term-1`/`success=false`；5 节点里只有 2 个真实 ack | `Query.success == false`（**当前可能误判成功**） |
| T-11 | 新 `tcp_robustness_test.ShutdownWithInflightProposeUnder2s` | blackhole peer 让 commit 不前进，客户端线程调 `Propose`（会卡 10s）；主线程 `Shutdown()` 计时 | `Shutdown` ≤ 2s 返回；`Propose` 返回 not_leader/failed 而不是等满 10s（**当前会红**） |
| T-12 | 新 `replication_protocol_test.LifecycleIdempotentAndRestart` | 子进程/`ASSERT_DEATH` 覆盖 `Start()` 两次；同进程覆盖 `Shutdown()` 两次、`StopRaft→StartRaft` 重入、`Shutdown` 后 `Propose` 立即失败 | 不 terminate；`Shutdown` 后 RPC 秒失败；`Start` 二次调用有明确 false/abort 语义 |
| T-13 | 新 `replica_setup_test.SetterAfterStartRejected` | `Start()` 后调 `SetStateMachine/SetSnapshotStore/SetTransport` | 返回 false 或断言（需要新接口；见 §2.5） |
| T-14 | `metrics_test.RegistrationWhileScrapingNoDeadlock` | 一个线程循环 `registry.Render()`，主线程重复 `server.SetMetrics(&registry)` | 5s 内两线程都返回（**当前 ABBA 会挂**；用超时断言） |
| T-15 | `durability_test.SingleNodeCommitRequiresFsync` | 单节点 + fake `WalWriter` 让 Append 失败；随后看 `CommitIndex/LastApplied` | `Propose` 失败且 `CommitIndex` 不前进（**当前会红**：1829 用内存 LastIndex） |

实现提示：`InMemoryRaftTransport`/`FaultyRaftTransport`（`src/include/replication/in_memory_raft_transport.h`、`faulty_raft_transport.h`）已可用于伪造 RPC 回包；`fault_injection.h` 已有注入点；网络分区用 `SetNetworkFaults`（注意它只影响**出站**，inbound 测试要直连 socket，这正好是 T-01 的构造方式）。

### 5.3 回归门禁（每个改动步骤都跑）

1. `bash scripts/linux/ci.sh --quick`：构建 + 单测 + layer/docs/format/backup + ASan/TSan/UBSan/Valgrind/coverage（`TARGETS` 见 `ci.sh:30`）。
2. **TSan 必须 0**（抽取 RaftNode 时锁变动多，这一项是第一道闸）；ASan/UBSan 0。
3. 171 用例 + §5.2 新增用例全绿；`LeaderNoopCommitsBeforeRead` 这类已知 flake 要在改动前先跑 20 次建立基线，避免把"本来就有"的偶发当成回归。
4. `python3 scripts/lint_docs.py`（本文件改动后也要跑）。
5. Windows 构建 `bustub-replica.exe`/`bustub-sql-client.exe`/`raftctl.exe`（doc 11 §8 的口径）。
6. 量化门槛：coverage `src/replication/*` 行覆盖 ≥ 79.0%；`Shutdown` ≤ 2s；1MB 快照 install 的 hard-state fsync ≤ 2 次。

### 5.4 分步回滚点（建议按此顺序改，每步可独立回滚）

> 注意：当前工作目录**不是 git 仓库**（`git status` 报 `not a git repository`）。下表里的"回滚"按两种方式落地，任选其一但必须在 R0 前确定：
> (a) 先 `git init` 并把当前源码/文档做一个初始 commit，之后每步一个 commit，回滚 = `git revert`/`git reset --hard` 到上一步；
> (b) 不用 git：R0 把待改文件（`tcp_transport.{h,cpp}`、`snapshot_service.*`、`state_machine_host.*`、`raft_state.h`）拷到 `artifacts/rollback/R0/`，每步前更新一份 `R<n>/`，回滚 = 拷回上一份快照；同时保留该步的构建产物与测试数据目录，便于旧二进制复验。

| 步骤 | 内容 | 关键回归 | 回滚方式/不可回滚条件 |
|---|---|---|---|
| R0 基线 | 记录代码基线、`ci.sh --quick` 输出、171 用例与 20 次 flake 基线 | 全部 | — |
| R1 | 删死字段/死锁（R-LK-02）、docs 锁层级（R-LK-01）、`SetMetrics` 锁序（R-LK-03） | metrics/`metrics_test` | 纯内部改动，回滚到 R0 基线即可 |
| R2 | `StepDownLocked` 统一 term/vote 降级（R-INV-01/02/03/04） | `durability_test`、`election_test`、`prevote_test`、`multi_node_test`、`symmetric_raft_test`、`dst_test`、`cluster_faults_test` | 不碰 wire/disk，整步可回滚；观察"选举变多/step-down 风暴"用日志 `step_down` 计数 |
| R3 | 日志 append+WAL 原子化（R-INV-05）、`ApplyCommitted` 串行 + 快照标号（R-INV-08/09、R-SNAP-10） | `crash_matrix_test`、`dst_test`、`durability_test`、`snapshot_state_test`、`chunked_snapshot_test` | 若 WAL 记录加 index（方案 B）→ **改动磁盘格式，必须带版本号 + 旧格式可读**，回滚点变成"格式开关"；先做方案 A（不改格式） |
| R4 | install 与 AE 串行 + 回调契约（R-SNAP-01/03/04/07） | `chunked_snapshot_test`、`cluster_faults_test`、`compaction_test`、`fault_injection_test` | 快照目录格式不变，整步可回滚 |
| R5 | lease/ReadIndex 校验（R-INV-11/14/15） | `multi_node_test` 三个读用例 + T-09/T-10 | 配置语义变化要写进启动日志；整步可回滚 |
| R6 | 抽 `RaftNode`（逐行搬，不改 if/switch 顺序，doc 10 §3.1） | 全套 `TARGETS` + Windows 构建 + characterization（WAL magic/SnapshotStore/SqlCommand v2 编解码 golden 不变） | 按子步拆分：字段搬 → 方法搬 → 回调改端口，每子步单独回滚；`ReplicaServer` 保留同名转发，保证外部调用方不变 |
| R7 | `ReplicaConfig/Builder/ReplicaApp`（Phase 5） | `startup_test` + `verify_backup.sh` + `ci.sh`（非 `--quick` 的 p4 drills） | 新入口 + 旧入口并存，可单点回滚 |

回滚纪律：R2–R5 全部是"内存语义/加锁"改动，**不碰 wire 与磁盘格式**，因此任何一步都可以直接回滚并在旧数据目录上重启；R3 若采用 WAL 加 index 的方案 B、以及 R6 之后的目录结构调整，必须先在 `ReplicaConfig` 里加版本/开关，否则不具备回滚能力。

### 5.5 不可作为验收的"假绿"

- `dst_test`/`multi_node_test` 的 Propose 是串行调用（`dst_test.cpp:59-294`、`multi_node_test.cpp:197-334`），不能证明并发正确性；
- KV 状态机幂等（`state_machine.h:188-203`）+ SQL 状态机 request_id 去重会掩盖重复 apply / 重复重放（T-04/T-05 必须用非幂等状态机）；
- `StopRaft` 后**重建对象**能过（`chunked_snapshot_test.cpp:392-406`）≠ 同对象可重启；
- `LeaseReadFastPathAndPartitionFallback` 只验证行为路径，不验证 lease 参数安全性；
- `replication_protocol_test.StopIsIdempotent` 只覆盖 `Stop()`，不覆盖 `Shutdown()`/`Start()`/`StartRaft()` 的幂等与互斥。

---

## 附录 A：`ReplicaServer` 字段归属（抽取 RaftNode 前的去留清单）

| 字段（`tcp_transport.h`） | 归属 | 动作 |
|---|---|---|
| `latch_`、`log_`、`current_term_`、`commit_index_`、`voted_for_`、`role_`、`leader_id_`、`raft_state_`、`raft_thread_`、`raft_stop_`、`election_deadline_`、`leader_since_`、`last_round_`、`last_ack_`、`next_index_`、`match_index_`、`current_term_committed_`、lease 字段、`heartbeat_ms_`、`election_timeout_ms_`、`cluster_ports_`、`transport_`（仅 Raft 用） | **RaftNode** | 搬；`raft_state_` 建议删除（R-INV-03） |
| `last_applied_`、`persisted_index_`、`apply_latch_` | **RaftNode / Apply 协调** | 搬，并按 §1.4 引入 `apply_mutex_` |
| `state_machine_host_` | RaftNode 与 SnapshotService 共用 | 建议改构造注入 + 冻结 |
| `snapshot_service_` | 门面持有 | 保留在 `ReplicaServer`（组合根） |
| `snapshot_index_`(467)、`snapshot_bytes_`(468)、`snapshot_offset_`(474)、`snapshot_send_index_`(475)、`snapshot_send_total_bytes_`(477)、`last_snapshot_attempt_`(478)、`snapshot_send_latch_`(479)、`snapshot_chunk_budget_`(480)、`snapshot_take_latch_`(488)、`snapshot_stage_latch_`/`snapshot_stage_*`(485-491) | **死字段** | 删除；指标移入 SnapshotService（R-LK-02） |
| `wal_storage_`、`wal_writer_`、`hard_state_`、`snapshot_file_` | 存储/持久化 | 保留在门面；抽取后建议走 Port（doc 10 §2） |
| `snapshot_store_` | SnapshotStore | 保留在门面，注入 SnapshotService |
| `sql_handler_`、`metrics_`、`requests_`/`rejected_`/`auth_token_`/`fault_injection_enabled_`/连接与 worker 字段 | 服务/门面 | 不进 RaftNode（SQL 归 SqlReplicaService，HTTP/连接归 Transport/App） |

## 附录 B：关键证据行号速查

| 主题 | 位置 |
|---|---|
| `SnapshotContext` 注册 | `tcp_transport.cpp:1114-1207` |
| `~ReplicaServer` / `Start` / `Stop` | `tcp_transport.cpp:1209-1291` |
| `RecoverFromWal`（base/WAL 恢复顺序） | `tcp_transport.cpp:1298-1406` |
| `ApplyCommitted` | `tcp_transport.cpp:1455-1479` |
| v1 `InstallSnapshot`（有 `apply_latch_`） | `tcp_transport.cpp:1543-1599` |
| `SetMetrics`（锁内注册 + 死指标） | `tcp_transport.cpp:1601-1697` |
| `SetClusterPorts` | `tcp_transport.cpp:1723-1736` |
| `StartRaft` / `StopRaft` / `Shutdown` | `tcp_transport.cpp:1775-1796` |
| `LeaseValid` / lease setter | `tcp_transport.cpp:1751-1773` |
| `AdvanceCommitLocked` / `MajorityIndexLocked` | `tcp_transport.cpp:1821-1846` |
| `RaftLoop` / `StartElection`（含 no-op） | `tcp_transport.cpp:1848-2091` |
| `ReplicateOnce` | `tcp_transport.cpp:2093-2194` |
| `Propose` | `tcp_transport.cpp:2196-2270` |
| `Query`（ReadIndex/lease） | `tcp_transport.cpp:2272-2396` |
| `PersistHardStateLocked` / `Vote` | `tcp_transport.cpp:2398-2464` |
| `Apply`（follower AppendEntries） | `tcp_transport.cpp:2533-2642` |
| `ServeConnection` 分发 | `tcp_transport.cpp:2689-2856` |
| `SnapshotService::TakeSnapshot/SendToPeer/InstallChunk` | `snapshot_service.cpp:23-344` |
| `StateMachineHost` 全锁 | `state_machine_host.cpp:11-58` |
| `WalWriter::Submit/Append/Stop` | `wal_writer.cpp:48-117`、`165-258` |
| `HardState::Save`（锁内 fsync 内容） | `hard_state.cpp:65-83` |
| `MetricsRegistry` 注册/Render 锁 | `metrics.cpp:66-84` |
| `main` 装配/停机顺序 | `tools/bustub-replica/main.cpp:210-287`、`402-416` |

## 附录 C：本次未覆盖 / 待确认

1. 本次为**只读静态审查，未编译、未运行测试**；§5.2 中"当前会红"是代码推理结论，落地前需实际跑一次确认，避免我对某条调用路径的假设有误。
2. 未审 `TcpTransport` 客户端侧（连接复用/超时/认证）、`replicated_wal`、`snapshot_store`、`wal_log` 内部实现；快照 install 的"半安装"后果依赖 `SnapshotStore` 的 generation 语义，建议由 SnapshotService 负责人补充核对。
3. `RaftNode` 抽取后的目标代码尚不存在（doc 11 §4.3 标注未抽出），本文的"抽取风险"是对照 doc 10 §3.1 的接口草图做的预判。
4. `LeaderNoopCommitsBeforeRead` 的偶发（doc 11 §7.3）本文给了两个可能根因（R-INV-10 轮询、R-INV-01 term 降级缺失）但没有复现；建议按 §5.3 先跑 20 次记录失败率再定位。
5. 本文与 `09_系统总体框架与设计模式改造分析.md` §4、`10_PortsAdapters具体改造方案.md` §3.1–3.2 是配套关系：09/10 讲"怎么拆"，本文讲"拆之前必须先钉住的行为"。
6. 本文未把文档同步进 `00_总纲.md` 的目录表（该文件列了 01–11），如需纳入整合层索引，请由 lead 统一补一行，避免多人编辑同一索引冲突。
