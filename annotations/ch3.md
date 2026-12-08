@@ENTRY
@@LINE 1454
@@ANCHOR `FrameHeader`（`buffer_pool_manager.h:59-101`）就是帧的"元数据 + 数据"载体：
**📖 代码解读**

- **做什么**：先认清 BufferPoolManager 的家底——一堆帧、一张页表、一张空闲帧表、一个替换器，外加两样要跟 Guard 共享的东西。
- **逐行**：
  - `num_frames_`（`buffer_pool_manager.h:134`）是 `const`，构造完就定死，`Size()`（`buffer_pool_manager.cpp:110`）直接把它吐出来，不做任何统计。
  - `next_page_id_`（`:137`）是 `std::atomic<page_id_t>`，`NewPage()` 就一行 `fetch_add(1)`——页号**单调递增、永不回收**，这和可以反复复用的帧号是关键区别。
  - `bpm_latch_`（`:144`）写成 `std::shared_ptr<std::mutex>` 而不是裸成员，是因为 Guard 析构时 BPM 可能已经先死了，Guard 还得靠这份引用去改替换器状态。
  - `frames_`（`:147`）是 `vector<shared_ptr<FrameHeader>>`：vector 只放句柄，帧数据自己独立分配。所以 Guard 持有一帧时，BPM 想改 vector 里那一格也伤不到它。
  - `page_table_`（`:150`）和 `free_frames_`（`:153`）是两种互斥的帧归属：在页表里的帧装着页，在 `free_frames_` 里的帧啥也没装、`page_id_` 是 `INVALID_PAGE_ID`。
  - `disk_scheduler_`（`:159`）同样是共享指针，因为 Guard 的 `Flush()` 要自己拼 `DiskRequest` 发出去。
- **易错点**：`free_frames_` 和 `replacer_` 是两条独立的"可用帧来源"，`FetchPage` 里必须**先看空闲表再看替换器**；顺序反了就会漏掉 `DeletePage` 刚推回来的帧，白白驱逐一个冷页。另外 `log_manager_`（`:166`）顶着 `__attribute__((__unused__))`，P1 里它完全没用。
@@END

@@ENTRY
@@LINE 1469
@@ANCHOR ### 3.5.2 `FetchPage` 完整流程
**📖 代码解读**

- **做什么**：`FrameHeader` 把"元数据 + 一整页数据"捏成一个对象，替掉了 2023 版那个统一的 `Page` 类。
- **逐行**：
  - `frame_id_`（`buffer_pool_manager.h:73`）也是 `const`；Guard 里的 `SetEvictable(frame_->frame_id_, ...)`（`page_guard.cpp:170`）全靠它去替换器里定位自己那一格。
  - `rwlatch_`（`:76`）就是**真正的页锁**。整套 P1 里它只有五个触点：`page_guard.cpp:43` 加共享锁、`:164` 放开，`:210` 加排他锁、`:340` 放开，外加 `FlushPage` 在 `buffer_pool_manager.cpp:450` 借它做一次快照。
  - `pin_count_`（`:79`）是 `std::atomic<size_t>`，所以 `GetPinCount`（`buffer_pool_manager.cpp:560`）只拿 `bpm_latch_` 就能 `load()`，不必碰页闩。
  - `is_dirty_`（`:82`）是**裸 `bool`，不是原子**，改它必须在 `bpm_latch_` 或者帧排他闩的保护下。
  - `page_id_`（`:85`）默认 `INVALID_PAGE_ID`，`FetchPage` 用它判断"这一格原来装着别的页吗"（`buffer_pool_manager.cpp:160` 的 `if (frame->page_id_ != INVALID_PAGE_ID)`）。
  - `data_`（`:92`）是 `std::vector<char>`（长度 `BUSTUB_PAGE_SIZE` = 8192，`common/config.h:56`）。头文件注释说得很直白：不做大块连续内存是故意的，好让 ASAN 抓到页溢出。
- **易错点**：`storage/page/page.h` 里还有**另一把同名的 `rwlatch_`**（`page.h:119`），配套的 `WLatch/RLatch/WUnlatch/RUnlatch`（`page.h:63/66/69/72`）在 `src/` 里**零调用点**——那是历史遗留的死代码。P1 真正用的是 FrameHeader 这把，别看错文件。
@@END

@@ENTRY
@@LINE 1480
@@ANCHOR **时序图**（未命中且需要驱逐脏页时）：
**📖 代码解读**

- **做什么**：整个 P1 的心脏。一次调用要同时处理命中、未命中、要驱逐三种情况，还得把磁盘 I/O 做完才把帧交出去。
- **逐行**：
  - 命中分支里 `fetch_add(1)`（`:140`）在**前**、`SetEvictable(false)`（`:142`）在**后**：pin 先加上，替换器才敢把这个帧摘出候选集；反过来就有一段窗口能被别的线程驱逐掉。
  - `free_frames_.pop_front()` 和 `replacer_->Evict()`（`:148-156`）是两级来源，`Evict()` 返 `nullopt`（`:153`）说明所有帧都被 pin 住，这里直接 `return std::nullopt`，上层 `Checked*Page` 原样转成空 optional。
  - 脏页回写（`:162-171`）只做一件事：发一个 `is_write_=true` 的 `DiskRequest`，然后 `future.get()` 原地阻塞等完成（`:169`）；`is_dirty_ = false`（`:170`）必须写在 `get()` 之后。
  - `page_table_.erase(old_page_id)`（`:172`）排在回写**之后**：反过来的话，`FlushAllPagesUnsafe` 遍历页表时可能拿到一个已经不归它管的 `frame_id`。
  - 最后一段 `frame->Reset()` → `page_id_ = page_id` → `pin_count_.store(1)` → 登记页表 → `RecordAccess`/`SetEvictable(false)` → 发读请求（`:175-189`）。
  - `pin_count_` 这里是 `store(1)` 不是 `fetch_add`（`:177`），因为 `Reset()` 刚把帧清空，计数必须是干净的一个 1。
- **易错点**：别把它当成"短临界区"就放心了——这整段都在 `bpm_latch_` 里（锁是调用方 `CheckedWritePage` 在 `:276` 加的），两次 `future.get()` 等磁盘也都在锁内。它"短"是相对于整个 Guard 生命周期而言：函数一返回就放锁，绝不等页闩。真要优化，先把 I/O 挪出锁再说。
@@END

@@ENTRY
@@LINE 1562
@@ANCHOR `CheckedReadPage`（`L300-310`）完全对称，只是换成 `ReadPageGuard`（内部 `lock_shared()`）。
**📖 代码解读**

- **做什么**：把"取帧"和"加页锁"拆成两步，中间那段空档就是 `bpm_latch_` 真正的临界区。
- **逐行**：
  - `frame` 声明在锁**外**（`buffer_pool_manager.cpp:274`），这样大括号一闭合就能把结果安全带出去：`optional<shared_ptr<FrameHeader>>` 拷一份引用计数，帧不会因为放锁就被踢走（pin 已经 >0）。
  - `{ ... }` 这层裸大括号（`:275-278`）是刻意的，`FetchPage` 里的 `future.get()` 会阻塞，但全局闩只在这三行持有。
  - `WritePageGuard(page_id, std::move(frame.value()), replacer_, bpm_latch_, disk_scheduler_)`（`:282`）**返回前锁已经放了**，Guard 构造函数里才 `frame_->rwlatch_.lock()`（`page_guard.cpp:210`）。
  - 四个 `shared_ptr` 一个都不能少：`frame_` 是本体、`replacer_` 改可驱逐位、`bpm_latch_` 保护改的那一步、`disk_scheduler_` 给 `Flush()` 用。
- **易错点**：锁序铁律是 **`bpm_latch_` → 帧 `rwlatch_`**，这里刚好是这个方向；反过来（持着帧闩去等 `bpm_latch_`）就是死锁。`CheckedReadPage`（`:309`）逐行对称，唯一差别是 Guard 内部走 `lock_shared()`。
@@END

@@ENTRY
@@LINE 1582
@@ANCHOR 头文件注释明确警告：`WritePage` / `ReadPage` **只应测试用**；生产代码路径请用 `Checked*` 以处理"缓冲池爆了"的情况。
**📖 代码解读**

- **做什么**：给测试和"我确定池子够大"的调用方一个不用处理 optional 的糖。
- **逐行**：
  - 整个函数只干三件事：转发 `CheckedWritePage`（`buffer_pool_manager.cpp:336`）、失败时用 `fmt::println(stderr, ...)` 把页号打出来（`:339`）、然后 `std::abort()`（`:340`）。
  - `return std::move(guard_opt).value();`（`:343`）——`.value()` 在 optional 为空时会抛 `bad_optional_access`，但上面已经 abort 了，走不到这一行。
  - `ReadPage`（`:360`）是逐字复制的孪生兄弟，只把文案和 Guard 类型换掉。真正会走 `abort` 的路径只有一种：`FetchPage` 里 `replacer_->Evict()` 返回 `nullopt`，也就是每一帧都被 pin 住。
- **易错点**：`std::abort()` **不展开栈**，所有活着的 Guard 析构都不会跑——pin 不减、帧闩不放、脏页不回写，进程就这么没了。测试里图省事可以，别放进会 OOM 的运行路径。这个仓库的 P1 测试（`buffer_pool_manager_test.cpp`、`page_guard_test.cpp`）清一色用固定 10 帧，正是靠这个假设。
@@END

@@ENTRY
@@LINE 1598
@@ANCHOR ### 3.5.6 `FlushPage` 家族与 `GetPinCount`
**📖 代码解读**

- **做什么**：把一个页从内存和磁盘上一起抹掉，并且把帧还进**空闲表**而不是替换器。
- **逐行**：
  - `page_table_.find` 先查（`buffer_pool_manager.cpp:214`）。不在池里也要 `disk_scheduler_->DeallocatePage(page_id)`（`:216`）再 `return true`——语义是"这个页本来就不存在，也算删成功"。
  - `frame->pin_count_.load() != 0` 就 `return false`（`:222-224`），有人正拿着它，不删。
  - `replacer_->Remove(frame_id)`（`:226`）必须在 `page_table_.erase(page_it)`（`:227`）**之前**，而且那一刻帧得是 evictable——`ArcReplacer::Remove` 里有 `BUSTUB_ENSURE(evictable_, "cannot remove a non-evictable frame")`（`arc_replacer.cpp:287`）。pin 已经确认是 0，所以这条一定满足。
  - `frame->Reset()`（`:228`）顺手把 `data_` 填 0、`page_id_ = INVALID_PAGE_ID`、`is_dirty_ = false`；接下来 `free_frames_.push_back(frame_id)`（`:229`）——帧回的是空闲表，因为它已经不装任何页了。
  - `disk_scheduler_->DeallocatePage(page_id)`（`:230`）落到 `DiskManager::DeletePage`（`disk_manager.cpp:156`），把偏移推进 `free_slots_`（`disk_manager.cpp:163`）供后续 `AllocatePage`（`disk_manager.cpp:272`）复用。
- **易错点**：删一个**脏页**时这里直接 `Reset()`，脏数据不回写——这是对的（页都要没了），但要是调用方其实想留数据，那就是调用方的 bug。还有 `Remove` **不产生幽灵记录**，所以 ARC 的 `p` 值不受影响，和被 `Evict()` 淘汰是完全两条路径。
@@END

@@ENTRY
@@LINE 1637
@@ANCHOR `WritePageGuard`（`L202-...`）同理，只是 `frame_->rwlatch_.lock()`。
**📖 代码解读**

- **做什么**：Guard 的构造函数只干一件事——加帧闩，然后把自己标成有效。
- **逐行**：
  - 五个成员全走初始化列表加 `std::move`（`page_guard.cpp:38-42`）：四个 `shared_ptr` 是转移所有权，`page_id_` 是值拷贝。
  - `frame_->rwlatch_.lock_shared();`（`:43`）——**这里才是真正会阻塞的地方**，不是 BPM 里。所以"等页闩"的时候 `bpm_latch_` 早就放了，别人照样能取别的页。
  - `is_valid_ = true;`（`:44`）放在加锁**之后**：`is_valid_` 决定析构要不要 `Drop()`，所以必须等资源真拿到手才置位，否则析构会去放一把没拿到的锁。
  - pin 不在这里加。`FetchPage` 已经把它 +1 了，构造函数再加一次会让 `GetPinCount` 立刻对不上。
- **易错点**：`WritePageGuard`（`:202`）和这里只有两处差别——`lock()` 而不是 `lock_shared()`、类名不同，其余逐字相同。两个类是**各自独立**的（`BasicPageGuard` 那层中介在 2025 版没了），所以任何一处改动都得手工镜像到另一边；最容易写错的是配对：`:210` 配 `:340` 的 `unlock()`，`:43` 配 `:164` 的 `lock_shared()/unlock_shared()`，混用就是未定义行为。
@@END

@@ENTRY
@@LINE 1653
@@ANCHOR `WritePageGuard::Drop()`（`L335-356`）逐行相同，只是 `unlock()` 而非 `unlock_shared()`。
**📖 代码解读**

- **做什么**：析构的真正实现，也就是 `UnpinPage` 的替代品。这块代码的顺序就是它全部的意义。
- **逐行**：
  - `if (!is_valid_) return;`（`page_guard.cpp:160`）——被 move 走的 Guard 靠这一行变成空操作，所以 pin 不会被减两次；手动二次 `Drop()` 也走这条路。
  - `frame_->rwlatch_.unlock_shared();`（`:164`）**先放帧闩**，然后才 `{ std::scoped_lock latch(*bpm_latch_); ... }`（`:166`）。顺序写反就是持帧闩去等全局闩，直接锁死。
  - `const size_t previous_pin_count = frame_->pin_count_.fetch_sub(1);`（`:167`）——返回值必须用起来：只有它 == 1 才代表"我是最后一个持有者"，这时才 `replacer_->SetEvictable(frame_->frame_id_, true)`（`:170`）。用减完之后的值判断会全错。
  - `BUSTUB_ENSURE(previous_pin_count > 0, ...)`（`:168`）在计数异常时直接终止进程，不会抛异常给你 catch。
  - 收尾把 `page_id_` 置 `INVALID_PAGE_ID`、四个 `shared_ptr` 逐个 `reset()`、`is_valid_ = false`（`:174-179`），这才真正放掉对 BPM 的引用。
- **易错点**：别在 `Drop()` 里顺手改 `is_dirty_`，脏位现在住在 `FrameHeader` 上、由 `GetDataMut()` 负责置位（`page_guard.cpp:295`）。另外这套顺序（页闩 → 放掉 → 全局闩）和 `FlushPage` 是同一套：先 `std::unique_lock page_latch(frame->rwlatch_)`（`buffer_pool_manager.cpp:450`），刷完 `unlock()`（`:465`）再回头进 `bpm_latch_` 减 pin（`:467-472`）。
@@END

@@ENTRY
@@LINE 1683
@@ANCHOR Guard 之所以要**持有 `disk_scheduler_` 与 `bpm_latch_` 的 `shared_ptr`**，就是为了能独立完成刷盘与状态更新——BPM 无法预知 Guard 什么时候析构。
**📖 代码解读**

- **做什么**：Guard 自己把这一页刷盘，完全不经过 BPM 的 `FlushPage`。
- **逐行**：
  - `BUSTUB_ENSURE(is_valid_, "tried to flush an invalid read guard")`（`page_guard.cpp:137`）——无效 Guard 直接终止，这是本仓库 Guard 统一的"用错就死"风格。
  - 发的是 `is_write_=true` 的请求，数据指针给的是 `frame_->GetDataMut()`（`:140`），**读守卫用的是可变指针**，因为刷盘本身是个写动作。
  - `Schedule(requests)` 之后 `BUSTUB_ENSURE(future.get(), ...)`（`:144`）同步等完成，成功才 `frame_->is_dirty_ = false`（`:145`）。
  - 它敢这么干，是因为 Guard 手里握着 `disk_scheduler_` 和 `bpm_latch_` 的 `shared_ptr`，BPM 先析构也不影响它把这一刷做完。
- **易错点**：`ReadPageGuard::Flush()` **不判 `is_dirty_`**，页是干净的也照写一遍盘；`FlushPageUnsafe` 相反，`if (!frame->is_dirty_) return true;`（`buffer_pool_manager.cpp:398`）直接跳过。两处语义不同，别互抄。还有：它是在**持着页读闩**时刷盘的，所以刷到的是稳定内容——这正是 `FlushPage` 要自己补偿的原因：先在 `bpm_latch_` 里 `pin_count_.fetch_add(1)` 挂一根临时 pin 并把帧设成不可驱逐（`:446-447`），**出块放掉全局闩**，再去 `std::unique_lock page_latch(frame->rwlatch_)`（`:450`）等页闩，否则它就得抱着全局闩等页闩了。
@@END

@@ENTRY
@@LINE 1701
@@ANCHOR ### 3.6.5 与【照】三层结构的差异
**📖 代码解读**

- **做什么**：写守卫拿可变指针的副作用，就是把这一页标成脏。
- **逐行**：
  - `BUSTUB_ENSURE(is_valid_, "tried to use an invalid write guard")`（`page_guard.cpp:294`）——默认构造的 Guard 一旦调它就终止进程。
  - `frame_->is_dirty_ = true;`（`:295`）写在**返回指针之前**：只要调用方拿得到可写指针，就得假定它一定会改。
  - `return frame_->GetDataMut();`（`:296`）转发给 FrameHeader，拿到的是 `data_.data()`（`buffer_pool_manager.cpp:44`），也就是那个 8192 字节的 vector。
  - 对比 `ReadPageGuard::GetData()`（`:118`）只给 `const char *`，读守卫在类型上就没法置脏——想改就得重新 `CheckedWritePage` 换一个写守卫。
- **易错点**：`is_dirty_` 是裸 `bool`（`buffer_pool_manager.h:82`），这里是在**没持 `bpm_latch_`** 的情况下写它，能安全只是因为写守卫持有帧的排他闩、同一帧不会有两个写者。你要是从别处（比如 `FlushPageUnsafe`）也裸改它，就得自己保证在 `bpm_latch_` 里。另外 `AsMut<T>()`（`page_guard.h:167`）内部就是调 `GetDataMut()`——"我只用 `AsMut` 扫一眼不改"，照样把页弄脏。
@@END
