# 方向一 C6：SQL RPC 协议版本协商（执行证据）

> 任务：按 `docs/整合/33_方向一正确性硬化方案.md` C6 的 SQL RPC 版本协商要求执行：
> 新增 `MsgType::kProtocolHello/kProtocolReply`；`SqlRequest/SqlReply` 尾部追加
> `protocol_version`；版本不匹配明确报错不静默错位；新增 `sql_rpc_version_test`；
> 保持现有 SQL e2e 兼容。**不改 wire 现有字段顺序 / disk 25 / 61 API / CMake 核心。**
>
> 执行时间（UTC）：2026-11-28 19:xx（本机时区 2026-11-29 03:xx，见 `logs/` 文件 mtime）。
> 构建目录：`build-linux`（WSL2 Ubuntu，RelWithDebInfo/Ninja，重新 configure 以发现新测试文件）。
> 改动前备份：`%TEMP%\dir1_c6_backup`（= WSL `/tmp/dir1_c6_backup`，
> `C:\Users\Administrator\AppData\Local\Temp\dir1_c6_backup`），含 15 个文件 + `SHA256SUMS`
> + `backup_*.tar.gz` + `frozen_surface_before.txt`。

## 1. 结论

| 验收项 | 结果 | 证据 |
|---|---|---|
| 新增测试 `sql_rpc_version_test` | **10/10 PASS**；`--gtest_repeat=3` → **30/30 PASS** | `logs/sql_rpc_version_test.log` |
| 必跑目标 `sql_replica_service_test` | **PASS**（2 tests） | `logs/sql_replica_service_test.log` |
| 必跑目标 `replica_sql_e2e_test` | **PASS**（1 test）；`--gtest_repeat=3` → **3/3 PASS** | `logs/replica_sql_e2e_test.log`、`logs/replica_sql_e2e_test_x3.log` |
| 必跑目标 `cluster_faults_test` | **PASS**（1 test） | `logs/cluster_faults_test.log` |
| 既有 SQL e2e（真实 3 进程 + CLI） | **PASS**：`verify_phase5.sh --no-static` 全 PASS（3 节点 readyz、CREATE/INSERT/SELECT、kill follower 继续写、重启追平、post-restart SQL、SIGTERM 优雅退出） | `logs/verify_phase5_sql_cli_e2e.log` |
| 回归（受 wire/SQL/生命周期影响的 17 个既有目标） | **17/17 PASS（124 tests）** | `logs/regression_summary.txt` + 逐目标日志 |
| `verify_phase6.sh --static-only`（disk 25 / 61 API / S3 契约 / CI 接线） | **PASS**（C1 disk 25 sha256 不变、A2 65/61、A3 逐字等于基线） | `logs/verify_phase6_static.log` |
| `check_layers.sh` | **ok** | `logs/check_layers.log` |
| 冻结面（CMake 核心 / 61 API 基线 / disk 25 manifest） | **逐字未变** | `frozen_surface_compare.txt`（RESULT: PASS） |
| `-Wall -Wextra -Werror` 语法检查（改动编译单元） | **PASS**（已屏蔽仓库既有头文件的 comment/unused-parameter 噪声） | `logs/werror_check.log` |
| clang-format | skipped（环境无 clang-format，脚本按既有约定跳过） | 同 CI 行为 |
| 备份可还原性 | `sha256sum -c SHA256SUMS` **15/15 OK** | `backup_verify.log` |

**失败回退**：本次构建与测试全部通过，**未触发回退**。回退方式见 §7。

## 2. 设计（wire 兼容策略）

### 2.1 新增消息 / 字段（只追加，不改旧布局）

- `MsgType`：**只在枚举尾部追加** `kProtocolHello = 23`、`kProtocolReply = 24`
  （既有 1..22 与帧头 `kProtocolVersion = 3`、magic、12 字节帧头逐字不动）。
- `client_messages.h`：新增
  `ProtocolHelloRequest{min_version,max_version}`、
  `ProtocolHelloReply{ok,agreed_version,server_min_version,server_max_version,error}`
  与常量 `kSqlRpcProtocolVersionV1/V2/Min/Max`；
  `SqlRequest`/`SqlReply` 在结构体**尾部**新增 `protocol_version`（默认 1）。
- 编码：
  - hello body := `min_version(u32) | max_version(u32)`；
  - reply body := `ok(u8) | agreed_version(u32) | server_min(u32) | server_max(u32) | error_len(u32) | error`；
  - `SqlRequest/SqlReply` 的 `protocol_version` **只在 `>=2` 时追加到 body 尾**（u32）。
    v1 编码与 C6 之前逐字节一致 → 旧 server / 旧 client 的严格解码（`reader.AtEnd()`）继续通过。
  - 解码：body 尾没有版本字段 → 按 1（"新 server 接受缺失=1"）；尾部残缺（1~3 字节）→ 畸形帧失败。
- 版本语义：
  - **v1 = legacy**：无 hello；请求/应答体尾无版本字段（与旧代码逐字节兼容）。
  - **v2 = negotiated**：连接上先 hello；协商成功后请求/应答体尾带 u32 版本。
  - `agreed_version = min(client.max_version, server.max_version)`（**"server 返回 min"**），
    且必须落在 client 声明区间内；无交集 → `ok=false` + 明确 `error`。

### 2.2 协商流程（连接级，每连接一次）

- client（`TcpTransport::SqlQuery` 首次使用某条连接时）→ 发 `kProtocolHello [1,2]`。
  - 新 server：回 `kProtocolReply{ok=true, agreed=2}` → 后续 SQL 走 v2。
  - **老 server**：不认识 type 23 → 按旧行为关连接；client 检测到 hello 失败 →
    **重建连接并回退 v1**（legacy 编码），SQL 继续可用。
  - **只支持 v1 的新 server**：回 `agreed=1` → client 降级 v1（服从 server 返回的 min）。
  - 新 server 明确拒绝（无交集/重复协商）→ client **返回 false 且 `reply->error` 写明原因**，绝不静默降级。
- server（`ReplicaServer::ServeConnection`，每连接本地会话状态，不新增 ReplicaServer 公有 API）：
  - 没收到 hello 的连接按 legacy v1 处理（老 client 路径）；`kSqlQuery` 缺失版本字段=1。
  - 收到 hello：解析/区间校验/重复协商校验；失败回明确错误并关连接。
  - `kSqlQuery` 版本判定（严格）：
    1. 未协商连接只接受 legacy v1；
    2. 已协商 vN 的请求必须声明恰好 vN（否则明确 mismatch 错误并关连接）；
    3. 畸形 body → 回 `malformed sql request frame` 明确错误（旧 client 也能解 legacy 错误应答）；
    4. 错误应答按"本连接协商版本"编码，保证对方可解码、帧边界不错位。
- client 解码后反向校验：应答 `protocol_version` 必须等于本连接协商版本，否则返回 false +
  明确 `reply->error`（丢弃连接，下次重连重谈）。

### 2.3 为什么这样能兼容两个方向

| 组合 | 行为 |
|---|---|
| 新 client ↔ 新 server | hello 协商 v2；v2 编码 + 双端版本校验 |
| 新 client ↔ 老 server | hello 被老 server 当未知类型关连接 → 重建 + v1 回退；legacy 字节完全兼容 |
| 老 client ↔ 新 server | 无 hello → legacy 会话；缺失版本=1；回 legacy 应答（不带尾字段，旧 `AtEnd` 解码通过） |
| 未知版本 | hello 无交集 / 请求声明未知版本 / 未协商声明 v2 → 明确错误，关连接，不执行 SQL |

Raft 复制面（AppendEntries/Vote/Snapshot）**完全不走**协商：hello 只在 SQL 客户端首次 SQL
调用时发，既有 Raft 客户端连接行为不变（这也是不为所有连接加 hello 的原因：避免干扰
raw fake peer 既有测试）。

## 3. 改动文件（3 改 + 1 增，源码级）

| 文件 | 改动 |
|---|---|
| `src/include/replication/client_messages.h` | +70/−1：版本常量、Hello 两个结构、`SqlRequest/SqlReply.protocol_version`（尾部追加） |
| `src/include/replication/tcp_transport.h` | +28/−2：`TcpTransport` 私有 `sql_protocol_versions_` + `EnsureSqlProtocolVersion()` 私有声明（**ReplicaServer 公有区 0 改动**） |
| `src/replication/tcp_transport.cpp` | +283/−5：MsgType 追加 23/24、hello 编解码、SQL 编解码尾字段、server 协商/显式错误、client 协商/回退/校验 |
| `test/replica/sql_rpc_version_test.cpp` | **新增**（1106 行，10 例，POSIX-only raw socket，与 `prevote_test.cpp` 同约定） |

`test/CMakeLists.txt` **未改**：测试目标由既有 `GLOB_RECURSE` 自动发现，仅执行了一次
`cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo` 重新 configure。
`tools/bustub-sql-client/main.cpp`、`client_transport.h`、`tcp_client_transport.h`、
`in_memory_raft_transport.h` **无需改动**（协商在 `TcpTransport` 内自动完成，备份已做）。

## 4. 测试矩阵（`sql_rpc_version_test`，10 例）

| # | 用例 | 覆盖 |
|---|---|---|
| 1 | `NewClientNewServerNegotiatesMinVersionAndServesSqlV2` | 新↔新：raw hello [1,9] → agreed=2（server 返回 min）；raw v2 SQL；真实 `TcpTransport` v2 往返 |
| 2 | `NewClientFallsBackToV1WhenOldServerRejectsHello` | 新 client↔老 server 模拟：老 server 关连接 → 重建 → legacy 请求体无尾字段、应答 legacy；同连接只协商一次 |
| 3 | `NewClientHonorsNegotiatedV1FromV1OnlyServer` | 只支持 v1 的新 server：agreed=1 → client 降级 v1、legacy 请求 |
| 4 | `OldClientLegacySqlStillWorksAgainstNewServer` | 老 client↔新 server：无 hello、缺失版本=1、legacy 应答无尾字段（旧严格解码通过），同连接多次请求 |
| 5 | `UnknownProtocolVersionRangeRejectedExplicitly` | hello [5,9] 无交集 → ok=false + error + 关连接；min>max 非法区间明确拒绝 |
| 6 | `UnsupportedRequestVersionReturnsExplicitErrorNotMisparse` | 协商 v2 后请求声明 v99 → 明确 mismatch 错误（应答仍合法 v2 帧）；未协商声明 v2 → 明确错误 + legacy 布局 |
| 7 | `MalformedHelloGetsExplicitError` | 3 字节畸形 hello → 明确 `malformed` 错误 + 关连接 |
| 8 | `MalformedSqlBodyGetsExplicitError` | 协商后 3 字节畸形 SQL body → 明确 `malformed` 错误 + 关连接 |
| 9 | `BadMagicOrOversizedFrameClosesConnectionWithoutParsing` | 坏 magic / 8MiB+1 超长 body / 帧头版本≠3 → 直接关连接（不解析、不分配） |
| 10 | `NegotiatedV2KeepsRepeatedSqlRoundTripsAligned` | 协商标 v2 连续 5 次 SQL 往返内容对齐（尾字段不被当内容） |

## 5. 构建 / 运行命令（可复跑）

```bash
# WSL2 Ubuntu：重配置（新测试文件靠 GLOB_RECURSE 发现）
cmake -S /mnt/c/Users/Administrator/Desktop/bustub-master \
      -B /mnt/c/Users/Administrator/Desktop/bustub-master/build-linux \
      -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo

# 必跑 4 目标
cmake --build build-linux -j16 --target \
  sql_rpc_version_test sql_replica_service_test replica_sql_e2e_test cluster_faults_test

# 新测试（3 轮）
./build-linux/test/sql_rpc_version_test --gtest_repeat=3

# 必跑既有目标
./build-linux/test/sql_replica_service_test
./build-linux/test/replica_sql_e2e_test --gtest_repeat=3
./build-linux/test/cluster_faults_test

# 真实 3 进程 + CLI SQL e2e（Phase5 脚本，跳过与本次无关的 phase5 静态白名单）
BUILD_DIR=build-linux bash scripts/linux/verify_phase5.sh --no-static --base-port 28600

# 静态门禁
bash scripts/linux/verify_phase6.sh --static-only
bash scripts/linux/check_layers.sh
```

回归脚本：`bash artifacts/ci/dir1_c6_rpc_version/run_regression.sh`
（17 目标：transport_port/tcp_robustness/auth/metrics/s4_lifecycle/replica_app/
replica_builder/replica_embedded/query_read_index/raft_p0_regression/multi_node/
replication_protocol/sql_state_machine/sql_command/replica_no_setter_after_start/
startup/fault_rpc）。

## 6. 冻结面证据

- `logs/verify_phase6_static.log`：`C1 disk 25 不变`（25 个落盘格式文件 sha256）、
  `A2 ReplicaServer 公有声明 = 65（兼容 API = 61）`、`A3 逐字等于 public_api_61.txt`。
- `frozen_surface_compare.txt`：CMake 核心 6 个文件 + `public_api_61.txt` + `disk_format.sha256`
  hash 前后逐字一致 → `RESULT: PASS`。
- `changed_files.tsv`：备份基线的 15 个文件逐文件 sha256 对比，只有 3 个源码文件 MODIFIED，
  其余（含 `test/CMakeLists.txt`、`bustub-sql-client/main.cpp`、`raft_messages.h`）UNCHANGED。
- `wire_field_order_evidence.txt`：`EncodeSqlRequest/EncodeSqlReply` 源码——旧字段顺序逐字保留，
  版本字段只在 `>=2` 时写到 body 尾。

## 7. 回退（失败回退 / 回滚）

备份：`%TEMP%\dir1_c6_backup`（`C:\Users\Administrator\AppData\Local\Temp\dir1_c6_backup`）。
已做 `sha256sum -c SHA256SUMS`：15/15 OK（`backup_verify.log`）。回退步骤：

```bash
cd /mnt/c/Users/Administrator/Desktop/bustub-master
# 1) 还原 3 个源码文件（备份保留仓库相对路径）
cp -p "$TEMP/dir1_c6_backup/src/include/replication/client_messages.h" src/include/replication/
cp -p "$TEMP/dir1_c6_backup/src/include/replication/tcp_transport.h" src/include/replication/
cp -p "$TEMP/dir1_c6_backup/src/replication/tcp_transport.cpp" src/replication/
# 2) 删除新增测试
rm -f test/replica/sql_rpc_version_test.cpp
# 3) 重新 configure + 构建（GLOB 才会移除目标）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j16 --target sql_replica_service_test replica_sql_e2e_test cluster_faults_test
```

或整包：`tar -xzf "$TEMP/dir1_c6_backup/backup_*.tar.gz" -C /mnt/c/Users/Administrator/Desktop/bustub-master`
（压缩包内为仓库相对路径 `src/ test/ tools/`，不覆盖其它文件）。

## 8. 已知边界 / 风险

- 新测试 `sql_rpc_version_test.cpp` 使用 raw socket，按仓库既有约定 **POSIX-only**
  （Windows 下整文件编译掉 = 0 用例，与 `test/recovery/prevote_test.cpp` 一致）。
  生产 wire 代码本身跨平台，无平台分支差异。
- 协商在**同一连接首次 SQL 调用**时进行（不是所有 RPC 连接都握手）：这是为了不改变 Raft
  复制面的既有连接/报文行为；老 server 回退时会多一次"连接-被关-重连"（每个连接一次，
  之后按连接缓存 v1），对 SQL 客户端可忽略。
- "老 server 不识别 hello 关连接"是当前旧实现对未知 MsgType 的既有行为（`ServeConnection`
  未知类型 `break` 关连接）；client 以"hello 无应答/A 类型不符"识别并回退，若老 server 在
  hello 后回的不是 kProtocolReply 也按老 server 处理（同样回退 v1），不会把垃圾当协商结果。
- 版本不匹配的错误路径都会**关闭连接**（不继续用未知版本语义）；调用方（`bustub-sql-client`）
  会看到失败并按既有重试/报错逻辑处理，不会拿到错位数据。
