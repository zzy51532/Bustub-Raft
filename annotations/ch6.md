<!-- 第 6 章 📖 代码解读，共 20 条。
     @@LINE / 行号对应「6349/6449 行版本」的 BusTub_各Lab实现详解.md（第 6 章 = 3497-4040 行）。
     该文档正在被编辑，行号可能整体位移；稳妥的定位符是 @@ANCHOR（+ 不唯一时的 @@EXTRA）。
     @@LINE 一律取「该功能代码块开头那个 ``` 围栏行」。 -->
@@ENTRY
@@LINE 3531
@@ANCHOR ```cpp
@@EXTRA using SortEntry = std::pair<SortKey, Tuple>;          // 键 + 原始元组
**📖 代码解读**

- **做什么**：给整个 P3 的排序家族定下两个基础类型别名，后面 Sort / TopN / TopNPerGroup / 窗口四处都吃这两个类型。
- **逐行**：
  - `SortKey = std::vector<Value>` —— 一条 ORDER BY 可以有多个键（`order by a desc, b`），所以键本身就是个 vector；里面装的是**求值后的 Value**，不是列下标，这样比大小时谁都不用再知道自己对应哪张表。
  - `SortEntry = std::pair<SortKey, Tuple>` —— 把"比较用的键"和"要吐出去的元组"捆成一个 pair，`stable_sort` 一次搬动就两样都搬走了，不用再额外维护一个平行的元组数组。
  - 顺序是固定的：`.first` 是键、`.second` 是元组，全章所有代码都按这个约定取值。
  - 我特意注意了一下它**没装什么** —— 没有 RID，因为 `Tuple` 自己就带着 RID。
- **易错点**：键是拉数据时算好的**快照**，元组内容后面被改了键不会跟着变；另外把 `.first`/`.second` 写反了照样能编译，只是结果全错。
@@END
@@ENTRY
@@LINE 3537
@@ANCHOR > **与【照】的差别**：【照】的 `execution_common.h` **没有** `SortKey` / `SortEntry` / `TupleComparator` / `GenerateSortKey` —— 这些是【主】新加进框架的，好处是排序键的生成与比较逻辑被统一，`SortExecutor`、`TopNExecutor`、`TopNPerGroupExecutor`、`WindowFunctionExecutor` 四处复用同一套代码。
**📖 代码解读**

- **做什么**：把"怎么生成排序键"和"怎么比两个键"从四个执行器里抽出来，声明成公共接口，谁要用谁包含这个头。
- **逐行**：
  - `explicit TupleComparator(std::vector<OrderBy> order_bys)` —— 注意是**值传递 + move 进成员**，不是引用：比较器得自己拥有配置，因为 `std::priority_queue` 会把它拷来拷去（TopN 就是靠这个）。
  - `operator()` 的签名是 `(const SortEntry&, const SortEntry&) -> bool` —— 这是标准的"小于"谓词形状，所以同一个对象既能喂 `std::sort`/`stable_sort`，也能直接当 `std::priority_queue` 的比较器模板参数。
  - `order_bys_` 是私有成员，只能从构造函数进 —— 一次执行里比较规则不会被中途改掉。
  - 最后那行 `GenerateSortKey` 是**自由函数**不是成员函数：它只要 schema 和表达式，不需要比较器的任何状态。
  - 拷进来的 `OrderBy` 其实是 `std::tuple<OrderByType, OrderByNullType, AbstractExpressionRef>`，所以比较器同时握着"升/降"和"NULL 排哪边"这两个开关。
- **易错点**：`explicit` 让 `TupleComparator cmp = order_bys;` 编译不过，必须写全 `TupleComparator cmp(order_bys);`；也正因为它是"有参构造、没有默认构造"，后面 `priority_queue` 那几处才必须显式把比较器传进去（见 TopN / TopNPerGroup 两条）。
@@END
@@ENTRY
@@LINE 3555
@@ANCHOR `TupleComparator::operator()` 处理了**多列排序 + NULL 位置 + 升降序**三件事：
**📖 代码解读**

- **做什么**：把一个元组按 ORDER BY 列表算成一个 `SortKey`，只在把行拉进来的时候算一次。
- **逐行**：
  - `key.reserve(order_bys.size())` —— 键的长度就是 ORDER BY 的项数，先把空间开好，省掉扩容。
  - 结构化绑定 `const auto &[order_type, null_type, expression]` 里我只用到了 `expression` —— `order_type` / `null_type` 故意**不进键**：它们是"怎么比"的信息，键里只该有"值"。
  - `expression->Evaluate(&tuple, schema)` —— 表达式可能是裸列（`colA`），也可能是算术式（`colA + colD - colA`）；求值这一下把两种情况抹平成同一个 `Value`，后面比大小完全不用管表达式长什么样。
  - `schema` 必须传**子执行器的输出 schema**：表达式里的列下标是相对子节点输出布局的，传错会静默读到错的列。
- **易错点**：别把 DESC 编码进键里（比如存负数）。`SortKey` 在 `TopNPerGroupExecutor` 里还被拿来当哈希键用，一旦键里混进方向信息，分组就会跟着错。
@@END
@@ENTRY
@@LINE 3569
@@ANCHOR > ⚠️ 第 ④ 步返回 `false` 意味着这个比较器**不是严格弱序的完整实现**（对"全等"元素返回 false 是正确的，符合 `std::sort` 的要求），但如果拿它当 `priority_queue` 的比较器，需要注意堆语义——见 6.5 的说明。
**📖 代码解读**

- **做什么**：一次比较要同时处理"多列字典序"、"升降序"、"NULL 排哪边"三件事，它是整章排序语义的唯一真源。
- **逐行**：
  - `for (size_t i = 0; ...)` 从第 0 列往后扫 —— 只要第 i 列分出胜负就直接 return，后面的列一律不看，这就是字典序。
  - `if (lhs.IsNull() || rhs.IsNull())` 先兜 NULL：NULL 和任何值做 `CompareLessThan` 都会返回 `CmpBool::CmpNull`，不特判的话这一列永远"既不小于也不大于"，会一路 `continue` 到底。
  - 两个都 NULL 就 `continue` 看下一列；只有一个 NULL 时才走 `nulls_first` 三分支：显式 `NULLS_FIRST`/`NULLS_LAST` 优先，都没写就按方向推（升序 NULL 在前、降序 NULL 在后）。
  - `return lhs_null ? nulls_first : !nulls_first;` —— 一边是 NULL 时，"NULL 该排前面就认为 lhs 更小"，否则反过来。
  - `CompareEquals(rhs) == CmpBool::CmpTrue` 才 `continue` —— 必须显式对 `CmpTrue` 判断，`CmpNull` 不能当"相等"用。
  - 扫完还 `return false`：全等元素之间谁也不小于谁，`stable_sort` 因此会原样保留它们的输入次序。
- **易错点**：末尾这个 `false` 在排序里完全正确，可一旦这个比较器被拿去喂 `priority_queue`，语义就变成"等值元素之间没有先后"，堆顶落到哪一个等值元素是不确定的 —— TopN 只保证"选出来的这 n 个"对，不保证等值元素内部的顺序。
@@END
@@ENTRY
@@LINE 3607
@@ANCHOR ```cpp
@@EXTRA }
**📖 代码解读**

- **做什么**：给一条 undo log 现造一个"只含被改列"的临时 schema，用来读出 log 里那份残缺的元组。
- **逐行**：
  - 从头扫整张 schema，只把 `modified_fields_[column_idx]` 为真的列 push 进 `columns`。
  - 顺序**保持原表列序** —— 这点是硬约定：log 里存的那些值的排列顺序就是"被改列按原表列序"，读的时候按下标递增取才能对上号。
  - 返回的是一个**新造的** `Schema`（`Schema{columns}`），不是原 schema 的视图或切片，所以它只是拿来当"解码表"用的临时对象。
- **易错点**：它自己不检查位图长度，是靠调用方 `BUSTUB_ENSURE(modified_fields.size() == schema->GetColumnCount())` 兜的；改过表结构后老 undo log 的位图会对不上长度，这里就是第一道会炸的地方。
@@END
@@ENTRY
@@LINE 3618
@@ANCHOR **为什么 undo log 只存"被改的列"？** 因为 `TupleMeta{ts_, is_deleted_}` 让"更新"通常是**部分列更新**（`SET a = 1`），只存差异可以显著压缩版本链体积。代价是重建时必须逐列判断 `modified_fields_`（`ReconstructTuple` 里那两层循环）。
**📖 代码解读**

- **做什么**：从"当前版本"出发，把 undo log 一列一列盖回去，重建出一个事务该看到的那一版。
- **逐行**：
  - 第一个循环把 `base_tuple` 每一列抠成 `Value` 放进 `values` —— 选 `std::vector<Value>` 当中间表示，是因为后面要按列随机改某个下标。
  - `is_deleted` 起手取的是 `base_meta.is_deleted_`：一行被删过又插回来，光看元组内容看不出来，只能靠元数据里的删除标记。
  - 循环 undo log 是**从前到后**（注释说 front 先应用），也就是先盖最新的 log 再往回走；同一列会被更老的 log 覆盖一次，最后留下的是最老那条 log 里的值，那正是本次可见版本。
  - `is_deleted = undo_log.is_deleted_;` 是无条件覆盖，不看时间戳 —— 这个函数约定调用方（`CollectUndoLogs`）已经把该带的 log 挑干净了。
  - 内层 `if (!modified_fields_[col]) continue;` 配 `GetValue(&partial_schema, partial_idx++)` —— 只有被改过的列才回填，其余列保留基版本的值。
  - 收尾 `if (is_deleted) return std::nullopt;` + `SetRid(base_tuple.GetRid())`：结果被删就当这行不存在，否则新元组沿用原来的物理位置。
- **易错点**：这里**全程不看时间戳**，所以传错 log 列表不会报错，只会静默返回一个错误的历史版本；`partial_idx` 和 `col` 的递增关系写错，会让整段值整体错位。
@@END
@@ENTRY
@@LINE 3651
@@ANCHOR **初始值**（`:46-64`）：
**📖 代码解读**

- **做什么**：整个聚合执行器的状态机就装在这个类里，构造函数只干一件事 —— 记住"要算哪些聚合、各自是什么类型"。
- **逐行**：
  - 两个参数是 `const&`，成员声明也是引用，所以这个哈希表**不拥有**这份配置；它靠 plan 比 executor 活得久这一点来保证安全。
  - 成员只有这两个引用，真正的状态在 `ht_`（`std::unordered_map<AggregateKey, AggregateValue>`）里，那是成员默认初始化出来的，不用在构造函数里点名。
  - 参数名 `agg_exprs` / `agg_types` 和成员 `agg_exprs_` / `agg_types_` 用下划线区分开，省得写出自己赋给自己的空操作。
- **易错点**：存的是引用，别把 `SimpleAggregationHashTable` 拷进一个活得更久的容器里；两个 vector 的长度必须一样 —— 合并时是按下标取 `agg_types_[i]` 的，长度不齐直接越界。
@@END
@@ENTRY
@@LINE 3660
@@ANCHOR **合并规则**（`:71-114`）逐类型：
**📖 代码解读**

- **做什么**：给一个刚出现的分组造一份"聚合初值"，每个聚合占一个 `Value`。
- **逐行**：
  - 按 `agg_types_` 的顺序逐个塞初值 —— 顺序必须和 `MakeAggregateValue` 求出的 `input.aggregates_` 完全一致，否则合并阶段按下标对应会把 sum 累进 count 里。
  - `COUNT(*)` 初值是整型 `0`：空集要返回 0，而且它每来一行就 +1，不需要 NULL 语义。
  - 其余四种（`COUNT`/`SUM`/`MIN`/`MAX`）初值都是 `NULL`（`GetNullValueByType(TypeId::INTEGER)`）—— 这样"空集返回 NULL"是白送的，同时 `SUM` 合并时必须特判"当前是 NULL 就直接取输入值"，否则 NULL 加任何数还是 NULL。
  - 所有初值都固定写成 INTEGER 类型，这里没有任何类型推导。
- **易错点**：下拉到这一层就没 AVG 了 —— 枚举里只有 `CountStar/Count/Sum/Min/Max` 五种，所以"AVG 的状态表示"在 BusTub 里不存在；真要加 AVG，得同时往状态里塞 (sum, count) 两个 Value 并在输出阶段做除法。
@@END
@@ENTRY
@@LINE 3694
@@ANCHOR ### 6.2.2 执行器
**📖 代码解读**

- **做什么**：聚合"累积段"的唯一入口 —— 每来一行调一次，负责"新分组就先建、然后就地合并"。
- **逐行**：
  - `if (ht_.count(agg_key) == 0)` 先探一次：`AggregateValue` 的初值得靠 `GenerateInitialAggregateValue()` 现造，不能指望 `ht_[key]` 的默认构造（默认造出来是空 vector，后面按下标写就崩了）。
  - `ht_.insert({agg_key, ...})` —— `agg_key` 是按值传进来又拷一份进表的，所以调用方 `MakeAggregateKey` 造的那个临时对象可以随用随扔。
  - `CombineAggregateValues(&ht_[agg_key], agg_val)` 里的 `operator[]` 在这里是安全的（上一步已经保证键存在），拿到的就是表内那条记录的引用，所以是**就地累积**，不是"取出来算完再写回"。
  - 代价是同一个键查了两次表（`count` 一次、`[]` 一次）；生产实现一般会用 `try_emplace` 的返回值把它压成一次。
- **易错点**：`ht_[agg_key]` 拿到的引用会在哈希表扩容后失效，别把它存下来跨行复用；这里每次调用都重新取，是安全写法。
@@END
@@ENTRY
@@LINE 3705
@@ANCHOR **第 ③ 步是"全局聚合空输入"语义**：`SELECT COUNT(*) FROM empty_table` 必须返回一行 `0`；`SELECT SUM(x) FROM empty_table` 必须返回一行 `NULL`。而带 `GROUP BY` 的空输入则应返回 0 行——代码用 `plan_->GetGroupBys().empty()` 区分了这两种情况。
**📖 代码解读**

- **做什么**：这就是聚合的"累积段"全部内容 —— 拉干子节点把每行灌进哈希表，最后专门补一个语义坑：全局聚合遇到空输入。
- **逐行**：
  - 第一件事 `aht_.Clear()` —— `Init()` 允许被反复调用（重复执行那些测试），不清就会把上一轮的结果累进这一轮。
  - `while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE))` 批式拉取：`tuples` 是复用的容器、执行器自己会 clear，所以循环体里不用再清，但也不能保存上一批元素的引用。
  - 内层 `for (const auto &tuple : tuples)` 逐行 `InsertCombine(MakeAggregateKey(&tuple), MakeAggregateValue(&tuple))` —— 哈希表干的就是"把 N 行压成 M 组"，这里没法再批量化，批量只省了跨算子的调用开销。
  - `if (aht_.Begin() == aht_.End() && plan_->GetGroupBys().empty())` —— 两个条件缺一不可：表空**并且**没有 GROUP BY。有 GROUP BY 时空输入就该输出 0 行，不能补。
  - 补的那行是手动造的假分组 `InsertCombine(AggregateKey{}, ...)`：`COUNT(*)` 填 0、其余填 NULL；注意 `AggregateKey{}` 是空 vector，正好和"无 GROUP BY 的行"用的是同一把键。
  - `aht_iterator_ = aht_.Begin();` 把输出游标挂到表头，输出阶段从这一刻开始。
- **易错点**：`Init()` 只算不吐，这就是 pipeline breaker 的含义；"只输出一次"是靠 `aht_iterator_` 实现的 —— 它一旦走到 `End()` 就再也回不去，`Next()` 直接返回 false。这个执行器**没有** `emitted_` 那种标志位，`emitted_` 只出现在第 5 章的 Insert / Update / Delete 里，别记混。
@@END
@@ENTRY
@@LINE 3735
@@ANCHOR `Next`（`:72-...`）按 `aht_iterator_` 逐条输出：先拼 `key.group_bys_`（分组列），再拼 `value.aggregates_`（聚合列），构成输出元组。
**📖 代码解读**

- **做什么**：把一行元组投影成两样东西 —— 分组键、以及待合并的聚合输入值。
- **逐行**：
  - `MakeAggregateKey` 对 `plan_->GetGroupBys()` 逐个表达式求值；没有 GROUP BY 时它返回**空 vector**，于是所有行都落进同一个 `AggregateKey{}` —— 这就是"全局聚合只输出一行"的实现方式，不需要另开分支。
  - `MakeAggregateValue` 对 `plan_->GetAggregates()` 求值，它算出来的是**输入**不是结果：`SUM(v1+v2)` 在这里求出的是那一行的 `v1+v2`，累加交给 `CombineAggregateValues`。
  - 两个函数都拿 `child_executor_->GetOutputSchema()` 当求值 schema，因为表达式里的列下标是相对子节点输出布局的。
  - 这就是"聚合状态与输出布局分离"：哈希表里 `AggregateKey::group_bys_` 和 `AggregateValue::aggregates_` 是分开两段存的，输出时要在 `Next()` 里手工拼成 `group_bys_ ++ aggregates_` 一个元组，顺序不能反（输出 schema 就是先分组列后聚合列）。
- **易错点**：输出 schema 来自 `AggregationPlanNode::InferAggSchema`（`plan_node.cpp`），那里把每个聚合列的类型**硬编码成 `TypeId::INTEGER`**，源码里还挂着 `TODO(chi): correctly infer agg call return type`。所以 `SUM(bigint)` 的输出列类型也是 INTEGER，别指望聚合列的类型是从输入推出来的。
@@END
@@ENTRY
@@LINE 3746
@@ANCHOR **用 `stable_sort` 是必要的**：SQL 不保证等值键的相对顺序，但保持稳定可以让结果更可预期、也更容易通过测试（尤其是 `p3.16-sort-limit.slt` 这类带 `LIMIT` 的用例）。
**📖 代码解读**

- **做什么**：排序执行器的构建段。它是个彻底的 pipeline breaker —— `Init()` 里就把子节点拉干、算键、排好、全部存进成员 vector。
- **逐行**：
  - `cursor_ = 0;` 归零：`Init()` 可能被多次调用，不归零第二轮一个都不吐。
  - `while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE))` 一直拉到返回 false 为止 —— 此刻内存里躺着**全部**输入，这就是"阻塞"的代价。
  - `sorted_entries_.emplace_back(GenerateSortKey(...), std::move(tuple))`：键在这儿就地算（`GenerateSortKey` 整章只在这一处调用），元组用 `std::move` 搬进来，省掉变长字段的深拷贝。
  - `std::stable_sort(..., cmp_)` 用的是构造函数里从 `plan->GetOrderBy()` 初始化的成员 `cmp_`；排完 `sorted_entries_` 就已经是最终输出顺序，`Next()` 只剩切片。
- **易错点**：用 `stable_sort` 而非 `sort` 是刻意的，等值键保持输入序结果才可预期。另外提醒一句：这个类在当前检出里**没有任何地方实例化它** —— `executor_factory.cpp` 把 `PlanType::Sort` 一律映射到 `ExternalMergeSortExecutor<2>`，所以 `SortExecutor` 现在是"写好了但没接上"的备用实现，真正的排序走的是 6.4 那条线。
@@END
@@ENTRY
@@LINE 3765
@@ANCHOR ---
@@EXTRA }
**📖 代码解读**

- **做什么**：输出段 —— 从已经排好的 `sorted_entries_` 里按游标切一批出去。
- **逐行**：
  - 循环条件 `tuple_batch->size() < batch_size && cursor_ < sorted_entries_.size()` 是两件事合成一条：前半截管"这批装满了就停"，后半截管"数据用完了就停"。
  - 循环体开头**没有** clear —— 因为 `SortExecutor::Next` 在函数入口已经 clear 过一次了（批量接口的约定是每个 `Next` 自己清输出容器，但循环内部绝不能清，否则前面攒的就白攒了）。
  - `push_back(sorted_entries_[cursor_].second)` 取的是 pair 里的元组，`.first`（排序键）在这一步已经没用了。
  - `rid_batch->push_back(...GetRid())` —— RID 从元组里取，因为 `SortEntry` 根本不存 RID；窗口函数那类执行器会塞一个空的 `RID{}`，排序这里是真 RID。
- **易错点**：`cursor_` 必须跨批连续，谁在 `Next()` 里顺手重置它就等于每批都从头吐；另外 `batch_size == 0` 时这个循环一次都不进、返回 false，和"数据耗尽"长得一模一样，自己写执行器时别拿 0 当"没关系的输入"。
@@END
@@ENTRY
@@LINE 3777
@@ANCHOR ```cpp
@@EXTRA }
**📖 代码解读**

- **做什么**：这段摘录画出来的是"把子节点全部拉进内存、排一次就完事"的写法，功能上就是 `SortExecutor::Init()` 的翻版。
- **逐行**：
  - `sorted_entries_.clear(); cursor_ = 0;` 一样的可重入处理。
  - `while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE))` 一样是拉干，中间没有任何"内存预算用满就停下来"的判断。
  - `std::stable_sort(saved...)` 是对整个 vector 就地排序，没有分块、没有溢写、没有归并。
  - 摘录里出现的三个动作加起来就是**纯内存排序**，一个 `IntermediateResultPage` 都没碰。
- **易错点**：⚠️ 这段摘录**和当前检出已经不符**了。现在 `src/execution/external_merge_sort_executor.cpp` 是 287 行，`Init()` 已经是"按 `TuplesPerRunLimit`（默认 4096）分块 → `WriteRun()` 用 `IntermediateResultPage::Insert` 溢写成有序段 → 多轮 `MergeRuns()` 2 路归并 → 用 `MergeSortRun::Iterator` 流式吐结果"，还带一条"全程没溢写就退回内存排序"的快路径；`test/execution/external_merge_sort_test.cpp` 的 `SpillAndMerge` 用例把 run 上限压到 3，专门验证溢写 + 归并的结果和内存排序完全一致。所以"它没有做外排、只做内存 `stable_sort`"这个结论只对这段旧摘录成立，别再照着讲。
@@END
@@ENTRY
@@LINE 3796
@@ANCHOR **问题**：
**📖 代码解读**

- **做什么**：显式实例化模板，给 K=2 这一档生成代码。
- **逐行**：
  - `template class ExternalMergeSortExecutor<2>;` 是**显式实例化定义**：模板的实现写在 `.cpp` 里，别处 `make_unique<ExternalMergeSortExecutor<2>>` 能链接上全靠这一行提供符号，删了就是 undefined reference。
  - 只给 2 生成代码，所以 4 路、8 路归并在编译期根本不存在 —— 想用就得在这儿再加一行，同时保证头文件里的类模板也跟着实例化。
  - K=2 决定归并轮数是 log₂(段数)：测试里 101 行 + run 上限 3 → 34 段 → 要 6 轮（34→17→9→5→3→2→1）。
- **易错点**：`executor_factory.cpp` 里写死的也是 `ExternalMergeSortExecutor<2>`，改了这里的 2 却忘了同步工厂（或者反过来）是典型事故；顺带一提，`fmt_impl.cpp` 里 `SortPlanNode::PlanNodeToString()` 打印的也是 `ExternalMergeSort {...}`，也就是说一条"排序计划"在 EXPLAIN 里看起来就叫外排 —— 这名字现在不算名不副实了，但和 `SortExecutor` 这个同名的死代码并存，读代码时很容易走错门。
@@END
@@ENTRY
@@LINE 3809
@@ANCHOR **收益**：内存占用从 O(输入规模) 降到 O(内存预算 + K)，才真正支持"数据大于内存"的排序。同时也是 `IntermediateResultPage` 被设计出来的原本用途。
**📖 代码解读**

- **做什么**：这段不是真代码，是"真正的外排该长什么样"的文字方案，两阶段：先造有序段，再 K 路归并。
- **逐行**：
  - 阶段 1「读到内存预算用满 → 排序 → 用 `IntermediateResultPage::Insert` 写出去」的要点是内存有上限，段是**落地**的（页在缓冲池/磁盘上），不是留在 vector 里。
  - 「记录这一段的首页号（形成段链）」—— 一段可以跨多页，所以记的是页号列表，读的时候按页顺序走。
  - 阶段 2「每个段维护当前页 + 页内游标」意味着归并时每个段只需要常驻一个元组（头部），不需要把整段读回内存。
  - 「大小为 K 的最小堆选最小」说的是取头部的代价 O(log K)；比较器直接用 `TupleComparator` 就能白捡升降序和 NULL 位置的语义。
  - 「段数 > K 就多轮归并」：一轮把 K 段并成 1 段，段数按 K 倍收敛，直到只剩一段 —— 这也解释了 K 越大轮数越少。
- **易错点**：⚠️ 这段方案在当前检出里**已经基本实现了**（就是上面那条说的 `WriteRun` + `MergeRuns`），所以现在该把它当"设计说明"读，不是待办清单。实际实现和这段方案有两处差别：一是选最小头部用的是**线性扫 K 个 head** 而不是堆（K=2 时常数更低），二是多了一条"完全没溢写就直接内存排"的快路径。
@@END
@@ENTRY
@@LINE 3831
@@ANCHOR ### 三个要点
**📖 代码解读**

- **做什么**：用"大小为 n 的堆"一趟流完输入，最后倒出有序结果，只留最好的 n 个，内存 O(n)。
- **逐行**：
  - `top_entries_ = std::priority_queue<...>(cmp_);` 整个堆重新构造 —— `priority_queue` 没有 `clear()`，而它持有的 `TupleComparator` 又没有默认构造，没法就地清空重置，整体赋值最省事。
  - `while (child_executor_->Next(&tuples, &rids, 1))` 这里刻意传 **1** 当 batch_size：为的是满足 `TopNCheckExecutor` 的不变量（它每次 `Next` 之后断言堆大小只涨 1、且从不超过 n）。代价是输入侧退化成逐元组调用。
  - `emplace(GenerateSortKey(...), std::move(tuple))` 先把键算好再进堆 —— 键得跟元组一起进堆才有得比。
  - `if (top_entries_.size() > plan_->GetN()) top_entries_.pop();` 用 `>` 而不是 `>=` 才是"严格保留 n 个"；配合 `TupleComparator` 时 `priority_queue::top()` 是"排序最靠后"的那个，所以弹掉的正是这 n+1 个里最差的。
  - 收尾 `while (!top_entries_.empty()) { output_entries_.push_back(top_entries_.top()); pop(); }` 拿到的是最差→最好，再 `std::reverse` 一次才是最终输出顺序。
- **易错点**：用堆省内存的前提是 n 远小于输入行数。n 很大时（比如 LIMIT 比表还大）堆根本不会 pop，等价于"拿堆做了个 O(N log n) 的堆排序"，而且 `output_entries_` 会再复制一整份，峰值内存接近输入的两倍 —— 这种时候老老实实排序更划算。`p3.17-topn.slt` 里 `limit 15` 打在 10 行的表上就是这种退化情形。
@@END
@@ENTRY
@@LINE 3880
@@ANCHOR **内存是 O(分组数 × n)**。与 `TopNExecutor` 的差别只在"多了一层分组键"。
**📖 代码解读**

- **做什么**：把 TopN 的"一个堆"扩成"每个分组键一个堆"，一趟扫描维护所有组各自的前 n 名。
- **逐行**：
  - `heaps_.clear(); output_entries_.clear(); cursor_ = 0;` 三件套复位，和 TopN 一样为了可重入。
  - `while (child_executor_->Next(&tuples, &rids, BUSTUB_BATCH_SIZE))` 这里用的是**正常批量**（不是 1）—— 分组 TopN 没有对应的 check 执行器来卡这个不变量。
  - `for (const auto &group_by : plan_->GetGroupBy()) group_key.emplace_back(group_by->Evaluate(...))` 用表达式求值拼分组键，组键本身就是一个 `SortKey`，思路和聚合里的 `MakeAggregateKey` 一致。
  - `heaps_.try_emplace(group_key, cmp_)` 必须用 `try_emplace` 显式把比较器传进去：`heaps_[group_key]` 会尝试默认构造 `priority_queue`，而它的比较器 `TupleComparator` 没有默认构造，编译过不去。
  - 组内维护和 TopN 一字不差：`emplace` 之后 `if (heap.size() > plan_->GetN()) heap.pop();`；最后按组键升序把每个堆倒出来拼成整体输出。
- **易错点**：内存是 **O(分组数 × n)**，组数不受控时（按高基数列分组）这套做法等于"把几乎所有行都存下来"；另外这个 plan 节点在当前检出里**没有任何地方生成它** —— 搜遍 `planner`/`binder` 都找不到 `TopNPerGroupPlanNode` 的构造，只有 `executor_factory.cpp` 认这个类型，而它的 `PlanNodeToString()` 直接返回 "Not Implemented"，属于"执行器写好了、计划层没接上"。
@@END
@@ENTRY
@@LINE 3913
@@ANCHOR 支持的窗口类型（从 `AggregationType` 复用）：
**📖 代码解读**

- **做什么**：窗口函数的通用路径 —— 先把整份输入物化，再"逐窗口函数、逐分区、分区内排序、按序跑运行聚合"。
- **逐行**：
  - `while (...) input_tuples_.insert(input_tuples_.end(), batch.begin(), batch.end());` 全量物化。这一步是**躲不掉**的：某个分区的每一行都要看到同分区其他行算出来的结果，流式处理给不出答案（这也正是 6.7.2 那条 rank 流式捷径要单独开分支的原因）。
  - `window_values` 按输出列数开，`output_order` 记住"最终按什么顺序吐" —— 有 ORDER BY 又没有 PARTITION BY 时它会被改写成排序后的顺序（分区内有序即全局有序），所以 `rank() over (order by v1)` 的输出是排好序的。
  - `partition_map`（`unordered_map<AggregateKey, size_t>`）把行号按分区键分桶 —— 借聚合的 `AggregateKey` 当分区键，顺手拿到"NULL 与 NULL 同组"的语义。
  - 每个分区里 `GenerateSortKey(tuple, window.order_by_, input_schema)` 造键，`stable_sort` 排的是 `ordered_positions` 这些**下标**，不动原元组，省掉搬变长数据。
  - 分区内从头扫一遍维护 `running_value / running_count / running_rank`，把结果写回 `window_values[窗口列][原始行号]`；`RANK` 靠 `SameValueForPartition` 比较相邻排序键决定是否并列（并列时 rank 出现跳号，对应 p3.20 里 `1,1,3` 那种）。
- **易错点**：内存风险是实打实的 —— `input_tuples_`（全部输入）+ 每个窗口列一份长度 N 的 `Value` 数组（非窗口列的内层是空的，不会白占）+ 最后再攒一个 `output_tuples_`，量级是输入的 2~3 倍。分区很大、或者干脆没写 PARTITION BY（此时"分区"就是整张表）时，物化和排序都是一次做到底。
@@END
@@ENTRY
@@LINE 3971
@@ANCHOR - **动机是合理的**：`p3.leaderboard-q1-window.slt` 在 `__mock_t9`（**1000 万行**）上跑 `RANK() OVER (PARTITION BY ... ORDER BY ...)`。全量物化 1000 万行会爆内存，而这张 mock 表"天然按分区键 + 排序键有序"，所以可以**逐分区流式计算**（只保留当前分区的元组）。
**📖 代码解读**

- **做什么**：给某个特定 mock 表开一条"逐分区流式算 RANK"的捷径，绕开全量物化。
- **逐行**：
  - `if (plan_->window_functions_.size() == 1)` 只考虑"整条计划只有一个窗口函数"的情形 —— 多窗口之间要共享同一份物化输入，走捷径不好摊平。
  - `dynamic_cast<const MockScanPlanNode *>(plan_->GetChildPlan().get())` 直接从执行器反查计划树的形状，就是为了拿到表名。
  - `mock_scan->GetTable() == "__mock_t9"` —— **把表名字符串写进了判断条件**，也就是把测试夹具的名字写进了生产代码。
  - 三个功能性条件（类型是 `Rank`、有 PARTITION BY、有 ORDER BY）加上表名这个条件全部满足，才把 `streaming_rank_mode_` 打开。
  - 打开后 `return;` 立刻退出 `Init()`：不做全量物化，改由 `Next()` 里那条流式分支逐分区处理（攒够一个分区就排序算 rank、输出、清空）。
- **易错点**：这条捷径成立的前提是"输入天然按分区键聚集"，而这个前提只对 `__mock_t9` 成立，于是条件退化成表名比较：换张表哪怕同样有序也只能回落成全量物化；反过来哪天 `__mock_t9` 的生成顺序变了（比如不再按分区键聚集），这条捷径不会报错、只会**静默给出错误的 rank**（跨分区边界的行会被算成两个分区的行）。干净的做法是让优化器把"输入已按分区键有序"当成一个计划属性打上去，执行器只读属性、不看表名。
@@END
