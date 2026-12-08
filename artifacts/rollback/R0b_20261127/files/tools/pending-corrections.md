# 待修正清单（第 3 章解读的独立核验结果）

> 我在 goal round 2 独立核验了后台分支写入的第 3 章「📖 代码解读」，
> 对照源码 `src/storage/disk/disk_manager.cpp` 逐条验证。**结论：3 处论断正确，1 处错误，1 处表述需补。**
> 这两项**等后台分支停止写文件后再由我修正**（避免并发改写同一文件）。

---

## ✅ 已核验为正确的论断（保留原样）

| 论断 | 源码证据 | 结论 |
|---|---|---|
| `AllocatePage` 优先复用空闲槽（LIFO） | `disk_manager.cpp:274-277`：`free_slots_.back()` + `pop_back()` | 正确 |
| 扩容条件 `pages_.size() + 1 >= page_capacity_` 后翻倍并 `resize_file` | `:281-284` | 正确 |
| `DeletePage` 头部注释 "no-op for now" 已过期（实现其实回收了空间） | 注释在 `:152-155`，实现在 `:162-165`（`free_slots_.push_back` + `erase` + `num_deletes_`） | 正确 |
| `ReadLog` 的 `seekp` 是历史缺陷，当前源码已用 `clear() + seekg` | `:224-225`，且 `:213-223` 有一段中文注释解释 `seekp/seekg` 与 `stat()` 滞后的两个原因 | 正确 |

---

## ❌ 修正 1：`AllocatePage` 的"偏移可能重叠"论断**不成立**

**位置**：`BusTub_各Lab实现详解.md` 第 986 行、988 行（§3.2 的 `AllocatePage` 解读）。

**原文论断**：删除若干页后 `pages_.size()` 变小，因此第 ③ 步产出的偏移"**可能与仍存活的页重叠**"。

**为什么错（不变式证明）**：
> 任何**被发放过**的偏移，必然要么在 `pages_`（存活）里，要么在 `free_slots_`（空闲）里，且两者**互不相交**：
> - 分配路径只有两条 —— 弹出空闲槽（从 `free_slots_` 移到 `pages_`），或返回 `pages_.size() * PAGE_SIZE` 并登记进 `pages_`；
> - 删页把偏移从 `pages_` 移到 `free_slots_`。
>
> 于是当 `free_slots_` **为空**时，"发放过的偏移集合"恰好等于 `pages_`；而这些偏移必然是 `{0, P, 2P, …, (k−1)P}` **无空洞**的连续区间 ——
> 因为一旦存在空洞，那个偏移就一定还在 `free_slots_` 里（与前提矛盾）。
> 所以 `pages_.size() * P = k·P` 必然是一个**从未发放过**的新偏移 ⇒ 不可能重叠。

**建议替换文本**（把"可能重叠"改成"看似危险其实安全"+上面的证明思路）：
> - **易错点**：`pages_.size()` 确实不等于"文件已用的最大偏移 + 1"（删页会让它变小），但**这条路径不会与仍存活的页重叠**。理由是一条不变式：**任何被发放过的偏移，要么在 `pages_`（存活）里，要么在 `free_slots_`（空闲）里，两者互不相交**。因此当 `free_slots_` 为空时，"发放过的偏移集合"恰好等于 `pages_`，且必然是无空洞的 `{0, P, …, (k−1)P}`（否则空洞就一定还在 `free_slots_` 里），所以 `k·P` 一定是全新偏移。
>   ⚠️ **记成"看似危险其实安全"**：错的是"用 `pages_.size()` 表示文件已用空间"这个直觉；对的是"空闲槽优先 + 无空洞"这个组合。**改实现时别只盯这一行，真正的约束是 `free_slots_` 与 `pages_` 的互补性。**

---

## ✏️ 修正 2：`ReadLog` 的解读要说明"这是修复前的写法"

**位置**：`BusTub_各Lab实现详解.md` 第 1039-1048 行（§3.2.6 的 `ReadLog` 解读与证据链）。

**问题**：解读把 `seekp` 讲成"这行就是那个 bug"，读者会以为**现网源码仍然如此**；
而源码 `disk_manager.cpp:224-225` 早已是 `clear() + seekg`，并且带了一段中文注释。
（文档第 5830 行的修复记录也写着"**已修**"，两处口径需要对齐。）

**建议追加一句**（放在该块解读的"易错点"之后）：
> **注意这是"修复前"的写法**：本块保留出问题时的版本用于分析；**当前源码已经修好** ——
> `src/storage/disk/disk_manager.cpp:224-225` 现在是 `log_io_.clear(); log_io_.seekg(offset);`，
> 且源码注释里写明了两个原因：① `seekp` 只移动输出指针、`read()` 读的是输入指针，写→读切换必须用 `seekg`；
> ② Windows/MinGW 上刚 flush 过的文件用 `stat()`（`GetFileSize` 内部）可能拿到滞后的大小，
> 会把整个读取提前拒掉，所以"是否读完"改成按实际读到字节数判断（`gcount() == 0` ⇒ 返回 `false`）。

---

## ➕ 待补：第 2 章遗留的 1 个单行片段

**位置**：`BusTub_各Lab实现详解.md` 第 459 行（§2.2.5 缺陷 A 的摘录行）。

**待插入文本**（紧跟该代码块之后）：
> **📖 代码解读**
> - **做什么**：这一行就是"缺陷 A"的要害 —— 它用 `bitset<64>` 的**最高 `n_bits_` 位**当桶下标。
> - **逐行**：`bset >> (BITSET_CAPACITY - n_bits_)` 把最高 `n_bits_` 位移到最低位，再由 `to_ullong()` 取出；`BITSET_CAPACITY` 固定为 64，所以一旦 `hash_t` 只有 32 位有效位，高 32 位恒为 0 ⇒ **桶下标恒为 0**。
> - **易错点**：`n_bits_ == 0` 时 `>> 64` 是未定义行为；正式实现里有 `(n_bits_ == 0) ? 0 : ...` 的特判，这段摘录省略了。

---

## 校验工具

`tools/check-annotations.ps1`（纯 ASCII，自动按大小写敏感定位文档）：
统计每章的「功能代码块 / 已标注 / 非代码块」，并列出缺失块的行号与首行代码。
全部标注完成后应输出 `MISSING : 0`（退出码 0）。
**2026-10-06：已达 `functional 163 / annotated 163 / MISSING 0`。**

---

# 附：标注过程中各分支查出、但**尚未落进文档正文**的内容修正

> 这些是"代码解读"里已经写明、但文档**正文结论**仍与当前源码不符的地方。
> 每一处都给出证据与建议改法，改动很小，按需处理即可。

| # | 位置 | 文档现在的说法 | 当前源码事实 | 建议 |
|---|---|---|---|---|
| 1 | §6.4 `ExternalMergeSortExecutor<K>（⚠️ 名不副实）` | "完全没有做外排 / 与 `SortExecutor` 只差类名 / `IntermediateResultPage` 形同虚设" | `src/execution/external_merge_sort_executor.cpp` 现已 **287 行**：`Init()` 按 `TuplesPerRunLimit`(默认 4096) 分块 → `WriteRun()` 溢写到 `IntermediateResultPage` → 多轮 `MergeRuns()` 归并 → `MergeSortRun::Iterator` 流式输出，并有"全程未溢写就退回内存排序"的快路径；`test/execution/external_merge_sort_test.cpp::SpillAndMerge` 把 run 上限压到 3 强制走溢写路径 | 把 §6.4 的结论改为"**已实现真外排**"，小节标题去掉"名不副实" |
| 2 | §5.4 的片段 | 标注 `insert_executor.cpp:57-63` 却写 `updated_count_` | Insert 用的是 `inserted_count_`（`insert_executor.cpp:208`），`updated_count_` 属于 Update | 改正标识符与行号 |
| 3 | §5.4 正文 | "不 `SetTainted` 外层就不会回滚" | **不准确**：`BusTubInstance::ExecuteSql` 的 `catch (bustub::Exception &ex)` 对任何 bustub 异常都会 `Abort`（`bustub_instance.cpp:370-371`）；丢的是事务状态，`test/txn/txn_common.h` 的 `ExecuteTxnTainted` 会断言 `TAINTED` | 改成"异常路径一样会 Abort，差别在于事务状态是否被标记为 TAINTED" |
| 4 | §5.2 正文 | `MakeEagerIterator` 的差别是"不加表级锁" | 真实差别是 **`stop_at_rid_`**（`table_heap.cpp:189/202`）：eager 版没有停止点；表堆注释本身写的是"project 3 通常该用 `MakeIterator`"，而【主】SeqScan 用的是 eager 版 | 改正差异描述 |
| 5 | §8.8 标题/结论 | "⚠️ 但它没有被编译" + "`lock_manager.cpp` 不在源文件列表" | `src/concurrency/CMakeLists.txt` **已加入** `lock_manager.cpp`；`src/recovery/CMakeLists.txt` 也补了 `checkpoint_manager.cpp` 与 `log_recovery.cpp`。**仍不生效的原因只剩 `config.h` 的 `DISABLE_LOCK_MANAGER`**（`bustub_instance` 不创建 `LockManager`、`table_heap.cpp` 的行锁被 `#ifndef` 掉） | 标题改为"能被编译，但因宏而不生效"，并区分"没编译"与"没生效" |
| 6 | §8.9 若干结论 | 早期快照写"`LogRecovery` 未实现""`DISABLE_CHECKPOINT_MANAGER` 仍打开" | `src/recovery/log_recovery.cpp` 已有实现且已进构建（`test/recovery/log_recovery_test.cpp` 为入口）；`DISABLE_CHECKPOINT_MANAGER` 已注释掉，检查点现在是活的 | 更新这两处状态描述 |
| 7 | 多处 `src/**` 行号 | 一批引用是旧版行号 | 现行为：`config.h:38`→**`:56`**、`b_plus_tree.cpp:278-285`→**`:281-288`**、`RemoveTombstoneAt` 调用点 `:283`→**`:286`**、模板实例化 `:796/:797-800`→**`:800/:801-804`**、`buffer_pool_manager.cpp:213-215`→ pin 检查在**`:222-224`**、`RebuildInternalPage :141`→**`:142`**、`IsEmpty :169-196`→**`:170-197`** | 按需批量替换 |
| 8 | §4.2 页布局 | 正文提到页尺寸 `static_assert` 校验 | B+ 树三个页头文件里**没有** `static_assert`（只有 `page.h:81-82`、`table_page.h:88/91`、`extendible_htable_*` 有）⇒ 宏算错只会在运行期越界 | 改写为"这是缺口"，并给出该补的断言 |

## 另有一条**代码缺陷**（不是文档问题，供参考）

`src/storage/table/table_heap.cpp` 的删除路径（`:150`）与两条 UPDATE 路径（`:223`/`:242`）写日志时把 `txn_id` 传成 `INVALID_TXN_ID(-1)`，
只有 INSERT（`:109`）用真实 `txn_id`；而 `LogRecovery::ApplyRedo` 对非控制记录一律 `active_txn_[txn_id] = lsn`，
于是 `active_txn_[-1]` 永不消失，**`Undo` 会把已提交的 UPDATE/DELETE 也一并撤销**（现有测试只覆盖 INSERT，测不到）。
**修法**：写侧传真实 `txn_id`，或恢复侧显式跳过 `-1`。
