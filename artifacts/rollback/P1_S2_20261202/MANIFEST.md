# P1-S2 基线快照 + 回滚 MANIFEST — `P1_S2_20261202`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：可读性 **P1（49b）S2（wire codec 拆分）** 动手前的逐字节只读副本、
> `SHA256SUMS` / `FILELIST.tsv`，以及拆分后的等价性 / 构建 / 测试证据（`_meta/` + `REPORT.md`）。
> **边界**：S2 只做「wire 编解码出 `tcp_transport.cpp`」：新增 `wire_codec_internal.h` +
> `wire_codec.cpp`；`tcp_transport.cpp` **只删 wire 块 + 加 1 include + 48 行显式 using**；
> `src/replication/CMakeLists.txt` 加 1 个源；`scripts/linux/verify_dir1.sh` S5 **只重指路径**
> （断言条件逐 token 未改）；`src/include/replication/tcp_transport.h` **零 diff**；
> **不改行为、不改 wire 常量/帧格式、不改测试、不做 S3（ReplicaServer 拆分）**。
> **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.4（S2）](../../../../docs/整合/_drafts/49b_readability_p1.md)、
> §3.0（纯移动原则）、§3.12（顺序：S1 → **S2** → S3）、§4.3（G3 门禁重指）、§5.6（回滚）。
> **前序基线**：[`../P1_S1_20261202/MANIFEST.md`](../P1_S1_20261202/MANIFEST.md)（平台 socket 拆分；
> 本 S2 的 before 即 S1 的 after 工作区）。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P1_S2_20261202` |
| 对应阶段 | P1（49b）**S2：wire codec（帧 + 42 组 Encode/Decode + FillAppendEntries）** |
| 创建时间 | 2026-12-02 01:00–01:20（Asia/Shanghai，CST +0800） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 版本控制 | 本仓库**无 `.git`**，回滚完全依赖本目录副本 |
| 备份文件数 | **4 个**（`tcp_transport.cpp` / 复制层 `CMakeLists.txt` / 门禁 `verify_dir1.sh` / 冻结头 `tcp_transport.h`） |
| 新增文件数 | **2 个**（回退时删除，不需备份：`wire_codec.cpp` / `wire_codec_internal.h`） |
| 校验结果 | 副本自校验 **4/4 OK**（在本目录执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留原 mtime |
| before 基线 | P1-S1 after 工作区（2561 行 `tcp_transport.cpp`，sha256 `b20d5e1d…`） |
| 目录约定 | 镜像仓库相对路径（`files/src/...`、`files/scripts/...`），恢复时按相同相对路径拷回仓库根即可 |

### before 文件清单（逐字节副本）

| 仓库相对路径 | bytes | 行数 | sha256 | 说明 |
|---|---:|---:|---|---|
| `src/replication/tcp_transport.cpp` | 101057 | 2561 | `b20d5e1d5b1e4fde553897dc79c7c3a5d2611eef6adee5262764cb1430455df4` | 拆分源（P1-S1 after） |
| `src/replication/CMakeLists.txt` | 4543 | 102 | `a93a5e22d1fcd2ef587c8205ba079d48add7722bc4f37a53d21d0739873e0421` | 加 1 个源 |
| `scripts/linux/verify_dir1.sh` | 18923 | 410 | `ae94c60a21c819c75a44013b753776c7c15158f119b093d9f44c67663253dc7d` | S5 重指路径 |
| `src/include/replication/tcp_transport.h` | 29936 | 627 | `83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb` | 冻结头（零 diff，备份用于对拍） |

### after 关键 sha256（完整清单见 `_meta/after_files.sha256`）

| 仓库相对路径 | 行数 | sha256 |
|---|---:|---|
| `src/replication/tcp_transport.cpp` | 1712 | `84d3ae294b88d733da866e1373ce3c81ecb3fbcc847d31cb2db88d24179bf7c8` |
| `src/replication/wire_codec.cpp`（新） | 876 | `be69690bf4ee5460cc1182022491784c92f7b879223b30e606821023284e7041` |
| `src/replication/wire_codec_internal.h`（新） | 145 | `3e0d57c5eed51b695aa45e5b2c136951ee2c82dee77e28b916a8bed68674f584` |
| `src/replication/CMakeLists.txt` | 105 | `348c52ac3443c0bd51c351b329b05657545b5ab6649d892dfc5255c3e87e6d5a` |
| `scripts/linux/verify_dir1.sh` | 411 | `2ffd42bcd2aca9b03b8b39f45bedaea9ceb60743406c83696a3ac7191ff22421` |
| `src/include/replication/tcp_transport.h` | 627 | `83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb`（与 before 相同） |

---

## 2. 目录结构

```text
artifacts/rollback/P1_S2_20261202/
├── MANIFEST.md                  # 本文件：基线信息 + 回滚手册
├── REPORT.md                    # P1-S2 完成报告（拆分/等价/构建/测试/门禁/行数 token）
├── SHA256SUMS                   # 4 个 before 副本的 sha256（sha256sum -c 校验）
├── FILELIST.tsv                 # path / bytes / mtime / sha256 清单
├── files/                       # 4 个 before 副本（逐字节、只读）
│   ├── src/replication/tcp_transport.cpp
│   ├── src/replication/CMakeLists.txt
│   ├── src/include/replication/tcp_transport.h
│   └── scripts/linux/verify_dir1.sh
└── _meta/
    ├── apply_s2_split.py        # 机械搬移脚本（先断言 before 一致；只搬不改）
    ├── apply_s2_split.log       # 落盘输出（块行号/函数数/using 数/after sha）
    ├── s2_equiv.py              # 等价性证据脚本（E1–E10，52 项）
    ├── collect_state.py         # 落盘后状态采集（行数/token/产物/环境）
    ├── rollback.sh              # 回退脚本（默认 dry-run，--yes 才落盘）
    ├── moved_wire_block.txt     # 被搬走的 wire 块原文（899 行）
    ├── moved_functions.tsv      # 46 个被搬函数的清单（行号/行长/bytes/sha）
    ├── tcp_transport.diff       # before→after 全量 diff（仅该文件）
    ├── cmake.diff               # CMakeLists.txt diff（仅 +3 行）
    ├── verify_dir1.diff         # S5 路径重指 diff（7 行变化）
    ├── after_files.sha256       # after 6 个文件 sha256（5 改/增 + 冻结头）
    ├── after_tcp_transport.sha256 / after_cmake.sha256 / after_verify_dir1.sha256
    └── evidence/                # 构建/测试/门禁/等价性原始日志
        ├── state.txt                        # 改动面 / token 账 / 构建产物 / 环境
        ├── s2_equiv.log                     # 等价性实测输出（RESULT: PASS，52/52）
        ├── token_accounting.txt             # 行数/token 账（s2_equiv 生成）
        ├── function_equivalence.tsv         # 46 个函数逐项（43 纯 wire + 3 帧）等价证据
        ├── build_linux.log                  # WSL 构建（replicationd/raftctl/bustub-replica/replication_protocol_test/tcp_robustness_test）
        ├── build_linux_extra_tests.log      # 追加 3 个 wire 相关测试 target 构建
        ├── build_windows_bustub_replication.log  # Windows `bustub_replication` 编译
        ├── run_replication_protocol_test_linux.log
        ├── run_tcp_robustness_test_linux.log
        ├── run_append_batch_test_linux.log / run_sql_rpc_version_test_linux.log / run_chunked_snapshot_test_linux.log
        ├── verify_dir1_static_after.log     # 门禁 after（S5 PASS；disk 25 既有失败）
        ├── pre_change_verify_dir1_static.log# 门禁 before（与 after 逐字节相同）
        ├── format_check_files.log           # 3 个改动文件 clang-format 干净
        ├── format_ratchet_full.log          # 全量 ratchet（红名单与 S1 相同，无新增）
        ├── check_layers.log                 # 分层检查 PASS
        └── pre_change_binaries_{linux,windows}.sha256
```

---

## 3. 回滚手册

```bash
# 1) 干跑：只打印计划（会先跑 sha256sum -c SHA256SUMS 校验副本）
bash artifacts/rollback/P1_S2_20261202/_meta/rollback.sh

# 2) 真正回退：还原 4 个文件 + 删除 2 个新增文件
bash artifacts/rollback/P1_S2_20261202/_meta/rollback.sh --yes

# 3) 重建（CMake 源列表变化，cmake --build 会自动 reconfigure）
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  replication_protocol_test tcp_robustness_test
./build-linux/test/replication_protocol_test --gtest_brief=1
./build-linux/test/tcp_robustness_test --gtest_brief=1
bash scripts/linux/verify_dir1.sh --static-only
```

回滚后工作区即 P1-S1 结束态：`tcp_transport.cpp` sha256 回到 `b20d5e1d…`、
`CMakeLists.txt` 回到 `a93a5e22…`、`verify_dir1.sh` 回到 `ae94c60a…`、
`tcp_transport.h` 全程 `83e9266e…` 不变。

---

## 4. 与前后阶段的边界

- **前序 S1**（已完成）：平台 socket 原语在 `tcp_internal`（`socket_internal.h` + 2 个平台 `.cpp`）。
  本 S2 的 `tcp_transport.cpp` before 已含 17 行 socket 显式 using；S2 只在同一 using 区**追加**
  48 行 wire 显式 using。
- **本 S2**：wire 常量/帧格式/46 个函数体零改动；`tls_server_thread`（B6/T05）**留在** `tcp_transport.cpp`
  （S3 才搬）；`ReplicaServer` / `TcpTransport` / `SocketHandle` 一行未动（见 `REPORT.md` §5 E10）。
- **后续 S3**（未做）：`ReplicaServer` 服务端拆 `replica_server*.{h,cpp}` + `tls_server_thread`。
  本目录不含 S3 备份/证据。
