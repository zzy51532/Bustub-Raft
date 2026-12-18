> **2026-11-25 资料校验**：本文是历史版本/旧口径。当前复制层 CI 为 **143 用例、79.0% 行 / 93.0% 函数、TSan 0 races**；SQL 复制为 **28 个单测**。旧文中的 124 用例 / 83.5% / 81.8% / 951 ms 等数字只用于对比，不要当最新答案；当前口径以 `docs/整合/03_分布式与Raft.md` 和 `docs/整合/04_面试与论文.md` 为准；网络混沌与线性一致性专项进展见 [混沌测试与线性一致性](混沌测试与线性一致性.md)、[chaos-v3-contract.md](chaos-v3-contract.md)（2026-12-17）。

# 产品化设计：状态机快照 / WAL 分段回收 / 指标与部署


> **2026-11-23 更新**：目标 B 短周期项已落地（在线快照备份 MVP、共享密钥 token、metrics 默认回环、
> 故障 RPC 默认关闭、严格 ReadIndex 无 lease）。本文中“简化 ReadIndex / 无认证 / 停进程备份”等
> 描述是历史版本；最新口径见 [`目标B短周期落地-在线备份-认证-ReadIndex.md`](目标B短周期落地-在线备份-认证-ReadIndex.md)。
> 面向当前代码（`src/replication/` + `tools/replicationd`）的落地设计，不是泛泛而谈。
> 三块按"依赖顺序"排：**快照 → 分段 WAL → 指标与部署**（先有状态机快照，WAL 才知道哪些段可以删；有了指标和部署，前两者才敢上线）。

---

## 0. 现状与差距（先对齐）

| 能力 | 现在是什么 | 产品化缺什么 |
|---|---|---|
| 快照 | `SnapshotFile` 保存的是**日志前缀**（1..last_index 的 `WalEntry`） | 快照应保存**状态机状态**（页表/索引/元数据）；否则快照体积 = 日志体积，压缩没有意义 |
| WAL | 单个文件，压缩时 `WalWriter::ResetAndAppend` **整体重写** | 分段 + manifest + 后台回收；重写是 O(日志) 且会阻塞写入 |
| 指标 | `ReplicaStats` 只有 log/commit/term/连接/请求/拒绝/uptime，通过状态 RPC 返回 | 没有 `/metrics`、没有直方图、没有 per-peer lag、没有告警 |
| 部署 | 手工 `replicationd --id --port --peers --wal ...` | 没有配置文件、systemd/容器、优雅停机、TLS、滚动升级 |

---

## 1. 状态机快照

### 1.1 核心原则

1. **快照 = 应用状态，不是日志**：`last_included_index/term` 只是"这个状态对应到哪条日志"。
2. **只在已提交且已应用的边界上打快照**：`last_applied == last_included_index`，否则恢复会重复/漏应用。
3. **原子替换**：写临时目录 → fsync 文件 → fsync 目录 → rename，旧快照在新快照可用前不能删。
4. **快照必须可校验**：manifest 里带版本、index/term、每个文件的 CRC32、总字节数。

### 1.2 接口

```cpp
// src/include/replication/state_machine.h
namespace bustub::replication {

class SnapshotWriter {          // 只写、顺序写；底层是 tmp 目录里的文件
 public:
  virtual ~SnapshotWriter() = default;
  virtual void Write(const void *data, std::size_t size) = 0;
  virtual auto Offset() const -> std::uint64_t = 0;
};

class SnapshotReader {
 public:
  virtual ~SnapshotReader() = default;
  virtual auto Read(void *data, std::size_t size) -> bool = 0;  // false = 读完了/坏了
};

class StateMachine {
 public:
  virtual ~StateMachine() = default;

  /** 按 index 严格顺序应用一条已提交日志（payload 是应用自己的序列化格式）。 */
  virtual void Apply(int index, int term, const std::string &payload) = 0;

  /** 把 [0, last_applied] 的状态写进 writer；调用期间不能有并发 Apply。 */
  virtual void TakeSnapshot(SnapshotWriter *writer) = 0;

  /** 从 reader 恢复状态；成功后 last_applied = manifest 里的 index。 */
  virtual auto Restore(SnapshotReader *reader) -> bool = 0;

  virtual auto LastApplied() const -> int = 0;
};

}  // namespace bustub::replication
```

BusTub 侧的实现（`BustubStateMachine`）：

- `Apply`：把 payload 反序列化成 WAL record，调 `LogManager`/执行器把改动应用到 `BufferPoolManager` 的页；
- `TakeSnapshot`：**stop-the-world**——暂停 apply（持有 `apply_mutex`）→ `buffer_pool->FlushAllPages()` → 把数据文件、catalog、索引文件按固定顺序写进快照目录 → 记录 `last_applied/last_term`；
- `Restore`：清空 buffer pool → 按 manifest 顺序读回文件 → 重建 catalog/索引 → `last_applied = manifest.index`。

> 第一版用 stop-the-world 是刻意的：BusTub 的页没有 MVCC/COW，想要"不暂停的模糊快照"就得给页做版本链，成本远高于收益。暂停时间用"页数 × 写盘速度"估算，10 万页 ≈ 几百毫秒，可以接受；后续再优化成 fork/COW。

### 1.3 快照目录格式

```
data/snapshots/
  snapshot-000123/                 # last_included_index = 123
    MANIFEST                       # 文本/JSON：version, last_index, last_term, files[{name,size,crc32}]
    pages.bin                      # 数据页（或每页一个文件）
    catalog.bin
    indexes.bin
  snapshot-000123.tmp/             # 写一半的（启动时清理）
  CURRENT                          # 内容：snapshot-000123（原子 rename 更新）
```

写入流程：

1. 在 `snapshot-<S>.tmp/` 里按固定顺序写文件，每个文件 `fflush + fsync`；
2. 写 `MANIFEST`（含所有文件 CRC），`fsync`；
3. `fsync` 目录，`rename("snapshot-<S>.tmp", "snapshot-<S>")`；
4. 原子更新 `CURRENT`（tmp + rename + fsync 目录）；
5. 删除 `snapshot-<S_old>`（保留最近 1–2 个做回滚）。

### 1.4 触发策略

```text
每 apply 一条，检查：
  entries_since_snapshot >= snapshot_entry_threshold   (默认 100_000)
  或 wal_bytes_since_snapshot >= snapshot_bytes_threshold (默认 512 MB)
  或 now - last_snapshot_time >= snapshot_interval        (默认 10 min)
满足任一 → 后台线程发起快照
```

快照线程与 apply 线程用同一个 `apply_mutex` 互斥；快照期间 Raft 的 `InstallSnapshot` 可以先读**旧**快照（旧快照仍然完整）。

### 1.5 InstallSnapshot 分块传输

协议（在现有 `SnapshotRequest` 上加字段，或新增类型）：

```text
BeginSnapshot{last_index, last_term, total_bytes, crc32}
SnapshotChunk{offset, data[≤1MiB]}
EndSnapshot{offset, crc32}
```

follower 侧：

1. 写 `snapshot-<S>.tmp/`，按 offset 顺序落盘（乱序/重复要拒绝）；
2. `EndSnapshot` 校验总 CRC + 每个文件 CRC；
3. `rename` + 更新 `CURRENT`；
4. `Restore()` 到状态机，`last_applied = S`；
5. 重置 `LogStore` 到 base=S，删掉 ≤S 的 WAL 段（见第 2 节）。

### 1.6 失败模式与验收

| 故障点 | 期望行为 |
|---|---|
| 写快照中途 `kill -9` | `CURRENT` 仍指向旧快照；启动清理 `.tmp/`；日志继续可用 |
| `rename` 后、更新 `CURRENT` 前掉电 | 旧快照仍有效（新目录成为孤儿，启动时清理） |
| 快照 CRC 坏 | 拒绝加载，回退到上一个快照 + 更早的 WAL 段；报警 |
| 安装快照中途断连 | follower 丢弃 tmp 目录，重试从头开始（或从 offset 续传） |

验收：

- `kill -9` 在快照的 5 个阶段各注入 20 次，启动后状态必须等于"快照 + 尾部重放"；
- 快照后新副本安装耗时 < 重放日志耗时的 1/5；
- 快照体积 ≈ 数据文件大小，而不是日志大小。

---

## 2. WAL 分段回收

### 2.1 现状的问题

`WalFile` 是单文件，`CompactCommitted()` 调 `ResetAndAppend` 把"快照之后的尾部"整体重写：

- 重写是 O(尾部字节数)，且期间 appends 被挡住；
- 无法做"保留最近 N 段"的保留策略；
- 单文件损坏 = 全量日志损坏（虽然有 CRC 截断，但恢复窗口大）。

### 2.2 目录与格式

```
data/wal/
  wal-000001.log        # 记录 index 1..100000
  wal-100001.log        # 记录 100001..200000
  wal-200001.log        # 活动段（正在追加）
  CURRENT               # {version, segments:[{start_index, file}], snapshot_index, snapshot_term}
```

段文件格式（v2，在现有 24B 头的基础上加 index）：

```text
文件头: magic 'WAL2' | version u8 | reserved 3B | start_index i32 | base_term i32 | crc32
记录:   index i32 | term i32 | lsn i64 | len u32 | payload | crc32
文件尾: count u32 | crc32（可选，用于快速校验整段）
```

保留 `index` 的价值：段丢失/错位时能立刻发现，而不是"条目整体前移"这种静默错误。

### 2.3 写入路径

- `WalWriter` 只写**活动段**；`AppendBatch` 在活动段里顺序写；
- 活动段达到 `segment_bytes`（默认 64 MB）或 `segment_entries`（默认 100k）→ `fflush + fsync` → 关闭 → 打开 `wal-<next>.log` → 原子更新 `CURRENT`（tmp+rename+fsync 目录）；
- 切换段时**不阻塞读**：旧段只读，GC 只删"整段都 ≤ snapshot_index"的文件。

### 2.4 回收

```text
snapshot_index = S（已成功落盘的快照）
for segment in segments:
    if segment.last_index <= S and segment.index < active_segment:
        unlink(segment.file)
        从 CURRENT 里移除
保留：最新 1 段（即使 ≤ S）作为"回滚/排障"缓冲，可配置 --wal-retention=1
```

回收是纯 `unlink` + 改 `CURRENT`，O(段数)，不重写数据。

### 2.5 恢复

```text
1. 读 CURRENT（坏 → 扫描目录，取最大可用组合）
2. 读快照 MANIFEST → last_included_index/term，Restore 状态机
3. 从 CURRENT 里 start_index > snapshot_index 的第一段开始重放
4. 每段校验文件头/记录 CRC；最后一段允许"半条记录"，截断到最后一个完整记录
5. 重放结束 → last_applied = 最后一条的 index
```

### 2.6 迁移

- 旧格式单文件 `wal-*.log`（v1）在启动时检测到没有 `CURRENT`：读旧文件 → 重新按 v2 分段写一遍 → 写 `CURRENT` → 删除旧文件；
- 或者用一次性工具 `replicationctl migrate-wal --data-dir ...`。

### 2.7 验收

- 连续写 100 万条，`data/wal` 总大小 ≤ `segment_bytes × (保留段数 + 1)`；
- 在"切换段"的 4 个点各 `kill -9` 20 次，恢复后已提交条目一条不少；
- GC 期间 append p99 不上升（只 unlink，不重写）；
- 删掉的段不会让 follower 无法追平（落后太多走 InstallSnapshot）。

---

## 3. 指标与部署

### 3.1 指标清单（Prometheus 命名）

```text
# 角色/任期
raft_term{node}
raft_role{node}                          # 0 follower / 1 candidate / 2 leader
raft_leader_id{node}
raft_elections_total{node}
raft_leader_changes_total{node}

# 日志/提交
raft_log_last_index{node}
raft_commit_index{node}
raft_last_applied{node}
raft_snapshot_index{node}
raft_appends_total{node}
raft_append_rejects_total{node,reason}

# 延迟（直方图）
raft_propose_latency_seconds{node}       # bucket 1ms..2s
raft_commit_latency_seconds{node}
raft_replication_round_seconds{node}
raft_install_snapshot_seconds{node}

# per-peer
raft_peer_match_index{node,peer}
raft_peer_next_index{node,peer}
raft_peer_last_ack_seconds{node,peer}

# 存储
wal_bytes{node}
wal_segments{node}
wal_fsync_total{node}
wal_fsync_latency_seconds{node}
snapshot_bytes{node}
snapshot_duration_seconds{node}

# 传输
tcp_connections{node}
tcp_requests_total{node,type}
tcp_rejected_total{node}
tcp_rpc_errors_total{node,type}
```

实现方式：一个 `MetricsRegistry`（counter/gauge/histogram + 标签），`ReplicaServer`/`WalWriter` 在关键路径埋点；**不要**在热路径做字符串拼接，用预注册的 handle。

### 3.2 暴露

- 独立 HTTP 端口（默认 `:9100`），实现最小 HTTP/1.1：
  - `GET /metrics` → Prometheus 文本格式；
  - `GET /healthz` → 200（进程活着）+ 最近一次心跳时间；
  - `GET /readyz` → 200 仅当"有 leader 且 `last_applied >= commit_index`"，否则 503。
- 不要复用 Raft 的 TCP 端口（避免客户端流量和监控互相影响）。
- 日志：JSON 行，字段 `ts, level, node, term, event, ...`；`propose` 带 `req_id` 贯穿。

### 3.3 配置

```jsonc
// /etc/replicationd/config.json
{
  "node_id": 0,
  "listen": "0.0.0.0:7000",
  "peers": [{"id": 0, "addr": "10.0.0.1:7000"}, ...],
  "data_dir": "/var/lib/replicationd",
  "wal":    {"segment_bytes": 67108864, "retention_segments": 1},
  "snapshot": {"entry_threshold": 100000, "bytes_threshold": 536870912, "interval_sec": 600},
  "raft":   {"heartbeat_ms": 50, "election_timeout_ms": 300},
  "metrics": {"listen": "0.0.0.0:9100"},
  "tls":    {"ca": "...", "cert": "...", "key": "..."}
}
```

启动时校验：端口、目录可写、磁盘剩余空间 ≥ 2×segment_bytes、peers 不含自己/包含自己、id 唯一。

### 3.4 进程与编排

systemd：

```ini
[Unit]
Description=replicationd (Raft WAL replica)
After=network-online.target
Wants=network-online.target

[Service]
ExecStart=/usr/local/bin/replicationd --config /etc/replicationd/config.json
Restart=always
RestartSec=2
LimitNOFILE=65536
# SIGTERM → StopRaft → flush → exit 0
TimeoutStopSec=30
User=replication
ReadWritePaths=/var/lib/replicationd

[Install]
WantedBy=multi-user.target
```

Kubernetes（StatefulSet）：

- headless Service `replication`，Pod 名 `replication-0..2`，DNS 作为 peer 地址；
- 每 Pod 一个 PVC 挂到 `/var/lib/replicationd`；
- `readinessProbe: GET /readyz`，`livenessProbe: GET /healthz`；
- `podAntiAffinity` 打散到不同节点；`PodDisruptionBudget minAvailable: 2`；
- 滚动升级：先升级 follower，再 `kubectl delete pod replication-0`（leader），靠选举切换；协议版本兼容由帧头 version 保证。

### 3.5 优雅停机

`SIGTERM` → 停止接受 `Propose`（返回 not leader）→ `StopRaft()`（不再选举/心跳）→ flush 所有待写批次 → `fsync` → `close` → `exit 0`。验收：`kill -TERM` 期间已 ACK 的 propose 在重启后不丢。

### 3.6 备份/恢复

- 备份单元 = 一个完整快照目录 + `CURRENT`；`replicationctl snapshot --node 0 --out /backup/snap-123.tar.zst`；
- 恢复 = 把快照目录放回 `data/snapshots/`、`CURRENT` 指向它、WAL 目录清空（或保留快照之后的段）；
- 定期做"从快照恢复一个空节点"的演练（季度）。

### 3.7 验收

- `/metrics` 能被 Prometheus 抓到，`raft_role`/`raft_commit_index` 随集群变化；
- 杀 leader 后 1s 内 `/readyz` 恢复 200；
- `kill -TERM` 不丢已 ACK 的写；
- 滚动重启 3 个 Pod，集群不可用时间 < 2s；
- 磁盘写满时进程进入"拒绝写 + 只读"模式并报警，而不是崩溃。

---

## 4. 优先级与排期（1 人估算）

| 阶段 | 内容 | 工期 | 先做它的理由 |
|---|---|---|---|
| P1 | 指标埋点 + `/metrics` + `/healthz` + 结构化日志 + 配置文件 | 1 周 | 成本最低，先让系统"可观测"，后面所有改动都能验证 |
| P2 | WAL 分段 + manifest + 后台回收 + 迁移 | 2 周 | 解决"重写阻塞"和"磁盘无界"，且不依赖状态机快照 |
| P3 | BusTub 状态机快照（stop-the-world）+ 分块 InstallSnapshot + 恢复 | 3 周 | 真正的压缩；P2 的回收依赖它给出 `snapshot_index` |
| P4 | systemd/K8s、优雅停机、滚动升级、备份演练 | 1–2 周 | 上线必需；此时协议/存储已稳定 |
| P5 | 故障注入（ENOSPC/EIO/时钟跳变）+ 24h soak | 持续 | 前面每一块都要靠它验收 |

> 依赖关系：P3 的 `snapshot_index` 是 P2 回收的输入；P1 的指标是 P2/P3 的验收工具。所以顺序是 **P1 → P2 骨架（先不分段回收）→ P3 → P2 收尾（打开回收）→ P4**。

---

## 5. 面试怎么讲（30 秒）

> "我们的快照现在存的是日志前缀，不是状态机——所以压缩只省内存不省语义，快照体积还等于日志。
> 产品化第一步是把 `StateMachine` 抽出来，快照写 `MANIFEST + 数据文件`，原子 rename，`InstallSnapshot` 分块传。
> 第二步把单文件 WAL 换成按 `start_index` 分段 + `CURRENT` manifest，回收只删整段、不重写，恢复走'快照 + 尾部'。
> 第三步是 `MetricsRegistry` + `/metrics`、`/healthz`、`/readyz`，再补 systemd/K8s 和优雅停机。这三块的验收标准我都写了：kill -9 注入、段边界崩溃、滚动升级不可用时间。"

**高频追问**

- **"快照时停写多久？"** → 取决于数据页数 × 写盘速度；10 万页几百毫秒；先 stop-the-world，后续用 COW/MVCC 做模糊快照。
- **"为什么快照要带 CRC 和文件清单？"** → 快照是多文件写入，必须能判断"这一代是否完整"；rename 只能保证目录原子出现，不能保证内容完整。
- **"WAL 段什么时候能删？"** → 整段 `last_index <= snapshot_index` 且不是活动段；保留 1 段做回滚缓冲；落后的 follower 改走 InstallSnapshot。
- **"GC 会不会影响写延迟？"** → 只 unlink + 改 manifest，不重写数据；活动段不受影响。
- **"为什么监控要独立端口？"** → 客户端流量和监控互相隔离；`/readyz` 不能和 Raft 共用端口，否则 leader 挂了连健康检查都进不来。

---

## 5.5 实施记录（P1 已完成）

- 新增 `MetricsRegistry`（counter/gauge/histogram + Prometheus 文本渲染）、`HttpServer`（独立端口 `/metrics` `/healthz` `/readyz`）、`ReplicaConfig`（key=value）。
- `ReplicaServer` 埋点：`raft_term/role/leader_id/log_last_index/commit_index`、`raft_appends_total/append_rejects_total/elections_total/leader_changes_total`、`raft_propose_latency_seconds`、`raft_peer_*`、`tcp_connections`、`wal_fsync_total`。
- `replicationd` 支持 `--config <path>` 与 `--metrics-port <p>`；实测 `curl /metrics` 返回上述指标。
- 测试：`metrics_test`（配置解析 + HTTP 端到端 + 计数器增长）。

## 5.6 实施记录（P2 已完成：分段 WAL + 整段回收）

### 做了什么

- 新增 `WalStorage` 抽象（`Append/AppendBatch/Recover/RewindTo/Reset/SizeBytes/RecordCount/FsyncCount/SetBaseIndex/TruncateBefore`），
  `WalWriter` 只依赖这个接口；`WalFile`（单文件）和 `WalLog`（分段）都实现它。
- 新增 `WalLog`：目录 = `<data-dir>/CURRENT` + `wal-<start_index>.log`（9 位零填充，`std::sort` 即时间序）。
  - 段头 20 B：`magic 'WLS1' | version | reserved | start_index | base_term | CRC32`；
  - 记录格式沿用 v1：`magic 'WALR' | version | reserved | term | lsn | len | payload | CRC32`（24 B 头），
    单文件/分段共用同一套编解码，迁移时不需要转换记录；
  - 下标是隐式的：段内第 j 条记录的下标 = `start_index + j`。因此"截断"和"回收"都不需要索引表。
- 懒切段：写**之前**判断当前段是否已满（默认 64 MiB 或 100 万条），满了先换段再写。
  这样不会留下"空的下一个段"，段数 = `ceil(条数 / 每段条数)`，运维看文件数就能对上账。
- 回收：`TruncateBefore(index)` 只 `unlink` 整段 + 改 `CURRENT`，**不重写数据**；
  活动段永远保留。回收同时把 `base_index` 推到 `index`（能被回收 = 已进快照）。
- 恢复：读 `CURRENT`（只信 `base_index`）→ 扫目录重建段列表（**以真实文件为准**）→
  最后一段允许截断"崩溃留下的半条记录" → 跳过 `index <= base_index` 的记录。
- 崩溃安全：`CURRENT` 用 tmp + fsync + `rename` + 目录 fsync；append **不**逐条刷 manifest
  （否则每条多一次 fsync），manifest 里的段列表恢复时会被磁盘扫描覆盖，所以不会骗人。
- 数据安全：**中间段** CRC 坏 → 拒绝启动（`corrupt segment ...`），绝不悄悄丢一段；
  只有最后一段允许截断。
- 一致性护栏：`snapshot_index < WAL 的 base_index` 时拒绝启动
  （`snapshot is older than the compacted wal`）——中段已经被删掉，装出来的状态一定是错的。

### 接进现有路径

| 路径 | 之前 | 现在 |
|---|---|---|
| follower 收 `InstallSnapshot` | `ResetAndAppend({})`，base 还是 0 | `ResetAtBase(last_index, {})`，新段从 `last_index+1` 开始 |
| leader `CompactCommitted()` | `ResetAndAppend(tail)` 整份重写 | `ResetAtBase(up_to, tail)`：旧段全删、只写尾部 |
| 显式回收 | 无 | `ReplicaServer::CompactWal(index)` → `WalWriter::TruncateStorage` → `WalLog::TruncateBefore`（与写串行，纯 unlink） |
| 启动恢复 | 单文件读全量 | `SetBaseIndex(snapshot_index)` 后只读尾部 |
| 部署 | `--wal <path>` | `--data-dir <dir> --segment-bytes <n>`；配置文件新增 `data_dir` / `wal_segment_bytes` |
| 指标 | `wal_fsync_total` | 新增 `raft_wal_base_index`、`raft_wal_compactions_total` |

`replication-demo --data-dir` 现在让 3 个 follower 进程真用分段 WAL：场景 B 杀掉 `replica-2`，
场景 C 用同一个目录重新拉起，它从自己的段恢复再追平——这是跨进程（不是进程内）的落盘验证。

`raft-cluster-demo`（对称 Raft：3 个进程都是完整节点）也改成每个节点一个 `--data-dir`：
kill node 1 → 重新拉起 → 它从自己的段恢复、追平到 71/71/71，PASS。

### 顺带修掉的真 bug

`ReplicatedWal::FlushCommitted()` 会被 Append 主路径和复制 worker 同时调用：
两者都在锁内算"已提交未落盘"区间、锁外写盘，于是**同一个区间被写两遍**。
表现是 `compaction_test.RestartKeepsCompactedLogAndTruncatedWal` 偶发失败（WAL 里剩 2 条而不是 1 条），
之前被归因为"Windows 抖动"。修法是加 `wal_flush_mutex_`，把
"算区间 → 写盘 → 推进 `persisted_index_`"整体串行；`CompactCommitted` 的 WAL 重写也拿同一把锁。

### 验收（本机实测）

- 单测 `wal_log_test` **13/13**（Linux GCC 15.2 / Windows MinGW 13.2 均通过）：
  轮转、重开、base 恢复、整段回收、回退后继续写、撕裂尾截断、中段损坏拒启、
  快照 base 跳过旧段、快照过旧拒启、服务端跨段重启、GC 指标、`Reset` 落在 `base+1`。
- 多进程 demo（3 follower × 70 条，中途 kill/restart replica-2）：PASS，三副本 `70/70`。
- 对称 Raft demo（3 个 `replicationd` 进程，各带分段 WAL，kill/restart node 1）：PASS，`71/71/71`。
- 段数/回收的具体数字：每段 2 条时写 6 条 → 3 段；`CompactWal(4)` 之后 1 段、`base_index=4`。
- 恢复路径的单次开销与段数成正比（每段一次 `open/read/CRC`），与总日志字节数成正比——这是顺序读，不是重写。

### 仍然欠的债（写在明处）

1. `RewindTo` 目前是 `Reset` + 重写全部保留记录（O(保留量)）。段内截断（只重写被截断的那一段）
   留给 P3；Raft 冲突回退不频繁，先保证语义正确。
2. 没有 v1 单文件 → v2 分段的在线迁移工具（设计里的 `replicationctl migrate-wal`）。
   当前只能"换新目录 + 让 follower 走 InstallSnapshot"。
3. `SizeBytes()` 不加锁（只在诊断/测试里用），不能放进热路径；`wal_bytes`/`wal_segments` 指标暂未暴露，
   因为 HTTP 线程读 `segments_` 会和切段竞争。
4. manifest 没有"保留段数"配置：活动段之外，`end <= index` 的段全删。Raft 语义下快照点之前没有回滚价值，
   需要"保留 1 段做排障"时再加参数。
5. 目录 fsync 只在 Linux 生效（Windows 无对应语义），Windows 上 manifest 的 rename 已做覆盖处理。


## 5.7 实施记录（P3 第一部分：状态机快照 + v2 快照存储）

### 做了什么

- 新增 `StateMachine` 接口（`Apply / Serialize / Restore / Reset`），把"日志"和"状态"解耦。
  两个实现：
  - `LogPrefixStateMachine`：状态 = 已提交日志前缀（兼容历史行为，快照大小 O(日志)）；
  - `KvStateMachine`：状态 = 一个 KV map（payload 是 `k=v` / `-k`），快照大小 O(key 数)。
    它存在的意义就是证明"快照不再等于日志"：1000 条日志只写 3 个 key，序列化后不到 200 字节。
- 新增 `SnapshotStore`（v2）：`<dir>/snap-<index>/MANIFEST + state.bin`。
  - 写入：tmp 目录 → 两个文件各自 fsync → 目录 fsync → `rename` → 父目录 fsync；
  - 保留最近 2 代（正在发/正在装的 follower 不会读到刚被删的那代）；
  - `MANIFEST` 记录 `last_index/last_term/state_bytes/state_crc`；加载时校验目录名与 index 一致、长度一致、CRC 一致；
  - **最新一代坏了就报错**，绝不悄悄退回旧快照（旧快照会重放已经压缩掉的日志，装出来的状态一定是错的）。

### 节点集成（一条完整链路）

| 环节 | 行为 |
|---|---|
| follower `Apply()` | 落盘 + 推进 commit 后、**回 ACK 之前**调用 `ApplyCommitted()`：客户端看到 success 时状态已可见 |
| leader `Propose()` | 等到多数派提交后、返回 success 之前 `ApplyCommitted()` |
| `TakeSnapshot()` | stop-the-world 序列化 → 原子落盘 → **成功之后**才 `CompactWal(index)`（先写快照再删日志） |
| 重启恢复 | v2 快照 `Restore` → WAL 只重放 `snapshot_index` 之后的尾部 → 尾部**未提交不 Apply**，等 leader 追认 |
| `InstallSnapshot` | `Reset` + 按前缀重放重建状态机，`last_applied = last_index` |
| 指标 | `raft_last_applied`、`raft_snapshot_index`、`raft_snapshot_bytes`、`raft_snapshots_total`、`raft_install_snapshots_total` |
| 部署 | `replicationd --snapshot-dir <d> --state-machine log\|kv --snapshot-interval-ms <n>`；配置项同名 |

### 实测

- 新增 `snapshot_state_test` **9 项**：状态机闭环、KV 压缩比、存储读写/保留两代/CRC 损坏/缺 MANIFEST/半截 tmp/目录名不匹配、服务端"提交 → 快照 → 回收 → 重启恢复"、快照后尾部重放。
- Linux `ctest` 过滤集 **80/80**；全量 CI 全绿（ASan/UBSan/Valgrind，**TSan 0 races**）；
  覆盖率 **lines 83.7%（2789/3332）、functions 96.0%（243/253）**。
- Windows MinGW 13.2：13 个二进制 **64 项**全过。
- 多进程 demo（3 follower × 分段 WAL + v2 快照 + 100ms 自动快照）：PASS。
  - 被 kill 的 `replica-2` 从 `snap-22` 恢复状态、重放 WAL 到 60、追平到 70，最终 `base_index=70`、`snap-70`（state 3924 B）；
  - `replica-2` 与 `replica-3` 在 index=70 的 `state_crc` 完全相同（`0250a7ec`）——两个独立进程重放同一份日志得到**字节相同**的状态，这是确定性最直接的证据；
  - 每个节点最后只留 2 代快照、WAL 只剩活动段。
- GC 边界（已知且合理）：上次快照时仍是"活动段"的那一段会留到下一次快照才删，所以最多多留 1 段。

### 欠的债（P3 第二部分，按顺序）

1. ~~**leader 驱动的 InstallSnapshot 还没有**~~ → **已在 §5.8 完成**（分块 + 断点续传）。
2. ~~快照传输是"整份前缀一次 RPC"~~ → **已在 §5.8 完成**（64 KiB 一块，带 offset/CRC）。
3. 快照序列化是 stop-the-world 的（KV 很小，代价可忽略）；真实状态机要 COW/分块写。
4. 触发只有时间驱动，没有"日志超过 N 条 / N 字节"阈值触发。
5. v1 单文件快照仍保留（兼容旧测试/旧目录），没有自动 v1→v2 导入工具。

## 5.8 实施记录（P3-B：leader 驱动的分块 InstallSnapshot）

### 协议

v1 的 `InstallSnapshot`（8/9）保留，新增两种消息，老客户端不受影响：

```text
kInstallSnapshotChunk       = 12
  term i32 | leader i32 | last_index i32 | last_term i32
  total_bytes u64 | offset u64 | chunk_crc u32 | len u32 | data[len]

kInstallSnapshotChunkReply  = 13
  term i32 | success u8 | installed u8 | next_offset u64
```

- `next_offset` 是 follower 的"续传点"：乱序、重启、坏块都靠它对齐；
- `chunk_crc` 只校验这一块，坏块当场重传，不用整份重来。

### leader 侧

- **触发**：`log_.BaseIndex() > 0 && next_index_[peer] <= log_.BaseIndex()`
  —— 这个 peer 需要的位置已经被压进快照，逐条 AppendEntries 补不上了。
- `SendSnapshotToPeer()`：从 `SnapshotStore` 读最新一代（没有就先 `TakeSnapshot()`），
  按 64 KiB 切块发送；每块检查 reply 里的 `term/success/next_offset`。
- **断点续传**：按 peer 记 `snapshot_offset_`；快照换代（index 变化）时归零；
  follower 回 `next_offset` 就跳到那个位置继续。
- **死节点节流**：同一个 peer 的快照重试至少间隔 500 ms，
  否则一个死节点会让每一轮复制都卡满一个 RPC 超时。
- **续接**：成功后 `match_index = index`、`next_index = index + 1`。
- `TakeSnapshot()` 现在**同时压缩内存日志**（`LogStore::CompactTo`）：
  只删 WAL 段、内存还留着前缀的话，leader 永远走不到发快照那条分支。

### follower 侧

- 暂存到 `<snapshot-dir>/incoming-<index>.part`；`offset != staged` 就回 `next_offset`；
- 每块先 CRC，再追加写；不匹配直接拒绝，不写盘、不改状态；
- **最后一块**：读回整份状态 → `SnapshotStore::Save`（tmp + fsync + rename 原子发布）
  → `StateMachine::Restore` → 内存日志 `ResetToBase` + WAL `ResetAtBase`（旧段整段删）；
- **幂等**：`last_index <= log_.LastIndex()` 直接回 success/installed，不重复写。

### 顺带修的 bug

`ReplicaServer` 析构只调了 `Stop()`，没调 `StopRaft()`：raft 线程仍然 joinable，
`std::thread` 析构时直接 `std::terminate`。测试里"kill 一个 follower 再拉起"第一次就踩到了。
现在析构里两个线程都收。

### 指标

`raft_snapshot_chunks_total`、`raft_snapshot_bytes_sent_total`、
`raft_install_snapshot_seconds`（直方图，5ms–5s）。

### 实测

- `chunked_snapshot_test` **6 项**（Windows 上 5 项，集群用例 POSIX-only）：
  16 字节小块安装、乱序续传、坏块拒绝、幂等重装、装完继续追加 + 重启、
  以及 3 节点集群端到端。
- 集群 E2E：提交 20 条 → kill follower → 继续提交到 40 并 `TakeSnapshot(40)`
  → 重启 follower → **自动**被快照追平：`LogSize=40`、`SnapshotIndex>=40`、`kv["k40"]=v40`，
  整个追平耗时 **951 ms**（含重启、选举、安装）。
- Linux 过滤集 **86/86**；Windows 13 个二进制 **69 项**全过。

### 仍然欠的（P3 之后）

1. 快照发送是**同步阻塞**在 `ReplicateOnce()` 里的：快照很大时会拖慢心跳/提交。
   真实实现要独立 sender 线程 + 每轮限额（比如每次 tick 最多 4 MiB）。
2. follower 安装期间全程持有 `apply_latch_`（stop-the-world）：大快照会推迟 AppendEntries，
   Raft 允许但会拉高选举超时风险；后续改成"装完再切"。
3. 暂存 `.part` 文件不逐块 fsync（最后 `Save` 时才 fsync）：崩溃后靠重传，不会丢已提交数据，但会多传一次。
4. 没有 chunk 级压缩/加密；没有安装进度指标（只有完成后的直方图）。
5. 阈值触发（日志条数/字节）仍未做。

## 5.9 实施记录（P4：部署与运维）

### 版本与启动校验

- `version.h`：`0.4.0` / protocol v4；`replicationd --version` 一条命令确认版本。
- `startup.cpp` 的 `ValidateConfig()` 把"一启动就能发现"的问题挡在 `Start()` 之前：
  端口范围、`metrics_port` 不得与 Raft 端口相同、peers 端口重复、`node_id` 越界、
  状态机类型、`snapshot_interval_ms` 必须配 `snapshot_dir`、目录可写探测、磁盘剩余空间 ≥ 2×段大小、
  选举超时与心跳的倍数关系。
- `--check-config`：只校验、不服务；**放 systemd 的 `ExecStartPre` 或 K8s initContainer**。
  实测：`metrics_port == port` 直接 exit 2；正常配置打印 `config ok` 并 exit 0。

### 结构化日志

`log.cpp` 提供 `Logger::Event(level, event, {k,v...})`，默认 `key=value`，`--log-json` 切成
一行一个 JSON（`ts` 是 RFC3339 UTC 毫秒）。只在低频路径打：启动、快照、回收、停机。
数字字段不加引号，方便按数值过滤；字符串做完整转义（含控制字符）。

### 优雅停机

```
SIGTERM/SIGINT → 主循环看到标志
  → 停自动快照线程
  → ReplicaServer::Shutdown()
      → StopRaft()          // 不再选举/心跳
      → Stop()              // 关监听、join 所有连接 worker
      → WalWriter::Stop()   // 排空队列、join IO 线程
  → exit 0
```

`Shutdown()` 幂等，析构函数复用它。关键顺序：**先停掉会写日志的线程，再等 writer 排空**，
所以"已 ACK 的写入"一定已经 fsync 过；SIGTERM 后进程退出码为 0（实测验证）。

### 跨机部署（P4 补的传输能力）

- `ReplicaServer::SetBindAddress()` / `--bind`：默认仍只绑 `127.0.0.1`（安全），跨机显式传 `0.0.0.0` 或内网地址。
- `--peers id:host:port`：host 可以是 IP 或 DNS 名；`TcpTransport` 先按 IPv4 字面量解析，
  失败再走 `getaddrinfo`（K8s 里 peer 是 headless Service 的域名）。
- 状态查询 `ReplicaStats` 末尾追加 `leader_id/role`；解码器对尾部字段"有就读、没有就默认 -1"，
  滚动升级期间新旧版本混跑不会因为多几个字节就解析失败。

### 部署制品

| 文件 | 内容 |
|---|---|
| `deploy/systemd/replicationd.service` | `ExecStartPre=--check-config`、SIGTERM、`TimeoutStopSec=30`、`Restart=always`、`ProtectSystem=strict` + 只放开数据目录、`LimitNOFILE=65536` |
| `deploy/systemd/config.example` | key=value 配置样例（分段 WAL + v2 快照 + kv 状态机） |
| `deploy/k8s/statefulset.yaml` | 3 副本、headless Service DNS、PVC 模板、`/readyz`/`/healthz` 探针、非 root + 只读根文件系统、PodAntiAffinity |
| `deploy/k8s/service.yaml` | headless Service（`publishNotReadyAddresses`）+ `PodDisruptionBudget minAvailable: 2` |
| `deploy/README.md` | 运维手册：安装、滚动升级、备份/恢复演练、已知限制 |

### 运维工具 `raftctl`

```
raftctl --port P [--port P ...] --status | --leader | --propose k=v [--count N] | --wait-log N | --wait-leader
```

它是"外部观察者"：不启动服务，只通过 Raft 端口问状态/发提案。
验收脚本和 CI 都靠它，避免"用被测进程自己的日志证明自己没问题"。

### 验收脚本 `scripts/linux/verify_p4.sh`

六步，全部从进程外部观察：

1. `--check-config` 拒绝坏配置、接受好配置；
2. 3 节点起来，提交 20 条，全部副本追平；
3. `SIGTERM` follower → **退出码 0**、日志有 `shutdown_complete`、重启后 20 条还在；
4. `kill -9` leader → 记录重新选主耗时；
5. 滚动重启 3 个节点，全程有 leader，重启后继续提交到 30；
6. 备份恢复：从 node0 的数据目录副本起单节点，日志条数对得上。

本机实测（WSL2）：

- `SIGTERM` 退出码 **0**，重启后 20 条一条不少；
- `kill -9` leader 后 **862 ms** 选出新 leader（选举超时 300 ms、心跳 50 ms）；
- 滚动重启 3 节点全程有 leader，之后继续提交成功；
- 备份恢复节点 `log=30`（复制时日志已到 30，快照 index 更低，符合"快照 + 尾部"恢复）。

CI 全量档新增 `p4 deployment drills` 阶段（`--quick` 不跑，避免日常提交变慢）。

### 仍然欠的（部署视角）

1. 没有 mTLS/token 认证；`--bind 0.0.0.0` 时必须靠网络层隔离。
2. `Propose` 只接受 leader，客户端要自己找 leader 重试（`raftctl`/K8s 文档里已说明）。
3. 磁盘写满没有"只读降级"，只有 `raft_persist_errors` 指标可以告警。
4. 没有容器镜像构建（Dockerfile）；K8s 清单假设镜像里已经有 `/usr/local/bin/replicationd`。
5. 跨机时钟/网络分区没有做混沌测试（P5 的故障矩阵）。
6. 备份：已补在线快照备份 MVP（`raftctl --snapshot` + `backup_snapshot.sh`/`restore_snapshot.sh`，RPO=触发时刻）；PITR/增量归档仍未做。

## 5.10 实施记录（P5：故障注入 + 崩溃矩阵 + soak）

### 故障注入（存储层）

- `FaultyWalStorage`（`fault_injection.h/cpp`）：`WalStorage` 的装饰器，按**调用次数**注入失败
  （`fail_append_at / fail_recover_at / fail_reset_at / fail_rewind_at`），其余调用完全透传。
  按次数而不是概率：测试要可复现，断言才能钉死"第 3 次 append 失败"。
- 两个崩溃点：`crash_before_append_at`（fsync 前 `_Exit`）、`crash_after_append_at`（fsync 后 `_Exit`）。
- `SnapshotStore::SetFaultInjection(N)`：让接下来 N 次 `Save` 失败（测试钩子，不碰磁盘）。

### `fault_injection_test`（4 项）

| 场景 | 断言 |
|---|---|
| 第 2 次 WAL append 失败 | `Apply` 回 `success=false`、`PersistErrors()==1`；重启后磁盘上只有已落盘的 1 条 |
| `Recover` 失败 | `RecoverFromWal` 返回 false，拒绝启动（宁可不可用，也不带着残缺日志服务） |
| 快照 `Save` 失败 | `TakeSnapshot()==-1`、`wal.BaseIndex()==0`、`SnapshotIndex()==0`、状态机仍是 4 条；故障只注入一次，重试成功后才回收 |
| 分块安装最后一块 `Save` 失败 | 不重置本地日志（`LogSize==0`）、不改状态机、store 无新代 |

### `crash_matrix_test`（4 项，POSIX：fork + `_Exit(9)`）

- **fsync 前崩**（第 1..4 次逐点）：只允许丢正在写的那一条，前面已 fsync 的一条不能少；
- **fsync 后崩**：这条记录必须还在，否则 ACK 就是谎话；
- **段边界崩溃**（每 2 条切一段，崩在 3/4/5）：恢复成功、条数正确（覆盖"刚切完段""段写一半"）；
- 正常退出：10 条齐全。

### `verify_p5.sh`（soak）

1. 跑 `fault_injection_test` + `crash_matrix_test`；
2. 3 节点持续 propose；每 6 轮 `kill -9` 一个节点（轮换）并重启；
3. 收尾发一条 **drain 提案**，然后等 `commit` 水位、对比三副本 `log`、检查 RSS/线程数；
4. 最后 SIGTERM 全部节点，退出码必须为 0。

**本机实测（WSL2，20s soak）**：ACK **244** 条、三副本 `log=commit=244`、
最大 RSS **5268 KB**、线程数 **8**；期间 13 次 `kill -9` + 重启，已 ACK 的写入一条不少。

### 一个必须讲清楚的 Raft 语义

kill 掉 leader 之后，新 leader 必须提交一条**当前任期**的新记录，才能把旧任期的尾部
一起带进 commit（Raft §5.4.2，commit 只按当前任期推进）。所以 soak 结束直接读 `commit`
会看到它低于已 ACK 的水位——这不是丢数据，缺的是"新任期的一条记录"。
脚本里补的 drain 提案就是干这个的；线上表现为"leader 切换后需要一次写才推进 commit"。

### 仍然欠的（P5 之后）

1. 没有确定性模拟测试（虚拟时钟/网络/磁盘）——目前是进程级崩溃 + 存储层注入，覆盖不到"任意交错"。
2. 没有线性一致性检查：需要读 RPC + 历史检查器（如 porcupine）。
3. ENOSPC/EIO/时钟跳变没有真实注入（只有"返回失败"）；非对称分区需要网络层故障注入。
4. soak 默认 20s，没有 24h 长跑与内存/fd 曲线；CI 里只跑短档。

## 5.11 实施记录（P5-B：线性一致性读 + 检查器 + 网络故障注入）

### 线性一致性读（严格 ReadIndex + 可选 lease）

- 协议新增 `kQuery = 14` / `kQueryReply = 15`（术语义：`term/key`；回复 `term/leader/success/found/value`）。
- `StateMachine::Query(key, value)`：默认"不支持读"，`KvStateMachine` 实现；`LogPrefix` 不实现。
- `ReplicaServer::Query()`：
  1. 只有 leader 回答（否则回 `leader_id` 提示）；
  2. 当前任期 no-op 已提交（`current_term_committed_`），否则 fail closed；
  3. lease 有效（`--lease-read` 且 `lease_term`/未过期）→ 本地读 `commit_index_`（快路径）；
     否则向多数派发一轮空 AppendEntries 确认“读时刻仍是 leader”，再取 `commit_index_`（严格 ReadIndex）；
  4. 轮询等 `last_applied >= 读点`，最多 2s；
  5. 在 `state_machine_latch_` 下读状态机，避免读到 Apply 的中间态。
- 语义边界：lease 是可选快路径（默认关闭），依赖有界时钟漂移；无 lease 时走严格 ReadIndex；不支持 follower 读。

### 线性一致性检查器

- `linearizability.h`：单寄存器、Wing & Gong 回溯。
  每步从"start ≤ 其余所有未完成操作的最小 end"的候选里挑，写改寄存器、读必须匹配；
  失败分支按 `(mask, value)` 记忆化。上限 63 个操作（位掩码）。
- `linearizability_test` **7 项**：顺序历史、陈旧读、重叠写（两种顺序都合法 vs 不重叠时非法）、
  读初始值、空历史、读到从未写过的值、20 写 20 读仍能终止。

### 网络层故障注入

- `NetworkFaults{partition, drop_every_nth, delay_ms}` + `TcpTransport::SetNetworkFaults(peer, ...)`，
  只影响**本节点 → 该 peer** 的方向，所以两个节点各自配置就能构造单向/非对称分区；
  计数在锁内，`DroppedCount()` 可断言。
- 所有出站 RPC（AppendEntries / RequestVote / 快照分块 / Propose / Query / QueryStats）都过同一个
  `ShouldDrop()`，不会漏掉某条路径。

### 真集群测试 `cluster_faults_test`（POSIX）

1. 3 节点写 8 次、每次写完立刻读：读到的必须是刚提交的值；
2. 向 follower 读 → 必须失败并带回 leader 提示；
3. leader → follower **100% 单向丢包**：2/3 多数派仍可写 4 条，`DroppedCount > 0`；
4. 恢复网络：follower 追平到 12 条，读到 `v12`；
5. leader → follower **50% 丢包**：靠重试继续提交到 16 条，最终读到 `v16`；
6. 把整段历史（写+读）交给检查器：**线性一致**。

实测：整条用例 **485 ms**（WSL2）。

### 验收

| 项目 | 结果 |
|---|---|
| Linux 过滤集 | **108/108** |
| Windows | `linearizability_test` 7/7（集群用例 POSIX-only） |
| 全量 CI | build/unit/p4 drills/p5 drills/stress×10/ASan/UBSan/Valgrind 全绿，**TSan 0 races** |
| 覆盖率 | lines **83.4%（3281/3933）**、functions **95.0%（268/282）** |

### 仍然欠的（P5-B 之后）

1. **没有确定性模拟测试（DST）**：没有虚拟时钟/虚拟网络/单线程调度器，故障都是"真 socket + 真线程"，
   复现靠固定种子/固定顺序，覆盖不到"任意交错"。
2. 检查器上限 63 个操作、最坏指数级；长历史要换 porcupine 级别的实现。
3. ReadIndex：已有读时刻多数派心跳确认（严格 ReadIndex）；lease 可选但默认关闭；不支持 follower 读。
4. 网络注入只有丢包与延迟，没有**重排、重复、位翻转**；ENOSPC/EIO/时钟跳变仍未注入。
5. 集群测试的历史较小且写是串行的；并发客户端 + 读写交错的线性一致性还没压。

## 5.12 实施记录（P5-B：确定性模拟测试 DST）

### 它是什么

`test/recovery/dst_sim.h` + `dst_test.cpp`：一个**单线程**的 Raft 模拟器。

- **虚拟时钟**：事件按 `(time, seq)` 排序，`RunUntilQuiet(ms)` 推进虚拟时间，不 sleep；
- **虚拟网络**：消息带延迟，可丢包（概率），可按 `from→to` 方向建分区矩阵；
- **虚拟磁盘**：`durable_log/durable_term/durable_vote` 模拟"已 fsync"；
  崩溃时内存状态丢失，可注入 `torn_last_write`（最后一条只写一半）；
- **种子驱动**：事件顺序、节点随机数、丢包判定都由种子决定，同种子 → 同事件数与同状态摘要。

复用了生产代码的 `LogStore`、`WalEntry`、`KvStateMachine`，但**Raft 逻辑是模型实现**，
不是 `ReplicaServer` 本身——这一点必须说清楚，否则就是拿模拟器证明模拟器。

### 每次事件后检查的不变量

1. **选举安全**：同一个任期最多一个 leader；
2. **已提交一致性**：同一个 index 被任何节点提交的值必须相同（term + payload）；
3. **收敛**：终态时活着的节点在 `min(commit)` 之前逐条相同（`VerifyConvergence`）；
4. **状态机摘要**：同种子两次运行 `StateDigest()` 完全一致（确定性）。

### 测试（8 项）

| 用例 | 验证点 |
|---|---|
| `SingleNodeElectsAndCommits` | 单节点选主、提交、进状态机 |
| `ThreeNodesConvergeWithoutFaults` | 20 条写、三副本日志逐条一致、状态一致 |
| `PartitionedMinorityCannotCommit` | 少数派双向隔离：多数派继续提交，少数派 commit 不前进；恢复后追平 |
| `CrashedNodeRecoversCommittedEntries` | 崩溃后多数派继续写，重启追平且状态是最后值 |
| `TornLastWriteIsRepairedByReplication` | 最后一条只写一半：恢复后靠重新复制补齐 |
| `SeededChaosKeepsInvariants` | 40 个种子 × 30 步：崩溃/torn/重启/分区/丢包/提案随机组合，不变量全程成立 |
| `MutationCommitAnythingIsCaught` | **突变测试**：关掉"只能提交当前任期的条目"后，DST 在 80 个种子内抓到违规 |
| `SameSeedProducesIdenticalRun` | 同种子两次运行，事件数与状态摘要完全一致 |

突变测试是这套 DST 的"校准"：如果连故意写错的提交规则都抓不到，说明不变量或故障组合太弱。
实测它在 80 个种子内必然失败（在 `commit_anything_` 打开的情况下），关掉后全绿。

### 边界（必须同时说明）

1. **模型 ≠ 生产代码**：真实 `ReplicaServer`（socket、线程、锁、fsync 调用）仍由 P4/P5 的进程级测试覆盖；
   DST 补的是"任意交错 + 可复现"，不是替换那些测试。
2. 模拟器**不含快照 / PreVote / CheckQuorum / 客户端并发**，只保留选举、复制、多数派提交、崩溃恢复、分区。
3. fsync 被简化为"立即持久"，只有显式的 `torn_last_write` 才模拟半条记录；
   没有建模 fsync 延迟与掉电时序。
4. 网络只有**延迟/丢包/分区**，没有重排、重复、位翻转。
5. 客户端是同步的（一次一个提案），没有并发客户端历史。

### 验收

- Windows：`dst_test` **8/8**，133 ms；Linux：**8/8**，43 ms。
- CI：`dst_test` 进入 TARGETS 与 ctest 过滤集，全量档每个种子都在 CI 里跑。

## 5.13 技术债清偿记录（2026-11-13）

这一轮把前面几节列出的"仍然欠的"逐条处理，能做的做完，做不了的重新标注原因。

### 1. WAL 段内截断（原 §5.6 债 1）

`WalLog::RewindTo(records)` 不再 `Reset + 重写全部保留记录`：

- 先按磁盘真实内容刷新每段记录数；
- 定位目标记录落在哪一段，只对该段 `ftruncate` 到记录边界（`TruncateSegmentTo`）；
- 目标段之后的段整段 `unlink`，**前面的段一个字节都不动**；
- 回退到 0 条仍走 `Reset`（等价于从 `base+1` 重新开始）。

新增测试 `wal_log_test.RewindToOnlyTruncatesAffectedSegment`：保留 1..5 时，
第一段文件大小/路径前后完全一致，第二段被截短，第三段被删除，恢复 5 条且能继续追加。
`RewindToZeroResetsToBaseBoundary` 覆盖 `base_index` 上的 `RewindTo(0)`。

代价：`RewindTo` 仍然是 O(日志) 的**读**（要定位记录边界），但不再有 O(日志) 的**写**。

### 2. 快照发送预算（原 §5.8 债 1）

- `ReplicaServer::SetSnapshotChunkBudget(n)`：每轮 `ReplicateOnce` 最多发 n 块（默认 8 ≈ 512 KiB）；
- 发不完时只记 per-peer offset，**不阻塞、不节流**，下一轮心跳接着续传；
- 只有**发送失败**才把该 peer 标记 500 ms 后再试（死节点不拖慢每一轮复制）。

集群测试 `LeaderSendsSnapshotToLaggingFollower` 现在把 leader 预算设成 **1 块/轮**，
证明"预算用完 → 多轮续传 → 仍然追平"。

### 3. 安装快照的停写窗口缩小（原 §5.8 债 2）

`InstallSnapshotChunk` 不再整段持 `apply_latch_`：

| 阶段 | 是否挡 AppendEntries |
|---|---|
| 校验块 / 写 `.part` 暂存 | 否（只持 `snapshot_stage_latch_`） |
| 读回状态 + `SnapshotStore::Save`（磁盘 IO） | 否 |
| `StateMachine::Restore` + 换日志/WAL | **是**（停写窗口只剩这一段） |

收尾前会重新检查 `last_index <= log.LastIndex()`：安装期间被正常 AppendEntries 追上时幂等收尾。

### 4. WAL 指标并发安全（原 §5.6 债 3）

- `WalLog` 维护 `tracked_bytes_ / tracked_segments_`（原子），`SizeBytes()` 不再 `stat` 每个文件；
- 新增 `WalStorage::SegmentCount()`，单文件实现返回 1；
- `ReplicaServer` 注册 `wal_bytes / wal_segments / wal_records` 三个 gauge，HTTP 线程读它们不会和切段/回收抢 `segments_`。

`wal_log_test.ServerCompactsWholeSegmentsAndExposesMetrics` 断言渲染结果里包含这三个指标。

### 5. v1 → v2 快照迁移（原 §5.6 债 2）

新增 `replicationd --import-v1-snapshot <file> --snapshot-dir <dir>`：

```
读 v1 单文件（内容=日志前缀）→ LogPrefixStateMachine 重放 → Serialize
  → SnapshotStore::Save(last_index, last_term) → 退出 0
```

迁移是离线、幂等的一次性操作：写出一代 v2 快照后，旧文件可以保留也可以删除。
单元测试 `SnapshotStoreTest.V1SnapshotCanBeMigratedToV2Generation` 覆盖了整条库调用链。

### 6. 仍然欠的（本轮没做，原因写在后面）

| 债务 | 原因 |
|---|---|
| mTLS / token 认证 | 安全是独立工程（证书分发、轮换、授权模型），不适合塞进这一轮 |
| 在线备份（不停进程） | 已补本地快照备份/恢复 MVP（RPO=触发点）；仍未做 WAL 连续归档/PITR/异地备份 |
| 段保留策略（`retention_segments`） | Raft 语义下快照点之前无回滚价值；需要产品需求再定 |
| 段内压缩 / 批量解压 | 属于存储格式演进（v3），要配套迁移 |
| 阈值触发快照（按条数/字节） | 现在只有时间驱动；需要一个可靠的后台触发条件（apply 进度 vs 阈值） |
| `.part` 逐块 fsync | 崩溃只影响"重传一次"，不影响正确性；逐块 fsync 会显著拖慢安装 |
| 24h soak / 真实 ENOSPC/EIO | 需要长跑环境与可控块设备；短 soak 已在 CI |
| 并发客户端线性一致性 | 需要客户端并发框架与更大历史（检查器上限 63 ops） |

## 5.14 缺陷修复记录：AppendEntries 不分批导致复制停滞

这是 P0/P3 路径上的一个真实缺口，由“代码层提问”深挖发现（面试题 A13），修复并补了回归。

### 现象

follower 落后 **超过 4096 条**（或待发 payload 总量超过 **8MiB 单帧上限**）时，leader 每轮把
`log_.Slice(next, LastIndex())` 整包塞进一帧；`EncodeAppendRequest` 返回 false，
`SendAppendEntries` 把它当“本地拒绝/网络失败”返回 false，`ReplicateOnce` 直接 `continue`，
`next_index` 不前进 —— **下一轮重复同样的失败，复制永久停滞**。

### 根因

“编码失败”和“网络失败”共用 `bool` 返回值：传输层无法让调用方区分“这帧发不出去（本地问题）”
和“对端/网络问题”。而 `ReplicateOnce` 对 false 的处理是“当丢包，下轮重试”，对编码失败就是
无限重试同一个发不出去的包。

### 修复

新增 `FillAppendEntries(log, next, request)`（`tcp_transport.cpp`）：

- 条目数上限：`kMaxEntriesPerRequest = 4096`；
- 字节预算：`kMaxBodyBytes(8MiB) - kAppendFrameReserveBytes(256KiB)`；
- 每条 entry 的编码开销 = 16B（term4 + lsn8 + len4）+ payload 长度；
- 从 `next` 开始按预算装窗，装满就停；下一轮 `next` 前进后继续发下一窗。

`ReplicateOnce` 不再用 `Slice(next, last)` 整包，而是 `FillAppendEntries`。这样“发不出去的帧”
不会再出现：每帧都在协议上限内。

### 回归测试

新增 `append_batch_test.cpp`（POSIX，真 socket + 2 节点集群）：

| 用例 | 构造 | 修复前 | 修复后 |
|---|---|---|---|
| `FollowerCatchesUp5000EntryBacklog` | leader WAL 预置 5000 条（>4096），follower 空 | 永久停滞 | **388 ms** 追平 |
| `LargePayloadsStayUnderFrameBudget` | 10 条 × 900KiB = 9MiB（>8MiB） | 编码失败停滞 | 按字节预算约 8+2 两窗，**571 ms** 追平 |

Linux 过滤集从 119 → **121/121**（两个新回归都通过）。

全量 CI（修复后）：build / unit / p4 drills / p5 drills / stress×10 / ASan / UBSan /
Valgrind 全绿，**TSan 0 races**；覆盖率 lines **83.4%（3370/4039）**、functions **95.8%（275/287）**。

### 教训

1. **返回值语义要够细**：`bool` 无法表达“本地编码失败 / 网络失败 / 对端拒绝”三种情况；
   后续可以把 `SendAppendEntries` 改成 `enum` 结果，编码失败直接触发断言/降级，而不是当丢包重试。
2. **上限是协议的硬约束**：帧上限/条目上限是 decode 端也会校验的硬限制，发送端必须按它切窗，
   不能假设“日志不大”。
3. **测试要覆盖“数量级”**：之前的 demo/测试日志都小于 100 条，永远碰不到 4096 边界。

## 5.15 缺陷修复记录：ReplicaServer 选举未启用 PreVote

### 现象

`ReplicaServer::StartElection` 直接 `++current_term_`、落盘、再发 `RequestVote(pre_vote=false)`。
后果：一个**拿不到多数派**的节点（比如分区恢复中的旧节点、刚重启的节点）每轮选举都会把
自己的 term 抬高；它一旦恢复通信，就可能用更高的 term 把健康集群的 leader 打断，
造成不必要的重新选举。

### 根因

只实现了“投票处理里的 PreVote 分支”（`Vote` 的 `pre_vote` 分支）和 in-process
`ReplicatedWal::ElectLeaderOverRpc` 的两阶段选举；per-process 节点的 `StartElection`
没有真正发出预投票请求（`request.pre_vote = false`）。

### 修复

`StartElection` 改成两阶段：

1. **PreVote 轮**：`prevote_term = current_term_+1`，发 `pre_vote=true` 的 `RequestVote`；
   对端 `Vote` 的 pre_vote 分支只按日志新旧回答，不抬任期/不落盘/不记票；
   - 拿到多数派 → 进入正式选举；
   - 没拿到 → 退位 + 重置超时，**term 不变**；
   - 对端回复 `term >= prevote_term` → 有人更合适，对齐任期（若更高）并退位；
2. **正式选举**：`++current_term_`、投自己、`PersistHardStateLocked`、再发 `pre_vote=false`
   的 `RequestVote`，计票当选。

`elections_total_` 只在进入正式选举时 +1（预投票失败不计入正式选举次数）。

### 回归测试

新增 `prevote_test.cpp`（POSIX，真实 socket）：

| 用例 | 构造 | 修复前 | 修复后 |
|---|---|---|---|
| `FailedPreVoteDoesNotBumpTerm` | 3 节点配置，2 个 peer 端口无人监听 | 每轮 term+1（1.2s 后 term>=1） | **term 保持 0** |
| `PreVoteRoundPrecedesRealVote` | 假 peer 用 raw socket 记录投票报文 | 第一轮就是正式投票 | 顺序为 `pre_vote=true → pre_vote=false`，且当选 |

Linux 过滤集 121 → **123/123**。

全量 CI（修复后）：build / unit / p4 drills / p5 drills / stress×10 / ASan / UBSan /
Valgrind 全绿，**TSan 0 races**；覆盖率 lines **83.6%（3414/4085）**、functions **95.8%（275/287）**。

### 教训

1. “实现了分支”不等于“主路径会走这个分支”：`Vote` 里支持 PreVote，但 `StartElection`
   不发预投票，等于没启用；
2. 这类不对称要靠**协议级断言**（抓报文顺序）而不是只测“最后选出了 leader”；
3. 预投票失败不抬 term，是“分区恢复不打断集群”的关键——测试直接断言 term 不变。

## 5.16 演示与验证能力扩展：线性一致性检查 + 网络故障注入 RPC

### 线性一致性检查接入控制台

- 新增 `tools/lincheck` CLI：读“W/R + 起止毫秒”的历史文件，调用 `linearizability.h` 的
  `CheckLinearizable`，退出码 0/1 表示线性一致/违例；
- 控制台“一致性检查”动作并发跑一个 writer（写 k0=vN）和一个 reader（读 k0），记录带时间区间的
  历史，交给 lincheck 判定；同时跑**负例**（写完 v0 后读到从未写过的值），检查器必须拒绝；
- 每次检查用**新 key**，保证历史开始时寄存器为空（否则上一次运行留下的值会被误判成“读到未来值”）。

### 网络故障注入 RPC（默认关闭，需 --allow-fault-rpc）

- 新增消息 `kSetPeerFaults=16 / kSetPeerFaultsReply=17`：请求
  `{peer, partition, drop_every_nth, delay_ms}`，接收方调用自己 `TcpTransport::SetNetworkFaults(peer, faults)`；
- `raftctl --isolate <id>`：对隔离节点与其它节点**双向**设置 100% 丢包；
  `raftctl --heal-all`：清零所有故障；
- 只影响节点**出站** RPC（`ShouldDrop` 在每个出站 RPC 开头检查），控制台到节点的入站连接仍可用，
  所以“恢复网络”随时能下发；
- 控制台动作：隔离 follower（剩余 2/3 继续提交）、隔离 leader（CheckQuorum 退位、剩余节点重选）、
  恢复网络（等待三副本收敛），并把 `dropped_total` 写进报告。

### 回归与验收

- `test/recovery/fault_rpc_test.cpp`（POSIX）：RPC 设置故障 → 节点出站 RPC 被丢弃（dropped 增长）→
  清除故障 → 2 节点集群重新选出 leader；
- 全量 CI：124/124 通过，p4/p5 drills 全绿，TSan 0 races；
  覆盖率 lines **83.5%（3462/4147）**、functions **95.9%（281/293）**；
- 场景剧本实测：一致性检查“24 ops 线性一致✓ + 负例拒绝✓”；隔离 follower dropped=1、隔离 leader
  dropped=11，均能重选/恢复并收敛。

### 边界

- 故障 RPC 默认关闭；开启后仍建议配 `--auth-token`，生产环境不应暴露；它不是 mTLS。
- 检查器是单寄存器、最多 63 个操作；并发历史只覆盖一个 key。

## 6. 一页速查

```
快照：StateMachine(Apply/Serialize/Restore) → snap-<index>/{MANIFEST,state.bin} → tmp+fsync+rename → 保留 2 代
      InstallSnapshot = 64KiB 分块 + offset/CRC + next_offset 续传；next_index ≤ base 时 leader 自动发
WAL ：wal-<start>.log + CURRENT；活动段满 → fsync → 换段；GC 只删整段
      恢复 = 快照 + start_index > snapshot_index 的段
指标：MetricsRegistry → /metrics(Prometheus) /healthz /readyz；JSON 日志带 req_id
读 ：kQuery + 严格 ReadIndex（仅 leader；读时刻多数派心跳确认 + 等 last_applied ≥ 读点；无多数派就拒绝）
故障：FaultyWalStorage / 网络丢包与延迟 / fork+_Exit 崩溃矩阵 / 种子化 soak
部署：systemd(ExecStartPre --check-config) + StatefulSet(PVC/headless/PDB) + SIGTERM 优雅停机
验收：verify_p4.sh（SIGTERM exit 0 / kill -9 选主 / 滚动重启 / 备份恢复）
```
