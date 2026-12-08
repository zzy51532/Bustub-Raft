# P2-3 S0/S1 完成报告：统一错误类型 `Status`（2026-12-02）

> **任务**：可读性 P2（[`49c`](../../../docs/整合/_drafts/49c_readability_p2.md) §4）**P2-3 S0/S1**——
> 新增 `src/include/replication/status.h`（+ `src/replication/status.cpp`）+ 单测 +
> "新接口一律 `Status`"的规则落地；**不迁移旧接口**（S2 试点 hard_state/config/startup/SnapshotStore 不做），
> 不改现有签名、不改 wire/disk 格式、不改 `ReplicaServer` 61 兼容 API。
> **结论**：**完成**。新文件首版即 clang-format clean；`status_test` **14/14 PASS**、
> `replication_protocol_test` **10/10 PASS**；`verify_dir1` / `verify_phase6` / format 全 scope /
> code shape 全部 PASS；最终 `ci.sh --quick` **RESULT: PASS（CI_RC=0，66 target，582 passed + 6 skipped）**；
> S2 试点簇文件**逐字节未动**。**回滚**见 [`MANIFEST.md`](MANIFEST.md)。

---

## 0. 一句话结论

`replication::Status`（`ErrorCode` + 消息 + `FromLegacy`/`ToLegacy` 旧接口适配）已可用，
新代码有了统一错误类型，旧接口一个没动；S1 的 review 规则写入 §2.3。

## 1. 交付清单（3 新 + 2 改 + 2 冻结）

| # | 文件 | 状态 | 行数 / 字节 | sha256（前 12） | 说明 |
|---|---|---|---:|---|---|
| 1 | `src/include/replication/status.h` | **新建** | 77 / 2738 | `fbacfe193531` | `ErrorCode` 10 值、`ErrorCodeName(const char *)`、`Status`（`ok/code/message`、`Ok/Error`、`FromLegacy`/`ToLegacy`）、`IsOk` |
| 2 | `src/replication/status.cpp` | **新建** | 104 / 2744 | `5b17491822cd` | `ErrorCodeName` 实现、旧文本前缀分类、`FromLegacy`/`ToLegacy` 实现 |
| 3 | `test/replica/status_test.cpp` | **新建** | 133 / 4711 | `3df202d8b0e6` | 14 个用例：成功/各错误码名/消息保留/前缀分类/FromLegacy 空串与未知/ToLegacy 成功不碰 error、nullptr/拷贝移动/往返 |
| 4 | `src/replication/CMakeLists.txt` | 改（+2 行） | 140 / 6768 | `b531916ba945` | `bustub_replication` 对象库加 `status.cpp`（`readiness.cpp` 旁，含 P2-3 注释） |
| 5 | `scripts/linux/ci.sh` | 改（2 处） | 486 / 25265 | `7a69d363aa98` | `TARGETS` 加 `status_test`（65→66）；`NEW_FILES` 首位加 `src/replication/status.cpp`（覆盖率口径） |
| 6 | `test/CMakeLists.txt` | **未改**（冻结） | 130 / 6793 | `f6f0ec08d767` | `file(GLOB_RECURSE ... test/*/*test.cpp)` 自动发现 `status_test`，**无需改 CMake** |
| 7 | `scripts/readability/code_shape_baseline.json` | **未改**（冻结） | 1287 / 35679 | `333e3be4b56c` | 新文件按"基线外"全量阈值检查，无需登记 |

> **测试路径说明**：任务书写的是 `test/replication/status_test.cpp`，实际按 49c §4.3 与仓库既有布局
> 放在 **`test/replica/status_test.cpp`**（`test/replica/` 是复制层测试目录；`test/replication/` 不存在）。
> 放在 `test/replica/` 才能被 `test/CMakeLists.txt` 的 glob 自动发现，并落入 format/code_shape 的
> scope（新文件必须 clean）；若新建 `test/replication/` 反而会脱离两个门禁的 scope。
> `scripts/linux/format_baseline.txt` 本批未改（开工时 `ad93d99…`；09:45 起由并行 **P2-5b** 更新为
> 当前 `93592568…`，属 P2-5b 范围，见其回滚目录）。

## 2. 与 49c §4.2 设计对照

| 设计项 | 49c §4.2 要求 | 落地 |
|---|---|---|
| `ErrorCode` | 10 值：ok/not-found/unsupported/io/checksum/invalid-argument/fenced/not-leader/timeout/internal；`uint8_t` | ✅ `kOk=0, kNotFound, kUnsupported, kIo, kChecksum, kInvalidArgument, kFenced, kNotLeader, kTimeout, kInternal` |
| `Status` | 默认 ok；`Status::Ok()` / `Status::Error(code, message)`；`ok()/code()/message()` | ✅ 默认构造 = kOk；`Ok()` 不分配（空串 SSO）；`Error` 保存分类 + 逐字消息；`[[nodiscard]]` |
| `FromLegacy` | `bool + std::string` 旧结果 → `Status` | ✅ `static Status FromLegacy(bool ok, std::string error)`：`ok=true → Ok（忽略 error）`；否则按前缀分类，消息原样保留 |
| `ToLegacy` | `Status` → 旧 `bool + std::string *error` | ✅ `bool ToLegacy(bool *ok, std::string *error) const`：回填 `ok`；**仅失败时**逐字写 `error`；`ok`/`error` 均可为 `nullptr` |
| `ErrorCodeName` | 稳定短名，供日志/指标 | ✅ `const char *`：`ok/not_found/unsupported/io/checksum/invalid_argument/fenced/not_leader/timeout/internal` |
| `IsOk` | inline 判定别名 | ✅ `inline bool IsOk(const Status &)` |
| 文本逐字兼容 | 迁移期旧测试的 `find("...")` 不受影响 | ✅ `ToLegacy` 失败时把 `message()` **原样**写回；成功不碰调用方 `error`（保持旧"成功不写 error"） |
| 不抛异常 / 成功不分配 | 与仓库 0-throw 风格一致 | ✅ 无 throw；成功只构造空 `std::string`（SSO，不堆分配） |
| `error == nullptr` 容忍 | 每处旧调用可传 nullptr | ✅ `ToLegacy(nullptr, ...)`、`(..., nullptr)`、`(nullptr, nullptr)` 均有单测 |

**前缀分类**（`status.cpp::Classify`）：先匹配 4 个既有 `ObjectStoreError` 前缀
（`not found: ` / `unsupported: ` / `io error: ` / `checksum mismatch: `），另加 4 个**互不重叠**的
显式前缀（`invalid argument: ` / `fenced: ` / `not leader: ` / `timeout: `）；**其余（含空串）→ `kInternal`**，
避免把未知文本误判成 IO 可重试。旧接口 `false` 但没写 `error`（空串）时生成合成文本
`"unknown error"`（49c 未规定；属边缘，见 §6.2）。

### 2.3 S1：新接口规则（写入 review checklist 的建议原文）

> 新增/新改的对外接口一律返回 `replication::Status`；不再新增 `bool + std::string *error` 形态。
> 旧接口在 S2 迁移期可以保留，只能以**非虚 inline 适配器**方式转发到 `Status` 实现（`ToLegacy`），
> 不允许保留两份逻辑。错误分类用 `ErrorCode`，日志/指标用 `ErrorCodeName`，**不要按 message 文本分支**。
> 迁移期文本必须逐字保留（旧测试有约 311 处 `find("...")` 断言）。

## 3. 验证证据（WSL2 Ubuntu / RelWithDebInfo / `build-linux`）

| 验证项 | 命令 | 结果 | 日志 |
|---|---|---|---|
| 构建（66 target 全量 + `replicationd`/`raftctl`/`bustub-replica`） | `bash scripts/linux/ci.sh --quick`（构建阶段）+ `cmake --build build-linux --target replicationd raftctl bustub-replica` | **build ok / rc=0**；`replicationd` 二进制可用 | `ci_quick.log`、`ci_quick_meta.txt`（P2-5b 终验，`ci.sh` sha `7a69d363…` 与当前一致） |
| `status_test` | `./build-linux/test/status_test --gtest_brief=1` | **14/14 PASS**（≥10 要求满足） | `status_test.log`、`status_test.ci_quick_per_target.log` |
| `replication_protocol_test` | `./build-linux/test/replication_protocol_test --gtest_brief=1` | **10/10 PASS** | `replication_protocol_test.log` |
| `replicationd` 冒烟 | `./build-linux/bin/replicationd --version` | `replicationd 0.4.0 (protocol v4)`，rc=0 | `replicationd_version.log` |
| `verify_dir1.sh --static-only` | 同左 | **PASS（PASS=6 FAIL=0）**：S3 disk 25 / S4 61 兼容 API / S5 wire / S6 readyz / S7 CI 接线全绿 | `verify_dir1_static.log` |
| `verify_phase6.sh --static-only` | 同左 | **PASS（static only, 4 checks）** | `verify_phase6_static.log` |
| format（新/改文件） | `format_check.sh --files status.h status.cpp status_test.cpp` | **3/3 clean**（clang-format 19.1.5） | `format_files.log` |
| format（全 scope ratchet） | `format_check.sh` | **PASS**：114 文件（clean=96 / changed=1 / new=17；豁免 73 debt），3 个新文件在内 | `format_full.log` |
| code shape gate | `code_shape_check.sh --check` | **PASS（0 处新增/变差）**；2 条 WARN 均为 `ToLegacy` 适配器的 `std::string *error`（不阻断） | `code_shape.log` |
| `ci.sh --quick`（最终态） | `bash scripts/linux/ci.sh --quick` | **RESULT: PASS（CI_RC=0）**：13 阶段全 ok；format check = ok；66/66 target 单测 **582 passed + 6 skipped, 0 failed** | `ci_quick.log`、`ci_quick_summary.txt`、`ci_quick_unit_tests_summary.txt` |
| S2 试点簇未迁移 | 10 个文件 sha256 与 P2-3 开工前逐一相等；旧签名计数 = 49c §4.4（hard_state.h 2 / config.h 1 / startup.h 1 / snapshot_store.h 9 / snapshot_file.h 2） | **SAME ×10；旧 `std::string *error` 计数 15 处原样** | 本报告 §3.1 |

### 3.1 S2 试点簇"未迁移"证据（任务边界硬要求）

```
SAME  src/include/replication/hard_state.h      SAME  src/replication/hard_state.cpp
SAME  src/include/replication/config.h          SAME  src/replication/config.cpp
SAME  src/include/replication/startup.h         SAME  src/replication/startup.cpp
SAME  src/include/replication/snapshot_store.h  SAME  src/replication/snapshot_store.cpp
SAME  src/include/replication/snapshot_file.h   SAME  src/replication/snapshot_file.cpp
```
`std::string *error` 声明数：`hard_state.h` 2、`config.h` 1、`startup.h` 1、`snapshot_store.h` 9、
`snapshot_file.h` 2（与 49c §4.4 分簇表一致，未变）。此外 `verify_dir1` 的 61 兼容 API / disk 25 / wire
全部 PASS，说明既有签名与格式零改动。

## 4. format 既有红记录（开工前状态）

- P2-3 开工时（09:22）`format_check.sh` 全 scope 有 **4 个既有红**（均非本批文件）：
  `src/include/bustub_replica/{archive_coordinator,replica_app,replica_archive_service,replica_builder}.h`；
  并行 **P2-5b** 实测范围是 10 个（lead 已批准扩展），已在 09:45-10:00 做纯格式化 + 定向收紧基线
  （debt 81→74），**全 scope 转绿**。P2-3 的 3 个新文件首版即 clean，从未出现在红名单。
- 结论：本批没有新增 format 债务；"format 既有红"在 P2-3 交付时已由 P2-5b 清零。

## 5. 回滚（任务要求 7 项已覆盖）

```bash
cd artifacts/rollback/P2_3_S0_20261202 && sha256sum -c SHA256SUMS      # 8/8 OK
bash artifacts/rollback/P2_3_S0_20261202/_meta/rollback.sh --yes      # 恢复 3 个 pre 文件 + 删除 3 个新文件
```
| 回滚覆盖项 | 位置 |
|---|---|
| `src/replication/CMakeLists.txt`（改动前 138 行 / `c704cb8c…`，逐字节校验） | `files/src/replication/CMakeLists.txt` |
| `scripts/linux/ci.sh`（改动前 / `7db0ad1c…`） | `files/scripts/linux/ci.sh` |
| `test/CMakeLists.txt`（未改，冻结面） | `files/test/CMakeLists.txt` |
| `format_baseline.txt`（P2-3 开工时 `ad93d99…`；本批未改） | `files/scripts/linux/format_baseline.txt` |
| `code_shape_baseline.json`（未改，冻结面） | `files/scripts/readability/code_shape_baseline.json` |
| `status.h` / `status.cpp` / `status_test.cpp`（新增，最终版副本供恢复批次） | `_meta/new_files/`（回滚默认删除工作区副本） |
| 历史首版草稿（header-only，已废弃） | `_meta/draft_stage1/` |
| 逐文件 diff | `_meta/diffs/` |

## 6. 遗留 / 风险（不阻塞验收）

1. **`Error(kOk, msg)` 未归一化**：若调用方误传 `kOk`，会得到 `ok()==true` 但 `message()` 非空的
   `Status`。约定是 `Error` 只传非 `kOk`；S2 迁移时可加 `normalize`/debug assert。
2. **`FromLegacy(false, "")` 合成 `"unknown error"`**：旧实现失败且不写 error 的边缘情况下，
   文本不是原样往返（旧空串 → `"unknown error"`）。S2 迁移时尽量让新实现失败必写 message，
   或对空串改用空 message（若确认无测试依赖）。
3. **code_shape 2 条 WARN**：`status.h`/`status.cpp` 的 `ToLegacy(..., std::string *error)` 属
   49c §4.2 设计本身要求的旧接口适配器；门禁只提示不阻断。新业务接口不得再出现该形态（S1 规则）。
4. `ci.sh` 注释里 "65 个 target" 字样未改（历史说明，门禁不依赖；可随 P2-5 统一回填）。
5. `ErrorCode` 数值已定（0..9），后续只允许追加，不得改既有值（日志/指标可能按值归档）。

## 7. 协作与环境说明（可审计）

- 本批最终源码由 **lead 在共享工作区直接落盘**（09:33 定稿；`status.h/.cpp`、`status_test.cpp`、
  `src/replication/CMakeLists.txt`、`ci.sh`）。本核验 agent（impl-p2-3-s0）**未改任何 src/test 源码**，
  只做：独立核验、回滚基线（`artifacts/rollback/P2_3_S0_20261202/`）、证据归档（`artifacts/ci/p2_3_s0_20261202/`）与本报告。
- 首版（09:29，header-only、自由函数 `StatusFromLegacy/StatusToLegacy`、缺 kFenced/kNotLeader/kTimeout、
  `ToLegacy` 成功清空 error）与 49c §4.2 不符，09:33 被重写为最终版；首版留存于 `_meta/draft_stage1/`。
- 多 agent 共享 `build-linux` 期间，`lib/libbustub.a` 在 09:44 / 09:48 两次被并发 `ar` 写坏
  （`malformed archive` / `file truncated`）；由 P2-5b 重建修复（372 MB / 180 members）。
  失败日志留存 `artifacts/ci/p2_3_s0_20261202/_races/`（**非源码问题**）。
- 最终 `ci.sh --quick` 由 lead（09:52–09:54）与 P2-5b（09:59:07–10:00:08，固化日志）各跑一次，均 PASS；
  本报告引用 P2-5b 固化日志（含 66 target 汇总与 `status_test` per-target 日志）。

## 8. 验收自查（对着任务书 7 步）

| 任务步骤 | 结果 |
|---|---|
| ① 备份 `src/replication/CMakeLists.txt`、test CMake/索引、format_baseline | ✅ `artifacts/rollback/P2_3_S0_20261202/`（files/ + SHA256SUMS + FILELIST.tsv + MANIFEST + rollback.sh） |
| ② 新建 `status.h`：ErrorCode（unsupported/not-found/io/checksum/...）、Status（成功不分配）、FromLegacy/ToLegacy、Ok/Error、文本逐字兼容 | ✅ 见 §1/§2；14 例单测覆盖 |
| ③ 新增 `status_test.cpp`（10+ 用例）+ test glob 确认 | ✅ 14 例；glob 自动发现 `status_test`，test CMake 未改 |
| ④ 构建 `replicationd` + `status_test`；跑 status_test 10+/10+ 与 `replication_protocol_test` | ✅ 66 target build ok；14/14、10/10 |
| ⑤ `verify_dir1 --static-only` / `verify_phase6 --static-only` / `ci.sh --quick`（format 既有红记录） | ✅ 6/0、4 checks、最终 quick PASS；既有红记录见 §4 |
| ⑥ 新文件 format clean、无新增 `std::string *error` 到新头 | ⚠️ format clean ✅；新头**仅 1 处** `std::string *error`，为 49c §4.2 要求的 `ToLegacy` 适配器（另 2 处在注释），无其他新错误 API；code_shape 仅 WARN 不阻断 |
| ⑦ 写报告 / 报告测试 / 失败回退 | ✅ 本报告 + §3 证据 + MANIFEST 回滚手册 |
| 边界：不迁移 hard_state/config/startup/SnapshotStore（S2）、不改现有签名 | ✅ §3.1 逐字节 SAME + 61 API 不变 |
