# B+ 树并发控制：Latch Crabbing 改造实践

> 适用代码：`bustub-master` 工作区，基线 `fb95f78` + 未提交改动（本轮不 commit/push）。
>
> 行号口径：源码行号按当前工作区文件核对；若后续改动导致漂移，以文件内容为准。
>
> 数据口径：基准数字取自最终产物 `artifacts/bench/w4/main/summary.tsv` 与对应 JSON；旧测试/sanitizer 结果按“谁运行的”分别标注。2026-12-21 本轮新增的 OLC prototype 验证单独列在 §2.7 / §4.1，来源为当前会话实际运行的 WSL 测试；未重跑基准，也未运行 OLC 的 sanitizer 全套。
>
> 结论边界：默认落地仍是**悲观读写 latch crabbing + 叶本地快速路径 + 延迟页回收**；本轮额外提供 **opt-in 的 OLC point-read prototype（optimistic readers + pessimistic writers）**：仅 `BUSTUB_BTREE_CONCURRENCY_MODE=olc` 下的 `GetValue` 点查走乐观版本校验，写、迭代器和范围扫描仍是 crabbing。它不是完整 OLC，也不构成“全场景加速 / 生产级”的结论。版本号原子化只检测并发修改，不能让 payload 的普通读写在 C++/TSan 下变成无数据竞争；**不得声称 OLC 模式 TSan 0 data race 或 sanitizer 全绿**。

---

## 1. 问题与基线

### 1.1 旧实现：整棵树一把读写锁

旧实现（当前 `kGlobalLock` 分支原样保留）对每棵 `BPlusTree` 使用一个 `mutable std::shared_mutex tree_latch_`（[b_plus_tree.h:203](../src/include/storage/index/b_plus_tree.h#L203)）：

| 公开入口（旧实现） | 树锁 | 说明 |
|---|---|---|
| `IsEmpty`、`GetValue`、`Begin`、`Begin(key)`、`GetRootPageId` | `std::shared_lock` | 读读可并发；任意写者持 unique 锁时，所有读和写都被挡住 |
| `Insert`、`Remove` | `std::unique_lock` | 所有写者彼此串行 |

页级并不缺锁：每帧 `FrameHeader::rwlatch_` 是 `std::shared_mutex`（[buffer_pool_manager.h:76](../src/include/buffer/buffer_pool_manager.h#L76)），`ReadPageGuard` / `WritePageGuard` 分别对其 `lock_shared()` / `lock()`（[page_guard.cpp:43](../src/storage/page/page_guard.cpp#L43)、[page_guard.cpp:210](../src/storage/page/page_guard.cpp#L210)）。但这套页 guard **没有 try-lock、read-to-write upgrade 或页版本号**；`ReadPage` 与 `WritePage` 是阻塞式加锁，`Drop()` 解锁并减 pin。

旧路径的几个关键事实（按基线代码核对）：

- `FindLeafPage` 只返回叶页 `page_id` 并填写 `path`，返回时不持有路径上任何页 guard（[b_plus_tree.cpp:817](../src/storage/index/b_plus_tree.cpp#L817)）。旧 `GetValue` 在它返回后才重新 `ReadPage` 叶页；树锁负责保证这期间叶页没有被合并/换根。
- 旧 `Begin` / `Begin(key)` 构造迭代器时，局部叶页 `ReadPageGuard` 仍存活，而 `IndexIterator(bpm, page_id, index)` 构造器又 `ReadPage` 同一叶页，形成**同一页 guard 生命周期重叠的双重 ReadPage**（[index_iterator.cpp:31](../src/storage/index/index_iterator.cpp#L31)）。在 `std::shared_mutex` 上这不是可依赖的重入；有写者等待时存在自锁风险。返回后的迭代器只持当前叶 guard，**不持树锁**。
- 旧 `Insert` 的分裂路径在采集旧叶状态后显式 `leaf_guard.Drop()`，随后重新 `WritePage(leaf_page_id)` 并取右页；当前 `kGlobalLock` 的 `InsertGlobal` 仍保留这一写法（[b_plus_tree.cpp:377](../src/storage/index/b_plus_tree.cpp#L377)、[b_plus_tree.cpp:391](../src/storage/index/b_plus_tree.cpp#L391)）。在整树 unique 锁下重取不会改写决策，但去掉树锁后这个窗口就是过期判断窗口。
- 旧 `Remove` 依赖 `MarkTombstone` / 合并逻辑；`RebalanceAfterLeafDelete` 与 `RebalanceInternal` 调用 `bpm_->DeletePage(...)` 时**忽略返回值**（旧全局分支 [b_plus_tree.cpp:1006](../src/storage/index/b_plus_tree.cpp#L1006)、[b_plus_tree.cpp:1028](../src/storage/index/b_plus_tree.cpp#L1028)、[b_plus_tree.cpp:1145](../src/storage/index/b_plus_tree.cpp#L1145)）。而 `BufferPoolManager::DeletePage` 在页面仍被 pin 时返回 `false` 且不删除（[buffer_pool_manager.cpp:211](../src/buffer/buffer_pool_manager.cpp#L211)）。

整树锁的代价：写者使所有读者和写者串行化，读多写少时一次写会阻塞整棵树的读；写多读少时所有结构修改只能排队。最终基准里，`global` 基线在 `mixed_uniform_t0`、`mixed_zipf_t0` 的写吞吐只有 3.3 / 4.0 ops/s、写 p99 接近整个 1.5 s 测量轮；写重负载 `writeheavy_uniform_t0` 的写吞吐也只有 3,874 ops/s。总 ops 高并不等于写者没有被饥饿。

### 1.2 为什么不能直接删掉 `tree_latch_`

直接删树锁会把原本由整树锁兜住的跨页协议全部暴露出来，至少包括：

1. **跨页路径 / 父子 / root / header**：叶查找返回后不持 guard；若期间发生分裂、合并或换根，叶页 ID 可能已不可达，或父节点的 separator 已过期。根页存放在 header 页的 `root_page_id_`，根分裂、根塌缩与空树都需要 header 写锁；删除树锁后必须有明确的 header→root→child 锁序和“何时可释放祖先”的条件。
2. **读→写没有 upgrade**：页 guard 只有阻塞读锁/写锁，不能在持有叶读锁时升级为写锁；强行升级会与写者互等。快速路径若不满足条件，必须先释放所有读 guard，再从完整写路径重入，而不是“边持锁边升级”。
3. **tombstone 的延迟物理删除**：`MarkTombstone` 在 `NumTombs=0` 时直接物理删除；`NumTombs>0` 时队列未满只登记逻辑墓碑并返回 `false`，队列满才淘汰最旧墓碑并物理删除；`RebuildLeafPage` 重放墓碑时还可能在借/并过程中额外物理淘汰记录（[b_plus_tree_leaf_page.cpp:159](../src/storage/page/b_plus_tree_leaf_page.cpp#L159)、[b_plus_tree.cpp:79](../src/storage/index/b_plus_tree.cpp#L79)）。没有树锁后，一次 `Remove` 之后的实际页大小和下溢传播可能比“刚好少一个 key”更复杂，必须按重建后的实际 `GetSize()` 复查。
4. **迭代器 pin 与锁序**：`IndexIterator` 在 `Begin` 返回后继续持有当前叶 guard；写者合并该叶时不能视其为可回收页。同时迭代器沿 `next_page_id` 向右推进，写入者的借/并/合并也按同一父下兄弟从左到右加锁，两边的页锁顺序必须一致，否则会死锁。
5. **页回收**：合并/塌缩后的页只有在本线程释放该页 guard、且没有任何其他 pin（如迭代器或外部 `ReadPageGuard`）时才能被 `DeletePage` 成功删除。忽略 `DeletePage` 的 `false` 返回值会留下不可达但未回收的页。
6. **旧分裂/迭代器实现本身依赖“不会有人插进来”**：旧分裂先 `Drop` 重取、旧 `Begin` 双重 `ReadPage` 都是在整树锁保护下才没有暴露为并发问题；直接删锁不会自动修好它们。

本轮只在 crabbing 路径处理这些前提；`kGlobalLock` 保留旧实现作基线/回退，**不声称旧代码所有细节都已修复**（见 §3）。

---

## 2. 已实现方案（P1 + P2）

### 2.1 并发模式选择

`ConcurrencyMode` 在头文件声明为 `{ kGlobalLock, kCrabbing, kOlc }`（[b_plus_tree.h:91](../src/include/storage/index/b_plus_tree.h#L91)），构造时调用 `ParseConcurrencyMode()`（[b_plus_tree.cpp:28](../src/storage/index/b_plus_tree.cpp#L28)）读取环境变量 `BUSTUB_BTREE_CONCURRENCY_MODE`，转小写后匹配（每次构造只解析一次）：

| 环境变量值（大小写不敏感） | 枚举 | 实际行为 |
|---|---|---|
| 未设置 / 空 / `crabbing` / 任何未知值 | `kCrabbing` | 新的读写 crabbing 路径（默认） |
| `global` | `kGlobalLock` | 原整树锁实现（旧 `*Global` 方法），供 baseline / 回退 |
| `olc` | `kOlc` | **实验性 OLC point-read prototype**：`GetValue` 走 `GetValueOlc`（header/路径/叶版本校验、重试、失败后回退 `GetValueCrabbing`）；`Insert`/`Remove`/迭代器/`IsEmpty`/`Begin` 仍走 crabbing。`BUSTUB_OLC_MAX_ATTEMPTS` 可调整每轮点查尝试上限（默认 8，正整数，上限 1,000,000） |

`olc` 只覆盖点查，**不是**完整 OLC：没有乐观写、没有范围扫描/迭代器乐观下降，不改变页/WAL/快照磁盘格式。`GetConcurrencyMode()` 返回 `kOlc` 表示进入该实验分支，不表示全树 OLC。未知环境变量静默回退，不打印告警；模式在构造时只解析一次。`GetConcurrencyMode()` 定义见 [b_plus_tree.h](../src/include/storage/index/b_plus_tree.h)。

### 2.2 读路径：read-crabbing 与 guard 移交

公开读入口在非 global 模式下先检查是否有待回收页，若有则顺手调用 `RetryRetiredPages()`，再进入 crabbing 实现（`IsEmpty`、`GetValue`、`Begin`、`Begin(key)`、`GetRootPageId` 的包装见 [b_plus_tree.cpp:205](../src/storage/index/b_plus_tree.cpp#L205)、[b_plus_tree.cpp:258](../src/storage/index/b_plus_tree.cpp#L258)、[b_plus_tree.cpp:490](../src/storage/index/b_plus_tree.cpp#L490)、[b_plus_tree.cpp:524](../src/storage/index/b_plus_tree.cpp#L524)、[b_plus_tree.cpp:564](../src/storage/index/b_plus_tree.cpp#L564)）。整个 crabbing 路径不再获取 `tree_latch_`。

- **点查 `GetValueCrabbing`**（[b_plus_tree.cpp:622](../src/storage/index/b_plus_tree.cpp#L622)）：header S → root S；若 header 的 root 为 `INVALID_PAGE_ID` 返回 `false`；否则在持 root S 的情况下按 `Lookup(key)` 取孩子的 S，再释放父 guard；到叶后在当前叶 S 下检查 key、`IsTombstoned` 并拷贝 value。不存在“先查叶 ID、释放全部 guard、再重新取叶”的窗口。
- **左端/下界 `BeginCrabbing` / `BeginCrabbing(key)`**（[b_plus_tree.cpp:649](../src/storage/index/b_plus_tree.cpp#L649)、[b_plus_tree.cpp:668](../src/storage/index/b_plus_tree.cpp#L668)）：同样的 header S → root S → child S 下降；到叶后把**当前叶 ReadPageGuard 移动**给新增的 `IndexIterator(bpm, ReadPageGuard, index)` 构造器（[index_iterator.h:37](../src/include/storage/index/index_iterator.h#L37)、[index_iterator.cpp:40](../src/storage/index/index_iterator.cpp#L40)），并立即调用 `Normalize()` 跳过墓碑及全墓碑叶。`Begin(key)` 的 index 是 `KeyIndex(key)`（下界）；不是精确匹配才返回。
- **`GetRootPageIdCrabbing`**（[b_plus_tree.cpp:688](../src/storage/index/b_plus_tree.cpp#L688)）：只取 header S 读 `root_page_id_`。
- **`IsEmptyCrabbing`**（[b_plus_tree.cpp:585](../src/storage/index/b_plus_tree.cpp#L585)）：header S → root S → 一路取每层 `ValueAt(0)` 的 S；到叶后沿 `next_page_id` 从左到右扫描，发现任一非墓碑记录即 `false`。后继叶采用 hand-over-hand：**先取得 `next_guard`，再释放当前叶 guard**。它和 `Begin` 一样是弱一致遍历（见 §2.6），不是对全树取快照。

旧 `IndexIterator(bpm, page_id, index)` 构造器仍保留给 `kGlobalLock` 路径；crabbing 路径不再使用它，因此也消除了 `Begin` 局部叶 guard 尚未析构时再次 `ReadPage` 同一页的重叠。

### 2.3 写路径：write-crabbing

`WritePath` 是一个 `std::deque<WritePathEntry>`，每项保存 `page_id` 与 `WritePageGuard`（[b_plus_tree.h:144](../src/include/storage/index/b_plus_tree.h#L144)）；guard 既证明页被 pin 住，也在作用域结束或 `pop_back/clear` 时释放页写锁。

#### Insert

入口 `Insert` 在 crabbing 模式下先尝试叶本地快速路径，无法原地完成才调用 `InsertCrabbing`（[b_plus_tree.cpp:1155](../src/storage/index/b_plus_tree.cpp#L1155)）：

1. 先取 header X 读 `root_page_id_`。若空树，直接分配并初始化叶根、插入，最后在 header X 下发布新 root。
2. 非空树取 root X。`root_risky` 判定：根为叶时 `size >= leaf_max_size_`；根为内部页时 `size >= internal_max_size_`。只有根有分裂风险时才继续保留 header X；否则释放 header guard（后续若分裂传播到根，根有空间吸收，无需改 header）。
3. 沿路径下降：对当前内部节点取 `Lookup(key)` 指向的孩子 X。**若孩子是非叶内部节点且 `GetSize() < internal_max_size_`**，说明它还能吸收后续一次分裂的 promoted entry，不会溢出到更高层；此时在已经拿到孩子 X 后 `path.clear()` 释放祖先 guard，并释放 header guard，只保留孩子继续下降。`Insert` 对叶孩子不释放直接父节点，因为叶首键变化时仍要修父 separator。
4. 到叶（持叶 X）：若 key 存在且未墓碑 → 返回 `false`（唯一键）；若 key 在墓碑中 → 更新 value、`RemoveTombstoneAt(index)` 并返回 `true`。若 `leaf->GetSize() < leaf_max_size_`：`leaf->Insert(index, key, value)`；若 `index == 0 && path.size() > 1`，在仍持有的父 X 下找到 `child_index`，仅当 `child_index > 0` 时把该子项 separator 改成新首键（最左子项的首键槽位无效）。
5. 叶已满必须分裂：在叶 X 未释放时 `CollectLeafState`、插入新记录、按物理记录数对半拆成左右状态并按左/右分区墓碑；分配右页并取右页 X；在叶 X 和右页 X 下用 `RebuildLeafPage` 完整初始化左右两页（左页复用原 `page_id`，右页 `Init` 后重建）；记录 promoted key；先 `right_guard.Drop()`（右页尚未挂链），再 `path.pop_back()` 释放叶 X（父 X 仍在 `path.back()`）；调用 `PropagateSplit`。

`PropagateSplit`（[b_plus_tree.cpp:1255](../src/storage/index/b_plus_tree.cpp#L1255)）：在 `path.back()` 的父 X 下按 `child_index + 1` 插入 `(promoted_separator, right_id)`；若插入后 `entries.size() <= internal_max_size_`，`RebuildInternalPage` 后返回；否则对半分裂内部页：`middle` 处条目提升到祖父，父页保留左半，新右页 `Init` + 重建（右半首项 key 置为 `KeyType{}`，内部页首项 key 无效），pop 父项后循环向祖父传播。若 `path` 为空，说明原根已分裂：要求 header X，分配并初始化新内部根，`PopulateNewRoot(left_id, promoted_separator, right_id)`，再在 header X 下发布 `root_page_id_`。新页/新根都是先完整初始化再通过父节点或 header 发布。

#### Remove 与 rebalance

入口 `Remove` 先尝试叶本地快速路径，否则调用 `RemoveCrabbing`（[b_plus_tree.cpp:1311](../src/storage/index/b_plus_tree.cpp#L1311)）：

1. 取 header X；空树直接返回。取 root X。
   `retain_full_path = (NumTombs > 0) || (internal_max_size_ < 3)`。
   `root_risky = retain_full_path || (根为叶 ? size <= 1 : size <= 2)`。
   仅当 `!root_risky` 才释放 header X。
2. 若 `retain_full_path` 为真，整条路径和 header X 一直保留到 Remove 完成。否则在下降时，对**非叶孩子**且 `GetSize() > internal_min_size_` 的节点：拿到孩子 X 后清空祖先（`path.clear()`）并释放 header guard；其余情况保留祖先。这里用 `>` 而不是 `>=`，因为孩子至少要能承受少一个孩子后仍不低于下界。
3. 到叶 X：key 不存在或已是墓碑则直接返回。否则 `physically_removed = leaf->MarkTombstone(index)`，取 `leaf_size = leaf->GetSize()`。若当前叶是根：当 `leaf_size == 0` 时要求 header X，把 root 置 `INVALID_PAGE_ID`，清空 path、释放 header，再 `RetirePage(old_root_id)`；否则直接返回。非根叶若 `!physically_removed`（只是登记/追加墓碑，未物理删）或 `leaf_size >= leaf_min_size`（`(leaf_max_size_ + 1) / 2`）则返回；只有**发生了物理删除且低于叶下界**才 `path.pop_back()` 释放叶 X（父 X 仍保留），调用 `RebalanceLeaf`。
4. `RebalanceLeaf`（[b_plus_tree.cpp:1387](../src/storage/index/b_plus_tree.cpp#L1387)）在父 X 下循环处理：每次重新在父页中定位 `current_leaf_id` 的 `child_index`；叶大小不足时依次尝试向左兄弟借、向右兄弟借，均不行则合并。
   - **单孩子父节点特判**：若 `parent->GetSize() == 1`，根内部父节点只有一个叶孩子时，在 header X 下把该叶提升为新根，释放父页 guard 并 `RetirePage(parent_id)`；非根单孩子父节点则向祖父下的内部兄弟借/并（优先左兄弟，再右兄弟），否则在根一级把单孩子父节点提升为新根或折叠旧根，然后继续处理。若出现没有内部兄弟可借/并的多级单孩子内部链，触发 `BUSTUB_ENSURE(false, "single-child internal chain cannot be rebalanced safely")`（[b_plus_tree.cpp:1440](../src/storage/index/b_plus_tree.cpp#L1440)、[b_plus_tree.cpp:1840](../src/storage/index/b_plus_tree.cpp#L1840)）。
   - **普通叶借/并**：借左兄弟时释放目标叶再按 `left -> target` 取锁；借右兄弟时持目标叶再取 `right`（`target -> right`）；平移记录后检查实际重建后的叶大小，若因墓碑重放仍下溢则 `continue`。合并同理：优先把目标叶并进左兄弟（左叶存活，`RetirePage(target)`），没有左兄弟则把右兄弟并入目标叶（目标叶存活，`RetirePage(right)`）；合并后若存活页仍低于 `leaf_min_size` 继续循环，避免墓碑重放造成的二次下溢被漏掉。循环有 100000 次上限（[b_plus_tree.cpp:1396](../src/storage/index/b_plus_tree.cpp#L1396)）。
   - 循环结束后，若单孩子内部父节点借/并时改动了祖父，则按祖父是否低于 `internal_min_size_` 决定是否进入 `PropagateInternalUnderflow`；否则按当前父节点是否低于 `internal_min_size_` 决定。传递前会 pop 掉已处理节点及其存活页，由 `PropagateInternalUnderflow` 重新按锁序取上一层页。
5. `PropagateInternalUnderflow`（[b_plus_tree.cpp:1696](../src/storage/index/b_plus_tree.cpp#L1696)）在 `path` 保存的祖先 X 下处理内部节点下溢：
   - `path` 为空：当前页是根内部页。取根 X；若孩子数 `> 1` 返回；否则（1 个孩子则提升该孩子，0 个孩子则新根为 `INVALID_PAGE_ID`）在 header X 下写 `root_page_id_`，释放 header 与根 guard 后 `RetirePage` 旧根。
   - `path` 非空：`grand = path.back()`（祖父 X），按 `grand.ValueIndex(current_id)` 定位；按需取 `left`、`target`、`right` 的 X（祖先 X 先于孩子；同父下按 `left -> target -> right` 升序）。`target->GetSize() >= internal_min_size_` 即返回；否则先尝试向左兄弟借（`left->GetSize() > internal_min_size_`），再尝试向右兄弟借；都不行则合并：有左兄弟时把目标并入左兄弟（左存活，移除祖父中目标项，`RetirePage(current_id)`），没有左兄弟时把右兄弟并入目标（目标存活，移除右兄弟项，`RetirePage(right_id)`）。合并后若祖父低于 `internal_min_size_`，pop 祖父 guard、把 `current_id` 置为原祖父页 ID 继续向上；否则返回。其他没有兄弟可借/并的单孩子情况按上面的 `BUSTUB_ENSURE` 拦截，或在根级把唯一子节点提升为新根并 `RetirePage(old_root)`。
   - 这些循环同样带 100000 次上限（[b_plus_tree.cpp:1701](../src/storage/index/b_plus_tree.cpp#L1701)）。上限是防御性检查，不是复杂度证明。

#### 写路径锁序与安全释放条件

| 阶段 | 加锁顺序（只列实际需要的页） |
|---|---|
| 读下降（`GetValue` / `Begin` / `IsEmpty`） | header S → root S → … → parent S；取到 child S 后再释放 parent |
| 插入下降 | header X（仅在根有风险时保留）→ root X → … → parent X → child X；非叶孩子 `size < internal_max_size_` 时先取孩子 X，再释放祖先和 header |
| 删除下降 | header X（`retain_full_path` / `root_risky` 时保留）→ root X → …；非保守模式仅对非叶孩子 `size > internal_min_size_` 释放祖先 |
| 叶再平衡 | 父 X 已持；同一父下按 `left -> target -> right` 向右取兄弟；借左/并左时先释放目标再取 `left -> target`；借右/并右时持目标取 `right` |
| 内部再平衡 | 祖父 X 已持；同父下按 `left -> target -> right` |
| 迭代器 / `IsEmpty` 后继叶 | 当前叶 S → `next` 叶 S，取到 next 后释放当前叶 |
| 叶本地快速路径 | 根叶：header S → root X；非根叶：parent S → leaf X（先读 guard 判叶类型，`Drop` 后取 leaf X，不持有目标页读锁升级） |

安全节点释放的含义是“该子树本次最多向父层产生一次分裂/下溢传播”：插入用 `< internal_max_size_` 保证加一后不溢出；删除用 `> internal_min_size_` 保证减一后不低于下界。释放祖先前都先已拿到孩子写 guard，避免“先放父锁再取子锁”的裸窗口。

#### `internal_min_size_`

构造函数新增 `internal_min_size_ = (internal_max_size_ >= 3 ? std::max(2, internal_max_size_ / 2) : internal_max_size_ / 2)`（[b_plus_tree.cpp:177](../src/storage/index/b_plus_tree.cpp#L177)，成员声明见 [b_plus_tree.h:200](../src/include/storage/index/b_plus_tree.h#L200)）。原有 `BPlusTreePage::GetMinSize()` 是 `IsLeafPage() ? (max_size_ + 1) / 2 : max_size_ / 2`（[b_plus_tree_page.cpp:50](../src/storage/page/b_plus_tree_page.cpp#L50)），本次没有修改它；新的 crabbing 路径内部页下溢判定统一用 `internal_min_size_`，叶下界仍用 `(leaf_max_size_ + 1) / 2`。

- 对 `internal_max_size_ >= 3`：`max(2, floor(max/2))` 只在 `max = 3` 时与旧 `floor(max/2)` 不同（新下界 2，旧下界 1）；`max >= 4` 时相同。
- 对 `internal_max_size_ < 3`（尤其 `= 2`）：内部页下界可能降到 1，多级树可出现单孩子内部链；当前实现通过 `BUSTUB_ENSURE` 不支持，本轮新增测试与基准均使用 `internal_max_size_ >= 3`（见 §3）。
- 默认 `internal_max_size_ = INTERNAL_PAGE_SLOT_CNT`（默认 511，对应 `internal_min_size_ = 255`）；`BPlusTree` 模板的 `NumTombs` 默认是 0，`BPlusTreeIndex` 以默认模板实例化（`BPlusTree<KeyType, ValueType, KeyComparator>`，[b_plus_tree_index.cpp:23](../src/storage/index/b_plus_tree_index.cpp#L23)），所以正常索引包装默认走 `NumTombs=0`，只有带 `NumTombs>0` 的显式实例/测试/bench 会进入墓碑保守路径。

### 2.4 叶本地快速路径（原地完成，避免完整写路径）

`Insert` / `Remove` 在进入完整 `InsertCrabbing` / `RemoveCrabbing` 前，分别调用 `TryInsertLeafLocal`（[b_plus_tree.cpp:742](../src/storage/index/b_plus_tree.cpp#L742)）与 `TryRemoveLeafLocal`（[b_plus_tree.cpp:785](../src/storage/index/b_plus_tree.cpp#L785)）。二者共用 `TryLeafLocalPrelude`（[b_plus_tree.cpp:697](../src/storage/index/b_plus_tree.cpp#L697)）：

- 若 header 的 root 是叶：保持 header S，释放 root 的临时 S 后取 root X（`leaf_is_root = true`）。
- 若 root 是内部页：沿读-crabbing 下降，到叶时释放叶的临时 S，取叶 X；同时保留其直接父节点的 S 在 `parent_guard` 中。
- 返回 `std::optional<WritePageGuard>`；任何不满足原地条件的场景返回 `std::nullopt`，局部 guard 在函数返回时析构，随后由调用者进入完整 crabbing 写路径。整个过程不把读锁升级为写锁。

快速路径的判定：

| 场景 | 原地条件与动作 | 回退（返回 `nullopt`） |
|---|---|---|
| `Insert`：key 已存在且未墓碑 | 返回 `false`，不改页内容（仍短暂持叶 X guard） | — |
| `Insert`：key 在墓碑中 | 持叶 X 更新 value、`RemoveTombstoneAt(index)`，返回 `true` | — |
| `Insert`：新 key 且叶未满 | 若 `index == 0` 且非根叶：持父 S 检查 `child_index`；`child_index == 0` 可直接插，`child_index > 0` 需要改父 separator 的写锁，回退；根叶或非首键直接插入 | `leaf->GetSize() >= leaf_max_size_`；或需要改父 separator 但只有父 S |
| `Remove`：key 不存在 / 已是墓碑 | 返回 `true`，不改页内容（仍短暂持叶 X guard） | — |
| `Remove`：根叶且删除后仍非空 | 仅当 `leaf->GetSize() > 1` 时 `MarkTombstone` 后返回（即使发生物理淘汰也至少还剩 1 条，不会把根删空） | `leaf_is_root && size <= 1`（可能清空根并需要 header 更新） |
| `Remove`：非根叶且删除后不会下溢 | 仅当 `leaf->GetSize() > leaf_min_size` 时 `MarkTombstone` 后返回（即使物理删除后也至少剩 `leaf_min_size`） | `leaf->GetSize() <= leaf_min_size`（物理删除或墓碑重放可能导致下溢，需要父 X 下 rebalance） |

快速路径仍满足旧 `OptimisticInsertTest` / `OptimisticDeleteTest` 的页访问计数期望：新增写访问恰好为 1 次、读访问大于 0（写次数断言见 [b_plus_tree_insert_test.cpp:113](../test/storage/b_plus_tree_insert_test.cpp#L113)、[b_plus_tree_delete_test.cpp:134](../test/storage/b_plus_tree_delete_test.cpp#L134)；读次数断言在各自上一行）。它只做“无需改父、无需分裂/合并/借”的原地叶子操作；一旦涉及结构修改就回退到完整写路径，避免在只有父 S 的情况下错误地改父或越级升级。

### 2.5 页回收：guard 先释放，`DeletePage` 失败则延迟重试

`RetirePage`（[b_plus_tree.cpp:1854](../src/storage/index/b_plus_tree.cpp#L1854)）在调用点已于本线程释放被退休页的 guard 之后调用（例如合并分支先 `Drop` 子 guard 再 `RetirePage`，根塌缩先释放旧根 guard）。其逻辑：

1. `page_id == INVALID_PAGE_ID` 直接返回。
2. 调 `bpm_->DeletePage(page_id)`。成功则返回；如果此时 `retired_page_count_` 非 0，再调用 `RetryRetiredPages()` 顺手清空积压。
3. 失败（通常是还有外部 pin：迭代器、测试持有的 `ReadPageGuard`，或调用时仍有 guard）则加 `retired_pages_mutex_` 把页 ID 放入 `retired_pages_` 队列，并把原子计数 `retired_page_count_` 更新为队列长度。

`RetryRetiredPages`（[b_plus_tree.cpp:1870](../src/storage/index/b_plus_tree.cpp#L1870)）在互斥量内交换出队列并把计数归零，解锁后逐个重试 `DeletePage`；仍有失败者收进 `still_pending`，再加锁放回并更新计数。它不是只依赖析构：`IsEmpty`、`GetValue`、`Insert`、`Remove`、`Begin`、`Begin(key)`、`GetRootPageId` 在入口看到 `retired_page_count_ != 0` 都会先调用它；析构函数也会在计数非 0 时再试一次（[b_plus_tree.cpp:194](../src/storage/index/b_plus_tree.cpp#L194)）。成员见 [b_plus_tree.h:204](../src/include/storage/index/b_plus_tree.h#L204) 起的 `retired_pages_mutex_`、`retired_pages_`、`retired_page_count_`。

独立审查曾发现并修复一处真泄漏：`PropagateInternalUnderflow` 中两个**无向上传播**的内部合并分支漏调 `RetirePage`，导致被合并页既不可达又没有被 `DeletePage`。当前代码在合并到左兄弟/右兄弟分支均已调用 `RetirePage`（[b_plus_tree.cpp:1803](../src/storage/index/b_plus_tree.cpp#L1803)、[b_plus_tree.cpp:1830](../src/storage/index/b_plus_tree.cpp#L1830)）。W7 子代理临时探针报告该泄漏从 3 页降到 0；仓库内对应回归是 `BPlusTreeStructuralTest.PageReclamationRegression`（[b_plus_tree_structural_conflict_test.cpp:532](../test/storage/b_plus_tree_structural_conflict_test.cpp#L532)），用 `CountingDiskManager` 统计真实 `DeletePage` 并以 `NewPage` 探针核对分配/可达/删除账目。

**生命周期限制**：`RetryRetiredPages` 在 `BPlusTree` 析构时还会通过 `bpm_` 调 `DeletePage`；必须保证外部 `BufferPoolManager`（以及其 `DiskManager`）的生命周期覆盖 `BPlusTree`。如果外部提前销毁 BPM，再构造/析构树或访问树会触及悬空引用——默认 crabbing/global 的 `retired_pages_` 路径没有 epoch/独立回收器兜底（OLC 实验分支的 epoch 归属见下一段）。

**OLC 实验分支的回收差异（2026-12-21 增补）**：当 `concurrency_mode_ == kOlc` 时，`RetirePage` 不再直接调用 `bpm_->DeletePage`，也不使用默认 `retired_pages_` 队列，而是调用 BPM 持有的 `EpochReclaimer::Retire(page_id)`。`EpochReclaimer` 在 `TryReclaim()` 时推进全局 epoch、扫描全部活跃读者槽位，仅对“retire epoch 小于所有活跃读者 epoch”的记录调用回调（BPM 传入的 `DeletePage`）；若 `DeletePage` 因仍有 pin 返回 `false`，记录保留并在之后重试。读者退出最外层 `EpochGuard` 时会顺手尝试回收；树的入口、析构和 BPM 析构也会尝试。默认 crabbing/global 路径继续使用上面的 `retired_pages_` + pin 计数逻辑，未被替换。

### 2.6 迭代器与扫描语义：hand-over-hand、弱一致

`IndexIterator` 新增成员 `std::optional<ReadPageGuard> guard_`（[index_iterator.h:63](../src/include/storage/index/index_iterator.h#L63)），新构造器接收一个有效叶 guard 并 `Normalize()`；`IsEnd()` 即 `!guard_.has_value()`；`operator*` 直接读当前 guard 下的叶页 key/value。`operator++` 先 `index_++` 再 `Normalize()`。

`Normalize`（[index_iterator.cpp:73](../src/storage/index/index_iterator.cpp#L73)）：

1. 在当前叶 guard 下跳过 `IsTombstoned(index)` 的记录；
2. 仍有有效槽位则停在该索引；
3. 当前叶扫完：读 `next_page_id`；为 `INVALID_PAGE_ID` 时复位 guard、把 `page_id_` 置 `INVALID_PAGE_ID`、`index_` 置 0，成为 End 状态；
4. 否则**在仍持当前叶 guard 时** `ReadPage(next_page_id)` 取得下一页 guard，再把当前 guard move 覆盖为下一页 guard，`index_=0` 后回到步骤 1。这样可以跨过连续的全墓碑叶，且同一次推进中不同时释放再重取旧叶，保持 `left -> next` 升序锁序。

语义边界：

- 默认的迭代器/范围扫描是**弱一致向右扫描**，不是全树快照，也不是线性化范围扫描；并发结构修改可见或不可见取决于发生时点。仓库测试契约（[b_plus_tree_iterator_concurrent_test.cpp](../test/storage/b_plus_tree_iterator_concurrent_test.cpp)）要求：输出 key 严格递增且唯一；跳过墓碑；不输出不存在/越界 key；永久存活的 anchor 只要位于起始 key 之后就不会被跳过；扫描有界终止。
- 迭代器从 `Begin`/`Begin(key)` 返回后就持有当前叶 guard，写者不能在本迭代器停留于该叶时合并回收它；若外部长期不推进迭代器，写者的 `RetirePage` 可能暂时失败并进入延迟队列。
- `IsEmptyCrabbing` 使用同样的后继叶 hand-over-hand 读法，因此与并发写同时调用时是弱一致的“当时观察到的叶链上没有活记录”，不能当作全树时刻快照。
- `operator==`/`operator!=` 比较 `page_id_` 与 `index_`（[index_iterator.h:51](../src/include/storage/index/index_iterator.h#L51)）；到达 End 时二者复位，与默认 `End()` 相等。

### 2.7 OLC point-read prototype（2026-12-21，opt-in 实验）

**准确定位**：这是 **“OLC point-read prototype / optimistic readers + pessimistic writers”**，不是完整 OLC 索引。第一阶段只让 `GetValue` 点查走乐观读；`Insert` / `Remove`、`Begin` / `Begin(key)` / `IndexIterator`、`IsEmpty`、`GetRootPageId` 仍沿用 crabbing。默认 `kCrabbing` 和 `kGlobalLock` 的行为不变；`BUSTUB_BTREE_CONCURRENCY_MODE=olc` 才进入该分支。没有修改磁盘页布局、WAL、快照或恢复格式。

实现分为三层：

1. **内存 seqlock 版本（FrameHeader）**：[`buffer_pool_manager.h`](../src/include/buffer/buffer_pool_manager.h) 的 `FrameHeader` 增加 `std::atomic<uint64_t> version_{0}`。偶数表示稳定，奇数表示写者修改中；`FrameHeader::Reset()` 将版本重置为 0。`WritePageGuard` 构造持页写 latch 后调用 `BeginWriteVersion()` 把版本从偶数变奇数，`Drop()` 在释放页写 latch 前调用 `EndWriteVersion()` 返回偶数；move 构造/赋值转移“版本仍打开”的所有权，重复 `Drop()` 不重复递增版本。header 页使用同一个 `WritePageGuard`，因此 header 的 `root_page_id_` 修改也自动受版本保护。
2. **乐观读 guard**：[`page_guard.h`](../src/include/storage/page/page_guard.h) / [`page_guard.cpp`](../src/storage/page/page_guard.cpp) 新增 `OptimisticReadPageGuard`，`BufferPoolManager::CheckedOptimisticReadPage()` 只 pin frame、不拿 `FrameHeader::rwlatch_` 的共享 latch（保持 pin 防止驱逐/复用；获取失败返回 `std::nullopt`）。guard 提供 `GetVersion()`、`GetData()`/`As<T>()`，move/Drop 正确维护 pin，并暴露版本读取供校验。
3. **Epoch 延迟回收**：新增 [`epoch_reclaimer.h`](../src/include/buffer/epoch_reclaimer.h) 与 [`epoch_reclaimer.cpp`](../src/buffer/epoch_reclaimer.cpp)，由 `BufferPoolManager` 持有并传给树（实现类名为 `EpochReclaimer`，头文件提供 `EpochManager` / `EpochGuard` 等价别名；归 BPM 所有，因为 `DeletePage` 回调和 frame 生命周期属于 BPM）。读者通过 `EpochReclaimer::TryEnter()` 获取 `EpochGuard`；线程槽位首次按需注册，嵌套 guard 复用外层槽位并在最外层退出时才清空槽位。槽位耗尽时 `TryEnter()` 返回 `std::nullopt`，OLC 点查随即回退到带 latch 的 `GetValueCrabbing()`，不会阻塞在 epoch 分配上。回收时 `TryReclaim()` 在 `slots_mutex_ -> retire_mutex_` 固定锁序下推进 epoch、扫描活跃槽位的最小 epoch，区分可回收/仍需等待的记录；回调在锁外执行。若 `DeletePage()` 返回 `false`（例如仍有外部 pin），记录重新入队等待下次尝试。`BPlusTree::~BPlusTree()` 和 `BufferPoolManager::~BufferPoolManager()` 会在自身仍存活时再尝试一次回收；窗口外的外部生命周期约束仍是“BPM/DiskManager 必须比树活得久”。

**`GetValueOlc` 点查流程**（[`b_plus_tree.cpp`](../src/storage/index/b_plus_tree.cpp)）：

1. 清空本地结果，`TryEnter()` 获取 epoch guard；无槽位则直接回退 crabbing（记录 fallback）。
2. 每轮尝试先乐观 pin header：读版本必须为偶数，用 `memcpy` 把整个 `BUSTUB_PAGE_SIZE`（8192 字节）拷贝到 `alignas(64)` 的本地栈快照，再读版本确认未变且仍为偶数；只有确认稳定后才在这份快照上解析 `root_page_id_`，并把 header 的 `(guard, version)` 保留在 pinned 列表。live page 不调用任何 page accessor。
3. 从 root 开始逐层乐观 pin：每页按同样顺序做“偶数开始版本 → `memcpy` 整个 `BUSTUB_PAGE_SIZE` 到本地对齐快照 → 结束版本相等且偶数”，然后只在快照上解析 `GetSize()` / `IsLeafPage()` / `Lookup(key)` / `KeyIndex` / `KeyAt` / `ValueAt` / `IsTombstoned`；内部页的 `child_id` 或叶页命中结果/value 复制到局部变量。所有路径 guard 保留到整轮结束；空树（root 为 `INVALID_PAGE_ID`）也走 header 快照与版本复核。
4. 叶结果先放局部 `std::optional<ValueType>`，不写入调用方 `result`；随后重新检查 header、路径和叶所有已记录 guard 的当前版本等于记录的偶数版本。`GetSize() < 0` / `> GetMaxSize()`、内部页空 size、`child == INVALID_PAGE_ID` 等防御性检查也全部针对本地快照。
5. 任一 fetch 失败、版本奇数、`GetSize()` 越界（防御性）或任何版本变化都释放本轮 pinned guard 并重试；尝试达到上限（默认 8，可用 `BUSTUB_OLC_MAX_ATTEMPTS` 调整）后释放 epoch guard，再调用 `GetValueCrabbing()` 回退。
6. 只有全部版本复核通过才把局部结果拷入 `result` 并返回；因此不会返回部分路径结果。计数器 `GetOlcReadAttempts()`、`GetOlcReadRetries()`、`GetOlcReadFallbacks()` 存在于 `BPlusTree` 供测试/观测。

**必须诚实保留的边界与风险**：

- 原子版本只能让读者在事后检测到“可能看过并发写者”并重试；它**不等于**对 payload 的普通读写加锁。乐观读者读取页内普通字段、写者通过 `WritePageGuard` 修改普通字段时，在 C++ 内存模型和 TSan 下仍是数据竞争（即使最终版本校验失败而丢弃结果）。因此没有、也不应声称 OLC 模式是 TSan 0 data race 或 sanitizer 全绿；§4.1 的 W7 sanitizer 结论仅属于旧 crabbing 目标，不适用于本 OLC 实验。
- 为避免在版本校验前解析 live page 触发断言/越界，当前原型每个路径页拷贝完整固定大小 8192 字节快照（不是按页实际长度优化），解析只发生在本地快照上。快照拷贝本身仍读取 live payload，C++/TSan 数据竞争边界不变；没有做 OLC 性能基准，不能据此声称性能提升。
- 写者继续使用悲观页 latch；没有乐观写、没有迭代器/范围扫描/`IsEmpty` 的乐观下降，也没有 B-link、页 ID 复用处理或完整 OLC 的复杂路径版本树。目前 BPM 页 ID 单调递增，epoch 防的是读者仍在使用旧页时被提前回收，不是页 ID 复用代际。
- 槽位默认 `kDefaultSlots = 64`，嵌套同线程共享槽位；线程槽位按线程局部记录注册，线程退出/重入时复用或释放；若并发读者超过槽位则 OLC 点查回退 crabbing（不是错误）。
- 该实验没有覆盖基准性能结论；新测试只验证版本/guard、乐观读重试/回退、slot/epoch 生命周期、根内部/叶分裂合并下的稳定键读取和延迟回收。`scripts/linux/ci.sh` 未改未跑；`scripts/linux/run_btree_nightly.sh` 的 `TARGETS` 从 11 个增为 12 个（新增 `b_plus_tree_olc_test`，未加入默认 `ci.sh`）。

---

## 3. 已知边界与未做项

| 项目 | 现状 / 限制 |
|---|---|
| OLC（乐观锁耦合） | **仅实现 opt-in 的 OLC point-read prototype**：`GetValue` 有 FrameHeader/header 版本、乐观 pin 读、校验重试、epoch 延迟回收与失败回退 `GetValueCrabbing`；写、迭代器、范围扫描、`IsEmpty`、`GetRootPageId` 不做乐观下降，故不是完整 OLC。仅由 `BUSTUB_BTREE_CONCURRENCY_MODE=olc` 启用；默认仍 crabbing。详见 §2.7 |
| `internal_max_size_ < 3`（尤其 `= 2`） | 不支持多级单孩子内部链；触发 `BUSTUB_ENSURE(false, "single-child internal chain cannot be rebalanced safely")`。默认配置（511）及本轮新增测试/基准使用 `>= 3`；本改造没有让任意小扇出都通用 |
| `NumTombs > 0` 的 Remove | 保守地 `retain_full_path`，整条路径 + header X 保留到完成，并发度下降；基准 `writeheavy_uniform_t2`（tombstones=2）出现总吞吐回退。默认 `BPlusTreeIndex` 用 `NumTombs=0`；`NumTombs=1/2/3` 和 `-1` 只由显式模板实例/测试/基准覆盖 |
| `kGlobalLock`（旧实现） | 只作为 baseline / 回退；旧 `BeginGlobal`/`BeginGlobal(key)` 在局部 guard 存活时用 page-id 构造器再次 `ReadPage` 同一页，旧迭代器并发扫描压力下的重入/自锁风险仍在（非新默认路径）。旧分裂 Drop 重取、旧 rebalance 忽略 `DeletePage` 返回值也仅在该模式保留 |
| 构造后修改环境变量 | 模式在 `BPlusTree` 构造时解析一次；之后改 `BUSTUB_BTREE_CONCURRENCY_MODE` 不影响已构造实例。未知值静默回退 crabbing，无告警 |
| `GetConcurrencyMode()` 与 `olc` | `olc` 下 getter 返回 `kOlc`，表示进入 OLC point-read 实验分支；写和迭代器仍走 crabbing，不代表完整 OLC |
| 析构与 BPM 生命周期 | 析构会重试退休队列（OLC 走 `EpochReclaimer::TryReclaim`，其余走 `RetryRetiredPages`）；外部必须保证 `BufferPoolManager`/`DiskManager` 比 `BPlusTree` 活得久，否则存在理论悬空访问风险。OLC 的 epoch reclaimer 由 BPM 持有；槽位耗尽回退 crabbing，不阻塞等待槽位 |
| OLC 的数据竞争边界 | FrameHeader 版本是原子字段，但 payload 的普通读写没有页 latch 保护；C++/TSan 下仍可能构成数据竞争（即使版本校验后重试/回退）。**没有运行、也不声称 OLC 模式 TSan 0 data race 或 sanitizer 全绿**；旧 W7 sanitizer 结果只覆盖旧 crabbing 目标，不能套用 |
| Sanitizer（W7 独立聚焦验证；旧 crabbing 目标） | ASan：仅 `b_plus_tree_structural_conflict_test` 5/5 PASS（0 条 ASan/LSan 诊断）；TSan：在 `detect_deadlocks=0` 下 6 个聚焦目标通过、0 data race，但**默认 lock-order 检测并非全绿**（`concurrency_model` 报 8005 条 `lock-order-inversion`、rc=66，W7 归因于小 BPM frame 地址复用的锁图噪音，未发现实际跨线程 ABBA/无挂死）；UBSan：构建成功，运行被既有 `bigint_type.cpp:275` misaligned load 阻塞（rc=1），B+ 树逻辑未完成验证。均不是全量 sanitizer 矩阵，详见 §4.1；本轮未重跑，也不覆盖 OLC 模式 |
| 默认 CI 与脚本入口 | `scripts/linux/ci.sh` **未改**、未运行（相邻复制层的 target 口径/计数未动）；独立 `scripts/linux/run_btree_nightly.sh` 的 `TARGETS` 在本轮 OLC 实施后为 **12 个**（原 11 个 + `b_plus_tree_olc_test`），支持 `--sanitizer asan|tsan|ubsan` 选项。TSan 模式做 data-race 检测，lock-order 另由 watchdog/静态审查覆盖（W6 已把 `detect_deadlocks=0` 同步到 `TSAN_OPTIONS`，脚本 TSan 整套未重跑） |
| B-link 等替代结构 | 未实现 B-link 内部页高键/右链，也没有改内部页物理格式；当前所有锁协议建立在现有 BusTub 页布局和 guard 上 |
| 一致性与覆盖范围 | 没有把迭代器/`IsEmpty` 提升为快照或强一致语义；测试只覆盖特定 seed/profile/规模，见 §4；不承诺生产级或任意平台/负载下的线性扩展 |

---

## 4. 验证与基准

### 4.1 测试结果（按来源标注）

**源码用例数核对**：以下原有并发新测试文件中 `TEST(...)` 宏共 **18 个**（4+5+3+4+1+1）；本轮新增的 `b_plus_tree_olc_test.cpp` 另有 **10 个**，合计 **28 个**。旧 B+ 树 5 个测试文件共 **18 个**（4+3+4+1+6），事务索引的 `txn_index_test` 5 个、`txn_index_concurrent_test` 3 个。W6/W7 历史结果与 2026-12-21 OLC 实施结果分别标注：

| 目标 / 测试文件 | 用例数 | 覆盖重点 | 通过结果与来源 |
|---|---:|---|---|
| [b_plus_tree_concurrency_model_test.cpp](../test/storage/b_plus_tree_concurrency_model_test.cpp) | 4 | 只读精确性（点查/迭代/`IsEmpty`/`Begin(key)`/`GetRootPageId`）；不相交读写模型；共享 key 的胜者阶段；根/header 抖动 | 4/4 PASS（W1/W3 子代理报告；W6 smoke 也 PASS，日志 elapsed 11s） |
| [b_plus_tree_structural_conflict_test.cpp](../test/storage/b_plus_tree_structural_conflict_test.cpp) | 5 | 多层 split/merge/borrow、兄弟与根收缩竞争、小 BPM 驱逐/复用、页回收对账、外部 pin 叶页/header 边界 | 5/5 PASS（W1/W3 子代理报告；含 `PageReclamationRegression` 约 148–165 ms；W6 smoke PASS，4s） |
| [b_plus_tree_tombstone_concurrent_test.cpp](../test/storage/b_plus_tree_tombstone_concurrent_test.cpp) | 3 | `NumTombs` 0/1/2/3/-1 并发 churn、满墓碑队列淘汰与 rebalance、带墓碑并发迭代 | 3/3 PASS（W1/W3；W6 smoke PASS，28s） |
| [b_plus_tree_iterator_concurrent_test.cpp](../test/storage/b_plus_tree_iterator_concurrent_test.cpp) | 4 | 稳定扫描精确性、结构抖动下弱一致扫描、叶被 pin 时合并、空树/下界边界 | 4/4 PASS（W1/W3；W6 smoke PASS，5s） |
| [b_plus_tree_soak_test.cpp](../test/storage/b_plus_tree_soak_test.cpp) | 1 | `SeededMixedOperations`：种子化混合负载 + 结束时 `CheckTree` | 1/1 PASS（W1/W3 报告约 1.7–2.1 s，默认 1500 ms；W6 smoke `--profile ci --soak-ms 300` 下 PASS，日志 elapsed 0s） |
| [txn_index_crabbing_test.cpp](../test/txn/txn_index_crabbing_test.cpp) | 1 | `BPlusTreeIndex` 适配器层并发 InsertEntry/DeleteEntry/ScanKey/迭代器 | 1/1 PASS（W1/W3；W6 smoke PASS，0s） |
| [b_plus_tree_olc_test.cpp](../test/storage/b_plus_tree_olc_test.cpp) | 10 | 版本奇偶/guard move/drop/重复释放、header 版本、乐观 guard pin、epoch 嵌套/槽位耗尽/回调失败重试、BPM pin 导致 `DeletePage=false`、OLC 重试成功/超限回退、并发根抖动稳定键点查、树退休页等待 epoch 读者 | **10/10 PASS**（2026-12-21 本轮会话在 WSL 运行；见下方 OLC 验证段落） |
| 旧 B+：`b_plus_tree_insert_test` / `delete_test` / `tombstone_test` / `sequential_scale_test` / `concurrent_test` | 4 / 3 / 4 / 1 / 6 | 旧功能/乐观写/墓碑/规模/并发回归 | 4/4、3/3、4/4、1/1、6/6（W1 子代理报告，默认 crabbing；`concurrent` 另做多次 repeat；W6 smoke PASS，日志 elapsed 0/0/0/5/39s） |
| `txn_index_test` / `txn_index_concurrent_test` | 5 / 3 | 既有事务索引 SQL 层回归 | 5/5、3/3（W1 报告；**不在** 11 个 nightly smoke 目标内） |

- **原有新测试合计 18 个用例**（4+5+3+4+1+1），W1/W3 报告全部通过；2026-12-21 新增 OLC 用例 10 个，总计 28 个，本轮 OLC 结果见下。
- **W6 nightly smoke**：运行命令
  `bash scripts/linux/run_btree_nightly.sh --build-dir build-btree-tests --no-build --seeds 20261218 --profile ci --soak-ms 300 --out /var/tmp/btree_nightly_smoke`
  结果在 `/var/tmp/btree_nightly_smoke/summary.txt`：11 个目标（5 个旧 B+ + 6 个新增）全部 `PASS`，总耗时约 92s。本文档作者核对了该 summary 的 11 行 PASS 与各目标 elapsed；完整日志在 `/var/tmp/btree_nightly_smoke/logs/seed-20261218/`。
- **W7 独立探针与额外 fuzz（均非仓库测试）**：据 W1/W7 子代理报告，W7 另做 4 组独立 probe 配置，页泄漏计数均为 0；W1/W7 另有 19 组 + 60 组临时 fuzz 通过。这些是**子代理临时探针/报告**，没有作为仓库测试目标落盘，只作辅助证据，不能替代上表仓库用例复跑。
- **W7 sanitizer 独立验证（只读；重配置 `build-tsan` / `build-asan` / `build-ubsan`，由 W7 子代理执行并报告，非本文档作者复跑）**：
  - **ASan**：`b_plus_tree_structural_conflict_test` **5/5 PASS**，6s，rc=0，0 条 ASan/LSan 诊断。仅此目标，不代表全部目标跑过 ASan。
  - **TSan（`-fsanitize=thread -g -O1`，data-race 口径）**：设置 `TSAN_OPTIONS="halt_on_error=0:detect_deadlocks=0"` 后，6 个聚焦目标全部 rc=0、0 条 TSan warning（0 data race）：`concurrency_model` 4/4（30s）、`structural` 5/5（16s）、`iterator_concurrent` 4/4（11s）、`txn_index_crabbing` 1/1（<1s）、`soak` 1/1（`BTREE_SOAK_MS=300`，1s）、`tombstone_concurrent` 3/3（`BTREE_TEST_PROFILE=smoke`，44s）。
  - **TSan 默认 lock-order 检测并非全绿（必须单列）**：不加 `detect_deadlocks=0` 时，`b_plus_tree_concurrency_model_test` 报 **8005 条 `lock-order-inversion (potential deadlock)`**，退出码 66；告警全部定位在 [`page_guard.cpp:210`](../src/storage/page/page_guard.cpp#L210) / [`page_guard.cpp:43`](../src/storage/page/page_guard.cpp#L43) 的 `FrameHeader::rwlatch_`。W7 分析：TSan 按 frame 地址建锁图，而小 BPM 会复用 frame 地址；`InsertCrabbing` 持叶取新右页（[b_plus_tree.cpp:1242](../src/storage/index/b_plus_tree.cpp#L1242)）与 `TryLeafLocalPrelude` 的 parent→child（[b_plus_tree.cpp:728](../src/storage/index/b_plus_tree.cpp#L728)）跨时间构成环，样本中环的两条边由同一线程在不同时间取得；运行无挂死、0 data race，W7 未发现实际跨线程 ABBA。这是已知的锁图噪音，需单列/进一步消噪，**不能写成“TSan 零告警”**，也不能只凭该默认报错判定存在真实死锁。
  - **UBSan**：`build-ubsan` 构建成功，但运行 rc=1，立即在既有 [`src/type/bigint_type.cpp:275`](../src/type/bigint_type.cpp#L275) 报 `runtime error: load of misaligned address ...`（调用链 `BigintType::DeserializeFrom ← GenericKey<8>::ToValue ← GenericComparator<8>::operator()`，位于 `CheckTree` 比较路径）。该文件不是本次改动；UBSan 下 B+ 树逻辑**未完成完整验证**，不能称通过。
  - **脚本口径**：`scripts/linux/run_btree_nightly.sh` 的 TSan 模式做 data-race 检测，lock-order 另由 watchdog/静态审查覆盖；W6 已把 `detect_deadlocks=0` 同步进其 `TSAN_OPTIONS`，并完成 `bash -n`/`--help`/缺失构建目录的轻量路径检查，但未用它重跑 TSan 整套。上述 TSan 结果是 W7 独立运行，**不是**“脚本 TSan 整套已重跑”。
- **2026-12-21 OLC prototype 验证（本轮会话实际运行，WSL Ubuntu，`build-btree-tests`，`RelWithDebInfo`）**：
  - `./build-btree-tests/test/b_plus_tree_olc_test --gtest_brief=1`：**10/10 PASS**（约 38 ms，快照修正后重跑）；覆盖 §2.7 所列版本/guard/快照解析/重试/回退/epoch/并发根抖动/延迟回收。
  - 默认模式 nightly smoke：`bash scripts/linux/run_btree_nightly.sh --build-dir build-btree-tests --no-build --seeds 20261218 --profile ci --soak-ms 1000 --out /tmp/btree_snapshot_default` → **`RESULT: PASS (12/12, elapsed=77s)`**（12 个目标，包含原 11 个与新增 OLC 目标；OLC 目标内部用 `ScopedEnv` 切到 `olc` 做其自身用例）。
  - OLC 模式整组 smoke：`BUSTUB_BTREE_CONCURRENCY_MODE=olc bash scripts/linux/run_btree_nightly.sh --build-dir build-btree-tests --no-build --seeds 20261218 --profile ci --soak-ms 1000 --out /tmp/btree_snapshot_olc` → **`RESULT: PASS (12/12, elapsed=78s)`**。日志在 `/tmp/btree_snapshot_default/`、`/tmp/btree_snapshot_olc/`（临时目录，非仓库文件）。
  - `bash -n scripts/linux/run_btree_nightly.sh` 通过；`scripts/linux/ci.sh` 未修改也未运行；没有运行全量 `ctest` 或基准，也没有把 OLC 用例跑过 sanitizer。上述只是单 seed（`20261218`）、`ci` profile、`soak-ms=1000` 的 smoke，不是多 seed nightly 或性能结论。
- **仍未覆盖**：`scripts/linux/ci.sh` 未修改也未运行；W6 的历史 smoke 只覆盖旧的 11 个目标、单 seed（`20261218`）、`ci` profile、`soak-ms=300` 的一次冒烟，不是完整 nightly 矩阵，也不等于所有 seed/平台通过；sanitizer 只覆盖 W7 上述旧 crabbing 聚焦目标，不是全目标 × 多 seed 的全量矩阵。**OLC prototype 未运行 TSan/ASan/UBSan；其原子版本不消除 payload 普通读写在 C++/TSan 下的数据竞争，不能声称 OLC TSan 0 data race 或 sanitizer 全绿。**

### 4.2 基准条件与复现

最终数据目录：[artifacts/bench/w4/main/](../artifacts/bench/w4/main/)。权威汇总为 [summary.tsv](../artifacts/bench/w4/main/summary.tsv)；每个用例另有 `*.json`、`*.human.txt`、`*.err`。`manifest.tsv` 记录 16 行 `rc=0`。最终 16 行均 `passed=True`、`verify_pass=True`、`failures=0`，每行 `rounds=3`。

- 构建/环境：`build-btree-tests`，`RelWithDebInfo`，gcc 15.2.0，Linux，`hardware_threads=16`；8 个 worker 线程；未做 CPU pin（JSON `pin_cpus.requested=false`、`applied=false`）。
- 工作区：git HEAD `fb95f78` + 未提交改动（JSON 元数据 `git_head=fb95f78`、`build_type=RelWithDebInfo`，两者 `*_source=cli`；最终产物时间晚于最新源码修改）。
- 负载：`keys=100000`，`bpm=1024`，`scan-length=256`，`seed=424242`，`repeats=3`，每轮 `warmup-ms=500` + `duration-ms=1500`（每轮新建树；吞吐取 3 轮中位数）。
- 墓碑：除 `writeheavy_uniform_t2` 用 `--tombstones 2`（JSON `tombstones_effective_capacity=2`）外均为 0。`t2` 的 `leaf_max_size=509`，`t0` 为 `510`（墓碑索引缓冲占槽）；`internal_max_size=511`。
- 角色分布：`readonly_uniform_t0` = 8R；`mixed_uniform_t0` / `mixed_zipf_t0` / `mixed_hotspot_t0` = 5R/3W；`writeheavy_uniform_t0` / `writeheavy_uniform_t2` = 2R/6W；`scan_uniform_t0` = 8S；`mixed_scanwriters_t0` = 4R/2W/2S（`--read-ratio 50 --scan-ratio 25`）；`mixed_zipf_t0` 的 `--zipf-s 1.1`；`mixed_hotspot_t0` 走 hotspot key 计划。
- 延迟口径：JSON 说明 `steady_clock::now` 包住公开操作及其校验，线程本地 log-linear 直方图（每倍频程 4 个子桶），分位数为桶中点近似值、max 为精确值；开销计入。下表 p99 由 `summary.tsv` 的纳秒值换算/四舍五入。

代表性复现命令（**注意**：原 JSON 的 `reproduce.argv` 指向 `artifacts/bench/w4/main/...`，直接重跑会覆盖最终产物；复现时把 `--json` 换到新的输出路径）：

```bash
# WSL，仓库根目录；把 --concurrency-mode 换成 global 即基线同条件复现
./build-btree-tests/bin/bustub-btree-bench \
  --duration-ms 1500 --warmup-ms 500 --repeats 3 \
  --keys 100000 --bpm-size 1024 --seed 424242 \
  --git-head fb95f78 --build-type RelWithDebInfo \
  --workload write-heavy --distribution uniform --tombstones 0 \
  --threads 8 --scan-length 256 --concurrency-mode crabbing \
  --json /var/tmp/btree_bench_repro/writeheavy_uniform_t0_crabbing.json
```

其余用例替换 `--workload/--distribution/--tombstones/--read-ratio/--scan-ratio`：read-only；mixed+uniform；write-heavy+uniform+tombstones 2；scan+uniform；mixed+uniform+`--read-ratio 50 --scan-ratio 25`；mixed+zipf+`--zipf-s 1.1`；mixed+hotspot。每个产物 JSON 的 `reproduce.argv` 保存了原始完整参数。

### 4.3 最终实测表（`summary.tsv`，global → crabbing）

| 用例（角色） | 总吞吐 ops/s：global → crabbing | 变化 | 写吞吐 ops/s：global → crabbing | 写 p99：global → crabbing |
|---|---:|---:|---:|---:|
| `readonly_uniform_t0`（8R） | 264,779 → 312,869 | **+18.2%** | 0 → 0 | — |
| `mixed_uniform_t0`（5R/3W） | 299,830 → 287,779 | **−4.0%** | 3.3 → 93,783 | 1,476.4 ms → 147.5 µs |
| `writeheavy_uniform_t0`（2R/6W） | 181,825 → 262,511 | **+44.4%** | 3,874 → 184,712 | 1,441.8 µs → 147.5 µs |
| `writeheavy_uniform_t2`（2R/6W，tombstones=2） | 173,666 → 156,291 | **−10.0%** | 3,804 → 35,089 | 1,441.8 µs → 1,441.8 µs |
| `scan_uniform_t0`（8S） | 161,687 → 216,654 | **+34.0%** | 0 → 0 | — |
| `mixed_scanwriters_t0`（4R/2W/2S） | 239,382 → 285,260 | **+19.2%** | 2.7 → 64,477 | 1,476.4 ms → 147.5 µs |
| `mixed_zipf_t0`（5R/3W，zipf s=1.1） | 335,081 → 301,797 | **−9.9%** | 4.0 → 103,225 | 1,476.4 ms → 147.5 µs |
| `mixed_hotspot_t0`（5R/3W，hotspot） | 390,659 → 378,695 | **−3.1%** | 8.0 → 14,884 | 1,476.4 ms → 1,179.6 µs |

补充明细（同一 `summary.tsv`）：

- `scan_uniform_t0` 的扫描 entries：**41.34M → 55.40M entries/s**（41,344,510.99 → 55,403,014.06）。
- `mixed_uniform_t0` 读吞吐 299,826 → 193,995 ops/s；`writeheavy_uniform_t0` 读吞吐 177,950 → 77,799 ops/s；`mixed_zipf_t0` 读吞吐 335,078 → 201,328 ops/s；`mixed_hotspot_t0` 读吞吐 390,653 → 361,867 ops/s；`mixed_scanwriters_t0` 读 187,974 → 167,280、scan 51,405 → 53,503 ops/s。
- `summary.tsv` 共 16 行（8 个用例 × `global`/`crabbing` 两种模式），全部 `passed=True`、`verify_pass=True`、`failures=0`；每个用例各有 JSON、human、err 三份数据文件；终态全量点查/扫描校验通过。
- **不要误用 `old_vs_new_total.tsv`**：最终 `main/` 里该文件的 `old_*` 列来自中间产物目录 `main_pre_finalcore_20261219/`（对比旧产物 → 最终 `main`），不是本文的 `global` 基线 vs `crabbing` 对比。本文表全部直接取最终 `summary.tsv` 的 `mode=global` 与 `mode=crabbing` 行（并核对了 JSON 的 `metadata/config/summary`）。

### 4.4 结果解释（包含负面结果）

1. **基线写者饥饿**：`global` 在 `mixed_uniform_t0` 写吞吐只有 3.3 ops/s、写 p99 1.476 s（接近 1.5 s 测量轮）；`writeheavy_uniform_t0` 写 3,874 ops/s、写 p99 1,441.8 µs；`mixed_zipf_t0` 写 4.0 ops/s、p99 1.476 s；`mixed_hotspot_t0` 写 8.0 ops/s、p99 1.476 s。也就是说 `global` 的总吞吐主要是读吞吐，写者被严重压制；只看总 ops 会掩盖写延迟与写吞吐问题。改成 crabbing 后写吞吐/p99 明显改善（如 `mixed_uniform_t0` 写 3.3 → 93,783 ops/s、p99 1,476.4 ms → 147.5 µs；`writeheavy_uniform_t0` 写 3,874 → 184,712 ops/s、p99 1,441.8 µs → 147.5 µs）。
2. **总吞吐并非全面提升**：写者真正并行后，读者会和写者争用页锁、CPU 和缓存，因此 `mixed_uniform_t0` 总吞吐 −4.0%、`mixed_zipf_t0` −9.9%、`mixed_hotspot_t0` −3.1%，read 吞吐分别从 299,826→193,995、335,078→201,328、390,653→361,867。`mixed_scanwriters_t0` 总吞吐 +19.2% 但读吞吐也从 187,974 降到 167,280，scan 略升到 53,503。`writeheavy_uniform_t0` 总吞吐 +44.4% 的同时读吞吐从 177,950 降到 77,799。这个取舍是预期中的，不应写成“全面提升”。
3. **纯读/纯扫描的收益**：`readonly_uniform_t0` 总吞吐 +18.2%；`scan_uniform_t0` 总吞吐 +34.0%，entries +34.0%。这与 crabbing 读路径去掉整树共享锁、`Begin` 不再走旧的双重取页/额外 pin 开销相符；本轮没有做 profiling，不能把 +18.2%/+34.0% 全归因于单一因素，绝对值也受机器环境影响。
4. **tombstones=2 的保守回退**：`writeheavy_uniform_t2` 总吞吐 −10.0%（173,666→156,291）；写吞吐虽从 3,804 提到 35,089，但仅为 `t0` crabbing 的 184,712 的约 19%，写 p99 仍为 1,441.8 µs（与基线持平），读吞吐也从 169,862 降到 121,202。直接原因是 `NumTombs > 0` 触发 `retain_full_path`：Remove 全程保留 header X 与整条路径写 guard，并且墓碑重放可能在借/并时触发额外重建/重试，限制并发。默认 `BPlusTreeIndex` 为 `NumTombs=0`，所以这是“正确性优先”的保守分支代价，不是默认路径的普遍表现。
5. **热点与绝对波动**：`mixed_hotspot_t0` 总吞吐 −3.1%，虽然写吞吐和写 p99 改善（8.0 → 14,884，1,476.4 ms → 1,179.6 µs），热点键争用仍使读吞吐下降。本次数据仅来自单机、未 pin CPU、单个 seed、3 轮中位数的一次实验；不同机器、核数、调度与负载下绝对值/百分比可能明显变化，不能外推为生产级结论。

---

## 5. 面试讲法

### 5.1 3 分钟口述骨架

1. **为什么整棵树一把锁（约 20 秒）**：原实现每棵 `BPlusTree` 一个 `shared_mutex`，点查/迭代/`IsEmpty` 拿 shared，`Insert`/`Remove` 拿 unique。它把跨页路径、根/header 修改和页回收都简单串起来了，但任意写者会挡住所有读者，写者之间也完全串行；本次基准里 `global` 在混合负载下写 p99 接近 1.5 秒轮长，写重负载 `writeheavy_t0` 写吞吐也只有 3,874 ops/s。
2. **直接删树锁会坏什么（约 30 秒）**：叶查找只返回 page id，不持 guard；没有树锁后，查到的叶可能在重新 pin 前被合并，根也可能在 header 里被替换；分裂/合并还要同时保护父节点和兄弟，写者需要清楚的 header→root→child 锁序。另外迭代器返回后只持叶 guard、不持树锁，写者合并时要等 pin 释放；旧 `Begin` 还在局部 guard 未析构时重复 `ReadPage` 同一页，旧 rebalance 又忽略 `DeletePage` 的 `false`。这些都不能靠“直接删锁”解决。
3. **怎么改（约 60 秒）**：读侧是 read-crabbing：header S → root S → child S，先 pin 孩子再放父；`Begin` 把叶 guard move 给迭代器，扫描按页 hand-over-hand，严格递增、跳墓碑但只是弱一致，不是快照。写侧是 write-crabbing：`WritePath` 保存页 guard；插入时非叶孩子 `size < internal_max_size_` 就可释放祖先和 header 继续走；删除时非叶孩子 `size > internal_min_size_` 才释放祖先，否则保留路径。叶满时在叶 X 下原地分裂重建左右页再向父传播，不再 Drop 重取；叶下溢在父 X 下按 `left -> target -> right` 借/并，内部页在祖父 X 下按同序传播；根变化都在 header X 下进行。为了保住旧乐观测试的 1 次写，我们保留了叶本地快速路径：只取父 S（或根叶时 header S）再取叶 X，原地插/删；一旦要改父 separator、分裂、合并或可能把根清空，就释放 guard 回到完整写路径，不做读锁升级。合并/塌缩的页在本线程释放 guard 后 `RetirePage`，`DeletePage` 因外部 pin 失败就进队列，由后续任一入口、删除成功后的顺手重试或析构来清理。
4. **OLC prototype 做了什么、没做什么（约 25 秒）**：本轮只做 opt-in 的 **OLC point-read prototype（optimistic readers + pessimistic writers）**：`GetValue` 用 `FrameHeader` 内存版本（header/root/路径/leaf）做乐观读校验；每个页先在开始偶数版本后 `memcpy` 整个 `BUSTUB_PAGE_SIZE` 到 `alignas(64)` 本地快照，再读结束版本，只有稳定时才在快照上做 `GetSize/Lookup/KeyIndex/ValueAt` 解析，避免版本校验前碰 live page 触发结构断言/越界。失败重试，超过 `BUSTUB_OLC_MAX_ATTEMPTS` 或 epoch 槽位耗尽后回退 `GetValueCrabbing`；`RetirePage` 在 OLC 分支进入 `EpochReclaimer` 延迟回收，`DeletePage` 失败重新入队。写、迭代器、`IsEmpty`、`GetRootPageId` 仍是悲观 crabbing，不是完整 OLC；版本校验和快照拷贝也不消除 payload 普通读写在 C++/TSan 下的数据竞争，不能按“全树 OLC/TSan 0 race”讲。
5. **测试与证据边界（约 20 秒）**：仓库现有旧并发模型、结构冲突、墓碑、迭代器、soak、适配器测试（旧并发新增用例 18 个），本轮新增 `b_plus_tree_olc_test` 10 个用例，共 28 个新增用例。历史 W6 nightly smoke 是 11 个目标全 PASS；本轮 2026-12-21 在 WSL 以单 seed `20261218`/`ci`/`soak-ms=1000` 运行了默认和 `olc` 两套 nightly 脚本，均为 12/12 PASS（新增 OLC 目标），并单独运行新 OLC 测试 10/10 PASS。页回收有 `PageReclamationRegression` 与 OLC 的 epoch 延迟回收测试；独立审查还抓出并修了旧 crabbing 内部合并漏 `RetirePage` 的泄漏。W7 旧 crabbing 的 sanitizer 聚焦结果是：ASan 的 structural 5/5 且 0 条 ASan/LSan 诊断；TSan 在 `detect_deadlocks=0` 下 6 个聚焦目标全过、0 data race，但默认 lock-order 检测报 8005 条由小 BPM frame 地址复用造成的 `lock-order-inversion`（rc=66，无挂死、未发现实际跨线程 ABBA），必须单列；UBSan 构建成功但被既有 `bigint_type.cpp:275` misaligned load 挡住（rc=1），未完成 B+ 树验证。**OLC 模式没有跑 sanitizer，且其 payload 读写本身存在 C++ 数据竞争风险**；`ci.sh` 未改未跑，不能笼统说 sanitizer 全通过或“TSan 零告警”。
6. **基准正反结果（约 25 秒）**：纯读 +18.2%、纯扫描 +34.0% 且扫描 entries 41.34M→55.40M/s；`writeheavy_t0` 总吞吐 +44.4%，写 3,874→184,712、p99 1,441.8 µs→147.5 µs；`mixed_scanwriters` +19.2%。但 `mixed_uniform` 总吞吐 −4.0%：基线总吞吐主要是被饿着的读者贡献的读吞吐，写者真正并发后读会变慢；`mixed_zipf` −9.9%、`mixed_hotspot` −3.1% 同理。`writeheavy_t2`（tombstones=2）总吞吐 −10.0%，因为墓碑保守路径锁住整条路径和 header，写只有 35,089。结论是“写延迟/写吞吐和纯读扫描改善，热点和墓碑场景有明确代价”，不是全面提升，也仅是一台机器、一个 seed、未 pin CPU 的一次实测。

### 5.2 常见追问（10 个）

1. **怎么保证不死锁？锁序具体是什么？**

   所有路径统一“祖先先于后代、同父兄弟从左到右”：读和插入下降是 header → root → … → parent → child；删除下降同理（保守模式额外保留 header）；叶/内部再平衡在父/祖父 X 下按 `left → target → right` 取孩子，借左或并左时先释放 target 再取 `left → target`，借右/并右时持 target 再取 `right`；迭代器/`IsEmpty` 是当前叶 → next 叶。安全节点释放祖先时，都是**先取得孩子写 guard，再丢弃祖先 guard**，不会留下无锁窗口。

2. **读→写没有 upgrade，快速路径怎么不退化成死锁？**

   快速路径只用父 S 保护下降，到了叶先把临时叶 S `Drop`，再取叶 X，不等锁升级；如果需要改父 separator、叶满分裂或叶下溢要 rebalance，就返回 `nullopt` 并让所有局部 guard 析构，再从 `InsertCrabbing`/`RemoveCrabbing` 的 header→root 写路径重新开始。也就是说它没有“持有叶读锁等写锁”的路径。

3. **ABA / header 版本问题怎么处理？为什么 OLC 需要版本？**

   默认 crabbing 不是 OLC：页 ID 在本 BPM 里单调分配，`RetirePage` 只有在 pin 为 0、`DeletePage` 成功后才真正回收，所以本线程持有 guard 期间该页不会被复用；header 的 root 更新都在 header X 下进行，读者每轮操作重新从 header 读 root。本轮 OLC prototype 的重点正是补上这些校验：`FrameHeader::version_` 用偶数/奇数表示稳定/写中，header 页也通过 `WritePageGuard` 维护版本；`GetValueOlc` 在乐观 pin 下先把整页 `memcpy` 到对齐本地快照，再用版本差确认稳定并在快照上解析（header/路径/leaf 一视同仁），记录版本、局部拷贝结果，最后复核全部版本仍等于记录的偶数版本，否则重试，超限回退 crabbing；`EpochReclaimer` 防止读者尚在树内时旧页被提前 `DeletePage`。边界是：这只覆盖点查，快照拷贝仍读 live payload，C++/TSan 下不是 race-free，不能扩展成完整 OLC 的承诺。

4. **页回收为什么不用立即 `DeletePage`？和 epoch 有什么差别？**

   `DeletePage` 在页仍被 pin 时返回 `false` 且不删（[buffer_pool_manager.cpp](../src/buffer/buffer_pool_manager.cpp)）。默认 crabbing 路径在合并/塌缩时可能还有迭代器或其他线程的 `ReadPageGuard`，所以本线程先 `Drop` guard 再 `RetirePage`，失败就进 `retired_pages_`，由入口、成功的删除之后或析构重试；这不是 epoch，只是 pin 计数 + 延迟队列，清空队列的时机必须保证外部 BPM 还活着。OLC 分支改为 `EpochReclaimer::Retire`：读者登记槽位/epoch，`TryReclaim` 推进 epoch、扫描活跃读者的最小 epoch，只回收退休 epoch 更旧的页；`DeletePage` 返回 `false`（例如仍有 pin）时记录重新入队，读者最外层 guard 退出、树/BPM 析构时再尝试。epoch 只防“读者仍在用时提前回收”，页 ID 仍是单调分配，不是复用代际方案。

5. **墓碑 `NumTombs > 0` 的安全条件是什么？为什么 `t2` 慢？**

   `MarkTombstone` 只有队列满或 `NumTombs=0` 才物理删；`RebuildLeafPage` 重放墓碑时，合并/借来的页可能再次物理淘汰记录，造成实际大小二次下降。所以 `RemoveCrabbing` 在 `NumTombs>0` 时 `retain_full_path=true`，全程持整条路径和 header X，`RebalanceLeaf`/`PropagateInternalUnderflow` 按重建后的真实 size 判断，借/并后仍不足就 `continue` 有限重试。正确性优先导致并发度下降：`writeheavy_uniform_t2` 总吞吐 −10.0%，写 35,089 ops/s（t0 是 184,712），p99 1.44 ms；默认 `BPlusTreeIndex` 用 `NumTombs=0`。

6. **迭代器是快照吗？为什么可以说是弱一致但不丢 anchor？**

   不是快照。`Normalize` 在持当前叶 S 时取下一页 S，再释放旧页，所以写者不能在这一步把当前页拆掉或把下一页合并走；扫描严格按照叶内升序和叶链向右推进，跳过墓碑，因此 key 严格递增唯一、不输出越界数据且一定终止。但它不冻结整棵树：在迭代器释放某叶后，该叶发生的并发插入/删除对后续可见性不保证；稳定 anchor 只会位于当前/未来叶中，不会被已跳过的位置丢掉。测试只承诺这种弱一致契约，不承诺线性化范围扫描。

7. **为什么 `mixed_uniform` 总吞吐反而下降？基线不是更慢吗？**

   基线 `global` 的总吞吐主要来自 5 个读线程（`mixed_uniform` 读 299,826 ops/s，写只有 3.3 ops/s，写 p99 1.48 s）；写者大部分时间拿不到 unique 锁，几乎被饿死，所以总吞吐看起来不低。crabbing 下写者真正跑起来（写 93,783 ops/s、p99 147.5 µs），但读者开始和写者争页锁/CPU/缓存，读降到 193,995，读写合计 287,779，比基线的 299,830 低 4.0%。这不是写变慢，而是基线总吞吐掩盖了写饥饿；类似地，写重、zipf 和 hotspot 也各有取舍。

8. **为什么 `writeheavy_uniform_t2` 总吞吐下降 10%，而写吞吐明明提高了？**

   同第 5 点：`NumTombs=2` 走 `retain_full_path`，Remove 全程持 header X 与整条路径，结构性修改被大幅串行化；写从 3,804 提到 35,089 仍远低于 t0 crabbing 的 184,712，p99 仍 1.44 ms；读者也被 header X 和路径锁拖慢（读 169,862→121,202），所以总吞吐 173,666→156,291（−10.0%）。这说明墓碑模式的并发优化是当前明确未做完的部分，不是默认索引路径的普遍现象。

9. **`internal_min_size_` 为什么改？和原来的 `GetMinSize` 有什么区别？**

   原来 `BPlusTreePage::GetMinSize()` 对内部页用 `max/2`，当 `internal_max_size_=3` 时下界为 1，容易形成单孩子内部链，导致 rebalance 难以安全判定“根塌缩还是继续传播”。新成员把 `>=3` 的内部最小大小设为 `max(2, max/2)`，实际只在 `max=3` 时从 1 提到 2；`max>=4` 与旧值相同。叶下界仍是 `(leaf_max_size_+1)/2`。对 `<3`（尤其 2）没有把单孩子链逻辑做通用，遇到会触发 `BUSTUB_ENSURE`，本轮新增测试和基准都用 `>=3`；这属于已知限制。

10. **和 B-link 比，为什么不做 B-link？B-link 能解决一切吗？**

    B-link 在内部页加高键和右链，读者在找不到时沿右链走，通常能减少父节点锁保持并提升某些并发下降性能；但需要改内部页格式、初始化/分裂/合并与所有访问路径，工作面和回归风险都大。当前方案在现有 BusTub 页布局内用父/header latch + 安全节点释放 + 叶链实现，不动磁盘/页面格式。B-link 也不自动解决 header 更换、页回收 pin/epoch、旧 `Begin` 双重取页或弱一致迭代器的问题；所以本轮没有做 B-link，也不声称它是所有负载的最优解。

---

## 6. 变更清单、命令与证据索引

### 6.1 本次 B+ 树改造相关文件（工作区未提交）

- 生产代码（原有 crabbing）：[`src/include/storage/index/b_plus_tree.h`](../src/include/storage/index/b_plus_tree.h)（`ConcurrencyMode`、`WritePath`、新私有方法、`internal_min_size_`、退休队列成员）；[`src/storage/index/b_plus_tree.cpp`](../src/storage/index/b_plus_tree.cpp)（模式解析、旧 `*Global` 保留、crabbing 读写/rebalance、快速路径、页回收）；[`src/include/storage/index/index_iterator.h`](../src/include/storage/index/index_iterator.h)、[`src/storage/index/index_iterator.cpp`](../src/storage/index/index_iterator.cpp)（guard 构造器与 hand-over-hand `Normalize`）。
- OLC prototype 新增/修改：`src/include/buffer/epoch_reclaimer.h`、`src/buffer/epoch_reclaimer.cpp`（epoch/槽位/退休队列）；`src/include/buffer/buffer_pool_manager.h`、`src/buffer/buffer_pool_manager.cpp`（`FrameHeader::version_`、`BeginWriteVersion`/`EndWriteVersion`、`CheckedOptimisticReadPage`、BPM 持有 epoch reclaimer）；`src/include/storage/page/page_guard.h`、`src/storage/page/page_guard.cpp`（`OptimisticReadPageGuard`、`WritePageGuard` 版本钩子与 move/drop）；`src/include/buffer/traced_buffer_pool_manager.h`（转发乐观读与回收器）；`src/storage/index/b_plus_tree.cpp`（`GetValueOlc`、重试上限与回退、OLC 退休页接入）；`src/buffer/CMakeLists.txt`（加入 `epoch_reclaimer.cpp`）。
- 基准工具：`tools/btree_bench/btree_bench.cpp`（可复现并发基准、并发模式 CLI 与 JSON/human 输出；本轮基准由它生成，`summary.tsv` 由 W4 运行汇总得到）。
- 新增测试/夹具：`test/include/storage/b_plus_tree_test_harness.h`；`test/storage/b_plus_tree_concurrency_model_test.cpp`、`b_plus_tree_structural_conflict_test.cpp`、`b_plus_tree_tombstone_concurrent_test.cpp`、`b_plus_tree_iterator_concurrent_test.cpp`、`b_plus_tree_soak_test.cpp`；`test/txn/txn_index_crabbing_test.cpp`；**本轮新增** `test/storage/b_plus_tree_olc_test.cpp`（10 个 OLC/版本/epoch 用例）。
- 脚本：`scripts/linux/run_btree_nightly.sh`（独立 nightly 入口；本轮 TARGETS 由 11 增至 12，加入 `b_plus_tree_olc_test`；未改 `scripts/linux/ci.sh`）。
- 基准产物：`artifacts/bench/w4/main/`（最终 16 组 JSON/human/err + `summary.tsv`、`old_vs_new_total.tsv`、`manifest.tsv`；注意 `old_vs_new_total.tsv` 是中间产物→最终产物对比，见 §4.3）。
- 文档：本文件 `docs/B+树并发控制_LatchCrabbing实践.md`，以及 `docs/README.md` 中仅追加的本文件索引行。未改 `docs/项目文件地图.md`（其 HEAD 为 CRLF，避免无谓整文件 diff；按最小改动原则省略该可选登记）。

### 6.2 常用命令

```bash
# 1) 独立 nightly 入口的 smoke（W6 实际运行配置；不是 sanitizer）
bash scripts/linux/run_btree_nightly.sh \
  --build-dir build-btree-tests --no-build --seeds 20261218 \
  --profile ci --soak-ms 300 --out /var/tmp/btree_nightly_smoke

# 2) 单独运行新测试之一（WSL，仓库根；其余目标同理）
BTREE_TEST_SEED=20261218 BTREE_TEST_PROFILE=ci \
  ./build-btree-tests/test/b_plus_tree_concurrency_model_test

# 3) 文档静态检查（交付前已运行，要求输出 [docs-lint] ok）
bash scripts/linux/lint_docs.sh

# 4) 空白检查：已跟踪的 docs/README.md 直接检查；新增未跟踪文档需单独用 --no-index --check
git diff --check -- docs/README.md
# 新文件与 /dev/null 有差异，退出码为 1 属正常；没有空白告警即通过
git diff --no-index --check /dev/null 'docs/B+树并发控制_LatchCrabbing实践.md'

# 5) 本轮 OLC prototype 验证（默认与 olc 模式各一套；WSL，build-btree-tests 已构建）
./build-btree-tests/test/b_plus_tree_olc_test --gtest_brief=1
bash scripts/linux/run_btree_nightly.sh --build-dir build-btree-tests --no-build \
  --seeds 20261218 --profile ci --soak-ms 1000 --out /tmp/btree_snapshot_default
BUSTUB_BTREE_CONCURRENCY_MODE=olc bash scripts/linux/run_btree_nightly.sh \
  --build-dir build-btree-tests --no-build --seeds 20261218 --profile ci \
  --soak-ms 1000 --out /tmp/btree_snapshot_olc
```

`scripts/linux/run_btree_nightly.sh` 当前会按 `TARGETS` 顺序运行 **12 个目标**（5 个旧 B+ + 6 个并发/soak 测试 + 1 个 OLC prototype 测试），每个目标有独立日志和 timeout；脚本支持 `--sanitizer asan|tsan|ubsan` 与对应标记扫描。其 TSan 模式做 data-race 检测，lock-order 另由 watchdog/静态审查覆盖（W6 已把 `detect_deadlocks=0` 同步进其 `TSAN_OPTIONS`）；本轮未重跑该脚本的 TSan 整套，§4.1 的 TSan 结果是 W7 独立聚焦运行（旧 crabbing 目标），不适用于 OLC。

### 6.3 证据路径

- 最终基准表：[summary.tsv](../artifacts/bench/w4/main/summary.tsv)；运行清单：[manifest.tsv](../artifacts/bench/w4/main/manifest.tsv)；示例 JSON：[mixed_uniform_t0_crabbing.json](../artifacts/bench/w4/main/mixed_uniform_t0_crabbing.json)；示例 human 输出（含每轮明细）：[writeheavy_uniform_t2_crabbing.human.txt](../artifacts/bench/w4/main/writeheavy_uniform_t2_crabbing.human.txt)。
- W6 smoke（WSL 临时目录，非仓库文件）：`/var/tmp/btree_nightly_smoke/summary.txt`（11 行 PASS）、`/var/tmp/btree_nightly_smoke/logs/seed-20261218/*.log`。
- 新测试源码：上文表内 6 个链接；代表性回归 `PageReclamationRegression`：[b_plus_tree_structural_conflict_test.cpp:532](../test/storage/b_plus_tree_structural_conflict_test.cpp#L532)。
- 2026-12-21 OLC prototype 本地运行证据（快照修正后）：`/tmp/btree_snapshot_default/summary.txt`（12/12 PASS）、`/tmp/btree_snapshot_olc/summary.txt`（12/12 PASS）与各自 `logs/seed-20261218/*.log`（WSL 临时目录，非仓库文件）；新测试源码 [`b_plus_tree_olc_test.cpp`](../test/storage/b_plus_tree_olc_test.cpp)。
- Sanitizer 证据：W7 报告（重配置 `build-tsan` / `build-asan` / `build-ubsan` 的独立运行）；结果详见 §4.1，本文档作者未复跑。
- 证据归属：W1/W3/W6 的测试/冒烟结果与 W7 的 sanitizer/临时探针结果为**子代理报告**（主控汇总），非本文档作者独立复跑；本文档作者核对了源码用例数、最终基准表和 W6 smoke summary。

### 6.4 本轮明确未做 / 不要写成已完成

- 已实现 opt-in **OLC point-read prototype**（仅 `GetValue` 乐观读 + 版本校验/重试、epoch 延迟回收；默认仍 crabbing），**不是完整 OLC**：没有乐观写/迭代器/范围扫描下降、没有 B-link、没有页 ID 复用代际；OLC 模式未跑 sanitizer，且 payload 普通读写仍可能被 C++/TSan 报数据竞争，不能声称 OLC TSan 0 data race 或 sanitizer 全绿。
- 未支持 `internal_max_size_ < 3` 的多级单孩子内部链；未把 B-link 纳入实现。
- 未优化 `NumTombs > 0` 的并发度：完整 Remove 保守保留整条路径与 header X，基准 `t2` 已体现回退。
- Sanitizer 不能写成“全部通过 / 零告警”：TSan 仅在 `TSAN_OPTIONS="halt_on_error=0:detect_deadlocks=0"` 下 6 个聚焦目标通过、0 data race；默认 lock-order 检测仍非全绿（`concurrency_model` 报 8005 条 `lock-order-inversion`、rc=66），W7 归因于小 BPM frame 地址复用的锁图噪音，未发现实际跨线程 ABBA/无挂死，需单列。ASan 仅 `structural_conflict_test` 5/5、0 条 ASan/LSan 诊断；UBSan 构建成功但运行被既有 `bigint_type.cpp:275` misaligned load 阻塞（rc=1），B+ 树逻辑未完成验证。未做 11 目标 × 多 seed 的 sanitizer 全矩阵。
- 未修改、未运行默认 `scripts/linux/ci.sh`（相邻复制层 target 口径/计数未动）；独立 `run_btree_nightly.sh` 的 TSan 模式做 data-race 检测、lock-order 另由 watchdog/静态审查覆盖；本轮未重跑脚本 TSan 整套，也未做完整多 seed nightly 矩阵；新增 OLC 测试是独立 CMake 目标 `b_plus_tree_olc_test`，已加入 nightly 脚本但**未修改** `ci.sh` 的 68 个 TARGETS 计数，`build-tests`/`ctest` 的全量目标枚举会因新测试文件多一个目标（不作为默认 TSan/ASan 证明）。
- 未改根 `README.md`、`docs/动态成员变更.md`、`docs/项目文件地图.md` 或无关 demo 文件；未 commit / push。
- 文档检查：`bash scripts/linux/lint_docs.sh` 交付前已运行并通过；`git diff --check -- docs/README.md` 与 `git diff --no-index --check /dev/null 'docs/B+树并发控制_LatchCrabbing实践.md'` 均无空白告警（后者退出码为 1 仅表示新文件与 `/dev/null` 存在内容差异）。
