# 48c · 最小可信性能数字与 P1 路线

> **性质**：方案文档。**本文件不改产品代码、不改 README/网页**；只定义"拿哪个数字、怎么测、怎么展示、P1 还剩什么"。
> **证据基线**：2026-11-30 P0 收口（`artifacts/p0_final/`）+ P1-3/P1-4（`artifacts/p1_4/`）+ **2026-12-01 本机 pilot 实测**（附录 A，临时脚本跑在 WSL2，未进仓库）。
> **目标读者**：作者本人（照做）+ 面试官（最终产物）。验收标准：连续 3 次结果波动 <20%，且每个异常都能归因。
> **路径约定**：本文仓库路径用代码格式（`src/...`、`artifacts/...`），路径相对仓库根；pilot 数据路径在 WSL `~` 下，不进仓库。
> **时效**：文中行号/数字以 2026-12-01 基线为准；代码改动后行号会漂移，引用时优先按符号名搜索（如 `WalLog::AppendBatch`、`kGroupCommitWindowUs`）。

**一句话结论**：当前系统"能跑、能恢复、能验证"，但**没有可信性能数字**；本方案用 1–1.5 人日补一套"脚本 + JSON + 口径"，选定 **kill -9 leader 恢复时间（对外唯一主数字，~0.5 s）** 与 **3 节点写 p50/p99（8.7 / 9.8 ms，证据页用）**，其余 P1 项（Windows 全绿、多 Raft 设计、retention/GC、真实 S3）按"面试前只做前两项 + 设计"排序。

---

## 0. 结论（TL;DR）

### 0.1 对外只展示 1 个主数字

> **kill -9 leader 后 ~0.5 s 恢复写入**（WSL2 单机 3 进程，N=3，election_timeout=300 ms；7 次实测 0.37–0.76 s）。

选它的理由：机制清楚（选举超时 + 投票 + no-op 提交）、有理论上界可讲、实测跨 7 次稳定、面试官必问 HA；且不依赖吞吐这种"数字不好看就尴尬"的指标。

### 0.2 完整性能口径（2 个数字 + 1 个附带）

| # | 指标 | 口径 | 目标 | 2026-12-01 pilot 实测 | 用途 |
|---|---|---|---|---|---|
| 1 | **kill -9 leader → 恢复写入** | `SIGKILL` 时刻 → 新 leader 首次成功 ACK 一条写 | 中位 ≤ 700 ms，3 次全部 ≤ 900 ms | 中位 ~0.50 s，7 次 0.37–0.76 s | README 唯一主数字 |
| 2 | **3 节点写延迟 p50/p99** | 单客户端串行、payload ≤64 B、SQL 命令复制 | p50 ≤ 10 ms，p99 ≤ 20 ms | p50 8.7–8.9 ms，p99 9.7–12.0 ms | 证据页 / 追问时用 |
| 附 | 3 节点写吞吐 | 并发 16、串行客户端、同上 payload | ≥ 200 ops/s | 中位 269 ops/s（3 次 263–280） | 只进 artifacts，不进 README |
| — | 快照安装时间 | follower 重启 → 追平；同时报快照字节 | install 均值 ≤ 100 ms @ ≤1 MB | install 均值 19.8–22.0 ms（60 KB 快照）；重启→追平 82–528 ms | 只进 artifacts，不进 README |

### 0.3 为什么这组数字可信

1. **有分解**：8.7 ms ≈ 组提交窗口 0.5 ms（`src/replication/wal_writer.cpp:29`）+ leader WAL fsync ≈2.5 ms + 2 个 follower fsync（`ReplicateOnce` 串行发 peer）≈5 ms + apply。实测 `/metrics`：`raft_propose_latency` 均值 8.66 ms、`raft_wal_append` 均值 2.53 ms、AppendEntries RPC 均值 1.70 ms（附录 A.6）。
2. **有上界**：RTO 上界 ≈ `2×election_timeout(300ms) + (n-1)×47ms + 投票往返 + no-op 提交` ≈ 700 ms（`src/include/replication/config.h:77-78`）；实测落在窗口内。
3. **有对照**：SQL 复制层（产品路径）p50 8.86–8.92 ms 与 KV 复制层 8.68–8.86 ms 同量级 → 瓶颈在复制/fsync，不在 SQL 执行。
4. **有波动数据**：C=1 的 p50 3 次波动 ~2%；C=4/C=8 吞吐波动 <8%；C=16 波动 <7%（同一批 3 次）。
5. **有边界**：单机 loopback、WSL2 + ext4、单 Raft 组、静态成员、非生产硬件——全部写进口径。

### 0.4 明确不做（防止"刷数字"）

- 不为了数字好看调小 `election_timeout` / 关 fsync / 换 tmpfs / 换单文件 WAL。
- 不在 CI 里跑性能门禁（噪声大），只做 release checklist + 基线对比。
- 不在 README 放吞吐（269 ops/s 离开条件会被误读；放 artifacts 与追问材料）。
- 不把"快照安装 20 ms"当主数字（强依赖快照大小与分块预算，条件太多）。

---

## 1. 性能目标：从 4 个候选里选 2 个

### 1.1 候选评估矩阵

| 候选 | 可信度（可复现/可解释） | 环境敏感度 | 面试价值 | 复现成本 | 结论 |
|---|---|---|---|---|---|
| 3 节点写吞吐 ops/s | 中：受 fsync/段大小/并发口径影响大 | 高（WSL vhdx、CPU 频率、后台负载） | 高（常问"多快"） | 低（1 条命令） | **附带数字**，不进 README 主位 |
| p50/p99 写延迟 | 高：C=1 时 3 次波动 <2%，可分解到 fsync | 中（fsync 主导，WSL 下偏大） | 高（p99 是高频追问） | 低 | **选定 2**：证据页/追问 |
| kill leader 恢复时间 | 高：有上界公式，实测一致；跨 7 次 0.37–0.76 s | 低-中（选举参数决定，跨机差别小） | 最高（HA 必问） | 低 | **选定 1**：README 主数字 |
| 快照安装时间 | 中低：依赖快照大小、分块预算、启动耗时 | 高 | 低（少有人问） | 中（要造落后 follower） | **不选**：只保留内部目标 |

### 1.2 选定 1：kill -9 leader 恢复时间（对外唯一主数字）

- **口径**：3 节点、稳定运行（已选主、无积压）→ `SIGKILL` leader → 新 leader 第一次**成功 ACK** 一条新写（不是"选出 leader"）。
- **目标**：中位 ≤ 700 ms；连续 3 次全部 ≤ 900 ms（硬门禁）；同时记录"新 leader 被观测到"的时刻作为分解项。
- **实测**：KV 复制层 499 / 409 / 642 ms；SQL 复制层 370 / 435 / 543 / 755 ms；合并 7 次中位 ~499 ms（附录 A.4）。
- **为什么不选"新 leader 选出"**：它只是 RTO 的一半；客户端真正关心的是"能不能写进去"。
- **RTO 不含**：客户端流量切换（没有 VIP/DNS 组件）、进程重启恢复（那是另一层 RTO，见 `docs/整合/32_系统SLO与一致性契约.md` §4.2）。

### 1.3 选定 2：3 节点写延迟 p50/p99（证据页 / 追问）

- **口径**：单客户端串行（一次一个 in-flight）、payload ≤64 B、`election_timeout=300ms`、无故障、warmup 后 ≥400 样本。
- **目标**：p50 ≤ 10 ms、p99 ≤ 20 ms（WSL2 参考机）。
- **实测**：KV 8.86/8.68/8.69 ms（p50），p99 10.05/9.78/9.72 ms；SQL 8.92/8.86 ms，p99 12.03/9.70 ms。
- **诚实边界**：WSL2 上 fsync 偏慢（`~` ext4 micro p50 0.91 ms，WAL 实测 ~2.5 ms/条），原生 Linux NVMe 预期更低但**未测，不写进任何对外材料**。
- **p99 可信度**：客户端计时为准；服务端 histogram 桶是 1/5/10/50/100/500/1000/2000/5000 ms（`src/include/replication/raft_node.h` 的 `propose_latency_`），只能粗估，仅做交叉校验。

### 1.4 目标值怎么来的（不是拍的）

```text
写延迟（C=1，无故障）
  = 组提交窗口 500 µs（wal_writer.cpp:29 固定等待，不是"最多"）
  + leader WAL append+fsync（WSL2 实测 ~2.5 ms/条；微基准 p50 0.91 ms，WAL 文件路径更慢）
  + follower fsync ×2（ReplicateOnce 对 peer 串行发送；每次 ~2.5 ms）
  + commit/apply 收尾
  ≈ 0.5 + 2.5 + 5.0 + 0.7 ≈ 8.7 ms  → 与实测 p50 8.7–8.9 ms 吻合

吞吐上界（C 很大）
  分段 WAL 在 WalLog::AppendBatch 里"每条一次 fsync"（wal_log.cpp:481-488）
  → 单 leader 上界 ≈ 1 / 2.5 ms ≈ 400 ops/s；实测 C=16 269 ops/s ≈ 上界的 67%
  （其余损耗：RPC/apply/latch、每客户端全 peer fanout、WSL 调度）

RTO 上界
  election_timeout 300 ms，随机区间到 600 ms + id×47 ms 偏置（config.h:77-78）
  + 投票往返 + 新 leader no-op 提交 + 首个写自身 fsync
  ≈ 2×300 + 2×47 + ~100 ≈ 700–800 ms；实测 370–755 ms 全部落在窗口内
```

> 结论：目标值 = 实测中位 + 20% 余量；**先有分解再定目标**，避免"抄一个行业数字"。

### 1.5 对外一句话口径模板

```text
3 节点单机（WSL2，i5-13490F，ext4）：kill -9 leader 后 ~0.5 s 恢复写入
（7 次 0.37–0.76 s）；单客户端写 p50 8.9 ms / p99 9.8 ms。
边界：单机 loopback、单 Raft 组、静态成员、非生产硬件；不代表跨机/多组。
```

---

## 2. 测试方法（固化，写进 harness）

### 2.1 环境固定（每一项都进 JSON `env`）

| 项 | 要求 | 2026-12-01 参考机 |
|---|---|---|
| 硬件 | 同一台机器、同一电源模式；记录型号/核数 | i5-13490F（6P+4E / 16 vCPU）、WSL2 |
| OS | 记录 `uname -r`、发行版 | Ubuntu 26.04 / kernel 6.18.40.1-microsoft-standard-WSL2 |
| 磁盘 | 数据目录必须在 **ext4**；禁止 `/tmp`（tmpfs）与 `/mnt/c`（drvfs） | `/dev/sdd ext4`（vhdx），数据在 `~/bustub-perf` |
| 绑核 | 3 节点 `taskset` 到 3 个物理核（0/2/4）；客户端绑到剩余核（6,8,10,12,14,…） | 已验证：pinning 把 C=16 波动从 ~21% 降到 ~6% |
| 后台负载 | 跑前 1 分钟空载；跑中采样 loadavg；有编译/下载/杀毒扫描则重跑 | 记录 `loadavg_after` |
| WSL 挂起 | 用 stall sampler（5 ms 采样 `perf_counter`，>50 ms 记为 stall）；有 stall 的轮次标 `suspect` | 本次 3 轮 stall=0 |
| 构建 | 固定 `build-linux`、RelWithDebInfo、记录二进制 mtime | 2026-11-30 21:04 |
| 日志 | 节点 `--log-level warn`；metrics 开 |  |

### 2.2 集群与数据规模

- **主基准**：3 节点 `replicationd`（KV 状态机），单 Raft 组、静态成员、127.0.0.1。
  - 参数固定：`--state-machine kv --segment-bytes 1048576 --snapshot-interval-ms 0`（延迟测试）或 `150`（安装测试）。
  - payload：`bench-<client>-<i>`（≤64 B）；key 数 = 写入条数。
- **SQL 对照**：3 节点 `bustub-replica`（SQL 状态机），`CREATE TABLE t(id INT, v INT)` + `INSERT`；只测 C=1（原因见 §2.3）。
- **每轮冷启动**：每轮 `rm -rf` 数据目录，3 次重复 = 3 次冷启动；不跨轮复用 WAL/快照。
- **段大小**：正式 harness 固定 `--segment-bytes 1048576`（1 MiB）；本次 pilot 为加快轮转用 64 KiB，**数字量级不受影响，但正式数据要用 1 MiB 重新标定**（JSON 必须记录）。
- **不测**：真实网络、跨机、多组、动态成员、慢盘（作为 P1 之后/风险项，见 §4）。

### 2.3 并发定义（1/4/8/16）

- **C = 同时 in-flight 的串行客户端数**：每个客户端（`raftctl --propose --count K` 进程）一次只有一个未完成写。
- C ∈ {1, 4, 8, 16}；**C=16 在 16 vCPU 上已过订阅**（3 节点 + 16 客户端 + 主控 + 读管道线程 ≥19 线程），属"压力上限口径"，不用于对外主数字。
- SQL 层为什么只测 C=1：产品唯一的常驻 SQL 驱动是 `bustub-replica --interactive`（stdin 串行，`src/bustub_replica/replica_app.cpp` Run 循环），没有"多客户端常驻"的现成二进制；用 `bustub-sql-client` 一进程一条会引入 ~10–20 ms 进程启动开销，不是服务端能力。多客户端 SQL 压测需要新工具（不改产品代码的前提下不做）。

### 2.4 warmup 与采样

- 每轮：起集群 → 等 leader（`raftctl --leader`）→ 空转 1 s → **warmup 100 条/客户端丢弃** → 正式 K 条。
- K（每客户端）：C=1: 600；C=4: 400；C=8: 300；C=16: 250 → 正式样本 ≥ 4000（合并）。
- 样本记录：每条 ACK 的 `perf_counter` 时间戳（客户端进程 stdout 逐行读，`stdbuf -oL` 保证行缓冲）。

### 2.5 重复与统计口径

- **每配置 3 次独立冷启动**；报中位数 + min/max，不用平均值掩盖长尾。
- **吞吐** = 窗口内 ACK 数 /（最后 ACK − warmup 结束）；窗口按所有客户端对齐（取最晚 warmup 结束）。
- **延迟** = 同一客户端相邻 ACK 间隔（含 RPC 往返与客户端处理）；合并所有客户端样本算 p50/p90/p99。
- **交叉校验**：leader `/metrics` 的 `raft_propose_latency_seconds_sum/count` 差值均值，与客户端 p50 误差应 <10%（本次 <1%）。
- **剔除规则**：只有"环境异常"才重跑（stall>0、loadavg 超过空载 2 倍、后台编译、WSL 时钟跳变）；**异常轮次保留在 JSON 并标 `suspect`，不能静默删除**。

### 2.6 三个专项的口径

| 专项 | t0 | t1（报出的数字） | 同时记录 |
|---|---|---|---|
| RTO | `SIGKILL` 发出 | 新 leader 第一次成功 ACK 一条新写 | 新 leader 被观测到的时间、探针进程启动开销（`raftctl` 单次 ~15 ms，需扣除/注明）、term |
| 写延迟/吞吐 | 第一个正式 ACK 前的 warmup 结束 | 见 §2.5 | 服务端 histogram、wal_append 均值、fsync 次数 |
| 快照安装 | follower 进程重启 | `raftctl --wait-log` 全节点追平 | `raft_snapshot_index/bytes`、`raft_install_snapshots_total`、`raft_install_snapshot_seconds_*`、快照字节数 |

### 2.7 环境异常判定（"能解释"的前提）

每次跑必须留下 4 类证据，缺一即 `suspect`：

1. `stall`：主控 5 ms 采样，记录 >50 ms 的停顿次数与最大值；
2. `loadavg`：跑前/跑后 1/5/15 分钟；
3. `fsync micro`：每轮前在数据目录做 100 次 fsync 微基准（p50/p99）；
4. 服务端 `/metrics`：propose/wal_append/RPC 直方图前后差值。

### 2.8 禁止事项

- 不在 CI、共享机器、有后台编译/下载的机器上取数；
- 不把 `/tmp`（tmpfs）数据当成"系统性能"（fsync 为 0，数字虚高）；
- 不用"调小 election_timeout / 关 fsync / 换单文件 WAL"刷 RTO 或吞吐；
- 不把不同日期、不同配置、不同并发口径的数字混在一句话里。

---

## 3. 最小 benchmark harness 设计（脚本，不改产品代码）

### 3.1 文件与边界

```text
新增（P1-0 实施时，本次不改）：
  scripts/bench/perf_bench.py     # 唯一入口，Python 3 标准库，无第三方依赖
  scripts/bench/README.md         # 用法/口径/排障/已知噪声
  artifacts/perf/<YYYYMMDD>-<machine>/   # raw.json + summary.md + env.txt
不改：
  src/**、tools/**、CMakeLists.txt、wire/disk 格式、README（README 由 48b 方案统一改）
只调用：
  build-linux/bin/replicationd、build-linux/bin/raftctl、build-linux/bin/bustub-replica
  + HTTP GET /metrics、/readyz
```

### 3.2 CLI 参数表

| 参数 | 默认 | 说明 |
|---|---|---|
| `--phase` | `all` | `latency` / `failover` / `snapshot` / `sql` / `all` |
| `--build-dir` | `build-linux` | 二进制目录 |
| `--data-root` | `~/bustub-perf` | 必须 ext4；脚本检查 `findmnt`，在 tmpfs/drvfs 上直接退出 2 |
| `--nodes` | `3` | 固定 3（更多节点是另一组实验） |
| `--concurrency` | `1,4,8,16` | 并发列表 |
| `--count` | `600,400,300,250` | 每客户端正式条数（按并发列表对齐） |
| `--warmup` | `100` | 每客户端丢弃条数 |
| `--repeats` | `3` | 每个配置冷启动重复次数 |
| `--segment-bytes` | `1048576` | WAL 段大小（写进 JSON，必须固定） |
| `--snapshot-interval-ms` | `0`（延迟）/`150`（安装） | 写进 JSON |
| `--pin-cpus` | 开 | 节点绑 0/2/4，客户端绑剩余核；`--no-pin-cpus` 复现噪声 |
| `--json` | `artifacts/perf/<ts>/raw.json` | 输出路径 |
| `--baseline-json` | 空 | 与上次结果对比，输出回归表 |
| `--keep` | 关 | 失败保留现场 |
| `--strict` | 关 | 阈值不达标退出 1（默认 WARN） |
| `--rto-threshold-ms` | `900` | RTO 硬门禁 |
| `--p99-threshold-ms` | `20` | C=1 p99 门禁 |
| `--throughput-floor` | `200` | C=16 吞吐下限 |

### 3.3 执行流程

```text
1  preflight
   - 检查 3 个二进制存在且可执行、端口可用、磁盘 fs 是 ext4、loadavg < 空载 2 倍
   - 写 env：uname/nproc/lscpu/df -hT/二进制 mtime/loadavg/fsync micro
2  逐轮（每配置 repeats 次）
   a. 清数据目录 → 起 3 节点（taskset）→ 等 leader（≤20 s）
   b. 抓 metrics before → 起 C 个 raftctl 客户端（stdbuf -oL）→ 逐行收 ACK 时间戳
   c. 抓 metrics after → 算 p50/p90/p99/吞吐/窗口 → 记录 stall/loadavg
   d. SIGTERM 全部节点，等退出；失败则 SIGKILL + 标 suspect
3  failover 专项（在同一集群上做 3 次）
   a. 记录基线单次 propose 开销（进程启动+查询+提交）
   b. SIGKILL leader → 轮询新 leader（20 ms 粒度）→ 轮询新 leader 写 ACK
   c. 重启被杀节点 → 等 3 节点日志追平
   d. 报：新 leader 观测时间、首次写 ACK 时间、重启追平时间、term
4  snapshot 专项（3 次）
   a. 起集群（snapshot-interval=150 ms）→ 写 1000 条 → 等快照
   b. SIGKILL 一个 follower → 再写 1500 条（让 leader 快照/GC 越过 follower 位置）
   c. 重启 follower → 轮询 wait-log 追平 → 抓 install 指标
5  sql 专项（可选，2 次）
   - 3 节点 bustub-replica + leader stdin 驱动；CREATE TABLE + INSERT；只测 C=1
6  汇总：median/min/max、阈值判定、suspect 列表、基线对比 → raw.json + summary.md
7  清理（--keep 时保留现场）
```

### 3.4 输出 JSON schema

```json
{
  "schema": "bustub-perf/1",
  "generated_at": "2026-12-01T15:24:19+08:00",
  "env": {
    "uname": "6.18.40.1-microsoft-standard-WSL2",
    "cpu_model": "13th Gen Intel(R) Core(TM) i5-13490F",
    "nproc": 16,
    "fs": "/dev/sdd ext4",
    "data_root": "/home/administrator/bustub-perf",
    "build_dir": "build-linux",
    "binary_mtime": "2026-11-30 21:04:48",
    "fsync_micro": {"p50_ms": 0.91, "p99_ms": 2.28},
    "loadavg_before": [0.77, 1.08, 0.62]
  },
  "config": {
    "nodes": 3, "segment_bytes": 1048576, "snapshot_interval_ms": 0,
    "concurrency": [1, 4, 8, 16], "count": [600, 400, 300, 250],
    "warmup": 100, "repeats": 3, "pin_cpus": true
  },
  "latency": [
    {"concurrency": 1, "repeat": 1, "acked": 600, "ops_in_window": 500,
     "throughput_ops_s": 114.7, "p50_ms": 8.68, "p90_ms": 9.2, "p99_ms": 9.78,
     "max_ms": 12.1, "samples": 500, "server_propose_mean_ms": 8.7,
     "loadavg_after": [1.66, 1.29, 0.72], "stall": {"gaps": 0, "max_gap_ms": 0},
     "suspect": false}
  ],
  "failover": [
    {"repeat": 1, "killed_node": 0, "new_leader_reported_ms": 487.0,
     "first_write_ack_ms": 499.3, "probe_spawn_overhead_ms": 15.0,
     "restart_to_caught_up_ms": 60.6, "term": 2, "suspect": false}
  ],
  "snapshot": [
    {"repeat": 1, "snapshot_index": 2501, "snapshot_bytes": 60290,
     "install_ok": true, "restart_to_catchup_ms": 335.9,
     "install_snapshot_mean_ms": 21.98, "install_snapshots_total": 1,
     "suspect": false}
  ],
  "sql": [
    {"repeat": 1, "ops": 200, "failures": 0, "throughput_ops_s": 110.6,
     "p50_ms": 8.92, "p99_ms": 12.03, "server_propose_mean_ms": 8.93}
  ],
  "summary": {
    "latency_median": {"1": {"p50_ms": 8.69, "p99_ms": 9.78, "throughput_ops_s": 114.1},
                       "16": {"p50_ms": 60.32, "p99_ms": 77.77, "throughput_ops_s": 269.3}},
    "rto_median_ms": 499.3,
    "verdict": "PASS"
  },
  "verdict": {
    "status": "PASS",
    "checks": [
      {"id": "A1", "rule": "C=1 p50 spread <10%", "actual": "2.1%", "status": "PASS"},
      {"id": "A4", "rule": "RTO 3/3 <= 900ms", "actual": "499/409/642", "status": "PASS"}
    ]
  }
}
```

### 3.5 判定与退出码

| 判定 | 规则 | 动作 |
|---|---|---|
| PASS | 全部阈值满足且无 suspect 轮 | exit 0 |
| WARN | 阈值满足但有 suspect 轮 / 波动超阈值 | exit 0，summary 标 WARN |
| FAIL | 阈值不满足 / 进程残留 / 指标缺失 | exit 1（`--strict` 时），保留现场 |

> 性能不进 CI 门禁：CI 已有 65 target / 28 崩溃点 / format 门禁（`scripts/linux/ci.sh`），性能作为 release checklist + `--baseline-json` 回归对比。

### 3.6 运行成本

- 全量（latency 3 轮 + failover 3 + snapshot 3 + sql 2）≈ **8–12 分钟**（本次 pilot 约 6 分钟）；
- 单轮 latency（C=1/4/8/16）≈ 40 s；
- 建议在发布前、写 README 前、面试前各跑一次，产物归档 `artifacts/perf/<date>/`。

### 3.7 与现有资产的关系（不重复造轮子）

| 已有资产 | 复用方式 | 不重复做什么 |
|---|---|---|
| `tools/showcase/showcase.py` | 进程管理/端口/指标解析/报告格式 | 不重写控制台；不引入 HTTP 服务 |
| `scripts/linux/verify_p4.sh` | RTO 测法（kill -9 + 轮询 leader） | 不重复写 bash 版 RTO |
| `scripts/linux/run_pinned_cluster.sh` | `taskset` 绑核思路 | 不重复实现 CPU 拓扑探测 |
| `docs/指标说明.md` | 指标名与告警建议 | 不新增产品指标 |
| `artifacts/p1_4/tools/flake_repeat.sh` | 重复执行/独立 TMPDIR/超时兜底 | 不重复写重试框架 |

---

## 4. 预期风险与对策

### 4.1 风险表

| 风险 | 表现 / 本次量化 | 对数字的影响 | 对策 | 对外表述 |
|---|---|---|---|---|
| **loopback** | 3 进程同机 127.0.0.1；RTT ~0.1 ms | 延迟偏乐观（省掉真实网络）；吞吐不受带宽限制 | 在 JSON/README 写明"单机 3 进程"；跨机数字等真实多机再测 | "单机 loopback，不代表跨机" |
| **WSL2** | ext4 on vhdx：fsync micro p50 0.91 ms / p99 2.28 ms；WAL 实测 ~2.5 ms/条；guest 可能挂起/时钟跳变；C=16 曾出现 1 次 -25% 轮 | 延迟/吞吐整体偏慢且偶发长尾；跨次波动 | 数据目录放 ext4（不用 tmpfs/drvfs）；taskset 绑核；stall sampler；3 次中位；记录 loadavg | "WSL2 参考机"；不给"Linux 生产"数字 |
| **fsync** | 每提案 leader + 2 follower 各 1 次 fsync；**分段 WAL 每条一次 fsync**（`src/replication/wal_log.cpp:481-488`），组提交只合并 write 不合并 fsync（`wal_writer.cpp:29`/`:349`） | 吞吐上界 ≈ 400 ops/s；延迟 ~8.7 ms 的主因 | P1 不改代码；P2 记录"批量 fsync 可行性/崩溃语义权衡"；面试讲清 I8 边界 | "受 fsync 限制；组提交窗口 500 µs 是延迟下限" |
| **单组 Raft** | 单 leader 复制 + 每客户端全 peer fanout；N 并发 ≈ N 倍出站 AE | 吞吐不能线性扩展（C=4 已接近饱和 ~240–256） | 多 Raft/分片只做设计（P1-6）；不在 P1 实现 | "单组、静态成员；扩展路径见设计文档" |
| **慢 peer** | `ReplicateOnce` 对 peer 串行发送（`src/replication/raft_node.cpp:1511`）；慢 peer 拖长尾，但多数派 2/3 仍可提交 | 尾延迟被最慢副本放大；RTO 可能变长 | 慢 peer 注入列为 P1 之后实验；对外说"未做慢 peer 隔离" | "无慢 peer 隔离/背压" |
| 客户端/主控开销 | `raftctl` 单次进程启动 ~15 ms（RTO 探针必须扣除）；C=16 过订阅 | RTO 探针偏大 15 ms；C=16 吞吐波动 | 探针开销入 JSON；C=16 只作压力上限 | — |
| 指标桶粗糙 | `raft_propose_latency_seconds` 桶 1/5/10/50/100/… ms | 服务端 p99 只能粗估 | 以客户端计时为准；metrics 只交叉校验 | — |
| 快照安装条件多 | 本次 60 KB 快照 install 均值 19.8–22.0 ms；重启→追平 82–528 ms（受启动/快照就绪时机影响） | 单看"安装时间"会误导 | 同时报快照字节 + install 直方图；不对外做主数字 | "条件：快照 ≤1 MB" |
| 配置漂移 | 段大小/snapshot interval/payload 都会改数字 | 不同轮不可比 | `config` 全量入 JSON；README 引用写死条件 | — |

### 4.2 对外表述边界（一句话）

> "这些数字来自**单机 3 进程、WSL2 + ext4、单 Raft 组、静态成员、无故障注入**的实验室环境；写延迟受 fsync 支配，RTO 受 election_timeout 支配；不代表跨机、多组、生产负载。"

---

## 5. README / 网页展示（只放 1 个主数字 + 条件 + 边界）

### 5.1 展示原则

1. **README 只放 1 个主数字**：kill -9 leader ~0.5 s 恢复写入（选它的理由见 §1.2）。
2. **条件与数字同一行/同一段**：N=3、WSL2、单机 3 进程、election_timeout=300 ms。
3. **边界单独一句**：单机 loopback、单组、非生产。
4. **证据三件套**：来源（`artifacts/perf/<date>/raw.json`）+ 命令（`python3 scripts/bench/perf_bench.py --phase all`）+ 日期。
5. **网页只做静态证据卡**，不做实时数字（与 `docs/整合/43_简历网页联动的面试风险与修改方案.md` H2 一致）。
6. **README/网页/简历三处数字必须同源**（同一份 raw.json + 同一日期）。

### 5.2 README 粘贴块（草案，只含 1 个主数字；最终位置由 48b 方案决定）

```markdown
### 性能（单机 3 进程 · WSL2 参考机 · 2026-12-01）

- **kill -9 leader 后 ~0.5 s 恢复写入**（7 次实测 0.37–0.76 s；N=3，election_timeout=300 ms）。
- 复现：`python3 scripts/bench/perf_bench.py --phase all --repeats 3`；
  证据：`artifacts/perf/2026-12-01/raw.json`（含写延迟/吞吐完整口径）。
- 边界：单机 loopback、WSL2 + ext4、单 Raft 组、静态成员；数字受 fsync 支配，不代表跨机/多组/生产。
```

> README 首屏**不放** p50/p99 与 ops/s：它们放在 `artifacts/perf/<date>/summary.md` 与性能口径文档里，面试追问时口头给（见 §5.2.1）。
> 上块中的日期/证据路径在 P1-0 跑完后替换为实际产物；**当前仓库内还没有 `artifacts/perf/2026-12-01/`**（pilot 数据在 WSL `~`，见附录 A）。

### 5.3 demo-site 卡片（草案，只含 1 个主数字）

```html
<button class="metric"
  data-title="性能（WSL2 单机）"
  data-detail="kill -9 leader 后 ~0.5 s 恢复写入（7 次 0.37–0.76 s；N=3，election_timeout=300 ms）。
               来源：artifacts/perf/2026-12-01/raw.json；
               命令：python3 scripts/bench/perf_bench.py --phase all；日期：2026-12-01。
               写延迟/吞吐完整口径见 raw.json（首屏不放，避免脱离条件被误读）。
               边界：单机 loopback / WSL2 / 单组，非实时监控，不代表生产。">
  <b>~0.5 s</b><span>leader 故障恢复写入</span>
</button>
```

### 5.2.1 第 2 个数字（p50/p99）放哪

| 位置 | 放什么 | 原因 |
|---|---|---|
| README 首屏 | **只放 RTO 主数字** | 1 个数字 + 条件 + 边界，避免信息过载 |
| `artifacts/perf/<date>/summary.md` | RTO + p50/p99 + 吞吐 + 快照安装 + 异常轮 | 完整证据，可点可查 |
| 面试追问 / 口播 | p50 8.9 ms / p99 9.8 ms + 分解（fsync×3 + 组提交窗口） | 展示"知道数字怎么来的" |
| 简历 | 如版面允许，只写 RTO 一句（与 README 同源） | 避免两套数字 |

### 5.4 与 48b / 43 的对接（重要）

- `docs/整合/_drafts/48b_readme_code_map.md` 当前把 **"无压测数据"写进 Known issues**，并在"3 个证据数字"里不放性能数字。**本方案完成后要改两处**：
  1. "3 个证据数字" → 扩为 4 个（或把 84.9% 覆盖率的展开说明让位），加入"~0.5 s 恢复写入"；
  2. Known issues 的"无压测数据" → 改为"有最小可信数字（WSL2 单机，见 artifacts/perf/），无生产 p99 / 跨机 / 多组数据"。
- `docs/整合/43_...md` 的 H1（数字不一致）、H2（网页像 live）、H4（缺证据链）同样适用于性能数字：必须同源 + 静态 + 三件套。

### 5.5 发布前口径检查清单

- [ ] README/网页/简历三处性能数字来自同一份 `raw.json`，日期一致；
- [ ] 数字旁有并发/环境条件（不允许裸数字）；
- [ ] 有边界句（单机/单组/非生产）；
- [ ] 有复现命令 + 证据路径；
- [ ] 没有"生产级 / 万级 QPS / 毫秒级 p99 / 跨机性能"等表述；
- [ ] 网页标注"静态证据页 · 非实时监控"；
- [ ] Known issues 已同步（无压测数据 → 有最小数字 + 边界）。

---

## 6. P1 路线

> 编号沿用 `docs/整合/40_P1实施计划.md`：P1-1 retention/GC、P1-2 S3/MinIO、P1-3 指标、P1-4 CI；本文件**新增 P1-0（性能数字）、P1-5（Windows 全绿）、P1-6（多 Raft 设计）**。P1-3/P1-4 已部分完成，不重复列。

### 6.1 现状盘点（2026-12-01）

| 项 | 现状 | 证据 |
|---|---|---|
| 性能数字 | **无**：无压测脚本、无固定口径、README/网页无数字 | 本次 pilot 为临时脚本（附录 A/B） |
| retention/GC | **未实现**：`src/`、`tools/`、`scripts/` 搜不到 `snapshot_gc`/`retention`；只有 40 的设计 | `grep -rln 'snapshot_gc\|retention' src tools scripts` → 空 |
| 真实 S3/MinIO | 代码有：curl 后端 + 严格 SigV4 mock 5/5；MinIO e2e 脚本在（需 docker，未进 CI）；aws-sdk 运行时未验证 | `scripts/linux/run_s3_e2e_minio.sh`、`docs/整合/29_Phase7_P3_S3真实适配.md` |
| Windows 全绿 | 64/64 target 构建 0 error；514 例 = 454 PASS + 60 SKIP + 0 FAIL；54 例 POSIX-only 编译掉；8 个 target 0 用例；P1 后只跑过 `--quick` | `artifacts/p0_final/SUMMARY.md`、`artifacts/p1_4/REPORT.md`、`docs/整合/37_未完成项优先级与执行计划.md` §P0-3 |
| 多 Raft | **无设计文档**；37 把它列 P2 | `docs/整合/37` §0、`docs/整合/46` §3 |
| P1-3 指标 | 已接 9 个归档/RPO 指标 + `archive_metrics_test`（TARGETS 64→65） | `docs/指标说明.md`、`artifacts/p1_4/ci_quick.log` |
| P1-4 flake/format | format 真门禁（clang-format 19.1.5）；flake 修 2/3，剩 `replica_no_setter_after_start_test` ~3% 产品竞态 | `artifacts/p1_4/REPORT.md` |

### 6.2 P1-0 性能数字与 harness（本次新增，**先做**）

| 项 | 内容 |
|---|---|
| 目标 | 按 §2–§3 实现 `scripts/bench/perf_bench.py`，跑 3 次全量，产出 raw.json + summary.md；README/网页各加 1 处主数字 |
| 依赖 | 现有二进制（`build-linux/bin/{replicationd,raftctl,bustub-replica}`）、WSL2 + ext4 环境、P0/P1 基线 |
| 验收 | 连续 3 次 C=1 p50 波动 <10%、p99 <20%；C=4/C=8 吞吐中位 ±20%；RTO 3 次全部 ≤900 ms；异常有证据；README/网页/简历同源 |
| 估时 | **1–1.5 人日**（脚本 0.5–1 d + 跑数/文档 0.5 d） |
| 优先级 | **P0（面试前必做）** |

### 6.3 P1-5 Windows 全绿

| 项 | 内容 |
|---|---|
| 目标 | ① `ctest` 全量（不是 `--quick`）2 轮 0 FAIL；② 60 SKIP 逐条分类（平台语义 vs 未实现），写进文档；③ 8 个 0 用例 target 逐个处置（加平台门禁或说明）；④ 长路径/文件锁/信号语义已知问题入文档 |
| 依赖 | 现有 64 target/514 例基线；Windows 工具链；`artifacts/p0_final` 的 Windows 日志 |
| 验收 | 2 轮全量 0 FAIL（不靠放宽断言）；SKIP 清单与原因表；8 个空 target 有结论；报告进 `artifacts/`；与 README Known issues 一致 |
| 估时 | **2–4 人日**（全量跑 2 轮 + 分类 + 文档） |
| 优先级 | **P1（面试前做，低成本高可信）** |

### 6.4 P1-6 多 Raft 设计文档

| 项 | 内容 |
|---|---|
| 目标 | 1 份设计文档（不实现）：单组 → 多组的扩展路径。至少覆盖：分片/路由（key→group、客户端 leader hint）、每组独立 Raft 与快照、跨组一致性边界、成员变更（joint consensus）为什么先不做、迁移/扩缩容、失败语义（部分组不可用）、容量估算与瓶颈（单组 fanout/fsync） |
| 依赖 | 单组实现与命令日志（`src/replication/raft_node.*`、`sql_command.*`）、32 SLO 契约、36/41 架构文档 |
| 验收 | 1 份 ≤10 页设计文档 + 3 个面试追问的答案（"为什么现在不做""迁移怎么做""跨组事务怎么办"）；**不写代码** |
| 估时 | **2–3 人日** |
| 优先级 | **P1（面试前做，零代码风险，JD 加分项）** |

### 6.5 P1-1 retention/GC

| 项 | 内容 |
|---|---|
| 目标 | 本地保留 N 代完整快照；归档保留策略（按天/数量）；WAL/timeline 可裁剪；GC 不删唯一可恢复点；可 pin 某代用于备份/PITR。安全不变量 G1–G7 见 40 §P1-1 |
| 依赖 | P1-3 指标（已接）；`snapshot_store` v2 世代目录；`wal_archive`；`archive_coordinator` 状态；备份/PITR 回归脚本 |
| 验收 | 8 类用例（保留 N 代/pin/未归档不删/WAL 引用不删/删除失败重试/并发/崩溃恢复/远端不删唯一副本）；GC 后 backup/PITR 仍通过；`/metrics` 有删除数/失败数；不产生孤儿 MANIFEST |
| 估时 | 设计 1 d；实现 + 测试 **3–5 人日** |
| 优先级 | **P2（面试前只做设计，不实现）**——与 40 §面试取舍、46 §6 一致 |

### 6.6 P1-2 真实 S3/MinIO

| 项 | 内容 |
|---|---|
| 目标 | `BUSTUB_ENABLE_S3=ON` 时 MinIO e2e 可跑；大文件 Multipart；凭据链/超时/重试/分页；无 secret 日志；aws-sdk 后端至少一个环境验证，否则明确"未运行时验证" |
| 依赖 | docker（MinIO）；curl 后端（默认）；`scripts/linux/run_s3_e2e_minio.sh`；`s3_object_store_*` |
| 验收 | MinIO job PASS（Put/Get/List 分页/Delete/Exists）；5 MB Multipart 下载 CRC 一致；断网重试；错误 secret 403；OFF 构建无依赖 |
| 估时 | 设计/冒烟 0.5–1 d；完整 **5–10 人日** |
| 优先级 | **P3（面试前只做设计 + 本地冒烟；不承诺运行时）** |

### 6.7 顺序、依赖与 1 周排期

```text
第 1 天   P1-0 性能数字（harness + 3 次跑数 + raw.json/summary）        ← 先做，后续文档都依赖
第 2–3 天 P1-5 Windows 全绿（全量 2 轮 + SKIP/空 target 分类 + 报告）
第 4 天   P1-6 多 Raft 设计文档（+ 3 个追问答案）
第 5 天   README/网页/简历数字对齐 + 面试口径彩排 + Known issues 同步
（可选）  P1-1/P1-2 各 1 页设计（不实现），有时间再做
```

依赖关系：P1-0 无依赖；P1-5 依赖 Windows 工具链与现有基线；P1-6 依赖单组文档；P1-1 依赖 P1-3 指标；P1-2 依赖 docker 环境。

### 6.8 与既有计划的关系

- `docs/整合/40_P1实施计划.md`：P1-3 指标、P1-4 CI 已完成/部分完成；本文件新增 P1-0/P1-5/P1-6，并把 P1-1/P1-2 降为"面试前只设计"（与 40 §面试取舍、46 §6 一致）。
- `docs/整合/37_未完成项优先级与执行计划.md`：P2 的"组提交/apply/锁/快照性能、慢 peer 隔离"**不在 P1**；本次只把发现写进 §4（分段 WAL 每条一次 fsync、单组 fanout），作为 P2 输入。
- `docs/整合/46_架构能力差距与学习计划.md`：面试前最缺"性能/规模数据"与"文件系统深度"；P1-0 补前者，P1-6 补规模叙事，文件系统按 46 的独立计划走。

---

## 7. 面试前做什么、不做什么

### 7.1 做（按顺序，含产出）

| # | 事项 | 产出 | 验收 |
|---|---|---|---|
| 1 | 跑 3 次全量 benchmark | `artifacts/perf/<date>/raw.json` + `summary.md` | 3 次波动 <20%；异常有证据 |
| 2 | README 性能段 + demo-site 性能卡 | 各 1 处主数字 + 条件 + 边界 + 三件套 | 与 raw.json 同源；48b/43 清单全过 |
| 3 | Windows 全量 2 轮 | 报告 + SKIP/空 target 分类 | 0 FAIL；不靠放宽断言 |
| 4 | 多 Raft 设计文档 + 3 个追问答案 | 1 份文档 | 能讲 3 分钟、被追问 3 层 |
| 5 | 准备 3 个"异常解释"故事 | 口播稿 | 见 §8.3 |
| 6 | 简历/网页/README 数字对齐 | 统一口径 | 三处一致；无"生产级/万级 QPS" |

### 7.2 不做（及原因）

| 不做 | 原因 | 替代 |
|---|---|---|
| retention/GC 实现 | 3–5 d，面试不考，半成品风险高 | 1 页设计 + "知道坑" |
| 真实 S3/MinIO 运行时 | 需 docker/凭据，5–10 d，收益低 | 1 页设计 + 现有 e2e 脚本说明 |
| 多 Raft/动态成员实现 | 范围太大，容易烂尾 | 设计文档 + 面试口径 |
| 性能优化改代码（WalLog 批量 fsync、慢 peer 隔离） | 会动核心持久化语义，P1 不做 | 记录 P2；面试讲"知道瓶颈与权衡" |
| TLS/认证/升级/审计 | 生产化，不是实习重点 | 一句话边界 |
| 调参刷数字（调小 election_timeout、关 fsync、换 tmpfs） | 破坏语义、数字不可信 | 禁止 |
| 在 CI 加性能门禁 | 噪声大、易 flake | release checklist + 基线对比 |

### 7.3 面试口径（能说 / 不能说）

**能说**：

> "3 节点单机（WSL2）上，kill -9 leader 后约 0.5 s 恢复写入，7 次 0.37–0.76 s；
> 单客户端写 p50 8.9 ms / p99 9.8 ms。延迟主要来自三次 fsync（leader + 2 follower 串行复制）
> 和 500 µs 组提交窗口；吞吐受分段 WAL 每条一次 fsync 限制，C=16 约 269 ops/s。
> 这些是单机 loopback 实验室数字，不代表跨机/多组/生产。"

**不能说**（与 `面试资料/03_题库与模拟面试/03_题库_项目追问/03_业务与包装/01_业务视角问题库.md` Q10 的危险答案一致）：

- "生产级" / "高可用 SLA"；
- "万级 QPS" / "p99 个位数毫秒" / "毫秒级恢复"；
- "跨机性能"（没测过）；
- "多组/动态成员已实现"。

**被追问时的三层回答**：

1. 数字怎么来的 → 口径 + 命令 + 证据路径（§2/§3）；
2. 为什么是这个量级 → fsync 分解 + 组提交窗口 + 单组 fanout（§1.4/§4）；
3. 怎么改进 → P2：WalLog 批量 fsync（注意 I8 崩溃语义）、慢 peer 隔离、多组（设计文档 P1-6）。

### 7.4 5 天冲刺表（如果面试在即）

| 天 | 上午 | 下午 |
|---|---|---|
| D1 | 实现 `perf_bench.py`（可先复制 pilot 结构） | 跑 3 次 + raw.json/summary |
| D2 | README 性能段 + demo-site 卡片 | Windows 全量第 1 轮 |
| D3 | Windows 全量第 2 轮 + SKIP/空 target 分类 | 多 Raft 设计文档 1/2 |
| D4 | 多 Raft 设计文档 2/2 + 3 个追问 | 3 个异常解释故事 + 彩排 |
| D5 | 三处数字对齐 + Known issues 同步 | 全量复跑 1 次 + 缓冲 |

---

## 8. 验收

### 8.1 硬验收表（"连续 3 次波动 <20%，能解释异常"的落地）

| # | 检查项 | 阈值 | 判定方式 | 2026-12-01 pilot 状态 |
|---|---|---|---|---|
| A1 | C=1 p50 3 次波动 | <10% | 脚本算 (max−min)/median | 8.86/8.68/8.69 → **2.1% PASS** |
| A2 | C=1 p99 3 次波动 | <20% | 同上 | 10.05/9.78/9.72 → **3.4% PASS** |
| A3 | C=4 / C=8 吞吐中位 | ±20% | 3 次中位 vs min/max | C=4 236.7/240.3/255.6（-1.5%/+6.4%）**PASS**；C=8 264.8/264.2/269.5（±1.8%）**PASS** |
| A4 | C=16 吞吐（压力上限） | 中位 ±25% + 异常解释 | 3 次中位 vs min/max | 269.3/279.7/262.9 → 中位 269.3（-2.4%/+3.9%）**PASS**；另一批 3 次 266.9/265.0/201.6（中位 265.0，-24%，loadavg 2.71）已标 suspect |
| A5 | RTO | 3 次全部 ≤900 ms；相对波动**不适用**（选举超时 300–600 ms 随机 + id×47） | 绝对阈值 + 上界公式 | KV 499/409/642；SQL 370/435/543/755 → **7/7 ≤900 ms PASS** |
| A6 | 快照安装 | install 均值 ≤100 ms @ ≤1 MB；3 次中位 ±25% | 直方图 + 快照字节 | 19.8/20.0/22.0 ms（60 KB）**PASS**；重启→追平 82–528 ms 只作参考 |
| A7 | 异常可解释 | 每个 suspect 轮至少 1 条证据（stall/loadavg/fsync/metrics/日志） | JSON 字段存在 | 设计保证 |
| A8 | 同源一致 | README/网页/简历/raw.json 同一日期同一数字 | 人工 checklist | 待 P1-0 完成后验 |

> **A5 的说明**：RTO 的"3 次波动 <20%"在物理上做不到——`election_timeout` 随机区间 [300,600) ms + `id×47` 偏置，理论极差可达 2×；因此 RTO 用"绝对上界 + 分解解释"，不用相对波动。这是本方案对"<20%"要求的一处**有依据的例外**，必须写进验收说明。

### 8.2 "能解释异常"的最低要求与模板

每个异常轮必须能回答：**现象 → 证据 → 归因 → 是否影响对外数字**。示例（本次真实异常）：

```text
异常：C=16 第 3 轮吞吐 201.6 ops/s（前两轮 266.9/265.0，-24%）。
证据：同轮 loadavg 2.71（前两轮 1.36/2.14）；stall=0；fsync micro p50 0.92 ms 正常；
      /metrics propose 均值 89.95 ms（正常 60 ms 量级）。
归因：19 线程 / 16 vCPU 过订阅 + WSL 调度抖动（非 fsync、非选举、非网络）。
处置：该轮标 suspect 保留；对外用 3 次中位 269.3；重跑 1 次确认。
影响：不影响主数字（README 用 RTO，不用吞吐）。
```

其他必须能解释的异常类型：WSL guest 挂起（stall>0）、慢盘（fsync p99 升高）、选举竞争（term 变化）、客户端进程启动抖动（探针开销）、后台负载（loadavg 高）。

### 8.3 不满足时怎么办

1. 加重复（5 次取中位）；2. 确认绑核与数据目录在 ext4；3. 等机器空载重跑；4. 仍不满足 → **降低对外口径**（只发 RTO + C=1 延迟，不发吞吐/安装），而不是修饰数字。

### 8.4 交付物清单（P1-0 完成后）

- [ ] `scripts/bench/perf_bench.py` + `scripts/bench/README.md`（新增脚本，不改产品代码）
- [ ] `artifacts/perf/<date>/raw.json` + `summary.md` + `env.txt`
- [ ] README 性能段（1 主数字 + 条件 + 边界 + 三件套）
- [ ] demo-site 性能卡（静态 + 三件套）
- [ ] 简历性能 bullet（如版面允许；与 README 同源）
- [ ] 本文档 §8.1 的 A1–A8 全 PASS 记录

---

## 附录 A：pilot 实测原始数据（2026-12-01）

> 性质：临时 pilot（脚本在 `%TEMP%` / WSL `~`，**未进仓库**），用于验证 §2/§3 方法可行、给目标值定标；正式数据由 P1-0 的 harness 产出。

### A.1 环境

| 项 | 值 |
|---|---|
| 宿主 | Windows 11 + WSL2（`uname -r` = 6.18.40.1-microsoft-standard-WSL2） |
| CPU | 13th Gen Intel(R) Core(TM) i5-13490F（6P+4E / 16 vCPU），WSL `nproc=16` |
| 数据盘 | `/dev/sdd ext4`（vhdx），数据目录 `~/perf-pilot`（**不是** `/tmp`、**不是** `/mnt/c`） |
| 节点绑核 | `taskset -c 0/2/4`（物理核 0/1/2） |
| 客户端绑核 | `taskset -c 6,8,10,12,14,7,9,11,13,15,1,3,5`（轮转） |
| 二进制 | `build-linux/bin/{replicationd,raftctl,bustub-replica}`，mtime 2026-11-30 21:04（**源码若在跑数后被改动，必须重新构建并整组复测**） |
| 集群参数 | 3 节点、KV 状态机、`--segment-bytes 65536`（pilot 加快轮转；正式 harness 用 1 MiB 重标）、`--snapshot-interval-ms 0`（延迟）/`150`（安装） |
| fsync 微基准 | p50 0.91 ms / p99 2.28 ms（100 次，ext4） |

### A.2 KV 复制层延迟/吞吐（3 次，已绑核）

| 并发 | repeat | 吞吐 ops/s | p50 ms | p90 ms | p99 ms | 服务端 propose 均值 ms | stall |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 1 | 112.2 | 8.86 | 9.3 | 10.05 | 8.8 | 0 |
| 1 | 2 | 114.7 | 8.68 | 9.2 | 9.78 | 8.7 | 0 |
| 1 | 3 | 114.1 | 8.69 | 9.2 | 9.72 | 8.7 | 0 |
| 4 | 1 | 236.7 | 17.32 | 20.6 | 26.06 | 17.3 | 0 |
| 4 | 2 | 240.3 | 17.26 | 20.4 | 23.66 | 17.2 | 0 |
| 4 | 3 | 255.6 | 16.72 | 19.9 | 25.28 | 16.7 | 0 |
| 8 | 1 | 264.8 | 29.98 | 34.5 | 39.35 | 30.0 | 0 |
| 8 | 2 | 264.2 | 30.05 | 35.2 | 44.72 | 30.1 | 0 |
| 8 | 3 | 269.5 | 29.46 | 34.1 | 47.05 | 29.5 | 0 |
| 16 | 1 | 269.3 | 59.11 | 65.4 | 78.78 | 59.2 | 0 |
| 16 | 2 | 279.7 | 60.45 | 65.6 | 75.20 | 60.5 | 0 |
| 16 | 3 | 262.9 | 60.32 | 65.5 | 77.77 | 60.3 | 0 |

对照（**未绑核**，同机另 3 次，展示噪声来源）：C=1 113.5/113.9/115.2；C=4 234.2/141.3/249.6；C=16 261.1/208.5/262.0 → 未绑核时 C=4/C=16 出现 -40%/-20% 轮；绑核后消除（说明 §2.1 的绑核是必须项）。

### A.3 SQL 复制层（产品路径，C=1，2 次）

| repeat | ops | 失败 | 吞吐 ops/s | p50 ms | p90 ms | p99 ms | 服务端 propose 均值 ms |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 200 | 0 | 110.6 | 8.92 | 9.35 | 12.03 | 8.93 |
| 2 | 200 | 0 | 112.7 | 8.86 | 9.25 | 9.70 | 8.78 |

结论：SQL 执行开销可忽略，瓶颈在复制/fsync（与 KV 同量级）。

### A.4 kill -9 leader → 恢复写入（7 次）

| 层 | 次数 | 新 leader 观测 ms | 首次写 ACK ms | 重启追平 ms |
|---|---:|---:|---:|---:|
| KV | 1 | 487.0 | 499.3 | 60.6 |
| KV | 2 | 393.5 | 409.0 | 56.6 |
| KV | 3 | 628.4 | 642.4 | 60.2 |
| SQL | 1 | 355.6 | 370.0 | 60.4 |
| SQL | 2 | 706.2 | 755.3 | 84.7 |
| SQL | 3 | 401.8 | 434.9 | 88.5 |
| SQL | 4 | 511.7 | 542.6 | 65.1 |

- 中位：新 leader 487 ms，首次写 ACK **~499 ms**；范围 370–755 ms；7/7 ≤ 900 ms。
- KV 的"首次写 ACK"含 `raftctl` 进程启动 ~15 ms（基线单次 14.8–20.3 ms），SQL 的 interactive 路径不含。
- 与既有证据一致：`docs/整合/32` §4.2 记录实测 474 ms；`artifacts/showcase*/report.md` 记录 554/596/706 ms。

### A.5 快照安装（3 次；快照 60,290 B / index 2501）

| repeat | install 次数 | install 均值 ms | 重启→追平 ms | 说明 |
|---:|---:|---:|---:|---|
| 1 | 1 | 21.98 | 335.9 | 含进程启动 + 等 leader/快照就绪 |
| 2 | 1 | 20.00 | 527.7 | 同上；leader 快照就绪时机不同 |
| 3 | 1 | 19.84 | 82.0 | 同上 |

结论：**install 直方图稳定（~20 ms）**；"重启→追平"被进程启动/快照就绪时机主导（82–528 ms），所以不对外做主数字，只作为内部目标 + 边界说明。

### A.6 为什么是 8.7 ms / 269 ops/s（metrics 分解，30 条单客户端）

| 指标 | 原值（30 条） | 单条 |
|---|---|---|
| `raft_propose_latency_seconds`（leader） | sum 0.259855 s / count 30 | **8.66 ms** |
| `raft_wal_append_seconds`（leader） | sum 0.075767 s / count 30 | **2.53 ms**（组提交窗口 + fsync） |
| `raft_rpc_latency_seconds{type="append_entries"}` | sum 0.159504 s / count 94 | **1.70 ms/次**（3.1 次/条） |
| `wal_fsync_total`（leader） | 32（31 条记录） | 每条一次 fsync |
| `raft_rpc_requests_total{type="append_entries"}` | 94 | 每客户端线程都做全 peer fanout |

分解：8.66 ≈ leader fsync 2.53 + 2×follower fsync/RPC ≈5.0 + 组提交窗口 0.5 + apply/收尾 ≈0.6。

### A.7 结论

- 方法可行、波动可控（C=1 ~2%，C=4/8/16 <8% 于同批 3 次）；
- 目标值（RTO 中位 ≤700 ms、p50 ≤10 ms、p99 ≤20 ms、C=16 ≥200 ops/s）全部有余量；
- 主数字选 RTO 正确：它跨 KV/SQL 两层、7 次一致、可解释、且不依赖"吞吐好不好看"。

---

## 附录 B：复现命令

### B.1 本次 pilot（临时脚本，不在仓库；仅用于复核本文数字）

```bash
# WSL2 内执行（数据目录必须在 ext4）
python3 /mnt/c/Users/Administrator/AppData/Local/Temp/perf_pilot.py \
  --phase latency --repeats 3 --out ~/pilot-final.json
python3 /mnt/c/Users/Administrator/AppData/Local/Temp/perf_pilot.py \
  --phase failover --repeats 3 --out ~/pilot-failover.json
python3 /mnt/c/Users/Administrator/AppData/Local/Temp/perf_pilot.py \
  --phase snapshot --repeats 4 --keys 1000 --more 1500 --out ~/pilot-snapshot3.json
python3 /mnt/c/Users/Administrator/AppData/Local/Temp/perf_pilot_sql.py \
  --repeats 2 --ops 200 --out ~/perf-sql-pilot.json
```

### B.2 正式 harness（P1-0 目标命令）

```bash
# 全量：latency 3 轮 + failover 3 + snapshot 3 + sql 2，输出 raw.json/summary.md
python3 scripts/bench/perf_bench.py --phase all --repeats 3 \
  --out artifacts/perf/$(date +%Y%m%d)/raw.json

# 只跑延迟（快速回归，约 40 s/轮）
python3 scripts/bench/perf_bench.py --phase latency --repeats 3

# 与上次对比（回归门禁，WARN 不阻塞）
python3 scripts/bench/perf_bench.py --phase all \
  --baseline-json artifacts/perf/20261201/raw.json
```

### B.3 单点核对命令

```bash
# 服务端延迟直方图（交叉校验）
curl -s http://127.0.0.1:<metrics_port>/metrics | grep -E 'raft_(propose|wal_append|rpc)_latency_seconds_(sum|count)'

# fsync 微基准（ext4，100 次）
python3 - <<'EOF'
import os, time
p = os.path.expanduser("~/fsync-micro.dat"); lat = []
f = open(p, "wb")
for _ in range(100):
    f.seek(0); f.write(b"x"*128); f.flush()
    t = time.perf_counter(); os.fsync(f.fileno()); lat.append((time.perf_counter()-t)*1000)
f.close(); os.unlink(p); lat.sort()
print("p50=%.3fms p99=%.3fms" % (lat[50], lat[99]))
EOF

# RTO 手工复核（既有脚本）
bash scripts/linux/verify_p4.sh   # 输出 "new leader in Xms after kill -9"
```

---

## 附录 C：相关文档与代码索引

| 类别 | 位置 | 用途 |
|---|---|---|
| SLO / RTO / 时序参数 | `docs/整合/32_系统SLO与一致性契约.md` §2.2、§4.2、§6.3 | 目标值与上界依据 |
| 未完成项 / 优先级 | `docs/整合/37_未完成项优先级与执行计划.md` | P1/P2 边界、Windows 现状 |
| P1 计划 | `docs/整合/40_P1实施计划.md` | P1-1/P1-2 设计、P1-3/P1-4 现状 |
| 演示脚本 | `docs/整合/42_系统功能演示脚本方案.md`、`tools/showcase/showcase.py` | harness 复用 |
| 网页/简历风险 | `docs/整合/43_简历网页联动的面试风险与修改方案.md` | 展示口径、数字一致性 |
| 能力差距 | `docs/整合/46_架构能力差距与学习计划.md` | 面试优先级 |
| README 方案 | `docs/整合/_drafts/48b_readme_code_map.md` | §5.4 对接（"无压测数据"要改） |
| 指标清单 | `docs/指标说明.md` | 指标名/告警 |
| RTO 脚本 | `scripts/linux/verify_p4.sh` | RTO 测法复用 |
| MinIO e2e | `scripts/linux/run_s3_e2e_minio.sh` | P1-2 |
| 分段 WAL 每条 fsync | `src/replication/wal_log.cpp:481-488` | 吞吐上界依据 |
| 组提交窗口 | `src/replication/wal_writer.cpp:29`、`:349` | 延迟下限依据 |
| Propose 等待/复制 | `src/replication/raft_node.cpp:1631`、`:1747-1753`、`:1511` | 延迟/慢 peer 依据 |
| 选举参数 | `src/include/replication/config.h:77-78` | RTO 上界依据 |
| 直方图桶 | `src/include/replication/raft_node.h`（`propose_latency_`） | p99 粗估说明 |
| SQL 本地写路径 | `src/bustub_replica/replica_app.cpp`（Run/RunWrite） | SQL C=1 口径 |
| 工具 | `tools/raftctl/raftctl.cpp`、`tools/bustub-replica/options.cpp` | 客户端/参数 |
