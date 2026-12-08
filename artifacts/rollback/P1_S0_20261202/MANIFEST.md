# P1-S0 基线快照 MANIFEST — `P1_S0_20261202`

> **文档性质**：回滚基线说明（证据 + 恢复手册），不是设计方案。
> **用途**：可读性 **P1（49b）S0 基线快照 + S0b 预格式化的回滚点**。
> 本目录保存 P1 动手前 6 个关键文件的**逐字节只读副本**、它们的 `SHA256SUMS` / `FILELIST.tsv`，
> 以及 S0b 预格式化的全部证据（`_meta/`）与结论（`REPORT.md`）。
> **边界**：S0/S0b 只做"基线快照 + 两个 `.cpp` 的 clang-format 预格式化 + format ratchet 收紧"，
> **不拆文件、不改头文件、不改 CMake、不改测试、不跑 S1**。
> **上游依据**：[`docs/整合/_drafts/49b_readability_p1.md`](../../../docs/整合/_drafts/49b_readability_p1.md) §3.1（S0）、§3.2（S0b）、§4.10、§5.6。

---

## 1. 基线信息

| 项 | 内容 |
|---|---|
| 基线名 | `P1_S0_20261202` |
| 对应阶段 | P1（49b）**S0 基线快照 + S0b 预格式化** |
| 创建时间 | 2026-12-02 00:17–00:30（Asia/Shanghai，CST +0800） |
| 仓库根（Windows） | `C:\Users\Administrator\Desktop\bustub-master` |
| 仓库根（WSL） | `/mnt/c/Users/Administrator/Desktop/bustub-master` |
| 基线目录 | `artifacts/rollback/P1_S0_20261202/` |
| 覆盖文件数 | **6 个**（2 个待格式化 `.cpp` + format 基线 + 复制层 CMake + 2 个冻结公有头） |
| 校验结果 | 副本自校验 **6/6 OK**（`sha256sum -c SHA256SUMS`）；`cp -p` 保留原 mtime |
| 版本控制 | 本仓库**无 `.git`**（`git rev-parse` 报 not a git repository），回滚完全依赖本目录副本 |
| 目录约定 | 镜像仓库相对路径（`files/src/...`、`files/scripts/...`），恢复时按相同相对路径拷回仓库根即可 |

> **与 49b 文档路径的差异**：文档 §3.1/§3.2 规划的是 `artifacts/ci/readability_p1/{baseline_original,baseline}/`；
> 本次按任务指令落在 `artifacts/rollback/P1_S0_20261202/`（回滚目录），两者作用相同。
> `artifacts/README.md` 约定 artifacts 不放源码，本目录是按任务要求建立的**回滚基线**，属显式例外，清理演示产物时勿删除。

---

## 2. 目录结构

```text
artifacts/rollback/P1_S0_20261202/
├── MANIFEST.md          # 本文件：基线信息 + 文件清单 + 恢复手册
├── SHA256SUMS           # 6 个副本的 sha256（在基线根目录执行 sha256sum -c SHA256SUMS 校验）
├── FILELIST.tsv         # path / bytes / mtime / sha256 清单（做 49b 文档 §3.1 的基线数字核对）
├── REPORT.md            # S0+S0b 执行报告（结论、证据、决策、验证、风险）
├── files/               # 6 个源文件副本（镜像仓库相对路径，只读快照）
│   ├── src/replication/tcp_transport.cpp
│   ├── src/replication/raft_node.cpp
│   ├── src/replication/CMakeLists.txt
│   ├── src/include/replication/tcp_transport.h
│   ├── src/include/replication/raft_node.h
│   └── scripts/linux/format_baseline.txt
└── _meta/               # S0b 证据（脚本 + 日志，只读）
    ├── clang_format_version.txt   # 固定版本 19.1.5 + 二进制 sha256
    ├── env.txt                    # WSL/构建工具版本、install_clang_format --print 结果
    ├── token_equiv.py             # token 等价校验器（前后对比）
    ├── include_reorder_check.py   # "仅空白 + include 排序"归因校验
    ├── format_state.sh            # 复刻 format_check 的 ratchet 选择逻辑（红文件清单/基线漂移）
    ├── capture_pre.sh             # 格式前证据采集
    ├── capture_post.sh            # 格式后证据采集
    ├── capture_final.sh           # 基线更新后最终验证采集
    ├── pre_format/                # 格式前日志（红文件 15 个、debt 91、token 自检等）
    └── post_format/               # 格式后日志（token 等价、build、测试、门禁、baseline diff 等）
```

---

## 3. 文件清单（回滚点内容）

基线内路径 = `artifacts/rollback/P1_S0_20261202/` + 下表"基线内相对路径"。
下表 SHA256 为**快照时（= S0b 格式化前 / 基线更新前）**的值；`FILELIST.tsv` 含相同口径的 bytes/mtime。

| # | 仓库相对路径 | 基线内相对路径 | 字节 | 原 mtime（+0800） | SHA256（S0 快照） |
|---:|---|---|---:|---|---|
| 1 | `src/replication/tcp_transport.cpp` | `files/src/replication/tcp_transport.cpp` | 107679 | 2026-11-29 03:37:49 | `5129b716a849ff7d27c6641ebb8c39c2f903658dcfd8cc8a4ee7e241918d1f60` |
| 2 | `src/replication/raft_node.cpp` | `files/src/replication/raft_node.cpp` | 100432 | 2026-11-30 20:10:12 | `d3fe5ccd534d9cdde09cc4cd53549aee7e36670e238be515353cb7eb40a56507` |
| 3 | `scripts/linux/format_baseline.txt` | `files/scripts/linux/format_baseline.txt` | 18739 | 2026-11-30 09:56:28 | `f06f23bc739adb8a597ac1e7fa5a8d2892b78f07220f43cc5a1d009fd7a50d69` |
| 4 | `src/replication/CMakeLists.txt` | `files/src/replication/CMakeLists.txt` | 4027 | 2026-11-29 22:00:21 | `f2258b247d515609c3a4aa3f10159682d07c1bcf43969c7d1627fcbae5458d38` |
| 5 | `src/include/replication/raft_node.h` | `files/src/include/replication/raft_node.h` | 50003 | 2026-12-01 15:24:15 | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e` |
| 6 | `src/include/replication/tcp_transport.h` | `files/src/include/replication/tcp_transport.h` | 29936 | 2026-11-30 20:15:30 | `83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb` |

**S0b 之后的现状**（2026-12-02 00:30 实测，用于"回滚后对账"）：

| 仓库相对路径 | 当前 SHA256 | 与快照关系 |
|---|---|---|
| `src/replication/tcp_transport.cpp` | `653dcf271140c1554602f472a338e5d6a87a9826dbf7d5c0eec02dfc1893ca0d` | 已格式化（2777→2774 行） |
| `src/replication/raft_node.cpp` | `48f83422ca3593e20f7ea7ae816a689eb1fdf0c5bf88ef736b03af2bbb020303` | 已格式化（2167→2148 行） |
| `scripts/linux/format_baseline.txt` | `6f2c9473d9a8c66bc789299f0c9fb64a65a9969ed19db5df6538e3b893e48eb2` | 两条 debt→clean（debt 91→89） |
| `src/replication/CMakeLists.txt` | `f2258b247d515609c3a4aa3f10159682d07c1bcf43969c7d1627fcbae5458d38` | **未变**（= 快照） |
| `src/include/replication/raft_node.h` | `5a0309f1047504976b2110df820cb8dad73ebe8cd1e27e3aa2f3be8d85013b9e` | **未变**（= 快照） |
| `src/include/replication/tcp_transport.h` | `83e9266ea2d93efbc3d05f9a5f212bfe187b9d95f0e0c53745cb0ee21d44f3fb` | **未变**（= 快照） |

---

## 4. 恢复方法

### 4.1 全部恢复（回到 S0b 动手前）

Windows PowerShell（仓库根目录）：

```powershell
cd C:\Users\Administrator\Desktop\bustub-master
Copy-Item -Recurse -Force artifacts\rollback\P1_S0_20261202\files\* .
```

Git Bash / WSL bash（等价）：

```bash
cd /c/Users/Administrator/Desktop/bustub-master      # WSL 下用 /mnt/c/Users/Administrator/Desktop/bustub-master
cp -a artifacts/rollback/P1_S0_20261202/files/. .
```

> 本次 S0b **只改文件内容，不改 CMake 源列表**，恢复后无需 reconfigure；
> 直接重新构建即可：`cmake --build build-linux --target replicationd raftctl bustub-replica -j8`。

### 4.2 恢复单个文件

```bash
cp -a artifacts/rollback/P1_S0_20261202/files/src/replication/raft_node.cpp src/replication/raft_node.cpp
cp -a artifacts/rollback/P1_S0_20261202/files/scripts/linux/format_baseline.txt scripts/linux/format_baseline.txt
```

### 4.3 恢复后校验

```bash
# ① 基线副本自身完好（在基线目录执行，期望 6 行 OK）
cd artifacts/rollback/P1_S0_20261202 && sha256sum -c SHA256SUMS

# ② 恢复后工作区 == 快照（从仓库根执行，期望 6 行全部相同）
for f in src/replication/tcp_transport.cpp src/replication/raft_node.cpp \
         scripts/linux/format_baseline.txt src/replication/CMakeLists.txt \
         src/include/replication/raft_node.h src/include/replication/tcp_transport.h; do
  cmp -s "artifacts/rollback/P1_S0_20261202/files/$f" "$f" && echo "SAME $f" || echo "DIFF $f"
done

# ③ 恢复后 format 门禁应回到"原有 15 个红文件"的既知状态（本任务前基线）
bash scripts/linux/format_check.sh; echo "rc=$?"
```

### 4.4 只回滚 format 基线（保留已格式化的两个 `.cpp`）

`49b` 的 S0b 设计是"两文件转 clean"。若不接受本次**手工定向**的两行 `debt→clean`
（脚本不支持局部更新，见 `REPORT.md` §7），可仅还原基线：

```bash
cp -a artifacts/rollback/P1_S0_20261202/files/scripts/linux/format_baseline.txt scripts/linux/format_baseline.txt
```

此时两个 `.cpp` 仍保持 clean；ratchet 对"内容已变的 debt 文件"会强制要求 clean，因此门禁仍可通过。

---

## 5. 校验摘要（S0 快照）

- 副本自校验：`sha256sum -c SHA256SUMS` → **6/6 OK**（2026-12-02，`_meta/post_format/changed_surface.txt`）。
- 快照与工作区（格式前）：**6/6 逐字节一致**（`cp -p`，mtime 保留；见 `FILELIST.tsv`）。
- 工作区对账（格式后）：4 个冻结文件 **SAME**，2 个 `.cpp` + `format_baseline.txt` **CHANGED**（均为本次授权改动；`_meta/post_format/changed_surface.txt`）。
- 回滚可控性：6 个文件全部有副本 + 哈希；本次实际改动面经 `find -newermt` 确认 = **3 个文件**（`_meta/post_format/changed_surface.txt`），
  没有触碰任何其他源文件/脚本/测试/`build/`。

---

## 6. 关联证据（本目录内）

| 证据 | 位置 |
|---|---|
| S0b 执行报告（结论/决策/验证） | [`REPORT.md`](REPORT.md) |
| 格式前状态（debt=91、15 红、两文件需格式化） | `_meta/pre_format/` |
| token 等价 + include 排序归因 | `_meta/post_format/token_equiv.log`、`token_equivalence_analysis.txt`、`include_reorder_analysis.txt` |
| clang-format 版本固定证据 | `_meta/clang_format_version.txt`、`_meta/env.txt` |
| 构建/测试证据 | `_meta/post_format/build.log`、`build_artifacts.txt`、`run_replication_protocol_test.log` |
| format 门禁证据 | `_meta/post_format/format_check_files_final.log`、`format_check_ratchet_final.log`、`format_state_final.txt`、`red_list_delta.txt` |
| format 基线更新 diff | `_meta/post_format/baseline_update.diff`、`baseline_verify.txt` |
| 改动面 / 冻结文件核对 | `_meta/post_format/changed_surface.txt` |
| 行数变化统计 | `_meta/post_format/format_diff_summary.txt` |
