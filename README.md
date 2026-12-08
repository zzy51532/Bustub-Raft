# BusTub + Raft 复制层（个人改造版）

> **一句话定位**：在 CMU BusTub 单机存储引擎上补了 **Raft 复制 + SQL 命令复制 + WAL/快照恢复 + 归档/PITR**，用 **3 节点真实进程、28 个崩溃点、58 个默认 CI target（另 8 个 legacy target 独立 job）** 验证边界。
> **边界**：个人项目，单 Raft 组、静态成员、无 TLS、真实 S3 未验证；定位是"可复制、可恢复、可验证"的存储内核，不按工业数据库宣传（见 [Known issues](#known-issues)）。

## 3 分钟看懂

### 这是什么 / 不是什么

底座是 CMU BusTub（缓冲池 / B+ 树 / MVCC / WAL / 执行器都在），本项目在它上面补了三层：
**Raft 复制层**（选举、日志复制、commit、ReadIndex/lease）、**SQL 命令复制层**（事务命令进 Raft 日志，exactly-once）、**恢复与归档层**（WAL / HardState / 快照 / PITR / ObjectStore）。
**不是**：不是多 Raft / 分片、不是动态成员变更、不是真实 S3、不是通用数据库。

### 架构（30 秒）

```mermaid
flowchart LR
  C["bustub-sql-client"] --> T["TcpTransport<br/>wire v3"]
  T --> S["ReplicaServer"]
  S --> Q["SqlReplicaService"]
  Q --> R["RaftNode"]
  R --> W["WalWriter / WalLog<br/>WALR + WLS1"]
  R --> F["followers<br/>AppendEntries"]
  R --> H["StateMachineHost"]
  H --> M["SqlCommandStateMachine"]
  M --> B["BusTub<br/>catalog / B+tree / MVCC"]
```

**主链**：SQL → `SqlCommand` → Raft 日志 → WAL（fsync）→ 多数派 commit → apply → BusTub。
**三条支路**：快照（`snap-N` + 64 KB 分块安装）、恢复（快照 + WAL + HST1）、归档/PITR（ObjectStore + `bustub-pitr`）。

完整数据流图：[docs/整合/41_文件结构与数据流图.md](docs/整合/41_文件结构与数据流图.md)；系统结构（分层/线程/锁/启动顺序）：[docs/整合/36_系统总体结构.md](docs/整合/36_系统总体结构.md)。

### 4 个证据数字（截至 2026-12-02，P2 收口后）

| 数字 | 含义 | 证据 |
|---|---|---|
| **58 target** | Linux/WSL **默认 OFF** 全量 CI 目标数，58/58 构建通过；full 档阶段全绿（含 ASan/TSan/UBSan/Valgrind/coverage 门禁）。另有 **8 个 legacy target / 35 例**由独立 `scripts/linux/ci_legacy.sh`（ON）在 full 档覆盖 | [P2 完成报告](docs/整合/51_P2完成报告.md) · [终验 REPORT](artifacts/rollback/P2_final_20261202/REPORT.md) · [CI 日志](artifacts/rollback/P2_final_20261202/_meta/evidence/linux_ci_full_rerun.log) |
| **552 用例** | 默认 CI 单测：**546 PASS + 6 SKIP + 0 FAIL**（6 SKIP 为 harness child-only）；ASan/TSan/UBSan 各 58/58 target、0 marker（0 race / 0 UB） | [P2 完成报告 §4](docs/整合/51_P2完成报告.md) · [单测台账](artifacts/rollback/P2_final_20261202/_meta/evidence/unit_targets_census.tsv) |
| **28 崩溃点** | 25 点 `fork`+`_exit(9)` 真崩 + 3 点等价覆盖，全部有可执行断言与 CI 门禁 | [崩溃矩阵](docs/整合/34_崩溃矩阵与恢复语义.md) · [P0 验证汇总](artifacts/p0_final/SUMMARY.md) |
| **0.63 s RTO** | `kill -9` leader → 新 leader 首次成功 ACK；3 次 630.95 / 507.22 / 667.22 ms，中位 630.95 ms | [性能报告](artifacts/perf/20261201/summary.md) · 口径：WSL2 单机 3 进程、N=3、election_timeout=300ms |

> 口径：Linux/WSL **默认 OFF** 全量 CI，**2026-12-02（P2-0～P2-5c 收口：58 target / 552 例；legacy job 8 target / 35 例）**。
> 历史口径不得与本口径混用：P1-S9 为 65 target / 572 例（[50_P1 报告 §6](docs/整合/50_P1代码拆分完成报告.md)）、
> P0 为 64 target / 567 例（[P0 验证汇总](artifacts/p0_final/SUMMARY.md)）。覆盖率分母同步变化：
> `src/replication` 行覆盖分母 10,032 → **9,317** 行（legacy 移入 `src/legacy/` 后不再计入），门禁仍为 ≥83.7%。
> Windows 侧边界见 [Known issues](#known-issues) 与 [P2 完成报告 §7](docs/整合/51_P2完成报告.md)。

### 5 分钟 demo（WSL2 / Linux）

```bash
# 1) 构建（16 核约 2–5 分钟；Windows 原生只覆盖部分用例，完整链路请在 WSL2 里跑）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)"

# 2) 5 幕演示：启动 3 节点 → SQL 写 → kill follower/leader + 重启追平
#    → 快照 + file:// 归档 + PITR → /readyz /metrics / FENCE 负例
bash scripts/demo/showcase_system.sh --pace 1

# 3) 全功能：在 5 幕之上再加“事务/ABORT/read-your-writes/follower read/apply lag”
#    一条命令跑两套，汇总断言 111 条
bash scripts/demo/showcase_full.sh --ci --out artifacts/demo_full/run1
```

详细参数/产物/排查见 [`scripts/demo/README.md`](scripts/demo/README.md)。

期望看到：

```text
RESULT: PASS  duration=11–12s  断言 84/84
```

- 2026-12-01 连续 3 次 `--ci`：rc=0、result=PASS、83/83 断言、11.7s、无残留进程/目录（[验收记录](artifacts/demo_5min/SUMMARY.md)）。
- 2026-12-08 全功能 `--ci`：两套合计 **111/111 断言**（5 幕 84 + SQL/Raft 专项 27），约 16s，无残留。
- 只想看端到端验证：`bash scripts/linux/verify_pitr.sh`（11–13s、64 条断言）。
- 只想跑最小门禁：`bash scripts/linux/ci.sh --quick`（58 target 单测 + 静态门禁 + format，约 1–2 分钟；full 档另含 ASan/TSan/UBSan/Valgrind/coverage 与 legacy job，耗时取决于构建缓存）。

### 一次写 SQL 的 8 步（核心机制）

以 `INSERT` 为例（只读 SQL 不进 Raft，直接本地执行）：

1. **接入**：`bustub-sql-client` 用 wire v3 发 `SqlRequest`（`client_id/request_id/txn_id/sql`），首次连接先 `kProtocolHello` 协商版本 —— `src/replication/tcp_transport.cpp`。
2. **服务端门面**：`ServeConnection` 解帧 → `ReplicaServer::HandleSql` 判角色与 FENCE（非 leader 直接回 `not_leader`）。
3. **SQL 入口**：`SqlReplicaService::Handle` 按 `BEGIN / COMMIT / ABORT / 普通 DML` 分支，编码成 `SqlCommand`（幂等键 `request_id`）。
4. **提案**：`RaftNode::Propose` 在 `log_append_latch_` 内把条目 append 到内存日志，再交给 `WalWriter`，返回 index。
5. **落盘**：`WalWriter` 用 500 µs 组提交窗口把多条合并成一次 write + fsync（`WALR` 记录 + `WLS1` 段）；**`Append` 返回 true ⇔ 已 fsync**。
6. **复制与提交**：leader 并发 `AppendEntries` 到 follower；多数派 `match_index ≥ index` 且只提交**当前任期**条目 → 推进 `commit_index`。
7. **应用**：`ApplyCommitted` → `StateMachineHost::ApplyBatch` → `SqlCommandStateMachine::Apply`（解码 → `request_id` 去重 → 执行 → 失败 FENCE）。
8. **存储**：`BusTubStorageEngine::ExecuteInTxn / CommitTxn` → BusTub catalog / table heap / B+tree / MVCC。

**`Propose` 返回 `success=true` 的四个条件**（缺一不可）：① 本节点是该 term 的 LEADER；② 该条已进 leader WAL 且已 fsync；③ 多数派 `match_index ≥ 该下标` 且只提交当前任期；④ 返回前状态机已 apply 到该下标。
**所以"成功"= 已提交且 leader 本地已执行，不等于所有 follower 都已 apply。**

### 三个关键取舍

| 取舍 | 选择 | 为什么 |
|---|---|---|
| 复制什么 | 复制 **SQL 命令**，不复制物理页 | BusTub 的 `LogRecovery` 主要 redo table heap，B+tree 索引页没有完整 WAL；只 replay WAL 会"表对、索引不对"。命令级复制让 follower 重执行同一 SQL，索引/catalog 由执行器自然维护；代价是依赖执行确定性。 |
| 一致性范围 | **单 Raft 组 + 静态成员** | 先把单组复制/恢复语义做对做全（28 崩溃点、FENCE、PITR）；多 Raft / 分片 / 动态成员没做。 |
| 归档位置 | 快照/WAL 归档走 **旁路 ObjectStore**，不进写路径 | 归档失败不影响写；PITR 工具离线读归档集合恢复（`file://` 已验证，真实 S3 未验证）。 |

### Known issues

1. **`replica_no_setter_after_start_test` 约 3% 产品竞态（未修）**——实测 3/90 ≈ 3.3%；根因指向运行期 `SetStateMachine` 替换/析构 `StateMachineHost` 与 raft 线程 `ApplyBatch` 并发；CI 用最多 3 次尝试隔离（`scripts/linux/ci.sh` 的 `FLAKY_TARGETS` / `FLAKY_ATTEMPTS=3`）。**TSan 0 只代表没检测到数据竞争，不代表没有逻辑竞态**。证据：[P1-4 报告](artifacts/p1_4/REPORT.md)。
2. **Windows 侧边界（非全绿）**——P2 收口实测 Windows 58 target：501 例 = **443 PASS / 57 SKIP / 1 平台边界失败**（`recovery_e2e_test` 的 PITR 进程级 e2e：MinGW `std::system()` 无法启动带引号的绝对可执行路径，属测试 harness 平台限制，非 P2 引入）；另有 8 个 target 在 Windows 整文件 POSIX-only（0 用例）；Windows 不跑 sanitizer / Valgrind / coverage / p4-p5 演练。另：`snapshot_state_test` 曾 1 次因 Windows 临时目录 rename `Permission denied` 偶发失败（clean 复跑 10/10 PASS），属环境时序而非代码缺陷。证据：[P2 完成报告 §7](docs/整合/51_P2完成报告.md) · [Windows 证据](artifacts/rollback/P2_final_20261202/_meta/evidence/windows/) · 历史 [50_P1 报告 §8](docs/整合/50_P1代码拆分完成报告.md)。
3. **真实 S3/MinIO 运行时未验证**——有 `ObjectStore` 抽象与 S3 适配编译开关（`BUSTUB_ENABLE_S3` 默认 OFF）；ON 路径只做过本地 S3 mock 与 aws-sdk 编译验证，MinIO docker e2e 脚本未实际执行，凭据链/Multipart 未验证；归档 e2e 走 `file://`。证据：[29_S3真实适配](docs/整合/29_Phase7_P3_S3真实适配.md) · [37 未完成项](docs/整合/37_未完成项优先级与执行计划.md)。
4. **legacy 35 例的覆盖面（P2-4 翻 OFF 后口径变化）**——默认构建 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 后，8 个 legacy target / 35 例从默认 `TARGETS` 移出，由 full 档 `scripts/linux/ci_legacy.sh`（ON）覆盖；它们**不再进 ASan/TSan/UBSan/Valgrind/coverage**。`wal_file_test` 未拆分（9 例中 8 例是生产 `WalFile` 测试），随之只在 legacy job 跑。历史 format ratchet 欠账已由 P2-0/P2-5b 清零（`format_check` 现全绿）。证据：[P2-4 报告 §9](artifacts/rollback/P2_4_20261202/REPORT.md) · [P2 完成报告 §9](docs/整合/51_P2完成报告.md)。

> 更多边界与"不能声称"清单：[37_未完成项](docs/整合/37_未完成项优先级与执行计划.md) §10、[35_方向一正确性硬化完成报告](docs/整合/35_方向一正确性硬化完成报告.md) §7。

## 继续读

| 你有多少时间 | 去哪 |
|---|---|
| 3 分钟 | 本文档「3 分钟看懂」+ 上面 4 个证据数字 |
| 10 分钟 | [docs/代码阅读地图.md](docs/代码阅读地图.md)：按数据流的写主链 + P1 拆分后"旧文件→新文件"去向表 + 大文件分段读法 + legacy 清单（`replicated_wal` 不用读） |
| 30 分钟 | [HOW_TO_RUN.md](HOW_TO_RUN.md) 跑通 → [41_数据流图](docs/整合/41_文件结构与数据流图.md) → [32_SLO契约](docs/整合/32_系统SLO与一致性契约.md) |
| 想看拆分过程 | [50_P1代码拆分完成报告](docs/整合/50_P1代码拆分完成报告.md)：`tcp_transport.cpp` 2777→793、`raft_node.cpp` 2167→421 的逐文件证据与门禁 |
| 想看结构清理 | [51_P2完成报告](docs/整合/51_P2完成报告.md)：测试钩子/probe/`Status`/legacy 翻 OFF/format+shape+naming+C1 门禁，与 **58 target / 552 例**终验口径 |
| 面试准备 | [面试问题清单](docs/interview/项目完成版-面试问题清单.md) · [当前简历口径](面试资料/07_项目与面试口播/00_当前简历口径_2026-11-29.md)（**数字以本文档口径为准**） |

### 大文件分段 + legacy 不用读（读代码前 3 分钟）

P1（2026-12-02）已把两个巨型 `.cpp` 按职责拆开（`tcp_transport.cpp` 2,777→**793**、`raft_node.cpp` 2,167→**421**，头文件零 diff），主链现在最长的单文件是 `wire_codec.cpp` 876 行。下面 4 类文件仍需按入口跳读，**不要从头顺读**。行号与完整版见 [代码阅读地图](docs/代码阅读地图.md) §0（旧→新文件去向表）。

| 文件（约） | 怎么读 | 不要做什么 |
|---|---|---|
| `src/replication/wire_codec.cpp`（876 行）+ `socket_posix.cpp`/`socket_win32.cpp` | 先看帧头 `WriteFrame` / `ReadFrame`，再按消息类型跳 42 组 `Encode*/Decode*`；平台 socket 只看当前平台那份 | 不要从头读到尾（编解码是重复结构） |
| `src/replication/replica_server.cpp`（642）+ `replica_server_serve.cpp`（410） | 生命周期 `Start`/`Stop` 一段；连接分发 `ServeLoop`/`ServeConnection` 一段；`HandleSql` 一段 | 不要把服务端当客户端读 |
| `src/replication/raft_node.cpp`（421 行） | 只剩装配/访问器/观测/配置/纯函数；写路径按职责去 `raft_replication.cpp`（`Propose`/`AppendEntries`）、`raft_apply.cpp`（`ApplyCommitted`）、`raft_recovery.cpp`（`RecoverFromWal`）、`raft_election.cpp`（`StartElection`/`RaftLoop`）；锁序先读 `src/include/replication/raft_node.h` | 不要在 `raft_node.cpp` 里找 `Propose`；不要跳过头文件里的锁序契约 |
| `src/bustub_replica/sql_state_machine.cpp`（约 920 行） | 只读两段：构造/FENCE/去重（前半）+ 事务/`Apply`（到 `Apply` 函数结束） | `Serialize` 起是快照序列化/反序列化（含历史格式兼容），主链不经过 |
| `src/legacy/replication/replicated_wal.cpp`（约 1.2k 行；P2-4 移入 `legacy/`） | **legacy harness，不用读**：`[[deprecated]]`、test-only、不在生产库；默认构建 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 不编译（legacy job 见 `scripts/linux/ci_legacy.sh`） | 不要把它当生产复制/WAL；生产是 `RaftNode` + `TcpTransport`（客户端）+ `WalWriter`（500 µs 组提交） |

---

## 上游 BusTub 原始 README（课程内容，原样保留）

> 本仓库是在 CMU 15-445/645 的 BusTub 课程代码上做的个人改造，上游原文（含学术诚信警告）保留如下。

<!-- 从这里开始是原 README.md 第 1–117 行，逐字保留 -->

<img src="logo/bustub-whiteborder.svg" alt="BusTub Logo" height="200">

-----------------

[![Build Status](https://github.com/cmu-db/bustub/actions/workflows/cmake.yml/badge.svg)](https://github.com/cmu-db/bustub/actions/workflows/cmake.yml)

BusTub is a relational database management system built at [Carnegie Mellon University](https://db.cs.cmu.edu) for the [Introduction to Database Systems](https://15445.courses.cs.cmu.edu) (15-445/645) course. This system was developed for educational purposes and should not be used in production environments.

BusTub supports basic SQL and comes with an interactive shell. You can get it running after finishing all the course projects.

<img src="logo/sql.png" alt="BusTub SQL" width="400">

**WARNING: IF YOU ARE A STUDENT IN THE CLASS, DO NOT DIRECTLY FORK THIS REPO. DO NOT PUSH PROJECT SOLUTIONS PUBLICLY. THIS IS AN ACADEMIC INTEGRITY VIOLATION AND CAN LEAD TO GETTING YOUR DEGREE REVOKED, EVEN AFTER YOU GRADUATE.**

We make the autograder for each assignment available to non-CMU students on Gradescope after their due date for CMU students. In exchange for making this available to the public, we ask that you do not make your project implementations public on GitHub or other source code repositories. Please read the course FAQ on how to use the autograder on Gradescope. Run `python3 gradescope_sign.py` to sign an agreement before submitting to the autograder.

**WARNING: IF YOU ARE A STUDENT OUTSIDE CMU, DO NOT MAKE YOUR SOLUTION PUBLICLY AVAILABLE, AND DO SUBMIT YOUR OWN WORK. OTHERWISE, YOU WILL BE BANNED FROM USING THE AUTOGRADER.** Thank you for creating a fair learning environment.

## Cloning this Repository

The following instructions are adapted from the GitHub documentation on [duplicating a repository](https://docs.github.com/en/github/creating-cloning-and-archiving-repositories/creating-a-repository-on-github/duplicating-a-repository). The procedure below walks you through creating a private BusTub repository that you can use for development.

1. [Create a new repository](https://github.com/new) under your account. Pick a name (e.g. `bustub-private`) and select **Private** for the repository visibility level.
2. On your development machine, create a bare clone of the public BusTub repository:
   ```console
   $ git clone --bare https://github.com/cmu-db/bustub.git bustub-public
   ```
3. Next, [mirror](https://git-scm.com/docs/git-push#Documentation/git-push.txt---mirror) the public BusTub repository to your own private BusTub repository. Suppose your GitHub name is `student` and your repository name is `bustub-private`. The procedure for mirroring the repository is then:
   ```console
   $ cd bustub-public
   
   # If you pull / push over HTTPS
   $ git push https://github.com/student/bustub-private.git master

   # If you pull / push over SSH
   $ git push git@github.com:student/bustub-private.git master
   ```
   This copies everything in the public BusTub repository to your own private repository. You can now delete your local clone of the public repository:
   ```console
   $ cd ..
   $ rm -rf bustub-public
   ```
4. Clone your private repository to your development machine:
   ```console
   # If you pull / push over HTTPS
   $ git clone https://github.com/student/bustub-private.git

   # If you pull / push over SSH
   $ git clone git@github.com:student/bustub-private.git
   ```
5. Add the public BusTub repository as a second remote. This allows you to retrieve changes from the CMU-DB repository and merge them with your solution throughout the semester:
   ```console
   $ git remote add public https://github.com/cmu-db/bustub.git
   ```
   You can verify that the remote was added with the following command:
   ```console
   $ git remote -v
   origin	https://github.com/student/bustub-private.git (fetch)
   origin	https://github.com/student/bustub-private.git (push)
   public	https://github.com/cmu-db/bustub.git (fetch)
   public	https://github.com/cmu-db/bustub.git (push)
   ```
6. You can now pull in changes from the public BusTub repository as needed with:
   ```console
   $ git pull public master
   ```
7. **Disable GitHub Actions** from the project settings of your private repository; otherwise, you may run out of GitHub Actions quota.
   ```
   Settings > Actions > General > Actions permissions > Disable actions.
   ```

We suggest working on your projects in separate branches. If you do not understand how Git branches work, [learn how](https://git-scm.com/book/en/v2/Git-Branching-Basic-Branching-and-Merging). If you fail to do this, you might lose all your work at some point in the semester, and nobody will be able to help you.

## Build

We recommend developing BusTub on Ubuntu 24.04, or macOS (M1/M2/Intel). We do not support any other environments (i.e., do not open issues or come to office hours to debug them). We do not support WSL. The grading environment runs
Ubuntu 24.04.

### Linux (Recommended) / macOS (Development Only)

To ensure that you have the proper packages on your machine, run the following script to automatically install them:

```console
# Linux
$ sudo build_support/packages.sh
# macOS
$ build_support/packages.sh
```

Then run the following commands to build the system:

```console
$ mkdir build
$ cd build
$ cmake ..
$ make
```

If you want to compile the system in debug mode, pass in the following flag to cmake:
Debug mode:

```console
$ cmake -DCMAKE_BUILD_TYPE=Debug ..
$ make -j`nproc`
```
This enables [AddressSanitizer](https://github.com/google/sanitizers) by default.

If you want to use other sanitizers,

```console
$ cmake -DCMAKE_BUILD_TYPE=Debug -DBUSTUB_SANITIZER=thread ..
$ make -j`nproc`
```

There are some differences between macOS and Linux (i.e., mutex behavior) that might cause test cases
to produce different results in different platforms. We recommend students to use a Linux VM for running
test cases and reproducing errors whenever possible.
