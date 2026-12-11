# 01b_SQL复制层 函数说明

> 生成骨架 + 子代理逐条复核：共 239 个函数定义，覆盖 16 个文件。
> 2026-12-11：`request_id` 去重已改为 per-client 有界窗口（watermark + recent），快照升到 SQP6；函数行号以当前源码为准。

## `src/bustub_replica/archive_coordinator.cpp`

### `SetError`（第 48 行）

```cpp
void SetError(std::string *error, const std::string &message)
```

**作用**：把 message 写入可选 error 出参；error 为空指针时静默忽略，作为统一的失败返回约定。

**输入**：error 可为空指针，message 为要写入的失败描述。
**输出**：error 非空时被覆盖为 message，void 返回且无失败路径。

### `NowMs`（第 54 行）

```cpp
auto NowMs() -> std::int64_t
```

**作用**：返回 system_clock 的 Unix epoch 毫秒，作为状态文件 updated_at 与 lag 采样的默认时间源。

**输入**：无参数，直接读取 system_clock。
**输出**：返回当前 Unix epoch 毫秒 int64，无失败路径。

### `KindLabel`（第 61 行）

```cpp
auto KindLabel(int kind) -> const char *
```

**作用**：把工作项类型码（0/1/2）翻译成日志标签 scan / snapshot / wal，未知值返回 unknown。

**输入**：kind 为工作项类型码（0/1/2 或其它值）。
**输出**：返回对应常量字符串，未知值返回 unknown，不抛异常。

### `IsRegularFile`（第 78 行）

```cpp
auto IsRegularFile(const fs::path &path) -> bool
```

**作用**：用 symlink_status 判断路径是否为普通文件（不跟随符号链接），用于过滤完整快照代与 WAL 段文件。

**输入**：path 可以是目录、不存在路径或符号链接。
**输出**：返回是否为普通文件（用于过滤快照代/WAL 段）；stat 失败或悬空链接返回 false。

### `ParseSnapshotGenerationName`（第 85 行）

```cpp
auto ParseSnapshotGenerationName(const std::string &name, int *index) -> bool
```

**作用**：解析 `snap-<index>` 目录名：要求 index>0、无前导 0、最多 10 位数字，与 SnapshotStore 命名一致；不符返回 false（视为非快照目录）。

**输入**：name 为目录名，index 为必填写出位置。
**输出**：合法时写 *index 并返回 true，非法命名返回 false 且不写出参。

### `ListCompleteSnapshotGenerations`（第 115 行）

```cpp
auto ListCompleteSnapshotGenerations(const std::string &snapshot_dir, std::vector<int> *indices, std::string *error) -> bool
```

**作用**：只读枚举快照目录，收集同时存在 MANIFEST 与 state.bin 的完整代 index 并升序；目录缺失视为空列表，stat/遍历错误写 error 返回 false。

**输入**：snapshot_dir 可不存在；indices 必填空且会被清空；error 可为空。
**输出**：成功返回 true 并给出升序完整代列表；目录缺失视为空，stat/遍历错误返回 false。

### `ParseWalSegmentFileName`（第 160 行）

```cpp
auto ParseWalSegmentFileName(const std::string &name, int *start_index) -> bool
```

**作用**：解析 `wal-<start>.log` 段文件名得到 start（start>0、纯数字、零填充不敏感）；不解析段内容，非法名返回 false。

**输入**：name 为文件名，start_index 为必填写出位置。
**输出**：合法时写 *start_index 并返回 true；不匹配 wal-<start>.log 返回 false 且不写出参。

### `ListWalSegmentStarts`（第 186 行）

```cpp
auto ListWalSegmentStarts(const std::string &archive_dir, std::vector<int> *starts, std::string *error) -> bool
```

**作用**：只读枚举 WAL 归档目录里的 `wal-<start>.log` 段并升序返回 start；目录不存在/为空返回空列表，遍历错误写 error 返回 false。

**输入**：archive_dir 可不存在；starts 必填空且会被清空；error 可为空。
**输出**：成功返回 true 并给出升序段起始列表；目录缺失为空，遍历错误返回 false。

### `JsonEscape`（第 232 行）

```cpp
auto JsonEscape(const std::string &value) -> std::string
```

**作用**：把字符串按键值转义成可嵌入 JSON 的内容（引号/反斜杠/换行/CR/TAB，其它 <0x20 字符转 \u00XX）。

**输入**：value 为任意字符串（可含控制字符与高位字节）。
**输出**：返回可直接嵌入 JSON 字符串的转义文本，无失败路径。

### `FormatStateJson`（第 266 行）

```cpp
auto FormatStateJson(int last_snapshot_index, int last_wal_index, const std::string &last_error, std::int64_t updated_at_ms) -> std::string
```

**作用**：按固定 4 字段格式（last_snapshot_index / last_wal_index / last_error / updated_at）生成 archive_state.json 文本。

**输入**：四个字段值，last_error 可为空串，updated_at 为 epoch 毫秒。
**输出**：返回带结尾换行的固定格式 JSON 文本，无失败路径。

### `SkipWhitespace`（第 278 行）

```cpp
auto SkipWhitespace(const std::string &text, std::size_t position) -> std::size_t
```

**作用**：从 position 起跳过空格/TAB/CR/LF，返回首个非空白字符下标（极简 JSON 解析的定位工具）。

**输入**：text 为待扫描文本，position 为合法起点（<= text.size()）。
**输出**：返回首个非空白字符下标（可能等于 text.size()），无失败路径。

### `LocateJsonValue`（第 287 行）

```cpp
auto LocateJsonValue(const std::string &text, const std::string &key, std::size_t *value_position) -> bool
```

**作用**：在文本中定位 `"key"` 后的冒号，把 value_position 指向其后的首个非空白字符；键或冒号缺失返回 false。

**输入**：text 为 JSON 文本，key 为字段名，value_position 为必填写出位置。
**输出**：找到时写 *value_position 返回 true；键或冒号缺失返回 false 且不写。

### `ParseJsonInt`（第 301 行）

```cpp
auto ParseJsonInt(const std::string &text, std::size_t position, std::int64_t *value) -> bool
```

**作用**：从指定位置用 strtoll 解析十进制整数并写出；无数字或 ERANGE 溢出返回 false。

**输入**：position 指向候选数字起点，value 为必填写出位置。
**输出**：成功写整数返回 true；无数字、非十进制或 ERANGE 溢出返回 false 且不写出参。

### `AppendUtf8`（第 317 行）

```cpp
void AppendUtf8(std::string *output, unsigned code_unit)
```

**作用**：把 \uXXXX 的 UTF-16 码元按 BMP 规则编码成 1–3 字节 UTF-8（不处理代理对）。

**输入**：output 为追加目标，code_unit 为 UTF-16 码元（BMP）。
**输出**：向 output 追加 1–3 字节 UTF-8，void 返回且无失败路径。

### `ParseJsonString`（第 330 行）

```cpp
auto ParseJsonString(const std::string &text, std::size_t position, std::string *value) -> bool
```

**作用**：从引号起始解析 JSON 字符串，处理标准转义与 \uXXXX；非法转义、越界或未闭合返回 false。

**输入**：position 必须指向起始双引号，value 为必填写出位置。
**输出**：成功写解析结果返回 true；起始非引号、非法转义、截断或未闭合返回 false。

### `FindIntField`（第 404 行）

```cpp
auto FindIntField(const std::string &text, const std::string &key, std::int64_t *value) -> bool
```

**作用**：读可选整数字段：字段缺失视为成功并保留旧值；字段存在但格式错返回 false（按状态损坏处理，重扫一遍即可恢复）。

**输入**：value 为必填且初值即字段缺失时的默认值。
**输出**：字段缺失返回 true 不改 value；存在且合法写 value；存在但格式错返回 false。

### `ParseStateJson`（第 419 行）

```cpp
auto ParseStateJson(const std::string &text, ArchiveStateSnapshot *state) -> bool
```

**作用**：解析 archive_state.json：三个整数字段经 FindIntField 读取，last_error 可选但存在且非法则整体失败；负 index 夹紧为 0。

**输入**：state 为必填输出结构，整体被覆盖。
**输出**：成功写四个字段（负 index 夹紧为 0）返回 true；整数或 last_error 非法返回 false。

### `ArchiveCoordinator::ArchiveCoordinator`（第 445 行）

```cpp
ArchiveCoordinator::ArchiveCoordinator(ArchiveCoordinatorOptions options, ReplicaArchiveService *service) : options_(std::move(options)), service_(service), enabled_(service != nullptr && service->Enabled())
```

**作用**：构造调度器：保存借用的 service 并计算 enabled_（service 非空且其 Enabled()），同时把 interval/队列容量/重试次数/退避夹紧到合法下界。

**输入**：options 可含 0/负值（构造时夹紧），service 可为空指针。
**输出**：返回已判定 enabled_ 且选项夹紧的实例；无失败返回，nullptr 仅表示 disabled。

### `ArchiveCoordinator::ArchiveCoordinator`（第 461 行）

```cpp
ArchiveCoordinator::ArchiveCoordinator(ReplicaArchiveService *service) : ArchiveCoordinator(ArchiveCoordinatorOptions
```

**作用**：便捷构造：以默认 ArchiveCoordinatorOptions 委托主构造函数（不持久化状态、5s 周期）。

**输入**：service 可为空指针（空即禁用）。
**输出**：返回按默认选项构造的实例（5s 周期、不持久化状态），无失败返回。

### `ArchiveCoordinator::~ArchiveCoordinator`（第 464 行）

```cpp
ArchiveCoordinator::~ArchiveCoordinator()
```

**作用**：析构调用 Stop(true) 做 flush 停机：join worker 并持久化最终状态，避免 worker 借用已析构的 service。

**输入**：无参数，对象进入析构。
**输出**：内部执行 Stop(true)：join worker 并持久化状态，析构不抛异常。

### `ArchiveCoordinator::Start`（第 466 行）

```cpp
auto ArchiveCoordinator::Start(std::string *error) -> bool
```

**作用**：一次性启动：拒绝 disabled/已 Stop 的实例，已在运行则幂等返回 true；首次加载持久化状态（损坏不阻塞）后创建 worker 线程，线程创建失败回滚为 STOPPED 并写 error。

**输入**：error 可为空；前置条件为 enabled 且未 Stop，重复 Start 幂等。
**输出**：成功返回 true 且 worker 已启动；disabled/已 Stop/线程创建失败返回 false 并写 error。

### `ArchiveCoordinator::Stop`（第 512 行）

```cpp
void ArchiveCoordinator::Stop(bool flush)
```

**作用**：请求停止并 join worker：flush=true 排空队列并补最后一轮扫描，flush=false 直接清队列；结束后持久化状态，重复/并发 Stop 安全返回。

**输入**：flush 决定是否排空队列并补最后一轮扫描。
**输出**：void 返回；join 后状态置 STOPPED 并持久化，重复/并发调用直接安全返回。

### `ArchiveCoordinator::RunOnce`（第 560 行）

```cpp
auto ArchiveCoordinator::RunOnce(std::string *error) -> bool
```

**作用**：同步执行一轮扫描归档（不创建线程，供 CLI --archive-now 与测试用）；后台 worker 运行中或实例已 Stop 时拒绝，失败经内部重试后写 error。

**输入**：error 可为空；前置条件为未 Stop 且后台 worker 未运行。
**输出**：成功归档一轮返回 true；禁用/worker 在跑/已 Stop/重试耗尽返回 false 并写 error。

### `ArchiveCoordinator::EnqueueSnapshot`（第 583 行）

```cpp
auto ArchiveCoordinator::EnqueueSnapshot(int index) -> bool
```

**作用**：把快照 index 包装成 kSnapshot 工作项入队，返回是否入队成功。

**输入**：index 为待归档的快照代号。
**输出**：返回是否入队；禁用、未运行、目录未配置或队满时返回 false。

### `ArchiveCoordinator::EnqueueWal`（第 585 行）

```cpp
auto ArchiveCoordinator::EnqueueWal(int index) -> bool
```

**作用**：把 WAL 起始 index 包装成 kWAL 工作项入队，返回是否入队成功。

**输入**：index 为 WAL 段起始下标。
**输出**：返回是否入队；失败条件同 Enqueue（禁用/未运行/未配置/队满）。

### `ArchiveCoordinator::Enqueue`（第 587 行）

```cpp
auto ArchiveCoordinator::Enqueue(const WorkItem &item) -> bool
```

**作用**：有界队列入队：禁用/未运行/已请求停止、对应本地目录未配置或队列已满时返回 false（背压不阻塞调用方），否则入队并唤醒 worker。

**输入**：item 含 kind 与 index，前置条件为 enabled 且 worker 在运行。
**输出**：入队并唤醒 worker 返回 true；禁用、停止中、目录未配置或队满返回 false（背压）。

### `ArchiveCoordinator::Running`（第 607 行）

```cpp
auto ArchiveCoordinator::Running() const -> bool
```

**作用**：加锁读取 worker 线程是否在运行。

**输入**：无参数（内部加锁）。
**输出**：返回 running_ 的布尔快照。

### `ArchiveCoordinator::StateName`（第 612 行）

```cpp
auto ArchiveCoordinator::StateName() const -> const char *
```

**作用**：加锁返回生命周期名（DISABLED / NEW / RUNNING / STOPPED）。

**输入**：无参数（内部加锁）。
**输出**：返回 DISABLED/NEW/RUNNING/STOPPED 之一。

### `ArchiveCoordinator::StateNameLocked`（第 617 行）

```cpp
auto ArchiveCoordinator::StateNameLocked() const -> const char *
```

**作用**：无锁版本（调用方须持 mutex_）：enabled_ 为假返回 DISABLED，否则把 lifecycle_ 映射成状态名。

**输入**：调用方必须已持 mutex_。
**输出**：返回状态名字符串，无加锁、无失败路径。

### `ArchiveCoordinator::StatePath`（第 632 行）

```cpp
auto ArchiveCoordinator::StatePath() const -> std::string
```

**作用**：返回状态文件完整路径 `<data_dir>/archive_state.json`；data_dir 为空表示不持久化、返回空串。

**输入**：依赖 options_.data_dir，无其它入参。
**输出**：返回状态文件路径；data_dir 为空返回空串表示不持久化。

### `ArchiveCoordinator::SetEpochMillisClockForTesting`（第 643 行）

```cpp
void ArchiveCoordinator::SetEpochMillisClockForTesting(EpochMillisClock clock)
```

**作用**：注入测试用 epoch 毫秒时钟并立即重算 lag，避免「先设时钟再跑」的断言读到旧采样。

**输入**：clock 为可调用时钟（可为空，表示回退 system_clock）。
**输出**：替换时钟并立即重采样 lag，void 返回且无失败路径。

### `ArchiveCoordinator::RegisterMetrics`（第 650 行）

```cpp
void ArchiveCoordinator::RegisterMetrics(replication::MetricsRegistry *registry)
```

**作用**：幂等注册归档观测指标（last snapshot/wal index、lag、队列深度、失败/重试/字节计数、最近成功时间、快照数）；registry 为空或已注册则直接返回。

**输入**：registry 可为空指针，允许重复调用。
**输出**：首次注册时挂上归档 gauge/counter（/metrics 可见）；空指针或已注册为空操作。

### `ArchiveCoordinator::EpochMillisLocked`（第 672 行）

```cpp
auto ArchiveCoordinator::EpochMillisLocked() const -> std::int64_t
```

**作用**：返回当前 epoch 毫秒：测试注入了时钟用注入值，否则取 system_clock。

**输入**：调用方持锁；可能已注入测试时钟。
**输出**：返回 epoch 毫秒（测试时钟或 system_clock）。

### `ArchiveCoordinator::RefreshLagLocked`（第 679 行）

```cpp
void ArchiveCoordinator::RefreshLagLocked(std::int64_t now_ms)
```

**作用**：用 now_ms 与最近一次成功归档时间重算 lag_seconds；从未成功或时钟回拨时夹紧为 0，不出现负值。

**输入**：now_ms 为采样时刻毫秒。
**输出**：就地更新 lag_seconds_（负值夹紧为 0），void 返回。

### `ArchiveCoordinator::Status`（第 689 行）

```cpp
auto ArchiveCoordinator::Status() const -> ArchiveCoordinatorStatus
```

**作用**：加锁拷贝一份完整状态快照（enabled/running/state、队列、各类计数、最近 index/error、lag、本地快照代数），供 /metrics 与外部查询无锁使用。

**输入**：无参数（内部加锁拷贝）。
**输出**：返回按值构造的 ArchiveCoordinatorStatus 快照，调用方无需持锁。

### `ArchiveCoordinator::WorkerLoop`（第 719 行）

```cpp
void ArchiveCoordinator::WorkerLoop()
```

**作用**：worker 主循环：优先处理队列、到期则跑一轮扫描、否则按 next_scan 等待唤醒；收到 stop 时按 flush 语义排空队列并补最后一轮扫描后退出。

**输入**：前置条件为 running_ 已置位且 stop 未请求；无显式参数。
**输出**：循环至 stop 后把 running_ 置 false；副作用为周期归档上传与状态持久化，void 返回。

### `ArchiveCoordinator::ProcessItemWithRetries`（第 765 行）

```cpp
auto ArchiveCoordinator::ProcessItemWithRetries(const WorkItem &item, std::string *error) -> bool
```

**作用**：按 max_retries 重试执行一个工作项，成功/失败分别记账；每次失败前递增重试计数、刷新 lag 并持久化状态，退避期间收到 stop（非 flush）则放弃当前项返回 false。

**输入**：item 为 kScan/kSnapshot/kWal 之一，error 可为空。
**输出**：成功返回 true 并清 error；重试耗尽或退避被 stop 打断返回 false 并写 error。

### `ArchiveCoordinator::ProcessScan`（第 822 行）

```cpp
auto ArchiveCoordinator::ProcessScan(std::string *error, bool *skipped, bool *snapshot_archived, bool *wal_archived) -> bool
```

**作用**：扫描并归档快照与 WAL 两个本地目录；两者都未配置时只标记 skipped 并成功返回，否则分别执行、把第一条错误写 error 返回 false。

**输入**：skipped/snapshot_archived/wal_archived 三个出参均可为空。
**输出**：成功返回 true 并写三个标志；任一子归档失败返回 false 并写首个 error。

### `ArchiveCoordinator::ProcessSnapshot`（第 891 行）

```cpp
auto ArchiveCoordinator::ProcessSnapshot(int requested_index, std::string *error, bool *skipped, bool *archived) -> bool
```

**作用**：只读扫描完整快照代并把新代交给 service->ArchiveSnapshots 上传；本地无完整代、或 local_max/请求 index 已被归档过时幂等跳过，成功后用远端清单最大 index 推进并累计新上传字节。

**输入**：requested_index>0 时重点检查该代，否则扫描全部；三个出参均可为空。
**输出**：成功返回 true 并置 skipped/archived；目录未配置或上传失败返回 false 并写 error。

### `ArchiveCoordinator::ProcessWal`（第 965 行）

```cpp
auto ArchiveCoordinator::ProcessWal(int requested_index, std::string *error, bool *skipped, bool *archived) -> bool
```

**作用**：归档 WAL：本地无新段时若远端 manifest 缺 timeline 指纹会补传一次（P0-2 治愈），否则幂等跳过；需要时调 service->ArchiveWal，再用远端 manifest 的 last_index 与字节数推进状态。

**输入**：requested_index 语义同快照；三个出参均可为空。
**输出**：成功返回 true 并置 skipped/archived；未配置或 WAL 归档失败返回 false 并写 error。

### `ArchiveCoordinator::RecordWorkSuccess`（第 1058 行）

```cpp
void ArchiveCoordinator::RecordWorkSuccess(const WorkItem &item, bool skipped, bool snapshot_archived, bool wal_archived)
```

**作用**：成功记账：递增 processed/cycles/snapshot/wal 计数并判定 skipped，清空 last_error；只在真正归档了内容时推进 last_success_at，刷新 lag 后持久化状态。

**输入**：item 的种类/下标与 skipped/snapshot/wal 三个结果标志。
**输出**：更新计数、last_success_at 与 lag 并持久化状态，void 返回。

### `ArchiveCoordinator::RecordWorkFailure`（第 1086 行）

```cpp
void ArchiveCoordinator::RecordWorkFailure(const WorkItem &item, const std::string &error)
```

**作用**：失败记账：递增 processed/cycles/failures 与失败计数器，写入 last_error、刷新 lag（断网时随失败继续增长）并持久化状态，最后打 warn 日志。

**输入**：失败工作项 item 与错误串 error。
**输出**：递增 processed/failures、置 last_error、刷新 lag 并持久化，void 返回。

### `ArchiveCoordinator::WaitBackoff`（第 1105 行）

```cpp
auto ArchiveCoordinator::WaitBackoff(int backoff_ms) -> bool
```

**作用**：按退避时间做可中断等待：stop 且非 flush 时返回 false 放弃当前项，flush 停机则立即返回 true 继续排空，否则等满后返回 true。

**输入**：backoff_ms 为等待毫秒，<=0 时只检查停止标志。
**输出**：返回是否继续；stop 且非 flush 返回 false，flush 停机立即 true，正常等满 true。

### `ArchiveCoordinator::LoadStateLocked`（第 1123 行）

```cpp
auto ArchiveCoordinator::LoadStateLocked() -> bool
```

**作用**：读取 `<data_dir>/archive_state.json` 恢复最近归档 index/error/时间；文件不存在视为首次运行，解析失败只告警并从零重扫（远端归档幂等），不阻塞启动。

**输入**：调用方持锁；数据目录由 options_ 派生，文件可不存在。
**输出**：成功或无文件返回 true 并载入字段；解析损坏告警返回 false（调用方从零重扫）。

### `ArchiveCoordinator::PersistStateLocked`（第 1146 行）

```cpp
void ArchiveCoordinator::PersistStateLocked()
```

**作用**：把当前状态写临时文件再 rename 原子发布；Windows 上 rename 失败用 remove+rename 兜底，失败只更新 last_error、不抛异常。

**输入**：调用方持锁；data_dir 可空（空则不落盘）。
**输出**：原子写入状态文件；失败只更新 last_error，void 返回且不抛异常。

### `ArchiveCoordinator::IntervalMs`（第 1192 行）

```cpp
auto ArchiveCoordinator::IntervalMs() const -> int
```

**作用**：返回夹紧后的扫描周期毫秒（最小 1）。

**输入**：无参数。
**输出**：返回已夹紧且 >=1 的周期毫秒。

### `ArchiveCoordinator::QueueCapacity`（第 1194 行）

```cpp
auto ArchiveCoordinator::QueueCapacity() const -> int
```

**作用**：返回夹紧后的有界队列容量（最小 1）。

**输入**：无参数。
**输出**：返回已夹紧且 >=1 的队列容量。

### `ArchiveCoordinator::Attempts`（第 1196 行）

```cpp
auto ArchiveCoordinator::Attempts() const -> int
```

**作用**：返回夹紧后的单工作项最大尝试次数（最小 1，含首次尝试）。

**输入**：无参数。
**输出**：返回已夹紧且 >=1 的最大尝试次数。

### `ArchiveCoordinator::BackoffForAttempt`（第 1198 行）

```cpp
auto ArchiveCoordinator::BackoffForAttempt(int attempt) const -> int
```

**作用**：返回第 attempt 次重试的退避毫秒：从 retry_backoff_ms 起步、每次乘 2、封顶 60000ms。

**输入**：attempt 为 0 起的重试序号（负数按 0 处理）。
**输出**：返回指数退避毫秒，封顶 60000。

## `src/bustub_replica/bus_tub_storage_engine.cpp`

### `PutU32`（第 26 行）

```cpp
void PutU32(std::vector<char> *out, std::uint32_t value)
```

**作用**：把 u32 按小端追加到字节缓冲，用于 DAT1 快照头里的 catalog_size 等字段。

**输入**：out 为必填追加缓冲，value 为待编码 u32。
**输出**：向 out 追加 4 字节小端（archive_state.json 的字段编码），void 返回且无失败路径。

### `PutU64`（第 31 行）

```cpp
void PutU64(std::vector<char> *out, std::uint64_t value)
```

**作用**：把 u64 按小端追加到字节缓冲，用于 DAT1 快照头里的 db_size 字段。

**输入**：out 为必填追加缓冲，value 为待编码 u64。
**输出**：向 out 追加 8 字节小端（updated_at 的毫秒值编码），void 返回且无失败路径。

### `GetU32`（第 36 行）

```cpp
auto GetU32(const char *data, std::size_t size, std::size_t *offset, std::uint32_t *value) -> bool
```

**作用**：从 data 的 offset 处读小端 u32 并前移 offset；剩余字节不足返回 false。

**输入**：data/size 为缓冲，offset 为读写位置，value 为必填写出位置。
**输出**：成功写 *value 并前移 offset 4 返回 true；状态缓冲剩余不足返回 false 且不写。

### `GetU64`（第 48 行）

```cpp
auto GetU64(const char *data, std::size_t size, std::size_t *offset, std::uint64_t *value) -> bool
```

**作用**：从 data 的 offset 处读小端 u64 并前移 offset；剩余字节不足返回 false。

**输入**：data/size 为缓冲，offset 为读写位置，value 为必填写出位置。
**输出**：成功写 *value 并前移 offset 8 返回 true；状态缓冲剩余不足返回 false 且不写。

### `BusTubStorageEngine::BusTubStorageEngine`（第 63 行）

```cpp
BusTubStorageEngine::BusTubStorageEngine(std::string db_path) : db_path_(std::move(db_path))
```

**作用**：构造时创建 BusTubInstance 并 EnableManagedTxn，使事务由状态机按 logical txn_id 显式管理。

**输入**：db_path 为 BusTub 数据库文件路径（可不存在，实例会创建）。
**输出**：构造出已 EnableManagedTxn 的实例；失败只能以异常形式暴露。

### `BusTubStorageEngine::~BusTubStorageEngine`（第 68 行）

```cpp
BusTubStorageEngine::~BusTubStorageEngine()
```

**作用**：析构前 AbortAllTxns，避免 BusTubInstance 销毁时残留未结束事务。

**输入**：无参数（对象析构）。
**输出**：析构前 AbortAllTxns 回滚残留事务，不抛异常。

### `BusTubStorageEngine::ExecuteLocal`（第 70 行）

```cpp
auto BusTubStorageEngine::ExecuteLocal(const std::string &sql) -> SqlExecResult
```

**作用**：用 SimpleStreamWriter 本地执行一条 SQL；BusTub Exception/std::exception 一律转成 {false, what()}，成功返回输出文本。

**输入**：sql 为单条 SQL 文本。
**输出**：成功返回 {true,输出文本}；SQL 错误/异常返回 {false, what()}，不抛。

### `BusTubStorageEngine::ExecuteInTxn`（第 86 行）

```cpp
auto BusTubStorageEngine::ExecuteInTxn(const std::string &txn_id, const std::string &sql) -> SqlExecResult
```

**作用**：按 txn_id 取已登记的 BusTub 事务执行 SQL；事务不存在返回 transaction not found，执行失败或抛异常也返回 ok=false。

**输入**：txn_id 须已由 BeginTxn 登记，sql 为事务内 SQL。
**输出**：成功返回 {true,output}；事务不存在/执行失败/异常返回 {false,原因}。

### `BusTubStorageEngine::BeginTxn`（第 101 行）

```cpp
auto BusTubStorageEngine::BeginTxn(const std::string &txn_id, timestamp_t read_ts) -> bool
```

**作用**：在 txn_manager 上以 read_ts BeginAt 创建事务并登记 txn_id；空 id/无 manager 返回 false，重复 txn_id 视为已存在成功。

**输入**：txn_id 非空，read_ts 为显式 MVCC 读时间戳。
**输出**：成功登记并返回 true；空 id/无 txn_manager/BeginAt 失败返回 false；重复 id 直接 true。

### `BusTubStorageEngine::CommitTxn`（第 116 行）

```cpp
auto BusTubStorageEngine::CommitTxn(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecResult
```

**作用**：先从登记表摘除 txn_id，再以 commit_ts 调 CommitAt；成功返回 committed，失败/异常返回 false+原因，事务不存在直接失败。

**输入**：txn_id 须在登记表，commit_ts 为提交时间戳。
**输出**：成功 {true,committed}；失败/异常 {false,原因}；不存在 {false,transaction not found}。

### `BusTubStorageEngine::AbortTxn`（第 131 行）

```cpp
auto BusTubStorageEngine::AbortTxn(const std::string &txn_id) -> SqlExecResult
```

**作用**：从登记表摘除并 Abort 事务；事务不存在也返回 {true, aborted}（幂等），Abort 抛异常返回 false。

**输入**：txn_id 任意（不存在也按幂等成功处理）。
**输出**：返回 {true,aborted}；Abort 抛异常时返回 {false,what()}。

### `BusTubStorageEngine::AbortAllTxns`（第 146 行）

```cpp
void BusTubStorageEngine::AbortAllTxns()
```

**作用**：先快照全部 txn_id 再逐个 AbortTxn，避免遍历中修改 map；用于析构/恢复/重置前清空事务。

**输入**：无参数，可存在任意数量活动事务。
**输出**：所有登记事务被回滚且登记表清空，void 返回。

### `BusTubStorageEngine::HasTxn`（第 157 行）

```cpp
auto BusTubStorageEngine::HasTxn(const std::string &txn_id) const -> bool
```

**作用**：只读判断 txn_id 是否仍登记在本地事务表（并发串行由状态机 mutex 保证）。

**输入**：txn_id 任意。
**输出**：返回该 id 是否仍在本地事务表（bool），只读。

### `BusTubStorageEngine::ActiveTxnIds`（第 161 行）

```cpp
auto BusTubStorageEngine::ActiveTxnIds() const -> std::vector<std::string>
```

**作用**：返回本地事务表中的全部 txn_id，切主时 txn monitor 逐个提 abort 命令。

**输入**：无参数。
**输出**：返回本地事务 id 列表，可能为空。

### `BusTubStorageEngine::CurrentTxnId`（第 170 行）

```cpp
auto BusTubStorageEngine::CurrentTxnId() const -> std::string
```

**作用**：返回事务表中任意一个 txn_id（begin() 的第一个），无活动事务返回空串。

**输入**：无参数。
**输出**：返回事务表中 begin() 第一个 txn_id；无活动事务返回空串。

### `BusTubStorageEngine::SerializeDatabase`（第 177 行）

```cpp
auto BusTubStorageEngine::SerializeDatabase(std::vector<char> *out) -> bool
```

**作用**：导出 DAT1 整库快照：catalog checkpoint + db 文件原始字节，用 Begin/EndCheckpoint 冻结检查点；任一环节失败返回 false。

**输入**：out 为必填且会被清空的输出缓冲。
**输出**：成功写入 DAT1 字节返回 true；catalog/checkpoint/IO 失败返回 false（out 可能已部分写入）。

### `BusTubStorageEngine::RestoreDatabase`（第 215 行）

```cpp
auto BusTubStorageEngine::RestoreDatabase(const char *data, std::size_t size) -> bool
```

**作用**：校验 DAT1 头（magic/version/catalog_size 上限/db_size 恰好到底）后交给 RestoreDatabaseLocked 重建整库；格式不符返回 false。

**输入**：data/size 为 DAT1 字节缓冲。
**输出**：成功整库恢复返回 true；magic/版本/长度/尾部校验失败返回 false。

### `BusTubStorageEngine::SerializeDatabaseToFile`（第 237 行）

```cpp
auto BusTubStorageEngine::SerializeDatabaseToFile(const std::string &path) -> bool
```

**作用**：把 DAT1 快照边读边写到指定文件（catalog 先取 checkpoint，db 字节流式拷贝），任一步 IO 失败返回 false。

**输入**：path 为 DAT1 输出文件路径。
**输出**：成功返回 true；catalog 导出、打开或读写失败返回 false。

### `BusTubStorageEngine::RestoreDatabaseFromFile`（第 289 行）

```cpp
auto BusTubStorageEngine::RestoreDatabaseFromFile(const std::string &path) -> bool
```

**作用**：从 DAT1 文件读 catalog 与 db 字节：AbortAllTxns、覆盖 db 文件、重建 BusTubInstance、RestoreCheckpoint，并 RestoreCommitTsLocked 校准提交时间戳。

**输入**：path 为 DAT1 文件路径（可不存在）。
**输出**：成功重建实例并返回 true；读取、覆盖 db、RestoreCheckpoint 失败返回 false。

### `BusTubStorageEngine::RestoreLegacyDatabase`（第 360 行）

```cpp
auto BusTubStorageEngine::RestoreLegacyDatabase(const std::vector<char> &catalog, const std::vector<char> &db_bytes, const std::vector<std::string> &index_ddl) -> bool
```

**作用**：旧 SQP3/SQP4 兼容入口：把 catalog+db 字节+可选 index DDL 转给 RestoreDatabaseLocked 恢复。

**输入**：catalog/db_bytes 为旧格式字节，index_ddl 可为空列表。
**输出**：返回底层 RestoreDatabaseLocked 的结果；格式不兼容或恢复失败为 false。

### `BusTubStorageEngine::RestoreDatabaseLocked`（第 365 行）

```cpp
auto BusTubStorageEngine::RestoreDatabaseLocked(const char *catalog, std::size_t catalog_size, const char *db, std::size_t db_size, const std::vector<std::string> *index_ddl) -> bool
```

**作用**：恢复共用实现：中止事务、用 db 字节重写 db 文件、重建实例、RestoreCheckpoint，非空时重放 index DDL，最后校准 commit_ts；任一步失败返回 false。

**输入**：catalog/db 指针与大小，index_ddl 可为空指针。
**输出**：成功返回 true 且实例处于可服务状态；任一步失败返回 false（已写文件不回滚）。

### `BusTubStorageEngine::RestoreCommitTsLocked`（第 400 行）

```cpp
void BusTubStorageEngine::RestoreCommitTsLocked()
```

**作用**：扫描所有表 tuple meta 取最大 ts_ 写回 txn_manager->last_commit_ts_，避免恢复后新事务时间戳回退。

**输入**：前置条件为 catalog 已恢复、txn_manager 可用。
**输出**：把 last_commit_ts_ 推回所有 tuple meta 的最大 ts_，void 返回。

### `BusTubStorageEngine::Reset`（第 420 行）

```cpp
void BusTubStorageEngine::Reset()
```

**作用**：中止全部事务、删除 db 文件并重建空 BusTubInstance，用于旧快照重放/测试的彻底重置。

**输入**：无参数，可带活动事务与旧 db 文件。
**输出**：事务全中止、db 文件删除并重建空实例，void 返回。

## `src/bustub_replica/replica_app.cpp`

### `Trim`（第 62 行）

```cpp
auto Trim(std::string text) -> std::string
```

**作用**：去掉字符串首尾空格/TAB/CR/LF；全空白返回空串（交互模式解析输入用）。

**输入**：text 为任意输入行（可全空白）。
**输出**：返回去掉首尾空格/TAB/CR/LF 的新串，全空白返回空串。

### `PrintExecutionResult`（第 72 行）

```cpp
void PrintExecutionResult(const SqlExecutionResult &result)
```

**作用**：按 OK/ERROR + output 的格式打印执行结果，output 末尾无换行时补一个（与 main.cpp 输出逐字一致）。

**输入**：result 含 ok 与 output 文本。
**输出**：向 stdout 打印 OK/ERROR 与 output（末尾补换行），void 返回。

### `ServerSqlConsensus::Propose`（第 88 行）

```cpp
auto ServerSqlConsensus::Propose(const std::string &payload, lsn_t lsn) -> replication::ProposeReply
```

**作用**：把 SQL payload 原样转发给 server_->Propose，不做重试、同步/加锁。

**输入**：payload 为 SqlCommand 编码字节，lsn 通常传 INVALID_LSN。
**输出**：返回 replication::ProposeReply（success/term/leader_id/index），失败语义由 server 填充。

### `ServerSqlConsensus::Query`（第 92 行）

```cpp
auto ServerSqlConsensus::Query() -> replication::QueryReply
```

**作用**：用空 key 调 server_->Query 走 ReadIndex 流程，返回共识层查询结果。

**输入**：无参数，内部构造空 key 的 QueryRequest。
**输出**：返回 replication::QueryReply（read_index/term/leader_id/found）。

### `ServerSqlConsensus::Term`（第 98 行）

```cpp
auto ServerSqlConsensus::Term() -> int
```

**作用**：转发 server_->Term() 读取当前任期。

**输入**：无参数。
**输出**：返回当前任期 int。

### `ServerSqlConsensus::LeaderId`（第 100 行）

```cpp
auto ServerSqlConsensus::LeaderId() -> int
```

**作用**：转发 server_->LeaderId() 读取已知 leader id。

**输入**：无参数。
**输出**：返回已知 leader id（未知时为哨兵值），不阻塞。

### `ServerSqlConsensus::LastApplied`（第 102 行）

```cpp
auto ServerSqlConsensus::LastApplied() -> int
```

**作用**：转发 server_->LastApplied() 读取本节点已 apply 的日志下标。

**输入**：无参数。
**输出**：返回本节点已 apply 的日志下标 int。

### `ServerSqlConsensus::IsLeader`（第 104 行）

```cpp
auto ServerSqlConsensus::IsLeader() -> bool
```

**作用**：判断 server 当前角色是否为 LEADER。

**输入**：无参数。
**输出**：返回当前角色是否为 LEADER（bool）。

### `ReplicaAppStateName`（第 106 行）

```cpp
auto ReplicaAppStateName(ReplicaAppState state) -> const char *
```

**作用**：把 ReplicaAppState 枚举转成 NEW/BUILDING/READY/STARTING/RUNNING/STOPPING/STOPPED/FAILED 字符串，未知值返回 UNKNOWN。

**输入**：state 为任意 ReplicaAppState 值（含未知）。
**输出**：返回对应状态名常量；未知值返回 UNKNOWN。

### `ReplicaApp::ReplicaApp`（第 132 行）

```cpp
ReplicaApp::ReplicaApp(replication::ReplicaConfig config, ReplicaAppDependencies dependencies, std::unique_ptr<replication::ReplicaServer> server, std::unique_ptr<replication::MetricsRegistry> owned_metrics, ReplicaOwnedRuntime owned_runtime, std::unique_ptr<replication::ObjectStore> owned_object_store, std::unique_ptr<ReplicaArchiveService> archive_service) : config_(std::move(config)), deps_(std::move(dependencies)), owned_metrics_(std::move(owned_metrics)), owned_runtime_(std::move(owned_runtime)), owned_object_store_(std::move(owned_object_store)), archive_service_(std::move(archive_service)), server_(std::move(server))
```

**作用**：构造 App：接管 server/runtime/归档组件所有权，缺 registry 时补建兜底并让 deps_.metrics 指向它、记录外部注册标记；按配置解析 WAL 时间线路径，归档服务启用时创建后台归档调度器。

**输入**：接收 server/runtime/归档组件所有权与 deps 借用视图，无返回值入参。
**输出**：构造出可 Start 的 App；成员初始化完成后各 getter 可用，失败仅以异常暴露。

### `ReplicaApp::MarkReady`（第 174 行）

```cpp
void ReplicaApp::MarkReady()
```

**作用**：以 release 语义把状态原子置为 kReady，表示 Build 成功、可以 Start。

**输入**：前置条件为 Builder 已完成装配、App 处于构造窗口。
**输出**：状态以 release 语义置为 kReady，void 返回。

### `ReplicaApp::ArchiveNow`（第 176 行）

```cpp
auto ReplicaApp::ArchiveNow(std::string *error) -> bool
```

**作用**：手动触发一次归档：未配置归档服务时写 error 返回 false，否则委托 archive_service_->ArchiveNow。

**输入**：error 可为空指针。
**输出**：成功返回 true；未配置归档服务返回 false 并写 error。

### `ReplicaApp::~ReplicaApp`（第 186 行）

```cpp
ReplicaApp::~ReplicaApp()
```

**作用**：析构兜底：Stop() 清理已启动资源、StopTxnMonitor() 并 Shutdown/reset server，保证 RAII 不泄漏。

**输入**：无参数（对象析构）。
**输出**：内部 Stop + StopTxnMonitor + server Shutdown/reset 完成清理，析构不抛异常。

### `ReplicaApp::Start`（第 201 行）

```cpp
auto ReplicaApp::Start(std::string *error) -> bool
```

**作用**：一次性启动：要求 kReady 且已装配 server，按 server.Start → StartRaft（可选）→ HTTP → SetMetrics → txn monitor → 归档调度器 顺序启动；任一步失败逆序回滚并置 kFailed，成功置 kRunning。

**输入**：error 可为空；前置条件为 kReady 且 server 已装配。
**输出**：成功返回 true 且状态为 kRunning；任一步失败返回 false、逆序回滚并写 error、状态 kFailed。

### `ReplicaApp::StartTxnMonitor`（第 311 行）

```cpp
auto ReplicaApp::StartTxnMonitor(std::string *error) -> bool
```

**作用**：清停止标志后创建 txn monitor 线程；线程创建异常时写 error 返回 false。

**输入**：error 可为空。
**输出**：成功返回 true 且线程已启动；线程创建异常返回 false 并写 error。

### `ReplicaApp::StopTxnMonitor`（第 324 行）

```cpp
void ReplicaApp::StopTxnMonitor()
```

**作用**：置停止标志并 join monitor 线程（RunTxnMonitor 分片睡眠，最多等约 10ms）。

**输入**：无参数，允许重复调用。
**输出**：停止标志置位并 join 线程，void 返回。

### `ReplicaApp::RollbackStart`（第 331 行）

```cpp
void ReplicaApp::RollbackStart() noexcept
```

**作用**：noexcept 逆序回滚已启动部分：归档调度器 Stop(false) → txn monitor → HTTP → server->Shutdown，吞掉所有异常。

**输入**：前置条件为 Start 中途失败（部分组件已启动）。
**输出**：逆序停止已启动组件，noexcept 无返回值。

### `ReplicaApp::Stop`（第 352 行）

```cpp
void ReplicaApp::Stop()
```

**作用**：幂等停机：kStopped 直接返回；按 归档调度器 Stop(true) → txn monitor → HTTP → server Shutdown/reset 顺序停止，终态 kStopped 不可重启。

**输入**：无参数；前置状态任意，kStopped 时幂等返回。
**输出**：资源按序停止后状态置 kStopped，void 返回且不可再 Start。

### `ReplicaApp::Shutdown`（第 379 行）

```cpp
void ReplicaApp::Shutdown()
```

**作用**：Stop() 的别名，供外部以 Shutdown 语义统一调用停机。

**输入**：无参数。
**输出**：等价 Stop()，void 返回。

### `ReplicaApp::RunTxnMonitor`（第 385 行）

```cpp
void ReplicaApp::RunTxnMonitor()
```

**作用**：100ms 轮询角色：发现本节点刚当选 leader 时，把旧 leader 遗留的活动事务逐个编码成 kAbort 命令 Propose，防止跨任期挂起事务。

**输入**：运行在 monitor 线程内，无参数。
**输出**：循环至停止标志；对刚当选 leader 时的遗留事务提交 abort（副作用），void 返回。

### `ReplicaApp::WaitForLeader`（第 418 行）

```cpp
auto ReplicaApp::WaitForLeader(int wait_ms) const -> bool
```

**作用**：在 wait_ms 内每 50ms 轮询是否为 LEADER；状态离开 kRunning 或超时返回 false。

**输入**：wait_ms 为等待毫秒（负数按 0）。
**输出**：返回是否在时限内观察到本节点为 LEADER；状态提前终止或超时为 false。

### `ReplicaApp::RunRead`（第 433 行）

```cpp
auto ReplicaApp::RunRead(const std::string &statement) -> int
```

**作用**：用 ExecuteLocalSql 本地执行只读语句并打印结果，成功返回 0、失败返回 1。

**输入**：statement 为只读 SQL。
**输出**：打印执行结果并返回 0（成功）/1（失败）。

### `ReplicaApp::RunWrite`（第 439 行）

```cpp
auto ReplicaApp::RunWrite(const std::string &statement, std::uint64_t *next_request_id, bool is_leader) -> int
```

**作用**：非 leader 打印 NOT_LEADER 返回 2；否则用自增 request_id 编码命令后 Propose，未提交按 NOT_LEADER 返回 2，编码失败返回 1，成功后取 ExecuteLeaderSql 缓存结果按 ok 返回 0/1。

**输入**：statement 为写 SQL，next_request_id 为自增 id 指针，is_leader 为角色标志。
**输出**：返回 0 成功、1 编码/执行失败、2 非 leader 或 Propose 未提交，并打印 NOT_LEADER 信息。

### `ReplicaApp::RunStatement`（第 463 行）

```cpp
auto ReplicaApp::RunStatement(const std::string &statement, std::uint64_t *next_request_id, bool is_leader) -> int
```

**作用**：按 IsReadOnlySql 分流：只读语句走 RunRead，写入走 RunWrite。

**输入**：statement 与 next_request_id、is_leader。
**输出**：按只读/写分别返回 RunRead 或 RunWrite 的 0/1/2。

### `ReplicaApp::Run`（第 470 行）

```cpp
auto ReplicaApp::Run(ReplicaRunOptions options) -> int
```

**作用**：运行模式入口：要求 kRunning 且 state_machine=='sql'（否则打印原因返回 2）；WaitForLeader 后执行 one-shot 语句或读 stdin 交互，serve 模式轮询 Running() 直到外部 Stop()；one-shot 返回该语句退出码、interactive 返回最后一条语句退出码、serve 返回 0。

**输入**：options 选择 one-shot/interactive/serve；前置条件为 kRunning 且 sql 状态机。
**输出**：返回退出码（2 表示前置不满足）；serve 阻塞到外部 Stop() 后返回 0。

## `src/bustub_replica/replica_archive_service.cpp`

### `SetError`（第 31 行）

```cpp
void SetError(std::string *error, const std::string &message)
```

**作用**：把 message 写入可选 error 出参；error 为空指针时静默忽略。

**输入**：error 可为空，message 为失败描述。
**输出**：error 非空时被覆盖，void 返回且无失败路径。

### `JoinKey`（第 38 行）

```cpp
auto JoinKey(const std::string &prefix, const std::string &suffix) -> std::string
```

**作用**：拼 `<prefix>/<suffix>`；prefix 为空时只返回 suffix（suffix 自身是合法 key）。

**输入**：prefix 可为空，suffix 为合法 key 片段。
**输出**：返回拼接后的 key，无失败路径。

### `ParseGenerationDirectoryName`（第 46 行）

```cpp
auto ParseGenerationDirectoryName(const std::string &name, int *index) -> bool
```

**作用**：解析 `snap-<index>` 目录名（index>0、无前导 0、纯数字）；不符合命名直接忽略并返回 false。

**输入**：name 为目录名，index 为必填写出位置。
**输出**：合法时写 *index 返回 true；非法命名返回 false 且不写出参。

### `IsRegularFile`（第 72 行）

```cpp
auto IsRegularFile(const fs::path &path) -> bool
```

**作用**：用 symlink_status 判断是否为普通文件（不跟随符号链接），用于判定快照代是否完整。

**输入**：path 可为目录、缺失路径或符号链接。
**输出**：返回是否为普通文件（用于判定 snap 代完整）；stat 失败或悬空链接返回 false。

### `ListLocalCompleteGenerations`（第 82 行）

```cpp
auto ListLocalCompleteGenerations(const std::string &snapshot_dir, std::vector<int> *indices, std::string *error) -> bool
```

**作用**：只读枚举快照目录，只收 MANIFEST 与 state.bin 同时存在的完整代并升序；目录不存在视为空，stat/遍历错误写 error 返回 false。

**输入**：snapshot_dir 可不存在；indices 必填空且会被清空；error 可为空。
**输出**：成功返回 true 并给出升序完整代列表；任何文件系统错误返回 false（具体原因写入 error）。

### `ReplicaArchiveService::ReplicaArchiveService`（第 131 行）

```cpp
ReplicaArchiveService::ReplicaArchiveService(ReplicaArchiveOptions options, replication::ObjectStore *object_store) : options_(std::move(options)), object_store_(object_store), archiver_(options_.snapshot_dir, object_store_, replication::SnapshotArchiverOptions
```

**作用**：构造归档服务：保存选项与借用的 ObjectStore，并用 snapshot_dir/archive_prefix/verify_remote 初始化内嵌 SnapshotArchiver。

**输入**：options 为归档选项，object_store 可为空指针（空则服务不可用）。
**输出**：构造出服务与内嵌 SnapshotArchiver；Enabled() 由 store 是否为空决定。

### `ReplicaArchiveService::ObjectStoreKind`（第 137 行）

```cpp
auto ReplicaArchiveService::ObjectStoreKind() const -> const char *
```

**作用**：返回对象存储的 Kind（如 local/unsupported），未配置时返回 none。

**输入**：无参数。
**输出**：返回对象存储 Kind 串；未配置返回 none。

### `ReplicaArchiveService::ArchivedSnapshotPrefix`（第 141 行）

```cpp
auto ReplicaArchiveService::ArchivedSnapshotPrefix(int index) const -> std::string
```

**作用**：返回远端某代快照的 key 前缀 `<archive_prefix>/snapshots/snap-<index>`（archive_prefix 为空则无前导目录），不做参数校验。

**输入**：index 为快照代号（不校验合法性）。
**输出**：返回拼接后的远端 key 前缀串（archive_prefix 为空时以 snapshots/ 开头）。

### `ReplicaArchiveService::WalKeyPrefix`（第 145 行）

```cpp
auto ReplicaArchiveService::WalKeyPrefix() const -> std::string
```

**作用**：返回远端 WAL 命名空间 key 前缀 `<archive_prefix>/wal`（archive_prefix 为空时为 wal）。

**输入**：无参数。
**输出**：返回拼接后的 key 前缀串（archive_prefix 为空时以 wal 开头）。

### `ReplicaArchiveService::NormalizedPrefix`（第 149 行）

```cpp
auto ReplicaArchiveService::NormalizedPrefix(std::string *prefix, std::string *error) const -> bool
```

**作用**：把 archive_prefix 校验/规范化为合法对象 key 前缀；空前缀成功返回空串，非法时写 error 返回 false。

**输入**：prefix 为必填写出位置，error 可为空。
**输出**：合法返回 true（空前缀写空串）；archive_prefix 非法返回 false 并写 error。

### `ReplicaArchiveService::Validate`（第 162 行）

```cpp
auto ReplicaArchiveService::Validate(std::string *error) const -> bool
```

**作用**：服务可用性校验：ObjectStore 为空或 archive_prefix 非法时写 error 返回 false。

**输入**：error 可为空。
**输出**：可用返回 true；无 ObjectStore 或 archive_prefix 非法返回 false 并写 error。

### `ReplicaArchiveService::ArchiveSnapshots`（第 171 行）

```cpp
auto ReplicaArchiveService::ArchiveSnapshots(std::vector<replication::SnapshotArchiveInfo> *archived, std::string *error) -> bool
```

**作用**：枚举本地完整快照代并逐代 ArchiveGeneration 上传；调用方要清单时再 ListArchived 回读，任一代失败立即返回 false。

**输入**：archived 可为空，error 可为空；要求 snapshot_dir 已配置。
**输出**：全部上传成功返回 true（archived 非空时回读远端清单）；任一代失败返回 false 并写 error。

### `ReplicaArchiveService::ArchiveWal`（第 198 行）

```cpp
auto ReplicaArchiveService::ArchiveWal(std::string *error) -> bool
```

**作用**：把本地封存 WAL 段（含时间线的严格校验与上传）经 wal_archive::CopyTo 复制到 `<prefix>/wal`，失败写 error。

**输入**：error 可为空；要求 wal_archive_dir 已配置。
**输出**：CopyTo 成功返回 true；未配置、前缀非法或上传失败返回 false 并写 error。

### `ReplicaArchiveService::ArchiveNow`（第 214 行）

```cpp
auto ReplicaArchiveService::ArchiveNow(std::string *error) -> bool
```

**作用**：手动归档入口：校验后按配置先快照、后 WAL 的顺序归档；两者都未配置时报错返回 false。

**输入**：error 可为空；至少一个归档目录已配置。
**输出**：全部成功返回 true；两者都未配置或任一步失败返回 false 并写 error。

### `ReplicaArchiveService::ListSnapshots`（第 233 行）

```cpp
auto ReplicaArchiveService::ListSnapshots(std::vector<replication::SnapshotArchiveInfo> *snapshots, std::string *error) const -> bool
```

**作用**：校验后列出远端已提交的完整快照代（来自 ARCHIVE_META 提交标记）；输出指针为空报错。

**输入**：snapshots 为必填且会被清空的输出参数。
**输出**：成功填远端清单返回 true；空指针或校验失败返回 false 并写 error。

### `ReplicaArchiveService::ListWal`（第 246 行）

```cpp
auto ReplicaArchiveService::ListWal(replication::wal_archive::Manifest *manifest, bool *manifest_exists, std::string *error) const -> bool
```

**作用**：读取并解析远端 wal_archive.manifest；对象不存在时返回成功且 manifest_exists=false，解析失败返回 false。

**输入**：manifest 为必填输出、manifest_exists 可为空，error 可为空。
**输出**：成功返回 true（对象不存在时 exists=false 且清单为空）；解析失败返回 false。

### `ReplicaArchiveService::List`（第 284 行）

```cpp
auto ReplicaArchiveService::List(ReplicaArchiveInventory *inventory, std::string *error) const -> bool
```

**作用**：一次性读取归档清单：先 ListSnapshots 再 ListWal，任一失败返回 false。

**输入**：inventory 为必填输出参数（整体重置）。
**输出**：成功填快照清单与 WAL 清单返回 true；任一子调用失败返回 false。

### `ReplicaArchiveService::FetchSnapshot`（第 296 行）

```cpp
auto ReplicaArchiveService::FetchSnapshot(int index, const std::string &dest_dir, std::string *error) const -> bool
```

**作用**：校验服务后，把远端指定代的快照文件下载并还原到 dest_dir。

**输入**：index 为快照代号，dest_dir 为目标目录，error 可为空。
**输出**：下载还原成功返回 true；校验或 IO 失败返回 false 并写 error。

### `ReplicaArchiveService::FetchWal`（第 303 行）

```cpp
auto ReplicaArchiveService::FetchWal(const std::string &dest_dir, std::string *error) const -> bool
```

**作用**：校验服务与前缀后，把远端 WAL 归档集合下载到 dest_dir。

**输入**：dest_dir 为目标目录，error 可为空。
**输出**：下载成功返回 true；校验或 IO 失败返回 false 并写 error。

## `src/bustub_replica/replica_builder.cpp`

### `NormalizeConfig`（第 68 行）

```cpp
void NormalizeConfig(replication::ReplicaConfig *config)
```

**作用**：B0 规范化 peers：peers 为空且 port 合法时填入单节点 {port}；peers[node_id]==0 时用自己的 port 补该项。

**输入**：config 为必填可变副本，peers 可空或 peers[node_id]==0。
**输出**：就地补齐 peers，void 返回且无失败路径。

### `JoinErrors`（第 83 行）

```cpp
auto JoinErrors(const std::vector<std::string> &errors) -> std::string
```

**作用**：把最多 3 条校验错误用 `; ` 拼成一行，其余以 `... (+N more)` 省略，避免超长错误串淹没日志。

**输入**：errors 为错误列表（可为空列表）。
**输出**：返回最多 3 条以 `; ` 拼接的串，超出部分折叠为 `... (+N more)`。

### `MakeWalTimeline`（第 107 行）

```cpp
auto MakeWalTimeline(const replication::ReplicaConfig &config) -> std::shared_ptr<replication::WalTimeline>
```

**作用**：按配置推导路径并创建/打开 WalTimeline；未启用或打开失败只告警并返回 nullptr（Build 继续，时间线是旁路）。

**输入**：config 提供时间线路径与 fsync 开关。
**输出**：成功返回已打开的 shared_ptr；未启用或打开失败返回 nullptr（仅告警）。

### `MakeWalTimelineOptions`（第 123 行）

```cpp
auto MakeWalTimelineOptions(const replication::ReplicaConfig &config, std::shared_ptr<replication::WalTimeline> timeline) -> replication::WalTimelineOptions
```

**作用**：打包 WAL 时间线选项（路径、fsync、已打开实例）；path 为空表示关闭，WalWriter 走零开销路径。

**输入**：config 与已打开 timeline（可为空）。
**输出**：返回打包好的 WalTimelineOptions；path 为空表示关闭。

### `RegisterWalTimelineMetrics`（第 133 行）

```cpp
void RegisterWalTimelineMetrics(replication::MetricsRegistry *metrics, const std::string &node_label, const std::shared_ptr<replication::WalTimeline> &timeline)
```

**作用**：注册 wal_timeline_append_total / wal_timeline_error_total 两个 gauge；metrics 或 timeline 为空时不注册。

**输入**：metrics 与 timeline 均需非空，node_label 为标签。
**输出**：注册 append/error 两个 gauge；任一为空则空操作。

### `ReplicaBuilder::Config`（第 146 行）

```cpp
auto ReplicaBuilder::Config() -> replication::ReplicaConfig &
```

**作用**：返回可变配置引用并把 has_config_ 置 true（等价显式给过配置），供嵌入式逐字段赋值。

**输入**：无参数。
**输出**：返回可写引用；副作用是 has_config_ 置位，之后 Build 不再报配置缺失。

### `ReplicaBuilder::WithConfig`（第 151 行）

```cpp
auto ReplicaBuilder::WithConfig(replication::ReplicaConfig config) -> ReplicaBuilder &
```

**作用**：整体替换配置并标记已提供配置，返回 *this 以便链式装配。

**输入**：config 为完整配置值。
**输出**：返回 *this；config_ 已替换且 has_config_ 为 true。

### `ReplicaBuilder::WithStateMachine`（第 157 行）

```cpp
auto ReplicaBuilder::WithStateMachine(replication::StateMachine *state_machine) -> ReplicaBuilder &
```

**作用**：注入 Apply 目标状态机（借用指针，server 只使用不拥有），返回 *this。

**输入**：state_machine 为借用指针（可空，Build 校验）。
**输出**：返回 *this，deps_.state_machine 已更新。

### `ReplicaBuilder::WithStorageEngine`（第 162 行）

```cpp
auto ReplicaBuilder::WithStorageEngine(replication::WalStorage *storage_engine) -> ReplicaBuilder &
```

**作用**：注入 WAL 落盘后端（借用指针），返回 *this。

**输入**：storage_engine 为借用指针。
**输出**：返回 *this，deps_.storage_engine 已更新。

### `ReplicaBuilder::WithTransport`（第 167 行）

```cpp
auto ReplicaBuilder::WithTransport(replication::RaftTransport *transport) -> ReplicaBuilder &
```

**作用**：注入出站 Raft RPC 实现（借用指针），返回 *this。

**输入**：transport 为借用指针。
**输出**：返回 *this，deps_.transport 已更新。

### `ReplicaBuilder::WithMetrics`（第 172 行）

```cpp
auto ReplicaBuilder::WithMetrics(replication::MetricsRegistry *metrics) -> ReplicaBuilder &
```

**作用**：注入外部 MetricsRegistry（Build 内注册、App 不拥有），返回 *this。

**输入**：metrics 可为空指针（空 = App 自建）。
**输出**：返回 *this，deps_.metrics 已更新。

### `ReplicaBuilder::WithHttp`（第 177 行）

```cpp
auto ReplicaBuilder::WithHttp(replication::HttpServer *http) -> ReplicaBuilder &
```

**作用**：注入 HTTP 服务对象（Build 只登记路由、不 Start，Start/Stop 由 App 委托），返回 *this。

**输入**：http 可为空指针。
**输出**：返回 *this，deps_.http 已更新。

### `ReplicaBuilder::WithSqlHandler`（第 182 行）

```cpp
auto ReplicaBuilder::WithSqlHandler(SqlHandler handler) -> ReplicaBuilder &
```

**作用**：注入 SQL RPC handler（state_machine=='sql' 时必填），Build 装进 server，返回 *this。

**输入**：handler 可空（sql 模式必须非空，Build 校验）。
**输出**：返回 *this，deps_.sql_handler 已更新。

### `ReplicaBuilder::WithSnapshotStore`（第 187 行）

```cpp
auto ReplicaBuilder::WithSnapshotStore(replication::SnapshotStore *snapshot_store) -> ReplicaBuilder &
```

**作用**：注入 v2 快照目录（恢复输入，借用），返回 *this。

**输入**：snapshot_store 为借用指针。
**输出**：返回 *this，deps_.snapshot_store 已更新。

### `ReplicaBuilder::WithSnapshotFile`（第 192 行）

```cpp
auto ReplicaBuilder::WithSnapshotFile(replication::SnapshotFile *snapshot_file) -> ReplicaBuilder &
```

**作用**：注入 v1 单文件快照（旧格式恢复/安装，借用），返回 *this。

**输入**：snapshot_file 为借用指针。
**输出**：返回 *this，deps_.snapshot_file 已更新。

### `ReplicaBuilder::WithHardState`（第 197 行）

```cpp
auto ReplicaBuilder::WithHardState(replication::HardState *hard_state) -> ReplicaBuilder &
```

**作用**：注入 term/votedFor 持久化对象（借用），返回 *this。

**输入**：hard_state 为借用指针。
**输出**：返回 *this，deps_.hard_state 已更新。

### `ReplicaBuilder::WithRecovery`（第 202 行）

```cpp
auto ReplicaBuilder::WithRecovery(bool enabled) -> ReplicaBuilder &
```

**作用**：设置 Build 时是否执行 RecoverFromWal/LoadHardState（默认关闭，保持调用方自己恢复的语义）。

**输入**：enabled 为是否在 Build 内执行恢复。
**输出**：返回 *this，recovery_ 已更新。

### `ReplicaBuilder::WithPeerNormalization`（第 207 行）

```cpp
auto ReplicaBuilder::WithPeerNormalization(bool enabled) -> ReplicaBuilder &
```

**作用**：设置 Build/Validate 前是否按 B0 规则规范化 peers（默认关闭）。

**输入**：enabled 为是否做 peers 规范化。
**输出**：返回 *this，normalize_peers_ 已更新。

### `ReplicaBuilder::WithStartRaft`（第 212 行）

```cpp
auto ReplicaBuilder::WithStartRaft(bool enabled) -> ReplicaBuilder &
```

**作用**：设置 App::Start 是否启动 Raft 选举/心跳循环（false = 被动副本，只收 AppendEntries）。

**输入**：enabled 为 Start 是否启动 Raft 循环。
**输出**：返回 *this，deps_.start_raft 已更新。

### `ReplicaBuilder::WithOwnedRuntime`（第 217 行）

```cpp
auto ReplicaBuilder::WithOwnedRuntime(bool enabled) -> ReplicaBuilder &
```

**作用**：选择 owned runtime 装配路径：Build 创建全部运行时组件并移交 App，不能与显式 With* 依赖混用。

**输入**：enabled 为是否走 owned runtime 装配。
**输出**：返回 *this，owned_runtime_ 已更新。

### `ReplicaBuilder::Fail`（第 222 行）

```cpp
auto ReplicaBuilder::Fail(std::string *error, ReplicaBuildFailure failure, const std::string &message) -> std::unique_ptr<ReplicaApp>
```

**作用**：统一失败出口：记录 failure_ 分类、写 error 并返回空 unique_ptr<ReplicaApp>。

**输入**：failure 为失败分类，message 写入 error（error 可为空）。
**输出**：总是返回 nullptr，并通过 failure_ 与 error 让调用方区分失败类型。

### `ReplicaBuilder::ValidateInputs`（第 231 行）

```cpp
auto ReplicaBuilder::ValidateInputs(const replication::ReplicaConfig &config, std::string *error) -> bool
```

**作用**：B1 校验：先 ValidateConfig，再确认 state_machine/storage_engine/transport 必填、sql 模式需 sql_handler、metrics_port>0 需 http；任一失败经 Fail 记录分类并写 error。

**输入**：config 为已规范化配置，error 可为空。
**输出**：合法返回 true；配置非法或依赖缺失返回 false，写 error 并记录分类。

### `ReplicaBuilder::BuildArchiveComponents`（第 280 行）

```cpp
auto ReplicaBuilder::BuildArchiveComponents(const replication::ReplicaConfig &config, std::unique_ptr<replication::ObjectStore> *object_store, std::unique_ptr<ReplicaArchiveService> *archive_service, std::string *error) -> bool
```

**作用**：按 config.object_store_uri 创建可选 ObjectStore，把 snapshot_dir/archive_dir/时间线路径/archive_prefix 映射成 ReplicaArchiveOptions 后创建只借用 store 的 ReplicaArchiveService；空 URI 直接成功不创建，失败分类 kObjectStore。

**输入**：config 为配置，object_store/archive_service 为必填出参，error 可为空。
**输出**：成功返回 true 并填充两个出参（空 URI 时均为空）；创建失败返回 false 并写 error/分类。

### `ReplicaBuilder::Validate`（第 326 行）

```cpp
auto ReplicaBuilder::Validate(std::string *error) -> bool
```

**作用**：校验入口：配置必须已提供；owned 模式只校验配置与 sql 模式（拒绝其它状态机），注入模式做可选 peers 规范化后交给 ValidateInputs。

**输入**：error 可为空；前置条件为配置已提供。
**输出**：合法返回 true；缺配置、配置非法或 owned 模式状态机不支持返回 false 并写 error。

### `ReplicaBuilder::Build`（第 364 行）

```cpp
auto ReplicaBuilder::Build(std::string *error) -> std::unique_ptr<ReplicaApp>
```

**作用**：一次性构建：拒绝重复 Build/缺配置，B0 规范化+B1 校验后创建 metrics/server，按固定 setter 序列装配（时序先于 lease、恢复在 Start 前、含可选归档与时间线指标），最后移交 App 并 MarkReady。

**输入**：error 可为空；前置条件为 WithConfig 且未成功 Build 过。
**输出**：成功返回可 Start 的 App（kReady）；任何失败返回 nullptr 并写 error/分类。

### `ReplicaBuilder::BuildOwnedRuntime`（第 509 行）

```cpp
auto ReplicaBuilder::BuildOwnedRuntime(replication::ReplicaConfig config, std::string *error) -> std::unique_ptr<ReplicaApp>
```

**作用**：owned 路径构建：校验「仅 sql、不可与显式 With* 依赖混用」后创建 metrics、SQL 状态机、WAL/快照/硬状态、TCP+Faulty transport、server、SQL 服务与 HTTP，执行 RecoverFromWal+LoadHardState，把全部组件所有权移交 App 并安装 /readyz。

**输入**：config 为已规范化配置，error 可为空；要求仅 sql 且未混用显式依赖。
**输出**：成功返回 owned App 并安装 /readyz；校验/建组件/恢复失败返回 nullptr 并写 error。

## `src/bustub_replica/replica_readiness.cpp`

### `CollectReadinessInputs`（第 26 行）

```cpp
auto CollectReadinessInputs(ReplicaApp &app, const SqlCommandStateMachine *sql_state_machine) -> replication::ReadinessInputs
```

**作用**：把 App 实时状态翻译成 ReadinessInputs：进程存活，是否 FENCE（状态机或 probe），Raft 是否已启动（被动模式不要求选举循环），是否有 leader。

**输入**：app 与可为空的 sql_state_machine。
**输出**：返回 ReadinessInputs（process_alive/fenced/raft_started/has_leader），无失败路径。

### `EvaluateReadiness`（第 47 行）

```cpp
auto EvaluateReadiness(ReplicaApp &app, const SqlCommandStateMachine *sql_state_machine) -> replication::Readiness
```

**作用**：用组装好的输入调用 replication::EvaluateReadiness，得到 /readyz 的通用判定结果。

**输入**：app 与可为空的 sql_state_machine。
**输出**：返回 replication::Readiness，携带 /readyz 的 HTTP 状态与 body。

### `InstallReadinessRoute`（第 51 行）

```cpp
void InstallReadinessRoute(replication::HttpServer *http, ReplicaApp *app, const SqlCommandStateMachine *sql_state_machine)
```

**作用**：在 HTTP 服务上注册 /readyz 路由：回调实时 EvaluateReadiness 并返回其 HTTP 状态码与 body；http/app 为空时直接返回。

**输入**：http/app 任一为空则直接返回；sql_state_machine 可为空。
**输出**：在 http 上注册 /readyz 回调，void 返回，不启动服务。

## `src/bustub_replica/sql_command.cpp`

### `PutU32`（第 20 行）

```cpp
void PutU32(std::string *out, std::uint32_t value)
```

**作用**：把 u32 按小端追加到编码串，用于 SQLC 定长头字段。

**输入**：out 为必填编码串，value 为待编码 u32。
**输出**：向 out 追加 4 字节小端（SQLC 定长头字段编码），void 返回且无失败路径。

### `PutU64`（第 26 行）

```cpp
void PutU64(std::string *out, std::uint64_t value)
```

**作用**：把 u64 按小端追加到编码串，用于 request_id 字段。

**输入**：out 为必填编码串，value 为待编码 u64。
**输出**：向 out 追加 8 字节小端（request_id 字段编码），void 返回且无失败路径。

### `GetU32`（第 32 行）

```cpp
auto GetU32(std::string_view data, std::size_t *offset, std::uint32_t *value) -> bool
```

**作用**：从 string_view 的 offset 处读小端 u32 并前移；越界返回 false。

**输入**：data 为 string_view，offset 为读写位置，value 为必填写出位置。
**输出**：成功写 *value 并前移 offset 4 返回 true；SQLC payload 越界返回 false 且不写。

### `GetU64`（第 46 行）

```cpp
auto GetU64(std::string_view data, std::size_t *offset, std::uint64_t *value) -> bool
```

**作用**：从 string_view 的 offset 处读小端 u64 并前移；越界返回 false。

**输入**：data 为 string_view，offset 为读写位置，value 为必填写出位置。
**输出**：成功写 *value 并前移 offset 8 返回 true；SQLC payload 越界返回 false 且不写。

### `SqlCommand::Encode`（第 62 行）

```cpp
auto SqlCommand::Encode() const -> std::string
```

**作用**：把命令编码成 SQLC 日志 payload：magic/version/kind/txn_op/origin/request_id/txn_id/client_id 长度+内容/sql 长度/CRC32(txn_id+\0+sql)/sql；SQL 超 4MB 或 txn_id 超 4096 返回空串表示编码失败。

**输入**：this 上的 sql/txn_id/client_id/kind/txn_op/origin_node/request_id 字段。
**输出**：成功返回非空 SQLC payload；sql>4MB 或 txn_id>4096 返回空串表示编码失败。

### `SqlCommand::Decode`（第 90 行）

```cpp
auto SqlCommand::Decode(std::string_view data) -> std::optional<SqlCommand>
```

**作用**：校验 magic 后解码：v2 旧布局（无 txn_op/txn_id/client_id、CRC 只覆盖 sql）兼容重放；当前版本校验各长度边界、必须恰好读到末尾且 CRC32(txn_id+\0+sql) 匹配，任一不符返回 nullopt（apply 侧据此 FENCE）。

**输入**：data 为一条日志 payload（可为任意长度/内容）。
**输出**：成功返回 SqlCommand；magic/版本/长度边界/CRC 任一不符返回 nullopt。

### `IsReadOnlySql`（第 159 行）

```cpp
auto IsReadOnlySql(std::string_view sql) -> bool
```

**作用**：取首个字母关键字并大写，判断是否 SELECT/SHOW/EXPLAIN/DESCRIBE/DESC/VALUES/WITH（只读语句不进 Raft 日志）。

**输入**：sql 为待判定的 SQL 文本。
**输出**：返回是否只读关键字（bool），空串/非字母开头返回 false。

## `src/bustub_replica/sql_replica_service.cpp`

### `FirstKeyword`（第 18 行）

```cpp
auto FirstKeyword(const std::string &sql) -> std::string
```

**作用**：跳过前导空白后截取连续字母并转大写，返回 SQL 的首个关键字；空串/非字母开头返回空串，用于 BEGIN/COMMIT/ABORT 分流。

**输入**：sql 为待解析文本（可空或非字母开头）。
**输出**：返回大写首关键字；无法提取时返回空串。

### `SqlReplicaService::SqlReplicaService`（第 35 行）

```cpp
SqlReplicaService::SqlReplicaService(SqlStateMachinePort *state_machine, SqlConsensusPort *consensus, SqlReplicaOptions options) : state_machine_(state_machine), consensus_(consensus), options_(options)
```

**作用**：保存状态机端口、共识端口与选项（self_node 用于命令 origin_node）的借用指针/值。

### `SqlReplicaService::RegisterMetrics`（第 39 行）

```cpp
void SqlReplicaService::RegisterMetrics(replication::MetricsRegistry *metrics, int node)
```

**作用**：把 select/write/error/fence/follower_not_ready/leader_read_index/stale_read 计数与请求延迟直方图注册到 registry，标签为 node="N"。

**输入**：metrics 为必填 registry，node 用于 `node="N"` 标签。
**输出**：注册 8 个计数与 1 个延迟直方图，void 返回。

### `SqlReplicaService::Finish`（第 52 行）

```cpp
void SqlReplicaService::Finish(bool ok, bool read_only, const std::chrono::steady_clock::time_point &started)
```

**作用**：统一收尾：按 ok/read_only 递增 select 或 write 计数、失败递增 error，并记录从 started 到现在的请求耗时。

**输入**：ok/read_only 为结果标志，started 为请求起始时刻。
**输出**：递增对应计数与延迟直方图，void 返回。

### `SqlReplicaService::Handle`（第 67 行）

```cpp
auto SqlReplicaService::Handle(const replication::SqlRequest &request) -> replication::SqlReply
```

**作用**：SQL RPC 统一入口：先做 FENCE/事务状态查询，再按 BEGIN/COMMIT/ABORT/事务内 SQL/ReadIndex/只读/非事务写分流；写请求一律 Encode 成 SqlCommand 后 Propose，只有 WAL+多数派+apply 全成功才 success=true（否则不 ACK），Propose 失败置 not_leader，apply 后执行失败会再提一条 kFence 日志。

**输入**：request 含 sql、txn_id、client_id、request_id、read_policy 等字段。
**输出**：返回 SqlReply；失败以 success=false + error/not_leader/not_ready/txn_status 等字段表达而不抛异常。

## `src/bustub_replica/sql_state_machine.cpp`

### `PutU32`（第 31 行）

```cpp
void PutU32(std::vector<char> *out, std::uint32_t value)
```

**作用**：转调 replication::detail::SmPutU32 把 u32 追加到快照缓冲。

**输入**：out 为必填快照缓冲，value 为待写 u32。
**输出**：向 out 追加 4 字节小端（SQP6 快照缓冲），void 返回且无失败路径。

### `PutU64`（第 32 行）

```cpp
void PutU64(std::vector<char> *out, std::uint64_t value)
```

**作用**：转调 replication::detail::SmPutU64 把 u64 追加到快照缓冲。

**输入**：out 为必填快照缓冲，value 为待写 u64。
**输出**：向 out 追加 8 字节小端（SQP5 快照缓冲），void 返回且无失败路径。

### `GetU32`（第 33 行）

```cpp
auto GetU32(const char *data, std::size_t size, std::size_t *offset, std::uint32_t *value) -> bool
```

**作用**：转调 SmGetU32 从缓冲读 u32；越界返回 false。

**输入**：data/size 为缓冲，offset 为读写位置，value 为必填写出位置。
**输出**：成功写 *value 并前移 offset 4 返回 true；快照缓冲越界返回 false 且不写。

### `GetU64`（第 36 行）

```cpp
auto GetU64(const char *data, std::size_t size, std::size_t *offset, std::uint64_t *value) -> bool
```

**作用**：转调 SmGetU64 从缓冲读 u64；越界返回 false。

**输入**：data/size 为缓冲，offset 为读写位置，value 为必填写出位置。
**输出**：成功写 *value 并前移 offset 8 返回 true；快照缓冲越界返回 false 且不写。

### `PutString`（第 40 行）

```cpp
void PutString(std::vector<char> *out, const std::string &text)
```

**作用**：按「u32 长度 + 原始字节」写入字符串（SQP6 里 client_id、txn_id 与结果文本的编码）。

**输入**：out 为必填快照缓冲，text 为待写入字符串。
**输出**：写入 u32 长度与原始字节，void 返回且无失败路径。

### `GetString`（第 45 行）

```cpp
auto GetString(const char *data, std::size_t size, std::size_t *offset, std::string *text) -> bool
```

**作用**：先读 u32 长度、校验不越界后取出字符串并前移 offset；越界返回 false。

**输入**：data/size 为缓冲，offset 为读写位置，text 为必填写出位置。
**输出**：成功写 *text 并前移 offset 返回 true；长度越界返回 false。

### `FencePath`（第 55 行）

```cpp
auto FencePath(const std::string &db_path) -> std::filesystem::path
```

**作用**：返回 FENCE 标记文件路径：db 文件父目录下的 FENCE（与 WAL/快照同级），无父目录时用当前目录。

**输入**：db_path 可为相对文件名（无父目录）。
**输出**：返回 FENCE 文件路径：父目录/FENCE 或 ./FENCE。

### `QuoteSqlString`（第 63 行）

```cpp
auto QuoteSqlString(const std::string &value) -> std::string
```

**作用**：把值包成单引号 SQL 字面量、内部单引号翻倍转义；当前源内无调用点，是遗留的 SQL 字符串转义辅助。

**输入**：value 为任意字符串。
**输出**：返回单引号包裹、内部单引号翻倍后的 SQL 字面量。

### `SqlCommandStateMachine::SqlCommandStateMachine`（第 78 行）

```cpp
SqlCommandStateMachine::SqlCommandStateMachine(std::string db_path, int self_node) : db_path_(std::move(db_path)), self_node_(self_node)
```

**作用**：记录 db_path/self_node 并创建 BusTubStorageEngine；构造时若 FENCE 文件已存在则恢复 fenced_ 与原因，保证 FENCE 跨重启生效。

**输入**：db_path 为数据库文件路径，self_node 为节点 id。
**输出**：构造出已建 storage 的状态机；FENCE 文件存在时 fenced_=true 并恢复原因，失败仅抛异常。

### `SqlCommandStateMachine::ExecuteLocked`（第 94 行）

```cpp
auto SqlCommandStateMachine::ExecuteLocked(const std::string &sql) -> SqlExecutionResult
```

**作用**：storage_ 为空时返回 database is not initialized，否则调 StorageEngine::ExecuteLocal；调用方须持 mutex_。

**输入**：sql 为单条 SQL；调用方须已持 mutex_。
**输出**：成功 {true,output}；storage 空或 SQL 失败返回 {false,原因}。

### `SqlCommandStateMachine::RecordCommandLocked`（第 104 行）

```cpp
void SqlCommandStateMachine::RecordCommandLocked(const SqlCommand &command)
```

**作用**：把命令追加到历史 commands_（上限 1e6，超限只告警）；seen_requests_ 去重只保证不重复追加，不参与执行判定。

**输入**：command 任意；调用方须已持 mutex_。
**输出**：commands_ 可能追加一条（超限只告警），void 返回。

### `SqlCommandStateMachine::FenceLocked`（第 118 行）

```cpp
void SqlCommandStateMachine::FenceLocked(const std::string &reason)
```

**作用**：单向终态：首次置 fenced_/记录原因、写 FENCE 文件并打 error 日志；已 fenced 直接返回，进程内只有 Reset() 能清除。

**输入**：reason 为 FENCE 原因串；调用方须已持 mutex_。
**输出**：void 返回；仅首次调用产生落盘与日志副作用，已 fenced 时是空操作。

### `SqlCommandStateMachine::Fence`（第 133 行）

```cpp
void SqlCommandStateMachine::Fence(const std::string &reason)
```

**作用**：加锁调用 FenceLocked，供外部显式 fence 本状态机。

**输入**：reason 为 FENCE 原因串。
**输出**：加锁执行 FenceLocked，void 返回。

### `SqlCommandStateMachine::Fenced`（第 138 行）

```cpp
auto SqlCommandStateMachine::Fenced() const -> bool
```

**作用**：加锁返回是否已 FENCE。

**输入**：无参数（内部加锁）。
**输出**：返回是否已 FENCE（bool）。

### `SqlCommandStateMachine::FenceReason`（第 143 行）

```cpp
auto SqlCommandStateMachine::FenceReason() const -> std::string
```

**作用**：加锁返回 FENCE 原因串（未 fenced 为空）。

**输入**：无参数（内部加锁）。
**输出**：返回 FENCE 原因串，未 fenced 时为空串。

### `SqlCommandStateMachine::CurrentTxnId`（第 148 行）

```cpp
auto SqlCommandStateMachine::CurrentTxnId() -> std::string
```

**作用**：加锁返回 storage 当前登记的某个 txn_id；无活动事务或未初始化返回空串。

**输入**：无参数（内部加锁）。
**输出**：返回 storage 中某个活动 txn_id；无事务/未初始化返回空串。

### `SqlCommandStateMachine::AbortOpenTxn`（第 153 行）

```cpp
void SqlCommandStateMachine::AbortOpenTxn()
```

**作用**：切主路径：加锁 AbortAllTxnsLocked 回滚所有遗留事务，并打 sql_txn_abort_on_failover 告警日志。

**输入**：无参数（切主时调用，内部加锁）。
**输出**：所有事务被回滚并打 failover 告警日志，void 返回。

### `SqlCommandStateMachine::BeginTxn`（第 160 行）

```cpp
auto SqlCommandStateMachine::BeginTxn(const std::string &txn_id) -> bool
```

**作用**：加锁以 read_ts=0 开始逻辑事务（测试/直连场景用，正常时间戳由 Apply 的 entry.index 给出）。

**输入**：txn_id 为逻辑事务 id。
**输出**：返回是否成功开始事务（read_ts 固定为 0）。

### `SqlCommandStateMachine::HasTxn`（第 165 行）

```cpp
auto SqlCommandStateMachine::HasTxn(const std::string &txn_id) const -> bool
```

**作用**：加锁判断 storage 中该 txn_id 是否存在。

**输入**：txn_id 任意。
**输出**：返回 storage 中该事务是否存在（bool）。

### `SqlCommandStateMachine::ExecuteTxnSql`（第 170 行）

```cpp
auto SqlCommandStateMachine::ExecuteTxnSql(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult
```

**作用**：fenced 时返回 fence 错误，否则加锁在指定事务内执行 SQL。

**输入**：txn_id 须已登记，sql 为事务内 SQL。
**输出**：成功 {true,output}；fenced/事务不存在/执行失败返回 {false,原因}。

### `SqlCommandStateMachine::TxnCompleted`（第 178 行）

```cpp
auto SqlCommandStateMachine::TxnCompleted(const std::string &txn_id) const -> bool
```

**作用**：加锁判断 txn_id 是否已记录终态（提交或回滚）。

**输入**：txn_id 任意。
**输出**：返回该事务是否已有终态（提交或回滚）。

### `SqlCommandStateMachine::AbortTxn`（第 183 行）

```cpp
auto SqlCommandStateMachine::AbortTxn(const std::string &txn_id) -> bool
```

**作用**：加锁回滚事务，返回 AbortTxnLocked 的 ok。

**输入**：txn_id 任意。
**输出**：返回回滚是否成功（bool）。

### `SqlCommandStateMachine::ResultForRequest`（第 188 行）

```cpp
auto SqlCommandStateMachine::ResultForRequest(std::uint64_t request_id, SqlExecutionResult *result) const -> bool
```

**作用**：加锁按 request_id 查已缓存输出；命中时填 ok=true 与 output 返回 true，未命中返回 false。

**输入**：request_id 为请求标识，result 为必填输出结构。
**输出**：命中返回 true 并填 {ok=true,output}；未命中返回 false 且不改 result。

### `SqlCommandStateMachine::ActiveTxnIds`（第 199 行）

```cpp
auto SqlCommandStateMachine::ActiveTxnIds() const -> std::vector<std::string>
```

**作用**：加锁返回 storage 中全部活动事务 id。

**输入**：无参数（内部加锁）。
**输出**：返回活动 txn_id 列表，可能为空。

### `SqlCommandStateMachine::TxnStatus`（第 204 行）

```cpp
auto SqlCommandStateMachine::TxnStatus(const std::string &txn_id) const -> int
```

**作用**：加锁返回事务状态码：0 unknown / 1 active / 2 committed / 3 aborted（completed_txns_ 区分 2 与 3）。

**输入**：txn_id 任意。
**输出**：返回状态码 int：活动=1、已提交=2、已回滚=3，都不匹配时为 0。

### `SqlCommandStateMachine::BeginSession`（第 216 行）

```cpp
auto SqlCommandStateMachine::BeginSession(const std::string &client_id, const std::string &txn_id) -> bool
```

**作用**：加锁登记 client_id→txn_id 会话，BEGIN 先占会话以阻止同一 client 并发开事务。

**输入**：client_id 与 txn_id 均须非空。
**输出**：成功登记返回 true；参数为空或该 client 已绑定其它 txn 返回 false。

### `SqlCommandStateMachine::BeginSessionLocked`（第 221 行）

```cpp
auto SqlCommandStateMachine::BeginSessionLocked(const std::string &client_id, const std::string &txn_id) -> bool
```

**作用**：无锁实现：client_id/txn_id 为空或该 client 已绑定其它 txn 时返回 false，否则覆盖登记。

**输入**：client_id/txn_id 非空；调用方须已持 mutex_。
**输出**：成功登记返回 true；空参或冲突返回 false。

### `SqlCommandStateMachine::SessionTxn`（第 233 行）

```cpp
auto SqlCommandStateMachine::SessionTxn(const std::string &client_id) const -> std::string
```

**作用**：加锁返回 client_id 当前绑定的事务 id（未绑定为空串）。

**输入**：client_id 任意（内部加锁）。
**输出**：返回绑定的事务 id，未绑定返回空串。

### `SqlCommandStateMachine::EndSessionForTxn`（第 239 行）

```cpp
auto SqlCommandStateMachine::EndSessionForTxn(const std::string &txn_id) -> void
```

**作用**：加锁清除所有绑定到该 txn_id 的会话。

**输入**：txn_id 为要清理的事务 id。
**输出**：删除所有绑定该事务的会话，void 返回。

### `SqlCommandStateMachine::EndSessionForTxnLocked`（第 244 行）

```cpp
void SqlCommandStateMachine::EndSessionForTxnLocked(const std::string &txn_id)
```

**作用**：无锁实现：遍历 sessions_ 删除 value==txn_id 的项。

**输入**：txn_id 任意；调用方须已持 mutex_。
**输出**：就地删除匹配会话，void 返回。

### `SqlCommandStateMachine::BeginTxnLocked`（第 254 行）

```cpp
auto SqlCommandStateMachine::BeginTxnLocked(const std::string &txn_id, timestamp_t read_ts) -> bool
```

**作用**：无锁转调 storage->BeginTxn(txn_id, read_ts)；storage 为空返回 false。

**输入**：txn_id 与 read_ts；调用方须已持 mutex_。
**输出**：返回底层 BeginTxn 的结果；storage 未初始化时为 false。

### `SqlCommandStateMachine::ExecuteTxnSqlLocked`（第 258 行）

```cpp
auto SqlCommandStateMachine::ExecuteTxnSqlLocked(const std::string &txn_id, const std::string &sql) -> SqlExecutionResult
```

**作用**：无锁转调 storage->ExecuteInTxn；storage 为空返回 database is not initialized。

**输入**：txn_id 须已登记，sql 为 SQL；调用方须已持 mutex_。
**输出**：成功 {true,output}；storage 空/事务不存在/执行失败返回 {false,原因}。

### `SqlCommandStateMachine::CommitTxnLocked`（第 269 行）

```cpp
auto SqlCommandStateMachine::CommitTxnLocked(const std::string &txn_id, timestamp_t commit_ts) -> SqlExecutionResult
```

**作用**：幂等提交：completed_txns_ 已记录时直接返回首次结果（避免二次提交触发 FENCE），否则 CommitTxn 并缓存终态。

**输入**：txn_id 与 commit_ts；调用方须已持 mutex_。
**输出**：成功 {true,committed}；已回滚 {false,transaction aborted}；storage 空或 CommitTxn 失败 {false,原因}。

### `SqlCommandStateMachine::AbortTxnLocked`（第 282 行）

```cpp
auto SqlCommandStateMachine::AbortTxnLocked(const std::string &txn_id) -> SqlExecutionResult
```

**作用**：幂等回滚：completed_txns_ 已记录时返回首次结果（已提交则报错），否则 AbortTxn 并记录 false。

**输入**：txn_id 任意；调用方须已持 mutex_。
**输出**：成功 {true,aborted}；已提交 {false,transaction already committed}；AbortTxn 失败 {false,原因}。

### `SqlCommandStateMachine::AbortAllTxnsLocked`（第 296 行）

```cpp
void SqlCommandStateMachine::AbortAllTxnsLocked()
```

**作用**：无锁转调 storage->AbortAllTxns（storage 为空时 no-op）。

**输入**：调用方须已持 mutex_。
**输出**：storage 中所有事务被回滚，void 返回；storage 为空时 no-op。

### `SqlCommandStateMachine::Query`（第 302 行）

```cpp
auto SqlCommandStateMachine::Query(const std::string &key, std::string *value) -> bool
```

**作用**：StateMachine 通用 Query 的空实现：忽略 key、清空 value，仅返回 !fenced_ 表示节点可读。

**输入**：key 被忽略，value 可为空指针。
**输出**：返回 !fenced_（bool）；value 非空时被清空。

### `SqlCommandStateMachine::ExecuteLocalSql`（第 310 行）

```cpp
auto SqlCommandStateMachine::ExecuteLocalSql(const std::string &sql) -> SqlExecutionResult
```

**作用**：只读执行入口：加锁、fenced 时返回错误，否则 ExecuteLocked 直接本地执行（不进 Raft）。

**输入**：sql 为只读 SQL。
**输出**：成功 {true,output}；fenced 或执行失败返回 {false,原因}。

### `SqlCommandStateMachine::ExecuteLeaderSql`（第 318 行）

```cpp
auto SqlCommandStateMachine::ExecuteLeaderSql(const SqlCommand &command) -> SqlExecutionResult
```

**作用**：leader 侧执行：加锁、fenced 检查、记录命令；命中 per-client 去重窗口（watermark/recent）时返回缓存输出（Propose 成功后通常走这里）；窗口外已收口请求只回成功空输出，否则按 BEGIN/COMMIT/ABORT/事务 SQL/普通 SQL 执行，失败会 FenceLocked 并返回错误。

**输入**：command 为已提交（或测试直调）的 SqlCommand。
**输出**：成功 {true,output}（幂等命中返回缓存输出）；fenced/执行失败 {false,原因}，失败会 FENCE。

### `SqlCommandStateMachine::Apply`（第 357 行）

```cpp
void SqlCommandStateMachine::Apply(const replication::WalEntry &entry)
```

**作用**：apply 单条日志：空 payload 跳过，decode 失败或 kFence 命令置 FENCE；否则加锁、记录命令、按 per-client 去重窗口幂等跳过（watermark 命中=已执行但输出可能已 GC；recent 命中=回缓存），再按 BEGIN/COMMIT/ABORT/事务 SQL/普通 SQL 执行——BEGIN/COMMIT 用 entry.index 作 read_ts/commit_ts；执行失败不回滚已提交日志而是 FENCE，成功则登记到 per-client 窗口（max_seq/watermark/recent）。

**输入**：entry 为 Raft 日志项，payload 可为空（leader no-op）。
**输出**：void 返回；空 payload 跳过，decode 失败/kFence 置 FENCE，执行失败 FENCE 且不写幂等集合，成功登记幂等标记与结果缓存。

### `SqlCommandStateMachine::Serialize`（第 411 行）

```cpp
auto SqlCommandStateMachine::Serialize(std::vector<char> *state) -> bool
```

**作用**：生成 SQP6 内存快照：fenced 或有活动事务时拒绝；写 magic/版本/per-client(max_seq、watermark、recent)+completed_txns_/整库 DAT1 字节。

**输入**：state 为必填且会被重写的输出缓冲。
**输出**：成功写 SQP6 字节返回 true；fenced、有活动事务或整库导出失败返回 false。

### `SqlCommandStateMachine::Restore`（第 440 行）

```cpp
auto SqlCommandStateMachine::Restore(const char *data, std::size_t size) -> bool
```

**作用**：兼容恢复：按 magic 分派 SQP6（当前，per-client 去重窗口+DAT1）、SQP3（catalog+index DDL+db）、SQP4（catalog+db）、SQP5（DAT1）与旧 SQLS v2（逐条重放 SQL）；恢复前 AbortAllTxns，失败 FENCE，成功后重建去重窗口/终态表。

**输入**：data/size 为任意版本快照字节。
**输出**：成功返回 true 并替换内存与库；magic 不符或解析/恢复失败返回 false（部分路径会 FENCE）。

### `SqlCommandStateMachine::SerializeToFile`（第 705 行）

```cpp
auto SqlCommandStateMachine::SerializeToFile(const std::string &path) -> bool
```

**作用**：把 SQP6 快照流式写文件：先把整库导出到临时 .database.tmp，再写 metadata 头并拼接 db 字节，成功后删除临时文件。

**输入**：path 为目标文件路径。
**输出**：成功返回 true；fenced、有活动事务或 IO 失败返回 false 并清理临时文件。

### `SqlCommandStateMachine::RestoreFromFile`（第 774 行）

```cpp
auto SqlCommandStateMachine::RestoreFromFile(const std::string &path) -> bool
```

**作用**：从 SQP6 文件流式恢复：读 metadata 头，把 db 段落到临时文件后 RestoreDatabaseFromFile；非 SQP6 文件（如 SQP5）回退为读全量走 Restore(vector)。

**输入**：path 为快照文件路径。
**输出**：成功返回 true；非 SQP5 回退 Restore(vector)；读取/恢复失败返回 false。

### `SqlCommandStateMachine::Reset`（第 907 行）

```cpp
void SqlCommandStateMachine::Reset()
```

**作用**：清除 FENCE 文件与内存态（事务/会话/命令/去重/终态表）并把 storage 重置为空库，仅测试/旧 v1 快照重放使用。

**输入**：无参数（测试/旧 v1 快照重放用）。
**输出**：删除 FENCE 文件并清空内存态与库，void 返回。

## `src/include/bustub_replica/archive_coordinator.h`

### `Enabled`（第 174 行）

```cpp
auto Enabled() const -> bool
```

**作用**：返回构造时判定的启用标志：归档服务非空且其持有 ObjectStore（与本地 snapshot/WAL 目录是否配置无关）。

**输入**：无参数，读取构造时缓存的 enabled_。
**输出**：返回是否可用（bool）。

### `Options`（第 211 行）

```cpp
auto Options() const -> const ArchiveCoordinatorOptions &
```

**作用**：返回构造时保存的调度选项只读引用（构造已做过下界夹紧）。

**输入**：无参数。
**输出**：返回构造时保存、已夹紧的选项 const 引用。

## `src/include/bustub_replica/bus_tub_storage_engine.h`

### `DbPath`（第 44 行）

```cpp
auto DbPath() const -> const std::string & override
```

**作用**：返回构造时记录的 BusTub 数据库文件路径。

**输入**：无参数。
**输出**：返回构造时记录的 db_path_ const 引用。

## `src/include/bustub_replica/replica_app.h`

### `IsTerminalReplicaAppState`（第 86 行）

```cpp
constexpr auto IsTerminalReplicaAppState(ReplicaAppState state) -> bool
```

**作用**：constexpr 判定 kStopped/kFailed 两个终态（终态不可再 Start）。

**输入**：state 为任意枚举值。
**输出**：返回是否 kStopped/kFailed（bool），constexpr 无失败路径。

### `ServerSqlConsensus`（第 155 行）

```cpp
explicit ServerSqlConsensus(replication::ReplicaServer *server) : server_(server)
```

**作用**：保存要转发的 ReplicaServer 借用指针；构造不做空检查，生命周期必须短于 server。

### `State`（第 260 行）

```cpp
auto State() const -> ReplicaAppState
```

**作用**：以 acquire 语义原子读取 App 生命周期状态。

**输入**：无参数。
**输出**：返回当前状态枚举（acquire 语义）。

### `StateName`（第 261 行）

```cpp
auto StateName() const -> const char *
```

**作用**：把当前状态转成状态名字符串（日志/测试断言用）。

**输入**：无参数。
**输出**：返回状态名常量指针，未知值返回 UNKNOWN。

### `Running`（第 262 行）

```cpp
auto Running() const -> bool
```

**作用**：判断状态是否恰为 kRunning（serve 循环与 Run 的前置条件）。

**输入**：无参数。
**输出**：返回是否恰为 kRunning（bool）。

### `IsTerminal`（第 263 行）

```cpp
auto IsTerminal() const -> bool
```

**作用**：判断当前状态是否为不可再 Start 的终态。

**输入**：无参数。
**输出**：返回当前状态是否为终态（bool）。

### `Config`（第 266 行）

```cpp
auto Config() const -> const replication::ReplicaConfig &
```

**作用**：返回规范化后配置的只读视图（peers 已按 B0 规则补 port）。

**输入**：无参数。
**输出**：返回规范化配置的 const 引用。

### `WalTimelinePath`（第 275 行）

```cpp
auto WalTimelinePath() const -> const std::string &
```

**作用**：返回构造时解析的 WAL 时间线 sidecar 路径；空串表示未启用。

**输入**：无参数。
**输出**：返回时间线路径 const 引用，空串表示未启用。

### `WalTimelineEnabled`（第 276 行）

```cpp
auto WalTimelineEnabled() const -> bool
```

**作用**：路径非空即认为时间线已启用（只反映配置视图，不检查文件是否真的打开）。

**输入**：无参数。
**输出**：返回路径是否非空（bool）。

### `Deps`（第 279 行）

```cpp
auto Deps() const -> const ReplicaAppDependencies &
```

**作用**：返回装配依赖的借用视图（App 自有 registry 时 metrics 也经这里暴露）。

**输入**：无参数。
**输出**：返回 deps_ 的 const 引用。

### `OwnedRuntime`（第 282 行）

```cpp
auto OwnedRuntime() const -> const ReplicaOwnedRuntime &
```

**作用**：返回 App 拥有的运行时组件集合；非 owned 路径下各 unique_ptr 为空。

**输入**：无参数。
**输出**：返回 owned_runtime_ 的 const 引用（非 owned 路径下成员为空）。

### `Metrics`（第 291 行）

```cpp
auto Metrics() -> replication::MetricsRegistry *
```

**作用**：返回指标 registry 指针（外部提供或 App 自建，恒非空）；Stop 之后不应再 Render。

**输入**：无参数，前置条件为 App 已构造。
**输出**：返回 registry 指针（恒非空）。

### `Metrics`（第 292 行）

```cpp
auto Metrics() const -> const replication::MetricsRegistry *
```

**作用**：const 版本：返回只读的指标 registry 指针。

**输入**：无参数，前置条件为 App 已构造。
**输出**：返回只读 registry 指针（恒非空）。

### `Http`（第 295 行）

```cpp
auto Http() -> replication::HttpServer *
```

**作用**：返回可选 HTTP 服务指针，未配置时为 nullptr。

**输入**：无参数。
**输出**：返回 HttpServer 指针，未配置时为 nullptr。

### `Http`（第 296 行）

```cpp
auto Http() const -> const replication::HttpServer *
```

**作用**：const 版本：返回只读的 HTTP 服务指针。

**输入**：无参数。
**输出**：返回只读 HttpServer 指针，未配置时为 nullptr。

### `HasServer`（第 299 行）

```cpp
auto HasServer() const -> bool
```

**作用**：判断 server_ 是否仍存在：Stop() 之后 server 已被 reset，Server() 只能在此为真时调用。

**输入**：无参数。
**输出**：返回 server_ 是否存在（bool）。

### `Server`（第 302 行）

```cpp
auto Server() -> replication::ReplicaServer &
```

**作用**：返回 ReplicaServer 引用（Build 成功后到 Stop 前恒非空）。

**输入**：无参数；调用方须先确认 HasServer() 为真。
**输出**：返回 ReplicaServer 引用，server_ 为空时未定义。

### `Server`（第 303 行）

```cpp
auto Server() const -> const replication::ReplicaServer &
```

**作用**：const 版本：返回只读的 ReplicaServer 引用。

**输入**：无参数；调用方须先确认 HasServer() 为真。
**输出**：返回只读 ReplicaServer 引用，server_ 为空时未定义。

### `HasArchives`（第 307 行）

```cpp
auto HasArchives() const -> bool
```

**作用**：是否有归档服务：Build 时 object_store_uri 非空且 ObjectStore 创建成功。

**输入**：无参数。
**输出**：返回是否存在归档服务（bool）。

### `Archives`（第 315 行）

```cpp
auto Archives() const -> const ReplicaArchiveService *
```

**作用**：返回归档服务只读视图；未配置对象存储时为 nullptr，手动归档统一走 ArchiveNow()。

**输入**：无参数。
**输出**：返回归档服务 const 指针，未配置时为 nullptr。

### `HasCoordinator`（第 329 行）

```cpp
auto HasCoordinator() const -> bool
```

**作用**：是否存在后台归档调度器（未配置对象存储时为 false）。

**输入**：无参数。
**输出**：返回是否存在后台调度器（bool）。

### `Coordinator`（第 337 行）

```cpp
auto Coordinator() -> ArchiveCoordinator *
```

**作用**：返回归档调度器指针；未启用时为 nullptr，生命周期由 App 的 Start/Stop 托管。

**输入**：无参数。
**输出**：返回调度器指针，未启用时为 nullptr。

### `Coordinator`（第 338 行）

```cpp
auto Coordinator() const -> const ArchiveCoordinator *
```

**作用**：const 版本：返回只读的归档调度器指针。

**输入**：无参数。
**输出**：返回只读调度器指针，未启用时为 nullptr。

## `src/include/bustub_replica/replica_archive_service.h`

### `Options`（第 75 行）

```cpp
auto Options() const -> const ReplicaArchiveOptions &
```

**作用**：返回构造时保存的归档选项只读引用。

**输入**：无参数。
**输出**：返回归档选项 const 引用。

### `Enabled`（第 79 行）

```cpp
auto Enabled() const -> bool
```

**作用**：是否持有 ObjectStore（与是否配置本地归档目录无关）。

**输入**：无参数。
**输出**：返回是否持有 ObjectStore（bool）。

### `Snapshots`（第 87 行）

```cpp
auto Snapshots() -> replication::SnapshotArchiver *
```

**作用**：返回内嵌的快照归档器视图（恒非空，只读/排障用）。

**输入**：无参数。
**输出**：返回快照归档器指针（恒非空）。

### `Snapshots`（第 88 行）

```cpp
auto Snapshots() const -> const replication::SnapshotArchiver *
```

**作用**：const 版本：返回只读的 SnapshotArchiver 指针。

**输入**：无参数。
**输出**：返回只读快照归档器指针（恒非空）。

## `src/include/bustub_replica/replica_builder.h`

### `HasOwnedRuntime`（第 167 行）

```cpp
auto HasOwnedRuntime() const -> bool
```

**作用**：判断是否选择了 owned runtime 装配路径。

**输入**：无参数。
**输出**：返回是否选择 owned runtime（bool）。

### `Config`（第 171 行）

```cpp
auto Config() const -> const replication::ReplicaConfig &
```

**作用**：返回只读配置视图（未做 B0 规范化）。

**输入**：无参数。
**输出**：返回配置 const 引用（未做 B0 规范化）。

### `HasConfig`（第 173 行）

```cpp
auto HasConfig() const -> bool
```

**作用**：判断是否通过 WithConfig/Config() 提供过配置。

**输入**：无参数。
**输出**：返回是否已提供配置（bool）。

### `HasBuilt`（第 174 行）

```cpp
auto HasBuilt() const -> bool
```

**作用**：判断 Build 是否已成功（builder 一次性，成功后不可再 Build）。

**输入**：无参数。
**输出**：返回是否已成功 Build（bool）。

### `LastFailure`（第 175 行）

```cpp
auto LastFailure() const -> ReplicaBuildFailure
```

**作用**：返回最近一次失败分类；成功时为 kNone。

**输入**：无参数。
**输出**：返回最近失败分类枚举（成功为 kNone）。

## `src/include/bustub_replica/sql_replica_service.h`

### `Metrics`（第 61 行）

```cpp
auto Metrics() -> SqlReplicaMetrics &
```

**作用**：返回服务内部 SQL 指标结构（计数器/直方图）的可变引用。

**输入**：无参数。
**输出**：返回内部 SqlReplicaMetrics 引用。

## `src/include/bustub_replica/sql_state_machine.h`

### `DbPath`（第 58 行）

```cpp
auto DbPath() const -> const std::string &
```

**作用**：返回构造时记录的 BusTub 数据库文件路径。

**输入**：无参数。
**输出**：返回 db_path_ const 引用。

### `SnapshotFormatVersion`（第 94 行）

```cpp
auto SnapshotFormatVersion() const -> std::uint32_t
```

**作用**：返回本状态机当前快照格式版本号 6（SQP6）。

**输入**：无参数。
**输出**：返回固定版本号 6（uint32）。
