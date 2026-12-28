# BusTub + Raft 复制层

**一份订单账本，三份副本一起守。**

单机数据库一旦故障，服务可能不可用，已经写入成功的订单可能丢失，查询也可能读到旧数据。这个项目在一台运行 WSL2 的电脑上运行三个真实进程，模拟三个副本：至少两份确认才算写入成功；当前负责写入的副本（主节点）故障后，备份副本会接手；同一请求重复发送不会重复记账；写错数据后，可以用独立恢复副本恢复到较早的时间点。**这是个人实验原型，不是生产数据库。**

## 30 秒看懂（不需要数据库背景）

- **正常写入**：三份副本中至少两份确认，订单就写入成功；第三份随后补齐。
- **主节点故障**：64 个客户端并发写入时强制终止主节点，最终 220/220 笔写入成功；把之前成功的 160 笔请求再发一遍，账本仍是 220 行。
- **写错可恢复，但有边界**：独立恢复副本能把数据恢复到错误发生前（演示到 160 笔）；完整 220 笔恢复目前没有跑通，失败记录已公开。

> **先说明它不是什么**：这不是三台真实服务器，而是一台运行 WSL2 的电脑上的三个进程模拟三副本；不能防整机断电；不是生产级数据库；性能数字仅反映这个实验环境，不是容量或性能基准。

## 先看演示：25 秒看懂这套系统在做什么

![25 秒看懂版动图：一份订单账本由三份副本守护，展示主节点与至少一台备份确认即可提交、主节点宕机后备份接手与同请求重放不重复、写错的数据在独立副本中回到出错前](demo-site/ecommerce-motion-plain.gif)

*25 秒机制动画，不是实时录屏；由真实运行数据驱动，尚未完成真人盲测。*

> **动图口径**：动图首屏的“3 台机器”是概念示意；实际是在同一台运行 WSL2 的电脑上用三个真实进程模拟三副本，不是三台物理服务器。

<details>
<summary><strong>展开：动图制作参数、数据来源与盲测说明（原 README）</strong></summary>

**25 秒「看懂版」**（960×540 · 名义 12 fps · 300 帧 · 25 s · 约 2.05 MB · 无声循环）。由主运行 `all_20261226_130028` 的真实数据驱动，是**机制动画示意，不是实时录屏**；白话版为作者侧自检产物，**尚未完成真人盲测**（分镜、数据口径与盲测协议见 [12_科普版动图分镜与说明.md](docs/展示方案/12_科普版动图分镜与说明.md)）。

</details>

**按你的角色读下去**

- **非技术读者**：上面的 30 秒版和边界说明 → 25 秒动画 → [静态证据页](demo-site/ecommerce.html) → [展示方案包](docs/展示方案/README.md) 的“一页看完”。
- **招聘方 / 面试官**：下方[六幕实测结果](#六幕实测结果) → [展示方案包](docs/展示方案/README.md) 里的“面试怎么讲（3 分钟 / 10 分钟）” → [08 证据账本](docs/展示方案/08_证据账本.md) → [10 最终彩排记录](docs/展示方案/10_最终彩排记录.md)。
- **数据库 / 后端工程师**：下方“技术详情”中的系统能力地图、架构与代码结构 → [09 代码全景地图](docs/展示方案/09_代码全景地图.md) → [01–06 专项文档](docs/展示方案/README.md)。
- **验证者 / 维护者**：展示方案包“快速开始” → [08 证据账本](docs/展示方案/08_证据账本.md) → [10 最终彩排记录](docs/展示方案/10_最终彩排记录.md)；本地 `artifacts/` 证据按命令复跑生成。

**更多入口**

- **静态证据页（clone 后无需构建）**：[demo-site/ecommerce.html](demo-site/ecommerce.html)；直接双击，或 `python3 -m http.server 8765 --bind 127.0.0.1` 后访问 `http://127.0.0.1:8765/demo-site/ecommerce.html`。页内含真实 PTY 看板帧回放、六幕并发 / 故障 / PITR 细节与两版动图。
- **可暂停动效**：[看懂版](demo-site/ecommerce-motion-plain.html) · [工程版](demo-site/ecommerce-motion.html)
- **工程版动图（18 秒，完整指标与技术边界）**：[ecommerce-motion.gif](demo-site/ecommerce-motion.gif) · [制作说明 11](docs/展示方案/11_功能动图制作说明.md)
- **展示方案包**：[docs/展示方案/README.md](docs/展示方案/README.md)（一页结果表、复现命令、证据账本、代码地图、最终彩排与面试讲法）

---

## 技术详情

以下保留原 README 的技术正文、实测记录与证据链接；点击每一节的“展开”查看。原始技术数字、口径与失败记录均未删改。

<details>
<summary><strong>展开：项目技术定位、课程底座、新增部分与项目范围（原 README）</strong></summary>

这是一个构建在 CMU 15-445/645 BusTub 存储引擎之上的数据库可靠性原型：以 SQL 命令为复制单位，在单机模拟的三节点 Raft 组上演示多数派持久化提交、主节点宕机后的自动切主与幂等重试、快照 / WAL 归档与时间点恢复（PITR），并保留每一步的真实运行证据与已知边界。

- **课程底座**：BusTub 的缓冲池、B+ 树、MVCC、WAL、执行器。
- **新增部分**：`src/replication/`、`src/bustub_replica/`、`src/include/{replication,bustub_replica}/`、`tools/`、`test/recovery`、`test/replica`、`scripts/`。
- **项目范围**：单 Raft 组；支持动态成员变更（learner join / joint consensus promote / remove / replace / retired 隔离，默认关闭）；无 TLS、真实 S3 未验证；个人项目，不是生产级数据库。

</details>

<details>
<summary><strong>展开：原 README 的详细结果摘要与完整硬边界（含失败记录）</strong></summary>

**三件想让你记住的事**

- **写进去 → 多数派确认就提交。** 主节点先落盘，再收到至少一台备份节点确认（3 台中 2 台构成多数派）即可提交并回复成功；第三台随后追平，最终三台一致。并发阶梯 8 / 32 / 64 线程下，每档均为 220/220 写入成功。
- **坏一台 → 备份接手，重试不重复记账。** 64 线程写入中，在已确认 67 笔时 `kill -9` 主节点；新主节点接棒，客户端复用原请求身份重试，最终 220/220 成功；随后重放 160 笔已成功请求，账本仍是 220 行。
- **写错了 → 回到出错前（带硬边界）。** 注入 5 笔错误数据后，在独立恢复副本中保留出错前的 160 笔（净额 982,345）；原集群仍为 165 笔 / 1,160,121，不会被原地改写。

> **硬边界与演示范围**
>
> - **PITR 只对 160 事件前缀做过端到端闭环验证。** 完整 220 行数据库恢复在本构建上失败：两次全量尝试均 FAIL 98/99（`wal.archive_now_rc0`，rc=-6，`bustub::Exception: Tuple ID out of range`）；探针显示约 **186 行**为安全上限（186 行快照回放尾部即 fence，≥188 行快照在 `--archive-now` 阶段失败）。要恢复 220 行需要修改核心源码，本项目未做。
> - 演示是**单机 WSL2、220 条事件、亚秒级写入**的功能验证，**不是容量/吞吐基准**；SQL ingress 与主端口 A/B 的性能方向在不同运行间反转，只宣称功能正确；HTTP 隔离是独立 `http-experiment-server` harness，不接 Raft/SQL；动画无音轨，也不是实时录屏。
> - 完整证据、独立重复与失败记录见 [08_证据账本.md](docs/展示方案/08_证据账本.md)；`artifacts/ecommerce-showcase/` 等演示证据是本地运行产物，不随 Git 提交，可按复现命令重新生成。

</details>

## 系统能力地图

<details>
<summary><strong>展开：系统能力地图（能力、做法与关键入口）</strong></summary>

| 能力 | 本项目做了什么 | 关键入口 |
|---|---|---|
| SQL 命令复制与 BusTub 状态机 | SQL（DDL / DML / 只读聚合）作为 Raft 日志复制，follower 按序重放；状态机按 `(client_id, request_id)` 去重；执行失败写入 FENCE，重启仍保持 | 下节架构与写路径 · [02](docs/展示方案/02_并发故障与退款重放.md) · [09](docs/展示方案/09_代码全景地图.md) |
| Raft 共识与持久化 | 单组三节点；leader 选举、WAL fsync、多数派提交、ReadIndex、快照安装、从快照 + WAL 启动恢复 | 下节架构 · [03](docs/展示方案/03_日终对账与PITR.md) |
| 故障与重试语义 | `kill -9` leader、切主、旧 leader 重启追平；同请求重试 / 重放不重复写，失败与不确定结果可判读 | [02](docs/展示方案/02_并发故障与退款重放.md) · [`docs/整合/34_崩溃矩阵与恢复语义.md`](docs/整合/34_崩溃矩阵与恢复语义.md) |
| 快照 / 归档 / PITR | 快照与 WAL 归档到 `file://`，`bustub-pitr` 生成独立恢复节点并核对；160 事件前缀闭环，全量 220 行上限公开保留 | [03](docs/展示方案/03_日终对账与PITR.md) · [08 证据账本](docs/展示方案/08_证据账本.md) |
| 动态成员变更（M1–M5，默认关闭） | learner `--join`、joint consensus promote、remove / replace、retired 隔离、CONFIG 快照、capability gate；含真进程混沌与 M-1…M-6 崩溃点 | [`docs/动态成员变更.md`](docs/动态成员变更.md) |
| HTTP / SQL ingress / 可观测性 | epoll HTTP server + 有界 worker pool；可选 `--sql-ingress-port`（epoll reactor + 有界工作池，仅接 SQL 帧）；`/metrics` `/healthz` `/readyz`；慢客户端隔离 | [01](docs/展示方案/01_并发阶梯与服务端指标.md) · [05](docs/展示方案/05_128并发与SQL入口对比.md) · [06](docs/展示方案/06_HTTP监控并发与慢客户端隔离.md) |
| 演示与可视化 | 220 条订单事件确定性模型、六幕总编排、终端实时看板、静态证据页、25 s 看懂版 / 18 s 工程版动图 | [展示方案包](docs/展示方案/README.md) · [demo-site/ecommerce.html](demo-site/ecommerce.html) |

</details>

## 六幕实测结果

<details>
<summary><strong>展开：六幕逐项实测结果、白话幕名与口径</strong></summary>

主运行 `python3 scripts/demo/showcase_ecommerce.py --ci`（seed `20261226`）的固定数据基线是 `all_20261226_130028`：**6/6 幕 PASS、785/785 项编排检查、127.93 s**。在最终代码上又完成 `--ci`（`all_20261226_140429`，142.22 s）与真实 PTY `--pace`（`all_20261226_140033`，194.61 s）彩排，均为 **6/6 PASS、785/785**；独立重复 `all_20261226_125701` 同样通过（118.28 s）。

| 幕（白话名） | 幕 | 结果 | 关键实测（主运行，仅描述本次） |
|---|---|---|---|
| 实时看板写入 | 实时看板 `live` | PASS 61/61 | 真实三节点 + 220 事件；写入 220/220、读者 72/72、DB 220 行 / 净额 1,473,623；`commit=applied=222` |
| 并发写入逐档加压 | 并发阶梯 `scale` | PASS 178/178 | 8 / 32 / 64 线程三档全过，每档 220/220、重试 0、lag 0、`commit=applied=222` |
| 主节点故障与重放 | 故障与重放 `fault` | PASS 60/60 | 64 线程；67 条已确认时 SIGKILL 旧 leader 0；新 leader 1、term 2→3；220/220 成功、重试 5 次；重放 160/160、DB 不变；读者 104/104；`commit=applied=384` |
| 对账与按时间点恢复 | 对账与 PITR `pitr` | PASS 203/203 | 计划 220 行；演示前缀 160 行：快照 155@157 → 基线 160@162（982,345）→ 错误批次 165@167（1,160,121）→ 独立恢复节点 160 / 982,345；全量 220 行恢复失败记录保留 |
| 主入口与可选入口对比 | 入口 A/B `ingress` | PASS 273/273 | 64/128 线程 × main/ingress 四组全过，每组 220/220；**单次快慢方向不稳定，只作功能 A/B** |
| 网页服务慢客户端隔离 | HTTP 隔离 `http` | PASS 10/10 | slow-probe：blocking 0/30（预期病态对照）vs epoll 30/30；slow-reader：探针 60/60，48/48 慢读连接被截断回收；**独立 harness** |

> 口径：**785** 是总编排按各脚本原生口径汇总的**编排检查数**（61 + 178 + 60 + 203 + 273 + 10），**不是 785 个独立单元测试**；第 6 幕为独立 HTTP I/O harness。`commit=384` 包含重试 / 重放等日志条目，不等于 384 笔业务写入（数据库仍是 220 行）。完整明细、独立重复与失败证据见 [展示方案包](docs/展示方案/README.md) 与 [08 证据账本](docs/展示方案/08_证据账本.md)。

</details>

## 架构

<details>
<summary><strong>展开：架构图与读写、成员变更、旁路路径</strong></summary>

```mermaid
flowchart LR
  C["bustub-sql-client"] --> T["TcpTransport<br/>wire v3"]
  T --> S["ReplicaServer"]
  S --> Q["SqlReplicaService"]
  Q --> R["RaftNode"]
  R --> W["WalWriter / WalLog"]
  R --> F["followers<br/>AppendEntries"]
  R --> H["StateMachineHost"]
  H --> M["SqlCommandStateMachine"]
  M --> B["BusTub<br/>catalog / B+tree / MVCC"]
```

- **写路径**：客户端 SQL → wire v3 帧 → `ReplicaServer::HandleSql` → `SqlReplicaService::Handle` → `SqlCommand` → `RaftNode::Propose` → `WalWriter` / `WalLog`（fsync）→ `AppendEntries` 多数派 → commit → `ApplyCommitted` → `SqlCommandStateMachine::Apply` → BusTub；完成 WAL fsync、多数派提交与本机 apply 后才返回成功。
- **复制单位**：SQL 命令（BEGIN / COMMIT / ABORT / DML），不是物理页；follower 重新执行同一命令序列，由执行器维护 catalog 与索引。
- **读路径**：只读 SQL 默认由 leader 走 ReadIndex（`raft_read.cpp` / `sql_replica_service.cpp`）；`sql_state_machine` 负责请求幂等和去重窗口。
- **动态成员（M1–M5，可选）**：`--membership` / `--join` 时改用 `DynamicTcpTransport`（按 ReplicaId 查可变 endpoint 表）；配置以保留前缀 `\0RCFG\x01` 写入日志，带 CONFIG 的 v2 快照用 BSC2 envelope 分块安装；joint `C_old,new` 两阶段（old AND new 双多数派）后自动追加 C_new；remove/replace leader 会退位为 retired 并拒绝读写/竞选/管理变更；任何成员变更前先做 capability gate（所有当前 voter 必须为支持能力公告的新二进制，否则 fail-closed 不落配置）。M5 追加真进程 `membership-reconfig` 混沌（逐成员代理、5→3→换机、promote 期间 leader 故障）、M-1…M-6 真实 `_exit(9)` 崩溃点及 5 个生产修复。默认静态模式不产生 config entry，行为不变。详见 [`docs/动态成员变更.md`](docs/动态成员变更.md)。
- **旁路**：快照生成/发布/分块安装（`snapshot_store.cpp`、`snapshot_service.cpp`、`raft_snapshot.cpp`）、启动恢复（`raft_recovery.cpp` + WAL + HardState）、归档与离线 PITR（`archive_coordinator.cpp`、`replica_archive_service.cpp`、`tools/bustub-pitr`）。

</details>

## 代码结构

<details>
<summary><strong>展开：代码目录与文件地图</strong></summary>

| 路径 | 内容 |
|---|---|
| `src/replication/` | wire 编解码、TCP 传输、服务端与客户端 RPC、Raft（选举/复制/提交/读/快照/恢复）、WAL、快照存储、归档、指标与配置 |
| `src/bustub_replica/` | `SqlCommand`、SQL 状态机与快照（SQP6）、`SqlReplicaService`、`ReplicaBuilder` / `ReplicaApp`、归档协调、BusTub 存储适配 |
| `src/include/{replication,bustub_replica}/` | 上述模块的接口、消息类型与不变量注释 |
| `src/{buffer,storage,execution,planner,optimizer,concurrency,recovery,binder,catalog,common,type}/` | BusTub 课程内核 |
| `src/legacy/` | 已停用的 legacy `ReplicatedWal` harness，默认构建不编译 |
| `tools/` | `bustub-replica`、`bustub-sql-client`、`bustub-pitr`、`chaos-client`、`http-experiment-server`、`raftctl`、`lincheck`、`showcase` 等命令行工具 |
| `test/recovery`、`test/replica`、`test/optimizer` | 复制/恢复/崩溃注入/混沌、SQL 复制/e2e、优化器规则测试；其余为课程测试 |
| `scripts/` | 构建、CI、演示、基准、混沌与验证脚本；`scripts/demo/` 含电商六幕总编排、单幕脚本、站点数据生成、PTY 录制与动效抓帧 / 合成 |
| `demo-site/` | 静态证据页 `ecommerce.html`、双版本动效页与数据；首页另有既有七套演示入口与交互讲解 |
| `docs/` | 设计、数据流、代码阅读地图、测试与恢复报告、`展示方案/` 电商演示包（见下方“文档”） |

</details>

## 构建与运行（WSL2 / Linux）

<details>
<summary><strong>展开：构建设置、六幕/扩展演示、浏览器演示台与 SQL shell</strong></summary>

只想看演示不需要先构建：clone 后直接双击 `demo-site/ecommerce.html` 或 `demo-site/ecommerce-motion-plain.html`，也可以静态托管：

```bash
python3 -m http.server 8765 --bind 127.0.0.1
# 打开 http://127.0.0.1:8765/demo-site/ecommerce.html
```

需要本地复跑完整演示 / 测试时，先构建二进制（已有 `build-linux/bin` 可跳过构建）：

```bash
# 构建
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)"

# 电商订单事件六幕（当前主线；约 2–3 分钟；--ci 的 stdout 只输出一行 JSON）
python3 scripts/demo/showcase_ecommerce.py --list
timeout 900 python3 scripts/demo/showcase_ecommerce.py --ci
python3 scripts/demo/showcase_ecommerce.py --pace   # 真实终端逐幕演示，每幕按 Enter；需要 TTY

# 快速自检（构建 + 单测 + 压测 + chaos smoke）
bash scripts/linux/ci.sh --quick

# 静态 SQL 基线演示（5 幕 84 断言）：3 节点启动 → SQL 写 → kill/重启追平 → 快照 + file:// 归档 + PITR → FENCE
bash scripts/demo/showcase_system.sh --pace 1

# 动态成员变更 SQL 演示（6 幕 141 断言）：空盘 learner --join + CONFIG 快照追平 → promote 3→5 voters
#   → kill -9 当前 leader + 盘上重启 → remove 5→3 → replace 当前 leader → 旧 leader retired/拒绝 SQL
bash scripts/demo/showcase_membership.sh --pace 2      # CI：--ci --out /var/tmp/demo_membership（stdout 一行 JSON）
bash scripts/demo/showcase_full.sh --ci --out /var/tmp/demo_full   # 三套一起：84 + 27 + 141 = 252 断言

# 扩展全功能（追加 B+ 树并发专项、28 点崩溃矩阵、代理级网络混沌、动态成员边界；7 套 417 断言，约 86 秒）
bash scripts/demo/showcase_full.sh --extended --ci --out /var/tmp/demo_full_extended

# 浏览器演示台（电商证据页 + 既有七套脚本按钮 / 四个交互可视化；WSL/Linux，Python 标准库即可）
bash demo-site/serve.sh 8080   # 打开 http://127.0.0.1:8080/demo-site/ecommerce.html

# SQL shell
./build-linux/bin/bustub-shell
```

完整环境、常见问题与 Windows 步骤见 [`HOW_TO_RUN.md`](HOW_TO_RUN.md)。

</details>

## 测试与验证

<details>
<summary><strong>展开：测试与验证各层的数字、口径与入口</strong></summary>

不同层面的数字口径不同，**不能相加**：

| 层面 | 最近实测 | 说明 |
|---|---|---|
| C++ CI / 单测与集成（2026-12-25 口径） | 默认 **77 targets / 702 gtest 用例**；`ci.sh --quick` 16/16 阶段 PASS；完整 `ci.sh` PASS（ASan/TSan/UBSan/Valgrind + coverage gate）；`src/replication` 行覆盖 84.4%（11590/13730）≥83.7%，新增文件 89.7%（3510/3915）≥80.0% | 含 2026-12-25 新增的 9 target / 63 例（5 个 HTTP epoll / worker-pool target 23+15 例、3 个 SQL ingress target 25 例）以及此前的复制 / 恢复 / 崩溃矩阵 / 混沌；覆盖 gtest 单测、组件 / e2e、故障与崩溃注入、线性一致性、快照 / 安装原子性、网络混沌、SQL 复制 |
| 电商订单事件六幕（2026-12-26） | 主运行 `all_20261226_130028`：**6/6 PASS、785/785、127.93 s**；最终代码 `--ci` `all_20261226_140429`：**6/6、785/785、142.22 s**；真实 PTY `--pace` `all_20261226_140033`：**6/6、785/785、194.61 s** | 785 = 61+178+60+203+273+10 项**编排检查**，不是独立单测；第 6 幕 HTTP 是独立 harness；详见 [10 最终彩排记录](docs/展示方案/10_最终彩排记录.md) |
| 既有七套展示套件（2026-12-19 基线） | **7/7 套 PASS、417/417 断言、85.70 s** | 旧展示脚本基线，与电商六幕是两套独立演示；其中 B+ 树 / 崩溃矩阵 / 成员边界部分为进程内 gtest + benchmark |

- **历史口径**：2026-12-18 M5 基线为 68 targets / 639 例（632 PASS + 7 SKIP；`ctest -N` 当时注册 863 个测试）；membership 相关 10 targets 共 74 例，另有 `membership-reconfig` 真进程混沌 6 seeds（7/11/23/31/41/43）PASS、旧 KV / proxy 21/21、SQL 4/4、netns 4/4 PASS。更早的 [`docs/整合/51_P2完成报告.md`](docs/整合/51_P2完成报告.md)（2026-12-02，58 target / 552 例）是历史 P2 报告，不代表当前口径。
- **主要入口**：
  - 电商六幕：`python3 scripts/demo/showcase_ecommerce.py --ci` / `--pace`（逐幕汇总与边界见 [展示方案包](docs/展示方案/README.md)）；动效重生成见 [12_科普版动图分镜与说明.md](docs/展示方案/12_科普版动图分镜与说明.md)。
  - C++ 门禁：`bash scripts/linux/ci.sh --quick` / `bash scripts/linux/ci.sh`（完整版含 sanitizer、Valgrind、覆盖率、崩溃矩阵、PITR e2e 等，阶段以脚本为准）；`bash scripts/linux/verify_pitr.sh`、`bash scripts/linux/verify_chaos.sh ...`、`bash scripts/chaos/verify_membership_reconfig.sh --seeds 7,11,23`；legacy 另有 `bash scripts/linux/ci_legacy.sh`（默认构建不编译）。
  - 成员变更测试 / 复现命令与失败矩阵见 [`docs/动态成员变更.md`](docs/动态成员变更.md) §10；指标见 [`docs/指标说明.md`](docs/指标说明.md)；测试判读见 [`docs/测试教程_从单测到崩溃注入.md`](docs/测试教程_从单测到崩溃注入.md) 与 [`docs/混沌测试与线性一致性.md`](docs/混沌测试与线性一致性.md)。

</details>

## 文档

<details>
<summary><strong>展开：技术文档索引</strong></summary>

| 文档 | 内容 |
|---|---|
| [`HOW_TO_RUN.md`](HOW_TO_RUN.md) | 编译、测试、demo、SQL shell、排障 |
| [`docs/展示方案/README.md`](docs/展示方案/README.md) | 电商订单事件六幕演示（8/32/64 并发、leader 故障与重放、对账/PITR、SQL 入口 A/B、HTTP 慢客户端隔离、实时看板与动效）：一页结果、复现命令、硬边界、双版本动图与证据账本 |
| [`docs/代码阅读地图.md`](docs/代码阅读地图.md) | 按数据流读主链（10 分钟版）与拆分去向 |
| [`docs/测试教程_从单测到崩溃注入.md`](docs/测试教程_从单测到崩溃注入.md) | 单测、CI、sanitizer、覆盖率、崩溃注入、e2e、基准 |
| [`docs/整合/36_系统总体结构.md`](docs/整合/36_系统总体结构.md) | 分层、线程、锁、磁盘格式 |
| [`docs/整合/41_文件结构与数据流图.md`](docs/整合/41_文件结构与数据流图.md) | 写链与快照/恢复/归档支路 |
| [`docs/整合/32_系统SLO与一致性契约.md`](docs/整合/32_系统SLO与一致性契约.md) | 写确认条件、一致性契约与故障模型 |
| [`docs/整合/34_崩溃矩阵与恢复语义.md`](docs/整合/34_崩溃矩阵与恢复语义.md) | 28+6 个崩溃点与恢复语义（含 M-1…M-6 与 M5 修复） |
| [`docs/整合/51_P2完成报告.md`](docs/整合/51_P2完成报告.md) | 2026-12-02 P2 历史报告（旧口径，当前验证见 `展示方案/10` 与本页上表） |
| [`docs/整合/52_关键执行链逐行分析.md`](docs/整合/52_关键执行链逐行分析.md) | 写路径/选举/复制/快照逐段分析 |
| [`docs/指标说明.md`](docs/指标说明.md) | HTTP 端点与指标 |
| [`docs/动态成员变更.md`](docs/动态成员变更.md) | M1–M5：learner join / joint consensus / remove / replace / retired、CONFIG+BSC2 快照、capability gate 与滚动升级、错误码、指标/日志、M5 混沌与 M 类真崩/修复、测试命令 |
| [`docs/项目文件地图.md`](docs/项目文件地图.md) | 目录地图与文件整理规则 |
| [`docs/README.md`](docs/README.md) | 全部技术文档索引 |

</details>

## 已知限制

<details>
<summary><strong>展开：完整已知限制（技术版）</strong></summary>

1. **电商演示 / PITR 边界**：演示只端到端验证 160 事件前缀恢复到独立节点；完整 220 行恢复在本构建失败（两次 FAIL 98/99、`Tuple ID out of range`，探针约 186 行上限），原集群不被原地回滚；单机 WSL2、220 事件短负载不是容量 / 性能基准，SQL ingress A/B 只作功能验证，HTTP 隔离是独立 harness。详见 [展示方案包](docs/展示方案/README.md) 与 [08 证据账本](docs/展示方案/08_证据账本.md)。
2. `SetStateMachine` 替换/析构与 Raft 线程 `ApplyBatch` 之间仍有一个约 3% 的竞态未彻底修复（CI 以重试隔离，TSan 0 不代表没有逻辑竞态）。
3. Windows 不是全量通过：存在平台相关的 SKIP 与 1 个 PITR e2e 平台边界失败。
4. 真实 S3 未做运行时验证：有 `ObjectStore` 抽象与 S3 编译开关（默认 OFF），归档 e2e 使用 `file://`。
5. 仅单 Raft 组：支持单组动态成员变更（默认关闭，见 [`docs/动态成员变更.md`](docs/动态成员变更.md)），但没有多 Raft 组/分片/多租户；不支持 leader transfer、同 ID 原地改 endpoint、移除后 ID 重用；capability gate 要求所有当前 voter 先升级到新二进制且不支持降级，snapshot in-flight 仍是 `next_index <= BaseIndex` 推导值。M5 成员混沌仅覆盖 KV/proxy 的 `membership-reconfig`（6 seeds），SQL 成员混沌、netns 分区下的 joint/retired 组合、混合能力版本滚动升级故障未注入；promote 前为通过 catch-up gate 会短暂 SIGSTOP workload 约 1.06–1.56s（记录在 report），其余写入持续。
6. legacy `ReplicatedWal` harness 不在默认构建中，测试由独立 job 覆盖。

</details>

## Credits

本项目基于 CMU 15-445/645 的 BusTub 课程代码，上游 README（含学术诚信说明）见 [docs/upstream_bustub_README.md](docs/upstream_bustub_README.md)。BusTub 课程代码版权归原作者所有。
