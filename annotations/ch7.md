@@ENTRY
@@LINE 4087
@@ANCHOR ```cpp
@@EXTRA   return OptimizeCustom(plan);
**📖 代码解读**

- **做什么**：优化器总入口。`force_starter_rule_` 为真时输入原始计划树、输出跑完 6 条 starter 规则的新计划树；为假就整包交给 `OptimizeCustom`。两条分支互斥，各自都是"每条规则吃上一轮的输出"。
- **逐行**：
  - `auto p = plan;` —— 我把入参拷进局部变量，后面每条都拿上一条的返回值。计划节点全不可变（immutable），规则只会 `CloneWithChildren` 造新树，所以这里不需要任何回滚/撤销逻辑。
  - `p = OptimizeMergeProjection(p);` —— 先删冗余投影；`MergeFilterNLJ` 必须排在 `NLJAsIndexJoin` 前面，因为后者只读 NLJ 自己的 `Predicate`，等值条件得先被搬进去。
  - `MergeFilterScan` 排在 `SeqScanAsIndexScan` 前面 —— 前者把 Filter 压进 `SeqScanPlanNode::filter_predicate_`，后者才拿得到候选谓词；没这一步就没有索引扫描。
  - 最后 `return OptimizeCustom(plan);` 传的是 `plan` 不是 `p`，两个分支完全独立。
- **前提与兜底（前提不满足会怎样）**：starter 线的每条规则都是"形状不匹配就 `return optimized_plan`"，一条不改也不影响正确性，只是计划差。
- **易错点**：starter 线里没有 `OptimizeNLJAsHashJoin`、没有 TopN、没有列裁剪，也没有列裁剪带来的 schema 变化 —— 全线 `output_schema_` 原样带过。所以 `set force_optimizer_starter_rule=yes` 的用例永远看不到 HashJoin/TopN；`p3.13-nested-index-join.slt` 就是靠这个开关才走到 `NestedIndexJoin`。
@@END

@@ENTRY
@@LINE 4103
@@ANCHOR **两条路径的区别与用途**：
**📖 代码解读**

- **做什么**：默认路径的编排。输入原始计划树，输出 8 条规则依次跑完的计划树；规则之间是串行流水线，每条规则内部自己再做一遍后序递归（post-order）。
- **逐行**：
  - 第 1、2 步合并投影、把 Filter 合进 NLJ，是在给第 3 步 `OptimizeNLJAsHashJoin` 备前提：那条规则只认"NLJ 自己带等值条件"，不看头顶的 Filter。
  - 第 4、5 步先 `OrderByAsIndexScan`（靠索引把 Sort 消掉）再 `SortLimitAsTopN`；顺序反了，"Limit 直接压 Sort"的形状就可能被前面的索引改写搅掉。
  - 第 6 步 `ColumnPruning` 排在 `MergeFilterScan` 前面，注释写了理由：此刻 Filter 还是独立节点、投影的孩子还是裸 SeqScan，这条规则才认得出来；谓词一旦合进 scan，它会看到 `filter_predicate_ != nullptr` 直接放弃。
  - 第 7、8 步收尾：先下推谓词、最后才换索引扫描（IndexScan 要读 `filter_predicate_`）。
- **前提与兜底**：顺序是硬编码的，没有定点迭代（fixpoint）；某条规则这轮没动手，就靠后面的规则兜底（例如 NLJ 转不成索引连接，还有 `OptimizeNLJAsHashJoin` 接住）。
- **易错点**：整条线里既没有 `OptimizeEliminateTrueFilter`，也没有 `OptimizeNLJAsIndexJoin` —— 后者只在 starter 分支被调用（`optimizer.cpp:47`），所以默认模式下压根不会出现 `NestedIndexJoin`。
@@END

@@ENTRY
@@LINE 4153
@@ANCHOR **判据是"投影是不是恒等映射 + 列名类型一致"**，两个条件都满足才删节点。仅列数相同是不够的（`SELECT b, a FROM t` 不能删）。
**📖 代码解读**

- **做什么**：输入 `Projection → child`，只有当投影是"恒等映射"、且列类型逐一相同时，输出"child 本身 + 把 `output_schema_` 换成投影的"——投影这一层被删掉，孩子的 schema 被顺带改名。列数或列序一变就不动。
- **逐行**：
  - 先 `for (child : GetChildren())` 递归孩子，再 `CloneWithChildren` 建新节点，原树一个指针都没改。
  - `std::equal(...)` 只比类型不比列名（源码里还留着 VARCHAR 长度的 TODO）；两侧列数不一样时，这个 4 迭代器版本直接返回 false，安全。
  - 恒等映射判据是 `GetTupleIdx() == 0 && GetColIdx() == idx`：`SELECT *`、以及 binder/聚合顺手插的重命名投影都是这个形状。
  - `plan->output_schema_ = std::make_shared<Schema>(projection_schema);` 在克隆出来的孩子上直接换 schema，把投影的列名/类型带下去。
- **前提与兜底**：`SELECT b, a FROM t`（列序变了）或 `SELECT a+1 FROM t`（有算术表达式）都不是恒等映射 → 不改写，Projection 保留，上层列序不会被打乱。
- **易错点**：它是纯"结构消除"，不看行数也不看代价；判据只看"位置 i 的列引用是不是指向孩子的第 i 列"，所以列数相同但列序换了绝对不许删。
@@END

@@ENTRY
@@LINE 4175
@@ANCHOR 辅助判定：
**📖 代码解读**

- **做什么**：输入 `Filter → NestedLoopJoin(谓词恒真)`，输出一个 NLJ：Filter 的条件搬进 NLJ 的 `Predicate`，Filter 这一层消失。输出 schema 用 `filter_plan.output_schema_`（和 NLJ 一样，左右列宽度不变）。
- **逐行**：
  - 前提是 `IsPredicateTrue(nlj_plan.Predicate())` —— planner 做笛卡尔积时给的 NLJ 谓词是常量 true。NLJ 若已经带连接条件，硬塞新谓词会把原条件覆盖掉、丢语义，所以只在恒真时合并。
  - `RewriteExpressionForJoin(pred, 左宽, 右宽)` 是关键一步：Filter 里的列号是"左右拼在一起"的全局列号，进 NLJ 必须改成"相对左孩子/右孩子"的 tuple 号 + 列号。
  - 列号 < 左宽 → `tuple_idx=0`、列号不变；否则 → `tuple_idx=1`、列号减去左宽；两者都不满足就抛 `bustub::Exception("col_idx not in range")`。
- **前提与兜底**：NLJ 谓词不是常量 true，或孩子根本不是 NLJ → 原样返回，Filter 留在树上按普通 Filter 执行；结果仍然对，只是慢。
- **易错点**：`RewriteExpressionForJoin` 开头有 `BUSTUB_ENSURE(tuple_idx == 0, ...)`，意思是"到这一步为止所有列引用都必须是 0 号 tuple"；谁要是提前写了 `#1.x`，这里会直接炸。函数是递归克隆（`CloneWithChildren`），不改共享的表达式对象。
@@END

@@ENTRY
@@LINE 4187
@@ANCHOR 即"谓词是不是字面量 `true`"。这个条件保证了合并是**无害**的（NLJ 原本没有自己的连接条件，Filter 的条件可以直接搬过去）。
**📖 代码解读**

- **做什么**：一个小判定函数，不涉及计划树改写。它被两处用：`OptimizeMergeFilterNLJ` 判 NLJ 是不是"没有连接条件"，`OptimizeEliminateTrueFilter` 判整个 Filter 能不能删。
- **逐行**：
  - `dynamic_cast<const ConstantValueExpression *>(expr.get())` 成功 → `val_.CastAs(TypeId::BOOLEAN).GetAs<bool>()`，所以 `1`、`'true'` 这种能转布尔的常量也会被认定为 true。
  - 不是常量表达式就直接 `return false`，不做任何表达式化简。
- **前提与兜底（前提不满足会怎样）**：返回 `false` 只代表"我证明不了它恒真"，不代表"它是假的"。两个调用方都按最保守的方式处理：不改写、把节点原样留着。
- **易错点**：`GetAs<bool>` 遇到 NULL 常量的行为我没实测，代码里也没有 NULL 分支，所以别把 `IsPredicateTrue == false` 当作"谓词恒假"去删节点 —— 那是两码事。
@@END

@@ENTRY
@@LINE 4243
@@ANCHOR `MatchIndex(table_name, key_col_idx)`（声明在 `optimizer.h:63`）在 `catalog_` 里查这张表是否有以该列为键的索引，命中就返回 `(index_oid, index_name)`。
**📖 代码解读**

- **做什么**：输入 `NLJ(左, 右)`，谓词是单个等值比较、右侧是裸 SeqScan → 输出 `NestedIndexJoin(左, 内层=右, index_oid)`，NLJ 这一层被换掉；schema 沿用 `nlj_plan.output_schema_`，左列++右列的宽度不变。
- **逐行**：
  - 只认 `ComparisonExpression` + `Equal`：`>`、`<` 不能用索引点查，直接放弃。
  - 两边都必须是 `ColumnValueExpression`（列 = 列）；"列 = 常量"那种点查归 `SeqScanAsIndexScan` 管。
  - 右孩子必须是 `SeqScan`；`MatchIndex(右表名, 内层列号)` 内部要求 `GetKeyAttrs() == {该列}`，也就是**单列索引**才命中，复合索引在这儿匹配不上。
  - 命中后把 key 重建为 `tuple_idx = 0` 的列引用（`left_expr_tuple_0`/`right_expr_tuple_0`），因为 NestedIndexJoin 是拿外层元组的值去查内层索引。
  - 后面还有一段对称分支处理 `#1 = #0`（内层写在等号左边），此时内层 key 换成另一个表达式，内外层角色随之对调。
- **前提与兜底**：右孩子不是 SeqScan / 该列没索引 / 谓词不是等值 → 原样返回；后面还有 `OptimizeNLJAsHashJoin` 兜底把它变成 HashJoin。
- **易错点**：这条规则只在 starter 分支被调用（`optimizer.cpp:47`），`OptimizeCustom` 里没有它，所以默认路径下不会出现 `NestedIndexJoin`；`p3.13-nested-index-join.slt` 是靠 `set force_optimizer_starter_rule=yes` 才走通的。
@@END

@@ENTRY
@@LINE 4262
@@ANCHOR ---
@@EXTRA     return optimized_plan->children_[0];        // 直接把 Filter 节点摘掉
**📖 代码解读**

- **做什么**：输入 `Filter(谓词恒真) → child`，输出 `child` 本身，Filter 这一层被摘掉。Filter 本来就不改 schema，所以输出 schema 就是孩子的 schema，上层列引用不用动。
- **逐行**：
  - 先递归孩子、再 `CloneWithChildren` 造新节点；`return optimized_plan->children_[0];` 返回的是**克隆出来的那个孩子**，不是原树的节点。
  - 判定只有 `IsPredicateTrue(filter_plan.GetPredicate())` 一条，没有别的条件；另外有 `BUSTUB_ASSERT(children_.size() == 1)` 兜住"Filter 只能有一个孩子"。
- **前提与兜底**：谓词不是字面量 true → 返回原 Filter，什么都不替换（这条规则没有任何"儿子退化"的副作用）。
- **易错点**：它在当前编排里**没人调用** —— `OptimizeCustom` 和 starter 序列都没列它，src 里 grep 只有头文件声明、定义和它自己的递归调用；属于"写好了没接上"。另外提一句：这条解读锚定的 `---` 紧跟在 §7.6 那个 4 行代码块之后、位于 `## 7.6 OptimizeEliminateTrueFilter` 与 `## 7.7` 之间。
@@END

@@ENTRY
@@LINE 4293
@@ANCHOR **两个限制很关键**：
**📖 代码解读**

- **做什么**：输入 `Sort(child = 无谓词 SeqScan)`，若排序列正好等于某个索引的键（顺序也要一样）→ 输出 `IndexScan`（不带谓词、不带 filter），Sort 这一层被"索引本身就是有序的"这个事实消掉；schema 沿用 `optimized_plan->output_schema_`。
- **逐行**：
  - `order_type != ASC && != DEFAULT` 就 `return optimized_plan` —— 遇到 `DESC` 直接放弃：B+ 树叶链是升序的，反向遍历当前 `IndexIterator` 不支持。
  - 每个 order by 表达式必须 `dynamic_cast` 成功为 `ColumnValueExpression`；`ORDER BY a+b` 这种表达式排序放弃。
  - `order_by_column_ids == columns` 是**完全相等**：`ORDER BY a, b` 必须正好对应索引键 `(a, b)`，`(b, a)` 不行；`ORDER BY a` 配索引 `(a,b)` 这种前缀匹配也没做。
  - 改写产物只带 `output_schema_ + table_oid_ + index_oid_`，谓词为空。
- **前提与兜底**：降序 / 非列引用 / 索引键顺序不一致 / 孩子不是裸 SeqScan → 原样返回，Sort 保留（这条规则不往孩子里插过滤，纯靠索引顺序换掉排序）。
- **易错点**：它只看 `GetKeyAttrs()`，**没有检查索引类型**；哈希索引的遍历顺序不保证是键序，这点我只按代码事实记着，没有实测。
@@END

@@ENTRY
@@LINE 4315
@@ANCHOR **`Sort + Limit` → `TopN`** 是本章最直接带来性能收益的规则：内存从 O(全部输入) 降到 O(n)（见 6.5）。
**📖 代码解读**

- **做什么**：输入 `Limit → Sort → child`，输出 `TopN(child)`：Sort 和 Limit 两层合成一层，Sort 直接从事里消失；`output_schema_` 用 limit 的（和 sort 的本来就一样）。
- **逐行**：
  - 前提是"Limit 的孩子恰好是 Sort"；构造 `TopNPlanNode(limit_plan.output_schema_, sort_plan.GetChildPlan(), sort_plan.GetOrderBy(), limit_plan.GetLimit())` —— 排序键/方向照抄，n 当堆大小，child 上提一层。
  - 执行器侧只需维持一个 size-n 的堆，不用物化整份有序结果，内存从 O(全部输入) 降到 O(n)。
- **前提与兜底**：Limit 的孩子不是 Sort（中间夹了 Projection/Filter/Join 等）→ 原样返回，Sort 和 Limit 各干各的，结果不变、只是多花内存和时间。
- **易错点**：它和 `OrderByAsIndexScan` 的先后很关键——先让索引把能消的 Sort 消掉，剩下的"Sort + Limit"才轮到 TopN；反过来先做 TopN，索引就再也没机会吃这个排序了。planner 若在 LIMIT 与 ORDER BY 之间插了一层 Projection，这条也匹配不上。
@@END

@@ENTRY
@@LINE 4336
@@ANCHOR 下推之后，`SeqScanExecutor` 会在扫描循环里直接求值 `plan_->filter_predicate_`（`seq_scan_executor.cpp:78-83`），**并且把它登记为扫描谓词**用于可串行化校验（`:84-86`）。
**📖 代码解读**

- **做什么**：输入 `Filter → SeqScan(filter_predicate_ == nullptr)`，输出一个 `SeqScan`：谓词被塞进 `filter_predicate_`，Filter 这层消失；`output_schema_` 用 filter 的（= 整表 schema，所以谓词里的列号不用重写）。
- **逐行**：
  - 前提是 `seq_scan_plan.filter_predicate_ == nullptr` —— 一个 scan 只挂一个谓词，已经有谓词就放弃，免得把原条件冲掉。
  - 新节点只搬三样：schema、`table_oid_`、`table_name_`，外加谓词；其余字段（索引信息等）本来也没有。
- **前提与兜底**：孩子带谓词 / 孩子不是 `SeqScan`（IndexScan、Join、子查询）→ 不改写，Filter 留在原地执行，语义不变。
- **易错点**：这一步是索引扫描的**前置条件**——`OptimizeSeqScanAsIndexScan` 只读 `filter_predicate_`，谓词没下推下去它连候选都拿不到；下推的谓词还会被 `SeqScanExecutor` 登记成扫描谓词，参与可串行化校验（P4 会看这个）。
@@END

@@ENTRY
@@LINE 4371
@@ANCHOR **为什么"带谓词就放弃"？** 注释（`:69-71`）解释了：谓词里的列号是**按完整 schema 索引**的，一旦把 scan 的输出 schema 压缩了，谓词里的列号就失效了。要支持就得同时重写谓词，风险高，所以保守放弃。
**📖 代码解读**

- **做什么**：规则骨架。输入 `Projection → child`，只认"孩子是裸 SeqScan"这一种形状；输出还是 `Projection → SeqScan`，但**孩子**那层的 schema 会被裁窄，投影自己的输出 schema 不动。
- **逐行**：
  - `for (child : GetChildren()) ... CloneWithChildren(...)`：后序递归 + 造新节点，这就是"不可变重写"——每条规则产出新树，原树我一个指针都不改。
  - `BUSTUB_ENSURE(children_.size() == 1, "Projection with multiple children?? That's weird!")`：投影只会有一个孩子，多孩子就是 bug。
  - `if (seq_scan_plan.filter_predicate_ != nullptr) return optimized_plan;` —— 带谓词就放弃。
- **前提与兜底**：孩子不是 SeqScan（IndexScan / Join / 另一层 Projection）→ 这条规则整块跳过，原计划原样返回。
- **易错点**：为什么"带谓词就放弃"：谓词里的列号是按完整 schema 编的，我把 scan 输出 schema 压窄之后那些列号就错位了；要支持就得同时重写谓词，风险大，所以我只挑最干净的形状。这段只是骨架，列收集与重映射在下一段。
@@END

@@ENTRY
@@LINE 4419
@@ANCHOR ### 7.10.2 三个关键约束（都很保守，但都是必要的）
**📖 代码解读**

- **做什么**：接上一段，把"上层真正要用的列"收成 `used_cols`，过完三道检查后输出 `Projection(重映射后的列引用) → SeqScan(裁剪后的 schema)`。改的是孩子的输出 schema，投影的值和输出 schema 都不变。
- **逐行**：
  - `can_prune`：每个投影表达式都必须是绑定到 child（`tuple_idx == 0`）的顶层列引用，碰到算术、常量、越界列号就放弃——我不从表达式树里反推"用了哪些列"，因为推不准。
  - 两个空跑检查：`used_cols.empty()`（一列都没用到，形状不对）、`used_cols.size() == child_column_cnt`（一列都没裁掉，白改）。
  - `is_prefix`：留下的列必须恰好是 `{0,1,…,k-1}`。这条限制来自本 fork 的执行器现实：`SeqScan` 吐的是整表元组，`ColumnValueExpression` 的列号同时被当元组偏移用，保留非前缀列会读到别的字段，所以只敢裁尾部列。
  - `old_to_new` 把投影表达式重映射到压缩后的列号，再用 `pruned_schema` 重建 SeqScan（filter 传 `nullptr`）。
- **前提与兜底**：上面任何一条不过 → `return optimized_plan`，投影和扫描都按原样走；宁可少优化一次，不敢改错列号。
- **易错点**：这是本章唯一会改"孩子输出 schema"的规则，改完必须同步改所有引用这些列号的表达式（这里就是投影表达式本身），漏一处就是静默读错值。
@@END

@@ENTRY
@@LINE 4489
@@ANCHOR ### 7.11.2 缺陷定位：`index-scan-hash.slt:158` 失败
**📖 代码解读**

- **做什么**：输入 `SeqScan(带 filter_predicate_)`，输出 `IndexScan(output_schema_ 不变, pred_keys=等值键, filter_predicate_ 原样留着当残余谓词)`：SeqScan 这一层被换成索引扫描，输出列数和列序一点没变。
- **逐行**：
  - 没谓词直接返回；`ExtractIndexCandidate` 从谓词里抽等值条件（AND 里有一个就够，OR 要求每个分支都是同一列上的等值）。
  - 遍历**这张表的所有索引**，逐列拿 `key_attrs` 去和候选等值对齐；`key_attrs.size() > 1 && matching_keys.size() != 1` 是防"同一列好几个等值"喂给复合索引。
  - `if (!matches && saw_prefix_gap) { matches = true; pred_keys.clear(); }` —— 前缀中断时退化成"整棵索引扫 + 残余谓词"。
  - `matches` 就 `return IndexScanPlanNode(...)`，原谓词整块挂在索引扫描上继续过滤。
- **前提与兜底**：抽不出等值（`>`、函数调用、常量=列以外的形状）/ 没有索引匹配 → 返回原 SeqScan，谓词照样生效（结果对，只是没走索引）。
- **易错点（这条规则的问题就在这）**：它**只看"能不能用索引"，从不看"划不划算"**——索引挂得上就换，从没把"索引扫描 + 回表 + 残余过滤"跟纯顺序扫描比一下代价（手里明明有 `EstimatedDistinctCount` 也没用上），低选择性的列上也可能被换成索引扫描；另外它没检查 `index_type_`。我顺手核了当前 src：`seqscan_as_indexscan.cpp` 现在多了一段"单列索引 + 跨列等值谓词不走索引"的守卫，doc 这段是修复前的快照，要下结论请以 src 为准。
@@END

@@ENTRY
@@LINE 4548
@@ANCHOR 头文件注释自己承认了局限：
**📖 代码解读**

- **做什么**：估一张表有多少行。输入只有表名字符串，输出 `std::optional<size_t>`；实现就是"看名字猜规模"：`_1m` → 100 万、`_100k` → 10 万，一路到 `_100` → 100。
- **逐行**：
  - `StringUtil::EndsWith(table_name, "_1m")` 一个个比后缀，命中就 `std::make_optional(...)` 立刻返回。
  - 全都不中返回 `std::nullopt` —— 用 optional 而不是 0，是为了让调用方自己去决定"估不出来"怎么办，而不是被一个假的 0 行骗。
- **前提与局限**：表名不带这些后缀（用户表 `t1`、`test_simple_seq_2`）就永远估不出来；就算命中也只是"名字暗示的规模"，跟表里真实有多少行无关——它不是统计信息，是命名约定。
- **易错点**：这一版是死代码（src 里只有声明和定义，没有任何调用者），所以估错也没人受害；它现在退化成了 §7.12.2 新实现里的"回退分支"，只在表不存在或 `enable_statistics=false` 时才会被走到。
@@END

@@ENTRY
@@LINE 4576
@@ANCHOR > 为什么必须挂在 `TableHeap`：`TableGenerator`（mock 表）也直接调用 `TableHeap::InsertTuple`，不经过执行器；
**📖 代码解读**

- **做什么**：这不是规则，是"统计怎么接进引擎"的接线图。建表时造一个 `TableStatistics`，与 `TableInfo` 共享同一个 `shared_ptr`，再以回调形式挂到 `TableHeap` 上；此后每次物理插入顺带更新统计。
- **逐行**：
  - `std::make_shared<TableStatistics>(schema)` 按列数为每列建 HLL（`catalog.h:162`），同一个 `shared_ptr` 也传进 `TableInfo`（`catalog.h:184`），所以这个回调不会变成悬垂引用。
  - `table->SetLogManager(log_manager_)` 是原有 WAL；`SetStatisticsSink([statistics](const Tuple &t){ statistics->OnTupleInserted(t); })` 是新加的统计回调，lambda 捕获 `shared_ptr`；`enable_statistics` 为 false 时干脆不挂，方便回到旧行为做对照。
  - `TableHeap::InsertTuple` 末尾（`page_guard.Drop()` 之后、页闩已释放）触发 sink（`table_heap.cpp:127-128`），不在持页闩时去拿统计锁，避免锁序反转。
- **前提与兜底**：为什么挂表堆而不是执行器——mock 表由 `TableGenerator` 直接调 `TableHeap::InsertTuple`，不经过执行器；挂执行器会漏掉整类表。
- **易错点**：这个机制只统计**物理插入**：删除不回退行数、更新不重算被覆盖列的 distinct（HLL 不可减），所以是典型的 stale stats，行数只会偏高，代价模型接受这种高估。
@@END

@@ENTRY
@@LINE 4591
@@ANCHOR 另外新增两个估算入口：
**📖 代码解读**

- **做什么**：同一个入口换成"先读真统计、读不到才回退"。输入表名，输出行数：`TableInfo::statistics_->GetRowCount()` 是插入时原子累加出来的**精确行数**；每列 distinct 由 P0 的 HLL 估（新入口 `EstimatedDistinctCount`）。
- **逐行**：
  - `catalog_.GetTable(table_name)` 拿 `TableInfo`；`statistics_ != nullptr` 就 `GetRowCount()`。表不存在、或 `enable_statistics=false`（统计没挂上）时才落到旧的后缀启发式。
  - 我核了 src：实现还多一条——统计对象在、行数为 0 时直接返回 0（"表是空的"是可靠信息），不拿名字去猜。
  - 配套的 `EstimatedPlanCardinality` 沿计划树折算行数：`SeqScan`/`IndexScan` 查表统计（IndexScan 再 ×0.1）、`Filter` ×0.5、`Limit` 取 min、`Projection` 透传、`Values` 数行数。
- **前提与兜底（关键）**：**mock 表必须走 `GetSizeOf(&mock_scan)`**（`optimizer.cpp:162`）—— `__mock_*` 的数据由 `MockScanExecutor` 运行时现场生成、表堆里是空的，读表统计只会得到 0 行；估不到 0 才回退去问表名后缀。
- **易错点**：行数只增不减（删除不回退），所以这里的基数会偏高；NDV 那条路（HLL）已经接好了，但当前只有行数真正参与代价判断（下一段的换边），NDV 还只是保留能力。
@@END

@@ENTRY
@@LINE 4617
@@ANCHOR 实测（`__mock_table_123` 3 行 ⨝ `__mock_t5_1m` 100 万行，同样的 SQL、同一二进制，只切 `BUSTUB_DISABLE_STATISTICS`）：
**📖 代码解读**

- **做什么**：输入的是"已经确定能变成 HashJoin 的 NLJ"（等值键在上一步拆好了）；在真建 HashJoin 之前比一下两侧基数，右孩子远大于左孩子（> 8 倍）且是 INNER join、无残余谓词时，输出 `Projection(列序还原) → HashJoin(新左=旧右, 新右=旧左)`，否则输出普通的 `HashJoin(旧左, 旧右)`。`HashJoinExecutor::Init` 拿**右孩子**整体物化成哈希表，所以哈希表要建在小表上。
- **逐行**：
  - `enable_statistics` 是总开关；`residual_terms.empty()` —— 残余谓词是按"左列 ++ 右列"的列序改写的，换边就得再改一遍，索性不换；`INNER` —— outer join 换边会改变 NULL 填充哪一侧。
  - `kBuildSideSwapRatio = 8`（`nlj_as_hash_join.cpp:163`）：左右规模相近时不折腾，差不到 8 倍就按原顺序走。
  - `swapped_schema` = 旧右列 ++ 旧左列；`std::move(right_keys)` / `std::move(left_keys)` 把两个 join key 向量对调——key 表达式是按各自孩子的 schema 求值的，列下标不变，对调向量就够。
  - **换边必须补一层 Projection 重映射列序**：`remap[i]` 里，目标第 i 列若来自旧左就取新（右）孩子的 `right_cols + i`，来自旧右就取新（左）孩子的 `i - left_cols`；`output_schema_` 用原 NLJ 的。
- **前提与兜底**：不是 INNER / 有残余谓词 / 估不出基数 / 左右差不到 8 倍 → 走下面那条普通路径，左右顺序原样保留。
- **易错点**：忘了补这层投影，上层所有列引用都会错位（读出另一张表的值）；而且换的是"哪一侧物化"，行序本来就不保证，所以只该改顺序、不该改值。
@@END
