# scripts/bench · 最小可信性能基准（P1-0）

`perf_bench.py` 是 BusTub 复制层的性能基准入口，只调用**现有二进制**与 HTTP `/metrics`：

- `build-linux/bin/replicationd`（3 节点、kv 状态机、分段 WAL、v2 快照）
- `build-linux/bin/raftctl`（外部客户端/观察者，`--propose --count N` 逐条 ACK）
- `GET /metrics`、`GET /readyz`

不改 `src/**`、`tools/**`、`CMakeLists.txt`，零第三方依赖（Python 3 标准库），
口径与验收见 `docs/整合/_drafts/48c_perf_p1.md`（§2 方法、§3 harness、§8 验收）。

## 用法（WSL2 内执行）

```bash
# 全量：latency 3 轮 + failover 3 次 + snapshot 3 次（约 3–5 分钟）
python3 scripts/bench/perf_bench.py --phase all --repeats 3

# 只跑延迟（C=1 三次 + C=16 吞吐一次；约 1 分钟）
python3 scripts/bench/perf_bench.py --phase latency --concurrency 1 --count 600 --repeats 3

# 只跑 failover（kill -9 leader → 新 leader 首次成功 ACK）
python3 scripts/bench/perf_bench.py --phase failover --failover-repeats 3

# 只跑快照安装（follower 重启 → 追平）
python3 scripts/bench/perf_bench.py --phase snapshot --snapshot-repeats 1

# 指定产物目录/JSON（默认 artifacts/perf/<YYYYMMDD>/）
python3 scripts/bench/perf_bench.py --phase all --out-dir artifacts/perf/20261201
```

数据目录必须在 **ext4**（默认 `~/bustub-perf`，脚本用 `findmnt` 检查，tmpfs/drvfs 直接退出 2）。
端口默认 raft `19301..`、metrics `19401..`，避开 demo 端口；可用 `--port-base` / `--metrics-port-base` 覆盖。

## 主要参数

| 参数 | 默认 | 说明 |
|---|---|---|
| `--phase` | `all` | `latency` / `failover` / `snapshot` / `all` |
| `--nodes` | `3` | 节点数（>=3 奇数） |
| `--concurrency` | `1` | 延迟阶段并发列表，如 `1` 或 `1,4,8,16` |
| `--count` | `600` | 每客户端正式样本数（与并发列表对齐） |
| `--warmup` | `100` | 每客户端丢弃的 warmup 条数 |
| `--repeats` | `3` | 延迟每配置冷启动重复次数（failover 默认同值） |
| `--throughput-concurrency` | `16` | 吞吐并发（latency 阶段内顺带跑） |
| `--throughput-count` | `250` | 吞吐每客户端样本数 |
| `--throughput-repeats` | `1` | 吞吐重复次数 |
| `--skip-throughput` | 关 | 不跑吞吐 |
| `--segment-bytes` | `1048576` | WAL 段大小（写进 JSON） |
| `--port-base` / `--metrics-port-base` | `19301` / `19401` | 端口基址 |
| `--pin-cpus` / `--no-pin-cpus` | 开 | 节点绑 0/2/4，客户端绑剩余核（taskset） |
| `--out-dir` / `--json` | `artifacts/perf/<YYYYMMDD>` | 产物目录 / JSON 路径 |
| `--strict` | 关 | WARN 也以非 0 退出（默认只有 FAIL 非 0） |
| `--keep` | 关 | 保留 `~/bustub-perf/runs/` 运行现场 |
| `--allow-stale-build` | 关 | 允许二进制早于源码（默认硬失败，先 `ninja -C build-linux`） |
| `--allow-non-ext4` | 关 | 允许非 ext4 数据目录（数字不可信） |

阈值：`--rto-threshold-ms 900`（硬）、`--p50-spread-threshold 20`（硬，%）、
`--p99-spread-threshold 20`（软，%）、`--throughput-floor 200`（软）。

## 产物

```text
artifacts/perf/<YYYYMMDD>/
  raw.json     # schema=bustub-perf/1：env/config/latency/failover/snapshot/summary/verdict
  summary.md   # 结论 + A1–A10 验收 + RTO/延迟/吞吐/分解/边界/异常轮
  env.txt      # uname/CPU/fs/二进制 mtime/绑核/端口/fsync 微基准
  logs/        # 每轮每节点的 replicationd 日志 + 客户端 stderr
  raw/         # 每轮每客户端的逐 ACK 时间戳 CSV（seq,t_ms,line）
```

## 口径（与 48c 对齐）

- **RTO（对外唯一主数字）**：3 节点稳定运行 → `SIGKILL` leader 时刻 → 新 leader **首次成功 ACK 一条新写**；
  同时记录“新 leader 被观测到”的时刻与 `raftctl` 探针启动开销（~15 ms，单列不扣）。不适用“3 次波动 <20%”
  （`election_timeout` 300 ms 随机区间 + `node_id×47` 偏置，理论极差可达 2×），改用绝对上界 + 分解解释。
- **写延迟**：单客户端串行（C=1）、payload ≤64 B、warmup 100 条后 600 样本；
  延迟 = 客户端相邻 ACK 间隔（含 RPC 往返）；p99 以客户端计时为准，服务端 histogram 仅交叉校验。
- **吞吐（C=16）**：压力上限口径，只进 artifacts，不进 README/网页/简历。
- **快照安装**：install 直方图 + 快照字节；`重启→追平` 被进程启动/快照就绪时机主导，只作参考。
- **每轮**：`rm -rf` 数据目录冷启动；跑前/跑后记录 loadavg；5 ms stall 采样（>50 ms 记 stall）；
  跑前 100 次 fsync 微基准；指标抓 leader 前后差值。
- **异常轮**：`suspect=true` 保留在 JSON 并列出原因（stall/loadavg/客户端超时/leader 漂移/指标缺失），
  不静默删除；对外只用中位。

## 已知噪声与排障

- **WSL2 + vhdx**：fsync 偶发长尾（首轮 fsync 微基准 p99 可能到 5–6 ms），p99 波动对冷盘/后台写回敏感；
  p50 受影响小。异常轮会在 `summary.md` §8 列出证据。
- **后台负载**：跑前 loadavg >2 会等待最多 60 s；仍有负载则标 suspect。跑数时不要同时编译/演示。
- **端口占用**：退出码 2 并列出占用端口；检查遗留 `replicationd` 或换端口基址。
- **构建过期**：脚本比对源码最新 mtime 与二进制 mtime，过期直接退出 2；先在 WSL 里
  `ninja -C build-linux`（不并发构建）再跑。
- **Python 依赖**：仅标准库；需要 `taskset`、`stdbuf`、`findmnt`（util-linux/coreutils）。
- **退出码**：0 = PASS/WARN；1 = FAIL（硬门禁不满足，或 `--strict` 下 WARN）；2 = 预检/参数错误。
