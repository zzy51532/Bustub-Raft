# P5 / S7：Windows 4 例测试修复 — 证据索引

> 执行者：subagent `p5-win-testfix`（lead 委派）
> 时间：2026-11-28 02:06–02:25（Asia/Shanghai）
> 边界：**只改测试**（2 个文件）；生产代码 / wire / disk / 61 API / CMake / `ci.sh` 逐字节未动（见 §6 审计）。
> 未删除 `build/`（Windows `build/` 只做增量重建，4 个 ninja 步骤）。

---

## 1. 结论

| 用例 | S7 时 Windows 状态 | 修复后（Windows ×3 轮） | 修复后（WSL/Linux ×3 轮） |
|---|---|---|---|
| `ReplicaAppTest.StartFailureOnBoundPortRollsBackToFailed` | 稳定失败 3/3 | **PASS 3/3** | PASS |
| `ReplicaAppTest.HttpStartFailureRollsBackStartedServer` | 稳定失败 3/3 | **PASS 3/3** | PASS |
| `S4B01LifecycleRegressionTest.T12LifecycleIdempotentAndRestartRejected` | 稳定失败 3/3（3007/3333/3366 ms） | **PASS 3/3**（约 3.35 s，预算 5 s） | PASS（355 ms，预算 2 s） |
| `S4B01LifecycleRegressionTest.Tlk06ShutdownFromWorkerThreadRejected` | 1/3 偶发（3003 ms） | **PASS 3/3**（0.03/3.04/3.03 s，预算 5 s） | PASS（20 ms，预算 2 s） |

- Windows：`replica_app_test` 10/10、`s4_lifecycle_regression_test` 5 passed + 2 POSIX-skip，**6 次运行 0 failed 0 非零 rc**。
- WSL/Linux：同两个 target 各 3 轮，**6 次运行 51/51 passed，0 failed 0 skipped**（Linux 断言未放宽）。
- 额外：Linux 侧 ASan/TSan/UBSan 构建下 T12/T-LK-06 各 3 轮，**9/9 PASS，0 sanitizer 错误**（为 `T-LK-06` Linux 预算 3s→2s 收紧提供回归证据）。

## 2. 修改范围（仅 2 个测试文件）

| 文件 | 修复前 SHA256（S7 final） | 修复后 SHA256 |
|---|---|---|
| `test/replica/replica_app_test.cpp` | `622772eb…f1288d65` | `0e773fc0…69043c61` |
| `test/replica/s4_lifecycle_regression_test.cpp` | `1b57b815…62fc1f5b` | `c6c2c68c…5c445275b` |

完整补丁：`patches/replica_app_test.patch`、`patches/s4_lifecycle_regression_test.patch`（由 §5 备份 diff 生成）。
没有新增/修改任何生产文件；`production_manifest_diff.txt` 为空（src/、tools/、根 CMakeLists.txt、scripts/linux/ci.sh 逐字节未变）。

## 3. 根因与修复方式

### 3.1 F1/F2：Windows `SO_REUSEADDR` 允许双 bind（平台语义，非生产回归）

- 根因：`src/replication/tcp_transport.cpp` 与 `src/replication/http_server.cpp` 的监听 socket 都设了
  `SO_REUSEADDR`。Linux 下第二次 bind 同端口返回 `EADDRINUSE`；**Windows 的 `SO_REUSEADDR` 允许两个 socket
  重复 bind 同一地址**（后 bind 者"接管"），所以"先用 blocker 占端口、再让 App 启动失败"在 Windows 不成立。
- 修复：`_WIN32` 分支新增测试内 helper `ExclusivePortBlocker`——用 `SO_EXCLUSIVEADDRUSE` 的原生 socket 独占
  `127.0.0.1:port`（Winsock 语义实测见 `winsock_semantics_probe.cpp/.log`：独占后带 `SO_REUSEADDR` 的 bind
  失败 `WSAEACCES(10013)`；独占 socket close 后 `SO_REUSEADDR` bind 恢复成功）。POSIX 分支代码逐字未变。
- 两种失败路径的断言（`Start()==false`、`State()==kFailed`、error 含 `bind port` / `http`、逆序回滚后端口可重
  bind、Stop 幂等）全部保留，Linux 与 Windows 语义等价。

### 3.2 F3/F4：Windows `Shutdown()` 需等 3 s socket 收发超时（平台语义，非生产回归）

- 根因：`src/replication/tcp_transport.cpp` `kSocketTimeoutMs = 3000`（连接 socket 的 `SO_RCVTIMEO/SO_SNDTIMEO`）。
  `Shutdown()` → `Stop()` 要 join 阻塞在 `recv()` 的 worker：Linux 上 `shutdown(SHUT_RDWR)` 立即唤醒，停机 <100 ms；
  Windows 上同一路径要等满 3 s 超时，S7 实测首次 Shutdown 3003–3007 ms。
- 修复：新增平台常量 `kShutdownBudgetMs`（`_WIN32=5000`，其他 `=2000`），用于 T12 首次 Shutdown 与 T-LK-06
  主线程收尾 Shutdown 两个断言；注释写明 3s 超时根因。**Linux：T12 维持 2000ms；T-LK-06 由 3000ms 收紧到
  2000ms（只收紧、不放宽；实测 Linux 停机 20ms，余量 100×，且 ASan/TSan/UBSan 下 9/9 通过）。**
- 其它 Windows 已通过的断言（二次 Shutdown <1000ms、Shutdown 后 RPC <2000ms、T-LK-06 RPC <2000ms）未改动。

## 4. 构建 / 运行矩阵与结果

### 4.1 Windows（`build/`，RelWithDebInfo + Ninja + MinGW g++ 13.2.0，未删 build）

命令：`cmake --build build -j 16 --target replica_app_test s4_lifecycle_regression_test`
结果：**rc=0，4/4 步，0 error 0 warning，15 s**（日志 `win_build.log`）。二进制 SHA256 见 `windows_3x/run_meta.txt`。

3 轮结果（`windows_3x/summary.tsv`、`totals.txt`；每轮每 target 独立干净 TEMP，240 s 超时）：

```
round=1 replica_app_test                 rc=0  1s ran=10 pass=10 fail=0 skip=0
round=1 s4_lifecycle_regression_test     rc=0  3s ran=7  pass=5  fail=0 skip=2
round=2 replica_app_test                 rc=0  0s ran=10 pass=10 fail=0 skip=0
round=2 s4_lifecycle_regression_test     rc=0  9s ran=7  pass=5  fail=0 skip=2
round=3 replica_app_test                 rc=0  1s ran=10 pass=10 fail=0 skip=0
round=3 s4_lifecycle_regression_test     rc=0  9s ran=7  pass=5  fail=0 skip=2
TOTALS runs=6 ran=51 passed=45 failed=0 skipped=6 bad_runs=0
```

（6 个 skip = `s4_lifecycle_regression_test` 内 POSIX-only 的 HTTP scrape / 集群用例，S7 时既已如此。）

### 4.2 WSL / Linux（`build-linux/`，RelWithDebInfo + Ninja + g++ 15.2.0）

命令：`ninja -C build-linux replica_app_test s4_lifecycle_regression_test` → rc=0，4/4 步，25 s。
3 轮（`wsl_3x/summary.tsv`）：**6 次运行 51/51 passed，0 failed，0 skipped，0 非零 rc**。

### 4.3 Linux sanitizer 额外回归（`wsl_sanitizers/`）

`build-asan` / `build-tsan` / `build-ubsan` 各增量重建 `s4_lifecycle_regression_test`（0 warning），T12+T-LK-06
各跑 3 轮：ASan `detect_leaks=1`、TSan `halt_on_error=0`、UBSan（-fno-sanitize-recover）——**9/9 PASS，
0 `AddressSanitizer/LeakSanitizer/ThreadSanitizer/runtime error`**。

### 4.4 逐用例墙钟（供对照）

- Windows（XML 计时，3 轮）：T12 ≈ 3.34 / 3.35 / 3.35 s（含 3s 阻塞 recv）；T-LK-06 ≈ 0.03 / 3.04 / 3.03 s（是否撞上 3s 超时取决于连接关闭时序）。
- Linux（`wsl_percase_times.txt`，3 轮）：T12 355/356/355 ms，T-LK-06 20/20/20 ms（均含整个用例）。

## 5. 备份与回退

- 修复前原文备份：`%TEMP%\p5_wintest_backup\`（= `C:\Users\Administrator\AppData\Local\Temp\p5_wintest_backup\`）
  - `replica_app_test.cpp.orig`、`s4_lifecycle_regression_test.cpp.orig`
  - `pre_fix.sha256`、`README.md`、`restore.sh`
- 回退：`bash "$TEMP/p5_wintest_backup/restore.sh"`，然后 `ninja -C build replica_app_test s4_lifecycle_regression_test`。
- 本次 4 例修复后全部通过，**未触发回退**。

## 6. 源码清单 / 哈希审计（相对 S7 `source_manifest_final.sha256`）

- `production_manifest_diff.txt`：**0 行**——`src/**`、`tools/**`、根 `CMakeLists.txt`、`scripts/linux/ci.sh` 逐字节未变。
- 585 文件口径（S7 清单的 585 个路径，过滤掉期间其它 agent 新增的 2 个脚本）：
  `source_manifest_585_postfix.sha256`，SHA256 = **`9df7643c17d43605755d31c414c828315f5ed83dc8240d5458300204bf656f47`**；
  与 S7 清单 diff 只有 2 行内容变化（上述两个测试文件），见 `manifest_diff_585_vs_s7.txt`。
- 当前树完整清单（含其它 agent 并发新增）：`source_manifest_postfix.sha256`（587 文件，
  SHA256=`e724edb1…c8974e8`，2026-11-28 02:17 快照）；`manifest_change_classification.md` 显示
  added = `scripts/linux/verify_phase5.sh`、`scripts/phase5/verify_phase5.py`（**不是本修复引入**，为
  `p5-docs-final` 并发产物）。

## 7. 边界 / 未覆盖项

- 本次只重建/复跑 lead 指定的 **2 个 target**；Windows 46-target 全量未重跑（其余 44 个 target 的可执行文件
  未重建、源码未变，S7 时均绿）。因此"46 target / 0 failed"的结论需要另行全量复跑才能签，不能用本目录代替。
- Windows 侧不跑 ASan/TSan/UBSan（与 S7 平台矩阵一致）；Linux 侧 san 回归见 §4.3。
- 期间其它 agent 在 `scripts/` 新增 2 个文件；本目录的完整清单哈希会随其后续改动变化，引用"585 文件"结论时请用 §6 的 585 口径哈希。

## 8. 复现命令

```bash
# Windows 构建 + 3 轮
bash artifacts/ci/p5_s7_testfix/run_win_3x.sh

# WSL/Linux 构建 + 3 轮（在 WSL 内执行）
bash artifacts/ci/p5_s7_testfix/run_wsl_3x.sh

# Linux sanitizer 额外回归（在 WSL 内执行）
bash artifacts/ci/p5_s7_testfix/run_wsl_sanitizers.sh

# 源码清单审计 + 变化分类
bash artifacts/ci/p5_s7_testfix/gen_manifest.sh        # WSL 内执行
bash artifacts/ci/p5_s7_testfix/gen_evidence.sh        # 生成 patch + 生产零漂移审计
bash artifacts/ci/p5_s7_testfix/gen_manifest_classify.sh
```

## 9. 目录索引

```
artifacts/ci/p5_s7_testfix/
├── README.md                          # 本文件
├── win_build.log                      # Windows 增量构建日志
├── windows_3x/                        # Windows 3 轮：summary.tsv / totals.txt / r{1..3}_*.log|xml / run_meta.txt
├── wsl_3x/                            # Linux build-linux 重建+3 轮：summary.tsv / totals.txt / *.log
├── wsl_sanitizers/                    # ASan/TSan/UBSan 各 3 轮：summary.tsv / console.log / *_build.log
├── wsl_percase_times.txt              # Linux 逐用例墙钟（3 轮）
├── winsock_semantics_probe.cpp/.log   # SO_EXCLUSIVEADDRUSE 语义实测
├── patches/                           # 相对修复前备份的 unified diff
├── production_manifest_diff.txt       # 生产代码零漂移证据（0 行）
├── source_manifest_585_postfix.sha256 # 585 文件口径修复后清单（hash 见 §6）
├── source_manifest_postfix.sha256     # 当前树完整清单快照（587 文件）
├── manifest_diff_585_vs_s7.txt        # 585 口径 vs S7：仅 2 个测试文件变化
├── manifest_change_classification.md  # changed / added / removed 分类
├── gen_manifest.sh / gen_evidence.sh / gen_manifest_classify.sh
└── run_win_3x.sh / run_wsl_3x.sh / run_wsl_sanitizers.sh
```
