# P1-S1 完成报告：平台 socket 层拆分（49b §3.3）

> **结论**：**P1-S1 通过**。平台 socket 原语已从 `tcp_transport.cpp` 拆到
> `socket_internal.h` + `socket_posix.cpp` + `socket_win32.cpp`，`tcp_transport.cpp` 只留调用
> （删掉一块 include 与一块实现，加 1 行 include + 17 行显式 `using`）。
> 等价性脚本 **92/92 PASS**（8 函数 × 2 平台函数体 token+文本逐字等价、调用点/锁/顺序逐 token 不变）；
> Linux + Windows 构建 rc=0；`replication_protocol_test` **Linux 10/10 PASS**；
> 额外回归 `tcp_robustness_test`（Linux 3/3、Windows 3/3）与 `log_replication_test`（Linux 9/9、Windows 9/9，
> 真 TCP 往返）全绿。**`tcp_transport.h` 零 diff，未做 S2 wire。**
> 静态门禁只剩**既有** `disk 25` 失败（`sql_state_machine.cpp`，来自并行 P0/49a 的注释改动，非 P1-S1）。
> **未回退**（没有 S1 导致的失败）；回退手册见 [`MANIFEST.md`](MANIFEST.md) §4 与 `_meta/rollback.sh`。

- 执行时间：2026-12-02 00:32–01:00（Asia/Shanghai）
- 基线目录：[`artifacts/rollback/P1_S1_20261202/`](.)
- before：S0b 格式化后工作区（`tcp_transport.cpp` sha256 `653dcf27…`）
- 上游依据：[`49b_readability_p1.md` §3.3 / §3.0 / §4.8 / §5.6](../../../../docs/整合/_drafts/49b_readability_p1.md)

---

## 1. 任务与边界

| 项 | 内容 |
|---|---|
| 目标 | 只拆平台 socket：把 `tcp_transport.cpp` 的平台 socket 辅助搬到内部头 + 两个平台 `.cpp` |
| 不动 | 行为 / 接口 / 公有头 / wire 帧格式 / disk 布局 / 测试 / `scripts/` / `ci.sh` |
| 边界 | **不做 S2（wire codec）**；`tcp_transport.cpp` 的 wire/ReplicaServer 代码仍在原位 |
| 函数体纪律 | 函数体逐字搬（只去掉 `#ifdef/#else/#endif` 预处理行），锁语句/调用点不变 |
| 回滚 | 3 个 before 副本 + `SHA256SUMS`；`rollback.sh` 默认 dry-run |

---

## 2. 改动面（5 个文件，`tcp_transport.h` 零 diff）

| # | 文件 | 动作 |
|---|---|---|
| 1 | `src/replication/tcp_transport.cpp` | 删除平台 include 块（原 36–53 行）与 socket helpers 区（原 59–271 行）；新增 `#include "socket_internal.h"` + 17 行显式 `using`（`bustub::replication` 作用域，保持原调用点逐字不变） |
| 2 | `src/replication/socket_internal.h`（新） | 声明 + 常量 + RAII，命名空间 `bustub::replication::tcp_internal`；平台头由它统一包含 |
| 3 | `src/replication/socket_posix.cpp`（新） | POSIX 实现：`CloseSocket`/`RecvAll`/`SendAll`/`EnsureWinsock`（no-op）/`SetSocketTimeouts`/`ConnectSocket`/`ShutdownSocket`/`WaitReadable` |
| 4 | `src/replication/socket_win32.cpp`（新） | winsock2 实现：同 8 个函数（`#ifdef _WIN32` 分支逐字） |
| 5 | `src/replication/CMakeLists.txt` | `if (WIN32) set(BUSTUB_SOCKET_SOURCES socket_win32.cpp) else () … socket_posix.cpp` + 源列表引用（+11 行） |
| — | `src/include/replication/tcp_transport.h` | **零 diff**（sha256 `83e9266e…` 前后相同） |

### 2.1 拆分映射（before 行号以 S0b 格式化后文件为准）

| before 区间 | 内容 | 去向 |
|---|---|---|
| 36–53 | `#ifdef _WIN32 winsock2/ws2tcpip + #pragma comment(lib,"ws2_32.lib") #else POSIX socket 头 #endif` | `socket_internal.h`（两分支整块逐 token 搬入，**107 tokens**） |
| 59–61 / 92–94 + 126 | `using Socket = SOCKET;` / `constexpr Socket kInvalidSocket`（两平台） | `socket_internal.h`（`#ifdef _WIN32` 二选一） |
| 62 / 95 | `CloseSocket` | `socket_posix.cpp` / `socket_win32.cpp`（逐字） |
| 63–73 / 96–109 | `RecvAll` | 同上（逐字） |
| 74–84 / 110–124 | `SendAll` | 同上（逐字，含 `MSG_NOSIGNAL`/`EINTR` 注释） |
| 85–91 / 125 | `EnsureWinsock`（winsock 初始化 / POSIX 空实现） | 同上（逐字） |
| 132–136 | `kSocketTimeoutMs=3000` / `kConnectTimeoutMs=500`（含注释） | `socket_internal.h` |
| 138–154 | `SetSocketTimeouts`（`#if defined(_WIN32)` 双分支） | 分支拆到两个平台 `.cpp`（逐字） |
| 156–160 | `kVoteTimeoutMs=200` / `kAppendTimeoutMs=500` | `socket_internal.h` |
| 162–166 | `SocketTimeoutScope`（RAII，析构恢复默认超时） | `socket_internal.h`（RAII 放头，按任务要求） |
| 168–172 | `SetNoDelay`（`TCP_NODELAY`） | `socket_internal.h`（`inline`；49b §4.8 白名单明确允许） |
| 174–235 | `ConnectSocket`（`#if defined(_WIN32)` 双分支：非阻塞 connect + 超时/NODELAY） | 分支拆到两个平台 `.cpp`（逐字） |
| 237–245 | `kAcceptPollMs=20`（含 use-after-close 长注释） | `socket_internal.h` |
| 247–254 | `ShutdownSocket`（`#if defined(_WIN32)`：`SD_BOTH` / `SHUT_RDWR`） | 分支拆到两个平台 `.cpp`（逐字） |
| 256–270 | `WaitReadable`（`#if defined(_WIN32)`：`select` / `poll`） | 分支拆到两个平台 `.cpp`（逐字） |

**8 个平台函数 × 2 平台 = 16 份函数体**，全部经 token + 文本（含注释）双重比较（见 §3 E4）。

---

## 3. 等价性证据（`_meta/s1_equiv.py`，92/92 PASS）

判据：before = **格式化后工作区**（S0b 产物）的逐字节副本；after = 当前树。
token 比较使用与 S0b `token_equiv.py` 同源的简化 C++ 词法（去注释/空白，保留字符串字面量）。

| # | 检查 | 结果 |
|---|---|---|
| E1a | before 副本 == S0b 格式化后工作区（sha256 `653dcf27…`） | PASS |
| E1b | `tcp_transport.h` 零 diff（sha256 前后相同） | PASS |
| E2a | after 恰有 1 行 `#include "socket_internal.h"` | PASS |
| E2b | after 恰有 17 行显式 `using` | PASS |
| **E2c** | **`tcp_transport.cpp` 除"删两块 + 加 include/using"外，token 序列逐 token 完全相等**（= 调用点 / 锁语句 / 语句顺序 / 其余全部代码 100% 未动） | **PASS** |
| E3 | 平台 include 块（18 行、两分支共 107 tokens）逐 token 搬入 `socket_internal.h` | PASS |
| E4 | 8 函数 × 2 平台：每平台"有效函数体"（去掉指令、只留该平台分支）与 `socket_posix.cpp`/`socket_win32.cpp` 同名函数体 **token 逐 token 相等**；函数体文本（含注释）归一化后也相等（16 组文本比较） | **PASS ×32** |
| E5 | 5 个超时常量 + `Socket` 别名 + `kInvalidSocket` + `SocketTimeoutScope` + `SetNoDelay` 逐 token/文本搬入头文件 | PASS |
| E6 | 头文件 8 个函数声明与 before 签名逐 token 一致 | PASS ×8 |
| E7 | 两个平台 `.cpp` 不含 `_WIN32` 条件、不含 `#ifdef/#endif` 指令 token、不含任何锁 token；`tcp_transport.cpp` 已无 `_WIN32` token（平台细节完全外移） | PASS |
| E8 | `tcp_transport.h` 零 diff 复检 | PASS |
| E9 | CMake 只有新增行（无删除/改写），含 WIN32 条件 + `BUSTUB_SOCKET_SOURCES` 二选一 + 源列表引用 | PASS |
| E10 | 17 个符号在 after 剩余代码中的使用次数与 before 去掉被搬定义后的次数 **逐一相等** | PASS ×17 |

### 3.1 token 账（去注释/空白）

| 项 | tokens |
|---|---:|
| `tcp_transport.cpp` before | 18947 |
| − 平台 include 块（36–53 行） | 107 |
| − socket helpers 区（59–271 行，含两平台实现） | 1278 |
| + `#include "socket_internal.h"` | 3 |
| + 17 行显式 `using` | 85 |
| **= after** | **17650**（18947 − 107 − 1278 + 3 + 85 = 17650 ✓） |
| 新文件：`socket_internal.h` / `socket_posix.cpp` / `socket_win32.cpp` | 336 / 571 / 658 = **1565** |

### 3.2 调用点计数（E10，定义外使用；排列为 before 全文件 / after 剩余 tcp / 新文件）

| 符号 | before | after tcp | 新文件 | 符号 | before | after tcp | 新文件 |
|---|---:|---:|---:|---|---:|---:|---:|
| `CloseSocket` | 16 | 8 | 9 | `Socket` | 38 | 21 | 29 |
| `RecvAll` | 4 | 2 | 3 | `kInvalidSocket` | 17 | 7 | 12 |
| `SendAll` | 3 | 1 | 3 | `kSocketTimeoutMs` | 7 | 2 | 7 |
| `EnsureWinsock` | 5 | 3 | 3 | `kConnectTimeoutMs` | 3 | 2 | 1 |
| `SetSocketTimeouts` | 6 | 3 | 6 | `kVoteTimeoutMs` | 3 | 2 | 1 |
| `ConnectSocket` | 4 | 3 | 3 | `kAppendTimeoutMs` | 3 | 2 | 1 |
| `ShutdownSocket` | 2 | 1 | 3 | `kAcceptPollMs` | 2 | 1 | 1 |
| `WaitReadable` | 2 | 1 | 3 | `SocketTimeoutScope` | 4 | 2 | 2 |
| `SetNoDelay` | 3 | 1 | 3 | | | | |

> 严格证明由 E2c 给出（逐 token 序列相等）；本表只是可读汇总。

---

## 4. 构建与测试

### 4.1 构建

| 平台 | 构建目录 / 工具链 | 命令 | 结果 |
|---|---|---|---|
| Linux (WSL Ubuntu 26.04) | `build-linux/`（Ninja + g++ 15.2.0，CMake 4.2.3） | `cmake --build build-linux -j16 --target replicationd raftctl bustub-replica replication_protocol_test` | **rc=0**（7 步：编 `socket_posix.cpp` + `tcp_transport.cpp`，链 lib + 4 target） |
| Windows (MinGW) | `build/`（Ninja + g++ 13.2.0 / MinGW-w64） | `cmake --build build --target bustub_replication replicationd raftctl bustub-replica replication_protocol_test` | **rc=0**（7 步：编 `socket_win32.cpp` + `tcp_transport.cpp`，链 lib + 4 target；`bustub_replication` 对象库也在其中） |

> Linux 只编 `socket_posix.cpp`、Windows 只编 `socket_win32.cpp`（CMake `if (WIN32)` 二选一）；
> 未参与编译的另一平台文件由 E4 静态等价 + 本机两平台构建/运行双向覆盖。

### 4.2 测试

| target | Linux | Windows |
|---|---|---|
| `replication_protocol_test`（任务要求） | **10/10 PASS**（188 ms） | 0 PASS / **1 SKIP**（"raw socket 测试只在 POSIX 上跑"，与 P0 口径一致） |
| `tcp_robustness_test`（socket 行为回归，额外） | **3/3 PASS**（372 ms） | **3/3 PASS**（1997 ms） |
| `log_replication_test`（真 TCP 往返，额外） | **9/9 PASS**（209 ms；bench 800 socket round-trips） | **9/9 PASS**（509 ms；bench 800 socket round-trips） |

> Windows 的 `log_replication_test` / `tcp_robustness_test` 全绿说明 `socket_win32.cpp` 的
> `SendAll/RecvAll/WaitReadable/ConnectSocket/CloseSocket` 在**真实运行期**同样工作。
> 原始日志：`_meta/evidence/run_*.log`、`build_*.log`。

---

## 5. 静态门禁

| 门禁 | 命令 | 结果 |
|---|---|---|
| 分层依赖 | `bash scripts/linux/check_layers.sh` | **PASS rc=0**（core 不依赖 harness；下层不依赖 `bustub_replica/*`） |
| 文档 lint | `python3 scripts/lint_docs.py` | **PASS rc=0**（92 个文件，链接/围栏/符号引用通过） |
| format（本次文件） | `bash scripts/linux/format_check.sh --files <4 文件>` | **PASS rc=0**（clang-format 19.1.5，4/4 clean） |
| format ratchet（全量） | `bash scripts/linux/format_check.sh` | rc=1，**14 个既有红**（与 S0b 终态红名单一致，无新增；本次文件不在红名单；新文件 `new=2` 均 clean） |
| dir1 静态 | `bash scripts/linux/verify_dir1.sh --static-only` | rc=1：**仅** S3b disk 25（`sql_state_machine.cpp`）失败；S2 崩溃点、S4b/S4c 61 API、S5 wire、S6 readyz、S7 CI 均 PASS（PASS=5 FAIL=1） |
| phase6 静态 | `bash scripts/linux/verify_phase6.sh --static-only` | rc=1：**仅** C1 disk 25 同一文件失败；S1 文件/A2/A3 API 65/61/S4 S3 契约/S5 CI 均 PASS |

### 5.1 既有失败辨析（**不是 P1-S1 引入**）

- `src/bustub_replica/sql_state_machine.cpp`：当前 sha256 `cdb6bb4d…` ≠ disk 基线 `352c7c16…`；
  文件 mtime `2026-12-01 23:59:57`，**早于 P1-S0（00:17）与 P1-S1（00:32）**；
  `docs/整合/49_代码可读性重构计划.md` §1.1 P0-3 记录了并行 P0（49a）"只加 8 条 WHY/CONTRACT 注释
  （diff 只有 `+//`）"，但 `artifacts/ci/p5_s1_baseline/disk_format.sha256` 未同步 rebaseline。
- P1-S1 的改动面（`find src scripts test tools -newermt '2026-12-02 00:30'`）只有本报告 §2 的 5 个文件，
  不含 `sql_state_machine.cpp`；按任务边界**不回滚他人改动、不改 disk 基线**，仅报告为既有失败。
- 详细辨析：`_meta/evidence/pre_existing_and_results.txt`。

---

## 6. 行数 / token / 体量指标

| 文件 | 行数 before → after | 字节 before → after | tokens before → after |
|---|---|---:|---:|
| `src/replication/tcp_transport.cpp` | **2774 → 2561（净 −213）** | 107621 → 101057（−6564） | **18947 → 17650（−1297）** |
| `src/replication/socket_internal.h`（新） | 0 → 109 | 0 → 3703 | 0 → 336 |
| `src/replication/socket_posix.cpp`（新） | 0 → 104 | 0 → 3168 | 0 → 571 |
| `src/replication/socket_win32.cpp`（新） | 0 → 112 | 0 → 3434 | 0 → 658 |
| 3 个新文件合计 | **+325** | +10305 | +1565 |
| `src/replication/CMakeLists.txt` | 91 → 102（+11） | 4027 → 4543 | — |
| `src/include/replication/tcp_transport.h` | 627 → 627（零 diff） | 29936 → 29936 | — |

> 净行数 = 2774 −（include 块 18 行 + 其后空行 1 行 + socket 区 213 行）+（include 1 行 + 注释 1 行 + using 17 行）
> = 2774 − 232 + 19 = **2561**。行数/token 明细见 `_meta/evidence/state.txt`。

---

## 7. 风险、偏差与后续

| # | 事项 | 说明 |
|---|---|---|
| 1 | `using` 实际 17 行（49b 文档写"约 10 行"） | 实际需要 17 个裸符号（`Socket`/`kInvalidSocket`/8 函数/5 常量/RAII/`SetNoDelay`）；用显式 using 而非 `using namespace`（49b §4.8 R3），调用点一字未改 |
| 2 | socket 区实际 59–271 行（文档写 57–271） | 57–58 是 `namespace {` 与空行，保留；文档行号是 S0b 前估计值，实际以格式化后工作区为准 |
| 3 | `SetNoDelay` 放头文件 `inline` | 49b §4.8 新定义白名单明确允许；两平台文本相同，避免复制或 `#ifdef` |
| 4 | `#pragma comment(lib, "ws2_32.lib")` 随 include 块进内部头 | 原样保留（MinGW/MSVC 语法）；Windows 链接另由 `src/CMakeLists.txt` 的 `ws2_32` 兜底 |
| 5 | `socket_win32.cpp` 在 Linux CI 不编译 | 本机已做 Windows 构建 + 3 个运行期测试覆盖；**Windows 全量 65 target 构建未跑**（超出本任务范围） |
| 6 | 全量 `ci.sh`（19 阶段/ASan/TSan/UBSan/Valgrind/coverage）未跑 | 按任务只要求 4 个 target 构建 + `replication_protocol_test`；额外补了 2 个 socket 相关运行期测试 |
| 7 | 既有静态门禁失败（disk 25） | 见 §5.1，来自并行 P0/49a，不是 S1；format 全量 14 红同为既有（S0b 已在 REPORT §7.2 登记） |
| 8 | 后续步骤 | S2 wire codec 未做；`tcp_transport.cpp` 仍是 wire/ReplicaServer 主 TU（2561 行），S2/S3 继续拆 |

---

## 8. 回退

- 回退脚本：`bash artifacts/rollback/P1_S1_20261202/_meta/rollback.sh`（默认 dry-run；`--yes` 落盘）。
- 手工步骤 / 校验命令 / 恢复判据：见 [`MANIFEST.md`](MANIFEST.md) §4。
- 回退动作只有：还原 `tcp_transport.cpp` + 复制层 `CMakeLists.txt`，删除 3 个新增文件；
  `tcp_transport.h` 本就零 diff，无需还原（副本仅作校验/误改兜底）。

---

## 9. 证据索引

| 证据 | 路径 |
|---|---|
| 等价性脚本 + 实测 | `_meta/s1_equiv.py`、`_meta/s1_equiv.log`（**RESULT: PASS，92 项**） |
| before→after diff | `_meta/tcp_transport.diff` |
| 被搬走原文 | `_meta/moved_include_block.txt`、`_meta/moved_socket_block.txt` |
| 落盘脚本 | `_meta/apply_s1_split.py`（先断言 before 一致，再机械搬移） |
| 行数/token/二进制/环境 | `_meta/evidence/state.txt` |
| 既有失败辨析 + 构建测试汇总 | `_meta/evidence/pre_existing_and_results.txt` |
| 构建日志 | `_meta/evidence/build_linux.log`、`build_windows.log`（+ extra tests） |
| 测试日志 | `_meta/evidence/run_replication_protocol_test_{linux,windows}.log`、`run_tcp_robustness_test_*.log`、`run_log_replication_test_*.log` |
| 静态门禁日志 | `_meta/evidence/verify_dir1_static.log`、`verify_phase6_static.log`、`check_layers.log`、`lint_docs.log` |
| format 日志 | `_meta/evidence/format_check_files.log`、`format_ratchet_full.log` |
| after 哈希 | `_meta/after_files.sha256` |
| 回退 | `_meta/rollback.sh`、`SHA256SUMS`、`MANIFEST.md` |

**报告生成时间**：2026-12-02 01:00（Asia/Shanghai）；**未回退（S1 无失败）；S2 未开始。**
