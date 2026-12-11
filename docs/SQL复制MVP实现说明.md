# SQL 复制 MVP 实现说明

> **2026-12-11 实现更新**：`request_id` 去重已从全局 `executed_requests_/results_` 改为 per-client 有界窗口（`max_seq/watermark/recent`），快照升到 SQP6；下文涉及这两个全局集合的段落是 MVP 阶段的历史描述。（Phase 0–4 第二版）

> 2026-11-25。记录实际代码、验证、与计划的偏差、两批改进（fence/去重/事务/逻辑快照、metrics/readyz/FENCE/follower ReadIndex/txn_id）和精进点。
> 计划：[`实施方案-BusTub与复制层融合-Phase0-4.md`](实施方案-BusTub与复制层融合-Phase0-4.md)
> 架构：[`架构设计-BusTub与复制层融合方案.md`](架构设计-BusTub与复制层融合方案.md)

---

## 0. 一句话结论

在现有仓库里打通了一条可运行的 **命令级 SQL 复制 MVP**：

```text
bustub-sql-client (leader hint / retry)
  → bustub-replica (ReplicaServer + BusTub)
  → Raft 多数派 commit
  → leader 执行 SQL
  → follower 按 Raft 顺序执行同一条 SQL
  → 物理快照（catalog + DB 文件 + index DDL）+ request_id 去重表
  → 新副本 InstallSnapshot 追平
```

它不是计划中的 WAL 记录级复制，也不是生产级分布式 SQL；所有取舍/缺口见 §2、§7。

---

## 0.1 2026-11-25 追加能力

- `--auth-token`：server/client 复用 kAuth 握手，错误 token 被拒绝；
- `--metrics-port`：`/metrics`、`/healthz`、`/readyz`；SQL 请求/错误/延迟/fence/apply lag 指标；
- `FENCE` 文件：fence 后重启仍拒绝服务，`/readyz` 返回 503；
- `scripts/linux/rebuild_sql_replica.sh`：停旧进程、备份数据、空节点重建、等快照追平；
- follower read：leader 取 `read_index`，follower 等 `last_applied >= read_index` 后读；
- 事务 `txn_id`：client 绑定、server 校验；promotion 时 abort 监控；

---

## 1. Phase 状态（第二版）

| Phase | 状态 | 内容 |
|---|---|---|
| P0 | ✅ | SQL command envelope（magic/version/kind/origin/request_id/len/CRC） |
| P1 | ✅ | leader 写：Raft 多数派 commit 后才执行 |
| P2 | ✅ | follower 按序执行 SQL；表/索引由执行器维护 |
| P3 | ✅ | SQL RPC + leader hint + 客户端重试；kill leader 验证 |
| P4 | ✅ | **物理快照**：catalog + DB 文件 + index DDL + request 去重表；InstallSnapshot 验证；SQL dump fallback |
| P2.x | ✅ | **commit 后执行失败 fence**（`kFence` 日志 / 节点拒绝服务） |
| P2.y | ✅ | **request_id 去重入快照**（`executed_requests_` + 结果） |
| P3.x | ✅ | **多语句事务命令**：BEGIN / DML / COMMIT 作为独立 Raft 命令按序执行；客户端绑定 txn_id |
| P4.y | ✅ | SQL `/metrics`、`/readyz`、FENCE 文件、follower ReadIndex + apply 水位 |
| P3.z | ✅ | SQL RPC `--auth-token`（server/client） |
| P4.x | ✅ | 快照从“命令日志”升级为“物理快照”（catalog + DB 文件 + 索引重建） |

---

## 2. 实际路线与偏差

计划首选 **WAL 记录级复制**；实际第一版选了 **命令级复制**，原因：

1. BusTub `LogRecovery` 主要 redo table heap，B+Tree 索引页没有完整 WAL；
2. follower 只 replay WAL 会出现索引不一致；
3. 命令级让 follower 重新执行 SQL，索引由 BusTub 执行器自然维护；
4. 先打通端到端/验证链路，再考虑 WAL 记录级。

代价：

- 依赖 SQL 执行确定性；
- leader commit 后执行失败可能分歧 → 已用 fence 缓解（见 §4.6）；
- 快照是逻辑 dump，不是物理页/文件快照；
- 多语句事务需要客户端保持同一个会话。

---

## 3. 代码改动（累计）

### 新增

| 文件 | 作用 |
|---|---|
| `src/include/bustub_replica/sql_command.h` | SQL/fence envelope |
| `src/bustub_replica/sql_command.cpp` | 编解码/CRC/只读判断 |
| `src/include/bustub_replica/sql_state_machine.h` | SQL 状态机 |
| `src/bustub_replica/sql_state_machine.cpp` | Apply/fence/去重/物理快照 |
| `src/bustub_replica/CMakeLists.txt` | object library |
| `tools/bustub-replica/main.cpp` | 每副本进程 + SQL handler |
| `tools/bustub-sql-client/main.cpp` | SQL 客户端 + leader hint/retry |
| `test/replica/sql_command_test.cpp` | codec 测试 |
| `test/replica/sql_state_machine_test.cpp` | apply/去重/事务/fence/快照测试 |

### 修改

| 文件 | 改动 |
|---|---|
| `src/include/replication/tcp_transport.h` | `SqlRequest/SqlReply`、`RpcKind::kSql`、`SetSqlHandler/HandleSql`、`TcpTransport::SqlQuery` |
| `src/replication/tcp_transport.cpp` | SQL RPC 编解码/服务端 dispatch/客户端 |
| `src/CMakeLists.txt` | 注册 `bustub_replica` |
| `tools/CMakeLists.txt` | 注册两个工具 |
| `scripts/linux/ci.sh` / `run_tests.sh` | 加入 SQL 测试 |
| `.gitignore` | 忽略本地构建/运行产物 |

---

## 4. 关键实现

### 4.1 Envelope

```text
SQlC magic(4) + version(4) + kind(1) + origin(4) + request_id(8)
+ sql_len(4) + crc(4) + payload
```

- `kind = kSql | kFence`；
- `request_id` 用于状态机去重；
- 只读 SQL 不进 Raft。

### 4.2 写路径

```text
handler:
  if fenced: return error
  if read-only: local execute
  else:
    command = SqlCommand{kSql, origin, request_id, sql}
    reply = server.Propose(command.Encode())    // 多数派 commit
    if !reply.success: return NOT_LEADER
    result = state_machine.ExecuteLeaderSql(command)
    if !result.ok:
       state_machine fence locally
       server.Propose(SqlCommand{kFence, reason})  // 让 follower 也 fence
    return result
```

### 4.3 Follower apply

```text
if payload empty: return (no-op)
if kind == kFence: Fence(reason); return
if fenced: return
record command
if request_id already executed: return (幂等；leader handler / 快照 / 重放)
execute sql
on failure: Fence("follower apply failed")
on success: mark executed + cache result
```

### 4.4 多语句事务

- 显式 `txn_id` + `SqlCommandStateMachine::txns_`（`ExecuteSqlTxn`），不再依赖全局 managed txn；
- 客户端在**同一个会话**里依次发送：
  ```text
  BEGIN;
  INSERT ...;
  INSERT ...;
  COMMIT;   / ABORT;
  ```
- 每条命令都是一个 Raft 日志（begin/DML/commit/abort）；follower 按相同顺序在本地 `txns_` 表执行；
- 实测：`BEGIN` + 两条 INSERT + `COMMIT` + SELECT → 两行可见；snapshot index=6；
- 限制：`--sql` 一次性进程不能跨进程保持事务，需要用交互式 `bustub-sql-client` 或脚本在同一进程发多条。

### 4.5 物理快照

`Serialize` 不再存命令日志，而是生成 SQL dump：

```text
SQlS magic + version(2)
+ statement_count + { CREATE TABLE / INSERT / CREATE INDEX }
+ request_count + { request_id, cached output }
```

`Restore`：

```text
recreate BusTub
按顺序执行 dump 语句
恢复 executed_requests_ / seen_requests_ / results_
```

- 表、索引、行都来自 `catalog_` + `TableHeap`；
- 有未提交事务时 `Serialize` 失败（不拍脏状态）；
- 新 follower 装快照后重放，再继续 apply 尾日志；
- 实测：snapshot index=5 bytes=194，清空 follower 后 `snapshot_install_done`，查回 `1 10 / 2 20`。

### 4.6 commit 后执行失败：fence

- leader `ExecuteLeaderSql` 失败 → `FenceLocked("leader execute failed after commit: ...")`；
- handler 追加 `kFence` 日志到 Raft；follower apply 后也 fence；
- 被 fence 节点拒绝后续读写（`ExecuteLocalSql`/`ExecuteLeaderSql` 返回错误）；
- 客户端收到 `ERROR: node fenced: ...`；
- 设计取舍：**不尝试 undo**（命令级 undo 不可靠），而是让副本停止服务，要求从快照/重建恢复；
- 这是“防止静默分歧”的保守方案，不是自动修复。

### 4.7 request_id 去重

- `executed_requests_` + `results_` 在状态机内；
- 快照 `Serialize` 写入 request_id + 输出；`Restore` 恢复；
- 重复 `ExecuteLeaderSql` 返回缓存结果，不重复执行；
- follower `Apply` 对已执行 request_id 直接跳过；
- leader 重启后不再按 `origin==self` 跳过：从 Raft 日志 apply 自己的命令，`executed_requests_` 保证只执行一次；
- 测试：`DuplicateApplyIsIdempotent`、`LeaderDuplicateRequestUsesExecutedCache`、`SnapshotRestoreKeepsRequestDedup`。

---

## 5. 验证结果（第二版）

### 5.1 单元测试

- `SqlCommandTest` 5 个；
- `SqlStateMachineTest` 16 个：
  - apply/readback、重复 apply、leader 去重、快照去重、事务命令、fence、no-op；
- 共 **21 个** SQL 复制相关单测通过。

### 5.2 单节点

```text
CREATE TABLE / INSERT / SELECT → OK
BEGIN; INSERT; INSERT; COMMIT; → 两行可见
snapshot index=6
```

### 5.3 3 节点 + kill leader

```text
leader=27331 → kill → 新 leader → SELECT/INSERT 成功 → 无重复
```

### 5.4 快照安装

```text
leader snapshot index=5 bytes=194
清空 follower → snapshot_install_done
follower SELECT → 1 10 / 2 20
```

### 5.5 fence

```text
INSERT ('not-an-int') → leader 执行失败 → sql_fenced
后续 SELECT → ERROR: node fenced: leader execute failed after commit
```

### 5.6 Windows / CI

- SQL RPC 支持 `--auth-token`：正确 token 可写读，错误 token 连接被拒绝；
- Windows 单节点 SQL 工具可运行；
- `ci.sh --quick` PASS；
- **全量 `bash scripts/linux/ci.sh` PASS**（build/unit/layer/docs/format/online backup/p4/p5/stress/ASan/TSan/UBSan/Valgrind/coverage）；
  TSan **0 races**；coverage **79.0% lines（3982/5039） / 93.0% functions（305/328）**
  （coverage 只统计 `src/replication`，`src/bustub_replica` 未计入；新增 SQL RPC 摊薄了比例）。

---

## 6. 运行

```bash
# 3 节点（各自 --id/--port，peers 相同）
build-linux-debug/bin/bustub-replica --id 0 --port 27300 \
  --peers 27300,27301,27302 \
  --db artifacts/sql/node0/bustub.db \
  --raft-data artifacts/sql/node0/raft \
  --snapshot-dir artifacts/sql/node0/snap \
  --hard-state artifacts/sql/node0/hs.bin \
  --wait-ms 3000 --serve

# 客户端（交互式才能跨命令保持事务）
build-linux-debug/bin/bustub-sql-client --ports 27300,27301,27302
bustub-sql> CREATE TABLE t(id INT, v INT);
bustub-sql> BEGIN;
bustub-sql> INSERT INTO t VALUES (1,10);
bustub-sql> COMMIT;
bustub-sql> SELECT * FROM t;
```

快照：

```bash
build-linux-debug/bin/raftctl --port 27300 --port 27301 --port 27302 --snapshot
```

---

## 7. 已知缺口 / 精进点

| 缺口 | 现状 | 下一步 |
|---|---|---|
| 命令级而非 WAL 记录级 | 依赖执行确定性 | 补 index/catalog WAL → Route A |
| fence 是停止服务，不是自动修复 | 需人工重建/快照恢复 | 自动 fence + operator 流程 |
| 事务只在同进程/同连接会话 | 客户端不能跨进程持有 txn | 服务端 session/txn_id 绑定客户端 |
| 事务失败/切主恢复 | 客户端 txn_id + promotion abort monitor；无完整客户端结果重放 | session manager + 结果确认 |
| 快照是物理快照 | 整文件读入内存；索引重建；大库慢 | 流式/root 重开 |
| 快照期间有活动事务失败 | 返回 false | checkpoint 屏障/等待事务结束 |
| 去重结果只在快照中恢复 | 未持久化到独立表 | 去重表进状态机快照（已做）+ 结果校验 |
| SQL RPC 认证 | 已支持 `--auth-token`；无 mTLS/RBAC/限流 | mTLS/RBAC/网关 |
| follower read | 已支持 leader 取 read_index + follower `min_apply_index` 等待；`follower_stale` 仍可显式选 | 读模式开关/指标 |
| 事务 session | 显式 per-txn map、txn_id 绑定/校验、promotion abort、commit_ts 由 Raft index 派生；客户端恢复未做 | 客户端结果重放 |
| 可观测 | SQL metrics/readyz/fence 指标已加；trace 未做 | trace/告警 |
| SQL 指标/trace 缺 | 只有错误日志 | 请求计数/延迟/trace id |
| 大事务/长 SQL | envelope ≤4MiB | 分片/流式 SQL 日志 |

---

## 8. 下一步检查清单

1. 全量 CI 已通过（ASan/TSan/UBSan/Valgrind + 143 旧 + 15 新）；
2. SQL RPC 接 `--auth-token`；
3. 事务 session：客户端 `txn_id` 绑定、promotion abort 已做；客户端结果重放/多 session 待补；
4. 去重结果进快照后，再验证“同一写重试”不重复；
5. 快照：增加 checkpoint 屏障、物理/流式快照；
6. `/metrics`、`/healthz`、`/readyz` 已加；trace/告警仍待补；
7. 如果坚持原计划：补 index/catalog WAL，切 WAL 记录级复制。
---

## 9. 对第一版方案的复查（本次修正/仍待改）

### 已修正

1. **leader `origin==self` 跳过 bug**：第一版 leader 重启后重放自己的命令会跳过，导致已提交写丢失；
   改为所有命令统一用 `executed_requests_` 去重，`Apply`/`ExecuteLeaderSql` 谁先执行都行。
2. **快照从命令日志升级为物理快照**：catalog + DB 文件 + 索引重建；SQL dump 保留 fallback。
3. **request_id 全局唯一**：客户端 one-shot 进程原本每次从 1 开始，会被去重表吃掉；
   改为时间戳+随机数生成。
4. **fence 传播/客户端错误**：执行失败写 `kFence` 日志；客户端立即报 `node fenced`，不再空转重试。
5. **decode 失败 fence 加锁**：避免在无锁路径修改 `fenced_`。
6. **快照期间活动事务保护**：`BuildSqlDumpLocked` 检测非空 `txns_` 直接拒绝拍快照。

### 仍值得精进

- 命令级复制仍依赖 SQL 执行确定性；最终应补 WAL 记录级/index/catalog；
- fence 后有 `rebuild_sql_replica.sh` / `watch_fenced_sql_replica.sh` 演示流程；生产 operator/K8s 自动摘除未做；
- 客户端已绑定 `txn_id`；新 leader promotion 会追加 `ABORT;`，但多 session/客户端结果重放未做；
- 逻辑 dump 大库会慢/占内存，需要 checkpoint 屏障/流式或物理快照；
- SQL RPC 已接 `--auth-token`；mTLS/RBAC 未做；
- follower read 已接 ReadIndex/apply 水位；Step 1 后默认 leader 读也走 ReadIndex，follower 默认读返回 NOT_LEADER；
- SQL 请求有 metrics/readyz；trace/告警还没做。
---

## 10. 步骤 1–3 的具体落地（2026-11-25）

### Step 1：认证 + 指标 + readyz

- `bustub-replica --auth-token ... --metrics-port ...`；
- `bustub-sql-client --auth-token ...`；
- `/metrics`：`sql_select_total`、`sql_write_total`、`sql_error_total`、`sql_fence_total`、
  `sql_follower_read_total`、`sql_follower_not_ready_total`、`sql_request_seconds`、
  `sql_fenced`、`sql_apply_lag`；
- `/healthz` 200；`/readyz` 在 fenced 时 503。

### Step 2：FENCE + 自动重建

- `SqlCommandStateMachine::FenceLocked` 写 `FENCE` 文件；
- 启动时如果 `FENCE` 存在，直接 fenced；
- `scripts/linux/rebuild_sql_replica.sh`：停进程、备份数据目录、空节点重建、等快照追平；
- `scripts/linux/watch_fenced_sql_replica.sh`：轮询 `/readyz`，看到 FENCE 自动调用重建；
- `--pid-file` 让工具写出进程 PID，供 controller 使用。

### Step 3：follower ReadIndex

- `SqlRequest.request_read_index`：leader 执行 ReadIndex/lease，返回 `read_index`；
- `SqlRequest.min_apply_index`：follower 等 `last_applied >= min_apply_index` 再读；
- `SqlReply.not_ready/read_index/applied_index`；
- `bustub-sql-client --read-follower`：先取 read_index，再指定 follower 读；
- 指标：`sql_follower_read_total` / `sql_follower_not_ready_total`。

### 新脚本

| 脚本 | 作用 |
|---|---|
| `scripts/linux/rebuild_sql_replica.sh` | fence 后重建单节点 |
| `scripts/linux/watch_fenced_sql_replica.sh` | 轮询 readyz + 自动重建 |