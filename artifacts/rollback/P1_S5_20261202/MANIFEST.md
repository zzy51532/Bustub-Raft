# P1-S5 基线快照 + 回滚 MANIFEST — `P1_S5_20261202`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：可读性 **P1（49b）S5（raft 选举拆分）** 动手前的逐字节只读副本、
> `SHA256SUMS` / `FILELIST.tsv`，以及拆分后的等价性 / 构建 / 测试证据（`_meta/` + `REPORT.md`）。
> **边界**：S5 只做「`RaftNode` 的选举成员函数定义出 `raft_node.cpp`」：
> 新增 `raft_election.cpp`（**10 个定义**，before 387-391 / 418-583 / 793-1088 逐字）；
> `raft_node.cpp` **只删 3 段 470 行、零插入、零改写**（1742 → 1272 行）；
> `src/replication/CMakeLists.txt` 加 1 个源（+3 行）；`src/include/replication/raft_node.h`
> **零 diff**；`scripts/linux/verify_dir1.sh` **一字未改**；`raft_node_internal.h` 无需改动
> （无新增跨 TU 共享声明）；**不改行为、不改锁序 / timer / 调用点、不改测试、不做 S6**。
> **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.7（S5）](../../../../docs/整合/_drafts/49b_readability_p1.md)、
> §3.0（纯移动原则）、§1.4 / §2.3（选举职责组与函数清单）、§4.8（允许差异白名单）、§5.6（回滚）。
> **前序基线**：[`../P1_S4_20261202/MANIFEST.md`](../P1_S4_20261202/MANIFEST.md)
> （raft 内部头 + 持久化/恢复/apply 拆分；本 S5 的 before 即 S4 的 after 工作区）。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P1_S5_20261202` |
| 对应阶段 | P1（49b）**S5：raft 选举拆分** |
| 创建时间 | 2026-12-02 02:13–02:45（Asia/Shanghai，CST +0800） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 版本控制 | 本仓库**无 `.git`**，回滚完全依赖本目录副本 |
| 备份文件数 | **3 个**（`raft_node.cpp` / 复制层 `CMakeLists.txt` / 冻结头 `raft_node.h`） |
| 新增文件数 | **1 个**（回退时删除，不需备份：`raft_election.cpp`） |
| 校验结果 | 副本自校验 **3/3 OK**（在本目录执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留原 mtime |
| before 基线 | P1-S4 after 工作区（`raft_node.cpp` 1742 行，sha256 `ebf29ffc…`） |
| 目录约定 | 镜像仓库相对路径（`files/src/...`），恢复时按相同相对路径拷回仓库根即可 |
| 未改动（不备份） | `scripts/linux/verify_dir1.sh`（sha256 `2ffd42bc…`）、`src/replication/raft_node_internal.h`（`44d21521…`，S5 未改）、`tcp_transport.cpp` / `wire_codec.*` / `socket_*` / `replica_server*` / `raft_recovery.cpp` / `raft_apply.cpp`（S1–S4 产物）等；`raft_node.h` 零 diff（已备份对拍） |

### 1.1 before 文件清单（逐字节副本）

| 仓库相对路径 | bytes | 行数 | sha256 | 说明 |
|---|---:|---:|---|---|
| `src/replication/raft_node.cpp` | 79329 | 1742 | `ebf29ffceec7eaba51f2422ee4a3451c3fe0115528156ef7635d90ef0893e726` | 拆分源（P1-S4 after） |
| `src/replication/CMakeLists.txt` | 5288 | 113 | `eed35c5b40eccf7b8b19c0eb06c7b969d02e18d11e95929733fb9d65d22fe7fc` | 加 1 个源前 |
| `src/include/replication/raft_node.h` | 50003 | 889 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e` | 冻结头（零 diff，备份用于对拍） |

### 1.2 after 关键 sha256（完整清单见 `_meta/after_files.sha256`）

| 仓库相对路径 | 行数 | bytes | sha256 |
|---|---:|---:|---|
| `src/replication/raft_node.cpp` | **1272** | 58117 | `91bae30d81a58eb5bf6dad23b337f6821f66df72e4c5e1586705cdfae7b9ee37` |
| `src/replication/raft_election.cpp`（新） | 511 | 22788 | `e28736a026e7114173c477e9a547ef865ff3a6c01c2e6ea0c4ffff4c7ea5649a` |
| `src/replication/CMakeLists.txt` | 116 | 5524 | `49d1e5386d6f6b0fb412930afe46e7f423e0e1d2503d2267b9df231628cfe30e` |
| `src/include/replication/raft_node.h` | 889 | 50003 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e`（与 before 相同） |

---

## 2. 目录结构

```text
artifacts/rollback/P1_S5_20261202/
├── MANIFEST.md                  # 本文件：基线信息 + 回滚手册
├── REPORT.md                    # S5 完成报告（改动面/等价性/构建/测试/门禁）
├── SHA256SUMS                   # 3 个 before 副本的 sha256（sha256sum -c 可校验）
├── FILELIST.tsv                 # 3 个 before 副本的 path/bytes/lines/sha256/说明
├── files/                       # 逐字节只读副本（镜像仓库相对路径）
│   ├── src/replication/raft_node.cpp
│   ├── src/replication/CMakeLists.txt
│   └── src/include/replication/raft_node.h
└── _meta/
    ├── apply_s5_split.py        # 机械搬移脚本（断言 before sha → 删 3 段 + 生成 1 新文件 + CMake +3 行）
    ├── s5_equiv.py              # 等价性证据脚本（74 项 PASS）
    ├── collect_state.py         # before/after 状态、token 账、逐函数映射
    ├── rollback.sh              # 回滚脚本（dry-run / --yes）
    ├── replay_split.sh          # 从 before 重放机械拆分（复核用）
    ├── run_s5_equiv.sh / run_collect_state.sh / run_gates.sh / run_build_linux.sh /
    │   run_tests.sh / run_windows_build.sh   # 可重放 runner
    ├── moved_functions.tsv      # 10 个定义 before 行号 → after 文件/行号映射
    ├── after_files.sha256       # after 4 文件 sha256（3 改/增 + 冻结头）
    ├── raft_node.diff / cmake.diff / raft_node_h.diff / changed_files.diff   # 改动面完整 diff
    └── evidence/                # 等价性日志、构建/测试日志、门禁日志、token 账
```

---

## 3. 回滚手册

### 3.1 一条命令回滚（推荐）

```bash
bash artifacts/rollback/P1_S5_20261202/_meta/rollback.sh          # dry-run：校验副本 + 打印动作
bash artifacts/rollback/P1_S5_20261202/_meta/rollback.sh --yes    # 真正还原
```

回滚动作（幂等）：

1. `cd artifacts/rollback/P1_S5_20261202 && sha256sum -c SHA256SUMS`（3/3 OK 才继续）；
2. 还原 `src/replication/raft_node.cpp`（`ebf29ffc…`）、`src/replication/CMakeLists.txt`（`eed35c5b…`）、
   `src/include/replication/raft_node.h`（`5a0309f1…`，本来就零 diff）；
3. 删除 S5 新增的 1 个文件：`src/replication/raft_election.cpp`；
4. 建议重建复验：

```bash
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  term_vote_lease_safety_test replication_protocol_test crash_points_test \
  multi_node_test cluster_faults_test
```

### 3.2 手动回滚（与脚本等价）

```bash
cd <repo-root> && \
cp -p artifacts/rollback/P1_S5_20261202/files/src/replication/raft_node.cpp src/replication/ && \
cp -p artifacts/rollback/P1_S5_20261202/files/src/replication/CMakeLists.txt src/replication/ && \
cp -p artifacts/rollback/P1_S5_20261202/files/src/include/replication/raft_node.h \
      src/include/replication/ && \
rm -f src/replication/raft_election.cpp
```

回滚目标 = P1-S4 结束态。**回滚后不需要改 `verify_dir1.sh`**（S5 未改它；静态门禁读 `raft_node.h`，回滚后自动恢复）。

---

## 4. 证据索引（详见 `REPORT.md` §8）

| 文件 | 内容 |
|---|---|
| `_meta/s5_equiv.py` / `_meta/evidence/s5_equiv.log` | 等价性 **74/74 PASS**（E1–E8；10/10 函数体逐字节 + 逐 token、锁 token 守恒、调用点守恒） |
| `_meta/apply_s5_split.py` / `_meta/apply_s5_split.log` | 机械搬移（只删 470 行、零插入；函数体逐字节截取） |
| `_meta/evidence/function_equivalence.tsv` | 10 个定义逐项「逐字节 / 逐 token / 锁 token 相等」证据 |
| `_meta/moved_functions.tsv` | 10 个定义 before 行号 → after 文件/行号映射 |
| `_meta/evidence/token_accounting.txt` / `state_before.txt` / `state_after.txt` | 行数/token 账、before/after 状态 |
| `_meta/evidence/build_linux.log`、`build_linux_tests.log`、`build_windows_bustub_replication.log` | 构建日志（RC=0） |
| `_meta/evidence/run_*_linux.log` / `run_tests_summary.txt` | 10 个回归 target（85 用例，全 PASS/1 SKIP）+ election_test repeat5/shuffle |
| `_meta/evidence/pre_change_verify_dir1_static.log` / `verify_dir1_static_after.log` | 门禁 before/after（逐字节相同，PASS 6/0） |
| `_meta/evidence/format_files.log`、`format_ratchet_full.log`、`format_ratchet_compare.txt`、`check_layers.log`、`lint_docs.log`、`verify_phase6_static_after.log` | 格式/分层/文档/P6 门禁 |
