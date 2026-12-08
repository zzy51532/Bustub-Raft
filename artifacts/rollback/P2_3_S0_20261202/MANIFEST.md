# P2-3 S0/S1 回滚基线 MANIFEST — `artifacts/rollback/P2_3_S0_20261202`

> **文档性质**：回滚基线说明（文件清单 + 校验 + 恢复手册），不是设计方案。
> **用途**：可读性 P2（[`49c`](../../../docs/整合/_drafts/49c_readability_p2.md) §4）**P2-3 S0/S1**
> 「新增统一错误类型 `replication/status.h` + 单测 + 规则落地」的回滚点。
> 本目录保存动手前的只读副本、`SHA256SUMS` / `FILELIST.tsv`、逐文件 diff 与回滚脚本。
> **边界**：只新增 `status.h` / `status.cpp` / `status_test.cpp`，并在 `src/replication/CMakeLists.txt`
> 与 `scripts/linux/ci.sh` 各加一处接线；**不迁移任何旧接口**（S2 的 hard_state/config/startup/
> SnapshotStore 均未动，签名逐字不变），不改 wire/disk 格式，不改 `ReplicaServer` 61 兼容 API。
> **时间**：2026-12-02（Asia/Shanghai）；仓库无 `.git`，回滚完全依赖本目录。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P2_3_S0_20261202` |
| 对应阶段 | P2（49c §4）**P2-3 S0 定义 + S1 新接口先行** |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/P2_3_S0_20261202/` |
| 覆盖文件数 | **8 个交付文件**（新增 3 + 改动 2 + 冻结 3）；`files/` 存 5 个改动前/冻结副本，`_meta/new_files/` 存 3 个新增文件最终副本 |
| 校验结果 | 基线副本自校验 **8/8 OK**（在本目录执行 `sha256sum -c SHA256SUMS`） |
| 版本控制 | 本仓库**无 `.git`**（`git rev-parse` 报 not a git repository） |
| 目录约定 | `files/` 镜像仓库相对路径，恢复时按相同相对路径拷回仓库根；`_meta/` 放 diff、重建件、历史草稿 |

## 2. 覆盖文件（8 个交付文件 + 冻结面对照）

### 2.1 新增文件（回滚 = 删除）

| # | 文件 | 行数 / 字节 | sha256（前 12） | 说明 |
|---|---|---|---:|---|
| 1 | `src/include/replication/status.h` | 77 / 2738 | `fbacfe193531` | `ErrorCode`（10 值，含 kFenced/kNotLeader/kTimeout）+ `ErrorCodeName`（`const char *`）+ `Status`（ok/code/message、Ok/Error、FromLegacy/ToLegacy）+ `IsOk` |
| 2 | `src/replication/status.cpp` | 104 / 2744 | `5b17491822cd` | `ErrorCodeName` 实现 + 旧文本前缀分类（not found/unsupported/io error/checksum mismatch/invalid argument/fenced/not leader/timeout，未知→kInternal）+ FromLegacy/ToLegacy 实现 |
| 3 | `test/replica/status_test.cpp` | 133 / 4711 | `3df202d8b0e6` | 14 个 gtest 用例（成功、各错误码名、消息保留、前缀分类、FromLegacy/ToLegacy 往返与 nullptr、成功不碰 error、拷贝/移动） |

> 说明：路径按仓库既有约定放在 `test/replica/`（`49c` §4.3 同款），`test/CMakeLists.txt` 的
> `file(GLOB_RECURSE ... test/*/*test.cpp)` 自动发现为 `status_test` target，**无需改 test CMake**。
> 任务书中的 `test/replication/` 是笔误；若另建目录会脱离 format/code_shape 的 scope 且与既有布局冲突。
>
> **新增文件最终版副本**另存 `_meta/new_files/`（与工作区逐字节一致、已进 `SHA256SUMS`），用于
> "先回滚、再恢复本批"的双向操作；`_meta/rollback.sh` 默认只删除工作区里的新增文件（不动该副本）。

### 2.2 实际改动文件（回滚 = 用 `files/` 覆盖）

| # | 文件 | 改动前 | 改动后 | 说明 |
|---|---|---|---|---|
| 4 | `src/replication/CMakeLists.txt` | 138 行 / 6682 B / `c704cb8c3c6d` | 140 行 / 6768 B / `b531916ba945` | `bustub_replication` 对象库 NEAR `readiness.cpp` 处加 2 行：P2-3 注释 + `status.cpp` |
| 5 | `scripts/linux/ci.sh` | 486 行 / 25226 B / `7db0ad1c349c` | 486 行 / 25265 B / `7a69d363aa98` | ① `TARGETS` 在 `query_read_index_test` 后加 `status_test`（65→66 target）；② `NEW_FILES` 首位加 `src/replication/status.cpp`（覆盖率门禁口径） |

> `ci.sh` 的两处 diff 见 `_meta/diffs/scripts_linux_ci_sh.diff`；`src CMakeLists` 的 diff 见
> `_meta/diffs/src_replication_CMakeLists.diff`。**未改任何注释中的 "65 个 target" 字样**（仅历史说明，
> 门禁不依赖该数字；如后续 P2-5 统一回填可一并处理）。

### 2.3 冻结面（本批未改，逐字节相同；备份用于核验）

| # | 文件 | 备份 sha256 | 说明 |
|---|---|---|---|
| 6 | `test/CMakeLists.txt` | `f6f0ec08d767…` | glob 自动发现测试；本批不需要改，已确认 target 自动生成 |
| 7 | `scripts/linux/format_baseline.txt` | `ad93d99f48f0…` | **P2-3 开工时状态**（本批未改）。⚠️ 09:45 起并行 **P2-5b** 把 debt 81→74 并更新此文件为 `93592568…`；该修改归 P2-5b（见 `artifacts/rollback/P2_5b_20261202/`），**不属于本批回滚范围** |
| 8 | `scripts/readability/code_shape_baseline.json` | `333e3be4b56c…` | 本批未改（新文件按"基线外"全量阈值检查，无需登记） |
| 9 | `src/replication/CMakeLists.txt`（改动前副本） | 见 2.2 | 由当前文件删除 P2-3 插入的 2 行重建，sha256 与动手前读取值**逐字节一致**（`c704cb8c…`） |
| 10 | `scripts/linux/ci.sh`（改动前副本） | 见 2.2 | 来自本批动手前副本；与当前文件 diff 只有上述两处 |

### 2.4 历史草稿（不参与回滚）

`_meta/draft_stage1/`：09:29 的首版草稿（header-only 版 `status.h` + 13 例测试）。
该版 API 为自由函数 `StatusFromLegacy/StatusToLegacy`、`ErrorCode` 含 `kConflict` 缺
`kFenced/kNotLeader/kTimeout`、成功时清空旧 error → 与 49c §4.2 / 本任务规范不符，
09:33 已重写为最终版。保留仅为审计"改了什么、为什么"。

## 3. 校验与恢复

```bash
# 1) 校验基线副本（在本目录执行）
cd artifacts/rollback/P2_3_S0_20261202 && sha256sum -c SHA256SUMS    # 5/5 OK

# 2) 一键回滚（默认：恢复 3 个 pre 文件 + 删除 3 个新增文件；不重建）
bash artifacts/rollback/P2_3_S0_20261202/_meta/rollback.sh --yes

# 3) 回滚后按需重建 + 复核静态门禁
bash artifacts/rollback/P2_3_S0_20261202/_meta/rollback.sh --rebuild
bash scripts/linux/verify_dir1.sh --static-only
bash scripts/linux/verify_phase6.sh --static-only
```

- 默认**不恢复** `scripts/linux/format_baseline.txt`：该文件由并行 P2-5b 于 09:45 更新，回滚 P2-3 不应抹掉 P2-5b 的成果；确需整树回到 09:29 状态时用 `--restore-shared-baselines`。
- 回滚会重新引入"无 status.cpp 的 `bustub_replication` 源列表 + ci.sh 无 status_test"状态，与 09:29 的 P2-3 前状态一致。
- build 目录可能残留 `status_test` 构建产物；回滚后重新 `cmake -S . -B build-linux` 即可自动移除 target。

## 4. 证据目录

本批验证日志在 `artifacts/ci/p2_3_s0_20261202/`：

| 文件 | 内容 |
|---|---|
| `build.log` | `cmake --build build-linux --target replicationd status_test replication_protocol_test` → `ninja: no work to do.`（rc=0，final tree 已构建） |
| `status_test.log` | 14/14 PASS（独立直测） |
| `replication_protocol_test.log` | 10/10 PASS（独立直测） |
| `replicationd_version.log` | `replicationd 0.4.0 (protocol v4)` |
| `replicationd_build_three_targets.log` / `cli_smoke_final.log` | `replicationd`/`raftctl`/`bustub-replica` 构建 rc=0 + CLI 冒烟（P2-5b 终验共享证据） |
| `verify_dir1_static.log` / `verify_phase6_static.log` | 静态门禁 PASS（6/0、4 checks） |
| `format_files.log` / `format_full.log` | 新文件 3/3 clean；全 scope PASS（114 文件，P2-5b 清红后） |
| `code_shape.log` | PASS（0 新增/变差；2 条 WARN 均为 ToLegacy 适配器的 `std::string *error`，不阻断） |
| `ci_quick.log` / `ci_quick_summary.txt` / `ci_quick_meta.txt` | 最终态 `ci.sh --quick` **RESULT: PASS（CI_RC=0，66 target，582 passed + 6 skipped）**；format check = ok |
| `ci_quick_unit_tests_summary.txt` / `status_test.ci_quick_per_target.log` | 66/66 target 日志 0 FAILED；`status_test` 在该 CI 里 14/14 PASS |
| `verify_rc.txt` / `verify_static.sh` | 本次独立核验的逐项 rc 与复现脚本（`SKIP_BUILD=1` 用已有构建证据） |
| `SUMMARY.md` / `ATTRIBUTION.md` | 证据索引、命令复现、各日志产出者归属 |
| `_races/` | 多 agent 并发 build 损坏 `lib/libbustub.a` 的失败日志（非源码问题，已由 P2-5b 修复；保留审计） |
