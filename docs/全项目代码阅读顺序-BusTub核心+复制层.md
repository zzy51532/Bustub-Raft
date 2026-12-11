# 全项目代码阅读顺序：BusTub 核心（P0–P4）+ 复制层（P0–P5）

> **先回答范围问题**：这个仓库**确实包含此前的 BusTub P0–P4 课程实现**，而且复制层是接在
> BusTub 的 WAL/LogManager 之上长出来的。之前的
> [`代码阅读顺序-从零复盘.md`](代码阅读顺序-从零复盘.md) **只覆盖了复制层**，没有把核心数据库部分
> 纳入阅读顺序；本文补全“整仓”的阅读路线。
>
> 分工：
> - **本文**：整仓地图、核心 P0–P4 阅读顺序、核心↔复制层的接线、统一排期；
> - [`bustub-p0-p4-function-guide-zh.md`](bustub-p0-p4-function-guide-zh.md)：P0–P4 的逐函数详解（工具书）；
> - [`代码阅读顺序-从零复盘.md`](代码阅读顺序-从零复盘.md)：复制层 L0–L8 的详细阅读顺序（分册）；
> - [`代码文件导读-功能串联.md`](代码文件导读-功能串联.md)：按文件查“谁调谁”。
>
> 行号会漂移，跳转用函数名搜索（`rg -n "BufferPoolManager::FetchPage"`）。

---

## 0. 仓库里到底有什么：项目映射表

BusTub 的课程项目范围由根 `CMakeLists.txt` 的 `P0_FILES`–`P4_FILES` 定义；复制层是额外的
`src/replication` + `tools/replicationd` + `test/recovery`。

| 项目 | 范围（源码） | 核心内容 | 对应测试（源码目录） | 当前状态 |
|---|---|---|---|---|
| **BusTub P0** | `src/primer/count_min_sketch.*` | Count-Min Sketch：近似频率统计 | `test/primer/count_min_sketch_test.cpp` | 已实现；代表性测试 13/13 |
| **BusTub P1** | `src/buffer/*`、`src/storage/disk/disk_scheduler.*`、`src/storage/page/page_guard.*` | Frame/Page、BufferPoolManager、LRU-K/ARC 替换器、DiskScheduler、PageGuard | `test/buffer/*`、`test/storage/page_guard_test.cpp`、`test/storage/disk_scheduler_test.cpp` | 已实现；BPM 代表测试 7/7 |
| **BusTub P2** | `src/storage/page/b_plus_tree_*`、`src/storage/index/{index_iterator,b_plus_tree}.cpp` | B+Tree 页格式、内部页/叶子页、分裂/合并、迭代器、tombstone | `test/storage/b_plus_tree_*` | 已实现；insert 代表测试 4/4 |
| **BusTub P3** | `src/execution/*executor.cpp`、`src/execution/execution_common.cpp`、`src/optimizer/*`、`src/planner/*` | Seq/Index Scan、Filter/Limit、Insert/Delete/Update、Aggregation、NLJ/HashJoin、External Sort、Window、优化器规则 | `test/execution/*`、`test/planner/*`、`test/optimizer/*` | 已实现；external sort 代表测试 3/3 |
| **BusTub P4** | `src/concurrency/{transaction_manager,watermark}.cpp`、MVCC/Undo 相关头文件 | Watermark、read_ts/commit_ts、版本链重建、Abort、GC、Serializable 验证 | `test/txn/*`、`test/concurrency/*` | 已实现；serializable 代表测试 4/4 |
| **BusTub WAL（桥接）** | `src/recovery/log_manager.*`、`src/include/recovery/log_record.h`、`src/storage/disk/disk_manager.*` | 本地 WAL 缓冲/刷盘、LSN、`AttachReplicatedWal` 集成点 | `test/recovery/*`（BusTub 部分） | 已实现，复制层依赖它 |
| **复制层** | `src/replication/*`、`src/include/replication/*`、`tools/replicationd`、`tools/raftctl`、`tools/lincheck`、`tools/showcase` | Raft、fsync-before-ACK、分段 WAL、快照、指标/日志、N=3/5 验证 | `test/recovery/*`（复制部分，143 用例） | 已完成目标 A（D1–D7） |

> 注意 1：源码里仍能看到 `TODO(P1): Add implementation` 这类注释，但函数体已经实现（模板注释残留）；
> 只有 **TopN/TopNPerGroup、部分可选路径** 是明确保留的占位实现，见 P0–P4 指南 §10。
>
> 注意 2：**BusTub SQL 引擎和网络复制层不是“SQL 透明复制”**。BusTub 的 `LogManager` 只通过
> `AttachReplicatedWal(&wal)` 接**进程内 harness**（`ReplicatedWal`，测试/`replication-demo` 用）；
> 真正的网络复制是独立进程 `replicationd` 里的 `ReplicaServer + TcpTransport`，驱动 KV/LogPrefix
> 状态机。这个边界在 §9.2 和 §13 会再讲一次。

---

## 1. 整仓地图：两层七段

```text
┌──────────────────────── BusTub 核心（P0–P4）────────────────────────┐
│ SQL → Binder → Planner → Optimizer → Executor                       │
│                                         │                           │
│                    ┌────────────────────┼────────────────────┐      │
│                    ▼                    ▼                    ▼      │
│              TableHeap/TablePage    B+Tree Index      TransactionMgr│
│                    │                    │                    │      │
│                    └────────────┬───────┴────────────────────┘      │
│                                 ▼                                   │
│                       BufferPoolManager（Frame/PageGuard）          │
│                                 │                                   │
│                                 ▼                                   │
│                       DiskScheduler → DiskManager                   │
│                                 │                                   │
│                                 ▼                                   │
│                       LogManager（WAL 缓冲/刷盘/LSN）                │
└─────────────────────────────────┬───────────────────────────────────┘
                                  │ AttachReplicatedWal（harness 接线）
                                  ▼
┌──────────────────────── 复制层（Raft/网络）─────────────────────────┐
│ ReplicatedWal（进程内模拟，测试）   ReplicaServer + TcpTransport（生产）│
│                                        │                             │
│                       Raft/PreVote/CheckQuorum                      │
│                       WalWriter（组提交）→ WalLog/WalFile           │
│                       SnapshotStore + InstallSnapshot               │
│                       Metrics/Logger/HttpServer                     │
└──────────────────────────────────────────────────────────────────────┘
```

**阅读顺序的原则**：先读“数据怎么从 SQL 落到磁盘”（核心 P0–P4），再读“落盘怎么变成多副本”
（复制层）。否则一上来读 `tcp_transport.cpp`，会不知道 Raft 日志和 WAL/快照的语义从哪来。

---

## 2. 推荐总顺序（先核心后复制）

```text
Phase A：BusTub 核心（6 段）
A0 跑 SQL + 建地图        0.5 天
A1 P0 Count-Min Sketch    0.5 天
A2 P1 Buffer Pool         1.5 天
A3 P2 B+Tree              2.0 天
A4 P3 Executor/Optimizer  2.0 天
A5 P4 MVCC/Transaction    2.0 天
A6 BusTub WAL/LogManager  0.5 天（→ 桥到复制层）

Phase B：复制层（见分册）
B0 跑 3 节点/演示
B1 L0/L1/L2 入口/契约/持久化原语
B2 L3 WAL/快照存储
B3 L4 Raft/复制核心（9 小节）
B4 L5 服务化
B5 L6/L7/L8 工具/测试/CI
```

**为什么不是先读复制层**：复制层的 `WalEntry`、`lsn_t`、`LogManager`、`StateMachine` 都来自
BusTub 核心；先读核心，复制层里 `ReplicatedWal::Append` / `ReplicaServer::Propose` 的“日志条目”
才有上下文。

---

## 3. Phase A0：跑起来 + 建地图（0.5 天）

### 3.1 跑 SQL

```bash
cmake --build build-linux -j"$(nproc)"
./build-linux/bin/bustub-shell
```

在 shell 里试：

```sql
CREATE TABLE t(a INT, b VARCHAR(8));
INSERT INTO t VALUES (1, 'x'), (2, 'y');
SELECT * FROM t;
EXPLAIN SELECT * FROM t WHERE a = 1;
```

再试 `b_plus_tree_printer`、`bustub-bpm-bench`、`bustub-btree-bench`（存在即可，不必全跑）。

### 3.2 读“地图类”文件（接口，不追实现）

| 顺序 | 文件 | 记住什么 |
|---|---|---|
| 1 | `src/include/common/config.h` | `PageSize`、`INVALID_PAGE_ID`、`INVALID_LSN`、`lsn_t` 类型 |
| 2 | `src/include/storage/page/page.h`、`src/include/storage/table/tuple.h` | Page 的 data 区、`RID`、Tuple 元数据 |
| 3 | `src/include/catalog/catalog.h`、`src/include/catalog/table_generator.h` | Catalog/TableInfo、列/索引元数据 |
| 4 | `src/include/storage/table/table_heap.h`、`table_page.h` | 表数据怎么落在 page 上 |
| 5 | `src/include/storage/disk/disk_manager.h` | 读写 page 的最底层 |
| 6 | 根 `CMakeLists.txt` 的 `P0_FILES`–`P4_FILES` | 课程项目范围，别把可选路径当必读 |

**阶段验收**：说出 `INSERT` 一行数据要经过哪些层（executor → table heap → buffer pool → disk）；能区分 `Page`/`Frame`/`RID`/`Tuple`。

---

## 4. Phase A1：P0 Count-Min Sketch（0.5 天）

### 4.1 阅读顺序

1. `src/include/primer/count_min_sketch.h`：`width/depth`、哈希函数、计数器矩阵；
2. `src/primer/count_min_sketch.cpp`：构造 → `Insert`（每行加一）→ `Count`（取最小值）→ 私有辅助函数；
3. `test/primer/count_min_sketch_test.cpp`：先读测试用例，确认“误差上界/哈希冲突”的预期。

### 4.2 要能回答

- 为什么 Count-Min Sketch 的估计只会偏大不会偏小？
- `width` 和 `depth` 分别控制什么误差？
- 它和数据库优化器/统计信息有什么关系？（可讲“近似统计”思想，不夸大实际接入）

**阶段验收**：手算一个 2×3 矩阵的插入/查询；解释 `std::min` 为什么是正确估计。

---

## 5. Phase A2：P1 内存页、替换器与磁盘调度（1.5 天）

> 对应 `bustub-p0-p4-function-guide-zh.md` §5，但按“依赖顺序”读，不要按文件顺序。

### 5.1 阅读顺序

1. **`FrameHeader`**（`src/include/buffer/buffer_pool_manager.h`）：frame_id、pin_count、dirty、page_id、latch；
2. **`PageGuard`**（`src/include/storage/page/page_guard.h` + `src/storage/page/page_guard.cpp`）：
   - `ReadPageGuard/WritePageGuard` 的构造/析构/`Drop()`；
   - RAII：构造拿读/写锁 + pin，析构释放；
   - `CheckedReadPage/CheckedWritePage` 与直接 `ReadPage` 的失败语义差异；
3. **`DiskScheduler`**（`src/storage/disk/disk_scheduler.h/.cpp`）：请求队列、Promise/Future、`Schedule`；
4. **替换器**：
   - `src/include/buffer/lru_k_replacer.h` + `.cpp`：`RecordAccess/Evict/SetEvictable/Remove`，k-distance，+∞ 组；
   - `src/include/buffer/arc_replacer.h` + `.cpp`：ARC 的 T1/T2/B1/B2 列表、ghost 命中、替换策略；
5. **`BufferPoolManager`**（`src/buffer/buffer_pool_manager.cpp`）：
   - `NewPage/FetchPage/UnpinPage/FlushPage/DeletePage`；
   - page table、free list、replacer、`page_latch` 的锁顺序；
   - 为什么“pin 住的页不能被驱逐”、dirty page 何时刷盘；
6. 测试：`test/buffer/buffer_pool_manager_test.cpp` → `page_guard_test.cpp` → `disk_scheduler_test.cpp` → `lru_k_replacer_test.cpp` / `arc_replacer_test.cpp`。

### 5.2 不变量（读的时候写下来）

- `pin_count > 0` 的 frame 不能被 evict；
- 同一 page 在 page table 里最多一个 frame；
- 读 guard 不阻塞其他读，写 guard 互斥；
- 驱逐前必须 flush dirty page；
- 锁顺序：先 page table/frame latch，再 replacer latch（以源码为准，读的时候确认）。

### 5.3 要能回答

- `FetchPage` 命中/未命中各走什么路径？未命中时谁负责从磁盘读？
- `PageGuard` 析构和显式 `Drop()` 的区别？异常路径会不会泄漏 pin？
- LRU-K 的 k-distance 怎么算？为什么“访问次数 < k”的帧优先被驱逐？
- ARC 相比 LRU-K 多维护了什么？ghost list 解决什么问题？

**阶段验收**：画 `FetchPage` 的流程图，标出 pin/latch/dirty/replacer 的变化；能解释一次 `SELECT` 读页的完整路径。

---

## 6. Phase A3：P2 B+Tree（2 天）

> 对应 P0–P4 指南 §6。顺序：页格式 → 单页操作 → 树操作 → 并发/迭代器。

### 6.1 阅读顺序

1. **`BPlusTreePage`**（`src/include/storage/page/b_plus_tree_page.h` + `.cpp`）：
   page_type、size、max_size、parent_page_id；`IsLeafPage/IsRootPage`；
2. **`BPlusTreeInternalPage`**（头 + `.cpp`）：
   `KeyAt/ValueAt`（value 是 child page id）、`Lookup`、`Insert`/`InsertAfter`、`Remove`、`MoveHalfTo/MoveAllTo`；
3. **`BPlusTreeLeafPage`**（头 + `.cpp`）：
   `KeyAt/RIDAt`、`Lookup`、`Insert`、`Remove`、next_page_id、`MoveHalfTo`；
4. **`IndexIterator`**（`src/include/storage/index/index_iterator.h` + `.cpp`）：叶子链表的 `operator++/operator*`；
5. **`BPlusTree`**（`src/include/storage/index/b_plus_tree.h` + `src/storage/index/b_plus_tree.cpp`）：
   - `GetValue`（从 root 到 leaf）；
   - `Insert`：递归/迭代下降 → 叶子插入 → 分裂 → 父节点插入 separator → 根分裂；
   - `Delete`：删除 → 下溢 → 借/合并 → 根收缩；
   - tombstone（删除标记）与迭代器的一致性；
   - latch crabbing 的顺序（读/写锁释放时机）；
6. **`BPlusTreeDebug`**：打印树结构，调试时用；
7. 测试：`b_plus_tree_insert_test` → `delete_test` → `sequential_scale_test` → `concurrent_test` → `tombstone_test`。

### 6.2 不变量

- 所有叶子在同一深度；
- 内部页 key 有序、child 指针有效；
- 叶子 `next_page_id` 形成有序链表；
- 非根节点至少半满（具体阈值看 `max_size` 公式）；
- 根节点特殊：叶子根 / 内部根，收缩规则不同；
- 并发：latch crabbing 必须先拿父再拿子，释放顺序相反。

### 6.3 要能回答

- 插入导致根分裂时，树高怎么变？`parent_page_id` 怎么更新？
- 删除下溢时“借”和“合并”的判定条件？为什么先借再合并？
- 迭代器在并发插入/删除下怎么保证不跳过/不重复？
- B+Tree 和 BufferPoolManager 的交互点在哪（每个 page 操作都要 Fetch/Guard）？

**阶段验收**：手画 3 层 B+Tree 的一次插入分裂；能从 `BPlusTree::Insert` 追到 `BufferPoolManager::FetchPage`。

---

## 7. Phase A4：P3 执行器与优化器（2 天）

> 对应 P0–P4 指南 §7/§8。先读“数据流”，再读“优化规则”。

### 7.1 阅读顺序

1. **执行器公共层**：
   - `src/include/execution/executor.h`、`executor_context.h`：`Init/Next` 火山模型；
   - `src/execution/execution_common.cpp`：排序比较器、MVCC 重建辅助（P3/P4 共用，先看函数签名）；
   - `src/execution/plan_node.cpp`、`executor_factory.cpp`：计划节点 → 执行器；
2. **扫描**：`seq_scan_executor.cpp` → `index_scan_executor.cpp`（索引扫描怎么用 B+Tree）；
3. **过滤/限制**：`filter_executor.cpp` → `limit_executor.cpp`；
4. **写**：`insert_executor.cpp` → `delete_executor.cpp` → `update_executor.cpp`（注意 Undo Log/write set）；
5. **聚合**：`aggregation_executor.cpp`（hash aggregation / group by）；
6. **连接**：`nested_loop_join_executor.cpp` → `hash_join_executor.cpp` → `nested_index_join_executor.cpp`；
7. **排序**：`external_merge_sort_executor.cpp`（内存不足时落盘、多路归并）；
8. **窗口**：`window_function_executor.cpp`；
9. **优化器**：`src/optimizer/*`，重点看 `SeqScan → IndexScan`、`NestedLoopJoin → HashJoin` 两条规则；
10. 测试：`test/execution/external_merge_sort_test.cpp`、`test/txn/txn_executor_test.cpp`、`test/optimizer/*`。

### 7.2 要能回答

- 火山模型 `Init/Next` 的调用栈长什么样？一次 `SELECT * FROM t WHERE a=1` 的 executor 树是什么？
- Hash Join 的 build/probe 阶段各做什么？内存不够怎么办？
- External Merge Sort 的 run 生成/归并流程？为什么需要多趟？
- `SeqScan → IndexScan` 优化规则在什么条件下触发？代价怎么估？
- 插入/更新的 Undo Log 是在哪一层生成的？

**阶段验收**：画一条 `SELECT/INSERT` 的 executor 调用链；能说出优化器规则改写了哪个 plan node。

---

## 8. Phase A5：P4 MVCC / 事务（2 天）

> 对应 P0–P4 指南 §9。这是 BusTub 核心最抽象的一部分，建议先读测试再读实现。

### 8.1 阅读顺序

1. **`Watermark`**（`src/include/concurrency/watermark.h` + `.cpp`）：低水位/提交时间戳集合，GC 的安全边界；
2. **`TransactionManager` 头文件**（`src/include/concurrency/transaction_manager.h`）：
   `Begin/Commit/Abort`、`read_ts_/commit_ts_`、事务状态、`txn_map_`；
3. **Undo Log/版本链**（`src/include/concurrency/transaction.h`、`undo_log.h` 等）：
   旧版本存哪、`prev_lsn`/`prev_version` 怎么串；
4. **`execution_common.cpp` 的 MVCC 重建**：
   给定 `read_ts` 和当前 tuple + undo chain，怎么重建“读时刻”的 tuple；
5. **`TransactionManager::Commit`**：写 commit_ts、更新版本链、清理；
6. **`Abort`**：沿 Undo Log 回滚、恢复索引/表、标记事务；
7. **`GarbageCollection`**：Watermark 以下、没有活跃事务需要的旧版本怎么删；
8. **`VerifyTxn`（Serializable 验证）**：读写集/时间戳约束、冲突判断；
9. 测试：`test/txn/txn_timestamp_test.cpp` → `txn_abort_serializable_test.cpp` → `txn_scan_test.cpp` → `txn_index_test.cpp` → `txn_executor_test.cpp`。

### 8.2 三个时间概念

- `read_ts_`：事务开始时看到的快照时间；
- `commit_ts_`：提交后被其他事务看到的时间；
- `TransactionTempTs`：事务自己的临时时间戳，标识“当前事务未提交的写”。

### 8.3 要能回答

- 为什么需要 Watermark？没有它 GC 会删掉什么？
- 读操作怎么用 undo log 重建旧版本？如果 undo 链断了会怎样？
- Abort 和 Rollback 的代价差在哪？索引项怎么恢复？
- Serializable 验证的冲突条件是什么？为什么它比 2PL 轻/重？
- MVCC 与复制层的关系：为什么复制层只需要“日志顺序”，不需要事务可见性？

**阶段验收**：手画一个 `T1 写 x=1, T2 读 x` 的版本链和 read_ts 选择；能解释一次 Abort 的 undo 顺序。

---

## 9. Phase A6：BusTub WAL / LogManager（0.5 天，桥接复制层）

### 9.1 阅读顺序

1. `src/include/recovery/log_record.h`：日志记录类型/头部（size、lsn、txn_id、prev_lsn、type）；
2. `src/include/recovery/log_manager.h` + `src/recovery/log_manager.cpp`：
   - `AppendLogRecord`：分配 LSN → 序列化到 `log_buffer_` → 满/超时唤醒 flush；
   - `RunFlushThread/ForceFlush`：批量写盘、推进 `persistent_lsn_`；
   - `AttachReplicatedWal`：**唯一的复制层接线点**；
   - `GetReplicatedCommittedLsn/WaitForReplicated`：复制模式下的提交等待；
3. `src/include/storage/disk/disk_manager.h`：WAL 文件读写接口；
4. `tools/replication-demo/replication-demo.cpp`：看 `log_manager.AttachReplicatedWal(&wal)` 的完整用法（进程内 harness，不是网络复制）。

### 9.2 关键边界（必须理解）

```text
BusTub SQL 写入 → LogManager::AppendLogRecord
                    │
                    ├─ 未 attach：本地 WAL，刷盘后返回 LSN
                    └─ attach ReplicatedWal（harness）：
                         ReplicatedWal::Append → 进程内多数派 → 返回 LSN
```

- 这条链路是**日志级复制**，不是“SQL 执行结果复制”；
- 网络复制 `replicationd` 走的是 `ReplicaServer` + KV/LogPrefix 状态机，**不经过 BusTub SQL 引擎**；
- 所以面试时不要说“BusTub 的 SQL 查询会自动复制到 3 个节点”；准确说法是
  “复制层接在 WAL/LogManager 这一层；网络实现是独立复制进程，SQL 引擎与网络复制之间目前是
  harness 级接线”。

### 9.3 要能回答

- `AppendLogRecord` 返回的 LSN 在 attach 前/后语义有什么不同？
- 为什么 `WaitForReplicated` 要按 LSN 等，而不是按“事务 id”等？
- `persistent_lsn_` 和复制层的 `commit_index` 是什么关系？

**阶段验收**：能画“SQL 写 → LogManager →（本地 WAL / harness 复制）”两条分支；能解释为什么网络复制层不直接复用 SQL executor。

---

## 10. Phase B：复制层阅读顺序（摘要，详见分册）

完整细节见 [`代码阅读顺序-从零复盘.md`](代码阅读顺序-从零复盘.md)。整仓视角只需记住：

| 段 | 内容 | 关键文件 |
|---|---|---|
| B0 | 跑 3 节点 + showcase，建立行为地图 | `scripts/linux/run_pinned_cluster.sh`、`tools/showcase/showcase.py` |
| B1 | L0/L1/L2：入口/契约/持久化原语 | `replicationd.cpp`、`config.h`、`wal_entry.h`、`file_util`、`wal_record` |
| B2 | L3：分段 WAL、组提交、快照 | `wal_log`、`wal_writer`、`snapshot_store` |
| B3 | L4：Raft/复制核心（9 小节） | `tcp_transport.h/.cpp` |
| B4 | L5：服务化 | `http_server`、`metrics`、`log`、`startup` |
| B5 | L6/L7/L8：工具/测试/CI | `raftctl`、`lincheck`、`test/recovery`、`ci.sh` |

**与核心的对应关系**：

- `WalEntry` ↔ BusTub `LogRecord`（都是“日志条目”，字段/用途不同）；
- 复制层 `LogStore` ↔ BusTub 内存日志/`LogManager` 的日志缓冲；
- 复制层 `StateMachine` ↔ BusTub 执行器+表/索引的“状态”抽象（复制层是 KV/LogPrefix 简化版）；
- 复制层 `SnapshotStore` ↔ BusTub 的 checkpoint/恢复思想（BusTub 课程主路径没有完整 checkpoint，复制层补了）。

---

## 11. 全链路：一条 SQL 写 + 一条复制写

### 11.1 BusTub 单机写（P3/P4）

```text
bustub-shell
 → Binder::BindInsert
 → Planner::PlanInsert
 → Optimizer（可选规则）
 → InsertExecutor::Next
 → TableHeap::InsertTuple
 → TablePage / BufferPoolManager::FetchPage(WritePageGuard)
 → DiskScheduler::Schedule（脏页刷盘）
 → LogManager::AppendLogRecord（WAL）
 → TransactionManager::Commit
```

### 11.2 复制层写（网络）

```text
raftctl --propose
 → TcpTransport::Propose
 → ReplicaServer::ServeConnection dispatch
 → ReplicaServer::Propose（leader）
 → LogStore::Append
 → WalWriter::Append（组提交）
 → WalLog::AppendBatch（WALR 记录 + fsync）
 → ReplicateOnce（AppendEntries 到多数派）
 → AdvanceCommitLocked（只提交当前任期）
 → ApplyCommitted（KV/LogPrefix 状态机）
 → ProposeReply（ACK）
```

**两条链的交叉点**：只有 `LogManager`/`ReplicatedWal` harness 这一处；网络复制层不直接调用 SQL executor。
读代码时不要把两张图混成一张。

---

## 12. 统一排期

### 12.1 七天：只复盘复制层（面试/演示冲刺）

见 [`代码阅读顺序-从零复盘.md`](代码阅读顺序-从零复盘.md) §12；每天 4–5 小时，第 1 天先跑起来。

### 12.2 十四天：核心 + 复制层（完整复盘，推荐）

| 天 | 上午 | 下午 | 产出 |
|---|---|---|---|
| 1 | A0 跑 SQL/建地图 | A1 P0 CMS | 整仓地图 + CMS 笔记 |
| 2 | A2 FrameHeader/PageGuard | A2 DiskScheduler/LRU-K/ARC | 页生命周期图 |
| 3 | A2 BufferPoolManager | A2 测试 + 画 FetchPage 流程 | BufferPool 流程图 |
| 4 | A3 BPlusTreePage/Internal/Leaf | A3 BPlusTree Insert | 插入分裂图 |
| 5 | A3 BPlusTree Delete/迭代器 | A3 并发/tombstone/测试 | 删除合并图 |
| 6 | A4 Seq/Index Scan/Filter/Limit | A4 Insert/Update/Delete | executor 树 |
| 7 | A4 Aggregate/Join/Sort/Window | A4 优化器规则 | 优化器规则表 |
| 8 | A5 Watermark/TxnManager | A5 Undo/版本链重建 | 版本链图 |
| 9 | A5 Commit/Abort/GC/VerifyTxn | A5 测试 + 手画 T1/T2 | MVCC 时序图 |
| 10 | A6 LogManager/WAL | A6 replication-demo 接线 | 两条写路径对比 |
| 11 | B1/B2 复制层入口/契约/存储 | B2 WalLog/WalWriter | WAL/组提交图 |
| 12 | B3 Raft 选举/复制 | B3 Propose/Apply/Query | 写/选举调用链 |
| 13 | B3 快照安装 + B4 服务化 | B5 工具/指标/日志 | 快照/指标清单 |
| 14 | B5 测试/CI | 不看代码画总图 + 30 分钟口述 | 复盘总结 |

### 12.3 二十一天：加“改动 + 验证”

在十四天基础上：
- 第 15–17 天：给 BusTub 核心加一个小改动（如给某个 executor 补指标），跑对应测试；
- 第 18–19 天：给复制层加一个小改动（如 `raftctl` 新命令），跑 `ci.sh --quick`；
- 第 20–21 天：读 `replicated_wal.*` 旧 harness，理解“为什么测试用进程内模拟、生产用网络”。

---

## 13. 全项目自测题

**核心 P0–P4**
1. BufferPool 的 `FetchPage` 命中/未命中路径？pin/latch 何时释放？
2. LRU-K 的 k-distance 与 +∞ 组怎么定义？ARC 的 ghost list 解决什么？
3. B+Tree 插入根分裂后树高/父指针怎么更新？删除下溢借/合并条件？
4. 火山模型 `Init/Next` 的调用栈？Hash Join build/probe 各做什么？
5. External Merge Sort 为什么要多趟归并？run 怎么生成？
6. MVCC 的 `read_ts_/commit_ts_/TransactionTempTs` 分别是什么？
7. Undo Log 怎么把旧版本串起来？Abort 怎么回滚？
8. Watermark 为什么能保证 GC 安全？
9. Serializable 验证的冲突条件？
10. BusTub `LogManager::AppendLogRecord` 在 attach 复制层前后语义差异？

**复制层**
11. fsync-before-ACK 的三段在哪？
12. 为什么只提交当前任期？leader no-op/current-term committed 对读点有什么意义？
13. PreVote 为什么不持久化？CheckQuorum 宽限期为什么 3×timeout？
14. 组提交 500µs 窗口的折中？WalLog 怎么做到整批 fsync？跨段成本在哪？
15. 快照为什么先 Save 再 GC WAL？InstallSnapshot 为什么分块/可续传？
16. Query 的 ReadIndex 如何做读时刻多数派心跳确认？为什么分区旧 leader 必须失败？
17. N=5 三项测试分别断言什么？没覆盖什么？
18. 143 用例 / 79.0% 覆盖 / TSan 0 races 的测量条件？
19. 两套 WAL magic（WAL1/WALR）为什么不统一？
20. BusTub SQL 和网络复制层的接线边界是什么？

---

## 14. 避坑清单

1. **不要从 `tcp_transport.cpp` 第 1 行读**：先按分册 §7 的九个小节读；
2. **不要先读 `replicated_wal.*`**：它是 harness；先读 `ReplicaServer`/`TcpTransport`，再回看；
3. **不要把 BusTub SQL 和网络复制混成一条链**：SQL 只通过 `LogManager` harness 接线；
4. **TODO 注释不等于没实现**：很多是模板残留；用测试/函数体判断；
5. **P0–P4 的“提交范围”看 CMake**：`TopN/TopNPerGroup` 等可选路径是占位，不要当必读；
6. **行号会漂移**：用函数名 `rg`；文档 lint 只校验符号存在；
7. **先读测试再读实现**：测试是最便宜的行为文档；
8. **失败路径才是正确性**：`pin_count` 泄漏、undo 链断、fsync 失败、半条记录，这些比正常路径更值得读。

---

## 15. 文档地图（按用途）

| 你想做什么 | 打开 |
|---|---|
| 整仓从零读一遍 | 本文 |
| 查 P0–P4 某个函数干什么 | [`bustub-p0-p4-function-guide-zh.md`](bustub-p0-p4-function-guide-zh.md) |
| 复制层详细阅读顺序 | [`代码阅读顺序-从零复盘.md`](代码阅读顺序-从零复盘.md) |
| 按文件查调用关系 | [`代码文件导读-功能串联.md`](代码文件导读-功能串联.md) |
| 看时序图 | [`时序图-Raft操作代码级.md`](时序图-Raft操作代码级.md) |
| 看指标口径 | [`指标说明.md`](指标说明.md) |
| 看已知债/边界 | [`优化评审-实际使用与代码整洁度.md`](优化评审-实际使用与代码整洁度.md) |
| 看 D1–D7 改了什么 | [`方案A-整洁度与可观测性实施计划.md`](方案A-整洁度与可观测性实施计划.md) |
| 面试问题 | [`interview/项目完成版-面试问题清单.md`](interview/项目完成版-面试问题清单.md) |
