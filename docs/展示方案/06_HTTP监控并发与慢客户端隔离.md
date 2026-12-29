# 06 HTTP 监控并发与慢客户端隔离

> **生成器更新说明（2026-12-29）：** 下文“同机另有 128 客户端 SQL 基准并发执行”的一次性现场说明只对 2026-12-26 历史运行与既有静态站点快照有效。现行 `showcase_http_isolation.py` 已不再把该现场写进每次运行的永久 `CAVEATS`；新运行只保留实测的 `environment.loadavg_start/end` 环境字段。历史 `demo-site/data/` 快照不重写。

> 本文记录极简电商演示 **Act 6/6（HTTP 监控并发与慢客户端隔离附录；早期开发阶段为 Step 10）** 的脚本口径、复现方式、实测结果与边界。
> 结论先行：新增单命令脚本 [showcase_http_isolation.py](../../scripts/demo/showcase_http_isolation.py) 只调用既有已验证 harness [http_server_bench.py](../../scripts/linux/http_server_bench.py)，在一个新证据目录里完成两类**真实**隔离场景。主运行 **PASS 10/10**（退出码 0，总耗时 42.193 s）：`slow-probe` 的 `blocking` 对照复现了监控饥饿（持住慢客户端 A 时 `/healthz` 探针 **0/30** 成功、30 次均 1 s 客户端超时；A 关闭后恢复 9/9），`epoll` 在 A 持续打开期间 **30/30** 成功（成功延迟 p50 **0.115 ms**、p99/max **0.407 ms**），关闭后恢复 9/9；`slow-reader`（epoll）在 16 个不读取 `/blob` 的慢客户端被持住时 `/healthz` **60/60** 成功（p50 **0.104 ms**、p95 **0.384 ms**、p99/max **77.284 ms**），全部 3 次试验的探针都先于写超时开始，48/48 慢读连接被服务端截断并释放（0 个读完整 8 MiB），打开 fd 从 during 峰值 **22** 回落到 after **6**（idle=6），恢复探针 9/9 成功。独立 `--ci` 复跑 `http_20261226_122731` 同样 **PASS 10/10**。
>
> **必须如实说明的边界**：这里的服务端是独立实验进程 `http-experiment-server`（固定路由 `HttpServer`，不接 Raft/WAL/S3），**不是**电商三节点集群本身；因此它证明的是 HTTP I/O 层“慢客户端占住连接时 `/healthz` 仍可响应、慢读连接会被写超时截断并回收”的**功能隔离**，不是电商 SQL/业务接口的容量基准或吞吐排名。`blocking` 的 0/30 是 Phase 0 病态对照的预期结果，不是“产品通过”；整体 PASS 的含义是 **epoll 隔离成立 + blocking 对照有效 + slow-reader 回收完成**。本次运行期间同一台 WSL2 主机上还有另一路 128 客户端 SQL 基准在并发执行，下面的绝对延迟按原样记录、未做洁净机房外推。

- 分支 / HEAD：`exp/http-server-io` / `ca66fdc33903f06bf89992e227240ea82f58cbd2`（未提交；本步只新增脚本、本文档与新 evidence，不改核心源码、既有 harness、既有脚本、CI 或其他步骤的产物）。
- 环境：WSL2 `Linux-6.18.40.1-microsoft-standard-WSL2 x86_64`；Python `3.14.4`（脚本仅用标准库）；二进制 `build-linux/bin/http-experiment-server`（SHA-256 `d0eb25de…6a2a`，1,624,360 字节）；harness `scripts/linux/http_server_bench.py`（SHA-256 `3740e331…b8d1`）。
- 新增脚本：[scripts/demo/showcase_http_isolation.py](../../scripts/demo/showcase_http_isolation.py)（只负责以子进程调用 harness、校验其退出码/汇总/证据文件、聚合与打印，**不复制**服务端逻辑）。
- 主实测运行目录：[artifacts/ecommerce-showcase/http_20261226_122640/](../../artifacts/ecommerce-showcase/http_20261226_122640/isolation_summary.json)（`isolation_summary.json`、`slow-probe/`、`slow-reader/`）。
- 独立 `--ci` 复跑：[artifacts/ecommerce-showcase/http_20261226_122731/](../../artifacts/ecommerce-showcase/http_20261226_122731/isolation_summary.json)（同样 PASS 10/10）。
- 相关文档：[00_预检与订单模型.md](00_预检与订单模型.md)、[01_并发阶梯与服务端指标.md](01_并发阶梯与服务端指标.md)、[02_并发故障与退款重放.md](02_并发故障与退款重放.md)、[03_日终对账与PITR.md](03_日终对账与PITR.md)。本附录与它们的 SQL/账本实验**互相独立**。

## 1. 与电商演示的关系

电商演示的主线是订单写入、故障注入、对账与 PITR；但运维侧判断“节点是否还活着”依赖低成本的 HTTP 探针（如 `GET /healthz`），负载均衡、编排器或值班脚本通常按它决定是否摘流/告警/重启。如果 HTTP 层被缓慢客户端阻塞（典型如只发了一半请求头就停住，或请求大响应却长期不读），那么即使数据库本身健康，健康检查也会超时，进而产生误摘流、误重启或监控盲区。因此“**监控探针不被慢客户端饿死**”与并发正确性同样属于演示需要交代的工程性质。

本附录把这一性质单独拿到隔离的 HTTP 实验进程上验证，**不修改电商 C++ 节点代码**，也不声称已经对 `bustub-replica` 的 `/healthz` 或 SQL 端口做了压测：

- 被测进程是 [http_experiment_server.cpp](../../tools/http-experiment-server/http_experiment_server.cpp) 构建出的 `http-experiment-server`：它复用 `bustub::replication::HttpServer`，只注册两条固定路由——`GET /healthz` 返回 `200` + `ok\n`（3 字节），`GET /blob` 返回 `200` + 指定大小的响应体（本附录为 8,388,608 字节）。没有 Raft/WAL/S3 装配，因此没有复制组收敛、磁盘或业务 SQL 的干扰，适合只观察 HTTP I/O 层的连接隔离。
- 资源证据来自 harness 对被测进程 `/proc/<pid>` 的采样（线程数、RSS、打开 fd 数），**不是**业务指标接口；实验进程也没有额外的业务 metrics 路由被本附录使用。
- 所有数字均来自本步新建的 `artifacts/ecommerce-showcase/http_<timestamp>/` 目录；之前已存在的 `artifacts/http-experiment/` 结果仅作背景参考，**未**并入本附录的任何表格或判定。

## 2. 场景、backend 与判定口径

### 2.1 两类慢客户端场景

| 场景 | 慢客户端行为 | 探针与恢复 | harness 关键检查 |
|---|---|---|---|
| `slow-probe` | 客户端 A 连接后只发送 `GET /healthz HTTP/1.1\r\nHost:`（不完整请求头），保持打开；等待 300 ms 后开始探针 | A 仍打开时顺序发送 10 个 `/healthz` 探针（单请求超时 1.0 s）；随后关闭 A，等待 300 ms，再发 3 个恢复探针 | 每个 backend × trial 的新进程、探针逐条记录延迟/状态、`a_open_before_probes_ms` 与 `a_hold_total_ms`、进程资源采样、服务退出 |
| `slow-reader`（仅 epoll） | 16 个原始 TCP 客户端请求 8 MiB 的 `/blob` 后**从不读取**（请求 `SO_RCVBUF=4096`，实际 8192）；在它们全部发出请求后约 100 ms 开始探针 | 慢客户端打开期间顺序发送 20 个 `/healthz` 探针（单请求超时 5.0 s，服务端写超时 200 ms）；等待写超时窗口结束后检查每个慢读连接，再发 3 个恢复探针 | 探针先于最早写 deadline 开始、慢读连接在超时后被截断/释放、0 个读完整响应、fd 与线程回落到 idle、恢复探针全部成功 |

### 2.2 为什么对照 `blocking` 与 `epoll`

- `blocking` 是 Phase 0 的同步基线：单个监听线程逐连接处理，读不完整请求头时会停在阻塞读上；此时客户端 A 把监听路径占住，新到的 `/healthz` 探针只能在后面排队并最终在客户端侧超时。A 关闭后监听线程腾出，服务随即恢复——这正是需要暴露的**监控饥饿病态**。
- `epoll` 把监听/连接设为非阻塞，用一个事件循环多路复用；每个连接独立维护输入、待写输出和 header/write deadline。因此 A 停在半截请求头、或慢读客户端不读取 8 MiB `/blob` 时，事件循环仍能处理其他连接的 `/healthz`；写超时到达后，服务器截断并关闭停滞的响应，释放对应 fd。服务端的 `--max-output-bytes 16777216` 给每个连接 16 MiB 的排队响应上界，避免单个慢读连接无界占用内存。
- 因此真实结果是**对照而非“两边都该通过”**：`blocking` 在 `slow-probe` 中 0/30 探针成功是预期基线结果；`epoll` 的 30/30 才是隔离目标。`slow-reader` 只允许 epoll（harness 的参数校验会拒绝 `blocking`，因为 blocking 是 Phase 0 病态基线，不是该场景的合法目标）。

### 2.3 包装脚本的 10 项门禁

`showcase_http_isolation.py` 对两个 harness 子进程都要求退出码 0、汇总存在且 `exit_ok=true`，其 `isolation_summary.json` 的 `checks[]` 逐项为：

1. `slow_probe_harness_exit_zero`：`slow-probe` 子进程退出 0 且未超时；
2. `slow_probe_summary_exit_ok`：harness `exit_ok=true`，`trials_valid == trials_total == 6`（3 trials × 2 backends）；
3. `slow_probe_blocking_baseline_valid`：blocking 是**对照**——要求 3/3 试验有效、A 在探针期间保持打开（`a_hold_total_ms > a_open_before_probes_ms`）、10 个探针都被尝试、恢复探针 9/9 成功、服务进程退出；**不**要求被持住时的探针成功（本运行观察到 0/30 与 30 次超时）；
4. `slow_probe_epoll_isolated`：epoll 3/3 试验有效、A 在 10 个探针期间保持打开、每个试验 10/10 被持住探针成功且零超时、恢复 9/9 成功、服务退出；
5. `slow_reader_harness_exit_zero`：`slow-reader` 子进程退出 0 且未超时；
6. `slow_reader_summary_exit_ok`：harness `exit_ok=true`，`trials_valid == trials_total == trials_passed == 3`；
7. `slow_reader_epoll_isolated`：3/3 试验 `passed`，harness 的 9 项必需检查全为真（服务存活、16/16 请求发出、响应头/Content-Length 正确、被持住探针全成功、恢复探针全成功、全部慢读连接 `released_after_timeout`、全部 `truncated`、fd 与线程回到 idle），每次探针都先于写 deadline 开始，48/48 尝试/发出、48 释放、48 截断、0 个完整 8 MiB 响应、无超时；
8. `evidence_files_present`：两个 harness 的 stdout/stderr 日志和汇总引用的 raw/resource/readers CSV 都存在；
9. `no_leftover_http_experiment_server`：运行后扫描 `/proc/*/exe`，不得残留 `http-experiment-server` 进程；
10. `trial_ports_closed`：汇总里 9 个试验端口逐一 TCP 连接检查，必须全部关闭（`connect_ex` 非 0）。

关于 `all_readers_closed_by_peer`：harness 将它列在 `info_checks`（信息项而非必需项），因为规范允许“停止写但不立即关闭、只要 fd 回到 idle”的实现；本运行该信息项 3/3 为真（48/48 被对端关闭），脚本把它记录在 `observations` 与 `readers.closed_by_peer` 中，不把它当作额外门禁。

## 3. 脚本用法

在仓库根目录的 WSL2 中（二进制已构建）：

```bash
python3 scripts/demo/showcase_http_isolation.py --trials 3
python3 scripts/demo/showcase_http_isolation.py --trials 3 --ci
```

默认一次运行会新建 `<out-root>/http_<YYYYmmdd_HHMMSS>/`（同秒冲突自动追加 `_2` 等后缀），依次调用两个 harness；人类可读进度走 stderr，汇总打印到 stdout。总耗时约 40 s，其中约 36 s 花在 blocking 对照的 30 次 1 s 超时上，epoll 与 slow-reader 本身只需数秒。

| 参数 | 默认 | 说明 |
|---|---|---|
| `--server` | `<repo>/build-linux/bin/http-experiment-server` | 被测实验二进制，必须存在且可执行 |
| `--harness` | `<repo>/scripts/linux/http_server_bench.py` | 既有已验证 harness |
| `--out-root` | `<repo>/artifacts/ecommerce-showcase` | 证据根目录；运行目录为 `<out-root>/http_<timestamp>` |
| `--trials` | `3` | `slow-probe` 每 backend 的 trial 数，同时也是 `slow-reader` 的 trial 数 |
| `--probes` | `10` | `slow-probe` 每次 trial 在 A 仍打开时发送的探针数 |
| `--recovery-probes` | `3` | 两个场景每次 trial 关闭慢客户端后的恢复探针数 |
| `--timeout` | `1.0` | `slow-probe` 单次探针超时（秒） |
| `--reader-probes` | `20` | `slow-reader` 每次 trial 的保持期探针数 |
| `--reader-timeout` | `5.0` | `slow-reader` 单次探针超时（秒） |
| `--slow-readers` | `16` | `slow-reader` 同时持住的非读取 `/blob` 客户端数 |
| `--slow-reader-bytes` | `8388608` | `/blob` 响应体大小（8 MiB） |
| `--max-output-bytes` | `16777216` | 传给服务端的每连接排队输出上界；必须 ≥ `--slow-reader-bytes + 256`，否则 harness 会以参数错误退出 |
| `--write-timeout-ms` | `200` | 服务端写超时（毫秒）；`slow-reader` 依赖它触发截断/回收 |
| `--harness-timeout` | `600.0` | 每个 harness 子进程的墙钟超时（秒） |
| `--ci` | 关 | **stdout 只输出一行紧凑 JSON**；进度和人类可读摘要走 stderr，文件照常落盘 |

退出码：**0 当且仅当上述 10 项门禁全部通过**；harness 非 0、汇总缺失/无效或任一检查失败为 1；参数、文件缺失、非 Linux 或不可执行等预检错误为 2。

`--ci` 输出的字段包括：`passed`、`exit_code`、`run_dir`、`checks_passed/checks_total`；`slow_probe`（`exit_code`、`passed`、`blocking_baseline_valid`、`blocking`、`epoll_isolated`、`epoll`，每个 backend 带 `gate_ok`、`trials`、`hold_ok/hold_total`、`hold_failed`、`hold_timeouts`、`hold_all_timed_out`、`hold_p50_ms`、`hold_max_ms`、`recovery_ok/recovery_total`、`a_open_ms_range`、`a_hold_ms_range`）；`slow_reader`（`exit_code`、`isolated`、`trials`、`trials_passed`、`hold_ok/hold_total`、`hold_p50_ms`、`hold_max_ms`、`recovery_ok/recovery_total`、`readers_sent`、`closed_by_peer`、`released`、`truncated`、`blob_complete`、`fd_idle/fd_during/fd_after`）；以及 `leftover_server_pids`、`ports_still_open`。

输出结构：

```text
artifacts/ecommerce-showcase/http_<stamp>/
  isolation_summary.json                  # 本步聚合：overall/checks/scenarios/observations/caveats、两条 harness 命令行与证据索引
  slow-probe/
    summary_slow-probe.json               # harness 场景汇总（by_backend: blocking, epoll）
    summary_slow-probe_blocking.json      # 单 backend 汇总
    summary_slow-probe_epoll.json
    summary.json                          # harness 合并视图
    harness_stdout.log harness_stderr.log
    raw_slow-probe_<backend>_t<trial>.csv
    resource_samples_slow-probe_<backend>_t<trial>.csv
    server_slow-probe_<backend>_t<trial>_{stdout,stderr}.log
  slow-reader/
    summary_slow-reader.json summary_slow-reader_epoll.json summary.json
    harness_stdout.log harness_stderr.log
    raw_slow-reader_epoll_t<trial>.csv
    slow_readers_slow-reader_epoll_t<trial>.csv   # 每个慢读连接的 released/truncated/bytes/closed_by_peer
    resource_samples_slow-reader_epoll_t<trial>.csv
    server_slow-reader_epoll_t<trial>_{stdout,stderr}.log
```

脚本写入的每条 harness 命令（绝对路径形式）保存在 `isolation_summary.json` 的 `scenarios.<scenario>.command` 数组中；用于复核的等价相对路径命令如下：

```bash
python3 scripts/linux/http_server_bench.py \
  --server build-linux/bin/http-experiment-server \
  --outdir artifacts/ecommerce-showcase/http_20261226_122640/slow-probe \
  --scenario slow-probe --backend blocking,epoll \
  --trials 3 --probes 10 --recovery-probes 3 --timeout 1.0

python3 scripts/linux/http_server_bench.py \
  --server build-linux/bin/http-experiment-server \
  --outdir artifacts/ecommerce-showcase/http_20261226_122640/slow-reader \
  --scenario slow-reader --backend epoll \
  --trials 3 --slow-readers 16 --slow-reader-bytes 8388608 \
  --max-output-bytes 16777216 --write-timeout-ms 200 \
  --probe-count 20 --recovery-probes 3 --timeout 5.0
```

## 4. 实测结果

主运行：[http_20261226_122640/isolation_summary.json](../../artifacts/ecommerce-showcase/http_20261226_122640/isolation_summary.json)（`overall.passed=true`，`checks_passed=10/10`，`exit_code=0`，`duration_s=42.193`；`slow-probe` harness exit=0、耗时 37.902 s，`slow-reader` harness exit=0、耗时 4.185 s）。以下延迟均为 harness 客户端侧墙钟毫秒值；成功延迟分位在样本上直接聚合（非成功探针不计入 success 分位，另列于超时数）。

### 4.1 `slow-probe`：半截请求头占住慢客户端 A 时的 `/healthz`

| backend | trials 有效/总数 | A 打开期间探针成功/总数 | 成功延迟 min / p50 / p95 / p99 / max（ms） | 失败与超时 | A 关闭后恢复探针 | A 开始前已打开（ms，范围） | A 保持总时长（ms，范围） |
|---|---|---|---|---|---|---|---|
| `blocking`（Phase 0 对照） | 3/3 | **0/30** | —（无成功探针；`latency_all` p50/p95/p99 = 1001.202 / 1001.566 / 1001.690） | 30 失败，30 均为客户端 1 s 超时 | **9/9**，p50 0.143、p95/p99/max 0.294 | 300.149 – 300.251 | 10319.786 – 10324.732 |
| `epoll`（隔离目标） | 3/3 | **30/30** | 0.050 / **0.115** / 0.238 / 0.407 / **0.407**（mean 0.1309） | 0 失败，0 超时 | **9/9**，p50 0.101、p95/p99/max 0.188 | 300.160 – 300.327 | 307.573 – 311.090 |

- 探针成功的定义是 harness 记为 `ok` 且状态 200、响应体 3 字节；blocking 的 30 个探针全部在 1 s 客户端超时处失败，服务并没有返回错误码。A 关闭约 300 ms 后，同一 blocking 进程立即恢复 9/9，说明失败确由 A 占住同步监听路径造成，而非进程崩溃。
- `a_open_before_probes_ms` 是“客户端 A 发出半截请求头 → 等待 300 ms 后开始探针”的实测时长；`a_hold_total_ms` 是“A 发出半截请求头 → 探针结束并关闭 A”的实测时长。epoll 的 `a_hold_total_ms`（307.573–311.090 ms）严格大于 `a_open_before_probes_ms`（300.160–300.327 ms），证明 10 个探针是在 A 仍打开时完成的；blocking 的 A 则被迫保持约 10.32 s（10 个探针逐个耗满 1 s 超时）。
- 每一行都来自该 backend 的 3 次独立试验（每次重启新进程）：blocking 的 3 次均为 0/10 + 10 超时、恢复 3/3；epoll 的 3 次均为 10/10、零超时、恢复 3/3。逐 trial 明细见 [slow-probe/summary_slow-probe.json](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-probe/summary_slow-probe.json) 与 [harness_stdout.log](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-probe/harness_stdout.log)。

### 4.2 `slow-reader`（epoll）：16 个不读响应的 `/blob` 客户端

每次试验真实参数：16 个慢读客户端、`/blob` 体 8,388,608 字节（线上含响应头 8,388,712 字节）、`--max-output-bytes 16777216`、`--write-timeout-ms 200`、`--max-connections 128`、请求 `SO_RCVBUF=4096`（实际 8192）、保持 100 ms 后开始探针、20 个保持期探针、3 个恢复探针。

| trial | 保持期探针 | 保持期延迟 p50 / p99（ms） | 恢复探针 | 慢读连接 发出/关闭/释放/截断 | 完整 8 MiB 响应 | 服务端 fd idle → after | harness 判定 |
|---|---|---|---|---|---|---|---|
| 1 | 20/20 | 0.112 / 59.171 | 3/3 | 16/16/16/16 | 0 | 6 → 6 | PASS |
| 2 | 20/20 | 0.099 / 33.865 | 3/3 | 16/16/16/16 | 0 | 6 → 6 | PASS |
| 3 | 20/20 | 0.099 / 77.284 | 3/3 | 16/16/16/16 | 0 | 6 → 6 | PASS |
| **合计** | **60/60**，0 失败/0 超时 | 合并 min / p50 / p95 / p99 / max = 0.037 / **0.104** / 0.384 / **77.284** / **77.284**（mean 2.945033） | **9/9**，p50 0.150、p95/p99/max 0.321 | **48/48/48/48** | **0** | before/after 均 6 | **3/3 PASS** |

- 全部 3 次试验都满足 `probes_overlapped_write_window=true`：探针在最早写 deadline 之前就开始（harness 汇总 `trials_with_probes_starting_before_write_deadline=3`），所以 60/60 成功确实发生在慢写者仍处于写窗口内，而不是等写超时结束后的“补测”。
- 48 个慢读连接全部表现为：服务端先发 `200` 与 `Content-Length: 8388608` 响应头，随后在客户端不读取造成的背压与 200 ms 写超时下被截断并关闭；每个连接读到的中位线字节数为 1,794,048（响应体 1,793,944），远小于完整 8,388,712 线上字节，且 `blob_body_complete=0`。harness 的 9 项必需检查与信息项 `all_readers_closed_by_peer` 在 3 个 trial 上全部为真（`checks_all_valid_trials`）。
- 每次 trial 结束后恢复探针 3/3 成功（合计 9/9），服务在写超时窗口之后和恢复探针之后都存活，端口最终关闭。
- 观测到保持期延迟存在一个 77.284 ms 的尾部样本（60 个样本的 p95 为 0.384 ms，p99 被该尾部样本拉高）。本机同时有另一路 128 客户端 SQL 基准在运行，本文按原样记录，不把它解释为服务端固有延迟，也不据此做容量结论。逐连接证据见 [slow_readers_slow-reader_epoll_t1.csv](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-reader/slow_readers_slow-reader_epoll_t1.csv) 等三份 CSV，汇总见 [slow-reader/summary_slow-reader.json](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-reader/summary_slow-reader.json)。

### 4.3 进程资源（`/proc/<pid>` 采样，按 trial 取中位数）

| 运行 / backend | 线程数 idle / during / after | RSS KB idle / during / after（peak） | 打开 fd 数 idle / during / after | 观察 |
|---|---|---|---|---|
| `slow-probe` / `blocking` | 2 / 2 / 2 | 4392 / 4396 / 4396（peak 4396） | 4 / 5 / 4 | 单个慢客户端只多占 1 个 fd；进程存活，恢复后 fd 回落 |
| `slow-probe` / `epoll` | 2 / 2 / 2 | 4404 / 4412 / 4412（peak 4412） | 6 / 7 / 6 | 固定 2 线程；A 打开期间多 1 个 fd，after 回到 idle |
| `slow-reader` / `epoll` | 2 / 2 / 2 | 20796 / 168272 / 78152（peak 168272） | 6 / 22 / 6 | 16 个慢读连接同时打开时 fd=22（idle 6 + 16），写超时并关闭后 fd 回到 6；线程始终 2；after 的 RSS 仍高于 idle（78,152 KB vs 20,796 KB），本场景只对 fd/线程与连接回收设门禁，**不**以 RSS 回到 idle 为判据，也不据此判断是否存在内存泄漏 |

资源证据来自 harness 的 `resource_samples_*.csv`（每 50 ms 采样）与 `isolation_summary.json` 中压缩的 `resources` 字段；`fds_returned_to_idle` 与 `threads_returned_to_idle` 是 harness 对每个 slow-reader trial 的必需检查，本运行 3/3 通过。

### 4.4 PASS/FAIL 汇总与独立 `--ci` 复跑

| 检查对象 | harness 退出码 | harness `exit_ok` | 包装门禁 | 结论 |
|---|---|---|---|---|
| `slow-probe` / `blocking`（对照） | 0 | `true`（6/6 trials 有效） | `slow_probe_blocking_baseline_valid = ok` | 对照有效：**被持住期间 0/30 探针成功、30 次 1 s 超时；关闭后恢复 9/9**（病态复现，不代表隔离通过） |
| `slow-probe` / `epoll`（隔离目标） | 0 | `true` | `slow_probe_epoll_isolated = ok` | **PASS**：被持住期间 30/30、零超时，恢复 9/9 |
| `slow-reader` / `epoll` | 0 | `true`（3/3 trials 有效且 passed） | `slow_reader_epoll_isolated = ok` | **PASS**：保持期探针 60/60、恢复 9/9、48/48 慢读连接释放并截断、fd 回到 idle |
| 证据完整、无残留进程、试验端口关闭 | — | — | 3 项均 ok | **PASS**：9 个试验端口全部关闭，无 `http-experiment-server` 残留进程 |
| **整体** | **两个 harness 均 0** | 均 `true` | **10/10 ok** | **PASS（exit_code=0）** |

独立复跑（`--ci`，相同参数、不同时间与证据目录 `http_20261226_122731`）：**PASS 10/10，exit_code=0**。快照数字：blocking 被持住探针 0/30（30 次超时）、A 打开 300.155–300.247 ms、保持 10321.222–10383.162 ms、恢复 9/9；epoll 被持住探针 30/30（p50 0.121 ms、max 0.185 ms）、A 打开 300.131–300.210 ms、保持 309.218–475.211 ms、恢复 9/9；slow-reader 保持期探针 60/60（p50 0.132 ms、max 90.849 ms）、恢复 9/9、48 发出/关闭/释放/截断、0 完整响应、fd idle/during/after = 6/22/6。完整机器可读结果见 [http_20261226_122731/isolation_summary.json](../../artifacts/ecommerce-showcase/http_20261226_122731/isolation_summary.json)。

复跑时 `--ci` 的 stdout 原文（单行 JSON）：

```json
{"passed":true,"exit_code":0,"run_dir":"artifacts/ecommerce-showcase/http_20261226_122731","checks_passed":10,"checks_total":10,"slow_probe":{"exit_code":0,"passed":true,"blocking_baseline_valid":true,"blocking":{"gate_ok":true,"trials":3,"hold_ok":0,"hold_total":30,"hold_failed":30,"hold_timeouts":30,"hold_all_timed_out":true,"hold_p50_ms":null,"hold_max_ms":null,"recovery_ok":9,"recovery_total":9,"a_open_ms_range":[300.155,300.247],"a_hold_ms_range":[10321.222,10383.162]},"epoll_isolated":true,"epoll":{"gate_ok":true,"trials":3,"hold_ok":30,"hold_total":30,"hold_failed":0,"hold_timeouts":0,"hold_all_timed_out":false,"hold_p50_ms":0.121,"hold_max_ms":0.185,"recovery_ok":9,"recovery_total":9,"a_open_ms_range":[300.131,300.21],"a_hold_ms_range":[309.218,475.211]}},"slow_reader":{"exit_code":0,"isolated":true,"trials":3,"trials_passed":3,"hold_ok":60,"hold_total":60,"hold_p50_ms":0.132,"hold_max_ms":90.849,"recovery_ok":9,"recovery_total":9,"readers_sent":48,"closed_by_peer":48,"released":48,"truncated":48,"blob_complete":0,"fd_idle":6.0,"fd_during":22.0,"fd_after":6.0},"leftover_server_pids":[],"ports_still_open":[]}
```

## 5. 局限与边界

1. **被测对象是隔离 HTTP 实验进程，不是电商节点**：`http-experiment-server` 是固定路由的 `bustub::replication::HttpServer`，不接 Raft/WAL/S3，也没有 SQL 执行；本附录证明的是 HTTP I/O 层的慢客户端隔离与回收，不能替代三节点 `bustub-replica` 的 SQL 并发/健康检查测试。`/healthz` 在这里是实验进程上的固定探针路由，编号 01–03 的电商 SQL 结果来自另外的运行，两者不互相外推。
2. **功能隔离，不是容量或基准**：每场景仅 3 个 trial，探针数为 30/60 个（外加 9 个恢复探针）；全部在本机 WSL2 loopback（`127.0.0.1`）上测客户端墙钟延迟，没有跨机网络、TLS、真实网关或持续压测。数字只描述本次运行，不用于吞吐排名，也不与 `artifacts/http-experiment/` 的既有数字合并。另需注意：`slow-reader` 的截断结论依赖 8 MiB 响应远大于 loopback socket 缓冲与 200 ms 写窗口；把 `--slow-reader-bytes`/`--slow-readers` 调小可能让响应在写超时前写完，harness 会因 `truncated=0`、`readers_blob_body_complete>0` 判失败（开发期用 1 MiB × 4 的临时冒烟验证过这一点，该临时目录已删除、未纳入证据）。
3. **同机并发负载干扰**：本次运行期间另一个 agent 正在同一 WSL2 主机上执行 128 客户端 SQL 基准（主运行 `/proc/loadavg` 1 分钟值 0.06 → 0.22，`--ci` 复跑 0.19 → 1.66），可能造成调度抖动（如 slow-reader 保持期的 77.284 ms / 90.849 ms 尾延迟）；这些尾延迟按原样报告，不归因为某段代码，也不代表洁净环境上限。
4. **`blocking` 的 0/30 是预期病态对照**：如果读者只看成功数，容易误以为实验失败；请连同“关闭 A 后立即恢复 9/9”和 epoll 的 30/30 一起读。`slow-reader` 只测 epoll 是 harness 的明确约束（拒绝 blocking），因此没有 blocking 的 slow-reader 数字。
5. **“回收”的断言范围**：门禁验证的是慢读连接被截断/释放、0 个完整 8 MiB 响应、fd 与线程回到 idle；**不**要求 RSS 回到 idle（本运行 slow-reader after RSS 78,152 KB，高于 idle 20,796 KB），也不验证 `malloc` 返还策略。`all_readers_closed_by_peer` 是信息项，不单独作为通过条件。
6. **仅本机动态空闲端口**：每个 trial 使用 harness 动态分配的新端口并在结束时终止服务；运行后已确认无 `http-experiment-server` 进程残留、9 个试验端口均关闭。但这不是对防火墙/容器网络或外部调用方的验证。

## 6. 证据索引（主运行 `http_20261226_122640`）

| 路径 | 内容 |
|---|---|
| [isolation_summary.json](../../artifacts/ecommerce-showcase/http_20261226_122640/isolation_summary.json) | 聚合汇总：`overall`、10 项 `checks`、两个场景的紧凑指标、`observations`、局限 `caveats`、完整命令行、SHA-256 与 `/proc/loadavg` |
| [slow-probe/harness_stdout.log](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-probe/harness_stdout.log) | harness 原始 stdout：每个 trial 的 `order`、`a_open_before_probes_ms`、`a_hold_total_ms`、探针结果与分位、最终 `exit_ok` |
| [slow-probe/summary_slow-probe.json](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-probe/summary_slow-probe.json) | slow-probe 全量汇总（按 backend 的探针延迟、试验行、资源分位） |
| [slow-probe/summary_slow-probe_blocking.json](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-probe/summary_slow-probe_blocking.json) / [summary_slow-probe_epoll.json](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-probe/summary_slow-probe_epoll.json) | 各 backend 的单 backend 汇总 |
| `slow-probe/raw_slow-probe_{blocking,epoll}_t{1,2,3}.csv` | 逐探针原始行（phase=hold/recovery、seq、ok、latency_ms、status、body_bytes、error） |
| `slow-probe/resource_samples_slow-probe_{blocking,epoll}_t{1,2,3}.csv` | 每 50 ms 的线程/RSS/fd 采样 |
| [slow-reader/harness_stdout.log](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-reader/harness_stdout.log) | slow-reader 每次 trial 的 PASS 行、合并探针分位、读者计数与资源中位数 |
| [slow-reader/summary_slow-reader.json](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-reader/summary_slow-reader.json) | slow-reader 全量汇总（必需检查、信息检查、每 trial 的 checks/readers/probes/resources） |
| [slow-reader/slow_readers_slow-reader_epoll_t1.csv](../../artifacts/ecommerce-showcase/http_20261226_122640/slow-reader/slow_readers_slow-reader_epoll_t1.csv) | 每连接一行：opened、request_sent、closed_by_peer、released_after_timeout、truncated、bytes_received、blob_body_complete、end_reason 等（t2/t3 同构） |
| `slow-reader/raw_slow-reader_epoll_t{1,2,3}.csv`、`slow-reader/resource_samples_slow-reader_epoll_t{1,2,3}.csv` | 逐探针原始行与进程资源采样 |
| `slow-probe/server_*.log`、`slow-reader/server_*.log` | 每个 trial 的 `http-experiment-server` stdout/stderr（含 `OPTIONS backend=... header_timeout_ms=5000 write_timeout_ms=... max_connections=128 max_output_bytes=...`） |
| [http_20261226_122731/isolation_summary.json](../../artifacts/ecommerce-showcase/http_20261226_122731/isolation_summary.json) | 独立 `--ci` 复跑的同结构汇总（PASS 10/10） |

主运行 `slow-probe` 的每次试验都启动了新的服务进程（`server_exit.exited=true`），`slow-reader` 同理；`isolation_summary.json` 的 `observations.trial_ports_checked` 列出 9 个已检查且全部关闭的端口。所有文件均为本次未提交的新增产物；没有改动 `artifacts/http-experiment/`、`artifacts/ecommerce-startup/`、`artifacts/ecommerce-showcase/` 下其他步骤的目录，也没有提交 commit。
