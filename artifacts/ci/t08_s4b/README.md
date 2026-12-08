# T08 / S4b：RaftCore 所有权从 ReplicaServer 迁到 RaftNode

- 任务：S4b（doc12 步骤 4b 的收窄版）——把 `struct RaftCore` 的定义/实例从
  `tcp_transport.h` 移到 `raft_node.h`，`RaftNode` 拥有 `RaftCore`；`ReplicaServer`
  只保留引用别名，经同一份状态 / 同一把 Raft 锁访问，**不移动任何方法体**，
  不改 wire / disk 格式、不改 CMake、不碰 `build/` 与 `snapshot_service`。
- 基线（R4b_before = 当前 S4a 完成树）与结果：

> 注：最终源码在 16:20 做了两处**过渡注释同步**（仅注释，无代码变化），随后 16:21 重新同步 WSL、
> 增量重建 5 个目标并重跑两轮测试；本目录日志/哈希全部取自这次最终构建（16:21）。

| 文件 | before SHA256（前 12 位） / 行数 | after SHA256（前 12 位） / 行数 |
|---|---|---|
| `src/include/replication/tcp_transport.h` | `9e50a2d1e0d6` / 783 行 / 41655 B | `bafa2b3518f4` / 670 行 / 35685 B |
| `src/include/replication/raft_node.h` | `fa87a9a24487` / 165 行 / 7383 B | `fbde94673cc4` / 298 行 / 14497 B |
| `src/replication/raft_node.cpp` | `7945c2544700` / 119 行 / 4848 B | `1d94c155902b` / 127 行 / 5221 B |
| `src/replication/tcp_transport.cpp` | `47f8373eb3a3` / 3613 行 | **未改动（逐字节相同）** |

## 1. 改动内容（只有 3 个文件）

1. **`raft_node.h`**
   - `struct RaftCore`（Raft 状态 / 唯一 Raft 锁 `latch_` / `apply_latch_` /
     `log_append_latch_` / `apply_mutex_` / 指标对象）连同原注释**原样搬入**，
     字段名、类型、初值一字不改（`git diff -w` 语义上只有位置变化）。
   - `class RaftNode` 新增 `RaftCore core_;`（唯一实例）与私有
     `auto MutableCore() -> RaftCore &` + `friend class ReplicaServer;`。
   - RaftNode 原有成员 `state_ / log_(引用) / commit_index_ / last_applied_ /
     next_index_ / match_index_ / last_ack_` **全部删除**，改为直接读写
     `core_` 对应字段，避免"RaftNode 内两份状态"。
   - 新增默认构造（拥有 `core_.log_`）；保留 `RaftNode(LogStore &, RaftDeps)`
     借用日志装配（S2 单测语义不变），日志以指针绑定。
2. **`raft_node.cpp`**：RaftNode 构造 / 访问器改为委托 `core_`；纯函数体未改。
3. **`tcp_transport.h`**
   - 删除 `struct RaftCore` 定义（-120 行），新增
     `#include "replication/raft_node.h"`。
   - `RaftCore raft_core_;`（按值）→
     `RaftNode raft_node_;` + `RaftCore &raft_core_{raft_node_.MutableCore()};`
     （引用别名；声明顺序保证绑定先于使用）。
   - 只同步了 C15 契约头注释里描述所有权/当前阶段的三处措辞。

`tcp_transport.cpp` **零改动**（`cmp` 逐字节相同），因此 3613 行方法体、
69+ 处 `raft_core_.latch_` 临界区、wire/disk 路径全部原封不动。

## 2. 单状态 / 单锁证据

### 2.1 静态
- `grep -c 'struct RaftCore {'`：`raft_node.h`=1、`tcp_transport.h`=0。
- `RaftCore core_;` 全仓唯一实例在 `RaftNode`（`raft_node.h:291`）。
  `ReplicaServer` 只有 `RaftNode raft_node_;` + `RaftCore &raft_core_;`（引用）。
- 反证：`ReplicaServer` 中已无 `RaftState / LogStore / latch_ / apply_latch_ /
  apply_mutex_ / log_append_latch_ / commit_index_ / last_applied_ /
  next_index_ / match_index_ / cluster_ports_ / raft_thread_` 等字段（grep 0 命中）。
- `raft_core_.latch_` 出现 88 处、`raft_core_` 共 417 处，全部经别名访问同一把锁。

### 2.2 运行时（gdb，`logs/gdb_alias_proof.log`）

在 `ReplicaServer::Term()` 断点处取地址（`election_test`）：

```
$this->raft_core_                 = 0x5555556438f8
$this->raft_node_.core_           = 0x5555556438f8   # 同一个 RaftCore 对象
&raft_core_.latch_                = 0x5555556438f8
&raft_node_.core_.latch_          = 0x5555556438f8   # 同一把 mutex
&raft_core_.log_ / core_.log_     = 0x555555643920 / 0x555555643920
&raft_core_.commit_index_ / core_ = 0x555555643940 / 0x555555643940
&raft_core_.raft_state_ / core_   = 0x555555643a00 / 0x555555643a00
&raft_core_.next_index_ / core_   = 0x555555643a50 / 0x555555643a50
```

## 3. 构建与测试（WSL Ubuntu，`/home/administrator/bustub/build-linux`，RelWithDebInfo + Ninja，g++ 15.2.0）

同步：Windows 3 个改动文件 → WSL，SHA256 逐字节一致；`build-linux` 未重新 configure
（CMakeLists 未改），增量构建：

```
cmake --build build-linux -j16 --target election_test multi_node_test partition_test \
      chunked_snapshot_test log_replication_test
BUILD_EXIT=0     # 14 步：raft_node.cpp、tcp_transport.cpp、5 个 test TU、libbustub.a、5 个链接
```

两轮运行（每轮 5 个二进制，顺序执行；无 SKIPPED）：

| target | round1 | round2 | cases |
|---|---|---|---|
| election_test | PASS | PASS | 4 |
| multi_node_test | PASS | PASS | 6 |
| partition_test | PASS | PASS | 3 |
| chunked_snapshot_test | PASS | PASS | 9 |
| log_replication_test | PASS | PASS | 9 |
| **合计** | **PASS (31)** | **PASS (31)** | 31 |

额外回归：`raft_node_test`（RaftNode S2 单测，覆盖借用日志构造 / SetClusterSize /
纯函数）构建并运行 **23/23 PASS**——说明访问器改为委托 `core_` 未破坏既有语义。

## 4. 约束遵守

- 未改 wire / disk：`raft_messages.h`、`snapshot_store.*`、`snapshot_service.*`、
  `wal_writer.cpp` 等 mtime 全部早于本次改动（16:00 前），内容未动。
- 未改 CMake：16:00 后无任何 `CMakeLists.txt` 被修改。
- 未碰 Windows `build/`：`.ninja_log` 仍为 12:50，未执行任何 Windows 构建。
- 未碰 `snapshot_service`：文件 mtime/SHA 未变。
- 只新增证据目录 `artifacts/ci/t08_s4b/`（非源码）。

## 5. 回滚（如后续验收要求）

R4b_before 快照两处（内容相同、SHA256 一致）：

- `%TEMP%\t08_backup\`（任务要求的备份位置，含 `SHA256SUMS.txt`）
- `artifacts/ci/t08_s4b/before/`（持久副本）

回滚命令（3 个文件；`tcp_transport.cpp` 本来未改，无需回滚）：

```bash
cp artifacts/ci/t08_s4b/before/tcp_transport.h src/include/replication/tcp_transport.h
cp artifacts/ci/t08_s4b/before/raft_node.h     src/include/replication/raft_node.h
cp artifacts/ci/t08_s4b/before/raft_node.cpp   src/replication/raft_node.cpp
```

## 6. 本目录文件

- `changes.patch`：3 个改动文件的 unified diff（`tcp_transport.cpp` 无 hunk）。
- `before/`：R4b_before 的 4 个文件 + `SHA256SUMS.txt`。
- `logs/build.log`：5 目标构建日志；`logs/build_raft_node_test.log`。
- `logs/round{1,2}_<target>.log`：两轮测试原始日志（10 个）。
- `logs/raft_node_test.log`：额外单测 23/23。
- `logs/gdb_alias_proof.log`：运行时"同一对象 / 同一把锁"地址证据。
- `verification.txt`：静态检查原始输出（含 before/after SHA256）。
