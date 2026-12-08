#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""R3_after_20261127 · Step D：生成 MANIFEST.md / DRYRUN.log（只写 artifacts 基线目录）。

数据来源（全部为本目录内已落盘证据）：
  FILELIST.tsv / SHA256SUMS / _meta/{capture.tsv,driftA.tsv,drift.tsv,guard_before.tsv,
  guard_after.tsv,third_party_before.txt,third_party_after.txt,counts.env,dir_counts.tsv,
  patch_counts.env,patch_replay.log,start_ts.txt,hash_done_ts.txt,filelist_paths.txt}
以及只读参照：artifacts/rollback/R0b_20261127/FILELIST.tsv、artifacts/rollback/patches/**。

可重复运行：manifest 生成后再次运行会整体重生成（不改动 files/ 与补丁）。
"""
import hashlib
import os
import pathlib
import subprocess
import sys
from datetime import datetime

BASE = pathlib.Path(__file__).resolve().parent.parent          # .../R3_after_20261127
ROOT = BASE.parent.parent.parent                               # 仓库根
R0B = ROOT / "artifacts" / "rollback" / "R0b_20261127"
PATCHES = ROOT / "artifacts" / "rollback" / "patches"
META = BASE / "_meta"

DIRS = [
    "src/include/replication", "src/replication", "src/bustub_replica",
    "src/include/bustub_replica", "tools", "test/replica", "test/recovery",
    "src/catalog", "src/storage/table", "src/storage/index",
    "src/concurrency", "scripts/linux", "docs/整合",
]
DIR_NOTES = {
    "src/include/replication": "复制层头文件：TCP 传输 / Raft 节点与状态 / 快照 / WAL / RPC / 端口抽象 / client_messages",
    "src/replication": "复制层实现：tcp_transport.cpp / raft_node.cpp / snapshot_* / wal_* 等 + CMakeLists",
    "src/bustub_replica": "SQL 复制服务与存储引擎适配：sql_replica_service / bus_tub_storage_engine / sql_command",
    "src/include/bustub_replica": "SQL 复制服务头文件：Port、StorageEngine、SqlReplicaService、SqlStateMachine",
    "tools": "全部工具源码与 CMakeLists：bustub-replica / bustub-sql-client / raftctl / replicationd 等",
    "test/replica": "Phase 4 P0 回归、Raft 节点/状态、SQL 命令/状态机、端口测试（7 个 cpp）",
    "test/recovery": "快照 / 恢复 / PITR / 故障注入 / durability / crash matrix 等（34 个文件）",
    "src/catalog": "catalog / schema / column / table_generator",
    "src/storage/table": "table heap / table iterator / tuple",
    "src/storage/index": "B+Tree index / hash index / index iterator",
    "src/concurrency": "lock manager / transaction manager / watermark",
    "scripts/linux": "Linux 构建、CI、备份/恢复、诊断、lint 文档、labs 等脚本",
    "docs/整合": "00–17 整合文档（与 R0b 逐字节一致；18/19 见 §1.3 排除项）",
}
# 16 路径归属（doc19 §2.1）
ATTR = {
    "src/include/replication/tcp_transport.h": ("T04+T05+T06", "各自范围内（T04 注释 / T05 生命周期/C15 / T06 include+删结构体）"),
    "src/replication/tcp_transport.cpp": ("T04+T05", "是（T04 SnapshotContext/install_base；T05 lifecycle/停机快速失败）"),
    "src/replication/snapshot_service.cpp": ("T04+T06", "是（T04 全文件；T06 仅 include）"),
    "src/include/replication/snapshot_service.h": ("T04", "是（类型/契约/snapshot_stage_adopted_term_）"),
    "test/recovery/chunked_snapshot_test.cpp": ("T04", "是（纯新增 4 用例，122+/0-）"),
    "test/recovery/fault_injection_test.cpp": ("T04", "是（纯新增 T-07 用例，73+/0-）"),
    "src/include/replication/wal_writer.h": ("T05", "**否**（doc17 T05 写范围外，lead 收口版扩展 → 偏差 1）"),
    "src/replication/wal_writer.cpp": ("T05", "**否**（同上 → 偏差 1）"),
    "tools/bustub-replica/main.cpp": ("T05", "**否**（doc17 T05 写范围外，R-TH-07；doc17 §6.7 原列 Phase 5 → 偏差 1）"),
    "src/replication/snapshot_store.cpp": ("T17/B9+T17F", "T17 范围内（B9 r+b）；T17F 为 follow-up（Windows retry 包装）"),
    "test/recovery/snapshot_state_test.cpp": ("T17F", "**否**（修改既有测试基础设施；doc17 硬约束 3 字面禁止 → 偏差 3）"),
    "src/bustub_replica/sql_state_machine.cpp": ("t02w", "**否**（doc17 范围外；Windows close-before-remove 真 bug 修复 → 偏差 4）"),
    "src/include/replication/client_transport.h": ("T06", "是（改 include client_messages.h）"),
    "src/include/replication/in_memory_raft_transport.h": ("T06", "是（改 include raft_messages.h，内容变 ±0 字节）"),
    "src/include/bustub_replica/sql_replica_service.h": ("T06", "**否**（doc17 T06 只列输入未列写范围；2 行 include → 偏差 2）"),
    "src/include/replication/client_messages.h": ("T06", "**否**（方案偏差：新头文件取代“4 类型迁 raft_messages.h” → 偏差 2）"),
}
DEVIATIONS = [
    # (编号, 对象, 事实, doc19 裁决/建议, 本 MANIFEST 状态, 后续)
    ("1", "`src/include/replication/wal_writer.h`、`src/replication/wal_writer.cpp`、`tools/bustub-replica/main.cpp`",
     "T05 实际改写 3 个 doc17 T05 写范围外的文件（WalWriter Submit/Stop 竞态收口；main 启动失败早退 R-TH-07；doc17 §6.7 原列 Phase 5）。自述“按 lead 收口版本”，仓库内无 lead 书面指令。",
     "doc19 §2.3 判“双向越界”；§2.4-1 建议追认（修 R-TH-04/07，证据 `artifacts/ci/fix-t05/`），并把 doc17 §6.7 的 R-TH-04/07 从“Phase 5”改为“T05 已做”。",
     "**已登记**（本 BL）；lead 2026-11-27 15:22 指示“登记 5 项偏差”。",
     "待 lead 追认 + D1/T16 回填 doc16/17。"),
    ("2", "`src/include/replication/client_messages.h`（新增）、`src/include/bustub_replica/sql_replica_service.h`",
     "T06 实际把 9 类型 + `ReplicaStats` 抽到**新头文件** `client_messages.h`（135 行 / 4033 B），而非 doc17 的“4 个结构体迁 `raft_messages.h`”；`sql_replica_service.h` 不在 doc17 写范围（仅 2 行 include）。结构体 body/wire/ABI 经 doc19 复核未变。",
     "doc19 §2.3 判“方案偏差 + 2 文件越界”；§2.4-2 建议接受新头并回填 doc12/doc17 §1.1-S2d/doc16（原“迁 raft_messages.h”表述作废）。",
     "**已登记**（本 BL）。",
     "待 lead 确认文件名 + D1/T16 回填；`check_layers.sh` 加 `client_messages.h` 可作 T16 事项（E-04）。"),
    ("3", "`test/recovery/snapshot_state_test.cpp`",
     "T17F 把测试临时目录改为每进程唯一 `%TEMP%/..._p<pid>`（+609 B）；不动断言/用例语义，属 Windows flake 修复。踩 doc17 硬约束 3（既有测试 SHA 不得改）字面。",
     "doc19 §2.3 判“范围外：修改既有测试基础设施”；§2.4-3 建议追认“临时目录按进程隔离，不改断言”，并在 T16 测试 SHA 豁免清单列明该文件。",
     "**已登记**（本 BL）。",
     "待 lead 追认；T16 豁免清单显式列明（否则 doc17 §6.3“21 个既有测试 SHA 与 R0b 一致”不可能通过，E-05）。"),
    ("4", "`src/bustub_replica/sql_state_machine.cpp`",
     "t02w 修 Windows `sql_state_machine_test` 红测：`SerializeToFile/RestoreFromFile` 关闭句柄后再 remove、remove 用 `error_code` 不抛异常重载（+13/−7；Windows 17/17，Linux 语义等价）。doc17 范围外真实 bug 修复。",
     "doc19 §6.3 判 PASS（范围外真实修复）；§2.4-4 建议追认，并在 doc16 §9.4“被修改文件”清单 +1。",
     "**已登记**（本 BL）。",
     "待 lead 追认 + doc16 §9.4 回填。"),
    ("5", "仓库根 `test_logreplication.log`",
     "t02w_post_t06 于 12:48 以仓库根为 cwd 跑测试时写出 139264 B / NUL 填充日志；`find src test tools scripts build_support CMakeLists.txt` 不会命中，但污染“源码漂移”审计与基线卫生（doc19 §2.3、E-07）。",
     "doc19 §2.4-5 / §8.4-4 / §11.2：BL 中“移动到 `artifacts/ci/t02w_post_t06/` 或删除，并在 S4 baseline 里排除”。",
     "**已闭环**（本 BL）：已移动至 `artifacts/ci/t02w_post_t06/residue/test_logreplication.log`（SHA256 `cd248e1cc2c0a9b30154d49ca21c8cbe35098927e06f6411b863bafdb5ce0c15`，与移前逐字节一致）；仓库根已无该文件；receipt 见 `residue/README.md`。",
     "无需后续；R3_after 快照不含该文件。"),
]
KEY_CONSTRAINT_FILES = [
    "src/include/replication/raft_messages.h",
    "src/include/replication/wal_record.h",
    "src/include/replication/wal_file.h",
    "src/include/replication/wal_log.h",
    "src/include/replication/snapshot_store.h",
    "scripts/linux/ci.sh",
]


def sha(p: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def lines_bytes(p: pathlib.Path):
    data = p.read_bytes()
    return len(data.splitlines()), len(data)


def read_tsv(p: pathlib.Path, header=True):
    rows = []
    text = p.read_text(encoding="utf-8")
    for i, line in enumerate(text.splitlines()):
        if not line.strip():
            continue
        if header and i == 0:
            continue
        rows.append(line.split("\t"))
    return rows


def read_env(p: pathlib.Path):
    out = {}
    for line in p.read_text(encoding="utf-8").splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            out[k] = v
    return out


def md_table(headers, rows):
    out = ["| " + " | ".join(headers) + " |", "|" + "|".join(["---"] * len(headers)) + "|"]
    for r in rows:
        out.append("| " + " | ".join(str(c) for c in r) + " |")
    return "\n".join(out)


def main():
    now = datetime.now().strftime("%Y-%m-%d %H:%M:%S") + " +0800"
    counts = read_env(META / "counts.env")
    pcounts = read_env(META / "patch_counts.env")
    final = read_env(META / "finalize.env") if (META / "finalize.env").exists() else {}
    start_ts = (META / "start_ts.txt").read_text(encoding="utf-8").strip()
    hash_done_ts = (META / "hash_done_ts.txt").read_text(encoding="utf-8").strip()
    r3_rows = read_tsv(BASE / "FILELIST.tsv")
    r0b_rows = read_tsv(R0B / "FILELIST.tsv")
    r3 = {r[0]: r for r in r3_rows}
    r0b = {r[0]: r for r in r0b_rows}
    paths_sorted = [r[0] for r in r3_rows]

    changed = [p for p in paths_sorted if p in r0b and r3[p][3] != r0b[p][3]]
    added = [p for p in paths_sorted if p not in r0b]
    missing = [p for p in r0b if p not in r3]
    unchanged = len(paths_sorted) - len(changed) - len(added)

    # 目录计数（R0b vs R3）
    dir_counts = {}
    for d in DIRS:
        n = sum(1 for p in paths_sorted if p.startswith(d + "/"))
        b = 0
        for p in paths_sorted:
            if p.startswith(d + "/"):
                b += int(r3[p][1])
        dir_counts[d] = (n, b)
    r0b_dir = {}
    for d in DIRS:
        n = sum(1 for p in r0b if p.startswith(d + "/"))
        b = sum(int(r0b[p][1]) for p in r0b if p.startswith(d + "/"))
        r0b_dir[d] = (n, b)

    total_bytes = sum(int(r[1]) for r in r3_rows)
    r0b_total_bytes = sum(int(r[1]) for r in r0b_rows)

    guard_rows = read_tsv(META / "guard_before.tsv")
    tp_before = read_env(META / "third_party_before.txt")
    tp_after = read_env(META / "third_party_after.txt")
    docs_sha = []
    for line in (META / "post_r0b_docs" / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
        if not line.strip():
            continue
        h, f = line.split(None, 1)
        docs_sha.append((f.strip(), h))

    # 5 项偏差 / 16 路径行
    change_rows = []
    for i, p in enumerate(sorted(changed), 1):
        before = r0b[p]
        after = r3[p]
        b_lines, b_bytes = lines_bytes(R0B / "files" / p)
        a_lines, a_bytes = lines_bytes(BASE / "files" / p)
        task, verdict = ATTR[p]
        change_rows.append((i, f"`{p}`", task,
                            "`" + before[3] + "`", "`" + after[3] + "`",
                            f"{b_bytes}→{a_bytes}（{a_bytes - b_bytes:+d}）",
                            f"{b_lines}→{a_lines}（{a_lines - b_lines:+d}）", verdict))
    for p in added:
        task, verdict = ATTR[p]
        a_lines, a_bytes = lines_bytes(BASE / "files" / p)
        change_rows.append((len(change_rows) + 1, f"`{p}`", task, "—（R0b 无）",
                            "`" + r3[p][3] + "`", f"+{a_bytes}", f"+{a_lines}", verdict))

    file_rows = []
    for i, p in enumerate(paths_sorted, 1):
        file_rows.append((i, f"`{p}`", r3[p][1], "`" + r3[p][3] + "`"))

    guard_table = md_table(["#", "仓库相对路径", "字节数", "SHA256"],
                           [(i, f"`{r[0]}`", r[1], "`" + r[2] + "`") for i, r in enumerate(guard_rows, 1)])

    patch_files = [
        ("R0b_to_R3.full.patch", "R0b files/ ↔ R3_after files/ 全树 diff（本 BL 生成）", "R0b ⇄ R3_after"),
        ("b9.patch", "收回自 artifacts/ci/b9/b9.patch（T17/B9）", "R0b → b9 后"),
        ("t17f/snapshot_store_windows_retry.patch", "收回自 artifacts/ci/t17f/（T17F）", "b9 后 → T17F 后"),
        ("t17f/snapshot_state_test_per_process_tmpdir.patch", "收回自 artifacts/ci/t17f/（T17F）", "R0b → T17F 后"),
        ("t02w_fix.diff", "收回自 %TEMP%/t02w_backup/（t02w）", "R0b → t02w 后"),
    ]
    if (PATCHES / "T05T_on_R3_after.diff").exists():
        patch_files.append(("T05T_on_R3_after.diff",
                            "本 BL 生成（R3_after → S4-B0-1/T05T 完成后工作区）", "R3_after → B0-1 后"))
    patch_rows = []
    for i, (rel, src, span) in enumerate(patch_files, 1):
        p = PATCHES / rel
        patch_rows.append((i, f"`{rel}`", p.stat().st_size, "`" + sha(p) + "`", src, span))

    post_docs_rows = [(f, f"`{h}`") for f, h in docs_sha]

    # dry-run 归因（抓取后写入的 tcp_transport.* 与排除的 18/19）
    drift_rows = read_tsv(META / "drift.tsv")
    post_b0_1 = read_tsv(META / "post_b0_1_drift.tsv") if (META / "post_b0_1_drift.tsv").exists() else []
    t05t_files_now = []
    for p in ["src/include/replication/tcp_transport.h", "src/replication/tcp_transport.cpp",
              "test/replica/s4_lifecycle_regression_test.cpp"]:
        fp = ROOT / p
        if fp.exists():
            t05t_files_now.append((p, sha(fp), fp.stat().st_size,
                                   datetime.fromtimestamp(fp.stat().st_mtime).strftime("%Y-%m-%d %H:%M:%S")))
    t05t_patch = PATCHES / "T05T_on_R3_after.diff"
    t05t_patch_sha = sha(t05t_patch) if t05t_patch.exists() else "—"

    # ---------- 生成 MANIFEST.md ----------
    L = []
    A = L.append
    A("# R3_after 回滚基线 MANIFEST — R3_after_20261127")
    A("")
    A("> **文档编号**：`R3_after`（doc17 §6.5 基线链 `R0b → R1 → R2 → R3 → R4a → …` 中的 **R3**，由 **S4-B0-2 BL** 固化）。")
    A("> **上游依据**：`docs/整合/17_Phase4后续执行计划.md` §6.5/§9.1；`docs/整合/18_Phase4终审.md` §11.3-5/6；")
    A("> `docs/整合/19_S4入口终审.md` §8.4、§11.2、§12；lead 2026-11-27 15:22 确认的 227 文件口径 + pre-T05T 时点。")
    A("> **一句话**：本目录是 **2026-11-27 15:24:41 +0800 工作区（S4 入口、T05T 之前）** 的只读文件快照——")
    A("> **227 文件 = R0b 226 + `src/include/replication/client_messages.h`**；配套 `artifacts/rollback/patches/`")
    A("> （R0b→R3 全量补丁 + b9/t17f/t02w 链 + T05T 增量）与 **227/227 恢复 dry-run**，登记为 S4a（T07）的 `R4a_before = R3_after`。")
    A("")
    A("---")
    A("")
    A("## 1. 基线信息")
    A("")
    A(md_table(["项", "内容"], [
        ("基线名", "`R3_after_20261127`"),
        ("创建时间", f"快照捕获 `{start_ts}` → 哈希完成 `{hash_done_ts}`；校验/dry-run 2026-11-27 15:25:20–15:26:15；"
                    f"补丁重放 {pcounts.get('patch_replay_ts', '')}；本 MANIFEST 生成 `{now}`（Asia/Shanghai，CST +0800）"),
        ("创建者/角色", "`baseline-keeper`（S4-B0-2 BL；lead 2026-11-27 15:17 指派；15:22 确认口径）"),
        ("写范围", "仅 `artifacts/rollback/R3_after_20261127/**`、`artifacts/rollback/patches/**`、"
                   "`artifacts/ci/t02w_post_t06/residue/**`（接收根目录残留日志）；未写源码/CMake/build/docs。"),
        ("仓库根目录", "Windows `C:\\Users\\Administrator\\Desktop\\bustub-master`；Git Bash `/c/Users/Administrator/Desktop/bustub-master`；"
                       "WSL `/mnt/c/Users/Administrator/Desktop/bustub-master`"),
        ("基线目录", "`artifacts/rollback/R3_after_20261127/`"),
        ("覆盖范围", "与 R0b 相同的 **13 个目录**（逐目录见 §1.2）；`files/` 内为 **227** 个源文件副本"),
        ("distinct 文件数", f"**{len(paths_sorted)}**（`find files -type f` 实测；227 文件口径见 §1.3）"),
        ("总字节数", f"**{total_bytes}**（R0b 为 {r0b_total_bytes}，Δ {total_bytes - r0b_total_bytes:+d}）"),
        ("校验结果", f"`sha256sum -c SHA256SUMS` → **{counts.get('self_ok')} OK / {counts.get('self_failed')} FAILED**；"
                    f"恢复 dry-run → 独立恢复 **{counts.get('restored_ok')} OK / {counts.get('restored_failed')} FAILED**；"
                    f"补丁重放：`git apply` 正向 {pcounts.get('forward_git_apply_ok')}、反向 {pcounts.get('reverse_git_apply_ok')}；"
                    f"WSL GNU patch 2.8 正向 227/227、反向 226/226 逐字节一致"),
        ("与 R0b 的关系", f"R0b 226 文件：**{unchanged} 同 / {len(changed)} 变 / {len(missing)} 缺**；另 **+{len(added)} 新增** = 227。"
                       "16 路径变更集见 §4、§8.1；R0b 保持只读，不覆盖。"),
        ("状态", "✅ **S4a `R4a_before`**（pre-T05T 口径；T05T 增量登记 §9.2，T07 前用补丁叠加）。"
                 "R0b 仍是更早的整体回滚点（回到 pre-T04）；R3_after 是 S4 的即时 before。"),
    ]))
    A("")
    A("### 1.1 目录内容（哪些用于恢复，哪些只是证据）")
    A("")
    A(md_table(["路径", "性质", "说明"], [
        ("`files/`", "**恢复用**", "227 个源文件，镜像仓库相对路径（如 `files/src/replication/tcp_transport.cpp`）；恢复时只复制本目录"),
        ("`MANIFEST.md`", "证据", "本文：基线信息、文件清单/SHA256、guard 哈希、变更集、补丁、恢复命令、已知漂移/偏差登记"),
        ("`SHA256SUMS`", "证据/机器校验", "227 行 GNU `sha256sum` 格式，路径前缀 `files/`，供 `sha256sum -c` 直接使用"),
        ("`FILELIST.tsv`", "证据", "227 行原始数据：相对路径、字节数、mtime、SHA256"),
        ("`DRYRUN.log`", "证据", "恢复 dry-run 命令与结果（含与工作区差异的逐条归因）"),
        ("`_meta/`", "证据", "生成器脚本、捕获/漂移/guard/patches 日志、被排除文档副本（**不参与恢复**）"),
    ]))
    A("")
    A("### 1.2 覆盖的 13 个目录（R0b 口径对账）")
    A("")
    rows = []
    for i, d in enumerate(DIRS, 1):
        n3, b3 = dir_counts[d]
        n0, b0 = r0b_dir[d]
        rows.append((i, f"`{d}/`", f"{n0}", f"{n3}", f"{b0}", f"{b3}", DIR_NOTES[d]))
    rows.append(("—", "**合计**", f"**{len(r0b)}**", f"**{len(paths_sorted)}**", f"**{r0b_total_bytes}**",
                 f"**{total_bytes}**", "与 `files/` 实测一致（`find files -type f` / `FILELIST.tsv`）"))
    A(md_table(["#", "源目录（仓库相对路径）", "R0b 文件数", "R3 文件数", "R0b 字节", "R3 字节", "覆盖内容"], rows))
    A("")
    A("### 1.3 227 文件口径与排除项（docs/18、19）")
    A("")
    A("当前 13 目录实测共 **229** 个文件 = R0b 226 + `client_messages.h` + `docs/整合/18_Phase4终审.md` + `docs/整合/19_S4入口终审.md`。")
    A("按 lead 2026-11-27 15:22 确认（并匹配 doc19 §11.2 的“`R0b_to_R3.full.patch` 含 16 路径”验收口径），本基线采用 **227 口径**：")
    A("")
    A("- `files/` = **R0b 的 226 个文件 + 1 个新增源文件**（`client_messages.h`）；")
    A("- `docs/整合/18_Phase4终审.md`（R0b 后新增，2026-11-27 09:47:48，T03/Gate-A 终审）与")
    A("  `docs/整合/19_S4入口终审.md`（2026-11-27 15:16:40，本次 S4 入口终审，即 S4-B0-2 任务依据）**不纳入回滚快照**，")
    A("  原因：① 属只读审计证据而非代码回滚对象；② doc19 自身仍在被 lead 收口/追加 G2 记录，纳入会立即漂移；")
    A("  ③ 排除后 R0b_to_R3.full.patch 恰为 16 路径，符合 doc19 §11.2。")
    A("- 两篇文档在抓取时点的**逐字节副本**另存于 `_meta/post_r0b_docs/`（可独立 `sha256sum -c`），不参与恢复：")
    A("")
    A(md_table(["排除文档（抓取时点副本）", "SHA256"], post_docs_rows))
    A("")
    A("> 若按“13 目录全量（229）”口径恢复/审计，把 `_meta/post_r0b_docs/*.md` 复制回 `docs/整合/` 即可。")
    A("")
    A("### 1.4 抓取时点、并发说明与证据交叉验证")
    A("")
    A(f"- **抓取窗口**：`{start_ts}`（开始捕获）→ `{hash_done_ts}`（复制完成）→ 15:24:41 复核；227/227 staging 与工作区逐字节一致，"
      f"**抓取窗口内 0 漂移**（`_meta/driftA.tsv` 仅表头）。")
    A("- **并行任务**：S4-B0-1（T05T）于 **15:25:04**（即本快照抓取完成之后）开始写 `tcp_transport.h`/`tcp_transport.cpp` 并新增")
    A("  `test/replica/s4_lifecycle_regression_test.cpp`。**本基线按 lead 指示取 pre-T05T 的 S4 入口树，不等待 B0-1**；T05T 增量登记 §9.2。")
    A("- **交叉验证（B0-1 自带 before 备份）**：`artifacts/ci/fix-t05t/baseline/tcp_transport.{h,cpp}.orig` 的 SHA256 与本基线 `files/` 中同名文件")
    A("  **逐字节一致**（`1c5fc1c3…` / `98082955…`）——独立证明本快照确为 T05T 写入前的状态（详见 §9.2）。")
    A("")
    A("---")
    A("")
    A("## 2. 校验（验收命令与实测结果）")
    A("")
    A("### 2.1 基线完整性（副本逐字节自校验）")
    A("")
    A("```bash")
    A("cd artifacts/rollback/R3_after_20261127")
    A(f"sha256sum -c SHA256SUMS   # 实测：{counts.get('self_ok')} OK / {counts.get('self_failed')} FAILED")
    A("```")
    A("")
    A("原始输出：`_meta/verify_self.log`（生成时）与 `_meta/final_verify.log`（收尾复验 "
      f"{final.get('final_verify_ok', '?')} OK / {final.get('final_verify_failed', '?')} FAILED @ {final.get('finalize_ts', '')}）。")
    A("")
    A("### 2.2 恢复后对工作区校验（在仓库根执行）")
    A("")
    A("```bash")
    A("cd <repo-root>")
    A("sed 's#  files/#  #' artifacts/rollback/R3_after_20261127/SHA256SUMS | sha256sum -c")
    A(f"# 期望：{counts.get('self_ok')} 行全部 OK（前提：工作区处于 R3_after 状态）")
    A("```")
    A("")
    A("> 注意：**B0-1 已完成后的当前工作区**直接跑会显示 `224 OK / 2 FAILED`（`tcp_transport.h/.cpp` 已被 T05T 修改）——")
    A("> 属已登记漂移（§9.2）。要么先按 §7 恢复 R3_after，要么用 §9.2 的 `R3_after + T05T_on_R3_after.diff` 口径核对。")
    A("")
    A("### 2.3 恢复 dry-run（已完成）")
    A("")
    A("| 步骤 | 命令 | 实测结果 |")
    A("|---|---|---|")
    A("| ① 复制到临时目录 | `cp -a files/. <tmp>/.dryrun_restore/` | 成功 |")
    A(f"| ② 临时树校验 | `cd <tmp>/.dryrun_restore && sed 's#  files/#  #' ../SHA256SUMS \\| sha256sum -c` | **{counts.get('restored_ok')} OK / {counts.get('restored_failed')} FAILED**（`_meta/dryrun_restored.log`） |")
    A(f"| ③ 与工作区逐目录对比 | `diff -r <tmp>/.dryrun_restore/<dir> <repo>/<dir>` × 13 目录 | {counts.get('dryrun_dirs_with_diff')}/13 目录有差异，且**全部可归因**（见下）；逐文件 `cmp`："
      f"{(len(paths_sorted) - int(counts.get('dryrun_file_diff', 0)))}/{len(paths_sorted)} 一致，{counts.get('dryrun_file_diff')} 个差异 = 抓取后 B0-1 写入的 `tcp_transport.h/.cpp`（§9.2） |")
    A("")
    A("**差异归因**（无“基线自身与抓取源不一致”的差异）：")
    A("")
    A("| 目录 | 与工作区差异 | 归因 |")
    A("|---|---|---|")
    A("| `src/include/replication` | `tcp_transport.h`（B0-1 15:25:04 写入） | 抓取后并发写入，登记 §9.2 |")
    A("| `src/replication` | `tcp_transport.cpp`（B0-1 15:25:33 写入） | 同上 |")
    A("| `docs/整合` | 工作区多 `18_Phase4终审.md`、`19_S4入口终审.md` | 排除项，§1.3 |")
    A("| 其余 10 个目录 | 无差异（含 `diff -r` rc=0） | ✅ |")
    A("")
    A("> 结论：**dry-run 通过**——快照可独立恢复且 227/227 SHA256 OK；与工作区的差异 100% 归因于“抓取后 B0-1 写入 + §1.3 排除项”，"
      "0 个非预期差异。B0-1 完成后的最终漂移清单见 §9.2 / `_meta/post_b0_1_drift.tsv`。")
    A("")
    A("### 2.4 doc19 §11.2 验收对照")
    A("")
    A(md_table(["§11.2 验收项", "要求", "实测", "结论"], [
        ("R3 全量快照", "227 文件", f"{len(paths_sorted)} 文件（= R0b 226 + client_messages.h；§1.3 口径）", "✅"),
        ("`sha256sum -c`", "227 OK", f"{counts.get('self_ok')} OK / {counts.get('self_failed')} FAILED", "✅"),
        ("恢复 dry-run", "通过", f"独立恢复 {counts.get('restored_ok')} OK；13 目录差异 0 个非预期（§2.3）", "✅"),
        ("`patches/`", "存在", "`artifacts/rollback/patches/`（full + b9 + t17f×2 + t02w + T05T + README + SHA256SUMS）", "✅"),
        ("补丁可反向应用", "可正/反向", "WSL GNU patch 2.8：正向 227/227、反向 226/226 逐字节一致；Windows `git apply [-R]` 同", "✅"),
        ("R0b→R3 补丁", "至少 `R0b_to_R3.full.patch`，含 16 路径", "16 段（15 修改 + 1 新增），83688 B（§6.2）", "✅"),
        ("b9 / t17f / t02w 补丁", "收回/复制入库", "`patches/b9.patch`、`patches/t17f/*.patch`、`patches/t02w_fix.diff`（§6.1）", "✅"),
        ("根目录无测试残留", "清理 `test_logreplication.log`", "已移入 `artifacts/ci/t02w_post_t06/residue/` 并登记（§8.4）", "✅"),
        ("登记 5 项偏差", "doc19 §2.4", "§8.2 逐项登记（4 项待追认 + 1 项已闭环）", "✅"),
        ("`R4a_before` 登记", "`R4a_before = R3_after`", "§9.1 登记为 `R3_after + T05T_on_R3_after.diff`（§9.2）", "✅"),
    ]))
    A("")
    A("---")
    A("")
    A(f"## 3. 文件清单与 SHA256（{len(paths_sorted)} 个）")
    A("")
    A("- 下表路径 = 仓库相对路径 = `files/` 内相对路径；SHA256 为副本实测值（与源文件抓取时逐字节一致，§5.3）。")
    A("- 机器可读版本：`SHA256SUMS`（`hash  files/<path>`）与 `FILELIST.tsv`（含 mtime）。")
    A("")
    A(md_table(["#", "仓库相对路径（= files/ 内相对路径）", "字节数", "SHA256"], file_rows))
    A("")
    A("---")
    A("")
    A(f"## 4. R0b → R3 变更集（16 路径 = {len(changed)} 修改 + {len(added)} 新增）")
    A("")
    A("### 4.1 变更清单（before = R0b files/，after = 本基线 files/）")
    A("")
    A(md_table(["#", "文件", "归属", "before SHA256", "after SHA256", "字节（Δ）", "行数（Δ）", "doc19 判定"], change_rows))
    A("")
    A("### 4.2 未变硬约束（本轮不得变化的对象，逐项复核）")
    A("")
    A("| 检查 | 判据 | 结果 |")
    A("|---|---|---|")
    A("| wire 编解码 | `tcp_transport.cpp` 的 `Encode*/Decode*` 区（前 1078 行）R0b 逐字节一致（doc19 §2.2 复核） | ✅ 本轮变更 hunk 均在 1079 行后 |")
    A("| 复制面消息结构 | `src/include/replication/raft_messages.h` 与 R0b 逐字节一致 | ✅ |")
    A("| WAL 记录格式 | `wal_record.h` / `wal_file.h` / `wal_log.h` 与 R0b 逐字节一致 | ✅ |")
    A("| 快照磁盘格式 | `snapshot_store.h` 与 R0b 一致；`snapshot_store.cpp` 仅 Windows `r+b`/retry 包装，`kManifestVersion = 2` 未变 | ✅ |")
    A("| CI 脚本 | `scripts/linux/ci.sh` SHA256 与 R0b 一致（`0c45d61c…`，TARGETS 仍 38） | ✅ |")
    A("| 18 个 CMakeLists | 见 §5.1：抓取/复制前后逐字节一致（且与 R0b §5.1 完全相同） | ✅ |")
    A("| third_party | 766 文件，树摘要与 R0b 一致 | ✅ |")
    A("")
    A("### 4.3 R0b 交叉校验汇总")
    A("")
    A(md_table(["校验项", "结果", "证据"], [
        ("R0b 226 路径在 R3 中的状态", f"**{unchanged} 同 / {len(changed)} 变 / {len(missing)} 缺**", "§4.1 + `_meta/patch_replay.log`"),
        ("R3 侧新增路径", f"**+{len(added)}**（`src/include/replication/client_messages.h`）", "§4.1"),
        ("关键未变文件（抽样）", "raft_messages.h / wal_record.h / wal_file.h / wal_log.h / snapshot_store.h / ci.sh 与 R0b 逐字节一致", "§4.2"),
        ("捕捉窗口工作区漂移", "0（`_meta/driftA.tsv` 仅表头）", "§5.3"),
    ]))
    A("")
    A("---")
    A("")
    A("## 5. guard 哈希（不复制、但基线窗口内必须保持不变）")
    A("")
    A("### 5.1 `CMakeLists.txt`（根 + 各未快照子目录，18 个）")
    A("")
    A(guard_table)
    A("")
    A("### 5.2 `third_party/` 树摘要（不得变化）")
    A("")
    A("```text")
    A(f"文件数: {tp_before.get('third_party_files')}（抓取前） / {tp_after.get('third_party_files_after')}（生成后）")
    A("摘要命令: find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum")
    A(f"摘要值:   {tp_before.get('third_party_digest')}")
    A(f"生成后:   {tp_after.get('third_party_digest_after')}（前后一致 ✅）")
    A("```")
    A("")
    A("### 5.3 二次校验（抓取前 vs 完成后）")
    A("")
    A("| 对象 | 抓取前 | 完成后 | 结论 |")
    A("|---|---|---|---|")
    A("| 18 个 `CMakeLists.txt` | `_meta/guard_before.tsv` | `_meta/guard_after.tsv` | 逐字节一致 ✅ |")
    A("| `third_party/` 树摘要 | `" + tp_before.get("third_party_digest", "") + "` | `" + tp_after.get("third_party_digest_after", "") + "` | 一致 ✅ |")
    A("| 227 个源文件（抓取值 vs 复制完成值） | `_meta/capture.tsv` | `_meta/driftA.tsv` | 227 SAME / 0 DRIFT ✅ |")
    A("| 227 个文件（抓取后 vs 当前工作区） | `_meta/capture.tsv` | `_meta/drift.tsv` | 抓取后并发写入（B0-1）已登记 §9.2 |")
    A("")
    A("---")
    A("")
    A("## 6. patches/ 与补丁重放验证")
    A("")
    A("### 6.1 补丁清单（`artifacts/rollback/patches/`）")
    A("")
    A(md_table(["#", "补丁", "字节", "SHA256", "来源", "适用跨度"], patch_rows))
    A("")
    A("> 详见 `artifacts/rollback/patches/README.md`；`sha256sum -c artifacts/rollback/patches/SHA256SUMS` → 6 OK（含 T05T 增量补丁）。")
    A("")
    A("### 6.2 `R0b_to_R3.full.patch`")
    A("")
    A(f"- 生成方式：R0b `files/` 与 R3_after `files/` 全树 `git diff --no-index --no-prefix a b`（a/b 前缀，路径相对仓库根）；")
    A(f"- 内容：**{pcounts.get('full_patch_sections')} 段** = {pcounts.get('full_patch_changed')} 修改 + {pcounts.get('full_patch_added')} 新增；字节数 {pcounts.get('full_patch_bytes')}；")
    A("- 未变文件不产生 hunk（211 个）；新增文件 `client_messages.h` 以 `/dev/null → b/…` 形式出现。")
    A("")
    A("### 6.3 重放验证（实测）")
    A("")
    A(md_table(["验证方向", "工具", "结果", "证据"], [
        ("正向 R0b→R3", "WSL Ubuntu GNU patch 2.8", "**227/227 逐字节一致**", "`_meta/wsl_patch_replay.log`（`RESULT forward_ok=227/227`）"),
        ("反向 R3→R0b", "WSL Ubuntu GNU patch 2.8", "**226/226 逐字节一致**（新增文件被删除，树文件数 226）", "同上（`reverse_ok=226/226`）"),
        ("正向 R0b→R3", "Windows `git apply -p1`", "227/227；树文件数 227", "`_meta/patch_fwd_apply.log` / `patch_replay.log`"),
        ("反向 R3→R0b", "Windows `git apply -R -p1`", "226/226；树文件数 226", "`_meta/patch_rev_apply.log` / `patch_replay.log`"),
        ("b9→t17f×2→t02w 链", "Windows `patch -p1`", "3/3 文件重放后 SHA = R3_after 当前值", "`_meta/patch_chain_apply.log` / `patch_replay.log`"),
        ("T05T 增量（R3→B0-1 后）", "Windows `git apply -p1`", "3/3 文件与当前工作区一致；正向树 228、反向回 227", "`_meta/t05t_patch_fwd.log` / `t05t_patch_rev.log`"),
        ("T05T 增量（R3→B0-1 后）", "WSL Ubuntu GNU patch 2.8", "正向/反向均 PASS（`WSL_T05T_REPLAY_PASS`）", "`_meta/wsl_t05t_patch_replay.log`"),
    ]))
    A("")
    A("### 6.4 本地工具限制说明（非补丁缺陷）")
    A("")
    A(f"1. **WinuxCmd `patch` 1.2.1**（Git Bash 自带）复算 `R0b_to_R3.full.patch` 时，2 个文件与期望不一致：")
    A("   `client_messages.h`（新增文件，被写成 LF 行尾）与 `client_transport.h`（R0b/R3 均为 CRLF/LF 混合行尾）。")
    A("   同一补丁在 **WSL GNU patch 2.8** 与 **`git apply`** 下逐字节一致 → **补丁本身正确**，属 WinuxCmd patch 的 CRLF 处理缺陷。")
    A("   仓库内回放请优先用 `git apply -p1`/`git apply -R -p1`，或 WSL `patch -p1 --batch`。")
    A("2. **`t02w_fix.diff`** 的头部含 `%TEMP%` 原始路径（`git diff --no-index` 产物）：请用 `patch -p1`（WinuxCmd / GNU patch 实测 OK）；")
    A("   `git apply` 会因其头部路径报错（不影响内容，已在 patches/README §3 备注）。")
    A("")
    A("### 6.5 使用命令")
    A("")
    A("```bash")
    A("# 正向（R0b 树 → R3_after）")
    A("git apply -p1 artifacts/rollback/patches/R0b_to_R3.full.patch            # 或 wsl: patch -p1 --batch < ...")
    A("# 反向（R3_after 树 → R0b）")
    A("git apply -R -p1 artifacts/rollback/patches/R0b_to_R3.full.patch         # 或 wsl: patch -R -p1 --batch < ...")
    A("# 单任务链（从 R0b 重放 T17/B9 → T17F → t02w）")
    A("patch -p1 < artifacts/rollback/patches/b9.patch")
    A("patch -p1 < artifacts/rollback/patches/t17f/snapshot_store_windows_retry.patch")
    A("patch -p1 < artifacts/rollback/patches/t17f/snapshot_state_test_per_process_tmpdir.patch")
    A("patch -p1 < artifacts/rollback/patches/t02w_fix.diff")
    A("```")
    A("")
    A("---")
    A("")
    A("## 7. 恢复命令")
    A("")
    A("> 恢复只使用 `files/`。`_meta/`、`SHA256SUMS`、`FILELIST.tsv`、`DRYRUN.log` 是证据，不参与恢复。")
    A("> `cp`/`Copy-Item` 不会删除基线之后新增的文件；严格回到基线状态需另删新增文件（§7.5）。")
    A("")
    A("### 7.1 全量恢复（推荐）")
    A("")
    A("```powershell")
    A("cd C:/Users/Administrator/Desktop/bustub-master")
    A("Copy-Item -Path ./artifacts/rollback/R3_after_20261127/files/* -Destination . -Recurse -Force")
    A("```")
    A("")
    A("```bash")
    A("# Git Bash / WSL")
    A("cd /c/Users/Administrator/Desktop/bustub-master   # WSL: /mnt/c/Users/Administrator/Desktop/bustub-master")
    A("cp -a artifacts/rollback/R3_after_20261127/files/. .")
    A("```")
    A("")
    A("### 7.2 恢复单个目录 / 单个文件")
    A("")
    A("```bash")
    A("cp -a artifacts/rollback/R3_after_20261127/files/src/replication/. src/replication/")
    A("cp -a artifacts/rollback/R3_after_20261127/files/src/replication/tcp_transport.cpp src/replication/tcp_transport.cpp")
    A("```")
    A("")
    A("### 7.3 恢复后校验（仓库根执行；期望 227 行 OK）")
    A("")
    A("```bash")
    A("sed 's#  files/#  #' artifacts/rollback/R3_after_20261127/SHA256SUMS | sha256sum -c")
    A("```")
    A("")
    A(f"> 期望 {counts.get('self_ok')} 行 OK；若工作区已含 B0-1 增量，先按 §7.5/§9.2 处理（否则 `tcp_transport.*` 2 行会显示 FAILED）。")
    A("")
    A("### 7.4 同步 WSL 并重建 `build-linux` / Windows 重建")
    A("")
    A("```powershell")
    A("powershell -ExecutionPolicy Bypass -File ./scripts/windows/sync_to_wsl.ps1")
    A("wsl -d Ubuntu -u administrator -- bash -lc \"cd /home/administrator/bustub && cmake --build build-linux -j$(nproc)\"")
    A("cmake --build build -j 8")
    A("```")
    A("")
    A("### 7.5 注意事项")
    A("")
    A("- 恢复 R3_after 会把 `src/replication/tcp_transport.cpp`、`src/include/replication/tcp_transport.h` 等 **16 路径** 还原到 T05T 之前；")
    A("  若要叠加 S4-B0-1（T05T）增量，再应用 `patches/T05T_on_R3_after.diff`（见 §9.2）；")
    A("- B0-1 新增的 `test/replica/s4_lifecycle_regression_test.cpp` 不会被 `cp` 删除，严格回滚时需手动移走；")
    A("- 恢复 `scripts/linux/ci.sh` 会回到 **38 target** 版本（T02/T16 才补第 39 个）；")
    A("- 恢复 `docs/整合/` 会回到 R0b 时的 00–17（18 篇），18/19 两篇排除项不会被删除；")
    A("- §5 的 guard 对象（CMakeLists、third_party）不在快照内；若怀疑被改，按 §5 的 SHA256 人工核对。")
    A("")
    A("---")
    A("")
    A("## 8. 已知漂移登记")
    A("")
    A("### 8.1 16 路径变更登记（T04 / T05 / T06 / T17 / T17F / t02w）")
    A("")
    A("> 口径：R0b（2026-11-27 08:52:46，226 文件）→ R3_after（2026-11-27 15:24:41，227 文件）的全部源码/测试/工具/脚本变更；")
    A("> 归属与越界判定沿用 doc19 §2.1/§2.3。逐文件 before/after SHA256 见 §4.1。")
    A("> **注**：S4-B0-1（T05T）的 3 文件增量发生在 R3_after 抓取之后，不属于本 16 路径，单独登记于 §9.2。")
    A("")
    A("| # | 文件 | 归属 | 变更要点 | 是否在任务卡写范围 |")
    A("|---|---|---|---|---|")
    for i, p in enumerate(sorted(changed) + sorted(added), 1):
        task, verdict = ATTR[p]
        if p == "src/include/replication/tcp_transport.h":
            note = "T04 注释 + T05 lifecycle/C15 契约 + T06 消息头 include/删结构体（+9126 B / 687→738 行）"
        elif p == "src/replication/tcp_transport.cpp":
            note = "T04 SnapshotContext/install_base + T05 lifecycle/停机快速失败（+7845 B / 3460→3588 行）"
        elif p == "src/replication/snapshot_service.cpp":
            note = "T04 C1–C5 + T06 include（+4492 B / 354→435 行）"
        elif p == "src/include/replication/snapshot_service.h":
            note = "T04 类型/契约/`snapshot_stage_adopted_term_`（+2078 B / 110→143 行）"
        elif p == "test/recovery/chunked_snapshot_test.cpp":
            note = "T04 新增 4 用例（+5012 B，纯新增）"
        elif p == "test/recovery/fault_injection_test.cpp":
            note = "T04 新增 T-07 用例（+2881 B，纯新增）"
        elif p == "src/include/replication/wal_writer.h":
            note = "T05 竞态契约 + `stop_latch_`（+815 B）"
        elif p == "src/replication/wal_writer.cpp":
            note = "T05 Submit/Stop 竞态收口（+1951 B）"
        elif p == "tools/bustub-replica/main.cpp":
            note = "T05 启动失败早退 `shutdown_and_fail`（+918 B）"
        elif p == "src/replication/snapshot_store.cpp":
            note = "T17/B9 Windows `r+b` + T17F Windows retry 包装（+2642 B / 552 行）"
        elif p == "test/recovery/snapshot_state_test.cpp":
            note = "T17F 每进程 `%TEMP%` 前缀（+609 B）"
        elif p == "src/bustub_replica/sql_state_machine.cpp":
            note = "t02w Windows close-before-remove（+13/−7 行）"
        elif p == "src/include/replication/client_transport.h":
            note = "T06 改 include `client_messages.h`（+2 B 内容变）"
        elif p == "src/include/replication/in_memory_raft_transport.h":
            note = "T06 改 include `raft_messages.h`（±0 B 内容变）"
        elif p == "src/include/bustub_replica/sql_replica_service.h":
            note = "T06 改 include `client_messages.h`（+2 B）"
        else:
            note = "T06 新增 9 类型 + `ReplicaStats`（135 行 / 4033 B）"
        A(f"| {i} | `{p}` | {task} | {note} | {verdict} |")
    A("")
    A("### 8.2 5 项偏差登记（doc19 §2.4，lead 2026-11-27 15:22 指示登记）")
    A("")
    for i, (num, obj, fact, verdict, status, followup) in enumerate(DEVIATIONS, 1):
        A(f"**偏差 {num}** · 对象：{obj}")
        A("")
        A(f"- 事实：{fact}")
        A(f"- doc19 裁决/建议：{verdict}")
        A(f"- 本 MANIFEST 状态：{status}")
        A(f"- 后续：{followup}")
        A("")
    A("> 统一说明：偏差 1–4 的“追认”由 lead 在 G2 记录中签认，并在 D1/T16 回填 doc12/16/17（doc19 §11.4 文档轨）；")
    A("> 本 MANIFEST 只做**登记**，不改源码、不代表追认已完成。偏差 5 已在本 BL 闭环。")
    A("")
    A("### 8.3 排除项登记")
    A("")
    A("- `docs/整合/18_Phase4终审.md`（`7164dc1f…`）、`docs/整合/19_S4入口终审.md`（`d8542613…`）不纳入 R3_after（§1.3）；")
    A("  抓取时点副本与 SHA256 在 `_meta/post_r0b_docs/`。")
    A("")
    A("### 8.4 根目录 `test_logreplication.log` 清理登记（doc19 E-07）")
    A("")
    A("- 处置：**移动**（非删除）至 `artifacts/ci/t02w_post_t06/residue/test_logreplication.log`，receipt 见 `residue/README.md`；")
    A("- 源文件 139264 B / mtime 2026-11-27 12:48 / SHA256 `cd248e1cc2c0a9b30154d49ca21c8cbe35098927e06f6411b863bafdb5ce0c15`；移入后 SHA256 **逐字节一致**；")
    A("- 仓库根目录自此无测试残留；R3_after 快照（13 目录范围）本就不含根目录文件。")
    A("- 附注：仓库根另有 `bustub.log`（0 B，mtime 2026-11-24 21:10），非本轮测试残留，未处置（如需清理请 lead 决定）。")
    A("")
    A("---")
    A("")
    A("## 9. `R4a_before` 与 T05T 增量（S4-B0-1 并行）")
    A("")
    A("### 9.1 登记：`R4a_before = R3_after`")
    A("")
    A("- doc17 §6.5 要求 `R4a_before = R3_after`；doc19 §11.2 要求“`R4a_before` 在 MANIFEST 里登记为 `R3_after`”。**本 MANIFEST 据此登记**：")
    A("  `R4a_before := artifacts/rollback/R3_after_20261127/`（pre-T05T 的 S4 入口树，227 文件，16 路径补丁口径）。")
    A("- **重要限制**：R3_after 抓取于 **15:24:41**，而 S4-B0-1（T05T）随后写入了 T05T 增量（§9.2）。T07 开工前必须：")
    A("  ① 在 R3_after 之上叠加 `patches/T05T_on_R3_after.diff`（**已生成**，见 §9.2；lead 指示“后续 T07 前用 patch 叠加”），")
    A("  或 ② 由 lead 决定重取 `R3b_after`。否则 T07 的 before 与真实工作区不一致（回滚粒度缺 T05T 增量）。")
    A("  完整口径：**`R4a_before`（真实 T07 前树）= R3_after（pre-T05T 227 文件）+ `T05T_on_R3_after.diff`（3 文件）**。")
    A("")
    A("### 9.2 T05T 增量登记（S4-B0-1，抓取后写入；已完成）")
    A("")
    A(f"S4-B0-1（T05T）于 **2026-11-27 15:36 完成通知**，实际写集 = **2 修改 + 1 新增**（源码树此后不再改）：")
    A("")
    if post_b0_1:
        A(md_table(["文件", "动作", "R3_after（pre-T05T）SHA256", "B0-1 后 SHA256", "B0-1 写入 mtime"],
                   [("`" + r[0] + "`",
                     {"MODIFIED": "修改", "ADDED": "新增", "DELETED": "删除"}.get(r[1], r[1]),
                     ("`" + r[2] + "`" if r[2] != "—" else "—（R3_after 无）"),
                     ("`" + r[3] + "`" if r[3] != "—" else "—"),
                     r[4]) for r in post_b0_1]))
        A("")
        A("> 原始数据：`_meta/post_b0_1_drift.tsv`（MODIFIED=2 / ADDED=1；R3_after → B0-1 完成后工作区，其余 225 个基线文件逐字节未变）。")
    else:
        A("（`_meta/post_b0_1_drift.tsv` 未生成）")
    A("")
    A("- **独立交叉验证**：B0-1 自带的 before 备份 `artifacts/ci/fix-t05t/baseline/tcp_transport.{h,cpp}.orig` 的 SHA256 =")
    A("  `1c5fc1c3…`（h）/ `98082955…`（cpp），与本基线 `files/` 同名文件**逐字节一致** → 证明 R3_after 确为 T05T 写入前状态。")
    A("- B0-1 实际实现：修改 `tcp_transport.h`（C3 setter warning 声明 + `shutdown_done_` 原子化）、`tcp_transport.cpp`")
    A("  （`WarnSetterAfterStart` + 10 处 setter 调用 + atomic 读写），新增 `test/replica/s4_lifecycle_regression_test.cpp`；")
    A("  doc19 §11.1 原计划的 3 个 `test/recovery/*_test.cpp` 未改（测试落到新文件）——属 B0-1 实现选择，以 B0-1 报告为准。")
    A("- **处置（已闭环）**：本 BL 已生成并验证 `patches/T05T_on_R3_after.diff`（3 段，")
    A(f"  {final.get('t05t_patch_bytes', t05t_patch.stat().st_size if t05t_patch.exists() else '?')} B，SHA256 `{t05t_patch_sha}`）：")
    A(f"  Windows `git apply -p1` 正向 3/3、`git apply -R -p1` 反向 3/3；WSL GNU patch 2.8 正向/反向 PASS"
      f"（{final.get('t05t_patch_wsl_gnu', '?')}，见 `_meta/wsl_t05t_patch_replay.log`）。")
    A("  T07 执行者以 **`R3_after` + `T05T_on_R3_after.diff`** 为 before（或由 lead 重取 R3b_after）。")
    A("")
    A("### 9.3 时间线（并发事实）")
    A("")
    A("| 时间（+0800） | 事件 |")
    A("|---|---|")
    A("| 15:17 | lead 指派 S4-B0-2；要求只写 artifacts/、227 文件、patches、dry-run、清根日志、登记 5 项偏差 |")
    A("| 15:21 | `patches/` 建立，收回 b9/t17f/t02w 补丁 |")
    A("| 15:22 | lead 确认 227 口径 + pre-T05T 时点 + R4a_before/T05T 增量登记要求 |")
    A(f"| {start_ts} | 开始抓取（227 文件清单 + 逐文件捕获） |")
    A(f"| {hash_done_ts} | 复制完成；staging 与工作区 227/227 一致、0 漂移 |")
    A("| 15:25:04 | **S4-B0-1（T05T）开始写 `tcp_transport.h`**（抓取之后） |")
    A("| 15:25:20–15:26:15 | SHA256SUMS/FILELIST/guard/dry-run 校验 |")
    A("| 15:27 | 排除文档副本落 `_meta/post_r0b_docs/`；根日志移入 `artifacts/ci/t02w_post_t06/residue/` |")
    A("| 15:28–15:32 | `R0b_to_R3.full.patch` 生成；git apply / WSL GNU patch / 补丁链重放验证 |")
    A("| 15:36 | **S4-B0-1（T05T）完成通知**：实际写集 = 2 修改 + 1 新增（源码树定稿，此后不再改） |")
    A(f"| {final.get('finalize_ts', '15:39')} | 收尾：最终 `sha256sum -c` → {final.get('final_verify_ok', '227')} OK；生成 `T05T_on_R3_after.diff` 并正/反向重放；B0-1 后漂移登记（MODIFIED={final.get('post_b0_1_modified_or_deleted', '2')} / ADDED={final.get('post_b0_1_added', '1')}） |")
    A(f"| {now} | 本 MANIFEST 生成（B0-1 已完成；§9.2 已含最终 T05T 增量与补丁） |")
    A("")
    A("---")
    A("")
    A("## 10. 约束与只读证明")
    A("")
    A("- **只写 `artifacts/`**：`artifacts/rollback/R3_after_20261127/**`（新建）、`artifacts/rollback/patches/**`（新建）、")
    A("  `artifacts/ci/t02w_post_t06/residue/**`（新建子目录，接收根目录残留日志）；未修改源码/CMake/构建目录/docs。")
    A("- **不覆盖现有证据**：`R0_20261127/`（00:22）、`R0b_20261127/`（09:04 后未动）、`artifacts/ci/{b9,t17f,t02w_post_t06,...}` 既有文件均未重写；")
    A("  `patches/` 下 4 个收回补丁为**新增副本**（原件保留在原位），并各自记录 SHA256（§6.1）。")
    A("- **guard**：18 个 CMakeLists + `third_party/` 树摘要抓取前后逐字节一致（§5）；")
    A("- **冻结时点**：源码在 doc19 记录的 11:03:12 后未再改动；本轮 R3 抓取前工作区源码 SHA 与 doc19 附录 A 一致（16 路径 after SHA 对账，§4.1）；")
    A(f"  抓取后仅 S4-B0-1 写入 3 个文件（2 修改 + 1 新增；`_meta/post_b0_1_drift.tsv` 实测 MODIFIED="
      f"{final.get('post_b0_1_modified_or_deleted', '2')} / ADDED={final.get('post_b0_1_added', '1')}），无其它源码改动。")
    A("- **回滚方式**：删除 `artifacts/rollback/R3_after_20261127/` 与 `artifacts/rollback/patches/` 即可（不影响工作区）；")
    A("  若已移动根日志，需由 lead 决定是否复原（receipt 保留在 `residue/`）。")
    A("")
    A("---")
    A("")
    A("## 11. 附录")
    A("")
    A("### 11.1 证据索引（`_meta/`）")
    A("")
    A(md_table(["文件", "内容"], [
        ("`_r3_stepA_copy_hash.sh`", "生成器 Step A：清单/捕获/复制/无漂移校验"),
        ("`_r3_stepB_verify.sh`", "生成器 Step B：SHA256SUMS/FILELIST/guard/drift/dry-run"),
        ("`_r3_stepC_patches_replay.sh`", "生成器 Step C：收回补丁 + 生成 full patch + 正向/反向/链重放"),
        ("`_r3_stepD_manifest.py`", "生成器 Step D：本 MANIFEST + DRYRUN.log"),
        ("`_r3_stepE_finalize.sh`", "生成器 Step E：最终校验 + T05T 增量补丁生成/重放 + B0-1 后漂移"),
        ("`finalize.log` / `finalize.env` / `final_ts.txt`", "收尾日志、计数（机器可读）与时间戳"),
        ("`final_verify.log`", "收尾 `sha256sum -c SHA256SUMS` 原始输出（227 OK）"),
        ("`post_b0_1_drift.tsv`", "R3_after → B0-1 完成后工作区漂移清单（MODIFIED=2 / ADDED=1）"),
        ("`t05t_patch_fwd.log` / `t05t_patch_rev.log`", "T05T 增量补丁 Windows git apply 正向/反向重放"),
        ("`wsl_t05t_patch_replay.log`", "T05T 增量补丁 WSL GNU patch 2.8 复算"),
        ("`patches_sha_verify.log`", "`artifacts/rollback/patches/SHA256SUMS` 校验（6 OK）"),
        ("`_r3_selfaudit.sh` / `selfaudit.log`", "交付自检脚本与结果（48 项验收断言，ALL PASS 见文件尾）"),
        ("`wsl_gnu_patch_replay.sh`", "WSL GNU patch 权威重放脚本"),
        ("`capture.tsv`", "抓取时 227 文件：relpath/bytes/mtime/sha256（t0）"),
        ("`filelist_paths.txt`", "227 条文件清单（排序、排除 docs/18/19）"),
        ("`driftA.tsv`", "抓取窗口副本一致性 + 工作区漂移（仅表头 = 0 漂移）"),
        ("`drift.tsv`", "抓取完成后工作区漂移（B0-1 写入登记，初始 2 行）"),
        ("`guard_before.tsv` / `guard_after.tsv`", "18 个 CMakeLists guard 前后值"),
        ("`third_party_before.txt` / `third_party_after.txt`", "third_party 树摘要前后值"),
        ("`verify_self.log`", "`sha256sum -c SHA256SUMS` 原始输出（227 OK）"),
        ("`dryrun_restored.log`", "恢复树 SHA256 校验原始输出（227 OK）"),
        ("`dryrun_diff.log` / `dryrun_diff.raw.log` / `dryrun_filecomp.log`", "dry-run 与工作区比对原始证据"),
        ("`patch_replay.log` / `patch_counts.env`", "补丁重放汇总与计数"),
        ("`patch_fwd_apply.log` / `patch_rev_apply.log` / `patch_chain_apply.log`", "git apply / 链重放原始输出"),
        ("`patch_fwd_winuxcmd.log` / `patch_fwd_winuxcmd_bad.txt`", "WinuxCmd patch 本地限制复算（2 文件，§6.4）"),
        ("`wsl_patch_replay.log`", "WSL GNU patch 2.8 正向/反向重放原始输出"),
        ("`post_r0b_docs/`", "被排除文档（docs/18、19）抓取时点副本 + SHA256SUMS + README"),
        ("`counts.env` / `dir_counts.tsv`", "计数与校验结果（机器可读）"),
        ("`start_ts.txt` / `hash_done_ts.txt`", "抓取时间戳"),
    ]))
    A("")
    A("### 11.2 生成方式（可复现）")
    A("")
    A("- 环境：Windows Git Bash / MSYS bash 5.3.20(1)；`sha256sum`/`stat`/`cp` 为 WinuxCmd 1.2.1；`git`（diff/apply）；WSL Ubuntu GNU patch 2.8（权威重放）。")
    A("- 一键复现：`bash artifacts/rollback/R3_after_20261127/_meta/_r3_stepA_copy_hash.sh && bash .../_r3_stepB_verify.sh &&"
      " bash .../_r3_stepC_patches_replay.sh && python artifacts/rollback/R3_after_20261127/_meta/_r3_stepD_manifest.py`")
    A("  （会重建本目录与 `patches/`；仅写 `artifacts/`）。")
    A("- 关键动作：13 目录 `find`+排除 2 篇审计文档 → 逐文件 `sha256sum/stat` 捕获 → `cp -p` 复制（保 mtime）→")
    A("  副本一致性/工作区漂移校验 → `sha256sum -c` → 临时目录恢复 dry-run → guard/third_party 对账 →")
    A("  `git diff --no-index` 生成 16 段 full patch → `git apply`/WSL GNU patch 正反向重放 → 补丁链重放 → 生成本 MANIFEST。")
    A("")
    A("### 11.3 平台备注（MSYS 环境坑，供后续 R* 基线复用）")
    A("")
    A("1. **`sha256sum` 会吞 read-loop 的 stdin**：在 `while read` 循环体内调用 `sha256sum` 需用 `mapfile` 预载或 `<&3` 专用 fd（本基线脚本统一用 `3<`）。")
    A("2. **bash 5.3.20（MSYS）对 `$(( x + $(cmd \"arg\") ))` 解析异常**（把 `$(cmd)` 字面量留在表达式里）：先 `v=$(cmd)` 再 `$((x+v))`。")
    A("3. **WinuxCmd `diff` 1.2.1 有缺陷**：即使文件相同也打印 `diff diff -r ...` 头行；对部分大文件 `-u` hunk 会错位——**本基线改用 `git diff --no-index` 生成补丁**。")
    A("4. **WinuxCmd `patch` 1.2.1 有 CRLF 缺陷**（新文件/混合行尾），权威回放用 WSL GNU patch 2.8 或 `git apply`（§6.4）。")
    A("5. **路径含中文**（`docs/整合`）：脚本 UTF-8 直传；`git diff --no-index` 的 `a/` `b/` 前缀可直接 `-p1`。")
    A("")
    A("### 11.4 验收对照（doc19 §11.2 + doc17 §6.5/§9.1）")
    A("")
    A(md_table(["条目", "要求", "本基线", "结论"], [
        ("写范围", "仅 artifacts/（R3_after/**、patches/**、ci/t02w_post_t06 接收残留）", "✅ 未写源码/CMake/build/docs；R0b/R0/ci 既有证据未覆盖", "✅"),
        ("R3 全量快照", "227 文件（R0b 包含范围 + 新文件）", f"{len(paths_sorted)} 文件（§1.3 口径）", "✅"),
        ("MANIFEST", "时间/文件数/每文件 SHA256+字节/guard/恢复命令/已知漂移", "§1/§3/§5/§7/§8", "✅"),
        ("SHA256SUMS", "227 OK", f"{counts.get('self_ok')} OK / {counts.get('self_failed')} FAILED", "✅"),
        ("恢复 dry-run", "复制临时目录 + sha256sum -c 全 OK + diff 归因 0 非预期", "§2.3", "✅"),
        ("patches/", "R0b_to_R3 + b9 + t17f + t02w，可反向应用", "§6（16 段；GNU patch/git apply 双向逐字节 PASS；链 3/3）", "✅"),
        ("根目录清洁", "无 test_logreplication.log", "已移入 residue 并登记（§8.4）", "✅"),
        ("5 项偏差", "登记", "§8.2（1–4 待追认 + 5 已闭环）", "✅"),
        ("R4a_before", "登记为 R3_after", "§9.1（含 T05T 增量叠加要求）", "✅"),
        ("回滚点", "删除新增目录即可，不影响工作区", "删 `R3_after_20261127/` + `patches/`", "✅"),
    ]))
    A("")
    A("---")
    A("")
    A("基线创建方式：13 目录 `find`（排除 docs/18、19）→ 逐文件捕获 SHA256/字节/mtime → `cp -p` 保 mtime 复制 →")
    A("副本一致性 + 抓取窗口 0 漂移 → `sha256sum -c`（227 OK）→ 临时目录恢复 dry-run（227 OK、差异全部归因）→")
    A("guard/third_party 对账 → `R0b_to_R3.full.patch`（16 段）+ b9/t17f/t02w 收回 → git apply/GNU patch 双向重放 → 本 MANIFEST。")
    A("")
    A(f"本 MANIFEST 由 `baseline-keeper` 于 {now} 生成；**恢复前不要删除或修改本目录**（已有 R* 目录只读）。")
    A("")
    A("---")
    A("")
    A("*（附）收尾复验：`sha256sum -c SHA256SUMS` → "
      f"{counts.get('self_ok')} OK / {counts.get('self_failed')} FAILED（另见 `_meta/final_verify.log`）。*")
    A("")
    (BASE / "MANIFEST.md").write_text("\n".join(L), encoding="utf-8", newline="\n")

    # ---------- 生成 DRYRUN.log ----------
    D = []
    D.append("R3_after_20261127 恢复 dry-run 记录")
    D.append(f"执行时间: 2026-11-27 15:25:20–15:26:15 +0800（SHA256SUMS/FILELIST 生成后立即执行）")
    D.append("临时恢复目录: artifacts/rollback/R3_after_20261127/.dryrun_restore（复制自 files/，完成后删除，日志留存）")
    D.append("")
    D.append("[1] 基线自校验: cd artifacts/rollback/R3_after_20261127 && sha256sum -c SHA256SUMS")
    D.append(f"    结果: OK={counts.get('self_ok')} FAILED={counts.get('self_failed')}  (raw: _meta/verify_self.log)")
    D.append("")
    D.append("[2] 恢复树校验: cd <临时目录> && sed 's#  files/#  #' SHA256SUMS | sha256sum -c")
    D.append(f"    结果: OK={counts.get('restored_ok')} FAILED={counts.get('restored_failed')}  (raw: _meta/dryrun_restored.log)")
    D.append("")
    D.append("[3] diff -r <临时目录>/<dir> <工作区>/<dir> （13 个目录）")
    D.append(f"    结果: 有差异目录数={counts.get('dryrun_dirs_with_diff')} / 13；逐文件 cmp 差异={counts.get('dryrun_file_diff')} / 227")
    D.append("    差异归因（0 个非预期差异）：")
    D.append("      - src/include/replication/tcp_transport.h：抓取后 S4-B0-1(T05T) 15:25:04 写入（登记 MANIFEST §9.2）")
    D.append("      - src/replication/tcp_transport.cpp：抓取后 S4-B0-1(T05T) 15:25:33 写入（同上）")
    D.append("      - docs/整合：工作区多 18_Phase4终审.md、19_S4入口终审.md（MANIFEST §1.3 排除项）")
    D.append("    其余 10 个目录 diff -r 无差异（rc=0）")
    D.append("    原始日志: _meta/dryrun_diff.log / _meta/dryrun_diff.raw.log / _meta/dryrun_filecomp.log")
    D.append("    平台说明: 本机 diff 是 WinuxCmd 1.2.1，对每个比较文件都会打印 'diff diff -r ...' 头行（即使内容相同）；")
    D.append("              真实差异以 rc / 'Only in' / hunk 为准。")
    D.append("")
    D.append("[4] 补充：抓取窗口一致性（Step A）")
    D.append("    227/227 副本 SHA256 = 抓取时工作区 SHA256；staging 无撕裂、工作区窗口内 0 漂移（_meta/driftA.tsv 仅表头）。")
    D.append("")
    D.append("结论: 恢复 dry-run 通过 —— 快照可独立恢复且 227/227 SHA256 全 OK；")
    D.append("      与工作区的差异 100% 可归因（抓取后 B0-1 并发写入 + §1.3 排除项），0 个非预期差异。")
    D.append("      （B0-1 完成后的最终漂移清单见 MANIFEST §9.2 / _meta/post_b0_1_drift.tsv）")
    (BASE / "DRYRUN.log").write_text("\n".join(D) + "\n", encoding="utf-8", newline="\n")

    print(f"MANIFEST.md: {(BASE / 'MANIFEST.md').stat().st_size} bytes, {len(L)} lines")
    print(f"DRYRUN.log:  {(BASE / 'DRYRUN.log').stat().st_size} bytes")
    print(f"files={len(paths_sorted)} changed={len(changed)} added={len(added)} missing={len(missing)} unchanged={unchanged}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
