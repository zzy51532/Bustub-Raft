# P1-S1 基线快照 + 回滚 MANIFEST — `P1_S1_20261202`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：可读性 **P1（49b）S1（平台 socket 层拆分）** 动手前的逐字节只读副本、`SHA256SUMS` /
> `FILELIST.tsv`，以及拆分后的等价性 / 构建 / 测试证据（`_meta/`）。
> **边界**：S1 只做"平台 socket 原语拆文件"：新增 3 个文件 + 改 `tcp_transport.cpp` 的 include/using +
> 改 `src/replication/CMakeLists.txt` 的源列表；**不改行为、不改接口、不改 wire/disk/测试**，
> 公有头 `src/include/replication/tcp_transport.h` **零 diff**；**不做 S2（wire codec）**。
> **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md` §3.3（S1）](../../../../docs/整合/_drafts/49b_readability_p1.md)、
> §3.0（纯移动原则）、§4.8（D3 平台分支白名单）、§5.6（回滚）。
> **前序基线**：[`../P1_S0_20261202/MANIFEST.md`](../P1_S0_20261202/MANIFEST.md)（S0 + S0b 预格式化；
> 本 S1 的 before 即 S0b 的格式化后工作区）。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P1_S1_20261202` |
| 对应阶段 | P1（49b）**S1：平台 socket 层** |
| 创建时间 | 2026-12-02 00:39–01:00（Asia/Shanghai，CST +0800） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 版本控制 | 本仓库**无 `.git`**，回滚完全依赖本目录副本 |
| 备份文件数 | **3 个**（`tcp_transport.cpp` / 复制层 `CMakeLists.txt` / 冻结头 `tcp_transport.h`） |
| 新增文件数 | **3 个**（回退时删除，不需备份：`socket_internal.h` / `socket_posix.cpp` / `socket_win32.cpp`） |
| 校验结果 | 副本自校验 **3/3 OK**（在基线根执行 `sha256sum -c SHA256SUMS`）；`cp -p` 保留原 mtime |
| before 基线 | 格式化后工作区：`tcp_transport.cpp` sha256 `653dcf27…`（= P1-S0b 终态，见 S0 REPORT §8） |
| 目录约定 | 镜像仓库相对路径（`files/src/...`），恢复时按相同相对路径拷回仓库根即可 |

---

## 2. 目录结构

```text
artifacts/rollback/P1_S1_20261202/
├── MANIFEST.md                  # 本文件：基线信息 + 回滚手册
├── REPORT.md                    # P1-S1 完成报告（拆分/等价/构建/测试/行数 token）
├── SHA256SUMS                   # 3 个 before 副本的 sha256（sha256sum -c 校验）
├── FILELIST.tsv                 # path / bytes / mtime / sha256 清单
├── files/                       # 3 个 before 副本（逐字节、只读）
│   ├── src/replication/tcp_transport.cpp
│   ├── src/replication/CMakeLists.txt
│   └── src/include/replication/tcp_transport.h
└── _meta/
    ├── apply_s1_split.py        # 机械搬移脚本（删两块 + 加 include/using；先断言 before 一致）
    ├── s1_equiv.py              # 等价性证据脚本（E1–E10，92 项）
    ├── s1_equiv.log             # 等价性实测输出（RESULT: PASS）
    ├── collect_state.py / collect_state 产物
    ├── classify_results.py / 既有失败辨析产物
    ├── tcp_transport.diff       # before→after 全量 diff（仅该文件）
    ├── moved_include_block.txt  # 被搬走的平台 include 块原文（18 行）
    ├── moved_socket_block.txt   # 被搬走的 socket helpers 区原文（213 行）
    ├── after_files.sha256       # after 状态 6 个文件的 sha256（含 2 个改动 + 3 新增 + 冻结头）
    ├── after_tcp_transport.sha256
    ├── rollback.sh              # 回退脚本（默认 dry-run，--yes 才落盘）
    └── evidence/                # 构建/测试/门禁原始日志
        ├── state.txt                        # 改动面 / token 账 / 二进制 / 环境
        ├── pre_existing_and_results.txt     # 既有失败辨析 + 构建测试汇总
        ├── build_linux.log / build_windows.log
        ├── build_linux_extra_tests.log / build_windows_extra_tests.log
        ├── run_replication_protocol_test_linux.log / …_windows.log
        ├── run_tcp_robustness_test_linux.log / …_windows.log
        ├── run_log_replication_test_linux.log / …_windows.log
        ├── verify_dir1_static.log / verify_phase6_static.log
        ├── check_layers.log / lint_docs.log
        └── format_check_files.log / format_ratchet_full.log
```

---

## 3. 备份文件清单（before = S0b 格式化后工作区）

| 仓库相对路径 | bytes | mtime | sha256 |
|---|---:|---|---|
| `src/replication/tcp_transport.cpp` | 107621 | 2026-12-02 00:21:27 | `653dcf271140c1554602f472a338e5d6a87a9826dbf7d5c0eec02dfc1893ca0d` |
| `src/replication/CMakeLists.txt` | 4027 | 2026-11-29 22:00:21 | `f2258b247d515609c3a4aa3f10159682d07c1bcf43969c7d1627fcbae5458d38` |
| `src/include/replication/tcp_transport.h` | 29936 | 2026-11-30 20:15:30 | `83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb` |

> `SHA256SUMS` 与 `FILELIST.tsv` 由上面 3 个副本生成；`cp -p` 保留 mtime。
> `tcp_transport.h` 在 S1 中**零 diff**：备份它的作用只是"证明未动" + 误改时可一键还原。

### 3.1 本次改动面（after）

| # | 文件 | 动作 | after sha256 |
|---|---|---|---|
| 1 | `src/replication/tcp_transport.cpp` | 删平台 include 块 + 删 socket helpers 区；加 `#include "socket_internal.h"` + 17 行显式 `using` | `b20d5e1d…` |
| 2 | `src/replication/socket_internal.h` | **新增**：声明 / 常量 / RAII（`bustub::replication::tcp_internal`） | `e4cb6bd1…` |
| 3 | `src/replication/socket_posix.cpp` | **新增**：POSIX 实现（8 函数） | `607289f6…` |
| 4 | `src/replication/socket_win32.cpp` | **新增**：winsock2 实现（8 函数） | `c0167048…` |
| 5 | `src/replication/CMakeLists.txt` | 加 `WIN32` 条件选择 `BUSTUB_SOCKET_SOURCES` + 源列表引用（+11 行） | `a93a5e22…` |
| — | `src/include/replication/tcp_transport.h` | **零 diff** | `83e9266e…`（同 before） |

完整 after 哈希见 `_meta/after_files.sha256`。

---

## 4. 回退手册

### 4.1 一键回退（推荐，默认 dry-run）

```bash
# 只打印计划：
bash artifacts/rollback/P1_S1_20261202/_meta/rollback.sh

# 真正回退（校验 SHA256SUMS → 还原 2 个改动文件 → 删除 3 个新增文件）：
bash artifacts/rollback/P1_S1_20261202/_meta/rollback.sh --yes

# 回退后重建（CMake 源列表变了，cmake --build 会自动 reconfigure）：
cmake --build build-linux -j16 --target replicationd raftctl bustub-replica replication_protocol_test
./build-linux/test/replication_protocol_test --gtest_brief=1
```

### 4.2 手工等价步骤

```bash
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
ROLL=$ROOT/artifacts/rollback/P1_S1_20261202

# ① 校验副本
( cd "$ROLL" && sha256sum -c SHA256SUMS )      # 期望 3/3 OK

# ② 还原改动文件（cp -p 保留 mtime）
cp -p "$ROLL/files/src/replication/tcp_transport.cpp"          "$ROOT/src/replication/tcp_transport.cpp"
cp -p "$ROLL/files/src/replication/CMakeLists.txt"            "$ROOT/src/replication/CMakeLists.txt"
cp -p "$ROLL/files/src/include/replication/tcp_transport.h"   "$ROOT/src/include/replication/tcp_transport.h"

# ③ 删除新增文件
rm -f "$ROOT/src/replication/socket_internal.h"
rm -f "$ROOT/src/replication/socket_posix.cpp"
rm -f "$ROOT/src/replication/socket_win32.cpp"

# ④ 重建 + 跑测试（见 4.1）
```

回退完成判据：`tcp_transport.cpp` sha256 == `653dcf27…`、`CMakeLists.txt` sha256 == `f2258b24…`、
3 个新增文件不存在、`replication_protocol_test` 仍 10/10 PASS。

---

## 5. 证据索引（`_meta/`）

| 证据 | 位置 | 结论 |
|---|---|---|
| 等价性（token / 函数体 / 调用点） | `_meta/s1_equiv.py` + `s1_equiv.log` | **92/92 PASS**（E1–E10；8 函数 × 2 平台函数体 token+文本等价） |
| before→after diff | `_meta/tcp_transport.diff` | 只有"删 include 块 / 删 socket 区 / 加 include+using" |
| 被搬走原文 | `moved_include_block.txt` / `moved_socket_block.txt` | 与 3 个新文件一一对应 |
| 行数/token/二进制/环境 | `evidence/state.txt` | 2774→2561 行；18947→17650 tokens；3 新文件 325 行/1565 tokens |
| 构建/测试原始日志 | `evidence/build_*.log`、`evidence/run_*.log` | Linux/Windows 均 rc=0；测试见 REPORT §5 |
| 静态门禁 | `evidence/verify_*_static.log`、`check_layers.log`、`lint_docs.log` | 仅既有 disk-25 失败；layer/docs PASS |
| format | `evidence/format_check_files.log` / `format_ratchet_full.log` | 本次 4 文件 rc=0 clean；全量红 14 个与 S0b 终态一致、无新增 |
| 既有失败辨析 | `evidence/pre_existing_and_results.txt` | `sql_state_machine.cpp` 漂移来自并行 P0（49a），非 P1-S1 |

---

## 6. 与 49b 文档的差异说明

| 项 | 49b 文档 | 本次实际 | 说明 |
|---|---|---|---|
| socket 区行号 | 57–271 | **59–271**（另 include 块 36–53） | 57–58 是 `namespace {` 与其后空行，保留；格式化后行号以 S0b 工作区为准 |
| `using` 行数 | "约 10 行" | **17 行** | 实际需要 17 个裸符号（`Socket`/`kInvalidSocket`/8 函数/5 常量/RAII/`SetNoDelay`）；显式 using 而非 `using namespace`（49b §4.8 R3） |
| `SetNoDelay` 位置 | 白名单允许 "socket_internal.h 的 `inline SetNoDelay`"（§4.8） | 按白名单放头文件 inline | 两平台函数体文本相同，放头避免复制一份 |
| `BUSTUB_SOCKET_SOURCES` | 49b §3.3 要求 | `if (WIN32) … socket_win32.cpp else … socket_posix.cpp` | 只参与当前平台编译；Linux 只编 posix，Windows 只编 win32 |
| S2（wire codec） | 下一步 | **未做**（按任务边界） | `tcp_transport.cpp` 仍是 wire/ReplicaServer 主 TU |

---

## 7. 校验状态

| 检查 | 结果 |
|---|---|
| `sha256sum -c SHA256SUMS`（3 个副本） | **3/3 OK** |
| before 副本 == S0b 格式化后工作区 | OK（sha256 `653dcf27…`，见 `s1_equiv.log` E1a） |
| `tcp_transport.h` 零 diff | OK（sha256 前后相同 `83e9266e…`） |
| 回退目标可还原 | `rollback.sh` 默认 dry-run 已覆盖全部 5 个文件动作；未执行 `--yes` |

**报告生成时间**：2026-12-02 01:00（Asia/Shanghai）；**P1-S2 未开始**。
