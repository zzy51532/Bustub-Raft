# 48a 5 分钟演示方案：能写 / 能切换 / 能恢复 / 能 PITR / 有指标

> 状态：**草案（draft）**。本文只写方案，不改代码。
> 日期：2026-12-01（Asia/Shanghai）。
> 定位：上游是 [`42_系统功能演示脚本方案.md`](../42_系统功能演示脚本方案.md)（完整 8 幕演示脚本方案）；
> 本文是它的 **5 分钟面试精简版**：把 8 幕压成 5 幕，保证面试官在 5 分钟内看到
> “写、故障切换、恢复、PITR、指标”五条硬结论，并且每条结论都由脚本断言和现场文件兜底。
> 证据基线：`verify_pitr.sh` 实测 **12 s / 64 条断言 0 失败**（[`artifacts/p0_final/SUMMARY.md`](../../../artifacts/p0_final/SUMMARY.md)）；
> 本文设计流程已于 2026-12-01 在 WSL2 Ubuntu 用一次性脚本手工跑通，分阶段耗时见 §9.2。
> 路径约定：仓库路径相对仓库根；本文内相对链接以 `docs/整合/_drafts/` 为基准，`scripts/lint_docs.py` 已通过。
> 目标读者：**面试官**（5 分钟看完 §0）、**演示者**（照着 §3 做）、**实现者**（照着 §4–§7 写脚本）。

**一句话结论**：面试演示不需要 8 幕——5 幕、1 条命令、约 10.7 s 纯执行（讲解填满 5 分钟）就够；用“5 步断言 + 失败保留现场 + JSON 摘要”把「能写、能切换、能恢复、能 PITR、有指标」钉成可复现证据，边界（单机 3 进程、`file://`、无成员变更）主动说清。

---

## 0. 一页目标与时间预算（面试官 30 秒能看完）

### 0.1 一页目标：这条 demo 只证明 5 件事

一句话：**用一条命令启动 3 个真实 `bustub-replica` 进程，5 分钟内按“写 → 故障 → 恢复 → 归档/PITR → 指标”演完，每一步都有可复现的断言。**

| # | 能力 | 演示动作（面试官看到的） | 硬证据（脚本断言，不是口头说） | 代码/文档锚点 |
|---|---|---|---|---|
| 1 | **能写** | 建表、写 10 行、查询 | `COUNT(*)=10`、`SUM(v)=45`；leader `commit_index == last_applied`、`raft_apply_lag=0` | `tools/bustub-sql-client`、`SqlCommandStateMachine` |
| 2 | **能故障切换** | `kill -9` follower → 继续写；`kill -9` leader → 自动重选 | 挂 follower 后写入仍成功、行数从 10 变 15；挂 leader 后新 leader 出现、`term` 递增、查询仍是 15 行 | `RaftNode` PreVote/选举、`tools/raftctl --status/--leader` |
| 3 | **能恢复** | 重启刚被 kill 的节点（同数据目录） | `raftctl --wait-log N` 通过；`/readyz=ready`；旧 leader 重启后追平 | 分段 WAL + HST1 + `recovery` 日志 |
| 4 | **能 PITR** | 快照 → `file://` 归档 → 恢复到指定 `--target-index` | 恢复后 `COUNT(*)=18`、`SUM=153`、行集合精确 `0..17`（快照后的 3 行被保留、最后 2 行被裁掉）；`PITR_INFO.records_replayed=3` | `tools/bustub-pitr`、`ArchiveCoordinator` |
| 5 | **有指标** | `/readyz` + `/metrics` | 4 组关键指标（共识/复制/WAL/归档）数值与断言表；`/readyz` 四态语义 | `docs/指标说明.md`、`replica_readiness.cpp` |

**不跑测试套件、不贴 PASS 列表**：脚本把每一步的动作、观察值、断言、失败现场都打印出来；
最后给一个 `PASS 5/5` 摘要和 JSON，面试官可以带走。

### 0.2 时间预算（0–5 min）

| 时间 | 幕 | 脚本动作 | 屏幕上出现的证据 | 讲解要点（一句话） |
|---|---|---|---|---|
| 0:00–1:00 | 幕 1 启动 | 预检 + 启动 3 节点 + 等选主 | 3 行 `nodeX /readyz=ready`、`raftctl --status` 一行一个节点、leader 端口 | 3 个独立进程，各自从自己的 WAL/HST 恢复，选出 1 个 leader |
| 1:00–2:00 | 幕 2 写入 | `CREATE TABLE` + `INSERT 0..9` + 查询 | `COUNT=10`、`SUM=45`；leader `commit=applied=12`、`apply_lag=0` | ACK 前已 fsync、多数派复制、apply 后才返回 |
| 2:00–3:00 | 幕 3 故障切换 | kill follower → 写 5 行 → 重启追平 → kill leader → 新 leader → 重启旧 leader 追平 | 2/3 仍可写（15 行）；新 leader + `term` 递增；旧节点 `log>=18` 追平 | 3 节点挂 1 个仍可写；leader 挂了自动切换；重启自动追平 |
| 3:00–4:00 | 幕 4 快照/PITR | 快照 → 运行期自动归档 → 快照后写 5 行 → 停机补 WAL 归档 → `bustub-pitr --target-index` → 启动恢复节点查询 | `snap-N/{MANIFEST,state.bin}`、`objects/demo/snapshots/snap-N/`、`PITR_INFO`、恢复后 `18 行 / SUM 153` | 快照压缩日志；归档是真实对象；PITR 精确截断（恢复后 18 行） |
| 4:00–5:00 | 幕 5 指标/边界 | `/readyz` + `/metrics` 表 + 可选 FENCE 负例 + 边界声明 | 指标表、`/readyz` 四态、`archive_failures_total=0`、无残留进程 | 指标能定位问题；严格 FENCE 拒绝不安全恢复；边界如实说 |

**时间口径**（重要，面试时不要含糊）：

- **脚本纯执行**：本方案 2026-12-01 两次实测约 **10.7–12 s**（热缓存；第二次同机有其它任务）；冷启动预计 **15–25 s**；`verify_pitr.sh` 全流程 12 s。
- **加 `--pace 1`**（每步停 1 s 给观众看）：约 **30–45 s**。
- 剩下的时间全部是**讲解、指屏幕、回答追问**；脚本不需要占满 5 分钟。
- 硬保护：`--deadline 270`，超过 4:30 直接跳到收尾摘要并保留现场，保证不会把面试拖成 6 分钟。

### 0.3 演示前 30 秒检查（照着勾）

```text
[ ] 终端是 WSL2 Ubuntu / Linux（不是 Windows 原生；原因见 §1.3）
[ ] cd 到仓库根目录；ls build-linux/bin/{bustub-replica,bustub-sql-client,raftctl,bustub-pitr} 都在
[ ] pgrep -af 'bustub-replica.*bustub-demo' 为空（没有上一场残留）
[ ] 端口 19101-19103 / 19201-19203 空闲（或让脚本自动选随机端口）
[ ] 终端字号放大到 16pt+，窗口至少 120x40；关掉会刷屏的其它任务
[ ] 不设置 NO_COLOR；如果要录屏，先跑一次 --ci 确认退出码 0
```

### 0.4 开场白 / 收尾白（可直接念）

- 开场（约 20 s）：“这是一个 BusTub 内核 + 自研 Raft 复制层的系统。我不跑测试、不贴 PASS 列表，
  直接用 3 个真实进程演 5 件事：能写、能故障切换、能恢复、能做 PITR、有指标。每一步都有脚本断言，
  失败会保留现场。”
- 收尾（约 20 s）：“5 件事全部由断言兜底；脚本纯执行 10 秒左右，连续 3 次验收、无残留进程；
  边界我也写在最后：单机 3 进程、file:// 本地对象存储、没有成员变更，这些不夸大。”

---

## 1. 范围、前提与“不证明”的事

### 1.1 环境前提

| 项 | 要求 | 检查命令 |
|---|---|---|
| OS | **WSL2 Ubuntu 或 Linux**（本 demo 不支持 Windows 原生） | `uname -a` |
| 构建 | `build-linux/` 已构建（RelWithDebInfo 即可） | `ls build-linux/bin/bustub-replica` |
| 二进制 | `bustub-replica`、`bustub-sql-client`、`raftctl`、`bustub-pitr` | 四个都 `-x` |
| 运行时 | `bash`、`curl`、`python3`（选端口/解析 JSON 用） | `command -v curl python3` |
| 磁盘 | `/tmp` 可写；本 demo 数据 < 10 MB | `df -h /tmp` |
| 网络 | **不需要外网**，只监听 127.0.0.1 的高位端口 | `ss -ltn` |
| 时间 | 机器时钟正常（PITR timeline 用 epoch ms） | `date` |

构建（如果还没构建，**演示前**做，不要占用 5 分钟）：

```bash
cmake --build build-linux -j"$(nproc)" --target bustub-replica bustub-sql-client raftctl bustub-pitr
```

### 1.2 为什么是“单机 3 进程”

- 3 个独立进程、独立数据目录（WAL/快照/HST）、走真实 TCP RPC，**不是线程模拟**；
- `kill -9` 是真实进程崩溃，重启是真实恢复路径（WAL 重放 + 快照安装 + term 恢复）；
- 单机只能证明**协议与恢复路径正确**，不能证明跨机网络/磁盘故障模型，这一点在 §1.3 明确写出来。

### 1.3 不证明的事（必须主动说，避免被追问翻车）

| 不证明 | 真实边界 | 对应说明 |
|---|---|---|
| 多机部署 / 真实网络分区 | 3 个进程共享同一台机器的 CPU/磁盘/网卡；网络故障用 `raftctl --isolate` 注入（本 demo 不演） | [`docs/展示载体-实时控制台.md`](../../展示载体-实时控制台.md) §7 |
| `file://` 不是 S3/对象存储集群 | 本 build 只有 `LocalObjectStore`（本地目录）；`s3://` 明确 unsupported，不伪造成功 | `src/include/replication/object_store.h` |
| 运行期“连续 WAL 归档” | 活动 WAL 段永不归档（64 MiB 段轮转才封存）；演示数据量小，第 4 幕停机后按 GC 语义播种已封存段再走生产 `--archive-now` 路径 | [`scripts/linux/verify_pitr.sh`](../../../scripts/linux/verify_pitr.sh) 头部边界 |
| 成员变更 / joint consensus | 不支持；`--peers` 固定 | [`docs/整合/32_系统SLO与一致性契约.md`](../32_系统SLO与一致性契约.md) §9 |
| mTLS / 生产级认证 | 演示不开 `--auth-token`；生产必须开 | 同上 §9 |
| 跨地域容灾 / RPO=0 跨机房 | 本地多数派 RPO=0，跨地域不具备 | [`docs/整合/34_崩溃矩阵与恢复语义.md`](../34_崩溃矩阵与恢复语义.md) |
| 性能 / 压测 | 本 demo 不测吞吐、延迟 | 另有 benchmark 脚本，不在 5 分钟内 |
| Windows 原生 | 没有 `bustub-pitr.exe`、没有 `kill -9`、`file://` 路径语义不同 | [`docs/跨平台运行验证-Windows与Linux.md`](../../跨平台运行验证-Windows与Linux.md) |

---

## 2. 入口与参数（脚本的对外契约）

### 2.1 一条命令

```bash
# 完整 5 幕（默认，带 1s 节奏，适合面试）
bash scripts/demo/showcase_system.sh

# CI / 验收：无颜色、无节奏、最后输出 JSON
bash scripts/demo/showcase_system.sh --ci

# 保留现场（成功也保留，用于面试后回看/录屏素材）
bash scripts/demo/showcase_system.sh --keep

# 只演某一类（时间不够时降级）
bash scripts/demo/showcase_system.sh --scenario basic      # 幕1+2+5，约 20 s
bash scripts/demo/showcase_system.sh --scenario ha         # 幕1+2+3+5，约 25 s
bash scripts/demo/showcase_system.sh --scenario recovery   # 幕1+2+4+5，约 25 s
```

### 2.2 参数表

| 参数 | 默认 | 作用 |
|---|---|---|
| `--scenario basic\|ha\|recovery\|all` | `all` | 选择幕组合；`all` = 5 幕全演 |
| `--pace <秒>` | `1.0` | 每步之间停顿；`--ci` 强制 0 |
| `--interactive` | off | 每步回车继续（面试官想自己控制节奏时用） |
| `--ci` | off | 无颜色；人类输出走 stderr；stdout 只输出一行 JSON |
| `--keep` | off | 保留现场目录（失败时无论如何都保留） |
| `--no-color` | off | 关闭 ANSI（`NO_COLOR=1` 等效） |
| `--base-port <P>` | 0（随机） | 固定起始端口；0 = 自动选 6 个空闲端口 |
| `--timeout <秒>` | 15 | 单步超时（等待 readyz/选主/追平） |
| `--deadline <秒>` | 270 | 总时长硬上限；超时跳到收尾并保留现场 |
| `--inject-fail pitr\|leader\|none` | none | 只给验收用：故意让某步失败，验证“失败保留现场 + 非 0 退出” |
| `-h, --help` | — | 打印用法 |

### 2.3 退出码

| 码 | 含义 | 现场 |
|---|---|---|
| 0 | 全部幕 PASS | 默认清理；`--keep` 保留 |
| 1 | 有断言失败（产品/环境问题） | **强制保留**，打印 `DEMO_DIR` 和失败步骤 |
| 2 | 预检失败 / 参数错误（缺二进制、端口被占、Windows 原生） | 不启动任何进程 |
| 3 | `--deadline` 超时 | **强制保留**，打印已完成步骤与卡住的位置 |

---

## 3. 分步手册：动作 / 观察 / 断言 / 失败处理

> 本节是**手动版**，面试前可以照着一条条敲；脚本只是把它自动化。
> 手动版用固定端口（好念、好记）：Raft `19101-19103`，metrics `19201-19203`，恢复节点 `19301/19302`。
> 脚本版用随机空闲端口（防冲突），映射方式不同，动作与断言一致。

### 3.0 公共环境（先执行一次）

```bash
cd /mnt/c/Users/Administrator/Desktop/bustub-master     # WSL 访问 Windows 盘；Linux 原生换成自己的仓库路径
ROOT=$PWD
BIN=$ROOT/build-linux/bin
DEMO=${DEMO:-/tmp/bustub-demo-manual}
rm -rf "$DEMO"; mkdir -p "$DEMO"

PORTS=(19101 19102 19103)
METRICS=(19201 19202 19203)
PEERS="${PORTS[0]},${PORTS[1]},${PORTS[2]}"

start_node() {          # start_node <0|1|2>：启动或重启同一个数据目录
  local i="$1"
  local d="$DEMO/node$i"
  mkdir -p "$d"
  "$BIN/bustub-replica" --id "$i" --port "${PORTS[$i]}" --peers "$PEERS" \
    --metrics-port "${METRICS[$i]}" \
    --db "$d/bustub.db" --raft-data "$d/raft" --snapshot-dir "$d/snap" \
    --hard-state "$d/hs.bin" --archive-dir "$d/wal-archive" \
    --object-store-uri "file://$DEMO/objects" --archive-prefix demo \
    --wait-ms 15000 --serve </dev/null >"$d/node.log" 2>&1 &
  echo $! > "$d/pid"
}

stop_all() {
  for i in 0 1 2; do kill -TERM "$(cat "$DEMO/node$i/pid")" 2>/dev/null || true; done
  sleep 0.5
  for i in 0 1 2; do kill -KILL "$(cat "$DEMO/node$i/pid")" 2>/dev/null || true; done
  wait 2>/dev/null || true
}

raft() { "$BIN/raftctl" --port "${PORTS[0]}" --port "${PORTS[1]}" --port "${PORTS[2]}" "$@"; }
sql()  { "$BIN/bustub-sql-client" --ports "$PEERS" --sql "$1"; }

wait_ready() {          # wait_ready <0|1|2>
  for _ in $(seq 1 100); do
    curl -fsS "http://127.0.0.1:${METRICS[$1]}/readyz" >/dev/null 2>&1 && return 0
    sleep 0.1
  done
  return 1
}

leader_port() { raft --leader; }
leader_idx()  { echo $(( $(leader_port) - 19101 )); }   # 手动版端口连续，可直接减
```

预检（**不要跳过**）：

```bash
# 1) 二进制
for f in bustub-replica bustub-sql-client raftctl bustub-pitr; do
  [ -x "$BIN/$f" ] || { echo "缺少 $BIN/$f，先构建 build-linux"; exit 2; }
done
# 2) 端口占用
ss -ltn | grep -E ':(1910[1-3]|1920[1-3])\b' && { echo "端口被占，换 --base-port 或改 PORTS/METRICS"; exit 2; }
# 3) 残留进程
pgrep -af 'bustub-replica.*bustub-demo' && { echo "有残留，先清理"; exit 2; }
echo "preflight ok"
```

**3 节点启动参数逐个说明**（脚本里是同一组 flag，只有 `--id/--port/--metrics-port` 不同）：

| flag | 本 demo 取值 | 作用 / 注意 |
|---|---|---|
| `--id` | `0 / 1 / 2` | 节点 id，必须落在 `--peers` 的下标范围内 |
| `--port` | `19101 / 19102 / 19103` | Raft 监听端口（TCP，127.0.0.1 高位端口） |
| `--peers` | `19101,19102,19103` | 集群成员端口表；**固定成员，无成员变更** |
| `--metrics-port` | `19201 / 19202 / 19203` | `/metrics` `/healthz` `/readyz` 的 HTTP 端口（0 = 关闭） |
| `--db` | `$DEMO/node<i>/bustub.db` | BusTub SQL 数据库文件 |
| `--raft-data` | `$DEMO/node<i>/raft` | 分段 WAL 目录（`wal-*.log` + `CURRENT` + `wal_timeline.jsonl`） |
| `--snapshot-dir` | `$DEMO/node<i>/snap` | v2 快照目录（`snap-<N>/`） |
| `--hard-state` | `$DEMO/node<i>/hs.bin` | Raft term/voted_for（HST1）；严格 FENCE 的判定依据 |
| `--archive-dir` | `$DEMO/node<i>/wal-archive` | 已封存 WAL 段的归档来源目录（供 `ArchiveCoordinator` 上传） |
| `--object-store-uri` | `file://$DEMO/objects` | 对象存储 URI；本 build 只支持 `file://` 绝对路径 |
| `--archive-prefix` | `demo` | 对象 key 前缀（对象树：`demo/snapshots/`、`demo/wal/`） |
| `--wait-ms` | `15000` | 启动时等选主的最长时间；超时则启动失败 |
| `--serve` | 固定 | 常驻运行（stdin EOF 后不退出）；配合 `</dev/null` 防止终端干扰 |
| `--auth-token` | **不传** | 本 demo 本机演示不开；生产必须开（Q&A 会问） |
| `--pid-file` | 可选 | 写 pid；脚本用 `$!` 记录，不依赖它 |

### 3.1 幕 1：启动 3 节点（0:00–1:00）

**动作**

```bash
start_node 0; start_node 1; start_node 2
for i in 0 1 2; do
  wait_ready "$i" && echo "node$i /readyz=ready" || { echo "node$i NOT READY"; tail -20 "$DEMO/node$i/node.log"; }
done
raft --wait-leader --timeout-ms 10000      # 打印 leader 端口
raft --status                              # 每个节点一行
```

**观察输出（真实样例，端口/term 每次会变）**

```text
node0 /readyz=ready
node1 /readyz=ready
node2 /readyz=ready
19102
19101 role=0 leader=1 term=1 log=1 commit=1
19102 role=2 leader=1 term=1 log=1 commit=1
19103 role=0 leader=1 term=1 log=1 commit=1
```

> `raftctl --status` 的 role 编码：`0=FOLLOWER`、`1=CANDIDATE`、`2=LEADER`；
> `leader=` 是 leader 的 **node id**（0/1/2），不是端口。脚本会翻译成人类可读的 `LEADER/FOLLOWER`。
> **term 不要写死**：首次选举可能 1 轮也可能 2 轮，所以初始 `term` 可能是 1 或 2；
> 断言只要求“恰好 1 个 leader + commit≥1 + term 单调递增”，不比较具体数字。

**断言**

| 断言 | 期望 | 说明 |
|---|---|---|
| A1.1 | 3 个 `/readyz` 都是 HTTP 200，body 为 `ready` | `/readyz` 四态语义见 §3.5 |
| A1.2 | `raftctl --leader` 在 10 s 内返回，且端口 ∈ `{19101,19102,19103}` | 有且只有一个 leader |
| A1.3 | `--status` 恰好一行 `role=2`，其余 `role=0` | 不允许双 leader |
| A1.4 | leader 的 `raft_commit_index >= 1` | 选举后 no-op 已提交（等 3 s 轮询） |
| A1.5 | 3 个进程都在（`kill -0 $(cat pid)`） | 没有启动即崩 |

**失败处理**

| 现象 | 排查 | 恢复 |
|---|---|---|
| 端口被占 | `ss -ltnp \| grep -E ':(1910[1-3]|1920[1-3])'` | 改 `PORTS/METRICS`（脚本自动换随机端口） |
| `/readyz` 超时 | `tail -40 "$DEMO/node$i/node.log"` | 常见：`wal hole`/`term_fence`（数据目录不干净）→ `rm -rf "$DEMO/node$i"` 重来 |
| 无 leader | 确认 3 个进程都活着、`--peers` 一致 | 等 15 s；仍无 → 全部重启，打印 3 份日志 |
| 启动即退出 | 看 node.log 第一屏 | 缺目录权限 / 端口冲突 / 硬状态损坏；按日志修 |
| 超过 20 s | `--status` 看是否只有 2 个节点 | 少起的节点补起；不要带病进入下一幕 |

**讲解台词**

> “3 个进程各自有自己的 WAL、快照目录和硬状态文件；起来之后自动选主，现在是 node1 leader、term=1。
> 注意 `commit=1`：Raft 选主后会先提交一条 no-op，再对外服务。”

### 3.2 幕 2：SQL 写入（1:00–2:00）

**动作**

```bash
sql "CREATE TABLE demo(v int);"
for i in $(seq 0 9); do sql "INSERT INTO demo VALUES ($i);" >/dev/null || echo "insert $i FAILED"; done
sql "SELECT COUNT(*) FROM demo;"
sql "SELECT SUM(v) FROM demo;"
raft --wait-log 12 --timeout-ms 5000
curl -fsS "http://127.0.0.1:${METRICS[$(leader_idx)]}/metrics" \
  | grep -E '^(raft_commit_index|raft_last_applied|raft_apply_lag)'
```

**观察输出**

```text
OK
10
OK
45
OK
ok log>=12
raft_commit_index{node="1"} 12
raft_last_applied{node="1"} 12
raft_apply_lag{node="1"} 0
```

> `bustub-sql-client` 的语义：先输出查询结果行，**最后一行固定是 `OK`**；
> 所以脚本取“第一行”做标量断言，不能把 `OK` 当结果。

**断言**

| 断言 | 期望 |
|---|---|
| A2.1 | `CREATE TABLE` 输出含 `OK`，退出码 0 |
| A2.2 | 10 条 INSERT 全部 `OK` |
| A2.3 | `COUNT(*) = 10` |
| A2.4 | `SUM(v) = 45` |
| A2.5 | 3 节点 `log_size >= 12`（`raftctl --wait-log 12`） |
| A2.6 | leader `commit_index == last_applied`（12），`raft_apply_lag = 0` |

**失败处理**

| 现象 | 排查 | 恢复 |
|---|---|---|
| `ERROR: no leader / timeout` | leader 是否存活、`--status` | 等选主完成重试一次；仍失败按幕 1 处理 |
| `ERROR: <SQL 错误>` | SQL 语法/表已存在 | `CREATE TABLE` 重复 → 清 `$DEMO` 重来（演示必须从空库开始） |
| 某条 INSERT 失败 | 该条重试一次 | 连续失败 → 打印 leader 日志，终止并保留现场 |
| `COUNT` 少于预期 | 客户端写超时但服务端可能已提交 | 重新查询一次再判定；不要盲目重放（会重复行） |

**讲解台词**

> “写路径是：客户端把 SQL 发给 leader，leader 追加 WAL 并 fsync，复制到多数派后 commit，
> apply 到 SQL 状态机之后才回 ACK。所以 `commit == applied`、`apply_lag=0` 是写成功的证据。”

### 3.3 幕 3：kill follower / kill leader / 重启追平（2:00–3:00）

> 顺序很重要：**先挂 follower → 写 → 重启 follower 追平 → 再挂 leader**。
> 不能连续挂两个（3 节点只剩 1 个就没有多数派，写会失败——这本身是正确行为，但演示会卡住）。

**动作（一）：kill follower，继续写**

```bash
L=$(leader_idx); F=$(( (L + 1) % 3 ))
echo "leader=node$L follower=node$F"
kill -9 "$(cat "$DEMO/node$F/pid")"
for i in $(seq 10 14); do sql "INSERT INTO demo VALUES ($i);" >/dev/null || echo "insert $i FAILED"; done
sql "SELECT COUNT(*) FROM demo;"        # 期望 15
```

**动作（二）：重启 follower，等追平**

```bash
start_node "$F"
wait_ready "$F" && echo "node$F /readyz=ready"
raft --wait-log 17 --timeout-ms 10000    # 期望 ok log>=17
```

**动作（三）：kill leader，等新 leader**

```bash
kill -9 "$(cat "$DEMO/node$L/pid")"
raft --wait-leader --timeout-ms 10000    # 打印新 leader 端口
NEW=$(leader_idx); echo "new leader=node$NEW"
raft --status
sql "SELECT COUNT(*) FROM demo;"         # 期望 15
```

**动作（四）：重启旧 leader，等追平**

```bash
start_node "$L"
wait_ready "$L" && echo "node$L /readyz=ready"
raft --wait-log 18 --timeout-ms 10000    # 新 term 的 no-op 也复制齐
raft --status
```

**观察输出（真实样例）**

```text
leader=node1 follower=node2
15
OK
node2 /readyz=ready
ok log>=17
new leader=node0
19101 role=2 leader=0 term=2 log=18 commit=18
19102 unreachable
19103 role=0 leader=0 term=2 log=18 commit=18
15
OK
node1 /readyz=ready
ok log>=18
19101 role=2 leader=0 term=2 log=18 commit=18
19102 role=0 leader=0 term=2 log=18 commit=18
19103 role=0 leader=0 term=2 log=18 commit=18
```

**断言**

| 断言 | 期望 | 说明 |
|---|---|---|
| A3.1 | kill 前剩余存活节点数 = 3；kill follower 后 = 2 | 防止“已经挂了一个又挂 leader” |
| A3.2 | kill follower 后写 5 行成功，`COUNT=15` | 2/3 多数派仍可写 |
| A3.3 | 重启 follower 后 `/readyz=ready` 且 `--wait-log 17` 通过 | 追平不是“看起来活着” |
| A3.4 | kill leader 后 5 s 内出现新 leader，且 `NEW != L` | 自动重选 |
| A3.5 | 新 leader `raft_term > 旧 term`（例如 1→2 或 1→3） | term 单调（不写死具体值） |
| A3.6 | failover 后 `COUNT=15`（数据不丢） | 已 ACK 的写不丢 |
| A3.7 | 旧 leader 重启后 `/readyz=ready` 且 `--wait-log 18` 通过 | 崩溃节点追平 |
| A3.8 | 整个幕 3 ≤ 5 s（脚本计时）；目标 ≤ 3 s | 面试时间预算 |
| A3.9 | 写入失败次数 = 0 | 客户端在切换窗口内会自动重试 |

**失败处理**

| 现象 | 排查 | 恢复 |
|---|---|---|
| 只剩 1 个节点还活着 | `raft --status` + `kill -0` | 立即补起一个节点，等多数派恢复再继续；**不要继续 kill** |
| 10 s 内没有新 leader | 确认剩余 2 个进程都活着；看 CPU 是否被其它任务占满 | 再等 5 s；仍无 → 打印两份日志，终止并保留现场 |
| 重启节点端口被占 | 旧进程可能没退干净：`kill -0 $(cat pid)` | 等旧进程退出（`wait`）再 `start_node`；必要时 `kill -9` 后重试 |
| `--wait-log` 超时 | `/metrics` 看 `raft_follower_lag_entries`；看新 leader 是否在复制 | 重试一次；仍失败 → 失败保留现场（可能是磁盘/CPU 抖动） |
| 选举抖动（term 跳 2 次） | 日志里 `election_abort` | 只要最终有 leader、数据一致，仍算 PASS；脚本记录 `term_changes` 供复盘 |

**讲解台词**

> “现在 3 节点挂了 1 个，剩 2 个还是多数派，所以写继续成功——这就是 3 副本的可用性边界。
> 然后我把 leader 也 kill 掉，剩下两个节点在几百毫秒内选出新 leader，term 递增（1→2 或 1→3，
> 取决于首次选举轮数），之前提交的 15 行一条不少。最后我把旧 leader 重启，它从自己的 WAL 恢复并追平。”
>
> **注意**：上面样例里的 `term=2` 只是其中一次运行；重启旧节点时它可能先发起一轮选举，
> 使 term 再 +1。断言只检查“term 严格递增 + 最终有 leader + 数据一致”，不写死 term。

### 3.4 幕 4：快照 + `file://` 归档 + PITR（3:00–4:00）

> 这一幕是“恢复能力”的核心。**关键口径**：先快照（10+5=15 行，index=N），再写 5 行（20 行），
> 然后 PITR 到“快照后第 3 条写”的 index，恢复结果应当是 **18 行、SUM=153**，最后 2 行被裁掉。
> 目标 index 不靠猜：`TARGET = SNAP_INDEX + 3`（快照后没有新的 no-op，写入连续）。

#### 3.4.1 触发快照

```bash
CUR=$(leader_idx); echo "snapshot leader=node$CUR"   # 重启旧 leader 后 leader 可能变过，这里重新取
SNAP_OUT=$(raft --snapshot); echo "$SNAP_OUT"
SNAP_INDEX=$(sed -n 's/.*index=\([0-9][0-9]*\).*/\1/p' <<<"$SNAP_OUT" | head -1)
LEADER_SNAP_DIR="$DEMO/node$CUR/snap"
ls "$LEADER_SNAP_DIR/snap-$SNAP_INDEX"
cat "$LEADER_SNAP_DIR/snap-$SNAP_INDEX/MANIFEST"
```

**观察输出**

```text
snapshot index=18 bytes=139614
MANIFEST  state.bin
version=2
last_index=18
last_term=2
state_bytes=139614
state_crc=<8 位 hex，每次运行不同>
```

> `snap-<N>` 是**不可变世代**；`MANIFEST` 里 `last_index/last_term/state_bytes/state_crc` 是恢复时的校验依据。
> **N 不要写死**：通常 `N=18`（1 条初始 no-op + CREATE + 15 条 INSERT + 1 条重选 no-op）；
> 如果重启旧节点时触发了额外选举，会多一条 no-op，`N=19`。脚本一律用解析到的 `SNAP_INDEX`，
> 并且 `TARGET = SNAP_INDEX + 3` 动态计算，所以行数/SUM 的断言不受影响（仍是 18 行 / SUM 153）。
> `last_term` 同样以实际为准（2 或 3）。

#### 3.4.2 等运行期自动归档（`ArchiveCoordinator`，周期 5 s）

```bash
for _ in $(seq 1 80); do
  [ -f "$DEMO/objects/demo/snapshots/snap-$SNAP_INDEX/MANIFEST" ] && break
  sleep 0.1
done
find "$DEMO/objects" -type f | sort
```

**观察输出**

```text
demo/snapshots/snap-18/ARCHIVE_META
demo/snapshots/snap-18/MANIFEST
demo/snapshots/snap-18/state.bin
```

#### 3.4.3 快照后写 5 行（给 PITR 留“可回滚的尾巴”）

```bash
for i in $(seq 15 19); do sql "INSERT INTO demo VALUES ($i);" >/dev/null || echo "insert $i FAILED"; done
sql "SELECT COUNT(*) FROM demo;"   # 20
sql "SELECT SUM(v) FROM demo;"     # 190
```

#### 3.4.4 停机前采集指标（幕 5 回放用）

```bash
for i in 0 1 2; do
  curl -fsS "http://127.0.0.1:${METRICS[$i]}/metrics" >"$DEMO/metrics-node$i.txt"
done
```

#### 3.4.5 停 3 节点（优雅停机优先，再兜底 KILL）

```bash
stop_all
pgrep -af "bustub-replica.*$DEMO" || echo "cluster stopped, no residual"
```

#### 3.4.6 WAL 归档（先说明边界，再执行）

> 边界：**活动 WAL 段永不归档**（默认 64 MiB 才轮转）；演示数据量远小于一个段，所以运行期不会产生
> `wal/` 归档。这里按 `WalLog::TruncateBefore` 的 GC 语义，把**已停机 leader 的真实段 + timeline**
> 复制进 `--archive-dir`，再走**生产同源**的 `--archive-now`（`ArchiveCoordinator::RunOnce`）上传。
> 不是 mock：对象存储里的 WAL 段、timeline、manifest 都是真实文件。

```bash
LEADER_DIR="$DEMO/node$CUR"          # CUR 在 §3.4.1 重新取过（快照时 leader）
mkdir -p "$LEADER_DIR/wal-archive"
cp -p "$LEADER_DIR"/raft/wal-*.log "$LEADER_DIR/wal-archive/"
cp -p "$LEADER_DIR/raft/wal_timeline.jsonl" "$LEADER_DIR/wal-archive/"

"$BIN/bustub-replica" --id 0 --port "${PORTS[0]}" --peers "${PORTS[0]}" \
  --db "$LEADER_DIR/bustub.db" --raft-data "$LEADER_DIR/raft" \
  --snapshot-dir "$LEADER_DIR/snap" --hard-state "$LEADER_DIR/hs.bin" \
  --archive-dir "$LEADER_DIR/wal-archive" \
  --object-store-uri "file://$DEMO/objects" --archive-prefix demo --archive-now

find "$DEMO/objects" -type f | sort
cat "$DEMO/objects/demo/wal/wal_archive.manifest"
```

**观察输出**

```text
bustub-replica: archive-now ok
demo/snapshots/snap-18/ARCHIVE_META
demo/snapshots/snap-18/MANIFEST
demo/snapshots/snap-18/state.bin
demo/wal/wal-000000001.log
demo/wal/wal_archive.manifest
demo/wal/wal_timeline.jsonl

format=1
segment_count=1
first_index=1
last_index=23
total_bytes=...
timeline=wal_timeline.jsonl bytes=... records=23 first_index=1 last_index=23 ...
segment=wal-000000001.log start_index=1 last_index=23 records=23 ...
```

#### 3.4.7 PITR 到 `--target-index`

```bash
TARGET=$((SNAP_INDEX + 3))
echo "target-index=$TARGET (snapshot=$SNAP_INDEX + 3)"

"$BIN/bustub-pitr" restore \
  --object-store-uri "file://$DEMO/objects" --archive-prefix demo \
  --target-index "$TARGET" --out "$DEMO/restore"

cat "$DEMO/restore/PITR_INFO"
```

**观察输出**

```text
[pitr] restored snapshot=18 (term=2) target=21 last_index=21 to /tmp/.../restore
[pitr] mode=snapshot+truncated_wal records_replayed=3 segments_emitted=1 hard_state_term=2 voted_for=-1
[pitr] layout: .../restore/snap/snap-18/ (kept) + .../restore/raft/ (CURRENT.base_index=18) + .../restore/hard_state.bin (term=2 voted_for=-1)
[pitr] start with: replicationd --id 0 ...          ← 不要照抄这行！

format=1
restore_mode=snapshot+truncated_wal
snapshot_index=18
snapshot_term=2
target_index=21
target_term=2
last_wal_index=21
last_wal_term=2
records_replayed=3
segments_emitted=1
hard_state_term=2
voted_for=-1
state_machine=kv
```

> **PITR 状态机坑（必须知道）**：`bustub-pitr` 打印的 “start with: replicationd …” 是给 kv/log 状态机的
> 通用提示；**SQL 数据必须用 `bustub-replica` 启动**（只有它装配 SQL 状态机）。
> `PITR_INFO.state_machine=kv` 只是元数据，不代表恢复出来的数据是 kv。
> 上面的 `*_term` 数字只是示例（取决于选举轮数）；断言用 `hard_state_term >= snapshot_term`、
> `voted_for=-1` 和“恢复后 term 不回退”，不写死具体 term。

#### 3.4.8 启动恢复节点并查询

```bash
mkdir -p "$DEMO/restore/db"
"$BIN/bustub-replica" --id 0 --port 19301 --peers 19301 --metrics-port 19302 \
  --db "$DEMO/restore/db/bustub.db" --raft-data "$DEMO/restore/raft" \
  --snapshot-dir "$DEMO/restore/snap" --hard-state "$DEMO/restore/hard_state.bin" \
  --wait-ms 15000 --serve </dev/null >"$DEMO/restore.log" 2>&1 &
echo $! > "$DEMO/restore.pid"

for _ in $(seq 1 100); do curl -fsS http://127.0.0.1:19302/readyz >/dev/null 2>&1 && break; sleep 0.1; done
curl -s http://127.0.0.1:19302/readyz
"$BIN/bustub-sql-client" --ports 19301 --sql "SELECT COUNT(*) FROM demo;"    # 18
"$BIN/bustub-sql-client" --ports 19301 --sql "SELECT SUM(v) FROM demo;"      # 153
"$BIN/bustub-sql-client" --ports 19301 --sql "SELECT v FROM demo;" \
  | grep -E '^[0-9]+$' | sort -n | paste -sd,                              # 0,1,...,17
```

**观察输出**

```text
ready
18
OK
153
OK
0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17
```

**断言**

| 断言 | 期望 | 说明 |
|---|---|---|
| A4.1 | `snapshot index > 0`；`snap-N/{MANIFEST,state.bin}` 存在；`MANIFEST.last_index=N` | 快照真实落盘 |
| A4.2 | 8 s 内 `objects/demo/snapshots/snap-N/{MANIFEST,state.bin,ARCHIVE_META}` 出现 | 运行期归档真的在跑 |
| A4.3 | `ARCHIVE_META.index/term/bytes/state_crc` 与 `MANIFEST` 一致 | 归档可校验，不是“传了个空壳” |
| A4.4 | 快照后写入成功，`COUNT=20`、`SUM=190` | 给 PITR 留尾巴 |
| A4.5 | 停机后 `pgrep` 无 demo 进程；`--archive-now` 退出码 0 | 归档路径无进程竞争 |
| A4.6 | 对象存储出现 `wal/wal_archive.manifest`、`wal_timeline.jsonl`、至少 1 个 `wal-*.log`；manifest `last_index > N` | WAL 归档覆盖快照之后 |
| A4.7 | `bustub-pitr` 退出码 0；`PITR_INFO.snapshot_index=N`、`target_index=last_wal_index=TARGET`、`records_replayed=3`、`restore_mode=snapshot+truncated_wal` | 精确截断 |
| A4.8 | `PITR_INFO.hard_state_term >= snapshot_term`、`voted_for=-1` | term 不回退 |
| A4.9 | 恢复节点 `/readyz=ready`；`COUNT=18`、`SUM=153`、行集合 `0..17` 精确匹配 | 恢复内容正确 |
| A4.10 | 恢复节点 `raft_term >= PITR_INFO.hard_state_term` | 启动后 term 不回退 |
| A4.11 | 整个幕 4 ≤ 30 s（实测约 5 s） | 时间预算 |

**失败处理（PITR 退出码要背下来）**

| 现象 | 根因 | 处理 |
|---|---|---|
| `pitr` 退出码 **2** | 用法错 / `--out` 非空 / URI 不支持（不是 `file://`） | `rm -rf "$DEMO/restore"`；检查 URI 必须是绝对路径 `file:///...` |
| 退出码 **3** | 归档里没有快照世代，或 timeline 缺失/损坏 | 看 `find "$DEMO/objects"`；重新 `--archive-now`；确认 snapshot 已归档 |
| 退出码 **4** | `target <= snapshot_index`（恢复到快照点不是 PITR） | 检查 `SNAP_INDEX` 是否解析错；确认快照后确实写了 5 行 |
| 退出码 **5** | WAL 段缺段/不连续 | 确认 `cp` 了**所有** `wal-*.log`；重跑 `--archive-now` |
| 退出码 **6** | WAL 段头/记录 CRC 损坏 | 数据目录可能被并发写；停机后重拷重跑 |
| 退出码 **7** | WAL 在 target 之前结束 | target 超过 WAL 最后 index；检查 `wal_archive.manifest.last_index` |
| 恢复节点 `/readyz=503` body=`fenced` | HST1 缺失或 term 回退（严格 FENCE，正确行为） | 说明恢复目录被改坏；重跑 PITR，不要手工改 `hard_state.bin` |
| 恢复节点 `/readyz=503` body=`no leader` | 单节点选主中 | 等 15 s；仍不行看 `restore.log` 是否有 `recovery_fence` |
| `COUNT` 不是 18 | target 算错/归档不完整 | 打印 `PITR_INFO` 与对象树，保留现场，不要重跑覆盖 |

**讲解台词**

> “快照把前 15 行压成一个不可变世代，并自动上传到 `file://` 对象存储；快照之后我又写了 5 行。
> 现在我要恢复到‘只保留 18 行’的那个日志下标（target=21）：`bustub-pitr` 拿快照 + 截断到 target index 的 WAL，
> 恢复出来的节点查询是 18 行、SUM 153——最后两行（18、19）被精确裁掉了。PITR 不是‘恢复整个库’，
> 是恢复到某个精确的日志下标。”

### 3.5 幕 5：`/readyz`、`/metrics` 与边界（4:00–5:00）

#### 3.5.1 `/readyz` 四态（面试常问）

```bash
curl -s -w ' HTTP:%{http_code}\n' http://127.0.0.1:19302/readyz    # 恢复节点：ready HTTP:200
curl -s -w ' HTTP:%{http_code}\n' http://127.0.0.1:19302/healthz   # 恒 200 ok（只证明进程活）
```

| 状态 | HTTP | body | 触发条件（优先级从上到下） |
|---|---|---|---|
| `fenced` | 503 | `fenced` | SQL 状态机 FENCE / 安装快照 FENCE（数据安全终态，优先级最高） |
| `raft not started` | 503 | `raft not started` | Build 成功但未 Start / Stop 之后 |
| `no leader` | 503 | `no leader` | 选主中 / 无多数派 / 被隔离 |
| `ready` | 200 | `ready` | 进程活 && 未 FENCE && Raft 已启动 && 有 leader |

> 实现是唯一判定函数 `EvaluateReadiness`（[`src/replication/readiness.cpp`](../../../src/replication/readiness.cpp)），
> 两个入口（`bustub-replica` 与 `replicationd`）共用，不是各写一套。

#### 3.5.2 `/metrics` 关键指标（本 demo 期望值）

```bash
# 恢复节点
curl -fsS http://127.0.0.1:19302/metrics \
  | grep -E '^(raft_term|raft_role|raft_commit_index|raft_last_applied|raft_snapshot_index)'
# 停机前采集的 3 份指标回放
grep -hE '^(raft_apply_lag|raft_follower_lag_entries|raft_propose_failures_total|raft_persist_errors|wal_segments|raft_snapshot_index|archive_last_snapshot_index|archive_lag_seconds|archive_failures_total)' "$DEMO"/metrics-node*.txt
```

**观察输出**

```text
raft_term{node="0"} 3 或 4（取决于选举轮数）
raft_role{node="0"} 2
raft_commit_index{node="0"} 22
raft_last_applied{node="0"} 22
raft_snapshot_index{node="0"} 18

raft_apply_lag{node="0"} 0
raft_apply_lag{node="1"} 0
raft_apply_lag{node="2"} 0
raft_follower_lag_entries{node="1",peer="0"} 0
raft_propose_failures_total{node="1"} 0
raft_persist_errors{node="1"} 0
wal_segments{node="1"} 1
archive_last_snapshot_index 18
archive_lag_seconds 0
archive_failures_total 0
```

> 恢复节点启动后会选主并提交一条 no-op，所以 `commit = target + 1`（21+1=22）；
> `raft_snapshot_index` 仍是 18（快照 base）。term 每次可能不同，断言只要求 `>= PITR_INFO.hard_state_term`。

| 指标 | 类型 | 本 demo 期望 | 告警建议（面试可讲） |
|---|---|---|---|
| `raft_term` / `raft_role` | gauge | leader=2，term 随选举递增 | 频繁跳变 → 选举不稳 |
| `raft_commit_index` / `raft_last_applied` | gauge | 两值相等（23/23；恢复节点 22/22，含启动 no-op） | 差值持续 >0 说明 apply 卡住 |
| `raft_apply_lag` | gauge | 0 | 持续 >0 → 状态机慢/卡死 |
| `raft_follower_lag_entries` | gauge（per-peer） | 追平后 0 | 持续增长 → follower 落后/网络差 |
| `raft_propose_failures_total` | counter | 0 | 上升 → 无 leader/落盘失败/超时 |
| `raft_persist_errors` | gauge | 0 | >0 → 磁盘问题（最高优先级告警） |
| `wal_segments` / `wal_bytes` | gauge | ≥1 / >0 | 段数持续涨 + `raft_wal_base_index` 不动 → GC/快照没跑 |
| `raft_snapshot_index` | gauge | = 快照 N（18） | 长期不动 → 快照没触发 |
| `archive_last_snapshot_index` | gauge | = 18 | 落后于本地 snapshot → 归档慢 |
| `archive_lag_seconds` | gauge | 0（<10 均可） | 持续 >60 → 对象存储/网络问题 |
| `archive_failures_total` | counter | 0 | 上升 → 归档失败（重试 3 次后放弃） |
| `archive_queue_depth` | gauge | 0 | 持续 >0 → 归档积压 |

> 指标全集与含义见 [`docs/指标说明.md`](../../指标说明.md)；归档指标注册点见
> `src/bustub_replica/archive_coordinator.cpp` 的 `RegisterMetrics`。

#### 3.5.3 可选 15 秒：FENCE 负例（证明“不安全恢复会被拒绝”）

```bash
# 先停掉恢复节点，再复制一份目录
kill -9 "$(cat "$DEMO/restore.pid")" 2>/dev/null || true
cp -a "$DEMO/restore" "$DEMO/fence"
rm -rf "$DEMO/fence/db"                                   # 和 verify_pitr.sh 一样：db 从空开始，避免旧 DB 干扰
rm -f "$DEMO/fence/hard_state.bin" "$DEMO/fence/raft/hard_state.bin"

"$BIN/bustub-replica" --id 0 --port 19311 --peers 19311 \
  --db "$DEMO/fence/db/bustub.db" --raft-data "$DEMO/fence/raft" \
  --snapshot-dir "$DEMO/fence/snap" --hard-state "$DEMO/fence/hard_state.bin" \
  --wait-ms 5000 --serve </dev/null >"$DEMO/fence.log" 2>&1
echo "rc=$?"; grep -E 'term_fence|hard_state_fence' "$DEMO/fence.log"
```

**期望**：`rc=2`，日志含 `term_fence` / `hard_state_fence`（拒绝启动，而不是带病启动）。

#### 3.5.4 收尾（证明“无残留”）

```bash
kill -9 "$(cat "$DEMO/restore.pid")" 2>/dev/null || true
pgrep -af "bustub-replica.*$DEMO" || echo "无残留 bustub-replica 进程"
ss -ltn | grep -E ':(1910[1-3]|1920[1-3]|1930[12]|19311)\b' || echo "无残留监听端口"
echo "证据目录：$DEMO"
```

**断言**

| 断言 | 期望 |
|---|---|
| A5.1 | 恢复节点 `/readyz` 200 `ready`；`/healthz` 200 `ok` |
| A5.2 | 所有存活节点 `raft_apply_lag=0`；`raft_persist_errors=0`；`raft_propose_failures_total=0` |
| A5.3 | `archive_failures_total=0`；`archive_lag_seconds < 10`；`archive_last_snapshot_index=N` |
| A5.4 | 恢复节点 `raft_term >= 2`（= PITR_INFO.hard_state_term 或更高） |
| A5.5 | 可选 FENCE：`rc=2` 且日志含 `term_fence/hard_state_fence` |
| A5.6 | 收尾后无 demo 进程、无 demo 端口监听；现场目录路径已打印 |

**讲解台词**

> “最后看指标：`apply_lag=0` 说明状态机跟上了，`archive_failures_total=0` 说明归档没有失败，
> `archive_last_snapshot_index` 和本地快照对齐。`/readyz` 不是简单的端口探活，它区分
> fenced / no leader / raft not started / ready 四态，FENCE 的优先级最高——这是数据安全语义。”

---

## 4. 脚本结构建议：`scripts/demo/showcase_system.sh` + lib

### 4.1 文件树

```text
scripts/demo/
  showcase_system.sh      # 入口：参数、5 幕编排、步骤输出、摘要/JSON（约 250-350 行）
  lib_demo.sh             # 公共：颜色/日志/断言/临时目录/端口/进程/HTTP/SQL/metrics/JSON（约 250 行）
  lib_pitr.sh             # 快照/归档/PITR/FENCE（从 verify_pitr.sh 移植，约 120-180 行）
  README.md               # 用法、5 分钟讲稿、排障、验收记录
```

不放进 `scripts/linux/`：`scripts/linux/` 是“验证/CI 脚本”集合（`verify_*`），
`scripts/demo/` 是“给人看的演示”集合；两者失败语义不同（验证脚本统计 PASS/FAIL，演示脚本要保留现场、可 --ci）。

### 4.2 `showcase_system.sh` 主流程（伪代码）

```bash
main() {
  parse_args "$@"
  demo_init            # 颜色、DEMO_DIR、trap、计时
  preflight || exit 2  # 二进制/端口/残留/平台

  step 1 "启动 3 节点"      do_start_cluster
  step 2 "SQL 写入"         do_sql_write
  [[ "$SCENARIO" =~ ha|all ]]       && step 3 "kill follower / leader / 重启追平" do_failover
  [[ "$SCENARIO" =~ recovery|all ]] && step 4 "快照 / file:// 归档 / PITR"        do_pitr
  step 5 "readyz / metrics / 边界" do_metrics_boundary

  finish   # 摘要 + JSON + 退出码；失败时保留现场
}
```

### 4.3 `lib_demo.sh` 函数清单

| 函数 | 签名 | 职责 |
|---|---|---|
| `demo_init` | `demo_init` | 初始化 `DEMO_DIR=$(mktemp -d /tmp/bustub-demo-XXXX)`、颜色、`START_MS`、`trap cleanup EXIT INT TERM` |
| `preflight` | `preflight` | 检查 4 个二进制、curl/python3、平台、端口、残留进程；失败返回 2 |
| `pick_ports` | `pick_ports <n>` | 用 python3 绑定 0 端口拿 n 个空闲端口（同 `verify_pitr.sh:135`） |
| `start_node` | `start_node <id>` | 按固定参数启动/重启节点；`echo $! > "$DEMO/node$id/pid"` |
| `stop_node` | `stop_node <id> [signal]` | 默认 TERM→KILL；`wait` 收尸 |
| `wait_readyz` | `wait_readyz <metrics_port> [tries]` | 轮询 `/readyz`，不 sleep 固定值（同 `verify_pitr.sh:169`） |
| `wait_leader` | `wait_leader` | 轮询 `raftctl --leader`（同 `verify_pitr.sh:179`） |
| `wait_log` | `wait_log <n> [timeout_ms]` | 包装 `raftctl --wait-log`，失败重试 1 次 |
| `leader_port` / `leader_idx` | — | 端口↔node id 映射（随机端口时用查表） |
| `sql_exec` | `sql_exec <sql>` | 调 `bustub-sql-client --ports ... --sql ...`；返回码 + 输出 |
| `sql_scalar` | `sql_scalar <sql>` | 取第一行去空白（同 `verify_pitr.sh:195`） |
| `sql_rows` | `sql_rows <table>` | 升序逗号串（同 `verify_pitr.sh:198`） |
| `metric_value` | `metric_value <metrics_port> <name>` | `curl /metrics \| grep '^name[{ ]' \| awk '{print $NF}'`（**兼容带 label/不带 label**） |
| `metrics_dump` | `metrics_dump <id>` | 把节点 `/metrics` 存到 `$DEMO/metrics-node$id.txt` |
| `assert_eq` / `assert_ge` / `assert_match` | — | 打印 `[PASS]/[FAIL]`、累计 `FAILS`、失败时记录 `last_failure` |
| `step_begin` / `step_end` | `step_begin <n> <title>` | 打印 `[n/5]` 标题、计时、`--pace` 停顿 |
| `emit_json` | `emit_json` | 生成 `$DEMO/demo.json`；`--ci` 时 stdout 只输出这一行 |
| `cleanup` | `cleanup` | kill 所有 PID；`--keep` 或失败时保留并打印路径 |

### 4.4 `lib_pitr.sh` 函数清单

| 函数 | 签名 | 职责 | 来源 |
|---|---|---|---|
| `take_snapshot` | `take_snapshot` | `raftctl --snapshot`，解析 index/bytes | `verify_pitr.sh:304-320` |
| `wait_snapshot_archived` | `wait_snapshot_archived <index> <timeout>` | 等 `objects/<prefix>/snapshots/snap-N/{MANIFEST,state.bin,ARCHIVE_META}` | `verify_pitr.sh:334-350` |
| `verify_archive_meta` | `verify_archive_meta <dir>` | MANIFEST/ARCHIVE_META/state.bin 交叉校验（bytes/crc/term） | `verify_pitr.sh:351-371` |
| `seed_wal_archive` | `seed_wal_archive <leader_dir>` | 把 `wal-*.log` + `wal_timeline.jsonl` 复制进 `wal-archive/` | `verify_pitr.sh:381-399` |
| `archive_now` | `archive_now <leader_dir>` | 生产同源 `--archive-now` 上传；校验对象树 | `verify_pitr.sh:401-421` |
| `pitr_restore` | `pitr_restore <target>` | `bustub-pitr restore --target-index`；解析 `PITR_INFO` | `verify_pitr.sh:703-724` |
| `start_restored_node` | `start_restored_node <dir>` | 用 `bustub-replica` 启动恢复目录（**不是 replicationd**） | `verify_pitr.sh:550-558` |
| `assert_restored_query` | `assert_restored_query <count> <sum> <rows>` | `/readyz` + term floor + COUNT/SUM/rows | `verify_pitr.sh:560-656`（精简） |
| `fence_negative_case` | `fence_negative_case <dir>` | 删 HST1 → 必须拒绝启动（rc=2 + `term_fence`） | `verify_pitr.sh:745-794` |

### 4.5 复用 `scripts/linux/verify_pitr.sh` 的哪些部分（明确到行）

**直接复用（原样搬，只改函数名/注释）**

| `verify_pitr.sh` 位置 | 内容 | 用途 |
|---|---|---|
| L135-161 | `pick_ports`：python3 绑 0 端口取 6 个 | 防端口冲突 |
| L164-190 | `metric` / `wait_readyz` / `wait_leader` | 等待与指标读取 |
| L192-207 | `sql_all` / `sql_scalar` / `sql_rows` / `snapshot_index_of` / `meta_field` | SQL 断言与元数据解析 |
| L236-246 | `start_cluster_node` 的完整参数 | 节点启动参数（本文 §3.0 已固化） |
| L373-421 | 停机 + WAL 段/timeline 播种 + `--archive-now` | 幕 4.6（唯一可行且诚实的 WAL 归档路径） |
| L550-558 | `start_restored_node` | 恢复节点启动 |
| L658-679 | `check_restore_hst`（HST1 合法性） | 可选：幕 5 的 term 不回退断言 |
| L745-794 | `fence_case` | 可选：FENCE 负例（15 秒） |
| L102-132 | `PIDS` + `cleanup` trap 模式 | 无残留进程 |

**改造后复用**

| `verify_pitr.sh` 位置 | 改造点 |
|---|---|
| L560-656 `run_restored_query` | 删掉“再崩一次再重启”的二次验证（时间预算不够），只保留：启动→readyz→term floor→COUNT/SUM/rows |
| L164-167 `metric` | 原实现只匹配带 label 的行（`name{...} value`）；演示要读 `archive_last_snapshot_index 18` 这类无 label 指标 → 统一 `awk '{print $NF}'` |
| L135-161 端口 | 演示默认随机端口，`leader_idx` 用“端口→node id”查表，不能像手动版那样直接减 |

**不复用（明确不搬，避免 5 分钟变 15 分钟）**

| 内容 | 原因 |
|---|---|
| L423-544：解析 WAL 二进制、INSERT 值→index 映射 | 太重（~120 行 python），且演示用 `TARGET = SNAP_INDEX + 3` 已确定；`--scenario recovery` 时口径与 verify_pitr 完全一致（snap=12、target=15、13 行/SUM 78），可直接对照 |
| L681-742：`--snapshot-index` / `--target-time` 两种额外恢复 | 5 分钟只演最核心的 `--target-index`；另两种在 Q&A 里口头说明 |
| L796-797：FENCE 两个负例都跑 | 只留一个“删 HST1”负例（可选） |
| 63 条 PASS 日志 | 演示要“步骤 + 结论”，不是 PASS 刷屏 |

**与 `verify_pitr.sh` 的关系（重要）**

- **不修改 `verify_pitr.sh`**：它是 P0-6 的验证脚本，已有 12 s / 64 断言基线，改它有回归风险。
- `lib_pitr.sh` 是**复制 + 注释来源**（每个函数头写 `来源: scripts/linux/verify_pitr.sh:Lxxx`），先保证 demo 稳定。
- 后续 P2（可选）：把两处公共块抽成 `scripts/demo/lib_pitr.sh` 供 `verify_pitr.sh` source，
  但必须单独跑一轮 `verify_pitr.sh` 回归；**不在本次 5 分钟 demo 范围内**。

### 4.6 关键实现要点

1. **不要 `set -e`**：用 `set -uo pipefail` + 显式断言（同 `verify_pitr.sh`），否则第一个失败就退出，来不及打印现场。
2. **失败保留现场**：`trap cleanup EXIT INT TERM`；`cleanup` 里判断 `KEEP=1 || FAILS>0` → 不删目录并打印路径。
3. **PID 双保险**：`$!` 存数组 + `--pid-file` 落盘；重启节点前先 `wait` 旧 PID，避免端口被旧进程占。
4. **超时全部用轮询**：`wait_readyz` / `wait_leader` / `wait_log`，禁止 `sleep 3` 这种固定等待（选举是随机的，固定 sleep 一定 flaky）。
5. **断言解析真实输出**：COUNT/SUM/rows/metrics 数值都从命令输出解析；不允许“命令退出码 0 就算过”。
6. **颜色**：`[ -t 1 ] && [ -z "${NO_COLOR:-}" ]` 才启用；`--ci/--no-color` 关闭。
7. **JSON**：用 python3 的 `json.dumps` 生成（不要手拼字符串）；`--ci` 时 stdout 只有 JSON，人类输出走 stderr。
8. **表格宽度**：表格单元格只用 ASCII（node/role/term/log/commit/PASS），中文说明放表格外；否则 CJK 宽度会把对齐打乱。
9. **`--deadline` 检查**：每幕开始前检查 `now - START_MS > deadline*1000` → 记 `TIMEOUT`，跳收尾、退出码 3。
10. **随机端口要校验唯一**：python3 一次取 6 个，若重复重新取；启动前再 bind 检查一遍（`verify_pitr.sh` 的做法）。

### 4.7 边界

- demo 只依赖 `build-linux/` 里已有二进制，**不自动构建**（避免演示时编译 30 s+；缺二进制时给构建命令并退出 2）。
- 不写仓库内路径（默认 `/tmp/bustub-demo-*`）；`--out artifacts/demo/<date>` 可选，用于留档。
- 不修改任何源码/CMake/CI；新增文件只有 `scripts/demo/**` 和本文档。

---

## 5. 输出样例

### 5.1 终端彩色（`--pace 1`，示意；实际 ANSI 颜色在方括号内说明）

```text
============================================================================
 BusTub + Raft 复制系统 · 5 分钟演示（能写 / 能切换 / 能恢复 / 能 PITR / 有指标）
============================================================================
[1/5] 启动 3 节点                                    (cyan bold)
  node0 /readyz=ready
  node1 /readyz=ready
  node2 /readyz=ready
  leader=node1 term=1
  PASS 3/3 ready · 1 leader · commit>=1              (green)
[2/5] SQL 写入
  CREATE TABLE demo(v int)                 OK
  INSERT 0..9                              OK
  COUNT(*)=10  SUM(v)=45
  leader commit=applied=12  apply_lag=0
  PASS 10 rows · SUM 45 · commit=applied              (green)
[3/5] kill follower / leader / 重启追平
  kill -9 node2 (follower)  -> 继续写 5 行 OK，COUNT=15
  restart node2             -> readyz=ready，log>=17
  kill -9 node1 (leader)    -> 新 leader=node0 term=2 (0.5s)
  restart node1             -> readyz=ready，log>=18
  PASS 2/3 可用 · 自动选主 · 数据 15 行不丢          (green)
[4/5] 快照 / file:// 归档 / PITR
  snapshot index=18 bytes=139614
  archive -> objects/demo/snapshots/snap-18/{MANIFEST,state.bin,ARCHIVE_META}
  post-snapshot writes 15..19 -> COUNT=20
  stop cluster -> archive-now OK -> objects/demo/wal/{wal-000000001.log,wal_archive.manifest,wal_timeline.jsonl}
  pitr --target-index=21 -> PITR_INFO records_replayed=3
  restore node: COUNT=18 SUM=153 rows=0..17
  PASS 快照 · 归档 · 精确 PITR                          (green)
[5/5] readyz / metrics / 边界
  restored /readyz=ready  /healthz=ok
  raft_apply_lag=0  raft_persist_errors=0  archive_failures_total=0
  archive_last_snapshot_index=18  archive_lag_seconds=0
  FENCE 负例: 删除 HST1 -> rc=2 (term_fence)            (yellow 说明，绿色 PASS)
  PASS 指标断言 6/6 · 无残留进程                         (green)
============================================================================
 RESULT: PASS 5/5   duration=10.7s   DEMO_DIR=/tmp/bustub-demo-20261201-153000
============================================================================
```

> 颜色约定：`[n/5]` 青、`PASS` 绿、`FAIL` 红、提示/边界 黄、指标数值 暗色。
> 无 tty 或 `--no-color` 时全部退化为纯文本。

### 5.2 证据表格（脚本最后打印，也可写进 `summary.md`）

```text
STEP                  RESULT  TIME     EVIDENCE
1 start_cluster       PASS    0.40s    readyz 3/3; leader=node1 term=1; commit>=1
2 sql_write           PASS    2.95s    COUNT=10 SUM=45; commit=applied=12; apply_lag=0
3 failover            PASS    2.23s    2/3 available; new leader=node0 term=2; catch-up log>=18
4 snapshot_pitr       PASS    5.08s    snap-18; target=21; restored COUNT=18 SUM=153
5 metrics_boundary    PASS    0.00s    apply_lag=0; archive_failures=0; no residual (含在幕4)
TOTAL                 PASS    10.7s    /tmp/bustub-demo-20261201-153000
```

### 5.3 `--ci` JSON（stdout 只有这一行，可 `| python3 -m json.tool` / `| jq`）

```json
{
  "schema": "bustub-demo/1",
  "scenario": "all",
  "result": "PASS",
  "started_at": "2026-12-01T15:30:00+08:00",
  "duration_ms": 10700,
  "platform": {"os": "linux", "kernel": "6.18.40.1-microsoft-standard-WSL2", "arch": "x86_64"},
  "steps": [
    {"id": 1, "name": "start_cluster", "ok": true, "duration_ms": 400,
     "observations": {"readyz": "3/3", "leader": "node1", "term": 1},
     "assertions": [{"name": "readyz_3_of_3", "ok": true}, {"name": "single_leader", "ok": true}]},
    {"id": 2, "name": "sql_write", "ok": true, "duration_ms": 2952,
     "observations": {"count": 10, "sum": 45, "commit": 12, "applied": 12, "apply_lag": 0},
     "assertions": [{"name": "count_10", "ok": true}, {"name": "sum_45", "ok": true}]},
    {"id": 3, "name": "failover", "ok": true, "duration_ms": 2230,
     "observations": {"count_after_follower_kill": 15, "new_leader": "node0", "term": 2, "catchup_log": 18},
     "assertions": [{"name": "quorum_write_ok", "ok": true}, {"name": "failover_under_5s", "ok": true}]},
    {"id": 4, "name": "snapshot_pitr", "ok": true, "duration_ms": 5080,
     "observations": {"snapshot_index": 18, "target_index": 21, "restored_count": 18, "restored_sum": 153,
                      "records_replayed": 3},
     "assertions": [{"name": "pitr_exact_truncate", "ok": true}, {"name": "rows_0_17", "ok": true}]},
    {"id": 5, "name": "metrics_boundary", "ok": true, "duration_ms": 0,
     "observations": {"apply_lag": 0, "archive_failures_total": 0, "residual_processes": 0},
     "assertions": [{"name": "no_residual", "ok": true}]}
  ],
  "artifacts": {"dir": "/tmp/bustub-demo-20261201-153000", "keep": false, "json": "demo.json"},
  "failures": []
}
```

> 样例中的 `term` / `commit` 是某次实际运行值；脚本断言只比较“term 单调、commit==applied、COUNT/SUM 精确值”，不写死 term。
> `--ci` 时人类可读日志走 stderr，stdout 只有这一段 JSON，可直接被 CI/验收脚本解析。

### 5.4 现场目录树（`--keep`）

```text
/tmp/bustub-demo-20261201-153000/
├── node0/{bustub.db, raft/{CURRENT,wal-000000001.log,wal_timeline.jsonl,archive_state.json}, snap/snap-18/, hs.bin, wal-archive/, node.log, pid}
├── node1/...
├── node2/...
├── objects/demo/
│   ├── snapshots/snap-18/{MANIFEST, state.bin, ARCHIVE_META}
│   └── wal/{wal-000000001.log, wal_archive.manifest, wal_timeline.jsonl}
├── metrics-node0.txt / metrics-node1.txt / metrics-node2.txt
├── restore/{snap/snap-18/, raft/{CURRENT,wal-*.log}, hard_state.bin, PITR_INFO}
├── restore.log
├── fence.log                  # 可选 FENCE 负例
├── archive_now.log
├── demo.json                  # 机器可读摘要
└── summary.md                 # 人读摘要（步骤表 + 断言表 + 现场路径）
```

### 5.5 失败现场样例（`--inject-fail pitr`）

```text
[4/5] 快照 / file:// 归档 / PITR
  ...
[FAIL] assertion pitr_exit_code: expected 0, got 4
  command: bustub-pitr restore --object-store-uri file:///tmp/.../objects --archive-prefix demo --target-index 18 --out /tmp/.../restore
  stderr : [pitr] target index 18 <= snapshot index 18 (restore to snapshot point is not a PITR replay)
  scene  : /tmp/bustub-demo-20261201-153100 (kept)
  next   : cat /tmp/bustub-demo-20261201-153100/pitr.log
  result : FAIL (1 step failed, 21 assertions passed)
  exit   : 1
```

> 失败时**不删目录**、**不吞退出码**；`--ci` 的 JSON 里 `result=FAIL`、`failures[0]` 含 step/assertion/scene。

---

## 6. 风险与规避

| # | 风险 | 现象 | 根因 | 规避 / 降级 |
|---|---|---|---|---|
| 1 | **端口冲突** | 节点启动即退、`/readyz` 超时、日志 `cannot bind` | 固定端口被其它服务/上一场 demo 占用 | 默认随机 6 端口；`--base-port` 可指定；preflight 用 bind 探测；冲突时自动重取（最多 3 次） |
| 2 | **选举抖动** | 10 s 内无 leader；term 连跳；wait-log 超时 | 3 进程同机、CPU 被抢、随机 election timeout（默认 300 ms） | 全部轮询等待（不 sleep 固定值）；单步超时 15 s + 重试 1 次；演示前关闭其它重负载任务；记录 `term_changes` 供复盘 |
| 3 | **PITR 状态机** | PITR 退出码 2/3/4/5/6/7；恢复节点 FENCE | target ≤ snapshot；timeline/段缺失；用 `replicationd` 启动 SQL 恢复目录；HST1 缺失/term 回退 | 退出码表写进脚本错误信息（§3.4.7）；SQL 恢复必须 `bustub-replica`；`PITR_INFO` 断言 term floor；FENCE 是正确行为，不弱化 |
| 4 | **Windows 不支持** | `bustub-pitr` 不存在；`kill -9`/bash 语义不同；`file://` 路径差异 | 演示脚本依赖 POSIX | README 首行写“仅 WSL2/Linux”；Windows 原生只跑 `build/bin` 的 smoke（[`docs/跨平台运行验证-Windows与Linux.md`](../../跨平台运行验证-Windows与Linux.md)）；preflight 检测 `uname` 不是 Linux 直接退出 2 |
| 5 | **时间超限** | 5 分钟讲不完；某步卡住 | 选举/归档等待、面试官追问 | 脚本纯执行 10.7–12 s；`--pace` 可调；`--deadline 270` 硬超时；`--scenario` 降级；追问时按 §8 答，不跑额外命令 |
| 6 | **进程残留** | 下一场端口冲突；机器变慢 | kill 没杀干净 / 异常退出 | `trap EXIT INT TERM` + PID 文件 + PIDS 数组；收尾 `pgrep` 自检；`--keep` 才保留目录，但进程永远杀 |
| 7 | **快照归档等待** | 8 s 内没等到 `objects/.../snap-N` | ArchiveCoordinator 周期 5 s，或对象存储目录权限 | 等 8 s；超时降级：停机后 `--archive-now` 统一归档（不影响 PITR），并打印 warning |
| 8 | **WAL 活动段不归档** | 运行期 `objects/demo/wal/` 为空 | 64 MiB 段未轮转（活动段永不归档） | 按 §3.4.6 的 GC 语义停机后播种 + `--archive-now`；讲解时主动说这是演示边界，不是 mock |
| 9 | **SQL client 慢** | 20 条 INSERT 约 5 s | 每条 SQL 一个进程（~250 ms 连接/选主） | 预算内；后续可加 `--stdin` 批量模式（P2，不进 5 分钟 demo） |
| 10 | **metrics 解析** | 读不到 `archive_*` | 带 label 行 `name{...} value` 与无 label 行 `name value` 混排 | 统一 `awk '{print $NF}'`；断言前先 `grep` 到行，读不到就 FAIL 并打印该行上下文 |
| 11 | **其它任务抢占 WSL** | 选举变慢、PITR 变慢 | 同机其它 agent/benchmark（本次验证时就观察到 `perf-pilot` 的 `replicationd` 进程） | 演示前 `pgrep -af replicationd` / `uptime` 检查；不要在 CI/压测同时演示；脚本对选举和追平各留 1 次重试 |
| 12 | **终端/录屏问题** | 颜色乱码、表格错位、字太小 | ANSI、CJK 宽度、终端宽度 | `--no-color`/`NO_COLOR=1`；表格只用 ASCII；建议 120x40、16pt+；录屏用 asciinema 或终端录制 |
| 13 | **环境未构建/二进制缺失** | preflight 失败 | 新机器/换分支 | preflight 打印构建命令并退出 2（不自动构建，避免演示时编译） |

---

## 7. 实现步骤与验收

### 7.1 里程碑（估时按“熟悉仓库的 1 人”）

| 里程碑 | 内容 | 交付物 | 估时 |
|---|---|---|---|
| M0 | 预检 + 骨架：参数、颜色、DEMO_DIR、trap、`--ci` 空壳 | `showcase_system.sh` 可跑空流程 | 0.5 人日 |
| M1 | `lib_demo.sh`：端口/进程/HTTP/SQL/metrics/断言 | 幕 1+2 可跑 | 0.5 人日 |
| M2 | 幕 3：kill follower/leader、重启追平、断言 | `--scenario ha` PASS | 0.5 人日 |
| M3 | `lib_pitr.sh`：快照/归档/PITR/恢复节点/FENCE | `--scenario recovery` PASS | 1.0 人日 |
| M4 | 幕 5：metrics 表、readyz 四态、收尾自检 | `--scenario all` PASS | 0.5 人日 |
| M5 | 输出：彩色/表格/JSON/失败现场/summary.md | `--ci` JSON 通过 `json.tool` | 0.5 人日 |
| M6 | README + 5 分钟讲稿 + 连续 3 次验收 | 验收记录表 | 0.5 人日 |

> 合计约 **4 人日**；如果由 Agent 实现并已有 `verify_pitr.sh` 可抄，约 **1–2 天**。

### 7.2 验收标准（硬性，缺一不可）

| # | 验收项 | 判定 |
|---|---|---|
| V1 | 一条命令从“build-linux 已构建”状态启动，无额外手工步骤 | `bash scripts/demo/showcase_system.sh --ci` 退出码 0 |
| V2 | **连续 3 次 ≤ 5 分钟** | 每次 `/usr/bin/time -f %e` ≤ 300 s；目标 ≤ 90 s |
| V3 | 每次 `--ci` 的 JSON：`result=PASS`、5 个 step 全 `ok=true`、`failures=[]` | `python3 -m json.tool` 通过 |
| V4 | **无残留进程/端口/临时目录** | `pgrep -af 'bustub-replica.*bustub-demo'` 空；`ss -ltn` 无 demo 端口；非 `--keep` 时 `/tmp/bustub-demo-*` 不存在 |
| V5 | **失败保留现场** | `--inject-fail pitr` → 退出码 1、JSON `result=FAIL`、`DEMO_DIR` 保留、打印 `next:` 排查命令 |
| V6 | 超时保护 | `--deadline 1` → 退出码 3、保留现场、打印已完成的步骤 |
| V7 | 不依赖外网 | 脚本内无公网 URL；`curl` 只访问 `127.0.0.1` |
| V8 | 不修改源码/CI | `git status --porcelain` 只有新增 `scripts/demo/**` 和本文档 |
| V9 | 文档可用 | README 含 5 分钟讲稿 + 排障表 + 验收记录 |
| V10 | 手动版可复现 | §3 命令在 WSL2 Ubuntu 从头跑通（本文已于 2026-12-01 验证） |

### 7.3 验收命令

```bash
# 1) 连续 3 次（记录 wall time 与退出码）
for i in 1 2 3; do
  /usr/bin/time -f "run$i wall=%e s" bash scripts/demo/showcase_system.sh --ci > "/tmp/demo-run$i.json" 2>"/tmp/demo-run$i.time"
  echo "run$i rc=$?"
done
cat /tmp/demo-run*.time
python3 -m json.tool /tmp/demo-run1.json >/dev/null && echo "json ok"

# 2) 无残留
pgrep -af 'bustub-replica.*bustub-demo' && echo "RESIDUAL PROCESS!" || echo "no residual process"
ls -d /tmp/bustub-demo-* 2>/dev/null && echo "RESIDUAL DIR!" || echo "no residual dir"
ss -ltn | grep -E ':(1910[1-3]|1920[1-3]|1930[12])\b' && echo "RESIDUAL PORT!" || echo "no residual port"

# 3) 失败注入（必须保留现场 + 非 0）
bash scripts/demo/showcase_system.sh --ci --inject-fail pitr >/tmp/demo-fail.json 2>/tmp/demo-fail.log
echo "fail-inject rc=$? (expect 1)"
python3 -c 'import json;d=json.load(open("/tmp/demo-fail.json"));print(d["result"], d["failures"][0]["step"])'   # FAIL 4
grep -E "scene|next" /tmp/demo-fail.log

# 4) 超时保护
bash scripts/demo/showcase_system.sh --ci --deadline 1 >/tmp/demo-timeout.json 2>&1; echo "timeout rc=$? (expect 3)"
```

### 7.4 验收记录表（每次演示/改动后填）

| 日期 | 环境 | run | wall(s) | result | 残留进程/端口 | 备注 |
|---|---|---|---|---|---|---|
| 2026-12-01（设计验证） | WSL2 Ubuntu 16 vCPU | 手动流程 | 10.7（分阶段合计） | PASS | 无 | 一次性脚本，未入库 |
| — | — | 1 | — | — | — | 实现后补 |
| — | — | 2 | — | — | — | — |
| — | — | 3 | — | — | — | — |

---

## 8. 面试官可能追问及回答

> 原则：**先给结论，再给证据，最后给边界**。不熟悉的不要编；不知道就说“这一层目前没做”。

**Q1：这是真分布式系统吗？**
A：协议层是真的：3 个独立进程、独立 WAL/快照/硬状态、真实 TCP RPC、真实选举和复制。但部署是**单机 3 进程**，
共享 CPU/磁盘/网卡，所以它能证明协议与恢复路径正确，不能证明跨机网络故障模型。边界写在文档里，不冒充多机。

**Q2：kill -9 leader 会丢已提交的数据吗？**
A：不会。写确认条件是四件事同时满足：leader append 且 fsync、多数派 `match_index` 覆盖、只提交当前 term 条目、
apply 到状态机后才返回 ACK。所以**已 ACK 的写 RPO=0**；未 ACK 的最多丢“正在写的那一条”（`CrashBeforeFsyncLosesOnlyTheInFlightRecord`）。
本次演示 failover 后查询仍是 15 行，就是这条断言的现场证据。

**Q3：为什么选主这么快？会不会脑裂？**
A：两阶段 PreVote + 随机 election timeout（默认 300 ms 量级）+ 多数派 quorum=2；旧 leader 被隔离会 `CheckQuorum` 退位；
term/vote 先 fsync 再回包。实测 leader kill 后新 leader 约 0.5–1.2 s（本次 0.5 s 左右）。脑裂靠“多数派 + term 单调 +
HST1 持久化 + 恢复时严格 FENCE”防住；旧 leader 重启后 term 低会被拒绝或退位。

**Q4：快照和 WAL 是什么关系？**
A：快照是某个 index 的完整状态机镜像（`snap-N/MANIFEST + state.bin`，MANIFEST 有 `last_index/last_term/state_bytes/state_crc`）；
WAL 是快照之后的增量。恢复 = 装快照 + 重放 WAL 尾巴。快照之后 WAL 可以整段回收（`raft_wal_base_index` 前移）。
本次演示里快照 index=18，恢复节点从 `snap-18` 装起，再重放 3 条到 target=21。

**Q5：PITR 怎么保证恢复到“那个时刻”？**
A：两层：`--target-index` 是**记录级精确截断**（WAL 只保留 `(snapshot, target]`，最后一条必须正好等于 target，
否则退出码 7）；`--target-time` 先经归档的 `wal_timeline.jsonl` 解析成 index 再截断。恢复产物有 `PITR_INFO`
（snapshot/target/records_replayed/hard_state_term）可审计；term floor 取 `max(snapshot_term, wal_max_term)`，
保证恢复后 term 不回退。本 demo 用 index，因为面试里最容易讲清楚。

**Q6：恢复节点为什么用 `bustub-replica` 而不是 `replicationd`？**
A：因为只有 `bustub-replica` 装配 **SQL 状态机**；`replicationd` 只有 kv/log 状态机。`bustub-pitr` 打印的
“start with: replicationd …”是通用提示，`PITR_INFO.state_machine=kv` 只是元数据。SQL 恢复必须用 `bustub-replica`
（`verify_pitr.sh` 头部也专门注明了这一点）。

**Q7：为什么 WAL 归档要停机复制段？这不是作弊吗？**
A：不是。归档口径是“活动段永不归档，段轮转（默认 64 MiB）后才封存”；演示数据量远小于一个段，所以运行期
WAL 归档不会发生。我们按 `TruncateBefore` 的 GC 语义，把**停机后的真实段 + timeline** 放进 `archive-dir`，
再走生产同源的 `--archive-now` 上传——对象存储里的 WAL 段/timeline/manifest 都是真实文件，没有 mock。
这是演示边界，我在文档里写清楚了；生产环境靠段轮转 + 周期归档。

**Q8：`file://` 算对象存储吗？**
A：算“对象存储接口的本地实现”。`ObjectStore` 抽象和归档流程（快照世代 + WAL 段 + manifest + 重试）是生产路径；
本 build 只有 `LocalObjectStore`，`s3://` 明确 unsupported（不伪造成功）。接 S3 是 P1，不在本 demo 里吹。

**Q9：指标能证明什么？**
A：分四组：共识（term/role/commit/applied/apply_lag）、复制（per-peer match/lag）、WAL/快照（segments/base/snapshot_index）、
归档（archive_last_snapshot_index/archive_lag_seconds/archive_failures_total）。本 demo 的断言是：
`apply_lag=0`、`persist_errors=0`、`propose_failures_total=0`、`archive_failures_total=0`、`archive_lag_seconds<10`。
另外 `/readyz` 是四态语义（fenced > raft not started > no leader > ready），不是端口探活。

**Q10：3 节点挂 2 个会怎样？**
A：没有多数派，写会被拒绝（`raft_propose_failures_total` 上升），`/readyz` 返回 `no leader`；不会脑裂、不会“少数派写成功”。
这正是 quorum 的正确行为，也是为什么演示里“先挂 follower、重启后再挂 leader”，不连续挂两个。

**Q11：为什么 demo 只能 Linux/WSL？**
A：三个硬依赖：`kill -9`/信号语义、bash 脚本、`bustub-pitr` 没有 Windows 二进制；另外 `file://` 路径语义也不同。
Windows 原生能构建、能跑单测 smoke，但本 demo 的故障注入/PITR 路径没有在 Windows 验收，所以 README 直接写不支持，避免现场翻车。

**Q12：怎么保证 5 分钟内讲完？**
A：脚本纯执行约 10.7–12 s（两次实测），`--pace` 后 30–45 s，剩余时间全是讲解；`--deadline 270` 是硬保护，超时跳收尾；
`--scenario basic/ha/recovery` 可以按剩余时间降级。真讲不完时砍幕 3 的“重启旧 leader”，保留 kill leader 即可。

**Q13：怎么证明不是“写死 PASS”？**
A：断言解析真实输出（COUNT/SUM/rows checksum/metrics 数值），失败退出码非 0 且保留现场；`--inject-fail` 演示失败路径；
FENCE 负例证明“不安全恢复会被拒绝”；PITR 的 18 行/153 是算出来的（快照 15 行 + 3 行），不是写死的常数。

**Q14：证据可复现吗？**
A：一条命令 + `--keep` 保留现场 + `demo.json`；现场里有 3 个节点日志、3 份 metrics、对象树、PITR_INFO、恢复节点日志。
验收要求连续 3 次无 flake、无残留。文档里还给了手动版命令，面试官可以自己跑。

**Q15：和 etcd/Raft 论文的差距？**
A：相同点：PreVote、随机选举、多数派提交、快照安装、ReadIndex 读。差异/未做：成员变更（joint consensus）、
mTLS/认证、动态配置、跨地域、真实 S3 adapter、多机部署。这个项目定位是“把 Raft + 数据库状态机 + 恢复链路
真正跑通并验证”，不是生产级 etcd 替代品。

**Q16：如果上线，还差什么？**
A：多机部署与网络故障演练、TLS/认证/审计、成员变更、监控告警接入（Prometheus + 告警规则）、
备份保留策略与 GC、容量/压测、升级回滚。P0（数据安全）已完成，P1（可运维性）是下一步。

**Q17：为什么用 BusTub 而不是直接写个 KV？**
A：BusTub 提供真实 SQL 执行器/存储引擎/事务；把 Raft 接在 SQL 状态机上，才能演示“数据库级 PITR”和
“快照包含 SQL 表数据”。KV 版也有（`replicationd`），但 SQL 更接近真实数据库场景。

**Q18：这个 demo 的代码在哪、改了什么？**
A：只新增 `scripts/demo/**`（演示脚本）和本文档；不改 `src/`、`CMakeLists.txt`、CI。核心能力代码在
`src/replication/`（Raft/WAL/快照/归档）、`src/bustub_replica/`（SQL 状态机装配）、`tools/`（CLI）。

---

## 9. 附录

### 9.1 手动版完整清理（面试结束后）

```bash
# 杀恢复节点 + 所有 demo 节点
kill -9 "$(cat "$DEMO/restore.pid")" 2>/dev/null || true
for i in 0 1 2; do kill -9 "$(cat "$DEMO/node$i/pid")" 2>/dev/null || true; done
# 自检
pgrep -af 'bustub-replica.*bustub-demo' || echo "no residual process"
ss -ltn | grep -E ':(1910[1-3]|1920[1-3]|1930[12]|19311)\b' || echo "no residual port"
# 保留现场（面试后回看）或删除
echo "scene: $DEMO"
# rm -rf "$DEMO"
```

### 9.2 实测基线（写方案时的证据，供实现后对照）

| 项 | 数值 | 来源 |
|---|---|---|
| `verify_pitr.sh` 全流程（3 节点→快照→归档→PITR index/time→重启 Query→FENCE 负例） | **12 s，64 条断言 0 失败** | [`artifacts/p0_final/SUMMARY.md`](../../../artifacts/p0_final/SUMMARY.md) |
| 同上（P0-6 两轮） | 13 s / 11 s，63/63 ×2 | [`artifacts/p0_6/SUMMARY.md`](../../../artifacts/p0_6/SUMMARY.md) |
| 本文设计验证（WSL2，一次性脚本，`--scenario all` 等价流程） | 启动 0.40 s / 写 10 行 2.95 s / kill-follower+追平 1.39 s / kill-leader+追平 0.84 s / 快照+归档+指标 4.25 s / PITR+恢复查询 0.83 s / **合计 10.7 s**；第二次同机有负载，约 12 s（快照+归档 5.7 s） | 2026-12-01 手工验证（未入库） |
| 快照/归档/PITR 关键数字（设计验证） | snapshot index=18 bytes=139614；target=21；`records_replayed=3`；恢复 **18 行 / SUM 153 / 行集合 0..17**；恢复节点 term=3/4（取决于选举轮数） | 同上 |
| failover 参考 | leader kill 后选主约 0.47–0.6 s（`verify_p4`/showcase 记录），本次含重启 0.84 s | [`docs/整合/32_系统SLO与一致性契约.md`](../32_系统SLO与一致性契约.md) §4.2 |
| `--scenario recovery` 口径 | snap=12、target=15、恢复 **13 行 / SUM 78**（与 `verify_pitr.sh` 完全一致，可直接对照） | `verify_pitr.sh` 实测日志 |

> 说明：10.7–12 s 是热缓存、同机无重负载时的数字；冷启动/有其它任务时预计 15–25 s。验收标准仍是 **≤5 分钟**，不是 ≤15 s。

### 9.3 代码与文档锚点

| 内容 | 路径 |
|---|---|
| 节点启动参数（15 个 flag + `--archive-now`） | [`tools/bustub-replica/options.cpp`](../../../tools/bustub-replica/options.cpp) |
| `raftctl --status/--leader/--snapshot/--wait-log` | [`tools/raftctl/raftctl.cpp`](../../../tools/raftctl/raftctl.cpp) |
| PITR CLI 与退出码 | [`tools/bustub-pitr/main.cpp`](../../../tools/bustub-pitr/main.cpp) |
| `/readyz` 四态判定 | [`src/replication/readiness.cpp`](../../../src/replication/readiness.cpp) |
| 指标全集 | [`docs/指标说明.md`](../../指标说明.md) |
| 归档布局与 `--archive-now` | `src/bustub_replica/archive_coordinator.cpp` |
| 完整 8 幕演示方案（本文上游） | [`docs/整合/42_系统功能演示脚本方案.md`](../42_系统功能演示脚本方案.md) |
| 崩溃矩阵与恢复语义 | [`docs/整合/34_崩溃矩阵与恢复语义.md`](../34_崩溃矩阵与恢复语义.md) |
| SLO / RPO / RTO 契约 | [`docs/整合/32_系统SLO与一致性契约.md`](../32_系统SLO与一致性契约.md) |
| PITR e2e 证据 | [`scripts/linux/verify_pitr.sh`](../../../scripts/linux/verify_pitr.sh) |
| 备份恢复 MVP | [`scripts/linux/backup_snapshot.sh`](../../../scripts/linux/backup_snapshot.sh)、[`scripts/linux/pitr_restore.sh`](../../../scripts/linux/pitr_restore.sh) |
| 实时控制台（另一种展示载体） | [`docs/展示载体-实时控制台.md`](../../展示载体-实时控制台.md) |

### 9.4 需要作者拍板的事项

1. **端口策略**：手动版固定 19101+，脚本默认随机；面试机器上是否需要固定端口（好念）？
2. **现场保留**：默认失败才保留、成功清理；是否要默认 `--keep`（面试后能回看，但占 /tmp）？
3. **是否录屏**：建议录一次 `--ci` 作为备份（现场机器出问题时直接放录像，不硬撑）。
4. **可选幕**：FENCE 负例是否默认演（+15 s，很加分）？还是放在 Q&A 里口头说？
5. **是否加 `--build`**：默认不自动构建（避免演示时编译）；是否允许 `--build` 兜底？
6. **WAL 归档措辞**：是否接受“停机后按 GC 语义播种 + `--archive-now`”的演示口径（本文建议接受并主动说明）。

### 9.5 变更记录

| 日期 | 变更 |
|---|---|
| 2026-12-01 | 首版：5 幕压缩、手动命令、断言/失败处理、脚本结构、输出样例、风险、验收、Q&A |

