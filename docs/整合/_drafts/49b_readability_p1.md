# 49b · 可读性拆分 P1：`tcp_transport.cpp`（2777）/ `raft_node.cpp`（2167）→ 可读模块

> **性质**：方案文档。**本文件不改产品代码、不改测试、不改门禁脚本**；只定义"拆哪些、搬到哪、按什么顺序、怎么证明没改行为、怎么回滚、多少成本"。
> **证据基线**：2026-12-01 工作区实测（两个文件 2777 / 2167 行；函数级 outline 由只读脚本抽取，见附录 C）；历史验证数字取 [`artifacts/p0_final/SUMMARY.md`](../../../artifacts/p0_final/SUMMARY.md)（P0：Linux 19 阶段 / 64 target / 567 例）、[`artifacts/p1_4/REPORT.md`](../../../artifacts/p1_4/REPORT.md)（P1-4：quick 59 s）与 [`scripts/linux/ci.sh`](../../../scripts/linux/ci.sh)（当前 65 target，见 §4.4）。
> **目标读者**：作者本人（照做）+ 下一轮接手者（P2 / 49c）。验收标准是"**行为/接口/61 API/wire/disk 全不变**，同时主读文件从 2777 行降到 ≤740 行"。
> **路径约定**：仓库路径一律用代码格式（`src/...`、`artifacts/...`）；相对链接以 `docs/整合/_drafts/` 为基准，`scripts/lint_docs.py` 已按此校验。
> **时效**：文中行号以 **2026-12-01 工作区基线**为准（=48b 代码地图同一基线）；代码改动后以符号名为准，行号只作定位参考。

**一句话结论**：这两个文件不是"某几个函数写得差"，而是**一个翻译单元混装了 4–5 个职责**（tcp：平台 socket / wire 编解码 / ReplicaServer 服务端 / TcpTransport 客户端；raft：状态观测 / 持久化恢复 / 选举 / 复制 / apply / 快照 / 读）。P1 只做**纯移动式 TU 拆分**：tcp 拆成 6 个 `.cpp`（+平台 2 选 1）+ 3 个内部头，raft 拆成 7 个 `.cpp` + 1 个内部头；**公有头文件一个字不改**（61 API 门禁因此自动通过），wire 字节/disk 字节零改动由"函数体逐字等价 + 既有门禁"双重证明。代价约 **28–34 人时**，最大风险不是逻辑而是三件工程细节：`thread_local tls_server_thread` 跨 TU、匿名命名空间符号导出、format ratchet 被迫还债（§5）。

---

## 0. TL;DR（30 秒版）

### 0.1 结论 5 条

1. **只拆 `.cpp`，不拆类定义**。`tcp_transport.h` / `raft_node.h` 保持逐字不动：61 API 门禁（`verify_phase6.sh` A2/A3、`verify_dir1.sh` S3）按这两个头文件的**文本切片**做逐字比较，动头 = 直接红；而 48 个文件 include `tcp_transport.h`、11 个 include `raft_node.h`，动头没有可读性收益、只有风险。
2. **共享符号走 4 个内部头**（`socket_internal.h` / `wire_codec_internal.h` / `replica_server_internal.h` / `raft_node_internal.h`，全部放 `src/replication/`，不进 `src/include/`），并把它们放进 `bustub::replication::tcp_internal` / `raft_internal` 子命名空间，避免与 `http_server.cpp` 等文件里同名的文件级 `SendAll/CloseSocket/WaitReadable` 混淆。
3. **迁移顺序按"风险从低到高"**：平台 socket → wire 编解码（纯函数）→ ReplicaServer 服务端 → raft 持久化/恢复（启动期单线程）→ 选举（时序敏感）→ 复制/Propose（写路径）→ 快照（多锁交互）。**预格式化（S0b）先还 format 债、再开始纯移动**；唯一需要重指的活门禁（wire 路径）在 S2 一次改完。**每一步都要求 Windows 代表 target + WSL 代表 target 编译通过、等价脚本 PASS**。
4. **不变量靠"逐函数体等价"证明**，不靠"看起来一样"：每步把基线/当前树的每个函数定义抽出来归一化对比（去空白、去注释、锁 token 计数、调用点计数），只允许白名单里的 6 类预期差异（§4.8）。
5. **唯一必须重指的门禁是 `scripts/linux/verify_dir1.sh` 的 S5（wire 常量）**：它硬编码 `src/replication/tcp_transport.cpp` 里 `kMagic` / `frame.PutU32(kMagic);` 等文本；wire 编解码搬进 `wire_codec.cpp` 后必须把该变量指向新文件（帧格式本身不变，S5g 的"全 `src/replication/*.cpp` 只允许 1 处写入"仍然成立）。

### 0.2 硬不变量（P1 一律不碰）

| 不变量 | 判据（现行活门禁） | P1 的处理 |
|---|---|---|
| 61 个兼容 API / 65 条公有声明 | `verify_phase6.sh` A2/A3；`verify_dir1.sh` S3；基线 [`artifacts/ci/t16_s6/public_api_61.txt`](../../../artifacts/ci/t16_s6/public_api_61.txt) | **`tcp_transport.h` 零 diff** → 自动通过 |
| wire 帧格式（magic=`0x314C5242`、帧版本=3、字段顺序、MsgType 编号） | `verify_dir1.sh` S5 + [`artifacts/ci/p5_s1_baseline/wire_constants.txt`](../../../artifacts/ci/p5_s1_baseline/wire_constants.txt)；历史脚本 `verify_phase5.py` B1–B4（已脱节，见 §4.1） | 编解码函数**函数体逐字搬**；只重指 S5 的路径 |
| disk 25 个落盘文件字节 | `verify_phase6.sh` C1（25 文件 sha256）；`verify_dir1.sh` S4 | **这些文件 P1 一个都不碰**，天然不变 |
| 行为语义（锁序 / FENCE / 崩溃点） | [`15_Raft锁序与线程契约.md`](../15_Raft锁序与线程契约.md) + TSan；[`34_崩溃矩阵与恢复语义.md`](../34_崩溃矩阵与恢复语义.md) 28 点 | 只移动定义、不改任何 `latch_`/`apply_latch_`/`log_append_latch_` 相关语句（§5.2） |
| 测试面 | `ci.sh` TARGETS（**65 个，逐字保留**） | 不新增/不删除/不改任何测试 target |
| 构建冻结面 | 根 `CMakeLists.txt`、`test/CMakeLists.txt`、`tools/CMakeLists.txt`、`main.cpp` | **只改 `src/replication/CMakeLists.txt`** |
| `RaftDeps` / `friend ProbeReplicaServer` / 测试钩子结构 | doc33 硬边界 | **原位置不动**，全部留给 P2（49c） |

### 0.3 数字口径（先对齐，别混用）

| 数字 | 含义 | 证据 |
|---|---|---|
| **2777 / 2167** | 本次两个待拆文件当前行数 | 工作区 `wc -l` |
| **4944** | 两文件合计 = 复制层 31 个 `.cpp`（18513 行）的 **26.7%** | 同上 |
| **64 target** | **P0 收口口径**（2026-11-30）：Linux 19 阶段 / 567 用例 / Windows 64/64 构建 0 error、514 例（454 PASS + 60 SKIP） | [`artifacts/p0_final/targets64.txt`](../../../artifacts/p0_final/targets64.txt)、[`SUMMARY.md`](../../../artifacts/p0_final/SUMMARY.md) |
| **65 target** | **当前 `ci.sh` TARGETS**（P1-4 加了 `archive_metrics_test`）；P1-4 只跑过 quick（59 s，rc=0），**Windows 65 全量尚未验证**（[`43_简历网页联动的面试风险与修改方案.md`](../43_简历网页联动的面试风险与修改方案.md) 明确"不要写 65 target 全绿"） | [`scripts/linux/ci.sh`](../../../scripts/linux/ci.sh) 第 50 行；[`artifacts/p1_4/REPORT.md`](../../../artifacts/p1_4/REPORT.md) |
| **28 崩溃点** | `crash_points_test.cpp` 的 `kPointStatus` 28 行（P/F/S/I/A = 6/6/5/7/4，3 个等价点） | `ci.sh` 崩溃矩阵门禁；[`34`](../34_崩溃矩阵与恢复语义.md) |
| **84.9%（8534/10050）** | P0 时 `src/replication` 行覆盖，门禁线 **83.7%** | [`artifacts/p0_final/SUMMARY.md`](../../../artifacts/p0_final/SUMMARY.md) §1 |
| **59 s** | `bash scripts/linux/ci.sh --quick`（构建已热） | [`artifacts/p1_4/ci_quick.rc.txt`](../../../artifacts/p1_4/ci_quick.rc.txt) |

> P1 的验收**不新增数字口径**：仍是 65 target / 28 崩溃点 / 61 API / disk 25 / wire 常量。**没实测完的数字不写"全绿"**。

### 0.4 收益（为什么值得做）

- **按职责导航**：读者要读 wire 就打开 `wire_codec.cpp`（1 个文件、43 个编解码定义 = 42 个 `Encode*`/`Decode*` + `FillAppendEntries`），不用在 2777 行里翻；要读客户端 RPC 就打开 `tcp_transport.cpp`；要读 follower 入站分发就打开 `replica_server_serve.cpp`。
- **改一处只影响一层**：以前改 SQL 编解码会触发整个 2777 行文件重编译；拆分后 wire 改动只重编 `wire_codec.cpp`（增量编译收益，非行为收益）。
- **风险可见**：`ReplicaServer::ServeConnection` 的 266 行 switch 与 `RaftNode::RecoverFromWal` 的 216 行恢复序列各自独立成文件后，review 时"这一坨在干什么"一目了然；函数内部再拆留给 P2（本 P1 不动函数体）。
- **与既有路线一致**：doc12 的 RaftNode 拆分（S1–S6）解决的是"状态/锁归谁"；本 P1 解决"**同一份责任散在一个巨大 TU 里**"。两者不冲突，顺序是"先拆类、再拆文件"。

### 0.5 成本与最大风险（一句话）

约 **28–34 人时**（AI 辅助实际 2 个工作日）；最大风险按概率排序：① **format ratchet 被迫还债**（两个 `.cpp` 是 `debt` 条目，内容一改就必须 clang-format 干净 → 已用 **S0b 预格式化**把它变成"先还债、再纯移动"，格式 diff 与移动 diff 分离，且每步 CI format 阶段保持绿）；② `tls_server_thread` 跨 TU 若处理错，生命周期自调用检测失效（有现成测试兜底）；③ wire 编解码函数体的"逐字搬"被顺手改（等价脚本兜底）。**没有**数据格式、锁序、API 变更风险——因为 P1 不改它们。

---

## 1. 现状：两个文件为什么难读

### 1.1 `src/replication/tcp_transport.cpp`（2777 行）现状结构

| # | 行范围 | 行数 | 内容 | 问题 |
|---|---|---:|---|---|
| A | 1–56 | 56 | 文件头 + ≈25 个 include（12 个标准库 + 13 个项目头；平台头在 `#ifdef _WIN32` 分支） | 平台头只服务 215 行 socket 代码，却让后面 2500 行都"看起来依赖 winsock" |
| B | 57–127 | 71 | 匿名命名空间：`Socket` 别名、`CloseSocket/RecvAll/SendAll/EnsureWinsock` 的 Win/POSIX 两套实现 | 平台分支与业务代码同文件 |
| C | 128–271 | 144 | socket helpers：超时常量、`SetSocketTimeouts/SetNoDelay/ConnectSocket/ShutdownSocket/WaitReadable`（函数内 `#ifdef`） | 同上 |
| D | 272–851 | 580 | **wire 编解码（Raft/控制面）**：`kMagic`/`kProtocolVersion`/帧头常量、`MsgType` 24 种、`ByteWriter/ByteReader`、`WriteFrame/ReadFrame`、`FillAppendEntries`、`ConstantTimeEquals` + 24 个 Encode/Decode | 纯函数被埋在业务文件里，无法单测独立编译 |
| E | 852–1183 | 332 | **SQL RPC 协议版本协商 + SQL/Propose/Stats/Vote 编解码** + `thread_local tls_server_thread` 定义（1176–1181） | 命名空间级 `thread_local` 是隐藏的跨文件状态（见 §5.3） |
| F | 1184–1212 | 29 | `SocketHandle`（RAII socket 包装） | 公共类型却定义在 2777 行文件里 |
| G | 1213–1807 | 595 | **`ReplicaServer` 装配/生命周期/Facade 转发/指标注册/Stats**（含 ctor 67 行、`SetMetrics` 89 行、`Shutdown` 23 行） | 约 24 个一行转发方法 + 若干 setter 把真正逻辑稀释掉 |
| H | 1808–2119 | 312 | **`ReplicaServer` 服务线程与入站 RPC**：`ServeLoop` 45 行、`ServeConnection` **266 行**、`Apply` 3 行 | 一个 266 行 switch 混在同一个文件，review 时无法折叠 |
| I | 2120–2777 | 658 | **`TcpTransport` 客户端**：连接管理、故障注入、RPC 统计、10+ 个 RPC 方法（`SqlQuery` 57、`EnsureSqlProtocolVersion` 64、`Connect` 44） | 与服务端/编解码同文件 |

**定量证据**

- 匿名命名空间 **57–1183 = 1127 行 = 40.6%**，把平台、wire、thread_local 三类互不相干的东西包在一起。
- 文件内最长 10 个函数：`ServeConnection` 266、`SetMetrics` 89、`EnsureSqlProtocolVersion` 64、`ConnectSocket` 61、`SqlQuery` 57、`Stop` 54、`Start` 53、`DecodeSqlRequest` 51、`DecodeSqlReply` 51、`ServeLoop` 45。
- 编解码定义 **43 个**（42 个 `Encode*`/`Decode*` + `FillAppendEntries`）——**全部是纯函数**，但没有任何一个能脱离 2777 行文件单独被读者定位。（历史口径注意：`verify_phase5.py` B3 的 39 = C6 协议协商之前的 38+1；C6 增加了 `kProtocolHello`/`kProtocolReply` 两对共 4 个，所以当前是 43，历史脚本已脱节，见 §4.1 H1。）

### 1.2 tcp 侧职责分组（按行范围）

| 职责组 | 行范围 | 函数数（含重载/平台分支） | 代表函数 | 迁往（§2.2） |
|---|---|---:|---|---|
| 平台 socket 原语 + helpers | 57–271 | 13 | `CloseSocket`/`RecvAll`/`SendAll`/`EnsureWinsock`/`ConnectSocket`/`WaitReadable` | `socket_posix.cpp` / `socket_win32.cpp` |
| wire codec（Raft/控制面） | 272–851 | 28 | `WriteFrame`/`ReadFrame`/`ConstantTimeEquals`/`FillAppendEntries` + 24 个 Encode/Decode | `wire_codec.cpp` |
| wire codec（SQL/协商） | 852–1170 | 18 | `EncodeProtocolHello`…`DecodeRequestVoteReply`（18 个，含 SQL 请求/应答与 C6 协商） | `wire_codec.cpp` |
| `thread_local` 线程归属 | 1176–1181 | 1（变量） | `tls_server_thread` | `replica_server_internal.h`（inline） |
| `SocketHandle` | 1184–1212 | 5 | ctor/dtor/move/`Release`/`Reset` | `tcp_transport.cpp`（留原地） |
| `ReplicaServer` 装配/生命周期/Facade | 1213–1807 | 50（含 ctor/dtor） | `Start`/`Stop`/`Shutdown`/`SetMetrics`/`Stats` + 24 个一行转发 | `replica_server.cpp` |
| `ReplicaServer` 服务线程/入站 RPC | 1808–2119 | 3 | `ServeLoop`/`ServeConnection`/`Apply` | `replica_server_serve.cpp` |
| `TcpTransport` 客户端 | 2120–2777 | 27（含 ctor/5 个指标访问器） | `Connect`/`SendAppendEntries`/`Propose`/`Query`/`SqlQuery`/`QueryStats` | `tcp_transport.cpp`（留） |

> 逐函数行号清单见 **附录 A.1**（144 个定义，含平台重名）。

**metrics / 观测职责分布（拆分只移动"加一"调用点，不改对象与注册路径）**

| 指标/观测 | 对象位置 | 注册点 | 加一/观测点（P1 后会分散到） | P1 关注 |
|---|---|---|---|---|
| `requests_total`/`rejected_total`/`snapshots_total`/`install_snapshots_total`/`snapshot_chunks_total`/`snapshot_bytes_sent_total`/`install_snapshot_latency_`/`snapshot_send_latency_` | `ReplicaServer` 成员（`tcp_transport.h`） | `ReplicaServer::SetMetrics`（89 行）+ ctor 里的 `SnapshotMetrics` 装配 | `ServeConnection`/`ServeLoop`（serve 文件）、`InstallSnapshotChunk`（`replica_server.cpp`）、`ReplicateOnce`（`raft_replication.cpp`，经 `deps_.snapshot_send_latency`） | 注册函数与成员地址不变；只移动 `Inc()/Observe()` 调用点 |
| `rpc_stats_`（`Counter calls/errors` + `Histogram latency`，按 `RpcKind`） | `TcpTransport` 成员 | `RpcMetricsPort`（`RpcCalls/RpcErrors/RpcLatency/RpcCallsCounter/RpcErrorsCounter`） | `TcpTransport::RecordRpc`（`tcp_transport.cpp`，留）；`RpcScope` 构造/析构在客户端各 RPC 内 | 5 个访问器 + `RecordRpc` 全留 `tcp_transport.cpp`，不动 |
| `appends_total`/`append_rejects_total`/`elections_total`/`leader_changes_total`/`propose_failures_total`/`propose_latency`/`wal_append_latency`/`wal_compactions_total`/`lease_renewals_total`/`lease_reads_total`/`readindex_fallbacks_total` | `RaftNode` 成员（`raft_node.h`） | `ReplicaServer::SetMetrics` 经 `RaftNode::MetricRefs()` 取地址注册（地址稳定） | 影响/复制/选举/apply/快照各自文件里的 `Inc()/Observe()` 点 | `MetricRefs` 留 `raft_node.cpp`；只移动观测调用 |
| `persist_errors_`/`apply_errors_`/`wal_base_index_`/`install_fenced_` | `RaftNode` 原子成员 | 不注册 metrics（`PersistErrors()` 等访问器） | 持久化/recovery/安装路径 | 访问器留 `raft_node.cpp`，语义不变 |
| `FollowerLagEntries`（gauge 计算） | `RaftNode` | `SetMetrics` 内的回调 | `raft_node.cpp`（留） | 加锁读 `match_index_`，临界区不变 |

> 拆分后**没有任何指标对象被复制或重建**：`RaftNode`/`ReplicaServer` 仍是唯一持有者，`SetMetrics` 注册的地址在节点生命周期内不变；被移动的只是"哪里 `Inc()`"。

### 1.3 `src/replication/raft_node.cpp`（2167 行）现状结构

| # | 行范围 | 行数 | 内容 | 问题 |
|---|---|---:|---|---|
| A | 1–42 | 42 | 文件头 + include | — |
| B | 43–56 | 14 | 匿名命名空间：`InvokeTestHook` 模板（4 个 TU 迁移后要共享） | 一旦拆文件，模板必须进头 |
| C | 58–109 | 52 | 构造/装配 + `State/Log/Deps` 访问器 + commit 观测 | 与下面的算法混排 |
| D | 110–298 | 189 | 观测/配置/lease：`QuorumSize`/`LeaseValidLocked`/`SetLease*`/`PeerMatchIndex` 等 | lease 安全边界（R-INV-14）埋在大文件里 |
| E | 299–828 | 530 | **持久化 / commit / apply / 日志 GC / v1 快照安装 / 启动恢复**：`PersistHardStateLocked`、`RecoverFromWal`(216)、`ApplyCommitted`(85)、`InstallSnapshot`(78)、`AdvanceCommitLocked` | 7 类职责挤在 530 行 |
| F | 829–1204 | 376 | **follower 入站**：`BecomeFollowerLocked`/`StepDownLocked`/`BecomeCandidateLocked`/`Vote`(79)/`AppendEntries`(202) | 选举收口 + AE 复制入口混排 |
| G | 1205–1941 | 737 | **leader 循环与客户端路径**：`StartRaft`/`StopRaft`/`RaftLoop`/`StartElection`(198)/`ReplicateOnce`(119)/`Propose`(156)/`Query`(153) | 整个 leader 侧 737 行一个块 |
| H | 1942–2112 | 171 | S5e：Facade 去别名后的访问器/命令（锁借用、快照回调、fence、指标 refs） | 以"阶段名"命名，不体现职责 |
| I | 2113–2166 | 54 | 纯函数：`MajorityIndex`/`AdvanceCommitIndex`/`ResetElectionDeadline` | 位置正确，保留 |

**定量证据**

- 文件内最长 10 个函数：`RecoverFromWal` 216、`AppendEntries` 202、`StartElection` 198、`Propose` 156、`Query` 153、`ReplicateOnce` 119、`ApplyCommitted` 85、`Vote` 79、`InstallSnapshot` 78、`RaftLoop` 52。
- 崩溃点钩子调用族（`InvokeTestHook` 模板 1 处定义 + **14 处调用**：ApplyCommitted 2、v1 安装 3、follower AE 5（WAL 前/回滚/fsync 后/reply 前/ACK 前）、Propose 4）分散在 apply/snapshot/replication 三类目标文件里 → 模板必须共享（§2.4）。
- 唯一一把 Raft 锁 `latch_` 的获取点几乎全在本文件（S5d 后），**拆 TU 不改任何取锁点**（§5.2）。

### 1.4 raft 侧职责分组（8 组，与要求逐条对应）

| 职责组 | 行范围 | 代表函数 | 迁往（§2.3） |
|---|---|---|---|
| 构造/装配 | 58–109、305–321 | ctor、`State/Log/Deps`、`SetNodeId`、`MonotonicNow` | `raft_node.cpp` |
| 选举 | 802–806、848–999、1205–1509 | `BecomeCandidateLocked`/`StepDownLocked`/`Vote`/`StartElection`/`RaftLoop` | `raft_election.cpp` |
| 复制 | 1002–1203、1511–1629 | `AppendEntries`/`ReplicateOnce` | `raft_replication.cpp` |
| commit | 808–827、2113–2150 | `MajorityIndexLocked`/`AdvanceCommitLocked`/纯函数 `MajorityIndex`/`AdvanceCommitIndex` | 前二 → `raft_replication.cpp`；纯函数留 `raft_node.cpp` |
| apply | 637–721 | `ApplyCommitted` | `raft_apply.cpp` |
| read | 1788–1940 | `Query`（ReadIndex + lease 快路径 + last_applied 等待） | `raft_read.cpp`（推荐增补，见 §2.3） |
| snapshot | 723–800、1954–2065 | `InstallSnapshot` v1 + `SnapshotTermAt`/`InstallBase`/`OnHigherTerm`/`AdoptLeader`/`FenceInstall` 等回调 | `raft_snapshot.cpp` |
| recovery | 323–391、393–634 | `PersistTermVoteLocked`/`PersistHardStateLocked`/`LoadHardState`/`CompactWal`/`RecoverFromWal`/`RecoveryDiag`/`FailRecovery`/`FinishRecovery` | `raft_recovery.cpp` |
| 观测/配置/lease | 110–298 | `QuorumSize`/`LeaseValidLocked`/`SetLeaseReadEnabled`/`GetRole`/`SetClusterPorts` 等 | `raft_node.cpp` |
| S5e 访问器/命令 | 1942–2112 | `Latch`/`ApplyLatch`/`ApplyMutex`/`MetricRefs` 等（快照回调除外） | `raft_node.cpp` |
| 纯函数 | 2113–2166 | `MajorityIndex`/`AdvanceCommitIndex`/`ResetElectionDeadline` | `raft_node.cpp` |

> 逐函数行号清单见 **附录 A.2**（96 个定义）。

### 1.5 与既有方案/并行任务的边界

| 事项 | 归属 | 说明 |
|---|---|---|
| RaftNode 从 ReplicaServer 抽出（S1–S6，状态/锁/线程归 RaftNode） | **已完成**（[`12_RaftNode拆分方案.md`](../12_RaftNode拆分方案.md)） | 本 P1 不重复做，只拆"已经归位后的 TU" |
| 可读性 P0（并行任务 `49a`）：README/代码地图入口 + legacy 标注 + `sql_state_machine.cpp` 8 条注释 | **P0** | 纯注释/Markdown，不改代码结构；会给 `sql_state_machine.cpp` 加约 26 行（行号锚点由 49a 自己刷新），与本方案不冲突 |
| 可读性 P1（本文件）：TU 拆分 + 4 个内部头 + CMake + 门禁重指 + 格式化 | **本文** | 输出 `docs/整合/_drafts/49b_readability_p1.md` |
| 可读性 P2（并行任务 `49c`）：`RaftDeps` 测试钩子收敛、`friend` 探针整理、统一错误类型、legacy `replicated_wal` 退场、函数长度/命名/format 门禁 | **P2** | P1 完成后路径才稳定；本文 §6.5 给出交接清单 |
| `RaftDeps` / `RaftTestHooks` / `RaftMetricRefs` / `RecoveryDiagnostics` 结构拆分 | **P2** | P1 原地不动，避免"拆文件"和"拆结构"两把刀同时下 |
| legacy `replicated_wal.cpp`（`[[deprecated]]`，独立静态库） | **P2** | P1 不碰 |

---

## 2. 目标结构

### 2.1 文件树（before → after）

```text
before（2 个 .cpp 承担一切）                       after（11 个 .cpp + 4 个内部头）
src/replication/                                   src/replication/
├── tcp_transport.cpp        2777                  ├── socket_internal.h            ~90  （新，内部）
│                                                   ├── socket_posix.cpp             ~105 （新；仅 POSIX 编译）
├── raft_node.cpp            2167                  ├── socket_win32.cpp             ~105 （新；仅 Windows 编译）
                                                    ├── wire_codec_internal.h        ~120 （新，内部）
                                                    ├── wire_codec.cpp               ~680 （新：原 272–1183）
                                                    ├── replica_server_internal.h    ~15  （新，内部：tls_server_thread）
                                                    ├── replica_server.cpp           ~500 （新：原 1213–1807）
                                                    ├── replica_server_serve.cpp     ~350 （新：原 1808–2119，推荐增补）
                                                    ├── tcp_transport.cpp            ~740 （留：SocketHandle + TcpTransport 客户端）
                                                    ├── raft_node_internal.h         ~20  （新，内部：InvokeTestHook）
                                                    ├── raft_node.cpp                ~470 （留：构造/观测/配置/lease/访问器/纯函数）
                                                    ├── raft_election.cpp            ~465 （新）
                                                    ├── raft_replication.cpp         ~530 （新）
                                                    ├── raft_apply.cpp               ~120 （新）
                                                    ├── raft_read.cpp                ~190 （新）
                                                    ├── raft_snapshot.cpp            ~310 （新）
                                                    └── raft_recovery.cpp            ~340 （新）
```

- **新增 11 个 `.cpp` + 4 个内部头；删除 0 个文件；2 个旧 `.cpp` 保留但内容大幅外移。**
- `src/replication` 的 `.cpp` 从 31 → 42、内部头从 2 → 6；`src/include/replication`（公有头 46 个）**零改动**。
- 文件行数为"函数体行数 + 各自 include/文件头/段注释"的估算（算法见附录 C.3）：合计 ≈ 原 4944 + 11 个新 TU 各自 ~30 行 include/文件头 + 4 个内部头 ~245 行，属正常（代码总量不变，只是"头文件包含"重复了）。

### 2.2 tcp 侧迁移映射（函数 → 文件）

| 目标文件 | 搬入内容（原行范围） | 函数清单（入口；一行转发只列数量） | 需 include 的内部头 | 保留的原文件逻辑 |
|---|---|---|---:|---|
| `socket_internal.h`（新） | 常量/类型/声明：`Socket`、`kInvalidSocket`、`kSocketTimeoutMs`、`kConnectTimeoutMs`、`kVoteTimeoutMs`、`kAppendTimeoutMs`、`kAcceptPollMs`、8 个函数声明、`inline SetNoDelay`、`SocketTimeoutScope` | — | — | — |
| `socket_posix.cpp`（新） | 59–127 的 POSIX 分支 + 128–271 的 POSIX 分支 | `CloseSocket`、`RecvAll`、`SendAll`、`EnsureWinsock`（空实现）、`SetSocketTimeouts`、`ConnectSocket`、`ShutdownSocket`、`WaitReadable` | `socket_internal.h` | 全部平台分支；`poll`、`MSG_NOSIGNAL`、`EINTR` 重试 |
| `socket_win32.cpp`（新） | 59–127 的 Win32 分支 + 128–271 的 Win32 分支 | 同上（Win32 实现；`WSAStartup`、`select`、`SO_RCVTIMEO` DWORD、`ioctlsocket`） | `socket_internal.h` | 全部平台分支；`#pragma comment(lib, "ws2_32.lib")` 只在本文件 |
| `wire_codec.cpp`（新） | 272–1183 完整搬入（常量 + `MsgType` + `ByteWriter`/`ByteReader` + `WriteFrame`/`ReadFrame` + 42 个 `Encode*`/`Decode*` + `FillAppendEntries`） | `WriteFrame`、`ReadFrame`、`FillAppendEntries` + 42 codec；`ConstantTimeEquals` **不进**本文件（只在服务端用 → 落 `replica_server_serve.cpp` 匿名空间） | `socket_internal.h`；`log_store.h`、`raft_messages.h`、`client_messages.h`、`wal_entry.h` | 文件内匿名空间保留 `ByteReader`、`kMagic`、`kProtocolVersion`、`kFrameHeaderBytes`、`kMaxBodyBytes`、`kMaxEntriesPerRequest`、`kMaxPayloadBytes`、`kMaxSnapshotChunkBytes`、`kAppendEntryOverheadBytes`、`kAppendFrameReserveBytes`（**只有 ≥2 TU 用的才进头**） |
| `wire_codec_internal.h`（新） | `MsgType`（24 值）、`ByteWriter` 完整定义（caller 要构造 body）、`WriteFrame`/`ReadFrame`/42 codec/`FillAppendEntries` 声明、`ByteReader` **不导出**（仅 wire_codec.cpp 内部使用） | — | — | — |
| `replica_server_internal.h`（新） | `inline thread_local const ReplicaServer *tls_server_thread = nullptr;`（原 1181，匿名空间 → inline 变量） | — | `tcp_transport.h`（前置声明即可） | — |
| `replica_server.cpp`（新） | 1213–1807 完整搬入 | ctor/dtor、`Start`/`Stop`/`Shutdown`、`WarnSetterAfterStart`、`ConnectionCount`、`ReapWorkers`、`SetWalStorage`/`SetWalFile`/`SetSnapshotStore`/`SetStateMachine`/`SetHardState`/`SetClusterPorts`/`SetTransport`/`SetAuthToken`/`SetLease*`/`SetMetrics`、`RecoverFromWal`/`LoadHardState`/`CompactWal`/`WalFsyncCount`、`TakeSnapshot`/`InstallSnapshot`/`InstallSnapshotChunk`/`SendSnapshotToPeer`/`LoadSnapshotForSend`、`HandleSql`、`Stats`、`GetRole`/`LeaderId`/`Propose`/`Query`/`Vote`/`SetPeerFaults`、`LogSize`/`InMemoryLogSize`/`CommitIndex`/`Term`/`LastApplied`/`CurrentTermCommitted`/`SnapshotIndex`/`SnapshotBytes`/`PersistErrors`/`Peers*`/`LeaseValid`（**共 50 个定义** = ctor/dtor + 48 个方法） | `socket_internal.h`（7 个符号）、`replica_server_internal.h`、`wire_codec_internal.h`（`FillAppendEntries`） | `ReplicaServer` 装配语义与 Facade 兼容面 |
| `replica_server_serve.cpp`（新，**推荐增补**） | 1808–2119 完整搬入 + `ConstantTimeEquals` 定义 | `ServeLoop`、`ServeConnection`、`Apply` | `socket_internal.h`（8 个）、`wire_codec_internal.h`（25 个）、`replica_server_internal.h` | 每连接一线程、认证、C6 协议协商入口、全部 RPC 分发 |
| `tcp_transport.cpp`（留） | 1184–1212 + 2120–2777 原地保留 | `SocketHandle` 5 个 + `TcpTransport` 27 个 | `socket_internal.h`（10 个）、`wire_codec_internal.h`（25 个） | 客户端连接池/故障注入/RPC 统计/拒绝计数 |

**每 TU 的 `using` 清单**（把 `tcp_internal` 符号引入 `bustub::replication`，**函数体一个字不改**）：

| TU | `using` 行数（预估） | 明细（实测调用点得出，见附录 C） |
|---|---:|---|
| `wire_codec.cpp` | 0 | 整文件包在 `namespace tcp_internal` 内，直接可见 socket/wire 符号 |
| `replica_server.cpp` | 7 | `Socket`、`kInvalidSocket`、`CloseSocket`、`EnsureWinsock`、`ShutdownSocket`、`kAcceptPollMs`、`FillAppendEntries` |
| `replica_server_serve.cpp` | 33 | socket 8：`Socket/kInvalidSocket/CloseSocket/SetSocketTimeouts/SetNoDelay/WaitReadable/kSocketTimeoutMs/kAcceptPollMs`；wire 25：`MsgType/ByteWriter/WriteFrame/ReadFrame` + 21 个 codec（不含 `ConstantTimeEquals`，因为定义就在本文件匿名空间） |
| `tcp_transport.cpp` | 35 | socket 10：`Socket/kInvalidSocket/CloseSocket/EnsureWinsock/SetSocketTimeouts/ConnectSocket/kConnectTimeoutMs/kVoteTimeoutMs/kAppendTimeoutMs/SocketTimeoutScope`；wire 25：`MsgType/ByteWriter/WriteFrame/ReadFrame` + 21 个 codec |

> 备选（P1 不采用）：`using namespace tcp_internal;` 一行解决，但仓库现有风格是 `s3_internal::X` 限定调用（见 `s3_object_store.cpp`），且 Google 风格倾向避免 using-directive。显式 `using` 可被编译器和 grep 双重检查，更符合"纯移动"的可审计性。

### 2.3 raft 侧迁移映射（函数 → 文件）

| 目标文件 | 原行范围 | 函数（数量） | 说明 |
|---|---|---|---|
| `raft_node_internal.h`（新） | 43–56 | `InvokeTestHook` 模板（1） | 3 个 TU 使用（`raft_apply.cpp`/`raft_snapshot.cpp`/`raft_replication.cpp`，Propose 在 replication 内）；模板必须进头，否则每个 TU 复制一份 |
| `raft_node.cpp`（留） | 58–321、1942–1952、1970–2073、2077–2112、2113–2166 | ctor×2、`State/Log/Deps`×6、commit 观测 8 个、`QuorumSize/HasQuorum/QuorumAckedInCurrentTermLocked`、lease 6 个、观测/配置/peer 约 17 个、`SetNodeId/NodeId/MonotonicNow`、S5e 访问器 14 个、纯函数 3 个（**合计约 59 个**） | **类的"门面 + 状态所有权 + 纯函数"**；`ClusterSize` 留此（快照上下文也调它，但它只是 `cluster_ports_.size()` 的加锁读） |
| `raft_election.cpp`（新） | 802–806、848–919、921–999、1205–1310、1312–1509 | `ResetElectionDeadlineLocked`、`BecomeFollowerLocked`、`StepDownLocked`、`BecomeCandidateLocked`、`Vote`、`StartRaft`、`RaftStarted`、`StopRaft`、`RaftLoop`、`StartElection`（10） | 两阶段选举 + CheckQuorum 退位 + 投票落盘；时序敏感，单独文件便于对照 doc15 时序 |
| `raft_replication.cpp`（新） | 808–827、1002–1203、1511–1629、1631–1786 | `MajorityIndexLocked`、`AdvanceCommitLocked`、`AppendEntries`、`ReplicateOnce`、`Propose`（5） | follower AE 写入 + leader 复制/commit/客户端写；写路径最敏感（W1–W4 / F-1/F-3 崩溃点） |
| `raft_apply.cpp`（新） | 637–721 | `ApplyCommitted`（1） | 85 行但职责单一（apply_mutex_ 串行区 + 锁外 ApplyBatch），独立成文件后"apply 失败不回滚 Raft"这条语义显眼 |
| `raft_read.cpp`（新，**推荐增补**） | 1788–1940 | `Query`（1） | ReadIndex + lease 快路径 + `read_index` 回填（C3/G11）；若坚持只做 5 个文件，可并入 `raft_replication.cpp`（→约 683 行），不推荐 |
| `raft_snapshot.cpp`（新） | 723–800、1954–2065 | `InstallSnapshot`（v1）、`SnapshotTermAt`、`SnapshotBaseIndex`、`CompactRaftLog`、`OnHigherTerm`、`OnSnapshotSent`、`AdoptLeader`、`InstallBase`、`FenceInstall`、`InstallFenced`、`InstallFenceReason`（11） | v1 安装 + SnapshotContext 回调 + FENCE 语义；与 `SnapshotService` 的锁序（R-SNAP-10）集中一处 |
| `raft_recovery.cpp`（新） | 323–391、393–634 | `PersistTermVoteLocked`、`PersistHardStateLocked`、`LoadHardState`、`CompactWal`、`WalFsyncCount`、`RecoverFromWal`、`RecoveryDiag`、`FailRecovery`、`FinishRecovery`（9） | 落盘 + WAL GC + 启动恢复；**启动期单线程**，风险最低，适合作为 raft 拆分第一步 |

**raft 侧 `using`**：4 个新 TU（election/replication/apply/snapshot/recovery 中共享模板者）各加 `using raft_internal::InvokeTestHook;` 1 行；`raft_node.cpp`、`raft_read.cpp` 不需要。

### 2.4 四个内部头的设计（为什么不进 `src/include/`）

| 头文件 | 内容 | 包含者 | 设计约束 |
|---|---|---|---|
| `socket_internal.h` | 平台头（`#ifdef _WIN32` winsock / POSIX socket+poll+netdb）、`Socket` 别名、`kInvalidSocket`、5 个超时常量、8 个函数声明、`inline SetNoDelay`、`SocketTimeoutScope` | `wire_codec.cpp`、`replica_server.cpp`、`replica_server_serve.cpp`、`tcp_transport.cpp`、`socket_posix/win32.cpp` | 跨 TU 的接口进头；`SocketTimeoutScope`/`kVote`/`kAppend`/`kConnect` 虽基本单 TU 使用，也放本头（与接口同址、避免在 .cpp 重复定义；可见面局限在 `tcp_internal`） |
| `wire_codec_internal.h` | `MsgType`（24 值）、`ByteWriter` 完整定义、`WriteFrame`/`ReadFrame`/42 codec/`FillAppendEntries` 声明 | 同上 3 个业务 TU + `replica_server.cpp` | **`ByteReader` 不导出**（仅 wire_codec.cpp 用）；`kMagic` 等帧常量**不进头**（只在 `wire_codec.cpp` 匿名空间，保持"帧头只有一处写"的 S5g 语义） |
| `replica_server_internal.h` | `inline thread_local const ReplicaServer *tls_server_thread = nullptr;` | `replica_server.cpp`、`replica_server_serve.cpp` | 头里只做前向声明（`class ReplicaServer;`），不引入完整类定义；C++17 inline 变量保证全树一份 |
| `raft_node_internal.h` | `InvokeTestHook` 模板（`inline template`） | `raft_apply.cpp`、`raft_snapshot.cpp`、`raft_replication.cpp` | 不 include `test/support/crash_point.h`（doc33 §1.3 硬边界）；默认 `nullptr` 钩子语义不变 |
| 命名空间 | `bustub::replication::tcp_internal` / `bustub::replication::raft_internal` | 全部新 TU | 与既有 `s3_internal` 先例一致；避免与 `http_server.cpp` 里同名的匿名空间 `SendAll/CloseSocket/WaitReadable/EnsureWinsock` 产生歧义 |

**为什么不上 `src/include/`**：这些头是"实现细节共享"，不是公开 API；放 `src/include/replication/` 会被 48+ 个包含者间接可见，等于扩大公共表面，与"61 API / wire 冻结"精神冲突。`src/replication/s3_object_store_internal.h` 已有先例。

### 2.5 头文件为什么不拆（关键决策）

| 选项 | 结论 | 理由 |
|---|---|---|
| 把 `ReplicaServer` 类声明搬到 `replica_server.h`、`tcp_transport.h` 变转发头 | ❌ 不做 | ① `verify_phase6.sh` A2/A3 与 `verify_dir1.sh` S3 的实现是 `text.index("class ReplicaServer {")` + `text.index("\n private:", start)`，**硬编码路径 `src/include/replication/tcp_transport.h`**；类一搬，门禁直接红，且"61 API 不变"的证据链要重做。② 48 个文件 include 该头，转发头会制造"到底谁定义了什么"的二次困惑。③ 可读性收益为零（类声明本来就只有 300 行公有段）。 |
| 把 `RaftNode` 类声明拆成多类/继承/`friend` | ❌ 不做 | 违反"单锁 / 单状态"契约（doc15 C15-1）与 61 API 冻结；S6 刚把朋友声明清零，P1 不能加回来。 |
| 把 `RaftTestHooks`/`RaftDeps`/`CommitAdvance`/`RaftMetricRefs`/`RecoveryDiagnostics` 抽到 `raft_node_types.h` | ⏸ 留给 P2 | 会动 11 个 include 点与 `RaftDeps` 归属；P2 的"RaftDeps 测试钩子收敛"正好做这件事。P1 只拆 `.cpp`。 |
| 只拆 `.cpp`、公有头逐字不动 | ✅ **采用** | 61 API/wire/包含面全部零风险；拆分收益全在"文件可读性"上，不需要动头。 |

**结论**：`tcp_transport.h`、`raft_node.h` 在 P1 期间 **sha256 不变**；建议把这两个哈希写进 S0 基线证据（附录 C.2）。

### 2.6 CMake 改动（只有一处文件）

只改 `src/replication/CMakeLists.txt`：

```cmake
# 平台 socket 层：同一接口两份实现，按平台二选一（另一份不进编译但不删文件）
if (WIN32)
  set(BUSTUB_SOCKET_SOURCES socket_win32.cpp)
else ()
  set(BUSTUB_SOCKET_SOURCES socket_posix.cpp)
endif ()

add_library(
  bustub_replication
  OBJECT
  raft_node.cpp
  raft_election.cpp
  raft_replication.cpp
  raft_apply.cpp
  raft_snapshot.cpp
  raft_recovery.cpp
  raft_read.cpp
  tcp_transport.cpp
  wire_codec.cpp
  replica_server.cpp
  replica_server_serve.cpp
  ${BUSTUB_SOCKET_SOURCES}   # 新增：平台二选一
  readiness.cpp
  ...（其余 29 个源文件逐字保留，顺序不动）
)
```

- **根 `CMakeLists.txt` / `src/CMakeLists.txt` / `test/CMakeLists.txt` / `tools/CMakeLists.txt` 零改动**（test 用 `GLOB_RECURSE` 自动发现，见 `test/CMakeLists.txt:5`）。
- 不新增 CMake target；`bustub_replication` 仍是 OBJECT 库，`ALL_OBJECT_FILES` 传递方式不变。
- 为什么用 `if/else` 而不是 `$<PLATFORM_ID>` 生成表达式：本仓库其余 CMake 都用显式 `if (WIN32)`（如 `src/CMakeLists.txt` 的 ws2_32、`BUSTUB_ENABLE_S3`），保持一致；且 `set()` + 变量插值在旧 CMake 版本上行为最稳。
- `#pragma comment(lib, "ws2_32.lib")` 从 `tcp_transport.cpp` 移到 `socket_win32.cpp`；`src/CMakeLists.txt` 里已有的 `if (WIN32) list(APPEND BUSTUB_THIRDPARTY_LIBS ws2_32)` 不动。

### 2.7 新文件的头注释规范（doc44）

- 每个新 `.cpp` 文件头 ≤10 行（BusTub banner 不计）：一行定位 + 3–5 行 `WHY:` + 指回本方案/契约文档；**不写阶段号**（`S5a`/`S6`/`C15` 留在函数体内不动，属"纯移动"，P2 再清注释）。
- 段注释按"职责块"保留原有的中文解释（原文件那些 15 行以上注释块在 P2 再压缩，P1 不动）。
- 每文件头写清"**本文件负责什么 / 不负责什么**"和"锁相关提示指向 doc15"。

### 2.8 目标行数（before → after）

| 层 | before | after（主文件最大） | 变化 |
|---|---:|---:|---:|
| tcp 层主读文件 | 2777 | `tcp_transport.cpp` ~740 | **−73%** |
| tcp 最大新文件 | — | `wire_codec.cpp` ~680 | — |
| raft 层主读文件 | 2167 | `raft_replication.cpp` ~530 | **−76%** |
| 新增文件平均 | — | ~350 | — |
| 单文件上限（验收） | 2777 | **≤800**（tcp）/ **≤550**（raft） | — |

> 若作者希望进一步压到 ≤600：P2 可把 `wire_codec.cpp` 的 SQL/控制面部分（原 852–1183，约 330 行）再拆 `wire_codec_sql.cpp`，以及把 `replica_server.cpp` 的 `SetMetrics` + `Stats` 抽 `replica_server_metrics.cpp`。P1 **不做**这两刀，避免一次动两处、降低"纯移动"可验证性。

---

## 3. 迁移顺序（11 步，每步可编译、可回滚）

### 3.0 通用约定

1. **纯移动原则**：除"加 `using` 行、改文件头、拆 `#ifdef` 平台分支、命名空间包裹"外，**函数体逐字不改**；不重排 `if/else/switch`、不改常量/超时/sleep/日志文案、不动任何 `latch_` 相关语句。
2. **每步一个独立"提交"**：本仓库无 `.git`，用 `artifacts/ci/readability_p1/steps/S<n>/before|after/` 快照（相关文件 + `SHA256SUMS` + 门禁输出）代替 commit；回滚=拷回 before + 删除该步新增文件 + reconfigure（§5.6）。
3. **每步收口三件套**：① Windows 代表 target 编译通过；② WSL 代表 target 编译+跑绿；③ `check_move_only.py` 该步子集 PASS（允许差异白名单见 §4.8）。
4. **CMake 与文件同一步改**：新文件一进编译就必须同步 `src/replication/CMakeLists.txt`，"最后再改 CMake"会导致中间步骤不可编译；§3.10（S8）的"CMake 整理"只做分组/注释/排序与源列表核对。
5. **每步结束跑静态门禁 4 件（秒级）**：`bash scripts/linux/verify_dir1.sh --static-only`、`bash scripts/linux/verify_phase6.sh --static-only`、`bash scripts/linux/check_layers.sh`、`python3 scripts/lint_docs.py`。

### 3.1 S0：基线快照 + 等价校验脚本（~2 h）

- 建 `artifacts/ci/readability_p1/baseline_original/`（**P1 动手前的原始树**，回滚与"纯格式自证"用）：复制 `src/replication/tcp_transport.cpp`、`src/replication/raft_node.cpp`、`src/include/replication/tcp_transport.h`、`src/include/replication/raft_node.h`、`src/replication/CMakeLists.txt`、`scripts/linux/verify_dir1.sh`、`scripts/linux/format_baseline.txt`、`scripts/linux/ci.sh`；生成 `SHA256SUMS`。
- 同时建 `artifacts/ci/readability_p1/STEPS.md`（每步一行：新增/修改文件、before/after 哈希、门禁结果）与 `artifacts/ci/readability_p1/baseline/`（**S0b 写入的"格式化后拆分布局基线"**，S1–S9 的等价比较以此为准）。
- 新增 `scripts/readability/check_move_only.py`（**只读、不进 CI**，或 P1 末尾决定是否接 CI 新阶段）：
  - 从基线树与当前树抽取所有顶层函数定义（正则 + 花括号配对），key 用 `ReplicaServer::X` / `RaftNode::X` / `SocketHandle::X` / 自由函数名；
  - 归一化后逐函数比较：去行尾空白、折叠连续空白、剥离 `//`/`/* */` 注释；对平台拆分函数（§4.8 白名单）比较"跨文件语句多重集"；
  - 输出 PASS/FAIL 明细 + 三类计数：`definitions_in_baseline / matched / expected_new`。
- 记录基线数字：两文件 2777/2167、函数定义 144/96、`tcp_transport.h`+`raft_node.h` sha256、`git` 不存在（人工快照）。**这些数字是"格式化前"基线**；S0b 之后行号会整体漂移，后续一律以符号名定位，本文件附录 A 的行号只作 S0b 前定位锚点。
- **验证**：脚本在"未改动树"上自检 PASS（自己比自己）；`bash scripts/linux/ci.sh --quick` 留一份基线日志（59 s 左右，用于对比后续波动）。

### 3.2 S0b：**预格式化（P1 范围，先还债再搬）**（~1.5 h）

> 为什么必须在搬之前做：`scripts/linux/format_check.sh` 的 ratchet 规则是"`format_baseline.txt` 里 `debt` 的文件，内容一变（sha256 变）就必须 clang-format 干净"。`tcp_transport.cpp`（`format_baseline.txt` 第 97 行）与 `raft_node.cpp`（第 83 行）**现在都是 debt** ⇒ 只要 P1 改这两个文件，format 阶段就会 FAIL。若把格式化留到最后，S1–S7 每一步的 CI format 阶段都是红的，且"移动 diff"里始终混着未格式化的文本；**先格式化 = 把大 diff 与移动 diff 分离**，同时让每步 CI 全绿。

- 安装固定版本：`bash scripts/linux/install_clang_format.sh`（19.1.5；跨版本输出不同会误报）。
- 只格式化这两个文件：`clang-format -i src/replication/tcp_transport.cpp src/replication/raft_node.cpp`。
- **自证"纯格式"**：用 `check_move_only.py --tokens`（去空白/去注释后 token 串相等）对比 S0 快照 → 必须 PASS（clang-format 不改 token；若 FAIL 说明格式工具版本不对或文件里有多版本混排）。
- 收紧 ratchet：`bash scripts/linux/format_check.sh --files src/replication/tcp_transport.cpp src/replication/raft_node.cpp` → 再 `bash scripts/linux/format_check.sh --update-baseline`（这两条 `debt`→`clean`，debt 91→89；只允许收紧，不允许把仍是 debt 的文件重新登记为 debt）。
- 行为回归：`bash scripts/linux/ci.sh --quick`（约 1 min，rc=0；只验证不换实现）。
- **生成"拆分布局基线"** `artifacts/ci/readability_p1/baseline/`：把格式化后的两个 `.cpp` + 4 个冻结文件（`tcp_transport.h`/`raft_node.h`/原始 `CMakeLists.txt`/`verify_dir1.sh`）写入并生成 `SHA256SUMS`；S1–S9 的等价比较全部以**这份格式化后基线**为准（逐字等价，不再需要 token 弱比较）。
- 回滚：从 S0 快照还原两个文件 + `--update-baseline` 还原 `format_baseline.txt`。

### 3.3 S1：平台 socket 层（~2 h）

- 新增 `socket_internal.h`、`socket_posix.cpp`、`socket_win32.cpp`；把 `tcp_transport.cpp:57-271` 按平台拆走（删除原 `#ifdef` 块）。
- `tcp_transport.cpp` 顶部 include `socket_internal.h` + 加 10 行 `using`；删掉 `<winsock2.h>`/POSIX 头（改由内部头提供）——**注意**：`Start`/`ServeConnection`/`TcpTransport` 里的裸 socket 调用仍需要平台头，内部头负责包含。
- CMake 加 `BUSTUB_SOCKET_SOURCES`。
- **验证**：Windows `cmake --build build -j8 --target log_replication_test tcp_robustness_test replication_protocol_test`；WSL 同 target 构建+跑；`check_move_only.py --only socket`（8 函数 × 2 平台，白名单 D3 允许 `#ifdef` 行差异）；`verify_dir1.sh --static-only` 仍绿（S5 读 `tcp_transport.cpp`，wire 还在原位）。
- 回滚：删 3 个新文件 + 还原 `tcp_transport.cpp`/CMake。

### 3.4 S2：wire codec（~3 h）

- 新增 `wire_codec_internal.h` + `wire_codec.cpp`；搬 `tcp_transport.cpp:272-1183`（含 `MsgType`/`ByteWriter`/`ByteReader`/帧/42 codec/`FillAppendEntries`；`tls_server_thread` 除外，S3 处理）。
- `tcp_transport.cpp` 顶部加 wire 的 25 行 `using`；`FillAppendEntries` 在 ctor 里以 `&FillAppendEntries` 引用（S3 后 ctor 也在 `replica_server.cpp`）。
- **门禁重指（本步必做）**：`scripts/linux/verify_dir1.sh` S5 的 `local transport="src/replication/tcp_transport.cpp"` → `"src/replication/wire_codec.cpp"`，并同步 S5 组注释；S5g 的 `$ROOT/src/replication/*.cpp` 通配保持（`frame.PutU32(kMagic);` 仍只有 1 处）。
- **验证**：`replication_protocol_test`（10 个 wire 字节级用例）、`tcp_robustness_test`、`append_batch_test`、`sql_rpc_version_test`、`chunked_snapshot_test`（快照分块编解码）；`verify_dir1.sh --static-only` S5 绿；`check_move_only.py --only codec`（43 个编解码定义，**逐字等价**，无白名单）。
- 回滚：删 2 个新文件 + 还原 `tcp_transport.cpp`/CMake/`verify_dir1.sh`。

### 3.5 S3：ReplicaServer 拆两文件 + `tls_server_thread`（~3 h）

- 新增 `replica_server_internal.h`（inline thread_local）、`replica_server.cpp`、`replica_server_serve.cpp`；搬 `tcp_transport.cpp:1213-2119`。
- `tcp_transport.cpp` 只留 `SocketHandle` + `TcpTransport`；其余原 `#include <thread>`/`<fstream>` 等按需保留（编译错误驱动）。
- **验证**：`s4_lifecycle_regression_test`（**必须绿**：含"SQL handler 在 worker 线程调 `Shutdown` 被 `tls_server_thread` 归属检测拒绝"用例）、`replica_no_setter_after_start_test`、`replica_app_test`、`metrics_test`、`symmetric_raft_test`、`tcp_robustness_test`；`check_move_only.py` 全量（此时 tcp 侧全部搬完）；TSan 跑 `s4_lifecycle_regression_test`（线程归属/停机路径）。
- 回滚：删 3 个新文件 + 还原 `tcp_transport.cpp`/CMake。

### 3.6 S4：raft 内部头 + 持久化/恢复/apply（~3 h）

- 新增 `raft_node_internal.h`，把 `raft_node.cpp:43-56` 的 `InvokeTestHook` 模板搬入；删 `raft_node.cpp` 匿名命名空间。
- 新增 `raft_recovery.cpp`（`PersistTermVoteLocked`…`RecoverFromWal`…`FinishRecovery`）、`raft_apply.cpp`（`ApplyCommitted`）；从 `raft_node.cpp` 删除对应定义。
- **验证**：`log_recovery_test`、`recovery_e2e_test`、`recovery_determinism_test`、`wal_ack_durability_test`、`install_atomicity_test`、`crash_matrix_smoke_test`、`durability_test`、`compaction_test`；`crash_points_test --gtest_filter=*WAL*:*F*`（钩子仍可注入）；`check_move_only.py --only raft-persist`。
- 风险最低但**必须**确认 `PersistTermVoteLocked`/`PersistHardStateLocked` 的 `latch_` 内 fsync（E1 例外）原样搬过去（锁 token 计数检查兜底）。

### 3.7 S5：raft 选举（~3 h）

- 新增 `raft_election.cpp`：`ResetElectionDeadlineLocked`、`BecomeFollowerLocked`、`StepDownLocked`、`BecomeCandidateLocked`、`Vote`、`StartRaft`/`RaftStarted`/`StopRaft`/`RaftLoop`、`StartElection`。
- **验证**：`election_test`、`prevote_test`、`term_vote_lease_safety_test`、`partition_test`、`cluster_faults_test`、`symmetric_raft_test`、`s4_lifecycle_regression_test`；TSan 跑 `election_test`/`prevote_test`/`term_vote_lease_safety_test`；`election_test` 做 `--gtest_repeat=5 --gtest_shuffle`（时序回归，参考 doc12 的压测模板）。
- 注意：`static thread_local std::mt19937 rng` 在 `ResetElectionDeadline`（纯函数，留在 `raft_node.cpp`）内——**不要**把它一起搬走，否则 `ResetElectionDeadlineLocked`（election 文件）与纯函数分离；本步只搬调用方，纯函数不动。

### 3.8 S6：raft 复制 + 读路径（~4 h）

- 新增 `raft_replication.cpp`（`MajorityIndexLocked`、`AdvanceCommitLocked`、`AppendEntries`、`ReplicateOnce`、`Propose`）、`raft_read.cpp`（`Query`）。
- 为什么不和 S5 合并：`AppendEntries`（202 行，W2/F-1..F-3 崩溃点）与 `Propose`（156 行，W1–W4）是**写路径最敏感**的两个函数，单独一步便于把 `crash_points_test` 全 28 点跑一遍并逐点对照 doc34。
- **验证**：`log_replication_test`、`replication_concurrency_test`、`append_batch_test`、`query_read_index_test`、`linearizability_test`、`multi_node_test`、`raft_p0_regression_test`、`replication_protocol_test`、`tcp_robustness_test`、`wal_ack_durability_test`、`crash_points_test`（28 点）、`crash_matrix_test`、`dst_test`；TSan 跑 3 个并发 target（`replication_concurrency_test`/`partition_test`/`cluster_faults_test`，各 `--gtest_repeat=5`）。
- 回滚：删 2 个新文件 + 还原 `raft_node.cpp`/CMake。

### 3.9 S7：raft 快照（~2.5 h）

- 新增 `raft_snapshot.cpp`：`InstallSnapshot` + `SnapshotTermAt`/`SnapshotBaseIndex`/`CompactRaftLog`/`OnHigherTerm`/`OnSnapshotSent`/`AdoptLeader`/`InstallBase`/`FenceInstall`/`InstallFenced`/`InstallFenceReason`。
- **验证**：`snapshot_test`、`snapshot_state_test`、`chunked_snapshot_test`、`snapshot_atomicity_test`、`install_atomicity_test`、`compaction_test`（WAL GC 与快照 base 交互）、`crash_points_test`（I-7 安装阶段）；TSan 跑 `chunked_snapshot_test`/`snapshot_atomicity_test`。
- 注意 `InstallBase` 内 WAL reset 失败 → `FenceInstall` 路径（R-SNAP-03/04）；`FenceInstall` 与 `InstallFenced` 必须与 `InstallBase` 同文件（语义一处可见）。

### 3.10 S8：格式化收尾 + CMake 整理（~2 h）

1. 每个新文件**创建时**就已经 `clang-format -i` 过（`new files 必须 clean` 是 ratchet 的另一半规则），本步只做全量复核：`clang-format --dry-run --Werror` 对新文件 + 两个旧 `.cpp` 逐个干净。
2. `bash scripts/linux/format_check.sh`（ratchet 模式）必须 PASS；若 S0b 后又有文件 hash 变化，只允许 `--update-baseline` 做"debt→clean / 新增文件登记"，**不允许把仍是 debt 的文件重新登记为 debt**。
3. CMake 源列表按"raft → tcp → 平台 → 其余"分组并补注释；核对 `add_library` 列表包含全部新 `.cpp`（脚本核对：`ls src/replication/*.cpp` 与 CMake 列表差集为空）。
4. **等价性 V2**：重跑 `check_move_only.py --tokens`（去空白/去注释后 token 串相等），确保 S0b 的格式化和后续每步的复制都没有改代码（clang-format 不改 token，但本检查能抓出误加/误删）。
5. （可选）若希望 format 证据更硬：把 S0b 的"格式化前/后"两份文件一起归档到 `artifacts/ci/readability_p1/format/`，供人工抽查"只有空白/换行变化"。

### 3.11 S9：文档/脚本联动 + 全量验证（~4 h，含等待 CI）

- 更新：
  - `scripts/run_project_step_by_step.py` 的 `DEBUG_VIEWS`：**21 个**锚点指向 `tcp_transport.cpp`（共 38 条）。注意其中一部分 token 早已失效（S5 迁走后 `ReplicaServer::RaftLoop/StartElection/ReplicateOnce/AdvanceCommitLocked/ApplyCommitted` 现为 `RaftNode::*`，脚本找不到时只显示 `文件:?`，不崩）。S9 一并修正"文件 + token"两列；
  - [`48b_readme_code_map.md`](48b_readme_code_map.md) §3.1 主表 / §3.2 刷新命令 / §3.5 三条提示（行号锚点 + 文件路径）；
  - [`36_系统总体结构.md`](../36_系统总体结构.md) §13 文件地图（增加新文件行，`raft_node.h/.cpp`、`tcp_transport.h/.cpp` 的作用行改写为多文件）；
  - 历史文档（11/12/13…/31、talks、interview）**不改**，在各文档索引处统一声明"行号以当时基线为准"（本方案 §5.5 给清单）。
- 全量验证（命令见 §4.10）：Linux `bash scripts/linux/ci.sh`（全量 19 阶段/65 target，约 28–35 min）；Windows 65/65 target 构建 + 跑；四个静态门禁 + `lint_docs.py`；`check_move_only.py` 最终 PASS；拍证据到 `artifacts/ci/readability_p1/final/`。
- 写回填：在 `docs/整合/00_总纲.md` / `48_展示收口方案.md` 的"代码体量/文件结构"处补一行 before→after（可选）。

### 3.12 顺序理由与依赖图

```text
S0 基线/脚本 ── S0b 预格式化（两文件转 clean + 重拍基线）
 ├─ S1 socket ── S2 wire ── S3 ReplicaServer ──(tcp 完成)
 └─ S4 raft 内部头+recovery/apply ── S5 election ── S6 replication/read ── S7 snapshot ──(raft 完成)
                                                                             └─ S8 format 收尾+CMake ── S9 文档+全量
```

- **先还债再搬**：S0b 只动空白/换行（token 不变），把两个 `debt` 文件转 clean，之后所有移动都以"格式化后基线"做逐字等价，且每步 `format_check.sh` 都绿。
- **纯函数/无状态先做**：S1/S2 是平台原语与编解码，没有锁、没有线程、没有成员状态，等价性最容易证明；失败代价最小。
- **启动期单线程其次**：S4 的 recovery/apply 只在启动期或 apply_mutex_ 下执行，并发风险低于选举。
- **时序敏感与写路径最后**：S5→S6→S7 依次是选举、复制、快照，每一步都要求对应 TSan/崩溃矩阵子集先绿再做下一步。
- **tcp 与 raft 两条线可并行**（不同文件、无交叉写），但**最后统一 CMake/文档**，避免两线对 `CMakeLists.txt` 并发写冲突；`format_baseline.txt` 只在 S0b 与 S8 两个时点改。

### 3.13 每步命令模板

```powershell
# Windows（构建目录 build/，MinGW）
cmake --build build -j 8 --target log_replication_test tcp_robustness_test replication_protocol_test `
  symmetric_raft_test chunked_snapshot_test sql_rpc_version_test replica_app_test crash_points_test
.\build\test\log_replication_test.exe --gtest_brief=1
```

```bash
# Linux/WSL（构建目录 build-linux/）
cmake --build build-linux -j16 --target <同上>
./build-linux/test/<target> --gtest_brief=1
python3 scripts/readability/check_move_only.py --baseline artifacts/ci/readability_p1/baseline --only <step>
```

```bash
# 静态门禁（每步，秒级）
bash scripts/linux/verify_dir1.sh --static-only
bash scripts/linux/verify_phase6.sh --static-only
bash scripts/linux/check_layers.sh
python3 scripts/lint_docs.py
```

---

## 4. 测试与门禁

### 4.1 门禁全景（活门禁 vs 历史门禁）

| # | 门禁 | 位置 | 与 P1 的关系 | 期望 |
|---|---|---|---|---|
| G1 | 61 API（65 声明 / 61 兼容） | `scripts/linux/verify_phase6.sh` A2/A3 + `verify_dir1.sh` S3 | `tcp_transport.h` 零 diff → 自动过 | 65/61 逐字 |
| G2 | disk 25 文件 sha256 | `verify_phase6.sh` C1 + `verify_dir1.sh` S4 | 不碰 disk 文件 → 自动过 | 25/25 |
| G3 | wire 常量 | `verify_dir1.sh` S5 | **必须重指路径**（S2 步）；内容不变 | kMagic=0x314C5242、帧版本 3、帧头单处写 |
| G4 | crash matrix（28 点登记 + 7 target + 真崩） | `ci.sh` 2.76 阶段；`crash_points_test.cpp` | 钩子调用点随函数搬，语义不变 | 28 行 / 7 target / POSIX 真崩 PASS |
| G5 | format ratchet | `scripts/linux/format_check.sh` | S0b 预格式化把两个 `debt` 文件转 clean；之后新文件随建随格式化 | ratchet PASS（每步绿） |
| G6 | layer check | `scripts/linux/check_layers.sh` | 新内部头不得 include `replicated_wal.h`/`bustub_replica/*` | ok |
| G7 | CI 接线 | `ci.sh`（TARGETS 65、阶段接入） | **`ci.sh` 零改动**；S5 在 `verify_dir1.sh` 内改一处 | 19 阶段 / 65 target |
| G8 | docs lint | `scripts/lint_docs.py` | 本方案 + 联动文档链接/围栏/符号 | PASS |
| G9 | 覆盖率 | `ci.sh` 8. 阶段（line ≥83.7，new-files ≥80） | 拆分不改代码总量；内部头 inline 行有 ±0.3pp 波动 | `src/replication` ≥83.7% |
| H1 | `scripts/phase5/verify_phase5.py` | 历史快照脚本（Phase 5 S7 终态） | **已脱节**：2026-12-01 实测 **24/45 PASS**（B3 编解码=43≠39、D2/D3 CMake 白名单、I1 TARGETS=46≠65 等），P1 前就不是门禁 | 不修、不跑；只在文档标注"历史快照" |
| H2 | `verify_phase5.sh`（POSIX 3 节点 e2e） | 历史 | 同上 | 不修 |

> **结论**：P1 需要动的门禁**只有 G3 的一行路径**；其余活门禁靠"头文件零 diff + 纯移动 + 不碰 disk"天然保持。

### 4.2 61 API 门禁为什么"头不动就过"（机制级说明）

`verify_phase6.sh` 的 A2/A3 与 `verify_dir1.sh` S3 用同一段 Python：

```python
transport_h = root / "src/include/replication/tcp_transport.h"
def public_section(text):
    start = text.index("class ReplicaServer {") + len("class ReplicaServer {")
    end = text.index("\n private:", start)
    return text[start:end]
# 去注释 → 按 ; / {} 切语句 → 归一化空白 → 逐条比对 artifacts/ci/t16_s6/public_api_61.txt
```

因此：

- P1 不删/不增/不移动 `class ReplicaServer { ... private: ... }` 的任何文本 → `current == baseline` 逐条相等；
- `[[deprecated]]` 属性已被门禁显式忽略（P4a 已知），P1 也不需要动；
- **禁止项**：不要"顺手"把 `#include` 加进 `tcp_transport.h` 的公有段与 `private:` 之间——那会改变 `public_section` 切片（虽然文本上无害，但没必要冒险）。

### 4.3 wire / disk 不变量的证明链

| 层 | 证明 | 强度 |
|---|---|---|
| wire 帧头常量与单处写入 | G3（路径重指后）+ S5g 全 `src/replication/*.cpp` 计数 `frame.PutU32(kMagic);` = 1 | 静态、逐字 |
| 43 个编解码定义（42 codec + `FillAppendEntries`） | `check_move_only.py`：基线 vs 拆分后函数体**逐字等价**（只允许文件位置变） | 最强（文本级） |
| wire 字节行为 | `replication_protocol_test`（10 例，含坏 magic/超长帧/超大 entry 数）、`append_batch_test`（分批边界）、`sql_rpc_version_test`（C6 v1/v2 逐字节一致）、`chunked_snapshot_test`（分块编解码） | 动态、字节级 |
| MsgType 编号 | `wire_codec_internal.h` 只做声明搬迁；编号 1–24 文本不变；`check_move_only` 覆盖 `enum` 无法比较 → 用 `grep -c "k.* = [0-9]*,"` 计数 + 人工 diff | 静态 |
| disk 25 文件 | G2：文件 sha256 与基线逐字节比较；P1 的删改文件清单不包含任何 disk 文件（S0 快照与 final diff 可审计） | 最强（哈希） |
| 语义协议版本 | `version.h` 的 `kReplicationVersion="0.4.0"` / `kProtocolVersion=4` 不动 | G3 附带 |

### 4.4 64/65 target 口径

| 口径 | 数字 | 来源 | P1 的要求 |
|---|---|---|---|
| P0 基线 | 64 target / Linux 19 阶段 / 567 例（561 PASS + 6 SKIP）/ Windows 64/64 构建、514 例（454 PASS + 60 SKIP，其中 54 例 POSIX-only 编译掉） | [`artifacts/p0_final/SUMMARY.md`](../../../artifacts/p0_final/SUMMARY.md)、[`targets64.txt`](../../../artifacts/p0_final/targets64.txt) | 不退化：每个 target 逐字保留 |
| 当前 | `ci.sh` TARGETS = **65**（P1-4 加 `archive_metrics_test`；全量 CI 的 5 套构建配置 base/ASan/TSan/UBSan/Coverage 各跑 65） | `scripts/linux/ci.sh` 第 50 行 | **target 数不变**；不新增测试文件 |
| Windows 65 | **未全量验证过**（P1-4 只跑 quick）；预计 514 + 5（`archive_metrics_test` 5 例）= **~519 例**，实际以实测记录 | [`43`](../43_简历网页联动的面试风险与修改方案.md) §3.3 | P1 顺带补齐这个缺口；**没跑完不写"65 全绿"** |
| Linux 65 | 预计 ~572 例（P0 567 + 5），以实测为准 | 推算 | 同上 |

**验收表述**（避免过度承诺）："本次实测：Linux 65/65 target 通过、阶段 X/19 PASS；Windows 65/65 target 构建 0 error、实测 N 例（PASS/SKIP 见证据）；未验证项不写全绿。"

### 4.5 crash matrix（28 崩溃点）

- 门禁位置：`ci.sh` "2.76 崩溃矩阵门禁"（quick/full 都跑：`kPointStatus` 恰好 28 行、P/F/S/I/A = 6/6/5/7/4、3 个等价点、doc34 五类计数、CI TARGETS 含 7 个 target、`crash_points_test` 用例 ≥28）+ "2.77 真崩"（仅 full，POSIX `fork+_exit(9)`，7 个 target 单独复跑）。
- P1 的触碰点：`InvokeTestHook` 的 14 个调用点随函数搬到 `raft_recovery.cpp`/`raft_apply.cpp`/`raft_snapshot.cpp`/`raft_replication.cpp`（含 Propose）；模板进 `raft_node_internal.h`。**钩子指针仍来自 `RaftDeps::test_hooks`，默认全 `nullptr`**，生产零行为变化（doc33 §1.3 C1 边界：`src/**` 不 include `test/support/crash_point.h`）。
- 验收：S4/S6/S7 各步跑对应崩溃点子集；S9 跑 `crash_points_test`（28 例）与 `crash_matrix_test`；POSIX 真崩阶段只在 Linux full CI。Windows 上这些 target 可能 0 用例（POSIX-only），与 P0 口径一致（60 SKIP）。

### 4.6 sanitizer / 并发 / TSan

| 阶段 | 范围 | P1 关注点 |
|---|---|---|
| TSan | full CI 65 target | 锁序零改动 → 期望 65/65 rc=0、0 `WARNING: ThreadSanitizer`；S3/S5/S6/S7 各步先跑子集 |
| ASan/LSan | full CI 65 target | 平台文件拆分不得引入 double close/use-after-close（`SocketHandle` 的 reset/移动语义不变） |
| UBSan | full CI 65 target | `reinterpret_cast<const char*>`、`Socket` 类型转换在平台文件中需保持原样 |
| Valgrind | full CI（`replication_protocol_test`） | wire 编解码搬到新 TU 后内存行为不变（0 errors / 0 leaks） |

### 4.7 覆盖率口径与预期

- 门禁：`src/replication` 行 ≥ **83.7%**（P0 实测 84.9% = 8534/10050）；P6/P7 新增 8 文件 ≥80%（与 P1 无关）。
- 预期波动：拆分不增删代码逻辑，但**内部头的 inline 函数/变量会以头文件路径进入 lcov**（`replica_server_internal.h` 1 行 inline 变量、`raft_node_internal.h` 模板实例化行、`wire_codec_internal.h` 的 `ByteWriter` 内联方法在调用 TU 可能被计入）。预计 ±0.5pp，**不设新门禁**；若跌破 83.7%，首先检查"是否把未使用代码搬进了头"（本方案正是不导出未使用符号）。
- 不把新文件加进 `NEW_FILES`（`ci.sh` 的 `NEW_FILES` 列表）：避免用拆分文件的口径误判覆盖率，聚合口径以 `src/replication` 为准。

### 4.8 新增"纯移动"证据：`check_move_only.py`

**目的**：把"行为不变"从"我保证"变成"可复现的文本证据"。

**算法**（只读，~200 行 Python）：

1. **抽取定义**：正则 `^(auto|void|bool|int|std::size_t|std::uint64_t|std::uintptr_t)\b` 起头 + 花括号深度归零；key = `Scope::name`（`RaftNode`/`ReplicaServer`/`SocketHandle`）或自由函数名；记录 `(file, start, end, body)`。
2. **归一化**：去行尾空白 → 去 `//`/`/* */` 注释（跳过字符串/字符字面量）→ 折叠空白。支持 `--tokens`（去除全部空白，用于 format 后 V2）。
3. **比较**：
   - 每个基线定义在**当前树全文件集合**中恰有 1 处等价体（平台拆分函数见白名单：允许 2 处，按"去除预处理行的语句多重集"合并比较）；
   - 当前树不得出现**非白名单新增定义**（白名单：`InvokeTestHook` 模板、`tls_server_thread` inline 变量、`ByteWriter` 内联方法、`socket_internal.h` 的 `inline SetNoDelay`）；
   - **锁 token 计数**：每个函数体内 `latch_`/`apply_latch_`/`log_append_latch_`/`apply_mutex_`/`scoped_lock`/`unique_lock`/`lock_guard` 出现次数与基线相等；
   - **引用计数**：每个基线函数名在全树的"定义外出现次数"（调用点）与基线相等（允许 `using` 行导致的 +N：`using` 行本身不算调用；`&FillAppendEntries` 仍在 ctor 计 1）。
4. **输出**：`PASS: definitions 144→144 (matched 144), new_whitelisted 4, body_diff 0`；FAIL 时打印 `func/file/首个差异行`。

**允许差异白名单（6 类）**：

| 编号 | 差异 | 例子 |
|---|---|---|
| D1 | 文件头/include 块重排（各 TU 各自 include） | `#include "replication/tcp_transport.h"` 从 1 处变 3 处 |
| D2 | 匿名命名空间 → `tcp_internal`/`raft_internal` 包裹 | 定义外层多一层 `namespace` |
| D3 | 平台 `#ifdef` 双分支拆到两个文件（8 个函数：4 个整份两平台实现 + 4 个分支拆分） | `SetSocketTimeouts`/`ConnectSocket`/`ShutdownSocket`/`WaitReadable`/`CloseSocket`/`RecvAll`/`SendAll`/`EnsureWinsock` |
| D4 | 单 TU 专用符号留在新文件匿名空间（位置变、内容不变） | `ByteReader`、`ConstantTimeEquals`、`kMagic` 等 |
| D5 | `tls_server_thread` → `inline thread_local`；`InvokeTestHook` → 模板头 | 2 个符号 |
| D6 | 同文件内函数定义顺序不变；跨文件顺序不比较 | — |

> 该脚本**不进 CI**（P1 保持 ci.sh 零改动）；作为 S0b–S9 每步的本地证据，最终把输出与 `SHA256SUMS` 一起放 `artifacts/ci/readability_p1/`。若作者希望长期门禁，可作为 P2 的新阶段接入（成本 ~0.5 h）。

### 4.9 每步最小验证矩阵

| 步骤 | Windows 代表 target | WSL 代表 target | TSan | 静态门禁 | 等价脚本 |
|---|---|---|---|---|---|
| S0 | 无（基线） | `ci.sh --quick` 基线 | — | G1/G2/G3/G6/G8 | 自检 PASS |
| **S0b format** | **重建 6 个代表 target** | 同左 + `ci.sh --quick` | — | **G5**/G1/G2/G3 | **--tokens 两文件** |
| S1 socket | `log_replication_test`/`tcp_robustness_test` | 同左 + `replication_protocol_test` | — | G6/G8 | --only socket |
| S2 wire | `replication_protocol_test`/`sql_rpc_version_test` | 同左 + `append_batch_test`/`chunked_snapshot_test` | — | **G3（重指后）**/G8 | --only codec |
| S3 server | `s4_lifecycle_regression_test`/`replica_app_test` | 同左 + `metrics_test`/`symmetric_raft_test` | `s4_lifecycle_regression_test` | G1/G6/G8 | 全量 tcp |
| S4 recovery | `crash_points_test`/`log_recovery_test` | 同左 + `recovery_determinism_test`/`compaction_test` | — | G4/G8 | --only raft-persist |
| S5 election | `election_test`/`prevote_test` | 同左 + `partition_test`/`term_vote_lease_safety_test` | `election_test`/`prevote_test` | G4/G8 | --only raft-election |
| S6 replication | `log_replication_test`/`raft_p0_regression_test` | 同左 + `crash_points_test`/`query_read_index_test`/`dst_test` | 3 并发 target ×5 | G4/G8 | 全量 raft |
| S7 snapshot | `snapshot_test`/`chunked_snapshot_test` | 同左 + `snapshot_atomicity_test`/`install_atomicity_test` | `chunked_snapshot_test` | G4/G8 | 全量 |
| S8 CMake/format | 重建 6 个代表 target | 同左 | — | **G5**/G1/G2/G3 | --tokens 全量 |
| S9 final | **65/65 全量构建 + 跑** | **`ci.sh` 全量 19 阶段** | full CI | G1–G9 | 全量 PASS |

### 4.10 最终验收命令（可复制）

```bash
# S0b 预格式化（一次性；之后 format 阶段应持续绿）
bash scripts/linux/install_clang_format.sh
clang-format -i src/replication/tcp_transport.cpp src/replication/raft_node.cpp
python3 scripts/readability/check_move_only.py --tokens \
  --baseline artifacts/ci/readability_p1/baseline_original        # 纯格式自证（格式前）
bash scripts/linux/format_check.sh --files src/replication/tcp_transport.cpp src/replication/raft_node.cpp
bash scripts/linux/format_check.sh --update-baseline                # debt 91 -> 89（只收紧）
bash scripts/linux/ci.sh --quick                                    # 行为不变

# Linux/WSL 全量（65 target / 19 阶段 / 含 ASan/TSan/UBSan/Valgrind/coverage/format/静态门禁）
cd /mnt/c/Users/Administrator/Desktop/bustub-master   # WSL 路径
bash scripts/linux/ci.sh

# 静态门禁（秒级，可单独先跑）
bash scripts/linux/verify_dir1.sh --static-only
bash scripts/linux/verify_phase6.sh --static-only
bash scripts/linux/check_layers.sh
python3 scripts/lint_docs.py
bash scripts/linux/format_check.sh

# 纯移动证据（每步 + 最终）
python3 scripts/readability/check_move_only.py \
  --baseline artifacts/ci/readability_p1/baseline \
  --report artifacts/ci/readability_p1/final/move_only.txt
```

```powershell
# Windows 65/65 构建 + 跑（参考 artifacts/p0_final/run_windows_verify.sh 的 PATH/TEMP 隔离做法）
$CMAKE = "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
& $CMAKE -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
& $CMAKE --build build -j 8 --target (Get-Content artifacts/p0_final/targets64.txt) archive_metrics_test  # 64 + 1 = 当前 65
# 逐个 run：.\build\test\<target>.exe --gtest_brief=1（每进程独立 TEMP，参考 P0 脚本）
```

---

## 5. 风险与回滚

### 5.1 风险表

| # | 风险 | 等级 | 触发条件 | 缓解/证据 | 验收 |
|---|---|---|---|---|---|
| R1 | **format ratchet 被迫还债**：`tcp_transport.cpp`/`raft_node.cpp` 是 `debt` 条目，内容一改就必须 clang-format 干净 | **高（概率 100%，已用 S0b 前置化）** | S0b 之后每次改这两个文件 | **S0b 预格式化**（格式 diff 与移动 diff 分离）+ 新文件随建随 `clang-format -i`；`--update-baseline` 只做"收紧"（debt→clean、新增登记），不把仍是 debt 的文件重登记 | G5 从 S0b 起每步 PASS；`format_baseline.txt` 有可审计 diff（debt 91→89） |
| R2 | `tls_server_thread` 跨 TU 后失效（两个 TU 各一份变量 → 生命周期自调用检测失效） | **高（设计错误则回归）** | S3 拆 ReplicaServer | `inline thread_local` 放 `replica_server_internal.h`；两 TU 都用 `using tcp_internal::tls_server_thread;` | `s4_lifecycle_regression_test` 绿（含 worker 线程调 `Shutdown` 被拒用例） |
| R3 | 匿名命名空间符号导出后与 `http_server.cpp` 等文件同名符号混淆/冲突 | 中 | S1/S2 导出 socket/wire 名字 | 放 `tcp_internal` 子命名空间（限定名 + 显式 `using`）；`http_server.cpp` 不 include 内部头 | 编译通过 + `check_layers.sh` |
| R4 | 锁序/临界区被"顺手"改动（F1–F7、E1/E2） | **中→高影响** | S4–S7 移动锁相关函数 | 纯移动 + `check_move_only` 锁 token 计数 + TSan | 锁 token 逐函数相等；TSan 65/65 0 race |
| R5 | 崩溃点钩子调用点丢失/重复（28 点登记不变但行为变了） | 中 | S4/S6/S7 | `InvokeTestHook` 14 处调用计数对比；`crash_points_test` 28 例 | G4 全绿 |
| R6 | Windows 分支腐烂（`socket_win32.cpp` 在 Linux 不编译，只有 Windows CI 能发现） | 中 | S1 拆分后长期只跑 Linux | S1/S9 强制 Windows 构建 + 跑 65 target；`socket_win32.cpp` 保持"可读、可编译"的最小实现 | Windows 65/65 构建 0 error |
| R7 | 文档/脚本行号锚点漂移（48b、36、VS-Code 手册、教学脚本） | 低 | 全部 | S9 统一更新"当前文档"；历史文档不改并声明"快照" | `lint_docs.py` PASS；教学脚本 token 全部找到 |
| R8 | 历史门禁 `verify_phase5.py` 更红（B1–B4 引用旧路径） | 低（已红） | S2 后 | P1 明确不修（§4.1 H1）；在文档标注"历史快照" | 不把其失败算 P1 失败 |
| R9 | 覆盖率轻微波动跌破 83.7% | 低 | S9 full CI | 内部头只导出接口需要的符号、不搬未使用代码（`ByteReader`/帧常量不导出）；必要时用 `LCOV_EXCL_*` **不采纳**（doc31 口径：不排除文件） | G9 PASS |
| R10 | 编译时间/增量构建退化 | 低 | 全部 | 总代码量不变；TU 数 +11，增量编译更细；clean build 预计 +5–8% | 记录 S9 构建耗时对比 |

### 5.2 锁序专项（最需要 review 的部分）

- **契约冻结**：`tcp_transport.h` 顶部 C15-2 锁序表、`raft_node.h` 字段注释（`latch_`/`apply_latch_`/`log_append_latch_`/`apply_mutex_`）**一个字不改**；[`15_Raft锁序与线程契约.md`](../15_Raft锁序与线程契约.md) 是判据。
- **禁止边**（搬文件不得改变任何一边）：F1 `latch_→apply_latch_`、F2 `latch_→log_append_latch_`、F3 `latch_→snapshot 锁`、F4 `latch_→StateMachineHost 锁`、F5 `latch_→locks_[i]`、F6 service 锁→另一 service 锁、F7 双持 `locks_[i]`。
- **例外保持**：E1 `PersistHardStateLocked()` 的 hard-state fsync 在 `latch_` 内；E2 `Propose`/`StartElection` 在 `log_append_latch_` 内等 WAL 组提交。**搬 `raft_recovery.cpp` / `raft_election.cpp` 时这两处必须原样**。
- **机器检查**：`check_move_only.py` 对每个函数数 7 类锁 token（见 §4.8），数量不等即 FAIL；S3/S5/S6/S7 每步跑对应 TSan 子集。

### 5.3 匿名命名空间 / 静态函数 / 静态变量专项

| 符号 | 现状 | P1 处理 | 风险 |
|---|---|---|---|
| `tcp_transport.cpp` 匿名空间（1127 行） | 平台原语/wire/`tls_server_thread` 混在一起 | 拆为：socket 内部头（跨 TU）/ wire 内部头（跨 TU）/ 单 TU 专用留新文件匿名空间 / `tls_server_thread` inline 头 | 导出过多会扩大 ODR 面；导出过少编译错。用"≥2 TU 使用才进头"规则 |
| `tls_server_thread`（TU 级 `thread_local`） | 匿名空间定义 | `inline thread_local` 进 `replica_server_internal.h` | **最容易错**：若两个 TU 各定义一份，`Stop/Shutdown` 的线程归属检测只在部分路径生效 |
| `static thread_local std::mt19937 rng`（`ResetElectionDeadline` 内） | 函数级静态 | **随函数留在 `raft_node.cpp`**（纯函数不搬） | 若误搬/复制 → 两个 RNG、选举超时分布变化（时序 flake） |
| `ByteReader`、`ConstantTimeEquals`、`kMagic` 等 | 匿名空间 | 留在各自新文件的匿名空间（`ByteReader`/`kMagic` 在 `wire_codec.cpp`，`ConstantTimeEquals` 在 `replica_server_serve.cpp`） | 不能为了"少一个 using"把它们导出——否则 ODR/命名面变大 |
| `EnsureWinsock` 的 `static bool initialized` lambda | 平台文件内 | 保留在 `socket_win32.cpp` | 进程级只初始化一次语义不变 |
| `InvokeTestHook` 模板 | 匿名空间 | `raft_node_internal.h` + 3 TU `using` | 模板在头里必须 `inline`；不得 include `test/support/crash_point.h` |

### 5.4 Windows 专项

- `socket_win32.cpp` 只在 Windows 编译：**它必须是"可独立编译的完整实现"**，不能在 Linux CI 里腐烂；S9 的 Windows 65/65 构建是唯一发现手段，**S1 起每步都要 Windows 代表 target 编译**。
- winsock 包含顺序：`winsock2.h` 必须在任何 `windows.h` 之前；本层各 TU 不 include `windows.h`，`socket_internal.h` 里第一个平台 include 就是 winsock。
- `#pragma comment(lib, "ws2_32.lib")` 只放 `socket_win32.cpp`；`src/CMakeLists.txt` 的 `WIN32 → ws2_32` 链接保持不变。
- Windows 专属 API 差异（`SOCKET` vs `int`、`SO_RCVTIMEO` 用 `DWORD`、`select`、`ioctlsocket`、`closesocket`）全部锁在平台文件内，内部头只暴露 `Socket` 别名 + 函数。
- 平台用例差异：P0 口径 Windows 514 例中 60 SKIP / 8 个 0 用例 target（POSIX-only 编译掉）；P1 不新增/不减少平台跳过，验收时与 P0 口径对比（65 target 下预计 +5 例）。

### 5.5 已知会失效或需重指的门禁/脚本/文档

| 对象 | 现状 | P1 处理 |
|---|---|---|
| `scripts/linux/verify_dir1.sh` S5（wire 常量） | 硬编码 `src/replication/tcp_transport.cpp` | **S2 步重指** `wire_codec.cpp`（一行 + 注释） |
| `scripts/phase5/verify_phase5.py` B1–B4 | 历史快照；当前已 24/45 PASS | **不修**，文档标注"历史" |
| `scripts/run_project_step_by_step.py` `DEBUG_VIEWS` | 21 个 `(标签, 文件, token)` 指向 `tcp_transport.cpp`；其中 5 个 token 因 S5 迁移已失效（现属 `RaftNode::*`） | S9 同时更新 file 与 token（函数名/所属类变了），失效锚点顺带修正 |
| [`48b_readme_code_map.md`](48b_readme_code_map.md) | §3.1 表内行号/路径、§3.2 刷新命令、§3.5 "不要顺序通读 2777 行" | S9 更新为"文件+函数名"为主、行号为 2026-12-01 锚点 |
| [`36_系统总体结构.md`](../36_系统总体结构.md) §13 | 文件地图只列 `raft_node.h/.cpp`、`tcp_transport.h/.cpp` | S9 增加新文件行 |
| `docs/VS-Code调试操作手册.md`、`docs/调试指南-观察函数内部.md`、`docs/逐行运行项目脚本说明.md`、`docs/代码阅读地图.md` | 含历史行号（部分已过时，如 3086/1952 行） | 可选：只修"文件路径"级引用，行号统一声明"以当前文件为准" |
| `docs/整合/11–31`、talks、interview | 历史快照 | **不改**；在 48b/README 层面加一句"历史文档行号以当时基线为准" |

### 5.6 回滚方案（无 `.git` 的手工快照）

- **单步回滚**：还原该步 `before/` 的 3–5 个文件（两个旧 `.cpp`、`CMakeLists.txt`、`verify_dir1.sh`（S2）、`format_baseline.txt`（S0b/S8））→ 删除该步 `after/` 新增文件 → `cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo`（源列表变化必须 reconfigure）→ 跑该步验证子集。
- **全局回滚（回到 P1 动手前）**：用 `artifacts/ci/readability_p1/baseline_original/` 的 8 个文件覆盖（**原始未格式化版本**，即真正的前置状态）→ 删除 15 个新增文件 → reconfigure → `ci.sh --quick` + 两个静态门禁，确认回到基线。
- **回滚演练**：S0 完成时做一次"清单级 dry-run"（检查 baseline 覆盖 S1–S9 会改的每个文件 + 每个新增文件都被 `STEPS.md` 登记），不改树；与 doc33 的"C0 回滚 dry-run 66/66"同法。
- **每步记录**：`artifacts/ci/readability_p1/STEPS.md` 一行一步，字段为：步骤号 / 日期 / 新增文件 / 修改文件 / 门禁结果 / before-after sha256。

---

## 6. 估时与验收

### 6.1 估时（净人时，不含等待 CI 的挂机时间）

| 步骤 | 内容 | 估时 | 风险缓冲 |
|---|---|---:|---:|
| S0 | 基线快照 + `check_move_only.py` + 基线 quick CI | 2 h | +0.5 |
| **S0b** | **预格式化两个目标 `.cpp` + 纯格式自证 + ratchet 收紧 + 重拍基线** | **1.5 h** | +0.5 |
| S1 | socket 层（3 文件 + CMake 条件 + 10 处 using） | 2 h | +0.5 |
| S2 | wire codec（2 文件 + 25 处 using + S5 重指） | 3 h | +0.5 |
| S3 | ReplicaServer 两文件 + tls 变量 | 3 h | +1 |
| S4 | raft 内部头 + recovery/apply | 3 h | +0.5 |
| S5 | election | 3 h | +1 |
| S6 | replication + read | 4 h | +1 |
| S7 | snapshot | 2.5 h | +0.5 |
| S8 | format 收尾 + CMake 整理 + token 复验 | 2 h | +0.5 |
| S9 | 文档/脚本联动 + Linux 全量 + Windows 全量 + 证据归档 | 4 h | +1.5 |
| **合计** | | **30 h** | **+8 h = 38 h 上限** |
| **结论** | | **28–34 人时（AI 辅助实际 2 个工作日）** | 若只做降级方案 B（§6.3）：~11 h |

> 等待时间：Linux 全量 CI ≈ 28–35 min × 1–2 次；Windows 65 target 构建 ≈ 3–5 min + 跑 ≈ 5–10 min × 2；ASan/TSan/UBSan/coverage 已包含在 full CI 内。

### 6.2 硬验收清单（12 条，逐条给判据）

| # | 验收项 | 判据 | 证据 |
|---|---|---|---|
| A1 | 61 API 不变 | `verify_phase6.sh --static-only` A2/A3 PASS（65 声明 / 61 兼容，逐字） | 门禁输出 + `tcp_transport.h` sha256 与基线相同 |
| A2 | wire 不变 | `verify_dir1.sh --static-only` S5 PASS（重指后）+ `check_move_only.py` 43 个编解码定义逐字等价 + `replication_protocol_test` 全绿 | 门禁输出 + 等价报告 |
| A3 | disk 不变 | `verify_phase6.sh` C1（25/25 sha256）+ P1 改动清单不含任何 disk 文件 | 门禁输出 + 文件清单 diff |
| A4 | 行为不变 | Linux 65/65 target、19/19 阶段 PASS；Windows 65/65 构建 0 error + 实测用例数记录 | `artifacts/ci/readability_p1/final/` 日志 |
| A5 | 崩溃矩阵不变 | 28 点登记/7 target/真崩阶段 PASS；`InvokeTestHook` 14 处调用计数不变 | `crash matrix gate` 输出 |
| A6 | 锁序不变 | TSan 65/65 0 race；`check_move_only` 锁 token 逐函数相等 | TSan 日志 + 等价报告 |
| A7 | format 门禁 | `format_check.sh` ratchet PASS；新文件全部 clean；两个旧文件已在 S0b 转 clean（debt 91→89） | 门禁输出 + baseline diff + S0b 纯格式自证 |
| A8 | 可读性达标 | tcp 主文件 ≤800（实测 ~740）、raft 单文件 ≤550（实测 ~530）；每个新文件头有一句职责；目录树与 §2.1 一致 | `wc -l` 表 |
| A9 | 纯移动证据 | `check_move_only.py` PASS：基线 240 个定义 1:1，非白名单新增定义 0，body_diff=0（白名单差异 6 类见 §4.8） | `move_only.txt` |
| A10 | 门禁重指最小化 | 活门禁只改 `verify_dir1.sh` S5 一处路径；`ci.sh` 零改动 | `git` 无 → `STEPS.md` 文件清单 |
| A11 | 文档/脚本联动 | `lint_docs.py` PASS；教学脚本 38 个锚点全部可定位（21 个 tcp 锚点重指新文件、5 个失效 token 修正）；48b/36 已更新 | lint 输出 + 脚本 dry-run |
| A12 | 可回滚 | 全局回滚清单校验通过（文件存在 + 哈希匹配 + 回滚后 quick CI PASS 方案已演练） | `artifacts/ci/readability_p1/STEPS.md` |

### 6.3 失败处置与降级方案

| 情况 | 处置 |
|---|---|
| S1/S2 顺手就卡住（平台/命名空间） | 停在此处最坏也已完成"wire 编解码出大文件"的收益（~40% 行数），可发布"P1a" |
| S6 写路径某 target 红且 30 min 内定位不了 | 回滚 S6，把 `raft_replication.cpp` 拆成两半（`raft_replication.cpp` + `raft_propose.cpp`）再试；或把 `Propose` 暂留 `raft_node.cpp`（接受该文件 ~630 行） |
| S0b 的"纯格式自证"FAIL（工具版本不对/文件混排） | 用 `install_clang_format.sh` 重装 19.1.5 后重跑 `check_move_only.py --tokens`；仍 FAIL 则回滚 S0b（§5.6），改用"S8 后置格式化"兜底（代价：S1–S7 期间 CI format 阶段红，需在 STEPS.md 记录） |
| Windows 65 全量超时 | 只做 65 target 构建 + 关键 12 个 target 跑；其余 target 标注"仅构建、未运行"，如实写口径 |
| 作者时间不足 | 采用**降级方案 B**：只做 S0 + S0b + S1–S2（预格式化 + socket + wire 拆分），tcp 从 2777 → ~1800，raft 不动；收益约为完整方案的 40%，成本 ~11 h |

### 6.4 明确不做（防范围蔓延）

- 不在 P1 拆函数（`ServeConnection` 266 行、`RecoverFromWal` 216 行、`StartElection` 198 行等**保持原样**）——函数内拆分是 P2 的"函数长度门禁"议题。
- 不改 `RaftDeps`/`RaftTestHooks`/`friend`/错误类型/legacy `replicated_wal`（P2）。
- 不新增 gtest、不改现有测试、不改 `ci.sh` TARGETS。
- 不改 `tcp_transport.h` / `raft_node.h` / `version.h` / `raft_messages.h` / `client_messages.h`。
- 不为了行数好看做"空行压缩"（会污染 diff、破坏行号对照）。
- 不在 P1 顺手清理注释里的阶段号（`S5a`/`S6`/`C15` 等留在 body 内，P2 统一处理；新文件头按 doc44 写）。

### 6.5 交接给 P2（49c）的清单

| 交接项 | P1 后状态 |
|---|---|
| 文件布局 | 11 个 `.cpp` + 4 个内部头（§2.1），路径稳定 |
| `RaftDeps`/`RaftTestHooks` | 仍在 `raft_node.h` 原位置，未拆 |
| `friend ProbeReplicaServer` | 仍在 `tcp_transport.h` 私有段 + `readiness.cpp` 定义 |
| format 债范围划分 | **P1 独占** `raft_node.cpp`/`tcp_transport.cpp` 的预格式化（S0b，debt 91→89）；**P2（49c）只处理其余 8 个 debt 文件**（`raft_node.h`/`tcp_transport.h`/`readiness.h`/`snapshot_store.*`/`replicated_wal.h`/两个测试），两份清单不重叠 |
| 可用的"纯移动"脚本 | `scripts/readability/check_move_only.py`（可改造为 CI 门禁） |
| format 债 | 两旧文件已 clean、新文件 clean，`format_baseline.txt` 已收紧 |
| 函数长度/命名门禁 | 尚未做（`ServeConnection` 等仍超长） |
| 建议 P2 顺序 | 先补"函数长度/命名"门禁（低风险）→ 再收敛 `RaftDeps`/探针（中风险）→ 最后统一错误类型 / legacy 退场（高风险） |

---

## 附录 A：现状函数全清单（行号 = 2026-12-01 基线，含迁移目标）

### A.1 `src/replication/tcp_transport.cpp`（144 个定义）

| 目标文件 | 行范围 | 函数（@起始行） |
|---|---|---|
| `socket_posix.cpp` / `socket_win32.cpp` | 57–271 | 平台两套：`CloseSocket` 62/95、`RecvAll` 63/96、`SendAll` 74/110、`EnsureWinsock` 85/125；共享：`SetSocketTimeouts` 138、`SetNoDelay` 169、`ConnectSocket` 175、`ShutdownSocket` 248、`WaitReadable` 257 |
| `wire_codec.cpp` | 272–1170 | `WriteFrame` 448、`ReadFrame` 463、`EncodeAppendRequest` 492、`DecodeAppendRequest` 514、`ConstantTimeEquals` 552（→ serve 文件）、`FillAppendEntries` 563、`EncodeAppendReply` 587、`DecodeAppendReply` 596、`EncodeSnapshotRequest` 607、`DecodeSnapshotRequest` 626、`EncodeSnapshotReply` 654、`DecodeSnapshotReply` 659、`EncodeSnapshotChunk` 669、`DecodeSnapshotChunk` 687、`EncodeSnapshotChunkReply` 707、`DecodeSnapshotChunkReply` 714、`EncodeQuery` 727、`DecodeQuery` 735、`EncodeQueryReply` 748、`DecodeQueryReply` 760、`EncodePeerFaults` 779、`DecodePeerFaults` 786、`EncodePeerFaultsReply` 797、`DecodePeerFaultsReply` 802、`EncodeAuth` 812、`DecodeAuth` 817、`EncodeTakeSnapshotReply` 831、`DecodeTakeSnapshotReply` 838、`EncodeProtocolHello` 868、`DecodeProtocolHello` 873、`EncodeProtocolReply` 881、`DecodeProtocolReply` 892、`EncodeSqlRequest` 908、`DecodeSqlRequest` 933、`EncodeSqlReply` 985、`DecodeSqlReply` 1014、`EncodePropose` 1066、`DecodePropose` 1072、`EncodeProposeReply` 1090、`DecodeProposeReply` 1097、`EncodeReplicaStats` 1108、`DecodeReplicaStats` 1120、`EncodeRequestVote` 1138、`DecodeRequestVote` 1146、`EncodeRequestVoteReply` 1157、`DecodeRequestVoteReply` 1162 |
| `replica_server_internal.h` | 1176–1181 | `tls_server_thread`（变量） |
| `tcp_transport.cpp`（留） | 1184–1212 | `SocketHandle::~SocketHandle` 1189、`SocketHandle::SocketHandle` 1191、`operator=` 1193、`Release` 1200、`Reset` 1206 |
| `replica_server.cpp` | 1213–1807 | `ReplicaServer` ctor 1217、dtor 1285、`Start` 1291、`Stop` 1345、`WarnSetterAfterStart` 1400、`ConnectionCount` 1416、`RecoverFromWal` 1423、`LoadHardState` 1426、`SetWalStorage` 1428、`SetWalFile` 1451、`CompactWal` 1460、`WalFsyncCount` 1463、`SetSnapshotStore` 1465、`SetStateMachine` 1476、`TakeSnapshot` 1487、`HandleSql` 1489、`LastApplied` 1519、`CurrentTermCommitted` 1521、`SnapshotIndex` 1523、`SnapshotBytes` 1525、`LoadSnapshotForSend` 1527、`SendSnapshotToPeer` 1532、`InstallSnapshotChunk` 1534、`InstallSnapshot` 1551、`SetMetrics` 1555、`PeerMatchIndex` 1646、`PeerNextIndex` 1648、`PeerLastAckSeconds` 1650、`SetClusterPorts` 1652、`SetTransport` 1657、`SetAuthToken` 1666、`SetLeaseReadEnabled` 1673、`SetLeaseDurationMs` 1678、`SetMaxClockDriftMs` 1683、`LeaseValid` 1688、`StartRaft` 1692、`StopRaft` 1694、`Shutdown` 1696、`GetRole` 1721、`LeaderId` 1723、`Propose` 1729、`Query` 1733、`Vote` 1740、`SetPeerFaults` 1744、`Stats` 1760、`ReapWorkers` 1779、`LogSize` 1793、`InMemoryLogSize` 1795、`CommitIndex` 1797、`Term` 1799 |
| `replica_server_serve.cpp` | 1808–2119 | `Apply` 1804、`ServeLoop` 1808、`ServeConnection` 1854 |
| `tcp_transport.cpp`（留） | 2120–2777 | `TcpTransport` ctor 2124、`RpcScope::~RpcScope` 2137、`RpcCalls` 2142、`RpcErrors` 2147、`RpcCallsCounter` 2152、`RpcErrorsCounter` 2157、`RpcLatency` 2162、`RecordRpc` 2167、`SetNetworkFaults` 2180、`ClearNetworkFaults` 2188、`ShouldDrop` 2193、`SetPeerAddress` 2220、`Connect` 2228、`EnsureSqlProtocolVersion` 2273、`Warmup` 2338、`Propose` 2345、`Query` 2384、`SetPeerFaults` 2420、`InstallSnapshot` 2456、`InstallSnapshotChunk` 2495、`RequestVote` 2535、`TakeSnapshot` 2573、`SqlQuery` 2607、`QueryStats` 2665、`QueryStatus` 2699、`Probe` 2713、`SendAppendEntries` 2731 |

### A.2 `src/replication/raft_node.cpp`（96 个定义）

| 目标文件 | 函数（@起始行） |
|---|---|
| `raft_node_internal.h` | `InvokeTestHook` 模板 50–55 |
| `raft_node.cpp`（留） | ctor 63/66、`State` 68/70、`Log` 72/74、`Deps` 76/78、`CommitIndex` 80、`LastApplied` 85、`NextIndex` 90、`MatchIndex` 92、`LastAck` 94、`SetCommitIndex` 98、`SetLastApplied` 100、`SetClusterSize` 102、`QuorumSize` 114、`HasQuorum` 120、`QuorumAckedInCurrentTermLocked` 124、`LeaseConfigSafeLocked` 131、`RevalidateLeaseLocked` 143、`InvalidateLeaseLocked` 156、`GetRole` 158、`LeaderId` 163、`Term` 168、`LogSize` 173、`InMemoryLogSize` 178、`CurrentTermCommitted` 183、`SetClusterPorts` 190、`SetHeartbeatMs` 201、`SetElectionTimeoutMs` 207、`SetLeaseReadEnabled` 213、`SetLeaseDurationMs` 234、`SetMaxClockDriftMs` 240、`LeaseValid` 246、`LeaseValidLocked` 253、`PeerMatchIndex` 274、`PeerNextIndex` 282、`PeerLastAckSeconds` 290、`SetNodeId` 305、`NodeId` 310、`MonotonicNow` 315、`Latch` 1948、`ApplyLatch` 1950、`ApplyMutex` 1952、`ClusterSize` 1970、`PersistErrors` 2067、`ApplyErrors` 2069、`WalBaseIndex` 2071、`LeaseReads` 2073、`LeaseFallbacks` 2075、`MetricRefs` 2077、`ClusterPorts` 2095、`FollowerLagEntries` 2101、`Transport` 2109、`SetTransportLocked` 2111、`MajorityIndex` 2117、`AdvanceCommitIndex` 2134、`ResetElectionDeadline` 2152 |
| `raft_recovery.cpp` | `PersistTermVoteLocked` 323、`PersistHardStateLocked` 346、`LoadHardState` 356、`CompactWal` 369、`WalFsyncCount` 389、`RecoverFromWal` 393、`RecoveryDiag` 610、`FailRecovery` 615、`FinishRecovery` 625 |
| `raft_apply.cpp` | `ApplyCommitted` 637 |
| `raft_snapshot.cpp` | `InstallSnapshot` 723、`SnapshotTermAt` 1954、`SnapshotBaseIndex` 1960、`CompactRaftLog` 1965、`OnHigherTerm` 1975、`OnSnapshotSent` 1986、`AdoptLeader` 1995、`InstallBase` 2013、`FenceInstall` 2043、`InstallFenced` 2058、`InstallFenceReason` 2062 |
| `raft_election.cpp` | `ResetElectionDeadlineLocked` 802、`BecomeFollowerLocked` 848、`StepDownLocked` 860、`BecomeCandidateLocked` 897、`Vote` 921、`StartRaft` 1211、`RaftStarted` 1237、`StopRaft` 1239、`RaftLoop` 1259、`StartElection` 1312 |
| `raft_replication.cpp` | `MajorityIndexLocked` 808、`AdvanceCommitLocked` 817、`AppendEntries` 1002、`ReplicateOnce` 1511、`Propose` 1631 |
| `raft_read.cpp` | `Query` 1788 |

---

## 附录 B：迁移映射速查（新文件 → 原文件行范围）

| 新文件 | 来源 | 原行范围 | 函数数 | 预计行数 |
|---|---|---|---:|---:|
| `socket_internal.h` | 新增（从 57–271 抽接口） | — | — | ~90 |
| `socket_posix.cpp` | `tcp_transport.cpp` | 57–271 的 POSIX 分支 | 8 | ~105 |
| `socket_win32.cpp` | `tcp_transport.cpp` | 57–271 的 Win32 分支 | 8 | ~105 |
| `wire_codec_internal.h` | 新增（从 272–1183 抽接口） | — | — | ~120 |
| `wire_codec.cpp` | `tcp_transport.cpp` | 272–1183 的正文 | 42（+WriteFrame/ReadFrame/FillAppendEntries/ConstantTimeEquals） | ~680 |
| `replica_server_internal.h` | 新增（1176–1181） | — | — | ~15 |
| `replica_server.cpp` | `tcp_transport.cpp` | 1213–1807 | 50 | ~500 |
| `replica_server_serve.cpp` | `tcp_transport.cpp` | 1808–2119 + `ConstantTimeEquals`(552) | 4 | ~350 |
| `tcp_transport.cpp` | 保留 | 1184–1212 + 2120–2777 | 32 | ~740 |
| `raft_node_internal.h` | 新增（43–56） | — | 1 | ~20 |
| `raft_node.cpp` | 保留 | 58–321、1948–1952、1970–1973、2067–2112、2113–2166 | ~59 | ~470 |
| `raft_election.cpp` | `raft_node.cpp` | 802–806、848–999、1205–1309、1312–1509 | 10 | ~465 |
| `raft_replication.cpp` | `raft_node.cpp` | 808–827、1002–1203、1511–1786 | 5 | ~530 |
| `raft_apply.cpp` | `raft_node.cpp` | 637–721 | 1 | ~120 |
| `raft_read.cpp` | `raft_node.cpp` | 1788–1940 | 1 | ~190 |
| `raft_snapshot.cpp` | `raft_node.cpp` | 723–800、1954–2065 | 11 | ~310 |
| `raft_recovery.cpp` | `raft_node.cpp` | 323–391、393–634 | 9 | ~340 |

---

## 附录 C：本文证据与只读实测命令（2026-12-01 工作区）

### C.1 本次规划阶段实际执行的只读检查

```bash
# 行数基线
wc -l src/replication/tcp_transport.cpp src/replication/raft_node.cpp
#   -> 2777 / 2167

# 顶层函数 outline（正则 + 花括号配对，只读脚本；输出 144 / 96 个定义）
python3 <临时脚本>            # 见 C.3；输出与附录 A 一致

# 最大函数 Top10
# tcp: ServeConnection 266 / SetMetrics 89 / EnsureSqlProtocolVersion 64 / ConnectSocket 61 / SqlQuery 57 ...
# raft: RecoverFromWal 216 / AppendEntries 202 / StartElection 198 / Propose 156 / Query 153 ...

# 门禁脚本关键约束（原文读取，未执行写操作）
grep -n "public_api_61\|private:" scripts/linux/verify_phase6.sh   # 61 API 切片逻辑
grep -n "kMagic\|kProtocolVersion" scripts/linux/verify_dir1.sh     # S5 wire 常量路径硬编码
grep -n "TARGETS=\|COV_LINE_GATE\|NEW_FILES=" scripts/linux/ci.sh    # TARGETS / 阶段 / coverage 口径
cat artifacts/ci/p5_s1_baseline/wire_constants.txt   # wire 基线
cat artifacts/ci/t16_s6/public_api_61.txt            # 61 API 基线（65 条）

# 历史门禁现状（只读，证明其已脱节）
python3 scripts/phase5/verify_phase5.py .
#   -> 24/45 PASS（B3 codec=43、D2/D3 CMake、I1 TARGETS=46、K1-K3 等）
```

### C.2 引用的关键证据文件

| 文件 | 用途 |
|---|---|
| [`artifacts/ci/t16_s6/public_api_61.txt`](../../../artifacts/ci/t16_s6/public_api_61.txt) | 61 API 冻结基线（65 条，P1 逐字保持） |
| [`artifacts/ci/p5_s1_baseline/wire_constants.txt`](../../../artifacts/ci/p5_s1_baseline/wire_constants.txt) | wire 帧常量与单处写入基线 |
| [`artifacts/ci/p5_s1_baseline/disk_format.sha256`](../../../artifacts/ci/p5_s1_baseline/disk_format.sha256) | disk 25 文件 sha256 |
| [`artifacts/p0_final/targets64.txt`](../../../artifacts/p0_final/targets64.txt) | P0 的 64 target 清单 |
| [`artifacts/p0_final/SUMMARY.md`](../../../artifacts/p0_final/SUMMARY.md) | P0 全量验证数字（19 阶段 / 64 target / 567 例 / Windows 514 例 / coverage 84.9%） |
| [`artifacts/p1_4/REPORT.md`](../../../artifacts/p1_4/REPORT.md)、[`ci_quick.rc.txt`](../../../artifacts/p1_4/ci_quick.rc.txt) | P1-4 quick 59 s；65 target 口径 |
| [`scripts/linux/format_baseline.txt`](../../../scripts/linux/format_baseline.txt) | format ratchet 基线（当前 79 clean / 91 debt；两个目标文件是 debt） |

### C.3 附录 A 的生成方法（可复现）

- 顶层定义抽取：行首匹配 `auto|void|bool|int|std::size_t|std::uint64_t|std::uintptr_t`，逐行累计 `{`/`}` 深度，深度归零即函数结束；`ReplicaServer::`/`RaftNode::`/`SocketHandle::`/`TcpTransport::` 前缀用于 key。
- 与本文件附录 A 的对照口径：行号为函数定义首行（含返回类型行；多行签名取第一行）；重载按出现顺序列出。
- 估算行数 = 该文件所有函数体行数 + ~30（include/文件头/段注释）；平台文件按分支拆后各自约 105 行（见 §2.1）。

---

## 附录 D：本文明确不覆盖的内容

- P2（49c）的 `RaftDeps`/测试钩子收敛、`friend` 探针整理、统一错误类型、legacy `replicated_wal` 退场、函数长度/命名门禁；
- Windows `archive_metrics_test` 的实际用例数（P1 实测后回填）；
- 任何代码改动（本文是方案，不是实施）。
