#!/usr/bin/env python3
"""P2-4：更新当前态文档中的 legacy replicated_wal 路径/构建口径（历史报告只追加迁移说明）。"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parents[5]


def patch(rel: str, pairs, must_hit=True):
    p = ROOT / rel
    text = p.read_text(encoding="utf-8")
    for old, new in pairs:
        if text.count(old) != 1:
            print(f"[docs] WARN {rel}: pattern count={text.count(old)} for {old[:60]!r}", file=sys.stderr)
            if must_hit and text.count(old) != 1:
                sys.exit(1)
        text = text.replace(old, new)
    p.write_text(text, encoding="utf-8", newline="")
    print(f"[docs] updated {rel}")


# ---- README.md ----
patch("README.md", [
    (
        "| `src/replication/replicated_wal.cpp`（约 1.2k 行） | **legacy harness，不用读**：`[[deprecated]]`、test-only、不在生产库 |",
        "| `src/legacy/replication/replicated_wal.cpp`（约 1.2k 行；P2-4 移入 `legacy/`） | **legacy harness，不用读**：`[[deprecated]]`、test-only、不在生产库；默认构建 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 不编译（legacy job 见 `scripts/linux/ci_legacy.sh`） |",
    ),
])

# ---- HOW_TO_RUN.md 目录树 ----
patch("HOW_TO_RUN.md", [
    (
        "│   ├── replication/         #   复制模块：replicated_wal / tcp_transport / wal_file",
        "│   ├── replication/         #   复制模块（生产）：tcp_transport / raft_* / wal_file\n"
        "│   ├── legacy/replication/  #   P2-4：legacy ReplicatedWal harness（test-only，默认 OFF 不编译）",
    ),
])

# ---- docs/代码阅读地图.md ----
patch("docs/代码阅读地图.md", [
    (
        "`src/replication/replicated_wal.cpp` 是 P4b 退场的 test-only harness（`[[deprecated]]`，编在独立 `bustub_legacy_replication`，不在生产库）",
        "`src/legacy/replication/replicated_wal.cpp`（P2-4 从 `src/replication/` 移入 legacy/）是 P4b 退场的 test-only harness（`[[deprecated]]`，编在独立 `bustub_legacy_replication`，默认构建 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 不编译，不在生产库）",
    ),
    (
        'grep -n "DEPRECATED\\|legacy\\|deprecated" src/replication/replicated_wal.cpp src/include/replication/replicated_wal.h | head',
        'grep -n "DEPRECATED\\|legacy\\|deprecated" src/legacy/replication/replicated_wal.cpp src/include/legacy/replication/replicated_wal.h | head',
    ),
    (
        "5. **`replicated_wal.cpp`（约 1.2k 行）是 legacy，不读**：P4b 已退场——`[[deprecated]]`、编在独立 `bustub_legacy_replication`、只有 `test/recovery` 的 legacy 回归链接它；",
        "5. **`replicated_wal.cpp`（约 1.2k 行）是 legacy，不读**：P4b 已退场、P2-4 移入 `src/legacy/replication/`（默认构建 OFF 不编译）——`[[deprecated]]`、编在独立 `bustub_legacy_replication`、只有 `test/recovery` 的 legacy 回归链接它；",
    ),
    (
        "- **legacy 文件不在主表**：`src/replication/replicated_wal.*` 是 test-only harness",
        "- **legacy 文件不在主表**：`src/legacy/replication/replicated_wal.*`（P2-4 迁移后）是 test-only harness",
    ),
])

# ---- docs/代码文件导读-功能串联.md ----
patch("docs/代码文件导读-功能串联.md", [
    (
        "> 行号以当前仓库为准（函数名是稳定锚点）；文件长度来自 `wc -l`。",
        "> 行号以当前仓库为准（函数名是稳定锚点）；文件长度来自 `wc -l`。\n"
        ">\n"
        "> **P2-4（2026-12-02）路径变更**：legacy `ReplicatedWal` 已从 `src/replication/` 移到\n"
        "> `src/legacy/replication/`（头文件 `src/include/legacy/replication/`），由\n"
        "> `BUSTUB_ENABLE_LEGACY_REPLICATION` 控制（默认 OFF 不编译）。下文涉及它的路径按迁移后\n"
        "> 位置理解；该文其余行数/include 边是 P1 拆分前的历史快照，以当前代码为准。",
    ),
    (
        "│ 核心层：tcp_transport (ReplicaServer + TcpTransport)   replicated_wal (进程内集群 harness)     │",
        "│ 核心层：tcp_transport (ReplicaServer + TcpTransport)   legacy/replication（ReplicatedWal，test-only）│",
    ),
    (
        "replicated_wal.cpp : hard_state, replicated_wal, snapshot_file, tcp_transport,",
        "legacy/replication/replicated_wal.cpp : hard_state, replicated_wal, snapshot_file, tcp_transport,",
    ),
    (
        "replicated_wal.h   : log_store, wal_entry",
        "legacy/replication/replicated_wal.h : log_store, wal_entry",
    ),
    (
        "| 2 | `replicated_wal.cpp/.h` | 1191 | 进程内“整个集群”模拟（leader 心跳/复制/快照/去重） |",
        "| 2 | `legacy/replication/replicated_wal.cpp/.h`（P2-4 迁移；默认 OFF 不编译） | 1191 | 进程内“整个集群”模拟（leader 心跳/复制/快照/去重） |",
    ),
    (
        "### 3.2 `replicated_wal.cpp/.h`（1191 行）——进程内“整个集群”的模拟",
        "### 3.2 `legacy/replication/replicated_wal.cpp/.h`（1191 行；P2-4 移入 legacy/，默认构建不编译）——进程内“整个集群”的模拟",
    ),
    (
        "\nreplicated_wal.cpp\n  ElectLeaderLocked 448",
        "\nlegacy/replication/replicated_wal.cpp\n  ElectLeaderLocked 448",
    ),
])

# ---- docs/bustub-replication-p0-p5-guide-zh.md ----
patch("docs/bustub-replication-p0-p5-guide-zh.md", [
    (
        "`ReplicatedWal::AppendInternal`（`replicated_wal.cpp:1049`）",
        "`ReplicatedWal::AppendInternal`（`src/legacy/replication/replicated_wal.cpp:1049`，P2-4 迁移后路径）",
    ),
    (
        "`src/replication/replicated_wal.cpp:1067-1076`",
        "`src/legacy/replication/replicated_wal.cpp:1067-1076`（P2-4 迁移后路径）",
    ),
    (
        "| 去重 | `replicated_wal.cpp` | `idempotency_test` |",
        "| 去重 | `src/legacy/replication/replicated_wal.cpp`（P2-4 迁移） | `idempotency_test` |",
    ),
])

# ---- docs/代码演进对比-基础replication到当前.md ----
patch("docs/代码演进对比-基础replication到当前.md", [
    (
        "> `replicated_wal.*` 仍保留为测试/demo harness，生产网络路径在 `ReplicaServer + TcpTransport`。",
        "> `replicated_wal.*` 仍保留为测试 harness，生产网络路径在 `ReplicaServer + TcpTransport`；"
        "P2-4 后移入 `src/legacy/replication/`，默认构建 `BUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 不编译"
        "（legacy job 用 `scripts/linux/ci_legacy.sh`）。",
    ),
    (
        "- **`replicated_wal.*` harness**：保留给测试/`replication-demo`，没有删；",
        "- **`replicated_wal.*` harness**：保留给测试，没有删；P2-4 后位于 `src/legacy/replication/`，"
        "默认构建不编译（`BUSTUB_ENABLE_LEGACY_REPLICATION=OFF`）；",
    ),
])

# ---- docs/整合/30_P4b 报告末尾追加 P2-4 后续迁移说明 ----
p30 = ROOT / "docs/整合/30_Phase7_P4b_legacy退场与测试装配迁移.md"
text = p30.read_text(encoding="utf-8")
if "P2-4（2026-12-02）后续迁移" not in text:
    text = text.rstrip("\n") + """

---

## 附：P2-4（2026-12-02）后续迁移

> 本文主体是 P4b（把 legacy 移出生产库、编独立 `bustub_legacy_replication`）的历史记录；
> P2-4（49c §5）在其上又推进了一步，路径与构建面以 P2-4 后为准：

1. **源码迁移**：`src/replication/replicated_wal.cpp` → `src/legacy/replication/replicated_wal.cpp`；
   `src/include/replication/replicated_wal.h` → `src/include/legacy/replication/replicated_wal.h`
   （include 变为 `#include "legacy/replication/replicated_wal.h"`）。
2. **编译开关**：根 `CMakeLists.txt` 新增 `BUSTUB_ENABLE_LEGACY_REPLICATION`（**默认 OFF**）：
   ON 时才构建 `bustub_legacy_replication` 与 8 个 legacy 测试（35 用例）；OFF 时这 8 个 target
   不生成，`LogManager::AttachReplicatedWal` 测试后门整个符号不存在，生产 target 无 legacy 依赖。
3. **CI**：默认 `TARGETS` 66→58（8 个 legacy target 移出快速档）；full 档新增
   `scripts/linux/ci_legacy.sh`（ON，独立 `build-legacy/`）运行 8 target/35 用例；另新增
   `scripts/linux/build_nolegacy_check.sh` 验证 OFF 生产构建与 0 legacy 符号。
4. **回滚点**：`artifacts/rollback/P2_4_20261202/`（31 文件 + `MANIFEST.md`）。
"""
p30.write_text(text, encoding="utf-8", newline="")
print("[docs] appended P2-4 note to docs/整合/30")

print("[docs] all done")
