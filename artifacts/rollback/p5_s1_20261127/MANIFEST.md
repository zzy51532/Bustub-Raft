# P5-S1 基线冻结 —— Phase 5 起点回滚点（2026-11-27）

> **依据**：`docs/整合/22_Phase5实施计划.md` §2.3（不改变项）/ §9 S1（基线冻结）/ §10.1 U1–U7；
> `docs/整合/17_Phase4后续执行计划.md` T09/T14；`docs/整合/20_Phase4完成报告.md` §7.2/§7.3；
> `docs/整合/21_Phase4最终审计.md` §2.2。
>
> **时点**：**P0（T09 + T14）完成并通过验收之后、Phase 5 主体任何改动之前**（P0 after：2026-11-27 22:59；
> 本快照捕获 2026-11-27 23:04:44 +0800）。因此本目录 = **Phase 5 起点**（= R6_after + P0 的 8 文件 + T17 测试层 1 文件）。
>
> **一句话**：`files/` 是 Phase 5 起点关键源码的 **115 文件只读副本**，`SHA256SUMS` 115/115 可校验，
> 恢复 dry-run 115/115 逐字节复现当前树；静态门禁 37/37 PASS（见 `artifacts/ci/p5_s1_baseline/`）。
> 本批次**只写 `artifacts/`**：源码 / `CMakeLists.txt` / `build*` / `scripts` / `docs` 均未改。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `p5_s1_20261127` |
| 创建时间 | 快照捕获 `2026-11-27 23:04:44 +0800` → 哈希/校验完成 `23:05:51`；恢复 dry-run `23:09:16`；本 MANIFEST 生成 `23:12` 前后（Asia/Shanghai，CST +0800） |
| 创建者/角色 | `p5-s1-baseline`（lead 2026-11-27 委派，P5-S1 基线冻结） |
| 写范围 | **仅 `artifacts/**`**：本目录 + `artifacts/ci/p5_s1_baseline/**`；未写源码/CMake/build/scripts/docs |
| 仓库根目录 | Windows `C:\Users\Administrator\Desktop\bustub-master`（Git Bash `/c/Users/Administrator/Desktop/bustub-master`） |
| 快照口径 | `src/include/replication/`、`src/replication/`、`src/bustub_replica/`、`src/include/bustub_replica/`、`tools/bustub-replica/`、`tools/replicationd/`、`test/recovery/`、`test/replica/`、`scripts/linux/ci.sh` |
| distinct 文件数 | **115**（`find files -type f` 实测） |
| 总字节数 | **1,016,472**（`FILELIST.tsv` 求和一致） |
| SHA256 清单 | `SHA256SUMS`：115 行 GNU `sha256sum` 格式，路径前缀 `files/`，可 `sha256sum -c` 直接校验 |
| 原始数据 | `FILELIST.tsv`：115 行 = 相对路径 / 字节 / mtime / SHA256 |
| 校验结果 | `sha256sum -c` → **115 OK / 0 FAILED**；与工作区逐文件 `cmp` → **drift 0/115**；恢复 dry-run → **115/115 OK**、目录级 `diff -r` 9/9 identical；回滚命令演练 0 mismatch |
| 文件 mtime 范围 | 2026-04-02 06:46（未变的上游文件）– 2026-11-27 22:55（P0 最后一次修改） |
| 状态 | ✅ **Phase 5 起点回滚点（S1）**；后续每步 before/after 见 `artifacts/ci/p5_sN_*`，失败时按 §5 恢复本快照 |

### 1.1 目录内容（哪些用于恢复，哪些只是证据）

| 路径 | 性质 | 说明 |
|---|---|---|
| `files/` | **恢复用** | 115 个源文件，镜像仓库相对路径（如 `files/src/replication/tcp_transport.cpp`）；恢复时只复制本目录 |
| `SHA256SUMS` | 证据/机器校验 | 115 行 GNU `sha256sum` 格式，前缀 `files/`，供 `sha256sum -c` 直接使用 |
| `FILELIST.tsv` | 证据 | 115 行原始数据：相对路径、字节数、mtime、SHA256 |
| `MANIFEST.md` | 证据 | 本文：基线信息、覆盖范围、恢复命令、哈希链、门禁结果、边界说明 |
| `DRYRUN.log` | 证据 | 恢复 dry-run 命令与结果（115/115、drift 0、9/9 identical、回滚演练 0 mismatch） |
| `logs/` | 证据 | `capture.log`（捕获计数/耗时）、`files.list`（115 路径）、`verify_snapshot.log`（`sha256sum -c` 全量输出）、`workspace_compare.log`（与工作区逐文件比较） |

### 1.2 覆盖范围（9 个路径 / 115 文件）

| # | 源路径（仓库相对） | 文件数 | 字节 | 覆盖内容 |
|---|---|---|---|---|
| 1 | `src/include/replication/` | 37 | 181,045 | 复制层头文件：`tcp_transport.h`（61 API）/ `raft_node.h` / `snapshot_service.h` / `config.h` / `startup.h` / `raft_messages.h` / `client_messages.h` / `wal_*` / disk 格式头 |
| 2 | `src/replication/` | 20 | 315,869 | 复制层实现：`tcp_transport.cpp`（wire 帧）/ `raft_node.cpp` / `snapshot_service.cpp` / `wal_*` / `startup.cpp` / `config.cpp` + `CMakeLists.txt` |
| 3 | `src/bustub_replica/` | 5 | 65,741 | SQL 复制服务：`sql_replica_service.cpp` / `sql_state_machine.cpp`（SQP5）/ `sql_command.cpp` / `bus_tub_storage_engine.cpp` + `CMakeLists.txt` |
| 4 | `src/include/bustub_replica/` | 6 | 14,638 | SQL 复制服务头：`sql_state_machine*.h` / `sql_command.h` / `sql_replica_service.h` / `storage_engine.h` 等 |
| 5 | `tools/bustub-replica/` | 2 | 15,454 | `main.cpp`（430 行 / 15 flag，S5 收缩对象）+ `CMakeLists.txt` |
| 6 | `tools/replicationd/` | 2 | 22,707 | `replicationd.cpp`（U7：Phase 5 不迁移、行为不变）+ `CMakeLists.txt` |
| 7 | `test/recovery/` | 34 | 291,894 | 复制/恢复测试：`snapshot_state` / `log_replication` / `durability` / `append_batch` / `multi_node` / `crash_matrix` / `compaction` 等 |
| 8 | `test/replica/` | 8 | 99,867 | `raft_node` / `raft_state` / `raft_p0_regression` / `s4_lifecycle_regression` / `sql_*` / `transport_port` |
| 9 | `scripts/linux/ci.sh` | 1 | 9,257 | CI 入口：`TARGETS` 38 项（S1 基线；Phase 5 计划后续追加，本次未改） |
| — | **合计** | **115** | **1,016,472** | 与 `find files -type f` / `FILELIST.tsv` 实测一致 |

> 说明：根 `CMakeLists.txt`、`test/CMakeLists.txt`、`src/CMakeLists.txt` 属 U6"不改变项"，**未复制**（Phase 5 不改它们，
> 无需回滚）；其哈希已记录在静态门禁 `artifacts/ci/p5_s1_baseline/cmake.sha256`（G4.3），当前值：
> 根 `1e2e98878909077b...`、`test/CMakeLists.txt` `20c6e38c...`、`src/CMakeLists.txt` `5d41b493...`（自 Phase 4 起未变）。

---

## 2. 与 Phase 4 / P0 的关系（哈希链）

本快照不是 R6_after，而是 **R6_after + P0 收口**：

```text
R6_after（Phase 4 最终核心树，doc20 §7.2）
   │ 4 核心文件: raft_node.h d84264e8… / raft_node.cpp d757cc5d… /
   │             tcp_transport.h 19382662… / tcp_transport.cpp 01f49201…
   ▼
P0 before = artifacts/rollback/p5_t09_20261127/SHA256SUMS_before（6 文件，与 R6_after 4 文件哈希一致）
   │ T09（R-SNAP-10 / R-INV-06/09）+ T14（R-INV-11..15）修复
   ▼
P0 after = artifacts/rollback/p5_t09_20261127/SHA256SUMS_after（8 文件：6 核心 + 2 测试）
   │ 本次只读复制，未改任何文件
   ▼
p5_s1_20261127（本快照）= Phase 5 起点
```

### 2.1 T09/T14 后哈希（8 文件，= 本快照值）

| # | 文件 | SHA256 |
|---|---|---|
| 1 | `src/include/replication/raft_node.h` | `c46d174344165da834d49979a76552481d9ca42036cd724773c4634b077e8cdf` |
| 2 | `src/replication/raft_node.cpp` | `e58ed72e23f650903594a023e672bd3243645b62d727e863c159f8680823c501` |
| 3 | `src/include/replication/snapshot_service.h` | `850079f2f5fd4f1fa2c2b211362f1976cffe8b66daa795896a9786243f685c8d` |
| 4 | `src/replication/snapshot_service.cpp` | `2540e97e5ca8d7352dc6ccbab82af802498dee02c124bcae81df50ab4fa989f2` |
| 5 | `src/include/replication/tcp_transport.h` | `51523a2f2dc1c6ed726b2facde16d6924631f42875ed7dacbace6c3c8459ae08` |
| 6 | `src/replication/tcp_transport.cpp` | `90ac80828851e8f217b7b2d031a4fce724e066adc2969872bdc29f777efb84a9` |
| 7 | `test/replica/raft_p0_regression_test.cpp` | `de3369a0a4a49b64bee2d7ca6b391e2006f0d101e27e6b0ca60e31d61260f619` |
| 8 | `test/recovery/multi_node_test.cpp` | `31e9bb031e2674dbe895c6b528a7fa6c8127a7effcf3f9fc561db67c2d2c5c24` |

- 机器可读：`artifacts/ci/p5_s1_baseline/T09_T14_post.sha256`（8 行）；`p0_core_config.sha256`（4 核心 + config/startup 4 文件）。
- 交叉校验：`artifacts/ci/p5_s1_baseline/logs/api61_crosscheck_t09.log`
  （P0 自带脚本 `verify_api_61.py`：`ReplicaServer public decls: 65 -> 65 | compat(61): 61 61`、
  `PUBLIC_METHODS_EQUAL: True`、`PUBLIC_BODY_EQUAL: True`）。
- **测试层例外登记**：`src/include/replication/in_memory_raft_transport.h` 在 R6_after 之后、P0 之前由 T17 flake 修复
  改为 atomic 计数（`7b9fc289501e31f0ca57e9335c3751a2ef10496eb7acd958f011193c12d8e9ed`，doc20 §7.1 / doc21 §2.2 已登记），
  它属于"测试层、非生产代码"，本快照如实包含该版本；Phase 5 不得再动它（G6.4 守护）。

---

## 3. 静态门禁结果（只读；证据在 `artifacts/ci/p5_s1_baseline/`）

**37/37 PASS**（脚本 `artifacts/ci/p5_s1_baseline/verify_s1_static.py`，日志 `.../logs/verify_s1_static.log`，
机器可读 `.../gates.json`）。分组摘要：

| 门禁组 | 内容 | 结果 |
|---|---|---|
| G0 基线完整性 | 快照 SHA256 115/115；快照 == 工作区 drift 0/115；文件数 115 | ✅ 4/4 |
| G1 61 API | `ReplicaServer` 公有声明 65 条 / 兼容 API 61 条；逐字等于 Phase 4 `public_api_61.txt`（65 条）；P0 before/after/当前公有段一致 | ✅ 4/4 |
| G2 wire | `kMagic=0x314C5242`、wire `kProtocolVersion=3`；**39 个编解码函数**（38 `Encode*/Decode*` + `FillAppendEntries`）函数体 P0 before==after==当前；`tcp_transport.cpp` 仅 1 个 P0 允许 hunk（构造期接线，第 1151 行区）；U2 `raft_messages.h`/`client_messages.h` 未变 | ✅ 8/8 |
| G3 disk | 25 个 disk 格式文件（WAL segment/record、`SnapshotStore` MANIFEST v2、`SnapshotFile` v1、`HardState`、`SqlCommand` v2/v3、SQP5 快照、`StateMachineHost`）哈希与 R6_after 逐字节一致；SQP5 magic 仍在 | ✅ 3/3 |
| G4 CMake | 根 `CMakeLists.txt` 哈希不变；`src/test/tools` 下 41 个 `CMakeLists.txt` 全部不变、无新增/删除 | ✅ 4/4 |
| G5 ci.sh / main | `ci.sh` 哈希不变（== 早期基线 == R3_after）；`TARGETS=38` 逐项一致；未含 S1 之后才补的 2 target；`main.cpp` 430 行 / 15 flag | ✅ 5/5 |
| G6 Phase 5 起点态 | 13 个 Phase 5 新增文件均不存在；相对 R6_after(t18 快照) 仅 **P0 8 文件 + T17 1 文件**不同、无缺失、无其他漂移 | ✅ 4/4 |
| G7 T09/T14 哈希链 | R6_after 4 文件 == P0 before；P0 after 8 文件 == 本快照；当前 == P0 after；两份哈希清单已落盘 | ✅ 5/5 |

**关键结论**（对应 doc22 §2.3 / §10.1）：

- ✅ **61 API 不变**：`ReplicaServer` 65 条公有声明（兼容 61）与 Phase 4 逐字一致（G1）。
- ✅ **wire 不变**：`kMagic=0x314C5242`、wire `kProtocolVersion=3`、39 个编解码函数体未动（G2）。
- ✅ **disk 不变**：25 个格式文件与 R6_after 逐字节一致（G3）。
- ✅ **CMake 不变**：根 + 41 个子目录 `CMakeLists.txt` 均未动（G4）。
- ✅ **ci.sh TARGETS = 38** 且文件哈希自 Phase 4 基线起未变（G5）。
- ✅ **Phase 5 尚未开工**：13 个新文件均不存在，`main.cpp` 仍 430 行（G5/G6）。

---

## 4. 覆盖范围缺口与边界（如实登记）

1. **本次按指令"只写 artifacts/"**：doc22 S1 原计划的另外两处写范围**未执行**——
   ① 新建 `scripts/phase5/verify_phase5.py`（门禁脚本暂放 `artifacts/ci/p5_s1_baseline/verify_s1_static.py`，S1 正式落地时再迁入并复用）；
   ② 修改 `scripts/linux/ci.sh` 的 `TARGETS`（+`log_recovery_test`、+`s4_lifecycle_regression_test`）。
   因此**当前 `ci.sh` 仍为 38 target**，这是 Phase 5 起点状态，不是遗漏。
2. **未复制**：根 `CMakeLists.txt`、`test/CMakeLists.txt`、`src/CMakeLists.txt`（U6 不改；哈希见 `cmake.sha256`，由门禁 G4.3 比对；9 个路径内的子目录 `CMakeLists.txt` 已随目录复制）；
   `build*/`（构建产物不参与文件快照回滚，回滚后需重新构建）；
   `docs/`、`artifacts/` 自身（Phase 5 期间文档/证据不回滚）。
3. **`tools/` 只复制 2 个工具**：`bustub-replica`（S5 收缩对象）与 `replicationd`（U7 行为不变）；其余工具与 Phase 5 无关，
   未纳入快照（其哈希在 R6_after 的 t18 540 文件清单内，可由 G6 间接确认未漂移）。
4. 本机 WSL/Git Bash 下的 `sha256sum`/`cp`/`diff` 均使用 MSYS/winuxcmd 工具链；恢复 dry-run 已覆盖工具链语义
   （含"独立临时树恢复 + `sha256sum -c` + `diff -r`"）。
5. 本快照冻结后，**若工作区发生 Phase 5 改动**，`G0.2` 门禁会按设计报 drift——这是"回滚前先确认改动范围"的预期行为，
   不代表基线损坏；基线自身完整性以 `sha256sum -c SHA256SUMS` 为准。

---

## 5. 恢复方式（文件快照回滚；仓库无 git）

### 5.1 完整回滚到 Phase 5 起点

```bash
ROOT=/c/Users/Administrator/Desktop/bustub-master       # 或 Windows: C:\Users\Administrator\Desktop\bustub-master
SNAP="$ROOT/artifacts/rollback/p5_s1_20261127"
cd "$ROOT"

# 1) 恢复 9 个路径（覆盖为 P0/T09+T14 之后、Phase 5 之前的版本）
cp -a "$SNAP/files/." "$ROOT/"

# 2) 若 Phase 5 已创建新文件/新脚本，按 doc22 §2.1 删除（否则会残留"半 Phase 5"树）：
rm -f src/include/bustub_replica/replica_app.h src/bustub_replica/replica_app.cpp \
      src/include/bustub_replica/replica_builder.h src/bustub_replica/replica_builder.cpp \
      tools/bustub-replica/options.h tools/bustub-replica/options.cpp \
      test/replica/replica_config_test.cpp test/replica/replica_builder_test.cpp \
      test/replica/replica_app_test.cpp test/replica/replica_app_no_setter_after_start_test.cpp \
      test/replica/replica_app_embedded_test.cpp \
      scripts/phase5/verify_phase5.py scripts/linux/verify_phase5.sh
# S1 若已改 ci.sh，另需恢复：cp -a "$SNAP/files/scripts/linux/ci.sh" "$ROOT/scripts/linux/ci.sh"

# 3) 校验恢复结果（快照自身 + 工作区）
( cd "$SNAP" && sha256sum -c SHA256SUMS )                                   # 115 OK（快照副本）
( cd "$ROOT" && sed 's#^\([0-9a-f]\{64\}\)  files/#\1  #' "$SNAP/SHA256SUMS" | sha256sum -c - )  # 115 OK（工作区）
```

> 回滚后必须重新配置/构建（`cmake` + `cmake --build`），因为 `build*/` 不参与快照；测试 target 集合以恢复后的
> `ci.sh`/测试目录为准。

### 5.2 只回滚 P0 的 8 个文件（回到 R6_after）

见 `artifacts/rollback/p5_t09_20261127/MANIFEST.md` §1（6 核心文件 + 2 测试文件的 before/ 快照与回滚命令）。
本快照已确认：P0 before 6 文件哈希 = doc20 §7.2 的 R6_after 4 文件 + 2 测试文件对应版本。

---

## 6. 复现本基线（只读源码，只写 artifacts/）

```bash
cd /c/Users/Administrator/Desktop/bustub-master

# ① 冻结快照（115 文件 + SHA256SUMS + FILELIST + 自校验 + 工作区比较）
bash artifacts/ci/p5_s1_baseline/capture_snapshot.sh

# ② 静态门禁（61 API / wire / disk / CMake / ci.sh TARGETS / Phase 5 起点态 / T09+T14 哈希链）
PYTHONIOENCODING=utf-8 python artifacts/ci/p5_s1_baseline/verify_s1_static.py .

# ③ 恢复 dry-run（独立临时树恢复 + 115/115 校验 + 与工作区 diff）
bash artifacts/ci/p5_s1_baseline/restore_dryrun.sh
```

工具环境：Windows 10（MSYS_NT），Python 3.13.5，GNU `sha256sum`/`cp`/`diff`（MSYS/winuxcmd）。
