# T06 Linux CI 报告（WSL Ubuntu 全量构建/测试）

- 任务：把 Windows 工作区 `C:\Users\Administrator\Desktop\bustub-master` 同步到 WSL `/home/administrator/bustub`，
  先跑 `scripts/linux/ci.sh --quick`，通过后再跑一次全量 `scripts/linux/ci.sh`；只构建/测试，不改源码/脚本，不触碰 Windows `build/`。
- 结论：**quick PASS（7/7 阶段）＋ 全量 PASS（14/14 阶段）**，共跑两轮全量（两轮都 PASS）。无失败阶段。
- 生成时间：2026-11-27 12:44 ~ 13:03（CST）

## 1. 同步（Windows → WSL）

- 方式：沿用仓库自带 `scripts/windows/sync_to_wsl.ps1` 的 tar 管道办法，范围
  `src test tools scripts docs CMakeLists.txt .gitignore build_support third_party` → `/home/administrator/bustub`。
- 同步结果（脚本核对）：范围文件 **690 个**，Windows 独有 **0**，逐字节相同 **690**，内容差异 **0**；`CMakeLists.txt` sha256 两侧一致。
- 同步前的实际差异很小（WSL 侧此前已同步）：
  - 仅 Windows 有：`docs/整合/18_Phase4终审.md`（已补拷）；
  - `.gitignore` 内容不同（已用 Windows 版覆盖）；
  - 其余 688 个文件逐字节相同。
- WSL 侧另有 7 个本地遗留文件（不算 Windows 源码，未删除）：`docs/superpowers/*` 6 个、`tools/showcase/__pycache__/*.pyc` 1 个。
- 未改任何源码/脚本内容（Windows 侧只读）。

环境：WSL2 Ubuntu，16 vCPU / 15 GB RAM；cmake 4.2.3、ninja 1.13.2、g++ 15.2.0、lcov 2.0-1、valgrind 3.26.0、python3 3.14.4；
**clang-format 未安装 → `format check` 阶段按脚本设计 skip（记 ok，不是失败）**。

## 2. Quick CI（第一次 12:50:36→12:51:11，约 35 s；为留证据的第二轮 12:58:52→12:59:16，约 24 s）

两次均 `RESULT: PASS`，7 个阶段全 ok：

| 阶段 | 结果 |
|---|---|
| build (RelWithDebInfo) | ok（ninja: no work to do） |
| unit tests | ok（38 个测试目标，207 个 gtest 用例） |
| layer check | ok `[layers] ok：core 不依赖 test harness` |
| docs check | ok `[docs-lint] ok：62 个文件` |
| format check | ok（skipped：clang-format 未安装） |
| online backup | ok（快照备份＋恢复闭环 ALL PASS） |
| stress x10 | ok（2 个测试 × repeat 10 + shuffle） |

## 3. 全量 CI（第一次 12:51:18→12:56:05，约 4 min 47 s；第二轮 12:59:16→13:02:34，约 3 min 18 s）

两次均 `RESULT: PASS`，14 个阶段全 ok，**无失败阶段、无需看失败日志**：

| 阶段 | 结果 |
|---|---|
| build (RelWithDebInfo) | ok |
| unit tests | ok |
| layer check | ok |
| docs check | ok（62 个 md） |
| format check | ok（skipped：clang-format 未安装） |
| online backup | ok |
| p4 deployment drills | ok（选主/追日志/SIGTERM/`kill -9` 换主 358 ms/滚动重启/备份恢复，`[p4] PASS`） |
| p5 fault injection + soak | ok（79 轮 237 条、3 副本 log≥237、min commit=242、max RSS≈5.4 MB、`[p5] PASS`） |
| stress x10 | ok |
| ASan | ok（38 个二进制，0 个 AddressSanitizer/LeakSanitizer 报错） |
| TSan | ok（0 races；38 个二进制，grep `WARNING: ThreadSanitizer` = 0） |
| UBSan | ok（38 个二进制，grep `runtime error:` = 0） |
| valgrind memcheck | ok（`ERROR SUMMARY: 0 errors`；1057 allocs / 1057 frees；`All heap blocks were freed -- no leaks are possible`） |
| coverage (src/replication) | ok（见下） |

测试规模：base/ASan/TSan/UBSan 四套各 38 个测试二进制、各 **207 个用例**（共 828 次用例执行），无 SKIPPED。
覆盖率阶段另跑 38 个二进制。

### Coverage（`src/replication`，19 个源文件，lcov）

- 第一轮：lines **79.6% (4136/5193)**，functions **93.0% (356/383)**，branches 47.7% (3291/6893)
- 第二轮：lines **79.7% (4138/5193)**，functions **93.0% (356/383)**，branches 47.8% (3297/6893)
- 说明：lcov 有 22 条 `inconsistent` 警告（脚本已 `--ignore-errors`），coverage 构建日志有 libgcov
  `overwriting an existing profile data with a different checksum` 提示（build-cov 目录里存在上一轮 gcda），
  两轮读数相差 2 行，属于 gcda 合并/陈旧计数的正常抖动，不影响“通过”判定。

### TSan 细节

- `tsan                     ok (0 races)`（ci.sh 汇总行原文）
- `/tmp/ci_tsan_*.log`（38 个）全量 grep `WARNING: ThreadSanitizer` = **0**；
  日志里只有业务侧预期告警（如 `step_down reason=vote_reply_higher_term`），非数据竞争。

## 4. 约束遵守

- 未修改任何源码/脚本（Windows 侧只读；WSL 侧仅同步覆盖为与 Windows 相同内容）。
- 未触碰 Windows `build/`：本任务所有构建都在 WSL 的 `build-linux/build-asan/build-tsan/build-ubsan/build-cov` 中完成。
  （注意：本任务运行期间另有 agent 在 Windows 侧并发构建 `build/`，其 mtime 变化与本任务无关。）
- 本任务仅新增证据目录 `artifacts/ci/t06_linux_ci/`（非源码，4.5 MB）。

## 5. 环境事件（重要说明）

- 12:58:13–12:58:24 期间 WSL 被外部终止重启（syslog：`systemctl poweroff did not terminate the instance ... reboot(RB_POWER_OFF)`），
  而 WSL `/tmp` 是 tmpfs，第一轮 CI 的 `/tmp/ci_*.log` 因此丢失。
- 因此 12:58:52 起把 quick + 全量 CI **重跑一轮**并把日志持久化到 `/home/administrator/ci-evidence/`（ext4，重启不丢）；
  两轮结果一致（均 PASS）。
- 第一轮全量 CI 汇总原文（已由当时终端输出捕获）：

```
===== CI summary =====
build                  ok
unit tests             ok
layer check            ok
docs check             ok
format check            ok
online backup          ok
p4 drills              ok
p5 drills              ok
stress x10             ok
asan                   ok
tsan                   ok (0 races)
ubsan                  ok
valgrind               ok
coverage                 lines.......: 79.6% (4136 of 5193 lines)   functions...: 93.0% (356 of 383 functions)

RESULT: PASS
```

## 6. 证据文件

- WSL 持久目录：`/home/administrator/ci-evidence/`
  - `ci_quick_rerun.log`、`ci_full_rerun.log`
  - `full_logs/`：165 个日志（含 `ci_build_build-*.log`、`ci_base_*`、`ci_asan_*`、`ci_tsan_*`、`ci_ubsan_*`、
    `ci_valgrind.log`、`ci_p4.log`、`ci_p5.log`、`ci_backup.log`、`ci_stress.log`、`ci_cov.info`、`ci_cov_repl.info`）
  - `quick_logs/`：quick 轮 41 个日志
- Windows 侧副本：`artifacts/ci/t06_linux_ci/`（`ci_quick_rerun.log`、`ci_full_rerun.log`、`logs/` 165 个文件）
