# P2-5c 完成报告：补命名规则与 C1 静态门禁（不改 C++ 源码）

> **结论：P2-5c 完成。**
> ① **C1 门禁**从"只写在注释里"补成可执行脚本 `scripts/readability/c1_static_gate.py/.sh`
> （`src/**` 不 include `test/support/crash_point.h`、不引用 crash_point 测试符号；注释里的
> 规则说明不误报）——**改前核验：仓库没有任何既有 C1 grep 规则**（见 §1.1 证据）；
> ② **命名门禁**新增 `scripts/readability/naming_check.py/.sh` + `naming_baseline.json`
> （类型 PascalCase / 常量与枚举值 kCamel / 函数 PascalCase / 变量 snake_case / 命名空间
> lower_snake / 文件名 snake_case；**只卡新增文件/新增符号**，存量 19 处债 allowlist 豁免）；
> ③ `ci.sh` 在**既有** `code shape gate` 静态门禁阶段串接 2 条命令（不新增阶段、不改 target）；
> ④ 自测：**当前仓库 PASS**；系统临时目录（`/tmp` 等价）违规样例**能红**（类型小写、常量无 k、
> camelCase 函数/变量/文件名、`src` include crash_point.h、crash_point 测试符号）；
> ⑤ `ci.sh --quick` **PASS**（14 阶段全 ok，64 秒；**58 target / 552 例** = 546 passed + 6 skipped，
> 0 failed，逐 target 与 P2-4 台账一致）；⑥ `verify_dir1 --static-only` / `verify_phase6 --static-only` /
> `lint_docs` / `check_layers` / `format_check` 全 PASS；⑦ **src/**、test/**、tools/**、CMakeLists
> 零改动**（mtime 证据），P2-4 legacy 未动。

| 项 | 值 |
|---|---|
| 阶段 | **P2-5c**（`docs/整合/_drafts/49c_readability_p2.md` §6.5 命名规则 / §6.6 补 C1 静态门禁） |
| 日期 | 2026-12-02（Asia/Shanghai；WSL2 Ubuntu / gcc + cmake 4.2.3 + ninja；Windows 本机 MSYS 用于脚本自测） |
| 回滚点 | **`artifacts/rollback/P2_5c_20261202/`**（5 个既有文件冻结副本 + `SHA256SUMS` + `FILELIST.tsv`；`_meta/rollback.sh --dry-run/--yes` 一键回滚） |
| 改动面 | 1 改（`scripts/linux/ci.sh` +14/−7 行）+ 5 新增脚本/基线；**0 行 C++ 改动** |
| 命名门禁 | 新增 `naming_check.py` 907 行 / `.sh` 43 行 / `naming_baseline.json`（13 债文件 / 19 allow） |
| C1 门禁 | 新增 `c1_static_gate.py` 311 行 / `.sh` 42 行；`src/**` 442 文件 0 违规 |
| 门禁自测 | 仓库 PASS；`naming --self-test` **12/12**、`c1 --self-test` **5/5**、`code_shape --self-test` 10/10；`/tmp` 违规样例红；`--update-baseline` 加债被拒（rc=2） |
| `ci.sh --quick` | **PASS**（2026-12-02 11:14:31→11:15:35，`CI_RC=0`；14 阶段全 ok，`code shape gate = ok (shape + naming + C1)`） |
| 用例口径 | **58 target / 552 例**（546 passed + 6 skipped，0 failed）；TARGETS 逐字未改（58） |
| 静态门禁 | `verify_dir1 --static-only` PASS（PASS=6 FAIL=0）、`verify_phase6 --static-only` PASS、`lint_docs` ok（93 文件）、`check_layers` ok、`format_check` ok（118 clean / 69 豁免） |
| 边界 | 不改 `src/**`、`test/**`、`tools/**`、任何 `CMakeLists.txt`、`TARGETS/LEGACY_TARGETS/FLAKY_TARGETS`、`format_baseline.txt`、`code_shape_baseline.json`、`verify_dir1.sh`、P2-4 legacy |

---

## 1. 任务口径与"先核验再补"

### 1.1 现有实现是否已有 C1 / 命名 grep 规则 —— **没有**（先核验，后补）

改前证据：[`_meta/evidence/00_before_c1_naming_recon.txt`](_meta/evidence/00_before_c1_naming_recon.txt)

| 侦察项 | 改前结论 |
|---|---|
| `scripts/**` 内的 `crash_point.h` 出现位置 | 只有 2 处**基线数据**：`code_shape_baseline.json` / `format_baseline.txt` 里的文件路径行；**没有任何检查规则** |
| `scripts/**` 内 `C1` 字样 | `verify_phase5.py` / `verify_phase6.sh` 的 "C1" 是 **disk-format 25 文件不变量**，与"生产不 include 测试头"无关；`ci.sh` 的 `C12` 是 format 阶段编号 |
| `verify_dir1.sh` 的 crash 检查 | `static_gate_crash_points` 只查**测试侧**登记表（28 点/唯一/五类/7 target），不查 `src/**` 是否 include 测试头 |
| 注释里的声称 | `src/include/replication/raft_node.h`、`raft_node_internal.h`、`raft_test_hooks.h` 注释写"C1 静态门禁检查"，但**脚本不存在**（49c §6.1 表格同结论） |
| 命名门禁 | 无任何 naming 脚本；`.clang-tidy` 有 `readability-identifier-naming` 规则但**不在 CI**（49c §6.1） |
| `src/**` 现状 | include crash_point.h **0 处**；crash_point 测试符号在代码里 **0 处**（仅 `wal_writer.h:93` 注释里举例 `crash_point::Hit(...)`） |

### 1.2 实现选型

- **C1**：新增 `c1_static_gate.py`（逻辑）+ `c1_static_gate.sh`（薄包装，自动找 python3/python/py -3），
  与 `code_shape_check.py/.sh`、`format_check.sh` 的脚本风格一致；只读仓库、秒级。
- **命名**：任务书允许"在 `code_shape_check.py` 增加 `--naming` **或**新 `naming_check.py`"。
  选 **新脚本 `naming_check.py`**（+ `.sh` 包装），理由：命名规则/基线/自测独立成型，且
  `import code_shape_check` 复用其 scope（8 组 pattern、legacy 排除）、去注释/字符串、读取与
  sha256 实现，**单一事实源**，两套门禁的 scope 不会漂移。
- **CI**：不新增阶段、不改 target，在既有 `code shape gate` 阶段串接（见 §4）。

---

## 2. 改动面（1 改 + 5 新增；0 行 C++）

逐文件字节/行数/sha256：[`_meta/evidence/after_inventory.tsv`](_meta/evidence/after_inventory.tsv)

| # | 文件 | 角色 | 行数 | sha256（前 12） | 说明 |
|---|---|---|---:|---|---|
| 1 | `scripts/linux/ci.sh` | 改 | 565 | `b3bcdecfd451…` | 既有 `code shape gate` 阶段串接 naming + C1；+14/−7 行（diff：`_meta/evidence/diffs/scripts_linux_ci.sh.diff`） |
| 2 | `scripts/readability/naming_check.py` | 新 | 907 | `6df3f70d2f2c…` | 命名 ratchet 门禁（规则 + 基线 + report/update/self-test） |
| 3 | `scripts/readability/naming_check.sh` | 新 | 43 | `31ef1d05c3df…` | 薄包装（参数透传，退出码透传） |
| 4 | `scripts/readability/naming_baseline.json` | 新 | 180 | `ab1b6487d4d6…` | 命名基线（13 债文件 / 19 allow 符号，schema=1） |
| 5 | `scripts/readability/c1_static_gate.py` | 新 | 311 | `21460f7e096f…` | C1 门禁（include + 测试符号 + 注释/字符串豁免 + self-test） |
| 6 | `scripts/readability/c1_static_gate.sh` | 新 | 42 | `f7e4ed0e8b14…` | 薄包装 |

**冻结但未改动（备份面 5 文件，改后逐字节核对）：**

| 文件 | 改后状态 | sha256 |
|---|---|---|
| `scripts/readability/code_shape_check.py` | 未改 | `1f342508b691…`（与备份逐字节相同） |
| `scripts/readability/code_shape_check.sh` | 未改 | `a86e8c88ad37…` |
| `scripts/readability/code_shape_baseline.json` | 未改（shape 基线 90 债文件原样） | `3c2018785952…` |
| `scripts/linux/format_baseline.txt` | 未改（187 条原样） | `b9a4b1c1d37b…` |
| `scripts/linux/ci.sh` | **改**（diff 见上） | `b3bcdecfd451…` |

> 说明：`code_shape_check.py` 未加 `--naming`（选型走新脚本），因此 shape 脚本与 shape 基线
> 完全不动；`naming_baseline.json` 是独立文件，不参与 `--update-baseline`（shape）的写入。

---

## 3. 规则与基线

### 3.1 C1 静态门禁规则（`src/**`，442 个 C/C++ 文件）

| 检查 | 规则 | 判定 |
|---|---|---|
| C1-1 include | `src/**` 任何 `#include` 路径的 basename 为 `crash_point.h`（`"test/support/crash_point.h"`、`<test/support/crash_point.h>`、任意前缀均命中） | 硬失败 `c1_include` |
| C1-2 测试符号 | `src/**` 代码引用 `crash_point::*`、`CrashPointId`、`CrashAction`、`CrashPointName`、`CrashActionName`、`CrashPointCategory`、`ParseCrashPoint`、`ParseCrashAction`、`AllCrashPoints`、`kCrashPointEnv`、`kCrashActionEnv`、`kCrashTagEnv`、`kCrashExitCode`、`kCrashConfigErrorExitCode`、`kCrashPointCount`、`bustub::replica::test` 命名空间 | 硬失败 `c1_symbol` |
| 豁免 | **注释**（`//`、`/* */`）里的说明文字不算违规（头文件/文档大量写"生产不 include crash_point.h"）；**字符串字面量**里的文本不算符号引用（include 路径本身在字符串里，单独保留用于 C1-1） | — |
| 扫描面 | 只扫 `src/**`（含 `src/legacy/**` 生产代码）；`test/**` 合法使用，不扫 | — |
| 退出码 | `0` 通过 / `1` 有违规 / `2` 参数或扫描错误；`--root DIR` 可扫 DIR/src（夹具/自测）；`--self-test` 临时目录夹具 5 例 | — |

**当前仓库结果**：`[c1] ok：src 下 442 个文件，0 处 C1 违规`
（[`_meta/evidence/gates/after_c1.log`](_meta/evidence/gates/after_c1.log)）。

### 3.2 命名门禁规则（8 组 scope pattern，与 `code_shape_check.py` 完全一致；`legacy/` 排除）

| 对象 | 规则 | 检测方式 | 例子（新代码） | 现有债处理 |
|---|---|---|---|---|
| 类型（class/struct/union/enum/enum class/using 别名） | PascalCase | 声明上下文 + 正则 | `ReplicaProbeResult` | 无（现 0 违规） |
| 常量（`constexpr`/`constinit`/`static const`） | kCamel | 声明正则（排除函数） | `kMagic`、`kWireHeaderSize` | **10 处**进 allowlist |
| 枚举值 | kCamel | 枚举体逐项解析 | `ErrorCode::kIo` | **6 处** UPPER 值进 allowlist（`Role::FOLLOWER` 等，49c §8 本期不改） |
| 函数/方法 | PascalCase | 本仓统一 `auto Name(...) -> Ret` / `void Name(...)` 风格；构造/析构/operator 不查 | `ProbeReadiness` | **3 处**（`Status::ok/code/message`）进 allowlist |
| 变量（成员/局部/括号前声明） | snake_case | camelCase 形态检测；`kCamel` 不算变量违规 | `wal_entry`、`ready_count_` | 现 0 违规 |
| 参数 | snake_case | 函数参数列表逐项取末位标识符；camelCase 报 `parameter` | `max_count` | 现 0 违规 |
| 命名空间 | lower_snake | 逐段检查（`a::b::c`） | `bustub::replication` | 现 0 违规 |
| 文件名 | snake_case | `^[a-z][a-z0-9_]*\.(cpp|cc|cxx|h|hpp)$` | `replica_probe.cpp` | 现 0 违规 |

**已知边界（有意为之，报告里写清避免误读）**：
- 成员 `_` 后缀（49c §6.5 "已统一"）不在本门禁重复检查；宏名（`UPPER_CASE`）、`typedef`
  （本 scope 无）、clang-tidy 全量规则均不入本门禁（49c §8 明确不做）。
- 函数检测覆盖本仓统一风格（`auto`/`void` 返回）；新代码若用其他返回类型写函数，本门禁不保证
  抓到函数名违规（仍由 code shape/编译/评审兜底）——这是刻意保守，避免把"括号初始化变量"误判成函数。
- 变量检测只抓 camelCase 形态（最有代表性的 snake_case 违规），不做全量 C++ 声明解析，避免误报。

**当前存量命名债（只登记、不改 C++）**：19 处 / 13 文件
（[`_meta/evidence/gates/after_naming_report.log`](_meta/evidence/gates/after_naming_report.log)、
`_meta/evidence/gates/after_naming.log` 检查 185 文件 0 新增违规）。

### 3.3 `naming_baseline.json`（新增基线，schema=1）

- **13 个债文件 / 19 个 allow 符号**：`constant` 10、`enum_value` 6、`function_name` 3。
- 明细：

| 文件 | allow（kind:name） |
|---|---|
| `src/include/replication/metrics.h` | enum_value: COUNTER / GAUGE / HISTOGRAM |
| `src/include/replication/raft_types.h` | enum_value: FOLLOWER / CANDIDATE / LEADER |
| `src/include/replication/status.h` | function_name: ok / code / message |
| `src/replication/local_object_store.cpp` | constant: system_minus_file_epoch |
| `test/recovery/recovery_determinism_test.cpp` | constant: root |
| `test/recovery/snapshot_state_test.cpp` | constant: root |
| `test/replica/archive_coordinator_test.cpp` | constant: root |
| `test/replica/archive_metrics_test.cpp` | constant: root |
| `test/replica/object_store_test.cpp` | constant: root |
| `test/replica/replica_archive_service_test.cpp` | constant: root |
| `test/replica/snapshot_archiver_test.cpp` | constant: root |
| `test/replica/wal_archive_test.cpp` | constant: root |
| `test/support/crash_point.cpp` | constant: points |

- **ratchet 语义**（与 format / code_shape 同构）：
  1. 文件 sha256 与基线一致 → 整文件豁免（不重复分析）；
  2. 文件已改（sha 变）→ 分析后**旧符号按 allowlist 继续豁免，新增违规符号照常失败**；
  3. 基线外的新文件 → 严格检查（从零开始不得带命名债）；
  4. `--update-baseline` **只减不增**：任一文件 allow 条目增加（含"新文件带债"）即拒绝写入并
     退出 2；基线不存在时才允许初始化。

### 3.4 基线/门禁数据未被放宽

| 项 | 改前 | 改后 |
|---|---|---|
| `format_baseline.txt` | 187 条（clean 118 / debt 69） | **逐字节未改**（sha `b9a4b1c1d37b…`） |
| `code_shape_baseline.json` | 90 债文件；函数 48 / 长文件 11 / error_api 447 / TODO 0 | **逐字节未改**（sha `3c2018785952…`） |
| `TARGETS` | 58 | **58**（逐字未改） |
| `LEGACY_TARGETS` / `FLAKY_TARGETS` / 任何 CMake | — | **未改** |

---

## 4. `ci.sh` 接线（只动既有静态门禁阶段，2 条命令）

diff（[`_meta/evidence/diffs/scripts_linux_ci.sh.diff`](_meta/evidence/diffs/scripts_linux_ci.sh.diff)）：

```diff
-# ---------------------------------------------------------------- 2.72 代码形状门禁（P2-5a；quick/full 都跑）
+# ---------------------------------------------------------------- 2.72 代码形状 + 命名 + C1 门禁（P2-5a/P2-5c；quick/full 都跑）
 ...
 step "code shape gate"
-if bash "$ROOT/scripts/readability/code_shape_check.sh" --check >/tmp/ci_code_shape.log 2>&1; then
-  record "code shape gate" "ok"
+if bash "$ROOT/scripts/readability/code_shape_check.sh" --check >/tmp/ci_code_shape.log 2>&1 &&
+  bash "$ROOT/scripts/readability/naming_check.sh" --check >>/tmp/ci_code_shape.log 2>&1 &&
+  bash "$ROOT/scripts/readability/c1_static_gate.sh" >>/tmp/ci_code_shape.log 2>&1; then
+  record "code shape gate" "ok (shape + naming + C1)"
```

- **不新增阶段**（仍是 14 个 CI 摘要阶段）、**不改 TARGETS/LEGACY/FLAKY/CMake**；
  quick/full 都会执行该阶段（与 P2-5a 一致）。
- 任一子门禁失败 → 该阶段 FAILED → CI 红；失败明细在 `/tmp/ci_code_shape.log` 尾部打印。

---

## 5. 自测与证据（规则 / 基线 / 测试）

自测脚本：[`_meta/selftest_p2_5c.sh`](_meta/selftest_p2_5c.sh)（一键复跑，证据在
[`_meta/evidence/selftest/`](_meta/evidence/selftest/)）

### 5.1 当前仓库 PASS（全部 rc=0）

| 命令 | 结果 |
|---|---|
| `bash scripts/readability/code_shape_check.sh --check` | ok：185 文件，0 新增/变差（90 债务豁免） |
| `bash scripts/readability/naming_check.sh --check` | ok：185 文件，0 新增命名违规（13 债务文件豁免） |
| `bash scripts/readability/c1_static_gate.sh` | ok：src 442 文件，0 处 C1 违规 |
| `code_shape_check.py --self-test` | 10/10 PASS |
| `naming_check.py --self-test` | **12/12 PASS** |
| `c1_static_gate.py --self-test` | **5/5 PASS** |

### 5.2 `/tmp`（系统临时目录，`$TMPDIR`）违规样例 **能红**

证据：[`_meta/evidence/selftest/02_tmp_naming_red.log`](_meta/evidence/selftest/02_tmp_naming_red.log)、
[`_meta/evidence/selftest/03_tmp_c1_red.log`](_meta/evidence/selftest/03_tmp_c1_red.log)

| 样例 | 期望 | 实测 |
|---|---|---|
| 类型小写 `struct replica_probe_result` | 红 `type_name` | ✅ rc=1，命中 `type_name` |
| 常量无 k `constexpr int MAX_RETRIES`、`static const auto max_attempts` | 红 `constant` | ✅ 命中 `constant` ×2 |
| camelCase 函数 `auto doWork(...)` | 红 `function_name` | ✅ 命中 |
| camelCase 变量/参数 `sentinelValue` / `maxCount` | 红 `variable` / `parameter` | ✅ 均命中 |
| 文件名 `BadFileName.cpp` | 红 `file_name` | ✅ 命中 |
| 合规对照样例（`ReplicaProbeResult` / `kMaxRetries` / `DoWork` / `max_count`） | 绿 | ✅ rc=0 |
| `src/**` include `test/support/crash_point.h` | 红 `c1_include` | ✅ rc=1，命中 |
| `src/**` 引用 `crash_point::Hit(CrashPointId::kP1)` | 红 `c1_symbol` | ✅ 命中 |
| C1 注释/字符串里出现同样文字 | 不误报 | ✅ 仓库 442 文件 0 违规 + self-test 5/5 |

### 5.3 ratchet 行为（夹具，不写仓库）

[`_meta/evidence/gates/naming_ratchet_fixture.log`](_meta/evidence/gates/naming_ratchet_fixture.log)：
基线内 `raft_types.h` 未改 → 豁免 PASS；只加注释（sha 变）→ 旧符号 `FOLLOWER/CANDIDATE/LEADER`
继续豁免 PASS；同一文件新增违规枚举值 `UNKNOWN` → **只报 UNKNOWN 1 处**，rc=1。

### 5.4 `--update-baseline` 只减不增

[`_meta/evidence/selftest/04_baseline_tighten.log`](_meta/evidence/selftest/04_baseline_tighten.log)：
临时从基线删 1 条 allow（模拟"少登记债务"）后运行 `--update-baseline` → **rc=2 拒绝写入**，
并打印增加明细；测试后基线还原、sha 与改前一致（`ab1b6487d4d6…`）。

### 5.5 语法/编译自检

[`_meta/evidence/gates/after_syntax.log`](_meta/evidence/gates/after_syntax.log)：
`bash -n ci.sh`、两个 `.sh` 包装、`python3 -m py_compile`（3 个 py）全 rc=0（WSL 内执行）。

---

## 6. 门禁验收（`ci.sh --quick` + 静态门禁）

### 6.1 `ci.sh --quick`：**PASS**

证据：[`_meta/evidence/gates/after_ci_quick_final.log`](_meta/evidence/gates/after_ci_quick_final.log)（WSL，2026-12-02 11:14:31→11:15:35）

```
code shape gate        ok (shape + naming + C1)
RESULT: PASS
CI_RC=0
```

14 阶段全 ok：`build (pitr cli)` / `build` / `legacy decoupling (OFF + no legacy target/symbol)` /
`unit tests` / `layer check` / `docs check` / `format check (19.1.5)` /
**`code shape gate (shape + naming + C1)`** / `p6 static gate` / `dir1 static gate` /
`crash matrix gate (28 pts: 25 real + 3 eq)` / `online backup` / `p6 pitr e2e` / `stress x10`。

> 过程记录（如实披露）：第一次 `ci.sh --quick` 因 **我们用 Python 回写脚本时引入了 CRLF**
> 而在 WSL 里报 `set: pipefail: invalid option name`（脚本未真正执行，11:08:41 即失败）。
> 已把 P2-5c 所有改动/新增文本统一为 **LF** 后重跑，得到上表 PASS 结果；
> 两次日志都在 `_meta/evidence/`（`after_ci_quick.log` = 修后首跑 PASS，`after_ci_quick_final.log` = 终验）。

### 6.2 用例口径：**58 target / 552 例**（与任务书/P2-4 台账一致）

不改 target，逐 target 复跑取证（[`_meta/evidence/run_ut_census.sh`](_meta/evidence/run_ut_census.sh)）：
[`_meta/evidence/after_ut_census.tsv`](_meta/evidence/after_ut_census.tsv)、58 份单测日志
[`_meta/evidence/ci_target_logs/`](_meta/evidence/ci_target_logs/)

| 指标 | 值 |
|---|---|
| TARGETS（`ci.sh`） | **58**（逐字未改） |
| 复跑 target 数 / 失败数 | 58 / **0**（`fail=0`） |
| gtest 用例总数 | **552**（与 P2-4 `p2_4_default_target_cases.tsv` 台账 549+`tcp_robustness_test` 3 完全一致） |
| 结果 | **546 passed + 6 skipped = 552**，0 failed |

### 6.3 静态门禁（WSL，最终状态）

| 命令 | 结果 | 证据 |
|---|---|---|
| `bash scripts/linux/verify_dir1.sh --static-only` | **PASS**（PASS=6 FAIL=0） | [`gates/after_verify_dir1_static.log`](_meta/evidence/gates/after_verify_dir1_static.log) |
| `bash scripts/linux/verify_phase6.sh --static-only` | **PASS**（static only；4 checks） | [`gates/after_verify_phase6_static.log`](_meta/evidence/gates/after_verify_phase6_static.log) |
| `python3 scripts/lint_docs.py` | ok（93 文件：链接/围栏/符号引用通过） | [`gates/after_lint_docs.log`](_meta/evidence/gates/after_lint_docs.log) |
| `bash scripts/linux/check_layers.sh` | ok（core 不依赖 legacy harness；下层不依赖 bustub_replica） | [`gates/after_check_layers.log`](_meta/evidence/gates/after_check_layers.log) |
| `bash scripts/linux/format_check.sh` | ok（118 clean / 69 欠账豁免，clang-format 19.1.5） | [`gates/after_format_check.log`](_meta/evidence/gates/after_format_check.log) |

> `verify_dir1` / `verify_phase6` 按前几批口径跑 `--static-only`（完整档的动态 e2e 已在
> `ci.sh --quick` 的 `dir1 static gate` / `p6 static gate` / `p6 pitr e2e` 阶段覆盖）。

---

## 7. 边界：零 C++ 改动 / P2-4 legacy 未动（证据）

[`_meta/evidence/after_touch_scope.txt`](_meta/evidence/after_touch_scope.txt)（以备份建立时刻
10:59:44 为参考 mtime）：

| 检查 | 结果 |
|---|---|
| `src/**` + `test/**` + `tools/**` 中晚于备份时刻修改的文件 | **0** |
| 任意 `CMakeLists.txt` 晚于备份时刻修改 | **0** |
| `src/legacy/`（P2-4 legacy harness，1 文件）| newer=0 |
| `src/include/legacy/`（1 文件）| newer=0 |
| 晚于备份时刻有改动的脚本/工件 | 仅 `scripts/linux/ci.sh` + `scripts/readability/` 新增 5 文件 + `artifacts/rollback/P2_5c_20261202/**` |

**本批明确未做**（延续 49c 边界）：不改 `src/**`、`test/**`、任何 CMake、`TARGETS`、
`format_baseline.txt`、`code_shape_baseline.json`、`verify_dir1.sh`（避免门禁套门禁）、
P2-4 legacy 目录/开关；不把 clang-tidy 全量入 CI（49c §8）；不改 `Role::FOLLOWER` 等 118 站点。

---

## 8. 回滚

- 回滚点：`artifacts/rollback/P2_5c_20261202/`
  - `files/`：5 个既有文件的改前逐字节副本；`SHA256SUMS`（5 条）+ `FILELIST.tsv`；
  - `_meta/rollback.sh`：`--dry-run` 预演 / `--yes` 执行；回滚 = 恢复 5 个文件 + 删除本批 5 个
    新增文件 + 清 `__pycache__`，随后逐文件 sha256 核验；**不碰 src/**。
- 回滚预演已通过（[`_meta/evidence/00_before_files.txt`](_meta/evidence/00_before_files.txt) 与
  `_meta/rollback.sh --dry-run` 输出，5 条 SHA 校验 OK）。
- 本报告 §7 已证明本批没有 C++ 改动，所以回滚面仅脚本/基线，风险低。

---

## 9. 证据索引（`artifacts/rollback/P2_5c_20261202/_meta/`）

| 路径 | 内容 |
|---|---|
| `setup_backup.sh` | 冻结 5 文件 + 改前门禁/基线/侦察证据 |
| `selftest_p2_5c.sh` | 一键自测（仓库 PASS / /tmp 违规红 / 基线只减不增） |
| `rollback.sh` | 回滚（`--dry-run` / `--yes`） |
| `evidence/00_before_*` | 改前状态：shape check/report/self-test、lint_docs、基线计数、C1/命名侦察、ci 阶段、文件指纹 |
| `evidence/selftest/` | 自测 5 份日志 + 汇总 |
| `evidence/gates/` | 最终状态：shape/naming/C1/self-test、verify_dir1、verify_phase6、lint_docs、check_layers、format、命名 ratchet 夹具、**ci.sh --quick 终验日志** |
| `evidence/after_ut_census.tsv` + `ci_target_logs/` | 58 target 逐 target 复跑日志与计数（552 例） |
| `evidence/after_inventory.tsv` | 改动面字节/行数/sha256 |
| `evidence/after_touch_scope.txt` | src/test/tools/CMake 零改动证据 |
| `evidence/diffs/scripts_linux_ci.sh.diff` | `ci.sh` 唯一 diff |
| `evidence/00_before_files.txt` | 改前文件指纹（回滚基线） |

---

## 10. 结论

**P2-5c 完成**：C1 静态门禁从"注释声称"变为 **CI 每轮执行的真门禁**（当前 `src/**` 0 违规，
测试样例可红），命名门禁以 **只卡新增文件/新增符号 + 19 处存量 allowlist** 的 ratchet 方式落地，
`ci.sh --quick` 在 **58 target / 552 例不变**的前提下 **PASS**；门禁脚本自身有自测与只减不增的
基线维护规则，回滚点完整可一键回退。
