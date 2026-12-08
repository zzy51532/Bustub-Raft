# P5-S1 基线冻结 + 静态门禁 —— 证据摘要（`artifacts/ci/p5_s1_baseline/`）

> **依据**：`docs/整合/22_Phase5实施计划.md` §2.3（不改变项 U1–U7）/ §9 S1 / §10.1；
> `docs/整合/20_Phase4完成报告.md` §7.2（R6_after）；`docs/整合/21_Phase4最终审计.md` §2.2。
> **回滚点**：`artifacts/rollback/p5_s1_20261127/`（115 文件快照，见该目录 `MANIFEST.md`）。
> **时点**：P0（T09+T14）完成之后、Phase 5 主体开工之前（2026-11-27 23:04–23:10 +0800）。
> **写范围**：只写 `artifacts/**`；源码 / `CMakeLists.txt` / `build*` / `scripts` / `docs` 均未改（已用 `find -newermt` 复核，0 文件）。

---

## 1. 结论

| 项 | 结果 |
|---|---|
| 静态门禁 | **37/37 PASS**（`verify_s1_static.py`；日志 `logs/verify_s1_static.log`；机器可读 `gates.json`） |
| 基线快照 | **115 文件 / 1,016,472 字节**；`sha256sum -c` **115 OK / 0 FAILED** |
| 快照 ↔ 工作区 | `cmp` **drift 0/115**（冻结时点逐字节一致） |
| 恢复 dry-run | 独立临时树恢复 **115/115 OK**；`diff -r` 9/9 identical；回滚命令演练 0 mismatch（详见回滚点 `DRYRUN.log`） |
| T09/T14 后哈希 | 8 文件已固化（`T09_T14_post.sha256`），与 `artifacts/rollback/p5_t09_20261127/SHA256SUMS_after` 100% 一致 |
| Phase 5 起点态 | ✅ 13 个 Phase 5 新文件均不存在、`main.cpp` 430 行、`ci.sh` TARGETS 38、仅 P0 8 文件 + T17 1 文件偏离 R6_after |

---

## 2. 基线链（逐环可校验）

```text
R6_after（doc20 §7.2；artifacts/ci/t16_s6/after.sha256）
  4 核心文件: raft_node.h d84264e8… / raft_node.cpp d757cc5d… /
              tcp_transport.h 19382662… / tcp_transport.cpp 01f49201…
     == artifacts/rollback/p5_t09_20261127/SHA256SUMS_before 的对应 6 文件（G7.1）
        │  P0 = T09（R-SNAP-10 / R-INV-06/09）+ T14（R-INV-11..15）
        ▼
P0 after（artifacts/rollback/p5_t09_20261127/SHA256SUMS_after，8 文件）
     == artifacts/rollback/p5_s1_20261127/SHA256SUMS 的对应 8 行（G7.2）
     == 当前工作区（G7.4）
        ▼
p5_s1_20261127（本基线，Phase 5 起点）
```

- P0 8 文件 = 6 个核心文件（`raft_node.*` / `snapshot_service.*` / `tcp_transport.*`）+ 2 个测试文件
  （`test/replica/raft_p0_regression_test.cpp`、`test/recovery/multi_node_test.cpp`）。
- 当前 4 核心文件哈希（= P0 after）：
  `raft_node.h c46d1743…`、`raft_node.cpp e58ed72e…`、`tcp_transport.h 51523a2f…`、`tcp_transport.cpp 90ac8082…`。
- 测试层例外：`in_memory_raft_transport.h` = T17 修复后版本 `7b9fc289…`（doc20 §7.1 / doc21 §2.2 已登记，非生产代码）。

---

## 3. 门禁明细（37 项，按组）

### G0 基线快照完整性（4 项）
- G0.0 基线证据文件齐备：本目录 + `t16_s6/public_api_61.txt` + `p5_t09_20261127/{before,after,SHA256SUMS_*}` +
  `t18_windows_post_s6/src_hash_prebuild.txt` + `20261127_baseline/audit/source_sha256_audit_start.txt` + `R3_after_20261127/SHA256SUMS`。
- G0.1 快照 `files/` 与 `SHA256SUMS` 一致：**115/115 OK**。
- G0.2 快照 == 工作区：**drift 0/115**。
- G0.3 快照文件数 = 115。

### G1 61 API（4 项）
- G1.1 `ReplicaServer` 公有声明 **65 条**，兼容 API **61 条**（= 65 − ctor/dtor/copy-ctor/copy-assign 4 条）。
- G1.2 逐字等于 Phase 4 基线 `artifacts/ci/t16_s6/public_api_61.txt`（65 条）（去注释/归一化空白后比较）。
- G1.3 公有段（去注释）P0 before == P0 after == 当前。
- G1.4 快照已生成 `public_api_61.txt`（65 行，供后续每步比对）。
- 独立交叉校验：`logs/api61_crosscheck_t09.log`（P0 自带脚本）→ `65 -> 65 | compat(61): 61 61`、
  `PUBLIC_METHODS_EQUAL: True`、`PUBLIC_BODY_EQUAL: True`。

### G2 wire（8 项）
- G2.1/G2.2 `src/replication/tcp_transport.cpp`：`constexpr uint32_t kMagic = 0x314C5242;`、
  `constexpr uint8_t kProtocolVersion = 3;`（wire 帧版本，U1）。
- G2.3 帧头写入/校验各 1 处（`PutU32(kMagic)` / `PutU8(kProtocolVersion)` / `magic != kMagic || version != kProtocolVersion`）。
- G2.4 **39 个编解码函数** = 38 个 `Encode*/Decode*` + `FillAppendEntries`。
- G2.5 39 个函数体在 P0 before / after / 当前三态一致（wire 编解码未改）。
- G2.6 `tcp_transport.cpp` 当前哈希 == P0 after（P0 只允许的 hunk 已落盘）。
- G2.7 P0 对其 diff = **1 hunk，位于第 1151 行区（构造期 `apply_guard` 接线）**，与 P0 登记一致。
- G2.8 U2 `raft_messages.h` / `client_messages.h` 与 R6_after 逐字节一致。
- 证据：`wire_constants.txt`。

### G3 disk（3 项）
25 个 disk 格式文件与 R6_after 逐字节一致（U3）：
WAL segment/record（`wal_entry/wal_file/wal_log/wal_record/wal_storage/wal_writer` + `log/log_store`）、
`SnapshotStore` MANIFEST v2（`snapshot_store.*`）、`SnapshotFile` v1（`snapshot_file.*`）、
`HardState`（`hard_state.*`）、`StateMachineHost`（`state_machine_host.*`）、
`SqlCommand` v2/v3（`sql_command.*`）、SQP5 快照（`sql_state_machine.*`，magic `"SQP5"` 仍在）。
证据：`disk_format.sha256`（25 行）、`logs/disk_magic.txt`（12 个 magic/version 标记）。

### G4 CMake（4 项，U6）
- G4.1 `src/test/tools` 下 **41 个 `CMakeLists.txt`** 全部等于 R6_after 快照（diff 0）。
- G4.2 集合一致（无新增/删除，41 vs 41）。
- G4.3 根 `CMakeLists.txt` 哈希 `1e2e98878909077b…`（自早期基线/R3_after 起未变）。
- G4.4 `src/replication`、`src/bustub_replica` 的 CMake 在快照中且等于 R6_after。
- 证据：`cmake.sha256`（根 + 41 行）。另：`test/CMakeLists.txt` = `20c6e38c002de500…`（GLOB 规则未变）。

### G5 ci.sh / main.cpp（5 项）
- G5.1 `scripts/linux/ci.sh` 哈希 `0c45d61c04cdddae…` 不变（== 早期基线 == R3_after == S1 快照）。
- G5.2 `TARGETS=38`，逐项等于 S1 基线（清单见 `ci_targets_38.txt`）。
- G5.3 未含 S1 之后才补的 target（`log_recovery_test`、`s4_lifecycle_regression_test`）——本次按指令未改 `ci.sh`。
- G5.4 `tools/bustub-replica/main.cpp` 仍为 **430 行**（S5 收缩前）。
- G5.5 CLI flag = **15 个**（`--archive-dir --auth-token --db --hard-state --id --interactive --metrics-port --peers --pid-file --port --raft-data --serve --snapshot-dir --sql --wait-ms`，见 `cli_flags_15.txt`）。

### G6 Phase 5 起点态（4 项）
- G6.1 Phase 5 新增的 **13 个文件均尚不存在**（`replica_app.h/.cpp`、`replica_builder.h/.cpp`、
  `options.h/.cpp`、5 个新测试、`scripts/phase5/verify_phase5.py`、`scripts/linux/verify_phase5.sh`）。
- G6.2 相对 R6_after（t18 540 文件清单）：仅 **P0 8 文件 + T17 测试层 1 文件**不同，缺失 0。
- G6.3 白名单之外漂移 = 0。
- G6.4 `in_memory_raft_transport.h` == T17 after `7b9fc289…`（测试层，非 P0/61 API 改动）。

### G7 T09/T14 后哈希链（5 项）
- G7.1 R6_after 4 文件哈希 == P0 before（doc20 §7.2，链起点）。
- G7.2 P0 after 8 文件哈希 == S1 快照（8/8）。
- G7.3 `T09_T14_post.sha256` 已落盘（8 行）。
- G7.4 当前工作区 == P0 after（T09/T14 之后无源码改动）。
- G7.5 `p0_core_config.sha256`（P0 后 4 核心 + `config/startup` 4 文件，共 8 行）。

---

## 4. 证据索引（本目录）

| 文件 | 用途 |
|---|---|
| `verify_s1_static.py` | 只读门禁脚本（37 项；可对任意 `repo_root` 复跑） |
| `logs/verify_s1_static.log` | 门禁运行日志（37/37 PASS，逐项明细） |
| `gates.json` | 机器可读门禁结果（含每项 PASS/FAIL/detail） |
| `logs/api61_crosscheck_t09.log` | P0 自带 `verify_api_61.py` 独立交叉校验 |
| `public_api_61.txt` | 65 条公有声明快照（= Phase 4 基线，逐字一致） |
| `cli_flags_15.txt` | 15 个 CLI flag 期望集 |
| `ci_targets_38.txt` | `ci.sh` TARGETS 38 项期望清单 |
| `T09_T14_post.sha256` | T09/T14 后 8 文件哈希（= S1 快照值） |
| `p0_core_config.sha256` | P0 后 4 核心文件 + `config/startup` 4 文件哈希 |
| `wire_constants.txt` | wire `kMagic`/`kProtocolVersion`（+`version.h` 语义版本）证据 |
| `disk_format.sha256` | 25 个 disk 格式文件哈希（U3） |
| `cmake.sha256` | 根 + 41 个子目录 `CMakeLists.txt` 哈希（U6） |
| `logs/disk_magic.txt` | disk 格式 magic/version 标记采集 |
| `capture_snapshot.sh` / `restore_dryrun.sh` | 快照冻结 / 恢复 dry-run 可复现脚本 |
| `logs/restore_dryrun.log` | 恢复 dry-run 日志副本（原件在回滚点 `DRYRUN.log`） |

---

## 5. 与 doc22 S1 计划的差异（按"只写 artifacts/"指令收敛）

| doc22 S1 原项 | 本次执行 | 说明 |
|---|---|---|
| 冻结"不改变项"文件哈希 + P0 后 4 核心文件 | ✅ 完成 | 115 文件快照 + `T09_T14_post.sha256` + `p0_core_config.sha256` |
| 提取 `tcp_transport.h` 公有段到 `public_api_61.txt` | ✅ 完成 | 65 条，与 Phase 4 基线逐字一致 |
| 固化旧 `main.cpp` 15 个 CLI flag 期望集 | ✅ 完成 | `cli_flags_15.txt` |
| 新增 `scripts/phase5/verify_phase5.py` | ⚠️ 未落地到 `scripts/` | 指令限定"只写 artifacts/"；门禁实现在本目录 `verify_s1_static.py`，S1 正式落地时迁移即可 |
| 修改 `ci.sh` TARGETS +2（`log_recovery_test`、`s4_lifecycle_regression_test`） | ⚠️ 未改 | 同上；当前 `ci.sh` 保持 Phase 5 起点 38 target，哈希未变 |
| `artifacts/ci/p5_s1_baseline/**` 证据 | ✅ 完成 | 即本目录 |
| `artifacts/rollback/p5_s1_20261127/` 回滚点 | ✅ 完成 | 115 文件 + MANIFEST + SHA256SUMS + DRYRUN |

---

## 6. 复现

```bash
cd /c/Users/Administrator/Desktop/bustub-master
bash artifacts/ci/p5_s1_baseline/capture_snapshot.sh
PYTHONIOENCODING=utf-8 python artifacts/ci/p5_s1_baseline/verify_s1_static.py .
bash artifacts/ci/p5_s1_baseline/restore_dryrun.sh
```

环境：Windows 10（MSYS_NT），Python 3.13.5，GNU `sha256sum`/`cp`/`diff`（MSYS/winuxcmd）；
日志时间基准 Asia/Shanghai（+0800）。门禁脚本只读源码，仅写本目录证据文件。
