# P2-3 S0/S1 证据索引（`artifacts/ci/p2_3_s0_20261202/`）

> 任务：49c §4 **P2-3 S0/S1**（统一错误类型 `replication::Status` + 单测 + 接线/规则），
> 不迁移旧接口。最终源码由 lead 在共享工作区落盘；本目录为 **impl-p2-3-s0 独立核验** 的证据归档。
> 环境：WSL2 Ubuntu（`6.18.40.1-microsoft-standard-WSL2`）、cmake 4.2.3、ninja 1.13.2、
> g++ 15.2.0、clang-format **19.1.5**、RelWithDebInfo / `build-linux`。
> 结论：**全绿**（见 §1）；`ci.sh --quick` 最终态 **RESULT: PASS / CI_RC=0**。

## 1. 逐项结果（`verify_rc.txt`）

| 项 | 命令 | 结果 |
|---|---|---|
| 构建（final tree 热构建） | `cmake --build build-linux -j16 --target replicationd status_test replication_protocol_test` | `ninja: no work to do.` rc=0 |
| `status_test` | `./build-linux/test/status_test --gtest_brief=1` | **14/14 PASS**（`status_test.log`） |
| `replication_protocol_test` | `./build-linux/test/replication_protocol_test --gtest_brief=1` | **10/10 PASS** |
| `replicationd` 冒烟 | `./build-linux/bin/replicationd --version` | `replicationd 0.4.0 (protocol v4)` |
| `verify_dir1.sh --static-only` | 同左 | **PASS=6 FAIL=0** |
| `verify_phase6.sh --static-only` | 同左 | **PASS（4 checks）** |
| format（新/改 3 文件） | `format_check.sh --files src/include/replication/status.h src/replication/status.cpp test/replica/status_test.cpp` | **3/3 clean** |
| format（全 scope ratchet） | `format_check.sh` | **PASS**（114 文件：clean=96 / changed=1 / new=17；豁免 73 debt） |
| code shape gate | `code_shape_check.sh --check` | **PASS（0 新增/变差）**；2 WARN（ToLegacy 适配器 `std::string *error`，不阻断） |
| `ci.sh --quick`（最终态） | `bash scripts/linux/ci.sh --quick`（09:59:07→10:00:08，单一写者） | **RESULT: PASS / CI_RC=0**；13 阶段全 ok；66/66 target **582 passed + 6 skipped, 0 failed** |

## 2. 文件清单

| 文件 | 产出者 | 说明 |
|---|---|---|
| `verify_rc.txt` | impl-p2-3-s0 | 本次独立核验逐项 rc |
| `verify_static.sh` | impl-p2-3-s0 | 复现脚本（默认含 build；`SKIP_BUILD=1` 仅用已有构建证据） |
| `build.log` | impl-p2-3-s0（10:04 no-op 复核） | `ninja: no work to do.`（final tree 已构建） |
| `status_test.log` | impl-p2-3-s0（10:04 直测） | 14/14 PASS |
| `replication_protocol_test.log` | impl-p2-3-s0（10:04 直测） | 10/10 PASS |
| `replicationd_version.log` | impl-p2-3-s0 | `0.4.0 (protocol v4)` |
| `verify_dir1_static.log` / `verify_phase6_static.log` | impl-p2-3-s0（10:04） | 静态门禁 PASS |
| `format_files.log` / `format_full.log` / `format_full_redlist.txt` | impl-p2-3-s0（10:04） | 新文件 clean；全 scope 绿；redlist 为空 |
| `code_shape.log` | impl-p2-3-s0（10:04） | PASS + 2 WARN |
| `status_test_case_count.txt` | impl-p2-3-s0 | 14 |
| `ci_quick.log` / `ci_quick_summary.txt` / `ci_quick_meta.txt` | **impl-p2-5b 终验 quick**（09:59-10:00，单一写者，`ci.sh` sha `7a69d363…` 与当前一致） | `RESULT: PASS / CI_RC=0`；13 阶段全 ok |
| `ci_quick_unit_tests_summary.txt` / `status_test.ci_quick_per_target.log` | impl-p2-5b 终验 quick | 66/66 target、0 FAILED、582 passed + 6 skipped；`status_test` 14/14 |
| `replicationd_build_three_targets.log` / `cli_smoke_final.log` | impl-p2-5b 终验 | `replicationd`/`raftctl`/`bustub-replica` build rc=0 + CLI 冒烟 |
| `_races/` | 多方 | 多 agent 并发 `ar` 写坏 `lib/libbustub.a` 的失败日志（`malformed archive` / `file truncated`；非源码问题，已由 P2-5b 重建修复） |

## 3. 复现命令

```bash
# WSL2，仓库根；只读验证（不修改源码）
bash artifacts/ci/p2_3_s0_20261202/verify_static.sh          # 含 build；构建目录空闲时用
SKIP_BUILD=1 bash artifacts/ci/p2_3_s0_20261202/verify_static.sh  # 复用已有构建

# 单独关键项
./build-linux/test/status_test --gtest_brief=1               # 14/14
./build-linux/test/replication_protocol_test --gtest_brief=1 # 10/10
bash scripts/linux/verify_dir1.sh --static-only
bash scripts/linux/verify_phase6.sh --static-only
bash scripts/linux/format_check.sh
bash scripts/readability/code_shape_check.sh --check
```

## 4. 边界核对（P2-3 不做 S2）

- S2 试点簇 10 文件（`hard_state.*`、`config.*`、`startup.*`、`snapshot_store.*`、`snapshot_file.*`）
  与 P2-3 开工前 **sha256 逐一相等（SAME ×10）**；旧 `std::string *error` 声明数仍为
  `hard_state.h` 2 / `config.h` 1 / `startup.h` 1 / `snapshot_store.h` 9 / `snapshot_file.h` 2。
- `verify_dir1` 的 61 兼容 API / disk 25 / wire 常量全 PASS；无 wire/disk/API 格式变化。
