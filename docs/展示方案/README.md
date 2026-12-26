# 电商订单事件六幕演示 · 展示方案包

> 在真实的本地 WSL2 三节点 **BusTub + Raft** 集群上，用 220 条确定性电商订单事件串起六个可复现实验：并发阶梯（8/32/64 客户端线程）、leader 故障与同请求重放、日终对账与 PITR、主监听 vs 可选 SQL ingress 入口 A/B、HTTP 慢客户端隔离、实时终端看板与真实 PTY 帧回放；并附带 25 秒看懂版 / 18 秒工程版两版机制动图。
>
> **一句话结论：** 六幕功能全部跑通并可复验——主运行 `all_20261226_130028`：**6/6 PASS、785/785 项编排检查、127.93 s**；同时保留并公开一条硬边界：**完整 220 行数据库在本构建上无法完成 PITR/快照恢复，实际演示的是 160 事件前缀**。这是单机短负载的功能演示，不是容量基准。

> **给非专业观众的先看版：** “3 台机器一起守住一份订单账本；主节点落盘 + 至少一台备份确认（2/3 多数派）即可提交，第三台随后追平；坏一台备份接手、同一请求重发不重复记账；写错了可在独立副本里回到出错前。” 先看下面的 25 秒 GIF；白话版为**作者侧自检，尚未做真人非专业观众盲测**（盲测协议见 [12](12_科普版动图分镜与说明.md#非专业观众盲测协议尚未执行先定规则再测)）。

## 先看动图：25 秒看懂版（推荐先看）

![25 秒看懂版动图：3 台机器一起守住一份订单账本；主节点落盘并收到至少一台备份确认（2/3 多数派）即可提交，第三台随后追平；主节点宕机后备份接手且同一请求重发不重复；写错的数据在独立恢复副本中回到出错前](../../demo-site/ecommerce-motion-plain.gif)

**机制动画示意，非实时录屏。** 960×540 · 300 帧 · 名义 12 fps · 25 s · 无声循环 · 约 2.05 MB（2,045,133 字节）；由主运行 `all_20261226_130028` 的真实运行数据驱动。白话版是作者侧改写与目检产物，**尚未完成真人盲测**。

- **看懂版（推荐先看）**：[可暂停动效页](../../demo-site/ecommerce-motion-plain.html) · [交互式证据页](../../demo-site/ecommerce.html) · [分镜、数据口径与盲测协议 12](12_科普版动图分镜与说明.md)
- **工程版（18 秒，完整指标与技术边界）**：[GIF](../../demo-site/ecommerce-motion.gif) · [可暂停动效页](../../demo-site/ecommerce-motion.html) · [制作说明 11](11_功能动图制作说明.md)

## 按角色的读法

| 你是谁 / 想知道什么 | 先看 | 再看 |
|---|---|---|
| 非专业观众 / HR / 第一次来 | 上方 25 秒看懂版（作者侧自检，尚未真人盲测） | 下面“一页看完”的结果与边界 → [静态证据页](../../demo-site/ecommerce.html) |
| 面试官 / 技术评审 | 下方“最终代码状态”与一页表 | [08 证据账本](08_证据账本.md) → [02 故障重放](02_并发故障与退款重放.md) / [03 PITR](03_日终对账与PITR.md) → [10 最终彩排](10_最终彩排记录.md) → 本文末尾“面试怎么讲” |
| 后端 / 数据库工程师 | [架构总览](#架构总览) → [快速开始](#快速开始) | [01–06 专项文档](#包内文档) → [09 代码全景地图](09_代码全景地图.md) |
| 验证者 / 维护者 | [08 证据账本](08_证据账本.md) | [10 最终彩排记录](10_最终彩排记录.md) → [快速开始](#快速开始)；`artifacts/` 本地证据按命令复跑生成 |

## 最终代码状态

| 运行 | 模式 | 结果 | 用途 |
|---|---|---|---|
| `all_20261226_140429` | `--ci` 全量 | **6/6 PASS，785/785，142.22 s** | 最终代码全量验证 |
| `all_20261226_140033` | 真实 PTY `--pace` 全六幕 | **6/6 PASS，785/785，194.61 s** | 交互彩排 |
| `all_20261226_125701` | `--ci` 独立重复 | **6/6 PASS，785/785，118.28 s** | 时序敏感数字波动复核 |

下文的一页表、站点与动图数据基线是**主运行 `all_20261226_130028`**（6/6 PASS、785/785、127.93 s）：它固定了站点与两版动图引用的数据。最终代码彩排的 `140033` / `140429` 与 `125701` 独立重复用于验证最终代码，不替代主运行基线。

本页是演示包的唯一入口：总览、索引、快速开始与边界都在这里；每一步的详细口径在 [00](#包内文档) 起各文档，集中对账见 [08 证据账本](08_证据账本.md)，读代码从 [09 代码全景地图](09_代码全景地图.md) 开始，最终代码的彩排结果见 [10 最终彩排记录](10_最终彩排记录.md)。

## 一页看完（主运行 `all_20261226_130028`）

主运行命令：`python3 scripts/demo/showcase_ecommerce.py --ci`（默认 seed `20261226`，WSL2，2026-12-26 13:00:28 → 13:02:36，+08:00）。前五幕各自启动并清理一套全新三节点集群；第六幕 HTTP 是独立单进程 `http-experiment-server` harness（不接 Raft/WAL/SQL）——总计见最后一行。

> **证据链接说明：** 下表“子运行”列是本地证据路径（`artifacts/ecommerce-showcase/` 不随 Git 提交），GitHub 上不可直接打开；关键数值、检查数与边界已直接写在表中，可离线阅读。需要核对原始 JSON 时按“快速开始”重跑生成。

| # | 幕（id） | 子运行 | 结果 | 关键实测（只描述本次运行） | 边界（必须一起讲） |
|---:|---|---|---|---|---|
| 1 | 实时看板（`live`） | `artifacts/ecommerce-showcase/live_20261226_130034/live_summary.json` | **PASS 61/61**，8.27 s | 负载墙钟 611 ms；写 220/220 ok、failed 0、重试 0；读者 72/72 ok（68 live + 4 final、读者侧重试 13），每人 COUNT 非降，SUM 观测 16800 → 1473623；真实 SQL：COUNT 220、SUM(amount) 1473623、SUM(event_id) 24310、SUM(order_id) 23104、退款 20 笔 −28447，24 项聚合 + 全表 220 行与计划一致；最终 `commit=applied=222`、lag 0 | SUM 因负金额退款上下波动，**不**断言单调；`p1/r0` 的 per-process `final_count=219` 而 DB=220——**每进程 final 不是全局真值**；看板进度来自文件尾部观察，仅用于观看 |
| 2 | 并发阶梯（`scale`） | `artifacts/ecommerce-showcase/scale_20261226_130043/scale_summary.json` | **PASS 178/178**，16.49 s | 3 档各 58/58 + 顶层 4/4；8 / 32 / 64 线程负载墙钟 603.74 / 313.90 / 285.86 ms；每档 220/220 写 ok、重试 0；读者 76 / 67 / 79 条全 ok、COUNT 非降；三档均 22 项 DB 对账通过、最终 `commit=applied=222`、lag 0 | 220 事件、亚秒级负载、单机 WSL2、无故障注入；**不是容量基准**，不能从 603→286 ms 推出扩展性结论；短运行调度噪声大 |
| 3 | 并发故障与退款重放（`fault`） | `artifacts/ecommerce-showcase/fault_20261226_130059/fault_summary.json` | **PASS 60/60**，15.28 s | 64 客户端线程；已确认 67/220 时对旧 leader node 0 注入 SIGKILL（负载开始后 366.8 ms）；新 leader node 1，term 2→3，杀后 503.64 ms 观测到；写 220/220 ok、失败/未知 0，写重试 5 次（5 个逻辑写，最大 attempts 2）；同请求重放 160/160 成功且 DB 不变；读者 104/104 ok；DB 220 / 1473623 与计划逐行一致；最终 `commit=applied=384`；旧 leader 原目录重启后为 FOLLOWER | 只注入一次单点 leader kill -9；故障时刻与重试次数随调度变化（独立运行里重试为 2、1 等，均 220/220）；本机约 0.5 s 的切主观测不是恢复时间 SLA；`commit=384` 含重试/重放提案，**不等于**用户写入数 |
| 4 | 日终对账与 PITR（`pitr`） | `artifacts/ecommerce-showcase/pitr_20261226_130115/pitr_summary.json` | **PASS 203/203**，21.65 s | 计划生成完整 220 行；恢复**前 160 事件**（event_id 1..160）：快照 155 行 @ index 157 → 基线 160 行 @ 162（SUM 982345）→ 注入 5 条错误事件 → 165 行 @ 167（SUM 1160121）→ `bustub-pitr` 恢复出 160 行 / 982345、错误 ID 全缺席、5 条 WAL 记录回放（snapshot+truncated_wal）；原集群重启仍为 165 / 1160121（未被原地回滚） | **完整 220 行恢复在本构建失败**：`pitr_20261226_114411`、`115057` 两次 FAIL 98/99，唯一失败 `wal.archive_now_rc0`（rc=-6，`bustub::Exception: Tuple ID out of range`，215 行快照）；探针显示约 **186 行**为安全上限（186 行快照回放尾部时 fence，188+ 行快照在 `--archive-now` 失败）。需要改核心源码才能恢复 220 行；**绝不能宣称 220 行 PITR 成功** |
| 5 | 128 并发与 SQL 入口对比（`ingress`） | `artifacts/ecommerce-showcase/ingress_20261226_130136/ingress_summary.json` | **PASS 273/273**，19.24 s | 4/4 臂×档 PASS（main 66/66，ingress 67/67；顶层 7/7）；负载墙钟 main@64 358.00 ms、ingress@64 345.64 ms；main@128 382.52 ms、ingress@128 483.08 ms；每组 220/220 写、重试 0；读者 75 / 95 / 130 / 150 条全部 ok；DB 对账全过；`commit=applied=222`；端点证据显示所有 ok SQL 都落在预期端点（ingress 臂走入口端口，且客户端命令带 `--sql-ingress-ports`） | 两档快慢方向**不一致**（64 档 ingress 快 12.36 ms，128 档慢 100.56 ms）；独立运行 `ingress_123035` 则是 ingress 两档墙钟都更快（−236.11 / −186.20 ms）但写延迟分位更高。**性能方向不稳定，只作功能 A/B**；入口没有独立导出的 `/metrics` 计数；单进程每 transport 一条连接 |
| 6 | HTTP 监控并发与慢客户端隔离（`http`） | `artifacts/ecommerce-showcase/http_20261226_130156/isolation_summary.json` | **PASS 10/10**，40.53 s（harness 自计 40.264 s） | slow-probe：blocking 对照被半截请求头占住时 `/healthz` **0/30**（30 次 1 s 超时），epoll **30/30**，两者 A 关闭后恢复 9/9；slow-reader（epoll）：16 个不读 8 MiB `/blob` 的客户端存在时探针 60/60、恢复 9/9，48/48 慢读连接被截断并释放、0 个读完整，fd 6 → 22 → 6 | 被测进程是**独立** `http-experiment-server`（不接 Raft/WAL/SQL）；只证明 HTTP I/O 层隔离，**不是**电商节点 SQL 并发或容量；blocking 0/30 是预期病态对照，不是“产品通过”；slow-reader 仅 epoll |
| — | **合计** | `artifacts/ecommerce-showcase/all_20261226_130028/summary.json` | **6/6 PASS，785/785**，**127.93 s** | 退出码 0；master stdout 恰好 1 行紧凑 JSON（2996 字节、无 ANSI），stderr 89 行进度；`failed_acts=[]`、无 SKIPPED；独立重复全量 `all_20261226_125701` 同为 6/6 PASS、785/785（118.28 s）；仅 live 的部分运行 `all_20261226_125609` 1/1 PASS、61/61 | 785 是总编排按各脚本 native 口径规范化后的合计（live 61 + scale 178 + fault 60 + pitr 203 + ingress 273 + http 10），**不是 785 个独立单元测试**，也**不能**与单一子脚本的 `checks_passed` 混比；总耗时随宿主负载变化明显 |

> **最终彩排：** 修复 `--pace` 的 TTY 继承问题后，基于最终代码先验证 `--pace --acts live`（`all_20261226_140001`，61/61、24.91 s），再跑真实 PTY 驱动的全六幕 `--pace`（`all_20261226_140033`，**6/6 PASS、785/785、194.61 s**）与全量 `--ci`（`all_20261226_140429`，**6/6 PASS、785/785、142.22 s**）；命令、逐幕结果、校验与清理见 [10_最终彩排记录.md](10_最终彩排记录.md)。上表仍是全部文档与站点数据引用的“主证据基线” `all_20261226_130028`；[demo-site/data/ecommerce-showcase.json](../../demo-site/data/ecommerce-showcase.json) 是它在 13:37:39 的静态快照，不会自动吸收最终彩排。

## 架构总览

```mermaid
flowchart LR
  subgraph Client["客户端与负载"]
    CC["chaos-client<br/>orders 工作负载 / 读者线程"]
    SC["bustub-sql-client<br/>DDL / 对账 / PITR 装载"]
    RC["record_ecommerce_demo.py<br/>真实 PTY 录制"]
  end

  subgraph Node["bustub-replica 节点（三节点，单机 WSL2 loopback）"]
    MAIN["TcpTransport 主监听<br/>Raft RPC + 管理 RPC + SQL 帧"]
    ING["SqlIngressServer（可选）<br/>epoll reactor + 有界工作池，仅 SQL 帧"]
    RPC["ReplicaServer::HandleSql"]
    SVC["SqlReplicaService::Handle"]
    RAFT["RaftNode<br/>Propose / 多数派提交 / ApplyCommitted"]
    WAL["WalWriter / WalLog<br/>WAL 与快照存储"]
    APP["SqlCommandStateMachine<br/>经 (client_id, request_id) 去重 / FENCE"]
    DB[("BusTub<br/>order_events 表")]
    MET["/metrics /readyz /healthz"]
  end

  CC -- "--ports：leader 发现 + 默认 SQL" --> MAIN
  CC -- "--sql-ingress-ports：仅 SQL" --> ING
  SC -- "wire v3 SQL 帧" --> MAIN
  MAIN --> RPC
  ING --> RPC
  RPC --> SVC
  SVC --> RAFT
  RAFT --> WAL
  RAFT --> APP
  APP --> DB
  RAFT -.->|"计数/角色/term/commit/applied"| MET
  DB --> VERIFY["bustub-sql-client 终态对账<br/>COUNT / SUM / GROUP BY / 全表行集"]
  CC --> EVID["history.jsonl / reads.jsonl / summary.json<br/>+ /metrics 与 /proc 采样"]
  REC -- "PTY 屏幕字节 → 真实帧" --> LIVE["showcase_ecommerce_live.py<br/>终端实时看板"]
  LIVE --> EVID
```

- **写路径：** SQL 帧经 `TcpTransport` → 主监听或可选 `SqlIngressServer` → `ReplicaServer::HandleSql` → `SqlReplicaService::Handle` → `SqlCommand` 提案进入 `RaftNode` → WAL/复制/提交 → apply 到 `SqlCommandStateMachine` → BusTub。入口只是另一条到达 `HandleSql` 的 I/O 路径，leader 判定、状态机去重与 fence 语义不变。
- **读路径：** 只读 SQL 走 ReadIndex / 本地执行（`SqlReplicaService::Handle`），读者只能看到已 apply 的行；因此读者观测的 COUNT 单调，而 `SUM(amount)` 会因交错负金额退款回落。
- **恢复支路：** 快照 + 归档 WAL → `bustub-pitr restore --target-index` 生成独立恢复目录 → 恢复节点以 SQL 状态机启动后由 `bustub-sql-client` 对账；原集群不被原地回滚。
- **HTTP 支路：** `http-experiment-server` 复用 `bustub::replication::HttpServer`，只有固定路由 `/healthz`、`/readyz`、`/metrics`、`/blob`，不接 Raft/WAL/S3；它只演示 I/O 隔离。

## 包内文档

| 文档 | 一句话内容 |
|---|---|
| **README.md**（本页） | 一页看完、架构、索引、快速开始、边界与面试讲法 |
| [00_预检与订单模型.md](00_预检与订单模型.md) | 真实 SQL 预检（含重复主键会 fence 的边界）、五列 `order_events` 模型、220 事件确定性账本与分片自测、单节点真实装载 41/41、Step 3 最小启动 smoke |
| [01_并发阶梯与服务端指标.md](01_并发阶梯与服务端指标.md) | 8/32/64 并发阶梯脚本口径、每档 58 项检查、`/metrics` 增量与近似 group-commit、`/proc` 资源；只作功能遥测 |
| [02_并发故障与退款重放.md](02_并发故障与退款重放.md) | 64 线程写入中 SIGKILL leader、切主、同 `(client_id, request_id, sql)` 重试与 `--sql-replay` 去重、退款与行集对账、旧 leader 重启追平 |
| [03_日终对账与 PITR.md](03_日终对账与PITR.md) | 27 项对账、错误批次、快照+WAL PITR 闭环（160 前缀）、完整 220 行恢复失败证据与 ~186 行上限的探针 |
| [04_实时看板与演示流程.md](04_实时看板与演示流程.md) | 实时终端看板字段与口径、`SUM`/final 语义、六幕 master 的模式/选项/检查数规范化、全量 `--ci` 主证据、`--pace` 与终端继承修复 |
| [05_128并发与SQL入口对比.md](05_128并发与SQL入口对比.md) | 主监听 vs `--sql-ingress-port` 的协议/拓扑、`chaos-client --sql-ingress-ports` 最小改动、四组 66/67 项检查与“方向不稳定”的解读 |
| [06_HTTP监控并发与慢客户端隔离.md](06_HTTP监控并发与慢客户端隔离.md) | blocking vs epoll 的 slow-probe、epoll slow-reader、10 项门禁与独立复跑；独立 HTTP harness 的边界 |
| [07_录屏脚本与讲稿.md](07_录屏脚本与讲稿.md) | 证据页与录制器/生成器用法、真实 PTY 录制 20.06 s / 28 帧 / 页面嵌入 14 帧、分镜与 3–6 分钟口播稿、录后检查与“不能说的话” |
| [08_证据账本.md](08_证据账本.md) | 主张 → 证据目录/文件 → 关键值 → 验证语义 → 边界的总账；独立重复与失败证据分层；JSON 抽查/复跑/清理/文档检查命令 |
| [09_代码全景地图.md](09_代码全景地图.md) | 数据流层级、关键源码文件与符号、全部新增/修改文件、新人阅读路径、失败边界与测试入口（不按行号写死） |
| [10_最终彩排记录.md](10_最终彩排记录.md) | 最终代码上的 `--ci`、真实 PTY 全六幕 `--pace`、站点/语法/文档校验、清理与限制；含 `--pace` 修复记录 |
| [11_功能动图制作说明.md](11_功能动图制作说明.md) | 18 秒机制动画 GIF/海报：五镜头分镜与时间线、真实运行数据口径与 112 项断言、设计规范、Edge CDP 抓帧 + Pillow 合成复现命令、逐帧调色板/时长校验、目检修正与诚实边界 |
| [12_科普版动图分镜与说明.md](12_科普版动图分镜与说明.md) | **推荐给非专业观众的 25 秒看懂版** GIF/海报：五幕白话分镜与三层信息规则、**2/3 多数派提交口径修正**、167 项数据/文案断言、双版本入口、参数化脚本复现命令、逐帧校验、目检修正、限制与尚未执行的非专业观众盲测协议 |

源码与数据入口：[demo-site/ecommerce.html](../../demo-site/ecommerce.html)（静态证据页，可直接双击或静态服务器打开）、[scripts/demo/showcase_ecommerce.py](../../scripts/demo/showcase_ecommerce.py)（六幕总编排）、[scripts/demo/ecommerce_order_model.py](../../scripts/demo/ecommerce_order_model.py)（模型生成/分片/校验）。

动图资产分两版，均由主运行 `all_20261226_130028` 的真实数据驱动、均为机制动画示意（非实时录屏）：

- **25 秒看懂版（推荐给非专业观众）：** [demo-site/ecommerce-motion-plain.gif](../../demo-site/ecommerce-motion-plain.gif)（**960×540 · 300 帧 · 名义 12 fps · 25 s · 2.05 MB**，白话字幕 + 简洁示意图 + 小号技术脚注；写入按 **2/3 多数派确认**后提交，第三台随后追平，保留全量恢复边界说明）、[海报 PNG](../../demo-site/ecommerce-motion-plain-poster.png) 与 [可暂停动效页](../../demo-site/ecommerce-motion-plain.html)；白话版为作者侧自检，**尚未完成真人盲测**（协议见 12）。
- **18 秒工程版（完整指标与技术边界）：** 原有 [demo-site/ecommerce-motion.gif](../../demo-site/ecommerce-motion.gif)（**960×540 · 216 帧 · 名义 12 fps · 18 s · 2.46 MB**，字节级未变）、[海报 PNG](../../demo-site/ecommerce-motion-poster.png) 与 [可暂停动效页](../../demo-site/ecommerce-motion.html)。

电商展示页 hero 下方已并列“看懂版 · 25 秒（推荐给非专业观众）”与“工程版 · 18 秒（完整指标与技术边界）”双卡片。抓帧脚本 [capture_showcase_motion.mjs](../../scripts/demo/capture_showcase_motion.mjs) 与合成脚本 [assemble_showcase_motion_gif.py](../../scripts/demo/assemble_showcase_motion_gif.py) 已向后兼容参数化：看懂版精确命令与盲测协议见 [12_科普版动图分镜与说明.md](12_科普版动图分镜与说明.md)，工程版原口径与历史验证见 [11_功能动图制作说明.md](11_功能动图制作说明.md)。

## 快速开始

### 0. 前提

- **WSL2 Ubuntu（Linux）**，在仓库根目录执行；Python 3 标准库即可（实测 Python 3.14.4）。本包生成在 `artifacts/ecommerce-showcase/`、`artifacts/ecommerce-startup/`、`artifacts/http-experiment/` 下的运行证据是本地文件，**未提交 Git**；仓库其它既有 `artifacts/` 目录可能已入库，口径不混用。
- 已有构建产物：`build-linux/bin/bustub-replica`、`build-linux/bin/chaos-client`、`build-linux/bin/bustub-sql-client`、`build-linux/bin/raftctl`、`build-linux/bin/bustub-pitr`、`build-linux/bin/http-experiment-server`。缺少二进制时脚本会明确失败，不会编造数据。
- 前五幕各自启动并清理一套三节点本地集群（动态回环端口、`/tmp` 运行目录）；第六幕 HTTP 是独立 `http-experiment-server` 单进程 harness。**不要并行运行多个演示/录制**，也不要在 WSL 环境里手改时间或制造端口冲突。

### 1. 模型自检（不启动集群，秒级）

```bash
# 生成 220 事件计划与期望账本（默认 smoke / seed 20261226）
python3 scripts/demo/ecommerce_order_model.py generate \
  --out-dir artifacts/ecommerce-startup/model_sample --seed 20261226 --profile smoke
# 校验示例产物（默认样例的 sha256 见 00；离线可重复）
python3 scripts/demo/ecommerce_order_model.py verify \
  --plan artifacts/ecommerce-startup/model_sample/plan.csv \
  --ledger artifacts/ecommerce-startup/model_sample/expected_ledger.json
# 分片示例
python3 scripts/demo/ecommerce_order_model.py shard \
  --plan artifacts/ecommerce-startup/model_sample/plan.csv --shards 5 --out-dir /tmp/model_shards
```

### 2. 看六幕与参数

```bash
python3 scripts/demo/showcase_ecommerce.py --list      # 只打印六幕、脚本是否存在与用法，不创建目录
python3 scripts/demo/showcase_ecommerce.py --ci --acts bogus   # 参数错误：退出 2，不跑任何幕
```

### 3. 全量非交互（推荐用于复验）

```bash
timeout 900 python3 scripts/demo/showcase_ecommerce.py --ci
```

约 2–3 分钟（主运行 127.93 s；取决于 pitr 的 leader 位置与宿主负载）。stdout 只输出**一行**紧凑 JSON；进度在 stderr；各幕证据分别落在 `artifacts/ecommerce-showcase/<prefix>_<时间戳>/`，总汇在 `all_<时间戳>/summary.json`。退出码 0 当且仅当 6 幕全部 PASS。只跑到部分幕用 `--ci --acts live,scale`（别名 `reconcile` = `pitr`；`pitr` 固定 seed `20261226`）。

### 4. 交互彩排（真实终端）

```bash
python3 scripts/demo/showcase_ecommerce.py --pace            # 六幕，每幕前按 Enter；需要 stdin/stdout 都是 TTY
python3 scripts/demo/showcase_ecommerce.py --pace --acts live  # 只跑第一幕（约 25 秒）
```

`--pace` 下子进程直接继承终端（不再经 PIPE 捕获），实时看板能正常进入全屏界面；每幕 `act_result.json` 里 `stdout_log/stderr_log/parsed_json` 为 `null`。最终彩排的真实 PTY 自动回车驱动与结果见 [10](10_最终彩排记录.md)；不能用管道/重定向运行 `--pace`（会以退出码 2 拒绝）。`q` + Enter 跳过剩余幕（整体 FAIL，退出 1）；Ctrl-C 中断并清理（退出 130）。

### 5. 单幕与独立脚本

```bash
# 实时看板：独立交互（真终端，默认 op-delay 250 ms；可直接放入终端观看）
python3 scripts/demo/showcase_ecommerce_live.py --op-delay-ms 300
# 实时看板：CI 版（stdout 一行 JSON）
python3 scripts/demo/showcase_ecommerce_live.py --ci

# 单幕也可直接调用（均为真实集群 + 真实 SQL）
python3 scripts/demo/showcase_ecommerce_scale.py --tiers 8,32,64 --seed 20261226 --timeout 180
python3 scripts/demo/showcase_ecommerce_fault.py --seed 20261226 --timeout 180
python3 scripts/demo/showcase_ecommerce_pitr.py --seed 20261226 --profile smoke --timeout 60
python3 scripts/demo/showcase_ecommerce_ingress.py --tiers 64,128 --seed 20261226 --timeout 180 --op-delay-ms 10
python3 scripts/demo/showcase_http_isolation.py --out-root artifacts/ecommerce-showcase --ci
```

各脚本的完整选项、输出结构与拒绝条件见 01–06 对应文档；`--ci` 时 stdout 都是一行 JSON。

### 6. 录制与证据页

```bash
# 真实 PTY 录制交互看板（约 20 秒；生成 recording_<时间戳>/ 与 live_<时间戳>/）
python3 scripts/demo/record_ecommerce_demo.py --op-delay-ms 160
# 校验全部真实证据 + 录制并重生成静态数据（不通过不写文件）
python3 scripts/demo/build_ecommerce_site_data.py \
  --recording artifacts/ecommerce-showcase/recording_20261226_131855 --require-recording
# 起静态服务器（或直接双击 demo-site/ecommerce.html）
python3 -m http.server 8765 --bind 127.0.0.1
# 浏览器打开 http://127.0.0.1:8765/demo-site/ecommerce.html
```

说明：本环境不生成 MP4；交付的是真实 PTY 的 ANSI 原始字节、去控制码文本、真实整屏帧与可离线播放的静态页面。页面数据是 `2026-12-26 13:37:39` 的归档快照（主运行 `130028`、录制 `131855`、两次失败 PITR），其 `sources.docs` 只列出当时存在的 00–07；08–12、双版本动图与最终彩排是其后新增，不在这份静态数据里。

**站点数据重新生成的真实前提（不要误解为 clean-clone 一键脚本）：** `build_ecommerce_site_data.py` 是按固定 run ID 严格校验的归档生成器，默认需要当前工作区保留 `all_20261226_130028` 及其六幕子运行、`125701` 重复、`123035` 早先 ingress、两次全量 PITR 失败证据和 `recording_20261226_131855` 等目录（各部分可用 `--master-run`、`--live-run` … `--failure-run` 等参数覆盖，见脚本 `--help` 与 [09 代码全景地图](09_代码全景地图.md)）。当前 `showcase_ecommerce_pitr.py` 默认只跑 160 前缀成功路径，不会自动重建两次全量失败对照；因此从干净 clone 仅靠一条命令无法重建页面数据——请先按“快速开始”跑出并保留自己的证据，或把已提交的 `demo-site/data/ecommerce-showcase.js/.json` 当作主运行 `130028` 的归档快照。

### 7. 静态校验

```bash
PYTHONPYCACHEPREFIX=/tmp python3 -m py_compile scripts/demo/ecommerce_order_model.py \
  scripts/demo/ecommerce_startup_smoke.py scripts/demo/showcase_ecommerce_scale.py \
  scripts/demo/showcase_ecommerce_fault.py scripts/demo/showcase_ecommerce_pitr.py \
  scripts/demo/showcase_ecommerce_ingress.py scripts/demo/showcase_ecommerce_live.py \
  scripts/demo/showcase_ecommerce.py scripts/demo/showcase_http_isolation.py \
  scripts/demo/build_ecommerce_site_data.py scripts/demo/record_ecommerce_demo.py \
  scripts/demo/assemble_showcase_motion_gif.py
node --check scripts/demo/capture_showcase_motion.mjs
bash scripts/linux/lint_docs.sh
```

## 承认的边界 / 非目标

1. **单机 WSL2**：三个副本、所有客户端与宿主都在同一台 WSL2 机器的 loopback 和共享 CPU/磁盘/时钟上；没有跨机网络、真实丢包/分区、磁盘故障、多节点同时故障或机架级容灾；所有延迟/切主数字只描述本环境。
2. **短负载小数据**：只有 220 条事件（约 0.3–0.7 s 写入负载，故障幕约 2.2 s）；`chaos-client` 还有 10–250 ms 的每操作 think time。**不是容量/吞吐基准**，不能推出扩展性、吞吐上限、p99 SLA 或“线程越多越快”。
3. **`SUM(amount)` 非单调，读者 final 非全局真值**：20 笔退款是交错的负金额事件，运行中 SUM 会回落，只断言每位读者按 seq 的 COUNT 非降；每进程最后的 `final` 可能早于全局完成（主运行 live 幕 `p1/r0 final=219` 而 DB=220）。全局正确性只来自真实 SQL 对账 + 期望账本，或数据库终态。
4. **PITR 是 160 事件前缀，不是 220**：完整 220 行快照恢复/尾部回放在本构建上失败（两次 FAIL 98/99，`Tuple ID out of range`；探针安全上限约 186 行，186 行快照尾部回放已 fence）。`pytest`/重跑无法“碰运气”绕过；要恢复 220 行需要改核心源码，本任务未改。保留的失败证据与成功前缀证据同等重要。
5. **ingress 只是功能 A/B**：两臂都正确（写 220/220、重试 0、读者全 ok、DB 全过），但墙钟快慢方向在不同运行间反转（`130136`：64 档 ingress 快 12.36 ms、128 档慢 100.56 ms；`123035`：ingress 两档墙钟都更快但写延迟分位更高；`125426`/`125758` 又不同）。入口**没有**独立导出的 `/metrics` 计数；`chaos-client` 每进程每 transport 对每节点只有一条连接（128 线程档最多约 16 个在途 SQL RPC）。不宣称入口更快或主路径更慢。
6. **HTTP 隔离是独立 harness**：`http-experiment-server` 不接 Raft/WAL/S3，没有 SQL；只证明 I/O 层“半截请求头/不读响应的慢客户端占不住 `/healthz`，慢读连接会被写超时截断并回收”，不能替代对 `bustub-replica` 商品 SQL 路径的压测。slow-reader 只测 epoll；0/30 是 blocking 的预期病态对照；RSS 不要求回到 idle。
7. **没有 TLS、真实 S3、多 Raft 组或生产级高可用**：归档用 `file://`；单 Raft 组；无租户/鉴权体系/自动故障转移 SLA；无跨版本滚动升级验证；动态成员变更不在这六幕的故障/负载路径内。
8. **没有 MP4；动图不是实时录屏**：录制交付是 PTY 原始字节 + 帧回放页面 + manifest；两版 `ecommerce-motion*.gif` 是由真实运行数据驱动的**机制动画示意**（看懂版为作者侧白话改写，尚未做真人盲测），不是实时录屏或性能基准。页面数据是主运行 `130028` 的归档静态快照，不是实时流。
9. **本包证据与站点数据口径**：`artifacts/ecommerce-showcase/`、`artifacts/ecommerce-startup/`、`artifacts/http-experiment/` 不入库；GitHub 上正文里无法点开这些本地 `artifacts/` 路径，数值与结论以本页表格、已提交的 `demo-site/data/ecommerce-showcase.json/.js` 与各文档为准。`docs/`、`scripts/`、`demo-site/`、两版 GIF/海报是已提交产物。站点数据重生成需要保留或重建对应 run ID 的证据（见 §6 的归档快照说明），不是 clean-clone 一键 bootstrap。

## 面试怎么讲（3 分钟 / 10 分钟）

- **30 秒：问题与设计。** “我用 BusTub 做课程存储底座、外面加了单组 Raft 和 SQL 命令复制，想验证的不只是能跑，而是并发写入、leader 挂了、账对不上时，系统与观测手段是否还站得住。于是我做了 220 条订单事件（含交错退款）的六幕演示，每个数字都有 JSON 证据，失败也留档。”
- **3 分钟：** 一页看完表六行各一句 → 重点讲 3 个机制：① 故障幕里 leader 被杀后同 `(client_id, request_id, sql)` 重试/重放，日志有 384 条提案但数据库只有 220 行（去重）；② 对账用独立期望账本核对 `COUNT`、`SUM`、分组与全表行集，`SUM` 因退款不单调，读者 final 不是全局真值；③ PITR 用快照 + WAL 恢复出独立节点，原集群仍是错误状态。最后主动交代硬边界：“完整 220 行恢复在当前构建失败，所以我演示的是 160 事件前缀，失败证据在 114411/115057。”
- **10 分钟：** 3 分钟主线 → 展开 4 个取舍：**fence 边界**（重复主键 + 新请求会把节点 fence，所以重试必须重用原请求身份，数据生成器保证 `event_id` 唯一）；**ingress**（epoll reactor + 有界工作池仅接 SQL 帧，两臂功能一致但性能方向不稳定，不吹快）；**HTTP 隔离**（blocking 0/30 对照 vs epoll 30/30、慢读截断回收，且诚实说明是独立 harness）；**证据工程**（原子检查、退出码、独立重复、失败留档、站点数据只从真实 summary 生成）。
- **收尾一句：** “这个演示最有价值的不是 6/6 PASS，而是 PASS 的同时知道哪些话不能说：短负载不是容量，final 不是真值，220 行 PITR 目前做不到。”

## 仓库状态与版本口径

- 分支 `exp/http-server-io`。本包代码、文档、站点与两版动图已纳入 Git：`ca66fdc` 含模型 / 冒烟 / 00 与 orders 主体；`a0c013d` 纳入六幕脚本、01–10 文档、证据站点与 `--pace` 修复；`8ca4a99` 纳入 18 秒工程版与 25 秒看懂版动效、抓帧 / 合成脚本及文档 11–12；随后一次文档提交整理 README、嵌入完整 GIF、补充多视角阅读指南与口径勘误（含看懂版 quorum 文案更正）。更早文档中“HEAD 为 ca66fdc / 未提交”的表述是写作时点快照，以本页与 `git log` 为准。
- 已提交的主要入口：`scripts/demo/showcase_ecommerce*.py`、`showcase_http_isolation.py`、`build_ecommerce_site_data.py`、`record_ecommerce_demo.py`、`capture_showcase_motion.mjs`、`assemble_showcase_motion_gif.py`、`docs/展示方案/00–12` 与本 README、`demo-site/ecommerce.html/.css/.js`、`demo-site/ecommerce-motion*.html/.gif/-poster.png`、`demo-site/data/ecommerce-showcase.json/.js`，以及 `tools/chaos-client/chaos_client.cpp` 的 `--sql-ingress-ports` 改动。
- **本地、未入库：** `artifacts/ecommerce-showcase/`、`artifacts/ecommerce-startup/`、`artifacts/http-experiment/` 是本地运行证据（例如动图证据 `motion_plain_<timestamp>/` 与 `motion_20261226_153314/`）；08 证据账本给出每个 run ID 与关键字段，换机后需按快速开始复跑生成。仓库其它 `artifacts/` 历史目录的跟踪状态不在本包口径内。
- **数据快照与最终彩排：** `demo-site/data/ecommerce-showcase.json/.js` 是 `all_20261226_130028` 的固定归档快照，不包含最终彩排 `140033` / `140429` 或后续文档整理；两版动图也只取 `130028` 的数据。最终彩排记录见 [10](10_最终彩排记录.md)。
