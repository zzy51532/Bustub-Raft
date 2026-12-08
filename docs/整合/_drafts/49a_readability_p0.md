# 49a · 可读性 P0：大文件阅读入口、legacy 标注与 SQL 状态机 8 条注释

> **性质**：方案文档（draft）。**本文件不改代码、不改 README、不改其它文档**；只给出可直接执行的改法、粘贴块、验收命令与回滚。
> **目标**：面试前 **0.5–1 天**、**零行为风险**地把"读者进入代码"的成本压下来——新读者 10 分钟能按地图读到 `ApplyCommitted`，并明确知道 `replicated_wal` 不用读。
> **基线**：2026-12-01 工作区实测（行号、行数、grep 结果均为当日口径；仓库无 `.git`）。
> **读者**：作者本人（照做）+ 执行 Agent（按 §2 落盘、按 §4 验收）。
> **路径约定**：仓库路径一律用行内代码写（如 `src/...`），不写相对链接，避免 `docs/整合/_drafts/` 下的链接被 `scripts/lint_docs.py` 误判。
> **行号口径**：基线行号只用于定位；**按符号/上下文定位，改完必须按 §2.5 刷新**。改代码注释会让 `sql_state_machine.cpp` 行号漂移约 +26 行，这是本方案唯一的"连锁改动"。
> **与并行任务边界**：命名/order/函数长度/错误类型/门禁脚本化等结构清理由并行 P2 方案 `49c_readability_p2.md` 负责；**本方案不碰这些，也不改 `scripts/linux/format_check.sh`、不改 `format_baseline.txt`、不新增门禁脚本**。

**一句话结论**：只做 4 件事——README 加 10 行"大文件分段 + legacy 不用读"块；`docs/代码阅读地图.md` 补 5 处（含 10 分钟最短路径）；`sql_state_machine.cpp` 只补 **8 条** WHY/CONTRACT 注释；`replicated_wal.cpp` 文件头补 5 行 legacy banner。全部是"注释 + Markdown"，**不拆文件、不改接口、不改行为**，预计 2.5–3.5 h 完成（含验证与 10 分钟验收演练），远小于 0.5 天预算。

---

## 0. TL;DR

### 0.1 本次只做 4 件事

| 编号 | 动作 | 文件 | 改动量（基线 → 目标） | 预计 | 行为风险 |
|---|---|---|---|---|---|
| P0-1 | 加"大文件分段 + legacy 不用读"块；改 1 行"继续读"文案 | `README.md` | 233 行 → +10 行（不动上游段） | 15–20 min | 无（Markdown） |
| P0-2 | 补 header 1 条、§2.1 最短路径、§3 刷新命令、§5 两条提示、§6 边界；最后刷新行号 | `docs/代码阅读地图.md` | 74 行 → +约 20 行 | 25–35 min | 无（Markdown） |
| P0-3 | 补 **8 条** WHY/CONTRACT 注释（文件头 + FENCE×3 + request_id 去重×2 + 事务终态 + Apply×2） | `src/bustub_replica/sql_state_machine.cpp` | 897 行 → 923 行（**只加注释**） | 45–60 min | 零（注释不参与编译语义） |
| P0-4 | 文件头加 legacy banner；头文件 banner 末补 1 行 doc 指针（可选但建议） | `src/replication/replicated_wal.cpp`、`src/include/replication/replicated_wal.h` | .cpp +5 行；.h +1 行（**只加注释**） | 10 min | 零 |

### 0.2 明确不做（见 §3 详单）

不拆文件、不改接口/签名/成员/枚举/错误字符串、不重排函数、不删除或迁移 `replicated_wal`、不新增测试、不重写 README/地图、不改 `docs/整合/44_注释风格规范.md`、不改 format 门禁脚本与基线、不碰上游 BusTub README 段、不改其它 40+ 深文档。

### 0.3 DoD（4 个可执行判据）

1. **代码**：`sql_state_machine.cpp` 的 diff 只有 `+//` 行；`replicated_wal.cpp` 前 20 行内出现 `LEGACY`/`[[deprecated]]` 字样；两者通过 format 门禁（`scripts/linux/format_check.sh` 退出码 0）。
2. **文档**：`python3 scripts/lint_docs.py` 退出码 0；`grep -n "replicated_wal" README.md docs/代码阅读地图.md` 命中 legacy 说明；地图里所有 `Func@行号` 与 grep 实测一致（尤其主表第 7 行）。
3. **新读者**：**≤10 分钟**从 README 走到 `RaftNode::ApplyCommitted` 再走到 `SqlCommandStateMachine::Apply`，6 个检查点全对（§4.2）。
4. **零风险**：增量编译 `sql_state_machine_test` 目标通过并跑绿；只在注释/markdown 上产生新增行（§4.3 的 diff 审计命令）。

---

## 1. 现状：六个阅读入口盘点（2026-12-01 实测）

### 1.1 入口现状表

| 入口 | 体量 | 现有阅读入口（能做到什么） | 缺什么 |
|---|---|---|---|
| `README.md` | 233 行 / 15.4 KB | 顶部本项目块 1–109 行：一句话定位、架构图、4 个证据数字、5 分钟 demo、**一次写 SQL 的 8 步**（第 77 行点名 `ApplyCommitted → ApplyBatch → SqlCommandStateMachine::Apply`）、三个取舍、Known issues、"继续读"表（第 100–107 行，第 105 行把 10 分钟读者送去代码阅读地图）；111 行起为上游 BusTub 原文。 | ①**全篇无 "legacy/replicated_wal/deprecated" 字样**（grep 0 命中）：读者会以为 `src/replication/replicated_wal.cpp` 是生产实现；②没有"大文件怎么读"的提示，只有地图里才有；③地图的"10 分钟"承诺在 README 侧没有可执行路线。 |
| `docs/代码阅读地图.md` | 74 行 / 8.9 KB | ①§1 8 行主表（按数据流排序，含关键函数行号）；②§2 10 分钟三遍法；③§3 行号刷新命令；④§4 旁路地图（快照/恢复/归档/装配/可观测）；⑤§5 三条"不要迷路"提示（`tcp_transport` 三块读法、`raft_node` 四入口 + 头文件锁序、BusTub 原版边界）；⑥§6 边界声明。 | ①**无 `replicated_wal` 字样**（grep 0 命中）——legacy harness 未登记；②§5 未覆盖 `sql_state_machine.cpp` 的"只读哪两段、385 行后是历史兼容"；③§2 三遍法没有 `ApplyCommitted` 检查点，10 分钟是否达标不可度量；④主表第 7 行的 `sql_state_machine` 行号会被 P0-3 的注释改动推后约 21 行，需要联动刷新。 |
| `src/replication/replicated_wal.cpp` | 1207 行 / 37.7 KB | 文件头 1–11 行仅 BusTub 版权 banner；第 25–26 行有 2 行 pragma 说明（"本 TU 定义的是 `[[deprecated]]` 的 legacy harness 自身"）。 | **无文件级 legacy banner**：IDE/`ls src/replication` 打开就是 1207 行"生产感"代码，读者无法一眼知道它 test-only、不在生产库。 |
| `src/include/replication/replicated_wal.h` | 363 行 / 14.4 KB | 第 127–144 行已有完整 `P4b：DEPRECATED / legacy harness（仅测试保留）` banner，第 145–146 行类标 `[[deprecated]]`。 | banner 只存在于头文件；README/地图都没有指向它，读者不会先看头文件；banner 内也没有指向 `docs/整合/30` 的 doc 指针。 |
| `src/bustub_replica/sql_state_machine.cpp` | 897 行 / 32.0 KB | 文件头 3 行标题；全文 `//` 行共 13 行，其中**只有 3 行（第 307/335/353 行）讲执行语义**，其余 5 条在快照兼容分支；**无任何 `CONTRACT:`/`WHY:` 标签**（grep 0）。第 385–896 行（512 行、57%）是快照序列化/反序列化（SQP5 当前格式 + SQP3/SQP4/SQLS v2 历史兼容）。 | 关键语义全靠猜：①`seen_requests_` 与 `executed_requests_` 两个去重集合分工；②为什么 leader 路径里 `ExecuteLeaderSql` 看起来会"再执行一次"；③`completed_txns_` 终态缓存为什么必须存在；④`Apply` 为什么用 `entry.index` 当事务时间戳；⑤apply 失败为什么只能 FENCE 不能回滚；⑥FENCE 为什么落盘、重启后为什么仍拒绝服务。新人读 897 行会先撞上 512 行快照/兼容代码。 |
| `src/replication/tcp_transport.cpp` | 2777 行 / 107.7 KB | 地图 §5.1 已给三块跳读：wire 编解码（`WriteFrame@448`/`ReadFrame@463`）、`ReplicaServer`（服务端方法约 `@1218` 起）、`TcpTransport` 客户端（`TcpTransport::TcpTransport@2124` 起，`SqlQuery@2607`）。锚点实测一致。 | README 侧 0 提示；地图读法埋在 §5（74 行文档的末尾），从 README 进来的读者不一定滚到。 |
| `src/replication/raft_node.cpp` | 2167 行 / 100.4 KB | 地图 §5.2 已给四入口：`RecoverFromWal@393`、`ApplyCommitted@637`、`AppendEntries@1002`、`Propose@1631`，并指向 `src/include/replication/raft_node.h` 第 529–820 行的锁序注释。锚点实测一致。 | 同上：README 无提示；`ApplyCommitted@637` 到 `SqlCommandStateMachine::Apply` 的"最后一跳"在地图主表里已有，但 README 的 8 步没有行号锚点。 |

### 1.2 锚点核对：地图现有锚点零漂移（可直接复用，只加不改）

2026-12-01 实测（命令见下方代码块）：

| 文档声称 | 实测结果 | 结论 |
|---|---|---|
| `tcp_transport.cpp` 2777 行；`WriteFrame@448`、`ReadFrame@463`、POSIX/Windows `SendAll@74`/`@110`、`ReplicaServer` 段注释约 `@1213`/构造器 `@1217`（地图标 "@1218 起"属同一段）、`TcpTransport::TcpTransport@2124`、`SqlQuery@2607` | 全部命中（2777 行）；与地图的 "@1218 起" 为同一段落，可接受 | 一致 |
| `raft_node.cpp` 2167 行；`RecoverFromWal@393`、`ApplyCommitted@637`、`AdvanceCommitLocked@817`、`AppendEntries@1002`、`ReplicateOnce@1511`、`Propose@1631`、`Query@1788`；`Propose` 内 `ApplyCommitted` 调用点 `@1759` | 全部命中（2167 行） | 一致 |
| 主表第 7 行：`StateMachineHost::ApplyBatch@11`；`SqlCommandStateMachine::Apply@333`、`RecordCommandLocked@92`、`ExecuteLocked@85`、`FenceLocked@103`、`BeginTxnLocked@239`、`CommitTxnLocked@251` | 全部命中（897 行） | 一致（**但会被本次注释改动推后，见 §2.5**） |
| 地图引用的 `SqlReplicaService::Handle@67`、`WalWriter` 500 µs 组提交 `kGroupCommitWindowUs@29` | 命中 | 一致 |

**结论**：地图的"路径"是正确的，问题只在**入口提示缺 legacy/大文件、缺 10 分钟可度量检查点、缺 sql_state_machine 分段**；因此 P0-2 只做"增补 + 刷新"，**不重写**。

```bash
# 本表实测命令（2026-12-01；行号为基线，改注释后会漂，按 §2.5 刷新）
wc -l src/replication/tcp_transport.cpp src/replication/raft_node.cpp \
      src/bustub_replica/sql_state_machine.cpp
grep -n "RaftNode::ApplyCommitted\|RaftNode::Propose\|RaftNode::AppendEntries\|RaftNode::RecoverFromWal" \
      src/replication/raft_node.cpp
grep -n "WriteFrame\|ReadFrame\|TcpTransport::TcpTransport\|TcpTransport::SqlQuery" \
      src/replication/tcp_transport.cpp
grep -n "SqlCommandStateMachine::Apply(\|RecordCommandLocked\|ExecuteLocked\|FenceLocked\|BeginTxnLocked\|CommitTxnLocked" \
      src/bustub_replica/sql_state_machine.cpp
grep -n "StateMachineHost::ApplyBatch" src/replication/state_machine_host.cpp
grep -n "kGroupCommitWindowUs" src/replication/wal_writer.cpp
```

### 1.3 缺口 → 本次改动映射

| # | 缺口（读者实际会踩的坑） | 改动 | 优先级 |
|---|---|---|---|
| G1 | 从 README 进来的人不知道 `replicated_wal.cpp` 是 legacy，可能花 1–2 h 读 1207 行 harness，甚至把"1 ms 组提交/进程内模拟"当生产讲错 | P0-1 + P0-4（README 块 + 文件头 banner） | P0 |
| G2 | 地图没有 legacy 清单；`sql_state_machine.cpp` 的 512 行快照序列化/兼容段没有"可跳过"标记；10 分钟达标不可度量 | P0-2（header/§2.1/§5/§6） | P0 |
| G3 | `sql_state_machine.cpp` 的 6 个关键语义没有 WHY/CONTRACT，面试追问（幂等、双执行、FENCE）只能靠现场编 | P0-3（8 条注释） | P0 |
| G4 | 注释会推后 `sql_state_machine.cpp` 行号，地图主表第 7 行与文件行数会立刻过期 | §2.5 联动刷新 | P0（必做，否则文档自相矛盾） |
| G5 | `HOW_TO_RUN.md` 第 344 行目录树仍把 `replicated_wal` 与 `tcp_transport` 并列为"复制模块" | **本次不改**（范围外；记录在 §1.4，建议并入 P2 或下一次顺手改） | P2 |
| G6 | 命名/函数长度/错误类型/门禁脚本化 | **本次不做**，属并行 `49c_readability_p2.md` | P2 |

### 1.4 已排除的"看起来相关但本次不做"

| 项 | 为什么不做 |
|---|---|
| `HOW_TO_RUN.md` 第 344 行目录树（`replicated_wal / tcp_transport / wal_file`） | 属"运行手册"不是"阅读入口"；改它需重跑 lint 但不影响 10 分钟验收。**建议 P2 顺手改**：`raft_node / tcp_transport / wal_writer（replicated_wal 为 legacy）`。 |
| `docs/README.md` 索引补"代码阅读地图" | 索引维护是另一条线；地图已从根 README 第 105 行可达，不影响 P0 验收。 |
| `docs/整合/44_注释风格规范.md` | 规范已存在且够用（`CONTRACT:`/`WHY:` ≤3 行、文件头 ≤10 行、≤120 字符）；P0 只**遵守**它，不改它。 |
| `scripts/linux/format_check.sh` / `format_baseline.txt` | P0 只跑现有门禁，不改脚本、不改基线（两个被改文件在基线里是 clean，见 §6）。门禁脚本化归 P2。 |
| `replicated_wal.cpp` 拆分/删除/迁移 | 明确不拆、不删；它仍是 test-only legacy 回归的实现，删了会动测试装配。 |

---

## 2. 改动清单

### 2.0 执行前置（顺序、备份、工具、行号口径）

**必读顺序（顺序错了会产生二次返工）**：

```text
① 备份 5 个文件 → ② 打代码注释（P0-3/P0-4，代码行号此刻开始漂移）
→ ③ 写地图（P0-2，按 ② 之后的实测行号，一次写对）
→ ④ 写 README（P0-1，只引用符号、不写死行号）
→ ⑤ 联动刷新（§2.5）→ ⑥ 验证（§4.1）→ ⑦ 10 分钟验收演练（§4.2）
```

**备份（仓库无 `.git`，这是唯一回滚手段）**：

```bash
# 在仓库根执行；路径按本机实际（WSL 下为 /mnt/c/...，Windows Bash 下为 /c/...）
BK=/tmp/readability_p0_backup
mkdir -p "$BK"
for f in README.md docs/代码阅读地图.md \
         src/bustub_replica/sql_state_machine.cpp \
         src/replication/replicated_wal.cpp \
         src/include/replication/replicated_wal.h; do
  mkdir -p "$BK/$(dirname "$f")"
  cp "$f" "$BK/$f"
done
sha256sum README.md docs/代码阅读地图.md src/bustub_replica/sql_state_machine.cpp \
          src/replication/replicated_wal.cpp src/include/replication/replicated_wal.h | tee "$BK/SHA256SUMS"
```

**工具现状**：`python3` 可用（本机 Windows 为 3.14.x；WSL 侧 3.x 均可跑 `lint_docs.py`）；**Windows 原生 PATH 没有 `clang-format`**，format 门禁需在 WSL2/Linux 跑（`scripts/linux/format_check.sh` 会自动用 `install_clang_format.sh` 装固定版本 19.1.5）。不要为了让门禁通过去改脚本或基线。

**行号口径**：下文所有行号均为 2026-12-01 基线；粘贴块按"插到哪个符号之前/之后"执行；P0-3 执行完按 §2.5 刷新地图。

---

### 2.1 P0-1：README 加"大文件分段 + legacy 不用读"块

- **文件**：`README.md`
- **位置**：
  1. 第 105 行（"10 分钟"表格行）整行替换；
  2. "## 继续读"表格之后、"---"（第 109 行）之前，插入 `###` 子节（当前第 107 行是"面试准备"行，第 108 行空行）。
- **改法**：

第 105 行替换为：

```markdown
| 10 分钟 | [docs/代码阅读地图.md](docs/代码阅读地图.md)：8 行主表按数据流排序 + 大文件分段读法 + legacy 清单（`replicated_wal` 不用读） |
```

在 `## 继续读` 表格末尾（"面试准备"行之后）插入：

```markdown
### 大文件分段 + legacy 不用读（读代码前 3 分钟）

主链只有 9 个文件；下面 4 个"大文件"都有固定入口，**不要从头顺读**。行号与完整版见 [代码阅读地图](docs/代码阅读地图.md) §5。

| 文件（约） | 怎么读 | 不要做什么 |
|---|---|---|
| `src/replication/tcp_transport.cpp`（2.8k 行） | 三段跳读：wire 编解码 → 服务端 `ReplicaServer` → 客户端 `TcpTransport` | 不要从第 1 行顺读到尾 |
| `src/replication/raft_node.cpp`（2.2k 行） | 只读 4 个入口：`RecoverFromWal` / `ApplyCommitted` / `AppendEntries` / `Propose`；锁序先读 `src/include/replication/raft_node.h` | 不要跳过头文件里的锁序契约 |
| `src/bustub_replica/sql_state_machine.cpp`（约 900 行） | 只读两段：构造/FENCE/去重（前半）+ 事务/`Apply`（到 `Apply` 函数结束） | `Serialize` 起是快照序列化/反序列化（含历史格式兼容），主链不经过 |
| `src/replication/replicated_wal.cpp`（约 1.2k 行） | **legacy harness，不用读**：`[[deprecated]]`、test-only、不在生产库 | 不要把它当生产复制/WAL；生产是 `RaftNode` + `WalWriter`（500 µs 组提交） |
```

- **验收**：
  - `python3 scripts/lint_docs.py` 退出码 0（该块里的链接是已存在的 `docs/代码阅读地图.md`）。
  - `grep -n "replicated_wal" README.md` ≥1 命中，且命中行含 `legacy`。
  - `grep -n "大文件分段" README.md` 命中 1 次；块总行数 ≤14。
  - `sed -n '111,233p' README.md` 与改动前逐字节一致（上游段平移、内容不动）。
- **风险**：低。注意两点：①块放在"继续读"内，**不要**平铺成 `##` 一级节，否则会打乱"3 分钟 → 10 分钟 → 30 分钟"的阅读节奏；②表格里不要写死精确行号（会随 P0-3 漂移），只用符号与"约 N 行"。

---

### 2.2 P0-2：`docs/代码阅读地图.md` 补 5 处 + 最后刷新

- **文件**：`docs/代码阅读地图.md`
- **总原则**：只增不删；现有 8 行主表、§2 三遍法、§3 刷新命令、§4 支路表**原样保留**；锚点实测一致，不要重排。

#### M1 头部加"legacy 不读"提示（当前第 5 行 `> **边界**：...` 之后）

```markdown
> **不读 legacy**：`src/replication/replicated_wal.cpp` 是 P4b 退场的 test-only harness（`[[deprecated]]`，编在独立 `bustub_legacy_replication`，不在生产库），主链与面试都不需要读；见 §5.4。
```

#### M2 §2 后新增 §2.1「10 分钟走到 ApplyCommitted（验收用最短路径）」

插在 §2 三遍法表格之后（当前第 28 行之后）、§3 之前：

```markdown
### 2.1 10 分钟走到 ApplyCommitted（面试前只走这条）

| 分钟 | 读什么 | 读完必须能回答 |
|---:|---|---|
| 0–1 | 根 `README.md`「3 分钟看懂」+ 本表 #1–#5 | 一条 SQL 到 WAL 的 5 个站点是什么？ |
| 1–3 | #6 `RaftNode::ApplyCommitted@637`（637–700 的锁注释 + entries 取法）→ `StateMachineHost::ApplyBatch@11` | 谁调用它？为什么 `Propose` 返回 success 前必须 apply？ |
| 3–6 | `src/bustub_replica/sql_state_machine.cpp` 的 `Apply`（行号按 §3 刷新）+ 文件头 CONTRACT | `request_id` 在哪两个集合去重？apply 失败为什么不能回滚 Raft？ |
| 6–8 | `FenceLocked` + 构造器的 FENCE 恢复段 | FENCE 为什么落盘？重启后为什么仍拒绝服务？ |
| 8–10 | #3 `SqlReplicaService::Handle@67` + §5 五条提示 | leader 的 `ExecuteLeaderSql` 为什么通常不重复执行？`replicated_wal` 要不要读？ |
```

#### M3 §3 刷新命令补三类锚点

在 §3 的代码块里追加（放在 ① 之后）：

```bash
# ①b 状态机语义注释锚点（P0-3 后必须刷新）
grep -n "SqlCommandStateMachine::Apply(\|SqlCommandStateMachine::ExecuteLeaderSql\|SqlCommandStateMachine::FenceLocked\|SqlCommandStateMachine::RecordCommandLocked" src/bustub_replica/sql_state_machine.cpp

# ④ legacy 核对（只确认标注在，不需要读实现）
grep -n "DEPRECATED\|legacy\|deprecated" src/replication/replicated_wal.cpp src/include/replication/replicated_wal.h | head
```

#### M4 §5 扩为五条（标题与条目都要改）

- 标题：`## 5. 三条"不要在这里迷路"提示` → `## 5. 五条"不要在这里迷路"提示`
- 在第 2 条（`raft_node.cpp`）之后插入新的第 3、4 条，原第 3 条（BusTub 原版）改为第 5 条：

```markdown
3. **`sql_state_machine.cpp`（约 920 行）只读两段**：前半（构造 / FENCE / `RecordCommandLocked` / `ExecuteLeaderSql`）+ 事务与 `Apply`（`BeginTxnLocked` 到 `Apply` 结束）。`Serialize` 起约 500 行是快照序列化/反序列化（SQP5 当前格式 + SQP3/SQP4/SQLS v2 历史兼容），**主链不经过，面试不用读**。文件头新加的 CONTRACT 块就是这两段的索引。
4. **`replicated_wal.cpp`（约 1.2k 行）是 legacy，不读**：P4b 已退场——`[[deprecated]]`、编在独立 `bustub_legacy_replication`、只有 `test/recovery` 的 legacy 回归链接它；生产路径是 `RaftNode` + `TcpTransport` + `WalWriter`（500 µs 组提交）。**不要引用它的 1 ms 组提交/进程内模拟当生产实现**；历史与迁移见 `docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md`。例外：手写题/历史演进追问需要看 leader 侧回退（`ApplyAppendReplyLocked`）时按需读，并注明是 harness。
```

#### M5 §6 边界声明加一条

在 §6 列表末尾追加：

```markdown
- **legacy 文件不在主表**：`src/replication/replicated_wal.*` 是 test-only harness，不在 8 行主表、不在面试必读清单；只有"历史演进/手写题参照"才按需读，引用时必须说明它是 harness（不是生产路径）。
```

- **验收**：
  - `python3 scripts/lint_docs.py` 退出码 0。
  - `grep -c "replicated_wal" docs/代码阅读地图.md` ≥3（M1/M4/M5+§3 命令）。
  - `grep -n "五条" docs/代码阅读地图.md` 命中；§5 条目编号 1–5 连续。
  - §2.1 表格 5 行、每行都有"读完必须能回答"。
- **风险**：低。**唯一硬约束**是 M4 的行数/行号描述必须在 P0-3 之后按实测写（见 §2.5）；若先写地图再改注释，主表第 7 行会立刻过期。

---

### 2.3 P0-3：`sql_state_machine.cpp` 只补 8 条 WHY/CONTRACT 注释

- **文件**：`src/bustub_replica/sql_state_machine.cpp`（**不改** `src/include/bustub_replica/sql_state_machine.h`）
- **总原则**：
  1. 只加注释行，**不加/删/改任何代码 token**（含空行以外结构）；
  2. 每条 ≤3 行，全部以 `// CONTRACT:` 或 `// WHY:` 开头（行内缩进注释用 `  //`），遵守 `docs/整合/44_注释风格规范.md`；
  3. 不写阶段号（`P4b/S6/...`）、不写"这里/然后"式复述、不与 `.h` 的类注释重复；
  4. 每行 ≤120 列（clang-format ColumnLimit=120；中文按字符计也远低于上限）；
  5. 每条注释必须能指向一个**已存在的测试**作为事实来源（下表最后一列）。
- **插入顺序（必须从后往前，避免行号漂移）**：K8（第 377 行）→ K7（333）→ K6（306）→ K5（251）→ K4（103）→ K3（92）→ K2（75）→ K1（第 3 行 banner 后）。

#### 8 处一览（基线行号 → 预计落盘后行号）

| 编号 | 位置（插到谁之前/之后） | 基线行号 | 预计行号 | 标签 | 要回答的问题 | 对应测试（`test/replica/sql_state_machine_test.cpp`） |
|---|---|---|---:|---|---|---|
| K1 | 文件头 banner（第 3 行）之后 | 3 | 4–9 | CONTRACT×2 | 这个文件负责什么？哪两段值得读？ | —（类注释/地图） |
| K2 | 构造器内，`const auto fence_path = FencePath(db_path_);` 之前 | 75 | 81–83 | WHY | 为什么启动要读 FENCE 文件？ | `FenceSurvivesRestartUntilReset` |
| K3 | `void SqlCommandStateMachine::RecordCommandLocked` 之前 | 92 | 101–103 | CONTRACT | 两个去重集合分工？`commands_` 是什么？ | `DuplicateApplyIsIdempotent`、`LeaderDuplicateRequestUsesExecutedCache` |
| K4 | `void SqlCommandStateMachine::FenceLocked` 之前 | 103 | 115–117 | CONTRACT + WHY | FENCE 为什么是终态、为什么要落盘？ | `FenceStopsFurtherCommands`、`SnapshotRestoreDoesNotClearFence` |
| K5 | `auto SqlCommandStateMachine::CommitTxnLocked` 之前 | 251 | 266–268 | CONTRACT | 为什么重复 COMMIT/ABORT 要返回缓存？ | `CommitRetryAfterCompletedIsIdempotent`、`CompletedTxnStatusSurvivesSnapshot` |
| K6 | `ExecuteLeaderSql` 内，`if (executed_requests_.find(...))` 之前 | 306 | 324–326 | CONTRACT | leader 为什么不会执行两次？真正执行在哪？ | `LeaderDuplicateRequestUsesExecutedCache` |
| K7 | `void SqlCommandStateMachine::Apply` 之前 | 333 | 354–356 | CONTRACT | apply 顺序/时间戳从哪来？失败为什么不回滚？ | `TransactionCommandsApplyInOrder`、`DuplicateApplyIsIdempotent` |
| K8 | `Apply` 内，`if (!result.ok) {` 之前 | 377 | 401–402 | WHY | 失败后为什么不能"跳过继续"？ | `FenceStopsFurtherCommands`、`replica_app_test` 的 FENCE/readyz 用例 |

#### 逐处粘贴块

**K1（文件头，插在第 3 行 `//===...` 之后）**

```cpp
// SQL 命令状态机：Raft apply 侧的确定性回放（decode → request_id 去重 → 事务/执行 → 失败 FENCE）。
//
// CONTRACT: 同一 request_id 只执行一次；apply 顺序 = Raft 日志顺序，事务时间戳取 entry.index。
// CONTRACT: apply 失败不回滚 Raft（日志已提交），只置 FENCE 拒绝服务；FENCE 落盘、跨重启生效。
// 阅读：只读构造/FENCE/去重与事务/Apply 两段；Serialize 起约 500 行是快照序列化（含历史格式兼容）。
// 文档：docs/代码阅读地图.md（主链）、docs/整合/36_系统总体结构.md（分层）、docs/整合/34_崩溃矩阵与恢复语义.md（FENCE）。
```

**K2（构造器内，插在第 75 行 `const auto fence_path = FencePath(db_path_);` 之前）**

```cpp
  // WHY: FENCE 必须跨重启生效——已提交日志无法本地回滚，带病重启只会继续放大分叉。
  //       构造时先读 db 父目录的 FENCE 文件（与 WAL/快照同级），存在即保持 fenced。
  //       唯一清除路径是 Reset()（测试/旧 v1 快照重放）；FenceSurvivesRestartUntilReset 钉住该行为。
```

**K3（`RecordCommandLocked` 之前）**

```cpp
// CONTRACT: 两个去重集合分工不同——seen_requests_ 只保证 commands_ 不重复追加（历史记录，
//           不进快照、不参与执行判定）；executed_requests_ 才是"已执行"权威集合（进 SQP5 快照）。
//           命令日志上限 kMaxCommandLogEntries 只防内存膨胀，超限只告警、不阻塞 apply。
```

**K4（`FenceLocked` 之前）**

```cpp
// CONTRACT: FENCE 是单向终态——置位后写 db 父目录的 FENCE 文件（含原因）并打日志，此后执行类
//           接口一律拒绝；进程内只有 Reset() 能清除（测试/旧 v1 快照重放），因此重启后仍 fenced。
// WHY: 执行失败意味着本副本状态可能与已提交日志分叉，不落盘就无法阻止带病重启继续对外服务。
```

**K5（`CommitTxnLocked` 之前）**

```cpp
// CONTRACT: completed_txns_ 缓存事务终态：COMMIT/ABORT 被重放、或客户端换新 request_id 重试时，
//           直接返回首次结果，不能二次提交/回滚（事务已从 storage_ 移除，再提交会失败并触发 FENCE）。
//           终态随 SQP5 快照保存，重启/换主恢复后仍幂等——见 CommitRetryAfterCompletedIsIdempotent。
```

**K6（`ExecuteLeaderSql` 内，插在第 306 行 `if (executed_requests_.find(...))` 之前）**

```cpp
  // CONTRACT: 生产调用点都在 Propose 成功之后；Propose 返回 success 前已由 ApplyCommitted 应用过本条
  //           （W4），因此这里通常命中 executed_requests_、返回缓存输出——真正执行发生在 Apply。
  //           只有单元测试直接调用本函数时，这里才是首次执行（LeaderDuplicateRequestUsesExecutedCache）。
```

**K7（`Apply` 之前）**

```cpp
// CONTRACT: apply 顺序 = Raft 日志顺序；事务时间戳取 entry.index（read_ts/commit_ts），让各副本
//           从同一条日志得到同一 MVCC 时间戳，而不是各自的本地时钟——这是确定性重放的前提。
//           幂等：executed_requests_ 命中即跳过；失败（decode/执行）不回滚已提交日志，只 FENCE。
```

**K8（`Apply` 内，插在第 377 行 `if (!result.ok) {` 之前）**

```cpp
  // WHY: 这条日志已提交、无法本地撤回；其它副本会按同一日志继续执行，本节点若"跳过继续"就会在
  //       后续读里返回不一致状态。FENCE 让分叉显式暴露（/readyz 503 + 重启仍拒绝），而不是静默扩散。
```

#### 预期行号漂移（用于核对，不写死进文档）

| 锚点 | 基线 | 预计（+累计插入行数） |
|---|---:|---:|
| `RecordCommandLocked` 定义 | 92 | 104 |
| `FenceLocked` 定义 | 103 | 118 |
| `BeginTxnLocked` 定义 | 239 | 254 |
| `CommitTxnLocked` 定义 | 251 | 269 |
| `ExecuteLeaderSql` 定义 | 300 | 318 |
| `Apply` 定义 | 333 | 357 |
| 文件总行数 | 897 | 923 |

> 插入行数：K1=6、K2/K3/K4/K5/K6/K7=各 3、K8=2，合计 +26。**若粘贴时增删行，按 grep 实测为准，不要按本表硬改。**

- **验收**：
  - `diff -u 备份 当前` 中新增行**只有** `+//` / `+  //` / `+`（空行）——用 §4.1 的审计命令，期望无其它输出。
  - `grep -n "CONTRACT:\|WHY:" src/bustub_replica/sql_state_machine.cpp` 命中 10 个标签行、覆盖 8 个位置（K1 两行 CONTRACT；K2/K8 各一行 WHY；K3/K5/K6/K7 各一行 CONTRACT；K4 一行 CONTRACT + 一行 WHY）。
  - `grep -c "P4b\|S6\|C15" src/bustub_replica/sql_state_machine.cpp` 不因本次改动增加（禁止阶段号）。
  - `bash scripts/linux/format_check.sh --files src/bustub_replica/sql_state_machine.cpp` 退出码 0。
  - 对照 8 个测试名逐一确认存在且语义与注释一致：`grep -n "FenceSurvivesRestartUntilReset\|FenceStopsFurtherCommands\|SnapshotRestoreDoesNotClearFence\|LeaderDuplicateRequestUsesExecutedCache\|CommitRetryAfterCompletedIsIdempotent\|CompletedTxnStatusSurvivesSnapshot\|DuplicateApplyIsIdempotent\|TransactionCommandsApplyInOrder" test/replica/sql_state_machine_test.cpp`。
- **风险**：
  - **中风险：注释与实现不符**（唯一真正会"讲错"的风险）。缓解：每条注释先读对应测试 10 秒确认；不确定就删掉该条，宁可 5 条全对，不要 8 条带错。
  - 低风险：clang-format 的 `ReflowComments` 可能把长注释折行 → 用固定版本 19.1.5 跑 `format_check.sh`，失败则对文件 `clang-format -i` 后重跑（**不要 `--update-baseline`**）。
  - 低风险：中文注释在极端编辑器中触发换行符变化 → diff 审计会暴露为"全文件改写"，发现即用备份回滚。

---

### 2.4 P0-4：`replicated_wal` 标注 legacy

- **文件**：`src/replication/replicated_wal.cpp`（主），`src/include/replication/replicated_wal.h`（1 行 doc 指针，建议做）
- **位置**：
  - `.cpp`：第 11 行 BusTub banner 结束之后、第 13 行 `#include` 之前（即原第 12 行空行处）；
  - `.h`：现有 legacy banner 末尾（约第 143 行，"…只是把 legacy harness 从生产链接图里摘出去"之后、第 144 行 `*/` 之前）。
- **改法**：

`.cpp` 插入：

```cpp
// ── LEGACY（2026-11-30）：本文件是 [[deprecated]] 的进程内 Raft harness 实现，不是生产路径 ──
// 生产 = RaftNode + TcpTransport + WalWriter（见 src/replication/raft_node.cpp / wal_writer.cpp）。
// 本 TU 只被独立静态库 bustub_legacy_replication 编译，只有 test/recovery 的 legacy 回归链接它；
// 生产 target bustub 不编译、不链接（见 src/CMakeLists.txt 与 src/replication/CMakeLists.txt）。
// 读代码请跳过本文件；历史与迁移说明：docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md。
```

`.h` 在 banner 末尾追加 1 行：

```cpp
 * 迁移细节（含 test/recovery legacy 用例清单）：docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md。
```

- **不改**：不删除文件、不移动文件、不改 `[[deprecated]]` 属性、不改 CMake、不改任何测试。
- **验收**：
  - `sed -n '1,20p' src/replication/replicated_wal.cpp` 能看到 `LEGACY` 与 `docs/整合/30`；且 banner 在 includes 之前。
  - `grep -n "legacy" src/replication/replicated_wal.cpp | head` 命中 banner。
  - `grep -rl "replicated_wal.h" test/recovery | wc -l` 仍为 8（legacy 用例引用面未变；`test/CMakeLists.txt` 的检索逻辑不动）。
  - format 门禁：`bash scripts/linux/format_check.sh --files src/replication/replicated_wal.cpp src/include/replication/replicated_wal.h` 退出码 0。
- **风险**：零行为风险（纯注释）；唯一注意是 banner 行宽（≤120）和不要顺手"整理"文件头。

---

### 2.5 联动刷新（最后一步，必做）

P0-3 会推后 `sql_state_machine.cpp` 行号、+26 行文件长度；P0-4 会给 `replicated_wal.cpp` +5 行。写完注释后，按下面刷新，**否则文档会自相矛盾**：

1. 地图主表第 7 行：
   - `src/bustub_replica/sql_state_machine.cpp`（897）→ 实测新行数（预计 923）；
   - `SqlCommandStateMachine::Apply@333`、`RecordCommandLocked@92`、`ExecuteLocked@85`、`FenceLocked@103`、`BeginTxnLocked@239`、`CommitTxnLocked@251` → 用 §3 的 ①b 命令重取（预计分别 357/104/94/118/254/269）。
2. 地图 §5 第 3 条里的"约 920 行"与 §5 第 4 条里的"约 1.2k 行"：按 `wc -l` 实测改写（建议保留"约"）。
3. 地图 §1 旁注"主表 9 个文件合计约 8100 行"：若严格，可改为"约 8150 行"；不严格可保留"约"。
4. README 块里的"约 900 行 / 1.2k 行 / 2.8k / 2.2k"保持"约"即可，不追精确。

```bash
# 刷新命令（仓库根）
wc -l src/bustub_replica/sql_state_machine.cpp src/replication/replicated_wal.cpp
grep -n "SqlCommandStateMachine::Apply(\|RecordCommandLocked\|ExecuteLocked\|FenceLocked\|BeginTxnLocked\|CommitTxnLocked\|ExecuteLeaderSql" src/bustub_replica/sql_state_machine.cpp
```

- **验收**：地图中所有 `Func@行号` 与上面 grep 输出逐项一致（抽查第 7 行全部 6 个锚点）；`wc -l` 与地图括号里的数字一致。
- **风险**：低，但**漏做就是文档回归**；建议把本条写进 §附录 A checklist 的最后两项。

---

## 3. 不做什么（硬边界）

| 类别 | 明确不做 |
|---|---|
| 文件结构 | 不拆 `raft_node.cpp`（2167 行）/`tcp_transport.cpp`（2777 行）/`sql_state_machine.cpp`（897 行）；不新建源文件；不移动函数/类 |
| 接口 | 不改任何 `.h` 签名、成员、枚举、常量、错误字符串、日志字段、wire 帧、磁盘格式 |
| 行为 | 不改控制流、锁、线程、重试、超时；不删 `replicated_wal`、不迁移任何测试 |
| 测试 | 不新增测试、不改既有测试、不为了"更好看"动 `test/` |
| 文档 | 不重写 README/地图；不改 `docs/整合/44`、`docs/整合/30`、上游 BusTub README 段；不改 `HOW_TO_RUN.md`（记录为 P2 顺手项） |
| 门禁 | 不改 `scripts/linux/format_check.sh`、不改 `format_baseline.txt`、不新增 lint/format 脚本 |
| 并行 P2 | 命名/order/函数长度/嵌套/统一错误类型/门禁脚本化由 `49c_readability_p2.md` 负责，本方案不越界 |

---

## 4. 验收

### 4.1 逐项 DoD（命令 + 期望）

在仓库根、WSL2/Linux 环境执行（`$BUILD` 换成 `build-linux`；format 必须在 Linux/WSL）：

```bash
# ① 文档结构：链接/围栏/符号引用
python3 scripts/lint_docs.py
# 期望：exit 0，输出 "[docs-lint] ok"

# ② legacy 入口：README + 地图都提到 replicated_wal 且带 legacy
grep -n "replicated_wal" README.md docs/代码阅读地图.md
# 期望：README ≥1 行（含 legacy 描述）；地图 ≥3 行

# ③ 代码 diff 只含注释（对 sql_state_machine.cpp / replicated_wal.cpp）
BK=/tmp/readability_p0_backup
for f in src/bustub_replica/sql_state_machine.cpp src/replication/replicated_wal.cpp src/include/replication/replicated_wal.h; do
  echo "== $f =="
  diff -u "$BK/$f" "$f" | awk '/^\+/ && !/^\+\+\+/ && !/^\+[[:space:]]*(\/\/|\*)/ && !/^\+[[:space:]]*$/'
done
# 期望：无输出（所有新增/改动行都是 // 注释、/* */ banner 行或空行）

# ④ 8 条注释与 legacy banner 存在
grep -n "CONTRACT:\|WHY:" src/bustub_replica/sql_state_machine.cpp
grep -n "LEGACY\|deprecated" src/replication/replicated_wal.cpp | head
# 期望：前者 10 个标签行（8 个位置）、后者 banner 命中

# ⑤ format 门禁（固定版本 clang-format，失败不要改基线）
bash scripts/linux/format_check.sh --files \
  src/bustub_replica/sql_state_machine.cpp \
  src/replication/replicated_wal.cpp \
  src/include/replication/replicated_wal.h
# 期望：exit 0

# ⑥ 增量编译 + 目标测试（注释不应改变结果，但要证明没编译坏）
cmake --build "$BUILD" --target sql_state_machine_test -j"$(nproc)"
"$BUILD/test/sql_state_machine_test" --gtest_filter='*Dedup*:*Fence*:*Txn*:*Snapshot*'
# 期望：BUILD 成功；失败 0

# ⑦ 地图锚点自检（P0-3 后主表第 7 行必须与实测一致）
grep -n "SqlCommandStateMachine::Apply(\|RecordCommandLocked\|ExecuteLocked\|FenceLocked\|BeginTxnLocked\|CommitTxnLocked" src/bustub_replica/sql_state_machine.cpp
wc -l src/bustub_replica/sql_state_machine.cpp
# 期望：与地图第 7 行括号/锚点逐项一致
```

### 4.2 新读者 10 分钟验收（核心 DoD）

**协议**（可重复、可度量）：

1. **前置**：清空上下文（自己隔 1 天、或找没看过仓库的同事）；只允许打开 `README.md` → `docs/代码阅读地图.md` → `src/` 源码；**不允许**看本方案、其它深文档、聊天记录。
2. **计时**：从打开 README 开始，到能口述下面 6 个检查点为止；超过 10 分钟即失败，记录卡在第几分钟、卡在哪个入口。
3. **允许动作**：`grep -n`、编辑器跳转；不允许从头读 `tcp_transport.cpp`/`raft_node.cpp`/`replicated_wal.cpp`。

**6 个检查点（必须全对）**：

| # | 问题 | 期望回答（要点） |
|---|---|---|
| 1 | `RaftNode::ApplyCommitted` 在哪个文件？谁调用它？ | `src/replication/raft_node.cpp` 第 637 行；`Propose`（第 1759 行）、`ReplicateOnce`、worker 的 `Apply/AppendEntries` 三个调用点；`Propose` 返回 success 前必须调用成功（ACK 四条件之 W4）。 |
| 2 | 它把哪段日志交给状态机？ | `last_applied_+1 .. commit_index_`；`apply_mutex_` 串行三个调用者，`ApplyBatch` 在 `latch_` 外执行，最后写回 `last_applied_`。 |
| 3 | 下一跳是谁？ | `StateMachineHost::ApplyBatch`（`src/replication/state_machine_host.cpp` 第 11 行）→ `SqlCommandStateMachine::Apply`。 |
| 4 | `request_id` 去重靠什么？两个集合怎么分工？ | `executed_requests_` 是"已执行"权威集合（进 SQP5 快照，`results_` 存输出）；`seen_requests_` 只防 `commands_` 重复追加，不参与执行判定。 |
| 5 | apply 失败为什么不能回滚 Raft？ | 日志已提交、无法本地撤回，其它副本会按同一日志执行；继续服务会让本节点读出不一致状态 → `FenceLocked` 落盘 FENCE、`/readyz` 503、重启仍 fenced。 |
| 6 | `replicated_wal` 是什么？要不要读？ | P4b 退场的 test-only harness（`[[deprecated]]`、不在生产库、1 ms 组提交是历史实现）；生产是 `RaftNode + TcpTransport + WalWriter`（500 µs）；**主链/面试不用读**，历史见 `docs/整合/30`。 |

**记录表（执行时填）**：

| 轮次 | 日期 | 读者 | 用时 | 检查点 1–6 | 卡点（第几分钟/哪个文件） | 修补动作 |
|---|---|---|---:|---|---|---|
| 1 |  | 作者本人 |  |  |  |  |
| 2（隔天/换人） |  |  |  |  |  |  |

**失败 → 修补映射**：

| 卡点 | 改哪里 |
|---|---|
| 找不到 `ApplyCommitted` | README 块的 `raft_node` 行加一句"主链最后一跳 = `ApplyCommitted`"；或地图 §2.1 第 2 行加粗 |
| 不知道下一跳 | 地图主表第 6/7 行已给；在 README 8 步第 7 步后补"（`ApplyCommitted` → `ApplyBatch` → `Apply`）" |
| 答不出两个去重集合 | K3 注释不够清楚 → 改写 K3 或在 K7 补半句，不回退代码 |
| 答不出 FENCE 为什么落盘 | K2/K4/K8 注释 → 检查是否被折行淹没；把 K4 的 WHY 提到块首 |
| 仍去读 `replicated_wal` | README 块表格行不够显眼 → 在表格前加一句"`replicated_wal` 是 legacy，直接跳过" |

**通过口径**：第 1 轮 ≤10 分钟且 6/6 正确；第 2 轮（隔天或换人）同样 ≤10 分钟。任一轮失败就按上表修补后重测，最多 2 轮。

### 4.3 零行为风险证明

- **改动类型统计**：`+26` 行代码区注释（`sql_state_machine.cpp`）、`+5/+1` 行 banner 注释（`replicated_wal.cpp/.h`）、`+约 30` 行 Markdown（README/地图）。**0 行代码 token、0 个接口变更、0 个测试变更**。
- **diff 审计**：§4.1 ③ 的命令对三个 C++ 文件要求"无输出"；对 README/地图人工看 diff（只增不删，除第 105 行一行替换）。
- **编译证明**：注释不参与语义，但按 §4.1 ⑥ 增量编译一次 touched TU 的测试目标，排除"注释块落进宏/字符串"的极低概率事故。
- **测试证明**：`sql_state_machine_test` 相关用例跑绿（行为应与改动前完全一致；测试名见 §2.3 表）。
- **格式/文档门禁**：format_check + lint_docs 双绿。
- **可回滚**：`cp` 备份 + `SHA256SUMS`；回滚 = 拷回 5 个文件，重跑 lint_docs。

---

## 5. 估时与顺序

| 步骤 | 内容 | 预计 | 依赖 | 产出 |
|---|---|---:|---|---|
| S0 | 备份 5 文件 + sha256 + 复核锚点（§1.2 命令） | 10 min | — | `/tmp/readability_p0_backup/` |
| S1 | P0-3：8 条注释（从后往前插）+ 逐条对照测试 | 45–60 min | S0 | `sql_state_machine.cpp` +26 注释行 |
| S2 | P0-4：legacy banner（.cpp 5 行 + .h 1 行） | 10 min | S0 | legacy 标注 |
| S3 | P0-2：地图 5 处（M1–M5），**用 S1 后的实测行号** | 25–35 min | S1 | 地图 +约 20 行 |
| S4 | P0-1：README 块 + 第 105 行替换 | 15–20 min | S3（引用地图） | README +10 行 |
| S5 | §2.5 联动刷新 + diff 审计 | 10 min | S3/S4 | 行号/行数一致 |
| S6 | §4.1 验证：lint + format + 编译 + 测试 | 20–30 min | S5 | 全部 exit 0 |
| S7 | §4.2 10 分钟验收演练（1–2 轮）+ 必要修补 | 20–30 min | S6 | 记录表 + 6/6 |
| **合计** |  | **2.5–3.5 h** |  | 0.5 天预算内，留 1–2 h 缓冲 |

**关键路径**：S1（注释）→ S3（地图，因为要记录新行号）→ S6（验证）。**S1 不完成不要写地图主表第 7 行**。

**若只剩 90 分钟的最小交付**（仍满足 5–8 条注释与 legacy 标注）：

1. P0-4（10 min）→ 2. P0-1（15 min）→ 3. P0-2 的 M1+M4（15 min）→ 4. P0-3 只打 **K1/K3/K4/K5/K7** 五条（30 min，覆盖文件头、去重、FENCE、事务、Apply）→ 5. §4.1 的 ②③④⑤（15 min）。地图行号漂移允许留到次日，但要在 TODO 里标记。

---

## 6. 风险与回滚

| 风险 | 概率 | 影响 | 缓解 |
|---|---|---|---|
| **注释与实现不符**（讲错比不讲更糟） | 中 | 高（面试被追问穿） | 每条注释先读对应测试 10 秒（§2.3 表）；不确定就删该条；8 条最多变 5 条 |
| 行号漂移导致地图/README 过期 | 高 | 中 | 固定顺序 S1→S3；§2.5 强制刷新；DoD ⑦ 抽查主表第 7 行 |
| format ratchet 失败（折行/长行） | 中 | 低 | 固定 clang-format 19.1.5；失败对文件 `-i` 后重跑；**绝不 `--update-baseline`** |
| `lint_docs.py` 失败（符号/链接/围栏） | 低 | 低 | 新文本只用真实源码符号；paste 块都在 fence 内；改完立刻跑 lint |
| 无 `.git` 误改/覆盖 | 低 | 高 | 5 文件 cp + sha256；中途每完成一步跑一次 diff 审计 |
| README 膨胀 / 打乱 3 分钟节奏 | 低 | 低 | 块 ≤14 行，放在"继续读"内；不动首屏 1–109 行其它内容 |
| "不用读"与面试手写题资料冲突 | 中 | 低 | M4 第 4 条保留例外句：手写题参照 `ApplyAppendReplyLocked` 时按需读并注明 harness |
| Windows 无 clang-format | 确定 | 低 | format 在 WSL2/Linux 跑；Windows 侧只做 lint/grep/阅读验收；不为此改脚本 |
| 编辑器改换行符/自动格式化 | 中 | 中 | diff 审计发现"全文件改写"立即从备份回滚 |
| 注释被 clang-format 重排后行号与预测不符 | 中 | 低 | 预测表只作核对；以 grep 实测为准（§2.5） |

**回滚（任一步失败）**：

```bash
BK=/tmp/readability_p0_backup
cp "$BK/README.md" README.md
cp "$BK/docs/代码阅读地图.md" docs/代码阅读地图.md
cp "$BK/src/bustub_replica/sql_state_machine.cpp" src/bustub_replica/sql_state_machine.cpp
cp "$BK/src/replication/replicated_wal.cpp" src/replication/replicated_wal.cpp
cp "$BK/src/include/replication/replicated_wal.h" src/include/replication/replicated_wal.h
python3 scripts/lint_docs.py   # 回滚后仍应绿
```

---

## 附录 A. 执行 checklist（打印/复制后逐项勾）

```text
[ ] S0 备份 5 文件，sha256 记录到 /tmp/readability_p0_backup/SHA256SUMS
[ ] S1-P0-3 插入 K8 → K7 → K6 → K5 → K4 → K3 → K2 → K1（从后往前）
[ ] S1-P0-3 8 条注释逐条对照测试名（§2.3 表），不确定的条目已删除或改写
[ ] S1-P0-3 diff 审计：三个 C++ 文件只新增注释行（`//` 或 banner 的 ` *`）
[ ] S2-P0-4 replicated_wal.cpp banner + .h 1 行 doc 指针
[ ] S2-P0-4 确认未删除文件、未改 CMake、test/recovery 用例引用数仍为 8
[ ] S3-P0-2 用 S1 后实测行号写 M1/M2/M3/M4/M5
[ ] S3-P0-2 §5 标题改为"五条"，条目编号 1–5 连续
[ ] S4-P0-1 README 第 105 行替换 + 插入 10 行块
[ ] S4-P0-1 上游 BusTub 段（第 111 行起）与备份逐字节一致
[ ] S5 联动刷新：地图第 7 行 6 个锚点 + 文件行数 + §5 行数描述
[ ] S6 python3 scripts/lint_docs.py → exit 0
[ ] S6 bash scripts/linux/format_check.sh --files ... → exit 0
[ ] S6 cmake --build $BUILD --target sql_state_machine_test → 成功
[ ] S6 $BUILD/test/sql_state_machine_test --gtest_filter='*Dedup*:*Fence*:*Txn*:*Snapshot*' → 0 failed
[ ] S7 10 分钟验收第 1 轮：≤10 min + 6/6；失败按 §4.2 修补
[ ] S7 10 分钟验收第 2 轮（隔天/换人）：≤10 min + 6/6
[ ] 清理 /tmp/readability_p0_backup（验收通过后）或保留到面试结束
```

## 附录 B. 与 `49c_readability_p2.md` 的边界（一句话）

P0 只负责"入口与注释"：README/地图的 legacy 与大文件读法、`sql_state_machine` 的 8 条 WHY/CONTRACT、`replicated_wal` 的 legacy 标注；**不碰**命名/order/函数长度/嵌套/统一错误类型/门禁脚本与基线——这些是 P2 的增量，P2 可写"在 P0 的注释与文档入口之上补结构门禁"。
