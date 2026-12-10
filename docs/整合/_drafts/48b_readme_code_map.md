# 48b · README 重构方案：3 分钟看懂 + 10 分钟读代码

> **性质**：方案文档。**本方案不修改 README、不改代码、不改其他文档**；只给出可直接执行的改法、粘贴块与验收。
> **证据基线**：2026-11-30 P0 收口（`artifacts/p0_final/`）+ 2026-11-30 P1-3/P1-4（`artifacts/p1_4/`）。
> **实跑验证**：2026-12-01 在 WSL2 实测本方案推荐的 demo（`WORK_DIR=/tmp/pitr_check bash scripts/linux/verify_pitr.sh`，不写仓库）：`rc=0`、11 秒、64 条 `PASS`、0 条 `FAIL`，末行与 §1.2 草案逐字一致。
> **目标读者**：作者本人（照做）+ 面试官（最终产物）。验收标准是"新读者 3 分钟内能找到 demo / 证据 / 已知问题"。
> **路径约定**：本文档内所有仓库路径用代码格式（`src/...`、`artifacts/...`），避免 `docs/整合/_drafts/` 下的相对链接被 `scripts/lint_docs.py` 误判；粘贴到 README 时再转成链接（语法见 §1.2 草案）。

**一句话结论**：现有根 `README.md` 是 117 行上游 BusTub 原文，**没有一句本项目内容**。不要重写整篇——在文件最前面插入「3 分钟看懂」块（这是什么 / 架构 / 3 个数字 / 5 分钟 demo / 8 步 / 取舍 / Known issues）+「一页代码阅读地图」+「继续读」，再把上游原文原样下移。新增 ≤ 260 行，第一屏 40 行内解决"是什么、凭什么信、怎么跑、边界在哪"。

---

## 0. 现状与目标

### 0.1 现状盘点（2026-12-01 实测）

| 文件/目录 | 体量 | 现状 | 问题 |
|---|---|---|---|
| `README.md` | 117 行 / 5.9 KB | 上游 BusTub 原文：logo、CMU 课程说明、学术诚信警告、克隆步骤、Linux/macOS 构建 | ①第一屏看不出本项目做了什么；②第 5 行 badge 指向 `cmu-db/bustub` 的 CI，**容易被误认为本项目 CI**；③没有任何证据入口 |
| `HOW_TO_RUN.md` | 402 行 | WSL 实操：环境检查 → 编译 → 14 个复制层测试 → 多进程 demo → SQL shell | 内容准确但太长，不适合"3 分钟"；README 目前没有指向它 |
| `docs/README.md` | 54 行 | `docs/` 索引，2026-11-25 口径 | 未收录 `docs/整合/36–46`；没有"系统总体结构 / 数据流 / 证据"入口 |
| `docs/整合/` | 46 篇 | 36 系统总体结构、41 文件结构与数据流图、32 SLO 契约、34 崩溃矩阵、37 未完成项…… | 都是"深文档"；缺一个"3 分钟入口"把读者送进去 |
| `artifacts/` | 20+ 组 | CI 全量日志、崩溃矩阵、PITR、Windows、覆盖率证据齐全 | README 没有指针，读者不知道证据在哪 |
| 仓库 VCS | 无 `.git` | 工作区不是 git 仓库（P1-4 报告 §1.1 已记录） | 改 README 前必须手工备份，不能用 `git diff` 审计 |

### 0.2 三个必须在第一屏解决的问题

1. **不知道这是什么**：只有 BusTub 课程说明，读者默认这是课程作业。
2. **不知道证据在哪**：567 例、28 个崩溃点、84.9% 覆盖率都在 `artifacts/`，README 不提就等于没有。
3. **不知道边界**：要么被当成"生产级"，要么被当成"没做完的课设"——两者都会被追问穿。必须主动写 Known issues。

### 0.3 设计原则（改 README 时逐条对照）

| # | 原则 | 落到哪里 |
|---|---|---|
| P1 | 第一屏只放"能改变判断"的信息：定位 / 图 / 3 个数字 / demo / 边界 | §1.2 草案（第一屏 ≤ 40 行） |
| P2 | 每个数字必须能点到 artifact（来源 + 命令 + 日期三件套） | §4 证据索引表；草案里每个数字带链接 |
| P3 | 3 分钟段只回答 5 个核心问题（是什么 / 凭什么信 / 怎么跑 / 怎么写进去 / 边界在哪），不解释实现细节 | §2 大纲，总字数 ≤ 700 |
| P4 | 10 分钟段按**数据流**排序，不按目录排序 | §3 代码地图，8 行 |
| P5 | 只增不删：上游原文原样下移，保留学术诚信警告 | §1.2 草案末尾 `---` + 原 117 行 |

### 0.4 本方案交付物

| 交付 | 位置 |
|---|---|
| README 顶部块（可直接粘贴，含「3 分钟看懂」框架） | §1.2 |
| 「3 分钟看懂」核心正文（8 步 + 三个取舍，可直接粘贴） | §2.2 |
| 「一页代码阅读地图」（可直接粘贴） | §3.7 |
| 证据索引表（可直接粘贴） | §4.1 |
| 5 个面试问题 → README 段落映射 | §5 |
| 链接检查清单（含 4 个必须避开的假链接） | §6 |
| 改 README 的 9 步 + 10 条验收 | §7 |

---

## 1. README 顶部结构

### 1.1 骨架与行预算

```text
# BusTub + Raft 复制层（个人改造版）              ← 标题
> 一句话定位 + "不是生产级"                        ← ≤4 行
## 3 分钟看懂                                     ← 核心区，合计 ≤100 行
### 这是什么 / 不是什么                            ← 3 句（§1.2 内）
### 架构（30 秒）                                  ← mermaid 8 节点 + 主链/支路各 1 行 + 2 链接
### 3 个证据数字                                   ← 3 行表（数字 / 含义 / 证据）
### 5 分钟 demo                                    ← 2 条命令 + 期望末行 + 排查 + Windows 说明
### 一次写 SQL 的 8 步                              ← 8 条编号 + 四条件（§2.2 粘贴）
### 三个关键取舍                                   ← 3 行表（§2.2 粘贴）
### Known issues                                  ← 4 条（编号 + 一句结论 + 证据链接）
## 一页代码阅读地图                               ← 8 行主表 + 刷新命令 + 三遍法 + 旁路 + 3 提示（§3.7 粘贴）
## 继续读                                          ← 3/10/30 分钟三条路径表
---
## 上游 BusTub 原始 README（课程内容，原样保留）  ← 原 117 行逐字不动
```

新增总量约 90 行（不含 §2.2 的 8 步/取舍与 §3.7 的代码地图）。**第一屏（约 40 行）必须已经包含：定位、这是什么、架构缩略、3 个数字、demo 入口。**

### 1.2 可粘贴草案（顶部块）

> 用法：整块粘贴到 `README.md` 第 1 行之前。块内有两处 `<!-- ↓ 在此插入... -->` 注释占位，分别用 §2.2、§3.7 的内容替换（S2/S3 步）。块内 `~~~` 围栏在 GitHub 上等价于 ```，可直接用。

```markdown
# BusTub + Raft 复制层（个人改造版）

> **一句话**：在 CMU BusTub 单机存储引擎上补了 **Raft 复制 + SQL 命令复制 + WAL/快照恢复 + 归档/PITR**，用 **28 个崩溃点、64 个 CI target、3 节点真实进程**验证边界。
> **不是**生产级数据库：单 Raft 组、静态成员、无 TLS、真实 S3 未验证（见 [Known issues](#known-issues)）。

## 3 分钟看懂

### 这是什么 / 不是什么

底座是 CMU BusTub（缓冲池 / B+ 树 / MVCC / WAL / 执行器都在），本项目在它上面补了三层：
**Raft 复制层**（选举、日志复制、commit、ReadIndex/lease）、**SQL 命令复制层**（事务命令进 Raft 日志，exactly-once）、**恢复与归档层**（WAL / HardState / 快照 / PITR / ObjectStore）。
**不是**：不是多 Raft / 分片、不是动态成员变更、不是真实 S3、不是生产级数据库。

### 架构（30 秒）

~~~mermaid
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
~~~

**主链**：SQL → `SqlCommand` → Raft 日志 → WAL（fsync）→ 多数派 commit → apply → BusTub。
**三条支路**：快照（`snap-N` + 64 KB 分块安装）、恢复（快照 + WAL + HST1）、归档/PITR（ObjectStore + `bustub-pitr`）。

完整数据流图与文件分层：[docs/整合/41_文件结构与数据流图.md](docs/整合/41_文件结构与数据流图.md)；
系统结构（分层/线程/锁/启动顺序）：[docs/整合/36_系统总体结构.md](docs/整合/36_系统总体结构.md)。

### 3 个证据数字（截至 2026-11-30，P0 收口）

| 数字 | 含义 | 证据 |
|---|---|---|
| **567 例 / 64 target / 0 失败** | Linux/WSL 全量 CI（561 PASS + 6 SKIP，exit 0，28m17s） | [P0 验证汇总](artifacts/p0_final/SUMMARY.md) · [CI 日志](artifacts/p0_final/logs/wsl_ci_full.log) |
| **28 个崩溃点** | 25 点 `fork`+`_exit(9)` 真崩 + 3 点等价覆盖，全部有可执行断言与 CI 门禁 | [崩溃矩阵](docs/整合/34_崩溃矩阵与恢复语义.md) |
| **84.9% 行覆盖** | `src/replication`（8534/10050，门禁 ≥83.7%）；新增 8 文件 89.3%（门禁 ≥80%） | [覆盖率报告](artifacts/ci/p7_p4c/coverage_before_after.md) |

> 另：Windows 64/64 target 构建 0 error，514 例 = 454 PASS / 0 FAIL / 60 SKIP（2 轮一致）；
> PITR e2e（index / time / 重启 Query / 2 个 FENCE 负例）全 PASS，64 条断言 0 失败。

### 5 分钟 demo（WSL2 / Linux）

~~~bash
# 1) 构建（16 核约 2–5 分钟）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)"

# 2) 一条命令跑完：3 节点真实 SQL 集群 → 写入 → 快照 → file:// 归档
#    → PITR(index/time) → 重启 Query → 严格 FENCE 负例
bash scripts/linux/verify_pitr.sh
~~~

期望最后一行：

~~~text
[verify_pitr] RESULT: PASS（3 节点写入→快照→file:// 对象存储归档→备份恢复/PITR index+PITR time→重启 Query→C4 FENCE 负例）
~~~

- 约 11 秒（2026-12-01 实测：rc=0、64 条断言全 PASS、末行与上面一致）；现场默认写到 `artifacts/p0_6/verify_pitr`，加 `--keep` 保留、加 `--work-dir /tmp/xxx` 不写仓库。
- 想看"过程"而不是 PASS：`bash scripts/linux/showcase.sh --scenario`（3 节点 `replicationd` + 报告 `artifacts/showcase/report.md`）。
- **Windows 原生只覆盖部分用例**（POSIX-only 用例编译掉），完整链路请在 WSL2 里跑。

<!-- ↓ 在此插入「### 一次写 SQL 的 8 步」+「### 三个关键取舍」：内容见本方案 §2.2 ↓ -->

### Known issues

1. **`replica_no_setter_after_start_test` 约 3% 产品竞态（未修）**——实测 3/90 ≈ 3.3%；根因指向运行期 `SetStateMachine` 替换/析构 `StateMachineHost` 与 raft 线程 `ApplyBatch` 并发；测试侧无法消除，CI 用 3 次重试隔离（`scripts/linux/ci.sh` 的 `FLAKY_TARGETS`）。**TSan 0 只代表没检测到数据竞争，不代表没有逻辑竞态**。证据：[P1-4 报告](artifacts/p1_4/REPORT.md)。
2. **Windows 有 60 例 SKIP**——514 例 = 454 PASS / 0 FAIL / 60 SKIP；另有 8 个 target 整文件 POSIX-only（0 用例）；Windows 不跑 sanitizer / Valgrind / coverage / PITR e2e。证据：[win_tests](artifacts/p0_final/win_tests/)。
3. **S3 未做运行时验证**——有 `ObjectStore` 抽象与 S3 适配编译开关（默认 OFF），真实 S3/MinIO 的凭据链、Multipart、运行时均未验证（P1-2 未开始）；归档 e2e 走 `file://`。证据：[29_S3真实适配](docs/整合/29_Phase7_P3_S3真实适配.md)。
4. **P1 之后未重跑全量 CI**——最新全量（ASan/TSan/UBSan/Valgrind/coverage）是 P0 收口时（64 target / 567 例）；P1-3/P1-4 之后只跑过 `ci.sh --quick`（当前 `TARGETS` 已 65 个）。证据：[P1-4 报告 §6 R4](artifacts/p1_4/REPORT.md)。

> 更多边界与"不能声称"清单：[37_未完成项](docs/整合/37_未完成项优先级与执行计划.md) §10、[35_方向一完成报告](docs/整合/35_方向一正确性硬化完成报告.md) §7。

<!-- ↓ 在此插入「## 一页代码阅读地图」：内容见本方案 §3.7 ↓ -->

## 继续读

| 你有多少时间 | 去哪 |
|---|---|
| 3 分钟 | 本文档「3 分钟看懂」+ 上面 3 个数字 |
| 10 分钟 | 本文档「一页代码阅读地图」（8 个文件按数据流排序） |
| 30 分钟 | [HOW_TO_RUN.md](HOW_TO_RUN.md) 跑通 → [41_数据流图](docs/整合/41_文件结构与数据流图.md) → [32_SLO契约](docs/整合/32_系统SLO与一致性契约.md) |
| 面试准备 | [面试问题清单](docs/interview/项目完成版-面试问题清单.md) · [当前简历口径](面试资料/03_题库与模拟面试/00_当前简历口径_2026-11-29.md)（**数字以本文档 P0 口径为准**） |

---

## 上游 BusTub 原始 README（课程内容，原样保留）

> 本仓库是在 CMU 15-445/645 的 BusTub 课程代码上做的个人改造，上游原文（含学术诚信警告）保留如下。

<!-- 从这里开始是原 README.md 第 1–117 行，逐字不动 -->
```

### 1.3 草案中每个数字的来源（粘贴前逐行核对）

| 草案数字 | 权威来源 | 复核方法（我已实测） | 备注 |
|---|---|---|---|
| 567 例 / 64 target / 0 失败 | `artifacts/p0_final/logs/ci_aggregate.json` + `logs/wsl_ci_full.log` | `json` 的 `base.totals` = `{targets:64, ran:567, passed:561, failed:0, skipped:6}`；asan/tsan/ubsan/cov 五套一致 | 2026-12-01 复核通过 |
| 28 个崩溃点（25 真崩 + 3 等价） | `docs/整合/34` + `ci` 日志行 `crash matrix gate ok (28 pts: 25 real + 3 eq)` | `grep "28 pts" artifacts/p0_final/logs/wsl_ci_full.log` | 门禁脚本 `scripts/linux/ci.sh` 静态校验 |
| 84.9%（8534/10050）、89.3%（3407/3815） | `wsl_ci_full.log` 末段 `coverage` 行 | `grep "^coverage " artifacts/p0_final/logs/wsl_ci_full.log` | 门禁常量：`COV_LINE_GATE=83.7`、`COV_NEW_FILE_GATE=80.0` |
| 514 例 = 454 PASS / 0 FAIL / 60 SKIP | `artifacts/p0_final/win_tests_run2/*.xml`（64 份） | 解析 XML：`tests=514, passed=454, failed=0, skipped=60` | 2026-12-01 复核通过 |
| 约 11 秒（PITR demo） | 2026-12-01 实跑：`WORK_DIR=/tmp/pitr_check bash scripts/linux/verify_pitr.sh` | **已实跑**：`rc=0`、`elapsed=11s`、64 条 `PASS`、0 条 `FAIL`、末行 `RESULT: PASS` 与草案逐字一致 | 命令可在 WSL2 直接复制执行 |
| 当前 `TARGETS` 65 个 | `scripts/linux/ci.sh` 的 `TARGETS=(...)` | 解析数组：65 项，含 `archive_metrics_test` | 全量 CI 记录是 64，故草案写"64 target + 当前 65" |

### 1.4 不要放进顶部的东西

| 不要写 | 原因 | 替代做法 |
|---|---|---|
| 上游 badge（`github.com/cmu-db/bustub/actions/...`） | 会被误认为本项目 CI 证据 | 移到"上游原文"段内保留 |
| 46 篇文档的清单 | 第一屏信息过载 | 只给 3 条路径（§1.2「继续读」表） |
| "生产级 / 高可用 / 全绿 / 支持 S3" | 与证据不符，一问就穿 | 见 §8 措辞红线 |
| 控制台大截图 | 拖慢首屏、且截图无法验证 | 放到 `docs/展示载体-实时控制台.md` 链接 |
| 长篇实现细节 | 属于"10 分钟段" | 放 §2.2 的 8 步 |

---

## 2. 「3 分钟看懂」正文大纲

### 2.1 大纲与字数预算

这些小节都挂在 README 的 `## 3 分钟看懂` 之下（顺序：这是什么 → 架构 → 数字 → demo → 8 步 → 取舍 → Known issues）。
第 1–4、7 节的正文已在 §1.2 草案里；第 5、6 节的正文在 §2.2。

| # | 小节 | 回答的问题 | 写法 | 字数 | 时长 | 冷读验收（读者能说出） |
|---|---|---|---:|---:|---:|---|
| 1 | 这是什么 / 不是什么（§1.2） | 和原始 BusTub 什么关系 | 3 句：底座 + 补的三层 + 一个"不是" | 80 | 20s | "BusTub 上补了复制/恢复/归档三层，不是生产级" |
| 2 | 架构（一张图）（§1.2） | 一次请求经过谁 | mermaid 8 节点 + 主链 1 行 + 支路 1 行 | 60 | 40s | 能指出 Raft / WAL / 状态机三处 |
| 3 | 3 个证据数字（§1.2） | 凭什么信 | 3 行表，每行"数字/含义/证据" | 50 | 30s | 能复述 1 个数字 + 其 artifact 路径 |
| 4 | 5 分钟 demo（§1.2） | 能不能自己跑 | 2 条命令 + 期望末行 + 失败排查 | 60 | 40s | 能直接复制命令、不追问 |
| 5 | 一次写 SQL 的 8 步（§2.2） | 核心机制 | 8 条编号，每条 ≤25 字 + 文件锚点 | 200 | 40s | 能说出"先 fsync 再多数派再 apply" |
| 6 | 三个关键取舍（§2.2） | 为什么这样设计 | 3 行表：复制什么 / 一致性范围 / 归档位置 | 120 | 20s | 能说出"为什么不是物理页复制" |
| 7 | Known issues（§1.2） | 边界在哪 | 4 条 + 1 行"更多边界" | 150 | 20s | 能说出 ≥2 条已知问题 |
| | **合计** | | | **≈720 字** | **≈3 分钟** | 不含点开链接的时间 |

### 2.2 可直接粘贴的正文（第 5、6 节）

> 这两节插在 `### 5 分钟 demo` 之后、`### Known issues` 之前（§1.2 草案里已留注释占位）。

```markdown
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
```

### 2.3 写法细则（写完逐条对照）

1. 每段**首句直接给结论**，不要"本项目是一个非常优秀的……"式铺垫。
2. 文件名一律给相对路径（`src/replication/raft_node.cpp`），不写"raft 那个文件"。
3. 行号只在代码地图里给**一个主锚点**；正文不提行号（会漂）。
4. 表格不超过 4 列；每行不超过 60 字。
5. 每段链接不超过 3 个，且只链"证据"和"继续读"，不链目录。
6. 数字后必须紧跟"边界"（例："0 失败（Linux/WSL，64 target，6 SKIP 为 harness child-only）"）。
7. 中文为主，术语保留英文原词（`Propose`、`fsync`、`commit_index`），不要翻译成"提议/刷盘/提交下标"造成对不上代码。

### 2.4 3 分钟计时自测

用 §7.3 的表格做冷读记录：让 1 位同学（或隔天的自己）从打开 README 开始计时，记录"找到 demo 命令""找到证据路径""说出 ≥3 条 Known issues"三个时间点。**任一超过 180 秒即不通过**，回到 §2.1 删字。

---

## 3. 一页代码阅读地图

> **2026-12-02 锚点刷新（P1-S8/S9）**：P1 已把 `tcp_transport.cpp`（2,777→793）与 `raft_node.cpp`（2,167→421）
> 按职责拆成 `wire_codec.cpp` / `replica_server*.cpp` / `raft_*.cpp`，两个头文件零 diff。
> 本节 §3.1 / §3.2 / §3.4 / §3.5 的「文件 + token」已同步为新结构；历史版本（2026-12-01 的旧行号）见
> [`docs/整合/49_代码可读性重构计划.md`](../49_代码可读性重构计划.md) 与 `artifacts/rollback/P1_S*`。
> 当前权威版阅读地图：[`docs/代码阅读地图.md`](../../代码阅读地图.md)（§0 有旧→新文件去向表）。

### 3.1 主表（按数据流排序，不按目录排序）

> 行号锚点采集于 **2026-12-02（P1 收尾后）**；**代码改动后以当前文件为准**，刷新命令见 §3.2。文件行数也在表内，方便判断"该读多少"。

| # | 数据流位置 | 文件（行数） | 关键函数 / 锚点 | 读完要能回答 | 分钟 |
|---|---|---|---|---|---:|
| 1 | 接入 | `src/replication/wire_codec.cpp`（876）+ `socket_posix.cpp`（104）/`socket_win32.cpp`（112）+ `tcp_transport.cpp`（793） | 帧：`WriteFrame@152`、`ReadFrame@167`、`kMagic@48`；socket：`SendAll@37`；客户端：`TcpTransport::Connect@244`、`Propose@361`、`SqlQuery@623` | 一条 SQL 怎么从 socket 变成请求对象？为什么每连接一个线程？ | 2 |
| 2 | 服务端门面 | `src/replication/replica_server.cpp`（642）+ `replica_server_serve.cpp`（410） | `ReplicaServer::Start@136`、`Stop@189`、`HandleSql@333`；`ServeLoop@96`、`ServeConnection@143`、`Apply@92`（转发 `RaftNode::AppendEntries`） | leader/follower 判断、FENCE 判断、`sql_handler_` 转发在哪？ | 1 |
| 3 | SQL 入口 | `src/bustub_replica/sql_replica_service.cpp`（347）+ `sql_command.cpp` | `SqlReplicaService::Handle@67`、`Finish@52`；`SqlCommand::Encode@62` / `Decode@90` | BEGIN / COMMIT / 普通 DML 各走哪条分支？幂等键是什么？ | 2 |
| 4 | 共识提案 | `src/replication/raft_replication.cpp`（550）+ `raft_read.cpp`（190） | `RaftNode::Propose@394`、`ReplicateOnce@275`、`AppendEntries@68`、`AdvanceCommitLocked@51`；读路径 `Query@36`（`raft_read.cpp`） | 返回 success 的四个条件分别在哪几行？ | 2 |
| 5 | WAL | `src/replication/wal_writer.cpp`（477）+ `wal_log.cpp`（800） | `WalWriter::Start@38`、`Append@116`、`AppendBatch@120`、组提交窗口 `kGroupCommitWindowUs@29`；`WalLog::Append@454`、`AppendBatch@458`、`Rotate@500`、`Recover@514`；格式 `wal_record.cpp`（`WALR`）、段头 `WLS1` | 组提交怎么合批？fsync 在哪一步？重启怎么校验段链？ | 2 |
| 6 | 提交 → 应用 | `src/replication/raft_apply.cpp`（120） | `RaftNode::ApplyCommitted@37` | `commit_index` 到 `last_applied` 的推进条件？apply 失败为什么不回滚 Raft？ | 1 |
| 7 | 状态机 | `src/replication/state_machine_host.cpp`（60）+ `src/bustub_replica/sql_state_machine.cpp`（923） | `StateMachineHost::ApplyBatch@11`（host `latch_`）；`SqlCommandStateMachine::Apply@357`（Decode → `RecordCommandLocked@104` → `executed_requests_` 去重 → 事务分支 → 失败 `FenceLocked@118`）、`ExecuteLocked@94`、`BeginTxnLocked@254`、`CommitTxnLocked@269` | follower 重放怎么保证幂等？apply 失败为什么 FENCE？ | 2 |
| 8 | 存储 | `src/bustub_replica/bus_tub_storage_engine.cpp`（433） | `ExecuteInTxn@86`、`BeginTxn@101`、`CommitTxn@116`；再往下是 BusTub 原版 `src/catalog/`、`src/storage/table/`、`src/storage/index/b_plus_tree`、`src/concurrency/transaction_manager` | SQL 最终落到哪个组件？哪些是 BusTub 原版、哪些是新增适配？ | 2 |

**旁注**：表内文件合计约 8,000 行，但真正要读的函数约 30 个、合计不到 1500 行。**不要顺序通读任何一个新拆分文件**（最长 `wire_codec.cpp` 876 行，见 §3.5）。

### 3.2 行号锚点刷新命令（代码改动后先跑这 3 条）

```bash
# 主链 6 个锚点：P1 后按职责落在 3 个文件（不再都在 raft_node.cpp）
grep -n "RaftNode::Propose\|RaftNode::AppendEntries\|RaftNode::ReplicateOnce" src/replication/raft_replication.cpp
grep -n "RaftNode::ApplyCommitted" src/replication/raft_apply.cpp
grep -n "RaftNode::RecoverFromWal" src/replication/raft_recovery.cpp
grep -n "SqlReplicaService::Handle" src/bustub_replica/sql_replica_service.cpp
grep -n "StateMachineHost::ApplyBatch" src/replication/state_machine_host.cpp
grep -n "SqlCommandStateMachine::Apply(" src/bustub_replica/sql_state_machine.cpp

# 一次刷新全表（输出格式：文件:行号:内容）
grep -n "TcpTransport::SqlQuery\|ReplicaServer::HandleSql\|ReplicaServer::ServeConnection\|WriteFrame\|ReadFrame\|WalWriter::Append\|WalLog::AppendBatch\|BusTubStorageEngine::ExecuteInTxn" \
  src/replication/tcp_transport.cpp src/replication/replica_server.cpp src/replication/replica_server_serve.cpp \
  src/replication/wire_codec.cpp src/replication/wal_writer.cpp src/replication/wal_log.cpp \
  src/bustub_replica/bus_tub_storage_engine.cpp
```

README 里对行号加一句限定：**"行号为 2026-12-02（P1 收尾后）锚点，代码变更后以当前文件为准"**——这一句本身就是"知道行号会漂"的工程素养。

### 3.3 10 分钟三遍法（写进 README，教读者怎么用这张表）

| 遍 | 时间 | 做什么 | 产出 |
|---|---:|---|---|
| 第 1 遍 | 3 min | 只看 8 个文件的**函数签名 + 文件头注释 + 关键注释块**，不追实现 | 知道每个文件负责哪一段 |
| 第 2 遍 | 5 min | 跟一条 `INSERT`：3 → 4 → 5 → 6 → 7 → 8（跳过 1、2 的细节，只看 `HandleSql` 转发） | 能口述"fsync 前失败 vs 后失败分别怎样" |
| 第 3 遍 | 2 min | 读两个测试：`test/recovery/crash_points_test.cpp`（28 崩溃点）、`test/replica/sql_replica_service_test.cpp`（服务层语义） | 知道"正确性是怎么被钉住的" |

### 3.4 旁路地图（不在主链，但 10 分钟内要知道在哪）

| 支路 | 入口 | 关键锚点 | 深文档 |
|---|---|---|---|
| 快照 | `SnapshotService::TakeSnapshot` | `src/replication/snapshot_service.cpp@30` → `StateMachineHost::SerializeToFile@38` → `SnapshotStore`；安装：`ReplicaServer::InstallSnapshotChunk@378`（`replica_server.cpp`） | `docs/整合/41` §2 |
| 恢复 | `RaftNode::RecoverFromWal` | `raft_recovery.cpp@113` → `StateMachineHost::Restore@43` → `WalLog::Recover@514`；HST1：`src/replication/hard_state.cpp` | `docs/整合/34` |
| 归档 / PITR | `ReplicaArchiveService` / `ArchiveCoordinator` | `src/bustub_replica/replica_archive_service.cpp`、`archive_coordinator.cpp` → `ObjectStore` → `tools/bustub-pitr/` | `docs/整合/41` §4、`29_P3` |
| 装配 | `tools/bustub-replica/main.cpp` | `ReplicaBuilder::Build@364` → `ReplicaApp::Start@201` / `Stop@352` / `Run@470` | `docs/整合/36` §9 |
| 可观测 | `HttpServer` + `MetricsRegistry` | `/healthz` `/readyz` `/metrics`（`src/replication/http_server.cpp`、`metrics.cpp`） | `docs/指标说明.md` |

### 3.5 三条"不要在这里迷路"提示（写进 README）

1. **`tcp_transport.cpp` 已从 2,777 行降到 793 行（客户端 RPC + 薄壳）**：wire 编解码在 `wire_codec.cpp`（`WriteFrame@152`/`ReadFrame@167`），服务端 `ReplicaServer` 在 `replica_server.cpp` + `replica_server_serve.cpp`（`ServeConnection@143`），平台 socket 在 `socket_posix.cpp`/`socket_win32.cpp`。按"wire / 客户端 / 服务端"三块跳读，不要顺读。
2. **`raft_node.cpp` 已从 2,167 行降到 421 行，写路径不在里面**：`Propose`→`raft_replication.cpp`、`AppendEntries`→`raft_replication.cpp`、`ApplyCommitted`→`raft_apply.cpp`、`RecoverFromWal`→`raft_recovery.cpp`、`StartElection`/`Vote`/`RaftLoop`→`raft_election.cpp`、`Query`→`raft_read.cpp`、`InstallSnapshot`→`raft_snapshot.cpp`；锁序契约在头文件 `src/include/replication/raft_node.h`（`@529`–`@820` 的锁序注释），比正文更重要。
3. **BusTub 原版代码不是本项目改动**：`src/buffer/`、`src/storage/`、`src/execution/`、`src/optimizer/` 是课程代码。本项目的增量边界 = `src/replication/`（42 个 .cpp + 46 个头文件 + 6 个内部头）+ `src/bustub_replica/`（9 个 .cpp）+ `tools/{bustub-replica,bustub-sql-client,bustub-pitr,raftctl}` + `scripts/` + `test/recovery`（39 个文件）、`test/replica`（27 个文件）。被问"哪部分是你写的"时按这个边界回答；完整改动清单见 `docs/整合/08_项目修改清单_Step1-3.md` 与 `39_P0完成与回滚基线报告.md`（108 文件基线）。

### 3.6 边界声明（避免夸大）

- 行号、函数名会漂；表里只保证"函数存在 + 大致位置"。
- 主表只覆盖**写路径**；读路径（ReadIndex/lease）、快照、归档各给一行入口，细节指向 `docs/整合/36`、`41`。
- 不列 BusTub 课程代码的阅读顺序（那是另一件事，见 `docs/全项目代码阅读顺序-BusTub核心+复制层.md`）。

### 3.7 可粘贴的「一页代码阅读地图」正文

> 把 §3.1 主表 + §3.2 刷新命令 + §3.3 三遍法 + §3.4 旁路表 + §3.5 提示拼成 README 的 `## 一页代码阅读地图` 一节（替换 §1.2 草案里 `## 继续读` 之前的注释占位），开头加一句：
> **"下面按数据流排序，不是按目录排序。行号为 2026-12-01 锚点，代码变更后以当前文件为准。"**

---

## 4. 关键证据索引表

### 4.1 主表（可选：作为 README 的 `## 证据在哪` 一节；至少把前 3 行的路径并进顶部数字表）

| 证据 | 一句话结论 | 主 artifact（相对仓库根） | 复现命令 | 日期 |
|---|---|---|---|---|
| CI 全量 | 64 target / 567 例（561 PASS + 6 SKIP + 0 FAIL）/ exit 0 / 28m17s | `artifacts/p0_final/logs/wsl_ci_full.log`、`wsl_ci_full.rc.txt`、`artifacts/p0_final/SUMMARY.md` | `bash scripts/linux/ci.sh` | 2026-11-30 |
| CI 快速 | 65 target，约 1–3 分钟（P1 后） | `artifacts/p1_4/ci_quick.log`、`.rc.txt` | `bash scripts/linux/ci.sh --quick` | 2026-11-30 |
| 崩溃矩阵 | 28 点（25 真崩 + 3 等价），CI 门禁固化 | `docs/整合/34_崩溃矩阵与恢复语义.md`、`artifacts/ci/dir1_c8/SUMMARY.md`、`artifacts/p0_1_p0_3/REPORT.md` | `./build-linux/test/crash_points_test` | 2026-11-29 |
| PITR | 64 条断言全 PASS（index / time 两种恢复 + 重启 Query + 2 个 FENCE 负例），2026-12-01 实跑 11s | `artifacts/p0_final/logs/verify_pitr.log`、`artifacts/p0_final/verify_pitr_work/`、`artifacts/p0_2_timeline/README.md` | `bash scripts/linux/verify_pitr.sh` | 2026-12-01 |
| Windows | 64/64 target 构建 0 error；514 例 = 454 PASS / 0 FAIL / 60 SKIP（2 轮一致） | `artifacts/p0_final/win_tests/`、`win_tests_run2/`、`logs/win_build64.log` | `cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build`；冒烟：`powershell -NoProfile -ExecutionPolicy Bypass -File scripts/windows/smoke.ps1` | 2026-11-30 |
| 覆盖率 | `src/replication` 84.9%（8534/10050）≥83.7%；新增 8 文件 89.3%≥80%；门禁 PASS | `artifacts/ci/p7_p4c/coverage_before_after.md`、`artifacts/p0_final/logs/tmp_ci/ci_cov.info`、`build-cov/` | `bash scripts/linux/ci.sh`（full 的 coverage 阶段） | 2026-11-30 |
| flake 治理 | 3 个已知 flake；2 个已修（测试时序），1 个产品竞态未修；`--quick` 0 重试 | `artifacts/p1_4/REPORT.md`、`artifacts/p1_4/summary/flake_matrix.tsv`、`artifacts/p1_4/flake/hang_backtrace/hang.42.log` | `bash artifacts/p1_4/tools/flake_repeat.sh 50 <out> replica_no_setter_after_start_test` | 2026-11-30 |
| 契约 / SLO | 写确认四条件、I1–I14、RPO/RTO 分层、不承诺清单 | `docs/整合/32_系统SLO与一致性契约.md` §3/§9、`docs/整合/35` §7 | —（契约文档） | 2026-11-28 |

### 4.2 证据三件套规则（写 README 时每条证据都要给全）

```text
来源：artifacts/p0_final/SUMMARY.md
命令：bash scripts/linux/ci.sh
日期：2026-11-30
```

缺任一项，面试官就无法自己复核；只有数字没有 artifact = 不可信。

### 4.3 本次方案的独立复核记录（2026-12-01，可直接引用）

| 复核项 | 方法 | 结果 |
|---|---|---|
| Linux 用例总数 | 解析 `artifacts/p0_final/logs/ci_aggregate.json` 的 `base/asan/tsan/ubsan/cov.totals` | 五套一致：`targets=64, ran=567, passed=561, failed=0, skipped=6`；`failures=[]` |
| Windows 用例总数 | 解析 `artifacts/p0_final/win_tests_run2/*.xml`（64 份） | `tests=514, passed=454, failed=0, skipped=60` |
| 覆盖率行 | `grep "^coverage " artifacts/p0_final/logs/wsl_ci_full.log` | `src/replication 84.9% (8534/10050); new-files 89.3% (3407/3815)`；门禁 PASS |
| 崩溃矩阵门禁行 | `grep "crash matrix gate" artifacts/p0_final/logs/wsl_ci_full.log` | `ok (28 pts: 25 real + 3 eq)` |
| CI `TARGETS` 数 | 解析 `scripts/linux/ci.sh` 数组 | 65 项（含 `archive_metrics_test`） |
| **demo 命令可跑** | WSL2 实跑 `WORK_DIR=/tmp/pitr_check bash scripts/linux/verify_pitr.sh`（不写仓库） | `rc=0`、`11s`、64 条 `PASS`、0 `FAIL`、末行 `[verify_pitr] RESULT: PASS（3 节点写入→快照→file:// 对象存储归档→备份恢复/PITR index+PITR time→重启 Query→C4 FENCE 负例）` |

### 4.4 待对账项（写进 README 前必须处理，否则被追问会翻车）

| # | 不一致 | 现状 | 处理建议 |
|---|---|---|---|
| D1 | PITR 断言数 | `SUMMARY.md` 写"64 条断言 0 失败"；2026-12-01 实跑也是 **64 条 PASS**，但 `artifacts/p0_final/logs/verify_pitr.log` 只落了 63 行 `PASS`（历史日志少一行，属该次日志差异） | **以实跑为准**：README 可写"64 条断言"；S4 复跑时把新日志落到 `artifacts/`（如 `--work-dir artifacts/p0_6/verify_pitr_20261201`）再引用 |
| D2 | CI 阶段数 | `SUMMARY.md` 写"19/19 阶段"，日志 summary 实为 22 行（含 `coverage detail`/`coverage gate` 子行） | README 不写阶段数，只写"全量 CI PASS + 64 target/567 例" |
| D3 | target 数 | 全量记录 64；当前 `ci.sh` 已 65（P1-3 加 `archive_metrics_test`） | 已在 Known issues #4 说明；顶部数字仍写 64 并标"截至 2026-11-30" |
| D4 | 旧简历数字 | `面试资料/03_题库与模拟面试/00_当前简历口径_2026-11-29.md` 仍是 18 阶段 / 63 target / 548 例 / 85.1% | README 不引用其数字（草案已注明"以本文档 P0 口径为准"）；该文档需单列任务同步 |

---

## 5. 面试官常见 5 个问题 → README 哪一段回答

| # | 面试官会问 | README 位置 | README 里给的一句话答案 | 深挖去向 |
|---|---|---|---|---|
| Q1 | **这个项目做了什么？和原始 BusTub 差在哪？** | `这是什么 / 不是什么` + `架构（30 秒）` | 底座是 BusTub，上面补了 Raft 复制、SQL 命令复制、恢复/归档三层；不是生产级 | `docs/整合/36_系统总体结构.md` §1–§3 |
| Q2 | **一条写 SQL 怎么走？`Propose` 返回成功意味着什么？** | `一次写 SQL 的 8 步` + 四条件 | 成功 = leader WAL 已 fsync + 多数派已复制 + 已 apply 到本地状态机，四条件缺一不可 | `docs/整合/32` §3；`docs/interview/项目完成版-面试问题清单.md` §2 A |
| Q3 | **为什么复制 SQL 命令，而不是 WAL 记录 / 物理页？** | `三个关键取舍` 第 1 行 | BusTub 的 WAL 不覆盖 B+tree 索引页，物理复制会"表对索引不对"；命令复制由执行器自然维护索引，代价是执行确定性 | `docs/SQL复制MVP实现说明.md`；面试题库 Q2 |
| Q4 | **崩溃后会不会丢数据 / 错恢复？怎么证明？** | `3 个证据数字` + `Known issues` | 磁盘是唯一真相：快照代 + WAL 记录 + HST1 三者校验，失败 FENCE；28 个崩溃点每个都有可执行断言 | `docs/整合/34_崩溃矩阵与恢复语义.md`；`docs/整合/35` |
| Q5 | **没做完的是什么？最大的风险？** | `Known issues` 4 条 | 3% 产品竞态未修（TSan 0 ≠ 逻辑竞态 0）、Windows 60 SKIP、S3 未运行时验证、P1 后未跑全量 | `docs/整合/37` §10；`docs/整合/43` §2 H3 |

**附加（可选第 6 问）**：性能 / 规模怎么样？→ 放在 `三个关键取舍` 的"一致性范围"行 + Known issues：**单组、静态成员、无压测数据**（不写吞吐数字，因为没有可信测量）。

**危险答案提示（写进 README 或至少作者自己记住）**：

- ❌ "成功就是三个节点都写完了" → 实际是"多数派复制 + leader 本地 apply"，follower 可能还没 apply。
- ❌ "有 TSan 0 所以没有并发问题" → 3% 的产品竞态就是逻辑竞态，TSan 测不到。
- ❌ "支持 S3" → 只有编译开关 + 本地/`file://` 验证。

---

## 6. 现有文档链接检查清单

### 6.1 拟写入 README 的链接（2026-12-01 全部实测存在）

| 分组 | 链接（相对仓库根） | 存在 | 口径风险 / 动作 |
|---|---|---|---|
| 运行 | `HOW_TO_RUN.md` | ✅ 402 行 | 无；可作为"30 分钟路径"入口 |
| 文档索引 | `docs/README.md` | ✅ 54 行 | ⚠ 仍是 2026-11-25 口径，未收录 36–46；README 引用它时写"文档索引（部分条目较旧）"，或改链 `docs/整合/00_总纲.md` |
| 资料总纲 | `docs/整合/00_总纲.md` | ✅ 226 行 | 是"资料索引"不是系统介绍；不要当"系统总览"链 |
| 系统结构 | `docs/整合/36_系统总体结构.md` | ✅ | ⚠ 头注"Windows 仍有 5 个平台失败"已过期（P0-3 已修完，现 0 FAIL/60 SKIP）；README 只链它、**不要引用其头注**；doc36 需单列修订 |
| 数据流图 | `docs/整合/41_文件结构与数据流图.md` | ✅ 208 行 | 无；架构图首选来源 |
| SLO 契约 | `docs/整合/32_系统SLO与一致性契约.md` | ✅ | 无；Q2 深挖入口 |
| 崩溃矩阵 | `docs/整合/34_崩溃矩阵与恢复语义.md` | ✅ | 无；Q4 深挖入口 |
| 正确性完成报告 | `docs/整合/35_方向一正确性硬化完成报告.md` | ✅ | 含"不能声称清单"（§7）；Known issues 的补充链接 |
| 未完成项 | `docs/整合/37_未完成项优先级与执行计划.md` | ✅ 597 行 | §10 是 P1 进展（2026-11-30）；Known issues 的补充链接 |
| P0 完成与回滚 | `docs/整合/39_P0完成与回滚基线报告.md` | ✅ | 数字口径的最终依据之一 |
| 覆盖率 | `docs/整合/31_Phase7_P4c_coverage.md` | ✅ | 历史口径（84.9%/90.5% 为 P4c 时点）；README 数字以 P0 final 日志为准 |
| S3 边界 | `docs/整合/29_Phase7_P3_S3真实适配.md` | ✅ | Known issues #3 的证据 |
| 代码导读 | `docs/代码文件导读-功能串联.md` | ✅ | 10 分钟段之后的可选深读 |
| 阅读顺序 | `docs/全项目代码阅读顺序-BusTub核心+复制层.md`、`docs/代码阅读顺序-从零复盘.md` | ✅ | 可选深读；不要放第一屏 |
| 时序图 | `docs/时序图-Raft操作代码级.md`、`docs/时序图-Raft操作代码级-渲染版.md` | ✅ | 可选深读 |
| 指标 | `docs/指标说明.md` | ✅ | 可观测支路 |
| 跨平台 | `docs/跨平台运行验证-Windows与Linux.md` | ✅ | ⚠ 写于 2026-11-24（当时 Windows 全绿但后续有 5 失败再修复）；README 不引用其结论，只链 |
| 面试题 | `docs/interview/项目完成版-面试问题清单.md` | ✅ | "面试准备"路径入口 |
| 简历口径 | `面试资料/03_题库与模拟面试/00_当前简历口径_2026-11-29.md` | ✅ | ⚠ 数字是 11-29 旧口径（18/63/548/85.1%）；README 草案已注明"以本文档 P0 口径为准"；该文档需单列同步 |
| 证据 | `artifacts/p0_final/SUMMARY.md`、`artifacts/p0_final/logs/wsl_ci_full.log`、`artifacts/p0_final/win_tests/`、`artifacts/p0_final/win_tests_run2/`、`artifacts/p0_final/logs/verify_pitr.log`、`artifacts/p1_4/REPORT.md`、`artifacts/ci/p7_p4c/coverage_before_after.md`、`artifacts/ci/dir1_c8/SUMMARY.md`、`artifacts/p0_2_timeline/README.md` | ✅ | 均为小文件/目录；链接可点 |

### 6.2 禁止写入 README 的"假链接"（本次检查发现 4 个）

| 假链接 / 说法 | 实际情况 | 处理 |
|---|---|---|
| `scripts/demo/showcase_system.sh` | **不存在**。`docs/整合/42_系统功能演示脚本方案.md` 只是方案（脚本未实现），`scripts/demo/` 目录都没有 | README 绝不写这条命令；真正的 demo 是 `scripts/linux/verify_pitr.sh` 与 `scripts/linux/showcase.sh` |
| `scripts/linux/verify_dir1_slo.sh` | **未交付**（`37` §10、`35` §7 已登记） | 不写；SLO 只引用 `docs/整合/32` 契约文档 |
| `docs/整合/45_*.md` | 编号空缺（44 → 46） | 不引用 |
| 上游 badge / 上游 CI 链接 | 指向 `cmu-db/bustub` 的 Actions，不是本项目 CI | 只保留在"上游原文"段，不进第一屏 |

补充：`docs/整合/42` 若要链接，必须标注**"演示脚本设计稿（未实现）"**，否则读者会去执行不存在的命令。

**与同目录 `48a_demo_5min.md` 的衔接**：48a 把 5 分钟演示设计成 5 幕脚本 `scripts/demo/showcase_system.sh`（**同样是设计稿，尚未实现**）。所以本方案 README 的 demo **先用已实现的 `scripts/linux/verify_pitr.sh`**；等 48a 的脚本落地并通过验收后，README 的「5 分钟 demo」应升级为：

```bash
bash scripts/demo/showcase_system.sh          # 5 幕：写 → 故障切换 → 恢复 → 归档/PITR → 指标
```

两条命令的边界不同：`verify_pitr.sh` 是**端到端验证**（64 条断言、11 s、无交互）；48a 的脚本是**演示编排**（分幕、可暂停、带讲解节奏）。README 升级时两者都保留：主命令用演示脚本，验证入口写 `verify_pitr.sh`。

### 6.3 链接检查方法（改完 README 立刻跑）

```bash
# ① 只查 README 的相对链接是否存在（README 在根目录，lint_docs 默认只扫 docs/）
python3 - <<'PY'
import re, pathlib
p = pathlib.Path("README.md"); root = pathlib.Path(".")
bad = []
for m in re.finditer(r"!?\[[^\]]*\]\(([^)\s]+)", p.read_text(encoding="utf-8")):
    t = m.group(1).split("#")[0]
    if not t or t.startswith(("http://", "https://", "mailto:")):
        continue
    if not (root / t).exists():
        bad.append(t)
print("broken links:", bad if bad else "none")
PY

# ② 代码围栏必须成对（偶数）
grep -c '^```' README.md        # 期望偶数
grep -c '^~~~' README.md        # 若用了 ~~~ 围栏，也应为偶数

# ③ 文档 lint 不覆盖根 README，但能覆盖 docs/ 下改动；提交前统一跑
python3 scripts/lint_docs.py    # 期望 ok：N 个文件
```

**mermaid 渲染自检规则**（GitHub 渲染 mermaid 容易因标点失败）：

- 节点 ID 用 ASCII（`C`、`T`、`S`），显示文字放 `["..."]`；
- 显示文字里不要出现 `(` `)` `:` `;` `#` `{` `}`（换行用 `<br/>`）；
- 箭头只用 `-->`；不要用 `subgraph`（首屏保持 9 行以内）；
- 本地预览至少试一次（VS Code Markdown Preview 或 GitHub 网页预览），失败则退回纯文本链路图 + `docs/整合/41` 链接。

### 6.4 数字一致性对账表（README ↔ 权威 artifact ↔ 冲突文档）

| 数字 | README 写法 | 权威来源 | 冲突文档（需单列修订） |
|---|---|---|---|
| 用例/目标 | 567 例 / 64 target / 0 失败（2026-11-30） | `artifacts/p0_final/logs/ci_aggregate.json` | `面试资料/07_.../00_当前简历口径_2026-11-29.md`（548/63）、`docs/整合/35`（548/63，历史时点） |
| 崩溃点 | 28 点（25 真崩 + 3 等价） | `docs/整合/34` + CI 门禁行 | 无 |
| 覆盖率 | `src/replication` 84.9%（门禁 83.7%） | `wsl_ci_full.log` coverage 行 | `docs/整合/31`（P4c 时点口径）、简历口径（85.1%） |
| Windows | 514 例 = 454 PASS / 0 FAIL / 60 SKIP | `artifacts/p0_final/win_tests_run2/*.xml` | `docs/整合/36` 头注（"5 个平台失败"已过期） |
| CI target 数 | 64（全量时点）/ 65（当前脚本） | `artifacts/p0_final` / `scripts/linux/ci.sh` | 简历口径（63） |

### 6.5 需要同步修订的其他文档（不在本任务范围，登记备查）

| 文档 | 问题 | 建议动作 |
|---|---|---|
| `docs/整合/36_系统总体结构.md` 头注 | "Windows 仍有 5 个平台失败"已过期 | 改为"Windows 0 FAIL / 60 SKIP（2026-11-30）"，并指向 `artifacts/p0_final/SUMMARY.md` |
| `docs/README.md` | 索引停在 2026-11-25，未收录 36–46 | 补 36–46 与 `_drafts` 说明；或改为指向 `00_总纲` |
| `面试资料/03_题库与模拟面试/00_当前简历口径_2026-11-29.md` | 数字落后（18/63/548/85.1%） | 同步为 P0 final 口径（19 阶段口径慎用，见 D2） |
| `docs/整合/42_系统功能演示脚本方案.md` | 方案里的命令未实现 | 顶部加"**设计稿，脚本未实现**"横幅，避免被当可用命令 |

---

## 7. 修改 README 的步骤与验收

### 7.1 执行步骤（S0–S8）

| 步 | 动作 | 命令 / 产物 | 失败怎么办 |
|---|---|---|---|
| S0 | 备份（无 git，必须手工） | `cp README.md /tmp/README.md.bak.$(date +%Y%m%d%H%M)`；`sha256sum README.md` | 无备份不做下一步 |
| S1 | 粘贴 §1.2 顶部块到第 1 行之前（含 `## 3 分钟看懂` 的 这是什么 / 架构 / 数字 / demo / Known issues） | 编辑 `README.md` | 先只粘"标题 + 定位 + 这是什么 + 架构"，刷新看第一屏效果 |
| S2 | 用 §2.2 的 8 步 + 取舍替换草案里的注释占位（`### 5 分钟 demo` 之后、`### Known issues` 之前） | 删掉该处 `<!-- ↓ 在此插入... -->` 注释 | 8 步合计超 200 字 → 按 §2.1 砍 |
| S3 | 用 §3.7 的内容替换 `## 继续读` 之前的注释占位 | 得到 `## 一页代码阅读地图` 一节 | 表超过一屏 → 删"旁路表"改链接 |
| S4 | **复跑 demo 命令**（WSL2；2026-12-01 已实测通过：11s / 64 PASS / 0 FAIL） | `WORK_DIR=/tmp/pitr_check bash scripts/linux/verify_pitr.sh`；正式留证用 `--work-dir artifacts/p0_6/verify_pitr_20261201 --keep`；记录耗时与末行 | 末行不是 `RESULT: PASS` → 先修环境，README 不能写没跑过的命令 |
| S5 | 跑 §6.3 三项检查 | `broken links: none`、围栏偶数、`lint_docs ok` | 有断链先修链接再继续 |
| S6 | 数字对账（§6.4 表 + §4.4 待对账） | 逐行核 artifact | 对不上就改成"无数字"表述，不猜 |
| S7 | 措辞红线检查（§8） | `grep -nE "生产级|生产可用|全绿|100%|支持 ?S3|高可用|保证不丢" README.md` | 命中即改 |
| S8 | 冷读验收（§7.3）+ 上游原文 diff | 见 A1/A6 | 不通过回到 S2/S3 |

**回滚**（任一步失败）：`cp /tmp/README.md.bak.<时间戳> README.md`，并 `sha256sum README.md` 与 S0 记录比对。

### 7.2 验收标准（可测量，逐条打勾）

| # | 验收项 | 判定方法 | 通过线 |
|---|---|---|---|
| A1 | **3 分钟能找到 demo** | 冷读者从打开 README 开始计时，找到可复制的 demo 命令 | ≤ 60 秒 |
| A2 | **3 分钟能找到证据** | 找到 3 个证据 artifact 中的 ≥2 个路径 | ≤ 120 秒 |
| A3 | **3 分钟能说出已知问题** | 说出 Known issues 中 ≥3 条 | ≤ 180 秒 |
| A4 | **10 分钟能定位代码** | 按代码地图找到 8 个文件中的 6 个关键函数（可用 §3.2 grep 验证） | ≤ 10 分钟 |
| A5 | **链接 0 断链** | §6.3 脚本输出 `broken links: none`；围栏偶数；`lint_docs` ok | 全通过 |
| A6 | **上游原文未改** | 用下面的命令抽取并逐字比较（`<!-- 从这里开始是原 README.md -->` 之后的 117 行）：`awk '/^<!-- 从这里开始是原 README.md/{f=1;next} f' README.md > /tmp/after.txt`；`tail -n 117 /tmp/README.md.bak.<时间戳> > /tmp/before.txt`；`diff /tmp/before.txt /tmp/after.txt` | diff 无输出 |
| A7 | **数字可溯源** | README 中每个数字都能在 §6.4 表找到 artifact 与日期 | 100% |
| A8 | **无禁用措辞** | §8 的 grep 无命中；"0 失败"均带平台/范围限定 | 0 命中 |
| A9 | **长度受控** | 新增部分 ≤ 260 行；第一屏 ≤ 40 行 | 达标 |
| A10 | **demo 真实可跑** | S4 复跑记录：末行 `RESULT: PASS`、耗时与 README 一致（2026-12-01 基线：11s / 64 PASS / 0 FAIL） | 一致 |

### 7.3 冷读记录表（模板，复制到临时文件用）

| 读者 | 日期 | 找到 demo（秒） | 找到证据（秒） | 说出 Known issues 条数 | 卡在哪一句 | 结论 |
|---|---|---|---|---|---|---|
| 自己（隔天） | | | | | | |
| 同学 A | | | | | | |
| 同学 B | | | | | | |

判定：三项任一超过 A1/A2/A3 阈值 → 不通过；记录"卡在哪一句"，直接改那句。

### 7.4 提交前 30 秒自检（命令清单）

```bash
grep -c '^```' README.md                      # 偶数
grep -nE "生产级|生产可用|生产环境|全绿|100%|支持 ?S3|高可用|保证不丢|无单点" README.md   # 应为空
grep -n "scripts/demo/showcase_system.sh\|verify_dir1_slo" README.md                    # 应为空（假链接）
python3 - <<'PY'
import re, pathlib
bad=[]; root=pathlib.Path(".")
for m in re.finditer(r"!?\[[^\]]*\]\(([^)\s]+)", pathlib.Path("README.md").read_text(encoding="utf-8")):
    t=m.group(1).split("#")[0]
    if not t or t.startswith(("http://","https://","mailto:")): continue
    if not (root/t).exists(): bad.append(t)
print("broken links:", bad or "none")
PY
python3 scripts/lint_docs.py
```

---

## 8. 措辞红线（不要写"生产级 / 全绿"）

### 8.1 禁用词与替换

| ❌ 不要写 | 为什么 | ✅ 改成 |
|---|---|---|
| 生产级 / 可用于生产 / 生产环境验证 | 单组静态成员、无 TLS、无真实 S3、无压测 | "可复制、可恢复、可验证的存储内核（个人项目）" |
| 全绿 / 全部通过 / 100% | Windows 60 SKIP；PITR/FENCE 有负例边界；覆盖率只统计 `src/replication` | "Linux/WSL 全量 CI 0 失败（64 target / 567 例，6 SKIP 为 harness child-only）" |
| 高可用 / 无单点 | leader 故障靠 Raft 重选，但**流量切换无编排**（`docs/整合/32` §4 不承诺） | "3 节点挂 1 个仍可写（多数派），leader 故障自动重选" |
| 支持 S3 / 兼容 S3 | 只有编译开关 + 占位/本地实现，运行时未验证 | "有 ObjectStore 抽象与 S3 适配编译开关（默认 OFF），**真实 S3 未验证**" |
| 强一致 / 线性一致（不加限定） | 有 ReadIndex 与租约快路径，但无跨地域/无 witness | "单组内多数派提交 + ReadIndex 读；跨地域/多组不具备" |
| 保证不丢数据 | 有 WAL/FENCE/崩溃矩阵，但仍是实验系统 | "写确认四条件满足时已 fsync 到多数派；异常路径见崩溃矩阵" |
| TSan 0 races = 无并发问题 | 3% 产品竞态是逻辑竞态，TSan 测不到 | "TSan 0 数据竞争；已知 1 个逻辑竞态未修（见 Known issues）" |

### 8.2 三个必须带边界的句子（照抄）

1. `Linux/WSL 全量 CI：64 target / 567 例（561 PASS + 6 SKIP + 0 FAIL），2026-11-30，证据 artifacts/p0_final/`。
2. `覆盖率：src/replication 行 84.9%（门禁 ≥83.7%）；仅统计 src/replication 与新增 8 文件，不含 BusTub 课程代码`。
3. `Windows：64/64 target 构建 0 error；514 例 = 454 PASS / 0 FAIL / 60 SKIP（POSIX-only 与平台语义跳过，不是失败）`。

### 8.3 检查命令

```bash
grep -nE "生产级|生产可用|生产环境|全绿|100%|支持 ?S3|高可用|保证不丢|无单点|完全一致" README.md
```

命中任何一条 → 按 §8.1 改写，或删掉该句。

---

## 9. 风险与回滚

| 风险 | 触发 | 影响 | 规避 |
|---|---|---|---|
| 数字再次漂移 | 之后又跑全量 CI / 改 `TARGETS` | README 数字与 artifact 不一致，被追问 | README 每个数字带日期 + artifact；每次全量 CI 后按 §6.4 对账 |
| 行号漂移 | 改 `raft_node.cpp` / `tcp_transport.cpp` | 代码地图锚点失效 | 表头写"以当前文件为准"；改代码时跑 §3.2 的 grep 刷新 |
| mermaid 不渲染 | 节点文字含括号/冒号 | GitHub 上架构图变代码块 | 按 §6.3 规则写；失败退回纯文本链路图 + 41 链接 |
| README 过长 | 把 46 篇文档都列上 | 3 分钟目标失效 | A9 行数上限；只留 3 条路径 |
| 上游 badge 误导 | 保留在第 5 行 | 被当成"本项目 CI 全绿" | 移到"上游原文"段（§1.4） |
| 无 git 无法审计 | 直接编辑 | 改坏了无法回退 | S0 强制备份 + `sha256sum` 记录 |
| 上游学术诚信警告 | 公开仓库 | 与原课程要求冲突 | 本方案默认原样保留并加一句"个人学习改造"；**是否公开由作者决定**，不在本方案范围 |
| 发布形态 | `build-linux/`、`build-asan/`、`build-tsan/` 等（数 GB 构建产物，P1-4 时点 `build-linux` 约 6.6 GB）未被 `.gitignore` 覆盖（仅 `build/` 被忽略） | 若整目录打包/提交会巨大 | 发布前确认忽略规则；README 只链 `artifacts/` 小日志，不链 build 产物 |

**回滚步骤**：

```bash
# 1) 恢复备份
cp /tmp/README.md.bak.<时间戳> README.md
# 2) 校验
sha256sum README.md    # 与 S0 记录一致即回滚成功
# 3) 若只想撤掉新增段：删到 "## 上游 BusTub 原始 README" 之前的所有新增内容
```

---

## 10. 附录

### 10.1 命令速查（写 README 与自测都用）

```bash
# 构建
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build-linux -j"$(nproc)"

# 一条命令 demo（3 节点 SQL → 快照 → 归档 → PITR → 重启查询 → FENCE）
bash scripts/linux/verify_pitr.sh

# 看过程（3 节点 replicationd + 报告）
bash scripts/linux/showcase.sh --scenario

# 最小门禁（65 target 单测 + 静态门禁 + format，约 1–3 分钟）
bash scripts/linux/ci.sh --quick

# 全量 CI（ASan/TSan/UBSan/Valgrind/coverage，约 28 分钟）
bash scripts/linux/ci.sh

# 崩溃矩阵
./build-linux/test/crash_points_test

# 文档链接/围栏/符号检查
python3 scripts/lint_docs.py
```

### 10.2 待作者拍板的 3 件事

| # | 事项 | 默认建议 |
|---|---|---|
| 1 | 上游 BusTub 原文（含学术诚信警告）是否原样保留？ | **保留**（只下移），风险最低；若公开，加一句"个人学习改造，与课程提交无关" |
| 2 | README 顶部是否放控制台截图？ | **不放**；只给 `docs/展示载体-实时控制台.md` 链接与 `artifacts/showcase/*.png` 路径 |
| 3 | 是否把 §4 证据索引表单独拆成一节 `## 证据在哪`？ | **拆**：面试官会专门找证据，独立小节比塞在 Known issues 后面更好找（行数 +10） |

### 10.3 本方案不做的事（明确边界）

- 不改 `README.md`、不改代码、不改其他文档（只写本方案）；
- 不重写上游 BusTub 说明；
- 不为"好看"补未验证的数字（缺证据就写"未验证"）；
- 不承诺"改完就 3 分钟看懂"——A1–A3 必须用 §7.3 的冷读记录证明。
