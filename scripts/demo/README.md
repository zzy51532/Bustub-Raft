# 演示脚本（Demo）

> 演示入口（核心三套驱动真实二进制：`bustub-replica` / `bustub-sql-client` / `raftctl` / `bustub-pitr`；`--extended` 追加的专项会直接运行对应的 gtest / benchmark / 混沌脚本，见 §2.5）：
>
> | 入口 | 定位 | 幕数 | 断言 | 实测耗时 |
> |---|---|---|---|---|
> | `showcase_system.sh` | **静态 SQL 基线**（P0–P4，固定 `--peers`，默认关闭动态成员） | 5 | 84 | ≈12–15 s |
> | `sql_raft_checks.sh` | SQL 事务 / Raft 专项 | 3 | 27 | ≈4–5 s |
> | `showcase_membership.sh` | **动态成员变更 SQL 演示**（learner join / promote / 故障切换 / remove / replace + retired） | 6 | **141** | ≈23–29 s |
> | `showcase_full.sh` | 一条命令依次跑三套（`--no-membership` / `--legacy` 只跑原两套） | 14 | **252**（三套合计；legacy 111） | ≈44–49 s（legacy ≈20 s） |
> | `showcase_btree.sh` | **B+ 树并发专项**（in-process gtest + 短基准；不是复制层真实进程 e2e） | 7 步 | 40 | ≈20 s |
> | `showcase_crash.sh` | **崩溃矩阵专项**（28 个既有崩溃点 + WAL 崩溃矩阵/冒烟） | 3 套测试 | 44（`--with-membership` 51） | ≈2.5 s |
> | `showcase_chaos.sh` | **网络混沌专项**（非 root 代理：healthy / kill-leader / partition-follower） | 3 场景 | 32 | ≈14–16 s |
> | `showcase_membership_boundaries.sh` | **动态成员边界**（能力门禁 / 快照 FENCE / pending 串行 / ID 边界） | 4 边界 | 49 | ≈0.5–0.8 s |
> | `showcase_full.sh --extended` | 三套主演示 + 上面四套专项（`--all` 为别名） | 7 套 | **417**（252 + 40 + 44 + 32 + 49） | ≈86 s |
>
> 浏览器演示台：`bash demo-site/serve.sh 8080` → `http://127.0.0.1:8080/demo-site/`（七套脚本按按钮真实运行；纯静态服务时只展示基线，按钮禁用）。
>
> 运行环境：**Linux / WSL2**；Windows 原生缺 `bustub-pitr` 和 POSIX 信号语义。
> 旧的网页实时控制台（`tools/showcase` + `scripts/linux/showcase.sh`）是 **legacy KV 静态控制台**，尚未接入动态成员，本目录不重写其 UI，见 §6。

## 1. 前置条件

```bash
# WSL2 Ubuntu / Linux
cd /mnt/c/Users/Administrator/Desktop/bustub-master

# 构建（demo 不编译；缺二进制时脚本退出码 2 并提示构建命令）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j"$(nproc)" --target \
  bustub-replica bustub-sql-client raftctl bustub-pitr
```

- `showcase_membership.sh` 只需要 `build-linux/bin/{bustub-replica,bustub-sql-client,raftctl}`（不需要 `bustub-pitr`）。
- 旧两套（`showcase_system.sh` / `sql_raft_checks.sh`，共享 `lib_demo.sh` 的 `preflight`）仍要求 `bustub-pitr` 存在。
- 运行时依赖：`bash`、`curl`、`python3`、`pgrep`、`ss`、`timeout`；**不需要 jq**（JSON 全部用 python3 解析）。
- 可用 `BUILD_DIR=<dir>` 指向其它构建目录（默认 `<仓库>/build-linux`）。

## 2. 三套演示

### 2.1 静态 SQL 基线：`showcase_system.sh`（5 幕，84 断言）

```bash
bash scripts/demo/showcase_system.sh --pace 1
bash scripts/demo/showcase_system.sh --scenario ha        # 只跑 1+2+3+5
bash scripts/demo/showcase_system.sh --ci --out /var/tmp/demo_base_check
```

覆盖（5 幕）：

1. 启动 3 节点（固定 `--peers`，**不启用 `--membership`**，静态模式行为不变）+ 选主；
2. SQL 写入（CREATE / INSERT / COUNT / SUM，commit == applied）；
3. kill follower / kill leader / 重启追平；
4. 快照 + `file://` 归档 + PITR；
5. `/readyz` `/metrics` / FENCE 负例 / 无残留。

期望：

```text
RESULT: PASS  duration≈12–15s  断言 84/84
```

选项（完整列表见 `--help`）：`--scenario basic|ha|recovery|all`、`--pace`、`--interactive`、`--ci`、`--keep`、`--no-color`、`--base-port`、`--timeout`、`--deadline`（默认 270）、`--inject-fail pitr|leader|none`、`--out`。
本脚本只作为**静态基线**保留；动态成员演示请跑 `showcase_membership.sh`。头部/`--help`/最终输出文案已标注“静态 SQL 基线（P0–P4，默认关闭动态成员）”。

### 2.2 SQL/Raft 专项：`sql_raft_checks.sh`（3 幕，27 断言）

```bash
bash scripts/demo/sql_raft_checks.sh --ci --out /var/tmp/demo_sql_check
```

覆盖（3 幕）：3 节点启动 → 事务 `BEGIN/COMMIT/ABORT`、read-your-writes、follower read（`--read-follower`）、三节点 `apply_lag=0` → kill follower / kill leader / 重启追平 / 无残留。

期望：

```text
RESULT: PASS  duration≈4–5s  断言 27/27
```

它 source 了 `showcase_system.sh` 的共享框架（`finish` / 断言 / 报告），自身不跑快照/PITR/FENCE。

### 2.3 动态成员 SQL 演示：`showcase_membership.sh`（6 幕，141 断言）

```bash
# CI：stdout 只输出一行 JSON；人类日志走 stderr，并写 --out 的 demo.json / summary.md
bash scripts/demo/showcase_membership.sh --ci --out /var/tmp/demo_membership

# 现场带停顿 + 保留现场日志
bash scripts/demo/showcase_membership.sh --pace 2 --keep --base-port 28600
```

6 幕（全部真实进程；连续 ID 0..5；SQL client 始终传完整 6 个 raft 端口）：

1. **启动 3 个 voter**：ids 0,1,2，`--membership --peers p0,p1,p2`；3/3 `/readyz=200`（同一轮）、唯一 leader、初始 `simple` 配置 voters `[0,1,2]`、learners `[]`。
2. **SQL 写入 + 快照 + 尾部写**：`CREATE TABLE t(id INT, v INT)`，插入 5 行 `(1,10)..(5,50)` → 在 leader 执行 `raftctl --snapshot`（带 CONFIG 的 v2 快照，`snapshot index=`）→ 快照后继续写 3 行 `(6,60)..(8,80)` → COUNT=8 / SUM=360。
3. **空盘 learner 3、4 加入追平**（快照 + 尾巴证据按聚合断言）：分别以 `--membership --join 127.0.0.1:<当前 leader 端口>` 启动（**不带 `--peers`**、空数据目录）；等 leader 的 `--membership --json` 稳定为 `simple`、voters `[0,1,2]`、learners `[3,4]`，leader 视角两者 `lag_entries=0`，learner 自己的 `applied==committed` 且已在 `applied.learners`；快照 + 尾巴证据：**至少一个** learner 的 `snapshot_index >= leader 快照 index`（确实走了带 CONFIG 的 v2 快照安装），且**两个** learner 的 `log_last_index > snapshot index`（都应用了快照之后的日志尾）；若 leader 在两次 join 之间切换，新 leader 本地没有旧快照，后加入的 learner 走普通日志追平是合法路径，因此不断言每个 learner 都 `snapshot_index >= index`，而是记录两者各自的 `snapshot_index`/`log_last_index` 到 observations（`snapshot_catchup`）。SQL 行数仍为 8/360，voters 仍只有 3 个（learner 不计票）。
4. **promote 3,4 → joint → C_new**：`raftctl --promote 3,4 --wait-change --timeout-ms <timeout*1000>`；期间后台轮询 leader 的 `--membership --json` 记录观察到的 phase（`joint`/`pending` 窗口短，**不硬断言必须采到 joint**；实测见过 `simple`、`simple,pending`、`simple,joint_committed`）。断言最终 stable `simple`、`latest`/`committed`/`applied` voters `[0,1,2,3,4]`、learners 清空、`--pending` 无、`change committed revision=` 与状态一致、revision 至少 +2、行数仍 8/360。
5. **故障切换 + 5→3**：先在当前 leader 上打一份带最新 CONFIG（5 voters）的快照（`raftctl --snapshot`；因为 leader 可能已在 step 2 后切换过、新 leader 本地没有旧快照，这一步同时演示“快照压缩 → kill -9 → 盘上恢复”）→ kill -9 当前 leader（可能是 0/1/2，也可能是 promote 后落到 3/4 的新 voter）→ 剩余多数派选主（leader 不同、term 递增）→ 其余 4 个 voter 稳定 simple → SQL COUNT/SUM 仍 8/360 → 被 kill 节点用**盘上配置重启**（`--membership --id <id> --port <port> --advertise-host ...`，不带 `--peers/--join`）→ `/readyz=200`、重新追平、leader 视角 `lag_entries=0` → `--remove 3,4 --wait-change`（若 leader 是 3/4，由 raftctl 的 leader 自移除/状态确认逻辑收口）→ `[0,1,2]` 稳定 simple、learners 清空、revision 至少 +2、SQL 仍 8/360；停止被移除的 3、4 进程。
6. **replace 当前 leader → retired**：空盘 learner 5 `--join <当前 leader>` → 追平等（learners=[5]、voters 仍 `[0,1,2]`、lag=0、applied 一致；行数 8/360）→ `raftctl --replace <当前 leader>=5 --wait-change --timeout-ms ...` → 新 3 voters（`[0,1,2,5] - {旧 leader}`）稳定 simple、learners 清空、`new leader != 旧 leader`、`change committed revision=` 与状态一致、旧 leader 报告 `retired=true` 且不是 leader。旧 leader SQL 请求不被接受：写探测 rc!=0（见 §6 说明）、`--read-follower` 直接报 `ERROR: cannot obtain read_index`（rc=1）；新 3 voters 通过完整 6 端口 SQL client 可读（8/360）且可继续写 `(9,90)`（9/450）。然后把旧 leader `kill -9` 后按盘上数据重启（不带 `--peers/--join`）：仍 `retired=true`、非 leader（`/readyz` 为 503 属预期）、写探测仍 rc!=0；最终 leader 在岗、COUNT=9 / SUM=450（被拒绝的 `(99,990)` 没有落盘）。停止所有节点并断言 `bustub-replica` 进程数 0、12 个预留端口无监听。

期望：

```text
RESULT: PASS  duration≈23–29s  断言 141/141
```

实测（2026-12-18 WSL，`--ci`）：`141/141 PASS`，耗时约 23–29 s（多数 23–26 s，重负载/固定端口复用下接近 29 s；多次重复见 §8）；`--base-port` 固定或随机均通过；不同运行里初始 leader / 被 replace 的 leader 可能是 0、1 或 2，最终 voters 相应为 `[1,2,5]` / `[0,2,5]` / `[0,1,5]`，断言按实际 leader 动态计算。

#### 选项

| 参数 | 作用 |
|---|---|
| `--ci` | 无颜色；人类输出走 stderr；stdout 只输出**一行** JSON；强制 `--pace 0` |
| `--out <dir>` | 额外写 `demo.json` / `summary.md`（相对路径相对仓库根解析）；不指定时只在现场目录内写报告，**默认不会写仓库 `artifacts/`** |
| `--keep` | 成功也保留现场目录（失败/超时总是保留并打印路径） |
| `--pace <秒>` | 每幕停顿供现场讲述（默认 `1.0`；`--ci` 时强制 0） |
| `--base-port <P>` | 固定端口：raft `P..P+5`、metrics `P+100..P+105`（12 个端口全部空闲才启动）；不传则自动选 12 个空闲端口 |
| `--deadline <秒>` | 总时长硬上限（默认 `90`；超时退出码 3 并保留现场；轮询循环也会提前退出） |
| `--timeout <秒>` | 单步/单次等待超时（默认 `25`；也作为 `--timeout-ms <秒*1000>` 传给 raftctl 变更命令） |
| `--no-color` | 关闭 ANSI 颜色（`NO_COLOR=1` 等效） |
| `-h`, `--help` | 打印帮助 |

- **退出码**：`0`=全部 PASS；`1`=有断言失败；`2`=预检/参数错误（未启动任何进程）；`3`=`--deadline` 超时（已完成步骤仍写报告）；收到 INT/TERM 时退出码 130 并保留现场。
- **默认现场目录**：`/var/tmp/bustub_demo_membership.XXXXXX`（`/var/tmp` 不可写时退回 `/tmp`）。成功默认清理；失败/超时/`--keep` 保留并打印 `ls` / `tail` 排查命令。
- **预检**：Linux；三个二进制可执行；`curl/python3/pgrep/ss/timeout` 存在；参数为合法整数/非负数；若发现上一场遗留的 `bustub-replica ... bustub_demo_membership.*` 进程则先报错退出 2（不自动杀未知进程）。
- **清理**：EXIT/INT/TERM trap 会停掉全部子进程（含后台 phase 轮询、写探测子 shell、被移除/已 retired 的节点），并 `pkill -9 -f "bustub-replica.*<DEMO_DIR>"` 兜底；实测结束后无残留进程/端口。
- `--auth-token` 在脚本内固定为 `demo-membership-token`；每个节点独立 metrics 端口用于 `/readyz` 轮询。

### 2.4 全功能版：`showcase_full.sh`（一条命令跑三套）

```bash
# 三套（schema=bustub-demo/full/2）：实测 252/252 PASS，约 44–49 s
bash scripts/demo/showcase_full.sh --ci --out /var/tmp/demo_full_check

# 只跑原来的两套（兼容旧流程；membership.skipped=true，合计 111 断言）
bash scripts/demo/showcase_full.sh --ci --legacy --out /var/tmp/demo_full_legacy
bash scripts/demo/showcase_full.sh --ci --no-membership --out /var/tmp/demo_full_legacy2

# 保留现场 + 固定端口
bash scripts/demo/showcase_full.sh --keep --base-port 27300
```

它依次跑（每次都传 `--ci --out <总输出>/<子目录>` 以及 `--keep` / `--base-port` / `--deadline` / `--pace` / `--timeout`）：

1. `showcase_system.sh`（5 幕，84 断言）；
2. `sql_raft_checks.sh`（3 幕，27 断言）；
3. `showcase_membership.sh`（6 幕，141 断言）。

期望（三套）：

```text
result=PASS  base 84/84  sql 27/27  membership 141/141  合计 252/252  ≈44–49 s
```

`--legacy` / `--no-membership`（只跑原两套）：`84/84 + 27/27 = 111/111`，约 20 s；`summary.json` 仍是 `bustub-demo/full/2`，`membership` 为 `{"skipped": true, "result": "SKIPPED", "rc": 0, ...}`，`totals.suites=2`、`totals.suites_skipped=1`。任何一套 rc!=0 或 JSON 缺失/非 PASS，总结果即 FAIL，退出码 1。

选项：

| 参数 | 作用 |
|---|---|
| `--ci` | 无颜色；stdout 只输出一行汇总 JSON；三套的详细人类输出在各自 `.log` |
| `--out <dir>` | 总输出目录（默认 `artifacts/demo_full/<时间戳>`；非绝对路径按仓库根解析） |
| `--keep` | 成功也保留三套的现场目录 |
| `--base-port <P>` | 固定端口，三套依次复用（成员演示需要 `P..P+5` 与 `P+100..P+105` 全部空闲；旧两套用 `P..P+2` / `P+100..P+102`） |
| `--deadline <秒>` | **每套**总时长上限（默认 300；分别传给三套） |
| `--pace <秒>` | 每幕停顿（默认 0.2；`--ci` 强制 0） |
| `--timeout <秒>` | 单步等待超时（默认 15；分别传给三套） |
| `--no-membership` / `--legacy` | 跳过第三套（等价；兼容旧行为） |
| `-h`, `--help` | 打印帮助 |

> `showcase_full.sh` 默认 `--out` 仍是旧的 `artifacts/demo_full/<时间戳>`（仓库内路径）；CI/临时运行建议显式传 `/var/tmp/...` 或 `--out artifacts/...` 后自行清理。`showcase_membership.sh` 单独运行时默认只写 `/var/tmp/bustub_demo_membership.*`，不写仓库。

### 2.5 扩展专项：`showcase_full.sh --extended`

原来的三套（`base` + `sql` + `membership`，252 断言）仍是默认行为，**schema 仍为 `bustub-demo/full/2`**。加 `--extended`（等价 `--all`）会再追加四套专项，**7 套共 417 断言**，schema 为 `bustub-demo/full/3`；这四套是**专项验证展示**，不全部是独立进程 e2e，报告里会明确标注：

```bash
# 全部七套（实测 2026-12-19 WSL：417/417 PASS，约 85.7 s）
bash scripts/demo/showcase_full.sh --extended --ci --out /var/tmp/demo_full_extended

# 单独运行每个专项（也可用于面试现场拆开演示）
bash scripts/demo/showcase_btree.sh --ci --out /var/tmp/demo_btree
bash scripts/demo/showcase_crash.sh --ci --out /var/tmp/demo_crash
bash scripts/demo/showcase_chaos.sh --ci --out /var/tmp/demo_chaos
bash scripts/demo/showcase_membership_boundaries.sh --ci --out /var/tmp/demo_boundaries
```

| 专项 | 脚本 | 实际做什么 | 断言（本次实测） | 时间 |
|---|---|---|---|---:|
| **B+ 树并发** | `showcase_btree.sh` | 3 个并发 gtest（12 个用例）+ 现场对比 `global` 与 `crabbing` 的写重基准（100k keys、8 线程、写重 uniform；记录写吞吐与 p99） | 40/40 | 20.69 s |
| **崩溃矩阵** | `showcase_crash.sh` | `crash_points_test` 全量 28 个既有崩溃点 + 登记表自检 + 4 条负向；`crash_matrix_smoke_test` 7 个用例；`crash_matrix_test` 4 个 WAL 用例 | 44/44 | 2.83 s |
| **网络混沌** | `showcase_chaos.sh` | 非 root 用户态代理：`healthy` → `kill-leader` → `partition-follower`（seed 1，每场景 100 ops，读 `lincheck` 判定） | 32/32 | 14.64 s |
| **动态成员边界** | `showcase_membership_boundaries.sh` | capability gate、缺 CONFIG 快照 FENCE/bootstrap 冲突、pending 串行（前 3 项为 gtest）；同 ID 改 endpoint 拒绝/同 endpoint 幂等/不能 add self（第 4 项为真实独立进程负例） | 49/49 | 0.55 s |

**边界与注意事项**：

- `showcase_btree.sh` 默认 `BTREE_TEST_PROFILE=smoke`（只缩小规模、不减少用例，适配 full 的 15s 单步 timeout）；`--timeout` 默认 45s。它依赖兼容版 `bustub-btree-bench`：会优先用 `$BUILD_DIR/bin/bustub-btree-bench`，若该二进制是只支持 `--duration` 的旧版，会**自动回退**到 `build-btree-tests/bin/bustub-btree-bench` 或其他 `build*/bin` 的兼容构建（报告 `bench_fallback=true`）。若没有兼容版本会退出 2；可先 `cmake --build build-linux --target btree-bench` 重建。
- `showcase_btree.sh` 是 **in-process 多线程 gtest + 进程内基准**，不是复制层真实进程；默认只跑 concurrency-model / structural-conflict / iterator-concurrent 三个测试二进制，不含 tombstone 并发、soak、事务索引适配层与 sanitizer。基准 1 轮、固定 seed、未 pin CPU，不能外推为生产级结论。
- `showcase_crash.sh` 会把本次实际执行的 28 个点与源码登记口径分开报告（`points_28.executed/passed` vs `source_coverage`）；child-only 用例按设计 `SKIP`，不计断言、不计失败。`--with-membership` 额外跑 M-1…M-6 成员真崩（总计 51 断言），默认不计入 44。测试是 POSIX-only，需 WSL/Linux。
- `showcase_chaos.sh` 是**非 root 的 proxy 级**三场景，不是 netns/tc netem 全矩阵；未覆盖 loss/reorder/duplicate、SQL 后端、成员变更混沌与 7 场景×多 seed。完整矩阵仍用 `scripts/linux/verify_chaos.sh`，成员混沌用 `scripts/chaos/verify_membership_reconfig.sh`。
- `showcase_membership_boundaries.sh` 只有第 4 项是真实独立进程负例；前 3 项是 gtest 自动测试（进程内 RaftNode/SnapshotStore/FakeRaftNode），不是独立 `bustub-replica` 进程。它证明的是边界/拒绝语义，不表示支持 ID 重用、原地改 endpoint、leader transfer、多 Raft 组或真实 S3。
- 扩展产物：`btree.json / crash.json / chaos.json / membership_boundaries.json` 及各自 `.log`、子目录；`summary.json` 增加 `btree`、`crash`、`chaos`、`membership_boundaries` 四个键，`totals` 为 7 套合计。`--extended --no-membership` 仍会跑四套扩展，但跳过第三套 membership 并在 totals 中标记 skipped。
- 2026-12-19 的 `showcase_full.sh --extended --ci --deadline 300 --timeout 15 --pace 0` 实测：base 84/84（16.23 s）+ sql 27/27（6.83 s）+ membership 141/141（21.25 s）+ btree 40/40（20.69 s）+ crash 44/44（2.83 s）+ chaos 32/32（14.64 s）+ boundaries 49/49（0.55 s）= **417/417 PASS，85.70 s**。

## 3. 产物

`showcase_full.sh --out <out>` 目录：

```text
<out>/base.json                 # 静态 SQL 基线 JSON（schema bustub-demo/1）
<out>/base.log                  # 基线人类可读日志（stderr）
<out>/base/{demo.json,summary.md}
<out>/sql.json                  # SQL/Raft 专项 JSON（schema bustub-demo/1）
<out>/sql.log
<out>/sql/{demo.json,summary.md}
<out>/membership.json           # 动态成员 JSON（schema bustub-demo/membership/1；仅第三套运行时）
<out>/membership.log
<out>/membership/{demo.json,summary.md}
<out>/summary.json              # 汇总（schema bustub-demo/full/2）
<out>/SUMMARY.md                # 汇总（人类可读，列出三套/跳过状态与合计）
```

单独运行 `showcase_membership.sh --out <dir>` 产出 `<dir>/demo.json` 与 `<dir>/summary.md`；不传 `--out` 时这两个文件只写进现场目录（成功且未 `--keep` 时现场目录会被清理）。
`sql_raft_checks.sh --out <dir>` / `showcase_system.sh --out <dir>` 产出 `<dir>/demo.json`、`<dir>/summary.md`。

## 4. JSON schema

### 4.1 静态基线 / SQL 专项：`bustub-demo/1`

```json
{
  "schema": "bustub-demo/1",
  "scenario": "all",
  "result": "PASS",
  "exit_code": 0,
  "duration_ms": 12560,
  "assertions_total": 84,
  "assertions_passed": 84,
  "steps": [{"id": 1, "name": "start_cluster", "ok": true, "assertions": []}],
  "failures": []
}
```

### 4.2 动态成员演示：`bustub-demo/membership/1`

`--ci` 的 stdout 就是这一行 JSON（同时写入 `--out/demo.json` 与 `--out/summary.md`）。真实运行示例（字段已节选，取自 run10：旧 leader=2 被 replace，故最终 voters `[0,1,5]`；其它运行里旧 leader 也可能是 0/1，对应最终 voters `[1,2,5]`/`[0,2,5]`）：

```json
{
  "schema": "bustub-demo/membership/1",
  "scenario": "membership",
  "result": "PASS",
  "exit_code": 0,
  "duration_ms": 26041,
  "assertions_total": 141,
  "assertions_passed": 141,
  "final_voters": [0, 1, 5],
  "final_learners": [],
  "final_revision": 10,
  "revisions": [1, 2, 3, 5, 7, 8, 10],
  "revision_milestones": {
    "initial": 1, "learner3_join": 2, "learner4_join": 3,
    "promote": 5, "remove": 7, "learner5_join": 8, "replace": 10
  },
  "phases_observed": ["simple", "joint_committed"],
  "snapshot_index": 7,
  "old_leader_id": 2,
  "replaced_by": 5,
  "steps": [{"id": 1, "name": "start_cluster", "ok": true, "duration_ms": 876, "observations": {}, "assertions": []}],
  "artifacts": {"dir": "/var/tmp/bustub_demo_membership.xxxxxx", "keep": false, "scene_kept": false, "json": "demo.json"},
  "failures": []
}
```

- `final_voters` / `final_learners` / `final_revision` / `revisions` / `revision_milestones` 来自实际 `--membership --json` 的 committed 配置；`revisions` 是依次观察到的里程碑（初始 → learner3 → learner4 → promote → remove → learner5 → replace）。
- `phases_observed` 是 promote 前后台轮询去重后的 phase 列表（不是硬断言项；实测见过 `simple`、`simple,pending`、`simple,joint_committed`，也可能只有 `simple`——不代表 joint 没发生；命令输出里的 `promote ok ... revision=<joint_rev>` 与 `change committed revision=<C_new_rev>` 以及最终 simple 状态才是判据）。
- `old_leader_id` / `replaced_by` 记录被 replace 的当前 leader；`snapshot_index` 是幕 2 的 leader 快照 index。
- `steps[].assertions` 列出每条断言名与 `ok`，失败时 `failures[]` 给出 `step` / `assertion` / `expected` / `actual`；每一步的 `observations` 保留关键证据（`readyz`、`snapshot`、`snapshot_catchup`、`phases_observed`、`pre_failover_snapshot`、`promote_command`、`remove_command`、`replace_command`、`retired_sql_*`、`residual` 等）。

### 4.3 汇总：`bustub-demo/full/2`

`showcase_full.sh --ci` 的 stdout 是下面这一行 JSON（同时写 `<out>/summary.json`）；`--legacy` 时 `membership` 为 skipped。

```json
{
  "schema": "bustub-demo/full/2",
  "result": "PASS",
  "base": {"skipped": false, "ok": true, "rc": 0, "result": "PASS", "assertions": "84/84",
           "assertions_passed": 84, "assertions_total": 84, "schema": "bustub-demo/1",
           "duration_ms": 14590, "json": "/var/tmp/demo_full_check2/base.json", "log": "/var/tmp/demo_full_check2/base.log"},
  "sql": {"skipped": false, "ok": true, "rc": 0, "result": "PASS", "assertions": "27/27",
          "assertions_passed": 27, "assertions_total": 27, "schema": "bustub-demo/1",
          "duration_ms": 4332, "json": "/var/tmp/demo_full_check2/sql.json", "log": "/var/tmp/demo_full_check2/sql.log"},
  "membership": {"skipped": false, "ok": true, "rc": 0, "result": "PASS", "assertions": "141/141",
                 "assertions_passed": 141, "assertions_total": 141, "schema": "bustub-demo/membership/1",
                 "duration_ms": 22878, "json": "/var/tmp/demo_full_check2/membership.json", "log": "/var/tmp/demo_full_check2/membership.log"},
  "totals": {"suites": 3, "suites_skipped": 0, "suites_passed": 3,
             "assertions": "252/252", "assertions_passed": 252, "assertions_total": 252},
  "duration_ms": 43730,
  "out_dir": "/var/tmp/demo_full_check2"
}
```

## 5. 覆盖矩阵

| 能力 | 静态 SQL 基线（5 幕/84） | SQL/Raft 专项（3 幕/27） | 动态成员 SQL（6 幕/141） |
|---|---|---|---|
| 3 节点启动 / 选主 | ✅ | ✅ | ✅（`--membership --peers`） |
| SQL DDL/DML + COUNT/SUM | ✅ | ✅ | ✅（含 promote/remove/replace 后） |
| 事务 BEGIN/COMMIT/ABORT | — | ✅ | — |
| follower read | — | ✅ | —（retired 节点负例用 `--read-follower`） |
| `commit==applied` / `apply_lag` / metrics | ✅ | ✅ | —（只轮询 `/readyz` 与 `--membership --json`） |
| 快照 + `file://` 归档 + PITR | ✅ | — | —（只取 leader 快照做 learner 追平） |
| FENCE 负例 | ✅ | — | — |
| `--membership` / learner `--join` 入群 | — | — | ✅（空盘 3、4、5；不带 `--peers`） |
| CONFIG 快照 + 日志尾追平证据 | — | — | ✅（learner `snapshot_index`/`log_last_index`） |
| promote：joint → 自动 C_new（3→5 voters） | — | — | ✅（轮询记录 phase，不硬断言采到 joint） |
| kill -9 leader → 新 leader → 重启追平 | ✅ | ✅ | ✅（任意当前 leader，含 3/4 新 voter） |
| remove voter：5→3（含 leader 自移除） | — | — | ✅ |
| replace 当前 leader=5 → 旧 leader retired | — | — | ✅（`retired=true`、非 leader） |
| retired 节点拒绝 SQL / 从盘重启仍 retired | — | — | ✅（写探测 rc!=0 + follower-read ERROR + 行数未变） |
| 无残留进程 / 端口 | ✅（进程+端口） | ✅（进程） | ✅（进程+端口） |

> 上表只列三套主演示。B+ 树并发、崩溃矩阵、代理级网络混沌与动态成员边界的扩展专项覆盖见 §2.5（`showcase_full.sh --extended`）。

## 6. 覆盖边界（不覆盖 / legacy）

- **旧网页控制台是 legacy**：`tools/showcase/` 的网页 UI 与 `scripts/linux/showcase.sh` 仍是 **旧 KV 静态实时控制台**（固定 3 节点 `replicationd`），**没有**接入动态成员，也没有被本演示重写；`docs/展示载体-实时控制台.md` 仍描述旧控制台。动态成员演示目前是终端/CI 脚本（`showcase_membership.sh`），不提供网页界面。
- **成员混沌与完整网络混沌是另一条入口**：`scripts/chaos/verify_membership_reconfig.sh`（场景 `membership-reconfig`）是 M5 的真进程 KV/proxy 成员变更混沌（多 seed、随机故障注入，默认 3 seeds 或按 `--seeds`）；完整 7 场景×多 seed / netns 矩阵仍用 `scripts/linux/verify_chaos.sh`。它们不在三套主演示内；`--extended` 追加的 `showcase_chaos.sh` 只跑非 root 用户态代理的 healthy / kill-leader / partition-follower 三场景（见 §2.5）。
- `showcase_membership.sh` 是**定向单场景**演示：不注入网络分区/netns、随机延迟、崩溃点矩阵，不验证 capability gate / 滚动升级混合版本、不验证稀疏 ID、`--add-learner` 命令、多 Raft 组、leader transfer、真实 S3；这些边界见 `docs/动态成员变更.md` §9。它也不做 SQL 成员混沌（M5 的 `membership-reconfig` 只覆盖 KV/proxy）。扩展套件 `showcase_membership_boundaries.sh` 已单独展示 capability gate、缺 CONFIG 快照 FENCE/bootstrap 冲突、pending 串行与同 ID endpoint 负例等边界（前 3 项为 gtest，最后 1 项为真实进程负例；见 §2.5）；稀疏 ID、滚动升级混合版本等仍未做成真实进程演示。
- **joint 阶段不是硬断言**：promote 的 joint→C_new 窗口很短，后台轮询可能只看到 `simple` 或 `simple,pending`；脚本只硬断言最终 stable simple 的 5-voter 配置、命令输出的 joint/committed revision、revision 至少 +2、数据一致。joint 语义 / 选举 / 读拒绝由 `membership_joint_test` / `membership_sql_e2e_test` 等单测与 e2e 覆盖（§10 `docs/动态成员变更.md`）。
- **retired 节点 SQL 的证据边界**：服务端 `HandleSql` 对 retired 返回 `not_leader=true, error=not_member`；`bustub-sql-client` 对 `not_leader` 回复会继续轮询其它端口（约 15 s 才打印 `ERROR: no leader / timeout`），并且用单端口访问时不会显示 `not_member`。因此脚本对写探测使用 `timeout 2` 截断并断言 `rc!=0`，再结合 `retired=true`、非 leader、`--read-follower` 的显式 `ERROR: cannot obtain read_index`（rc=1）以及新集群 COUNT/SUM 未变（`(99,990)` 未落盘）作为“未服务”的证据；这不是 mock，也没有把客户端超时伪装成服务端错误文本。
- 旧两套的进程/快照/PITR 断言与 84/27 数量**保持不变**；动态成员是独立第六幕脚本，不改静态默认路径（默认构建/运行仍是静态模式，只有显式 `--membership`/`--join` 才启用）。
- `--legacy`/`--no-membership` 只跑原两套，用于兼容旧流程；新流程请用三套（schema `bustub-demo/full/2`）。旧文档里的“合计 111/111”现在只对应 legacy 模式，三套合计是 **252/252**。

## 7. 失败排查

```bash
# 看哪条断言失败（demo.json 的 failures[] 有 step/assertion/expected/actual）
python3 - <<'PY'
import json
p = "/var/tmp/demo_membership/demo.json"      # 或 <full-out>/membership.json
d = json.load(open(p, encoding="utf-8"))
print(p, d["result"], d["assertions_passed"], d["assertions_total"])
for s in d["steps"]:
    if not s["ok"]:
        print("FAILED STEP", s["id"], s["name"], s["observations"])
for f in d["failures"]:
    print("  ", f)
PY

# 现场目录（失败/超时/--keep 保留；成功默认清理）
ls /var/tmp/bustub_demo_membership.*
tail -50 /var/tmp/bustub_demo_membership.*/node3/node.log
cat /var/tmp/bustub_demo_membership.*/assertions.tsv
```

- 失败/超时/`--keep` 都保留现场目录并打印路径；旧两套默认现场目录在 `/tmp/bustub-demo-*`（库实现），成员演示在 `/var/tmp/bustub_demo_membership.*`（回退 `/tmp`）。
- `showcase_membership.sh` 每个节点的启动参数、stdout/stderr、重启标记都追加在 `node<id>/node.log`（`===== launch id=.. mode=.. =====`）；相位轮询在 `phases.txt`，`--membership --json` 快照在 `status/`。
- 失败时先看断言与 `node*.log`，不要先改代码；`--inject-fail` 只存在于 `showcase_system.sh`。

## 8. 实测记录（2026-12-18，WSL2，最终 141 断言版本）

| 命令 | 结果 | 断言 | 耗时 |
|---|---|---|---|
| `bash scripts/demo/showcase_membership.sh --ci --out /var/tmp/demo_membership_run10` | PASS | 141/141 | 26.04 s |
| `bash scripts/demo/showcase_membership.sh --ci --out /var/tmp/demo_membership_run11` | PASS | 141/141 | 23.90 s |
| `bash scripts/demo/showcase_membership.sh --ci --out /var/tmp/demo_membership_run12` | PASS | 141/141 | 23.82 s |
| `bash scripts/demo/showcase_full.sh --ci --out /var/tmp/demo_full_check2` | PASS | 252/252（84+27+141） | 43.73 s（base 14.59 + sql 4.33 + membership 22.88 + 汇总） |
| `bash scripts/demo/showcase_full.sh --ci --base-port 27600 --out /var/tmp/demo_full_fixed2` | PASS（三套复用固定端口） | 252/252（84+27+141） | 49.03 s（base 13.49 + sql 4.75 + membership 29.21 + 汇总） |
| `bash scripts/demo/showcase_system.sh --ci --out /var/tmp/demo_base_check` | PASS | 84/84 | 12.56 s |
| `bash scripts/demo/sql_raft_checks.sh --ci --out /var/tmp/demo_sql_check` | PASS | 27/27 | 4.20 s |
| `bash scripts/demo/showcase_full.sh --ci --legacy --out /var/tmp/demo_full_legacy` | PASS（legacy，跳过成员） | 111/111（84+27） | 19.95 s |

补充验证（`--keep` / 无 `--out` / deadline / 参数与预检错误矩阵在 139 断言迭代上执行；随后 3 次 CI 重复 + 2 次 full（随机端口/固定端口）复验了最终 141 断言版本，`--keep`、`--deadline`、参数解析与清理逻辑此后未改动）：

- 默认不传 `--out`：stdout 一行 JSON，现场目录 `/var/tmp/bustub_demo_membership.OXQu8i` 成功后被清理（`scene_kept=false`）；`--keep` 非 CI：保留 `/var/tmp/bustub_demo_membership.P0YyAl` 并打印路径。
- `--deadline 1`：退出码 3，`result=TIMEOUT`、`exit_code=3`，现场保留（`/var/tmp/bustub_demo_membership.kr9vrd`）、无残留进程。
- 参数错误（`--base-port abc`、未知参数、缺参数）与 `BUILD_DIR` 缺二进制：退出码 2，stdout 0 字节，stderr 给出明确提示；`--help` 退出码 0。
- `showcase_full.sh --ci --no-membership`：退出码 0，stdout 一行 JSON，`schema=bustub-demo/full/2`、`membership.skipped=true`/`result=SKIPPED`、`totals={suites:2, suites_skipped:1, assertions:"111/111"}`，输出目录不生成 `membership.json`/`membership.log`（`--legacy` 同）。
- 成员套失败传播：预先占用成员脚本独用的端口 `28605`（`--base-port 28600`），base 84/84 PASS、sql 27/27 PASS、membership 预检失败 `rc=2` → full 退出码 1、`result=FAIL`、`membership.ok=false`、`totals={suites:3, suites_passed:2, assertions:"111/111"}`（日志明确提示端口 28605 被占用，未启动任何成员节点）。
- 每次 CI 运行 stdout 均只有 1 行 JSON；`demo.json`/`summary.md` 与 stdout 一致；结束后 `pgrep -af` 无 `bustub-replica`/`bustub-sql-client` 残留。

> 时间随机器负载与选举抖动略有波动（成员演示的 SQL 客户端在 leader 切换时会内部重试；`--timeout` 默认 25 对成功路径余量充足）。调试期在 139 断言迭代上遇到过一次 leader 在 step 2 之后切换导致的 flake（约 1/10）：当时“每个 learner 都必须安装旧快照”和“被 kill 的旧 leader 仅靠空快照目录的纯 WAL 恢复也能追平”并非总是成立。最终版把快照证据改为“至少一个 learner 安装快照 + 两个 learner 的日志都覆盖快照尾部（记录各自 snapshot_index/log_last_index）”，并在 kill 前对当前 leader 再打一份带最新 CONFIG 的快照（`pre_failover_snapshot_*`）；之后连续 3 次 CI + 2 次 full 均 PASS（141/141、252/252）。
>
> 另外，`showcase_full.sh --ci --base-port <P>` 原先会在第一套结束、第二套立刻启动时偶发 `preflight: --base-port ... 的端口 ... 已被占用`（上一套连接处于 `TIME_WAIT`，原 `port_free` 的 `bind()` 未设 `SO_REUSEADDR`）。已给 `lib_demo.sh` 与 `showcase_membership.sh` 的 `port_free` 预检加 `SO_REUSEADDR`；活跃 LISTEN 仍会被判占用（失败传播测试即用活跃监听端口 28605 验证）。修复后固定端口三套（`demo_full_fixed2`）PASS。

## 9. 注意

- 不要同时跑两个 demo（尤其固定 `--base-port` 或同一时间）：端口/进程会冲突；成员演示启动前会检查 12 个端口空闲。
- `--ci` 只把 JSON 放 stdout；人类日志在 stderr / `.log`；无 ANSI 颜色。
- 旧两套的 `--deadline` 默认分别是 270 s（system）/120 s（sql）；`showcase_full.sh` 给每套传自己的 `--deadline`（默认 300 s）；成员演示单独默认 90 s。`showcase_full.sh --ci --deadline 300` 会把 300 传给成员演示（宽松上限），不是失败条件。
- 固定端口范围：成员演示 `--base-port P` 需要 `P..P+5` 与 `P+100..P+105` 空闲；旧两套需要 `P..P+2` 与 `P+100..P+102`（system 还需要 `P+200/P+201`）。三套在 full 中串行复用同一 base。
- 成员演示每次运行会真实创建/清理 `/var/tmp/bustub_demo_membership.*` 现场目录；如需留存日志加 `--keep` 或 `--out`。
- 旧的 `showcase_system.sh` 5 幕/84 断言与 `sql_raft_checks.sh` 3 幕/27 断言是回归基线；`lib_demo.sh` 只改了 `port_free` 预检（加 `SO_REUSEADDR`，避免 `showcase_full.sh --base-port` 连续跑套件时上一套的 `TIME_WAIT` 连接让下一套误判端口被占用；活跃 LISTEN 仍会失败），旧两套的场景/断言/计数不变。动态成员演示自带小型断言/报告/进程管理实现（避免改动旧演示的 3 节点固定逻辑）。
