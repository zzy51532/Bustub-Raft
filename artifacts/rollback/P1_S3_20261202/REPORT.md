# P1-S3 完成报告 — ReplicaServer 服务端拆分（49b §3.5）

> **结论**：**PASS**。`tcp_transport.cpp` 中 `ReplicaServer` 的 **53 个成员函数定义**
> （ctor/dtor + 51 个方法，其中 50 个落 `replica_server.cpp`、3 个落 `replica_server_serve.cpp`）
> 已机械搬入两个新 `.cpp`，`tls_server_thread` 改为 `bustub::replication::tcp_internal` 的
> `inline thread_local`（`replica_server_internal.h`，全树一份）；`tcp_transport.cpp` 只保留
> `SocketHandle` + `TcpTransport` 客户端并**纯删除 919 行**（无新增）；`tcp_transport.h` 零 diff；
> CMake 加 2 个源。等价性 **56/56** 项 PASS（**53/53 函数体逐字节 + 逐 token 相等**、
> after 逐字节重建、diff 只有 delete）。WSL 6 个要求 target + 2 个追加 target 构建/测试全绿，
> Windows `bustub_replication` 编译通过，`verify_dir1.sh --static-only` **PASS（6/0，before/after 逐字节相同）**。
> **未做 S4**（E10 证据）。

| 项 | 值 |
|---|---|
| 阶段 | P1（49b）**S3：ReplicaServer 拆分 + `tls_server_thread` 跨 TU** |
| 基线 | `artifacts/rollback/P1_S3_20261202/`（P1-S2 after，3 文件备份） |
| before `tcp_transport.cpp` | 1712 行 / 70755 B / 10798 tokens / sha256 `84d3ae29…` |
| after `tcp_transport.cpp` | **793 行** / 25782 B / 4998 tokens / sha256 `adee6304…` |
| 新 `replica_server.cpp` | 642 行 / 32240 B / 4190 tokens / sha256 `bf4ad666…`（50 个定义） |
| 新 `replica_server_serve.cpp` | 410 行 / 17516 B / 2005 tokens / sha256 `4360c425…`（3 个定义） |
| 新 `replica_server_internal.h` | 46 行 / 1931 B / 25 tokens / sha256 `f2288783…`（`inline thread_local`） |
| 被搬函数 | **53 个** = 50（装配/生命周期/Facade）+ 3（`Apply`/`ServeLoop`/`ServeConnection`） |
| 等价性 | **56/56 检查 PASS**；53/53 函数体逐字节 + 逐 token；tcp_transport.cpp 纯删除重建 |
| 测试 | 必需 3 target **23/23** 用例 PASS；追加 2 target **21/21** PASS（合计 44/44） |
| 门禁 | `verify_dir1.sh --static-only` **PASS**（6/6，before/after 逐字节相同） |
| 回滚 | 一条命令：`bash artifacts/rollback/P1_S3_20261202/_meta/rollback.sh --yes` |

---

## 1. 依据与边界

- **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.5（S3）](../../../../docs/整合/_drafts/49b_readability_p1.md)：
  新增 `replica_server_internal.h`（inline thread_local）、`replica_server.cpp`（装配/生命周期一层）、
  `replica_server_serve.cpp`（`ServeConnection`/RPC 分发一层）；`tcp_transport.cpp` 只留
  `SocketHandle` + `TcpTransport`；**不做 S4**。
- **纯移动原则（§3.0 / §4.8 白名单）**：只搬定义、不改 token、不改调用点、不改锁序；
  函数体逐字截取、不经过手工编辑；新文件只含 namespace 开闭 + include + 从原文件逐字截取的文本。
- **允许的 6 类预期差异**：D1 include 块重排、D2 匿名空间 → `tcp_internal` 包裹、
  D4 单 TU 专用符号留原处（本步不涉及）、**D5 `tls_server_thread` → inline 变量 + using**、
  D6 跨文件定义顺序不比较。
- **本次范围**：S3 一步。**不做 S4**（raft 内部头/recovery/apply 未动，E10 证据）、
  不做 S8（CMake 分组重排/format 收尾）、不做 S9（文档/脚本锚点更新）。
- **平台**：WSL Ubuntu 26.04（构建 + 测试 + 静态门禁）、Windows MinGW 13.2（`bustub_replication` 编译）。

---

## 2. 改动面

| 文件 | before | after | 变化 |
|---|---|---|---|
| `src/replication/tcp_transport.cpp` | 1712 行 / `84d3ae29…` | 793 行 / `adee6304…` | **−919 行纯删除**（匿名空间 15 行 + ReplicaServer 段 904 行），**0 行新增** |
| `src/replication/replica_server.cpp` | — | 642 行 / `bf4ad666…` | **新增**：脚手架 58 行 + 被搬块原文 584 行（50 个定义） |
| `src/replication/replica_server_serve.cpp` | — | 410 行 / `4360c425…` | **新增**：脚手架 90 行 + 被搬块原文 320 行（3 个定义） |
| `src/replication/replica_server_internal.h` | — | 46 行 / `f2288783…` | **新增**：前向声明 + `inline thread_local tls_server_thread` |
| `src/replication/CMakeLists.txt` | 105 行 / `348c52ac…` | 109 行 / `f555952f…` | **+4 行**（2 注释 + 2 源） |
| `src/include/replication/tcp_transport.h` | 627 行 / `83e9266e…` | 627 行 / `83e9266e…` | **零 diff**（61 条兼容 API 门禁自动过） |
| `scripts/linux/verify_dir1.sh` | `2ffd42bc…` | `2ffd42bc…` | **未改**（S2 的 S5 重指状态保持） |

`tcp_transport.cpp` 的逐字节重建证明（`_meta/s3_equiv.py` E2a/E2c）：
`after == before 删除第 108–122、151–1054 行`，`difflib` 只有 **2 处 delete**（无 insert / replace）。
即除这两块删除外**没有任何其他改动**：`SocketHandle` 5 个定义、`TcpTransport` 28 个定义、
65 行 `using tcp_internal::*`、全部 include 一字未动（E2d/E5b/E5c，且 65 个 using 仍全部被剩余代码使用）。

---

## 3. 拆分映射（before 行号 = P1-S2 after 工作区）

| before `tcp_transport.cpp` | 内容 | after 去向 |
|---|---|---|
| 108–122（15 行） | 匿名空间：B6/T05 注释 + `thread_local const ReplicaServer *tls_server_thread` | `replica_server_internal.h:33-42`：注释逐字 + `inline thread_local`（D5） |
| 151–734（584 行） | `ReplicaServer` 段头 + ctor/dtor + 48 个方法（含 `SetWalStorage`/`SetWalFile` 的 `#if defined(__GNUC__)`/`#pragma` deprecation 抑制行 68 tokens） | `replica_server.cpp:58-641`（块原文逐字节） |
| 735–1054（320 行） | `Apply` 前导注释 + `Apply`（3 行）+ `ServeLoop`（45 行）+ `ServeConnection`（266 行） | `replica_server_serve.cpp:89-408`（块原文逐字节） |
| 1055–1712（658 行） | `TcpTransport` 客户端 + `SocketHandle`（在 123–150） | **留在 `tcp_transport.cpp`** |

- `replica_server.cpp` 头（1–57 行）= 文件头注释 + `#include "replication/tcp_transport.h"` + 标准/项目 include +
  `replica_server_internal.h` + `namespace bustub::replication {` + 8 行显式 using（7 个 tcp_internal + tls）；
  尾 = `}  // namespace bustub::replication`。
- `replica_server_serve.cpp` 头（1–88 行）= 文件头注释 + include + namespace + 35 行显式 using；
  89–408 = 被搬块原文；尾 = `}  // namespace bustub::replication`。
- 逐函数映射（53 行）见 `_meta/moved_functions.tsv`；逐函数等价证据见
  `_meta/evidence/function_equivalence.tsv`。

### 3.1 50 / 3 的职责划分

- **`replica_server.cpp`（50 个定义 = ctor/dtor + 48 方法）**：装配与生命周期
  （ctor/dtor、`Start`/`Stop`/`Shutdown`、`ReapWorkers`、`WarnSetterAfterStart`、3 个 `SetLease*`/`SetAuthToken`/
  `SetTransport`/`SetClusterPorts`）、WAL/快照装配（`SetWalStorage`/`SetWalFile`/`SetSnapshotStore`/
  `SetStateMachine`）、快照路径（`TakeSnapshot`/`InstallSnapshot`/`InstallSnapshotChunk`/
  `SendSnapshotToPeer`/`LoadSnapshotForSend`/`LoadSnapshotForSend`）、指标注册（`SetMetrics`）、
  Facade 一行转发（`GetRole`/`LeaderId`/`Propose`/`Query`/`Vote`/`Stats`/`LogSize`/`Term`/…）、
  `HandleSql`、`RecoverFromWal`/`LoadHardState`/`CompactWal`。
- **`replica_server_serve.cpp`（3 个定义）**：`Apply`（1 行转发）、`ServeLoop`（accept 线程）、
  `ServeConnection`（每连接一线程：认证、C6 协议协商、全部 RPC 分发）。

### 3.2 `tls_server_thread` 跨 TU 处理（本步唯一非纯删除点）

- 原：`tcp_transport.cpp` 匿名空间 `thread_local const ReplicaServer *tls_server_thread`（TU 级）。
- 拆成两个 TU 后若各留一份 → 生命周期自调用检测只在部分路径生效（计划 §5.3 R2 高风险点）。
- 现：`replica_server_internal.h` 中
  `namespace bustub::replication { class ReplicaServer; namespace tcp_internal { inline thread_local const ReplicaServer *tls_server_thread = nullptr; } }`，
  **C++17 inline 变量保证全树一份**；两个新 TU 各一行 `using tcp_internal::tls_server_thread;`，
  **6 个调用点（4 + 2）逐字不变**（E4f/E4h：全仓 1 处定义、9 处代码行 = 1 定义 + 2 using + 6 调用）。
- 内部头只做前向声明、**不 include `tcp_transport.h`**（E4c），不扩大包含者编译面。

### 3.3 与计划文本的两处偏差（以实测为准）

1. 计划 §3.5 曾把 `ConstantTimeEquals` 的**定义**安排进 `replica_server_serve.cpp` 匿名空间；
   但它已在 **P1-S2** 随 wire 编解码一起落到 `wire_codec.cpp`（S2 的 46 个函数之一，已登记）。
   本步**不重复搬**：serve 文件用 `using tcp_internal::ConstantTimeEquals;` 引用，wire 层仍只有一份实现。
2. 计划估算 `replica_server.cpp ~500 行` / serve `~350 行`；实测 **642 / 410 行**
   （被搬块 584 / 320 行 + 脚手架 58 / 90 行），以实测为准。

---

## 4. 实现要点（机械搬迁纪律）

1. **纯截取，不重排**：`apply_s3_split.py` 先断言工作区与 before 副本逐字节一致
   （sha256 `84d3ae29…`）、CMake 与冻结头也在基线，再按行号截取块；三个新文件只做
   「文件头/include/using/namespace 脚手架 + 被搬块原文」拼接，函数体不经过任何手工编辑。
2. **行尾保持 LF**：UTF-8 + LF 写盘（脚本拒绝 CRLF）；仓库源文件为 LF，避免 Windows 上假 diff。
3. **可重放**：把 5 个改动文件还原成 before 后重跑 `apply_s3_split.py`，产出与
   `_meta/after_files.sha256` **6/6 逐字节一致**（`_meta/apply_s3_split.log`）。
4. **格式**：4 个改动/新增文件 `clang-format 19.1.5 --dry-run --Werror` 干净
   （`format_check.sh --files` rc=0）；全量 ratchet 红名单与 P1-S2 **逐项相同**（14 个既有 debt，
   无新增；`new=3→5` 只是新增 2 个 clean 源文件计入检查）。
5. **CMake 加源**：`bustub_replication` OBJECT 源列表 `tcp_transport.cpp` 之后 +4 行
   （2 行注释 + `replica_server.cpp` + `replica_server_serve.cpp`），CMake 自动 reconfigure。
6. **门禁零改动**：`verify_dir1.sh` 一字未改（sha256 `2ffd42bc…`，E8a），S5 仍指向
   `wire_codec.cpp`；`tcp_transport.h` 零 diff → S3/S4 的 61 API 检查自动保持。

---

## 5. 等价性证据（`_meta/s3_equiv.py`，RESULT: PASS，56/56）

原始输出：`_meta/evidence/s3_equiv.log`；逐函数清单：`_meta/evidence/function_equivalence.tsv`；
行号映射：`_meta/moved_functions.tsv`。

| ID | 证据 | 结果 |
|---|---|---|
| E1a–F | before 副本 sha256 = 登记基线；冻结头零 diff；3 个新文件存在；`#pragma once` 恰 1；CMake before 基线 | PASS |
| E2a–F | `after == before − 第 108-122/151-1054 行` **逐字节重建**；diff 只有 2 处 delete；行数 1712−919=793；无 `ReplicaServer::`/`tls_server_thread` 残留；匿名空间已删 | PASS |
| E3a–D | before 定义恰 **53**；`replica_server.cpp` 恰 **50**；serve 恰 **3**（`Apply`/`ServeLoop`/`ServeConnection`）；名字集合完全一致（无丢失/新增） | PASS |
| **E3e** | **53/53 定义函数体逐字节相等** | PASS |
| **E3f** | **53/53 定义函数体逐 token 相等** | PASS |
| E3g–H | 两个新文件逐字节包含被搬块原文（151-734 / 735-1054，含 68 tokens 的预处理器行） | PASS |
| E4a–J | `tls_server_thread`：1 处 `inline thread_local` 定义、2 处 using、6 个调用点、接口头不 include 冻结头 | PASS |
| E5a–D | 全仓 `ReplicaServer` 定义恰 53（无重复）；`SocketHandle` 5 个定义仍在 `tcp_transport.cpp`；`TcpTransport` 定义数 28 不变；after 无 `ReplicaServer::` | PASS |
| E6a–D | CMake == before + 恰 4 行（逐字节重建）；diff 只有 1 处 insert；`tcp_transport.cpp` 仍在列表 | PASS |
| E7 | 两个新文件 using 集合 == 实际使用 tcp_internal 符号集合（7 / 35） | PASS |
| E8a–C | `verify_dir1.sh` 未改且 S5 仍指向 `wire_codec.cpp`；冻结头 sha256 不变 | PASS |
| E9a–D | token 守恒：**10798 = 4998 + 5800**（匿名空间 11 + 服务端块 5789）；块 token = 50 定义 3984 + 预处理器 68；serve 块 = 3 定义 1737 | PASS |
| E10a–F | **未做 S4**：`raft_node_internal.h`/`raft_recovery.cpp`/`raft_apply.cpp` 等不存在；`raft_node.cpp`/`raft_node.h`/wire/socket 层 sha256 全部未变；新增文件恰 3 个 | PASS |

### 5.1 被搬函数规模（53 个）

- **806 行 / 41297 B / 5721 tokens**（函数体，不含块内注释/空行/预处理器行）；
- 其中 `ServeConnection` 1445 tokens、`SetMetrics` 1092 tokens、ctor 587 tokens、`Start` 397 tokens、
  `ServeLoop` 270 tokens、`Stop` 237 tokens（表见 `function_equivalence.tsv`）。
- 块内另有 **68 tokens** 的预处理器行（`SetWalStorage`/`SetWalFile` 兼容别名的
  `#if defined(__GNUC__)` / `#pragma GCC diagnostic` / `#if defined(_MSC_VER)` / `#pragma warning`），
  随块逐字搬入 `replica_server.cpp`（E3g/E9c）。

---

## 6. 构建证据

### 6.1 Linux（WSL Ubuntu 26.04 / Ninja / RelWithDebInfo / g++ 15.2.0）

```bash
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  replication_protocol_test tcp_robustness_test sql_rpc_version_test
```

`_meta/evidence/build_linux.log`（首轮 11 步，RC=0；重放后 `ninja: no work to do`）：

```text
[1/11] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/replica_server_serve.cpp.o
[2/11] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/tcp_transport.cpp.o
[3/11] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/replica_server.cpp.o
[4/11] Linking CXX static library lib/libbustub.a
[5/11] Linking CXX executable bin/raftctl
[6/11] Linking CXX executable test/tcp_robustness_test
[7/11] Linking CXX executable bin/bustub-replica
[8/11] Linking CXX executable bin/replicationd
[9/11] Linking CXX executable test/replication_protocol_test
[10/11] Linking CXX executable test/sql_rpc_version_test
LINUX_BUILD_RC=0
```

另追加构建 `s4_lifecycle_regression_test` / `replica_app_test`
（`_meta/evidence/build_linux_extra_tests.log`，`EXTRA_BUILD_RC=0`）。

### 6.2 Windows（MinGW g++ 13.2.0 / Ninja / cmake 3.31.6）

```powershell
cmake --build build -j8 --target bustub_replication
```

`_meta/evidence/build_windows_bustub_replication.log`：

```text
[0/1] Re-running CMake...
[1/4] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/replica_server_serve.cpp.obj
[2/4] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/tcp_transport.cpp.obj
[3/4] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/replica_server.cpp.obj
WINDOWS_BUILD_RC=0
```

（按任务口径只编译 Windows `bustub_replication`；未跑 Windows 测试/全 target。）

---

## 7. 测试证据

| 测试 | 用例 | 结果 | 日志 |
|---|---|---|---|
| `replication_protocol_test`（**要求**） | 10 tests / 1 suite（wire 字节级） | **10/10 PASS**（RC=0） | `_meta/evidence/run_replication_protocol_test_linux.log` |
| `tcp_robustness_test`（**要求**） | 3 tests / 1 suite | **3/3 PASS**（RC=0） | `_meta/evidence/run_tcp_robustness_test_linux.log` |
| `sql_rpc_version_test`（**要求**） | 10 tests / 1 suite | **10/10 PASS**（RC=0） | `_meta/evidence/run_sql_rpc_version_test_linux.log` |
| `s4_lifecycle_regression_test`（追加） | 7 tests / 1 suite | **7/7 PASS**（RC=0） | `_meta/evidence/run_s4_lifecycle_regression_test_linux.log` |
| `replica_app_test`（追加） | 14 tests / 1 suite | **14/14 PASS**（RC=0） | `_meta/evidence/run_replica_app_test_linux.log` |

**44/44 用例 PASS**（必需 23 + 追加 21）。追加的 `s4_lifecycle_regression_test` 直接覆盖本步最高风险点：
`tls_server_thread` 线程归属检测（含"服务线程/worker 线程调 `Shutdown`/`Stop` 被拒绝"用例），
7 例全绿说明跨 TU 后 inline 变量语义与拆分前一致；`replica_app_test` 覆盖 `ReplicaServer` 装配/生命周期。

---

## 8. 门禁证据

### 8.1 `verify_dir1.sh --static-only`（任务要求）

```text
[dir1] PASS  S3b disk 25 字节格式不变（25 个文件 sha256）
[dir1] PASS  S4b ReplicaServer 公有声明 = 65 条（兼容 API = 61）
[dir1] PASS  S4c 公有声明逐字等于 public_api_61.txt 基线
[dir1] PASS  S5 wire 常量不变（kMagic/kProtocolVersion=3/帧头单处+顺序/版本 0.4.0+4）
[dir1] checks: PASS=6 FAIL=0
[dir1] RESULT: PASS
```

- **before（改动前）已先跑一次**：同样 `PASS=6 FAIL=0`，且 after 日志与 before **逐字节相同**
  （`diff pre_change_verify_dir1_static.log verify_dir1_static_after.log` → IDENTICAL）。
- disk 25 已在 S3 之前重基线，本步不碰 disk 文件，S3b PASS；`tcp_transport.h` 零 diff → S3/S4 PASS。

### 8.2 其他门禁

| 检查 | 命令 | 结果 |
|---|---|---|
| 改动文件格式 | `format_check.sh --files tcp_transport.cpp replica_server.cpp replica_server_serve.cpp replica_server_internal.h` | **PASS**（4/4 clean，clang-format 19.1.5） |
| 全量 ratchet | `format_check.sh` | rc=1，**红名单 14 个文件与 P1-S2 逐项相同**（既有 debt，无新增；`new=3→5` 为 2 个新 clean 源） |
| 分层 | `check_layers.sh` | **PASS**（core 不依赖 test harness；下层不依赖 `bustub_replica/*`） |
| 文档 lint | `python3 scripts/lint_docs.py` | **PASS**（92 文件，链接/围栏/符号引用通过） |

---

## 9. 行数 / token 账

| 文件 | 行数 | bytes | tokens |
|---|---:|---:|---:|
| `tcp_transport.cpp` before | 1712 | 70755 | 10798 |
| `tcp_transport.cpp` after | **793** | 25782 | **4998** |
| 被搬删除块（before 108–122 + 151–1054） | 919 | — | **5800**（匿名空间 11 + 服务端块 5789） |
| ├ 53 个函数定义 | 806 | 41297 | 5721 |
| └ 块内预处理器行 | — | — | 68 |
| `replica_server.cpp`（新） | 642 | 32240 | 4190 |
| `replica_server_serve.cpp`（新） | 410 | 17516 | 2005 |
| `replica_server_internal.h`（新） | 46 | 1931 | 25 |

**token 守恒（E9a）**：`10798 = 4998（after tcp）+ 11（匿名空间）+ 5789（服务端块）` ✅
**新文件 token**：`4190 + 2005 + 25 = 6220 = 被搬块 5789 + 脚手架 431`
（净 token 变化 `+420` = 脚手架 431 − 匿名空间 11）。

- `tcp_transport.cpp` 1712 → **793 行**（−919，纯删除）；tcp 侧新增 3 文件 **1098 行**；
  复制层 tcp 相关代码净变化 **+179 行**（1098 − 919）。
- 新文件 3 个合计 **1098 行**，其中 **904 行是被搬块原文**（逐字节），其余 194 行是
  文件头/include/using/namespace/段注释脚手架。

---

## 10. 未做 / 已知限制

1. **未做 S4**：`raft_node.cpp`（2148 行）未拆、`raft_node_internal.h`/`raft_recovery.cpp`/`raft_apply.cpp`
   等不存在（E10）；raft 内部头/恢复/apply/election/replication/snapshot 拆分留给后续步骤。
2. **未做 S8**：CMake 分组重排/format 全量收尾不在本步；ratchet 仍有 14 个**既有** debt
   （与 P1-S2 逐项相同，本步无新增）。
3. **未做 S9**：`scripts/run_project_step_by_step.py`、48b/36 等文档锚点仍指向旧文件/行号
   （按 49b §3.11 属 S9 范围；本步只保证活门禁与冻结头不变）。
4. **Windows**：按任务口径只编译 `bustub_replication`（OBJECT 目标），未构建/运行 Windows 测试。
5. **全量 CI**（`ci.sh` 19 阶段/65 target）未跑：本步验收按任务列出的 target + 静态门禁执行；
   其余回归由后续 S9 全量验证覆盖。
6. 计划文本提到 `scripts/readability/check_move_only.py` 在仓库内不存在（S0–S2 均未创建），
   本步以 `_meta/s3_equiv.py` 等价实现其口径（53 个定义逐字节 + 逐 token + 调用点/定义数核对），
   并输出逐函数 TSV，便于将来正式工具补建后复核。

---

## 11. 回滚

```bash
bash artifacts/rollback/P1_S3_20261202/_meta/rollback.sh          # dry-run
bash artifacts/rollback/P1_S3_20261202/_meta/rollback.sh --yes    # 还原 3 文件 + 删 3 新文件
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  replication_protocol_test tcp_robustness_test sql_rpc_version_test
```

回滚目标 = P1-S2 结束态：`tcp_transport.cpp` `84d3ae29…`、`CMakeLists.txt` `348c52ac…`、
`tcp_transport.h` `83e9266e…`（全程未变）。副本校验：
`cd artifacts/rollback/P1_S3_20261202 && sha256sum -c SHA256SUMS` → **3/3 OK**。

---

## 12. 证据索引（`artifacts/rollback/P1_S3_20261202/`）

| 文件 | 内容 |
|---|---|
| `MANIFEST.md` / `SHA256SUMS` / `FILELIST.tsv` / `files/` | 回滚基线（3 文件逐字节副本 + 校验） |
| `_meta/apply_s3_split.py` / `apply_s3_split.log` | 机械搬移脚本与输出（删除块 919 行、53 定义、after 哈希可重放复现） |
| `_meta/s3_equiv.py` / `_meta/evidence/s3_equiv.log` | 等价性 **56/56 PASS**（E1–E10） |
| `_meta/evidence/function_equivalence.tsv` | 53 函数逐项「逐字节/逐 token 相等」证据 |
| `_meta/moved_functions.tsv` | 53 函数 before 行号 → after 文件/行号 |
| `_meta/evidence/token_accounting.txt`、`state_before.txt`、`state_after.txt` | 行数/token 账、before/after 状态与 sha256 |
| `_meta/evidence/build_linux.log`、`build_linux_extra_tests.log`、`build_windows_bustub_replication.log` | 构建日志（RC=0） |
| `_meta/evidence/run_*_linux.log` | 5 个测试 target（44/44 用例 PASS） |
| `_meta/evidence/pre_change_verify_dir1_static.log`、`verify_dir1_static_after.log` | 门禁 before/after（逐字节相同，PASS） |
| `_meta/evidence/format_check_files.log`、`format_ratchet_full.log`、`format_ratchet_compare.txt` | 格式检查（改动文件 clean；ratchet 与 S2 逐项相同） |
| `_meta/evidence/check_layers.log`、`lint_docs.log` | 分层 / 文档门禁（PASS） |
| `_meta/after_files.sha256`、`_meta/tcp_transport.diff`、`_meta/cmake.diff`、`_meta/changed_files.diff` | after 哈希、改动面完整 diff |
| `_meta/analyze.py`、`collect_state.py` | 只读分析/证据汇总脚本 |
