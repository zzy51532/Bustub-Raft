# P5-S5 验收证据：`main.cpp` 430 → 76 行 + `options.{h,cpp}` + owned runtime

> 依据：`docs/整合/22_Phase5实施计划.md` §7（main 收缩）/ §9 S5 / §8.4 验收命令。
> 时点：2026-11-28 00:13–00:41（Asia/Shanghai）。环境：WSL2 Ubuntu + `build-linux`（Ninja, RelWithDebInfo）。
> 回滚点：`artifacts/ci/p5_s5_before/`；原始备份：`%TEMP%\p5_s5_backup\`（用户指定）。

---

## 1. 结论

| S5 验收项 | 结果 | 证据 |
|---|---|---|
| main.cpp ≤ 120 行 | **PASS：430 → 76 行** | `line_counts.txt` |
| 15 个既有 CLI flag 全保留 | **PASS：15/15**（新增 `--check-config/--help/--version`） | `cli_flags.txt` |
| main 只做 parse→Builder→App::Run→返回码 | **PASS**：76 行，无组件 `new`、无 setter、无 `shutdown_and_fail` | `tools/bustub-replica/main.cpp` |
| 参数解析/默认路径下沉 options.{h,cpp} | **PASS**：options.h 83 行 / options.cpp 245 行 | `line_counts.txt` |
| one-shot/interactive/serve 输出与退出码逐字一致 | **PASS：golden 7/7**（归一化时间戳/elapsed_ms 后逐字 diff） | `smoke_run.log`、`smoke_summary.txt` |
| 启动失败 RAII（不再手写 shutdown_and_fail） | **PASS**：Build 局部 unique_ptr + `~ReplicaApp`→Stop/Shutdown；`shutdown_and_fail` 已删除 | `main.cpp`、`replica_app.cpp` |
| `--check-config` | **PASS**：合法 0；`--port 0` 2；`metrics_port==port` 2 | `smoke_run.log` |
| `rebuild_sql_replica.sh` flag 组合 | **PASS**：`--serve` + `/readyz` 轮询 `[rebuild] ready` | `rebuild_sql_replica_dryrun.log` |
| 构建 `bustub-replica` + `replicationd` | **PASS**：0 error；`replicationd` 重链接（src 未改） | `build.log` |
| 关键测试 | **PASS：67/67**（config 18 / builder 17 / app 10 / startup 11 / s4_lifecycle 7 / auth 1 / metrics 3） | `tests.log` |
| `verify_p4.sh`（replicationd 部署语义不回退） | **PASS 6/6** | `verify_p4.log` |
| `verify_p5.sh`（故障注入 + crash matrix + 20s soak） | **PASS 3/3**（220 ACKed / 3 副本追平 / max RSS 5.4MB / threads 8） | `verify_p5.log` |
| 不改 wire/disk/61 API/config 语义/ci.sh | **PASS**：仅 8 个文件变更（见 §3）；受保护文件哈希不变 | `protected_files.sha256`、`changed_files.sha256` |
| 不触碰 `build/` | **PASS**：`find build -newermt "2026-11-28 00:13"` 为空 | 见 §4 |

## 2. 主要改动（8 文件）

| 文件 | 改动 | 行数 |
|---|---|---|
| `tools/bustub-replica/main.cpp` | 430→76：只做 parse → Builder(WithOwnedRuntime) → Start → Run → 返回码 | 76 |
| `tools/bustub-replica/options.h` | 新增：`Options` / `ParseOptions` / `MakeReplicaConfig` / `CheckConfig` / `WritePidFile` / usage/version | 83 |
| `tools/bustub-replica/options.cpp` | 新增：15 flag 逐字语义 + 默认路径 + `--check-config` + `--help/--version` | 245 |
| `tools/bustub-replica/CMakeLists.txt` | `SQL_REPLICA_SOURCES` 加 `options.cpp`（+1 行） | 3 |
| `src/include/bustub_replica/replica_builder.h` | 新增 `WithOwnedRuntime()`（生产/工具路径：Build 创建并移交全部组件）+ 失败分类 | 158 |
| `src/bustub_replica/replica_builder.cpp` | 新增 `BuildOwnedRuntime()`：B2–B10 按旧 main 次序装配 WAL/快照/硬状态/transport/HTTP/SQL 服务并做 WAL 恢复（S5 接入点） | 468 |
| `src/include/bustub_replica/replica_app.h` | 新增 `ServerSqlConsensus`（从 main.cpp 迁入）、`ReplicaOwnedRuntime`（App 拥有的运行时组件） | 327 |
| `src/bustub_replica/replica_app.cpp` | 构造签名 + owned runtime 析构/移动 + `ServerSqlConsensus` 实现（语义逐字迁移） | 423 |

**语义保持**：`ReplicaApp::Run` 的 one-shot/interactive/serve 逻辑未改动（S4 已完成），本步只把组件所有权从 main 局部变量搬到 App；启动顺序、SQL 服务/指标注册、txn monitor、HTTP 路由全部沿用旧 main 次序。

## 3. 行为差异（显式登记，均为新增/分档，不是回归）

1. **新增 flag**：`--check-config`、`--version`、`--help/-h`（计划 §7.5 允许的新增项；旧脚本不受影响）。
2. **Build 阶段失败退出码 = 2**（旧 main 的 WAL 打开/恢复/硬状态失败为 1）：按计划 §7.3 的 Build/Start 分档；文案保留原文（`open raft wal: …` / `recover: …` / `hard state: …`）。Start 阶段失败仍为 1。
3. **配置非法组合改为 Build 前 fail-fast**（计划 §3.4 规则）：如 `metrics_port == port`，旧 main 在 HTTP Start 时失败（exit 1，`metrics: cannot bind metrics port …`），新路径由 `ValidateConfig` 在 Build 前拒绝（exit 2，`config invalid: metrics_port must differ from the raft port …`）。证据：`behavior_metrics_port_conflict.txt`。
4. **Start 失败文案加阶段前缀**：`replica app: cannot bind port <p>`（旧 `cannot bind port <p>`；计划 §7.6 允许"可加阶段前缀，保留原文"）。
5. `--check-config` 会按 `ValidateConfig` 语义探测/创建默认目录（与 `replicationd --check-config` 一致）。

## 4. 未改变项证据

- `scripts/linux/ci.sh` = `0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051`（= S1 基线，未改）。
- 根 `CMakeLists.txt` = `1e2e98878909077b08657945cac89c29b3e76ac64de8a662a1038fce923f3b99`（= S1 基线，未改）。
- `src/include/replication/tcp_transport.h` = `51523a2f…`、`src/replication/tcp_transport.cpp` = `90ac8082…`（= P0 after / S1 基线，61 API 与 wire/disk 未动）。
- 变更文件集合（`find -newermt` 排除 build*/artifacts）：仅上表 8 个文件；`build/` 0 文件变更。
- `replicationd` 行为：`verify_p4.sh` 6/6 PASS（`--check-config`、3 节点提交/追平、SIGTERM 优雅退出、leader 重选、滚动重启、备份恢复）。

## 5. 残余风险 / 不声称项

| 项 | 说明 |
|---|---|
| 预算 | `replica_app.cpp` 423 行（计划 ≤400）、`replica_builder.cpp` 468 行（计划 ≤450）：S5 接入 owned runtime 超出软预算；main/options 全部在预算内。 |
| 未做 | 3 节点 SQL e2e（S6 `verify_phase5.sh`）、嵌入式测试（S6）、全量 CI/sanitizer/覆盖率（S7）。本步未跑 `ci.sh --quick`（S7 门禁；本步已跑其组成部分 `check_layers`/`lint_docs`/`verify_p4`/`verify_p5` 与关键新测试）。 |
| `--check-config` 输出格式 | 新增模式，无旧 golden；格式为 `bustub-replica: config ok (...)` / `config invalid` + `error:` 行。 |
| 并发 | 未新增进程级信号处理（与旧 main 一致，`--serve` 仍靠 SIGTERM/SIGKILL 结束）。 |
| 备份位置 | 用户指定的 pre-S5 原始备份 + smoke 全量输出在 `%TEMP%\p5_s5_backup\`（含 `pkg/p5_pre_s5_bin` golden 二进制与 `evidence/`）。 |

## 6. 复现命令

```bash
# 构建（增量）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
ninja -C build-linux -j"$(nproc)" bustub-replica replicationd \
  replica_config_test replica_builder_test replica_app_test startup_test

# 关键测试
for t in replica_config_test replica_builder_test replica_app_test startup_test \
         s4_lifecycle_regression_test auth_test metrics_test; do
  ./build-linux/test/$t --gtest_brief=1 || exit 1
done

# CLI / 单节点 smoke（golden 对比见 %TEMP%\p5_s5_backup\evidence\run_s5_smoke.sh）
./build-linux/bin/bustub-replica --check-config --id 0 --port 28100 --peers 28100; echo $?   # 0
./build-linux/bin/bustub-replica --check-config --port 0; echo $?                           # 2
./build-linux/bin/bustub-replica --version; echo $?                                         # 0
rm -rf /tmp/p5 && mkdir -p /tmp/p5
./build-linux/bin/bustub-replica --id 0 --port 28100 \
  --db /tmp/p5/bustub.db --raft-data /tmp/p5/raft --snapshot-dir /tmp/p5/snap \
  --hard-state /tmp/p5/hs.bin --sql "CREATE TABLE t(v int);"; echo $?                       # 0

# 运维脚本 dry-run
BUILD_DIR=build-linux bash scripts/linux/rebuild_sql_replica.sh \
  --node 1 --port 28191 --peers 28190,28191,28192 --metrics-port 28196 \
  --data-root /tmp/p5_rebuild/node1 --force
```
