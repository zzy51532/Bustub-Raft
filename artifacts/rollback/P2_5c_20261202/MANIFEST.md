# P2-5c 回滚点 MANIFEST

- **阶段**：P2-5c（`docs/整合/_drafts/49c_readability_p2.md` §6.5 命名规则 / §6.6 补 C1 静态门禁）
- **日期**：2026-12-02（Asia/Shanghai）
- **目标**：补命名门禁（只卡新增文件/新增符号）+ 补 C1 静态门禁（`src/**` 不 include
  `test/support/crash_point.h` / 不引用 crash_point 测试符号），接入 `ci.sh` 既有静态门禁阶段；
  **不改任何 C++ 源码**（src/**、test/**、CMakeLists 零改动）。
- **回滚点建立时间**：2026-12-02 10:58–10:59（`files/` 冻结副本时间戳）
- **详细报告**：[`REPORT.md`](REPORT.md)

## 1. 冻结的既有文件（改前逐字节副本）

| # | 文件 | 行数 | 改前 sha256 |
|---|---|---:|---|
| 1 | `scripts/readability/code_shape_check.py` | 1161 | `1f342508b691ef845c6f5e544a1983a14986e119f838631fa388be0e541ad9c2` |
| 2 | `scripts/readability/code_shape_check.sh` | 43 | `a86e8c88ad370006f3c6f3c0f569a5b19c849beee50d7690341072f30c1adb7a` |
| 3 | `scripts/readability/code_shape_baseline.json` | 1262 | `3c2018785952803ce5e1e379d00e023b2682c677069bffb31145491a4cd0590a` |
| 4 | `scripts/linux/ci.sh` | 558 | `ead2313fac96ba4afaaadfd4380d93ab569c15efa681c2bd8ee8c5b6044c31ed` |
| 5 | `scripts/linux/format_baseline.txt` | 193 | `b9a4b1c1d37b57159798721f6695bb209cf77b191250b310eba8407cc2a2655c` |

副本位于 `files/<原相对路径>`；`SHA256SUMS`（5 条）+ `FILELIST.tsv`（路径/字节/哈希）。

**改后实际变化**：只有 #4 `scripts/linux/ci.sh` 被修改（+14/−7 行，串接 naming + C1 门禁，
diff 见 `_meta/evidence/diffs/scripts_linux_ci.sh.diff`）；#1/#2/#3/#5 **逐字节未改**（回滚时
也会一并恢复，保证状态完全一致）。

## 2. 本批新增文件（回滚时删除）

| # | 文件 | 行数 | 改后 sha256 |
|---|---|---:|---|
| 1 | `scripts/readability/naming_check.py` | 907 | `6df3f70d2f2c6223e3fa3c42cfce8af3b3613512c4fb0727e4aff31bb573e263` |
| 2 | `scripts/readability/naming_check.sh` | 43 | `31ef1d05c3dfce1a6d0ded78a91434c77c4c7c5646abc0fbd72b036a64afbb12` |
| 3 | `scripts/readability/naming_baseline.json` | 180 | `ab1b6487d4d6c32dfc14d286cbfc8aff48c124f5d4f307c62fe8eb3a333ed662` |
| 4 | `scripts/readability/c1_static_gate.py` | 311 | `21460f7e096f6125e3cf55048f6819badb501ddc13fd158c350fdecf82a17287` |
| 5 | `scripts/readability/c1_static_gate.sh` | 42 | `f7e4ed0e8b145b8fd4b7fd03fb2a097f2c2d07a4d22bb7927f2fca39d9ab5666` |

（新增文件不需要改前副本；`_meta/rollback.sh --yes` 会删除它们并清理 `__pycache__`。）

## 3. 使用方式

```bash
# 预演（只打印动作，不写仓库）
bash artifacts/rollback/P2_5c_20261202/_meta/rollback.sh --dry-run
# 真正回滚（恢复 5 个既有文件 + 删除 5 个新增文件 + 逐文件 sha256 核验）
bash artifacts/rollback/P2_5c_20261202/_meta/rollback.sh --yes
```

- 回滚**不碰** `src/**`、`test/**`、`tools/**`、`CMakeLists.txt`、P2-4 legacy 目录/开关
  （本批未改动它们，见 `_meta/evidence/after_touch_scope.txt`）。
- `_meta/` 目录（本清单之外的脚本与证据）不属于产品改动面，可保留供审计。

## 4. 验收证据（摘要）

| 项 | 结果 | 证据 |
|---|---|---|
| `ci.sh --quick` | **PASS**（14 阶段全 ok；`code shape gate = ok (shape + naming + C1)`） | `_meta/evidence/gates/after_ci_quick_final.log` |
| 用例口径 | **58 target / 552 例**（546 passed + 6 skipped，0 failed） | `_meta/evidence/after_ut_census.tsv` + `_meta/evidence/ci_target_logs/` |
| 命名门禁 | 仓库 185 文件 0 新增违规；13 债文件 / 19 allow | `_meta/evidence/gates/after_naming.log`、`after_naming_report.log` |
| C1 门禁 | src 442 文件 0 违规 | `_meta/evidence/gates/after_c1.log` |
| 门禁自测 | naming 12/12、C1 5/5、shape 10/10 | `_meta/evidence/gates/after_*_selftest.log` |
| /tmp 违规样例红 | 类型小写 / 常量无 k / camelCase 函数变量文件名 / include crash_point / 测试符号 | `_meta/evidence/selftest/02_tmp_naming_red.log`、`03_tmp_c1_red.log` |
| 基线只减不增 | 加债被拒 rc=2，基线还原 sha 一致 | `_meta/evidence/selftest/04_baseline_tighten.log` |
| 静态门禁 | verify_dir1/phase6 `--static-only` PASS；lint_docs/check_layers/format PASS | `_meta/evidence/gates/` |
| 零 C++ 改动 | src/test/tools/CMake 0 文件晚于备份时刻 | `_meta/evidence/after_touch_scope.txt` |

## 5. 边界

不改 `src/**`、`test/**`、`tools/**`、任何 `CMakeLists.txt`、`TARGETS`/`LEGACY_TARGETS`/
`FLAKY_TARGETS`、`format_baseline.txt`、`code_shape_baseline.json`、`verify_dir1.sh`、P2-4 legacy。
