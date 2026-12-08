# 怎么把这份代码跑起来（WSL 实操版）

> 先说结论：**`src/` 里是源码，不能"直接运行"**。你需要先编译，再运行 `build-linux/bin/` 和 `build-linux/test/` 里的二进制。
>
> 完整链路：`cmake 配置` → `ninja 编译` → `跑测试 / 跑 demo / 跑 SQL shell`。

---

## 0. 一分钟版（复制粘贴即可）

```bash
cd /home/administrator/bustub

# 1) 第一次：配置 + 全量编译（约 2–5 分钟，16 核）
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j16

# 2) 跑复制模块的 14 个测试
cmake --build build-linux -j16 --target log_replication_test tcp_robustness_test \
  replication_concurrency_test replication_protocol_test wal_file_test durability_test
./build-linux/test/log_replication_test
./build-linux/test/replication_protocol_test
./build-linux/test/wal_file_test
./build-linux/test/durability_test

# 3) 跑多进程复制 demo（3 个 follower 进程 + 故障切换）
bash scripts/linux/run_demo.sh

# 4) 跑 BusTub 数据库 shell（SQL）
./build-linux/bin/bustub-shell
```

期望：测试最后一行是 `[  PASSED  ] N tests.`；demo 最后一行是
`[demo] PASS: all 3 follower processes agree with the leader`；shell 里能建表、插入、查询。

---

## 1. 环境检查（30 秒）

```bash
g++ --version | head -1      # 期望 g++ 15.x
cmake --version | head -1    # 期望 cmake 3.20+
ninja --version              # 期望 1.11+
nproc                        # 本机 16
```

缺什么装什么：

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build git
```

> 如果你在 Windows 的 PowerShell 里，先 `wsl` 进 Ubuntu，再执行上面的命令。
> 项目在 WSL 里的路径是 `/home/administrator/bustub`，在 Windows 资源管理器里是
> `\\wsl.localhost\Ubuntu\home\administrator\bustub`（**只适合看/改文件，编译要在 WSL 里做**）。

---

## 2. 第一次编译（只做一次）

```bash
cd /home/administrator/bustub
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j16
```

- `-S .`：源码目录（就是你现在看的这个项目根目录）
- `-B build-linux`：**产物目录**，所有 `.o`、二进制、CMake 缓存都放这里，不会污染 `src/`
- `-DCMAKE_BUILD_TYPE=RelWithDebInfo`：带 `-O2` 和调试符号，跑得快、gdb 也能看
- Win 上另有一个 `build/`（MinGW 工具链），两个目录互不影响；**在 WSL 里就用 `build-linux`**

编译完成后：

| 目录 | 里面是什么 |
|---|---|
| `build-linux/bin/` | 可执行程序：`bustub-shell`、`replication-demo`、`replicationd`、各种 bench |
| `build-linux/test/` | 单元测试：`log_replication_test`、`durability_test`、`wal_file_test`、… |
| `build-linux/lib/` | 静态库 `libbustub.a` |

---

## 3. 增量编译（改完代码后）

```bash
# 只重编改动的文件，秒级到几十秒
cmake --build build-linux -j16

# 只编某个目标（最快，推荐）
cmake --build build-linux -j16 --target log_replication_test
```

> 改了头文件会触发一大片重编，这是正常的（头文件被很多 .cpp include）。

---

## 4. 跑测试（最常用）

### 4.1 复制模块的 14 个测试（这次改造过的，必须全绿）

```bash
cmake --build build-linux -j16 --target log_replication_test tcp_robustness_test \
  replication_concurrency_test replication_protocol_test wal_file_test durability_test

./build-linux/test/log_replication_test          # 9 个：日志复制、TCP 复制、批量提交
./build-linux/test/tcp_robustness_test           # 3 个：快速失败、连接回收
./build-linux/test/replication_concurrency_test  # 1 个：慢 follower 不阻塞状态查询
./build-linux/test/replication_protocol_test     # 10 个：帧格式、畸形输入、follower 回退
./build-linux/test/wal_file_test                 # 7 个：落盘、截断恢复、kill -9、组提交
./build-linux/test/durability_test               # 6 个：ACK 前 fsync、投票落盘、kill -9
./build-linux/test/idempotency_test               # 4 个：client_id + seq 去重
./build-linux/test/election_test                  # 4 个：RPC 选举、PreVote、CheckQuorum、心跳
./build-linux/test/snapshot_test                  # 1 个：InstallSnapshot 追平 + 增量 + 重启恢复
./build-linux/test/partition_test                 # 3 个：少数派不提交、崩溃重启追平、反复掉线
./build-linux/test/log_store_test                 # 3 个：日志压缩的 base index 语义
./build-linux/test/compaction_test                # 4 个：leader 压缩 + 快照文件 + 自动追平 + 重启
./build-linux/test/symmetric_raft_test            # 1 个：三节点对称选举 + 故障切换 + 重启追平（POSIX）
./build-linux/test/metrics_test                   # 2 个：配置解析 + /metrics /healthz /readyz
```

或者一条命令：

```bash
bash scripts/linux/run_tests.sh
```

实测输出（本机）：

```
100% tests passed, 0 tests failed out of 60
[demo] PASS: all 3 follower processes agree with the leader
```

### 4.2 压测（抓偶发问题）

```bash
./build-linux/test/tcp_robustness_test --gtest_repeat=20 --gtest_shuffle
./build-linux/test/replication_protocol_test --gtest_repeat=10 --gtest_shuffle
```

### 4.3 全量测试（ctest）

```bash
# 先把所有测试二进制编出来（默认不编，所以 ctest 会报 NOT_BUILT）
cmake --build build-linux -j16 --target build-tests

# 看有多少个用例
ctest --test-dir build-linux -N

# 跑（-j8 并行；--output-on-failure 只在失败时打印细节）
ctest --test-dir build-linux -j8 --output-on-failure

# 只跑复制相关
ctest --test-dir build-linux -R 'LogReplicationTest|TcpRobustnessTest|ReplicationProtocolTest|WalFileTest' --output-on-failure
```

> 注意：ctest 里还有 B+Tree、缓冲区、事务、SQLLogicTest 等课程实验；
> 如果某个实验没实现完，对应用例会失败或跳过——**先看失败的是不是复制模块**，
> 不是的话属于课程作业进度，不影响本次改造。

**本机实测（2026-11-12）**：

```bash
cmake --build build-linux -j14 --target build-tests      # 全量测试二进制，几分钟
ctest --test-dir build-linux -E 'SQLLogicTest' -j8       # 不含 SQL 逻辑测试
# 结果：204 个可运行用例，99% 通过（203 过），只有 1 个失败：
#   TrieDebugger.TestCase (Subprocess aborted)  ← 课程 trie 代码，与复制模块无关
```

`ctest -N` 显示共 **247** 个测试（221 个单元测试 + 26 个 SQLLogicTest，其余为 Disabled）。
SQLLogicTest 需要 SQL 层完整实现，属于课程作业进度，不跑也能验证复制模块。

### 4.4 一键 CI（提交前跑）

```bash
scripts/linux/ci.sh --quick   # 构建 + 单测 + 压测，约 1 分钟
scripts/linux/ci.sh           # 再加 ASan / TSan / UBSan / Valgrind / 覆盖率（约 8–15 分钟）
```

---

## 5. 跑多进程复制 demo（最能说明"这是个分布式系统"）

```bash
bash scripts/linux/run_demo.sh          # 默认从 18301 端口开始
# 或指定端口
bash scripts/linux/run_demo.sh 19001
```

它做了什么：

1. `fork + exec` 三个 `replicationd` 子进程，各自监听 `127.0.0.1:18301/18302/18303`；
2. leader 通过 **真实 TCP** 把 WAL 记录复制给 follower（不是内存里直接改对象）；
3. 写 50 条 → `kill` 掉 replica 2 → 再写 10 条（多数派仍可提交）；
4. 重启 replica 2 → leader 把缺的日志补给它；
5. 校验三个副本 `70/70` 条一致，打印 `PASS`。

期望输出（节选）：

```
[demo] elected leader = 0 (0 = this process), committed lsn = 49, socket round-trips = 300
[demo] after A: replica1(log=50 commit=50) replica2(log=50 commit=50) replica3(log=50 commit=50)
[demo] after B: replica2(OFFLINE) ...
[demo] replica 1 holds 70/70 entries (commit 70)
[demo] PASS: all 3 follower processes agree with the leader
```

子进程日志在 `/tmp/replicationd-*.log`（起不来时先看这里）。
如果报端口占用：`ss -ltnp | grep 183` 找到进程 `kill` 掉，或换端口。

---

## 5.5 跑对称 Raft 的多进程 demo（每个进程都是完整节点）

```bash
./build-linux/bin/raft-cluster-demo --base-port 18701
```

它做四件事：起 3 个 `replicationd --peers ...`（每个都能选举）→ 写 70 条 → `kill -9` 一个节点，
剩下两个重新选主继续写 → 重启被杀的节点并等它追平。

期望输出：

```
[cluster] elected leader = 0 (...)
[cluster] after A: log sizes = 51 / 51 / 51
[cluster] killing node 1
[cluster] after B: log sizes = 61 / -1 / 61
[cluster] restarting node 1
[cluster] node 0 holds 71 entries
[cluster] node 1 holds 71 entries
[cluster] node 2 holds 71 entries
[cluster] PASS: all 3 symmetric nodes agree
```

> 单个节点也可以手工起：`./build-linux/bin/replicationd --id 0 --port 18701 --peers 0:18701,1:18703,2:18705 --wal /tmp/n0.wal --hard-state /tmp/n0.hs`。

## 5.6 指标与健康检查（Prometheus / K8s 探针）

```bash
# 用配置文件起一个单节点（端口 19971，监控端口 19972）
./build-linux/bin/replicationd --config /tmp/replication.conf
curl -s http://127.0.0.1:19972/healthz     # ok
curl -s http://127.0.0.1:19972/readyz      # ready（选出 leader 后）
curl -s http://127.0.0.1:19972/metrics | head
```

配置文件（key = value，# 注释）：

```ini
node_id = 0
port = 19971
peers = 0:19971
wal = /tmp/node.wal
hard_state = /tmp/node.hs
snapshot = /tmp/node.snap
metrics_port = 19972
election_timeout_ms = 200
heartbeat_ms = 50
```

`/metrics` 里有 `raft_term`、`raft_role`、`raft_commit_index`、`raft_appends_total`、
`raft_propose_latency_seconds`、`raft_peer_match_index`、`wal_fsync_total`、`tcp_connections` 等。

## 6. 跑 BusTub 数据库 shell（SQL）

```bash
./build-linux/bin/bustub-shell
```

交互式输入：

```sql
create table t(v int);
insert into t values (1);
insert into t values (2);
select * from t;
\q
```

也可以把 SQL 写成文件/管道喂进去：

```bash
printf 'create table t(v int);\ninsert into t values (1);\nselect * from t;\n' | ./build-linux/bin/bustub-shell
```

期望看到类似：

```
+-----+
| t.v |
+-----+
| 1   |
| 2   |
+-----+
```

其他工具：

```bash
./build-linux/bin/bustub-sqllogictest    # 跑 .slt 用例
./build-linux/bin/bustub-bpm-bench       # buffer pool 基准
./build-linux/bin/b_plus_tree_printer    # 打印 B+Tree 结构
```

---

## 7. 在 Windows 上跑（如果你不在 WSL 里）

Windows 侧有一套 MinGW 的构建产物（`build\`），命令不同：

```powershell
cd C:\Users\Administrator\Desktop\bustub-master
cmake --build build --target replication-demo replicationd -j 8
.\build\bin\replication-demo.exe
.\build\test\log_replication_test.exe
```

> 两套构建是独立的：WSL 用 `build-linux/`，Windows 用 `build/`。
> 改了代码要两边都重编，否则跑的是旧二进制。

---

## 8. 常见问题排查

| 现象 | 原因 / 解决 |
|---|---|
| `cmake: command not found` | 没进 WSL，或没装：`sudo apt install cmake ninja-build` |
| `bind: Address already in use` / demo 起不来 | 端口被占：`ss -ltnp \| grep 183`，`kill <pid>`；或换 `--base-port` |
| `ctest` 报一堆 `NOT_BUILT` | 测试二进制默认不编：`cmake --build build-linux --target build-tests` |
| 改了代码但行为没变 | 编到了另一个目录（`build` vs `build-linux`），或没重新 link |
| `Permission denied` 写文件 | 项目属主不是当前用户：`sudo chown -R $USER:$USER /home/administrator/bustub` |
| `replication-demo: not found` | 没编 demo：`cmake --build build-linux --target replication-demo replicationd` |
| 测试偶发失败 | 先加 `--gtest_repeat=20 --gtest_shuffle` 复现；端口/状态残留是头号嫌疑 |
| 想看崩溃栈 | `gdb --args ./build-linux/test/xxx_test`，或 `bash scripts/linux/backtrace.sh` |

---

## 9. 目录速查

```
/home/administrator/bustub
├── src/                     # 源码（不能直接运行）
│   ├── replication/         #   复制模块：replicated_wal / tcp_transport / wal_file
│   ├── buffer/ storage/ ... #   课程实验代码
│   └── include/             #   头文件
├── test/recovery/           # 复制相关测试
├── tools/replication-demo/  # 多进程 demo（leader 进程）
├── tools/replicationd/      # follower 守护进程
├── scripts/linux/           # build / run_tests / run_demo / ci
├── build-linux/             # WSL 构建产物（bin/ test/ lib/）
└── build/                   # Windows MinGW 构建产物
```

---

## 10. 最短路径总结

```bash
cd /home/administrator/bustub
cmake --build build-linux -j16                      # 编译
./build-linux/test/log_replication_test             # 跑测试（9 个）
bash scripts/linux/run_demo.sh                      # 跑 demo（3 进程）
./build-linux/bin/bustub-shell                      # 跑 SQL
scripts/linux/ci.sh --quick                         # 一键自检
```

记住一句话：**改 `src/` → 编译 → 跑 `build-linux/` 里的东西**。源码永远不会自己跑起来。

---

## 11. S3（可选真实适配，Phase 7 / P3）

> 默认构建（`BUSTUB_ENABLE_S3=OFF`）**不需要任何 SDK**：`MakeS3ObjectStore("s3://...")`
> 恒返回 `nullptr` + `unsupported:`，与 Phase 6 一致。只有显式 ON 才会编入真实网络 Adapter。

```bash
# 1) OFF（默认）：零依赖，行为不变
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build-linux -j16 --target object_store_test
./build-linux/test/object_store_test --gtest_brief=1        # 27/27

# 2) ON：需要 aws-sdk-cpp（优先）或 libcurl 开发包；都没有会在配置阶段 FATAL_ERROR
#    例：Ubuntu 只装 curl 回退后端
sudo apt install libcurl4-openssl-dev
cmake -S . -B build-linux -DBUSTUB_ENABLE_S3=ON
cmake --build build-linux -j16 --target object_store_test s3_sigv4_test s3_internal_test
./build-linux/test/object_store_test --gtest_brief=1

# 3) e2e（docker 起 MinIO，自动建 bucket 后跑真实网络用例）
bash scripts/linux/run_s3_e2e_minio.sh
# 无 docker/endpoint/凭据时：脚本打印 SKIP，gtest 输出 [ SKIPPED ] 5 tests —— 不会伪造通过

# 4) 复用已有 S3/MinIO
BUSTUB_S3_E2E_ENDPOINT=http://127.0.0.1:9000 BUSTUB_S3_E2E_BUCKET=bucket \
AWS_ACCESS_KEY_ID=... AWS_SECRET_ACCESS_KEY=... \
  ./build-linux/test/s3_object_store_e2e_test
```

配置项（endpoint/region/path-style/超时/重试/分页大小）、凭据链（env → `~/.aws/credentials`
→ ECS → IMDSv2）、行为矩阵与未验证项，见
[`docs/整合/29_Phase7_P3_S3真实适配.md`](docs/整合/29_Phase7_P3_S3真实适配.md)。
