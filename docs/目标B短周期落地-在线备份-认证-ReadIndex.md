> **2026-11-25 资料校验**：本文是历史版本/旧口径。当前复制层 CI 为 **143 用例、79.0% 行 / 93.0% 函数、TSan 0 races**；SQL 复制为 **28 个单测**。旧文中的 124 用例 / 83.5% / 81.8% / 951 ms 等数字只用于对比，不要当最新答案；当前口径以 `docs/整合/03_分布式与Raft.md` 和 `docs/整合/04_面试与论文.md` 为准。

# 目标 B 短周期落地：在线快照备份 + 安全最小集 + 严格 ReadIndex

> 完成时间：2026-11-23。范围：目标 B 里**能在 1–3 天交付**的三项：
> ① 在线快照备份 MVP；② 共享密钥认证 + 指标回环 + 故障 RPC 默认关闭；③ 严格 ReadIndex + leader no-op + 可选 lease。
> 明确**没有做**：mTLS、成员变更、PITR/连续 WAL 归档；lease 已实现但默认关闭，依赖有界时钟漂移。
>
> 对应目标 A 的收尾文档见 [`方案A-整洁度与可观测性实施计划.md`](方案A-整洁度与可观测性实施计划.md)。

---

## 1. 结论表

| 能力 | 状态 | 关键改动 | 验证 |
|---|---|---|---|
| 在线快照备份/恢复 | ✅ MVP | `kTakeSnapshot` RPC + `raftctl --snapshot` + `backup_snapshot.sh` / `restore_snapshot.sh` | `verify_backup.sh`：3 节点写 10 条 → 备份 → 覆盖写 → 恢复单节点查 `k0=v0` |
| 共享密钥 RPC 认证 | ✅ 最小集 | `--auth-token` + `kAuth` 握手（常量时间比较） | `auth_test`：正确 token 通过，缺失/错误 token 被拒 |
| 指标面收紧 | ✅ | `--metrics-bind` 默认 `127.0.0.1`（原来 `INADDR_ANY`） | `metrics_test` 走本机；容器需显式 `0.0.0.0` |
| 故障注入 RPC 收紧 | ✅ | `--allow-fault-rpc` 默认关闭 | `fault_rpc_test` 断言默认拒绝、显式打开可用 |
| 严格 ReadIndex | ✅ no-op + 读时刻心跳 | `Query` 先等当前任期 no-op 提交，再向多数派发一轮空 AppendEntries 确认 leadership | `MultiNodeTest.LeaderNoopCommitsBeforeRead`、`ReadIndexRejects...` |
| leader lease（可选快路径） | ✅ 默认关闭 | `--lease-read`、`ReplicateOnce` 续约、`Query` 快路径/回退 | `MultiNodeTest.LeaseReadFastPathAndPartitionFallback` |

## 2. 在线快照备份 MVP

### 2.1 使用方式

```bash
# 1) 让 leader 立刻打一代快照，并在本地做一致性备份
bash scripts/linux/backup_snapshot.sh \
  --build-dir build-linux \
  --ports 23001,23002,23003 \
  --snapshot-dir artifacts/showcase/data/node1/snap \
  --backup-dir artifacts/backup/node1

# 2) 恢复到目标节点的 snapshot 目录
bash scripts/linux/restore_snapshot.sh \
  --backup-dir artifacts/backup/node1 \
  --snapshot-dir artifacts/restore/node1/snap

# 3) 端到端验证（自动起 3 节点、备份、恢复、查询）
bash scripts/linux/verify_backup.sh
```

### 2.2 流程

```text
raftctl --snapshot
  → TcpTransport::TakeSnapshot
  → ReplicaServer::ServeConnection dispatch（kTakeSnapshot）
  → ReplicaServer::TakeSnapshot()
      → StateMachine::Serialize
      → SnapshotStore::Save（snap-<index>/.tmp → fsync → rename → 父目录 fsync）
  → 返回 index/bytes

backup_snapshot.sh
  → 等 snap-<index>/MANIFEST
  → 复制不可变世代到备份目录
  → 用 Python 校验 state_bytes/state_crc
  → 写 backup.meta（index/bytes/时间/边界说明）

restore_snapshot.sh
  → 校验 backup.meta + snap-<index>
  → 复制到目标 snapshot 目录
  → 目标节点从快照 base 启动
```

### 2.3 边界（必须诚实）

- **RPO = 触发快照时刻**；备份后继续写的记录不在备份里（验证脚本专门覆盖了这一点）；
- 只做本地/共享目录复制，不做 S3/异地/连续 WAL 归档；
- 没有 PITR：不能恢复到任意时间点；
- 恢复的新节点 WAL 目录为空，从快照 base 开始；如果要加入原集群，需要按复制/快照安装流程追平；
- `TakeSnapshot` 是管理 RPC，会阻塞该连接所在的 worker 一段时间（快照序列化+落盘），不是高频接口。

## 3. 安全最小集

### 3.1 新参数

| 参数 | 默认 | 作用 |
|---|---|---|
| `--auth-token <s>` | 空（关闭） | 所有 peer 共享；连接建立时先发 `kAuth` 帧，服务端常量时间比较 |
| `--metrics-bind <addr>` | `127.0.0.1` | `/metrics` 绑定地址；容器/远端抓取显式 `0.0.0.0` |
| `--allow-fault-rpc` | `false` | 是否允许远程 `SetPeerFaults`（演示/测试用） |

示例：

```bash
replicationd --id 0 --port 7000 --peers 0:127.0.0.1:7000,1:... \
  --auth-token 'change-me' --metrics-bind 127.0.0.1 --allow-fault-rpc=false
```

`raftctl` 需要带同一 token：

```bash
raftctl --port 7000 --port 7001 --port 7002 --auth-token 'change-me' --status
```

### 3.2 行为

- 认证开启后，新连接第一帧必须是 `kAuth`；错误/缺失 token 直接关闭连接；
- 认证关闭（默认）时保持旧协议，测试/本地演示无需改；
- 故障注入 RPC 默认拒绝，showcase 启动 `replicationd` 时显式带 `--allow-fault-rpc`；
- metrics 默认只绑回环，避免误把 `/metrics` 暴露到 `0.0.0.0`。

### 3.3 边界（这不是 mTLS）

- Token 在 TCP 明文里传输，**没有加密/身份证书/轮换**；
- 只防“误连/随手调用”，不防能抓包/MITM 的攻击者；
- 不能替代 mTLS；生产环境要么上 TLS 网关/mTLS，要么至少放在可信内网并轮换 token；
- token 通过命令行传递会出现在进程列表/历史里，生产应改成配置文件/环境注入（当前未做）。

## 4. 严格 ReadIndex（lease 可选）

### 4.1 旧实现的问题

旧 `Query` 用“最近 `2×election_timeout` 内有 ACK 的 peer 数 ≥ quorum”判断自己仍是 leader。
分区后的旧 leader 在 `last_ack_` 未过期时仍可能返回旧值——这是真实的线性一致缺口。

### 4.2 新流程

```text
Query(leader)
  1. 持锁取 term / read_index=commit_index / last_index / last_term
  2. 释放锁，向每个 peer 发送空 AppendEntries（当前 term、prev=last_index）
  3. 统计 term 相同的回复；达到 quorum 才算“读时刻仍是 leader”
     - 任何 reply.term > term：立即退位并让读失败
     - 收不到 quorum：读失败（fail closed）
  4. 重新确认 role/term 未变；取最新 commit_index
  5. 等 last_applied >= read_index
  6. 持状态机锁读 key
```

### 4.3 代价与边界

- **每个读多一轮心跳 RPC**（N=3/5 下延时可接受；高读吞吐场景可开 lease 或做 ReadIndex batching）；
- lease 是可选快路径（默认关闭），依赖有界时钟漂移；不开 lease 时仍依赖“读时刻多数派确认”；
- follower 读仍然不支持（只有 leader 回答）；
- 读请求在分区/旧 leader 上会失败而不是返回旧值——这是有意的 fail-closed 行为。

## 4.5 leader no-op 与 lease 快路径（默认关闭）

### 4.5.1 为什么先补 no-op

新 leader 当选后，`commit_index_` 可能还停在快照 base/旧任期位置：上一任期已经提交的条目不一定
立刻体现在新 leader 的 commit 点上。如果此时用 lease/ReadIndex 直接读这个点，理论上有返回旧值的缺口。

实现（`ReplicaServer::StartElection`）：

- 当选后 append 一条当前任期的空 payload `WalEntry`（leader no-op），持久化并复制；
- `AdvanceCommitLocked` 在 `commit_index_ > base && TermAt(commit)==current_term_` 时置
  `current_term_committed_ = true`；
- `Query` 在 `current_term_committed_ == false` 时直接失败，不返回成功；
- `ReplicateOnce` 推进 commit 后调用 `ApplyCommitted()`，保证 no-op 被 apply，ReadIndex 的
  `last_applied >= read_index` 不会等超时。

### 4.5.2 lease 设计

- 默认 **关闭**：`--lease-read` 显式打开；
- 安全条件：`lease_duration + max_clock_drift + RTT_margin < election_timeout`，启动时校验，
  默认 150 + 20 + 20 < 300；
- `ReplicateOnce` 每轮统计本轮同 term ACK 数；达到 quorum 且 term 未变：
  `lease_expiry = now + lease_duration`；
- `Query` 快路径：lease 有效 + 当前任期已提交 → 本地读 `commit_index`，不发 RPC；
- 回退路径：lease 过期/刚当选/被更高 term 打断 → 回退现有严格 ReadIndex 心跳轮次；
- 失效点：所有 `role_ = FOLLOWER` 的退位路径、CheckQuorum 失多数派、term 变化、`SetClusterPorts`。

### 4.5.3 指标与测试

指标：`raft_lease_valid`、`raft_lease_renewals_total`、`raft_lease_reads_total`、
`raft_readindex_fallbacks_total`。

测试：

- `MultiNodeTest.LeaderNoopCommitsBeforeRead`：leader 提交 no-op 后读成功；
- `MultiNodeTest.LeaseReadFastPathAndPartitionFallback`：lease 有效时走快路径（`LeaseReads` 增长）；
  隔离后 lease 失效，旧 leader 读必须失败；恢复后新 leader 读回已提交值；
- showcase `--lease-read` N=3 剧本通过（写入 40 条、快照、分区、kill leader、线性一致读）。

### 4.5.4 边界

- lease 依赖**有界时钟漂移**假设；没有 NTP/不能接受该假设时保持默认关闭，走严格 ReadIndex；
- 不做 lease 的读吞吐优化（batching/lease 分级）；
- follower 读仍不支持；
- no-op 会让日志下标 +1，测试里对“精确 log 数”的断言已改成 `>=` 或允许 no-op 占位。

## 5. 协议兼容性

| 项 | 变化 |
|---|---|
| 帧格式 | 不变（magic/version/长度布局不变） |
| 新增消息类型 | `kAuth=18`、`kTakeSnapshot=19`、`kTakeSnapshotReply=20` |
| 旧客户端 → 新 server | 认证关闭时完全兼容；核心 RPC 不变 |
| 新客户端 → 旧 server | `--snapshot` 会得到未知类型/连接关闭；核心 RPC 不受影响 |
| 认证开启 | 两侧必须都带 token；旧客户端无法连接（符合预期） |

> 没有改磁盘格式：备份/恢复直接复用 v2 `SnapshotStore` 的世代目录。

## 6. 测试与 CI

| 测试 | 内容 |
|---|---|
| `auth_test` | 正确 token 可写；缺失/错误 token 被拒 |
| `fault_rpc_test` | 默认拒绝故障 RPC；显式打开后可注入/恢复 |
| `multi_node_test.ReadIndexRejectsStaleLeaderAfterPartition` | 隔离 leader 后 Query 必须失败；恢复后读回已提交值 |
| `verify_backup.sh` | 3 节点写入→备份→覆盖写→恢复单节点→`k0=v0` 校验 |
| CI | 新增 `online backup` 阶段；`auth_test` 进 TARGETS |

本地实测（`verify_backup.sh`）：

```text
[backup] snapshot index=10 bytes=124
backup: MANIFEST 校验通过 index=10 term=2 bytes=124
[verify] 恢复节点 query k0 -> query key=k0 found=1 value=v0
[verify] ALL PASS：在线快照备份 + 恢复闭环
```

## 6.5 当前实测结果（2026-11-23 全量 CI）

- 全量 CI **PASS**：build / unit（143）/ layer / docs（30 个文档）/ format / online backup / p4 / p5 soak / stress×10 / ASan / TSan（0 races）/ UBSan / Valgrind / coverage；
- 覆盖率：lines **81.8%（3768/4606）**、functions **94.7%（305/322）**（新增备份/认证/ReadIndex 代码摊薄比例，覆盖行数比改造前 +368）；
- 演示剧本 N=3：ACK 40/40（445 ms）、自动快照+GC、线性一致 23 ops、两轮分区恢复、kill leader 555 ms、追平 201.6 ms、SIGTERM graceful；
- /metrics 实测只监听 127.0.0.1:<port>（ss -ltn），不再绑  .0.0.0。

## 7. 仍属目标 B 长周期（未做）

- mTLS/证书轮换、认证 token 的配置文件注入；
- 成员变更（joint consensus）；
- PITR / WAL 连续归档 / 异地备份；
- ~~leader lease~~：已实现可选快路径（默认关闭）；剩余是 lease batching/分级。
- 24h soak、ENOSPC/EIO 全错误分支。

## 8. 面试/文档口径更新

- **ReadIndex**：从“近似”改成“读时刻多数派心跳确认的严格 ReadIndex（无 lease）”；分区旧 leader 读失败是设计行为；
- **安全**：从“完全无认证”改成“共享密钥 token + metrics 回环 + 故障 RPC 默认关闭”；但要说清**不是 mTLS、流量仍明文**；
- **备份**：从“停进程 copy”改成“在线快照备份 MVP（RPO=触发时刻）”，明确不是 PITR；
- 旧的 `124 用例 / 83.5%` 数字不要再用，以当前测试/CI 为准。
