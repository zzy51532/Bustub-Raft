# 目标 A 一周实施方案：抽公共件 + 可观测性 + 参数化 N + 文档门禁

> 对应评审文档 [`优化评审-实际使用与代码整洁度.md`](优化评审-实际使用与代码整洁度.md) 的
> **目标 A（课程/面试/团队演示，1 周内）**。本方案只做“结构 + 可观测 + 测试 + 文档”四类改动，
> **不改线协议、不改磁盘格式、不改 Raft 语义**；mTLS、成员变更、在线备份明确不做，只在文档边界里写清。
>
> 目标：让代码“好讲、好改、可观测”，同时保持 124 个现有用例全绿、TSan 0 races、
> 线协议/磁盘字节完全不变。

---

## 0. 验收标准（DoD）

> **实施记录（滚动更新）**
>
> | 任务 | 状态 | 日期 | 结果 |
> |---|---|---|---|
> | D1 C4：`byte_order` + `file_util` | ✅ 完成 | 2026-11-22 | 新增 `byte_order.h`、`file_util.{h,cpp}`；迁移 `hard_state/snapshot_file/snapshot_store/wal_file/wal_log`；新增 `file_util_test` 3 项；Linux 过滤集 **127/127**；全量 CI 通过（TSan 0 races，覆盖 84.0%（3400/4050））；Windows 构建 + `file_util_test` 通过 |
> | D2 C2：`raft_types` 解耦 | ✅ 完成 | 2026-11-22 | 新增 `raft_types.h`（Role/RoleName）；核心头改依赖 `wal_entry.h`/`raft_types.h`；补 `TcpTransport` 前置声明；6 个测试补显式 `replicated_wal.h`（去掉传递依赖）；新增 `check_layers.sh` 分层检查并接入 CI；quick CI（build/unit/layer/stress）通过；Windows 构建 + 关键测试通过 |
> | D3 C3：`wal_record` 单一记录格式 | ✅ 完成 | 2026-11-22 | 新增 `wal_record.{h,cpp}`（`RecordFormat` 参数化 WAL1/WALR）；`wal_file`/`wal_log` 的编码/头解析/CRC 校验/C 扫描统一；新增 `wal_record_test` 3 项（两种格式 golden 字节 + 损坏/截断/超限）；过滤集 **130/130**；quick CI 通过；Windows 构建 + 关键测试通过；磁盘字节完全不变 |
> | D4 U10：日志级别 + 关键事件 | ✅ 完成 | 2026-11-22 | `LogLevel` 增加 `kDebug`；`Logger::ParseLevel/SetSink/MinLevel`；`--log-level debug|info|warn|error`（默认 info，未 Configure 默认 warn）；新增事件：election_start/win/abort、step_down、snapshot_start/complete/fail、wal_gc、snapshot_install_done、persist_fail；`log_test` 2 项；quick CI 通过；Windows 构建 + 测试通过 |
> | D5 U11：指标补齐 | ✅ 完成 | 2026-11-22 | 新增 `raft_apply_lag`、`raft_propose_failures_total`、`raft_rpc_{requests,errors,latency}`（按 type）、`raft_follower_lag_entries`、`raft_snapshot_send_ratio`、`raft_wal_append_seconds`、`raft_snapshot_send_seconds`；`TcpTransport` 增加 `RpcKind/RpcScope`；`metrics_test` 扩展；新增 [`docs/指标说明.md`](指标说明.md)；quick CI 通过；Windows 构建 + 测试通过 |
> | D6 T1/T5 | ⬜ 未开始 | - | - |
> | D6 T1 + T5 | ✅ 完成 | 2026-11-22 | T1：新增 `multi_node_test`（N=5：选举+复制、挂 2 个仍可写、挂 3 个失 quorum），3/3 通过；T5：新增 `scripts/lint_docs.py` + `lint_docs.sh`（链接/围栏/`Func@行号` 符号检查），当前 26 个文档全部通过，已接入 CI `docs check`；quick CI（build/unit/layer/docs/stress）通过 |
> | D7 C12 + 全量收尾 | ✅ 完成 | 2026-11-23 | 按 `.clang-format` 格式化复制层 45 个文件（Windows LLVM clang-format 19.1.5）；新增 `scripts/linux/format_check.sh` 接入 CI；全量 CI **PASS**（137/137 单测、p4/p5、stress×10、ASan/TSan 0 races/UBSan/Valgrind、docs check、coverage）；N=3 无头演示剧本跑通并生成 `artifacts/showcase-d7/report.md` |


| 项 | 目标 |
|---|---|
| 构建 | Linux `build-linux`、Windows `build` 全量构建通过 |
| 现有测试 | 137/137 全绿（124 原有 + 13 新增；不改原断言语义） |
| 新增测试 | ≥ +8：`file_util_test`(3)、`wal_record_test`(3)、`log_test`(2)、`multi_node_test`(4) → 约 132 |
| 网络/磁盘兼容 | 旧 WAL 文件、旧快照可读；WalFile（WAL1）与 WalLog（WALR）各自的 magic/version/字节布局不变（两种格式的 golden fixture 证明） |
| 分层 | `tcp_transport.h` / `wal_file.h` / `snapshot_file.h` / `wal_writer.h` 不再 include `replicated_wal.h` |
| 可观测 | `--log-level debug|info|warn|error` 生效；`/metrics` 新增 RPC/apply-lag/WAL 延迟等 ≥8 个指标 |
| 参数化 N | C++ 测试覆盖 N=5 的选举/复制/quorum 丢失/恢复 |
| 文档门禁 | `scripts/linux/lint_docs.sh` 在 CI 跑通；所有相对链接与符号引用可解析 |
| 格式化 | `clang-format --dry-run --Werror` 对 `src/replication`、`src/include/replication` 通过 |
| 性能 | 本阶段不承诺提速；但改动后 `verify_p5.sh`、P4 演练数字不下降超过 10% |

---

## 1. 总体顺序与依赖

```text
D1  C4 file_util + byte_order        （所有落盘代码的地基）
D2  C2 raft_types 解耦 + include 清理 （为 C3/U11 铺路）
D3  C3 wal_record 单一实现 + golden   （依赖 byte_order/wal_entry）
D4  U10 日志级别 + 关键事件           （依赖 C2：core 不反向依赖 harness）
D5  U11 指标补齐                      （依赖 C4? 不；依赖 metrics/RPC 结构）
D6  T1 多节点测试 + T5 文档检查脚本
D7  C12 clang-format + 全量 CI + 文档更新 + buffer
```

**先做 C4/C2，再做 C3**：C3 需要 `wal_entry.h`、`lsn_t`、`kMaxPayloadBytes` 的单一来源；
C4 的 `file_util` 也会被 C3 的扫描/截断逻辑用到。
**U10/U11 放在拆分层之后**：否则会往 2925 行的 `tcp_transport.cpp` 里继续加代码，越拆越乱。
**T1 放最后**：它依赖重构后的公共件和多节点控制台经验。

---

## 2. D1：C4 抽 `file_util` + `byte_order`

### 2.1 现状（重复清单）

| 重复函数 | 出现位置 | 次数 |
|---|---|---|
| `PutU32/GetU32` | `hard_state.cpp:38/44`、`snapshot_file.cpp:40/52`、`wal_log.cpp:44/56`、`wal_file.cpp:36/48` | 4 份 |
| `PutU64/GetU64` | `snapshot_file.cpp:46/60`、`wal_log.cpp:50/64`、`wal_file.cpp:42/56` | 3 份 |
| `SyncDirectory` | `hard_state.cpp:58`、`snapshot_store.cpp:44`、`snapshot_file.cpp:73`、`wal_log.cpp:94` | 4 份 |
| `SyncFile` | `snapshot_store.cpp:56`、`wal_log.cpp:86` | 2 份 |
| `FileSize` | `snapshot_store.cpp:38`、`wal_log.cpp:72` | 2 份 |
| `ParentDirectory` | `hard_state.cpp:52`、`snapshot_file.cpp:68` | 2 份 |
| `ReadExact/WriteExact` | `wal_file.cpp:64/68` | 各 1 份（其他文件内联 fread/fwrite） |

### 2.2 新文件

`src/include/replication/byte_order.h`：

```cpp
#pragma once
#include <cstddef>
#include <cstdint>
namespace bustub::replication::bytes {
inline auto GetU32(const char *p) -> std::uint32_t;
inline auto GetU64(const char *p) -> std::uint64_t;
inline void PutU32(char *p, std::uint32_t v);
inline void PutU64(char *p, std::uint64_t v);
}  // namespace bustub::replication::bytes
```

`src/include/replication/file_util.h` + `src/replication/file_util.cpp`：

```cpp
namespace bustub::replication::file {
auto SyncFile(std::FILE *file) -> bool;                  // fflush + fsync/_commit
void SyncDirectory(const std::string &dir);              // POSIX 有、Windows no-op
auto FileSize(const std::string &path) -> std::uint64_t;
auto TruncateFile(std::FILE *file, std::uint64_t offset) -> bool;
auto ReadFile(const std::string &path, std::string *out) -> bool;
auto WriteFileSynced(const std::string &path, const char *data, std::size_t size) -> bool;
auto WriteFileAtomic(const std::string &path, const std::string &data) -> bool;  // tmp+fsync+rename+dir fsync
auto ParentDirectory(const std::string &path) -> std::string;
}  // namespace bustub::replication::file
```

要点：
- 实现**逐字复制**现有 POSIX/Windows 分支，不“顺手优化”语义；
- `WriteFileAtomic` 只在 `snapshot_store::Save`/`wal_log::SaveManifest`/`hard_state::Save` 三处替换；
- `WriteFileSynced` 保留“直接覆盖写+fsync”，供只需要落盘、不需要原子的场景；
- 全部函数不抛异常，返回 `bool`，失败由调用方转成现有错误字符串。

### 2.3 迁移步骤（按顺序，每步跑测试）

1. 新增 `byte_order.h`，四个 cpp 删除本地 Put/Get，改 `bytes::PutU32/GetU32`；
2. 新增 `file_util.{h,cpp}`，迁移 `SyncFile/SyncDirectory/FileSize/TruncateFile/ParentDirectory/ReadExact/WriteExact`；
3. `snapshot_store::Save`/`wal_log::SaveManifest`/`hard_state::Save` 改用 `file::WriteFileAtomic`；
4. 删除各文件里的 `static` helper 与重复 include；
5. 新增 `test/recovery/file_util_test.cpp`（3 项）：
   - 原子写成功且内容一致；
   - 写临时文件失败/目标不存在时的错误返回（用只读目录或 `/proc` 路径模拟，POSIX）；
   - `TruncateFile`/`FileSize` 边界（0 字节、扩展前、截断后）。

**验收**：`wal_log_test`、`snapshot_state_test`、`crash_matrix_test`、`durability_test` 全过；
`git diff --stat` 显示净减少 ≥150 行；旧 WAL/快照文件仍可读。

---

## 3. D2：C2 `raft_types.h` 解耦

### 3.1 目标依赖图

```text
现在：tcp_transport.h ──► replicated_wal.h ──► log_store/wal_entry
      wal_file.h     ──► replicated_wal.h
      snapshot_file.h──► replicated_wal.h
      wal_writer.h   ──► replicated_wal.h

之后：raft_types.h（Role）
      wal_entry.h（WalEntry/lsn_t/INVALID_LSN，include common/config.h）
      tcp_transport.h ──► raft_types.h + wal_entry.h + log_store.h
      wal_file.h      ──► wal_entry.h
      snapshot_file.h ──► wal_entry.h
      wal_writer.h    ──► wal_entry.h
      replicated_wal.h──► raft_types.h + log_store.h + wal_entry.h（仅 harness 与测试用）
```

### 3.2 步骤

1. 新增 `src/include/replication/raft_types.h`：把 `Role`（`replicated_wal.h:65`）原样迁入，
   加 `inline auto RoleName(Role) -> const char *`（供日志/指标复用）；
2. `replicated_wal.h` 改为 `#include "replication/raft_types.h"`，删除本地 enum（保留 include 兼容旧代码）；
3. `tcp_transport.h` 删除 `replicated_wal.h`，改 include `raft_types.h`/`wal_entry.h`；
4. `wal_file.h`/`snapshot_file.h`/`wal_writer.h` 改 include `wal_entry.h`；
5. `raftctl` 里魔法数字 `2`/`0` 改 `Role::LEADER`/`Role::FOLLOWER`（`tools/raftctl/raftctl.cpp`）；
6. 新增**分层检查**（可并入 T5 脚本）：`src/` 下不允许 `#include "replication/replicated_wal.h"` 除
   `replicated_wal.cpp` 自己（白名单）；CI 失败提示“core 反向依赖了 test harness”。

**验收**：`grep -R "replicated_wal.h" src/include/replication/{tcp_transport,wal_file,snapshot_file,wal_writer}.h`
为空；全部测试通过；`nm` 无循环依赖（编译即证明）。

---

## 4. D3：C3 `wal_record` 单一实现

### 4.1 现状

- `wal_file.cpp:31-38` 与 `wal_log.cpp:36-42` 各自定义一套记录常量与编码/解码逻辑，逐行重复；
  **注意两者的 magic 并不相同**：`wal_file` 是 `0x314C4157`（'WAL1'），`wal_log` 是 `0x524C4157`（'WALR'），
  版本都是 1、头都是 24B、CRC 范围一致。所以共享代码要**参数化格式**，而不是强行统一 magic
  （统一 magic 会改变现有磁盘格式，违背本阶段“不改磁盘字节”的约束）；
- `snapshot_file.cpp`（v1）与 `state_machine.h`（LogPrefix）是另外两种格式，**不在本次合并范围**，
  但要在头文件注释里写明“v1 只读兼容”。

### 4.2 新文件 `src/include/replication/wal_record.h`

```cpp
namespace bustub::replication::wal {
inline constexpr std::size_t kHeaderBytes = 24;
inline constexpr std::size_t kMaxPayloadBytes = 1U << 20;  // 两套 WAL 目前一致

/** 两套 WAL 各自的记录格式（magic 不同，其余布局一致）。 */
struct RecordFormat {
  std::uint32_t magic;
  std::uint8_t version;
};
inline constexpr RecordFormat kFormatWal1{0x314C4157, 1};  // WalFile 现行格式
inline constexpr RecordFormat kFormatWalR{0x524C4157, 1};  // WalLog 现行格式

struct RecordHeader {
  int term{0};
  lsn_t lsn{INVALID_LSN};
  std::uint32_t payload_size{0};
};

/** 编码一条记录（头+payload+CRC）到 out，返回 false 表示 payload 超限。 */
auto EncodeRecord(const WalEntry &entry, RecordFormat format, std::vector<char> *out) -> bool;

/** 只解析 24B 头；用于 RewindTo/扫描时跳过记录。 */
auto ParseRecordHeader(const char *data, std::size_t size, RecordFormat format, RecordHeader *header) -> bool;

/** 解析 header + payload，并校验 CRC。 */
auto DecodeRecord(const char *data, std::size_t size, RecordFormat format, WalEntry *entry) -> bool;

/** 读文件中的下一条记录（含 CRC 校验），EOF/坏尾通过 status 返回。 */
enum class ScanStatus { kOk, kEof, kTruncated, kCorrupt };
auto ScanRecord(std::FILE *file, RecordFormat format, std::uint64_t *offset, WalEntry *entry,
                std::string *error) -> ScanStatus;
}  // namespace bustub::replication::wal
```

### 4.3 迁移步骤（先锁字节，再替换）

1. **先写 golden fixture**：用当前代码分别生成 WalFile（WAL1）与 WalLog（WALR）各 3 条固定 entry 的
   十六进制字符串（含 CRC），存到 `test/recovery/wal_record_test.cpp` 的常量；
2. 用 `wal_record` 实现同样输出，**两种格式分别逐字节比对**；
3. `wal_file::AppendBatch` 改调 `wal::EncodeRecord(entry, kFormatWal1, ...)`，仍保持
   “整批拼 buffer → 一次 write+一次 fsync”；
4. `wal_log::AppendBatch` 改调 `wal::EncodeRecord(entry, kFormatWalR, ...)`；`ScanSegmentFile` 改
   `ScanRecord(kFormatWalR)`；`RewindTo`/`TruncateSegmentTo` 改 `ParseRecordHeader(kFormatWalR)`；
5. 删除两处本地常量与 Put/Get/CRC 手写代码；段头（`WLS1`）仍留在 `wal_log.cpp`，不在本次范围；
6. `wal_record_test`（3 项）：两种格式的 golden 字节、CRC 破坏、payload 超限。

**风险控制**：C3 不改任何 magic/version/长度/CRC 范围；golden 测试在重构**之前**写好，
重构后必须逐字节相等。崩溃矩阵与 WAL 测试是回归门禁。

**验收**：`wal_file_test`/`wal_log_test`/`durability_test`/`crash_matrix_test` 全过；
`grep` 显示记录布局常量只在一处定义（两种 magic 作为参数集中定义）；
`git diff --stat` 净减少 ≥100 行；旧数据目录可直接启动。

---

## 5. D4：U10 日志级别 + 关键事件

### 5.1 API 变化（`log.h`）

```cpp
enum class LogLevel { kDebug, kInfo, kWarn, kError };

class Logger {
 public:
  static void Configure(bool json, int node_id, LogLevel min_level = LogLevel::kInfo);
  static void Event(LogLevel level, std::string_view event,
                    fields = {});  // 现有调用兼容（原来就是传 level）
  static auto ParseLevel(std::string_view, LogLevel *out) -> bool;
  /** 测试/daemon 可替换输出（默认 stdout）。 */
  static void SetSink(std::function<void(std::string_view)> sink);
 private:
  static std::atomic<LogLevel> min_level_;
};
```

过滤在 `Event` 入口做（格式化前返回）；`--log-level debug|info|warn|error` 加入 daemon，
默认 `info`（保持现有行为）。JSON/文本格式不变。

### 5.2 打点清单（只打低频/关键路径）

| 事件名 | 级别 | 字段 | 位置 |
|---|---|---|---|
| `election_start` | info | term,last_index,last_term | `StartElection` 开头 |
| `election_win` | info | term,elapsed_ms | 当选时 |
| `election_abort` | info | reason,reply_term | 预投票/正式投票失败 |
| `step_down` | warn | term,reason | 收到更高 term/CheckQuorum |
| `snapshot_start` | info | index,applied | `TakeSnapshot` |
| `snapshot_complete` | info | index,bytes,elapsed_ms | `TakeSnapshot` 成功 |
| `wal_gc` | info | base,segments,bytes | `CompactWal` |
| `snapshot_install_start` | info | index,bytes,peer | `InstallSnapshotChunk` 收满前 |
| `snapshot_install_done` | info | index,elapsed_ms | 收尾成功 |
| `persist_error` | error | op,index,error | 落盘失败点 |
| `rpc_fail` | debug | type,peer,error | 传输失败（默认关，debug 开） |
| `shutdown_*` | info | reason,log,commit,exits | 已有，补 exits |

实现注意：
- core（`tcp_transport.cpp`）直接 include `replication/log.h`；测试不 Configure → 默认 `kInfo` 会打印，
  为保持测试输出干净，**测试环境默认 `kWarn`**（`Logger::Configure` 默认 info，`main` 里显式 info；
  测试进程未 Configure 则 `min_level_` 初值设为 `kWarn`）。在 `log.h` 注释写清。
- 每次日志只传标量字段，不构造大字符串；热路径（每条 Append/Apply）不打 info，最多 debug。

### 5.3 测试

新增 `test/recovery/log_test.cpp`（2 项）：
1. `Logger::SetSink` 捕获行；`min_level=kWarn` 时 `kInfo` 不输出、`kError` 输出、JSON 字段可解析；
2. 文本模式下字段转义（引号/换行）与单行输出。

**验收**：`--log-level warn` 启动安静；`--log-level info` 能看到选举/快照/GC；
一次 kill -9 + 重启能从日志还原“term/index/peer”；`log_test` 通过。

---

## 6. D5：U11 指标补齐

### 6.1 新增指标清单

| 指标 | 类型 | labels | 来源/公式 |
|---|---|---|---|
| `raft_apply_lag` | gauge | node | `commit_index - last_applied` |
| `raft_follower_lag_entries` | gauge | node,peer | `log.LastIndex() - peer_match_index` |
| `raft_rpc_requests_total` | counter | node,type | `TcpTransport` 每类 RPC 调用次数 |
| `raft_rpc_errors_total` | counter | node,type | 返回 false 的次数 |
| `raft_rpc_latency_seconds` | histogram | node,type | `TcpTransport` 每类 RPC 耗时（固定桶 1ms/5/20/100/500ms） |
| `raft_wal_append_seconds` | histogram | node | `WalWriter::Append/AppendBatch` 等待+落盘耗时 |
| `raft_snapshot_send_seconds` | histogram | node,peer | `SendSnapshotToPeer` 一轮耗时 |
| `raft_snapshot_send_ratio` | gauge | node,peer | 已发 offset / total_bytes |
| `raft_propose_failures_total` | counter | node | Propose 失败（非 leader/超时/落盘失败） |
| `raft_leader_changes_total` | counter | node | 已有 |

### 6.2 实现

`tcp_transport.h`：

```cpp
enum class RpcKind : std::size_t { kAppend,kVote,kInstall,kChunk,kPropose,kQuery,kStats,kFaults,kCount };
struct RpcStat {
  std::atomic<std::uint64_t> calls{0}, errors{0};
  Histogram latency{Histogram::kDefaultBuckets};  // metrics.h
};
std::array<RpcStat, kRpcKindCount> rpc_stats_;
struct RpcScope {
  TcpTransport *transport; RpcKind kind; steady_clock::time_point start;
  bool failed{false};
  ~RpcScope();               // calls++, latency.Observe(ms), failed→errors++
  void Fail() { failed = true; }
};
```

在每个客户端方法入口 `RpcScope scope{this, RpcKind::kAppend};`，所有 `return false` 路径改
`scope.Fail(); return false;`。`SetMetrics` 注册 `RegisterHistogram`/`RegisterGauge`：

```cpp
for (kind : {append,vote,install,chunk,propose,query,stats,faults}) {
  metrics_->RegisterGauge("raft_rpc_requests_total", labels+",type=...", [this,kind]{...});
  metrics_->RegisterHistogram("raft_rpc_latency_seconds", labels+",type=...", &transport_->RpcStat(kind).latency);
}
```

`ReplicaServer` 增加成员 `Histogram wal_append_latency_; Histogram snapshot_send_latency_;`：
- `Apply`/`Propose`/`ResetAtBase` 包 `wal_writer_->...` 前后计时 `Observe`；
- `SendSnapshotToPeer` 每轮计时 + 记录 ratio gauge（成员 `snapshot_send_ratio_[peer]`）。
- 失败计数：`Propose` 里 `role != LEADER`/fsync 失败/超时分别 `propose_failures_total_.Inc()`。

### 6.3 测试与文档

- `metrics_test` 扩展：`Render()` 含新指标名；写 1 条后 `raft_apply_lag==0`、
  `raft_rpc_requests_total{type="stats"}>0`、`raft_wal_append_seconds_count>0`；
- 新增 `docs/指标说明.md`（表格：名称/类型/labels/含义/建议告警），或并入现有产品化文档 §5。

**验收**：`curl /metrics | grep` 看到新指标；Grafana 能画 apply lag 与 RPC p99；指标开销 <1% 写延迟
（可用 benchmark 粗测）。

---

## 7. D6：T1 参数化 N 测试 + T5 文档检查

### 7.1 `test/recovery/multi_node_test.cpp`（POSIX）

```cpp
struct Cluster {
  int n;
  std::vector<int> ports;
  TcpTransport transport;
  std::vector<std::unique_ptr<ReplicaServer>> servers;
  bool Start(int base_port);
  void StopAll();
  int FindLeader();
  bool WaitLeader(int timeout_ms);
};
```

用例（4 个）：

1. `FiveNodesElectAndReplicate`：N=5 全部启动 → 等 leader → propose 20 条 → `wait-log`；
   断言一个 leader、log/commit 一致；
2. `FiveNodesTolerateTwoFailures`：N=5，kill 2 follower → propose 成功 → 重启 → 追平；
3. `FiveNodesLoseQuorum`：N=5，kill 3（含 leader）→ 无 leader/写失败 → 重启 → 恢复 leader；
4. `FiveNodesSnapshotCatchup`（可选）：停 1 follower，写 30 条 + 触发快照，重启 follower，
   断言通过分块快照追平（复用 `SnapshotStore` 配置）。

要点：端口动态分配；每步 `WaitUntil` 15s；`#if !defined(_WIN32)`；测试结束 `StopAll()`。
CI：`TARGETS` 加 `multi_node_test`；`ctest -R` 加 `MultiNodeTest`。

### 7.2 T5 `scripts/lint_docs.py`

功能（纯标准库）：

1. 递归 `docs/**/*.md`；跳过 fenced code block 内的内容；
2. 校验相对链接/图片存在（忽略 `http(s)`/`#`/含空格转义）；
3. 校验 fenced code block 成对；
4. 校验 `Class::func@123` 形式引用：取 `func`/`Class::func` 到 `src/`、`tools/`、`test/`
   里 grep 是否存在；行号 > 文件行数则报错；
5. 输出 `file:line: message`；有错误 exit 1；`--fix-lines`（可选）不实现，避免自动改写。

接入：
- `scripts/linux/lint_docs.sh`（`python3 scripts/lint_docs.py`）；
- `ci.sh` 加 stage `docs`（quick 模式也跑，<2s）；
- 已知误报（如代码片段里的 `](`）用「跳过 fenced/inline code」解决；仍误报则加
  `docs/.lint-ignore`（逐行匹配）。

**验收**：当前 docs 全部通过；故意改坏一个链接/函数名，CI 失败并给出位置。

---

## 8. D7：C12 clang-format + 全量回归 + 文档

### 8.1 格式化

仓库已有 `.clang-format`（Google、ColumnLimit 120）。步骤：
1. 先对**新增/改动文件**执行 `clang-format -i`：
   `src/include/replication/{byte_order,file_util,wal_record,raft_types,log,metrics,tcp_transport}.h`
   `src/replication/{file_util,wal_record,log,metrics,tcp_transport}.cpp`
   `test/recovery/{file_util_test,wal_record_test,log_test,multi_node_test}.cpp`；
2. 若一次性格式化 `src/replication` 造成大 diff，先单独提交“format-only”commit，便于 review；
3. 新增 `scripts/linux/format_check.sh`：
   ```bash
   clang-format --dry-run --Werror $(git ls-files 'src/replication/*.cpp' 'src/include/replication/*.h')
   ```
   CI 加 stage `format`；Windows 不跑（clang-format 版本差异）。

### 8.2 全量回归

```bash
cmake --build build-linux -j"$(nproc)"
ctest --test-dir build-linux -R '<filtered>' --output-on-failure   # 目标 ≥132
bash scripts/linux/verify_p4.sh
SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh
# CI 全量（含 ASan/TSan/UBSan/Valgrind/coverage/docs/format）
bash scripts/linux/ci.sh
```

记录：测试数、TSan、覆盖率（覆盖行数不低于 3400；比例会因新增指标/日志代码摊薄，D7 实测
3615/4366=82.8%，行数 +215、函数 95.5%）、P4/P5 数字（failover/catchup/soak ACK）。

**D7 实测（2026-11-23）**：

- `clang-format`：45 个文件格式化后 `--dry-run --Werror` 0 违规；本机无 clang-format 时
  CI 的 `format check` 明确 skip（脚本里打印 skipped），不掩盖其它阶段结果；
- 全量 CI：build / unit（137）/ layer / docs（26 个文档）/ format / p4 / p5 soak / stress×10 /
  ASan / TSan（0 races）/ UBSan / Valgrind / coverage 全部通过；
- 覆盖率：lines 82.8%（3615/4366）、functions 95.5%（296/310）；覆盖行数比 D1 前的
  3400 增加 215，比例下降来自 U10/U11 新增的 ~316 行可执行代码（指标注册/lambda/日志分支）；
- 演示：`python3 tools/showcase/showcase.py --build-dir build-linux --nodes 3 --scenario ...`
  通过——ACK 40/40（404 ms）、自动快照 index=40 + GC、线性一致性 23 ops + 负例自检、
  双向网络分区、kill leader 706 ms、追平 201.5 ms、SIGTERM graceful。
更新文档：
- 评审文档把完成的条目从 🔴/建议 标记为 ✅ 并写“实施记录”；
- 主文档附录 M/O 中因重构变化的行号/文件路径；
- `docs/落地改造建议.md` 勾选 C2/C3/C4/C12/U10/U11/T1/T5。

---

## 9. 7 天排期（按半天）

| 天 | 上午 | 下午 | 产出 |
|---|---|---|---|
| D1 | C4 `byte_order` 迁移 4 文件 | C4 `file_util` + 三处原子写替换 + `file_util_test` | 净减 150 行 |
| D2 | C2 `raft_types` + include 清理 + raftctl 枚举 | C3 golden fixture（先固定字节） | 核心不依赖 harness |
| D3 | C3 `wal_record` 实现 + wal_file 迁移 | C3 wal_log 迁移 + 测试 | 格式单一来源 |
| D4 | U10 log.h + 过滤 + `log_test` | U10 core/daemon 打点 + `--log-level` | 日志可讲 |
| D5 | U11 RpcScope + 指标注册 | U11 apply-lag/WAL/快照指标 + metrics_test | `/metrics` 完整 |
| D6 | T1 multi_node 测试 4 例 | T5 lint_docs + CI 接入 | N=5 覆盖 + 文档门禁 |
| D7 | C12 format + 全量 CI | 修回归 + 文档更新 + 演示走查（控制台/报告） | 可交付 |

**Buffer**：D7 下午留作缓冲；任何一天超时，砍掉“可选用例”（T1 第 4 例、U11 snapshot ratio），
保证核心 DoD。

---

## 10. 风险与回滚

| 风险 | 概率 | 影响 | 对策/回滚 |
|---|---|---|---|
| C4 改变落盘语义 | 中 | 高 | 逐字复制实现；崩溃矩阵/快照测试门禁；单独 commit 可 revert |
| C3 字节不一致 | 中 | 高 | 先写 golden fixture，重构后逐字节比对；不动 magic/version/CRC 范围 |
| C2 include 牵一发动全身 | 中 | 中 | 机械替换；保留 `replicated_wal.h` 转 include；按文件分 commit |
| U10 日志拖慢热路径 | 低 | 中 | 只打低频事件；热路径最多 debug；日志字段只传标量 |
| U11 指标基数爆炸 | 低 | 中 | 固定 type/peer 集合；不把 key 放进 label |
| T1 测试 flaky | 中 | 中 | POSIX-only、端口动态、15s 超时、测试结束强制 Stop |
| 文档 lint 误报 | 中 | 低 | 跳过 code fence/inline code；`.lint-ignore` 白名单 |
| 格式 diff 太大 | 高 | 低 | format-only 单独 commit；只格式化复制层目录 |

回滚策略：每个任务一个 commit（`refactor: file_util` / `refactor: raft_types` / `refactor: wal_record` /
`feat(log): levels` / `feat(metrics): rpc` / `test: multi-node` / `chore: docs+format`）；
任何阶段失败可单独 revert，不影响其它任务。

---

## 11. 明确不做（写进 README/文档边界）

1. **mTLS/认证**：目标 A 阶段不加；目标 B 短周期已补共享密钥 token + 故障 RPC 默认关闭 + metrics 回环，但仍不是 mTLS、流量明文。
2. **成员变更**：不支持在线扩缩容；改 `--nodes` 需新数据目录。
3. **在线备份/PITR**：已补在线快照备份 MVP（RPO=触发点）；WAL 连续归档/PITR 仍未做。
4. **ReadIndex 完整实现**：本阶段只做结构/观测，不改变读语义（仍为简化版）。
5. **性能承诺**：除 C3/C4 带来的附带收益外，不承诺吞吐提升；WalLog 批量 fsync 留给下一阶段
   （它是独立的高收益项，避免与本方案的正确性 refactor 混在一起）。

在 `README`/项目总结“边界”一节加一张表：`能力 | 已做 | 未做 | 原因`。

---

## 12. 最终交付清单

**新增文件**
- `src/include/replication/{byte_order.h,file_util.h,wal_record.h,raft_types.h}`
- `src/replication/{file_util.cpp,wal_record.cpp}`
- `test/recovery/{file_util_test.cpp,wal_record_test.cpp,log_test.cpp,multi_node_test.cpp}`
- `scripts/lint_docs.py`、`scripts/linux/{lint_docs.sh,format_check.sh}`
- `docs/指标说明.md`（或并入产品化文档）

**修改文件**
- `log.{h,cpp}`、`metrics.{h,cpp}`、`tcp_transport.{h,cpp}`、`tcp_transport.cpp` 客户端部分
- `wal_file.{h,cpp}`、`wal_log.{h,cpp}`、`snapshot_file.{h,cpp}`、`snapshot_store.cpp`、`hard_state.cpp`
- `replicated_wal.h`、`tools/replicationd/replicationd.cpp`、`tools/raftctl/raftctl.cpp`
- `scripts/linux/{ci.sh,run_tests.sh}`、`.clang-format`（如需补充）
- `docs/优化评审-实际使用与代码整洁度.md`、`docs/落地改造建议.md`、主文档附录

**最终验收命令**
```bash
cmake --build build-linux -j"$(nproc)"
ctest --test-dir build-linux -R '<filtered>' --output-on-failure
bash scripts/linux/lint_docs.sh
bash scripts/linux/format_check.sh
bash scripts/linux/verify_p4.sh
SOAK_SECONDS=20 bash scripts/linux/verify_p5.sh
bash scripts/linux/ci.sh
```
