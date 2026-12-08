# P1-4：CI flake / format 门禁 实施与验证报告

> 任务来源：`docs/整合/40_P1实施计划.md` §P1-4（CI flake / format / branch coverage）。
> 本次范围：**flake 治理（3 个已知 target）＋ clang-format 真门禁 ＋ ci.sh TARGETS 补 target ＋ 本地 CI 验证**。
> 硬约束：不改 wire/disk 字节格式、不改 61 兼容 API；单 `build-linux` 串行构建；**不触碰 `build/`**。
> 执行：2026-11-30 09:23–10:10（Asia/Shanghai），subagent `p1-ci-hardening`。
> 状态：**flake/format/CI 三项完成并通过 `bash scripts/linux/ci.sh --quick`（RESULT: PASS；最终态复跑 59s，同一逻辑首次运行 192s）**；
> 其中 1 个 flake 判定为**产品竞态**（已在 §2.3 给出证据链与修复建议，本任务未改产品代码），保留 CI 重试隔离。

## 0. 结论摘要（TL;DR）

| 项 | 结论 | 关键证据 |
|---|---|---|
| flake 复现 | 3 个 target 各 40 次（独立 TMPDIR）：`chunked_snapshot_test` 1/40、`replica_no_setter_after_start_test` 1/40（追加 50 次再中 2 次，合计 **3/90 ≈ 3.3%**）、`cluster_faults_test` 0/40 | `artifacts/p1_4/summary/flake_matrix.tsv`、`artifacts/p1_4/flake/*/` |
| 测试时序修复 | **已修 2 个**：chunked（step_down 更高 term → propose 失败）、cluster（同类风险加固）。修复后 idle 各 50/50、负载下各 30/30 通过 | `test/recovery/chunked_snapshot_test.cpp`、`test/recovery/cluster_faults_test.cpp`、`artifacts/p1_4/flake/postfix_*` |
| 产品竞态 | **replica_no_setter_after_start_test 不能靠测试修**：120s hang 全线程栈显示 raft 线程持有 `apply_mutex_` 后阻塞在 `StateMachineHost::ApplyBatch` 的 host `latch_`，main 线程等 `apply_mutex_`；根因指向运行期 setter（`SetStateMachine`）替换/析构 host 与 raft 线程并发使用 `deps_.state_machine_host`（见 §2.3） | `artifacts/p1_4/flake/hang_backtrace/hang.42.log` |
| format 工具 | 本机（Windows/WSL）**没有** clang-format；新增免 root 安装脚本，固定 **clang-format 19.1.5**（与仓库 D7 格式化同版本），Python wheel sha256 校验 | `scripts/linux/install_clang_format.sh`、`artifacts/p1_4/format/install_clean_home.log` |
| format 门禁 | `format_check.sh` **真实执行、不再 skip**（缺工具 rc=2）；用 ratchet 基线避免全仓重排：**79 个 clean 文件每次必检 + 91 个历史 debt 文件改动必还账 + 新文件必检**；`--all` 严格模式仍暴露 91 个历史欠账 | `scripts/linux/format_check.sh`、`scripts/linux/format_baseline.txt`、`artifacts/p1_4/format/*.log` |
| CI 变化 | `TARGETS` 64 → **65**（+`archive_metrics_test`）；format 阶段改为"先装固定版本 → 真跑 ratchet 门禁"，失败即 FAILED | `scripts/linux/ci.sh`、`artifacts/p1_4/ci_quick.log` |
| 验收 | `bash scripts/linux/ci.sh --quick`：**PASS**（最终态复跑 exit 0 / 59s；同一逻辑首次运行 192s；12 阶段全绿含 format 真实检查） | `artifacts/p1_4/ci_quick.log` / `.rc.txt` / `.meta.txt` |

## 1. 环境、备份与回滚

### 1.1 环境

| 项 | 值 |
|---|---|
| 入口 | Windows 11（MSYS bash）→ WSL2 `Ubuntu 26.04.1 LTS`（kernel 6.18.40.1-microsoft-standard-WSL2） |
| 构建 | `build-linux`（RelWithDebInfo，Ninja 1.13.2，CMake 4.2.3，g++ 15.2.0，16 vCPU） |
| 辅助 | lcov 2.0-1、valgrind、python3、gdb 17.1；**clang-format 未预装**（Windows `where` 与 WSL `dpkg`/LLVM 目录均无） |
| VCS | 工作目录**不是 git 仓库**（无 `.git`），因此 format "改动文件"不能依赖 `git diff`，改用 sha256 ratchet 基线 |
| 注意 | 测量期间发现 WSL2 在宿主空闲时会挂起 guest（`CLOCK_MONOTONIC` 不前进）；长跑任务用常驻 keepalive burner 规避，详 `artifacts/p1_4/flake/README.md` |

### 1.2 备份（任务开始时）

`%TEMP%\p1_ci_backup\`（= `C:\Users\Administrator\AppData\Local\Temp\p1_ci_backup\`）：

| 文件 | 说明 |
|---|---|
| `ci.sh` / `format_check.sh` | 原始版本（sha256 见 §7） |
| `tests/replica_no_setter_after_start_test.cpp`、`tests/chunked_snapshot_test.cpp`、`tests/cluster_faults_test.cpp` | 原始测试（前 2 个最终未改/只读证据；chunked 已修） |
| `after/` | 修改后的脚本与测试副本（便于对比） |

仓库内便携回滚点：`artifacts/p1_4/rollback/`（同样 4 个原始文件 + sha256 + 回滚 README）。
**改动/新增文件清单与 sha256**：`artifacts/p1_4/summary/changed_files.sha256`；原始备份 sha256：`artifacts/p1_4/summary/original_backup.sha256`。

## 2. flake 治理

### 2.1 方法

- 目标：`replica_no_setter_after_start_test`、`chunked_snapshot_test`、`cluster_faults_test`。
- 运行器 `artifacts/p1_4/tools/flake_repeat.sh`：**串行**、每次用**独立 TEMP**（`TMPDIR=$(mktemp -d ...)`，
  被测代码里的 `std::filesystem::temp_directory_path()` 会读 `TMPDIR`），`timeout 180` 兜底；
  rc=134 + 日志含 `watchdog timeout` 记为 **hang**，其它非 0 记为 **fail**；逐次记录 rc/耗时/日志。
- 轮次：修复前 idle 40 次/目标（09:30–09:33）；replica 追加 50 次（09:49–09:52）；
  修复后 idle 50 次/目标 + 10 个 CPU burner 负载下 30 次/目标（09:46–09:55）。
- 汇总：`artifacts/p1_4/summary/flake_matrix.tsv`；日志裁剪策略见 `artifacts/p1_4/flake/README.md`。

### 2.2 复现结果（修复前 / 修复后）

| 阶段 | target | runs | pass | fail | 失败率 | avg | max | 失败 run |
|---|---|---:|---:|---:|---:|---:|---:|---|
| 修复前 idle | replica_no_setter_after_start_test | 40 | 39 | 1 | **2.50%** | 3.53s | 120.04s | 28 |
| 修复前 idle | chunked_snapshot_test | 40 | 39 | 1 | **2.50%** | 0.80s | 1.14s | 19 |
| 修复前 idle | cluster_faults_test | 40 | 40 | 0 | 0.00% | 0.53s | 0.75s | – |
| 修复前 idle（追加） | replica_no_setter_after_start_test | 50 | 48 | 2 | **4.00%** | 5.31s | 120.03s | 10, 49 |
| 修复后 idle | chunked_snapshot_test | 50 | 50 | 0 | 0.00% | 0.78s | 1.17s | – |
| 修复后 idle | cluster_faults_test | 50 | 50 | 0 | 0.00% | 0.50s | 1.15s | – |
| 修复后 + 10 burner | chunked_snapshot_test | 30 | 30 | 0 | 0.00% | 0.78s | 1.37s | – |
| 修复后 + 10 burner | cluster_faults_test | 30 | 30 | 0 | 0.00% | 0.54s | 1.13s | – |

> replica 合计：**3/90 = 3.3%**（idle 串行）。另外用 gdb 父进程做诊断的 252 次运行中又命中 1 次
> （`hang_backtrace/hang.42.log`，总观测 4 次 hang / 342 次启动 ≈ 1.2%，gdb 减速会改变竞态窗口，仅作定性证据）。
> 3 次 hang 的 stage **完全一致**：`stage=before propose`，可稳定复现同一签名。

### 2.3 失败分析与处置

#### (a) `chunked_snapshot_test`（已修：测试时序）

失败日志（`flake/baseline_idle/chunked_snapshot_test.run019.log`）：

```
... error node=0 event=install_fail stage=restore index=5
... warn  node=0 event=step_down reason=vote_reply_higher_term old_term=1 new_term=2
chunked_snapshot_test.cpp:546: Failure
Value of: reply.success  Actual: false
Expected: true
propose 1 failed
```

`ChunkedSnapshotClusterTest.LeaderSendsSnapshotToLaggingFollower` 选 leader 时只判
`GetRole()==LEADER`，随后立刻连续 `Propose` 20 条。若选中的 leader 刚当选、尚未提交本任期
no-op，恰好收到更高 term 的投票回复就会降级（日志 `step_down reason=vote_reply_higher_term`），
紧接着的 Propose 必然失败。**属测试时序问题**（产品行为正确）。

修复（`test/recovery/chunked_snapshot_test.cpp`）：
- leader 判据收紧为 **`Role::LEADER && CurrentTermCommitted()`**（`wait_stable_leader`，20ms 轮询）；
- 提交改为 `propose()` 重试：失败后重新等稳定 leader 再试（10s 内），**最终仍要求成功**
  （`ASSERT_TRUE` 不放水）；两段提交循环（1–20、21–40）都走该路径；
- follower 由重试后最终 leader 推导（leader 可能在重试中换人），killed-follower 逻辑不变。
修复后：idle 50/50、负载 30/30 通过。

#### (b) `cluster_faults_test`（0/40 未复现，但同类风险已加固）

40 次未命中，但它是 doc33 G8 点名的既有 flake target（历史 CI 偶发），与本轮 chunked 失败同属
"leader 刚选出就被更高 term 降级 → propose/read 失败"一类。修复方式与 (a) 相同：
`wait_leader` 收紧为 `LEADER && CurrentTermCommitted()`；写操作 `propose()` 支持重新选主后重试
（history 只登记一次，线性一致检查口径不变）；写循环后用最终 leader 重新推导 follower。
写测试时**未放宽**任何断言（分区多数派仍必须写成功、follower 读仍必须失败、线性一致仍必须通过）。
修复后 idle 50/50、负载 30/30 通过。

#### (c) `replica_no_setter_after_start_test`（**产品竞态，不能靠测试修**）

3 次失败同签名：120s 后用例外 watchdog `abort`（rc=134），
`watchdog timeout: 运行期 setter + App 停机 (stage=before propose)`。
`stage=before propose` 是 `Propose("after_setters=ok", 1)` 调用前一刻打点，说明卡在 Propose 内部。

gdb 全线程栈（`artifacts/p1_4/flake/hang_backtrace/hang.42.log`，节选）：

```
# main 线程（测试）：                            （地址/行号来自 build-linux RelWithDebInfo）
#7  bustub::replication::RaftNode::ApplyCommitted ... at src/replication/raft_node.cpp:664
    #0 futex_wait ...  #4 __gthread_mutex_lock ... #6 std::scoped_lock ...
    ⇒ 等待 apply_mutex_（raft_node.cpp:664 `std::scoped_lock apply_serial(apply_mutex_)`）

# raft 线程（RaftLoop）：
#12 ... RaftLoop
#11 RaftNode::StartElection              src/replication/raft_node.cpp:1340  ← RaftLoop
#10 RaftNode::ReplicateOnce              src/replication/raft_node.cpp:1661
#9  RaftNode::ApplyCommitted             src/replication/raft_node.cpp:705
#7  StateMachineHost::ApplyBatch         src/replication/state_machine_host.cpp:12
    ⇒ 已持有 apply_mutex_，阻塞在 StateMachineHost::latch_（host 实例 0x…97a10，latch_ 0x…97a18）
```

其余线程（ServeLoop 在 poll、WalWriter 在条件变量、watchdog 在 abort）都不持有该 host `latch_`。
即：raft 线程持 `apply_mutex_` 后永久卡在 host 锁上，main 线程随后在 Propose→ApplyCommitted
永远等 `apply_mutex_` —— 不是断言失败，也不是"测试没等够"。

**证据链指向的产品不一致**：本用例在 Start 之后调用了 4 个"运行期 setter"（测试契约：只告警、
不改运行状态，doc22 §8.1/C15-8），但实现里它们**仍会改运行状态**：

| setter | 实现（`src/replication/tcp_transport.cpp`） | 运行期副作用 |
|---|---|---|
| `SetStateMachine` | 1476–1485：`state_machine_host_ = std::make_unique<StateMachineHost>(...)` + 同步 `raft_node_.Deps().state_machine_host` | **替换并析构旧 StateMachineHost**（其 `latch_` 是被并发 ApplyBatch 使用的对象） |
| `SetSnapshotStore` | 1465–1474：替换 store、改 deps 指针 | 快照服务并发可见 |
| `SetTransport` | 1657–1664：`SetTransportLocked` + snapshot_service 同步 | raft 循环并发读 `transport_` |
| `SetClusterPorts` | 1652–1655 → `raft_node.cpp:190-199`：重置 `last_ack_/next_index_/match_index_`、`InvalidateLeaseLocked`、重置 election deadline | 触发重新选主/复制，正是 hang 时 raft 线程在 `StartElection→ReplicateOnce→ApplyCommitted` 的原因 |

`RaftNode::ApplyCommitted` 在释放 `latch_` 后**直接解引用 `deps_.state_machine_host`**（raft_node.cpp:705），
而 `SetStateMachine` 可以在持 `latch_` 时替换并销毁该 host；二者之间没有同步/所有权协议。
这与注释里"运行期 setter 只告警、不改行为"的契约矛盾，也解释了 hang 时"raft 线程卡在一个
没有其他活线程持有的 host 锁上"（被替换/已析构对象的锁，属 use-after-free 类竞态）。

**结论**：这是**产品竞态**，不是测试时序；测试侧可用的等待（WaitUntil/唯一 TEMP）无法消除
（hang 发生在 Propose 进 ApplyCommitted 等 `apply_mutex_` 时，raft 线程已卡死）。
本任务按约定**不改产品代码**（涉及 61 冻结 API 的运行期语义与锁序，需单独正确性任务），
保留 `ci.sh` 既有"最多 3 次重试、全失败才判 FAILED"的隔离，并把证据登记在本报告与 artifacts。

**建议的产品修复方向**（供后续 P 任务评估，二选一）：
1. 让 Start 之后的 setter 真正"兼容 + 告警 + 不改状态"（或在运行期拒绝），恢复 doc22/C15-8 契约；
2. 若必须支持运行期替换：把 `deps_.state_machine_host` 改为受 `latch_`/`apply_mutex_` 保护的所有权
   对象（`shared_ptr` + quiesce/epoch），`ApplyCommitted` 取本地快照后使用，析构等 in-flight apply 退出。

### 2.4 flake 残余风险

- replica 产品竞态仍在：idle 实测 3.3% 单次失败；CI 单测阶段最多 3 次重试（3 连中概率≈(0.033)³≈3.6e-5，
  可接受），但 **ASan/TSan/UBSan/coverage 阶段是单次严格**（`ci.sh` 现状），在负载更高的 sanitizer
  /coverage 阶段命中概率可能更高（历史记录也显示"重负载后更易触发"）→ full CI 仍有偶发红风险。
- 修复只覆盖 chunked/cluster 的"选主瞬态"类；`replica_sql_e2e_test`（既有 flake 表里的第 3 个）
  本任务未重复测量（不在给定 3 个 target 内），仍依赖 3 次重试隔离。
- doc40 的"连续 20 次全量 CI 0 重试"未执行（full CI 约 28min/次，超出本任务时间盒）；本轮只做了
  1 次 `--quick`（0 重试通过）。建议 nightly 上跟踪。

## 3. format 门禁

### 3.1 现状与工具查找

- 旧 `format_check.sh`：`command -v clang-format` 找不到就 `exit 0`（输出 "skipped"）→ CI 里 format 阶段
  一直是**空门禁**。
- 本机查找结果：Windows `where clang-format` / `C:\Program Files\LLVM` / MSYS / MinGW 均无；
  WSL `dpkg -l | grep clang`、`/usr/lib/llvm*`、`/usr/bin/clang*` 均无（apt 源里只有 clang-format-21）。
- 结论：必须自带安装。新增 `scripts/linux/install_clang_format.sh`：从 PyPI 下载**固定版本**官方
  manylinux wheel（内含 clang-format 二进制），sha256 校验后解包到 `$HOME/.local/opt/clang-format-19.1.5`，
  symlink 到 `$HOME/.local/bin/clang-format`；**免 root、不写系统目录**，幂等（已装则直接返回）。
  CI 的 format 阶段会自动调用；离线环境装不上时该阶段**失败**（可操作报错），不再静默 skip。

### 3.2 为什么固定 19.1.5

`.clang-format` = Google + 120 列（`DerivePointerAlignment: false`、`PointerAlignment: Right`、
`IncludeBlocks: Preserve`）。仓库 D7 明确记录"按 `.clang-format` 用 **LLVM clang-format 19.1.5** 格式化
复制层 45 个文件"（`docs/方案A-整洁度与可观测性实施计划.md`），因此固定 19.1.5 与历史产物差异最小。
实测同一 maintained 范围（170 文件，见下）的 dry-run 违规行数：

| 版本 | 旧 format_check 列表（82 文件）violations | maintained 范围（170 文件）violations |
|---|---:|---:|
| **19.1.5（采用）** | 371 | 858 |
| 18.1.8 | 407 | 931 |
| 15.0.7 | 462 | 948 |

跨版本输出不同（会误报），所以 `format_check.sh` 默认**只接受 19.1.5**（`$CLANG_FORMAT` 指向其它版本
也会被拒）；确有需要可 `FORMAT_CHECK_ALLOW_VERSION_MISMATCH=1` 放宽（会打印 WARN）。

### 3.3 门禁设计：真实执行 + ratchet（避免全仓重排）

当前仓库并无"全仓 clang-format 干净"的既成事实（170 个 maintained 文件里 91 个不符合 19.1.5），
一次性 `clang-format -i` 会是 800+ 行、跨 90 个文件的大规模重排（任务明确要求避免，且会与其他
并行改动冲突）。因此采用**只收紧不放宽的 ratchet 基线**：

- 范围：本项目维护的复制/副本层（170 个文件）：
  `src/replication/**/*.cpp`、`src/include/replication/**/*.h`、`src/bustub_replica/**/*.cpp`、
  `src/include/bustub_replica/**/*.h`、`test/replica/**/*.cpp`、`test/recovery/**/*.cpp`、`test/support/**/*.{cpp,h}`。
- 基线 `scripts/linux/format_baseline.txt`（本次生成：**clean=79，debt=91**）：
  - `clean <sha256> <path>`：**每次 CI 都真跑 clang-format `--dry-run --Werror`**（防回退）；
  - `debt <sha256> <path>`：历史欠账，**内容未变则豁免**；一旦内容变化（sha256 变）就要求它变干净
    （"碰了就必须还账"，随改动逐步清理，不强制一次性重排）；
  - 基线外的新文件：必须干净；
  - `--all`：忽略基线全量严格检查（全仓清理时用；当前 rc=1，暴露 91 个历史欠账）；
  - `--files a.cpp b.cpp`：只检查指定文件（PR/改动文件场景）；
  - `--update-baseline`：维护者重建基线（只在批量格式化/范围调整后执行，CI 不调用）。
- 缺工具：rc=2 + 安装提示（**不再 skip**）；版本不符：rc=2。

### 3.4 验证结果

| 检查 | 命令 | 结果 |
|---|---|---|
| 缺工具不再 skip | `HOME=/tmp/fakehome PATH=/usr/bin:/bin bash scripts/linux/format_check.sh` | **rc=2**，输出"未找到 clang-format 19.1.5（P1-4 起不再 skip）"（`format/missing_tool.log`） |
| 免 root 从零安装 | `HOME=/tmp/fakehome3 bash scripts/linux/install_clang_format.sh` | rc=0，`clang-format version 19.1.5`，产物在 `$HOME/.local/opt/...`（`format/install_clean_home.log`） |
| 默认 ratchet | `bash scripts/linux/format_check.sh` | **ok**：实际检查 **79** 个 clean 文件，0 changed/0 new，91 debt 未改动豁免（`format/ratchet.log`） |
| 严格全量 | `bash scripts/linux/format_check.sh --all` | **rc=1**：91 个文件需格式化（历史欠账，不阻塞当前 CI；`format/all_strict.log`） |
| 本次改动的测试 | `bash scripts/linux/format_check.sh --files test/recovery/chunked_snapshot_test.cpp test/recovery/cluster_faults_test.cpp` | ok（2/2 符合 19.1.5） |
| 接入 CI | `bash scripts/linux/ci.sh --quick` | `format check  ok (real, clang-format 19.1.5)`，并打印 `[format] ok：检查 79 个文件…`（`ci_quick.log`） |

### 3.5 format 残余风险

- **91 个 debt 文件仍是未格式化状态**（有意为之，避免大规模重排）：如果后续有人修改这些文件，
  必须在同一提交里 `clang-format -i` 该文件（ratchet 会拦），可能产生比业务改动更大的 diff；
  建议后续单开"format 清理"任务分批还账后用 `--update-baseline` 收紧。
- 固定 19.1.5 带来工具版本升级成本：升级 clang-format 需重跑 `--update-baseline` 并接受一次格式 diff。
- 首次在无缓存 CI 机器上跑需要网络下载 wheel（~1.7MB）；离线环境该阶段会 FAILED（这是"不再 skip"的
  预期行为，不是静默通过）。
- 基线是**落地时刻快照**。P1 其他并行任务若在落地后继续改 maintained 源码，合入前需 `--update-baseline`
  重新登记（或把其改动格式化为 clean）；本报告生成时已按当时最新工作区重建。

## 4. CI 变化（`scripts/linux/ci.sh`）

1. **TARGETS 64 → 65**：末尾加入 `archive_metrics_test`（P1-3 归档指标/RPO 用例；既有 target 顺序与内容
   逐字保留）。`--quick` 单测阶段实际执行 **65 个 target**（`/tmp/ci_base_*.log` 65 份，全 PASS；
   `archive_metrics_test` 5 tests 全 PASS）。
2. **format 阶段重写**（不再 skip）：
   - 先 `scripts/linux/install_clang_format.sh`（幂等确保固定 19.1.5 可用）；
   - 再 `scripts/linux/format_check.sh`（ratchet 真门禁）；
   - 任一失败 → `record "format check" "FAILED"` + `FAILED=1`，`tail` 工具/检查日志给出可操作原因；
   - 成功时 summary 记 `ok (real, clang-format 19.1.5)` 并打印一行检查统计。
3. **FLAKY_TARGETS 保持 3 个不变**（`replica_no_setter_after_start_test`、`cluster_faults_test`、
   `replica_sql_e2e_test`），并在注释里登记 P1-4 实测数据、根因分类与"chunked 已修、不加重试表"的决策
   （遵循 doc33 R-D1-03 "新增 flake 必须修"的口径）。
4. 其余阶段（build/unit/layer/docs/p6/dir1/crash-matrix/backup/pitr/stress）未改逻辑；
   `--quick` 仍走 build + unit + 静态门禁 + format + backup + pitr + stress，不跑 sanitizer/coverage/valgrind。

**本地 CI 结果**（`artifacts/p1_4/ci_quick.log`）：

```
build (pitr cli)       ok        p6 static gate         ok
build                  ok        dir1 static gate       ok
unit tests             ok        crash matrix gate      ok (28 pts: 25 real + 3 eq)
layer check            ok        online backup          ok
docs check             ok        p6 pitr e2e            ok
format check           ok (real, clang-format 19.1.5)   stress x10  ok
RESULT: PASS      （最终态复跑 exit 0 / 59s：2026-11-30T10:12:37+08:00 → 10:13:36；
                   同一逻辑首次运行 192s：09:57:15 → 10:00:27，两次均 PASS、0 次 flake 重试）
```

构建纪律：本任务只在 **`build-linux` 串行重建 5 个 target**（修复前：replica_no_setter / chunked /
cluster 各 link；修复后：chunked / cluster 各编译+link），未创建并行 build 树，
**未触碰 `build/`**（mtime 仍为 2026-11-30 00:04:30），未重建 build-asan/tsan/ubsan/cov
（仅复用既有 `build-tsan` 二进制做诊断，非构建）。
约束核对：`dir1 static gate` 覆盖 **61 API / disk 25 文件 sha256 / wire 常量 / readyz / CI 接线**，
在 quick CI 中为 `ok`；`p6 static gate` 同样 `ok` —— 即本任务**未触碰 wire/disk/61 API**。

## 5. 与 doc40 §P1-4 验收项对照

| doc40 条目 | 本任务 | 状态 |
|---|---|---|
| 1. 统计最近 30 次 CI 的 flake 率（按 target） | 无 CI 历史数据库（非 git、无历史 run 索引）；以 `artifacts/ci/dir1_c7/logs/flake_note.log` 的既有登记为基线，改为**现场 40–50 次重复实测** | 部分（口径替换） |
| 2. top 3 flake 做 100 次重复 + 日志 | 任务要求 30–50 次：已完成 40–50 次/目标 + 追加轮次；replica 合计 90 次 | ✅（按任务口径） |
| 3. 区分产品竞态 vs 测试时序 | replica=产品竞态（§2.3c），chunked/cluster=测试时序（已修） | ✅ |
| 4. 产品竞态修代码；测试时序改 WaitUntil/独立 TEMP | 产品竞态**未修**（超出本任务安全边界，写报告+建议）；测试时序已用 WaitUntil 稳定 leader + 重试修复；独立 TEMP 已用于全部重复运行 | ✅/部分 |
| 5. 重试只保留已知 flake 列表，新增 flake 必须修 | chunked 修复后**未**加入重试表；cluster 保留（既有登记）；replica 保留（产品问题隔离） | ✅ |
| 验收：连续 20 次全量 CI 0 重试 | 未执行（full CI 28min/次 ×20 超出时间盒）；单次 `--quick` 0 重试 PASS | ⚠️ 未完成 |
| 2. format：CI 安装固定 clang-format 15/18；format_check 真跑；先格式化改动文件再全仓；`.clang-format` 固定 | 固定 **19.1.5**（同 D7 历史版本，依据见 §3.2；15/18 会引入更多跨版本误报）；真跑 ✅；改动文件（2 个测试）已干净 ✅；全仓用 ratchet 渐进（91 debt 未重排，避免大规模 diff） | ✅（版本按证据调整） |
| 3. branch coverage（P1-4 第三块） | **不在本任务范围**（用户指令只要求 flake/format/CI）；未改覆盖率门禁 | 未做（交接） |
| 4. CI 时长（拆分/缓存/分片） | 不在本任务范围 | 未做（交接） |

## 6. 残余风险汇总

| # | 风险 | 等级 | 现状/缓解 |
|---|---|---|---|
| R1 | `replica_no_setter_after_start_test` 产品竞态（运行期 setter 替换 StateMachineHost vs raft 线程 ApplyBatch） | **高** | 测试侧无法消除；CI 3 次重试兜底；sanitizer/coverage 阶段单次严格 → full CI 偶发红。需产品修复（§2.3c 建议） |
| R2 | format 91 个 debt 文件未格式化 | 中 | ratchet：触碰即还账；`--all` 可见欠账；后续单开清理任务 |
| R3 | format 基线随并行任务漂移 | 中 | 合入前 `--update-baseline` 重基（本次已按最新工作区重建）；基线里 clean 文件每次必检可防回退 |
| R4 | full CI（ASan/TSan/UBSan/Valgrind/coverage）未在本任务内跑 | 中 | 只验证了 `--quick`；建议 nightly/full CI 复核（尤其 TSan 下的 replica flake） |
| R5 | `replica_sql_e2e_test` 既有 flake 未复测 | 低 | 保留在重试表；不在给定 3 个 target 内 |
| R6 | 本机 WSL2 宿主挂起导致 wall-clock 测量失真 | 低 | 已用 keepalive burner 规避；失败判据基于 rc/日志而非 wall-clock |
| R7 | clang-format 首次安装依赖网络 | 低 | 免 root + sha256 固定；离线时 format 阶段 FAILED（可见、可操作），不静默跳过 |

## 7. 证据索引

| 证据 | 路径 |
|---|---|
| 本报告 | `artifacts/p1_4/REPORT.md` |
| flake 汇总矩阵 | `artifacts/p1_4/summary/flake_matrix.tsv` |
| flake 各轮目录（summary/tsv/失败日志） | `artifacts/p1_4/flake/{baseline_idle,replica_extra_idle,postfix_idle,postfix_loaded}/` |
| replica hang 全线程栈 | `artifacts/p1_4/flake/hang_backtrace/hang.42.log` |
| format ratchet / 全量 / 缺工具 / 安装日志 | `artifacts/p1_4/format/{ratchet,all_strict,missing_tool,install_clean_home}.log` |
| CI quick 日志 / 退出码 / 元数据 | `artifacts/p1_4/ci_quick.log`、`ci_quick.rc.txt`、`ci_quick.meta.txt` |
| 改动/新增文件 sha256、原始备份 sha256、构建与工具信息 | `artifacts/p1_4/summary/{changed_files,original_backup}.sha256`、`summary/build_and_tool.txt` |
| 回滚点（原始文件 + README） | `artifacts/p1_4/rollback/` |
| 复现/诊断脚本 | `artifacts/p1_4/tools/`（`flake_repeat.sh`、`flake_repeat_loaded.sh`、`capture_hang.sh`、`capture_hang_load.sh`、`tsan_repro.sh`、`build_targets_serial.sh`、`fmt_*`、`install_cf.sh`、`collect_evidence.sh`、`trim_flake_logs.sh`、`make_rollback_point.sh`、`run_quick_ci.sh`） |
| 原始备份（任务要求） | `%TEMP%\p1_ci_backup\` |

## 8. 复现命令

```bash
# 0) 工具（免 root，固定 19.1.5）
bash scripts/linux/install_clang_format.sh
bash scripts/linux/format_check.sh            # 默认 ratchet，应 ok
bash scripts/linux/format_check.sh --all      # 严格全量：当前 91 个历史欠账 → rc=1（预期）

# 1) flake 重复（独立 TEMP；修复后 chunked/cluster 应 100% 通过）
bash artifacts/p1_4/tools/flake_repeat.sh 50 artifacts/p1_4/flake/repro \
  chunked_snapshot_test cluster_faults_test replica_no_setter_after_start_test
# 负载放大版（CPU burner）
bash artifacts/p1_4/tools/flake_repeat_loaded.sh 30 artifacts/p1_4/flake/repro_loaded 10 \
  chunked_snapshot_test cluster_faults_test

# 2) hang 诊断（gdb 为父进程，watchdog abort 时抓全线程栈；约 1/40 命中）
bash artifacts/p1_4/tools/capture_hang.sh 150 artifacts/p1_4/flake/hang_repro

# 3) 本地 CI
bash scripts/linux/ci.sh --quick
```

## 9. 改动文件清单（最终）

| 文件 | 类型 | 说明 |
|---|---|---|
| `scripts/linux/ci.sh` | 修改 | TARGETS +archive_metrics_test（64→65）；format 阶段接真门禁；flaky 注释登记 P1-4 证据 |
| `scripts/linux/format_check.sh` | 重写 | 真实执行、版本固定、ratchet 基线、`--all/--files/--update-baseline`、缺工具 rc=2 |
| `scripts/linux/install_clang_format.sh` | 新增 | 免 root 安装固定 clang-format 19.1.5（PyPI wheel + sha256） |
| `scripts/linux/format_baseline.txt` | 新增 | ratchet 基线：clean=79 / debt=91 / 共 170 个 maintained 文件 |
| `test/recovery/chunked_snapshot_test.cpp` | 修改 | 稳定 leader（`CurrentTermCommitted`）+ propose 重试（断言不放水） |
| `test/recovery/cluster_faults_test.cpp` | 修改 | 同上（既有 flake target 的同类加固） |
| `artifacts/p1_4/**` | 新增 | 本报告、证据、工具、回滚点 |

> 未改：`build/`、wire/disk 字节格式、61 兼容 API、`.clang-format`、`CMakeLists.txt`、其余 60+ target。
