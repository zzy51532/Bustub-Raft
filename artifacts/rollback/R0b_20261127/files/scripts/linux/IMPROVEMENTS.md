# Linux 版本改进方案（逐步实施）

> 现状：能在 Linux 跑，9/9 单测 + 22/22 冒烟 + demo PASS。
> 但代码里还有几处"demo 能用、生产不行"的地方。下面按优先级列 6 个方案，本次先做 P0/P1 三项。

| # | 方案 | 解决什么 | 优先级 | 风险 | 状态 |
|---|---|---|---|---|---|
| 1 | **网络健壮性**：收发超时、EINTR 重试、非阻塞 connect、TCP_NODELAY | 对端半死时线程永久阻塞；小包延迟 | P0 | 低 | ✅ 已完成 |
| 2 | **worker 空闲不空转**：`wait_for(1ms)` → 谓词等待 | 异步模式空闲时每秒 1000 次唤醒 | P1 | 低 | ✅ 已完成 |
| 3 | **回归测试**：端口关闭快速失败、Stop 后不挂 | 把两次 Linux 踩坑固化成测试 | P1 | 低 | ✅ 已完成 |
| 4 | **网络 IO 移出锁**：锁内组包 → 锁外发送 → 锁内应用回复 | 一个慢节点卡住整个复制层（已知债） | P2 | 中高 | ✅ 已完成 |
| 5 | **RAII socket**：`SocketHandle` 替代手工 close | 手工 close 路径多，易漏 | P2 | 中 | ✅ 已完成 |
| 6 | **CI**：ASan/TSan job + ctest 分组 | 并发 bug 靠人工跑 | P3 | 低 | ✅ 已完成（`scripts/linux/ci.sh`） |

---

## 实施结果（2026-11-12）

| 指标 | 改动前 | 改动后 |
|---|---|---|
| `LogReplicationTest` | 9/9 | 9/9 |
| `TcpRobustnessTest`（新增） | — | 2/2（Linux 0.30s / Windows 0.53s） |
| `TcpReplicationCommitsOnMajority` | 1.68s | **0.01s** |
| `TcpAsyncBatchingBeatsSync` | 17.52s | **0.04s** |
| 多进程 demo（Linux / Windows） | PASS | PASS |
| 关闭端口上 `Probe` 的耗时 | 可能卡在 SYN 重试 | **0.30s（Linux）/ 0.53s（Windows）** |
| `Server::Stop()` 后 `QueryStatus` | 可能挂住 | **0.00s（Linux）/ 0.50s（Windows）** |

改动文件：
- `src/replication/tcp_transport.cpp`：`SetSocketTimeouts` / `SetNoDelay` / `ConnectSocket`（POSIX `poll`、Windows `select`）、`RecvAll` 处理 EINTR、服务端 accept 后设超时。
- `src/replication/replicated_wal.cpp`：`WorkerLoop` 改谓词等待；`Append` 异步分支补 `notify_one`。
- `test/recovery/tcp_robustness_test.cpp`：两个回归测试。

---

## 方案 1：网络健壮性

**问题**
- `RecvAll` 没有 EINTR 处理，信号打断会直接失败。
- 没有收发超时：对端"连上了但不回"，线程永久阻塞。
- `connect` 是阻塞的：对端掉电时 SYN 重试约 2 分钟。
- 没关 Nagle：小包多时引入延迟。

**做法**
- `SetSocketTimeouts(s, recv_ms, send_ms)`：POSIX 用 `timeval`，Windows 用 `DWORD`。
- `RecvAll` 遇 `EINTR` 重试；`EAGAIN/EWOULDBLOCK`（超时）返回 false。
- `ConnectSocket(address, timeout_ms)`：POSIX 用 `O_NONBLOCK + poll + SO_ERROR`，Windows 保持阻塞 connect。
- 连接建立后统一 `TCP_NODELAY`。

**验收**：9 个复制测试 + demo 仍通过；`Probe` 对关闭端口在 2s 内返回 false。

---

## 方案 2：worker 空闲不空转

**问题**：`cv_.wait_for(lock, 1ms)` 无条件等待，空闲时每秒唤醒 1000 次。

**做法**
- 先 `cv_.wait(lock, [] { return stop_ || dirty_; })`——没活就睡死。
- 有活后只等一个 1ms 的 group-commit 窗口，再批量复制。
- `Append` 的异步分支补 `cv_.notify_one()`（否则 worker 不会被唤醒）。

**验收**：`AsyncBatchesReplicationRounds` 仍满足"轮次远小于条数"；空闲时 `pidstat` 的 `%CPU` 接近 0。

---

## 方案 3：回归测试

**新增 `test/recovery/tcp_robustness_test.cpp`**
- `ProbeClosedPortReturnsFast`：对未监听端口 `Probe`，< 2s 返回 false。
- `QueryStatusAfterServerStopFailsFast`：`ReplicaServer::Stop()` 后 `QueryStatus` < 2s 返回 false（回归 `shutdown()` 修复）。

**验收**：新测试与 9 个旧测试一起全绿。

---

## 方案 4 实施：两阶段复制（2026-11-12 下午）

**改法**

```
锁内 PrepareAppendLocked  → 拷出 request（term / prev / entries / commit）
解锁 → SendAppendEntries（真正的 socket RTT）
锁内 ApplyAppendReplyLocked → 更新 nextIndex / matchIndex / term
```

**两个防过期校验**（关键）：
1. `pending.leader != leader_`：发送期间 leader 可能被换掉；
2. `ldr.current_term != pending.leader_term`：发送期间任期可能变了。
任一不满足就丢弃回复——Raft 会在新任期重发，不会因此丢数据。

**worker 也改了**：异步模式下 `WorkerLoop` 先 `lock.unlock()` 再调 `ReplicateRoundTcp()`，不再持锁做网络 IO。

**新增并发测试**：`ReplicationConcurrencyTest.StatusQueryNotBlockedBySlowFollower`
- 用裸 socket 起一个"只 accept、不回包"的 blackhole 当 follower；
- 让 `Append` 卡在它上面；
- 另一个线程调 `LogSize()`，断言 < 200ms 返回。
- 这条测试在改动前会失败（LogSize 被 latch 挡住），现在通过（6.3s，主要是等 socket 超时）。

**最终结果**：12/12 测试通过（9 复制 + 2 健壮性 + 1 并发），demo PASS；Windows 侧 2/2 健壮性通过，并发测试按设计跳过。\n\n## 方案 5 实施：RAII socket（2026-11-12）\n\n新增 SocketHandle（禁止拷贝、允许移动、析构即 close），把 ReplicaServer::listen_socket_、connections_、TcpTransport::sockets_ 全部换成它：\n\n- Stop() 里不再手写 close + 置零，listen_socket_.Reset() 一行；连接向量 clear() 时自动逐条关闭；\n- TcpTransport 析构函数直接 = default（原来那 8 行循环删掉）；\n- 连接断开路径统一成 sockets_[follower].Reset()，不再出现 CloseSocket(x); x = 0; 的手工配对。\n\n结果：Linux 12/12 + demo PASS，Windows 2/2 + demo PASS。

---

## 第二轮：协议 v2 / 背压 / 真正的落盘（2026-11-12 下午）

按 `面试资料/01_紧急_P0_面试前必看/11_实习生面试/21_测试工具与实测报告.md` §6 的 10 条清单执行，落地 8 条：

| # | 改进 | 落点 | 验证 |
|---|---|---|---|
| 1 | 线格式显式序列化（小端逐字段） | `tcp_transport.cpp` 的 `ByteWriter/ByteReader` | `replication_protocol_test` 10 个用例 |
| 2 | magic + version + 长度上限 | 帧头 12 字节；帧 8 MiB / 条目 4096 / payload 1 MiB | `OversizeFrameRejectedWithoutAllocating`、`HugeEntryCountRejected` |
| 3 | `Stop()` 幂等 | `stop_latch_ + stopped_` | `StopIsIdempotent`、TSan 0 竞争 |
| 4 | 连接上限 + 背压 | `SetMaxConnections`，超限回 `kBusy` 再关 | `BackpressureRejectsBeyondConnectionCap` |
| 6 | WAL 真正落盘 | 新增 `wal_file.{h,cpp}`：24B 头 + CRC32 + fsync；`ReplicatedWal::SetWalFile/RestoreFrom` | `wal_file_test` 4 + `WalCrashTest` 2（真 `kill -9`） |
| 7 | 畸形输入测试（fuzz 替代） | 裸 socket 手拼错 magic / 超长 / 假条目数 | 协议测试前 4 个 |
| 8 | 可观测性 | `ReplicaStats`（term/commit/连接/请求/拒绝/uptime）+ 状态帧 | `StatusFrameRoundTrip` |
| 9 | 异常路径测试 | follower 侧 XLen / XTerm / 过期任期 / commit 推进 | 协议测试 4 个 |
| 10 | CI 一键化 | `scripts/linux/ci.sh`（`--quick` 约 1 分钟） | 全量 8 个阶段 PASS |

顺带修复：`clock_replacer.cpp` 初始化列表顺序（Debug 下 `-Werror=reorder` 编译失败）。

**结果**：29 个用例（9 复制 + 3 健壮性 + 1 并发 + 10 协议 + 6 落盘/崩溃）在 ASan/TSan/UBSan 下全绿，Valgrind 0 error，行覆盖 89.2% / 分支 56.0%，demo 三进程 PASS（Linux + Windows）。

## 第三轮：P0 持久化（2026-11-12 下午）

按 `docs/落地改造建议.md` 的 P0 清单，先做两条"不补就不能声称不丢数据"的：

| # | 改进 | 落点 | 验证 |
|---|---|---|---|
| P0-1 | follower **先 fsync 再回 ACK** | `ReplicaServer::Apply` → `PersistLogLocked`；冲突截断时同步 `WalFile::RewindTo` | `durability_test` 3 个：ACK 后文件可读、冲突截断同步、`kill -9` 后日志还在 |
| P0-2 | Raft **hard state**（term + votedFor）先落盘再投票 | 新增 `hard_state.{h,cpp}`（20B + CRC + tmp→fsync→rename→dir fsync）；`ReplicaServer::Vote` 走持久化 | `durability_test` 3 个：投票后重启不改投、任期抬升落盘、`kill -9` 后投票记录还在 |

配套：新增 `RequestVote` RPC（客户端 `TcpTransport::RequestVote`）；`replicationd` 支持 `--wal` / `--hard-state`。

结果：**35 个用例**（新增 6 个持久化用例）全过，TSan 0 竞争。

### P0-3：组提交（2026-11-12）

- 新增 `WalWriter`：专用 IO 线程 + 0.5 ms 合并窗口，把一波记录合并成一次 write + 一次 fsync；`WalFile::AppendBatch` / `FsyncCount` 打底。
- follower：`Apply` 的 fsync 移到 `latch_` 之外，落盘成功才回 ACK；leader：`FlushCommitted()` 在锁外批量刷已提交前缀。
- 实测：8 线程 × 25 次 append → **25 次 fsync**（逐条写是 200 次），用例 `WalFileTest.GroupCommitBatchesFsyncs`。
- 全量：**36 个用例**全过，TSan 0 竞争，CI 8 个阶段 PASS。

### P0-4 / P0-5 / P0-6（2026-11-12 傍晚）

| # | 改进 | 落点 | 验证 |
|---|---|---|---|
| P0-4 | 心跳 / 随机选举超时 / PreVote / CheckQuorum + RPC 选举 | `ReplicatedWal` 的 ticker（10ms 粒度、50ms 心跳、300–600ms 随机超时）、`ElectLeaderOverRpc`、`SocketTimeoutScope` 200ms 投票超时 | `election_test` 4 个 |
| P0-5 | 快照传输（部分） | `CreateSnapshot` / `SendSnapshotTo` / `InstallSnapshot` RPC；follower 整份重写 WAL（`WalWriter::ResetAndAppend`） | `snapshot_test` 1 个（追平 + 增量 + 重启） |
| P0-6 | 客户端去重 | `AppendWithSeq(client_id, seq, ...)` + 内存去重表 | `idempotency_test` 4 个 |

补充（同日稍晚）：

- **follower 侧日志压缩**：新增 `LogStore`（base index + base term），`InstallSnapshot` 只保留快照点，
  内存里不再保留前缀；`snapshot_test` 断言 `InMemoryLogSize()==0`。
- **分区/故障注入**：`partition_test` 3 个（少数派不提交、崩溃 + WAL 重启追平、反复掉线不丢已提交）。
- **磁盘故障路径**：`wal_file_test` 增加"目录不是文件""关闭后 append"两个失败用例。

### P0-5 收尾：leader 端日志压缩（2026-11-12 晚）

- 新增 `SnapshotFile`（magic/version/CRC + tmp→fsync→rename→fsync 目录）。
- `ReplicaState` 改用 `LogStore`；`CompactCommitted()` 先写快照文件再丢内存前缀；`CreateSnapshot()` 拼接文件前缀 + 内存尾部。
- `ReplicateRoundTcp` 对 `next_index <= base_index` 的 follower 自动改走 `InstallSnapshot`。
- `compaction_test` 3 个：leader 压缩后内存归零、压缩后仍能恢复新副本、落后 follower 自动追平。

收尾（同日）：**WAL 截断 + “快照 + 尾部”恢复**

- `CompactCommitted()` 写完快照后把 WAL 重写成尾部（`WalWriter::ResetAndAppend`）。
- 新增 `ReplicatedWal::RecoverFromStorage()`：快照 1..S + WAL S+1.. → 内存只装尾部。
- follower：`InstallSnapshot` 写 `SnapshotFile` 并清空 WAL；`RecoverFromWal` = 快照 + 尾部。
- `compaction_test` 增加重启用例：压缩 80 条 + 尾部 1 条 → 重启后 LogSize 81、base 80、内存 1 条、WAL 1 条。

### 对称 per-process Raft（2026-11-12 深夜）

- `ReplicaServer` 增加完整节点能力：role/leader、peers、选举定时器、心跳、复制、commit、`Propose`。
- `replicationd --peers id:port,...`：每个进程自己选举，不再有"leader 进程 + 被动 follower"。
- 新增 `Propose` RPC（10/11）：客户端找 leader 提交，follower 回 leader 提示。
- 新增 `raft-cluster-demo`（POSIX）：3 进程选主 → 70 条 → kill 一个 → 重启追平 → PASS。
- `symmetric_raft_test`（POSIX）：三节点对称选举 + 故障切换 + 重启追平。

踩坑：Windows 上 `std::random_device` 可能退化成常量，两个节点拿到同一个选举超时 → 持续分裂投票；
已按节点 id 给超时区间加偏移；Windows 上该测试暂时跳过（旧路径仍可用）。

### P1：指标与健康检查（2026-11-12）

- 新增 `MetricsRegistry`（counter/gauge/histogram + Prometheus 渲染）、`HttpServer`（独立端口）、`ReplicaConfig`（key=value）。
- `ReplicaServer` 埋点 raft/tcp/wal 三类指标；`replicationd --config --metrics-port`；`/healthz`、`/readyz` 可直接接 K8s 探针。
- `metrics_test`：配置解析 + `/metrics` 端到端 + 计数器增长。

已知限制：两套实现并存（`ReplicatedWal` 模拟 vs `ReplicaServer` 对称节点）；快照文件单槽；没有真正的状态机快照；去重表重启丢失。

**仍未做**：
- #5 复制流水线化（per-follower 滑动窗口）——结构性改动，当前靠异步 1ms 组提交缓解；
- #7 真正的 libFuzzer——本机无 clang；
- leader 侧分区/降级测试；
- `replicationd` follower 进程级持久化（当前 follower 日志在内存，重启靠 leader 重发）。
