# 第 8 章「📖 代码解读」补写稿

- 目标文档：`C:\Users\Administrator\Desktop\bustub-master\BusTub_各Lab实现详解.md`（第 8 章，第 8.1–8.9 节）
- 共 26 条 entry。`@@LINE` 取自写入时刻的文件快照（6425 行，锚点行号）；**该文档在我写作期间被并发编辑，行号会漂移，合并时请以 `@@ANCHOR` 原文为准**。
- `@@LINE` = 该代码块结束 ``` 之后的第一个非空行所在行号（entry 就插在这一行之前）。`@@EXTRA` 只在 `@@ANCHOR` 原文在全文不唯一时给出。
- 跳过 3 个块：§8.1 的【照】TODO 引用块（课程原话，规则不算）、§8.2.2 版本链 ASCII 图、§8.9.1 头部布局 ASCII 图（图示块，规则不算）。`§8.8.4` 的 cmake 块**写了**（你点名的 5 个块之一），因为"未参与编译"这句判断的出处就在那里，且该判断已被仓库现状推翻。
- **合并状态**：写作期间该文档被并发合并（写作时 6425 行 → 复查时 7728 行）。复查结果：本文件 26 条 entry 已被合并进第 8 章，**每条恰好出现一次**（按"做什么"行签名比对），没有重复插入。因此 `@@LINE` 已过期，无需再按它合并。

## ⚠️ 复核发现（不属于 entry，供人工处理）

写 §8.9 的解读时顺手核了一遍日志写入侧，发现一处**会让恢复结果出错**的不一致，我没有改动任何源码，只在此记录：

- `src/storage/table/table_heap.cpp` 的 5 个写日志点里，**只有 INSERT（:109）和 NEWPAGE（:89）用 `txn->GetTransactionId()`**；删除路径（:150）和两条 UPDATE 路径（:223、:242）传的是 **`INVALID_TXN_ID`（-1）**。
- `LogRecovery::ApplyRedo`（`src/recovery/log_recovery.cpp`）对"除 BEGIN/COMMIT/ABORT 以外的记录"统一执行 `active_txn_[txn_id] = lsn`，于是日志里会出现一个永不消失的"活跃事务 -1"（没有任何记录会以 -1 去 COMMIT/ABORT，`active_txn_` 里那条 `-1` 永远不被 erase）。
- `LogRecovery::Undo` 用 `active_txn_.find(txn_id) != end()` 筛人，所以 **-1 的那些 UPDATE / MARKDELETE 记录会被无条件撤销——哪怕它们所属的事务已经提交**。表现就是"崩溃恢复之后，已提交的 UPDATE/DELETE 全部退化回旧值"。
- `test/recovery/log_recovery_test.cpp` 只覆盖 INSERT（已提交 2 行 + 未提交 1 行），所以这条路径没被测到。
- 可能的修法（择一）：写侧把 `INVALID_TXN_ID` 换成真实 `txn->GetTransactionId()`；或恢复侧在 Redo/Undo 里显式跳过 `INVALID_TXN_ID`；或让每个事务在崩溃前至少留下一条带真实 txn_id 的记录。

@@ENTRY
@@LINE 4731
@@ANCHOR ### 8.2.2 版本链长什么样
**📖 代码解读**

- **做什么**：定义版本链（version chain）的两个基本件——链上的指针 `UndoLink`、指针指向的内容 `UndoLog`。这段在"所有读路径与所有写路径"的地基位置。
- **逐行**：
  - `prev_txn_` / `prev_log_idx_` —— 上一版在哪个事务、在那个事务 `undo_logs_` 里的下标。用"事务号 + 下标"而不是裸指针，因为 undo log 会随事务被整块回收，指针会悬空。
  - `IsValid()` —— 判 `prev_txn_ != INVALID_TXN_ID`（-1）。链尾是"无效链接"，不是 nullptr。
  - `is_deleted_` —— 这条 undo log 描述的是不是一次删除；回滚删除靠它。
  - `modified_fields_` —— 按列打点（`vector<bool>`）。只有被改的列进 undo log，这就是增量 undo log（incremental undo log）：表堆里永远只存**当前**版本，历史全在链上。
  - `tuple_` / `ts_` —— 改之前的整行 + 那一版的时间戳；读旧快照时拿 `ts_` 比我的 `read_ts`。
  - `prev_version_` —— 再往前的 `UndoLink`，链就是这么串的（`当前元组 → UndoLog(ts=5) → UndoLog(ts=3) → 链尾`）。
- **易错点**：`UndoLink` 是下标寻址，所以 `Transaction::undo_logs_` 只能追加、不能删中间元素；`prev_log_idx_` 默认 0 看着像合法值，判有效性只能看 `prev_txn_`。

@@END

@@ENTRY
@@LINE 4766
@@ANCHOR **设计要点**：
@@EXTRA std::unordered_map<page_id_t, std::shared_ptr<PageVersionInfo>> version_info_;
**📖 代码解读**

- **做什么**：版本链头（第一个 `UndoLink`）不放表页里，放事务管理器的一张旁路表：页号 → `PageVersionInfo{槽号 → UndoLink}`。每次读元组、每次写元组都要过这张表。
- **逐行**：
  - `std::unordered_map<slot_offset_t, UndoLink> prev_link_` —— 槽号到链头。注释专门警告用 `find` 不用 `[]`：`[]` 会插入默认 `UndoLink`，把"这个槽没有旧版本"变成"有一个无效版本"，语义就脏了。
  - `std::shared_mutex mutex_` —— 页级锁，只有同一页上的版本表操作互相阻塞。
  - `version_info_mutex_` + `version_info_` —— 外层全局表锁 + 全局哈希表，构成两级锁。
  - `std::shared_ptr<PageVersionInfo>` —— 值用 shared_ptr 存，是为了"拿到页锁后就能放开全局锁"，对象不会因为外层表被改而消失。
  - 为什么不塞进页里 —— 不用动 `TablePage` 的页格式；代价是每次访问多一次哈希查找。
- **易错点**：这张表从来不清（`GarbageCollection` 只清 `txn_map_`），槽里的 `UndoLink` 可能指向已被回收的事务，读路径遇到 `GetUndoLogOptional` 返回空要当"没有旧版本"，不能崩。

@@END

@@ENTRY
@@LINE 4786
@@ANCHOR > **`undo_logs_` 只追加不删除**是硬约束：因为 `UndoLink{prev_txn_, prev_log_idx_}` 是**下标寻址**的，删掉中间任何一条都会让所有指向它的链接失效。源码注释（`transaction.h:187-190`）明确写了这一点。
**📖 代码解读**

- **做什么**：事务对象里跟并发有关的那几个字段。事务状态机（RUNNING/TAINTED/COMMITTED/ABORTED）的三个转换点分别在 Begin、Commit、Abort 里。
- **逐行**：
  - `std::atomic<TransactionState> state_` —— 死锁检测和写写冲突都会把它置成 TAINTED；读它的地方要能处理"我读的时候还是 RUNNING，转头就变了"。
  - `read_ts_` —— `Begin` 时取 `last_commit_ts_` 的快照，整条事务生命周期不再变，是可见性判断的基准线。
  - `commit_ts_` —— 提交那一刻才写；没提交是 `INVALID_TS`。
  - `latch_` —— 一把锁保护 `undo_logs_` / `write_set_` / `scan_predicates_` 三样，所以 `AppendUndoLog`、`GetUndoLog` 都是带锁的小函数。
  - `undo_logs_` —— 只追加。别人拿 `(txn_id, idx)` 来寻址，删一条就废一片链。
  - `write_set_` —— 提交/回滚路径的驱动表：提交时按它逐个改 `TupleMeta.ts_`，回滚时按它逐个恢复。
  - `scan_predicates_` —— 只给 SERIALIZABLE 的 `VerifyTxn` 用，扫描器扫过什么条件就登记什么。
- **易错点**：`state_` 是 atomic，但 `SetTainted()` 内部在状态非 RUNNING 时直接 `std::terminate()`，所以调用前必须先 `GetTransactionState() == RUNNING` 判一次（lock_manager.cpp 里就是这么包的）。

@@END

@@ENTRY
@@LINE 4811
@@ANCHOR > 更完整的实现（含"沿链回退到第一个 `ts_ <= read_ts_` 的版本并 `ReconstructTuple`"）在第 5 章的扫描执行器小节里逐行拆解。
**📖 代码解读**

- **做什么**：读路径的可见性三段判断。扫描执行器（SeqScan / IndexScan）和写执行器的"先读后写"都走这套规则。
- **逐行**：
  - `meta.ts_ == 自己的 txn_id_` —— 临时时间戳（temporary timestamp）就是事务号本身。`txn_id` 从 `TXN_START_ID = 1LL << 62` 起步，比任何真实 `commit_ts` 都大，天然是"未来值"，所以"戳等于我的 id"只可能是自己还没提交的写 → 可见。
  - `meta.ts_ <= read_ts_` —— 已提交且早于我快照 → 可见。
  - 走 else —— 戳落在我快照之后（别人未提交，或提交得比我晚），沿 undo 链往回退，退到第一条 `ts_ <= read_ts` 的版本，用 `ReconstructTuple` 按 `modified_fields_` 把列拼回来。
  - 代码落点 —— `CollectUndoLogs`（execution_common.cpp）返回"要拼的 undo logs"，返回 `nullopt` 表示这条在我快照里根本不存在；SeqScan 在 `:57-73` 分三支。
  - 已删除 —— 可见但 `is_deleted_ == true` 就是"不存在"，既不输出，也不能被更新/删除命中。
- **易错点**：第一段只管 `ts_`，删没删由调用方再看 `is_deleted_`；第二段"可见就返回空列表"，别顺手把删除过滤写进去，否则删除标记会漏掉。

@@END

@@ENTRY
@@LINE 4845
@@ANCHOR ```cpp
@@EXTRA }
**📖 代码解读**

- **做什么**：写路径的统一收口。insert / update / delete 执行器全走这一个函数，它在**一个表页写锁**里同时改"元组内容"和"版本链头"。
- **逐行**：
  - `AcquireTablePageWriteLock(rid)` —— RAII 的页写锁，全系统唯一的写互斥手段，没有全局写锁。
  - `page->GetTuple(rid)` —— 读出当前内容和 `TupleMeta`，当 CAS 的参照物。
  - `check(base_meta, base_tuple, rid, undo_link)` —— 调用方传进来的谓词，失败就 `return false` 且一个字节都不改。
  - `meta != base_meta || !IsTupleContentEqual(...)` —— 内容真的变了才写，省一次页写。
  - `UpdateTupleInPlaceWithLockAcquired` —— 名字里那个 WithLockAcquired 是提醒：页锁已经在我们手里了，别再调会自己加锁的封装。
  - `txn_mgr->UpdateUndoLink(rid, undo_link)` —— 换链头，这一步**没有** check 谓词（源码里就这一个调用点），链头是"最后写的人赢"。
- **谁传了什么谓词**（这就是你问的"expected_ts 做 CAS"）：update 执行器传 `meta.ts_ == expected_ts`，delete 执行器传 `meta.ts_ == expected_ts && !meta.is_deleted_`，insert 复用主键槽位时传 `meta.ts_ == expected_ts`。
- **易错点**：check 失败不会帮你中止事务，得执行器自己 `taint`（update_executor 报 "concurrent update conflict"）。写写冲突就是在这里判出来的：谁先拿到页锁谁赢，后来者的 `expected_ts` 已经过期。

@@END

@@ENTRY
@@LINE 4857
@@ANCHOR **要点**：把"元组内容 + 版本链头"这对**本该一致的数据**放进**同一个表页锁域**里读写，从而避免"读到了新元组却拿到旧链头"的撕裂。`check` 回调则提供了"乐观并发控制里 compare-and-swap"的能力——调用方可以传入"当前 `ts_` 必须还是我读到的那个"之类的条件。
**📖 代码解读**

- **做什么**：读侧的配对函数，保证"元组"和"链头"是同一时刻的快照，专门用来防撕裂读。
- **逐行**：
  - `AcquireTablePageReadLock(rid)` —— 页读锁，与写路径的页写锁互斥。
  - `page->GetTuple(rid)` —— 拿到 `TupleMeta` 和元组内容。
  - `txn_mgr->GetUndoLink(rid)` —— 在**页读锁还没放**的情况下读链头，所以没人能在"我读完元组"和"我读链头"之间把链头换掉。
  - 返回 `tuple<TupleMeta, Tuple, optional<UndoLink>>`，调用方直接结构化绑定解构。
  - 谁在用 —— `VerifyTxn` 的链上追溯、`Abort` 的元组恢复、update/delete/insert 执行器的前置读，以及 `IndexScan`。
- **易错点**：它只保证"这两样同刻一致"，不保证你拿到之后没人改。想"读了再写"就必须走 `UpdateTupleAndUndoLink` 并把读到的 `ts_` 当 `expected_ts` 传进去，否则 CAS 保护就丢了。

@@END

@@ENTRY
@@LINE 4888
@@ANCHOR 第 ③ 步"拿到页级锁后立刻放掉全局锁"是**避免全局串行化**的关键：所有页的版本表操作不会互相阻塞，只有同一页上的操作才竞争。
**📖 代码解读**

- **做什么**：只换版本链头的入口，跟元组内容解耦，被 `UpdateTupleAndUndoLink` 独占调用（全仓库就这一个调用点）。
- **逐行**：
  - `unique_lock(version_info_mutex_)` —— 全局版本表写锁，只为"找到/新建这个页的 `PageVersionInfo`"。
  - `find(rid.GetPageId())` + 缺页 `make_shared<PageVersionInfo>()` —— 惰性建表，没访问过的页不占内存。
  - `unique_lock(pg_ver_info->mutex_)` 之后立刻 `lck.unlock()` —— 拿页锁、放全局锁，全局锁只在"找表"这几十纳秒里被持有。
  - `find(rid.GetSlotNum())` 的两种分支 —— 槽还没有条目就给 `check` 传 `nullopt`，有就给现有链接；`check` 说不合法就 `return false`。
  - 尾巴的 `if/else` —— 有值就写新链头，没值就 `erase`（`erase` 表示"这槽没有旧版本"，跟写一个无效链接是两回事）。
- **易错点**：`check` 放进来是为了支持"只在我看到的链头还没变时才换"这种乐观写；`UpdateTupleAndUndoLink` 传的是 `nullptr`，所以真实路径上链头更新是无条件的——元组那边有 CAS，链头这边没有。

@@END

@@ENTRY
@@LINE 4923
@@ANCHOR ### 8.5.2 `Commit`：提交时"补写"元组时间戳
**📖 代码解读**

- **做什么**：开事务：发号 → 建对象 → 定快照 → 登记水位。每条 SQL 语句的事务都从这里进来。
- **逐行**：
  - `unique_lock(txn_map_mutex_)` —— 独占。它同时是检查点 quiesce 用的那把锁，所以这里也是在跟检查点抢。
  - `next_txn_id_++` —— 原子递增；起点 `TXN_START_ID`（1LL<<62）把"事务号"和"提交时间戳"两个空间分开，事务号永远不会撞上真实时间戳。
  - `txn_map_.insert` —— 事务对象由 `txn_map_` 用 `shared_ptr` 持有，没人裸 `new`/`delete`。
  - `read_ts_ = last_commit_ts_.load()` —— 快照时间戳，这条之后所有可见性判断都拿它当界。取它必须在 `txn_map_mutex_` 里，否则可能撞上某个提交正改到一半的写集。
  - `running_txns_.AddTxn(read_ts_)` —— 登记到水位结构，GC 才知道"还有人在读这个老快照"。
  - 现在源码在这后面还写一条 BEGIN 日志（`transaction_manager.cpp:57-61`），恢复时用它认出"崩溃时仍活跃的事务"。
- **易错点**：文档这块是旧快照，别以为 `Begin` 只是发号——它同时是水位登记点，漏掉 `AddTxn` 水位就永远前进不了。

@@END

@@ENTRY
@@LINE 4963
@@ANCHOR **第 ④ 步是 MVCC 的经典动作**：写的时候先用自己的 `txn_id_` 当"临时时间戳"占位（这样其他事务看到就知道"这是个未提交的版本"），提交时统一刷成真正的 `commit_ts`。好处是**提交只需 O(写集大小) 的时间戳改写，不需要拷贝元组**。
**📖 代码解读**

- **做什么**：提交路径：发号 → 可选校验 → 改写集元组的戳 → 推全局戳 → 摘水位。
- **逐行**：
  - `unique_lock(commit_mutex_)` —— 全局只允许一个人提交，`commit_ts` 因此天然单调。
  - `commit_ts = last_commit_ts_.load() + 1` —— 先算出来不写回；后面校验失败就不占号。
  - `state_ != RUNNING → throw` —— 已中止/已提交的事务不能再提交。
  - SERIALIZABLE 分支 —— `VerifyTxn` 失败就 `Abort` + `return false`（提交失败不等于抛异常）。
  - `unique_lock(txn_map_mutex_)` —— 独占，跟 Begin/Abort/GC/检查点互斥。
  - `for (write_set_) UpdateTupleMeta(TupleMeta{commit_ts, meta.is_deleted_})` —— 把临时戳改写成真正的 `commit_ts`。只改元数据、不拷元组，代价 O(写集大小)。
  - `last_commit_ts_.store(commit_ts)` + `state_ = COMMITTED`。
  - `UpdateCommitTs(commit_ts)` 再 `RemoveTxn(read_ts_)` —— 顺序不能反，水位前进需要新的 `commit_ts` 当上界。
- **易错点**：提交不摘版本链（老快照还要沿链读旧版本），也不改 undo log 里的 `ts_`；undo log 归 GC 管。另外现在源码在 `return` 前多了一条 COMMIT 日志（`:196-201`）。

@@END

@@ENTRY
@@LINE 5002
@@ANCHOR **三个设计细节值得注意**（源码注释 `:198-202`、`:224-228` 有说明）：
**📖 代码解读**

- **做什么**：回滚路径，按写集逐元组沿 undo log 反向恢复。死锁检测和写写冲突都落到这里。
- **逐行**：
  - 状态检查 —— 只有 RUNNING 或 TAINTED 能中止，其它状态抛异常，防止重复回滚把数据搞乱。
  - `GetTupleAndUndoLink` —— 拿当前元组 + 当前链头，读到就用。
  - `meta.ts_ != txn->GetTransactionTempTs() → continue` —— 这个槽的当前版本已经不是我写的那个了，跳过。
  - `undo_link->prev_txn_ == txn->GetTransactionId()` —— 链头确实是我的 undo log，说明有前驱版本。
  - `ReconstructTuple(..., {undo_log})` —— 一条 undo log 就能拼出"我改之前"的样子。
  - `restored_meta{undo_log.ts_, !restored_tuple.has_value()}` —— 时间戳还原成旧值；拼不出来说明当时这行就不存在 → 标删除。
  - `UpdateTupleInPlace` —— 原地写回，`BUSTUB_ENSURE` 失败直接崩，不允许静默丢数据。
  - else 分支 `TupleMeta{0, true}` —— 这行是我插的（没有前驱），保留物理槽位只打"很旧 + 已删除"，RID 不变、索引项不失效。
  - 收尾 —— `state_ = ABORTED` + `RemoveTxn(read_ts_)`，并在末尾补一条 ABORT 日志。
- **易错点**：回滚刻意不摘版本链（源码注释写明），链会变长，靠 GC 收；`ts_ = 0` 是"永远不可见"的哨兵，因为 `commit_ts` 从 1 开始。

@@END

@@ENTRY
@@LINE 5052
@@ANCHOR 这是**乐观并发控制（OCC）的后向验证（backward validation）**：
**📖 代码解读**

- **做什么**：SERIALIZABLE 的提交前校验，只在 `Commit` 里被调用一次，是"防幻读"那一段。
- **逐行**：
  - `write_sets.empty() → true` —— 只读事务不校验（课程约定，也省掉了纯读的依赖检查）。
  - 收集 `conflict_txns` —— 遍历 `txn_map_`，筛"已提交 且 `commit_ts > 我的 read_ts`"的事务，就是"在我快照之后改过东西的人"。
  - `GetScanPredicates().find(table_oid)` —— 我没扫过这张表 → 他写什么与我的读无关，直接跳过。
  - 链上定位 —— 沿 undo 链走到 `prev_txn_ == other_txn` 那条日志，用它的前后镜像算出 `before_tuple` / `after_tuple`。
  - `newer_logs.back().ts_ == other_txn->GetCommitTs()` 的兜底 —— INSERT 没有 undo log，于是用"链上最老版本的戳等于它的 commit_ts"认出"这行是它插的"，`after_tuple` 就是它。
  - `satisfies_predicate(before) || satisfies_predicate(after)` —— 前像或后像落进我扫过的谓词 → `return false`，Commit 那边转成 Abort。
- **易错点**：判的是"同一谓词范围"不是"同一行"，防幻读（phantom）靠的就是 `after_tuple` 这一支；谓词得由扫描器主动登记（SeqScan `:84-86`），漏登记就漏检。开销是 O(已提交事务数 × 写集 × 链长)，只有 SERIALIZABLE 才会付。

@@END

@@ENTRY
@@LINE 5080
@@ANCHOR ```cpp
@@EXTRA std::unordered_map<timestamp_t, int> current_reads_;   // read_ts → 引用计数
**📖 代码解读**

- **做什么**：水位（watermark）结构的接口——记录所有活跃事务的 `read_ts`，回答"系统里最老的读者是谁"。
- **逐行**：
  - `AddTxn / RemoveTxn(read_ts)` —— `Begin` 登记、`Commit`/`Abort` 摘除，一进一出必须配对。
  - `UpdateCommitTs` —— 注释点明"先更新 commit_ts，再 RemoveTxn"；顺序反了水位会算错。
  - `GetWatermark()` —— `current_reads_` 为空就返回 `commit_ts_`（没人读了，水位就是最新提交戳），否则返回 `watermark_`。
  - `current_reads_` —— `read_ts → 引用计数`。它不是有序集合，同一个 `read_ts` 上可能压着好几个事务。
  - `commit_ts_` / `watermark_` —— 上界与下界；`watermark_` 只在"新来的老读者"时下降。
- **易错点**：`GetWatermark()` 读的是两个非原子字段，只有"停世界"的 GC 才敢这么调；想在线回收得自己加锁。

@@END

@@ENTRY
@@LINE 5104
@@ANCHOR > **这是【主】相对【照】的一个明确实现点**：【照】的 `Watermark::RemoveTxn` 是空的（`// TODO(fall2023): implement me!`），也就是说**【照】的水位永远不会前进**，GC 无从下手。
**📖 代码解读**

- **做什么**：水位前进算法。`Begin` / `Commit` / `Abort` 三条路径都会踩到，不是独立模块。
- **逐行**：
  - `read_ts < commit_ts_ → throw` —— 读快照不可能早于已提交戳，出现就是有人拿错值，立刻炸出来。
  - `try_emplace(read_ts, 0)` + `iter->second++` —— 计数登记；`inserted` 区分"新 read_ts"还是"同戳的又一个人"。
  - `if (inserted && read_ts < watermark_) watermark_ = read_ts` —— 新来的老读者把水位往下拉，这是水位唯一一次"退"。
  - `find` 不到就抛 —— Add/Remove 不配对的信号，早炸早好。
  - `iter->second--; if (>0) return;` —— 还有同戳事务，水位不动。
  - `erase` 之后那个 while —— 一格一格往上爬，遇到还有读者的时间戳就停。注释解释了它为什么能这么做：`commit_ts_` 在事务被移除之前就更新了，所以整条命期是均摊 O(1)。
- **易错点**：单次调用的最坏代价是 O(`watermark_` 到 `commit_ts_` 的距离)，不是 O(活跃事务数)；均摊 O(1) 说的是摊到整个生命周期。`watermark_` 前进的界是 `commit_ts_`，不会无限往上跑。

@@END

@@ENTRY
@@LINE 5144
@@ANCHOR **核心思想**：一次 GC 只做一件事——**把"没人再需要的已结束事务"从 `txn_map_` 里删掉**，undo log 随事务对象一起释放。真正的"哪些版本还需要"的判定，用的是"**水位之上、每条链的第一个 `ts_ <= watermark` 的版本仍然需要，比它更老的都可以不要**"这条规则（`L243-247` 的注释写得很清楚）。
**📖 代码解读**

- **做什么**：停世界（stop-the-world）垃圾回收。删的是事务对象，释放的是它持有的 undo log。调用前提是"所有事务都不在访问表堆"。
- **逐行**：
  - `watermark = running_txns_.GetWatermark()` —— 最老的活跃读者；比它还老的版本谁都读不到。
  - 遍历所有表 + `MakeEagerIterator()` —— 全表扫描每条元组。
  - `if (base_meta.ts_ > watermark)` —— 只有"当前版本比水位新"时，才可能存在有人要的旧版本；否则这条链整段都安全。
  - `reachable_txns.insert(link->prev_txn_)` —— 标记"这个事务的 undo log 还有读者"。
  - `if (undo_log->ts_ <= watermark) break` —— 走到水位以下就停；规则是"水位之上每条链留到第一条 `ts_ <= watermark` 的版本"，更老的不可能被读。
  - `GetUndoLogOptional` 返回空就 `break` —— 容忍上一次 GC 留下的悬空链接，不让 GC 失败。
  - 删除循环 —— `!active && 不在 reachable_txns` 才 `erase`；RUNNING / TAINTED 永远保留。
- **易错点**：取的是 `txn_map_` 的独占锁，所以是"全系统停一下"的做法；`version_info_` / `prev_link_` 里的死链接不会被清，读路径遇到 nullopt 要当"没有旧版本"。

@@END

@@ENTRY
@@LINE 5180
@@ANCHOR ### 8.8.2 关键算法
**📖 代码解读**

- **做什么**：2PL 的静态部分——锁模式、请求、等待队列、等待图。⚠️ 这段代码现在**不在运行路径上**（原因见本 entry 最后一条）。
- **逐行**：
  - `LockMode` 五档 —— IS / IX / S / SIX / X，标准的意向锁（intention lock）+ 多粒度锁（multi-granularity locking）。
  - `LockRequest` —— `txn_id + 模式 + 对象 + granted_`；表锁请求不用 `rid_`。
  - `LockRequestQueue` —— 每个被锁对象一条 FIFO 队列 + 条件变量；`upgrading_` 记"谁在升级"，同一对象同时只允许一个人升级。
  - 两张 map —— `table_lock_map_` / `row_lock_map_` 各配一把 map 锁；队列自己还有一把 `latch_`，所以存在"map 锁 → 队列锁"的锁序。
  - `waits_for_` —— 等待图 `txn → vector<txn>`，配 `waits_for_latch_`，只给死锁检测用。
  - `Transaction` 里**没有** `shared_lock_set_` / `exclusive_lock_set_` 这类字段（课程原版有），锁状态全存在 LockManager 自己的队列里。
- **⚠️ 它在不在跑**：`config.h` 里 `#define DISABLE_LOCK_MANAGER` 还在（第 29 行），于是 `bustub_instance.cpp:87-92` 走 else 分支给 `TransactionManager` 传 `nullptr`，`lock_manager_` 对象根本不构造、`:94-101` 不起死锁检测线程、`table_heap.cpp:116` 的 `LockRow` 被 `#ifndef` 掉、`lock_manager.h:88` 的析构也不解锁。**这颗宏一开，2PL 就是"编译得了、没人调"**。
- **易错点**：别以为"写了 26 KB 就等于能防写写冲突"——当前 MVCC 的写冲突靠页写锁 + `expected_ts` 的 CAS，跟这套意向锁无关；接回构建时也别照课程去写"更新事务锁集"。

@@END

@@ENTRY
@@LINE 5227
@@ANCHOR ```cpp
@@EXTRA }
**📖 代码解读**

- **做什么**：后台死锁检测线程的循环主体。由 `StartDeadlockDetection()` 起线程，而那个调用被 `DISABLE_LOCK_MANAGER` 挡住了 → 现在没有这条线程。
- **逐行**：
  - `sleep_for(cycle_detection_interval)` —— 周期触发；间隔是 `config.cpp` 的全局变量（默认 50ms），不是写死的常量。
  - `waits_for_.clear()` —— 每轮**全量重建**等待图，不做增量维护。实现简单，也不会因为漏删一条边而误判。
  - 收集队列 —— 先把表队列和行队列的 `shared_ptr` 各拷一份出来，再逐个加队列锁，避免"持有 A 队列锁去拿 B 队列锁"。
  - 重建边 —— 未授予的 waiter → 每个已授予的 holder；自己等自己不成环。
  - `while (HasCycle(&abort_txn_id))` —— 一次只打破一个环，循环直到干净。
  - victim 处理 —— 先 `SetTainted()` 再 `txn_manager_->Abort(victim.get())`，用 try/catch 兜住"和提交/其它中止路径竞态"的情况。
  - 清场 —— 删掉 victim 的入边出边，再清它在所有队列里的请求并 `GrantNewLocksIfPossible`，放行后面的人。
- **易错点**：`SetTainted()` 在状态非 RUNNING 时会 `std::terminate()`，所以必须先判 `GetTransactionState() == RUNNING`；牺牲者选"环里 `txn_id` 最大"（最年轻的事务），启发式是年轻事务干得少。

@@END

@@ENTRY
@@LINE 5241
@@ANCHOR **设计要点**：
@@EXTRA }
**📖 代码解读**

- **做什么**：等待图（waits-for graph）上的 DFS 找环，顺便挑一个牺牲者。被 `RunCycleDetection` 反复调用。
- **逐行**：
  - `on_path.count(source_txn) > 0` —— 走到当前 DFS 路径上的点 = 回边 = 有环。
  - `std::find(path.begin(), path.end(), source_txn)` —— 环只需要 path 里从该点到最后这一段。
  - `*abort_txn_id = std::max(*abort_txn_id, *iter)` —— 环里 `txn_id` 最大的当牺牲者。`txn_id` 单调递增，最大即最年轻。
  - `visited` 剪枝 —— 探索完且确认无环的子树不再进去，避免指数级重复。
  - 收尾 `path.pop_back(); on_path.erase();` —— 回溯，把当前点从路径上摘掉。
- **易错点**：`abort_txn_id` 用 max 累加，所以 `HasCycle` 进来第一件事必须是把它设成 `INVALID_TXN_ID`；这里一次只报一个环，外面得用 while 反复调才能清干净。

@@END

@@ENTRY
@@LINE 5259
@@ANCHOR 并且：
**📖 代码解读**

- **做什么**：这段 cmake 原文是为了证明"`lock_manager.cpp` 不在源文件列表里"。**这个前提现在已经不成立了**，我按仓库现状说。
- **逐行**：
  - `add_library(... OBJECT ...)` —— OBJECT 库，编译产物直接并进最终目标，不做独立链接。
  - `# ← 没有 lock_manager.cpp` —— 文档快照里确实没有。当前 `src/concurrency/CMakeLists.txt` 已经把 `lock_manager.cpp` 加进去了，还留了注释说明这是"上游为了 `DISABLE_LOCK_MANAGER` 的历史遗留"。
  - `src/recovery/CMakeLists.txt` 同步补上了 `checkpoint_manager.cpp` 和 `log_recovery.cpp`（原来只有 `log_manager.cpp`）。
  - 判断一个模块活不活，要看三处 —— 构建列表里有没有它、`config.h` 的宏、以及有没有人真的构造它。
- **易错点**：别再用这段 cmake 去论证"锁管理器是死代码"——它现在**会编译**，不生效的原因只剩 `config.h` 那个宏（`bustub_instance` 不创建 `LockManager`）。

@@END

@@ENTRY
@@LINE 5267
@@ANCHOR `#ifndef DISABLE_LOCK_MANAGER` 出现在 `src/storage/table/table_heap.cpp:89`、`src/include/concurrency/lock_manager.h:88`、`src/common/bustub_instance.cpp:84,91,135,142`，也就是**默认构建下 `lock_manager_` 对象根本不会被创建，表堆也不会去加行锁**。
**📖 代码解读**

- **做什么**：这两个宏是所有"锁 / 检查点到底活不活"的总开关，编译期生效。
- **逐行**：
  - `#define DISABLE_LOCK_MANAGER` —— 还在（`config.h:29`）。它 gate 的位置：`bustub_instance.cpp:87-92`（`TransactionManager(nullptr, log_manager_)`，`lock_manager_` 不创建）、`:94-101`（不绑 `txn_manager_`、不起死锁检测线程）、`table_heap.cpp:116-121`（插入时不 `LockRow`）、`lock_manager.h:88`（析构不做 `UnlockAll`）。
  - `// #define DISABLE_CHECKPOINT_MANAGER` —— 被注释掉了（`config.h:30`），所以检查点这条线现在是活的：`log_manager_` / `checkpoint_manager_` 会被创建，WAL 与检查点才可能真正跑起来。
  - 结论 —— 这颗宏开着的时候，那 26 KB 的 2PL + 死锁检测就是"编译了但没人调"；MVCC 那半边不依赖它，读写靠页锁 + 版本链，不靠意向锁。
  - 为什么不开 —— 打开后执行器不取表级 IX 锁，`TableHeap` 的行 X 锁会卡在 `CheckAppropriateLockOnTable`（"没持有合适的表锁"），SQL 层会大面积回归；要真正启用 2PL，得先让扫描/写执行器取表级 IS/IX。
- **易错点**：宏是编译期开关，`config.h` 被到处 include，改完要重编全部依赖它的翻译单元；"打开宏"≠"2PL 生效"。

@@END

@@ENTRY
@@LINE 5286
@@ANCHOR ```
@@EXTRA                            UPDATE, BEGIN, COMMIT, ABORT, NEWPAGE };
**📖 代码解读**

- **做什么**：日志记录类型枚举。它同时决定序列化布局和恢复时怎么重放，是写侧与读侧的共同契约。
- **逐行**：
  - `INVALID = 0` —— 显式赋 0 的哨兵，零填充的日志尾部会被当成无效记录（`ReadLogRecord` 里也用 `size < HEADER_SIZE` 拦一道）。
  - `INSERT` —— 插了一行；恢复重放 = 再插一次。
  - `MARKDELETE` / `APPLYDELETE` / `ROLLBACKDELETE` —— 删除的三个阶段，物理布局一样（都带旧元组），靠类型区分语义。
  - `UPDATE` —— 带 old + new 两份元组：undo 用 old，redo 用 new。
  - `BEGIN` / `COMMIT` / `ABORT` —— 事务控制记录，没有负载；恢复靠它们分"崩溃时还活跃"和"已结束"。
  - `NEWPAGE` —— 表堆扩页，恢复时才知道新页以及它跟旧页的链接。
- **易错点**：**没有 CLR**（compensation log record，补偿日志）这一档——undo 阶段的回滚动作自己不写日志，崩在回滚中途就没法接着回滚。另外类型是按整数落盘的，改枚举顺序会破坏老日志。

@@END

@@ENTRY
@@LINE 5344
@@ANCHOR **这是"组提交（group commit）"的简化实现**：多个事务的日志先攒在缓冲区，一次 I/O 写出去。
**📖 代码解读**

- **做什么**：起独立刷盘线程（flush thread）。它是 WAL 落盘的唯一执行者，全程单一写者。
- **逐行**：
  - `enable_logging = true` —— 全局开关，写路径的 `ShouldLog` 也看它（`config.cpp` 里默认是 false）。
  - `while (enable_logging)` —— 停机时自然退出循环。
  - `cv_.wait_for(lck, log_timeout, 谓词)` —— 三条唤醒理由：缓冲满、`force_flush_`、停机；用"带谓词的 wait_for"是为了不漏通知也不睡死。
  - `force_flush_ = false` —— 认领这次强制请求。
  - `std::swap(log_buffer_, flush_buffer_)` —— 双缓冲：换出去那块慢慢写盘，`AppendLogRecord` 继续往 `log_buffer_` 写。
  - `flush_size = offset_; offset_ = 0; flushed_lsn = flush_lsn_;` —— 三样都在锁内取，保证"要写的字节数"和"覆盖到的最大 LSN"对应同一块缓冲。
  - `lck.unlock()` 再 `WriteLog` —— 磁盘 I/O 不占 `latch_`，否则日志追加全被拖住。
  - `persistent_lsn_ = flushed_lsn` —— 只有真写完才推进持久化 LSN，这就是"`persistent_lsn_` 之前都在盘上"的 WAL 语义。
  - 组提交（group commit）—— 多个事务的日志攒一起、一次 I/O 写出去，这是它的简化版。
- **易错点**：`disk_manager_->WriteLog` 返回 `void`，写盘失败没有重试也没有报错路径，`persistent_lsn_` 照样前进；`log_timeout`（默认 1s）是空闲时的延迟上界，不是"最多攒这么久"。

@@END

@@ENTRY
@@LINE 5362
@@ANCHOR ```cpp
@@EXTRA }
**📖 代码解读**

- **做什么**：写路径的日志入口。表堆每次改数据之前都得先来这儿，WAL（write-ahead logging，写前日志）的关键一半在这里。
- **逐行**：
  - `std::scoped_lock latch(latch_)` —— 整段在锁内：LSN 分配、缓冲偏移、`flush_lsn_` 三者保持一致。
  - `log_record->lsn_ = next_lsn_++` —— LSN 只在这里分配。写入侧构造记录时传的是 `INVALID_LSN`（`prev_lsn` 也是，见易错点）。
  - `memcpy(log_buffer_ + offset_, log_record, LogRecord::HEADER_SIZE)` —— 头部直接按内存布局整块拷 24 字节（size | lsn | txn_id | prev_lsn | type）。它依赖类内字段顺序，所以 `HEADER_SIZE` 必须是 24。
  - `int pos = offset_ + HEADER_SIZE` —— 变长负载的起点。
  - switch 逐类拼负载 —— INSERT / \*DELETE：`rid` + tuple（tuple 自带 size 前缀）；UPDATE：`rid` + old + new（靠 old 的 size 跳过旧元组）；NEWPAGE：`prev_page_id` + `page_id`。
  - `offset_ += log_record->size_` + `assert` —— 偏移按构造器算好的 `size_` 推进，写侧算错读侧就会错位。
  - `flush_lsn_ = log_record->lsn_` —— 给刷盘线程读的"已入缓冲的最大 LSN"。
  - `if (offset_ >= LOG_BUFFER_SIZE) cv_.notify_one()` —— 缓冲满立刻叫醒刷盘线程（不等到超时）。
- **易错点**：`prev_lsn` 一路传的是 `INVALID_LSN`，所以事务内**没有**日志链可走；`LogRecovery::Undo` 只能改成"按 LSN 倒序扫全日志"。还有 `txn_id_t` 从 int32 变 int64 之后，`HEADER_SIZE` 必须跟着从 20 改成 24。

@@END

@@ENTRY
@@LINE 5377
@@ANCHOR ### 8.9.3 `CheckpointManager`：静止世界式检查点（⚠️ 未编译）
**📖 代码解读**

- **做什么**：强制刷盘到指定 LSN 并阻塞直到落盘，检查点专用（`BeginCheckpoint` 的第一步）。
- **逐行**：
  - `unique_lock(latch_)` —— 和刷盘线程、和 `AppendLogRecord` 用同一把锁，互斥。
  - `target_lsn = next_lsn_ - 1` —— 持锁期间 `next_lsn_` 不会被追加改掉，值稳定，这就是"要落到盘上的最大 LSN"。
  - `force_flush_ = true; cv_.notify_one()` —— 置标志并叫醒刷盘线程；线程的等待谓词里含 `force_flush_`，会立刻醒来干活。
  - `while (persistent_lsn_.load() < target_lsn) cv_.wait_for(lck, 5ms)` —— 轮询等进度追上。不等刷盘线程的额外通知，是为了不依赖对方 notify。
  - 返回时的语义 —— "LSN ≤ target_lsn 的日志都已经在磁盘上"，这就是 WAL 的持久化点。
- **易错点**：5ms 轮询是刻意写的，别顺手改成 `wait`（加错通知就挂死）；它**不刷数据页**，页刷盘是调用方自己的事。

@@END

@@ENTRY
@@LINE 5405
@@ANCHOR **顺序不可颠倒**：先 `ForceFlush`（日志落盘）→ 再 `FlushAllPages`（数据页落盘）——这就是 WAL 规则的体现。
**📖 代码解读**

- **做什么**：静止世界式（quiesce）检查点：挡住所有事务 → 刷日志 → 刷脏页。`DISABLE_CHECKPOINT_MANAGER` 已被注释掉，所以这条路径现在是活的。
- **逐行**：
  - `transaction_manager_->txn_map_mutex_.lock()` —— 手动 lock（不用 RAII），要一直持到 `EndCheckpoint`。`Begin`/`Commit`/`Abort`/`GarbageCollection` 都拿这把锁，所以新事务进不来、老事务提交/中止不了。
  - `log_manager_->ForceFlush()` —— WAL 先落盘。顺序反了就可能出现"数据页在盘上、日志不在"，崩溃后没法重做。
  - `buffer_pool_manager_->FlushAllPages()` —— 脏页全刷，刷完清 `is_dirty_`；此后内存页与磁盘一致。
  - `EndCheckpoint()` —— 只做一次 `unlock()`；事务在这之后才恢复执行（评测要求）。
- **易错点**：`Begin` 和 `End` 必须成对，`Begin` 没调就 `End` 是未定义行为；持锁期间等 I/O，等于把全局事务卡住一段时间——这里是拿吞吐换简单。文档标题里那句"⚠️ 未编译"也过期了，它现在在 `src/recovery/CMakeLists.txt` 里。

@@END

@@ENTRY
@@LINE 5424
@@ANCHOR **但全仓库找不到这三个函数的定义**（grep 结果：只有 `log_recovery.h` 的声明、`log_record.h` 的 `friend class LogRecovery;`、以及 `test/recovery/recovery_test.cpp.disabled` 里的两处使用）。`src/recovery/CMakeLists.txt` 也只编译 `log_manager.cpp`。
**📖 代码解读**

- **做什么**：崩溃恢复（crash recovery）类的声明。文档这里写的"只有声明，没有实现"——**这句现在已经不对了**，我按现状拆。
- **逐行**：
  - `void Redo()` —— 前滚：从日志开头顺序重放所有变更（repeating history），包括未提交事务改的东西。
  - `void Undo()` —— 回滚崩溃那一刻仍然活跃的事务。
  - `DeserializeLogRecord(data, log_record)` —— 按写侧布局解析一条记录，和 `LogManager::AppendLogRecord` 一一对应。
  - `active_txn_` —— 崩溃时仍活跃的事务 → 最新 LSN。Redo 阶段维护，Undo 阶段拿它筛"哪些记录要撤"。
  - `lsn_mapping_` —— `lsn → 日志文件偏移`。Undo 要按 LSN 倒序回到每条记录在文件里的原位置去读。
  - **现状**：`src/recovery/log_recovery.cpp` 已经实现了 `Redo` / `Undo` / `DeserializeLogRecord`（外加私有的 `ReadLogRecord` / `ApplyRedo` / `ApplyUndo`），`src/recovery/CMakeLists.txt` 也把它编进了 `bustub_recovery`；`test/recovery/log_recovery_test.cpp` 是这个路径的实测入口（`recovery_test.cpp.disabled` 仍然禁用）。
  - **要如实说的简化点**：没有 analysis 阶段（Redo 恒从日志头开始，不认检查点记录）；没有 CLR；redo **不比较页 LSN**（表页的 `SetLSN` 在写路径上没人调），所以不是严格幂等；`last_commit_ts_` 只存在内存里，重启后时间戳从 0 重新发号。
  - **和课程骨架的分界**：`LogManager`（缓冲区 + 刷盘线程 + `ForceFlush`）与 `CheckpointManager` 是课程骨架/参考实现；`LogRecovery` 这套 Redo/Undo/反序列化是自研补齐的部分。
- **易错点**：判断"恢复有没有实现"要看 `log_recovery.cpp` 在不在源文件列表里，别只看头文件；另外恢复出来的元组统一用 `TupleMeta{0, ...}`（0 比任何真实 `commit_ts` 小，对之后所有事务可见）。

@@END

@@ENTRY
@@LINE 5443
@@ANCHOR ---
@@EXTRA   3. 写一条 ABORT 日志，直到所有活跃事务都回滚完
**📖 代码解读**

- **做什么**：文档给出的"如果要补"的经典 ARIES 三阶段流程草图。它是**课程式骨架**，和仓库里那份实现有实质性差别——逐条对照着看。
- **逐行**：
  - Redo 1–2 步（offset 归零、顺序读日志、反序列化）—— 仓库实现一致（`ReadLogRecord` + `DeserializeLogRecord`）。
  - Redo 第 3 步"只对页 LSN < 日志 LSN 的记录重做"—— **仓库没做**。表页 LSN 在写路径上没人调 `SetLSN`，无从比较，所以 Redo 是无条件重放；幂等性靠"重复插同一行 / 重复写同一个值"兜着，不严格。
  - Redo 第 4 步记录 `active_txn_` —— 仓库做了：`BEGIN` 加入，`COMMIT`/`ABORT` 移除，其余记录也会把这个 txn 记成活跃。
  - Undo 第 1 步"沿 `prev_lsn` 链从后往前"—— **仓库没用 `prev_lsn`**：写侧 `AppendLogRecord` 一路传 `INVALID_LSN`，压根没有链。实现改成"把 `lsn_mapping_` 的 key 倒序扫整份日志"，效果等价：同一个事务天然是新的先撤。
  - Undo 第 2 步动作映射 —— 仓库一致：INSERT → 标删除（保留槽位）、\*DELETE → 取消删除标记、UPDATE → 用 `old_tuple` 写回。
  - Undo 第 3 步"写一条 ABORT 日志"—— **仓库不写**：没有 CLR，回滚动作本身不留痕。
  - 还缺 analysis 阶段 —— 没有检查点记录、没有模糊检查点恢复，Redo 恒从日志头开始。
- **易错点**：这段伪代码是"课本答案"，不是本仓库的行为描述；拿它当验收标准会对不上（比如"比较页 LSN"这条在代码里根本不存在）。真正的行为在 `src/recovery/log_recovery.cpp` 里。

@@END
