# P1-S3 基线快照 + 回滚 MANIFEST — `P1_S3_20261202`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：可读性 **P1（49b）S3（ReplicaServer 服务端拆分）** 动手前的逐字节只读副本、
> `SHA256SUMS` / `FILELIST.tsv`，以及拆分后的等价性 / 构建 / 测试证据（`_meta/` + `REPORT.md`）。
> **边界**：S3 只做「`ReplicaServer` 成员函数定义出 `tcp_transport.cpp`」：新增
> `replica_server_internal.h`（`inline thread_local tls_server_thread`）+ `replica_server.cpp`（装配/生命周期/
> Facade 50 个定义）+ `replica_server_serve.cpp`（服务线程/入站 RPC 3 个定义）；`tcp_transport.cpp`
> **只删 2 个块（919 行，纯删除、无新增）**，保留 `SocketHandle` + `TcpTransport` 客户端；
> `src/replication/CMakeLists.txt` 加 2 个源；`src/include/replication/tcp_transport.h` **零 diff**；
> `scripts/linux/verify_dir1.sh` **一字未改**（S2 的重指状态保持）；**不改行为、不改锁序/调用点、
> 不改测试、不做 S4**。
> **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.5（S3）](../../../../docs/整合/_drafts/49b_readability_p1.md)、
> §3.0（纯移动原则）、§3.12（顺序：S1 → S2 → **S3**）、§4.8（允许差异白名单）、§5.6（回滚）。
> **前序基线**：[`../P1_S2_20261202/MANIFEST.md`](../P1_S2_20261202/MANIFEST.md)（wire codec 拆分；
> 本 S3 的 before 即 S2 的 after 工作区）。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P1_S3_20261202` |
| 对应阶段 | P1（49b）**S3：ReplicaServer 服务端拆两文件 + `tls_server_thread` 跨 TU** |
| 创建时间 | 2026-12-02 01:22–01:46（Asia/Shanghai，CST +0800） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 版本控制 | 本仓库**无 `.git`**，回滚完全依赖本目录副本 |
| 备份文件数 | **3 个**（`tcp_transport.cpp` / 复制层 `CMakeLists.txt` / 冻结头 `tcp_transport.h`） |
| 新增文件数 | **3 个**（回退时删除，不需备份：`replica_server.cpp` / `replica_server_serve.cpp` / `replica_server_internal.h`） |
| 校验结果 | 副本自校验 **3/3 OK**（在本目录执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留原 mtime |
| before 基线 | P1-S2 after 工作区（`tcp_transport.cpp` 1712 行，sha256 `84d3ae29…`） |
| 目录约定 | 镜像仓库相对路径（`files/src/...`），恢复时按相同相对路径拷回仓库根即可 |
| 未改动（不备份） | `scripts/linux/verify_dir1.sh`（sha256 `2ffd42bc…`，S2 重指后状态）、`wire_codec.cpp`、`socket_*`、`raft_node.*` 等全部未触碰 |

### before 文件清单（逐字节副本）

| 仓库相对路径 | bytes | 行数 | sha256 | 说明 |
|---|---:|---:|---|---|
| `src/replication/tcp_transport.cpp` | 70755 | 1712 | `84d3ae294b88d733da866e1373ce3c81ecb3fbcc847d31cb2db88d24179bf7c8` | 拆分源（P1-S2 after） |
| `src/replication/CMakeLists.txt` | 4770 | 105 | `348c52ac3443c0bd51c351b329b05657545b5ab6649d892dfc5255c3e87e6d5a` | 加 2 个源 |
| `src/include/replication/tcp_transport.h` | 29936 | 627 | `83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb` | 冻结头（零 diff，备份用于对拍） |

### after 关键 sha256（完整清单见 `_meta/after_files.sha256`）

| 仓库相对路径 | 行数 | bytes | sha256 |
|---|---:|---:|---|
| `src/replication/tcp_transport.cpp` | 793 | 25782 | `adee630410975d9e1aab9652f8aa55eb831b7d1adab1b036a3474464925e27eb` |
| `src/replication/replica_server.cpp`（新） | 642 | 32240 | `bf4ad6662e36cd8ed4014682b7bb2decce3282ac8ebb75491fa320855c3683e5` |
| `src/replication/replica_server_serve.cpp`（新） | 410 | 17516 | `4360c4250d4cc775b8fb42a62e248b7bc9381c9bf3e05ce4483de2f65abb1957` |
| `src/replication/replica_server_internal.h`（新） | 46 | 1931 | `f22887834007751f045d1a8018c6e9983389a658a06f95bbcef71cb3228e73be` |
| `src/replication/CMakeLists.txt` | 109 | 5033 | `f555952fc3ece4b14c2c1d52dc615e9fd82337cdd29220ee2ca3d3459927727f` |
| `src/include/replication/tcp_transport.h` | 627 | 29936 | `83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb`（与 before 相同） |

---

## 2. 目录结构

```text
artifacts/rollback/P1_S3_20261202/
├── MANIFEST.md                  # 本文件：基线信息 + 回滚手册
├── REPORT.md                    # S3 完成报告（改动面/等价性/构建/测试/门禁）
├── SHA256SUMS                   # 3 个 before 副本的 sha256（sha256sum -c 可校验）
├── FILELIST.tsv                 # 3 个 before 副本的 path/bytes/lines/sha256/说明
├── files/                       # 逐字节只读副本（镜像仓库相对路径）
│   ├── src/replication/tcp_transport.cpp
│   ├── src/replication/CMakeLists.txt
│   └── src/include/replication/tcp_transport.h
└── _meta/
    ├── analyze.py               # 只读分析：53 个定义/块边界/tcp_internal 依赖符号
    ├── apply_s3_split.py        # 机械搬移脚本（断言 before sha → 删除 2 块 + 生成 3 新文件 + CMake +4 行）
    ├── apply_s3_split.log       # 机械搬移输出（逐字节重放验证：after 哈希一致）
    ├── s3_equiv.py              # 等价性证据脚本（56 项 PASS）
    ├── collect_state.py         # before/after 状态、token 账、ratchet 红名单对比
    ├── rollback.sh              # 回滚脚本（dry-run / --yes）
    ├── moved_functions.tsv      # 53 个定义 before 行号 → after 文件/行号
    ├── after_files.sha256       # after 6 文件 sha256（5 改/增 + 冻结头）
    ├── tcp_transport.diff / cmake.diff / changed_files.diff   # 改动面完整 diff
    └── evidence/                # 等价性日志、构建/测试日志、门禁日志、token 账
```

---

## 3. 回滚手册

### 3.1 一条命令回滚（推荐）

```bash
bash artifacts/rollback/P1_S3_20261202/_meta/rollback.sh          # dry-run：校验副本 + 打印动作
bash artifacts/rollback/P1_S3_20261202/_meta/rollback.sh --yes    # 真正还原
```

回滚动作（幂等）：

1. `cd artifacts/rollback/P1_S3_20261202 && sha256sum -c SHA256SUMS`（3/3 OK 才继续）；
2. 还原 `src/replication/tcp_transport.cpp`（`84d3ae29…`）、`src/replication/CMakeLists.txt`（`348c52ac…`）、
   `src/include/replication/tcp_transport.h`（`83e9266e…`，本来就零 diff）；
3. 删除 S3 新增的 3 个文件：`src/replication/replica_server.cpp`、`replica_server_serve.cpp`、
   `replica_server_internal.h`；
4. 建议重建复验：

```bash
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  replication_protocol_test tcp_robustness_test sql_rpc_version_test
```

### 3.2 手动回滚（与脚本等价）

```bash
cd <repo-root> && \
cp -p artifacts/rollback/P1_S3_20261202/files/src/replication/tcp_transport.cpp src/replication/ && \
cp -p artifacts/rollback/P1_S3_20261202/files/src/replication/CMakeLists.txt     src/replication/ && \
cp -p artifacts/rollback/P1_S3_20261202/files/src/include/replication/tcp_transport.h \
      src/include/replication/ && \
rm -f src/replication/replica_server.cpp src/replication/replica_server_serve.cpp \
      src/replication/replica_server_internal.h
```

回滚目标 = P1-S2 结束态。**回滚后不需要改 `verify_dir1.sh`**（S3 未改它）。

---

## 4. 证据索引（详见 `REPORT.md` §12）

| 文件 | 内容 |
|---|---|
| `_meta/s3_equiv.py` / `_meta/evidence/s3_equiv.log` | 等价性 **56/56 PASS**（E1–E10；53/53 函数体逐字节+逐 token） |
| `_meta/apply_s3_split.py` / `.log` | 机械搬移（只删/只插；after 哈希可重放复现） |
| `_meta/evidence/function_equivalence.tsv` | 53 个定义逐项「逐字节/逐 token 相等」证据 |
| `_meta/moved_functions.tsv` | 53 个定义 before 行号 → after 文件/行号映射 |
| `_meta/evidence/token_accounting.txt` / `state_before.txt` / `state_after.txt` | 行数/token 账、before/after 状态 |
| `_meta/evidence/build_linux.log`、`build_linux_extra_tests.log`、`build_windows_bustub_replication.log` | 构建日志（RC=0） |
| `_meta/evidence/run_*_linux.log` | 5 个测试 target（23 必需 + 21 追加用例，全 PASS） |
| `_meta/evidence/pre_change_verify_dir1_static.log` / `verify_dir1_static_after.log` | 门禁 before/after（逐字节相同，PASS） |
| `_meta/evidence/format_*.log`、`check_layers.log`、`lint_docs.log` | 格式/分层/文档门禁 |
| `_meta/evidence/format_ratchet_compare.txt` | ratchet 红名单与 P1-S2 逐项相同（无新增欠账） |
