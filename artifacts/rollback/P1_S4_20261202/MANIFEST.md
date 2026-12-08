# P1-S4 基线快照 + 回滚 MANIFEST — `P1_S4_20261202`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：可读性 **P1（49b）S4（raft 内部头 + 持久化/恢复/apply 拆分）** 动手前的逐字节只读副本、
> `SHA256SUMS` / `FILELIST.tsv`，以及拆分后的等价性 / 构建 / 测试证据（`_meta/` + `REPORT.md`）。
> **边界**：S4 只做「`RaftNode` 的持久化 / 启动恢复 / apply 成员函数定义出 `raft_node.cpp`」：
> 新增 `raft_node_internal.h`（`bustub::replication::raft_internal::InvokeTestHook`，
> 原匿名空间模板）+ `raft_recovery.cpp`（9 个定义，before 319-629 逐字）+
> `raft_apply.cpp`（`ApplyCommitted`，before 630-712 逐字）；`raft_node.cpp`
> **只删 410 行 + 插 4 行**（无函数体改写），保留其余 86 个定义；`src/replication/CMakeLists.txt`
> 加 2 个源；`src/include/replication/raft_node.h` **零 diff**；`scripts/linux/verify_dir1.sh`
> **一字未改**；**不改行为、不改锁序/调用点、不改测试、不做 S5**。
> **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.6（S4）](../../../../docs/整合/_drafts/49b_readability_p1.md)、
> §3.0（纯移动原则）、§3.12（顺序：S3 → **S4** → S5）、§4.8（允许差异白名单）、§5.6（回滚）。
> **前序基线**：[`../P1_S3_20261202/MANIFEST.md`](../P1_S3_20261202/MANIFEST.md)（ReplicaServer 服务端拆分；
> 本 S4 的 before 即 S3 的 after 工作区）。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P1_S4_20261202` |
| 对应阶段 | P1（49b）**S4：raft 内部头 + 持久化/恢复/apply 拆分** |
| 创建时间 | 2026-12-02 01:45–02:10（Asia/Shanghai，CST +0800） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 版本控制 | 本仓库**无 `.git`**，回滚完全依赖本目录副本 |
| 备份文件数 | **3 个**（`raft_node.cpp` / 复制层 `CMakeLists.txt` / 冻结头 `raft_node.h`） |
| 新增文件数 | **3 个**（回退时删除，不需备份：`raft_recovery.cpp` / `raft_apply.cpp` / `raft_node_internal.h`） |
| 校验结果 | 副本自校验 **3/3 OK**（在本目录执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留原 mtime |
| before 基线 | P1-S3 after 工作区（`raft_node.cpp` 2148 行，sha256 `48f83422…`） |
| 目录约定 | 镜像仓库相对路径（`files/src/...`），恢复时按相同相对路径拷回仓库根即可 |
| 未改动（不备份） | `scripts/linux/verify_dir1.sh`（sha256 `2ffd42bc…`）、`tcp_transport.cpp` / `wire_codec.*` / `socket_*` / `replica_server*`（S1–S3 产物）等；`raft_node.h` 零 diff（已备份对拍） |

### 1.1 before 文件清单（逐字节副本）

| 仓库相对路径 | bytes | 行数 | sha256 | 说明 |
|---|---:|---:|---|---|
| `src/replication/raft_node.cpp` | 100077 | 2148 | `48f83422ca3593e20f7ea7ae816a689eb1fdf0c5bf88ef736b03af2bbb020303` | 拆分源（P1-S3 after） |
| `src/replication/CMakeLists.txt` | 5033 | 109 | `f555952fc3ece4b14c2c1d52dc615e9fd82337cdd29220ee2ca3d3459927727f` | 加 2 个源 |
| `src/include/replication/raft_node.h` | 50003 | 889 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e` | 冻结头（零 diff，备份用于对拍） |

### 1.2 after 关键 sha256（完整清单见 `_meta/after_files.sha256`）

| 仓库相对路径 | 行数 | bytes | sha256 |
|---|---:|---:|---|
| `src/replication/raft_node.cpp` | 1742 | 79329 | `ebf29ffceec7eaba51f2422ee4a3451c3fe0115528156ef7635d90ef0893e726` |
| `src/replication/raft_recovery.cpp`（新） | 355 | 17320 | `cc2a9d2ec5ec66905af389078d2d5ccfb95cefc8b61515450dfdf300c986f9f4` |
| `src/replication/raft_apply.cpp`（新） | 120 | 6013 | `3310a9144f38e3a6e4de0c81a50d874252ead3dae0cec3c9c7efc59e276bf814` |
| `src/replication/raft_node_internal.h`（新） | 44 | 1769 | `44d21521f8c73c4ee2acc616d392f0e5c0120648fd2508f89d70d8be18369233` |
| `src/replication/CMakeLists.txt` | 113 | 5288 | `eed35c5b40eccf7b8b19c0eb06c7b969d02e18d11e95929733fb9d65d22fe7fc` |
| `src/include/replication/raft_node.h` | 889 | 50003 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e`（与 before 相同） |

---

## 2. 目录结构

```text
artifacts/rollback/P1_S4_20261202/
├── MANIFEST.md                  # 本文件：基线信息 + 回滚手册
├── REPORT.md                    # S4 完成报告（改动面/等价性/构建/测试/门禁）
├── SHA256SUMS                   # 3 个 before 副本的 sha256（sha256sum -c 可校验）
├── FILELIST.tsv                 # 3 个 before 副本的 path/bytes/lines/sha256/说明
├── files/                       # 逐字节只读副本（镜像仓库相对路径）
│   ├── src/replication/raft_node.cpp
│   ├── src/replication/CMakeLists.txt
│   └── src/include/replication/raft_node.h
└── _meta/
    ├── apply_s4_split.py        # 机械搬移脚本（断言 before sha → 删 2 块 + 插 4 行 + 生成 3 新文件 + CMake +4 行）
    ├── s4_equiv.py              # 等价性证据脚本（58 项 PASS）
    ├── collect_state.py         # before/after 状态、token 账
    ├── rollback.sh              # 回滚脚本（dry-run / --yes）
    ├── run_s4_equiv.sh / run_gates.sh / run_tests.sh / run_collect_state.sh /
    │   run_windows_build.sh / run_format_check.sh / format_ratchet_compare.sh   # 可重放 runner
    ├── moved_functions.tsv      # 10 个定义 before 行号 → after 文件/行号
    ├── after_files.sha256       # after 6 文件 sha256（5 改/增 + 冻结头）
    ├── raft_node.diff / cmake.diff / changed_files.diff   # 改动面完整 diff
    └── evidence/                # 等价性日志、构建/测试日志、门禁日志、token 账
```

---

## 3. 回滚手册

### 3.1 一条命令回滚（推荐）

```bash
bash artifacts/rollback/P1_S4_20261202/_meta/rollback.sh          # dry-run：校验副本 + 打印动作
bash artifacts/rollback/P1_S4_20261202/_meta/rollback.sh --yes    # 真正还原
```

回滚动作（幂等）：

1. `cd artifacts/rollback/P1_S4_20261202 && sha256sum -c SHA256SUMS`（3/3 OK 才继续）；
2. 还原 `src/replication/raft_node.cpp`（`48f83422…`）、`src/replication/CMakeLists.txt`（`f555952f…`）、
   `src/include/replication/raft_node.h`（`5a0309f1…`，本来就零 diff）；
3. 删除 S4 新增的 3 个文件：`src/replication/raft_recovery.cpp`、`raft_apply.cpp`、
   `raft_node_internal.h`；
4. 建议重建复验：

```bash
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  recovery_determinism_test crash_points_test install_atomicity_test term_vote_lease_safety_test
```

### 3.2 手动回滚（与脚本等价）

```bash
cd <repo-root> && \
cp -p artifacts/rollback/P1_S4_20261202/files/src/replication/raft_node.cpp src/replication/ && \
cp -p artifacts/rollback/P1_S4_20261202/files/src/replication/CMakeLists.txt src/replication/ && \
cp -p artifacts/rollback/P1_S4_20261202/files/src/include/replication/raft_node.h \
      src/include/replication/ && \
rm -f src/replication/raft_recovery.cpp src/replication/raft_apply.cpp \
      src/replication/raft_node_internal.h
```

回滚目标 = P1-S3 结束态。**回滚后不需要改 `verify_dir1.sh`**（S4 未改它）。

---

## 4. 证据索引（详见 `REPORT.md` §12）

| 文件 | 内容 |
|---|---|
| `_meta/s4_equiv.py` / `_meta/evidence/s4_equiv.log` | 等价性 **60/60 PASS**（E1–E8；10/10 函数体逐字节+逐 token、锁 token 守恒） |
| `_meta/apply_s4_split.py` | 机械搬移（只删 410 行 + 插 4 行；函数体逐字节截取） |
| `_meta/evidence/function_equivalence.tsv` | 10 个定义逐项「逐字节/逐 token 相等」证据 |
| `_meta/moved_functions.tsv` | 10 个定义 before 行号 → after 文件/行号映射 |
| `_meta/evidence/token_accounting.txt` / `state_before.txt` / `state_after.txt` | 行数/token 账、before/after 状态 |
| `_meta/evidence/build_linux.log`、`build_linux_extra_tests.log`、`build_windows_bustub_replication.log` | 构建日志（RC=0） |
| `_meta/evidence/run_*_linux.log` / `run_tests_summary.txt` | 4 个必需 target + 追加回归用例（全 PASS） |
| `_meta/evidence/pre_change_verify_dir1_static.log` / `verify_dir1_static_after.log` | 门禁 before/after（逐字节相同，PASS） |
| `_meta/evidence/format_files.log`、`format_ratchet_full.log`、`format_ratchet_compare.txt`、`check_layers.log`、`lint_docs.log` | 格式/分层/文档门禁 |
