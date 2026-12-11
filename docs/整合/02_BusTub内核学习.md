# BusTub 内核学习：P0–P4 模块地图、关键代码与面试准备

> **一句话定位**：这不是又一份"逐函数说明书"，而是把散落在 `docs/` 与 `面试资料/` 里的 BusTub 学习材料，按"**模块地图 → 关键代码/不变量 → 端到端链路 → 与复制层的关系 → 面试题 → 阅读路线**"重新组织成一份可以顺着读、也可以反查的整合稿。
>
> **适用对象**：已经能编译/跑通 BusTub，想系统复盘 P0–P4 内核，并准备把这段经历讲成面试答案的人。
>
> **代码锚点约定**：本文只写"文件路径 + 类型/函数名"，不写行号。行号会随代码演进漂移，用函数名搜索才是稳定锚点，例如：
>
> ```powershell
> rg -n "BufferPoolManager::FetchPage" src/
> rg -n "BPlusTree<.*>::Insert" src/
> rg -n "TransactionManager::Commit" src/
> ```
>
> **与其他文档的关系**（相对 `docs/` 下真实存在的文件）：
>
> - 逐函数工具书：[`bustub-p0-p4-function-guide-zh.md`](../bustub-p0-p4-function-guide-zh.md)；
> - 整仓（核心 + 复制层）阅读顺序：[`全项目代码阅读顺序-BusTub核心+复制层.md`](../全项目代码阅读顺序-BusTub核心+复制层.md)；
> - 复制层分册：[`代码阅读顺序-从零复盘.md`](../代码阅读顺序-从零复盘.md)；
> - 按文件查调用关系：[`代码文件导读-功能串联.md`](../代码文件导读-功能串联.md)；
> - SQL 命令级复制 MVP 的实现与缺口：[`SQL复制MVP实现说明.md`](../SQL复制MVP实现说明.md)；
> - 复制层 P0–P5 讲解稿：[`talks/README.md`](../talks/README.md)；
> - 面试问题清单（复制层视角）：[`interview/项目完成版-面试问题清单.md`](../interview/项目完成版-面试问题清单.md)、[`interview/深水区问题库-分布式系统与数据库内核.md`](../interview/深水区问题库-分布式系统与数据库内核.md)。
>
> 面试资料目录（不在 `docs/` 下，按约定用行内代码标注，不做链接）：
> `面试资料/05_BusTub实现与项目分析/项目分析报告/`、`面试资料/05_BusTub实现与项目分析/实现与工程背景/BusTub_各Lab实现详解.md`、`面试资料/05_BusTub实现与项目分析/BusTub_P0数据结构与后续设计的传承.md`。

---

## 目录

- §0 先读这一页：范围、边界、事实校正
- §1 全局地图：一次 SQL 的七层
- §2 逐模块：关键代码与不变量（P0 / P1 / P2 / P3 / P4 / WAL / 支撑模块）
- §3 端到端读写链路（SELECT / INSERT / UPDATE / DELETE / 页 / 事务 / 恢复）
- §4 与复制层的关系：单机内核 ≠ 复制层
- §5 常见面试题 32 道（按模块分组，含追问与危险答案）
- §6 14 天阅读/练习路线 + 自测清单
- §7 附录：代码锚点速查、测试地图、文档地图、术语表

---

## 0. 先读这一页：范围、边界、事实校正

### 0.1 这份文档回答什么

1. BusTub 的 P0–P4 各自在数据库里承担什么职责，源码在哪里；
2. 每个模块**必须记住的代码路径与不变量**（面试时能画出来、说清楚的那部分）；
3. 一条 SQL 从解析到落盘、一条事务从 BEGIN 到 COMMIT/ABORT 的完整链路；
4. BusTub 单机内核与仓库里复制层的**真实接缝**——哪些是打通的，哪些只是 harness 或命令级 MVP；
5. 32 道内核面试题及"危险答案"，以及一条 14 天可执行的复盘路线。

本文**不**追求覆盖每个函数（那是指南文档的职责），而追求"读完能自己画出图、能接住追问"。

### 0.2 当前仓库里"BusTub 内核"到底包含什么

先纠正一个最常见的误解：这个仓库不是"纯 starter code"，也不是"与课程无关的魔改"。它同时包含四类东西：

| 类别 | 内容 | 位置 | 现状 |
|---|---|---|---|
| 课程 P0–P4 提交范围 | 由根 `CMakeLists.txt` 的 `P0_FILES`–`P4_FILES` 定义 | `src/primer`、`src/buffer`、`src/storage`、`src/execution`、`src/concurrency` | 已实现（以函数体与测试为准） |
| 超出课程提交范围的参考实现 | LogManager、LogRecovery、CheckpointManager、LockManager、表统计（HLL）、部分工具 | `src/recovery`、`src/concurrency`、`src/catalog/table_statistics.h` | 已实现，但部分**未接进 SQL 主路径**（见 §2.6、§3.7） |
| 课程明确保留的占位 | TopN/TopNPerGroup、SortExecutor、列剪枝、SortLimitAsTopN、可扩展/线性哈希、容器层哈希表 | `src/execution`、`src/optimizer`、`src/container`、`src/storage/page` | 桩/直通/抛 `NotImplementedException` |
| 复制层（本仓库增量） | Raft/网络复制 `src/replication` + `tools/replicationd`；SQL 命令级复制 `src/bustub_replica` + `tools/bustub-replica` | `src/replication`、`src/bustub_replica`、`tools/` | 独立于单机 SQL 内核，见 §4 |

> **判定"实现没实现"的正确方法**：看函数体 + 跑对应测试，不要看注释。源码里大量 `TODO(P1)/TODO(P3)` 是课程模板残留，函数体其实已经写满（BufferPoolManager、ArcReplacer、PageGuard、DiskScheduler、execution_common 都是这种）。

### 0.3 完整项目边界：单机 SQL 内核 ≠ 复制层

这是本文最重要的边界声明，面试时也必须守住：

```text
┌─────────────────────────────────────────────────────────────┐
│ BusTub 单机 SQL 内核（本文 §1–§3 的主角）                    │
│                                                             │
│ SQL → Binder → Planner → Optimizer → Executor                │
│        → TableHeap / B+Tree / TransactionManager(MVCC)       │
│        → BufferPoolManager(PageGuard) → DiskScheduler        │
│        → DiskManager（数据页）                                │
│        → LogManager（WAL，可选；默认 enable_logging=false）  │
└───────────────────────────┬─────────────────────────────────┘
                            │ 接缝只有三处，且都不是"SQL 透明复制"
                            │
      ┌─────────────────────┼─────────────────────────┐
      ▼                     ▼                         ▼
┌───────────────┐   ┌──────────────────────┐   ┌────────────────────────┐
│ WAL 搬运接缝（内存/TCP） │   │ 网络 Raft 复制进程    │   │ SQL 命令级复制 MVP      │
│ ReplicatedWal  │   │ replicationd          │   │ bustub-replica          │
│ 挂在 LogManager│   │ KV/LogPrefix 状态机   │   │ 每条 SQL 作为一个 Raft  │
│ 测试/demo 用   │   │ 不经过 BusTub SQL 引擎│   │ 命令；follower 重放 SQL │
└───────────────┘   └──────────────────────┘   └────────────────────────┘
```

要点：

1. **BusTubInstance 默认 `enable_logging=false`**：此时 WAL 里基本只有事务控制记录；打开 logging 后，`TableHeap` 会为 `INSERT/UPDATE/NEWPAGE` 追加数据页 `LogRecord`。但 **B+Tree 索引和 catalog 仍没有 WAL**，所以仍不能靠 WAL 单独恢复完整数据库。
2. `LogManager::AttachReplicatedWal(&wal)` 是 **WAL 搬运接缝**：`ReplicatedWal` 默认用内存副本，也支持 `SetTcpTransport` 走真实 socket 到 `replicationd`（`tools/replication-demo` 就是这么做的）；但 follower 只是保存 WAL/KV payload，**不会 apply 成 BusTub 表/索引状态**。
3. 网络复制 `replicationd` 有自己的 Raft 日志、WAL 分段、状态机（`KvStateMachine`/`LogPrefixStateMachine`），**不经过 BusTub 的 SQL executor**。
4. 新加的 `bustub-replica` 是**命令级 SQL 复制 MVP**：Raft 提交的是 SQL 字符串（envelope），leader 提交后执行，follower 按序重放同一条 SQL。它依赖 SQL 执行确定性，不是"SQL 透明复制"，也不是 WAL 记录级复制。
5. 所以正确的说法是：
   > "复制层接在 WAL/日志与命令状态机这一层；BusTub 单机内核提供页、索引、事务语义，网络复制是独立的 Raft 进程；SQL 复制目前是命令级 MVP，不是 SQL 透明复制。"

### 0.4 事实校正表：旧材料与当前源码不一致的地方

整合旧文档时发现若干"结论已过期"或"只对某个 fork 成立"的说法。下表按当前源码校正（这也是面试时避免被问穿的清单）：

| 常见旧说法 | 当前事实 | 证据（源码锚点） |
|---|---|---|
| P0 = Trie/HLL/ORSet/SkipList 六个结构 | `P0_FILES` 只收 `Count-Min Sketch`；`src/primer` 下其余结构也已实现，但不在 P0 提交范围；HLL 额外被接进表统计 | 根 `CMakeLists.txt`、`src/primer/*.cpp`、`src/include/catalog/table_statistics.h` |
| `LogManager`/`LogRecovery`/`CheckpointManager` 是空壳 | 均已实现（WAL 缓冲+刷盘线程、Redo/Undo、quiesce+刷盘） | `src/recovery/log_manager.cpp`、`log_recovery.cpp`、`checkpoint_manager.cpp` |
| `LockManager` 未实现 | 已实现完整的表/行锁与死锁检测；但 SQL 主路径只在 `TableHeap::InsertTuple` 里用行锁，其他并发控制靠 MVCC/OCC | `src/concurrency/lock_manager.cpp`、`src/storage/table/table_heap.cpp`、`src/include/execution/executor_context.h` |
| B+Tree 用 latch crabbing | 主路径是**树级读写锁**（`tree_latch_`）；`Context`/`header_page_`/`write_set_` 是 crabbing 脚手架但未被主路径使用 | `src/storage/index/b_plus_tree.cpp`、`src/include/storage/index/b_plus_tree.h` |
| External Merge Sort 会落盘多路归并 | 当前实现是**内存 `std::stable_sort`**，接口/注释模拟外排 | `src/execution/external_merge_sort_executor.cpp` |
| BusTub 写路径有完整 WAL | 只有事务控制记录（BEGIN/COMMIT/ABORT）；数据页日志未被执行器写入 | `src/concurrency/transaction_manager.cpp`、`grep AppendLogRecord src/` |
| SQL 查询会自动复制到 3 节点 | 不是。见 §0.3 | `src/include/recovery/log_manager.h`、`tools/replicationd/`、`tools/bustub-replica/main.cpp` |

> 提醒：`面试资料/.../项目分析报告/` 中不少报告写于这些改造之前（例如仍称 LogManager 为 stub）。引用面试资料时，**结论要以当前源码复核**。

---

## 1. 全局地图：一次 SQL 的七层

### 1.1 分层图

```text
                         ┌──────────────────────────────┐
SQL 文本 ───────────────►│ Binder                        │  把名字解析成 Bound*
                         │ binder.cpp / bind_*.cpp       │
                         └──────────────┬───────────────┘
                                        ▼
                         ┌──────────────────────────────┐
                         │ Planner                       │  Bound* → AbstractPlanNodeRef
                         │ planner.cpp / plan_*.cpp      │  + AbstractExpressionRef
                         └──────────────┬───────────────┘
                                        ▼
                         ┌──────────────────────────────┐
                         │ Optimizer（规则式重写）        │  投影合并、谓词下推、
                         │ optimizer*.cpp               │  NLJ→HashJoin、SeqScan→IndexScan…
                         └──────────────┬───────────────┘
                                        ▼
                         ┌──────────────────────────────┐
                         │ ExecutionEngine + Factory     │  计划树 → 执行器树
                         │ execution_engine.h            │  Init / Next(batch)
                         └──────────────┬───────────────┘
             ┌──────────────────────────┼───────────────────────────┐
             ▼                          ▼                           ▼
   ┌──────────────────┐      ┌────────────────────┐      ┌─────────────────────┐
   │ TableHeap/TablePage│    │ B+Tree 索引        │      │ TransactionManager  │
   │ 堆表（槽页）       │      │ 索引键→RID         │      │ MVCC/Undo/Watermark │
   └────────┬─────────┘      └─────────┬──────────┘      └──────────┬──────────┘
            └──────────────┬───────────┴────────────────────────────┘
                           ▼
              ┌──────────────────────────────┐
              │ BufferPoolManager            │  page_id → frame；pin/脏页/替换
              │ FrameHeader / PageGuard / ARC│
              └──────────────┬───────────────┘
                             ▼
              ┌──────────────────────────────┐
              │ DiskScheduler → DiskManager  │  异步读写页；WAL 文件读写
              └──────────────┬───────────────┘
                             ▼
              ┌──────────────────────────────┐
              │ LogManager（WAL，可选）       │  BEGIN/COMMIT/ABORT；
              │ （+AttachReplicatedWal 接缝） │  ForceFlush / 复制 LSN 等待
              └──────────────────────────────┘
```

### 1.2 七层的一句话职责

| 层 | 一句话职责 | 不能混淆的点 |
|---|---|---|
| Binder | 把 SQL 名字解析成 BusTub 类型化的 `Bound*` 树 | 不做类型推断之外的重写；不支持的特性在这里报错 |
| Planner | 把 `Bound*` 变成逻辑 `PlanNode` 和 `Expression` | 只求"语义正确"，不求最优 |
| Optimizer | 规则式地把计划改写得更高效 | 计划节点不可变，规则返回**新树**；不基于代价（只用到统计做启发式） |
| Executor | 火山模型按批次产出 `Tuple`/`RID` | `Init()` 只调一次；`Next()` 可能一次物化全部（如 Join/Sort） |
| 存储 | `TableHeap` 管堆表、`B+Tree` 管索引 | 一个索引项是"索引键 → RID"；RID 稳定是 MVCC 的前提 |
| 缓冲/磁盘 | 页在内存与磁盘之间搬运 | `Page` 是磁盘/内存的字节块，`Frame` 是承载页的内存槽，`RID` 是"页号+槽号"，`Tuple` 是行数据 |
| 事务/日志 | 决定"看到哪个版本"与"崩溃后怎么恢复" | MVCC 可见性 ≠ WAL 恢复；两者正交，靠页 LSN/日志顺序对齐 |

### 1.3 依赖方向与"谁调用谁"

```text
Binder → Catalog（查表/索引元数据）
Planner → Catalog + Binder 产物
Optimizer → Catalog（索引、统计）
Executor → TableHeap / Index / TransactionManager / Catalog
TableHeap → BufferPoolManager（页读写）+ LockManager（插入行锁）
B+Tree → BufferPoolManager（页读写）
TransactionManager → TableHeap（改元数据/版本链）+ Watermark + Catalog
BufferPoolManager → ArcReplacer + DiskScheduler
DiskScheduler → DiskManager
LogManager → DiskManager（WriteLog/ReadLog）
LogRecovery → DiskManager + BufferPoolManager + TableHeap
```

两条阅读纪律：

1. **从调用者往下读**：不要一上来读 `execution_common.cpp` 的 MVCC 辅助，先读 `seq_scan_executor.cpp` 怎么调用它，才知道参数从哪来。
2. **先读测试再读实现**：`test/` 是最便宜的行为文档；每读完一个模块，跑对应测试并打断点观察状态。

### 1.4 关键类型速查

| 类型 | 定义位置 | 含义 / 易错点 |
|---|---|---|
| `frame_id_t` / `page_id_t` | `src/include/common/config.h` | 都是 `int32_t`；`INVALID_PAGE_ID = -1` |
| `txn_id_t` / `lsn_t` | 同上 | `txn_id_t` 是 `int64_t`（所以 LogRecord 头是 24 而不是 20 字节），`lsn_t` 是 `int32_t` |
| `timestamp_t` | `src/include/storage/table/tuple.h` | `int64_t`；`INVALID_TS = -1`；`TransactionTempTs == txn_id_` |
| `Page` | `src/include/storage/page/page.h` | 磁盘上的字节块（`BUSTUB_PAGE_SIZE = 8192`） |
| `FrameHeader` | `src/include/buffer/buffer_pool_manager.h` | 内存帧：`rwlatch_`、`pin_count_`、`is_dirty_`、`page_id_`、`data_` |
| `ReadPageGuard` / `WritePageGuard` | `src/include/storage/page/page_guard.h` | RAII：持有页锁 + pin；只能由 BPM 构造 |
| `RID` | `src/include/common/rid.h` | `{page_id, slot_num}`；索引里存的就是它 |
| `TupleMeta` | `src/include/storage/table/tuple.h` | `{ts_, is_deleted_}`；MVCC 的"页内版本标签" |
| `Tuple` | 同上 | 定长列 + 变长区；`GetValue(&schema, i)` 取值；可带 `rid_` |
| `Schema` / `Column` | `src/include/catalog/schema.h` | 列定义 + 偏移；`SchemaRef = shared_ptr<const Schema>` |
| `UndoLink` / `UndoLog` | `src/include/concurrency/transaction.h` | 版本链指针 / 一条前像（旧值） |
| `AbstractPlanNodeRef` | `src/include/execution/plans/abstract_plan.h` | `shared_ptr<const AbstractPlanNode>`，计划树不可变 |
| `AbstractExpressionRef` | `src/include/execution/expressions/abstract_expression.h` | `shared_ptr<AbstractExpression>`（注意：**没有 const**） |
| `LogRecord` | `src/include/recovery/log_record.h` | WAL 记录；`HEADER_SIZE = 24` |
| `DiskRequest` | `src/include/storage/disk/disk_scheduler.h` | `{is_write, data, page_id, promise}`，含 `std::promise` 所以只能 move |

### 1.5 P0–P4 与源码目录对照总表

| 模块 | 提交范围（CMake） | 主要源码 | 关键测试（`test/`） |
|---|---|---|---|
| P0 | `src/primer/count_min_sketch.*` | `primer/count_min_sketch.cpp` | `primer/count_min_sketch_test.cpp` |
| P1 | `buffer/arc_replacer.*`、`buffer/buffer_pool_manager.*`、`storage/page/page_guard.*`、`storage/disk/disk_scheduler.*` | 同左 + `lru_k_replacer.cpp`（桩）、`clock_replacer.cpp`（桩）、`lru_replacer.cpp`（桩） | `buffer/buffer_pool_manager_test.cpp`、`buffer/arc_replacer_test.cpp`、`storage/page_guard_test.cpp`、`storage/disk_scheduler_test.cpp` |
| P2 | `b_plus_tree_page/internal/leaf`、`index_iterator.*`、`b_plus_tree.*` | `storage/page/b_plus_tree_*.cpp`、`storage/index/{index_iterator,b_plus_tree}.cpp` | `storage/b_plus_tree_insert_test.cpp`、`delete_test.cpp`、`concurrent_test.cpp`、`tombstone_test.cpp`、`sequential_scale_test.cpp` |
| P3 | 计划节点/执行器/表达式 + 优化规则 | `execution/*.cpp`、`optimizer/*.cpp`、`planner/*.cpp`、`binder/*.cpp` | `execution/*_test.cpp`、`optimizer/*`、`planner/*`、`binder/*` |
| P4 | `concurrency/transaction_manager.*`、`concurrency/watermark.*` | 同左 + `transaction_manager_impl.cpp`、`execution/execution_common.cpp` | `txn/txn_timestamp_test.cpp`、`txn_abort_serializable_test.cpp`、`txn_scan_test.cpp`、`txn_index_test.cpp`、`txn_executor_test.cpp` |
| WAL/恢复（桥） | 不在 P0–P4 提交清单 | `recovery/log_manager.*`、`log_recovery.*`、`checkpoint_manager.*` | `recovery/log_recovery_test.cpp`、`recovery/log_replication_test.cpp` |
| 支撑 | 不在提交清单 | `catalog/`、`type/`、`storage/table/tuple.cpp`、`common/` | 各模块单测 |

> 说明：`test/` 下的文件名以仓库实际为准；不同学期 starter 可能重命名。用 `glob test/**/*.cpp` 确认即可。

---

## 2. 逐模块：关键代码与不变量

每个模块按同一模板展开：**职责 → 关键代码锚点 → 关键路径（能画出来的那几条）→ 不变量 → 失败路径/常见坑 → 测试**。读的时候建议打开 IDE，按锚点跳一次。

### 2.1 P0：Primer（Count-Min Sketch 与"技法预演"）

#### 2.1.1 课程范围校正

- 根 `CMakeLists.txt` 的 `P0_FILES` **只包含** `src/include/primer/count_min_sketch.h` 与 `src/primer/count_min_sketch.cpp`。
- `src/primer/` 下还有 `trie.cpp`、`trie_store.cpp`、`orset.cpp`、`skiplist.cpp`、`hyperloglog.cpp`、`hyperloglog_presto.cpp`——当前源码里这些**也都实现了**，但它们不属于本仓库 P0 的提交范围。
- 课程 P0 的训练目标不是"给数据库准备零件"（后续模块几乎不直接引用这些类型），而是**用 C++ 把六种设计模式各练一遍**。真正被继承的是模式，不是类型（见 §2.1.3）。
- 一个超出课程的加料：`src/include/catalog/table_statistics.h` 把 P0 的 `HyperLogLog<int64_t>` 接进了表统计，优化器用它的行数/distinct 估计做哈希连接 build 侧选择（`Optimizer::EstimatedCardinality`、`OptimizeNLJAsHashJoin`）。这部分是"项目改进"，不是课程要求，讲的时候要标清楚。

#### 2.1.2 Count-Min Sketch：关键代码与不变量

**一句话**：用 `depth` 个独立哈希把元素映射到 `depth` 行计数器，查询取各行的最小值；冲突只会让计数变大，所以估计**偏高不偏低**。

关键代码：

```text
src/include/primer/count_min_sketch.h
  CountMinSketch<KeyType>
    width_ / depth_                   // 每行桶数 / 行数
    counters_                         // depth × width 的 atomic<uint32_t> 矩阵
    hash_functions_                   // 每行一个带种子哈希
  Insert / Count / Clear / Merge / TopK
  HashFunction(seed) / BaseHash / MixHash
src/primer/count_min_sketch.cpp
  Insert   : 每行 counters_[row][hash(item)].fetch_add(1, relaxed)
  Count    : 每行 load(relaxed)，取 min
  Merge    : 要求 width/depth 相同，逐桶相加
  TopK     : 只对调用者给的 candidates 计数 + stable_sort
```

必须能背的不变量：

1. **估计方向**：真实计数 ≤ `Count(x)`。任何其他元素的哈希冲突只可能把桶计数抬高。
2. **维度语义**：`width` 控制单行冲突概率，`depth` 控制独立估计数；两者都非零，否则构造抛 `std::invalid_argument`。
3. **`Merge` 前置条件**：两个 sketch 的 `width`、`depth` 必须完全一致，否则桶没有一一对应关系。
4. **`TopK` 只能从候选集里选**：CMS 不保存原始 key 集合，无法反推"出现过哪些 key"。
5. **原子性和内存序**：每行 `fetch_add(relaxed)` 是安全的，因为不变量只有"每个计数器自身单调递增"，没有跨字段约束；**但这条经验不能外推到事务字段**（`read_ts_`/`commit_ts_`/`state_` 用 relaxed 会直接破坏可见性判定）。

**经典 war story（面试可讲）**：仓库在把 HLL 接进统计时，曾出现"distinct 估计恒为 813"的怪现象。根因有两层：① 32 位平台上 `hash_t` 只有 32 位，而 HLL 把桶下标取最高位，导致所有元素落进 0 号桶；② 原 `HashBytes` 是线性变换，哈希空间饱和（20000 个值只剩 8192 个不同 hash）。修法是 `WidenHashTo64()` + 换成 FNV-1a，并用 `test/primer/hll_accuracy_probe_test.cpp` 断言哈希不饱和、估计不退化。这个故事同时说明了 P0 的"估算结构"为什么值得认真做。

#### 2.1.3 六个 P0 结构的"成年版本"

| P0 技法 | 在 P0 里 | 在后续代码里的成年版本 |
|---|---|---|
| 写时复制 + 结构共享 | `Trie::Put` 只重建路径节点 | 优化器规则"克隆当前节点 + 换 children"（`CloneWithChildren`）；`AbstractPlanNodeRef`/`SchemaRef` 是 `shared_ptr<const>` |
| 旧版本永远可用 | `Trie` 返回新根，旧根不动 | MVCC 的 `read_ts_` 快照读 + undo 版本链 |
| 标记删除 + 读时过滤 | `ORSet` 的 remove-by-uid | B+Tree 墓碑 `tombstones_`/`IsTombstoned`；MVCC 的 `TupleMeta::is_deleted_` |
| 读写锁分离 | `SkipList` 的 `shared_mutex` | B+Tree `tree_latch_`、帧 `rwlatch_`、`catalog_lock_` |
| 快照 + 在途计数 + 延迟回收 | `TrieStore` 的 snapshots/in-flight | `FrameHeader::pin_count_` + PageGuard；`Watermark` + `GarbageCollection` |
| 编译期定策略 | `SkipList<K, Compare, MaxHeight, Seed>` | `GenericKey<N>`、`BPlusTree<..., NumTombs>` + `if constexpr` |

一个诚实的补充：`SkipList` **不是** B+Tree 索引的实现载体；索引实现是 B+Tree/哈希/STL 容器，跳表只贡献了"随机化 + 读写锁 + 模板策略"三课。

#### 2.1.4 常见坑

- 把 `Count` 的 `min` 写成 `max`/平均值；
- `Merge` 不检查维度；
- `TopK` 试图返回"全库 top-k"（没有候选集做不到）；
- 移动构造后使用源对象（源对象已被置 `width_=depth_=0`，哈希函数被清空）；
- 把 CMS 的 `relaxed` 经验套到事务时间戳/状态上。

#### 2.1.5 锚点与测试

```text
src/include/primer/count_min_sketch.h
src/primer/count_min_sketch.cpp
src/include/catalog/table_statistics.h        // HLL 统计的落点（项目改进）
src/optimizer/optimizer.cpp                  // EstimatedCardinality / EstimatedPlanCardinality
src/optimizer/nlj_as_hash_join.cpp           // 用统计选 build 侧
test/primer/count_min_sketch_test.cpp
test/primer/hll_accuracy_probe_test.cpp       // 加料测试
```

### 2.2 P1：Buffer Pool（Frame / ARC / DiskScheduler / BPM / PageGuard）

#### 2.2.1 对象关系

```text
BufferPoolManager
 ├── frames_        : vector<shared_ptr<FrameHeader>>   // 固定 num_frames 个内存帧
 ├── page_table_    : unordered_map<page_id_t, frame_id_t>  // 页→帧，保证"一页一帧"
 ├── free_frames_   : list<frame_id_t>                  // 尚未装页的帧
 ├── replacer_      : shared_ptr<ArcReplacer>           // 默认 ARC（LRU-K/LRU/Clock 是桩）
 ├── disk_scheduler_: shared_ptr<DiskScheduler>         // 异步 IO
 ├── bpm_latch_     : shared_ptr<mutex>                 // 保护上面四张表
 └── next_page_id_  : atomic<page_id_t>                 // NewPage 只发号
```

`PageGuard` 是上层与页数据交互的**唯一正确入口**：它不是页，而是"页锁 + pin"的 RAII 句柄。`Page`（磁盘字节块）→`Frame`（内存槽 + 元数据）→`PageGuard`（访问权）这三个概念必须分清。

#### 2.2.2 FrameHeader（`src/include/buffer/buffer_pool_manager.h`）

| 字段 | 作用 | 易错点 |
|---|---|---|
| `const frame_id_t frame_id_` | 帧号，构造后不变 | 不要把它当 page id |
| `std::shared_mutex rwlatch_` | 页级读写锁：读 Guard 共享、写 Guard 独占 | 不是 BPM 的全局锁 |
| `std::atomic<size_t> pin_count_` | 有多少 Guard/调用方正在使用该页 | pin>0 不能驱逐 |
| `bool is_dirty_` | 页是否被写过、尚未刷盘 | 只有写 Guard 的 `GetDataMut()` 才会置脏 |
| `page_id_t page_id_` | 当前装载的页号，空闲帧为 `INVALID_PAGE_ID` | 复用帧前必须 `Reset()` |
| `std::vector<char> data_` | 页数据的实际内存（每帧独立分配） | 用 vector 是为了让 ASan 抓越界 |

`FrameHeader::Reset()` 把数据清零、`pin_count_=0`、`is_dirty_=false`、`page_id_=INVALID_PAGE_ID`——**复用一个帧之前必须调用**。

#### 2.2.3 ARC 替换器（`src/buffer/arc_replacer.cpp`）

ARC 维护四条逻辑列表 + 两张索引：

- `mru_`（最近只访问过一次的活跃页）、`mfu_`（被重复访问的活跃页）；
- `mru_ghost_`、`mfu_ghost_`：只存 page id、**不占帧**的历史；
- `alive_map_`（frame_id → FrameStatus）、`ghost_map_`（page_id → FrameStatus）、两个迭代器表保证 O(1) 移动；
- `curr_size_` = 活跃且可驱逐的帧数；`mru_target_size_` = 论文里的目标参数 p；`replacer_size_` = 容量 c。

关键语义：

- `Evict()`：`curr_size_==0` 返回 `nullopt`；按 `prefer_mru = mru_.size() >= mru_target_size_` 决定先从 MRU 还是 MFU 淘汰；扫描时跳过 `evictable_==false` 的 pinned 帧；被淘汰页进对应 ghost 列表。
- `RecordAccess()` 四种情形：命中活跃 MRU→提升到 MFU；命中 MFU→移到 MFU 头；命中 ghost→调整 `mru_target_size_`（MRU ghost 命中调大、MFU ghost 命中调小）并作为 MFU 插入；完全未命中→按 2C 上限裁剪 ghost 后作为 MRU 插入。
- `SetEvictable()`：pin/Guard 建立时置 false，释放时置 true，并同步 `curr_size_`。
- `Remove()`：彻底移除（DeletePage 用），**不写 ghost**；与 `Evict()` 的区别是"算法性淘汰 vs 管理性删除"。
- `Size()`：返回可驱逐帧数，不是总帧数。

不变量：ghost 列表里的 page 不占帧；`alive_map_` 与 `mru_/mfu_` 必须一致（代码里有 `BUSTUB_ENSURE` 校验）；不可驱逐帧绝不会被 `Evict()` 选中。

#### 2.2.4 DiskScheduler（`src/storage/disk/disk_scheduler.*`）

```text
Schedule(vector<DiskRequest>&) → request_queue_（Channel<optional<DiskRequest>>）
后台线程 StartWorkerThread：循环取请求 → disk_manager_->ReadPage/WritePage → promise.set_value(true)
析构：往队列放 nullopt 通知退出 → join 后台线程
```

- `DiskRequest { bool is_write_; char *data_; page_id_t page_id_; std::promise<bool> callback_; }`，含 `promise` 所以**只能 move**，`Schedule` 的参数是 `vector<DiskRequest>&`，内部逐个 move 进队列。
- `DiskScheduler::CreatePromise()` 就是 `std::promise<bool>{}`；调用方拿 `future.get()` 等完成。
- `DeallocatePage(page_id)` 直接转发 `DiskManager::DeletePage`，不经过队列。

为什么要异步：BPM 在 `FetchPage` 里需要"等磁盘读完"，但不应该让整个磁盘串行化；一个后台 worker + promise/future 就把"页级等待"变成了可控的阻塞点。

#### 2.2.5 BufferPoolManager（`src/buffer/buffer_pool_manager.cpp`）

**`NewPage()`**：`next_page_id_.fetch_add(1)` 只分配逻辑页号，不装帧、不读盘。真正需要访问该页时再用 `CheckedReadPage/CheckedWritePage` 装入。

**`FetchPage(page_id, access_type)`**（私有，调用者必须已持有 `bpm_latch_`）：

```text
1. page_id == INVALID_PAGE_ID → nullopt
2. 命中 page_table_：pin_count_++，replacer_->RecordAccess，SetEvictable(false)，返回帧
3. 未命中：优先 free_frames_；否则 replacer_->Evict()；都失败 → nullopt
4. 若选中的帧仍持有旧页：
     旧页脏 → 构造写请求 → Schedule → future.get() 等完成 → 清脏位
     从 page_table_ 删除旧页映射
5. frame->Reset()；写入新 page_id_；pin_count_=1；登记 page_table_
   RecordAccess + SetEvictable(false)
6. 构造读请求 → Schedule → future.get() 等读完 → 返回帧
```

要点：

- **换页必须在 `bpm_latch_` 内完成**，否则其他线程会看到 page_table、free list、replacer、FrameHeader 的不一致中间态；
- 驱逐脏页必须先写盘再复用帧，否则丢已提交数据；
- `FetchPage` 返回的是 `shared_ptr<FrameHeader>`，**不是**给用户直接用的页；页锁由 `PageGuard` 构造函数获取。

**`CheckedReadPage` / `CheckedWritePage`**：`scoped_lock(bpm_latch_)` → `FetchPage` → 构造 `ReadPageGuard/WritePageGuard`（构造时对 `frame_->rwlatch_` 加共享/独占锁）→ 返回 `optional<Guard>`。失败（无可用帧）返回 `nullopt`。所谓 `ReadPage/WritePage` 是"失败就 abort 进程"的强制版本。

**`DeletePage(page_id)`**：不在内存→直接 `DeallocatePage`；在内存但 pin 非 0→返回 false；否则 `replacer_->Remove`、擦 page_table、`frame->Reset()`、帧回 `free_frames_`、再 `DeallocatePage`。

**`FlushPage(page_id)`**（为什么它比看上去复杂）：

```text
持 bpm_latch_：查 page_table_；命中则 pin_count_++ 临时固定、SetEvictable(false)；放锁
对 frame->rwlatch_ 加 unique_lock：脏则 Schedule 写 + future.get，清脏位
放页锁；重新持 bpm_latch_：pin_count_--；若原是最后一个 pin，SetEvictable(true)
```

临时 pin 的作用：从"找到帧"到"拿到页锁"之间，防止其他线程把这个帧驱逐走。`FlushPageUnsafe` 不加页锁，只适合调用者已确认无并发写的场景。`FlushAllPages` 先在锁内收集 page_id 快照，再逐页 `FlushPage`，避免持 `bpm_latch_` 做 IO。

#### 2.2.6 PageGuard（`src/storage/page/page_guard.*`）

- 构造函数是私有的，`BufferPoolManager` 是 friend；唯一的合法来源是 BPM 的 `CheckedReadPage/CheckedWritePage/ReadPage/WritePage`。
- 构造即加锁（`lock_shared`/`lock`）并置 `is_valid_=true`；析构调用 `Drop()`。
- `GetData()` 只读；`WritePageGuard::GetDataMut()` **先置脏再返回可写指针**；`As<T>()`/`AsMut<T>()` 只是 `reinterpret_cast`。
- `Flush()`：通过 DiskScheduler 写回并清脏位。
- `Drop()` 的顺序是正确性关键：

```text
if (!is_valid_) return;                       // 幂等
frame_->rwlatch_.unlock_shared()/unlock();    // 1) 先放页锁
{ scoped_lock(*bpm_latch_);
  pin_count_.fetch_sub(1);                    // 2) 再减 pin
  if (last pin) replacer_->SetEvictable(true); // 3) 归零才可驱逐
}
page_id_=INVALID; reset 所有 shared_ptr; is_valid_=false;
```

为什么"先解锁、后减 pin"：如果先减 pin，帧可能在还持有页锁时被驱逐/复用，出现"锁的是旧页、写的是新页"；先解锁保证释放后不再触碰页数据。而 pin-- 与 `SetEvictable(true)` 必须在 `bpm_latch_` 内，保证替换器状态与 pin 计数一致。

移动构造/赋值必须让源 Guard 失效（`page_id_=INVALID_PAGE_ID`、`is_valid_=false`、成员 move 走），否则两个对象析构时双重解锁/双重减 pin。

#### 2.2.7 不变量清单（P1 必背）

1. 一个 page 在 `page_table_` 中最多映射一个 frame；
2. `pin_count_ > 0` 的帧不可被 `Evict()`；
3. 驱逐脏页前必须写回磁盘；
4. 读 Guard 之间可并发，写 Guard 与任何 Guard 互斥；
5. Guard 析构/`Drop()` 必须且只能释放一次（移动后源失效）；
6. `Drop()` 顺序：页锁 → pin → 可驱逐标记；
7. `bpm_latch_` 只保护元数据，不保护页内容；页内容由帧 `rwlatch_` 保护；
8. `NewPage` 只发号，不保证页在内存。

#### 2.2.8 失败路径（面试官最爱问的"错误路径"）

| 现象 | 根因 | 怎么发现 |
|---|---|---|
| 测试跑一半卡死 | Guard 没析构/没 `Drop`，页锁未释放 | 用 `GetPinCount(page_id)` 看 pin 是否泄漏；看析构顺序 |
| double free / 非法解锁 | Guard 被拷贝（应禁止）或移动后源未失效 | 编译期 `= delete` 拷贝；move 后置无效 |
| 脏页丢失 | 驱逐时没写回，或 `GetDataMut` 调了但没置脏 | 查 `WritePageGuard::GetDataMut` 与 `FetchPage` 第 4 步 |
| `DeletePage` 返回 false | 页仍被 pin | 先释放所有 Guard 再删 |
| 并发下页内容撕裂 | 读路径用了 `WritePage` 的裸指针却未持锁 | 一律走 Guard，不要绕过 |

#### 2.2.9 锚点与测试

```text
src/include/buffer/buffer_pool_manager.h        // FrameHeader / BufferPoolManager 声明
src/buffer/buffer_pool_manager.cpp              // NewPage/FetchPage/DeletePage/Flush/Checked*
src/include/buffer/arc_replacer.h
src/buffer/arc_replacer.cpp                     // 默认替换器
src/include/buffer/{lru_k_replacer,lru_replacer,clock_replacer}.h   // 桩（课程可选）
src/include/storage/disk/disk_scheduler.h
src/storage/disk/disk_scheduler.cpp
src/include/storage/page/page_guard.h
src/storage/page/page_guard.cpp
test/buffer/buffer_pool_manager_test.cpp
test/buffer/arc_replacer_test.cpp
test/storage/page_guard_test.cpp
test/storage/disk_scheduler_test.cpp
```

### 2.3 P2：B+Tree（页格式 / 查找 / 分裂 / 合并 / 墓碑 / 迭代器 / 并发）

#### 2.3.1 三层结构

```text
BPlusTree<KeyType, ValueType, KeyComparator, NumTombs>
 ├── header page（BPlusTreeHeaderPage）：只存 root_page_id_
 ├── internal page（BPlusTreeInternalPage）：n 个分隔键 + n 个孩子指针，key[0] 为无效哨兵
 ├── leaf page（BPlusTreeLeafPage）：有序 key→RID，next_page_id_ 串成叶子链，可选墓碑缓冲
 └── IndexIterator：叶子链上的迭代器（按 key 有序）
```

`BPlusTree` 用 `TracedBufferPoolManager` 包一层 BPM（统计读/写次数，供 leaderboard），所有页操作都走 `ReadPage/WritePage` 拿 Guard。

#### 2.3.2 页格式

`BPlusTreePage` 公共头 **12 字节**：`page_type_(4) | size_(4) | max_size_(4)`。注意这一版**没有** `parent_page_id_`，父链靠下降时记录的 `path` 维护。

`BPlusTreeInternalPage`（键升序）：

```text
| HEADER | KEY(1)(invalid) | KEY(2) | ... | KEY(n) |
| PAGE_ID(1) | PAGE_ID(2) | ... | PAGE_ID(n) |
```

- 语义：`child(i)` 覆盖 `[key(i), key(i+1))`，第 0 个 key 永远无效；
- `Lookup(key)` 找"最后一个 ≤ key 的分隔键"对应的 child；
- `ValueIndex(value)` 用于插入/借位/合并时定位孩子在父中的下标；
- `InsertNodeAfter(old_value, new_key, new_value)`、`PopulateNewRoot(...)`、`InsertAt/RemoveAt` 是内部页的四个结构修改入口。

`BPlusTreeLeafPage` 头 **16 字节**：`page_type_ | size_ | max_size_ | next_page_id_`；记录区按物理有序数组存 key 和 RID；墓碑是 `KeyType` 数组（模板参数 `NumTombs` 决定上限，`LEAF_PAGE_TOMB_CNT = (NumTombs < 0) ? 默认值 : NumTombs`，`NumTombs==0` 时退化为物理删除）。

#### 2.3.3 查找

```text
GetValue(key):
  shared_lock(tree_latch_)
  header_guard = bpm_->ReadPage(header_page_id_)   // 读 root
  FindLeafPage(root, key, &path)                   // 依次 As<BPlusTreePage>/As<InternalPage>
  leaf->KeyIndex(key, comparator_)                 // lower_bound 物理位置
  命中且 !IsTombstoned → 收集 ValueAt(index)
```

`FindLeafPage` 会记录 `path`（根 → … → 叶子），分裂/删除再平衡时要用它向上传播。

#### 2.3.4 插入与分裂

```text
Insert(key, value):
  unique_lock(tree_latch_)                          // 树级写锁
  空树：NewPage → Init 为叶子 → Insert(0) → 写 header 的 root_page_id_
  FindLeafPage → WritePage(leaf)
  KeyIndex 定位：
    键已存在且未墓碑 → return false（唯一键约束）
    键已存在但墓碑 → SetValueAt + RemoveTombstoneAt（复活），return true
  叶子未满 → Insert(index)；若 index==0 且父存在，修复父中该孩子的分隔键
  叶子已满 → CollectLeafState 快照 → 插入新记录
           → 按中点分成左右两份 LeafState（墓碑用 PartitionTombstones 跟着键走）
           → NewPage 建右页 → RebuildLeafPage 重建左右页（左页 next 指向右页）
           → InsertIntoParent(path, left_id, right_state.records.front().key, right_id)
```

`InsertIntoParent`（递归）：

- path 只剩当前父为根 → `NewPage` 新内部根，`PopulateNewRoot(left, separator, right)`，写 header 更新 root；
- 否则父页写锁：`ValueIndex(left)` 定位，`CollectInternalState` 快照，在 child+1 处插 `{separator, right}`；
- 父未满 → `RebuildInternalPage`；
- 父已满 → 取中点 `promoted = entries[middle]` 上提，左半留父、右半进新页，递归 `InsertIntoParent(parent_path, parent_id, promoted.key, new_right_id)`。

为什么"先收集再重建"而不是原地搬：分裂要把墓碑状态、半满规则、父分隔键一并算清楚，快照后重建最不容易漏；代价是每页 O(size) 的拷贝，但 size 很小（8192 字节）。

#### 2.3.5 删除、借位与合并

```text
Remove(key):
  unique_lock(tree_latch_) → 定位叶子（写锁）
  键不存在/已墓碑 → 返回
  leaf->MarkTombstone(index)     // 逻辑删除；返回是否发生了"墓碑满→物理删最老"
  若没有发生物理移除 → 直接返回
  若删后叶子为空且是根 → header root = INVALID_PAGE_ID（整树清空）
  若叶子 size < min_size → RebalanceAfterLeafDelete(path, leaf_id)
```

`RebalanceAfterLeafDelete` 的优先级：**先借后并**。

1. 父只有这个孩子 → 清空父，标记删除叶子页，交给 `RebalanceInternal` 继续上溯；
2. 左兄弟 > min → 从左兄弟末尾借一条（同步移除该记录墓碑，重建两侧，更新父分隔键）；
3. 右兄弟 > min → 从右兄弟开头借一条（重建两侧，更新父分隔键）；
4. 都借不到 → 合并：优先并入左兄弟（拼记录、拼墓碑、改 next、父 `RemoveAt(child)`），否则并入右兄弟；
5. `retry` 分支：墓碑物理删除可能改变内容，递归重试一次；
6. 删页后递归 `RebalanceInternal(parent_path, parent_id)` 向上再平衡。

`RebalanceInternal` 处理内部页下溢：根只剩一个孩子 → 把孩子提为新根并删旧根；非根则同样先向兄弟借（注意分隔键的搬移规则）、再合并，合并后递归上溯。

#### 2.3.6 墓碑惰性删除（P2 最值得讲的设计）

`MarkTombstone(index)` 的返回值语义非常重要：

- 返回 **false**：只在墓碑队列里记了一个槽位下标，记录还没物理删；
- 返回 **true**：墓碑队列满了，把最老的墓碑对应的记录**物理删掉**（`RemoveAt`），这次操作实际改变了页大小/结构。

因此 `BPlusTree::Remove` 只在返回 true 时才做"根清空/下溢再平衡"判断——否则页的物理记录数没变，不需要再平衡。

墓碑的代价是**下标簿记**，每一处数组搬移都必须同步修正：

| 操作 | 必须做的墓碑维护 |
|---|---|
| 叶页插入新键 | 所有 `tombstones_[i] >= index` 的下标 +1 |
| 物理删除一项 | 删掉该下标对应的墓碑，其余 `> index` 的下标 -1 |
| 插入命中墓碑槽位 | 复活记录并清掉该墓碑 |
| 墓碑位满 | 踢掉最老的墓碑，先物理删它，再调整后续下标 |
| 页分裂搬运 | 用记录元信息把墓碑状态带到对应的一半 |

漏掉任何一处，就会出现"活着的槽位被当成墓碑"——后果是重复主键都能提交（仓库的并发实验确实抓到过这类真实违例）。

`NumTombs` 是编译期参数：`0` 表示传统立即删除；`>0` 表示惰性删除；`<0` 用默认值。同一模板两种语义、零运行时分支，这是 P0"模板参数定策略"的放大版。

#### 2.3.7 迭代器（`src/include/storage/index/index_iterator.h`）

- `IndexIterator(bpm, page_id, index)` 构造时拿页面读 Guard，并 `Normalize()`；
- `operator++`：页内 +1，到页尾沿 `next_page_id_` 加载下一页；
- `Normalize()`：跳过空页、跳过已扫完的位置、跳过所有墓碑项，保证迭代器要么停在有效项、要么是 end；
- `IsEnd()`、`operator*()`、默认构造（end 迭代器）；
- `BPlusTree::Begin()` 从最左叶子第一条有效记录开始；`Begin(key)` 从第一个 ≥ key 的项开始；`End()` 返回默认迭代器。

#### 2.3.8 并发控制（重要：别背错）

当前主路径是**树级读写锁**：`Insert/Remove` 拿 `std::unique_lock(tree_latch_)`，`GetValue/Begin` 拿 `std::shared_lock(tree_latch_)`。也就是说同一棵树上写-写、写-读互斥，读-读可并发。

`src/include/storage/index/b_plus_tree.h` 里的 `Context` 类（`header_page_`、`write_set_`、`read_set_`、`IsRootPage`）是给 **latch crabbing** 预留的脚手架，但当前 `Insert/Remove` 并没有使用它。面试时准确的讲法是：

> "当前实现用粗粒度树锁保证正确性和实现简洁；如果要提升并发，可以把 `Context` 用起来做 latch crabbing：先拿父写锁再拿子写锁，判断子页安全后释放祖先；读路径用读锁 + 乐观重试。"

#### 2.3.9 不变量与常见坑

不变量：

1. 所有叶子在同一深度；
2. 内部页键升序，`key(0)` 无效，child 覆盖区间正确；
3. 叶子链按 key 升序且完整；
4. 非根页至少半满（阈值看 `GetMinSize`/`max_size` 公式）；根是特例；
5. 唯一键：插入重复键返回 false；
6. 墓碑下标始终对应当前数组位置；
7. 每个页的修改都必须在 Guard 保护下进行。

常见坑：

- 分裂后忘记更新右页的 `next_page_id_` 或叶子链；
- 插入新最小键后，父节点里旧孩子对应的分隔键变"过期"，需要修复；
- 借位/合并时只搬了 key/RID，没搬墓碑，也没更新父分隔键；
- 根收缩时忘了删旧根页（`DeletePage`）；
- 重复键路径：直接返回 false 但执行器没 `taint`，导致主键冲突被吞掉。

#### 2.3.10 锚点与测试

```text
src/include/storage/index/b_plus_tree.h
src/storage/index/b_plus_tree.cpp
src/include/storage/page/b_plus_tree_page.h
src/include/storage/page/b_plus_tree_internal_page.h
src/include/storage/page/b_plus_tree_leaf_page.h
src/storage/page/b_plus_tree_internal_page.cpp
src/storage/page/b_plus_tree_leaf_page.cpp
src/include/storage/page/b_plus_tree_header_page.h
src/include/storage/index/index_iterator.h
src/storage/index/index_iterator.cpp
src/include/storage/index/b_plus_tree_index.h      // 索引适配器：Index 接口 → BPlusTree
test/storage/b_plus_tree_insert_test.cpp
test/storage/b_plus_tree_delete_test.cpp
test/storage/b_plus_tree_concurrent_test.cpp
test/storage/b_plus_tree_tombstone_test.cpp
test/storage/b_plus_tree_sequential_scale_test.cpp
```

### 2.4 P3：执行器与优化器（Binder / Planner / Optimizer / Executor / Expression）

#### 2.4.1 从 SQL 到执行计划的四段

`BusTubInstance::ExecuteSqlTxn`（`src/common/bustub_instance.cpp`）是整条链的入口：

```text
Binder binder(*catalog_) → binder.ParseAndSave(sql) → binder.BindStatement(stmt)
Planner planner(*catalog_) → planner.PlanQuery(*statement)
Optimizer optimizer(*catalog_, IsForceStarterRule()) → optimizer.Optimize(planner.plan_)
ExecutionEngine::Execute(optimized_plan, &result_set, txn, exec_ctx)
```

同时，`CREATE/INDEX/SHOW/SET/EXPLAIN/TRANSACTION` 这类语句由 `BusTubInstance` 直接处理，不走 Planner→Optimizer→Executor。

**Binder**（`src/binder/`）：

- 输入是 DuckDB libpgquery 解析出的 PostgreSQL 语法树；
- 产出三类绑定对象：`BoundStatement`（语句）、`BoundExpression`（表达式）、`BoundTableRef`（表引用，来自 `src/include/binder/`）；
- 维护 `scope_`（列解析作用域）、`cte_scope_`、`catalog_`、`statement_nodes_`；
- 不支持的 SQL 特性（LATERAL、递归 CTE、非整数 LIMIT 等）在 Binder 抛 `NotImplementedException`，这是"不支持"，不是"没实现"。

**Planner**（`src/planner/`）：

- `planner.cpp` 按语句类型分派到 `plan_select.cpp`、`plan_insert.cpp`、`plan_aggregation.cpp`、`plan_window_function.cpp`、`plan_table_ref.cpp`；
- `expression_factory.cpp` / `plan_expression.cpp` 把 BoundExpression 转成 `AbstractExpressionRef`；
- `plan_func_call.cpp` 处理函数调用：当前 `lower(x)`/`upper(x)` 映射到 `StringExpression`，参数个数/类型在 Planner 就检查，避免 `BUSTUB_ENSURE` 终止进程。

**Optimizer**（`src/optimizer/`）：规则式重写，详见 §2.4.7。

#### 2.4.2 火山模型与批次协议

`ExecutionEngine::Execute`（`src/include/execution/execution_engine.h`）：

```text
ExecutorFactory::CreateExecutor(exec_ctx, plan)   // 递归构建执行器树
executor->Init()                                  // 只调一次
while (executor->Next(tuple_batch, rid_batch, batch_size)) { 追加结果 }
PerformChecks(exec_ctx)
```

`AbstractExecutor` 接口（`src/include/execution/executors/abstract_executor.h`）：

```cpp
virtual void Init() = 0;
virtual auto Next(std::vector<Tuple> *tuple_batch, std::vector<RID> *rid_batch, size_t batch_size) -> bool = 0;
virtual auto GetOutputSchema() const -> const Schema & = 0;
```

- `Next` 返回 true 表示本批有数据，false 表示耗尽；允许返回空批但"还没完"，父执行器要靠 false 判断结束。
- 批大小 `BUSTUB_BATCH_SIZE = 20`（`common/config.h`）。
- `ExecutorContext` 持有 `Transaction* / Catalog* / BufferPoolManager* / TransactionManager* / LockManager* / CheckOptions`。注意 `ExecutorContext::GetLogManager()` 当前**返回 nullptr**（注释写着 "don't worry about it for now"）——这就是"执行器不写 WAL"的直接证据。

#### 2.4.3 表达式（Expression）

`src/include/execution/expressions/`：

| 表达式 | 职责 | 注意 |
|---|---|---|
| `ColumnValueExpression` | 引用某输入 tuple 的某列（tuple_idx + col_idx + type） | 优化器重写列下标时全靠它 |
| `ConstantValueExpression` | 常量 | `IsPredicateTrue` 判断恒真谓词 |
| `ComparisonExpression` | `= <> < <= > >=` | 返回布尔值，NULL 参与时按三值逻辑 |
| `LogicExpression` | `AND/OR/NOT` | 优化器会摊平/重组 AND 树 |
| `ArithmeticExpression` | 四则运算 | 类型转换在 Evaluate 内处理 |
| `StringExpression` | `lower/upper` | 逐字符用 `unsigned char` 传给 C 字符函数 |
| `AbstractExpression` | 基类：`Evaluate(tuple, schema)`、`EvaluateJoin(left, lschema, right, rschema)`、`GetChildren/CloneWithChildren` | 表达式求值不改状态 |

**NULL 三值逻辑**是 P3 的高频坑：比较结果可能是 NULL，`FilterExecutor` 把 NULL 当"不通过"；`HashJoin` 的 NULL key 不参与匹配；聚合忽略 NULL（COUNT(*) 除外，具体看实现）。

#### 2.4.4 扫描族：SeqScan / IndexScan

**SeqScanExecutor**（`src/execution/seq_scan_executor.cpp`）：

```text
Init(): iter_.emplace(table_info_->table_->MakeEagerIterator())
Next(): 取 (meta, tuple, rid) + ++iter_
        无事务：仅 !meta.is_deleted_ 可见
        本事务写入（meta.ts_ == temp ts）且未删除：可见
        否则 CollectUndoLogs + ReconstructTuple 重建可见版本
        再求值 plan_->filter_predicate_（NULL 视为不通过）
        若有事务且有谓词：txn->AppendScanPredicate(table_oid, predicate)   // Serializable 验证要用
```

**IndexScanExecutor**（`src/execution/index_scan_executor.cpp`）：

- `Init()` 先把结果物化（不是流式）：无谓词键 → `CollectBPlusTreeEntries` 全索引扫描；有点查键 → `index_->ScanKey(key, &rids, txn)`，复合键优先合成一个 key，点查结果用 `unordered_set<RID>` 去重；
- 对每个 RID 做 MVCC 可见性重建（与 SeqScan 相同）；
- **历史索引项过滤**：如果索引项是"旧的"，当前可见 tuple 的索引键已经变了，用 `KeyFromTuple` 重新生成 key 与索引项 key 比较，不一致就跳过，避免同一 RID 被重复输出；
- 最后再套 `filter_predicate_`。

#### 2.4.5 写执行器：MVCC 的真正落点

三个写执行器的共同接口约定：**子执行器产生输入，当前执行器完成写入，最后只输出一次"影响行数"**。

**InsertExecutor**（`src/execution/insert_executor.cpp`）：

```text
取表全部索引，判断是否有主键索引
find_reusable_rid(index_info)：
  用待插 tuple 生成索引键 → ScanKey 查候选 RID
  对每个候选 RID：GetTupleAndUndoLink 读基元组，逐列比较索引键确认匹配（过滤历史索引项）
    主键索引：本事务未提交写入且未删除 → taint"主键冲突"
              本事务写入且已删除 → 可复用
              meta.ts_ > txn.read_ts_ → taint"与更新元组冲突"
              未删除 → taint"主键已存在"
              已删除 → 复用该 RID
    非主键索引且表无主键：已提交删除的 RID 也可复用
若有可复用 RID：
  维护 undo 链（GenerateNewUndoLog / GenerateUpdatedUndoLog）
  UpdateTupleAndUndoLink 以 TupleMeta{temp_ts, false} 覆盖元组
  AppendWriteSet；对所有非主键索引 InsertEntry（主键项已经指向该 RID）
否则：
  TableHeap::InsertTuple(TupleMeta{temp_ts,false}, tuple, lock_mgr, txn, oid) 分配新 RID
  对所有索引 InsertEntry（主键冲突 → taint）
最后输出一行"插入行数"
```

为什么"已删除的 RID 可复用"：BusTub 的索引项不会因删除而物理移除，如果每次都分配新 RID，同一逻辑键会积累多条历史索引项，扫描与唯一性判断都会变复杂。复用 RID 让"删除→再插入同键"保持一条索引项。

**UpdateExecutor**（`src/execution/update_executor.cpp`）：

1. **先把 child 结果全部缓冲**——避免边扫描边修改导致扫描集合变化（Halloween 问题）；
2. 计算 target tuple，检查写写冲突：基元组 `ts_` 不是自己的 temp ts 且 `> read_ts_` → `taint`；
3. 生成/合并 undo log（同一事务对同一 RID 至多一条，`GenerateUpdatedUndoLog` 负责扩展 modified_fields）；
4. `UpdateTupleAndUndoLink` 原子更新 tuple + undo link（回调再校验 `ts_` 没变）；
5. 索引维护：**先墓碑化所有旧键**（键变化的索引项 `DeleteEntry(old_key, rid)`），再插入新键——这样批量更新 `1,2,3 → 2,3,4` 时唯一键不会中途冲突；
6. `AppendWriteSet`、主键插入失败 `taint`，最后输出更新行数。

**DeleteExecutor**（`src/execution/delete_executor.cpp`）：对每个 RID 做 MVCC 删除——生成 undo log（保存旧 tuple）、设置 `is_deleted_` 的 TupleMeta、更新索引需要的信息、写 write set、输出删除行数。

`taint` 的统一含义：发现不可继续的冲突（主键冲突、写写冲突、并发修改）→ `Transaction::SetTainted()` + 抛 `ExecutionException`；事务只能走 Abort，不能提交。

#### 2.4.6 聚合 / 连接 / 排序 / 窗口

| 执行器 | 实现方式 | 是否 pipeline breaker |
|---|---|---|
| `AggregationExecutor` | `SimpleAggregationHashTable`：group key → 聚合状态；`CombineAggregateValues` 更新 COUNT/MIN/MAX/SUM | 是（`Init()` 里读完 child） |
| `NestedLoopJoinExecutor` | `DrainExecutor` 把左右全读进内存，双重循环 + `EvaluateJoin`；LEFT JOIN 补 NULL | 是 |
| `HashJoinExecutor` | build 右侧 `AggregateKey → vector<Tuple>` 哈希表，probe 左侧；NULL key 不匹配 | 是 |
| `NestedIndexJoinExecutor` | 外层 tuple 求键 → 内表 `ScanKey` 点查 → `GetTuple` + deleted 过滤 | 是 |
| `ExternalMergeSortExecutor` | 当前实现：收集全部 tuple + `GenerateSortKey` + `std::stable_sort` | 是；**并未真正落盘** |
| `WindowFunctionExecutor` | 读全量 → PARTITION BY 分组 → 组内 ORDER BY 排序 → 计算 SUM/COUNT/MIN/MAX/RANK；RANK 有 streaming 分支 | 是 |
| `FilterExecutor` / `ProjectionExecutor` / `LimitExecutor` | 流式，保留 `child_offset_`/`remaining_` 做批次续传 | 否 |

面试时不要夸大：这些"外部排序/哈希连接"实现是**教学版接口 + 内存实现**，真正的多趟归并/溢写磁盘并没有落地。能讲清楚"为什么是 pipeline breaker、如果内存不够应该怎么改"比假装实现过更加分。

#### 2.4.7 优化器规则流水线

`Optimizer::Optimize` 的行为：

- `force_starter_rule_ == true`（测试用 `set force_optimizer_starter_rule=yes`）走 starter 流水线：
  `MergeProjection → MergeFilterNLJ → NLJAsIndexJoin → OrderByAsIndexScan → MergeFilterScan → SeqScanAsIndexScan`；
- 默认走 `OptimizeCustom`：
  `MergeProjection → MergeFilterNLJ → NLJAsHashJoin → OrderByAsIndexScan → SortLimitAsTopN → MergeFilterScan → SeqScanAsIndexScan`。

所有规则遵循同一模式：**后序遍历**（先递归 children）→ `CloneWithChildren` 重建当前节点 → 匹配结构 → 返回新计划。计划不可变（`AbstractPlanNodeRef = shared_ptr<const AbstractPlanNode>`），所以旧计划可以留给 `EXPLAIN` 打印。

两条必须能讲的规则：

1. **`SeqScan → IndexScan`**（`src/optimizer/seqscan_as_indexscan.cpp`）
   - `ExtractEquality` 识别"列 = 常量"（支持左右交换）；
   - `ExtractIndexCandidate` 递归处理 AND/OR：AND 找到一个可用等值即可，OR 要求每个分支都是同一索引列等值；
   - 找到 catalog 中匹配索引 → 构造 `IndexScanPlanNode`，**原始谓词仍保留为 residual filter**（索引只缩小候选范围，不替代语义判断）。

2. **`NestedLoopJoin → HashJoin`**（`src/optimizer/nlj_as_hash_join.cpp`）
   - `FlattenConjunctions` 摊平 AND；
   - `GetPredicateSide` 分类每个合取项涉及左/右/双侧；单侧谓词下推（`AddPredicateToChild`）；
   - `ExtractCrossEquality` 抽取跨表等值 → 变成 HashJoin 的 left/right keys；
   - 含 OR 的谓词不转换；没有可用等值键也不转换；残差谓词重写到拼接 schema 后用 Filter 包在 HashJoin 之上；
   - 有统计时还会比较两侧基数，决定哈希 build 侧（`kBuildSideSwapRatio`），这是本项目相对课程的加料。

#### 2.4.8 不变量与常见坑

不变量：

1. `Init()` 只调一次；`Next()` 的批次语义是"true=有数据，false=耗尽"；
2. 输出 `Tuple` 的 schema 必须与 `GetOutputSchema()` 一致；join 输出 = 左右 schema 拼接；
3. `rid_batch` 与 `tuple_batch` 一一对应（join/聚合没有真实 RID 时填 `RID{}` 或 dummy）；
4. 写执行器必须维护 write set / undo log / 索引三者一致；
5. 写执行器只输出一次影响行数；
6. NULL 语义必须按 SQL 三值逻辑，不能用 C++ 的 bool 隐式转换。

常见坑：

- `FilterExecutor` 忘记 `child_offset_`，批次截断后重复输出；
- `LimitExecutor` 向 child 请求超过剩余额度；
- `InsertExecutor` 只对"主键索引"做冲突检查，普通唯一索引漏掉；
- `UpdateExecutor` 边扫边改；
- `IndexScanExecutor` 全扫描时不过滤历史索引项，导致同一 RID 输出两次；
- Join 的 NULL key 被当成相等。

#### 2.4.9 锚点与测试

```text
src/binder/binder.cpp, bind_select.cpp, bind_insert.cpp, bind_variable.cpp
src/include/binder/bound_statement.h, bound_expression.h, bound_table_ref.h
src/planner/planner.cpp, plan_select.cpp, plan_insert.cpp, plan_aggregation.cpp, plan_expression.cpp, plan_func_call.cpp
src/optimizer/optimizer.cpp, optimizer_custom_rules.cpp, merge_projection.cpp, merge_filter_nlj.cpp,
             merge_filter_scan.cpp, nlj_as_hash_join.cpp, nlj_as_index_join.cpp,
             order_by_index_scan.cpp, seqscan_as_indexscan.cpp
src/include/execution/execution_engine.h
src/include/execution/executor_context.h
src/include/execution/executors/abstract_executor.h
src/execution/executor_factory.cpp
src/execution/execution_common.cpp
src/execution/{seq_scan,index_scan,filter,projection,limit,values}_executor.cpp
src/execution/{insert,update,delete}_executor.cpp
src/execution/{aggregation,hash_join,nested_loop_join,nested_index_join,external_merge_sort,window_function}_executor.cpp
src/include/execution/expressions/*.h
test/execution/, test/optimizer/, test/planner/, test/binder/
```

### 2.5 P4：MVCC 与事务（Watermark / Undo / 可见性 / Commit / Abort / GC / Serializable）

#### 2.5.1 三个时间戳（先分清再往下读）

| 名称 | 取值 | 含义 | 代码 |
|---|---|---|---|
| `read_ts_` | 事务开始时 `last_commit_ts_.load()` | 事务的快照读时间；决定"我能看到哪些已提交版本" | `Transaction::read_ts_`、`TransactionManager::Begin` |
| `commit_ts_` | 提交时 `last_commit_ts_ + 1` | 提交后被其他事务看到的时间；单调递增且唯一 | `Transaction::commit_ts_`、`TransactionManager::Commit` |
| `TransactionTempTs` | 就是 `txn_id_`（`TXN_START_ID = 1LL << 62` 起） | 标记"这是本事务尚未提交的写入"；远大于任何 commit ts，所以天然"未来" | `Transaction::GetTransactionTempTs()` |

`GetTransactionIdHumanReadable() = txn_id_ ^ TXN_START_ID`，只用于调试，不能参与任何逻辑判断。

#### 2.5.2 版本链数据结构

```text
TupleMeta { timestamp_t ts_; bool is_deleted_; }                 // 表堆里"当前物理版本"的标签
UndoLink { txn_id_t prev_txn_; int prev_log_idx_; }              // 指向更早版本
UndoLog  { bool is_deleted_; vector<bool> modified_fields_;
           Tuple tuple_; timestamp_t ts_; UndoLink prev_version_; }  // 一条前像
PageVersionInfo { shared_mutex mutex_; unordered_map<slot_offset_t, UndoLink> prev_link_; }
Transaction { atomic<state_>; atomic<read_ts_>; atomic<commit_ts_>;
              vector<UndoLog> undo_logs_; write_set_; scan_predicates_; }
TransactionManager { txn_map_; version_info_; last_commit_ts_; commit_mutex_; running_txns_ (Watermark); }
```

关键设计：

- **旧版本不复制整行**：`UndoLog` 只存 `modified_fields_` 标记的旧值（`Tuple` 用部分 schema 构造），节省空间；
- **一个事务对一个 RID 至多一条 undo log**：第二次修改同一 RID 时用 `GenerateUpdatedUndoLog` 把新发现的旧值合并进已有日志，保证 Abort 能恢复到事务开始前；
- **版本链头不在 tuple 里**：表堆只存 `TupleMeta`，`rid → 最新 undo link` 的映射在 `version_info_`（按页分桶，减少锁竞争）。

#### 2.5.3 读：可见性判定与版本重建

`execution_common.cpp` 的两个核心函数：

**`CollectUndoLogs(rid, base_meta, base_tuple, undo_link, txn, txn_mgr)`**：

```text
base_meta.ts_ == txn->GetTransactionTempTs()  → 返回空 vector（事务总能看见自己的未提交写）
base_meta.ts_ <= txn->GetReadTs()             → 已可见：
      is_deleted_ ? nullopt（快照时刻不存在）
                  : 空 vector（直接用 base tuple）
否则沿 undo_link 走：
      undo_log = txn_mgr->GetUndoLogOptional(*link)
      取不到 → nullopt（链断/被 GC）
      logs.push_back(undo_log)
      undo_log->ts_ <= read_ts → 找到快照时刻的版本，返回 logs
      link = undo_log->prev_version_
遍历完仍没找到 → nullopt（该版本对事务不可见）
```

**`ReconstructTuple(schema, base_tuple, base_meta, undo_logs)`**：

```text
values = base_tuple 的所有列
is_deleted = base_meta.is_deleted_
for log in undo_logs:                       // 从新到旧依次覆盖
    is_deleted = log.is_deleted_
    对 log.modified_fields_ 中为 true 的列：values[col] = log.tuple_ 的对应值
is_deleted → nullopt                        // 该版本是删除标记
否则构造 Tuple，保留 base_tuple 的 RID 返回
```

读路径（SeqScan/IndexScan）就是：`GetTupleAndUndoLink` 原子读 `(meta, tuple, link)` → `CollectUndoLogs` → `ReconstructTuple`。

#### 2.5.4 写：undo log 与冲突检测

`UpdateTupleAndUndoLink` / `GetTupleAndUndoLink`（`src/concurrency/transaction_manager_impl.cpp`）是 P4 的两个自由函数：

- `GetTupleAndUndoLink`：对表页加读锁，读 `(meta, tuple)`，再 `GetUndoLink(rid)`，把三者作为一个原子快照返回；
- `UpdateTupleAndUndoLink`：对表页加写锁，读基版本 → 执行可选 `check`（通常是"`ts_` 没被别人改过"）→ `UpdateTupleInPlaceWithLockAcquired` 原地写 → `UpdateUndoLink` 更新版本链头。

**为什么必须原子**：如果先读 tuple 再读 link，另一个事务可能插在两步之间修改页与链，当前事务就会"拿旧 tuple 配新 link"，把版本链写坏。

写冲突检测（三个写执行器统一）：

- 基元组 `ts_` 等于自己的 temp ts：自己写过，链头可能属于自己 → 合并 undo log；
- 基元组 `ts_` 是其他事务的 temp ts 且 `> read_ts_`：别人未提交的写，写写冲突 → `taint`；
- 基元组已删除且不是自己写的：更新/删除路径跳过，插入路径可能复用 RID。

#### 2.5.5 Commit

```text
commit_mutex_ 加锁（提交串行化）
状态必须是 RUNNING
commit_ts = last_commit_ts_.load() + 1
SERIALIZABLE 且 VerifyTxn 失败 → Abort，返回 false
txn_map_mutex_ 加锁：
   对 write set 的每个 rid：UpdateTupleMeta(TupleMeta{commit_ts, is_deleted_})
txn->commit_ts_ = commit_ts；last_commit_ts_.store(commit_ts)
txn->state_ = COMMITTED
running_txns_.UpdateCommitTs(commit_ts)  → 再 RemoveTxn(txn->read_ts_)
若 enable_logging：AppendLogRecord(COMMIT) + WaitForReplicated(commit_lsn)
```

两个细节：

- `UpdateTupleMeta` 只改 `TupleMeta`，**不碰 tuple 数据**——提交就是把"临时时间戳"换成"提交时间戳"；
- Watermark 的顺序不能反：先 `UpdateCommitTs` 再 `RemoveTxn`，否则水印可能停在旧提交时间。

#### 2.5.6 Abort

```text
状态必须是 RUNNING 或 TAINTED
对 write set 的每个 rid：
    GetTupleAndUndoLink 读当前 (meta, tuple, link)
    meta.ts_ != 自己的 temp ts → 跳过（已被别人覆盖）
    link 属于自己（prev_txn_ == txn_id）：
        取自己的 undo log → ReconstructTuple 恢复写前版本
        restored_meta = {undo_log.ts_, !restored.has_value()}
        恢复成功则 UpdateTupleInPlace 写回
    否则（本事务插入的新元组，没有前像）：
        UpdateTupleMeta({0, true})   // 保留物理槽位，标记 ts=0 的已删除
state_ = ABORTED；running_txns_.RemoveTxn(read_ts_)
若 enable_logging：AppendLogRecord(ABORT)
```

两个"为什么"：

- **为什么不物理删插入的行**：RID 已被索引引用，物理删会让索引项悬空；`ts=0` 低于一切有效提交时间（commit ts 从 1 开始），自然对所有人不可见；
- **为什么保留 undo 链**：简单 Abort 策略不要求"原子地同时改表堆和版本链"，旧快照仍可沿链重建历史。

#### 2.5.7 Watermark 与垃圾回收

`Watermark`（`src/concurrency/watermark.*`）维护"仍在读的最小 read_ts"：

- `AddTxn(read_ts)`：登记读时间戳，计数 +1；代码里有一个防御性分支（`read_ts < watermark_` 时下移水印），但正常不变量是 `read_ts >= commit_ts_ >= watermark_`，所以水印不会被新事务拉低；
- `RemoveTxn(read_ts)`：计数 -1，归零则删除，并从水印位置向后逐时间戳推进（摊还 O(1)）；
- `UpdateCommitTs(commit_ts)`：没有活跃事务时水印就是最新提交时间；
- `GetWatermark()`：有活跃事务返回最小 read_ts，否则返回 commit_ts_。

`GarbageCollection()`（stop-the-world）：

```text
watermark = running_txns_.GetWatermark()
遍历 catalog 所有表 → MakeEagerIterator 全表扫描
   base_meta.ts_ > watermark 时沿 undo 链走：
        记录 link->prev_txn_ 到 reachable_txns
        undo_log->ts_ <= watermark → 停（水印以下的版本不再被需要）
        链断/取不到 undo log → 停（悬空链接是合法的，不能报错）
在 txn_map_ 中删除"非 RUNNING/TAINTED 且不在 reachable_txns"的事务
```

为什么安全：任何活跃事务的 `read_ts ≥ watermark`，它需要的 undo log 要么 `ts > watermark`（被 reachable 标记），要么是"水印以下第一个可见版本"（遍历时被记录）。比水印更旧的版本不可能再被需要。

#### 2.5.8 Serializable：OCC 后向验证

`TransactionManager::VerifyTxn`（仅 SERIALIZABLE 事务在 Commit 前调用）：

```text
写集为空 → true（只读事务不验证）
收集"已提交且 commit_ts > 本事务 read_ts"的冲突事务
对每个冲突事务的每个 (table_oid, rid)：
    本事务在该表没有注册扫描谓词 → 跳过
    GetTupleAndUndoLink 读当前基版本，沿 undo 链找该冲突事务的日志：
        找到 → 用 newer_logs 重建"写之前"和"写之后"两个版本
        没找到且链上最老版本 ts == 冲突事务 commit_ts → 说明是它插入的
    对 before/after 分别求值本事务注册的扫描谓词
    任一命中 → 冲突，验证失败
全部通过 → true
```

两个关键点：

- **为什么同时检查 before 和 after**：插入/删除/更新都可能改变谓词结果；"原来匹配、后来被删"也是冲突，只检查新值会漏；
- **扫描谓词是谁注册的**：`SeqScanExecutor` 在扫描时若存在 filter predicate 且有事务，就 `txn->AppendScanPredicate(table_oid, predicate)`。所以 Serializable 的检测范围取决于扫描时注册了什么——这是课程约定的简化。

#### 2.5.9 并发控制全景（别把三个机制说成一个）

| 机制 | 在 BusTub 里的实际角色 |
|---|---|
| MVCC（快照隔离） | **主路径**：`read_ts` 快照 + undo 版本链，读不阻塞写、写不阻塞读 |
| 写冲突检测（first-updater-wins） | 写执行器检查"基版本是否被别人改成未来版本"，冲突就 `taint` |
| OCC 后向验证 | 仅 `SERIALIZABLE` 隔离级别在 Commit 前做，检测读偏斜 |
| 2PL / LockManager | 已实现（表锁/行锁/死锁检测线程），但 SQL 主路径只在 `TableHeap::InsertTuple` 对插入行加 X 锁；`ExecutorContext::GetLockManager()` 其余路径基本不用 |

面试标准答法：

> "BusTub P4 的主体是 MVCC 快照隔离 + 写冲突检测；Serializable 通过 OCC 后向验证补上读依赖检查。仓库里虽然实现了完整的 2PL LockManager，但 SQL 执行路径没有全面启用它，所以不能说 BusTub 是 2PL 数据库。"

#### 2.5.10 不变量与常见坑

不变量：

1. `commit_ts` 单调递增且唯一，`read_ts` 等于 Begin 时的最新 commit ts；
2. 表堆 `TupleMeta.ts_` 的取值只可能是：某个提交时间戳、某事务的 temp ts、或 0（Abort 后的插入）；
3. 同一事务对同一 RID 至多一条 undo log；
4. undo 链的 `ts_` 单调递减（新→旧）；
5. 可见性函数只依赖 `read_ts` 与链上 ts，不依赖真实时间；
6. 水印以下的 undo log 不再被任何活跃事务需要；
7. 写路径对 `(tuple, undo_link)` 的读写必须原子。

常见坑：

- `CollectUndoLogs` 把"自己的未提交写"当成需要回溯的版本（应先判 temp ts）；
- `ReconstructTuple` 应用 undo log 的顺序反了；
- Commit 先 `RemoveTxn` 再 `UpdateCommitTs`，水印倒退/卡住；
- Abort 物理删插入行，导致索引悬空；
- 忘记 `AppendWriteSet`，Commit/Abort/GC 都看不到这次写；
- Serializable 只在 SeqScan 注册谓词，IndexScan 路径漏注册（当前实现的真实局限）。

#### 2.5.11 锚点与测试

```text
src/include/concurrency/transaction.h          // Transaction / UndoLink / UndoLog / 状态/隔离级别
src/include/concurrency/transaction_manager.h  // TransactionManager / PageVersionInfo / Watermark 成员
src/concurrency/transaction_manager.cpp        // Begin / Commit / Abort / VerifyTxn / GC
src/concurrency/transaction_manager_impl.cpp   // UpdateUndoLink / GetUndoLink / UpdateTupleAndUndoLink / GetTupleAndUndoLink
src/concurrency/watermark.cpp
src/include/concurrency/watermark.h
src/execution/execution_common.cpp             // ReconstructTuple / CollectUndoLogs / Generate*UndoLog
src/include/execution/execution_common.h
src/include/concurrency/lock_manager.h
src/concurrency/lock_manager.cpp               // 2PL 实现（主路径只用于插入行锁）
test/txn/txn_timestamp_test.cpp
test/txn/txn_abort_serializable_test.cpp
test/txn/txn_scan_test.cpp
test/txn/txn_index_test.cpp
test/txn/txn_executor_test.cpp
test/concurrency/watermark_test.cpp
```

### 2.6 WAL / 恢复 / 检查点（内核与复制层的桥）

> 这一节是"单机内核的可靠性层"，也是复制层接入点。它不在 P0–P4 提交清单里，但**代码已实现且有测试**；同时要诚实说明它与 SQL 主路径的接线现状（§2.6.5）。

#### 2.6.1 LogRecord（`src/include/recovery/log_record.h`）

- 类型：`INVALID / INSERT / MARKDELETE / APPLYDELETE / ROLLBACKDELETE / UPDATE / BEGIN / COMMIT / ABORT / NEWPAGE`；
- 公共头：`size | LSN | txn_id | prev_lsn | type`，**`HEADER_SIZE = 24`**（`txn_id_t` 是 `int64_t`）；
- 变长负载：
  - INSERT：`tuple_rid | tuple_size | tuple_data`；
  - DELETE 三种：`tuple_rid | tuple_size | tuple_data`（delete tuple 供 UNDO）；
  - UPDATE：`tuple_rid | old_tuple_size | old_tuple | new_tuple_size | new_tuple`；
  - NEWPAGE：`prev_page_id | page_id`；
  - BEGIN/COMMIT/ABORT：无负载。
- `prev_lsn_` 字段是"同一事务上一条日志的 LSN"，但当前仓库的恢复实现**不依赖它**：写侧（`TransactionManager`）追加日志时传的是 `INVALID_LSN`，Undo 阶段按 LSN 降序扫描整份日志（见 §2.6.3）。字段保留是为了课程接口/未来 ARIES 链式回滚。

> **一个"读代码不要读注释"的例子**：`log_record.h` 顶部注释仍写 "HEADER is 20 bytes"，但实现是 24 字节；`log_manager.cpp` 的注释专门纠正了这一点（`txn_id_t` 为 int64）。面试里拿这个说明"注释会过期，序列化要以 `HEADER_SIZE` 常量为准"是加分的。

#### 2.6.2 LogManager（`src/recovery/log_manager.cpp`）

```text
AppendLogRecord(log_record):
  持 latch_：
    LSN = next_lsn_++
    序列化头（memcpy 到 log_buffer_）
    按类型序列化负载
    offset_ += size_；flush_lsn_ = lsn
    缓冲满 → notify 刷盘线程
    拷贝 payload 供复制层使用（锁外发）
  若 attach 了 ReplicatedWal：Append(payload, lsn) < 0 → 返回 INVALID_LSN
  返回 lsn

RunFlushThread（后台单线程）:
  enable_logging = true
  循环 wait_for(latch_, log_timeout, [缓冲满 | force_flush_ | !enable_logging])
  交换 log_buffer_/flush_buffer_；读 flush_lsn_
  锁外 DiskManager::WriteLog(flush_buffer_, flush_size)
  persistent_lsn_ = flushed_lsn

StopFlushThread: enable_logging=false → notify → join
ForceFlush: target = next_lsn_ - 1；置 force_flush_ → notify → 轮询等 persistent_lsn_ >= target
GetReplicatedCommittedLsn / WaitForReplicated：没 attach 时退化为本地 persistent_lsn_ / 立即返回 true
```

要点：

- **单写者**：日志文件只由刷盘线程写，保证记录按 LSN 顺序落盘；
- **双缓冲交换**：刷盘期间 `AppendLogRecord` 继续写新 `log_buffer_`，不阻塞；
- **persistent_lsn_ 只在真正 WriteLog 完成后推进**——这是 WAL "写后落盘"语义的关键；
- `AttachReplicatedWal` 后 `AppendLogRecord` 的返回语义从"本地已缓冲"变成"多数派已存下"，返回 `INVALID_LSN` 表示同步复制失败。

#### 2.6.3 LogRecovery（`src/recovery/log_recovery.cpp`）

- `ReadLogRecord(offset, record)`：从日志文件按偏移读一条完整记录（头 + 负载）；
- `DeserializeLogRecord(data, record)`：反序列化，布局必须与 `LogManager::AppendLogRecord` 严格对应；
- `Redo()`：ARIES 式 **repeating history**——从日志头顺序重放**所有**记录（不区分已提交/未提交），把变更重新应用到表堆；同时建立 `lsn_mapping_`（LSN → 文件偏移）并维护 `active_txn_`（崩溃时仍活跃的事务）。重放出的元组统一用 `TupleMeta{0, ...}`（0 比任何真实 commit ts 都小，对后续事务可见）。这是**表堆级的简化恢复**，不是完整 MVCC 恢复。
- `Undo()`：对 `active_txn_` 中（没有 COMMIT/ABORT）的事务回滚；实现按 **LSN 降序扫描整份日志**，对活跃事务的 INSERT 标删、DELETE 取消删除、UPDATE 用 `old_tuple` 覆盖。注释明确说明：因为写侧没有维护 `prev_lsn`，所以用"同一事务日志新的先撤销"来保证 undo 顺序，而不沿 `prev_lsn` 链。
- 恢复只处理表堆页（`TablePage`），不重做 B+Tree 索引页——这也是 SQL 复制不选 WAL 记录级的原因之一（§4.5）。

#### 2.6.4 CheckpointManager（`src/recovery/checkpoint_manager.cpp`）

```text
BeginCheckpoint:
  加锁 transaction_manager_->txn_map_mutex_   // quiesce：新事务不能开始、已有事务不能提交/中止
  log_manager_->ForceFlush()                 // 先 WAL 落盘
  buffer_pool_manager_->FlushAllPages()      // 再脏页落盘
EndCheckpoint:
  解锁 txn_map_mutex_                        // 事务恢复
```

顺序体现了 WAL 规则：**先日志后数据页**，保证任何已落盘页对应的日志都已经在磁盘上，崩溃后可以重做到一致状态。

#### 2.6.5 当前真实覆盖范围（必须诚实）

| 问题 | 当前事实 | 证据 |
|---|---|---|
| SQL 写路径会写哪些 WAL？ | 只写 `BEGIN`/`COMMIT`/`ABORT`（且 `enable_logging == true` 时） | `TransactionManager::Begin/Commit/Abort` 中的 `AppendLogRecord` |
| 数据页的 INSERT/UPDATE/NEWPAGE 日志谁来写？ | 没有执行器写；`LogRecord` 类型和 `LogRecovery` 支持，但 SQL 路径未接 | `grep AppendLogRecord src/` 只命中 transaction_manager 与 log_manager |
| 默认开启 WAL 吗？ | 否。`config.cpp` 中 `enable_logging(false)`；`RunFlushThread()` 才会置 true | `src/common/config.cpp` |
| shell 启动会做崩溃恢复吗？ | 不会。`LogRecovery` 只在 `test/recovery/log_recovery_test.cpp` 里被显式调用 | `grep LogRecovery src/` 无 instance 调用 |
| 那 WAL 代码有什么用？ | ① 课程 Project 4 的 WAL/恢复训练；② 复制层 harness 通过 `AttachReplicatedWal` 把 WAL 记录当 Raft 条目（测试/demo）；③ 为未来真正的记录级复制留接口 | `test/recovery/log_replication_test.cpp`、`tools/replication-demo/` |

这个边界很重要：**不要宣称"BusTub 单机内核有完整 WAL + 自动崩溃恢复"**。准确说法是"实现了 WAL 缓冲/刷盘、Redo/Undo 与 checkpoint，并有测试覆盖；但 SQL 执行路径目前只记录事务控制日志，崩溃恢复尚未接入 shell 启动流程"。

#### 2.6.6 锚点与测试

```text
src/include/recovery/log_record.h
src/include/recovery/log_manager.h
src/recovery/log_manager.cpp
src/include/recovery/log_recovery.h
src/recovery/log_recovery.cpp
src/include/recovery/checkpoint_manager.h
src/recovery/checkpoint_manager.cpp
src/common/config.cpp                       // enable_logging / log_timeout
src/concurrency/transaction_manager.cpp     // BEGIN/COMMIT/ABORT 日志
test/recovery/log_recovery_test.cpp
test/recovery/log_replication_test.cpp      // AttachReplicatedWal 的用法
tools/replication-demo/                     // WAL 搬运 + TCP follower demo
```

### 2.7 支撑模块：Catalog / Schema / Tuple / Type / Common

#### 2.7.1 Catalog（`src/catalog/`、`src/include/catalog/`）

- `Catalog` 管理表与索引：`CreateTable`、`GetTable`、`GetTableNames`、`CreateIndex`、`GetTableIndexes`、`GetIndex`；
- `TableInfo { Schema schema_; const string name_; unique_ptr<TableHeap> table_; const table_oid_t oid_; shared_ptr<TableStatistics> statistics_; }`（索引不挂在 TableInfo 上，由 Catalog 的 `indexes_` / `index_names_` 维护）；
- `IndexInfo { Schema key_schema_; string name_; unique_ptr<Index> index_; index_oid_t index_oid_; string table_name_; size_t key_size_; bool is_primary_key_; IndexType index_type_; }`；
- 统计（`table_statistics.h`）：`ColumnStatistics`（HLL 估 distinct + 精确行数/NULL 计数）、`TableStatistics`；写入路径通过 `TableHeap::SetStatisticsSink()` 注入；
- 并发：`BusTubInstance` 用 `catalog_lock_` 保护 catalog 读取，DDL 时独占。

#### 2.7.2 Schema / Column / Tuple

- `Schema` 构造时计算每列偏移：内联列累加 `GetStorageSize()`，非内联列（VARCHAR/VECTOR）只累加 `sizeof(uint32_t)` 的偏移指针；
- `Tuple` 数据 = 定长部分 + 变长区；构造函数按 schema 把 `Value` 序列化进去；`GetValue(&schema, i)` 反序列化；
- `Tuple::KeyFromTuple(schema, key_schema, key_attrs)` 从整行 tuple 生成索引键；
- `TupleMeta` 与 `Tuple` 分离：`TablePage` 的 TupleInfo 里存 `(offset, size, TupleMeta)`，所以"删行/换版本"可以只改 meta、不动数据。

#### 2.7.3 类型系统（`src/type/`）

- `TypeId`：TINYINT/SMALLINT/INTEGER/BIGINT/DECIMAL/BOOLEAN/VARCHAR/TIMESTAMP/VECTOR 等；
- `Type` 基类定义比较/转换/序列化接口，具体类型实现；
- `Value` 是带类型的值容器：NULL 用 `IsNull()` 判断，比较返回三值结果（`CmpTrue/CmpFalse/CmpNull`）；
- 数值比较、字符串转换、`CastAs` 是执行器/优化器里最常见的调用点。

#### 2.7.4 Common（`src/common/`、`src/include/common/`）

| 设施 | 文件 | 用途 |
|---|---|---|
| 全局常量/类型别名 | `common/config.h` | `BUSTUB_PAGE_SIZE=8192`、`BUFFER_POOL_SIZE=128`、`LOG_BUFFER_SIZE`、`BUSTUB_BATCH_SIZE=20`、`LRUK_REPLACER_K=10`、`frame_id_t/page_id_t/txn_id_t/lsn_t` |
| 宏/断言 | `common/macros.h` | `BUSTUB_ENSURE`（失败打印并 terminate）、`BUSTUB_ASSERT`、`DISALLOW_COPY_AND_MOVE` |
| RID | `common/rid.h` | `{page_id, slot_num}`，64 位打包 |
| Channel | `common/channel.h` | DiskScheduler 的线程安全队列 |
| Trace | `common/trace.h` | 打开 trace 后可看 Binder/Planner/Executor 调用轨迹 |
| 实例入口 | `common/bustub_instance.cpp` | 持有 bpm/txn_mgr/lock_mgr/catalog/execution_engine/checkpoint，`ExecuteSql` 全链路 |

#### 2.7.5 表堆（TableHeap / TablePage）

- `TablePage` 是 slotted page：8 字节页头（`next_page_id | num_tuples | num_deleted_tuples`）+ 每条 24 字节 TupleInfo `(offset, size, TupleMeta)` + 从页尾向前生长的元组数据区；
- `TableHeap` 是 TablePage 的单向链表：`first_page_id_`、`last_page_id_`、`latch_`；
- `InsertTuple`：写锁 last page → 放得下就插，放不下就 `NewPage` 链接新页 → 返回 `RID`；若 `lock_mgr != nullptr`，对插入行 `LockRow(EXCLUSIVE)`；
- `UpdateTupleInPlace`：要求新 tuple 长度与旧 size 一致（原地改写，不允许变长），带可选 `check` 回调；
- `UpdateTupleMeta`：只改 TupleMeta，不动数据；
- `MakeIterator`（快照式，记录 last_page/末槽，避免 Halloween）与 `MakeEagerIterator`（无界，P4 测试用）。

---

## 3. 端到端读写链路

这一章把 §2 的模块按"一条 SQL 的生命周期"串起来。建议配合断点/日志走一遍：`BUSTUB_TRACE` 打开后可以直接看到 Binder/Planner/Optimizer/Executor 的关键节点。

### 3.1 SELECT：从 SQL 到结果集

以 `SELECT * FROM t WHERE a = 1` 为例（假设 `t` 在 `a` 上有索引，优化器可能改写成 IndexScan）：

```text
① 解析与绑定
   BusTubInstance::ExecuteSql → txn = txn_manager_->Begin()（read_ts = last_commit_ts）
   Binder::ParseAndSave(sql) → Binder::BindStatement → BoundSelect

② 规划
   Planner::PlanQuery → Projection(Filter(SeqScan(t)))       // 未优化
   Planner 产出的表达式：ColumnValueExpression / ComparisonExpression / ConstantValueExpression

③ 优化（规则可多次触发，后序遍历）
   MergeFilterScan：Filter 下推进 SeqScan 的 filter_predicate_
   （若 a 上有索引）SeqScanAsIndexScan：SeqScan → IndexScanPlanNode
   其他规则：投影合并、谓词下推、NLJ→HashJoin…

④ 执行
   ExecutionEngine::Execute
     → ExecutorFactory::CreateExecutor 递归构建
     → ProjectionExecutor::Init → FilterExecutor::Init → IndexScanExecutor::Init
     → Next(tuple_batch, rid_batch, 20) 反复拉取
     → 结果追加到 result_set

⑤ 读页与可见性
   IndexScanExecutor::Init
     → index_info_->index_->ScanKey(key, &rids, txn)        // B+Tree::GetValue
       → ReadPageGuard(header) → FindLeafPage → ReadPageGuard(leaf)
     → 对每个 RID：GetTupleAndUndoLink（读表页 + 读版本链头）
       → CollectUndoLogs → ReconstructTuple（MVCC 可见版本）
       → 历史索引项过滤（KeyFromTuple 与索引键比较）
       → filter_predicate_->Evaluate
   SeqScan 路径同理，只是从 TableHeap::MakeEagerIterator 开始
   ReadPageGuard 背后：BufferPoolManager::CheckedReadPage → FetchPage
       → 命中：pin++ + RecordAccess
       → 未命中：free frame 或 ARC Evict → 脏页写回 → Reset → DiskScheduler 读页

⑥ 事务收尾
   TransactionManager::Commit（读事务也会提交：推进 commit_ts、更新 write set 的 meta、更新水印）
```

如果是**没有事务上下文**的调用（部分测试直接执行），可见性退化为"只看 `is_deleted_`"。

关键点：

- 优化器可能把 Filter 下推进 SeqScan，也可能把 SeqScan 改成 IndexScan；**两种都会做 residual filter**；
- 索引扫描不是"直接从索引拿行"：索引只给 RID，行数据仍要从 TableHeap 读，再做 MVCC 可见性判断；
- 读路径不产生 undo log、不写 write set；但 Serializable 读会注册 scan predicate。

### 3.2 INSERT：从一行值到落盘

```text
① Binder / Planner
   BoundInsert（table + child values/select）→ InsertPlanNode(child)
   若有主键/索引，catalog 里已有 IndexInfo

② 执行 InsertExecutor::Next
   → child_executor_->Next 拉取待插 tuple
   → 主键/普通索引冲突检查（find_reusable_rid）
   → 情况 A：复用已删除 RID
        GenerateNewUndoLog / GenerateUpdatedUndoLog
        UpdateTupleAndUndoLink(TupleMeta{temp_ts,false}, tuple, rid)
   → 情况 B：新 RID
        TableHeap::InsertTuple(TupleMeta{temp_ts,false}, tuple, lock_mgr, txn, oid)
          → WritePageGuard(last_page) → TablePage::InsertTuple → RID
          →（可选）LockRow(EXCLUSIVE)
        所有索引 index->InsertEntry(key, rid, txn)
          → B+Tree::Insert（tree_latch_ 写锁 → 页 Guard → 分裂/父传播）
   → AppendWriteSet(table_oid, rid)
   → 输出一行"插入行数"

③ 事务提交 TransactionManager::Commit
   → write set 中每个 rid：UpdateTupleMeta(TupleMeta{commit_ts, false})
   → last_commit_ts_ 前移、事务状态 COMMITTED、水印更新
   →（若 enable_logging）追加 COMMIT 日志

④ 页落盘
   dirty frame 不会立刻写盘；在以下时机写回：
     被 ARC 驱逐、显式 FlushPage/FlushAllPages、Checkpoint、进程关闭前的手工 flush
```

关键点：

- **RID 在插入时就固定**，索引项指向它；后续更新尽量原地改，保持 RID 稳定；
- 提交只改 `TupleMeta`（ts 从 temp ts 换成 commit ts），tuple 数据在写入时就已落页；
- 数据页何时落盘与事务是否提交**不是一一对应**的：提交不强制刷脏页（WAL 模式下由日志保证可重做；当前 SQL 路径甚至没写数据日志，所以更依赖 checkpoint/flush）。

### 3.3 UPDATE / DELETE：版本链的产生

**UPDATE**：

```text
child 输出 → 缓冲全部（pipeline breaker）
对每行：
  GetTupleAndUndoLink
  写写冲突检查（基版本被别人改成未来版本 → taint）
  target_tuple = 逐列求值 plan_->target_expressions_
  undo log：
     本事务已写过该 RID → GenerateUpdatedUndoLog（合并旧值）
     否则 → GenerateNewUndoLog（保存旧值）
  UpdateTupleAndUndoLink(TupleMeta{temp_ts,false}, target, rid)
  索引：
     键变化的索引项 → DeleteEntry(old_key, rid)（先墓碑化旧键）
     新键 → InsertEntry(new_key, rid)
  AppendWriteSet
```

**DELETE**：

```text
child 输出 RID
对每个 RID：
  GetTupleAndUndoLink
  写写冲突检查
  GenerateNewUndoLog（保存整行旧值，删除需要全列）
  UpdateTupleAndUndoLink(TupleMeta{temp_ts,true}, 原 tuple, rid)
  AppendWriteSet
  （索引项不物理删除；读时靠 is_deleted_ 与历史项过滤）
```

提交时这两种写同样只是把 `TupleMeta.ts_` 换成 commit ts；旧版本通过 undo log 仍然可被旧快照读到。

### 3.4 页的生命周期（把 BufferPool 串起来）

```text
NewPage()                     page_id 发号，页不在内存
   │
   ▼
CheckedWritePage(page_id)     FetchPage：
   │                            命中 → pin++ / RecordAccess
   │                            未命中 → free frame 或 Evict
   │                                      → 旧脏页写回
   │                                      → Reset frame
   │                                      → DiskScheduler 读入
   ▼
WritePageGuard                 frame rwlatch 加独占锁；GetDataMut 置 dirty
   │
   ├── 业务修改页内容（TablePage/B+TreePage）
   │
   ▼
Drop()/析构                    解锁 → pin-- →（最后一个 pin）SetEvictable(true)
   │
   ▼
帧留在内存（dirty）            后续被再次访问：命中；被驱逐：先写回再复用
   │
   ▼
FlushPage/FlushAllPages/Checkpoint → DiskScheduler 写页 → 清 dirty
DeletePage                    pin==0 才允许：Remove → 擦表 → Reset → 帧回 free list
```

易错点：

- `NewPage` 之后不访问就直接 `DeletePage`：页可能不在 page_table 中，`DeletePage` 会直接 `DeallocatePage`；
- Guard 生命周期跨越了"页被 Delete"的窗口：`DeletePage` 要求 pin==0，所以只要 Guard 还在就不会删除成功；
- `FlushPage` 期间如果页被驱逐，会读到不一致内容——所以它要临时 pin。

### 3.5 事务生命周期（时间轴）

```text
BEGIN
  txn_id = next_txn_id_++
  read_ts = last_commit_ts_
  running_txns_.AddTxn(read_ts)
  （若 enable_logging）WAL BEGIN
  │
  ├── 读：CollectUndoLogs + ReconstructTuple（只读，不写）
  │     若有 filter：AppendScanPredicate（Serializable 用）
  │
  ├── 写：写冲突检查 → undo log → UpdateTupleAndUndoLink → write set → 索引维护
  │
  ├── COMMIT
  │     commit_mutex_ → VerifyTxn（仅 SERIALIZABLE）
  │     commit_ts = last_commit_ts_ + 1
  │     写集 tuple meta → commit_ts
  │     last_commit_ts_ = commit_ts；state = COMMITTED
  │     Watermark.UpdateCommitTs → RemoveTxn
  │     （若 enable_logging）WAL COMMIT + WaitForReplicated
  │
  └── ABORT
        对写集：用自己的 undo log 恢复旧版本；插入行标 {0,true}
        state = ABORTED；RemoveTxn
        （若 enable_logging）WAL ABORT
```

### 3.6 一次崩溃恢复（WAL + LogRecovery）

标准 WAL 恢复流程（代码已实现，但注意 §3.7 的接线边界）：

```text
1. 打开数据库文件 + 日志文件（DiskManager）
2. LogRecovery::Redo()
     - 从日志头开始，顺序重放所有记录（repeating history，不区分提交状态）
     - 建立 lsn→offset 映射；维护 active_txn_（遇到 BEGIN 加入、COMMIT/ABORT 移除）
     - 重放出的元组统一写 TupleMeta{0,...}
3. LogRecovery::Undo()
     - 对 active_txn_ 中仍活跃（无 COMMIT/ABORT）的事务
     - 按 LSN 降序扫描日志，逐条应用逆操作（INSERT→标删，DELETE→取消删除，UPDATE→old_tuple 覆盖）
     - 注意：不沿 prev_lsn 链（写侧未维护），靠"新的先撤销"保证顺序
4. 恢复结束：表堆达到一致状态（索引页不在当前恢复范围内）
```

`CheckpointManager` 与之配合：`BeginCheckpoint` 先 quiesce 事务、`ForceFlush` WAL、`FlushAllPages` 脏页；`EndCheckpoint` 恢复事务。

### 3.7 链路中的四处"断点"（面试必须主动说）

把 §3.1–§3.6 的链路画完后，会发现四处没有接上的地方。它们不是 bug，而是当前项目边界：

| 断点 | 现状 | 后果 |
|---|---|---|
| 数据页 WAL | SQL 执行器不写 INSERT/UPDATE/NEWPAGE 日志，只有事务控制日志 | 崩溃时无法用日志重做 SQL 写入；只能靠"页已刷盘"的偶然性 |
| 自动恢复 | `LogRecovery` 只在测试中调用，shell/BusTubInstance 启动不调用 | 单机 shell 重启不会自动 redo/undo |
| 默认日志开关 | `enable_logging` 默认 false，只有 `RunFlushThread()` 置 true | 普通 SQL 执行默认完全不走 WAL |
| 复制接线 | `AttachReplicatedWal` 是WAL 搬运接缝（内存/TCP）；网络复制与 SQL 复制是另外两条链路 | 不能说"SQL 查询自动复制到 3 节点" |

再补两条"容易误解"的：

- `ExecutorContext::GetLogManager()` 返回 `nullptr`，说明执行器层面无法写 WAL；
- `BPlusTree` 没有 WAL（索引页重做不完整），这也是 SQL 复制选择命令级而不是 WAL 记录级的原因之一（见 §4.5）。

---

## 4. 与复制层的关系：单机内核 ≠ 复制层

> 这一章只讲"接缝"和"边界"，复制层内部的 Raft/分段 WAL/快照/验证体系不在本文展开。需要细节时按文末链接去看分册与讲解稿。

### 4.1 三条链路，不要混成一条

```text
A. BusTub 单机 SQL 内核
   SQL → Binder/Planner/Optimizer/Executor → TableHeap/B+Tree/TransactionManager
       → BPM/PageGuard → DiskScheduler → DiskManager
       → LogManager（可选 WAL）
       → （可选）AttachReplicatedWal

B. 网络 Raft 复制（独立进程）
   raftctl / 客户端 RPC → TcpTransport::Propose → ReplicaServer
       → LogStore::Append → WalWriter 组提交 → WalLog 分段 fsync
       → 多数派 AppendEntries → AdvanceCommitLocked → ApplyCommitted
       → StateMachine（KvStateMachine / LogPrefixStateMachine）
       → SnapshotStore（安装快照）
   这条链路不经过 BusTub SQL 引擎。

C. SQL 命令级复制 MVP
   bustub-sql-client（leader hint/retry）
       → bustub-replica（ReplicaServer + BusTubInstance）
       → Raft 多数派 commit（payload = SQL command envelope）
       → leader 执行 SQL；follower 按序重放同一条 SQL
       → 物理快照（catalog + DB 文件 + 索引重建）+ request_id 去重 + fence
   这是"命令级复制"，不是 WAL 记录级复制，也不是 SQL 透明复制。
```

三条链路共用的是**术语与思路**（日志条目、LSN/index、commit、快照、多数派），不是同一份运行时。

### 4.2 接缝 A：`LogManager::AttachReplicatedWal`（WAL 搬运接缝（内存/TCP））

```cpp
// src/include/recovery/log_manager.h
void AttachReplicatedWal(replication::ReplicatedWal *wal);
auto GetReplicatedCommittedLsn() -> lsn_t;
auto WaitForReplicated(lsn_t lsn, int timeout_ms = 5000) -> bool;
```

- `ReplicatedWal` 在 `src/include/replication/replicated_wal.h`：默认是内存副本，也可通过 `SetTcpTransport` 走真实 socket 到 `replicationd`；它把 WAL 记录作为 Raft 日志条目复制，但 follower 只存日志，不 apply BusTub；
- `LogManager::AppendLogRecord` 在 attach 后会调用 `replicated_wal_->Append(payload, lsn)`，失败返回 `INVALID_LSN`；
- `TransactionManager::Commit` 在 `enable_logging` 时追加 COMMIT 日志，然后 `WaitForReplicated(commit_lsn)`：**多数派持久化之后才返回提交成功**；
- 用户：`test/recovery/log_replication_test.cpp`、`tools/replication-demo/`。

它能证明什么：WAL 记录可以按 LSN 顺序复制，且"返回成功"能被绑定到"多数派已持久化"。

它不能证明什么：真实网络、真实多进程、完整 SQL 状态复制。它是**测试/演示用 harness**，不要把它当成生产复制栈。

### 4.3 接缝 B：网络复制（`replicationd`）

- 入口：`tools/replicationd/replicationd.cpp`（进程 + 命令行）；
- 复制核心：`src/replication/tcp_transport.{h,cpp}`（Raft 状态机 + 网络 RPC + 客户端）；
- 存储：`wal_writer`（组提交）、`wal_log`（分段 WAL）、`snapshot_store`（v2 快照）、`hard_state`（term/vote 落盘）；
- 状态机：`state_machine.h` 的 `LogPrefixStateMachine`（快照=日志前缀，用于兼容/对照）与 `KvStateMachine`（payload 为 `k=v` / `-k`）；
- 服务化：`metrics`、`http_server`、`log`、`startup`、`config`；
- 工具/验证：`raftctl`、`lincheck`、`test/recovery/*`、`scripts/linux/ci.sh`。

**边界**：它有自己的 WAL 格式、自己的状态机、自己的快照，不调用 BusTub 的 Binder/Planner/Executor。想了解实现，按 [`代码阅读顺序-从零复盘.md`](../代码阅读顺序-从零复盘.md) 的 L0–L8 顺序读，或先看[`talks/01-P0-不丢数据.md`](../talks/01-P0-不丢数据.md)、[`talks/03-P2-分段WAL.md`](../talks/03-P2-分段WAL.md)、[`talks/04-P3-状态机快照.md`](../talks/04-P3-状态机快照.md)、[`talks/06-P5-验证体系.md`](../talks/06-P5-验证体系.md)。

### 4.4 接缝 C：SQL 命令级复制 MVP（`bustub-replica`）

代码：`src/include/bustub_replica/sql_command.h`、`src/bustub_replica/sql_state_machine.cpp`、`tools/bustub-replica/main.cpp`、`tools/bustub-sql-client/main.cpp`；说明见 [`SQL复制MVP实现说明.md`](../SQL复制MVP实现说明.md)。

写路径（简化）：

```text
client → bustub-replica（SQL handler）
  if fenced: 拒绝
  if read-only: 本地执行
  else:
    command = SqlCommand{kSql, origin, request_id, sql}
    reply = server.Propose(command.Encode())      // Raft 多数派 commit
    if !reply.success: 返回 NOT_LEADER
    result = state_machine.ExecuteLeaderSql(command)  // leader 执行
    if !result.ok: 本地 fence + Propose(kFence)（让 follower 也 fence）
    return result
```

follower apply：

```text
if kind == kFence: Fence(reason)
if fenced: 忽略
if request_id 已执行: 跳过（幂等）
执行 SQL；失败 → Fence
成功 → 记录 per-client 去重窗口（watermark/recent）+ 结果
```

其它已做能力：多语句事务（BEGIN/DML/COMMIT 各为一条 Raft 命令，客户端需在同一会话）、物理快照（catalog + DB 文件 + index root + request 去重表；SQL dump 仅 fallback）、`/metrics`、`/readyz`、`FENCE` 文件、follower ReadIndex + apply 水位、`--auth-token`。

### 4.5 为什么它不是"SQL 透明复制"

`SQL复制MVP实现说明.md` §2 自己给了原因，归纳成五条：

1. **索引没有完整 WAL**：`LogRecovery` 主要 redo 表堆，B+Tree 索引页没有完整日志；follower 只 replay WAL 会出现"表对了、索引错了"；
2. **选了命令级**：follower 重新执行 SQL，索引由 BusTub 执行器自然维护，先打通端到端验证链路；
3. **依赖执行确定性**：同一条 SQL 在 leader/follower 上必须产生相同结果；随机函数、时间函数、并发顺序都会破坏它；
4. **事务只在同一会话**：客户端要跨进程保持事务，需要服务端 session/txn 绑定；当前做到 client/txn session、txn_id 校验、promotion abort、completed 状态/查询；active session 不快照；
5. **快照是物理快照但大库工程化未完成**：catalog + DB 文件 + 索引重建已落地；流式/root 重开未做。

所以正确的描述是：

- ✅ "在 BusTub 之上实现了一个基于 Raft 的命令级 SQL 复制 MVP：leader 提交 SQL 命令后执行，follower 按序重放，支持物理快照、去重、fence 与 follower read。"
- ❌ "实现了 SQL 透明复制" / "SQL 查询自动复制到 3 个节点" / "WAL 记录级复制"。

### 4.6 概念对应表：内核 ↔ 复制层

| BusTub 内核概念 | 复制层对应物 | 关系说明 |
|---|---|---|
| `LogRecord` | `WalEntry` / `WalRecord` | 都是"日志条目"，字段与用途不同 |
| `LogManager` 日志缓冲 | `LogStore` + `wal_writer` 队列 | 都是"先缓冲、再批量落盘" |
| `LSN`（`lsn_t`） | `index`（Raft 日志下标） | 都是单调递增序号，但语义与空间不同 |
| `persistent_lsn_` | `persisted_index` | 都表示"已持久化到哪" |
| `commit_ts_` | `commit_index` | 一个是事务可见性时间戳，一个是 Raft 提交下标 |
| `TableHeap` + `B+Tree` 状态 | `StateMachine`（KV/LogPrefix/SQL） | 都是"被复制的状态"抽象，但复制层是简化实现 |
| `CheckpointManager` + 脏页刷盘 | `SnapshotStore` + `InstallSnapshot` | 都在解决"日志太长 → 用状态快照追平" |
| `TransactionManager` 可见性 | 复制层不关心 | 复制层只保证日志顺序一致，不实现事务可见性 |

### 4.7 面试口径：30 秒 / 2 分钟

**30 秒版**：

> "这个仓库分两层：BusTub 单机 SQL 内核（P0–P4：缓冲池、B+Tree、执行器/优化器、MVCC）和一层 Raft 复制。复制层接在 WAL/日志这一层，另外有一个命令级 SQL 复制 MVP：Raft 提交 SQL 命令，leader 提交后执行，follower 按序重放。它不是 SQL 透明复制——SQL 引擎和网络复制之间目前是命令级/harness 级接线。"

**2 分钟版**（先讲边界，再讲能力，最后讲缺口）：

1. 单机内核：P0 CMS → P1 BufferPool/ARC/PageGuard → P2 B+Tree（墓碑）→ P3 执行器/优化器 → P4 MVCC/Undo/GC/Serializable；
2. 可靠性层：LogManager（WAL 缓冲/刷盘/ForceFlush）、LogRecovery（Redo/Undo）、Checkpoint；
3. 复制层：独立 Raft 进程 replicationd（分段 WAL、快照、指标、验证体系）；SQL 侧是命令级 MVP（SQL envelope + 快照 + 去重 + fence）；
4. 边界：数据页 WAL 未接执行器、自动恢复未接 shell、SQL 复制依赖执行确定性、事务只支持同会话；
5. 如果继续做：补 index/catalog WAL 走 WAL 记录级复制（Route A），或做 SQL 透明代理 + 物理 checkpoint + session/自动 abort（Route B）。

### 4.8 继续做的路线（可选，面试"下一步"素材）

| 路线 | 要补什么 | 难点 |
|---|---|---|
| A. WAL 记录级复制 | 让 Insert/Update/Delete 生成数据页日志；补 B+Tree 索引页日志；follower 用 LogRecovery 重放 | 索引页日志、确定性、日志格式兼容 |
| B. SQL 透明复制 | SQL 代理/网关、服务端 session/txn 绑定、物理 checkpoint/流式快照、自动 fence/重建 | 事务跨切主、快照一致性、执行确定性 |
| C. 只做可观测/运维 | 指标、trace、健康检查、故障演练 | 相对容易，但不能替代正确性 |

相关文档：[`架构设计-BusTub与复制层融合方案.md`](../架构设计-BusTub与复制层融合方案.md)、[`SQL复制MVP实现说明.md`](../SQL复制MVP实现说明.md)、[`指标说明.md`](../指标说明.md)、[`时序图-Raft操作代码级.md`](../时序图-Raft操作代码级.md)。

---

## 5. 常见面试题 32 道（按模块分组，含追问与危险答案）

> 用法：先自己答，再看"标准回答"；"追问"是面试官顺着你的答案往下挖的第二三层；"危险答案"是听起来像对、实际会被扣分（甚至暴露没读过代码）的说法。每题最后给了代码锚点，方便回头验证。

### 5.1 P0 / 基础数据结构（4 题）

#### Q1. Count-Min Sketch 为什么查询取最小值？估计会偏大还是偏小？

**标准回答**：

- 插入时每行对应桶 `+1`；查询时读每行同一个元素的桶，取最小值。
- 被查询元素自己一定给每行贡献了计数，所以**真实值 ≤ 估计值**；其他元素的哈希冲突只会让桶计数变大，因此估计只会偏大、不会偏小。
- `width` 控制单行冲突概率（越宽越准），`depth` 控制独立估计数量（越深越稳）；两者都是空间与精度的折中。

**追问**：

- 误差上界怎么描述？→ 经典的 `ε ≈ e / width`、成功概率 `1 - δ`（`depth = ln(1/δ)`），不必背常数，说清"宽度换精度、深度换置信度"即可。
- 那 `TopK` 为什么必须传候选集？→ CMS 只存计数矩阵，不存 key 集合，无法反推出"出现过哪些 key"。

**危险答案**：

- "哈希冲突会让估计偏小"——方向反了。
- "增加 depth 只是多占内存，不会更准"——depth 降低的是估计误差的概率上界。

**代码锚点**：`src/primer/count_min_sketch.cpp`（`Insert/Count/Merge/TopK`）、`test/primer/count_min_sketch_test.cpp`。

#### Q2. CMS 为什么用 `std::atomic` + `memory_order_relaxed`？这套经验能用到事务字段上吗？

**标准回答**：

- P0 测试包含并发插入；同一行的不同 key 可能落到同一个计数器，普通 `++` 会丢更新，所以用原子 `fetch_add`。
- `relaxed` 够用的原因：每个计数器独立单调递增，模块不依赖"不同桶之间的顺序"，只要求"计数近似正确"。
- **不能外推**：事务的 `read_ts_`/`commit_ts_`/`state_` 承载可见性与提交顺序的不变量，必须用正确的同步（锁或更强的内存序），否则会出现"看到不该看到的版本"这类数据竞争级 bug。

**追问**：

- `Merge` 有什么前置条件？→ 两个 sketch 的 `width/depth` 必须相同，否则桶不对应。
- `Clear` 要做什么？→ 所有计数器归零；如果有 top-k 相关缓存状态也要清理。

**危险答案**：

- "只要是 atomic，用 relaxed 都安全"——把"近似统计"的边界套到"正确性状态"上。
- "CMS 可以替代精确计数器做唯一性判断"——它是概率结构，不能用于正确性判定。

**代码锚点**：`src/primer/count_min_sketch.cpp`；对照 `src/include/concurrency/transaction.h` 中三个 `std::atomic` 字段的用途。

#### Q3. P0 那六个数据结构，后来都用在哪了？请各举一处代码。

**标准回答**（按"技法"而不是"类型"回答）：

| 技法 | 后续落点 |
|---|---|
| 写时复制 + 结构共享 | 优化器规则 `CloneWithChildren` 重建计划树；`AbstractPlanNodeRef = shared_ptr<const AbstractPlanNode>` |
| 旧版本可用 | MVCC 的 `read_ts_` 快照 + undo 版本链 |
| 标记删除 + 读时过滤 | B+Tree 墓碑 `tombstones_` / `IsTombstoned`；`TupleMeta::is_deleted_` |
| 读写锁分离 | `BPlusTree::tree_latch_`、`FrameHeader::rwlatch_`、`catalog_lock_` |
| 快照 + 在途计数 + 延迟回收 | `FrameHeader::pin_count_` + PageGuard；`Watermark` + `GarbageCollection` |
| 编译期定策略 | `BPlusTree<..., NumTombs>` + `if constexpr`；`GenericKey<N>` |

- 加一句"加料"：`HyperLogLog` 被接进 `catalog/table_statistics.h`，优化器用它估行数/distinct，决定 HashJoin 的 build 侧。

**追问**：

- 这些结构被后续代码直接引用了吗？→ 大部分没有；真正继承的是模式。
- 哪条传承最"逐字级"？→ 墓碑（ORSet → B+Tree 墓碑 → `is_deleted_`）和读写锁（SkipList → `tree_latch_`）。

**危险答案**：

- "SkipList 就是 BusTub 的索引实现"——不是；索引是 B+Tree/哈希/STL 容器。
- "P0 是零件库，后面会直接调用"——后续代码几乎不引用这些类型。

**代码锚点**：`src/storage/index/b_plus_tree.h`、`src/optimizer/merge_projection.cpp`、`src/include/storage/table/tuple.h`、`src/include/catalog/table_statistics.h`。

#### Q4. 墓碑删除从 ORSet 到 B+Tree 再到 MVCC，最大的坑是什么？

**标准回答**：

- ORSet 的墓碑是**逻辑身份**（uid 集合），与位置无关；B+Tree 的墓碑落在**物理槽位下标**上，任何数组搬移都必须同步修正墓碑下标（插入右移 +1、物理删除左移 -1、复活清墓碑、墓碑满踢最老、分裂时按记录分半）。
- 漏掉任何一处，就会出现"活槽位被当成墓碑"：读时被跳过、插入时被覆盖，最严重的是**同一主键被两个事务都插入成功**。
- MVCC 的墓碑是 `TupleMeta.is_deleted_`，由可见性函数统一过滤，由 GC 按水印回收；它没有"槽位下标"问题，但有"版本链/undo 链"问题。

**追问**：

- `MarkTombstone` 的返回值什么意思？→ false=只记了墓碑；true=墓碑满，物理删掉了最老记录（页大小真的变了）。
- `NumTombs == 0` 时是什么语义？→ 编译期退化为"立即物理删除"的传统 B+Tree。

**危险答案**：

- "墓碑只是读的时候跳过，不影响插入"——插入必须检查并复活墓碑槽位。
- "墓碑和 MVCC 的 is_deleted_ 是一回事"——一个是索引项逻辑删除，一个是行版本标记。

**代码锚点**：`src/storage/page/b_plus_tree_leaf_page.cpp`（`MarkTombstone/RemoveAt/RemoveTombstoneAt`）、`src/storage/index/b_plus_tree.cpp`、`src/include/storage/table/tuple.h`。

### 5.2 P1 / Buffer Pool（6 题）

#### Q5. `FrameHeader` 有哪些字段？`pin_count_` 为什么是 atomic？`rwlatch_` 保护什么？

**标准回答**：

- 字段：`frame_id_`（不变）、`rwlatch_`、`pin_count_`、`is_dirty_`、`page_id_`、`data_`。
- `pin_count_` 表示有多少 Guard/调用方正在使用该页；pin>0 的帧不能被驱逐。它是 atomic，且所有修改都在 `bpm_latch_` 下进行——atomic 是防御性/读路径友好，**不代表可以绕过锁修改**。
- `rwlatch_` 保护页内容：读 Guard 拿共享锁、写 Guard 拿独占锁；它和 `bpm_latch_` 是两把不同的锁。

**追问**：

- 页内容什么时候置脏？→ 只有 `WritePageGuard::GetDataMut()` 会置 `is_dirty_ = true`。
- `FrameHeader::Reset()` 做什么？→ 清零数据、pin=0、dirty=false、page_id=INVALID，复用一个帧前必须调用。

**危险答案**：

- "pin_count 是 atomic，所以修改不用加 bpm 锁"——计数一致性还需要锁来保证。
- "rwlatch 保护 page_table"——page_table 由 `bpm_latch_` 保护。

**代码锚点**：`src/include/buffer/buffer_pool_manager.h`、`src/buffer/buffer_pool_manager.cpp`。

#### Q6. 讲一下 `FetchPage` 的完整流程。命中/未命中分别怎么走？磁盘 IO 在哪一步？

**标准回答**：

1. `page_id == INVALID_PAGE_ID` → 返回 `nullopt`；
2. 命中 `page_table_`：`pin++` → `replacer_->RecordAccess` → `SetEvictable(false)` → 返回帧；
3. 未命中：优先 `free_frames_`，否则 `replacer_->Evict()`；无可用帧 → `nullopt`；
4. 若选中帧还装着旧页：旧页脏 → 构造写请求 → `DiskScheduler::Schedule` → `future.get()` → 清脏位；再把旧页从 `page_table_` 删掉；
5. `frame->Reset()`；写入新 page_id；pin=1；登记 page_table；`RecordAccess` + `SetEvictable(false)`；
6. 构造读请求 → `Schedule` → `future.get()` 等读完 → 返回帧。

- 整个流程在 `bpm_latch_` 内（`FetchPage` 是私有函数，要求调用者已持锁）；
- 磁盘 IO 在 DiskScheduler 的后台线程执行，但 `future.get()` 会让当前线程阻塞等待——"异步"是相对磁盘 worker 的，不是相对调用方。

**追问**：

- 如果所有帧都被 pin 住会怎样？→ `Evict()` 返回 `nullopt`，`CheckedReadPage` 返回空 `optional`；`ReadPage` 强制版会 abort。
- 为什么必须先写脏页再复用帧？→ 否则丢失已修改但未落盘的数据。

**危险答案**：

- "FetchPage 先放锁再去分配帧"——分配帧/改 page_table 必须持锁。
- "一个 page 可以同时映射多个 frame"——破坏"一页一帧"，会导致同页两个副本不一致。

**代码锚点**：`src/buffer/buffer_pool_manager.cpp`（`FetchPage/CheckedReadPage/CheckedWritePage`）。

#### Q7. `PageGuard` 的 RAII 怎么实现的？`Drop()` 为什么必须"先解锁、后减 pin"？

**标准回答**：

- 构造函数私有，只有 BPM 是 friend；构造时对 `frame_->rwlatch_` 加共享/独占锁并置 `is_valid_`；析构调用 `Drop()`。
- `Drop()` 顺序：
  1. `unlock_shared()/unlock()` 释放页锁；
  2. 在 `bpm_latch_` 下 `pin_count_--`；
  3. 若这是最后一个 pin，`replacer_->SetEvictable(true)`；
  4. 把自身置为无效（page_id=INVALID、reset shared_ptr、`is_valid_=false`）。
- 先解锁后减 pin：如果先减 pin，帧可能在仍持有页锁时被驱逐/复用，出现"锁的是旧页、写的是新页"；解锁后不再触碰页数据，再安全地归还 pin。
- 移动构造/赋值必须让源 Guard 失效，否则双重解锁/双重减 pin。

**追问**：

- `Drop()` 幂等吗？→ 是，`if (!is_valid_) return;`。
- `Flush()` 和 `Drop()` 的关系？→ Flush 只写盘清脏位，不释放锁/pin；通常先 Flush 再让 Guard 析构。
- 读 Guard 能调 `GetDataMut` 吗？→ 不能，只有写 Guard 有；写 Guard 调 `GetDataMut` 会置脏。

**危险答案**：

- "Guard 析构只减 pin 不解锁"——两件事都要做，顺序还很重要。
- "Guard 可以拷贝"——拷贝会导致双重释放，必须 move-only。

**代码锚点**：`src/storage/page/page_guard.cpp`、`src/include/storage/page/page_guard.h`。

#### Q8. ARC 和 LRU-K 有什么区别？ghost list 解决什么问题？`Evict()` 和 `Remove()` 有什么不同？

**标准回答**：

- LRU-K 用"第 k 次最近访问"的 k-distance 排序，访问次数 < k 的帧视为 `+∞`（优先淘汰）；它只维护活跃帧的历史。
- ARC 维护四条列表（MRU/MFU/两个 ghost）+ 目标参数 `p = mru_target_size_`，根据 ghost 命中动态调 p：命中 MRU ghost 调大 p（更保护"只访问过一次"的页），命中 MFU ghost 调小 p。
- ghost 只存 page id，**不占帧**；它让 ARC 能"记住刚被淘汰的页原来属于哪一类"，从而自适应工作负载。
- `Evict()` 是算法性淘汰（会把 page id 放进 ghost）；`Remove()` 是管理性删除（DeletePage 用，彻底移除、不留 ghost）。

**追问**：

- 为什么 `Size()` 返回可驱逐帧数而不是总帧数？→ 它回答"现在还能淘汰几个"，不是缓存容量。
- 被 pin 的帧会被 Evict 吗？→ 不会，扫描时跳过 `evictable_==false`，必要时从另一侧再找。

**危险答案**：

- "ghost 列表也占内存帧"——只占元数据，不占 frame。
- "Evict 之后帧就被删除了"——帧会被复用，页只是被换出。

**代码锚点**：`src/buffer/arc_replacer.cpp`、`src/include/buffer/arc_replacer.h`、`src/include/buffer/lru_k_replacer.h`。

#### Q9. BufferPoolManager 里有几把锁？锁顺序是什么？`FlushPage` 为什么要临时 pin？

**标准回答**：

- 两把：`bpm_latch_`（保护 page_table/free list/replacer/FrameHeader 元数据）和每个帧的 `rwlatch_`（保护页内容）。
- 顺序：先 `bpm_latch_`，再帧锁。`CheckedReadPage/CheckedWritePage` 在持有 `bpm_latch_` 时调用 `FetchPage`，随后构造 Guard 拿帧锁，所以是 bpm → frame；`Drop()` 是先放帧锁，再拿 bpm 锁减 pin，不构成反向持锁。
- `FlushPage` 需要临时 pin：它在 `bpm_latch_` 下找到帧后要放锁去拿帧的写锁；如果这中间帧被驱逐，就会刷错页/刷到一半被复用。临时 `pin++` + `SetEvictable(false)` 保证"从定位到拿锁"期间帧不会被换走，刷完再 `pin--` 并恢复可驱逐。
- `FlushAllPages` 先在锁内收集 page_id 快照，放锁后逐页 `FlushPage`，避免持 `bpm_latch_` 做磁盘 IO。

**追问**：

- `FlushPageUnsafe` 什么时候能用？→ 调用者已保证没有并发写（测试/特殊路径），它不加帧锁。
- 为什么不在 `FetchPage` 里顺便刷所有脏页？→ 那会把换页变成全量 IO，延迟不可控。

**危险答案**：

- "持 `bpm_latch_` 做磁盘 IO 也没问题"——会阻塞所有页操作，是性能事故。
- "Flush 只需要读锁"——刷盘要把页内容稳定地写出，必须独占（写）锁，否则可能刷出中间态。

**代码锚点**：`src/buffer/buffer_pool_manager.cpp`（`FetchPage/FlushPage/FlushAllPages/DeletePage`）。

#### Q10. `DiskScheduler` 为什么需要异步？它的请求、线程、停止是怎么设计的？

**标准回答**：

- 请求是 `DiskRequest { is_write, data, page_id, std::promise<bool> }`；含 promise 所以只能 move，`Schedule(std::vector<DiskRequest>&)` 逐个 move 进 `Channel<std::optional<DiskRequest>>`。
- 后台 worker 循环取请求 → 调 `DiskManager::ReadPage/WritePage` → `promise.set_value(true)`；调用方用 `future.get()` 等完成。
- 析构时向队列放 `std::nullopt` 通知退出，然后 `join` 后台线程。
- 意义：把"页级等待"集中到一个调度点，BPM 不需要自己管理线程；批量 `Schedule` 还能让多个页请求连续投递。

**追问**：

- 为什么不用"每个请求一个线程"？→ 线程创建/切换成本高，且磁盘本身是串行化设备。
- `DeallocatePage` 为什么直接转发？→ 删除页不需要数据搬运，直接 `DiskManager::DeletePage` 即可。

**危险答案**：

- "DiskScheduler 负责维护 page_table"——那是 BPM 的职责。
- "promise 可以拷贝进 vector"——promise 不可拷贝，只能 move。

**代码锚点**：`src/include/storage/disk/disk_scheduler.h`、`src/storage/disk/disk_scheduler.cpp`、`src/storage/disk/disk_manager.cpp`。

### 5.3 P2 / B+Tree（6 题）

#### Q11. 内部页和叶子页的布局是什么？为什么内部页第 0 个 key 无效？

**标准回答**：

- 公共头 12 字节：`page_type | size | max_size`；叶子页多 4 字节 `next_page_id`。
- 内部页：`size` 个条目 = `size` 个 child 指针 + `size` 个 key，其中 `key[0]` 是占位；有效分隔键是 `key[1..size-1]`，`child(i)` 覆盖 `[key(i), key(i+1))`。搜索时 `Lookup` 找"最后一个 ≤ key 的分隔键"对应的 child，因此 key[0] 永远不参与比较。
- 叶子页：有序 key 数组 + RID 数组，`next_page_id_` 串成叶子链；另有墓碑缓冲（`tombstones_`）记录被逻辑删除的物理下标。

**追问**：

- 为什么内部页不存 n+1 个 child 而存 n 个？→ 这一版把 child 与 key 成对存（size 个条目），第 0 个 key 占位；这样插入/删除/分裂时数组下标的对应关系简单。
- `max_size` 和 `min_size` 什么关系？→ `min_size` 由 `max_size` 推出（半满规则），根节点是特例。

**危险答案**：

- "内部页有 n 个 key 和 n+1 个 child"——这是教科书常见画法，但**当前代码不是**；照背会被追问细节时露馅。
- "key[0] 存的是最小值"——它只是占位，不参与查找。

**代码锚点**：`src/include/storage/page/b_plus_tree_page.h`、`b_plus_tree_internal_page.h`、`b_plus_tree_leaf_page.h`。

#### Q12. B+Tree 插入的完整流程？根分裂时树高、header、父指针怎么变？

**标准回答**：

1. 加 `tree_latch_` 写锁；空树 → `NewPage` 建叶子 → `Init` → `Insert(0)` → 写 header 的 `root_page_id_`；
2. `FindLeafPage` 记录 `path`，给叶子加写 Guard；
3. `KeyIndex` 定位：重复键且未墓碑 → 返回 false；已墓碑 → 复活；
4. 叶子有空位 → `Insert(index)`；若插在 0 号位且父存在，修复父中该孩子的分隔键；
5. 叶子满 → `CollectLeafState` 快照 → 插入新记录 → 中点分裂（墓碑用 `PartitionTombstones` 分配）→ 重建左右页、设置 `next_page_id_`；
6. `InsertIntoParent(path, left, right 的首键, right)`：
   - 父是根 → `NewPage` 建新内部根，`PopulateNewRoot`，写 header 更新 root（**树高 +1**）；
   - 父未满 → 插 `{separator, right}`，重建父页；
   - 父满 → 取中点 key 上提，左半留父、右半进新页，递归向上。

- 当前实现**没有 `parent_page_id_` 字段**，父链完全靠下降时记录的 `path`；分裂后不需要改子页的父指针，但递归时要正确截取 `parent_path`。

**追问**：

- 为什么向父插入的 separator 是"右页的第一个 key"？→ B+Tree 惯例：右子树的键都 ≥ separator。
- 为什么"先收集再重建"而不是原地搬？→ 分裂要同时处理墓碑、半满规则、父键，快照后重建最不容易漏。

**危险答案**：

- "根分裂只需要改 header 的 root"——还要创建新根、把旧根变成孩子，树高变了。
- "分裂要更新所有 child 的 parent_page_id"——当前实现没有这个字段。

**代码锚点**：`src/storage/index/b_plus_tree.cpp`（`Insert/InsertIntoParent/CollectLeafState/RebuildLeafPage`）。

#### Q13. 删除下溢时什么时候借、什么时候合并？为什么先借后合？根怎么收缩？

**标准回答**：

- `Remove` 先 `MarkTombstone`；只有返回值 true（墓碑满、发生了物理删除）才可能触发下溢再平衡；叶子删空且是根 → header root = INVALID（整树清空）。
- 叶子低于最小容量 → `RebalanceAfterLeafDelete`：
  1. 父只有这一个孩子 → 清空父，删叶子页，交给 `RebalanceInternal` 上溯；
  2. 左兄弟 > min → 借最后一条（同步移除其墓碑、更新父分隔键）；
  3. 右兄弟 > min → 借第一条；
  4. 都借不到 → 合并到左/右兄弟，父 `RemoveAt(child)`，删除被合并页；
  5. 删页后递归 `RebalanceInternal`。
- 先借后合：借位只改两条记录 + 一个父键，代价小；合并要搬整页记录、删页、改父，代价大且可能继续向上传播。
- 根收缩：`RebalanceInternal` 发现根只剩一个孩子 → 把孩子提为新根、`DeletePage` 旧根，树高 -1。

**追问**：

- 借位时为什么要更新父分隔键？→ 被借走的记录改变了对应子树的键边界，父里旧 separator 会失效。
- `retry` 分支是干什么的？→ 墓碑满导致的物理删除可能改变页内容，需要再平衡一次。

**危险答案**：

- "size < max_size/2 就一定合并"——要先尝试借位。
- "根节点永远不会被删除"——根收缩时会删旧根页。

**代码锚点**：`src/storage/index/b_plus_tree.cpp`（`Remove/RebalanceAfterLeafDelete/RebalanceInternal`）。

#### Q14. 为什么要设计墓碑惰性删除？`MarkTombstone` 的返回值、下标簿记怎么处理？

**标准回答**：

- 设计动机：B+Tree 删除如果每次物理删，数组搬移/合并/分裂成本高；墓碑把"删除"变成"标记 + 读时过滤"，把物理清理推迟（甚至批量做）。
- `MarkTombstone(index)`：墓碑队列没满 → 只记槽位下标，返回 false；队列满 → 物理删掉最老的墓碑记录，返回 true。
- 代价是下标簿记：插入右移要把 `>= index` 的墓碑下标 +1；物理删除要删对应墓碑、其余 `> index` 的 -1；复活要清墓碑；分裂/合并要按记录带墓碑状态。
- 漏一处就会出现"活槽位被当墓碑"，最严重会导致重复主键都能提交。

**追问**：

- 墓碑队列为什么存"下标"而不是 key？→ 复活/物理删除都要按物理位置快速操作；代价是数组搬移必须同步维护。
- `NumTombs` 模板参数的意义？→ 编译期选择删除策略（0=立即物理删，>0=惰性删除）。

**危险答案**：

- "墓碑就是删除，读的时候自然看不到，不用管别的"——下标簿记才是难点。
- "墓碑只在叶子里，分裂时不用管"——分裂必须把墓碑分到对应的一半。

**代码锚点**：`src/storage/page/b_plus_tree_leaf_page.cpp`、`src/include/storage/page/b_plus_tree_leaf_page.h`。

#### Q15. 当前 B+Tree 的并发控制粒度是什么？如果让你改成 latch crabbing，怎么做？

**标准回答**：

- 当前是**树级读写锁**：`Insert/Remove` 用 `std::unique_lock(tree_latch_)`，`GetValue/Begin` 用 `std::shared_lock(tree_latch_)`。读-读可并发，写与任何操作互斥。
- 页级并发由 PageGuard 保证：每次修改持对应页写 Guard；但因为树锁已串行化写者，页锁主要用于防 BPM 换页/并发的读。
- `b_plus_tree.h` 里的 `Context`（`header_page_`/`write_set_`/`read_set_`）是 latch crabbing 脚手架，但主路径没用。
- 改造思路：`Context` 持有从根到叶的写 Guard 链；下降时先拿子页写锁，判断"子页是否安全"（不会分裂/合并），安全则释放祖先锁；读路径用乐观读锁 + 失败重试。叶子操作用写锁，根/header 用短临界区保护。

**追问**：

- 为什么现在不这么做？→ 正确性容易错（死锁/丢锁/页复用竞态），课程优先保证正确性；粗锁在测试规模下足够。
- 怎么验证并发正确性？→ 跑 `b_plus_tree_concurrent_test`，并做压力下的重复键/丢键检查。

**危险答案**：

- "实现的是 latch crabbing"——当前不是。
- "有 tree_latch 就不需要 PageGuard"——页内容仍需页锁，且 BPM 换页需要 pin。

**代码锚点**：`src/storage/index/b_plus_tree.cpp`、`src/include/storage/index/b_plus_tree.h`（`Context`）。

#### Q16. 索引扫描怎么和 B+Tree、BPM、MVCC 配合？历史索引项是什么问题？

**标准回答**：

- `IndexScanExecutor::Init` 调 `index_->ScanKey(key, &rids, txn)`，B+Tree 内部走 `GetValue`：读 header → `FindLeafPage` → 读叶子 → `KeyIndex` → 收集 RID。
- 拿到 RID 后还要回表：`GetTupleAndUndoLink` → `CollectUndoLogs/ReconstructTuple` 得到可见版本。
- 历史索引项：更新会改索引键，但旧索引项可能还指向同一个 RID；如果直接输出，同一个 RID 会被重复返回/返回错误的键。所以全索引扫描后用 `KeyFromTuple` 重新算可见 tuple 的索引键，和索引项键比较，不一致就跳过。
- 删除的 tuple 通过 `is_deleted_`/可见性过滤，不需要物理删索引项。

**追问**：

- 为什么插入时要"复用已删除 RID"？→ 避免同一逻辑键积累多条历史索引项，也让唯一性判断简单。
- 点查和全索引扫描的路径有什么不同？→ 点查 `ScanKey` 拿候选 RID（可能多个），全扫描要遍历 Begin/End 迭代器并自己过滤历史项。

**危险答案**：

- "索引扫描可以直接相信索引键"——键可能已过期。
- "删除会删除索引项"——当前实现不物理删。

**代码锚点**：`src/execution/index_scan_executor.cpp`、`src/storage/index/b_plus_tree_index.cpp`、`src/storage/index/index_iterator.cpp`。

### 5.4 P3 / 执行器与优化器（6 题）

#### Q17. 火山模型的接口协议是什么？批次续传是怎么做的？

**标准回答**：

- `Init()` 只调一次；`Next(tuple_batch, rid_batch, batch_size)` 返回 bool：true=本批有数据，false=耗尽。
- `ExecutionEngine::Execute` 递归建执行器树，`Init` 后循环 `Next` 直到 false，结果追加到 `result_set`。
- 批次续传：父执行器一次可能只消费子批次的一部分，需要用偏移记住"下次从哪继续"。例如 `FilterExecutor` 的 `child_offset_`、`LimitExecutor` 的 `remaining_`、`ProjectionExecutor` 的 `child_offset_`。
- 批大小 `BUSTUB_BATCH_SIZE = 20`。

**追问**：

- `Next` 返回 true 但批次为空合法吗？→ 合法（表示"还没完，但这次没产出"），父执行器不能把它当结束。
- 执行器抛异常怎么处理？→ `ExecutionEngine` 捕获 `ExecutionException`，清空结果并返回 false；事务由上层 Abort。

**危险答案**：

- "Next 一次返回一行"——接口是批量的。
- "每次 Next 都重新 Init 子执行器"——Init 只调一次（NLJ 的检查项就是防这个）。

**代码锚点**：`src/include/execution/executors/abstract_executor.h`、`src/include/execution/execution_engine.h`、`src/execution/{filter,limit,projection}_executor.cpp`。

#### Q18. `SELECT * FROM t WHERE a=1` 的计划树和执行器树长什么样？Filter 最后在哪执行？

**标准回答**：

- 未优化计划：`Projection(Filter(SeqScan(t)))`；表达式是 `ComparisonExpression(ColumnValueExpression(a), Constant(1))`。
- 优化器会把 Filter 下推进 `SeqScanPlanNode::filter_predicate_`（`MergeFilterScan`）；如果 `a` 上有索引，还会把 SeqScan 改写成 `IndexScanPlanNode`（`SeqScanAsIndexScan`），但**原谓词仍保留为 residual filter**。
- 执行器树由 `ExecutorFactory` 按计划节点递归创建：`ProjectionExecutor → FilterExecutor/ScanExecutor`。
- 数据流：SeqScan 读表 → MVCC 可见性 → filter（如果下推就在扫描里做）→ projection → 结果集。

**追问**：

- 为什么 IndexScan 还要 residual filter？→ 索引只能缩小候选范围，复杂谓词/非索引列仍需逐行判断。
- `EXPLAIN` 看哪份计划？→ shell 的 `EXPLAIN` 会打印优化前后两份（以实际实现为准）。

**危险答案**：

- "优化器执行查询"——它只重写计划。
- "下推 Filter 之后就没有 Filter 执行器了"——是否保留取决于规则和计划形状，不能一概而论。

**代码锚点**：`src/optimizer/merge_filter_scan.cpp`、`src/optimizer/seqscan_as_indexscan.cpp`、`src/execution/executor_factory.cpp`。

#### Q19. INSERT 执行器为什么可能复用"已删除的 RID"？主键冲突怎么处理？

**标准回答**：

- BusTub 的索引项不会因为删除而物理移除，删除只是 `TupleMeta.is_deleted_=true`。如果每次都分配新 RID，同一逻辑键会积累多条历史索引项，扫描/唯一性判断都变复杂。
- `InsertExecutor` 先用待插 tuple 生成索引键，`ScanKey` 找候选 RID；对每个候选回表确认：
  - 主键索引：本事务未提交写入且未删除 → 主键冲突 → `taint`；
  - 本事务写入且已删除 → 可复用；
  - `meta.ts_ > txn.read_ts_` → 与未提交更新冲突 → `taint`；
  - 已提交删除 → 可复用该 RID。
- 复用 RID 时走 `UpdateTupleAndUndoLink` + undo log；新 RID 时走 `TableHeap::InsertTuple` + 所有索引 `InsertEntry`。
- 冲突统一 `taint`：`SetTainted()` + 抛 `ExecutionException`，事务只能 Abort。

**追问**：

- 没有主键索引时呢？→ 对普通索引也尝试复用已提交删除的 RID，避免重复索引项。
- 为什么复用 RID 后还要对"所有非主键索引"插新键？→ 主键索引项已指向该 RID，其他索引需要按新值建项。

**危险答案**：

- "插入永远分配新 RID"——会积累历史索引项。
- "主键冲突返回 false 就可以"——执行器必须让事务进入不可提交状态（taint）。

**代码锚点**：`src/execution/insert_executor.cpp`、`src/storage/table/table_heap.cpp`、`src/storage/index/b_plus_tree_index.cpp`。

#### Q20. UPDATE 执行器为什么先把 child 结果全部缓冲？为什么先删旧索引键再插新键？

**标准回答**：

- 缓冲 child 结果是为了避免"边扫描边修改"导致扫描集合变化（Halloween 问题）——更新可能改变行的位置/索引，流式处理会漏行或重复。
- 索引维护顺序：先把**所有键发生变化的旧索引项**删掉（`DeleteEntry(old_key, rid)`），再插入新键。这样批量更新 `1,2,3 → 2,3,4` 时，中途不会因为"2 已存在"而唯一键冲突。
- 元组更新用 `UpdateTupleAndUndoLink` 原子完成 tuple + undo link；索引操作在 tuple 之后（或按实现顺序）完成，失败要 taint。

**追问**：

- 更新主键时怎么处理？→ 按"删旧键 + 插新键"处理，类似两条索引操作。
- 同一事务多次更新同一行？→ 复用已有 undo log（`GenerateUpdatedUndoLog`），保证 Abort 能回到事务开始前。

**危险答案**：

- "UPDATE 不需要 undo log，直接覆盖"——Abort 和旧快照都需要。
- "先插新键再删旧键也行"——批量唯一键移动时会冲突。

**代码锚点**：`src/execution/update_executor.cpp`、`src/execution/execution_common.cpp`。

#### Q21. `SeqScan → IndexScan` 和 `NLJ → HashJoin` 两条优化规则的触发条件是什么？为什么都要保留 residual filter？

**标准回答**：

- SeqScan→IndexScan：谓词里有"索引列 = 常量"（支持左右交换）；AND 只要有一个可用等值条件即可，OR 要求每个分支都是同一索引列等值；catalog 中存在匹配索引。索引只是缩小候选 RID，不能表达复杂谓词，所以原谓词保留为 residual filter。
- NLJ→HashJoin：NLJ 谓词里能抽出"左列 = 右列"的跨表等值条件；含 OR 不转换；没有等值键不转换。单侧谓词可以下推；剩下的残差谓词重写到拼接 schema 后用 Filter 包在 HashJoin 上。
- 两条规则都遵守"输入计划只读、输出新计划"的不可变约定。

**追问**：

- 怎么决定 HashJoin 的 build 侧？→ 有统计时比较两侧基数（本项目加料），否则默认右孩子 build。
- 为什么 OR 不能直接转 HashJoin？→ OR 不满足"每个分支都是同一等值键"的条件，拆 key 会改变语义。

**危险答案**：

- "有索引就一定会走 IndexScan"——还要看谓词形状、索引列匹配、优化器规则是否触发。
- "转成 HashJoin 后原谓词可以丢掉"——残差谓词必须保留。

**代码锚点**：`src/optimizer/seqscan_as_indexscan.cpp`、`src/optimizer/nlj_as_hash_join.cpp`、`src/optimizer/optimizer_custom_rules.cpp`。

#### Q22. 哪些算子会物化全部输入？外部排序真的会落盘吗？

**标准回答**：

- pipeline breaker：Aggregation、HashJoin（build 侧）、NestedLoopJoin（`DrainExecutor` 全物化）、NestedIndexJoin、ExternalMergeSort、Window、TopN（桩）。
- 流式：SeqScan/IndexScan、Filter、Projection、Limit、Values。
- `ExternalMergeSortExecutor` 当前只是"读全量 + `GenerateSortKey` + `std::stable_sort`"，**没有真正生成磁盘 run，也没有多路归并**；`IntermediateResultPage` 等组件存在但主路径没用上。
- 所以面试时讲"接口设计是外部排序、当前实现是内存排序；如果内存不够，需要改成 run 生成 + k 路归并 + 溢写临时页"。

**追问**：

- 为什么 Join/Sort 要做 pipeline breaker？→ 哈希表/排序必须看到全部输入才能产出，除非做流式/增量算法。
- 哈希连接内存不够怎么办？→ 分区溢写（Grace Hash Join）或选 build 侧更小的一边。

**危险答案**：

- "ExternalMergeSort 会写临时文件做多趟归并"——当前没有。
- "所有执行器都是流式的"——大部分 Join/Sort/Aggregation 是全物化。

**代码锚点**：`src/execution/external_merge_sort_executor.cpp`、`src/execution/hash_join_executor.cpp`、`src/execution/nested_loop_join_executor.cpp`、`src/include/storage/page/intermediate_result_page.h`。

### 5.5 P4 / MVCC 与事务（8 题）

#### Q23. `read_ts_`、`commit_ts_`、`TransactionTempTs` 分别是什么？为什么 temp ts 直接用 txn_id？

**标准回答**：

- `read_ts_`：Begin 时取 `last_commit_ts_`，是事务的快照读时间；
- `commit_ts_`：Commit 时 `last_commit_ts_ + 1`，提交后可见的版本时间，单调递增且唯一；
- `TransactionTempTs`：就是 `txn_id_`（从 `TXN_START_ID = 1LL << 62` 开始），标记"本事务未提交的写"。
- 用 txn_id 当 temp ts：它天然唯一、且远大于任何 commit ts，所以未提交版本在可见性判断里表现为"未来版本"，其他事务不会误读；本事务通过 `meta.ts_ == temp ts` 认出自己的写。

**追问**：

- 为什么读操作能看见自己的未提交写？→ `CollectUndoLogs` 先判 `base_meta.ts_ == temp ts`，直接返回空 undo 链（用 base tuple）。
- `read_ts_` 可能是 0 吗？→ 可以（空库第一次事务），`last_commit_ts_` 初始为 0。

**危险答案**：

- "read_ts 是物理时间/墙钟"——它是逻辑时间戳。
- "temp ts 用负数或特殊常量"——当前实现就是 txn_id。

**代码锚点**：`src/include/concurrency/transaction.h`、`src/concurrency/transaction_manager.cpp`、`src/include/common/config.h`（`TXN_START_ID`）。

#### Q24. 版本链是怎么串起来的？`UndoLog` 为什么只存 `modified_fields_` 标记的旧值？

**标准回答**：

- 表堆里每个 tuple 只有 `TupleMeta.ts_`；真正的版本链头在 `version_info_`：`page_id → PageVersionInfo{mutex, slot → UndoLink}`，`UndoLink{prev_txn_, prev_log_idx_}` 指向某事务 undo 缓冲区里的一条日志。
- `UndoLog{is_deleted_, modified_fields_, tuple_, ts_, prev_version_}`：`modified_fields_` 标出这次写改了哪些列，`tuple_` 里只存这些列的旧值（用部分 schema 构造），`prev_version_` 指向更早版本。
- 只存变化列是为了省空间；一个事务对同一 RID 至多一条 undo log，第二次修改用 `GenerateUpdatedUndoLog` 合并，保证 Abort 恢复到事务开始前。

**追问**：

- 为什么版本链头不放在 tuple 里？→ tuple 是表堆页格式的一部分，放指针会让页格式和事务管理器耦合；放 `version_info_` 还能按页分桶降低锁竞争。
- `PageVersionInfo` 的锁保护什么？→ 该页所有槽位的 `prev_link_` 映射。

**危险答案**：

- "undo log 存在 tuple 前面"——不在表堆页里。
- "每次修改都存整行旧值"——只存修改列（删除除外，需要全列恢复）。

**代码锚点**：`src/include/concurrency/transaction.h`、`src/include/concurrency/transaction_manager.h`、`src/include/execution/execution_common.h`。

#### Q25. 描述一下读操作的可见性判断与版本重建流程。undo 链断了会怎样？

**标准回答**：

- 先 `GetTupleAndUndoLink` 原子读 `(meta, tuple, link)`；
- `CollectUndoLogs`：
  - `meta.ts_ == temp ts` → 自己的写，返回空链；
  - `meta.ts_ <= read_ts` → 已可见：`is_deleted_` 则不可见，否则用 base tuple；
  - 否则沿 undo 链走，收集日志直到 `log.ts_ <= read_ts`；链断/取不到日志 → 返回 `nullopt`（该版本不可见）。
- `ReconstructTuple`：复制 base 列，按日志从新到旧覆盖 `modified_fields_` 指定的列，最终 `is_deleted_` 为真则返回 `nullopt`，否则返回带 RID 的重建 tuple。
- 链断的处理：视为不可见（跳过该行），而不是崩溃；GC 会故意留下悬空链接。

**追问**：

- 为什么"链断"是合法的？→ GC 只保证水印以上的版本可达，水印以下的旧链接可能被回收，读取方不会合法地追踪到那里。
- 重建后的 RID 还是原来的吗？→ 是，保留 base tuple 的 RID。

**危险答案**：

- "读操作直接返回表堆里的最新 tuple"——必须按 read_ts 重建。
- "链断说明数据损坏，应该 abort"——课程实现按不可见处理。

**代码锚点**：`src/execution/execution_common.cpp`（`CollectUndoLogs/ReconstructTuple/MakePartialSchema`）、`src/execution/seq_scan_executor.cpp`。

#### Q26. 写写冲突怎么检测？`taint` 是什么语义？

**标准回答**：

- 写执行器先 `GetTupleAndUndoLink` 读基版本：
  - 基版本 `ts_` 是其他事务的 temp ts 且 `> 本事务 read_ts` → 别人未提交的写，冲突；
  - 基版本是本事务 temp ts → 自己写过，合并 undo log；
  - 基版本已删除且不是自己写的 → 更新/删除跳过，插入可能复用。
- 冲突处理是 `taint`：`Transaction::SetTainted()` 把状态置 TAINTED，再抛 `ExecutionException`；上层捕获后 Abort。TAINTED 表示事务只能回滚，不能提交。
- 这是 **first-updater-wins**（先写者赢），不阻塞等待；并发写同一行的后来者失败。

**追问**：

- 为什么不用锁避免冲突？→ 课程主路径是 MVCC/OCC，冲突检测比阻塞锁简单；LockManager 虽然实现了但没全面启用。
- 写偏斜（write skew）能检测吗？→ 快照隔离下不能；Serializable 的 `VerifyTxn` 通过扫描谓词补这部分。

**危险答案**：

- "MVCC 能防止所有冲突"——快照隔离仍允许写偏斜。
- "taint 只是打个日志"——它改变事务状态，后续 Commit 会失败。

**代码锚点**：`src/execution/{insert,update,delete}_executor.cpp`、`src/concurrency/transaction_manager_impl.cpp`、`src/include/concurrency/transaction.h`。

#### Q27. Commit 具体做了什么？为什么只改 `TupleMeta`？WAL COMMIT 的顺序为什么重要？

**标准回答**：

- 拿 `commit_mutex_` 串行化提交；检查 RUNNING；`commit_ts = last_commit_ts_ + 1`；
- Serializable 先 `VerifyTxn`，失败转 Abort 返回 false；
- 对 write set 的每个 RID：`UpdateTupleMeta(TupleMeta{commit_ts, is_deleted_})`——**只改 meta，不动 tuple 数据**，因为数据在写的时候已经落在页里，提交只是把"临时时间戳"换成"提交时间戳"；
- `txn->commit_ts_ = commit_ts`、`last_commit_ts_ = commit_ts`、`state_ = COMMITTED`；
- 水印：先 `UpdateCommitTs(commit_ts)`，再 `RemoveTxn(read_ts)`；
- 若 `enable_logging`：追加 COMMIT 日志并 `WaitForReplicated`（多数派持久化后才算提交成功）。

**追问**：

- 为什么先 UpdateCommitTs 再 RemoveTxn？→ 否则水印可能停在旧提交时间，GC 少回收或可见性边界错。
- 提交会刷脏页吗？→ 不会；页由 BufferPool 的驱逐/Flush/Checkpoint 决定何时落盘。

**危险答案**：

- "Commit 把 tuple 数据重新写一遍"——只改 meta。
- "Commit 必须等数据页落盘"——WAL 语义下不需要（当前 SQL 路径甚至没写数据日志，见 §2.6.5 的边界）。

**代码锚点**：`src/concurrency/transaction_manager.cpp`（`Commit`）、`src/storage/table/table_heap.cpp`（`UpdateTupleMeta`）。

#### Q28. Abort 怎么回滚？为什么插入的行不物理删？为什么保留 undo 链？

**标准回答**：

- 对 write set 每个 RID：
  - 当前 meta 不是自己的 temp ts → 跳过（已被别人覆盖，不能乱回滚）；
  - undo link 属于自己 → 取自己的 undo log，`ReconstructTuple` 恢复写前版本，`restored_meta = {undo_log.ts_, 有没有 tuple}`，写回；
  - 否则（本事务插入的新行，没有前像）→ `UpdateTupleMeta({0, true})`，保留物理槽位。
- 插入行不物理删：RID 已被索引引用，物理删会让索引项悬空；`ts=0` 低于一切有效 commit ts（从 1 开始），对所有人不可见。
- 保留 undo 链：简单 Abort 策略不需要"原子地同时改表堆和版本链"，旧快照仍能沿链重建历史；之后由 GC 按水印回收。

**追问**：

- 如果别人已经覆盖了我的版本怎么办？→ `meta.ts_ != 自己 temp ts` 就跳过，说明那次写已经不属于我。
- Abort 会删 undo log 吗？→ 不会，交给 GC。

**危险答案**：

- "Abort 物理删除插入的行"——索引会悬空。
- "Abort 必须立刻清空所有 undo log"——会让旧快照读不到历史。

**代码锚点**：`src/concurrency/transaction_manager.cpp`（`Abort`）。

#### Q29. Watermark 为什么能保证 GC 安全？GC 怎么判断哪些事务还能删？

**标准回答**：

- Watermark = 所有活跃事务 `read_ts` 的最小值；没有活跃事务时等于最新 commit ts。任何活跃事务的读快照都 ≥ 水印。
- 一个 undo log 只有在"某个活跃事务可能读到它"时才需要保留：`ts > watermark` 的日志一定在可达链上（比所有活跃读都新）；`ts <= watermark` 的第一个日志是快照可见版本；更旧的不可能被需要。
- GC：全表扫描所有 tuple，对 `base_meta.ts_ > watermark` 的沿 undo 链收集可达 txn；链上 `ts <= watermark` 或链断就停；最后在 `txn_map_` 删除"非 RUNNING/TAINTED 且不在 reachable 集合"的事务。
- GC 是 stop-the-world（调用方保证没有事务在访问表堆）。

**追问**：

- 为什么链断是合法的？→ 之前 GC 可能回收了水印以下的旧链接，扫描不会合法地追踪到那里。
- 水印会倒退吗？→ 不会。`RemoveTxn` 只会把水印向前推；`AddTxn` 要求 `read_ts >= commit_ts_`，正常不会把水印拉低（代码里的 `read_ts < watermark_` 分支是防御性的）。

**危险答案**：

- "水印永远等于最后提交时间"——有活跃事务时是最小 read_ts。
- "GC 删除所有已提交事务"——只要它的 undo log 还可能被读到就必须留。

**代码锚点**：`src/concurrency/watermark.cpp`、`src/concurrency/transaction_manager.cpp`（`GarbageCollection`）。

#### Q30. Serializable 的 OCC 验证怎么判断冲突？BusTub 到底用 2PL 还是 MVCC？

**标准回答**：

- `VerifyTxn`（仅 SERIALIZABLE，Commit 前）：
  - 写集为空 → true；
  - 收集"已提交且 `commit_ts > 本事务 read_ts`"的冲突事务；
  - 对冲突事务写集中的每个 RID，沿 undo 链找它的日志，重建"写前/写后"两个版本；
  - 对本事务注册的扫描谓词分别求值 before/after，任一命中 → 冲突 → 验证失败。
- 同时检查前后版本：插入/删除/更新都可能改变谓词结果，"原来匹配、后来被删"也是冲突。
- 并发控制全貌：主路径是 **MVCC 快照隔离 + 写冲突检测**；SERIALIZABLE 用 **OCC 后向验证**补读依赖；`LockManager`（2PL）虽然实现了表/行锁和死锁检测，但 SQL 主路径只在插入行锁，不能说是 2PL 数据库。

**追问**：

- 什么是写偏斜？给个例子。→ 两个事务各读对方写的条件再各写一行，快照隔离允许，Serializable 验证会拦（如果谓词注册正确）。
- 当前实现的局限？→ 扫描谓词只在 SeqScan 注册，IndexScan 路径可能漏；只读事务不验证（课程约定）。

**危险答案**：

- "BusTub 用 2PL"——主路径是 MVCC/OCC。
- "Serializable 就是给行加锁"——当前是在提交时做验证。

**代码锚点**：`src/concurrency/transaction_manager.cpp`（`VerifyTxn`）、`src/execution/seq_scan_executor.cpp`（`AppendScanPredicate`）、`src/concurrency/lock_manager.cpp`。

### 5.6 WAL / 恢复 / 系统边界（2 题）

#### Q31. WAL 记录格式是什么？LogManager 的线程模型？`AttachReplicatedWal` 之后语义有什么变化？

**标准回答**：

- 记录头 24 字节：`size | LSN | txn_id | prev_lsn | type`；按类型追加负载（INSERT/DELETE/UPDATE/NEWPAGE/事务控制）；`prev_lsn` 串起同一事务的日志链。
- `LogManager`：`AppendLogRecord` 在 `latch_` 下分配 LSN、序列化到 `log_buffer_`，缓冲满唤醒刷盘线程；刷盘线程双缓冲交换、`DiskManager::WriteLog`、推进 `persistent_lsn_`；`ForceFlush` 用于 checkpoint。
- `AttachReplicatedWal` 后：`AppendLogRecord` 把序列化 payload 交给 `ReplicatedWal::Append`，多数派确认才返回 LSN（失败返回 `INVALID_LSN`）；`TransactionManager::Commit` 用 `WaitForReplicated(commit_lsn)` 把"提交成功"绑定到"多数派持久化"。
- 恢复：`LogRecovery` 读日志 → Redo 重放全部历史（repeating history）→ Undo 回滚崩溃时仍活跃的事务（按 LSN 降序，不依赖 `prev_lsn` 链）。

**追问**：

- `persistent_lsn_` 什么时候推进？→ 刷盘线程真正 WriteLog 完成后。
- 目前 SQL 路径的 WAL 覆盖到哪？→ 只有 BEGIN/COMMIT/ABORT；数据页日志执行器不写（见 §2.6.5）。

**危险答案**：

- "WAL 记录写入了数据页内容"——WAL 记录的是逻辑操作/前像后像，不是页镜像。
- "SQL 写路径有完整 WAL"——当前没有。

**代码锚点**：`src/include/recovery/log_record.h`、`src/recovery/log_manager.cpp`、`src/recovery/log_recovery.cpp`、`src/concurrency/transaction_manager.cpp`。

#### Q32. BusTub 单机内核和复制层的边界在哪？为什么说 SQL 复制不是"SQL 透明复制"？

**标准回答**：

- 三层边界：
  1. `LogManager::AttachReplicatedWal` 是 **WAL 搬运接缝**：默认内存副本，也可 TCP 到 `replicationd`；follower 只存 WAL，不 apply BusTub；
  2. 网络复制 `replicationd` 是独立进程，有自己的 Raft、分段 WAL、快照、KV/LogPrefix 状态机，**不经过 BusTub SQL 引擎**；
  3. `bustub-replica` 是**命令级 SQL 复制 MVP**：Raft 提交 SQL 命令，leader 提交后执行，follower 按序重放，配物理快照/去重/fence。
- 不是透明复制的原因：索引没有完整 WAL（follower replay WAL 会索引不一致）；命令级依赖 SQL 执行确定性；事务只在同一会话；快照是物理快照（catalog + DB 文件 + 索引重建）；客户端走 SQL RPC，不是通用 SQL 代理。
- 正确说法：复制层接在 WAL/命令状态机这一层；SQL 复制目前是命令级 MVP，不是 SQL 透明复制。

**追问**：

- 如果继续做 WAL 记录级复制要补什么？→ 数据页日志 + 索引页日志 + 确定性 + 日志格式兼容。
- fence 是什么？→ leader 提交后执行失败时，写 `kFence` 日志让所有副本停止服务，避免静默分歧；靠人工/脚本重建。

**危险答案**：

- "SQL 查询自动复制到 3 个节点"——不是。
- "replicationd 调用 BusTub SQL executor"——不调用。
- "AttachReplicatedWal 就是完整的 WAL 级复制"——它只搬运 WAL；follower 不 apply BusTub，缺 index/catalog/事务状态。

**代码锚点**：`src/include/recovery/log_manager.h`、`src/include/replication/replicated_wal.h`、`tools/replicationd/replicationd.cpp`、`src/bustub_replica/sql_state_machine.cpp`、`tools/bustub-replica/main.cpp`；说明见 [`SQL复制MVP实现说明.md`](../SQL复制MVP实现说明.md)。

---

## 6. 14 天阅读/练习路线 + 自测清单

### 6.0 使用方式

- **时间**：每天 3–5 小时；上午读代码（1.5–2h），下午跑测试/画图/写笔记（1.5–3h）。
- **硬要求**：每天结束时必须留下一个"可给别人讲 3 分钟"的产出物（图/表/时序），否则第二天会忘。
- **顺序**：P1 → P2 → P3 → P4 是依赖顺序；P0 可以第一天顺带看完（内容少）。WAL 放在 P4 之后，因为它依赖事务和脏页概念。
- **工具**：VS Code + C++ 插件 + `BUSTUB_TRACE`（[`VS-Code调试操作手册.md`](../VS-Code调试操作手册.md)、[`调试指南-观察函数内部.md`](../调试指南-观察函数内部.md)）；构建/运行见 [`逐行运行项目脚本说明.md`](../逐行运行项目脚本说明.md)。

### 6.1 十四天排期

| 天 | 上午（读） | 下午（练/验收） | 当天产出物 |
|---|---|---|---|
| 1 | 跑通 shell；读 `config.h`、`page.h`、`tuple.h`、`catalog.h`、根 `CMakeLists.txt` 的 P0–P4 文件组 | 用 `EXPLAIN` 看 3 条 SQL（SELECT/INSERT/JOIN）的计划；打开 trace 看一次执行 | 一张"七层分层图"+ 术语表（Page/Frame/RID/Tuple/LSN/时间戳） |
| 2 | P0：`count_min_sketch.cpp` 全读；`hyperloglog.cpp` 选读 | 手算一个 2×3 CMS 的插入/查询；跑 `count_min_sketch_test`；写"六个 P0 技法 → 后续落点"表 | CMS 手算过程 + 传承表 |
| 3 | P1：`buffer_pool_manager.h`（FrameHeader）、`page_guard.h/.cpp`、`disk_scheduler.h/.cpp` | 跑 `page_guard_test`、`disk_scheduler_test`；画"Guard 构造→使用→Drop"时序 | 页锁/pin 生命周期图 |
| 4 | P1：`buffer_pool_manager.cpp` 的 `FetchPage/Checked*/Flush*`；`arc_replacer.cpp` | 跑 `buffer_pool_manager_test`、`arc_replacer_test`；画 `FetchPage` 命中/未命中流程图 | FetchPage 流程图（标出 3 把锁） |
| 5 | P2：`b_plus_tree_page/internal/leaf` 头文件 + `GetValue/FindLeafPage/Begin` | 跑 `b_plus_tree_insert_test` 的基础用例；手画 3 层树的一次查找 | 页布局手绘图（含 key[0] 占位） |
| 6 | P2：`BPlusTree::Insert/InsertIntoParent/分裂` + `index_iterator.cpp` | 跑 `insert_test` 全量 + `concurrent_test`；画根分裂前后的树 | 根分裂/父传播图 |
| 7 | P2：`Remove/RebalanceAfterLeafDelete/RebalanceInternal` + 墓碑 | 跑 `delete_test`、`tombstone_test`、`sequential_scale_test`；做"借 vs 合并"决策表 | 删除再平衡决策表 |
| 8 | P3：`binder.cpp`、`planner.cpp`、`execution_engine.h`、`executor_factory.cpp`、`seq_scan/filter/projection` | 跑 `execution` 基础测试；用 `EXPLAIN` 对照优化前后计划 | SELECT 全链路调用图 |
| 9 | P3：`insert/update/delete_executor.cpp` + 索引维护 + `execution_common.cpp` 的排序部分 | 跑 `txn_executor_test`；画一条 UPDATE 的 undo/索引时序 | INSERT/UPDATE 写路径时序图 |
| 10 | P3：聚合/连接/排序/窗口 + `optimizer_custom_rules.cpp` + 两条核心规则 | 跑 optimizer/join/aggregation 测试；列"pipeline breaker 清单" | 优化器规则触发表 + breaker 清单 |
| 11 | P4：`transaction.h`、`transaction_manager.h`、`execution_common.cpp` 的 MVCC 辅助 | 手画 T1 写 x、T2 读 x 的版本链；跑 `txn_timestamp_test` | 版本链 + 可见性手绘图 |
| 12 | P4：写执行器的冲突/undo、`Commit/Abort`、`Watermark/GC` | 跑 `txn_abort_serializable_test`、`watermark_test`；画 Abort 恢复图 | 事务时间轴 + Abort 图 |
| 13 | P4：`VerifyTxn` + `txn_scan/index` 测试；WAL/`LogManager`/`LogRecovery`/`Checkpoint` | 跑 `log_recovery_test`；看 `replication-demo` 的 `AttachReplicatedWal`；画三条链路（内核/harness/网络） | WAL 格式表 + 三条链路图 |
| 14 | 总复盘：32 题抽 10 题模拟面试；把 §3 的链路默画一遍 | 找出 §3.7 的四处断点并解释；写一页纸总结（每条链路 5 行以内） | 一页纸总结 + 录音自述 5 分钟 |

### 6.2 每日验收标准

- 能**不看文档**说出当天模块的 3 条不变量；
- 能指出当天模块在 `src/` 下的 2 个关键文件，并说出一个关键函数；
- 能说出当天模块的**一个失败路径**（不是 happy path）；
- 画的图里至少有 2 个具体的类型名/函数名，而不是"数据库层/存储层"这种空话。

### 6.3 七个练习（不改仓库也能做）

1. **CMS 手算**：2×3 矩阵、插入 5 个元素，手算 `Count` 为什么只会偏大。
2. **页生命周期推演**：给定"读页 → 修改 → 不 flush → 驱逐 → 再读"，写出 pin/dirty/page_table 的每一步变化。
3. **B+Tree 手画**：`max_size=4` 的叶子，依次插入 `1..10`，画出每次分裂；再删 `1..3`，画出借位/合并。
4. **MVCC 版本链**：T1 写 x=1 未提交、T2 read_ts=0 读 x、T1 提交、T3 读 x，分别写出 base tuple、undo 链、可见值。
5. **Abort 推演**：T1 插入一行、更新一行后 Abort，写出表堆 `TupleMeta` 与索引项的最终状态。
6. **GC 边界**：画 T1(read_ts=5)/T2(read_ts=8)/最后 commit=10，问 watermark 是多少、哪些 undo log 可回收。
7. **边界陈述**：用 60 秒说清"BusTub 内核 + WAL + 复制层"三层关系，并主动说出两个缺口。

### 6.4 自测清单（能全部打勾再上考场）

**P0**

- [ ] 能解释 CMS 估计为什么只偏大、`width/depth` 各控制什么；
- [ ] 能说出 CMS 的 `relaxed` 为什么安全、以及为什么不能外推到事务字段；
- [ ] 能各举一处"P0 技法 → 后续落点"的代码锚点；
- [ ] 能说清墓碑从 ORSet 到 B+Tree 的语义变化和最大坑。

**P1**

- [ ] 能画出 `FetchPage` 命中/未命中流程，标出 `bpm_latch_`/`rwlatch_`/pin/dirty；
- [ ] 能解释 PageGuard 为什么必须 move-only、`Drop()` 的顺序为什么关键；
- [ ] 能解释 ARC 四条列表 + ghost 的作用、`Evict` 与 `Remove` 的区别；
- [ ] 能解释 `FlushPage` 为什么要临时 pin；
- [ ] 能说出 `NewPage` 只发号、不装帧；
- [ ] 能说出"一页一帧""pin>0 不可驱逐""脏页先写回"三条不变量；
- [ ] 能指出 `GetDataMut` 置脏与 `GetData` 只读的区别；
- [ ] 能说出 DiskScheduler 的 `promise/Channel/nullopt` 停止机制。

**P2**

- [ ] 能画出内部页/叶子页布局，解释 `key[0]` 为什么无效；
- [ ] 能完整讲插入 + 分裂 + `InsertIntoParent` + 根分裂；
- [ ] 能完整讲删除 + 借位/合并 + 根收缩；
- [ ] 能解释 `MarkTombstone` 返回值与墓碑下标簿记；
- [ ] 能说出 `NumTombs` 的三种语义（0/正/负）；
- [ ] 能解释迭代器 `Normalize` 与跨页；
- [ ] 能诚实说明当前是树级锁、不是 latch crabbing；
- [ ] 能解释历史索引项与插入复用 RID 的关系。

**P3**

- [ ] 能画出 `SELECT * FROM t WHERE a=1` 的计划树/执行器树；
- [ ] 能解释火山模型 `Init/Next` 与批次续传；
- [ ] 能说清 `Filter` 下推、`SeqScan→IndexScan`、`NLJ→HashJoin` 的触发条件与 residual filter；
- [ ] 能讲 INSERT 的主键冲突与 RID 复用；
- [ ] 能讲 UPDATE 为什么先缓冲、为什么先删旧索引键；
- [ ] 能列出 pipeline breaker 算子；
- [ ] 能诚实说明 ExternalMergeSort 当前是内存排序；
- [ ] 能说出 Web/Join/Agg 至少一个实现细节（哈希表/双重循环/分组）。

**P4**

- [ ] 能区分 `read_ts`/`commit_ts`/`TransactionTempTs`；
- [ ] 能画出 undo 版本链结构（TupleMeta/UndoLink/UndoLog/PageVersionInfo）；
- [ ] 能描述 `CollectUndoLogs` 的四种分支；
- [ ] 能描述 `ReconstructTuple` 的覆盖顺序与 `nullopt` 含义；
- [ ] 能说清写写冲突检测与 `taint`；
- [ ] 能说清 Commit 只改 meta、以及水印更新顺序；
- [ ] 能说清 Abort 对"更新行/插入行"的两种处理；
- [ ] 能证明 Watermark 为什么保证 GC 安全；
- [ ] 能说出 Serializable OCC 的冲突条件与 before/after 检查；
- [ ] 能说清"MVCC + OCC 为主，LockManager 未全面启用"。

**WAL / 系统边界**

- [ ] 能说出 LogRecord 的 24 字节头与各类型负载；
- [ ] 能解释 LogManager 的双缓冲/刷盘线程/`persistent_lsn_`/`ForceFlush`；
- [ ] 能解释 `AttachReplicatedWal` 前后 `AppendLogRecord` 的语义差异；
- [ ] 能说出 SQL 路径 WAL 只覆盖 BEGIN/COMMIT/ABORT；
- [ ] 能画出三条复制链路（WAL 搬运接缝（内存/TCP） / 网络 replicationd / 命令级 SQL MVP）；
- [ ] 能主动说出"不是 SQL 透明复制"及三条原因。

### 6.5 面试前 10 分钟速览

1. 七个词：Page / Frame / RID / Tuple / PageGuard / LSN / UndoLog；
2. 三张图：`FetchPage`、B+Tree 分裂、版本链；
3. 三句话：MVCC 快照隔离 + OCC 验证；WAL 在默认 enable_logging=false 时基本只有事务控制；打开后数据页有 WAL，但索引/catalog 仍缺；SQL 复制是命令级 MVP；
4. 三个"不"：不是 2PL、不是 latch crabbing、不是 SQL 透明复制；
5. 一个诚实：数据页 WAL 与自动恢复未接主路径，这是当前边界，也是下一步方向。

---

## 7. 附录

### 7.1 代码锚点速查表

| 模块 | 文件 | 关键符号 |
|---|---|---|
| 配置/类型 | `src/include/common/config.h` | `BUSTUB_PAGE_SIZE`、`BUFFER_POOL_SIZE`、`BUSTUB_BATCH_SIZE`、`frame_id_t/page_id_t/txn_id_t/lsn_t`、`TXN_START_ID` |
| P0 | `src/primer/count_min_sketch.cpp` | `Insert/Count/Merge/TopK/HashFunction` |
| P0 传承 | `src/include/catalog/table_statistics.h`、`src/optimizer/optimizer.cpp` | `ColumnStatistics`、`TableStatistics`、`EstimatedCardinality` |
| P1 帧/池 | `src/include/buffer/buffer_pool_manager.h`、`src/buffer/buffer_pool_manager.cpp` | `FrameHeader`、`NewPage`、`FetchPage`、`CheckedReadPage/CheckedWritePage`、`FlushPage/FlushAllPages`、`DeletePage`、`GetPinCount` |
| P1 守卫 | `src/include/storage/page/page_guard.h`、`src/storage/page/page_guard.cpp` | `ReadPageGuard`、`WritePageGuard`、`Drop`、`Flush`、`As/AsMut`、`GetDataMut` |
| P1 替换 | `src/buffer/arc_replacer.cpp`、`src/include/buffer/arc_replacer.h` | `Evict`、`RecordAccess`、`SetEvictable`、`Remove`、`Size`、`FrameStatus` |
| P1 调度 | `src/storage/disk/disk_scheduler.cpp`、`src/include/storage/disk/disk_scheduler.h` | `Schedule`、`StartWorkerThread`、`CreatePromise`、`DeallocatePage` |
| P1 磁盘 | `src/storage/disk/disk_manager.cpp` | `ReadPage`、`WritePage`、`DeletePage`、`WriteLog`、`ReadLog`、`AllocatePage` |
| P2 页 | `src/include/storage/page/b_plus_tree_page.h`、`b_plus_tree_internal_page.h`、`b_plus_tree_leaf_page.h` | `BPlusTreePage`、`Lookup`、`InsertNodeAfter`、`PopulateNewRoot`、`KeyIndex`、`MarkTombstone`、`RemoveAt` |
| P2 树 | `src/storage/index/b_plus_tree.cpp`、`src/include/storage/index/b_plus_tree.h` | `GetValue`、`FindLeafPage`、`Insert`、`InsertIntoParent`、`Remove`、`RebalanceAfterLeafDelete`、`RebalanceInternal`、`tree_latch_` |
| P2 迭代器 | `src/storage/index/index_iterator.cpp`、`src/include/storage/index/index_iterator.h` | `operator++`、`Normalize`、`IsEnd` |
| P3 入口 | `src/common/bustub_instance.cpp`、`src/include/execution/execution_engine.h` | `ExecuteSql`、`ExecuteSqlTxn`、`ExecutionEngine::Execute` |
| P3 计划/优化 | `src/optimizer/optimizer.cpp`、`optimizer_custom_rules.cpp`、`seqscan_as_indexscan.cpp`、`nlj_as_hash_join.cpp` | `Optimize`、`OptimizeCustom`、`OptimizeSeqScanAsIndexScan`、`OptimizeNLJAsHashJoin` |
| P3 执行器接口 | `src/include/execution/executors/abstract_executor.h`、`executor_context.h` | `Init/Next/GetOutputSchema`、`ExecutorContext` |
| P3 读写执行器 | `src/execution/{seq_scan,index_scan,insert,update,delete}_executor.cpp` | `Next`、`find_reusable_rid`、`taint`、`same_key` |
| P3 表达式 | `src/include/execution/expressions/abstract_expression.h` 等 | `Evaluate`、`EvaluateJoin`、`ColumnValueExpression` |
| P4 事务结构 | `src/include/concurrency/transaction.h`、`transaction_manager.h` | `Transaction`、`UndoLink`、`UndoLog`、`PageVersionInfo`、`Watermark running_txns_` |
| P4 事务实现 | `src/concurrency/transaction_manager.cpp`、`transaction_manager_impl.cpp`、`watermark.cpp` | `Begin/Commit/Abort/VerifyTxn/GarbageCollection`、`UpdateTupleAndUndoLink`、`GetTupleAndUndoLink`、`AddTxn/RemoveTxn` |
| P4 MVCC 辅助 | `src/execution/execution_common.cpp` | `ReconstructTuple`、`CollectUndoLogs`、`GenerateNewUndoLog`、`GenerateUpdatedUndoLog` |
| P4 锁 | `src/concurrency/lock_manager.cpp`、`src/include/concurrency/lock_manager.h` | `LockTable/LockRow`、`UnlockRow`、`RunCycleDetection` |
| WAL | `src/include/recovery/log_record.h`、`src/recovery/log_manager.cpp` | `LogRecord`、`AppendLogRecord`、`RunFlushThread`、`ForceFlush`、`AttachReplicatedWal` |
| 恢复 | `src/recovery/log_recovery.cpp`、`src/recovery/checkpoint_manager.cpp` | `Redo/Undo/DeserializeLogRecord`、`BeginCheckpoint/EndCheckpoint` |
| 表堆/首页 | `src/storage/table/table_heap.cpp`、`src/storage/page/table_page.cpp` | `InsertTuple`、`UpdateTupleInPlace`、`UpdateTupleMeta`、`TablePage::InsertTuple/GetTuple` |
| Catalog | `src/catalog/catalog.cpp`、`src/include/catalog/catalog.h` | `CreateTable`、`GetTable`、`GetTableIndexes`、`TableInfo` |
| 复制 harness | `src/include/replication/replicated_wal.h` | `Append`、`CommittedLsn` |
| 网络复制 | `tools/replicationd/replicationd.cpp`、`src/replication/tcp_transport.cpp` | `ReplicaServer`、`TcpTransport`、`WalWriter`、`WalLog`、`SnapshotStore` |
| SQL 复制 MVP | `src/bustub_replica/sql_state_machine.cpp`、`src/include/bustub_replica/sql_command.h` | `SqlCommandStateMachine`、`ExecuteLeaderSql`、`Apply`、`Serialize/Restore`、`Fence` |

> 用符号定位而不是行号：
>
> ```powershell
> rg -n "BufferPoolManager::FetchPage" src/
> rg -n "BPlusTree<.*>::InsertIntoParent" src/
> rg -n "TransactionManager::VerifyTxn" src/
> rg -n "AppendLogRecord" src/
> ```

### 7.2 测试地图（优先读测试，再读实现）

| 模块 | 测试目录/文件 | 用途 |
|---|---|---|
| P0 | `test/primer/count_min_sketch_test.cpp` | CMS 行为与并发 |
| P1 | `test/buffer/buffer_pool_manager_test.cpp`、`arc_replacer_test.cpp`、`test/storage/page_guard_test.cpp`、`test/storage/disk_scheduler_test.cpp` | 页生命周期、替换、Guard、调度 |
| P2 | `test/storage/b_plus_tree_{insert,delete,concurrent,tombstone,sequential_scale}_test.cpp` | 分裂/合并/并发/墓碑/规模 |
| P3 | `test/execution/`、`test/optimizer/`、`test/planner/`、`test/binder/` | 执行器、规则、计划、绑定 |
| P4 | `test/txn/{txn_timestamp,txn_abort_serializable,txn_scan,txn_index,txn_executor}_test.cpp`、`test/concurrency/watermark_test.cpp` | 时间戳/回滚/可见性/索引/GC |
| WAL/恢复 | `test/recovery/log_recovery_test.cpp`、`log_replication_test.cpp` | Redo/Undo、harness 复制 |
| SQL 复制 | `test/replica/sql_command_test.cpp`、`sql_state_machine_test.cpp` | envelope、apply/去重/事务/fence/快照 |

### 7.3 文档地图（相对 `docs/`，均为仓库现有文件）

| 想做什么 | 打开 |
|---|---|
| 本文（整合稿） | `docs/整合/02_BusTub内核学习.md` |
| 逐函数查 P0–P4 | [`bustub-p0-p4-function-guide-zh.md`](../bustub-p0-p4-function-guide-zh.md) |
| 整仓阅读顺序（核心+复制层） | [`全项目代码阅读顺序-BusTub核心+复制层.md`](../全项目代码阅读顺序-BusTub核心+复制层.md) |
| 复制层九层阅读顺序 | [`代码阅读顺序-从零复盘.md`](../代码阅读顺序-从零复盘.md) |
| 按文件查调用 | [`代码文件导读-功能串联.md`](../代码文件导读-功能串联.md) |
| 项目文件分类/整理规则 | [`项目文件地图.md`](../项目文件地图.md) |
| 文档总索引 | [`README.md`](../README.md) |
| SQL 命令级复制 MVP | [`SQL复制MVP实现说明.md`](../SQL复制MVP实现说明.md) |
| 复制层 P0–P5 讲解稿 | [`talks/README.md`](../talks/README.md) |
| 复制层指标口径 | [`指标说明.md`](../指标说明.md) |
| Raft 操作时序 | [`时序图-Raft操作代码级.md`](../时序图-Raft操作代码级.md) |
| 融合架构/实施方案 | [`架构设计-BusTub与复制层融合方案.md`](../架构设计-BusTub与复制层融合方案.md)、[`实施方案-BusTub与复制层融合-Phase0-4.md`](../实施方案-BusTub与复制层融合-Phase0-4.md) |
| 面试问题（复制层视角） | [`interview/项目完成版-面试问题清单.md`](../interview/项目完成版-面试问题清单.md)、[`interview/深水区问题库-分布式系统与数据库内核.md`](../interview/深水区问题库-分布式系统与数据库内核.md)、[`interview/面试视角-复制层项目.md`](../interview/面试视角-复制层项目.md) |
| 调试 | [`调试指南-观察函数内部.md`](../调试指南-观察函数内部.md)、[`VS-Code调试操作手册.md`](../VS-Code调试操作手册.md) |
| 运行/构建 | [`逐行运行项目脚本说明.md`](../逐行运行项目脚本说明.md)、[`跨平台运行验证-Windows与Linux.md`](../跨平台运行验证-Windows与Linux.md) |

面试资料（不在 `docs/` 下，用行内代码引用）：

- `面试资料/05_BusTub实现与项目分析/项目分析报告/`（按模块的逐函数分析，注意部分结论早于当前改造）；
- `面试资料/05_BusTub实现与项目分析/实现与工程背景/BusTub_各Lab实现详解.md`（Lab 级长文）；
- `面试资料/05_BusTub实现与项目分析/BusTub_P0数据结构与后续设计的传承.md`（P0 → 后续设计的追溯）。

### 7.4 术语表

| 术语 | 含义 |
|---|---|
| Page | 磁盘/内存中的定长字节块（BusTub 为 8192 字节） |
| Frame | 缓冲池中承载一个 Page 的内存槽 + 元数据（`FrameHeader`） |
| PageGuard | RAII 句柄：持页锁 + pin，访问页内容的唯一正确入口 |
| RID | `{page_id, slot_num}`，行在表堆中的物理位置；索引项存的就是它 |
| Tuple / TupleMeta | 行数据 / 行的版本标签 `{ts_, is_deleted_}` |
| LSN | 日志序列号，单调递增，决定日志落盘顺序 |
| read_ts | 事务快照读时间 |
| commit_ts | 提交时间戳，决定版本对外可见的时间 |
| TransactionTempTs | 事务临时时间戳（= txn_id），标记未提交写 |
| UndoLog | 一条前像（旧值），支持回滚与旧快照读 |
| Watermark | 仍可能被读取的最小时间戳，GC 的安全边界 |
| Pipeline breaker | 必须物化全部输入才能产出的算子（Join/Sort/Agg） |
| residual filter | 索引扫描后仍需执行的原始谓词 |
| OCC | 乐观并发控制；BusTub 的 Serializable 用后向验证 |
| fence | 复制 MVP 中"执行失败→停止服务"的保守措施 |

### 7.5 本文的整合口径与来源

本文以**当前工作区源码**为准，综合了以下材料并做了交叉校验：

- `docs/bustub-p0-p4-function-guide-zh.md`（P0–P4 逐函数事实框架）；
- `docs/全项目代码阅读顺序-BusTub核心+复制层.md`（整仓地图、阅读顺序、边界声明）；
- `docs/代码阅读顺序-从零复盘.md`、`docs/代码文件导读-功能串联.md`（复制层 L0–L8 与文件关系，本文只取边界相关部分）；
- `docs/talks/01-P0-不丢数据.md`、`03-P2-分段WAL.md`、`04-P3-状态机快照.md`、`06-P5-验证体系.md`（复制层术语与能力口径）；
- `docs/SQL复制MVP实现说明.md`（命令级 SQL 复制的实现、验证与缺口）；
- `面试资料/05_BusTub实现与项目分析/项目分析报告/`（buffer/b+tree/storage/execution/concurrency/recovery 等模块的内部细节）；
- `面试资料/05_BusTub实现与项目分析/实现与工程背景/BusTub_各Lab实现详解.md`（Lab 级背景与易错点）；
- `面试资料/05_BusTub实现与项目分析/BusTub_P0数据结构与后续设计的传承.md`（P0 技法传承与墓碑/锁的具体锚点）。

**口径说明**：

1. 旧分析报告里"LogManager/LogRecovery/LockManager 是空壳""B+Tree 用 latch crabbing""ExternalMergeSort 真外排"等结论已被当前源码推翻，本文按源码校正（见 §0.4）。
2. 本文不把"课程提交范围"和"仓库现有实现"混为一谈：`CMakeLists.txt` 的 P0–P4 文件组是课程范围，`recovery` 与复制层是仓库增量。
3. 本文不把"WAL 搬运接缝（内存/TCP）"说成"网络复制"，也不把"命令级 SQL 复制 MVP"说成"SQL 透明复制"。
4. 文中数字（测试数量、覆盖率、性能）都刻意不写死：它们随构建/环境变化，引用时以最新 CI 输出为准。

---

*整合完成：以"模块地图 → 关键代码/不变量 → 端到端链路 → 复制层边界 → 32 题 → 14 天路线"为主线；代码锚点均可按符号名在 `src/` 下检索复核。*
