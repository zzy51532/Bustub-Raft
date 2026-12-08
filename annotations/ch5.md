@@ENTRY
@@LINE 2891
@@ANCHOR 对比【照】2023.1 的逐元组接口：
**📖 代码解读**

- **做什么**：这是全章的接口地基——`Next` 一次交出一"批"元组，不是一条。
- **逐行**：
  - `tuple_batch` / `rid_batch` 是两个并列出参，调用方自己负责让长度对得上；连接类执行器会在 `rid_batch` 里塞空 `RID{}`。
  - `batch_size` 是调用方给的批上限，`BUSTUB_BATCH_SIZE = 20`（`src/include/common/config.h`）只是内部默认值。
  - 返回 `bool` 的意思是"这一批非空"，不是"有没有出错"；流结束也返回 `false`，所以调用方分不清"空批"和"结束了"。
  - 没有 `has_more`、没有错误码，每个执行器只能用游标或 `emitted_` 这种成员表达自己的状态。
- **易错点**：写执行器往下拉孩子时都写死了 `BUSTUB_BATCH_SIZE`（`insert_executor.cpp:76`、`update_executor.cpp:85`、`delete_executor.cpp:75`），外层传进来的 `batch_size` 根本没传下去；外层想要 5 条，内层照样按 20 条拉。Insert 出口只吐一行计数，这个不一致就被掩盖了。
@@END
@@ENTRY
@@LINE 2898
@@ANCHOR **批量接口的约定**（所有【主】执行器都遵守）：
**📖 代码解读**

- **做什么**：这是对照组，2023.1 的接口一次只交一条元组。
- **逐行**：
  - 两个裸指针出参，没有容器，所以调用方一定拿到"一条"或"没有"。
  - 【照】的 `SeqScanExecutor::Next` 就在这个签名里写 `while (!iter_->IsEnd())` 逐条找可见元组，找到一条立刻 `return true`。
  - 批量版把"找到一条就返回"换成"攒够 `batch_size` 再返回"，循环体几乎没动，动的是退出条件。
  - 【照】的 `LimitExecutor` 用 `output_cnt_++` 计数，【主】换成 `remaining_`——批量实现里这种计数器要按"批内元素个数"减，不能按"调用次数"减。
- **易错点**：从逐元组移植到批量最容易漏的是 `clear()`。`*tuple = ...` 是覆盖式赋值，天然干净；批量版忘了 `tuple_batch->clear()`，上一批会跟着下一批一起吐出来，`p3.01-seqscan.slt` 立刻多出行。
@@END
@@ENTRY
@@LINE 2927
@@ANCHOR **评价**：
@@EXTRA }
**📖 代码解读**

- **做什么**：用一段模板说明三个连接执行器共用的"`Init` 里全物化"结构。
- **逐行**：
  - `output_tuples_.clear(); cursor_ = 0;` 是复位，保证 `Init()` 能重复调用，`p3.12-repeat-execute.slt` 就靠这个。
  - `DrainExecutor(...)` 把两侧一次拉干；`nested_loop_join_executor.cpp:38` 和 `hash_join_executor.cpp:39` 各有一份同名同实现的静态函数。
  - `Next` 只做切片：`cursor_ < output_tuples_.size()` 是真正的结束条件，`tuple_batch->size() < batch_size` 只是批上限。
  - `rid_batch->emplace_back(RID{})` 给的是空 RID，连接结果的 RID 没有定义，别拿去回表。
- **易错点**：这个模式是现状而不是设计目标，`HashJoin` 本来可以"构建侧流式建表 + 探测侧流水输出"，现在做不到。内存是 O(两侧输入 + 输出)，大表连接直接 OOM；`Init()` 重算一切，没有"从上次的 false 继续读"的增量语义。
@@END
@@ENTRY
@@LINE 2955
@@ANCHOR ```cpp
@@EXTRA }
**📖 代码解读**

- **做什么**：写执行器的状态复位，把"影响行数"和"是否已吐过计数行"一起归零。
- **逐行**：
  - `inserted_count_ = 0`：这个计数跨多个 child 批累加，`Next` 里 `while (child_executor_->Next(...))` 每插一条 `inserted_count_++`，最后一次性输出。
  - `emitted_ = false`：唯一的"只输出一次"闸门。
  - `child_executor_->Init()` 放在最后：先复位自己再初始化孩子，孩子 `Init` 会重置它自己的游标，所以重复执行同一计划得到同一结果。
  - Delete / Update 完全同构，只是把计数换成 `deleted_count_` / `updated_count_`。
- **易错点**：漏掉 `emitted_ = false`，这个执行器第一次查询之后永远返回 `false`，`p3.12-repeat-execute.slt` 第二次执行同一计划就变空；漏掉计数归零，第二次的计数行会变成两倍。
@@END
@@ENTRY
@@LINE 2969
@@ANCHOR `Init()` 里复位 `emitted_` 与计数，正是 `p3.12-repeat-execute.slt`（重复执行同一计划）能通过的原因。
**📖 代码解读**

- **做什么**：写执行器的出口，一次吐一行整数表示影响行数。
- **逐行**：
  - `if (emitted_ || batch_size == 0) return false;` 三个写执行器都长这样；`batch_size == 0` 是防御性的，外层正常不会传 0。
  - `tuple_batch->emplace_back(std::vector<Value>{ValueFactory::GetIntegerValue(...)}, &GetOutputSchema())`：这一行的 schema 来自 `InsertPlanNode::OutputSchema()`，是单列 `INTEGER`。
  - 末尾 `emitted_ = true; return true;` 是硬编码 `true`，和扫描类统一用 `return !tuple_batch->empty()` 的风格不一样，因为这里必定有一行。
  - 真正干活的 `while (child_executor_->Next(&child_tuples, &child_rids, BUSTUB_BATCH_SIZE))` 被 `/* …… 干活 …… */` 省掉了，恰恰是最关键的那一行。
- **易错点**：文档这段贴的是 `updated_count_`，而源文件里 Insert 用的是 `inserted_count_`（`insert_executor.cpp:208`），`updated_count_` 属于 Update（`update_executor.cpp:175`）。照这段抄代码会编译不过，别以为 Insert 有个 `updated_count_`。
@@END
@@ENTRY
@@LINE 2980
@@ANCHOR `MakeEagerIterator`（而非 `MakeIterator`）= **不加表级锁的迭代器**，因为 MVCC 已经保证了并发读的一致性，不需要再靠表锁。
**📖 代码解读**

- **做什么**：给顺序扫描挂一个表堆迭代器，一行就是全部。
- **逐行**：
  - `iter_` 是 `std::optional<TableIterator>`（`seq_scan_executor.h`），因为 `TableIterator` 用 `DISALLOW_COPY` 禁了拷贝、只能就地构造，`iter_.emplace(...)` 同时表示"重置游标"。
  - `MakeEagerIterator()` 在 `table_heap.cpp:202` 把 `stop_at_rid_` 传成 `{INVALID_PAGE_ID, 0}`；`MakeIterator()`（`table_heap.cpp:189`）则先读最后一页的 `GetNumTuples()`，把"当前最后一行的下一个槽位"当停止点。
  - `table_info_` 是 `TableInfo` 里的 `unique_ptr<TableHeap>`，构造函数里已经用 `plan_->GetTableOid()` 查好了。
- **易错点**：这两个迭代器的真实差别不是"加不加表锁"，而是 `stop_at_rid_`：eager 版没有停止点，扫描过程中新插入的元组会被继续扫到。表堆注释里写的是"project 3 通常该用 `MakeIterator`"，而【主】SeqScan 选了 eager 版——现在【主】的 Update 是原地改不是删+插，所以没炸；哪天把 Update 改回删+插，这个选择会直接变成自插自扫的死循环风险。
@@END
@@ENTRY
@@LINE 3029
@@ANCHOR ### 5.2.1 可见性判定的完整规则（配合 `CollectUndoLogs`）
**📖 代码解读**

- **做什么**：把表堆扫描、MVCC 可见性判定、谓词下推三件事塞进一个循环，是本文 MVCC 读路径的样板间。
- **逐行**：
  - `++(*iter_)` 写在 `GetTuple()` 之后、任何 `continue` 之前（`seq_scan_executor.cpp:53`），所以后面所有跳过分支都不会把游标卡住。
  - `if (batch_size == 0 || !iter_.has_value()) return false;` 是最前面的两个防御，`iter_` 没初始化就调用 `Next` 会直接返回而不是崩。
  - `txn == nullptr` 分支是给无事务调用方用的，只看 `meta.is_deleted_`；`meta.ts_ == txn->GetTransactionTempTs()` 是"读自己的写"，包含"已 update 但还没拿到 commit ts"的版本。
  - 其余情况走两段式：`CollectUndoLogs` 先判"该看哪个版本"，`ReconstructTuple` 再沿版本链把列值覆盖回去。
  - 可见但已删除的元组是这样处理的——`ReconstructTuple` 见到 `is_deleted` 就返回 `std::nullopt`，所以第 ⑥ 步的 `if (!visible_tuple.has_value()) continue;` 同时覆盖了"不可见"和"已被删除"两种情况。
  - 谓词用 `plan_->OutputSchema()` 求值，`filter_predicate_` 来自 `OptimizeMergeFilterScan` 下推；`txn->AppendScanPredicate(...)` 只在有谓词时登记（`seq_scan_executor.cpp:85`），是 `VerifyTxn` 判 phantom 的输入。
- **易错点**：这里取 undo link 用的是 `iter_->GetTuple()` 加一句单独的 `exec_ctx_->GetTransactionManager()->GetUndoLink(rid)`（`seq_scan_executor.cpp:68`），两次取、不是原子的；`IndexScanExecutor` 用的是原子的 `GetTupleAndUndoLink`。同一仓库两套写法，改代码时别照抄错的那份。
@@END
@@ENTRY
@@LINE 3061
@@ANCHOR | 条件 | `CollectUndoLogs` 返回 | `ReconstructTuple` 结果 | 元组是否可见 |
**📖 代码解读**

- **做什么**：判定"这个元组在我的快照下长什么样"，返回需要施加的 undo log 列表。
- **逐行**：
  - `base_meta.ts_ == txn->GetTransactionTempTs()` 直接返回空 vector：自己的写不用回溯，`is_deleted_` 交给调用方看。空 vector 不等于"不可见"，这是整段最容易读错的地方。
  - `base_meta.ts_ <= read_ts` 且 `is_deleted_` 返回 `std::nullopt`：当前版本对我够旧、又是个删除标记，这个 RID 在我看来根本不存在。
  - `base_meta.ts_ <= read_ts` 且没删返回空 vector：base tuple 就是我要的，不用重建。
  - `base_meta.ts_ > read_ts` 时沿 `undo_link` 往回走，每步把 log 塞进结果，直到 `undo_log->ts_ <= read_ts` 收工；`prev_version_` 走完还没命中就 `nullopt`（典型是别人未提交的 insert）。
  - `GetUndoLogOptional` 返回空也 `nullopt`——链被 GC 断了就当看不见，不能猜。
  - 返回的 vector 是"从新到旧"，`ReconstructTuple` 注释里写明 front 先应用，也就是先撤最新一层、逐层退回旧版本。
- **易错点**：`read_ts` 必须用 `txn->GetReadTs()`，不能用 `GetTransactionTempTs()`。临时时间戳是 `txn_id_`（`TXN_START_ID = 1LL << 62` 起跳），比任何已提交的提交时间戳都大，混用会让 `base_meta.ts_ <= read_ts` 恒真，快照读直接退化成读最新版本。
@@END
@@ENTRY
@@LINE 3099
@@ANCHOR `Next`（`:170-...`）就是按 `cursor_` 切片输出：
**📖 代码解读**

- **做什么**：先用索引拿到一批 RID，再回表做和顺序扫描一样的可见性判定。
- **逐行**：
  - `plan_->pred_keys_.empty()` 走全索引扫描，`index_info_->index_type_ != IndexType::BPlusTreeIndex` 时直接 `throw NotImplementedException`——哈希索引无序，做不了全扫。
  - 多列索引且 `pred_keys_.size() == key_count` 时拼成一个复合键 `Tuple` 一次性 `ScanKey`，否则逐个 `pred_keys_` 扫、再用 `std::unordered_set<RID> seen` 去重。
  - 回表用原子的 `GetTupleAndUndoLink`，可见性判定和 SeqScan 一模一样：自己的写 / `CollectUndoLogs` + `ReconstructTuple`。
  - `index_keys` 非空时还要 `IsTupleContentEqual(index_keys[entry_idx], visible_key)`：墓碑索引加 MVCC 会留下"指向已被改掉的旧 key"的条目，只有重建出来的元组的键真的等于索引键，这条 RID 才算数。
  - `visible_tuple->SetRid(rid)` 显式补 RID，`Next` 里才能靠 `tuples_[cursor_].GetRid()` 填 `rid_batch`。
- **易错点**：最容易漏的是那条 `IsTupleContentEqual` 校验。索引里有这个 key 的条目，不代表元组当前版本的 key 就是它——Update 走的是"删旧键 + 插新键"，而删是墓碑、旧条目可能还在。漏掉这步，索引扫描会返回键对不上的行。
@@END
@@ENTRY
@@LINE 3109
@@ANCHOR **要点**：
@@EXTRA }
**📖 代码解读**

- **做什么**：按 `cursor_` 把 `Init()` 里已经算好的 `tuples_` 切片搬运出去。
- **逐行**：
  - `cursor_` 是 `size_t cursor_{0}`，`Init()` 里归零，`Next` 里只增不减。
  - 结束条件是 `cursor_ < tuples_.size()`，不是"这一批没攒到东西"；`return !tuple_batch->empty()` 只负责把"空批"表达成 `false`。
  - `rid_batch->push_back(tuples_[cursor_].GetRid())` 用的是前面 `SetRid` 埋进去的值，不是索引 `ScanKey` 返回的那批 RID 变量。
- **易错点**：这段读起来像流式，实际是全物化——`Init` 已经把整张结果表算完，`Next` 只是搬运，所以 `IndexScanExecutor::Init` 的耗时跟结果量成正比，`LIMIT 1` 也省不下来。【照】那版更极端：一个 `index_scan_finish_` 布尔，`for (auto &tmp_rid : rids_)` 循环里反复覆盖同一条 `*tuple`，最终只吐出最后一条 RID，多匹配的索引点查会丢结果。
@@END
@@ENTRY
@@LINE 3164
@@ANCHOR **"RID 复用"是 MVCC + 索引结合后的必要设计**：删除在 MVCC 下只是"打删除标记 + 保留索引项"（第 8 章 8.5.3），所以再插入同一个主键时，索引里已经有旧条目了。若不复用 RID 而直接插新条目，索引就会同时存在两个指向同一 key 的项（一个已删、一个有效），需要额外机制去区分。
**📖 代码解读**

- **做什么**：插入一条元组要做的四件事：主键冲突检测、RID 复用、写表、建索引。
- **逐行**：
  - `find_reusable_rid` 是定义在 `Next` 里的 lambda，对每个索引先 `KeyFromTuple` 造键、`ScanKey` 拿候选 RID。
  - 候选拿到后还要 `GetTupleAndUndoLink` 取 base tuple，逐列比 `index_info->index_->GetKeyAttrs()` 的键列是否真相等——索引里可能存在指向旧 key 的历史条目，那是历史不是冲突。
  - 有主键索引时：`meta.ts_ == txn->GetTransactionTempTs()` 且 `is_deleted_` 说明"我自己删的"，直接复用；`meta.ts_ > txn->GetReadTs()` 是别人更新后的更新版本，`taint`；已提交且未删就是主键已存在，`taint`。
  - 没有主键索引时，唯一索引指向"已提交的删除"也能复用（`meta.ts_ <= txn->GetReadTs() && meta.is_deleted_`），否则重复插入会被历史条目挡住。
  - 复用路径走 `GenerateNewUndoLog` / `GenerateUpdatedUndoLog` 加 `UpdateTupleAndUndoLink`；非复用路径直接 `TableHeap::InsertTuple(TupleMeta{txn->GetTransactionTempTs(), false}, ...)`。
  - 每个索引都要 `InsertEntry`，但只有主键索引的失败会被当成错误。
- **易错点**：这块有个结构性问题——**冲突检查在 `index_->ScanKey` 里、冲突处理在 `index_->InsertEntry` 里，中间夹着 `TableHeap::InsertTuple` 或 `UpdateTupleAndUndoLink`，两次索引操作各自独立加锁**。两个事务同时对同一主键插入，都可能先看到"没冲突"，然后一个先插、另一个再插才发现。而且兜底只对主键生效：`if (!InsertEntry(...) && is_primary_key_)` 才 `taint`，非主键的唯一索引插入失败会被静默丢掉，只留在表堆里。
@@END
@@ENTRY
@@LINE 3178
@@ANCHOR `SetTainted()` 把事务标成 `TAINTED`，随后由外层（`BustubInstance::ExecuteSql`）调用 `TransactionManager::Abort` 完成回滚。
**📖 代码解读**

- **做什么**：把"冲突"同时表达成"事务被污染"和"抛异常"，三个写执行器各复制了一份同签名的 lambda。
- **逐行**：
  - `transaction->SetTainted()` 把状态从 `RUNNING` 改成 `TAINTED`（`transaction_manager_impl.cpp:116`）。
  - `throw ExecutionException(message)` 往上抛，`ExecutionException` 继承自 `bustub::Exception`。
  - 顺序不能反：`SetTainted` 内部如果发现当前不是 `RUNNING` 会直接 `std::terminate()`，所以同一事务被污染两次会打死进程。
  - Insert / Delete / Update 三处的 lambda 签名字节级一致，都是 `[](Transaction *transaction, const std::string &message) -> void`。
- **易错点**：只 `throw` 不 `SetTainted`，外层 `BusTubInstance::ExecuteSql` 的 `catch (bustub::Exception &ex)` 照样会调 `txn_manager_->Abort(txn)`（`bustub_instance.cpp:370-371`），所以"不回滚"这个说法不准确；真正丢的是事务状态——`test/txn/txn_common.h` 的 `ExecuteTxnTainted` 会断言 `GetTransactionState() == TAINTED`，并打印 "you should both SetTainted + throw ExecutionException"。
@@END
@@ENTRY
@@LINE 3216
@@ANCHOR **把所有行先收集起来**的原因写在注释里（`:126-127`）：
**📖 代码解读**

- **做什么**：第一段，先把"要改哪些行、改成什么、原来是什么"全部收集进 `rows`。
- **逐行**：
  - `struct UpdateRow` 定义在 `Next` 函数体内部，是局部类型，只在这一次调用里用；五个成员等于把现场完整冻结：`rid` / `base_tuple` / `base_meta` / `old_link` / `target_tuple`。
  - `target_tuple.SetRid(child_rids[i])` 把 RID 带进新元组，后面的 `KeyFromTuple` 和 `AppendWriteSet` 都要用它。
  - `base_meta.ts_ != txn->GetTransactionTempTs() && base_meta.ts_ > txn->GetReadTs()` 判写写冲突，别人改过且比我的快照新就 `taint`。
  - `base_meta.ts_ == txn->GetTransactionTempTs() && base_meta.is_deleted_` 是"自己删了又更新"，`taint`；`base_meta.ts_ != txn->GetTransactionTempTs() && base_meta.is_deleted_` 是"别人删了"，安静 `continue`。
- **易错点**：`rows` 是整批收集，所以 `UPDATE t SET ...` 作用于大表时就是一次全表物化。另外 `const auto count = std::min(child_tuples.size(), child_rids.size());` 别删——子执行器两个出参长度不一致时（连接类会），少了这句就会越界读 `child_rids[i]`。
@@END
@@ENTRY
@@LINE 3235
@@ANCHOR ### 第三段：生成 undo log 并原子写回（`:138-173`）
**📖 代码解读**

- **做什么**：第二段，在动任何一行数据之前，先把所有"键会变"的旧索引项删干净。
- **逐行**：
  - `same_key(row.base_tuple, row.target_tuple, *index_info)` 按 `index_info.index_->GetKeyAttrs()` 指定的列逐列比，键没变就完全不动索引，`NULL` 与 `NULL` 视为相等、`NULL` 与非 `NULL` 不等。
  - `DeleteEntry(old_key, row.rid, txn)` 传旧键加同一个 RID，第三个参数 txn 在 `BPlusTreeIndex` 里会被丢掉（适配层不需要事务）。
  - 这一整段跑完了，第三段才开始 `InsertEntry`——两段之间没有交叉。
- **易错点**：顺序是这段的全部意义。按行"先删旧键再插新键"时，`UPDATE t SET id = id + 1` 会在唯一索引上中途撞车（第 2 行变 2 的时候第 1 行还占着 2）；必须"先全删、后全插"。代价是中间存在一个窗口：旧键已经没了、新键还没进去，此时另一个事务用索引查这个键会查不到，读到的是"索引里没这个键"而不是"等一等"。
@@END
@@ENTRY
@@LINE 3278
@@ANCHOR **注意更新是"原地改元组（`UpdateTupleInPlace`）"而不是"删旧插新"**：`UpdateTupleAndUndoLink` 传入的是 `TupleMeta{临时时间戳, false}` + 新元组内容，也就是在同一个 `RID` 上覆盖。这与某些教材的 MVCC 实现（写新版本到新位置）不同——**代价是旧快照必须靠 undo log 重建（这也正是 undo log 存在的意义）**。
**📖 代码解读**

- **做什么**：第三段，逐行生成 undo log、原子写回元组、记写集、补新索引键。
- **逐行**：
  - `new_link` 先初始化为 `row.old_link`，只有走 `GenerateNewUndoLog` 分支才被替换。
  - `row.base_meta.ts_ == txn->GetTransactionTempTs()` 说明本事务已经改过这一行；若 `old_link->prev_txn_ == txn->GetTransactionId()` 就 `ModifyUndoLog(prev_log_idx_, GenerateUpdatedUndoLog(...))`，保留最老的原始值、只把新改的列并进去。
  - 否则新开一条 `GenerateNewUndoLog`，`ts` 记的是 `row.base_meta.ts_`（被改版本的提交时间戳），`prev_version` 指向旧链头。
  - `UpdateTupleAndUndoLink(...)` 是"换元组内容 + 换版本链头"的原子操作，内部一次页写锁跑完 check 谓词、`UpdateTupleInPlaceWithLockAcquired`、`UpdateUndoLink`。
  - check 谓词是 CAS：`meta.ts_ == expected_ts`，`expected_ts` 是第一段读到的时间戳；返回 false 就说明有人在我收集期间动过，`taint`。
  - `AppendWriteSet` 之后才 `InsertEntry` 新键，顺序不能换，只有元组已就位新索引项才指向正确版本。
- **易错点**：`TupleMeta{txn->GetTransactionTempTs(), false}` 里的 `false` 是"没删"，所以 Update 是原地覆盖、RID 不变。这跟 `table_heap.cpp` 里 `UpdateTupleInPlace` 的注释"Should NOT be used in project 3, implement it as delete and insert"是矛盾的——【主】就是原地改加 undo log 重建旧版本（第 8 章 `txn_executor_test.cpp` 有 `TableHeapEntryNoMoreThan(..., 1)` 这类断言，删+插会变成两个条目）。
@@END
@@ENTRY
@@LINE 3325
@@ANCHOR **两个要点**：
**📖 代码解读**

- **做什么**：只改 `TupleMeta`，把 `is_deleted_` 置真，元组内容原样留着给旧快照重建用。
- **逐行**：
  - `if (meta.ts_ != temp_ts && meta.ts_ > read_ts) taint` 是第一道冲突闸；`if (meta.is_deleted_) continue;` 让删除幂等，所以 `DELETE FROM t` 重复执行不会重复计数。
  - `meta.ts_ == temp_ts` 分支里 `GenerateUpdatedUndoLog(&table_info_->schema_, &tuple, nullptr, log)` 把 `target_tuple` 传 `nullptr`——按 `GenerateNewUndoLog` 的约定，`nullptr` 表示删除。
  - 否则 `GenerateNewUndoLog(..., nullptr, meta.ts_, old_link.value_or(UndoLink{}))` 新建一条删除语义的 log。
  - `UpdateTupleAndUndoLink(..., TupleMeta{temp_ts, true}, tuple, check)` 里传进去的 `tuple` 还是原来那条内容，字面上一字节没变，变的只有 meta。
  - check 比 Update 多一个条件：`current_meta.ts_ == expected_ts && !current_meta.is_deleted_`，防止把一个刚被别人删掉的槽位再删一次。
- **易错点**：整个函数里没有一个 `DeleteEntry`。这和 `UpdateExecutor` 形成对照——Update 键变了所以删索引项，Delete 键没变所以不删；`IndexScanExecutor` 那句 `IsTupleContentEqual` 校验就是为"索引里留着旧条目"准备的。给 Delete 补上 `DeleteEntry` 会破坏 Insert 的 RID 复用链路（`find_reusable_rid` 正是靠 `ScanKey` 找到已删元组的旧条目来拿 RID 的）。
@@END
@@ENTRY
@@LINE 3368
@@ANCHOR 时间复杂度 O(|L| × |R|)，只在"右表很小"或"没有等值条件"时才合适（等值条件会被优化器改写成 `HashJoin`，见第 7 章）。
**📖 代码解读**

- **做什么**：最朴素的双循环连接，`Init` 里把两侧拉干后一次算完全部结果。
- **逐行**：
  - `left_executor_->Init(); right_executor_->Init();` 各调一次，之后靠内存里的 `right_tuples` 反复用；不是【照】那种"每换一个左元组就 `right_executor_->Init()` 重置右表"。
  - `DrainExecutor` 用 `executor->Next(&batch, &rid_batch, BUSTUB_BATCH_SIZE)` 循环拉，每批 append 进一个 vector；这个函数在两个连接文件里各有一份拷贝。
  - join 条件必须用 `plan_->Predicate()->EvaluateJoin(&left_tuple, left_schema, &right_tuple, right_schema)`，不是 `Evaluate`，因为它需要两个 schema、两个元组。
  - `qualifies = !value.IsNull() && value.GetAs<bool>()`：谓词结果是 NULL 就当不匹配，不能把 NULL 当 false 继续传。
  - 左连接补 NULL 靠 `MakeJoinedTuple(left, left_schema, nullptr, right_schema, ...)`，里面用 `ValueFactory::GetNullValueByType(right_schema.GetColumn(i).GetType())` 按列类型逐列造 NULL。
- **易错点**：`MakeJoinedTuple` 的列顺序是"左表全部列 + 右表全部列"，必须和 `plan_->OutputSchema()` 一致。另外构造函数里对非 LEFT/INNER 直接 `throw NotImplementedException`，所以右连接是建树时就炸，而不是在 `Next` 里返回错误——调 `ExecutorFactory::CreateExecutor` 时不会先给你个执行器再报错。
@@END
@@ENTRY
@@LINE 3397
@@ANCHOR **要点**：
@@EXTRA }
**📖 代码解读**

- **做什么**：右表建哈希表（build 侧），左表逐条探测（probe 侧）。
- **逐行**：
  - `std::unordered_map<AggregateKey, std::vector<Tuple>> hash_table` 用的是 `AggregateKey`（`aggregation_plan.h:96`，成员是 `std::vector<Value> group_bys_`），不是 `SimpleHashTable`；重复键靠 value 是 vector 来存多行。
  - `BuildHashKey` 返回 `std::optional<AggregateKey>`，任一键表达式求值出 `IsNull()` 就返回 `nullopt`——NULL 键不入表。
  - `RightJoinKeyExpressions()` 建表、`LeftJoinKeyExpressions()` 探测；方向由 `HashJoinPlanNode` 定死，计划器负责让左右键表达式一一对应。
  - `std::hash<AggregateKey>` 是特化的（`aggregation_plan.h:136`），逐个 `CombineHashes` 且跳过 NULL 值；`operator==` 用 `CompareExactlyEquals` 逐列比，NULL 只等于 NULL。
  - `matched` 标志决定左连接是否补 NULL 行，补的时候用 `MakeJoinedTuple(left_tuple, left_schema, nullptr, ...)`。
- **易错点**：左元组的键是 NULL 时（`BuildHashKey` 返回 `nullopt`）走的是同一条"没匹配"路径，左连接下会补一行 NULL——这符合 SQL 语义，别把它当异常处理。还有"构建侧固定是右表"是计划器约定，不是运行时按大小自适应选的；仓库里 `nlj_as_hash_join.cpp` 决定谁是左右孩子，第 7 章的基数估计改造就是在改这个选择。
@@END
@@ENTRY
@@LINE 3422
@@ANCHOR 它是 `OptimizeNLJAsIndexJoin` 规则改写出来的计划，**直接依赖 P2 的 B+ 树索引可用**——这也是为什么 `p3.13-nested-index-join.slt` 能通过，反过来证明了索引链路是通的。
**📖 代码解读**

- **做什么**：外层元组算出键，直接走内层索引点查，把 NLJ 的内层扫描换成索引查找。
- **逐行**：
  - 构造函数里 `GetTable(plan_->GetInnerTableOid())` 加 `GetIndex(plan_->GetIndexOid())` 拿到内表与索引元信息；`plan_` 是 `NestedIndexJoinPlanNode`，由优化器 `nlj_as_index_join.cpp` 从 NLJ 改写出来。
  - 外层用批式 `child_executor_->Next(&batch, &rid_batch, BUSTUB_BATCH_SIZE)` 拉干，这一步和另外两个连接完全一样，照样全物化。
  - `plan_->KeyPredicate()->Evaluate(&outer_tuple, outer_schema)` 算出单个键值，包成单列 `Tuple{std::vector<Value>{...}, &index_info_->key_schema_}`。
  - `index_info_->index_->ScanKey(key, &rids, exec_ctx_->GetTransaction())` 走的就是 P2 的 B+ 树（`BPlusTreeIndex`），拿到内表 RID。
  - 回表用 `table_info_->table_->GetTuple(rid)`，只判 `meta.is_deleted_`；`key_value.IsNull()` 时整段跳过，左连接下补 NULL。
- **易错点**：这是本章唯一一条**没做 MVCC 版本重建**的读取路径——没有 `CollectUndoLogs`、没有 `ReconstructTuple`，也没有 `IndexScanExecutor` 那种索引键回校。`p3.13-nested-index-join.slt` 全在一个事务里跑，看不出问题；一旦有长事务快照要读旧版本，内层返回的是最新版本而不是它该看到的版本。要修就得换成 `GetTupleAndUndoLink` 加 `CollectUndoLogs`，并补一次键校验。
@@END
@@ENTRY
@@LINE 3441
@@ANCHOR `InitCheckExecutor` 与 `TopNCheckExecutor` 是**只在检查模式下插入的包装器**（来自 sqllogictest 的 `check:` 选项）：
**📖 代码解读**

- **做什么**：按 `PlanType` 递归建执行器树，并在检查模式下往树里插包装器。
- **逐行**：
  - `auto check_options_set = exec_ctx->GetCheckOptions()->check_options_set_;` 一开始就取出来，后面 NLJ 和 TopN 两个 case 都用它做判断。
  - 每个有孩子的 PlanType 都先 `ExecutorFactory::CreateExecutor(exec_ctx, xxx_plan->GetChildPlan())` 再 `make_unique` 自己，`std::move(child)` 把所有权交下去——所以建树是后序遍历，`default: UNREACHABLE("Unsupported plan type.")` 兜住漏掉的类型。
  - `PlanType::NestedLoopJoin` 遇到 `CheckOption::ENABLE_NLJ_CHECK` 时，给左右孩子各套一层 `InitCheckExecutor`，再 `exec_ctx->AddCheckExecutor(left_check.get(), right_check.get())` 把裸指针记进上下文。
  - `PlanType::TopN` 里的接法更绕：先 `make_unique<TopNExecutor>(exec_ctx, topn_plan, nullptr)` 造一个没孩子的 TopN，再用它的裸指针造 `TopNCheckExecutor`，最后 `topn_executor->SetChildExecutor(std::move(check))` 回填孩子。
  - `PlanType::Sort` 落到 `ExternalMergeSortExecutor<2>`，模板参数 2 是 K 路归并的 K。
- **易错点**：TopN 那两个 `make_unique` 的顺序是刻意的——`TopNCheckExecutor` 要拿 `TopNExecutor*` 才能读 `GetNumInHeap()`，而 `TopNExecutor` 又要那个 check 当孩子，只能先造半成品再回填，写成一次性构造拿不到彼此的指针。`AddCheckExecutor` 存的是 `get()` 裸指针，树销毁后上下文里就是悬空的，只能在同一棵树的生存期内读。
@@END
