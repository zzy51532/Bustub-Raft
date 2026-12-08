# 30 · Phase 7 P4b：legacy harness 退场与 test/recovery 装配迁移

状态：已完成（构建 + 测试 + demo 运行验证通过）
范围：**只做 P4b**，不触碰 `build/`，不改 wire / disk / ReplicaServer 61 API。

---

## 1. 盘点：`ReplicatedWal` / `replication-demo` 使用点（迁移前）

### 1.1 `ReplicatedWal`（legacy 进程内 Raft harness）

| 使用点 | 分类 | 迁移前用途 | P4b 处置 |
| --- | --- | --- | --- |
| `src/include/recovery/log_manager.h`（`AttachReplicatedWal` + 成员指针） | **生产** | BusTub `LogManager` 与复制层的集成点（`AppendLogRecord` 在多数派确认前不返回 LSN） | 改为依赖生产端口 `ReplicatedLogPort`（新头 `src/include/replication/replicated_log_port.h`），不再引用具体类 |
| `src/recovery/log_manager.cpp`（`Append` / `CommittedLsn` 调用） | **生产** | 上一条的实现 | 通过 `ReplicatedLogPort` 虚接口调用；不再 include `replicated_wal.h` |
| `src/concurrency/transaction_manager.cpp`（`WaitForReplicated`） | **生产（间接）** | 只经 `LogManager` 公有 API，不直接触达类型 | 不变（无需改） |
| `src/replication/CMakeLists.txt` → `bustub_replication` → `libbustub.a` | **生产构建** | `replicated_wal.cpp` 编进生产静态库，所有链接 `bustub` 的目标都带上 | 移出生产库，编进独立 `bustub_legacy_replication`（见 §3） |
| `test/recovery/compaction_test.cpp` | 测试 | 进程内压缩/快照/落后 follower 追平回归 | 保留（语义无法机械迁移），局部 pragma + 链接 legacy 库 |
| `test/recovery/election_test.cpp` | 测试 | 进程内选举/CheckQuorum 回归 | 同上 |
| `test/recovery/idempotency_test.cpp` | 测试 | `AppendWithSeq` 去重回归 | 同上 |
| `test/recovery/log_replication_test.cpp` | 测试 | `LogManager` ↔ `ReplicatedWal` 的 WAL 复制回归 | 同上 |
| `test/recovery/partition_test.cpp` | 测试 | 分区/崩溃恢复回归 | 同上（其中 ReplicaServer 装配部分已迁 ReplicaTestEnv） |
| `test/recovery/replication_concurrency_test.cpp` | 测试 | 并发 Append/提交队列回归 | 同上 |
| `test/recovery/snapshot_test.cpp` | 测试 | InstallSnapshot 进程内回归 | 同上（ReplicaServer 装配部分已迁） |
| `test/recovery/wal_file_test.cpp` | 测试 | WalFile 崩溃恢复 + `ReplicatedWal::RecoverFromStorage` 回归 | 同上 |
| `tools/replication-demo/replication-demo.cpp` | **demo** | 本进程内 `ReplicatedWal` 当 leader + `LogManager::AttachReplicatedWal` 演示 WAL 复制 | **已迁走**：改用 `ClientTransport` + 4 个 `replicationd`（ReplicaApp 工具路径），不再使用 legacy 类 |
| `test/recovery/symmetric_raft_test.cpp` | 测试 | 仅 include 头文件、正文未使用 | 删除多余 include（无 pragma） |

结论：迁移后 `ReplicatedWal` 的使用者只剩 **8 个 test/recovery legacy 回归**（测试专属），
demo 与生产 target 均为 0 引用。

### 1.2 `replication-demo`

| 项 | 迁移前 | 迁移后 |
| --- | --- | --- |
| leader | 本进程内的 `ReplicatedWal`（进程内模拟） | 4 个 `replicationd` 进程（`ReplicaBuilder`/`ReplicaApp` 工具路径）自选举 |
| 客户端入口 | `LogManager::AppendLogRecord` → `ReplicatedWal::Append` | `ClientTransport`（`TcpClientTransport` → `TcpTransport`）的 `Propose` |
| 状态查询 | `TcpTransport::QueryStatus`（follower） | 同左，且用 `QueryStats` 判 leader |
| 链接依赖 | `bustub`（内含 legacy harness） | 仅 `bustub`（不含任何 legacy 符号） |
| 场景 | A 正常复制 / B kill follower / C 重启追平 | 保持同样三个场景（4 副本、quorum 3/4） |

---

## 2. `test/recovery` 旧 setter 文件迁移（16 个）

P4a 已把 `ReplicaServer` 的 20 个配置 setter 标 `[[deprecated("use ReplicaBuilder/ReplicaApp")]]`。
P4b 把仍在使用它们的 **16 个文件** 全部迁到 `test/support/replica_test_env.h`
（`ReplicaTestEnv` = `ReplicaBuilder` + `ReplicaApp` 的测试装配环境）：

| # | 文件 | 原旧 setter（启动装配） | 迁移结果 | 保留的局部 pragma |
| --- | --- | --- | --- | --- |
| 1 | `append_batch_test.cpp` | SetWalFile / SetClusterPorts / 超时 / SetTransport | env.Config()/WithStorageEngine/WithTransport + Build() | 无 |
| 2 | `auth_test.cpp` | SetAuthToken / SetClusterPorts / SetTransport / 超时 | `Config().auth_token` 等 | 无 |
| 3 | `cluster_faults_test.cpp` | SetWalStorage / SetStateMachine / SetSnapshotStore / SetClusterPorts / 超时 / SetTransport | env 装配 + transport 提前构造注入 | 无 |
| 4 | `compaction_test.cpp` | SetWalFile（follower）/ SetSnapshotFile | Cluster 用 env；fresh 用 env | **有**（legacy ReplicatedWal，见下） |
| 5 | `durability_test.cpp` | SetWalFile / SetHardState | env + WithHardState；Build 内 RecoverFromWal/LoadHardState | 无 |
| 6 | `fault_injection_test.cpp` | SetWalStorage / SetStateMachine / SetSnapshotStore | env 装配；恢复失败 = `Build()` 失败 | 无 |
| 7 | `fault_rpc_test.cpp` | SetClusterPorts / 超时 / SetTransport / SetFaultInjectionEnabled | Config().fault_injection_enabled 等 | 无 |
| 8 | `metrics_test.cpp` | SetStateMachine / SetClusterPorts / SetTransport / 超时 / SetMetrics | env + WithMetrics | 无 |
| 9 | `multi_node_test.cpp` | SetStateMachine / SetClusterPorts / 超时 / lease 参数 / SetTransport | Cluster 用 env 装配 | **有**（`LeaseRejectsUnsafeConfig` 的运行期改配置，见 §2.1） |
| 10 | `partition_test.cpp` | SetWalFile | env 装配（follower 保持"不配置 peers"旧语义） | **有**（legacy ReplicatedWal） |
| 11 | `prevote_test.cpp` | SetClusterPorts / 超时 / SetTransport | env | 无 |
| 12 | `replication_protocol_test.cpp` | SetMaxConnections | `Config().max_connections` | 无 |
| 13 | `snapshot_state_test.cpp` | SetWalStorage / SetStateMachine / SetSnapshotStore | env | 无 |
| 14 | `snapshot_test.cpp` | SetWalFile / SetSnapshotFile | env | **有**（legacy ReplicatedWal） |
| 15 | `symmetric_raft_test.cpp` | SetWalFile / SetHardState / SetClusterPorts / SetTransport | Node 持 env；重启路径用同一 WAL/hard state/transport 重新 Build | 无 |
| 16 | `wal_log_test.cpp` | SetWalStorage / SetSnapshotFile / SetMetrics | env + WithMetrics | 无 |

迁移模式（与 P4a 已迁的 `chunked_snapshot_test.cpp` 一致）：

```cpp
ReplicaTestEnv env{/*node_id*/ 0, /*port*/ port};
env.Config().peers = ports;                 // 原 SetClusterPorts
env.Config().election_timeout_ms = 200;    // 原 SetElectionTimeoutMs
env.WithStorageEngine(&wal).WithStateMachine(&kv).WithSnapshotStore(&store);  // 原 SetWalStorage/SetStateMachine/SetSnapshotStore
ASSERT_TRUE(env.Build()) << env.Error();    // 默认 WithRecovery(true)：Build 内 RecoverFromWal + LoadHardState
auto &server = env.Server();                // 原 ReplicaServer 对象
ASSERT_TRUE(server.Start());
```

* 生命周期：`ReplicaTestEnv` 拥有 `ReplicaApp → ReplicaServer`；测试里它声明在 WAL / 状态机 /
  snapshot store / transport 之后，保证 server 线程先停、再释放它借用的依赖（C15-6 / R-TH-07）。
* `Build()` 默认 `WithRecovery(true)`，等价于旧测试手工的 `RecoverFromWal`（顺带启动
  WalWriter）+ `LoadHardState`；恢复失败用例改为断言 `Build() == false` + `Error()` 非空。
* 只被动接收 RPC、从不参与选举的 follower（compaction/partition/snapshot 中的 follower）
  用 `WithPeerNormalization(false)` 保持旧语义（不配置 peers），不改变 Builder 默认行为。

### 2.1 无法迁移、保留局部 pragma 并注明的地方

| 文件 | 保留内容 | 原因 |
| --- | --- | --- |
| `multi_node_test.cpp` | `LeaseRejectsUnsafeConfig` 中 7 次运行期 setter（election_timeout / heartbeat / lease_duration / max_clock_drift / lease_read） | Builder 配置在 `Build()` 时冻结；该用例验证"leader 运行中换 lease 参数 → 准入校验重新判定"（C15-8 运行期 setter 只告警不拒绝），无法用一次 Build 表达 |
| `compaction_test.cpp` / `partition_test.cpp` / `snapshot_test.cpp` | 整个 TU 的 `-Wdeprecated-declarations` 局部关闭 | 同时是 legacy `ReplicatedWal` 回归测试；该类已 `[[deprecated]]`，其进程内同步复制语义无法机械迁移到 ReplicaServer 的 socket 语义 |
| `election_test.cpp` / `idempotency_test.cpp` / `log_replication_test.cpp` / `replication_concurrency_test.cpp` / `wal_file_test.cpp` | 同上（新增 pragma + 注释） | 同上（legacy `ReplicatedWal` 回归） |

> 除上述明确注明的运行期/legacy 用例外，16 个文件的**启动装配**已无任何旧 setter 调用。

---

## 3. `ReplicatedWal`：`[[deprecated]]` + 生产 target 不链接

### 3.1 做法

1. `src/include/replication/replicated_wal.h`
   - 类定义加 `[[deprecated("legacy in-process Raft harness: test-only; production uses ReplicaServer/ReplicaBuilder")]]`；
   - 类注释新增 “P4b：DEPRECATED / legacy harness（仅测试保留）” 段落，说明用途、替代入口、链接隔离与"不改 wire/disk/61 API"边界。
2. 新增生产端口 `src/include/replication/replicated_log_port.h`：`ReplicatedLogPort`
   只有 `Append(payload, lsn)` / `CommittedLsn()` 两个纯虚方法（正好覆盖 `LogManager` 的需求）。
   `ReplicatedWal : public ReplicatedLogPort`（`Append` / `CommittedLsn` 标 `override`）。
3. `LogManager`（生产）：
   - `log_manager.h` 成员类型改为 `replication::ReplicatedLogPort *`；
   - `AttachReplicatedWal(replication::ReplicatedLogPort *wal)` 保持函数名与源码兼容
     （传 `ReplicatedWal *` 时由派生→基类指针转换完成）；`log_manager.cpp` 不再 include
     `replicated_wal.h`，只经虚接口调用。
4. 构建隔离（`src/CMakeLists.txt`）：
   ```cmake
   add_library(bustub_legacy_replication STATIC ${CMAKE_CURRENT_SOURCE_DIR}/replication/replicated_wal.cpp)
   target_link_libraries(bustub_legacy_replication PUBLIC bustub)   # 依赖方向：legacy → 生产库
   ```
   `src/replication/CMakeLists.txt` 的 `bustub_replication` 中删除 `replicated_wal.cpp`。
5. 测试链接（`test/CMakeLists.txt`）：逐个测试读取源文件，只有仍 include
   `replication/replicated_wal.h` 的 legacy 测试才追加链接 `bustub_legacy_replication`；
   其它测试/生产工具不链接。

### 3.2 生产链接图验证（build-linux）

```text
nm -C lib/libbustub.a                    | grep -c ReplicatedWal   -> 0
nm -C lib/libbustub_legacy_replication.a | grep -c ReplicatedWal   -> 111
nm -C bin/bustub-shell                   | grep -c ReplicatedWal   -> 0   (重新链接后)
nm -C bin/bustub-replica                 | grep -c ReplicatedWal   -> 0
nm -C bin/bustub-sql-client              | grep -c ReplicatedWal   -> 0
nm -C bin/bustub-pitr / raftctl / lincheck / raft-cluster-demo / bustub-sqllogictest -> 0
nm -C bin/replication-demo               | grep -c ReplicatedWal   -> 0

# 选择性链接（测试侧）：
nm -C test/append_batch_test / auth_test / multi_node_test | grep -c ReplicatedWal -> 0
nm -C test/election_test / idempotency_test / log_replication_test /
      replication_concurrency_test / wal_file_test        | grep -c ReplicatedWal -> 111/127
```

即：**生产 target（`bustub` 及所有工具）不链接 legacy harness；只有 legacy 测试链接它**（可行，已落地）。
`ninja -j16` 默认（生产）目标全量构建 20/20 成功，说明拆库没有破坏任何生产链接路径。

### 3.3 测试 harness 保留说明

`ReplicatedWal` 仍是 8 个 test/recovery 回归的**测试专属 harness**，因此**保留**在
`src/replication/replicated_wal.cpp`（而不是移动/删除）：

- 它验证的是进程内同步复制、提交队列、压缩/恢复等历史语义，这些用例无等价 ReplicaServer
  重写（改写成 socket 语义会改变被测对象，属于"另写测试"而非"迁移"）；
- 已通过独立静态库 + `[[deprecated]]` + 各 TU 局部 pragma 隔离，不会重新渗入生产链接图；
- 若后续要彻底删除，只需删除 8 个 legacy 测试 + `bustub_legacy_replication` target，
  生产库无需任何改动（这也是本次拆分的目标之一）。

---

## 4. `replication-demo`：改用 `ClientTransport` + `replicationd`（ReplicaApp）

- 删除 demo 内的 `ReplicatedWal` / `LogManager` / `LogRecord` / `DiskManager` 依赖；
- 4 个 `replicationd` 进程通过 `--peers 0:..,1:..,2:..,3:..` 组成对称 Raft 集群（自选举）；
- demo 进程用 `ClientTransport`（`TcpClientTransport` → `TcpTransport`）：
  - `Propose` 提交 50 + 10 + 10 条记录（多数派提交后才返回成功）；
  - `QueryStatus` / `QueryStats` 查询各副本 log/commit/role；
- 场景保持：A 正常复制 → B kill 一个 follower 继续提交（3/4 quorum）→ C 重启 follower 追平；
- 运行证据（WSL、base-port 28301）：

```text
[demo] client proposals = 50, leader=replica0 log=51, propose RPCs = 50
[demo] after A: replica0(follower log=51 ...) ... leader=replica0 ...
[demo] committed with 3/4 alive, leader log = 61
[demo] after B: replica2(OFFLINE) ...
[demo] leader log = 71
[demo] after C: 4 个副本 log 全为 71
[demo] PASS: all 4 replica processes agree with the leader   (exit 0)
```

demo 目标现在只链接 `bustub`（生产库），不含 legacy 符号（见 §3.2）。

---

## 5. 边界确认：不改 wire / disk / 61 API

| 对象 | 结论 |
| --- | --- |
| wire（帧格式/版本：`client_messages.h`、`raft_messages.h`、`tcp_transport.h` 协议部分） | 未修改（`tcp_transport.h` 与备份逐字节相同） |
| disk（`wal_record.h` / `wal_entry.h` / `wal_file.*` / `wal_log.*` / `snapshot_*` 磁盘布局） | 未修改 |
| `ReplicaServer` 61 个公有方法（`tcp_transport.h`） | 未修改（文件与备份相同；仅测试侧迁移调用方式） |
| `ReplicatedWal` 的 `Append` / `CommittedLsn` 语义 | 未改，仅加 `override`；新增基类不改变行为 |

---

## 6. 构建与验证（build-linux）

命令（WSL，`build-linux`，RelWithDebInfo）：

```bash
ninja -j16 append_batch_test auth_test chunked_snapshot_test cluster_faults_test \
  compaction_test crash_matrix_test dst_test durability_test election_test \
  fault_injection_test fault_rpc_test file_util_test idempotency_test linearizability_test \
  log_recovery_test log_replication_test log_store_test log_test metrics_test multi_node_test \
  partition_test prevote_test replication_concurrency_test replication_protocol_test \
  snapshot_state_test snapshot_test startup_test symmetric_raft_test tcp_robustness_test \
  wal_file_test wal_log_test wal_record_test replication-demo replicationd
# 结果：34/34 全部成功（0 error / 0 未定义符号；无 deprecation 告警泄漏）
```

`test/recovery` 下全部 32 个 `*test.cpp` 目标（`recovery_test.cpp.disabled` 不参与构建）全部构建成功。
另外 `ninja -j16`（默认生产目标，含 shell / replica / pitr / raftctl / lincheck / raft-cluster-demo /
sqllogictest 等）20/20 链接成功，验证拆库后生产构建图完整。

**测试运行**（16 个迁移目标 + 3 个 legacy ReplicatedWal 目标）：

```text
PASS append_batch_test            [  PASSED  ] 2 tests.
PASS auth_test                    [  PASSED  ] 1 test.
PASS cluster_faults_test          [  PASSED  ] 1 test.
PASS compaction_test              [  PASSED  ] 4 tests.
PASS durability_test              [  PASSED  ] 6 tests.
PASS fault_injection_test         [  PASSED  ] 5 tests.
PASS fault_rpc_test               [  PASSED  ] 1 test.
PASS metrics_test                 [  PASSED  ] 3 tests.
PASS multi_node_test              [  PASSED  ] 8 tests.
PASS partition_test               [  PASSED  ] 3 tests.
PASS prevote_test                 [  PASSED  ] 2 tests.
PASS replication_protocol_test    [  PASSED  ] 10 tests.
PASS snapshot_state_test          [  PASSED  ] 10 tests.
PASS snapshot_test                [  PASSED  ] 1 test.
PASS symmetric_raft_test          [  PASSED  ] 1 test.
PASS wal_log_test                 [  PASSED  ] 15 tests.
PASS election_test                [  PASSED  ] 4 tests.        (legacy)
PASS idempotency_test             [  PASSED  ] 4 tests.        (legacy)
PASS log_replication_test         [  PASSED  ] 9 tests.        (legacy)
tests_failed=0
```

`replication-demo` 运行结果见 §4（exit 0，PASS）。

---

## 7. 备份与回退

- 备份目录：`%TEMP%\p7_p4b_backup\`（Windows 实际路径
  `C:\Users\Administrator\AppData\Local\Temp\p7_p4b_backup`，共 52 个文件，含 `README.txt` 与迁移/校验脚本）：
  - `test/recovery/*.cpp|*.h`（改动前全部源文件，含 16 个迁移文件与 5 个 pragma 文件）；
  - `test/support/replica_test_env.h`、`tools/replication-demo/`（旧版 demo）、
    `src/include/replication/replicated_wal.h`、`src/replication/replicated_wal.cpp`、
    `src/include/recovery/log_manager.h`、`src/recovery/log_manager.cpp`、
    `src/include/replication/tcp_transport.h`（与改后逐字节相同，证明 61 API 未动）；
  - `cmake/`：`src_replication_CMakeLists.txt.orig`、`src_CMakeLists.txt.orig`、
    `test_CMakeLists.txt.orig`（去掉 P4b 新增块后的原文件）。
- 回退方式：按备份的相对路径覆盖回工作区，删除新增文件
  `src/include/replication/replicated_log_port.h`（P4b 文档可选保留），然后在
  `build-linux` 重新 `cmake .` + `ninja <targets>` 即可（无数据库/磁盘格式变更，无需数据迁移）。
- 未触碰 `build/`：所有构建都在 `build-linux/` 内完成。

---

## 附：P2-4（2026-12-02）后续迁移

> 本文主体是 P4b（把 legacy 移出生产库、编独立 `bustub_legacy_replication`）的历史记录；
> P2-4（49c §5）在其上又推进了一步，路径与构建面以 P2-4 后为准：

1. **源码迁移**：`src/replication/replicated_wal.cpp` → `src/legacy/replication/replicated_wal.cpp`；
   `src/include/replication/replicated_wal.h` → `src/include/legacy/replication/replicated_wal.h`
   （include 变为 `#include "legacy/replication/replicated_wal.h"`）。
2. **编译开关**：根 `CMakeLists.txt` 新增 `BUSTUB_ENABLE_LEGACY_REPLICATION`（**默认 OFF**）：
   ON 时才构建 `bustub_legacy_replication` 与 8 个 legacy 测试（35 用例）；OFF 时这 8 个 target
   不生成，`LogManager::AttachReplicatedWal` 测试后门整个符号不存在，生产 target 无 legacy 依赖。
3. **CI**：默认 `TARGETS` 66→58（8 个 legacy target 移出快速档）；full 档新增
   `scripts/linux/ci_legacy.sh`（ON，独立 `build-legacy/`）运行 8 target/35 用例；另新增
   `scripts/linux/build_nolegacy_check.sh` 验证 OFF 生产构建与 0 legacy 符号。
4. **回滚点**：`artifacts/rollback/P2_4_20261202/`（31 文件 + `MANIFEST.md`）。
