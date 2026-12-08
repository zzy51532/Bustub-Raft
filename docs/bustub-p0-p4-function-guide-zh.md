# BusTub P0–P4 函数学习说明

> 本文是 **BusTub 核心 P0–P4 的函数工具书**；整仓（核心 + 复制层）的阅读顺序见
> [`全项目代码阅读顺序-BusTub核心+复制层.md`](全项目代码阅读顺序-BusTub核心+复制层.md)。
>
> 本文对应当前仓库版本，目标是解释此前补齐或修改的 P0–P4 课程函数。阅读时建议同时打开源码和本文：本文回答“这个函数负责什么、为什么需要它、它和哪些模块协作”，源码回答“具体语句如何实现”。

## 1. 先明确范围

当前仓库的 P0–P4 提交范围由根目录 `CMakeLists.txt` 中的 `P0_FILES` 到 `P4_FILES` 决定。本文重点覆盖：

- P0：Count-Min Sketch。
- P1：ARC 替换器、Buffer Pool Manager、Disk Scheduler、Page Guard。
- P2：B+Tree、内部页、叶子页、迭代器和 tombstone。
- P3：执行器、排序/聚合/连接、索引扫描、优化器规则和字符串函数。
- P4：Watermark、MVCC 版本链、Undo Log、Abort、垃圾回收和 Serializable 验证。

旧版 `SkipList`、`ORSet`、`HyperLogLog` 不在当前 CMake 的 P0 提交文件中；`TopN`、`TopNPerGroup` 和 leaderboard column pruning 属于当前版本明确未完成或可选的路径，本文会解释它们为什么保留占位实现。

## 2. 整体系统是怎样串起来的

BusTub 不是一组互相独立的算法题，而是一个教学型关系数据库。一次 SQL 查询大致经过下面的路径：

```text
SQL
 │
 ├─ Binder：把 SQL 名字解析成 BoundExpression / BoundStatement
 │
 ├─ Planner：把 Bound 对象转换成 PlanNode 和执行表达式
 │
 ├─ Optimizer：把 SeqScan、NestedLoopJoin 等计划改写成更高效的计划
 │
 ├─ Executor：按批次产生 Tuple 和 RID
 │       │
 │       ├─ TableHeap：保存表数据
 │       ├─ B+Tree：保存索引键到 RID 的映射
 │       └─ TransactionManager：决定当前事务能看到哪个版本
 │
 └─ BufferPoolManager：在内存 Frame 和磁盘 Page 之间搬运数据
          │
          ├─ ARC：选择被驱逐的 Frame
          ├─ PageGuard：保护读写期间的页面生命周期和锁
          └─ DiskScheduler：异步执行磁盘读写
```

P4 在 P3 的执行器上增加了一层版本判断：表中的 Tuple 是当前物理版本，旧版本差异保存在 Undo Log 中；事务通过 `read_ts_` 读取某个时间点的数据，执行器再通过版本链重建它应该看到的 Tuple。

## 3. 阅读本文时需要掌握的几个约定

### 3.1 `bool` 和 `std::optional` 的区别

- `bool` 通常表示操作是否成功，例如 B+Tree 插入重复键时返回 `false`。
- `std::optional<T>` 通常表示“可能没有结果”，例如 Buffer Pool 没有可驱逐 Frame 时返回空的 `optional<Guard>`。
- 直接返回 Guard 的 `ReadPage` / `WritePage` 失败时会终止进程，这是课程 API 对“必须成功”的调用方式；需要可恢复失败时使用 `CheckedReadPage` / `CheckedWritePage`。

### 3.2 RAII 是 P1 的核心

PageGuard 构造时获得页面锁和 pin；Guard 析构或调用 `Drop()` 时释放锁并减少 pin。这样上层代码不需要在每个异常或返回路径手工解锁。

### 3.3 P4 中的三个时间概念

- `read_ts_`：事务开始时看到的快照时间。
- `commit_ts_`：事务提交后被其他事务看到的时间。
- `TransactionTempTs`：事务自己的临时时间戳，用来识别“这是当前事务尚未提交的写入”。

## 4. P0：Count-Min Sketch

源码：[`src/primer/count_min_sketch.cpp`](../src/primer/count_min_sketch.cpp)、[`src/include/primer/count_min_sketch.h`](../src/include/primer/count_min_sketch.h)

Count-Min Sketch 用多个哈希函数把一个元素映射到多行计数器中。插入时每一行对应位置都加一；查询时取这些位置的最小值。由于哈希冲突只会把计数估计得偏大，所以它是空间效率高、允许近似结果的频率统计结构。

### 4.1 构造和移动

#### `CountMinSketch(uint32_t width, uint32_t depth)`

功能：创建 `depth` 行、每行 `width` 个计数桶的矩阵，并初始化每一行的哈希函数。

为什么这样写：

- `width` 决定每一行的冲突概率；越宽越准确，但占用更多内存。
- `depth` 决定独立估计的数量；越深越能降低估计误差，但也增加内存和更新成本。
- 宽度或深度为零时没有合法的桶，因此直接抛出 `invalid_argument`。

#### `CountMinSketch(CountMinSketch &&other)`

功能：移动另一个 Sketch 的矩阵和参数，不复制原子计数器数组。

为什么这样写：计数器矩阵可能较大，移动 `unique_ptr` 比逐个复制原子计数器更高效；移动后由当前对象接管资源。

#### `operator=(CountMinSketch &&other)`

功能：先释放当前对象原有的计数器，再接管另一个对象的矩阵、宽度、深度和哈希函数。

为什么这样写：Sketch 禁止拷贝，但允许移动，避免拷贝构造对原子数组的复杂处理。

### 4.2 主要操作

#### `Insert(const KeyType &item)`

功能：对元素执行一次频率加一。

实现逻辑：对每一行调用对应哈希函数得到列号，然后对该行计数器执行原子 `fetch_add`。

为什么使用原子计数器：P0 测试包含并发插入。每一行不同元素可能落到同一个计数器，普通 `++` 会产生数据竞争；原子加法可以保证更新不丢失。

#### `Count(const KeyType &item) const`

功能：返回元素的近似出现次数。

实现逻辑：读取每一行中该元素对应的计数器，返回最小值。

为什么取最小值：真实元素所在的位置至少会被自己贡献一次；其他元素的哈希冲突只会增加计数，因此最小值是 Count-Min Sketch 的标准估计。

#### `Clear()`

功能：把所有计数器恢复为零，并清理与 top-k 统计相关的状态。

为什么需要单独提供：测试会在同一个 Sketch 实例上验证“清空后重新统计”，不能只重新分配对象。

#### `Merge(const CountMinSketch<KeyType> &other)`

功能：把另一个结构的计数器逐桶加到当前结构中。

前置条件：两个 Sketch 的 `width` 和 `depth` 必须相同，否则桶之间没有一一对应关系，函数抛出 `invalid_argument`。

#### `TopK(uint16_t k, const std::vector<KeyType> &candidates)`

功能：只在给定候选集合中，按估计频率返回前 `k` 个元素。

为什么只能从候选集合中选：Count-Min Sketch 本身不保存全部出现过的 Key 集合；如果调用者不提供候选集合，结构无法从计数矩阵反推出原始元素。

实现要点：先调用 `Count` 计算候选频率，再稳定排序，最后截取前 `k` 个结果。

### 4.3 私有辅助函数

#### `InitializeCounters()`

功能：为每一行分配 `std::atomic<uint32_t>` 数组，并把所有桶初始化为零。

#### `InitializeHashFunctions()`

功能：根据固定种子为每一行生成一个哈希函数，保证不同深度使用不同映射。

#### `HashFunction(size_t seed)`

功能：把元素哈希值和行种子混合后映射到 `[0, width)` 的列号。

为什么不能只使用 `std::hash<KeyType>`：同一个元素在不同的行中需要产生不同的桶位置，否则多行实际上重复统计，深度带来的误差降低效果会消失。

#### `BaseHash(const KeyType &item)`

功能：为整数、浮点数或普通可哈希类型生成基础哈希值。

特殊处理：整数使用 SplitMix 风格的混合，保留有符号整数的完整位模式，避免某些 MinGW 标准库中 `-1` 与 `0` 的哈希碰撞。

#### `MixHash(uint64_t value)`

功能：进一步打散输入位，使相邻整数不容易落到相邻或相同的桶中。

## 5. P1：内存页、替换器和磁盘调度

### 5.1 `FrameHeader`

源码：[`src/buffer/buffer_pool_manager.cpp`](../src/buffer/buffer_pool_manager.cpp)

#### `FrameHeader(frame_id_t frame_id)`

功能：创建一个固定大小的内存 Frame，记录 Frame ID，并将页面内容、pin 数和 dirty 状态初始化为干净状态。

#### `GetData() const` / `GetDataMut()`

功能：分别提供只读和可写的页面数据指针。

为什么分成两个函数：类型层面区分“只读访问”和“可能修改”，避免读路径意外改变内存。

#### `Reset()`

功能：在 Frame 被重新分配给另一页前，清空旧数据，重置页面 ID、pin 和 dirty 状态。

### 5.2 ARC 替换器

源码：[`src/buffer/arc_replacer.cpp`](../src/buffer/arc_replacer.cpp)、[`src/include/buffer/arc_replacer.h`](../src/include/buffer/arc_replacer.h)

ARC 维护四个逻辑列表：

- `MRU`：最近访问但只访问过一次的活页面。
- `MFU`：被重复访问过的活页面。
- `MRU_GHOST`：曾从 MRU 驱逐的页面 ID，只保存历史，不占 Frame。
- `MFU_GHOST`：曾从 MFU 驱逐的页面 ID，只保存历史，不占 Frame。

#### `ArcReplacer(size_t num_frames)`

功能：设置缓存容量，初始化 ARC 的目标参数 `p`，并创建空列表。

#### `Evict()`

功能：根据 ARC 的目标比例寻找一个可驱逐 Frame。

实现逻辑：

1. 如果没有可驱逐 Frame，返回空。
2. 根据 `mru_target_size_` 决定优先从 MRU 还是 MFU 选择。
3. 跳过 `evictable_ == false` 的 pinned Frame。
4. 从列表删除受害 Frame，并把其 page ID 放入对应 ghost 列表。

为什么 ghost 列表重要：再次访问一个刚被驱逐的页面时，ARC 能知道它原来属于 MRU 还是 MFU，并相应调大或调小 MRU 目标比例。

#### `RecordAccess(frame_id_t frame_id, page_id_t page_id, AccessType access_type)`

功能：记录一次页面访问，更新页面在 MRU/MFU 或 ghost 列表中的位置。

主要情况：

- 命中 MRU：提升到 MFU。
- 命中 MFU：移动到 MFU 链表头部。
- 命中 MRU ghost：增加 MRU 目标容量。
- 命中 MFU ghost：减少 MRU 目标容量。
- 四个列表都未命中：作为新的 MRU 页面加入。

`access_type` 为当前课程 leaderboard 预留；核心正确性不依赖它。

#### `SetEvictable(frame_id_t frame_id, bool set_evictable)`

功能：改变 Frame 是否可以被驱逐，并维护 `curr_size_`。

为什么 pin 会影响它：页面有读者或写者时不能被驱逐；Guard 建立时设置为不可驱逐，Guard 释放后再设置为可驱逐。

#### `Remove(frame_id_t frame_id)`

功能：从 ARC 中彻底移除一个可驱逐 Frame，通常用于页面被删除或映射关系消失。

与 `Evict()` 的区别：`Evict()` 会把 page ID 放入 ghost 历史；`Remove()` 是彻底删除，不应留下“页面以后可能重新命中”的历史。

#### `Size()`

功能：返回当前可驱逐 Frame 数量，而不是所有活 Frame 数量。

### 5.3 Disk Scheduler

源码：[`src/storage/disk/disk_scheduler.cpp`](../src/storage/disk/disk_scheduler.cpp)、[`src/include/storage/disk/disk_scheduler.h`](../src/include/storage/disk/disk_scheduler.h)

#### `DiskScheduler(DiskManager *disk_manager)`

功能：保存 DiskManager 指针，并启动后台 worker 线程。

#### `Schedule(std::vector<DiskRequest> &requests)`

功能：把读写请求逐个移动到线程安全的 `Channel` 中。

为什么移动 `DiskRequest`：请求中包含 `std::promise<bool>`，promise 不可拷贝，只能移动到队列中。

#### `StartWorkerThread()`

功能：后台循环取请求，调用 `ReadPage` 或 `WritePage`，完成后对 promise 设置 `true`。

收到空的 `optional` 时退出：析构函数通过向队列放入 `nullopt` 通知线程停止。

#### `~DiskScheduler()`

功能：发送停止标记并等待后台线程 `join`，保证 Scheduler 销毁后没有线程继续访问 DiskManager。

#### `CreatePromise()`

功能：创建一个用于等待磁盘操作完成的 promise。当前实现直接使用 `std::promise<bool>`。

#### `DeallocatePage(page_id_t page_id)`

功能：把页面释放请求转发给 DiskManager 的 `DeletePage`。

### 5.4 Buffer Pool Manager

源码：[`src/buffer/buffer_pool_manager.cpp`](../src/buffer/buffer_pool_manager.cpp)、[`src/include/buffer/buffer_pool_manager.h`](../src/include/buffer/buffer_pool_manager.h)

#### `BufferPoolManager(size_t num_frames, DiskManager *disk_manager, LogManager *log_manager)`

功能：创建固定数量的 Frame，建立空闲 Frame 列表，初始化 ARC、BPM mutex 和 Disk Scheduler。

核心不变量：`page_table_` 记录 page ID 到 frame ID 的映射；一个 page 在内存中最多有一个 Frame。

#### `~BufferPoolManager()`

功能：释放共享的 Scheduler、替换器和 Frame 资源。Scheduler 的析构会等待 worker 线程退出。

#### `Size() const`

功能：返回 Buffer Pool 的 Frame 总数。

#### `NewPage()`

功能：分配一个新的逻辑 page ID。

注意：它只分配逻辑 ID，不保证该页面已经装入某个 Frame；真正需要访问数据时由 `CheckedReadPage` 或 `CheckedWritePage` 负责调入。

#### `FetchPage(page_id_t page_id, AccessType access_type)`

功能：在持有 BPM 全局锁的前提下，把页面找到或调入一个 Frame，并返回 Frame 指针。

主要步骤：

1. 如果 page 已在 `page_table_`，增加 pin 并记录访问。
2. 否则优先使用 `free_frames_`。
3. 没有空闲 Frame 时调用 `replacer_->Evict()`。
4. 驱逐 dirty 页面前，通过 Disk Scheduler 写回磁盘。
5. 更新 page table、Frame 的 page ID 和 pin 状态。
6. 对新页面或磁盘读入页面，异步发起读取并等待 future 完成。

为什么这个函数需要在锁内执行：换页涉及 page table、free list、replacer 和 Frame 元数据，必须保证这些结构不会被其他线程看到不一致的中间状态。

#### `DeletePage(page_id_t page_id)`

功能：删除页面映射；如果页面当前被 pin，则删除失败；否则从 page table 和 ARC 中移除并把 Frame 归还空闲列表。

#### `CheckedReadPage(page_id_t page_id, AccessType access_type)`

功能：以共享读模式获取页面，并返回 `optional<ReadPageGuard>`。

失败原因通常是没有可用 Frame，函数返回空而不终止进程。

#### `CheckedWritePage(page_id_t page_id, AccessType access_type)`

功能：以独占写模式获取页面，并返回 `optional<WritePageGuard>`。

#### `ReadPage(page_id_t page_id, AccessType access_type)`

功能：Checked 版本的强制成功包装器。若无法获取页面，打印错误并终止进程。

#### `WritePage(page_id_t page_id, AccessType access_type)`

功能：Checked 写访问的强制成功包装器。

#### `FlushPageUnsafe(page_id_t page_id)`

功能：不获取页面读写锁，直接把指定 Frame 的数据写回磁盘。

为什么叫 Unsafe：调用者必须自己保证页面不会同时被修改，否则可能把中间状态写入磁盘。

#### `FlushPage(page_id_t page_id)`

功能：在正确获取页面共享/独占保护后，将 dirty 页面写回磁盘，并清除 dirty 标志。

#### `FlushAllPagesUnsafe()` / `FlushAllPages()`

功能：分别以“调用者已保证安全”和“函数自行协调锁”的方式，把所有已映射页面写回磁盘。

#### `GetPinCount(page_id_t page_id)`

功能：查询页面当前 pin 数；页面不在 page table 时返回空。

### 5.5 PageGuard

源码：[`src/storage/page/page_guard.cpp`](../src/storage/page/page_guard.cpp)、[`src/include/storage/page/page_guard.h`](../src/include/storage/page/page_guard.h)

`ReadPageGuard` 和 `WritePageGuard` 的接口成对出现，但锁模式不同。

#### `ReadPageGuard(...)` / `WritePageGuard(...)`

功能：保存 page ID、Frame、ARC、BPM mutex 和 Disk Scheduler 的共享引用；构造时分别获得 shared latch 或 exclusive latch，并把 Guard 标记为有效。

#### 移动构造函数

`ReadPageGuard(ReadPageGuard &&that)`、`WritePageGuard(WritePageGuard &&that)` 的功能是转移 Guard 所有权，并把源 Guard 标记为无效。

为什么必须使源对象失效：否则源对象和目标对象析构时会重复解锁、重复减少 pin，造成双重释放或 pin 计数错误。

#### 移动赋值运算符

`operator=(ReadPageGuard &&that)`、`operator=(WritePageGuard &&that)` 先释放当前 Guard，再接管另一个 Guard 的资源。

#### `GetPageId() const`

功能：返回当前 Guard 保护的页面 ID。

#### `GetData() const`

功能：返回只读页面数据指针。读 Guard 和写 Guard 都提供该函数，便于 B+Tree 页面解释器读取内容。

#### `GetDataMut()` / `AsMut<T>()`

功能：只在写 Guard 中提供可写指针或类型化指针，用于修改页面内容。

#### `As<T>() const`

功能：把页面原始字节解释为指定页面类型，例如 `guard.As<BPlusTreeLeafPage>()`。

#### `IsDirty() const`

功能：查询 Frame 是否被修改。

#### `Flush()`

功能：通过 Disk Scheduler 把当前页面异步写回磁盘并等待完成。

#### `Drop()`

功能：幂等地释放 Guard：解锁页面、减少 pin，并在 pin 归零时把 Frame 重新设为可驱逐。

#### 析构函数

`~ReadPageGuard()` 和 `~WritePageGuard()` 调用 `Drop()`，实现 RAII。

## 6. P2：B+Tree、页面和迭代器

### 6.1 `BPlusTreePage`

源码：[`src/storage/page/b_plus_tree_page.cpp`](../src/storage/page/b_plus_tree_page.cpp)

#### `IsLeafPage()` / `SetPageType()`

功能：判断或设置页面类型。内部页和叶子页共享这部分头部元数据。

#### `GetSize()` / `SetSize()` / `ChangeSizeBy(int amount)`

功能：读取、设置或增减当前键值对数量。

为什么统一封装：插入、删除、借位和合并都需要维护 size；集中在基类可以让内部页和叶子页使用同一套约束。

#### `GetMaxSize()` / `SetMaxSize()` / `GetMinSize()`

功能：维护页面容量，并计算 B+Tree 重新平衡时的最小占用量。

### 6.2 内部页 `BPlusTreeInternalPage`

源码：[`src/storage/page/b_plus_tree_internal_page.cpp`](../src/storage/page/b_plus_tree_internal_page.cpp)

内部页保存 `n` 个分隔键和 `n+1` 个子页面指针。数组下标 0 的 key 是无效占位键，搜索时必须忽略它。

#### `Init(int max_size)`

功能：把页面标记为内部页，清空 size，并设置最大容量。

#### `KeyAt(int index)` / `SetKeyAt(int index, const KeyType &key)`

功能：读取或写入分隔键。

#### `ValueAt(int index)` / `SetValueAt(int index, const ValueType &value)`

功能：读取或写入子页面 ID。

#### `ValueIndex(const ValueType &value)`

功能：在线性数组中找到某个子页面指针的位置。

为什么需要它：父节点插入新分裂页时，必须在旧子页右侧插入新的 separator 和 child pointer。

#### `Lookup(const KeyType &key, const KeyComparator &comparator)`

功能：根据 separator 找到包含目标 key 的子树页面。

搜索规则：找到最后一个不大于目标 key 的分隔位置，返回其右侧对应的 child pointer；第 0 个 key 仍然只是占位。

#### `InsertNodeAfter(const ValueType &old_value, const KeyType &new_key, const ValueType &new_value)`

功能：把新的子页面插入到旧子页面之后，并返回插入位置。

#### `PopulateNewRoot(...)`

功能：当旧根分裂时，把两个子页面和分隔键初始化成新的内部根。

#### `InsertAt(int index, ...)` / `RemoveAt(int index)`

功能：在指定物理位置插入或删除键值对，并移动后续数组元素。

### 6.3 叶子页 `BPlusTreeLeafPage`

源码：[`src/storage/page/b_plus_tree_leaf_page.cpp`](../src/storage/page/b_plus_tree_leaf_page.cpp)

叶子页保存有序的 key→RID 记录，并通过 `next_page_id_` 串成叶子链。当前仓库还支持固定数量的 tombstone 记录。

#### `Init(int max_size)`

功能：标记叶子页、初始化 size、next page ID 和 tombstone 数量。

#### `GetTombstones()` / `GetNumTombstones()`

功能：读取当前逻辑删除记录和数量。

#### `GetNextPageId()` / `SetNextPageId(page_id_t next_page_id)`

功能：读取或设置下一个叶子页，用于范围扫描跨页移动。

#### `KeyAt(int index)` / `ValueAt(int index)` / `SetValueAt(int index, ...)`

功能：读取 key、RID，或更新指定位置的 RID。

#### `KeyIndex(const KeyType &key, const KeyComparator &comparator)`

功能：通过 lower-bound 思路找到第一个大于等于目标 key 的物理位置。

为什么返回插入位置：查找、插入、删除都需要知道 key 应该位于有序数组的什么地方。

#### `IsTombstoned(int index)`

功能：判断某条物理记录是否被逻辑删除。

#### `Insert(int index, const KeyType &key, const ValueType &value)`

功能：插入新 key，或者复活一个已经处于 tombstone 状态的 key。

为什么要支持复活：P2 的 tombstone 设计把删除分成逻辑删除和物理删除，重复插入同一个 key 时可以复用原记录位置。

#### `Append(const KeyType &key, const ValueType &value)`

功能：在已知输入有序时直接追加记录，主要用于页面重建和分裂后的批量拷贝。

#### `MarkTombstone(int index)`

功能：将记录标记为逻辑删除；如果 tombstone 队列满了，返回状态让上层执行物理清理。

#### `RemoveTombstoneAt(int index)`

功能：删除某个 tombstone 记录，并修正剩余 tombstone 下标。

#### `RemoveAt(int index)`

功能：物理删除 key/RID，并同步调整 tombstone 下标。

#### `ClearTombstones()`

功能：清空该叶子页的逻辑删除历史。物理删除已经完成后，旧 tombstone 不应继续影响迭代器。

### 6.4 `IndexIterator`

源码：[`src/storage/index/index_iterator.cpp`](../src/storage/index/index_iterator.cpp)、[`src/include/storage/index/index_iterator.h`](../src/include/storage/index/index_iterator.h)

#### 默认构造函数

功能：创建 end iterator。它没有有效 Guard，`IsEnd()` 返回 true。

#### `IndexIterator(bpm, page_id, index)`

功能：从指定叶子页和物理下标开始迭代，并获取该页的读 Guard。

#### `IsEnd()`

功能：判断迭代器是否已经越过最后一个叶子页。

#### `operator*()`

功能：返回当前 key 和 RID 的引用对。

为什么返回引用：避免迭代每条索引记录时复制完整 key 和 RID。

#### `operator++()`

功能：移动到下一条记录；到达叶子页末尾时沿 `next_page_id_` 加载下一页。

#### `Normalize()`

功能：跳过空叶子页、已经扫描完的页面和 tombstone 记录，使迭代器始终停在有效索引项或 end 状态。

#### 析构函数

功能：释放可选的读 Guard，从而减少对应页面的 pin。

### 6.5 `BPlusTree`

源码：[`src/storage/index/b_plus_tree.cpp`](../src/storage/index/b_plus_tree.cpp)、[`src/include/storage/index/b_plus_tree.h`](../src/include/storage/index/b_plus_tree.h)

#### 构造函数

功能：建立 B+Tree 对象、记录比较器和页面容量，并初始化 header page；header page 保存根页面 ID。

#### `IsEmpty() const`

功能：判断根页面是否不存在有效键值。

#### `GetValue(const KeyType &key, std::vector<ValueType> *result)`

功能：从根向下定位叶子页，查找目标 key，并把对应 RID 放入结果向量。

当前索引设计原则：key 唯一时最多返回一个 RID，但接口保留 vector 形式以兼容索引抽象。

#### `FindLeafPage(page_id_t root_page_id, const KeyType &key, std::vector<page_id_t> *path)`

功能：从根页沿内部页的 separator 找到目标叶子页，同时把经过的页面路径记录下来。

为什么需要路径：叶子分裂或删除后重新平衡时，需要从叶子向父节点传播结构变化。

#### `Insert(const KeyType &key, const ValueType &value)`

功能：插入 key/RID，处理空树建根、重复 key、叶子页满时分裂，以及向父节点传播 separator。

实现阶段：

1. 获取树写锁。
2. 找到目标叶子。
3. 检查重复 key。
4. 叶子有空间时直接插入。
5. 叶子满时收集旧状态，分成左右两页，设置叶子链。
6. 调用 `InsertIntoParent` 向上插入分隔键。

#### `InsertIntoParent(path, left_page_id, separator, right_page_id)`

功能：把分裂产生的右页和 separator 插入父节点；父节点满时继续分裂并递归向上。

根节点分裂时：创建新的内部根，并更新 header page 的根 ID。

#### `Remove(const KeyType &key)`

功能：找到目标叶子并删除 key；当前实现结合 tombstone 或物理删除策略维护索引顺序。

#### `RebalanceAfterLeafDelete(path, leaf_page_id)`

功能：叶子删除后处理欠载：优先向兄弟借一条记录，借不到时合并叶子，并修正父节点 separator 和叶子链。

#### `RebalanceInternal(const std::vector<page_id_t> &path, page_id_t page_id)`

功能：内部页欠载时执行借位或合并，并在根缩减时更新 header page。

#### `GetRootPageId()`

功能：读取 header page 中记录的根页面 ID。

#### `Begin()`

功能：从最左叶子页的第一条有效记录开始范围扫描。

#### `Begin(const KeyType &key)`

功能：从第一个大于等于指定 key 的索引项开始范围扫描。

#### `End()`

功能：返回无效迭代器，表示范围扫描结束。

#### `Print()` / `Draw()` / `DrawBPlusTree()` / `ToPrintableBPlusTree()`

功能：把页面结构转换成可打印文本或 Graphviz 形式，主要用于调试树的层级、separator、叶子链和 tombstone 状态，不参与正常查询。

#### `InsertFromFile()` / `RemoveFromFile()` / `BatchOpsFromFile()`

功能：测试/调试辅助函数，从文件读取操作并调用普通插入、删除接口。

## 7. P3：执行器和查询计划

### 7.1 排序与 MVCC 共用辅助函数

源码：[`src/execution/execution_common.cpp`](../src/execution/execution_common.cpp)、[`src/include/execution/execution_common.h`](../src/include/execution/execution_common.h)

#### `TupleComparator(std::vector<OrderBy> order_bys)`

功能：保存排序表达式、升降序和 NULL 排序规则。

#### `TupleComparator::operator()(const SortEntry &entry_a, const SortEntry &entry_b)`

功能：按多个 ORDER BY 键比较两个 Tuple。

比较顺序：先处理 NULL，再根据 ASC/DESC 比较值；当前键相等时继续看下一个键。

为什么返回 `false` 表示完全相等：这是标准 strict-weak-order 比较器要求，否则 `std::stable_sort` 可能出现不一致行为。

#### `GenerateSortKey(const Tuple &tuple, const std::vector<OrderBy> &order_bys, const Schema &schema)`

功能：预先计算 Tuple 的排序键，避免排序比较过程中反复执行表达式。

#### `ReconstructTuple(...)`

功能：从当前物理 Tuple 出发，按 Undo Log 顺序恢复旧版本。

实现逻辑：

1. 复制 base tuple 的所有列。
2. 对每条 Undo Log，根据 `modified_fields_` 只覆盖被修改列。
3. 根据 `is_deleted_` 判断恢复后 Tuple 是否存在。
4. 保留原 RID，返回重建后的 Tuple。

#### `CollectUndoLogs(...)`

功能：收集某个事务为了看到自己 `read_ts_` 时刻的数据所需要的 Undo Log。

主要情况：

- base timestamp 不晚于读时间：直接使用 base tuple。
- base 是当前事务自己的临时写入：当前事务直接看到自己的修改。
- base 比读时间新：沿 undo link 向旧版本遍历，直到找到不晚于读时间的版本。
- 找不到可见旧版本：返回空，表示该版本对事务不存在。

#### `GenerateNewUndoLog(...)`

功能：第一次修改一个 RID 时保存旧版本的差异。

设计：只保存发生变化的列和旧值，不复制整行；删除操作需要保存所有列，以便恢复整行。

#### `GenerateUpdatedUndoLog(...)`

功能：同一事务第二次修改同一个 RID 时，把新的变化合并到已有 Undo Log，保证一个事务对一个 RID 至多保留一个 Undo Log。

为什么需要合并：如果事务先把 `a` 改一次，再把 `b` 改一次，Undo Log 必须同时保留事务开始前的 `a` 和 `b`，否则 Abort 只能恢复最后一次修改。

#### `TxnMgrDbg(...)`

功能：输出 MVCC 调试信息的入口。

当前版本：保留 starter warning，没有实现完整版本链打印；该函数明确不是当前自动评分的核心业务函数。

### 7.2 Seq Scan

源码：[`src/execution/seq_scan_executor.cpp`](../src/execution/seq_scan_executor.cpp)

#### `SeqScanExecutor(...)`

功能：保存执行上下文、计划节点和表元数据。

#### `Init()`

功能：创建 TableHeap 的 eager iterator，并准备从第一条物理记录开始扫描。

#### `Next(tuple_batch, rid_batch, batch_size)`

功能：读取一批物理 Tuple，按照当前事务的可见性判断返回哪些行。

普通模式只需跳过 deleted tuple；P4 模式下还要调用 `CollectUndoLogs` 和 `ReconstructTuple`，把未来版本还原成当前事务能看到的版本。

### 7.3 Index Scan

源码：[`src/execution/index_scan_executor.cpp`](../src/execution/index_scan_executor.cpp)

#### `CollectBPlusTreeEntries(...)`

功能：遍历 B+Tree 的 Begin/End 迭代器，收集 RID 以及对应的索引 key。

为什么同时保存 key：MVCC 下一个 RID 可能在历史版本中对应不同 key；如果只保存 RID，历史索引项可能被错误地重复返回。

#### `IndexScanExecutor(...)`

功能：保存索引计划、表信息和索引信息，并检查当前索引类型是否支持。

#### `Init()`

功能：根据计划选择 point lookup、partial prefix lookup 或全索引扫描，提前收集候选 RID/key，再逐条做 MVCC 可见性和 residual filter 检查。

关键防护：全索引扫描会过滤“索引 key 已经不再等于当前可见 Tuple key”的历史索引项，防止同一 RID 被重复输出。

#### `Next(...)`

功能：按批次输出 `Init()` 准备好的可见 Tuple 及其 RID。

### 7.4 Filter 和 Limit

源码：[`src/execution/filter_executor.cpp`](../src/execution/filter_executor.cpp)、[`src/execution/limit_executor.cpp`](../src/execution/limit_executor.cpp)

#### `FilterExecutor::Init()`

功能：初始化子执行器并清空当前批次游标。

#### `FilterExecutor::Next(...)`

功能：从子执行器获取批次，计算过滤表达式；NULL 条件按 SQL 三值逻辑视为不通过。

`child_offset_` 的作用：当前批次输出达到上限但仍有未处理 Tuple 时，记住下次从哪里继续，避免重复读取。

#### `LimitExecutor(...)` / `Init()`

功能：保存 limit 计划和子执行器，并把剩余行数初始化为计划要求的数量。

#### `LimitExecutor::Next(...)`

功能：只从子执行器请求不超过剩余数量的 Tuple，并递减 `remaining_`。

### 7.5 Insert、Delete、Update

源码：[`src/execution/insert_executor.cpp`](../src/execution/insert_executor.cpp)、[`src/execution/delete_executor.cpp`](../src/execution/delete_executor.cpp)、[`src/execution/update_executor.cpp`](../src/execution/update_executor.cpp)

三个修改执行器都采用“子执行器产生输入，当前执行器完成写入，最后输出影响行数”的接口约定。

#### `InsertExecutor(...)` / `Init()`

功能：保存插入计划和 child executor，初始化输入状态、插入计数和 emitted 标志。

#### `InsertExecutor::Next(...)`

功能：

1. 从 child 获取待插入 Tuple。
2. 在有主键索引时检查唯一性。
3. 如果索引已经指向一个可见的 deleted RID，则复用该 RID，而不是创建新的索引项。
4. 生成临时 timestamp 的 TupleMeta。
5. 更新 table heap、Undo Link 和索引。
6. 记录事务 write set。
7. 只返回一次插入行数。

为什么无主键普通索引也要考虑删除 RID：当前索引项不会因为删除而物理移除，普通 B+Tree 仍可能保存指向 deleted tuple 的 RID；复用 RID 可以避免同一逻辑记录产生重复历史索引项。

#### `DeleteExecutor(...)` / `Init()`

功能：保存删除计划和 child executor，清零删除计数。

#### `DeleteExecutor::Next(...)`

功能：对 child 产生的每个 RID 执行 MVCC 删除，生成 Undo Log，设置 deleted marker，更新索引需要的元数据，并把 RID 加入 write set。

#### `UpdateExecutor(...)` / `Init()`

功能：保存更新计划，清空输入缓冲、更新计数和 emitted 状态。

#### `UpdateExecutor::Next(...)`

功能：

1. 先把 child 结果全部缓冲，避免边扫描边修改导致扫描集合变化。
2. 对每行计算 target tuple。
3. 检查写写冲突。
4. 根据是否第一次修改生成或合并 Undo Log。
5. 原子更新 table heap Tuple 和 Undo Link。
6. 更新主键/普通索引；主键变化按删除旧 key、插入新 key 处理。
7. 返回更新行数。

### 7.6 Aggregation

源码：[`src/execution/aggregation_executor.cpp`](../src/execution/aggregation_executor.cpp)、[`src/include/execution/executors/aggregation_executor.h`](../src/include/execution/executors/aggregation_executor.h)

#### `AggregationExecutor(...)`

功能：保存聚合计划和 child，并创建聚合哈希表。

#### `Init()`

功能：初始化 child，逐批读取输入，根据 group-by 表达式构造 `AggregateKey`，并通过 `CombineAggregateValues` 更新计数、最小值、最大值、求和等状态。

#### `Next(...)`

功能：遍历聚合哈希表，把 group key 和聚合结果拼成输出 Tuple。

为什么聚合需要哈希表：同一个 group key 的输入不一定连续，哈希表可以把任意顺序的输入合并到同一个聚合状态。

### 7.7 Nested Loop Join

源码：[`src/execution/nested_loop_join_executor.cpp`](../src/execution/nested_loop_join_executor.cpp)

#### `MakeJoinedTuple(...)`

功能：把左 Tuple 和右 Tuple 的列拼接为输出 Tuple；LEFT JOIN 没有匹配时，为右侧列生成 NULL。

#### `DrainExecutor(...)`

功能：把一个子执行器的所有批次收集成 vector，供 pipeline breaker 使用。

#### `NestedLoopJoinExecutor(...)`

功能：保存左右 child 和 join plan；当前版本只支持 INNER/LEFT JOIN，其他 join 类型保留 `NotImplementedException`。

#### `Init()`

功能：把左右输入全部读入内存，然后对每个左 Tuple 和每个右 Tuple 计算 join predicate。

#### `Next(...)`

功能：按批次返回已经生成的连接结果。

### 7.8 Hash Join

源码：[`src/execution/hash_join_executor.cpp`](../src/execution/hash_join_executor.cpp)

#### `BuildHashKey(...)`

功能：计算 join key；如果任意 key 为 NULL，返回空，因为 SQL 等值连接中 NULL 不与任何值相等。

#### `HashJoinExecutor(...)`

功能：保存左右 child，检查 join 类型。当前版本只实现 INNER/LEFT。

#### `Init()`

功能：

1. 读取右表并建立 `AggregateKey -> vector<Tuple>` 哈希表。
2. 读取左表并查找匹配右表 Tuple。
3. 对没有匹配的左 Tuple，在 LEFT JOIN 下补 NULL 右侧列。

#### `Next(...)`

功能：批量输出已生成的哈希连接结果。

### 7.9 Nested Index Join

源码：[`src/execution/nested_index_join_executor.cpp`](../src/execution/nested_index_join_executor.cpp)

#### `NestedIndexJoinExecutor(...)`

功能：保存外表 child、内表信息和目标索引；当前版本只支持 INNER/LEFT。

#### `Init()`

功能：对每个外表 Tuple 计算索引 key，通过 `ScanKey` 找内表 RID，再从 TableHeap 取 Tuple 并进行 deleted 检查。

#### `Next(...)`

功能：按批次输出索引连接结果。

### 7.10 External Merge Sort

源码：[`src/execution/external_merge_sort_executor.cpp`](../src/execution/external_merge_sort_executor.cpp)、[`src/include/execution/executors/external_merge_sort_executor.h`](../src/include/execution/executors/external_merge_sort_executor.h)

#### `ExternalMergeSortExecutor(...)`

功能：保存 SortPlan、排序比较器和子执行器。

#### `Init()`

功能：读取 child 的全部 Tuple，调用 `GenerateSortKey` 生成排序键，再使用稳定排序得到有序结果。

当前实现的教学重点：接口模拟外部排序执行器，但当前代码路径把结果先保存在内存 vector 中；真正的多路磁盘 run 结构由 `IntermediateResultPage` 等组件支持。

#### `Next(...)`

功能：从排序结果的游标位置按 batch size 返回 Tuple，并把 Tuple 自己的 RID 放入 RID 输出。

### 7.11 Window Function

源码：[`src/execution/window_function_executor.cpp`](../src/execution/window_function_executor.cpp)

#### `SameValueForPartition(...)`

功能：比较两个分区 key 是否相同，正确处理 NULL。

#### `MakeNullValue(...)`

功能：根据窗口表达式返回类型创建对应的 NULL Value。

#### `WindowFunctionExecutor(...)`

功能：保存窗口计划和 child executor，准备分区、排序和窗口结果缓存。

#### `Init()`

功能：

1. 读取 child 的全部 Tuple。
2. 根据 `PARTITION BY` 构造分区。
3. 对每个分区按 window `ORDER BY` 排序。
4. 计算 SUM、COUNT、MIN、MAX 和 RANK 等窗口值。
5. 将原列和窗口列拼成输出 Tuple。

#### `Next(...)`

功能：从预计算结果或 streaming rank 状态中按批次输出 Tuple。

为什么需要 streaming rank 分支：带分区和排序的 RANK 可以在分区边界确定时逐步输出，减少不必要的全局结果缓存。

## 8. P3：优化器和字符串函数

### 8.1 `lower` / `upper` 函数

源码：[`src/planner/plan_func_call.cpp`](../src/planner/plan_func_call.cpp)、[`src/include/execution/expressions/string_expression.h`](../src/include/execution/expressions/string_expression.h)

#### `Planner::GetFuncCallFromFactory(const std::string &func_name, std::vector<AbstractExpressionRef> args)`

功能：把 planner 中的函数名转换成可执行表达式。

当前支持：

- `lower(x)`：创建 `StringExpressionType::Lower`。
- `upper(x)`：创建 `StringExpressionType::Upper`。

参数检查：

1. 未知函数继续抛出“不支持”异常。
2. 参数数量不是 1 时抛出异常。
3. 参数不是 VARCHAR 时抛出异常。

为什么在 planner 先检查类型：`StringExpression` 构造器内部有类型不变量。提前抛出普通 `Exception`，可以让 SQLLogicTest 捕获错误，而不是让 `BUSTUB_ENSURE` 终止整个进程。

#### `StringExpression::Compute(const std::string &val) const`

功能：对字符串逐字符执行大小写转换。

实现逻辑：复制输入字符串，再根据 `expr_type_` 调用 `std::tolower` 或 `std::toupper`；使用 `unsigned char` 传入 C 标准字符函数，避免负值 char 导致未定义行为。

### 8.2 SeqScan → IndexScan

源码：[`src/optimizer/seqscan_as_indexscan.cpp`](../src/optimizer/seqscan_as_indexscan.cpp)

#### `ExtractEquality(const AbstractExpressionRef &expr)`

功能：识别“表列 = 常量”或“常量 = 表列”的等值条件，并提取列下标和常量表达式。

为什么同时支持左右反转：SQL 中 `a = 1` 和 `1 = a` 语义相同，优化器不能只匹配一种写法。

#### `ExtractIndexCandidate(const AbstractExpressionRef &expr)`

功能：递归分析 AND/OR 条件，收集可以用于索引前缀匹配的等值谓词。

安全规则：OR 的每个分支都必须是同一索引列上的等值条件；AND 只要找到一个可用等值条件即可，原始完整谓词仍然保留为 residual filter。

#### `Optimizer::OptimizeSeqScanAsIndexScan(const AbstractPlanNodeRef &plan)`

功能：递归优化子计划；如果当前节点是带等值谓词的 SeqScan，并且 catalog 中存在匹配索引，就构造 IndexScanPlanNode。

为什么保留原 filter：索引只能缩小候选 RID 范围，不能代替复杂谓词的最终语义判断。

### 8.3 Nested Loop Join → Hash Join

源码：[`src/optimizer/nlj_as_hash_join.cpp`](../src/optimizer/nlj_as_hash_join.cpp)

#### `OrSide(PredicateSide lhs, PredicateSide rhs)`

功能：合并表达式位于左侧、右侧、两侧或未知侧的分类结果。

#### `GetPredicateSide(const AbstractExpressionRef &expr)`

功能：判断一个表达式引用左子计划、右子计划，还是同时引用两边。

#### `ContainsOr(const AbstractExpressionRef &expr)`

功能：检查谓词树中是否含有 OR。含 OR 的谓词通常不能安全地直接拆成单一 hash key。

#### `FlattenConjunctions(const AbstractExpressionRef &expr, std::vector<AbstractExpressionRef> *terms)`

功能：把嵌套的 AND 树摊平成谓词列表，便于逐项识别等值连接条件。

#### `CombineConjunctions(const std::vector<AbstractExpressionRef> &terms)`

功能：把谓词列表重新组合成 AND 表达式树。

#### `RewriteForCombinedSchema(...)`

功能：把子计划表达式的列下标改写成连接输出 schema 中的列下标。

#### `RewriteForChildSchema(...)`

功能：把连接谓词改写成左 child 或右 child 可理解的局部列下标。

#### `AddPredicateToChild(...)`

功能：把只引用一侧的过滤谓词下推到对应 child；如果 child 已经是 NestedLoopJoin，则把谓词并入它的 join predicate，否则包一层 FilterPlanNode。

#### `ExtractCrossEquality(...)`

功能：识别左列 = 右列的跨表等值条件，并返回左右两边的表达式。

#### `Optimizer::OptimizeNLJAsHashJoin(const AbstractPlanNodeRef &plan)`

功能：把 NestedLoopJoin 的跨表等值条件转换成 HashJoin 的 left keys/right keys，把剩余谓词保留为上层 Filter，并把单边谓词下推。

### 8.4 其他执行计划辅助函数

当前 P3 代码中的 `OptimizeMergeProjection`、`OptimizeMergeFilterNLJ`、`OptimizeOrderByAsIndexScan`、`OptimizeMergeFilterScan` 等 starter/custom rule 负责合并相邻 Projection/Filter、把 ORDER BY 索引列改成索引扫描等。它们共同遵循一个规则：先递归优化 child，再匹配当前节点结构，最后构造新的 PlanNode。

## 9. P4：Watermark 与 MVCC

### 9.1 Watermark

源码：[`src/concurrency/watermark.cpp`](../src/concurrency/watermark.cpp)、[`src/include/concurrency/watermark.h`](../src/include/concurrency/watermark.h)

Watermark 表示系统中最早仍可能被活跃事务读取的时间。任何早于 Watermark 的 Undo Log 都不再可能被活跃事务需要，因此可以作为垃圾回收依据。

#### `Watermark(timestamp_t commit_ts)`

功能：以当前最新提交时间初始化 commit timestamp 和 watermark。

#### `AddTxn(timestamp_t read_ts)`

功能：登记一个活跃事务的读时间，并增加该时间戳的引用计数。

为什么用计数：多个事务可能拥有相同的 `read_ts`；只有最后一个事务离开时，才能从集合中删除该时间戳。

#### `RemoveTxn(timestamp_t read_ts)`

功能：减少指定读时间戳的引用计数；计数归零后删除该项，并更新最小 watermark。

#### `UpdateCommitTs(timestamp_t commit_ts)`

功能：在没有活跃事务时，为 Watermark 提供最新提交时间。

#### `GetWatermark()`

功能：有活跃事务时返回最小 read timestamp；没有活跃事务时返回最新 commit timestamp。

### 9.2 TransactionManager 的读写接口

源码：[`src/concurrency/transaction_manager.cpp`](../src/concurrency/transaction_manager.cpp)、[`src/include/concurrency/transaction_manager.h`](../src/include/concurrency/transaction_manager.h)

#### `Begin(IsolationLevel isolation_level)`

功能：分配事务 ID，记录当前最新提交时间为 `read_ts_`，把事务放入事务表，并向 Watermark 注册其 read timestamp。

#### `GetWatermark()`

功能：把 Watermark 对象的当前最小安全时间暴露给垃圾回收和其他 MVCC 逻辑。

#### `UpdateUndoLink(RID rid, std::optional<UndoLink> prev_link, check)`

功能：更新某个 RID 的 Undo Link；可选 check 用于 compare-and-swap 风格的并发冲突检查。

#### `GetUndoLink(RID rid)`

功能：读取某个 RID 当前版本链头部的 Undo Link。

#### `GetUndoLogOptional(UndoLink link)`

功能：根据事务 ID 和 log index 安全查找 Undo Log；事务或下标不存在时返回空。

#### `GetUndoLog(UndoLink link)`

功能：获取确定存在的 Undo Log；如果不存在，使用者应视为内部数据结构不一致。

### 9.3 原子 Tuple/Undo Link 辅助函数

#### `UpdateTupleAndUndoLink(...)`

功能：在 table heap 锁保护下同时更新 TupleMeta、Tuple 内容和 Undo Link，并执行可选的 check。

为什么必须原子更新：如果只先读 Tuple、后读 Undo Link，另一个事务可能在两个动作之间修改页面，当前事务就会用旧 Tuple 配新 Link，破坏版本链。

#### `GetTupleAndUndoLink(...)`

功能：原子读取某个 RID 的 TupleMeta、Tuple 和 Undo Link，给更新、删除、索引和 Serializable 验证使用。

### 9.4 Serializable 验证

#### `VerifyTxn(Transaction *txn)`

功能：对 Serializable 事务执行 OCC backward validation。

核心过程：

1. 只检查已经提交且 commit timestamp 晚于当前事务 read timestamp 的事务。
2. 遍历这些事务的 write set。
3. 找出受影响 RID 的旧版本和新版本。
4. 对当前事务记录的 scan predicate 分别评估旧版本和新版本。
5. 如果某个扫描谓词与这次写入相交，则当前事务无法按串行顺序解释，验证失败。

为什么同时检查前后两个版本：插入、删除和更新都可能改变谓词结果；只检查新值会漏掉“原来匹配、后来被删除”这类冲突。

### 9.5 提交

#### `Commit(Transaction *txn)`

功能：串行化提交过程并为事务分配新的 commit timestamp。

主要步骤：

1. 获取 `commit_mutex_`，保证同时只有一个事务分配提交时间。
2. 对 Serializable 事务执行 `VerifyTxn`。
3. 验证失败时调用 `Abort` 并返回 `false`。
4. 遍历 write set，把临时 timestamp 更新为 commit timestamp。
5. 把事务状态设为 COMMITTED。
6. 更新 `last_commit_ts_`、Watermark 和事务表状态。

### 9.6 Abort

#### `Abort(Transaction *txn)`

功能：撤销事务写入，使其他事务可以继续修改原来的 RID。

普通更新/删除的恢复：

- 找到当前事务自己的 Undo Log。
- 从 Undo Log 恢复旧 Tuple。
- 保留旧版本链结构，使早期快照仍能读取。

新插入的恢复：

- 插入通常没有自己的 Undo Log。
- 不从 table heap 物理删除槽位，而是把 TupleMeta 设置为 `{ts=0, is_deleted=true}`。
- 索引项也不要求物理移除，扫描时通过 deleted/可见性过滤。

为什么不物理删除：RID 一旦被索引引用，就应该保持稳定；物理删除会让索引 RID 失效，也会增加并发期间的结构复杂度。

### 9.7 Stop-the-world 垃圾回收

#### `GarbageCollection()`

功能：删除已经终止、且其 Undo Log 不再可能被任何活跃事务读取的事务对象。

实现步骤：

1. 读取当前 Watermark。
2. 遍历 catalog 中每张表的 TableHeap。
3. 对每个 RID 从版本链头开始向 `prev_version_` 遍历。
4. 标记 timestamp 不早于 Watermark、仍然可达的 `(txn_id, log_idx)`。
5. 在事务表锁内删除没有可达 Undo Log 的 COMMITTED/ABORTED 事务。
6. 保留 RUNNING/TAINTED 事务，以及仍有可见 Undo Log 的终止事务。

为什么不修复悬空 prev link：课程保证 GC 是 stop-the-world，且扫描不会合法地追踪到低于 Watermark 的旧版本；因此不需要为了清理已经不可见的指针重写所有历史链。

## 10. 当前版本明确保留的异常和占位路径

以下不是“忘记实现”，而是当前版本设计边界或可选任务：

1. `TopNExecutor` / `TopNPerGroupExecutor`：`test/sql/p3.17-topn.slt` 文件头明确写有 TopN 未实现。
2. `OptimizeColumnPruning`：Spring 2026 P3 leaderboard skeleton，属于可选性能优化，不是核心 P0–P4 正确性函数。
3. `TxnMgrDbg`：只用于打印 MVCC 版本链调试信息，保留 starter warning。
4. 向量类型比较、转换和部分向量操作：继续抛 `UNIMPLEMENTED`。
5. 未知索引类型、未知 B+Tree key size：继续抛异常，而不是静默选择错误模板。
6. Hash Join、Nested Loop Join、Nested Index Join 的非 INNER/LEFT join：当前作业只要求 INNER/LEFT。
7. 旧版 `SkipList`、`ORSet`、`HyperLogLog`：不属于当前 CMake P0 提交清单。

这些分支不能为了消除 TODO 文本而随意补成“看起来能运行”的代码，因为那样可能掩盖类型不匹配、索引模板不支持或课程测试故意要求的错误行为。

## 11. 已验证的功能边界

此前在当前 Windows 构建环境中得到的关键证据如下：

- Count-Min Sketch：13/13。
- ARC：3/3。
- Disk Scheduler：1/1。
- Page Guard：2/2。
- Buffer Pool Manager：6/7；唯一失败是 Windows 下 `test.bustub` 文件仍被 DiskManager 占用导致的删除异常，其余项目通过。
- B+Tree 插入：4/4。
- B+Tree 删除：3/3。
- B+Tree tombstone：4/4。
- B+Tree scale：1/1。
- B+Tree 并发：6/6。
- P3 标准 SQL：当前纳入回归的 19 个文件全部返回成功。
- P3 leaderboard q1/q2/q3：结果和 timing extra check 均通过。
- P4 Executor：11/11。
- P4 Index：5/5。
- P4 Index concurrent：3/3。
- P4 Scan：3/3。
- P4 Timestamp：2/2。
- P4 Abort/Serializable：4/4。

另外，`build-tests` 目标已经完成测试目标编译；默认全量目标额外编译 shell 时，MinGW 环境缺少 Unix 头文件 `termios.h`，这是构建环境问题，不是 P0–P4 业务代码编译错误。

## 12. 建议的学习顺序

如果目标是通过代码真正理解 BusTub，建议按以下顺序阅读：

1. 先看 `FrameHeader → PageGuard → BufferPoolManager`，理解页面如何进入内存以及何时可以驱逐。
2. 再看 `BPlusTreePage → LeafPage/InternalPage → BPlusTree`，理解单页操作如何组合成树结构。
3. 看 `SeqScanExecutor` 和 `IndexScanExecutor`，理解执行器如何输出 Tuple/RID。
4. 看 `execution_common.cpp` 中的排序和 MVCC 重建辅助函数。
5. 看 `Insert/Update/DeleteExecutor`，理解 Undo Log 和 write set 如何产生。
6. 最后看 `TransactionManager::Commit/Abort/GarbageCollection/VerifyTxn`，把时间戳、版本链、事务状态和垃圾回收串起来。

每读完一个模块，建议配合对应测试中的一个最小案例做手工追踪：记录输入、关键状态变化、返回值和下一层调用。这样比一次性阅读全部 B+Tree 或事务代码更容易定位每个函数的职责。
