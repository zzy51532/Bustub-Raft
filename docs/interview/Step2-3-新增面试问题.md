# Step 2–3 新增面试问题（按当前代码）

> 配套：[项目修改清单](../整合/08_项目修改清单_Step1-3.md)、
> [项目完成版-面试问题清单](项目完成版-面试问题清单.md)。
> 当前数字：复制层 143 用例 + SQL 21 用例；全量 CI PASS；TSan 0；
> coverage 79.0% 行（3982/5039）/ 92.7% 函数（332/358）。
>
> 标记：`★` 高频；`!!` 深水追问；`🔴` 必须主动承认的边界。

---

## A. SQL 复制模型（5 问）

### A1 ★ 为什么是“命令级 SQL 复制”，不是 WAL 记录级？

- **60 秒**：Raft 复制的是 `SqlCommand`（BEGIN/DML/COMMIT/FENCE），不是 BusTub 的 `LogRecord`。leader 在多数派提交后执行 SQL，follower 按同一顺序重放 SQL。
- **为什么**：BusTub 的 TableHeap WAL 只覆盖部分页面操作，index/catalog 不在 WAL 里；直接复制 WAL 会导致 follower 索引/catalog 不一致。命令级复制用“同一 SQL 在任意副本确定性执行”绕开这个缺口。
- **代价**：依赖 SQL 执行确定性；没有物理页级并发；大事务/非确定性函数要禁止。
- **追问**：命令级和 WAL 级差在哪？→ WAL 级复制的是“存储操作”，要求日志覆盖所有页/索引/catalog；命令级复制的是“逻辑操作”，要求执行确定性。
- **锚点**：`sql_command.h/.cpp`、`sql_state_machine.cpp:Apply/ExecuteLocked`。
- 🔴 边界：Step 4 未做，不能声称“存储级复制”。

### A2 ★ `SqlCommand` v3 里有什么？为什么要版本号？

- **答**：`magic SQLC + version + kind + txn_op + origin + request_id + txn_id + client_id + sql + CRC`。
  - `kind`：`kSql/kFence`；
  - `txn_op`：`kNone/kBegin/kCommit/kAbort`；
  - `txn_id/client_id` 支持显式事务与 session；
  - CRC 覆盖 `txn_id + '\0' + sql`。
- **追问**：旧版本日志怎么办？→ `Decode` 保留 v2 分支（无 txn/client 字段，CRC 只覆盖 SQL）；旧 WAL 仍可重放。
- **追问**：为什么不把整个命令的 CRC 做成一条？→ 当前 CRC 保护的是 SQL 载荷；header 的 magic/version/长度有边界校验，但 header 没有独立 CRC。
- **锚点**：`sql_command.cpp:Encode/Decode`。
- 🔴 边界：v3 命令旧节点不能识别，回滚不兼容。

### A3 `request_id` 去重和 `txn_id` 是一回事吗？

- **答**：不是。
  - `request_id` 是**单条 Raft 命令**的幂等键：同一请求重放只执行一次，结果缓存；
  - `txn_id` 是**事务**标识：跨多条 BEGIN/DML/COMMIT 命令。
- **追问**：COMMIT 超时重试用哪个？→ 同一个 `txn_id` + 新 `request_id`；状态机 `completed_txns_` 保证 COMMIT 幂等。
- **锚点**：`sql_state_machine.cpp:ExecuteLeaderSql/CommitTxnLocked/ResultForRequest`。

### A4 🔴 命令级复制最大的正确性风险是什么？

- **答**：执行确定性。同一 SQL 在 leader/follower 必须产生同一状态。
  - 禁止 `NOW()`、随机数、用户变量、非确定性排序；
  - 语句失败会导致 fence，而不是“部分副本成功”。
- **追问**：怎么防？→ 执行失败 `FenceLocked` + `kFence`；测试覆盖 fence 传播；但生产应做 SQL 白名单/确定性校验。
- **锚点**：`ExecuteLeaderSql` 失败路径、`FENCE` 文件、`/readyz`。

### A5 SQL RPC 和 Raft RPC 是同一套吗？

- **答**：不是。Raft peer 走 AppendEntries/Vote/InstallSnapshot；SQL client 走 `SqlRequest/SqlReply`。
  - 本次改了 SQL RPC 字段（client_id/status），**没改 Raft 帧**。
- **追问**：混合版本会怎样？→ SQL RPC 没有版本协商，旧 client 与新 server 可能解码失败；Raft peer 不受影响。
- **锚点**：`tcp_transport.h:SqlRequest/SqlReply`、`EncodeSqlRequest/DecodeSqlReply`。
- 🔴 边界：SQL RPC 缺版本协商，滚动升级要同版本。

---

## B. 事务、session 与提交时间（6 问）

### B1 ★ `read_ts/commit_ts` 为什么能由 Raft index 派生？

- **答**：
  - BEGIN 命令 apply 到下标 `i` 时，`read_ts = i`；
  - COMMIT 命令 apply 到下标 `j` 时，`commit_ts = j`；
  - 所有副本按同一日志顺序 apply，得到的 `i/j` 相同，不依赖本地时钟。
- **追问**：为什么不用时间戳服务？→ 引入外部依赖/时钟偏差；Raft 下标天然全序、单调。
- **追问**：commit_ts 一定大于 read_ts？→ 同一事务 BEGIN 在 COMMIT 前，所以 `j > i`；`CommitAt` 仍校验 `commit_ts <= read_ts` 时 abort。
- **锚点**：`transaction_manager.h/.cpp:BeginAt/CommitAt`、`wal_entry.h:index`、`tcp_transport.cpp:ApplyCommitted`。

### B2 ★ 为什么 `WalEntry` 要加 `index`？它会上网/落盘吗？

- **答**：`Apply` 接口只有 `WalEntry`，但显式事务需要知道“这条命令在 Raft 日志的下标”。`ApplyCommitted` 填 `entry.index`。
- **关键**：`index` **不写入 WAL、不进快照、不上网络**；只是 apply 路径的内存元数据。Kv/LogPrefix 状态机忽略它。
- **追问**：会不会破坏旧 WAL？→ 不会，磁盘格式没变；只是 C++ 结构体多一个默认字段，需要重编译。
- **锚点**：`wal_entry.h`、`tcp_transport.cpp:ApplyCommitted`。

### B3 ★ `TransactionManager::Commit` 的提交顺序改了什么？

- **答**：
  - 之前：先发布提交状态/commit_ts，再写 COMMIT WAL；失败时状态已经可见。
  - 现在：先让 COMMIT 记录多数派持久化，成功后才发布 commit_ts/可见性；失败回滚。
- **追问**：代价？→ `commit_mutex_` 持有多数派等待，提交串行窗口变长，吞吐会降；但不会出现“本地已提交、复制失败”的窗口。
- **追问**：失败怎么回滚？→ `Abort` 清理事务状态；锁持有的 commit_ts 不发布。
- **锚点**：`transaction_manager.cpp:Commit`。

### B4 ★ Session manager 做了什么？

- **答**：`client_id -> txn_id`：
  - BEGIN 绑定 client/txn；
  - 同一 client 同时只能有一个 active txn，冲突返回 `SESSION_BUSY`；
  - DML/COMMIT/ABORT 校验 session 与 txn 一致；
  - COMMIT/ABORT 结束 session。
- **追问**：active session 进快照吗？→ 不进。快照只保存 completed txn 状态；恢复后 active session 需要客户端重建/由 promotion abort 清理。
- **追问**：为什么要 `client_id`，只用 txn_id 不行吗？→ txn_id 是事务身份；client_id 防止 A 客户端提交 B 客户端的事务，并提供“一个客户端一个 active txn”的约束。
- **锚点**：`sql_state_machine.h:sessions_/BeginSession/SessionTxn`、`tools/bustub-replica/main.cpp`。

### B5 ★ 跨切主后客户端怎么知道“提交成功/失败”？

- **答**：
  - `SqlRequest.request_txn_status` 查询 `TxnStatus(txn_id)`：0 unknown / 1 active / 2 committed / 3 aborted；
  - 客户端遇到 `TXN_MISMATCH` 先查状态；
  - committed → 视为成功；aborted → 报错；
  - completed 状态进快照，新 leader 也能回答。
- **追问**：active 状态怎么返回？→ `TxnStatus=1`；客户端可等待/重试，但 active txn 可能已被 promotion abort。
- **锚点**：`sql_state_machine.cpp:TxnStatus`、`tools/bustub-sql-client/main.cpp`。
- 🔴 边界：completed 状态没有 TTL/GC，长期运行会增长。

### B6 ★ 切主时未提交事务怎么处理？

- **答**：promotion monitor 发现 active txn 后追加 `kAbort` Raft 命令；新 leader 先清理遗留事务，再服务。
- **追问**：`Abort` 命令本身失败？→ 进入 fence / 等待重试；不能假定事务一定回滚。
- **追问**：旧 leader 还活着怎么办？→ Raft term/lease 保证旧 leader 不再是 leader；旧 leader 的本地事务不能提交。
- **锚点**：`tools/bustub-replica/main.cpp` promotion monitor、`AbortTxnLocked`。

---

## C. 物理快照与流式（8 问）

### C1 ★ 物理快照里有什么？

- **答**：`SQP3`（内存）/`SQP4`（文件）：
  - catalog：表名、root page、列定义；index：name/key attrs/key size/header page id；
  - raw `bustub.db`；
  - request 去重表；
  - completed txn 状态。
- **追问**：为什么需要 catalog？→ BusTub Catalog 不是持久化的，只拷 DB 文件恢复不了表/索引定义。
- **锚点**：`catalog_checkpoint.cpp`、`sql_state_machine.cpp:Serialize/SerializeToFile`。

### C2 ★ 为什么能“流式”而不把整个 DB 读进内存？

- **答**：
  - `SerializeToFile` 用 1 MiB buffer 把 DB 文件分块写进快照；
  - `SnapshotStore::SaveFromFile` 分块复制 state 文件并增量算 CRC；
  - leader 发送快照时按 `offset` 从 state 文件 `seekg/read`；
  - follower 收块写 `.part`，最后 `SaveFromFile + RestoreFromFile`；
  - 启动恢复也优先 `RestoreFromFile`。
- **追问**：还有内存峰值吗？→ catalog/请求去重表/DB 页缓存仍在内存；DB 文件本身不再整份复制。
- **追问**：为什么不用 mmap？→ 需要跨平台、可移植；分块读写更简单。
- **锚点**：`state_machine.h:SerializeToFile`、`snapshot_store.cpp:SaveFromFile`、`tcp_transport.cpp:SendSnapshotToPeer/InstallSnapshotChunk`。

### C3 ★ 快照发送的 offset/CRC 怎么保证不装半份？

- **答**：每个 chunk 带 `offset + total_bytes + crc`；follower：
  - 校验 `offset == snapshot_stage_bytes_`；
  - 校验 chunk CRC；
  - 写 `.part`；
  - 最后 `SaveFromFile` 原子发布；
  - 失败清 `.part`，leader 从 `next_offset` 续传或从头重传。
- **追问**：重复块怎么办？→ follower 以 `snapshot_stage_bytes_` 为期望偏移；不匹配返回 `next_offset`，leader 调整。
- **锚点**：`InstallSnapshotChunk`。

### C4 ★ `SnapshotStore::SaveFromFile` 的 MANIFEST 有什么？

- **答**：`version/last_index/last_term/state_bytes/state_crc`；先写 tmp 目录、fsync、rename、sync 目录。
- **追问**：CRC 怎么算？→ 复制时增量 CRC32，最后 `~crc` 写 manifest；`Load`/`LoadToFile` 可校验。
- **追问**：旧快照兼容吗？→ 仍是 `state.bin` 格式；旧 `SQLS v2` fallback 保留。
- **锚点**：`snapshot_store.cpp:SaveFromFile/LatestStatePath`。

### C5 ★ 索引怎么恢复？为什么不是 DDL 重建？

- **答**：
  - catalog 保存 index 的 `header_page_id`、key attrs、key size；
  - `BPlusTree` 构造增加 `init_empty`：新建时清空 header root，重开时保留 root；
  - `BPlusTreeIndex` 增加 header-page 构造；
  - 恢复时按 header 重开索引页，不再执行 `CREATE INDEX`。
- **追问**：为什么之前失败过？→ B+Tree 构造原实现无条件把 header `root_page_id` 置 `INVALID`，只保存 header id 恢复出来是空树。
- **追问**：DDL 重建 vs root 重开？→ DDL 要重新扫表建索引，慢且改变 OID；root 重开直接复用页，但要求索引页格式稳定。
- **锚点**：`b_plus_tree.cpp` 构造、`b_plus_tree_index.cpp`、`catalog_checkpoint.cpp`。

### C6 ★ 恢复后 `last_commit_ts` 怎么恢复？

- **答**：物理恢复不重放 SQL，事务管理器不知道已提交到哪。恢复时扫描所有表的 tuple meta，取最大 `ts_`，写入 `txn_manager_->last_commit_ts_`；否则新查询 read_ts=0，看不到快照里的数据。
- **追问**：删除 tuple 的 meta 呢？→ 也参与扫描；取最大提交时间。
- **锚点**：`sql_state_machine.cpp:Restore/RestoreFromFile`。

### C7 ★ FENCE 会跨 Restore 被清掉吗？

- **答**：不会。`Restore` 保留 `fenced_`/FENCE 文件；只有 `Reset()` 清。之前有 bug，测试已钉住。
- **追问**：为什么 FENCE 要进快照？→ 不是“进快照”，是恢复后不能把已 fence 节点悄悄恢复服务。
- **锚点**：`sql_state_machine.cpp:FenceLocked/Restore`、`SnapshotRestoreDoesNotClearFence`。

### C8 🔴 物理快照会阻塞 Apply 吗？

- **答**：会。`SerializeToFile` 在 `state_machine_latch_` 下做 checkpoint/读 DB，期间 Apply 暂停；Raft 心跳/选举仍可运行，但 follower apply lag 会上升。
- **追问**：怎么优化？→ 增量/COW checkpoint、流式并行、缩短停写窗口；当前是整文件快照。
- **锚点**：`TakeSnapshot` 的 `state_machine_latch_`。

---

## D. WAL 归档、PITR 与对象存储（5 问）

### D1 ★ WAL 归档怎么触发？

- **答**：`WalLog::TruncateBefore` 在 GC 旧段前，若配置 `archive_dir_`，先把 `wal-<start>.log` 复制到 archive，再删段。
- **追问**：归档失败怎么办？→ 当前实现复制/目录/删除失败返回 false，**不删段、不推进 base_index**，避免 PITR 缺口。
- **锚点**：`wal_log.cpp:TruncateBefore`、`--archive-dir`。

### D2 ★ 精确 PITR 怎么保证 target 之后的记录不重放？

- **答**：
  - `pitr_truncate_wal.py` 解析 segment 20B header + 每条 24B record header；
  - 逻辑下标 = segment start + j；
  - 只复制 `index <= target` 的记录；
  - 重写 `CURRENT`（base_index=snapshot index + segment 列表）；
  - 启动后从快照 + 截断 WAL 重放。
- **追问**：target 落在 snapshot 之前？→ 拒绝。
- **追问**：WAL 有 gap？→ 当前脚本按记录数递增；生产应校验段连续性。
- **锚点**：`scripts/linux/pitr_truncate_wal.py`、`pitr_restore.sh`。

### D3 ★ PITR 和“快照备份”差在哪？

- **答**：快照备份只能恢复到快照触发点；PITR 需要 WAL 连续归档，能恢复到两个快照之间的某个日志下标。
- **追问**：RPO 怎么算？→ 节点故障 quorum 内 RPO=0；整集群丢失取决于最后归档点/快照点。
- **锚点**：`pitr_restore.sh`。

### D4 🔴 对象存储完成了吗？

- **答**：没有内置对象存储客户端。当前只有 `sync_archive_object_store.sh`：
  - 有 rclone → `rclone sync`；
  - 有 aws CLI → `aws s3 sync`；
  - 否则本地镜像。
- **为什么**：仓库没有 S3 SDK/凭据/endpoint；不能伪造“已上传”。
- **追问**：要做完需要什么？→ S3 SDK 或 libcurl + SigV4、bucket/endpoint/AK/SK、分块上传、校验、重试。
- **锚点**：`scripts/linux/sync_archive_object_store.sh`。

### D5 ★ 归档/恢复怎么验证？

- **答**：
  - 合成 WAL 测试：3 条记录、target=2，输出恰好 20B header + 2 条记录（80B）；
  - `CURRENT` base_index=1；
  - 快照 + fence + 重启进程测试 `/readyz=503`；
  - 三节点 InstallSnapshot `bytes=139411`。
- **追问**：真实集群 PITR 演练？→ 还没有完整 3 节点 + archive + target 的端到端演练，这是边界。
- 🔴 边界：PITR 脚本做了，真实生产演练不足。

---

## E. 兼容、升级与边界（5 问）

### E1 ★ 旧 Raft WAL 里的 SQLC v2 升级后还能读吗？

- **答**：能。`SqlCommand::Decode` 保留 v2 分支：
  - v2 布局：`magic/version/kind/origin/request/sql_len/crc/sql`；
  - 没有 txn_op/txn_id/client_id；
  - CRC 只覆盖 sql；
  - 返回 `txn_op=kNone`、空 txn/client。
- **追问**：新命令旧节点呢？→ 旧节点不认识 v3，回滚不兼容。
- **锚点**：`sql_command.cpp:Decode`。

### E2 ★ SQL RPC 混合版本会怎样？

- **答**：`SqlRequest/SqlReply` 字段变了但没有版本协商；旧 client/新 server 可能解码失败。Raft peer 的 AppendEntries 帧没变。
- **补救**：SQL RPC 增加版本号/能力位；灰度时同版本部署。
- **锚点**：`tcp_transport.cpp:EncodeSqlRequest/DecodeSqlReply`。
- 🔴 边界：当前无协商。

### E3 ★ 为什么 `WalEntry.index` 不写进 WAL，却要保证 apply 时正确？

- **答**：index 是 apply 时的日志位置，不是日志内容；`ApplyCommitted` 按 Raft 下标遍历并填。WAL 记录里已有隐式位置（分段起始 + 序号），不需要重复存。
- **追问**：崩溃恢复后 apply 的 index 从哪来？→ 从 Raft 日志下标重新遍历，快照 base 之后的条目标号确定。
- **锚点**：`wal_log.h` 隐式下标、`ApplyCommitted`。

### E4 ★ 物理快照和 Raft 快照的关系？

- **答**：Raft 快照 = `last_included_index/term + state bytes`；物理快照只是 SQL 状态机的 state 编码方式。`SnapshotStore` 仍按世代保存 opaque `state.bin`，Raft 层不知道里面是 SQL 还是 KV。
- **追问**：换状态机要改 Raft 吗？→ 不需要改协议；实现 `StateMachine` 即可，文件接口可选。
- **锚点**：`state_machine.h`、`snapshot_store.h`。

### E5 ★ 现在最诚实的边界是什么？

- **答**：
  1. 命令级复制依赖 SQL 确定性，不是 WAL 记录级；
  2. 对象存储未内置；
  3. active session 不快照、status 无 TTL；
  4. SQL RPC 无版本协商；
  5. PITR 只有单机脚本演练，缺真实集群端到端；
  6. 大库/大事务压测不足。
- **追问**：如果只能修一个？→ 先修 SQL 日志/协议升级兼容与确定性校验，再谈对象存储。
- **锚点**：`docs/整合/08_项目修改清单_Step1-3.md` §5。

---

## F. 快问快答（10 条）

| # | 问题 | 一句话答案 |
|---|---|---|
| 1 | `read_ts` 哪来 | BEGIN 的 Raft index |
| 2 | `commit_ts` 哪来 | COMMIT 的 Raft index |
| 3 | session map 键 | `client_id -> txn_id` |
| 4 | completed 状态在哪 | 物理快照 + `completed_txns_` |
| 5 | 快照文件格式 | `SQP4`（文件）/`SQP3`（内存） |
| 6 | 索引怎么恢复 | header page id + `init_empty=false` |
| 7 | 快照发送单位 | offset chunk（`state.bin` 文件） |
| 8 | PITR 怎么截断 | 只复制 `index <= target` 的 WAL 记录 |
| 9 | 对象存储 | 只有 rclone/aws/local 脚本 |
| 10 | 旧 v2 命令 | `SqlCommand::Decode` 有 v2 分支 |
