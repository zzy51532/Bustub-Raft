# P0-4 after 回滚基线 MANIFEST — `p0_after_20261129`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：2026-11-29 **P0（P0-1..P0-6）收口后当前工作区**的只读快照，作为 P0 完成态的
> **after 回滚点**；同时为 [`dir1_c0_to_p0.patch`](../patches/dir1_c0_to_p0.patch) 的逐文件对账
> 提供 target 哈希，并承载 P0-4 的"回滚演练"实验结果。
> **上游依据**：[`docs/整合/37_未完成项优先级与执行计划.md`](../../../docs/整合/37_未完成项优先级与执行计划.md)
> §2 P0-4；before 基线 [`artifacts/rollback/dir1_c0_20261128/MANIFEST.md`](../dir1_c0_20261128/MANIFEST.md)；
> P0 各子项证据见 `artifacts/p0_1_p0_3/`、`artifacts/p0_2_timeline/`、`artifacts/p0_5/`、`artifacts/p0_6/`。
> **一句话**：本目录是 **2026-11-29 23:16（Asia/Shanghai）工作区** 的 **108 个关键源码 / 测试 /
> 脚本 / 依据文档**的逐字节只读快照，**自校验 `sha256sum -c` 108/108 OK、工作区对账 108/108 SAME、
> 恢复 dry-run 108/108 SAME、目录级 `diff -r` rc=0**。
> **边界**：只做基线，**不改任何源码 / CMake / build**；快照未写 `build*/`、`third_party/`，
> 未覆盖任何既有 `artifacts/` 证据。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `p0_after_20261129` |
| 对应阶段 | **P0-1..P0-6 完成态**（P0-4 交付物；doc37 §2 P0-4 / §7 第 3 周） |
| 创建时间 | capture `2026-11-29 23:16:08 +0800`（全流程见 `_meta/stepA.log`）；seal/verify 见 `_meta/keyfacts.tsv`、`_meta/verify.log` |
| 创建者 | Agent `p0-baseline-rollback`（写范围：`artifacts/rollback/p0_after_20261129/**`、`artifacts/rollback/patches/dir1_c0_to_p0*`、`docs/整合/39`） |
| 仓库根 | Windows `C:\Users\Administrator\Desktop\bustub-master`；MSYS `/c/Users/Administrator/Desktop/bustub-master`；WSL `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 覆盖范围 | **108 个文件**（13 个目录）：方向一 C0 66 文件（A 组）+ P0-1..P0-6 改动并集 40 文件（B 组）+ CI/verify/运维脚本 17（C 组，含重叠）+ 依据文档 7（D 组，含重叠） |
| 文件数 / 字节数 | **108 / 2052882**（约 1.96 MiB；见 `FILELIST.tsv` / `_meta/dir_counts.tsv`） |
| 校验结果 | 自校验 **OK:108 / FAILED:0**（Linux `sha256sum -c`，`_meta/sha256sum_c.log`）；工作区对账 **SAME:108 / DIFF:0 / ABSENT:0**（`_meta/workspace_compare.log`）；恢复 dry-run **SAME:108 / DIFF:0**（`_meta/dryrun_diff.log`）+ 目录级 `diff -r` **rc=0**（`_meta/restore_dryrun_shell.log`） |
| 树摘要 | `tree_digest = be9048c2b76eead9e93d1055b177858a7c2e94b64ac7e14ecbaea2949fcb11ee`（见 `TREE.sha256`；算法：对 `files/` 下按仓库相对路径排序的 `sha256  相对路径` 行串再 sha256） |
| 状态 | ✅ 可作为 P0 完成态的 after 回滚点；与 C0 before 基线通过 patch/对账互相印证 |

### 1.1 目录内容（哪些用于恢复，哪些只是证据）

| 路径 | 性质 | 说明 |
|---|---|---|
| `files/` | **恢复用** | 108 个文件，镜像仓库相对路径（如 `files/src/replication/wal_log.cpp`）；恢复时只复制本目录 |
| `MANIFEST.md` | 证据 | 本文：分组、校验、与 C0/patch 的关系、恢复命令、局限 |
| `SHA256SUMS` | 机器校验 | 108 行 GNU `sha256sum` 格式（路径前缀 `files/`），Linux 可直接 `sha256sum -c` |
| `FILELIST.tsv` | 证据 | 108 行：`path / bytes / mtime / sha256`（LF 行尾，UTF-8） |
| `GROUPS.tsv` | 证据 | 131 行"分组→文件"映射（含跨组重叠）；解释每个文件为什么被收进基线 |
| `TREE.sha256` | 机器校验 | `files/` 全量 checksum 清单的 sha256（checksum-of-checksums） |
| `MAC.txt` | 机器校验 | **完整性链**：对 `SHA256SUMS`/`FILELIST.tsv`/`GROUPS.tsv`/`TREE.sha256`/`MANIFEST.md`/`DRYRUN.log` 逐个记录 sha256 |
| `DRYRUN.log` | 证据 | 恢复 dry-run 的命令、判据与实测输出 |
| `_meta/` | 证据 | 生成器 `baseline.py`、独立校验脚本 `verify_after_baseline.sh`、capture/verify 日志、逐文件对账、来源说明 `sources.md`、关键事实表（**不参与恢复**） |

---

## 2. 覆盖清单（按分组）

分组定义与完整文件清单见 `GROUPS.tsv`（机器可读）；本节给数量与口径。

| # | 分组 | 条目数 | 说明 |
|---|---|---:|---|
| A | `A_dir1_c0_66` | 66 | **方向一 66 文件**：从 C0 基线 `FILELIST.tsv` 读取的同一批路径（当前内容）。覆盖 `src/include/replication`、`src/replication`、`src/include/bustub_replica`、`src/bustub_replica`、`test/recovery`、`test/replica`、`tools/{replicationd,bustub-replica,bustub-sql-client,bustub-pitr}`、`scripts/linux` 4 个门禁脚本、`docs/整合/28–31` |
| B1 | `B_P0-1/P0-3` | 7 | P0-1 `WalLog::Reset` 删段失败可见化 + P0-3 测试侧平台修复（来源 `artifacts/p0_1_p0_3/REPORT.md` §6） |
| B2 | `B_P0-2` | **17** | P0-2 归档 timeline 一致性集合（来源 `artifacts/p0_2_timeline/p0_2_changes.patch` 的 17 个 `--- a/` 段） |
| B3 | `B_P0-5` | 15 | P0-5 readyz 统一 / `verify_dir1.sh` / `recovery_e2e_test` / CI 接线（来源 [`docs/整合/38`](../../../docs/整合/38_P0-5完成报告.md) §7） |
| B4 | `B_P0-6` | 2 | P0-6 backup/PITR 复验脚本：`verify_pitr.sh`（新增）+ `verify_backup.sh`（强化 HST1 断言）（来源 `artifacts/p0_6/SUMMARY.md`） |
| C | `C_scripts` | 17 | **CI / verify 脚本**：`ci.sh`、`verify_dir1.sh`、`verify_phase6.sh`、`verify_phase5.sh`、`verify_p4.sh`、`verify_p5.sh`、`verify_backup.sh`、`verify_pitr.sh`、`check_layers.sh`、`format_check.sh`、`lint_docs.sh`、`scripts/lint_docs.py`、PITR 工具链 5 个脚本 |
| D | `D_docs` | 7 | 依据/完成报告：`docs/整合/32–38`（SLO 契约、方向一方案/崩溃矩阵/完成报告、总体结构、P0 计划、P0-5 报告） |
| — | **去重并集** | **108** | 131 条目 - 23 个跨组重复 = 108 个唯一文件 |

### 2.1 去重口径（131 → 108）

- `A∩B = 14`：这 14 个文件既是方向一 C0 基线文件、又被 P0 改过（`wal_log.*`、`raft_node.*`、
  `ci.sh`、`replica_builder.cpp`、`replicationd.cpp`、`replica_app_test.cpp`、`wal_log_test.cpp`、
  `pitr_restore.cpp`、`archive_coordinator.*`、`replica_archive_service.*`）；
- `A∩C = 4`（`ci.sh`、`verify_phase6.sh`、`verify_p4.sh`、`verify_p5.sh`），`B∩C = 5`
  （`ci.sh`、`verify_dir1.sh`、`verify_backup.sh`、`verify_pitr.sh`、`pitr_cli_e2e.py`）；
- `B` 组内部 `P0-2` 与 `P0-5` 共有 `src/bustub_replica/replica_builder.cpp`（P0-2 改归档装配，
  P0-5 改 `/readyz` 路由），故 `B` 条目 41、唯一 40。

### 2.2 `P0-2 = 17 文件`为什么单列（任务口径中的 "P0 改动 17 文件"）

`artifacts/p0_2_timeline/p0_2_changes.patch` 恰好覆盖 **17 个文件**（P0-2 的完整改动面）：

```text
scripts/linux/pitr_cli_e2e.py
src/bustub_replica/archive_coordinator.cpp
src/bustub_replica/replica_archive_service.cpp
src/bustub_replica/replica_builder.cpp
src/include/bustub_replica/archive_coordinator.h
src/include/bustub_replica/replica_archive_service.h
src/include/replication/wal_archive.h
src/include/replication/wal_timeline.h
src/replication/wal_archive.cpp
src/replication/wal_timeline.cpp
test/replica/archive_coordinator_test.cpp
test/replica/replica_archive_service_test.cpp
tools/bustub-pitr/main.cpp
tools/bustub-pitr/pitr_restore.cpp
tools/bustub-pitr/pitr_restore.h
tools/bustub-pitr/pitr_test.cpp
tools/bustub-pitr/README.md
```

**P0 整体改动并集是 40 个文件**（不止 17）：P0-1/P0-3 7 + P0-2 17 + P0-5 15 + P0-6 2 - 1 个重叠
（`replica_builder.cpp` 被 P0-2/P0-5 共同修改）= **40**。本基线把 40 个全部收录（B 组），
**17 不是 P0 全部改动数，只是 P0-2 子项的改动数**——报告与 MANIFEST 均按此口径，不合并声称。

### 2.3 按目录统计（`FILELIST.tsv` 实测）

| 目录 | 文件数 | 字节数 |
|---|---:|---:|
| `docs/整合/` | 11 | 417561 |
| `scripts/linux/` | 16 | 225499 |
| `scripts/lint_docs.py` | 1 | 4702 |
| `src/include/`（`replication/` + `bustub_replica/`） | 28 | 259322 |
| `src/replication/` | 16 | 310405 |
| `src/bustub_replica/` | 7 | 121913 |
| `test/recovery/` | 13 | 241911 |
| `test/replica/` | 7 | 277511 |
| `test/support/` | 1 | 11349 |
| `tools/bustub-pitr/` | 5 | 131433 |
| `tools/bustub-replica/` | 1 | 10293 |
| `tools/bustub-sql-client/` | 1 | 10619 |
| `tools/replicationd/` | 1 | 30364 |
| **合计** | **108** | **2052882** |

> 注意 `tools/bustub-pitr/README.md` 与 `test/support/faulty_fs.h` 是 P0 新增/改动面文件；
> `src/include/replication/{readiness.h,wal_archive.h,wal_timeline.h}` 等 42 个文件**不在 C0 基线内**
> （见 §3.2），它们由本 after 基线整文件恢复，不进入 patch。

---

## 3. 与 C0 before 基线、patch 的关系

### 3.1 C0（before）→ 本基线（after）

```text
C0:  artifacts/rollback/dir1_c0_20261128/files   66 文件（2026-11-28 23:49 快照）
P0:  artifacts/rollback/p0_after_20261129/files 108 文件（2026-11-29 23:16 快照）
```

对 66 个 C0 路径逐文件 sha256 对账（以 C0 基线为 before、当前树为 after）：

```text
baseline_files=66  same=45  changed=21  missing=0  added_in_scope=0
```

21 个 changed：`scripts/linux/ci.sh`、`src/bustub_replica/{archive_coordinator,replica_archive_service,replica_builder}.cpp`、
`src/include/bustub_replica/{archive_coordinator,replica_archive_service}.h`、
`src/include/replication/{client_messages,raft_node,snapshot_service,snapshot_store,wal_log,wal_writer}.h`、
`src/replication/{raft_node,snapshot_service,snapshot_store,wal_log,wal_writer}.cpp`、
`test/recovery/wal_log_test.cpp`、`test/replica/replica_app_test.cpp`、
`tools/bustub-pitr/pitr_restore.cpp`、`tools/replicationd/replicationd.cpp`。
其中方向一 C1–C8 贡献大部分，P0-1（`wal_log.*`）、P0-2（归档系）、P0-5（readyz 系 + `ci.sh`）、
P0-6（`ci.sh` 之外的脚本不在 66 内）叠加在 C8 之后。

### 3.2 patch 与"新增文件清单"

[`../patches/dir1_c0_to_p0.patch`](../patches/dir1_c0_to_p0.patch)（218 KB / 4310 行 / 21 文件 /
158 hunk）只覆盖 **C0 基线存在的 66 个文件**；C0 之后新增的 **42 个文件**不在 patch 内，
单列 [`../patches/dir1_c0_to_p0.NEWFILES.tsv`](../patches/dir1_c0_to_p0.NEWFILES.tsv)（含 sha256 与
所属分组），恢复时由本 after 基线整文件提供。patches 目录的既有证据（`SHA256SUMS` 等）未被改动，
本 patch 用独立的 `dir1_c0_to_p0.SHA256SUMS` 记录。

---

## 4. 校验（验收命令与实测结果）

### 4.1 基线自校验（副本内部逐文件）

```bash
cd artifacts/rollback/p0_after_20261129
sha256sum -c SHA256SUMS              # Linux/GNU coreutils（WSL 实测）
python3 _meta/baseline.py verify     # 本机口径：SHA256SUMS + 工作区对账 + dry-run + MAC 链
```

实测（`_meta/sha256sum_c.log`、`_meta/verify.log`）：

```text
sha256sum_c_rc=0  OK=108  FAILED=0
sha256_self_check = OK:108 FAILED:0
```

### 4.2 工作区对账（基线副本 vs capture 时刻工作区）

```text
workspace_compare = SAME:108 DIFF:0 ABSENT:0
```

判据：逐文件 sha256（不是大小/mtime）；捕获时基线就是当时工作区，故应 100% SAME。
逐文件明细：`_meta/workspace_compare.log`。

### 4.3 恢复 dry-run（files/ → 临时目录 → 与基线逐字节比较）

恢复语义：**恢复 = 把 `files/` 下的相对路径覆盖回仓库根**（`files/src/...` → `src/...`）。

- Python dry-run（`_meta/dryrun_diff.log`）：`SAME:108 DIFF:0`；目录级 `diff -r -q` **rc=0**
  （rc 记录在 `_meta/stepA.log`；GNU 权威复核见 `_meta/dryrun_tree_diff_gnu.log`；本机 Windows 的
  diff 是 winuxcmd 移植版，即使无差异也会逐文件打印比较行，故其原始输出 `_meta/dryrun_tree_diff.log`
  不作为判据，仅保留原始记录）；
- 独立 shell dry-run（`_meta/restore_dryrun_shell.log`，WSL Ubuntu）：

```text
cp -a files/. $TMP/repo/
diff -r -q files $TMP/repo        → diff_rc=0
(cd $TMP/repo && sha256sum -c SHA256SUMS_without_files_prefix)
                                  → restore_sha256sum_c_rc=0  OK=108  FAILED=0
restore_tree_files=108  restore_tree_bytes=2052882
```

### 4.4 完整性链（MAC.txt）

`MAC.txt` 记录 `SHA256SUMS` / `FILELIST.tsv` / `GROUPS.tsv` / `TREE.sha256` / `MANIFEST.md` /
`DRYRUN.log` 的 sha256；`python3 _meta/baseline.py verify` 复核该链。它只提供**完整性**证据
（发现单点篡改/丢失），不提供密码学真实性（本仓无密钥管理）。

### 4.5 复跑方式（可审计、可重建）

```bash
# 1) 重新捕获 after 基线（只读源码，只写本目录）
python3 artifacts/rollback/p0_after_20261129/_meta/baseline.py capture
# 2) 写 MANIFEST/DRYRUN 后封存（TREE + MAC + keyfacts）
python3 artifacts/rollback/p0_after_20261129/_meta/baseline.py seal
# 3) 独立复验
python3 artifacts/rollback/p0_after_20261129/_meta/baseline.py verify
# 4) WSL/Linux 口径：sha256sum -c + 恢复 dry-run
wsl -d Ubuntu -- bash -lc 'cd /mnt/c/.../bustub-master && bash artifacts/rollback/p0_after_20261129/_meta/verify_after_baseline.sh'
```

---

## 5. 恢复命令（回滚到 P0 完成态）

**Linux / WSL（推荐，与 CI 同口径）**

```bash
# 安全前置：先确认要恢复的文件在目标树中存在（只覆盖、不删除其他文件）
cd <repo-root>
cp -a artifacts/rollback/p0_after_20261129/files/. .
# 验证恢复结果（108 个基线文件应全部 OK）
sed 's#  files/#  #' artifacts/rollback/p0_after_20261129/SHA256SUMS > /tmp/p0_after.sums
sha256sum -c /tmp/p0_after.sums
```

**Windows（Git Bash 的 sha256sum -c 有偏差，用 Python 校验）**

```bash
cd /c/Users/Administrator/Desktop/bustub-master
cp -a artifacts/rollback/p0_after_20261129/files/. .
python3 artifacts/rollback/p0_after_20261129/_meta/baseline.py verify
```

恢复后需要重建 build（`cmake --build build-linux -j16` / Windows `ninja`）；本基线不含
`CMakeLists.txt` 的根/`test`/`tools` 层（P0 未改），`src/replication/CMakeLists.txt` 与
`src/bustub_replica/CMakeLists.txt` 已收录。

### 5.1 反向：回滚到 C0（方向一 before）

用 patch 反向应用（在 C0 内容树上等价于 `dir1_c0_to_p0.patch` 的反向）：

```bash
# 在 P0 完成态仓库根（仅限 66 个 patch 作用域文件）：
patch -R -p1 --dry-run < artifacts/rollback/patches/dir1_c0_to_p0.patch   # 先 dry-run
patch -R -p1 < artifacts/rollback/patches/dir1_c0_to_p0.patch
# 恢复 C0 内容（含 baseline 不覆盖的新增文件的处理方式）：
#   1) 66 个文件：上述反向 patch 回到 C0 内容；
#   2) 42 个 C0 之后新增文件：按 dir1_c0_to_p0.NEWFILES.tsv 清单删除（C0 时不存在）；
#   3) 完整 C0 快照可直接 cp -a artifacts/rollback/dir1_c0_20261128/files/. .
```

> 注意：**反向 patch 只作用于 66 个 C0 路径**；新增文件不会被 patch 删除，必须按
> NEWFILES.tsv 显式删除，否则"回滚"不完整（这是 patch 方案的固有限制，本基线用清单兜底）。

---

## 6. 回滚演练（P0-4 第 3 项，实测）

演练脚本 [`../patches/drill_dir1_c0_to_p0.sh`](../patches/drill_dir1_c0_to_p0.sh)，完整日志
[`../patches/dir1_c0_to_p0.DRILL.log`](../patches/dir1_c0_to_p0.DRILL.log)（WSL Ubuntu / GNU patch 2.8）。

| # | 步骤 | 结果 |
|---|---|---|
| 1 | 临时目录复制 C0 基线 66 文件，前态 `sha256sum -c` 对 C0 | ✅ 66/66 OK（tree1 文件数 66） |
| 2 | `patch -p1 --dry-run` → `patch -p1` 正向应用 | ✅ dry-run 干净；21 个文件 patching，0 reject |
| 3 | 逐文件 sha256 vs 当前工作区（66 个 patch 作用域） | ✅ 66/66 OK |
| 4 | `patch -R -p1` 反向应用 → 回 C0，再正向应用 | ✅ 反向 dry-run 干净；回 C0 66/66；往返后仍 66/66 = 当前 |
| 5 | 临时树跑 `scripts/linux/verify_dir1.sh --static-only` | ✅ `RESULT: PASS`，S1–S7 共 **PASS=6 FAIL=0**（日志内 16 条 PASS 明细） |
| — | 汇总 | **PASS=12 FAIL=0，RESULT: PASS** |

**演练限制（不隐瞒）**：C0 基线只覆盖 66 个关键文件，**没有全仓库 C0 快照**；因此静态门禁的临时树里，
patch 作用域外的文件（42 个 P0 新增文件、docs、artifacts 基线、根 CMake 等）复制自当前工作区。
本演练证明 **(a) patch 能干净地打在逐字节 C0 内容上、(b) 打完后 66 文件 == 当前工作区、(c) 该树静态
门禁 PASS**；**不**声称"C0 全仓库 + patch 可构建 / 可跑 18 阶段 CI"（那需要全仓库 C0 快照与全量构建）。

---

## 7. 局限 / 不声称

1. **不是全仓库快照**：只收录 108 个关键源码/测试/脚本/依据文档；`third_party/`、`build*/`、
   根 `CMakeLists.txt`、`test/CMakeLists.txt`、`tools` 层 CMake、`artifacts/ci` 基线等不在内。
   P0 未改根/test/tools CMake（P0-5 只改 `src/*/CMakeLists.txt`，已收录），但完整重建仍以工作区为准。
2. **不含 artifacts 证据树**：`artifacts/p0_*`、`artifacts/ci/*` 等证据不进快照（它们是证据，不是恢复对象）；
   恢复后若要复跑 `verify_dir1.sh`，需要工作区现有的 `artifacts/ci` 基线（本基线假设它们仍在）。
3. **patch 只覆盖 C0 66 文件**：42 个新增文件不在 patch 内（清单见 NEWFILES.tsv），反向回滚需按清单删除。
4. **回滚演练不构建**：未执行 `cmake --build`（P0-4 任务只要求静态门禁 + 逐文件对账；构建与全量 CI
   属 P0-6/全量 CI 的独立长时验证）。因此本基线**不**声称"恢复后 18 阶段 CI 已通过"。
5. **Windows 口径**：baseline.py 的 Python 校验用 hashlib（本机 sha256sum.exe 为 winuxcmd 移植版，
   `-c` 有偏差）；GNU `sha256sum -c` 与 dry-run 实测在 WSL Linux 完成，跨平台恢复命令见 §5。
6. **文档快照截止**：D 组收录 `docs/整合/32–38`，**不含**本基线自身的完成报告 `docs/整合/39`（报告是
   本基线的说明，不是被快照的代码面；如需快照报告可从工作区直接取得）。

---

## 8. 证据索引

```text
artifacts/rollback/p0_after_20261129/
├── MANIFEST.md                 本文
├── SHA256SUMS                  108 行机器校验（files/ 前缀）
├── FILELIST.tsv                108 行 path/bytes/mtime/sha256
├── GROUPS.tsv                  131 行分组映射（A/B1..B4/C/D）
├── TREE.sha256                 checksum-of-checksums
├── MAC.txt                     记录完整性链
├── DRYRUN.log                  恢复 dry-run 记录
├── files/                      108 个恢复用文件
└── _meta/
    ├── baseline.py             capture / seal / verify 生成器（含分组定义与来源注释）
    ├── verify_after_baseline.sh WSL 独立校验（sha256sum -c + shell dry-run）
    ├── stepA.log               capture 实测
    ├── verify.log              独立复验实测
    ├── sha256sum_c.log         GNU sha256sum -c 实测（108/108 OK）
    ├── restore_dryrun_shell.log shell dry-run 实测（diff rc=0 / 108 OK）
    ├── workspace_compare.log   逐文件 SAME/DIFF
    ├── dryrun_diff.log / dryrun_tree_diff.log
    ├── dryrun_tree_diff_gnu.log  GNU diff -r 权威复核（rc=0 / 108 文件）
    ├── dir_counts.tsv / keyfacts.tsv
    └── sources.md              每个 P0 分组的来源与证据链接
artifacts/rollback/patches/
├── dir1_c0_to_p0.patch         C0 -> P0 unified diff（21 文件 / 158 hunk）
├── dir1_c0_to_p0.FILELIST.tsv  66 行逐文件状态（same/changed + sha256 + hunk 数）
├── dir1_c0_to_p0.NEWFILES.tsv  42 个 C0 之后新增文件（不进 patch）
├── dir1_c0_to_p0.SHA256SUMS    本 patch 套件的校验和
├── dir1_c0_to_p0.DRILL.log     回滚演练完整日志（PASS=12 FAIL=0）
├── generate_dir1_c0_to_p0.sh   可复跑生成器
└── drill_dir1_c0_to_p0.sh      可复跑演练脚本
docs/整合/39_P0完成与回滚基线报告.md   P0 完成/回滚基线报告（P0-4 交付物）
```
