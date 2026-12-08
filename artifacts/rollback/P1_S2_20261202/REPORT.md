# P1-S2 完成报告 — wire codec 拆分（49b §3.4）

> **结论**：**PASS**。`tcp_transport.cpp` 的 wire 编解码层（帧格式 + 42 组 Encode/Decode +
> `FillAppendEntries`，46 个函数）已机械搬入 `wire_codec.cpp` / `wire_codec_internal.h`
> （`bustub::replication::tcp_internal`），**函数体逐字、wire 常量/帧格式零改动**，
> `tcp_transport.cpp` 只删块 + 加 1 include + 48 行显式 using；`tcp_transport.h` 零 diff；
> `verify_dir1.sh` S5 只重指路径（断言条件逐 token 未改）。
> 等价性 **52/52** 项 PASS（含 **43/43** 纯 wire 函数体逐字节/逐 token 相等、**46/46** 含帧函数），
> Linux 4 个要求 target + 2 个测试 target 构建/测试全绿，Windows `bustub_replication` 编译通过，
> `verify_dir1.sh --static-only` 的 **S5/wire PASS**（disk 25 为既有失败，见 §8.3）。
> **未做 S3**（`ReplicaServer`/`TcpTransport`/`tls_server_thread` 一行未动，E10 证据）。

| 项 | 值 |
|---|---|
| 阶段 | P1（49b）**S2：wire codec** |
| 基线 | `artifacts/rollback/P1_S2_20261202/`（P1-S1 after，4 文件备份） |
| before `tcp_transport.cpp` | 2561 行 / 101057 B / 17650 tokens / sha256 `b20d5e1d…` |
| after `tcp_transport.cpp` | 1712 行 / 70755 B / 10798 tokens / sha256 `84d3ae29…` |
| 新 `wire_codec.cpp` | 876 行 / 31659 B / 6786 tokens / sha256 `be69690b…` |
| 新 `wire_codec_internal.h` | 145 行 / 7350 B / 1227 tokens / sha256 `3e0d57c5…` |
| 被搬函数 | **46 个** = 42 组 Encode/Decode（21 对）+ `FillAppendEntries`（= **43 个纯 wire**）+ 帧读/写/常量时间比较 3 个 |
| 等价性 | **52/52 检查 PASS**；43/43 函数体逐字节+逐 token；46/46 逐字节 |
| 测试 | `replication_protocol_test` 10/10 PASS；`tcp_robustness_test` 3/3 PASS（另 3 个 wire 相关 target 全绿） |
| 门禁 | `verify_dir1.sh --static-only`：**S5 wire PASS**；整体 PASS=5/FAIL=1 与 before **逐字节相同**（FAIL 仍是既有 disk 25） |
| 回滚 | 一条命令：`bash artifacts/rollback/P1_S2_20261202/_meta/rollback.sh --yes` |

---

## 1. 依据与边界

- **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.4（S2）](../../../../docs/整合/_drafts/49b_readability_p1.md)：
  新增 `wire_codec_internal.h` + `wire_codec.cpp`，搬 `MsgType`/`ByteWriter`/`ByteReader`/帧/42 codec/
  `FillAppendEntries`；`tls_server_thread` 除外（S3）；S5 门禁重指；43 个编解码定义逐字等价。
- **纯移动原则（§3.0）**：只搬定义，不改 token、不改调用点、不改常量；新增文件只含
  `namespace` 开闭 + include + 从原文件逐字截取的文本。
- **本次范围**：S2 一步。**不做 S3**（ReplicaServer 服务端拆分/tls_server_thread 迁移）、
  不做 S8（format 收尾/CMake 分组重排）、不做 S9（文档/脚本锚点更新）。
- **平台**：WSL Ubuntu（构建 + 测试 + 静态门禁）、Windows MinGW（`bustub_replication` 编译）。

---

## 2. 改动面

| 文件 | before | after | 变化 |
|---|---|---|---|
| `src/replication/tcp_transport.cpp` | 2561 行 / `b20d5e1d…` | 1712 行 / `84d3ae29…` | **−900 行 wire 块 +1 include +2 注释 +48 using**（净 −849 行） |
| `src/replication/wire_codec.cpp` | — | 876 行 / `be69690b…` | **新增**：常量 + `ByteReader` + 46 个函数体 |
| `src/replication/wire_codec_internal.h` | — | 145 行 / `3e0d57c5…` | **新增**：`MsgType` + `ByteWriter` + 46 个声明 |
| `src/replication/CMakeLists.txt` | 102 行 / `a93a5e22…` | 105 行 / `348c52ac…` | **+3 行**（2 注释 + `wire_codec.cpp`） |
| `scripts/linux/verify_dir1.sh` | 410 行 / `ae94c60a…` | 411 行 / `2ffd42bc…` | S5 transport 路径重指 + 1 行注释 + 2 条提示文字同步 |
| `src/include/replication/tcp_transport.h` | 627 行 / `83e9266e…` | 627 行 / `83e9266e…` | **零 diff**（sha256 相同；61 条兼容 API 不受影响，门禁 S4b/S4c PASS） |

完整 diff：`_meta/tcp_transport.diff`（964 行）、`_meta/cmake.diff`（9 行）、`_meta/verify_dir1.diff`（22 行）。
逐字节重建证据：**E2d** 证明 `after == before − wire 块 + 1 include + 2 注释 + 48 using`
（除这 51 行新增/900 行删除外**没有任何其他改动**）。

---

## 3. 拆分映射（before 行号 = P1-S1 after 工作区）

| before `tcp_transport.cpp` | 内容 | after 去向 |
|---|---|---|
| 59–89（31 行） | Wire format v2 注释 + 全部 wire 常量（`kMagic`/`kProtocolVersion`/`kFrameHeaderBytes`/`kMaxBodyBytes`/`kMaxEntriesPerRequest`/`kMaxPayloadBytes`/`kMaxSnapshotChunkBytes`/`kAppendEntryOverheadBytes`/`kAppendFrameReserveBytes`） | `wire_codec.cpp:35-64`（逐字） |
| 90–118（29 行） | `enum class MsgType : uint8_t`（1..24，含 C6 的 23/24） | `wire_codec_internal.h:37-65`（逐字） |
| 120–147（28 行） | `class ByteWriter`（小端写字节器） | `wire_codec_internal.h:67-94`（逐字） |
| 149–233（85 行） | `class ByteReader`（小端读字节器；只被实现使用） | `wire_codec.cpp:66-150`（逐字） |
| 235–957（723 行） | **46 个函数**：`WriteFrame`、`ReadFrame`、42 个 Encode/Decode、`ConstantTimeEquals`、`FillAppendEntries` | `wire_codec.cpp:152-874`（723 行，与 before 235–957 行数相同；逐字） |
| 958（空行） | 块后分隔空行 | 随块删除（保持 `namespace {` 与 B6 注释间 1 个空行） |
| 959–968 | `tls_server_thread` 注释 + 定义（B6/T05） | **留在 `tcp_transport.cpp`**（S3 才搬；after 第 110-119 行） |

`wire_codec.cpp` 头（1–34 行）= 文件头注释 + `#include "wire_codec_internal.h"` + 标准/项目 include +
`namespace bustub::replication::tcp_internal {`；尾 876 行 = `}  // namespace …`。
`wire_codec_internal.h` 头（1–36 行）= 文件头注释 + `#pragma once` + include + namespace 开；
96–143 行 = 46 个函数声明（由 before 定义签名机械生成，逐 token 相等，E3e）。

### 3.1 为什么是 46 而不是只有 43

- **43 个纯 wire 函数**（本步验收口径）= 42 个 `Encode*/Decode*`（21 对）+ `FillAppendEntries`。
  函数体逐字节 + 逐 token **43/43 相等**（E3d）。
- 同块内另有 3 个帧 I/O / 安全比较函数 `WriteFrame`、`ReadFrame`、`ConstantTimeEquals`：
  它们与 42 codec 同属「帧格式层」，不搬走则 `tcp_transport.cpp` 仍会残留第二份 wire 实现
  （帧头写入点会变成 >1 处，直接违反 S5g 断言）。因此一并搬走，**46/46 逐字节相等**（E3c）。

### 3.2 `tcp_transport.cpp` 的 48 行显式 using

剩余代码还用到 48 个 wire 符号：`MsgType`、`ByteWriter`、`WriteFrame`、`ReadFrame`、
`ConstantTimeEquals`、`FillAppendEntries` + 42 个 codec（E6d 机械核对：**using 集合 == after
实际使用集合**，无多无少）。按 49b §4.8 R3「限定名 + 显式 using」原则逐符号引入
（`tcp_transport.cpp:59-106`，48 行），调用点逐字保留；`FillAppendEntries` 在 ctor 里仍以
`&FillAppendEntries` 引用（E6f）。
> 计划 §3.12 里写的「25 处 using」是拆分前估计值；按符号机械统计实际是 48 处
> （6 个基础符号 + 42 codec），以实测为准。

---

## 4. 实现要点（机械搬迁纪律）

1. **纯截取，不重排**：`apply_s2_split.py` 先断言工作区与 before 副本逐字节一致，再按行号/锚点
   截取块，三个文件只做「删除/插入」，函数体不经过任何手工编辑。
2. **行尾保持 LF**：仓库源文件是 LF；脚本以 UTF-8 + LF 写盘（避免 Windows 上 `write_text`
   把整文件行尾改成 CRLF 产生假 diff）。
3. **格式**：三个改动文件 `clang-format 19.1.5 --dry-run --Werror` 干净
   （`format_check.sh --files` rc=0）；全量 ratchet 红名单与 S1 基线**完全相同**（见 §8.4）。
4. **CMake 加源**：`bustub_replication` OBJECT 库源列表 `tcp_transport.cpp` 之后 +3 行
   （2 行注释 + `wire_codec.cpp`），CMake 自动 reconfigure（构建日志 `[0/1] Re-running CMake...`）。
5. **门禁重指**：`verify_dir1.sh` 的 `static_gate_wire()` 里
   `local transport="src/replication/tcp_transport.cpp"` → `"src/replication/wire_codec.cpp"`；
   S5b/S5c 失败提示文字同步为 `wire_codec.cpp`；新增 1 行说明注释。
   **9 条断言（S5a–S5j）的 grep 模式、计数、顺序、版本检查逐 token 未改（E8b）。**
   S5g 的通配 `src/replication/*.cpp` 保持不动，`frame.PutU32(kMagic);` 仍恰好 1 处（E5a）。
6. **`tls_server_thread` 不外移**：S3 才处理；本步 after 仍留在 `tcp_transport.cpp` 匿名命名空间（E6c/E10）。

---

## 5. 等价性证据（`_meta/s2_equiv.py`，RESULT: PASS，52/52）

原始输出：`_meta/evidence/s2_equiv.log`；逐函数清单：`_meta/evidence/function_equivalence.tsv`。

| ID | 证据 | 结果 |
|---|---|---|
| E1a | before 副本 sha256 == 登记的 P1-S1 after 基线 | PASS |
| E1b | `tcp_transport.h` 与备份逐字节一致（零 diff） | PASS |
| E1c/D | 两个新文件存在、`#pragma once` 恰好 1 个 | PASS |
| E2a–D | after == before − wire 块 + 1 include + 2 注释 + 48 using 的**逐字节重建**（无其他改动） | PASS |
| E3a | 纯 wire 函数恰好 **43** 个（42 codec + Fill） | PASS |
| E3b | 43 个全部出现在 `wire_codec.cpp` | PASS |
| **E3c** | **46/46 函数定义逐字节相等**（43 纯 wire + 3 帧函数） | PASS |
| **E3d** | **43/43 纯 wire 函数体逐字节 + 逐 token 相等** | PASS |
| E3e/F | 头文件 46/46 声明 token == before 定义签名；声明数恰 46 | PASS |
| E4a–F | wire 常量块逐 token；9 条常量行逐字在 `wire_codec.cpp`；`MsgType` 24 项编号逐 token/逐项；`ByteWriter`/`ByteReader` 逐字 | PASS |
| E5a | 全仓 `src/replication/*.cpp` 中 `frame.PutU32(kMagic);` 仍恰好 **1** 处 | PASS |
| E5b | 帧头写入顺序 magic→version→type→reserved→body_len→body 不变 | PASS |
| E5c | 帧头 magic/version 校验逻辑文本不变 | PASS |
| E6a–F | `tcp_transport.cpp` 无任何 wire 定义残留；using 集合 == 使用集合（48）；`&FillAppendEntries` 调用点不变 | PASS |
| E7a–C | CMakeLists.txt 逐字节 == before + 3 行；`wire_codec.cpp` 恰 1 处；`tcp_transport.cpp` 仍在源列表 | PASS |
| E8a–C | S5 路径已重指；S5 断言条件逐 token 未改；全文件仅 7 行 diff（路径 1-/1+、提示 2-/2+、注释 1+） | PASS |
| E9a | token 守恒：`before = after + 被搬块 − 新增 include/using`（17650 = 10798 + 7095 − 243） | PASS |
| E10a–C | **未做 S3**：`ReplicaServer`/`TcpTransport`/`SocketHandle` 成员函数集合不变；`tls_server_thread` 次数不变；S3 新文件不存在 | PASS |

### 5.1 函数体逐字统计（43 个纯 wire 函数）

- 43 个函数定义合计 **602 行 / 23179 B（不含行尾换行）/ 5761 tokens**；
  46 个函数合计 **650 行 / 24871 B / 6193 tokens**。
- 逐项 sha256/行数/token 见 `_meta/evidence/function_equivalence.tsv`（46 行）
  与 `_meta/moved_functions.tsv`（before 行号映射）。
- 结论：**token/函数体等价 43/43，且逐字节相等**（强于 token 级等价）。

---

## 6. 构建证据

### 6.1 Linux（WSL Ubuntu，Ninja / RelWithDebInfo / g++ 15.2.0）

```bash
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  replication_protocol_test tcp_robustness_test
```

`_meta/evidence/build_linux.log`：

```text
[0/1] Re-running CMake...
[1/9] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/wire_codec.cpp.o
[2/9] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/tcp_transport.cpp.o
[3/9] Linking CXX static library lib/libbustub.a
[4/9] Linking CXX executable bin/raftctl
[5/9] Linking CXX executable test/tcp_robustness_test
[6/9] Linking CXX executable bin/bustub-replica
[7/9] Linking CXX executable bin/replicationd
[8/9] Linking CXX executable test/replication_protocol_test
LINUX_BUILD_RC=0
```

产物（after）：

| target | 文件 | bytes |
|---|---|---:|
| replicationd | `build-linux/bin/replicationd` | 106615344 |
| raftctl | `build-linux/bin/raftctl` | 10360104 |
| bustub-replica | `build-linux/bin/bustub-replica` | 106063624 |
| replication_protocol_test | `build-linux/test/replication_protocol_test` | 114139832 |
| tcp_robustness_test | `build-linux/test/tcp_robustness_test` | 18214304 |

另追加构建 3 个 wire 相关 target（`_meta/evidence/build_linux_extra_tests.log`，RC=0）：
`append_batch_test` / `sql_rpc_version_test` / `chunked_snapshot_test`。

### 6.2 Windows（MinGW g++ 13.2.0 / Ninja 1.12.1 / cmake 3.31.6）

```powershell
cmake --build build -j8 --target bustub_replication
```

`_meta/evidence/build_windows_bustub_replication.log`：

```text
[0/1] Re-running CMake...
[1/3] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/wire_codec.cpp.obj
[2/3] Building CXX object src/replication/CMakeFiles/bustub_replication.dir/tcp_transport.cpp.obj
WINDOWS_BUILD_RC=0
```

（按任务口径只编译 Windows `bustub_replication`；未跑 Windows 测试/全 target。）

---

## 7. 测试证据

| 测试 | 用例 | 结果 | 日志 |
|---|---|---|---|
| `replication_protocol_test`（**要求**） | 10 tests / 1 suite（wire 字节级 10 用例） | **10/10 PASS**（188 ms，RC=0） | `_meta/evidence/run_replication_protocol_test_linux.log` |
| `tcp_robustness_test`（**要求**） | 3 tests / 1 suite | **3/3 PASS**（372 ms，RC=0） | `_meta/evidence/run_tcp_robustness_test_linux.log` |
| `append_batch_test`（追加） | 2 tests | 2/2 PASS（RC=0） | `_meta/evidence/run_append_batch_test_linux.log` |
| `sql_rpc_version_test`（追加） | 10 tests | 10/10 PASS（RC=0） | `_meta/evidence/run_sql_rpc_version_test_linux.log` |
| `chunked_snapshot_test`（追加） | 9 tests / 2 suites | 9/9 PASS（RC=0） | `_meta/evidence/run_chunked_snapshot_test_linux.log` |

5 个测试 target 共 **34 个用例全 PASS**，覆盖帧字节级（protocol）、连接健壮性、批量 AppendEntries
分批（`FillAppendEntries`；含 build 预算/上限路径）、SQL RPC 版本协商（`kProtocolHello/Reply`）、
分块快照编解码。

---

## 8. 门禁证据

### 8.1 `verify_dir1.sh --static-only`（任务要求）

命令：`bash scripts/linux/verify_dir1.sh --static-only`
日志：`_meta/evidence/verify_dir1_static_after.log`（before：`pre_change_verify_dir1_static.log`）

```text
[dir1] PASS  S5 wire 常量不变（kMagic/kProtocolVersion=3/帧头单处+顺序/版本 0.4.0+4）
[dir1] FAIL  S3b disk 25 字节格式不变（25 个文件 sha256）  [bad=['src/bustub_replica/sql_state_machine.cpp']]
[dir1] checks: PASS=5 FAIL=1
[dir1] RESULT: FAIL
```

- **S5/wire：PASS**（读的是重指后的 `wire_codec.cpp`；S5a–S5j 全部条件成立）。
- **before/after 输出逐字节相同**：`diff pre_change_verify_dir1_static.log verify_dir1_static_after.log`
  → **IDENTICAL**。即本次拆分没有改变任何一条门禁结论。

### 8.2 S5 断言未改的证明

`_meta/verify_dir1.diff` 只有 7 行变化：
`-（旧路径）` / `+（说明注释）` / `+（新路径）` / S5b、S5c 两条失败提示文字 2-/2+；
9 条断言的 grep 模式、`grep -RcF` 计数、行号顺序比较、version.h 版本检查**逐 token 未改**
（`_meta/s2_equiv.py` E8b）。S5g 通配范围保持 `src/replication/*.cpp`。

### 8.3 disk 25 属**既有失败**（与本步无关）

- 失败文件：`src/bustub_replica/sql_state_machine.cpp`（disk 25 字节格式基线哈希不符）。
- **before 基线同样失败、同样文件、同样输出**（见 `pre_change_verify_dir1_static.log`，与 after 逐字节相同）。
- 本 S2 没有改动 `src/bustub_replica/` 下任何文件（E2d/E10 可证）；按 49b §4.3 约定，该红点由
  既有的 SQL 状态机基线问题负责，**不计入 P1-S2 失败**。
- 交叉证据：P1-S1 自己的门禁日志（`../P1_S1_20261202/_meta/evidence/verify_dir1_static.log`）里
  同样是 `S3b FAIL bad=['src/bustub_replica/sql_state_machine.cpp']` + `S5 PASS` + `RESULT: FAIL`。

### 8.4 clang-format / 分层

| 检查 | 命令 | 结果 |
|---|---|---|
| 改动文件格式 | `format_check.sh --files tcp_transport.cpp wire_codec.cpp wire_codec_internal.h` | **PASS**（3/3 clean，clang-format 19.1.5） |
| 全量 ratchet | `format_check.sh` | rc=1，**红名单与 S1 基线逐行相同**（14 个既有 debt/欠账文件，均非本次文件）；仅提示行 `new=2→3`（新增 `wire_codec.cpp` 计入新文件检查，且 clean） |
| 分层 | `check_layers.sh` | **PASS**（core 不依赖 test harness；下层不依赖 `bustub_replica/*`） |

---

## 9. 行数 / token 账

| 文件 | 行数 | bytes | tokens |
|---|---:|---:|---:|
| `tcp_transport.cpp` before | 2561 | 101057 | 17650 |
| `tcp_transport.cpp` after | 1712 | 70755 | 10798 |
| 被搬 wire 块（before 59–957） | 899 | 32369 | **7095** |
| `wire_codec.cpp`（新） | 876 | 31659 | 6786 |
| `wire_codec_internal.h`（新） | 145 | 7350 | 1227 |

**token 守恒（E9a）**：17650 = 10798 + 7095 −（3 include + 240 个 using tokens）= 17650 ✅
（`+1 include` = 3 tokens；48 行 using = 48×5 = 240 tokens；2 行注释 0 tokens。）

- `tcp_transport.cpp` 净减 **849 行**（−900 删除 +51 新增）；tcp 层从 2561 → **1712 行**。
  wire 内容移至 2 个内部文件（876 + 145 = **1021 行**；其中 145 行是头文件声明/类型/文档开销）。
- 43 个纯 wire 函数体 tokens = **5761**；46 个（含帧函数）= **6193**（E3 摘要）。

---

## 10. 未做 / 已知限制

1. **未做 S3**：`ReplicaServer` 服务端/`tls_server_thread` 未迁移（E10a–E10c 证据）；
   `tcp_transport.cpp` 仍有 1712 行（`SocketHandle` + `ReplicaServer` + `TcpTransport`）。
2. **未做 S8**：CMake 分组重排/format 全量收尾不在本步；`format_check.sh` 全量仍有 14 个既有红
   （与 S1 完全一致，无新增）。
3. **未做 S9**：`scripts/run_project_step_by_step.py` 等文档/脚本锚点仍指向 `tcp_transport.cpp`
   （按 49b §3.11 属 S9 范围；本步只重指了活门禁 `verify_dir1.sh` S5）。
4. **Windows**：按任务口径只编译 `bustub_replication`（OBJECT 目标），未构建/运行 Windows 全 target。
5. **全量 CI**（`ci.sh` 19 阶段/65 target）未跑：本步验收按任务列出的 target + 静态门禁执行；
   其余回归由后续 S9 全量验证覆盖。
6. `verify_dir1.sh` 的 disk 25 红点（`sql_state_machine.cpp`）为**既有失败**，本步未修（任务明确另行说明）。
7. 计划 §3.4/§4.8 提到的 `scripts/readability/check_move_only.py` 目前仓库内**不存在**
   （S0/S1 均未创建；S1 以 `_meta/s1_equiv.py` 自证）。本次以 `_meta/s2_equiv.py` 等价实现
   `--only codec` 口径（43 个定义逐字节 + 逐 token），并输出逐函数 TSV，便于将来正式工具补建后复核。

---

## 11. 回滚

```bash
bash artifacts/rollback/P1_S2_20261202/_meta/rollback.sh          # dry-run
bash artifacts/rollback/P1_S2_20261202/_meta/rollback.sh --yes    # 还原 4 文件 + 删 2 新文件
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  replication_protocol_test tcp_robustness_test
```

回滚目标 = P1-S1 结束态：`tcp_transport.cpp` `b20d5e1d…`、`CMakeLists.txt` `a93a5e22…`、
`verify_dir1.sh` `ae94c60a…`、`tcp_transport.h` `83e9266e…`（全程未变）。
副本校验：`cd artifacts/rollback/P1_S2_20261202 && sha256sum -c SHA256SUMS` → 4/4 OK。

---

## 12. 证据索引（`artifacts/rollback/P1_S2_20261202/`）

| 文件 | 内容 |
|---|---|
| `MANIFEST.md` / `SHA256SUMS` / `FILELIST.tsv` / `files/` | 回滚基线（4 文件逐字节副本 + 校验） |
| `_meta/apply_s2_split.py` / `apply_s2_split.log` | 机械搬移脚本与输出（块 59–957、46 函数、48 using、after sha） |
| `_meta/moved_wire_block.txt` / `moved_functions.tsv` | 被搬块原文 / 46 函数逐项清单 |
| `_meta/s2_equiv.py` / `evidence/s2_equiv.log` | 等价性 52/52 PASS（E1–E10） |
| `_meta/evidence/function_equivalence.tsv` | 46 函数逐项「逐字节/逐 token 相等」证据 |
| `_meta/evidence/token_accounting.txt`、`state.txt` | 行数/token 账、改动面、构建产物、环境 |
| `_meta/tcp_transport.diff` / `cmake.diff` / `verify_dir1.diff` | 三处改动的完整 diff |
| `_meta/evidence/build_linux.log`、`build_linux_extra_tests.log`、`build_windows_bustub_replication.log` | 构建日志（RC=0） |
| `_meta/evidence/run_*_linux.log` | 5 个测试 target 运行日志（34/34 用例 PASS） |
| `_meta/evidence/verify_dir1_static_after.log` / `pre_change_verify_dir1_static.log` | 门禁 after/before（逐字节相同） |
| `_meta/evidence/format_check_files.log` / `format_ratchet_full.log` / `check_layers.log` | 格式/分层检查 |
| `_meta/after_files.sha256` | after 6 文件 sha256（5 改/增 + 冻结头） |
