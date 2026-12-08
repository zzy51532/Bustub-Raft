@@ENTRY
@@LINE 2011
@@ANCHOR 把公式翻译一下（`BUSTUB_PAGE_SIZE = 8192`）：
**📖 代码解读**

- **做什么**：用四个宏算出叶子页的物理容量（能放几个槽）和墓碑槽数，`LEAF_PAGE_SLOT_CNT` 就是 `key_array_`/`rid_array_` 的数组长度。
- **逐行**：
  - `LEAF_PAGE_HEADER_SIZE 16`（`b_plus_tree_leaf_page.h:24`）—— 是 `PageType(4)+CurrentSize(4)+MaxSize(4)+NextPageId(4)`。基类 `BPlusTreePage` 只占 12 字节（`b_plus_tree_page.h:70-74` 三个成员），多出来的 4 字节就是叶页自己的 `next_page_id_`（`b_plus_tree_leaf_page.h:134`）。
  - 公式里第一个 `sizeof(size_t)` —— 单独留给 `num_tombstones_`（`b_plus_tree_leaf_page.h:135`），它没被算进那 16 字节里。
  - `(LEAF_PAGE_TOMB_CNT * sizeof(size_t))`（`:27-29`）—— 墓碑数组本体，每格存一个下标。
  - 分母 `sizeof(KeyType) + sizeof(ValueType)` —— "一个槽 = 一个 key + 一个 value"。`GenericKey<8>` 是 `char data_[8]`（`generic_key.h:77`，无填充），`RID` 是两个 4 字节成员（`rid.h:64-65`），所以一槽 16 字节。
  - 代进 8192（`config.h:56`）：`NumTombs` 为 0 或 1 时是 `8168/16`、`8160/16` = 510 槽；为 2 时 `8152/16` = 509；为 3 时 `8144/16` = 509。墓碑每多一格，键容量就掉一点。
- **易错点**：两个 `sizeof(size_t)` 都不能改写成硬编码 8 —— 32 位构建下 `size_t` 是 4 字节，页布局与槽数都会变；`LEAF_PAGE_TOMB_CNT == 0` 时 `tombstones_[0]` 是零长数组（GCC 扩展），而这三个 B+ 树页头文件里**没有任何 `static_assert`** 兜住"结构体大小 ≤ 8192"（对比 `page.h:81-82`、`table_page.h:88`、`table_page.h:91` 都写了），所以宏算错了只会表现为运行期越界、不会编译报错 —— 要补就该补 `static_assert(sizeof(...) <= BUSTUB_PAGE_SIZE)`。
@@END
@@ENTRY
@@LINE 2054
@@ANCHOR `Init` 会把 `next_page_id_` 置为 `INVALID_PAGE_ID`、`num_tombstones_ = 0`、墓碑数组清零（`b_plus_tree_leaf_page.cpp:36-49`）。
**📖 代码解读**

- **做什么**：声明私有成员，声明顺序就是页内存里的字节顺序，宏的字节预算全靠这个顺序成立。
- **逐行**：
  - `next_page_id_`（`b_plus_tree_leaf_page.h:134`）—— 叶链指针，迭代器跨页就靠它。
  - `num_tombstones_`（`:135`）—— 当前墓碑个数，用 `size_t` 是为了跟 `tombstones_[]` 元素类型一致，`IsTombstoned` 里直接 `tombstones_[i] == static_cast<size_t>(index)`（`b_plus_tree_leaf_page.cpp:114`）比较。
  - `tombstones_[LEAF_PAGE_TOMB_CNT]`（`:137`）—— 定长下标数组；代码不要求它有序，只按插入顺序当 FIFO 队列用。
  - `key_array_` / `rid_array_`（`:139-140`）—— 两个平行数组（SoA），不是 `std::pair` 交错。好处是二分找键时只碰 `key_array_`，一个缓存行能塞 8 个 `GenericKey<8>`。
- **易错点**：这五个成员**顺序不能动** —— 宏假设前面是"16 + size_t + 墓碑数组"三段，把 `key_array_` 挪到 `num_tombstones_` 之前，`LEAF_PAGE_SLOT_CNT` 的减法就跟真实偏移对不上了；另外两个数组同长度，`Insert` 里搬数据必须一起搬（`b_plus_tree_leaf_page.cpp:135-138`），只搬一个就会键和 RID 错配。
@@END
@@ENTRY
@@LINE 2076
@@ANCHOR 同样是 SoA：
**📖 代码解读**

- **做什么**：算内部页的槽数。`INTERNAL_PAGE_HEADER_SIZE` 是 12 而不是 16，因为内部页没有 `next_page_id_`。
- **逐行**：
  - `INTERNAL_PAGE_HEADER_SIZE 12`（`b_plus_tree_internal_page.h:23`）—— 恰好等于基类 `BPlusTreePage` 的 `page_type_ + size_ + max_size_` 三个 int。
  - `INTERNAL_PAGE_SLOT_CNT`（`:24-25`）—— `(8192-12)/(sizeof(KeyType)+sizeof(page_id_t))`；`GenericKey<8>` + `page_id_t`(4) 时是 `8180/12` = 681。
  - 这里没有墓碑相关的减法 —— 墓碑只存在于叶页，内部页不做惰性删除。
- **易错点**：681 是**物理槽数**，`size_` 的最大有效值也是 681，而 `ValueAt(0..size-1)` 一共是 `size` 个孩子（第 0 槽的键无效），所以内部页的 `size_` 语义是"孩子数"而不是"键数"；把 `size_` 当成键数去推算孩子数会差一个。另外 `RebuildInternalPage`（`b_plus_tree.cpp:142`）直接 `SetSize(entries.size())`、绕过 `ChangeSizeBy`，所以它不检查容量上限，合并后 `size_` 可能超过 `max_size_`（见第 16、20 条）。
@@END
@@ENTRY
@@LINE 2093
@@ANCHOR **约定：`key_array_[0]` 永远无效**（`b_plus_tree_internal_page.h:31-33` 的注释明确写了 "the first key in key_array_ always remains invalid"）。查找时用二分：
**📖 代码解读**

- **做什么**：内部页也是 SoA，两个平行数组。
- **逐行**：
  - `key_array_[INTERNAL_PAGE_SLOT_CNT]`（`b_plus_tree_internal_page.h:109`）—— 分隔键。
  - `page_id_array_[INTERNAL_PAGE_SLOT_CNT]`（`:110`）—— 孩子页号，`ValueType` 在实例化列表里被写死成 `page_id_t`（`b_plus_tree_internal_page.cpp:155-159`）。
  - 语义是 `page_id_array_[i]` 的子树键范围 `[key_array_[i], key_array_[i+1])`，所以第 0 个键没有下界，填 `KeyType{}` 占位。
- **易错点**：维护"第 0 槽无效"这条约定的地方有三处，改代码时别漏：`InsertIntoParent` 里 `right_entries[0].key = KeyType{}`（`b_plus_tree.cpp:523`）、`RebalanceInternal` 借右兄弟后 `right_entries[0].key = KeyType{}`（`:729`）、以及父页被删掉首项后 `parent_entries_after[0].key = KeyType{}`（`:776`）。漏掉不会立刻查不到（`Lookup` 从下标 1 开始），但 `ToString()`（`b_plus_tree_internal_page.h:92`，也从 1 开始）之外任何直接遍历 `key_array_` 的调试代码都会读到脏值。
@@END
@@ENTRY
@@LINE 2126
@@ANCHOR 这是"找**最后一个**满足 `KeyAt(i) <= key` 的 i"，即标准 B+ 树内部结点路由。
**📖 代码解读**

- **做什么**：在内部页上选孩子，是整个下降路径的唯一定向逻辑。
- **逐行**：
  - `BUSTUB_ENSURE(GetSize() > 0, ...)`（`b_plus_tree_internal_page.cpp:97`）—— 空内部页是硬错误，直接断。
  - `int left = 1;`（`:98`）—— 跳过无效的第 0 槽，所以 `middle` 永远 ≥ 1。
  - `int child_index = 0;`（`:100`）—— 初值 0：所有分隔键都大于 key 时落到最左孩子。
  - `if (comparator(KeyAt(middle), key) <= 0)`（`:103`）—— 用 `<=` 才能取到**最右**的满足项；等于也要往右走，否则 key 恰好等于某个分隔键时会落到左邻居上。
  - `return ValueAt(child_index);`（`:110`）—— 返回孩子页号，`FindLeafPage` 拿它继续下降。
- **易错点**：把 `<= 0` 写成 `< 0` 就变成"找第一个大于 key 的孩子"，等于分隔键的查找会左偏一页、直接查不到；这个函数还要求比较器返回 `<0/0/>0` 三态（`generic_key.h:86-102` 的 `GenericComparator` 满足），换成只返回 bool 的比较器（比如 `stl_comparator_wrapper.h:22`），`<= 0` 恒为真，二分立刻退化成"永远选最右边"。
@@END
@@ENTRY
@@LINE 2155
@@EXTRA   template <typename KeyType, typename ValueType, typename KeyComparator, ssize_t NumTombs = 0>
@@ANCHOR ```cpp
**📖 代码解读**

- **做什么**：给整棵 B+ 树这一族类加第四个模板参数 `NumTombs`，把"墓碑缓冲开多大"变成编译期常量。
- **逐行**：
  - `ssize_t NumTombs = 0`（`b_plus_tree_page.h:28`）—— 用有符号类型是为了能写 `-1`（表示"用默认档"）；默认 0 意味着**不写这个参数就是无墓碑档**。
  - `..._DEFN` 版本（`:27-28`）带默认值、给类声明用；`FULL_INDEX_TEMPLATE_ARGUMENTS`（`:29-30`）不带默认值、给 `.cpp` 里的定义用 —— 默认实参只能在一个地方写一次。
  - `INDEX_TEMPLATE_ARGUMENTS`（`:31`）只有三个参数，专给内部页 `BPlusTreeInternalPage` 用，因为它没有墓碑。
- **易错点**：`NumTombs` 是**非类型模板参数**，`<...,2>` 与 `<...,3>` 是两个毫不相干的类型，不能互相赋值、也不能塞进同一个容器；`ssize_t` 不是标准类型（POSIX/glibc 提供），换成 `size_t` 就写不出 `-1` 那一档了。
@@END
@@ENTRY
@@LINE 2174
@@ANCHOR `NumTombs` 的三档语义：
**📖 代码解读**

- **做什么**：把叶子页的墓碑档位显式实例化出来，让"墓碑数"成为一个可实测参数。
- **逐行**：
  - 默认档一行（不带第四参，`b_plus_tree_leaf_page.cpp:217`）等价于 `NumTombs = 0`，`LEAF_PAGE_TOMB_CNT` 因此是 0，`MarkTombstone` 走 `if constexpr` 的物理删除分支。
  - `3 / 2 / 1` 三档（`:218-220`）分别对应"最多记 3/2/1 个墓碑"，页容量随之变成 509/509/510 槽。
  - `-1` 档（`:221`）走 `LEAF_PAGE_DEFAULT_TOMB_CNT`（= 0，`b_plus_tree_leaf_page.h:25-26`），所以它和 0 档在本实现里**行为完全一样**，只是导出了另一个符号，方便测试点名某一档。
  - 实例化列表在四个 `.cpp` 里必须一致：`b_plus_tree.cpp:798-810`、`b_plus_tree_leaf_page.cpp:215-227`、`b_plus_tree_internal_page.cpp:155-159`（内部页无墓碑）、`index_iterator.cpp:86-98`。
- **易错点**：`BPlusTree<GenericKey<8>, RID, GenericComparator<8>, 2>` 这个类型要在任何地方都能链接到，就必须四个文件都显式实例化过，少一个只有链接期才报错；测试工具 `IndexLeaves<KeyType, ValueType, KeyComparator, NumTombs>`（`test/include/storage/b_plus_tree_utils.h:129`）也带同一个参数，写测试时漏传就会拿到默认 0 档的页类型，`reinterpret_cast` 出错误布局。
@@END
@@ENTRY
@@LINE 2229
@@ANCHOR > **返回值 = "这次的删除操作有没有导致一次真正的物理搬移（`GetSize()` 是否变小）"**。
**📖 代码解读**

- **做什么**：逻辑删除。能只打标记就只打标记，只有墓碑队列满了才真正搬一次数据。
- **逐行**：
  - `if (IsTombstoned(index)) return false;`（`b_plus_tree_leaf_page.cpp:161-163`）—— 幂等保护，重复删同一个键直接返回"没有物理搬移"。
  - `if constexpr (LEAF_PAGE_TOMB_CNT == 0) { RemoveAt(index); return true; }`（`:164-167`）—— **编译期分支**：`NumTombs` 为 0 或 -1 时，下面所有墓碑代码在这个实例化里被整段丢弃，函数退化成"立刻物理删 + 返回 true"。
  - `if (num_tombstones_ < LEAF_PAGE_TOMB_CNT)`（`:168-171`）—— 还有空位，`tombstones_[num_tombstones_++] = index` 后返回 `false`（只写一个 `size_t`，页内数据一个字节都没搬）。
  - `const int oldest = tombstones_[0];`（`:173`）—— 队列满了按 **oldest-first**（最老先淘汰）取队首；追加总在尾部、物理淘汰只从头部，数组天然是 FIFO。
  - `RemoveAt(oldest); if (index > oldest) index--;`（`:174-177`）—— 物理删掉最老那条后，后面的元素整体前移一格，所以原下标要减 1。
  - `return true;`（`:179`）—— 这次真的改了 `GetSize()`，调用方需要重平衡。
- **易错点**：`if (index > oldest) index--;` 漏写，墓碑就会指向错位的槽（删 A 把 B 判成已删）。"逻辑删除不改槽位"的真实收益是**不碰父页分隔键、不碰兄弟页、不动页内数据**（`Remove` 因此只写一个 `size_t` 就收工，见第 18 条），代价是墓碑数组、迭代器的 `index_`、父页分隔键这一族"页内下标"都得跟着维护 —— 会失效的是它们，指向表堆的 RID 本身不受影响。
@@END
@@ENTRY
@@LINE 2267
@@ANCHOR 顺序必须是"**先改墓碑、后搬数据**"，否则第 ① 步用到的旧下标就对不上了。
**📖 代码解读**

- **做什么**：物理删除一个槽，同时把墓碑数组里所有受影响的下标修正到新位置。
- **逐行**：
  - `BUSTUB_ENSURE(index >= 0 && index < GetSize(), ...)`（`b_plus_tree_leaf_page.cpp:184`）—— 越界是硬错误。
  - `if (tombstones_[read] == static_cast<size_t>(index)) continue;`（`:187-189`）—— 被删的槽自己如果带着墓碑，这个墓碑随之作废。
  - `tombstones_[write++] = tombstones_[read] > index ? tombstones_[read] - 1 : tombstones_[read];`（`:190-192`）—— 读写双指针原地压缩：删一项、把后面的大下标减 1，不额外分配，`num_tombstones_` 最后收敛到 `write`。
  - `for (int i = index; i + 1 < GetSize(); i++)`（`:194-197`）—— 才轮到搬 `key_array_` 和 `rid_array_`。
  - `ChangeSizeBy(-1)`（`:198`）—— 唯一改 size 的地方，它会 `BUSTUB_ENSURE(size >= 0)`（`b_plus_tree_page.cpp:31`）。
- **易错点**：两个循环的顺序不能换 —— 第 190 行的比较用的是**旧下标**，先搬数据的话墓碑里存的下标就换人了；另外 `RemoveAt` 只修墓碑、不修父页分隔键，所以"本页最小键被物理删掉"之后父页那个分隔键会偏大，这在 B+ 树里是可容忍的（剩下的键仍 ≥ 旧分隔键，路由区间没被破坏），但如果调试代码断言"分隔键必须等于左孩子的最小键"，就会误报。
@@END
@@ENTRY
@@LINE 2281
@@EXTRA   return false;                     // ← 线性扫描，O(NumTombs)
@@ANCHOR | 函数 | 行号 | 作用 |
**📖 代码解读**

- **做什么**：判断某个物理下标是不是墓碑 —— 这是"活槽位 / 已删除"的唯一裁判。
- **逐行**：
  - `for (size_t i = 0; i < num_tombstones_; i++)`（`b_plus_tree_leaf_page.cpp:113`）—— 线性扫，`NumTombs ≤ 3`，最坏 3 次整数比较，比排序后二分还快，不值得为它维护有序性。
  - `if (tombstones_[i] == static_cast<size_t>(index))`（`:114`）—— 参数是 `int`、数组元素是 `size_t`，这里显式转一次避免有符号/无符号比较的坑。
  - `return false;`（`:118`）—— 没命中就是活槽位。
- **易错点**：这是本项目一个真实并发缺陷的现场。`BPlusTree::Insert` 里**只有一条分支会在"键已存在"时返回 `true`**：`if (!leaf->IsTombstoned(index)) return false;` 之后的 `SetValueAt + RemoveTombstoneAt`（`b_plus_tree.cpp:282-287`），而 `RemoveTombstoneAt` 全仓库只有 `b_plus_tree.cpp:286` 这一个调用点。所以只要 `IsTombstoned` 对**活槽位**误判成 `true`，插入就会走"复活墓碑"分支把别人的索引项覆盖掉，表现为"表里两个活槽位、索引只有一条 RID、两个事务都提交" —— 我自己的并发实验里 80 次中了 2 次。推论：任何让 `tombstones_` 出现重复项、错位项、或没在 `RemoveAt` 里同步修正的改动，都会把这个 bug 重新打开。
@@END
@@ENTRY
@@LINE 2351
@@ANCHOR **注意它只加读锁、拿到孩子页号就释放**——这正是【主】"树级大锁 + 页读锁"的组合：因为 `tree_latch_` 已经保证没有并发的结构修改，下降过程不需要 crabbing。
**📖 代码解读**

- **做什么**：从根走到目标叶页，把沿途页号记进 `path`，供后续修父页/分裂/重平衡使用。
- **逐行**：
  - `BUSTUB_ENSURE(path != nullptr, ...); path->clear();`（`b_plus_tree.cpp:466-467`）—— 清空由被调方负责，调用方不用先 clear。
  - `path->push_back(page_id);`（`:474`）—— 顺序是 `path[0]=root … path.back()=leaf`，所以 `path[path.size()-2]` 就是父页（`:295`、`:503`、`:540` 都这么取），`path.size()==1` 就是"目标是根"（`:372`、`:490`、`:664`）。
  - `auto guard = bpm_->ReadPage(page_id);`（`:475`）—— guard 是循环内的局部变量，每轮结束就析构、放掉读锁，所以下降期间**只持有当前一层**的页锁。
  - `page_id = internal->Lookup(key, comparator_);`（`:481`）—— 二分选孩子。
  - `return INVALID_PAGE_ID;`（`:483`）—— `while` 走到 `INVALID_PAGE_ID` 的兜底出口；整个函数是 `:464-484`。
- **易错点**：调用方**没有检查返回值** —— `Insert`/`Remove` 拿到 `leaf_page_id` 直接 `bpm_->WritePage(leaf_page_id)`（`:277`、`:364`），万一返回 `INVALID_PAGE_ID`（-1），就是对 -1 取写页。当前逻辑下不会发生（根有效时必能走到叶），但这是少一层防御。更要紧的是：这里能安全地"拿完页号就放锁"，前提是 `tree_latch_` 已经把结构修改串行化了；如果哪天降级成逐页 latch crabbing，这个函数必须重写成"持父页锁再取子页锁"。
@@END
@@ENTRY
@@LINE 2387
@@ANCHOR **第 ⑤ 步是墓碑设计带来的必改点**：物理上 key 还在页里，但逻辑上已删，所以任何读路径都必须查 `IsTombstoned`。**新写读代码时忘记这一步，就会出现"删了还能查到"的 bug。**
**📖 代码解读**

- **做什么**：点查。整条路径都在 `tree_latch_` 的共享锁下，可以和别的读并发。
- **逐行**：
  - `std::shared_lock lock(tree_latch_);`（`b_plus_tree.cpp:215`）—— 读锁，所以多个 `GetValue` 之间互不阻塞。
  - `auto header_guard = bpm_->ReadPage(header_page_id_);`（`:218`）—— header 页用 `ReadPage` 而不是 `WritePage`；源码里没有显式 `Drop()`，guard 是 RAII，函数结束才释放（文档那段伪代码里的 `header_guard.Drop()` 是多写的，语义一样）。
  - `const int index = leaf->KeyIndex(key, comparator_);`（`:231`）—— `KeyIndex` 返回的是下界（`b_plus_tree_leaf_page.cpp:96-108` 的二分），所以必须再比一次相等。
  - `if (index == leaf->GetSize() || comparator_(leaf->KeyAt(index), key) != 0 || leaf->IsTombstoned(index))`（`:232`）—— 三重判断：越界 / 键不相等 / 是墓碑，任一成立返回 `false`。`index == GetSize()` 与 `>=` 等价，因为 `KeyIndex` 的结果落在 `[0, size]`。
  - `result->push_back(leaf->ValueAt(index));`（`:235`）—— 只返回一个 RID，因为索引只支持唯一键。
- **易错点**：`KeyIndex` 是下界而不是"找到就返回下标"，漏掉相等判断就会把"比 key 大的第一个键"当成命中；另外 header 页用 `ReadPage` 是刻意的 —— `TracedBufferPoolManager` 会数 `ReadPage`/`WritePage` 次数（`traced_buffer_pool_manager.h:18/23`），`OptimisticInsertTest` 断言"一次非满叶插入只增加 1 次写"（`test/storage/b_plus_tree_insert_test.cpp:113`），顺手把这里改成 `WritePage` 就会让那个测试挂掉。
@@END
@@ENTRY
@@LINE 2459
@@ANCHOR **第 ⑤ 步的 separator 修正**是容易被忽略的一环：如果要插入的 key 比该叶页所有键都小（`index == 0`），那么父节点里"指向该叶页的 separator"就过期了。代码只在 `child_index > 0` 时修正——因为 `child_index == 0` 说明这是父节点的最左孩子，它的分割键本来就是无效的第 0 槽。
**📖 代码解读**

- **做什么**：插入的四个分支。整棵树被 `std::unique_lock`（`b_plus_tree.cpp:256`）独占，所以插入之间完全串行。
- **逐行**：
  - 空树分支（`:262-273`）—— `NewPage` → `Init(leaf_max_size_)` → `Insert(0, key, value)` 造一个叶页当根，然后 `WritePage(header_page_id_)` 把 `root_page_id_` 指过去。header 只有在这里才用 `WritePage`（真改了）。
  - 命中已存在键（`:281-288`）—— `if (!leaf->IsTombstoned(index)) return false;` 是**唯一键冲突**的判定；是墓碑则 `SetValueAt(index, value)` + `RemoveTombstoneAt(index)` 复活。**这一行就是"复用墓碑槽位前先确认没有同键的活槽位"的现场**：顺序反过来（先复用、后判活槽位）就会变成同一个键两个活槽位。
  - 叶页未满（`:290-304`）—— `leaf->Insert(index, key, value)`；`if (index == 0 && path.size() > 1)`（`:294`）时把父页 `SetKeyAt(child_index, key)`（`:300`），且只在 `child_index > 0` 时改（第 0 槽是无效键）。
  - 叶页满（`:306-334`）—— 走"收集-重建"分裂，见第 15 条。
- **易错点**：①`IsTombstoned` 判断必须在覆盖之前，这是本项目并发缺陷的分界点（`RemoveTombstoneAt` 全仓只有 `:286` 一处调用）；②`OptimisticInsertTest` 要求"非满叶插入只写 1 个页"（`b_plus_tree_insert_test.cpp:113` 断言 `new_writes - base_writes == 1`），它挑的 key 保证 `index != 0`，所以那条修分隔键的分支绝不能改成"无条件顺手改父页"；③复活时会用新 RID 覆盖旧 RID，这对唯一键索引是对的（一个键只该有一个 RID），但要多值索引就得改成追加。
@@END
@@ENTRY
@@LINE 2478
@@EXTRA   std::vector<KeyType> tombstones;                       // 墓碑键列表
@@ANCHOR ```cpp
**📖 代码解读**

- **做什么**：分裂/借位/合并共用的"页内容快照"结构 —— 先把页搬进内存，再在内存里算，最后整页重建。
- **逐行**：
  - `struct LeafRecord { KeyType key; ValueType value; bool tombstone; }`（`b_plus_tree.cpp:27-31`）—— 一个物理槽的完整状态，`tombstone` 说明"这个槽逻辑上已删、物理还在"。
  - `std::vector<LeafRecord> records`（`:35`）—— 物理条目，**含**墓碑条目，不丢信息。
  - `std::vector<KeyType> tombstones`（`:36`）—— 墓碑单独存**键**而不是下标，因为重建后所有下标都会变，键是稳定的锚。
  - `page_id_t next_page_id{INVALID_PAGE_ID}`（`:37`）—— 叶链一起搬。
  - `CollectLeafState`（`:41-54`）负责填充：`IsTombstoned(i)` 打标记（`:48`），`if constexpr (NumTombs > 0)` 才去调 `GetTombstones()`（`:50-52`）—— 无墓碑档编译期就跳过这次调用。
- **易错点**：`LeafRecord` 的聚合初始化靠**位置**：`LeafRecord<KeyType, ValueType>{key, value, false}`（`:307`、`:48`）—— 往结构体中间插一个字段会静默重构 `false` 的绑定（剩余成员零初始化，不报错），要加字段得加末尾；另外 `tombstones` 存的是 `KeyType`，所以键必须可拷贝，`GenericKey<N>` 是 POD 没问题，换成 `std::string` 之类的键就要重新估这里的成本。
@@END
@@ENTRY
@@LINE 2521
@@ANCHOR `RebuildLeafPage`（`b_plus_tree.cpp:60-86`）的细节值得单独看：
**📖 代码解读**

- **做什么**：叶页分裂的主体 —— 收集整页、在内存里插入新键、对半分、按归属切分墓碑、重建左右两页、向上传播。
- **逐行**：
  - `CollectLeafState(leaf)`（`b_plus_tree.cpp:306`）—— 拿快照；`records.insert(..., LeafRecord{key, value, false})`（`:307`）把新键插到**逻辑位置**上。
  - `const size_t left_count = old_state.records.size() / 2;`（`:308`）—— 左页拿一半（向下取整），右页拿剩下的，所以奇数时右边多一个。
  - `right_state.next_page_id = old_state.next_page_id;`（`:314`）—— 旧后继先交给右页，左页的 `next_page_id` 稍后指向右页（`:328`），最终叶链是 `左 → 右 → 旧后继`。
  - `PartitionTombstones(...)`（`:315-317`）—— 按**键**判断每个墓碑归左半边还是右半边，不按下标。
  - `leaf_guard.Drop();`（`:321`，注释在 `:319-320`）—— 关键一步：马上要用 `WritePage(leaf_page_id)` 重建同一个页，不先放掉旧写 guard 就是对同一把页 latch 重入。
  - `left_state.next_page_id = right_page_id;`（`:328`）—— 重建前覆盖掉之前设的 `INVALID_PAGE_ID`（`:313`）。
  - `InsertIntoParent(path, leaf_page_id, right_state.records.front().key, right_page_id);`（`:333`）—— 分隔键取**右页第一个物理键**，即使它是墓碑键也合法（它仍是右页的物理下界）。
- **易错点**：删掉 `leaf_guard.Drop()` 就是自锁/`BUSTUB_ENSURE` 失败；`right_state.records.front()` 在"右半页为空"时越界，只有 `old_state.records` 只剩 1 个元素才可能（当前调用点保证 ≥ 2）；"对半分"偏向哪边会被测试盯上 —— `b_plus_tree_insert_test.cpp:73-82` 专门写了注释解释为什么改用 5 个键来兼容不同的分裂策略。
@@END
@@ENTRY
@@LINE 2555
@@ANCHOR 注释（`b_plus_tree.cpp:76-78`）解释了为什么这里可以"重放"：**两个页合并时墓碑队列可能临时超过目标页容量，`MarkTombstone` 会自动按同样的"淘汰最老"规则处理**。
**📖 代码解读**

- **做什么**：把一个 `LeafState` 灌回物理页 —— 分裂、借位、合并三条路径都靠它落地。
- **逐行**：
  - `leaf->Init(max_size);`（`b_plus_tree.cpp:64`）—— 重置页类型、`size_`、`max_size_`、`next_page_id_`、`num_tombstones_`（`b_plus_tree_leaf_page.cpp:36-45`）。
  - `leaf->SetNextPageId(state.next_page_id);`（`:65`）—— 叶链。
  - `if constexpr (NumTombs <= 0) { if (record.tombstone) continue; }`（`:68-72`）—— 无墓碑档：墓碑条目直接**丢弃**（这一档删除本来就已物理删，快照里不该有墓碑，这里只是防御）。
  - `leaf->Append(record.key, record.value);`（`:73`）—— 顺序追加，所以 `records` 必须按序。
  - 墓碑重放（`:80-85`）—— 对每个墓碑键做 `KeyIndex` 找位置，**确认键相等**（`KeysEqual`，`:82`）后才 `MarkTombstone(index)`（`:83`）；队满时 `MarkTombstone` 自己会按 oldest-first 淘汰，正好复用了正常删除的规则。
- **易错点**：①墓碑必须按 `GetTombstones()` 给出的**从老到新**顺序重放（`b_plus_tree_leaf_page.cpp:52-59` 的顺序），反序重放会把"最老的"淘汰错；②`Append` 检查的是物理容量 `LEAF_PAGE_SLOT_CNT`（`b_plus_tree_leaf_page.cpp:152`）而**不是** `max_size_`，所以合并**可以**造出 `size_ > max_size_` 的页 —— 叶页下限用 ceil 时"两页各 min 个"合并正好是 `max+1`（`leaf_max_size_=5` 时 `3+3=6`，`test/storage/b_plus_tree_delete_test.cpp:147` 就在跑 2..5 这几个上限）；这是有意留的余量，下次往这页插入会走分裂分支自然收敛；③`Init` 之后 `num_tombstones_` 已归零，所以 `Append` 阶段不用修墓碑下标。
@@END
@@ENTRY
@@LINE 2628
@@ANCHOR > **`right_entries[0].key = KeyType{}`（`L519`）是 B+ 树内部页分裂的标准动作**：右半页的第一个孩子是被 `promoted` 那项的**右孩子**，它的下界由上一层记录，本页第 0 槽按约定留空。
**📖 代码解读**

- **做什么**：把"左边这一页裂出了右半边"告诉父层，父层装不下就继续往上裂，一直到根。函数体是 `b_plus_tree.cpp:487-535`。
- **逐行**：
  - `if (path.size() == 1)`（`:490`）—— 裂的是根，造新根：`NewPage` + `Init(internal_max_size_)` + `PopulateNewRoot(left, separator, right)`（`:496`，实现是 `SetSize(2)` 加两个孩子，`b_plus_tree_internal_page.cpp:123-129`），再把 header 的 `root_page_id_` 换掉（`:499`）—— 这是树长高的唯一路径。
  - `const int child_index = parent->ValueIndex(left_page_id);`（`:509`）—— 线性找被裂孩子在父页里的位置（`b_plus_tree_internal_page.cpp:86-93`）。
  - `entries.insert(entries.begin() + child_index + 1, InternalEntry{separator, right_page_id});`（`:513`）—— 新孩子插在原孩子**右边**。
  - `if (entries.size() <= internal_max_size_) { RebuildInternalPage(parent, entries); return; }`（`:514-517`）—— 父页放得下就地重建，传播结束。
  - `promoted = entries[middle]`，`right_entries` 从 `middle` 开始（含被上推那一项）（`:519-522`）—— 那一项的**键**进父层，它的**孩子**变成右页第 0 槽，所以右半边要从 `middle` 取而不是 `middle+1`。
  - `right_entries[0].key = KeyType{};`（`:523`）—— 清掉右页第 0 槽的键，兑现"第 0 个 key 无效"的约定。
  - 递归 `InsertIntoParent(parent_path, parent_page_id, promoted->key, new_right_page_id);`（`:533-534`）—— `parent_path` 去掉了最后一个元素。
- **易错点**：`promoted` 声明成 `std::optional`（`:504`）是因为它在内层 `{}` 里赋值、在外层用；`right_entries` 从 `middle+1` 开始写会丢一个孩子（少一个子树，查找直接错）；`right_entries[0].key` 不清空时 `Lookup` 仍然正确（从下标 1 开始），但 `ToString()` 与调试输出会显示一个不属于本页的键，后续某些 `SetKeyAt` 也会错位。
@@END
@@ENTRY
@@LINE 2698
@@ANCHOR **第 ⑤ 步是整个墓碑设计的"收益点"**：只要没发生物理搬移（`MarkTombstone` 返回 `false`），删除就到此为止——不借、不合并、不动父节点。这正是写放大的下降来源。
**📖 代码解读**

- **做什么**：删除入口。先打墓碑，只有"真的搬了数据且页低于下限"才去动结构。函数体是 `b_plus_tree.cpp:350-391`。
- **逐行**：
  - `std::unique_lock lock(tree_latch_);`（`:352`）—— 写锁，删除期间所有读也被挡住。
  - 三重校验（`:367`）—— 越界 / 键不等 / 已是墓碑，任一成立直接 `return`（重复删不报错、也不算错误路径）。
  - `const bool physically_removed = leaf->MarkTombstone(index);`（`:371`）—— 返回值是"有没有发生物理搬移"。
  - `const bool is_root = path.size() == 1; const int leaf_size = leaf->GetSize();`（`:372-373`）—— **必须在 `leaf_guard.Drop()`（`:374`）之前读出来**，Drop 之后页可能被换出。
  - `if (!physically_removed) return;`（`:377-379`）—— 只打标记就结束，父页、兄弟页一个都不碰。
  - 根叶页 size==0 → `root_page_id_ = INVALID_PAGE_ID`（`:380-386`），整棵树回到空树。
  - `if (leaf_size < leaf_max_size_ / 2 + (leaf_max_size_ % 2))`（`:388`）—— 下限是 `ceil(max/2)`；低于它才调 `RebalanceAfterLeafDelete`（`:389`）。
- **易错点**：①`leaf_size` 必须在 Drop 前取；②下限表达式不能简化成 `leaf_max_size_/2` —— 叶页下限是 ceil、内部页是整除（`b_plus_tree_page.cpp:51` 的 `GetMinSize` 也是 `(max+1)/2` 与 `max/2` 的区分），两处不一致会出现"该合并的不合并"或"刚合并就又不够"；③墓碑档下"页里全是墓碑"时 `size_` 依然很大，所以"页空不空"必须问 `IsTombstoned`，不能看 `GetSize()` —— `IsEmpty()`（`:170-197`）和迭代器正是这么做的。
@@END
@@ENTRY
@@LINE 2789
@@ANCHOR 合并时的叶链处理（`L622`、`L635`）：
**📖 代码解读**

- **做什么**：叶页欠载后的补救 —— 先试左兄弟借、再试右兄弟借，都借不到就合并，最后让父页也去检查一遍。函数体是 `b_plus_tree.cpp:538-657`。
- **逐行**：
  - `const int leaf_min_size = (leaf_max_size_ + 1) / 2;`（`:541`）—— 与 `Remove` 里的阈值（`:388`）算的是同一个数，只是写法不同。
  - `if (parent->GetSize() == 1) { parent->SetSize(0); page_to_delete = leaf_page_id; }`（`:551-555`）—— 父页只有这一个孩子，直接把自己清空，交给下游 `RebalanceInternal` 去收空父页。
  - 借左（`:556-576`）—— 条件是 `left->GetSize() > leaf_min_size`：把左兄弟**最后一条** record 搬到本页最前，墓碑跟着走（`RemoveTombstoneKey` 删源、按 `moved.tombstone` 决定是否在目标侧 `push_back`，`:567-571`），重建两页，然后 `parent->SetKeyAt(child_index, leaf->KeyAt(0))`（`:574`）把分隔键更新成本页新最小键。
  - 借右（`:579-600`）—— 对称，搬右兄弟的**第一条**，更新的是 `child_index + 1` 那一槽的键。
  - `retry = leaf->GetSize() < leaf_min_size;`（`:575`、`:598`）—— 借完可能还是不够：重建借方页时墓碑重放可能又物理删了一条。
  - 合并（`:606-644`）—— 并进左兄弟时 `merged_state.records = 左 + 本页`、`next_page_id = leaf->GetNextPageId()`（`:626`）；并进右兄弟时本页吸收右页、`next_page_id = right_state.next_page_id`（`:639`），再 `parent->RemoveAt(child_index)`（`:628`）/ `RemoveAt(child_index+1)`（`:641`）。
  - `if (retry) { RebalanceAfterLeafDelete(path, leaf_page_id); return; }`（`:647-650`）—— 真正的重试在函数尾部递归，中间那个 `if (retry) {}`（`:602-605`）是只有注释的空块。
- **易错点**：①那个空块容易让人以为没重试；②借来的 record **本身可能是墓碑**（`moved.tombstone`），此时 `parent->SetKeyAt(child_index, leaf->KeyAt(0))` 会把一个已删的键写成分隔键 —— 仍然合法（该键物理还在本页，仍是本子树下界），但读分隔键的调试逻辑要注意；③`parent->GetSize()==1` 时 `SetSize(0)` 让父页处于"空内部页"状态，紧接着 `RebalanceInternal` 收掉它，中间不允许任何人 `Lookup`（那里断言 `size>0`），目前靠整树写锁保证。
@@END
@@ENTRY
@@LINE 2832
@@ANCHOR **根节点的"降高度"逻辑**（`L663-673`）是 B+ 树收缩的关键：当根内部页只剩 1 个孩子时，把那个孩子提升为新根，并删掉旧根。
**📖 代码解读**

- **做什么**：内部页的自底向上维护，结构与叶页那套同构，但键/孩子的下标改写更绕。函数体是 `b_plus_tree.cpp:660-796`。
- **逐行**：
  - `const int min_size = internal_max_size_ / 2;`（`:665`）—— 内部页下限用**整除**，叶页是 ceil（叶页多那一个是因为叶页 `size` = 键数，内部页 `size` = 孩子数）。
  - 根特判（`:667-677`）—— `size > 1` 直接返回；`size == 1` 把孩子提升为新根（`new_root_id = page->ValueAt(0)`，`:671`）并 `DeletePage(page_id)`（`:675`），这是树**降高度**的唯一路径；`size == 0` 时 `new_root_id = INVALID_PAGE_ID`，整棵树变空。
  - `if (page->GetSize() >= min_size) return;`（`:679-681`）—— 够大就不动。
  - 借左（`:694-714`）—— 左兄弟最后一个 `(key, child)` 搬过来：新项占第 0 槽、键留空，`target_entries[1].key` 用原来的父页分隔键，`parent_entries[child_index].key` 换成被搬孩子的旧下界（`moved.key`）。
  - 借右（`:716-737`）—— `new_right_separator = right_entries[1].key` 先取出来（`:727`），再 `erase(begin())` 并把新第 0 槽键清空（`:728-729`），最后 `parent_entries[child_index + 1].key = new_right_separator`（`:731`）。
  - 合并（`:739-783`）—— 并进左兄弟时把"父页分隔键 + 目标页第 0 个孩子"接上去、`target_entries.begin()+1` 之后整体追加（`:753-754`），再 `parent->RemoveAt(child_index)`（`:757`）。
- **易错点**：①借右时 `new_right_separator` 必须在 `erase` **之前**取，取晚了一位父页分隔键就错；②`RebuildInternalPage`（`:139-148`）直接 `SetSize(entries.size())`、不走 `ChangeSizeBy`，所以合并后 `size_` 可以超过 `internal_max_size_`（和叶页一个道理），下次插入会走分裂自然收敛；③`parent->RemoveAt(child_index)` 要求下标 ≥ 1（`b_plus_tree_internal_page.cpp:146`），所以只有"并进左兄弟"分支能用它，并进右兄弟删的是 `child_index + 1`。
@@END
@@ENTRY
@@LINE 2853
@@ANCHOR 而 `BufferPoolManager::DeletePage` 在"页仍被 pin 住"时会**返回 `false` 且什么都不做**（`buffer_pool_manager.cpp:213-215`）。所以如果此时恰好有另一个线程（比如一个正在扫描的 `IndexIterator`，它持有该叶页的 `ReadPageGuard`，pin 住页）在读这个页，合并操作会**静默地少删一个页**。
**📖 代码解读**

- **做什么**：合并完成后回收多余页，并让父页也检查一遍。
- **逐行**：
  - `bpm_->DeletePage(page_to_delete);`（`b_plus_tree.cpp:653`）—— 返回值被丢掉。
  - `std::vector<page_id_t> parent_path(path.begin(), path.end() - 1); RebalanceInternal(parent_path, parent_path.back());`（`:654-655`）—— 沿 `path` 往上走一层继续检查。
  - `RebalanceInternal` 里也一样丢返回值（`:792`）。
- **易错点**：行号可以更准一点 —— `DeletePage` 的 pin 检查在 `buffer_pool_manager.cpp:222-224`（`if (frame->pin_count_.load() != 0) return false;`），文档写的 `:213-215` 其实是 `bpm_latch_` 加锁与 `page_table_` 查找那几行。真正的坑是：迭代器持有该叶页的 `ReadPageGuard`（`index_iterator.h:62` 的 `guard_`），pin 计数不为 0，于是这次删除静默失败 → 磁盘页不回收、`page_table_` 里留下一个已经不在树上的页。顺带一个**静态推理**（没被任何测试覆盖，并发测试都是"先 join 再遍历"）：`RebalanceAfterLeafDelete` 的加锁顺序是先父页、再兄弟页、最后目标叶页（`:556-577` 的 parent → left → leaf），而迭代器在 `Normalize` 里是"握着当前叶的读 guard 去 `ReadPage(下一页)`"（`index_iterator.cpp:82`），迭代器又完全不持 `tree_latch_` —— 于是"删除线程握 R 等 L、迭代器握 L 等 R"这种 ABBA 循环等待在理论上成立。要堵这个口子，可以让重平衡的所有页 guard "要么一次全取、要么不取"，或者让迭代器也参与树锁。
@@END
@@ENTRY
@@LINE 2871
@@EXTRA std::optional<ReadPageGuard> guard_;      // ★ 迭代器一直持有当前叶页的读锁（=pin 住）
@@ANCHOR ```cpp
**📖 代码解读**

- **做什么**：迭代器的四个成员，决定了"迭代器是什么、它锁住什么"。
- **逐行**：
  - `std::shared_ptr<TracedBufferPoolManager> bpm_`（`index_iterator.h:59`）—— 不是裸指针，迭代器活得比树久也不悬空（树自己在 `b_plus_tree.h:122` 也持同一份 shared_ptr）。
  - `page_id_t page_id_{INVALID_PAGE_ID}`（`:60`）—— 当前位置的叶页号；`INVALID_PAGE_ID` 就是"end"的标记。
  - `int index_{0}`（`:61`）—— 页内物理下标，**不是**"第几个有效键"。
  - `std::optional<ReadPageGuard> guard_`（`:62`）—— 空 `optional` 表示 end 迭代器；非空表示正 pin 着这一页并持有读 latch（`IsEnd()` 就是 `!guard_.has_value()`，`index_iterator.cpp:43`）。
- **易错点**：`guard_` 让迭代器在存活期间一直 pin 住当前叶页 —— `DeletePage` 遇到 pin 不为 0 就拒绝回收（见第 23 条），页面本身也锁着不让写；`operator*` 返回的是 `std::pair<const KeyType &, const ValueType &>`（`index_iterator.h:46`），引用直接指向页内内存，所以 `const auto &pair = *iter; ++iter;` 之后再碰 `pair` 就是**悬空引用**（`Normalize` 换页时会析构旧 guard），用的时候要么立刻拷贝、要么别跨 `++`。
@@END
@@ENTRY
@@LINE 2892
@@ANCHOR ### 4.7.2 `operator++` 与 `Normalize`
**📖 代码解读**

- **做什么**：构造迭代器时立刻 pin 住目标叶页，并把位置归一到"第一个有效条目"。
- **逐行**：
  - `: bpm_(std::move(bpm)), page_id_(page_id), index_(index)`（`index_iterator.cpp:32`）—— 成员按声明顺序初始化，`bpm_` 用移动，因为构造完就不需要外部那份了。
  - `if (page_id_ != INVALID_PAGE_ID)`（`:33`）—— 默认构造的那个（`End()` 返回的迭代器，`b_plus_tree.cpp:449`）不会走进来，所以它的 `guard_` 保持 `nullopt`。
  - `guard_ = bpm_->ReadPage(page_id_);`（`:34`）—— 取读 guard：pin +1 并加页读 latch，这一步也会被 `TracedBufferPoolManager` 记一次读。
  - `Normalize();`（`:35`）—— **构造即归一**，这是 `Begin(key)` 能正确处理"目标键正好是墓碑"的关键：`Begin(key)` 传进来的 `index` 是下界位置（`b_plus_tree.cpp:439`），如果是墓碑，`Normalize` 会把它推到下一个有效条目。
- **易错点**：把构造里的 `Normalize()` 去掉，`Begin(key)` 就会返回一个指向墓碑的迭代器，`*it` 直接暴露一个已经删掉的键；`Begin()` 传的是 `index = 0`，如果那一页开头正好有墓碑，同样靠 `Normalize` 修正 —— 这两个入口都不能省这一步。
@@END
@@ENTRY
@@LINE 2935
@@ANCHOR **`Normalize` 是墓碑设计的第二个必改点**：范围扫描必须能"跳过已删除的条目"，同时还要能"跨页"——而且因为墓碑页可能整页都无效，必须用 `while` 而不是 `if`。
**📖 代码解读**

- **做什么**：`++` 只管把下标加一并归一；`Normalize` 负责"跳墓碑"和"跨页"两件事，并决定什么时候变成 end。
- **逐行**：
  - `if (!guard_.has_value()) return *this;`（`index_iterator.cpp:54-56`）—— end 迭代器 `++` 是空操作，不会崩。
  - `index_++; Normalize();`（`:57-58`）—— 自增和归一分两步，`Normalize` 全程可能连跳多页。
  - `while (index_ < leaf->GetSize() && leaf->IsTombstoned(index_)) index_++;`（`:66-68`）—— 内层循环跳墓碑；用 `while` 而不是 `if`，因为一页里可能有连续多个墓碑。
  - `if (index_ < leaf->GetSize()) return;`（`:69-71`）—— 本页还有有效条目，停在这儿。
  - `const page_id_t next_page_id = leaf->GetNextPageId();`（`:73`）—— **先把下一页号读出来**，再动 `guard_`。
  - 到链尾 → `guard_.reset(); page_id_ = INVALID_PAGE_ID; index_ = 0;`（`:74-79`）—— 变成 end 迭代器，和 `End()` 的默认构造在 `operator==` 眼里相等（比的就是这两个字段，`index_iterator.h:50-52`）。
  - `page_id_ = next_page_id; index_ = 0; guard_ = bpm_->ReadPage(page_id_);`（`:80-82`）—— 给 `guard_` 赋值时旧 guard 被析构，上一页自动 unpin。
- **易错点**：①第 82 行的写法里 `ReadPage` 必须在旧 guard 析构**之前**完成求值，代码先把 `next_page_id` 存进局部变量再重新赋值，就是为了不出现"用旧页指针去取下一页号"的悬空读（帧被换出后 `leaf` 指向的内存已经不是那一页了）；②换页后 `index_` 必须归 0（`:81`），漏掉就从新页中间开始扫；③`IsTombstoned` 一次线性扫描（`b_plus_tree_leaf_page.cpp:111-119`），整页都是墓碑时这个循环退化成 O(size)，可以接受，但别在热路径里反复调它。
@@END
@@ENTRY
@@LINE 2969
@@ANCHOR `BPlusTree::End()` 直接返回**默认构造的迭代器**（`b_plus_tree.cpp:445`），其 `guard_` 为 `nullopt`，于是 `IsEnd()` 为真——这就是"end 迭代器"的表示方式。
**📖 代码解读**

- **做什么**：迭代器的三个"读"接口。
- **逐行**：
  - `IsEnd() { return !guard_.has_value(); }`（`index_iterator.cpp:43`）—— 只看 `guard_`、不看 `page_id_`；两者在正常路径下是一致的（`:76-78` 同时置位）。
  - `BUSTUB_ENSURE(guard_.has_value(), "dereferenced an end B+Tree iterator");`（`:47`）—— 解引用 end 直接断，而不是返回垃圾。
  - `auto leaf = guard_->template As<B_PLUS_TREE_LEAF_PAGE_TYPE>();`（`:48`）—— `guard_->` 就是 `ReadPageGuard::As`（`page_guard.h:61`），一次 `reinterpret_cast`，不做页类型校验。
  - `return {leaf->KeyAt(index_), leaf->ValueAt(index_)};`（`:49`）—— 返回页内引用。
- **易错点**：`As<...>()` 不做类型检查，把内部页当叶页解释会读到完全错位的字段 —— 迭代器全程只走到叶页（`Begin()` 靠 `IsLeafPage()` 判断，`b_plus_tree.cpp:415`），所以安全；另外 `IsEnd()` 判断的是"我在不在链上"，与"当前页还有没有有效条目"是两回事，空树时 `Begin()` 返回默认构造的迭代器（`:409-411`），所以 `Begin().IsEnd()` 为 true 是正确语义（`b_plus_tree_tombstone_test.cpp:152` 就断言了这一条）。
@@END
@@ENTRY
@@LINE 3009
@@ANCHOR 注意 `Begin(key)` 用的是**下界**（`KeyIndex`），所以从"第一个不小于 key 的位置"开始扫描——这正是范围扫描 `[key, +∞)` 想要的语义。
**📖 代码解读**

- **做什么**：两个入口构造迭代器 —— 从头扫、从某个键开始扫。
- **逐行**：
  - 两者都先 `std::shared_lock lock(tree_latch_);`（`b_plus_tree.cpp:406`、`:429`）—— 保证读到的根/路径是稳定快照。
  - `Begin()`（`:405-420`）—— 读 header 拿 root，`INVALID_PAGE_ID` 就返回默认迭代器；然后 `while(true)` 一路 `internal->ValueAt(0)` 走到最左叶，返回 `INDEXITERATOR_TYPE(bpm_, page_id, 0)`。
  - `Begin(key)`（`:428-441`）—— 走 `FindLeafPage` 定位叶页（`:436`），再 `KeyIndex` 取下界（`:439`），返回 `INDEXITERATOR_TYPE(bpm_, leaf_page_id, index)`。
  - 两个函数返回时 `shared_lock` 就析构了 —— **迭代器本身不持有树锁**，只有页 guard。
- **易错点**：`Begin(key)` 传的是下界，所以传给构造函数的 `index` 很可能正好指向一个墓碑（键被逻辑删了但物理还在），构造里的 `Normalize()`（`index_iterator.cpp:35`）是语义的一部分而不是优化；`Begin()` 的 `while(true)` 没有任何"树被改坏"的出口，全靠 `shared_lock` 把结构修改挡在外面 —— 如果以后降级成逐页 crabbing，这里也得跟着重写。
@@END
@@ENTRY
@@LINE 3030
@@ANCHOR | 操作 | 锁类型 | 行号 |
**📖 代码解读**

- **做什么**：整棵 B+ 树共用一把读写锁，读共享、写独占。
- **逐行**：
  - `mutable std::shared_mutex tree_latch_;`（`b_plus_tree.h:144`）—— `mutable` 是必需的：`IsEmpty() const` / `GetValue() const` 也要加锁，而加锁会改锁对象的内部状态。
  - 读路径用 `std::shared_lock`：`IsEmpty()`（`b_plus_tree.cpp:171`）、`GetValue()`（`:215`）、`Begin()`（`:406`）、`Begin(key)`（`:429`）、`GetRootPageId()`（`:458`）。读之间可以并发。
  - 写路径用 `std::unique_lock`：`Insert()`（`:256`）、`Remove()`（`:352`）。**写会阻塞所有读**，包括别的插入/删除，也包括点查和迭代器构造。
  - 它和页 guard 是两层锁：`tree_latch_` 管"树的结构不变"，`WritePage`/`ReadPage` 返回的 guard 管"这一页的数据不被并发改 + 不被 buffer pool 换出"。因为结构修改已被树锁串行化，页 guard 在这里几乎只承担"pin + 单页互斥"的职责。
- **易错点**：代价是实测出来的 —— 本项目的并发实验里 8 线程无冲突插入只有约 **1.5x** 加速（`BusTub_并发能力测试实验方案.md:14`），而单纯取页在 16 线程甚至退化到 0.52x。好处是跨页不变量（分裂/合并要同时动父子两页）不用自己做 latch crabbing，也就不需要 2023fall 头文件里 `Context{header_page_, write_set_, read_set_}` 那套骨架。另外 `std::shared_mutex` 标准不保证写者优先，写多了读可能饿死；把某条读路径的 `shared_lock` 省掉（迭代器就完全没有树锁）不会立刻出错，但会失去"结构快照稳定"这个前提。
@@END
@@ENTRY
@@LINE 3078
@@ANCHOR `GenericKey<N>` 是**定长键的字节缓冲**（N 是字节数），`GenericComparator<N>` 按字节序比较。键长 4/8/16/32/64 覆盖了整型、时间戳与复合键场景。
**📖 代码解读**

- **做什么**：把几个常用的键长组合显式实例化，避免每个翻译单元都重新编译一遍模板。
- **逐行**：
  - `GenericKey<4>`（`b_plus_tree.cpp:798`）—— 4 字节键，配合 `RID` 用。
  - `GenericKey<8>` 一行（`:800`）不带第四参，即 `NumTombs = 0`（无墓碑档）；后面四行（`:801-804`）分别是 3 / 2 / 1 / -1 档。
  - `16 / 32 / 64`（`:806-810`）—— 复合键与长键，**都只有默认档**，没有墓碑档。
  - `GenericKey<N>` 是 `char data_[N]`（`generic_key.h:77`）的 POD，所以 `sizeof` 就是 `N`，宏里按 `sizeof(KeyType)` 算槽数是准的。
  - `GenericComparator<N>`（`generic_key.h:84-102`）逐列取 `Value` 比较、返回 -1/0/1，满足 `KeyComparator` 的三态契约。
- **易错点**：只有 `GenericKey<8>` 有墓碑档 —— 而 SQL 链路里 `BPlusTreeIndex` 持有的容器是 `BPlusTree<KeyType, ValueType, KeyComparator>`（`b_plus_tree_index.h:51`），**第四参缺省 → `NumTombs = 0`**。也就是说走 SQL 的 B+ 树索引实际跑的是"删除立刻物理删"那一档，"墓碑惰性删除"只在测试里被实例化过；读 §4.3 时别把测试里的行为当成生产路径的行为。
@@END
@@ENTRY
@@LINE 3111
@@ANCHOR `Index` 抽象基类保留 `Transaction *transaction` 参数（`src/include/storage/index/index.h`），但 `BPlusTree` 自己不需要它——**这套"适配层丢掉 txn"的做法，说明当前实现的索引并发控制完全依赖树内锁，而不是事务级锁**。
**📖 代码解读**

- **做什么**：索引外壳。把 `Index` 抽象基类那套"带 `Transaction *` 的接口"翻译成"不带事务的 B+ 树接口"。
- **逐行**：
  - 构造（`b_plus_tree_index.cpp:20-25`）—— 先 `buffer_pool_manager->NewPage()` 拿一个 header 页，再把它和 `comparator_`（由 `GetMetadata()->GetKeySchema()` 构造，`:21`）交给 `BPlusTree`；容器存在 `container_`（`b_plus_tree_index.h:51`，`shared_ptr`，和迭代器共享）。
  - `InsertEntry`（`:28-34`）—— `index_key.SetFromKey(key)` 把 `Tuple` 里按 key schema 布局的字节拷进定长键，然后 `container_->Insert(index_key, rid)`；`transaction` 参数**完全没用**。
  - `DeleteEntry`（`:37-43`）—— 返回 `void`，删不存在的键静默返回（`BPlusTree::Remove` 在 `b_plus_tree.cpp:367` 早退）。
  - `ScanKey`（`:46-52`）—— 直接 `GetValue`，结果写进 `result`。
- **易错点**：`InsertEntry` 的返回值只表达"插进去了 / 键已存在"，重复键的**唯一性检查其实在执行器层**（先扫索引判断再插入），中间跨了两次独立加锁 —— 这就是本项目那个"同一主键被提交两次"缺陷的位置：`BPlusTree::Insert` 里能对已存在键返回 `true` 的唯一分支是墓碑复活（`b_plus_tree.cpp:281-288`），所以只要 `IsTombstoned` 对活槽位误判，索引项就被静默覆盖。要修就得让"检查 + 插入"落在同一个临界区里。
@@END
@@ENTRY
@@LINE 3130
@@ANCHOR `src/storage/index/stl_ordered.h`（基于 `std::map`）与 `stl_unordered.h`（基于 `std::unordered_map`）提供**同一套 `Index` 接口的 STL 实现**，用途是：
**📖 代码解读**

- **做什么**：`IndexType` 枚举 —— 目录层用哪个值就建哪种索引。
- **逐行**：
  - `BPlusTreeIndex` / `HashTableIndex` —— 两种"自己实现的"索引（后者对应磁盘扩展哈希/线性探测）。
  - `STLOrderedIndex` / `STLUnorderedIndex` —— 用 STL 容器实现的对照索引，给 B+ 树当基线。
  - 它们真的接进了目录：`Catalog::CreateIndex` 里按 `IndexType::STLOrderedIndex` 建 `STLOrderedIndex<KeyType, ValueType, KeyComparator>`（`catalog.h:273-274`），DDL 侧把 `USING ...` 映射成这两个枚举值（`bustub_ddl.cpp:147-149`）。
  - `STLOrderedIndex` 内部就是一把 `std::mutex lock_`（`stl_ordered.h:107`）加一个 `std::map`（`:109`），所有操作 `std::scoped_lock`（`:72`、`:83`、`:90`）串行执行。
- **易错点**：`STLOrderedIndex` 的构造函数收了一个 `BufferPoolManager *` 但**根本不用它**（`stl_ordered.h:64`），它不落盘、不共享页，所以拿它和 B+ 树比的是"算法 + 容器常数"而不是"磁盘结构"；另外它的 `GetBeginIterator` 返回的是 `STLOrderedIndexIterator`（`:98-104`），不是 B+ 树的 `SHORT_INDEXITERATOR_TYPE`，任何按 `IndexIterator` 写死的索引扫描路径都吃不到它 —— 这两点决定了它只能当 A/B 基线用。
@@END
@@ENTRY
@@LINE 3202
@@ANCHOR 也就是说：**【照】这份代码根本没有可用的 B+ 树**，任何走索引的查询都会失败。这也是它"从未构建、无法验证"的直接原因之一。
**📖 代码解读**

- **做什么**：这段是 2023fall 那份代码的空桩，用来标出"两份仓库的完成度差在哪"。
- **逐行**：
  - `IsEmpty() const -> bool { return true; }`（【照】`src/storage/index/b_plus_tree.cpp:29`）—— 恒真：树永远被当成空的。而【主】的版本（`b_plus_tree.cpp:170-197`）会沿最左路径逐个查 `IsTombstoned`。
  - `GetValue` / `Insert` / `Remove`（【照】`:40-45`、`:58-63`、`:76-80`）—— 函数体就是 `Context ctx; (void)ctx;` 加 `return false;` / 空返回。`(void)ctx;` 专门用来压掉"未使用变量"警告，等于承认这里什么都没做。
  - `GetRootPageId() { return 0; }`（【照】`:113`）—— 恒返回 0，不是 `INVALID_PAGE_ID`。
  - `index_iterator.cpp`（【照】`:21/24/27`）—— `IsEnd()`、`operator*()`、`operator++()` 三个函数体都是 `throw std::runtime_error("unimplemented")`。
  - `Context`（【照】`src/include/storage/index/b_plus_tree.h:41-57`）—— 字段 `header_page_` / `root_page_id_` / `write_set_` / `read_set_`，注释直接写了"存你正在修改的页的写 guard"，这是 **latch crabbing（锁耦合）** 的骨架。
- **易错点**：这份桩能编译，但功能上等于零，任何走索引的查询都会失败，所以它是"题面"而不是"实现"；另外有趣的是【主】把 `Context` 原样留着（`src/include/storage/index/b_plus_tree.h:54-70` 与【照】几乎一致），但全仓 `src/storage/index/*.cpp` 里**没有任何一处使用 `Context`**（按符号搜索无命中）—— 它是个纯粹的历史遗留骨架，将来改成 crabbing 时那个类就是现成的起点。
@@END
