# `dir1_c0_to_p0` patch 套件说明（P0-4 交付物）

> 上游：[`docs/整合/37_未完成项优先级与执行计划.md`](../../../docs/整合/37_未完成项优先级与执行计划.md) §2 P0-4；
> 完成报告：[`docs/整合/39_P0完成与回滚基线报告.md`](../../../docs/整合/39_P0完成与回滚基线报告.md)。
> 本目录新增文件不覆盖既有 patch 证据：老文件仍在 `patches/SHA256SUMS` 清单内且未被改动；
> 本套件用独立的 `dir1_c0_to_p0.SHA256SUMS` 记录。

## 1. 是什么

以 **方向一 C0 只读基线** `artifacts/rollback/dir1_c0_20261128/files/`（66 文件）为 before，
以 **P0-1..P0-6 收口后的当前工作区**为 after，对 66 个基线路径逐文件生成的 **unified diff**。
P0 完成态另有 after 回滚基线 [`artifacts/rollback/p0_after_20261129/`](../p0_after_20261129/MANIFEST.md)（108 文件）。

## 2. 数字（生成时实测，可复跑校验）

| 项 | 数值 |
|---|---:|
| C0 基线文件（patch 作用域） | 66 |
| 其中内容相同（same） | 45 |
| 其中内容改变（changed，写进 patch） | **21** |
| 其中缺失（基线有、当前无） | **0** |
| 其中新增（patch 作用域内基线无、当前有） | **0** |
| C0 之后新增、不进 patch、单列清单的文件 | **42** |
| patch 文件 | 218009 B / 4310 行 / 158 hunk |
| patch sha256 | `a105bf9ec2ec1e1ffa7626ef492fa6c622ec7d101d24ecebb086f4d8e98a77c3` |

> 口径：任务要求的 "0 缺失/新增" 指 **patch 作用域（C0 的 66 个路径）内** 0 缺失、0 新增。
> 基线外的新增文件不写进 patch（patch 无法表达"基线不存在"的 before 内容），由
> `dir1_c0_to_p0.NEWFILES.tsv` 单列（42 行，含 sha256 与来源分组），恢复时从 after 基线整文件取得。

## 3. 文件清单

| 文件 | 性质 | 说明 |
|---|---|---|
| `dir1_c0_to_p0.patch` | 交付物 | unified diff，`patch -p1` 正向 / `patch -R -p1` 反向 |
| `dir1_c0_to_p0.FILELIST.tsv` | 证据 | 66 行：`status / path / bytes / base_sha256 / current_sha256 / hunks` |
| `dir1_c0_to_p0.NEWFILES.tsv` | 证据 | 42 行 C0 之后新增文件：`path / sha256 / groups(来源)` |
| `dir1_c0_to_p0.DRILL.log` | 证据 | 回滚演练完整日志：**PASS=12 FAIL=0**，静态门禁 **PASS=6 FAIL=0** |
| `dir1_c0_to_p0.SHA256SUMS` | 机器校验 | 本套件全部生成文件的 sha256 |
| `generate_dir1_c0_to_p0.sh` | 可复跑 | 生成器（WSL/Linux，GNU diff/sha256sum） |
| `drill_dir1_c0_to_p0.sh` | 可复跑 | 回滚演练（WSL/Linux，GNU patch） |
| `dir1_c0_to_p0.README.md` | 本文 | 说明 |

## 4. 生成方式（复跑）

```bash
# WSL Ubuntu（GNU diff / sha256sum；Windows Git Bash 的 winuxcmd diff 输出格式不同，不用于生成）
wsl -d Ubuntu -- bash -lc 'cd /mnt/c/Users/Administrator/Desktop/bustub-master && \
  bash artifacts/rollback/patches/generate_dir1_c0_to_p0.sh'
```

生成器逻辑：读 C0 `FILELIST.tsv` 的 66 行路径 → 逐文件比 sha256（缺失/相同/改变）→
对 changed 文件 `diff -u --label a/<path> --label b/<path>` → 写 patch 与两张 TSV →
用 `diff` 段数 / hunk 数与 TSV 交叉自检（不一致即失败）。

## 5. 应用方式

```bash
# 正向：在“C0 内容”的仓库根（至少包含这 66 个文件）
patch -p1 --dry-run < dir1_c0_to_p0.patch     # 先 dry-run（应 0 reject）
patch -p1 < dir1_c0_to_p0.patch

# 反向：在 P0 完成态仓库根（只回滚 66 个 patch 作用域文件）
patch -R -p1 --dry-run < dir1_c0_to_p0.patch
patch -R -p1 < dir1_c0_to_p0.patch
```

**反向限制（必须知道）**：patch 不会删除 42 个 C0 之后新增的文件。要完整回到 C0，
必须再按 `dir1_c0_to_p0.NEWFILES.tsv` 清单删除新增文件，或直接用
`artifacts/rollback/dir1_c0_20261128/files/.` 整目录覆盖。

## 6. 回滚演练结果（`dir1_c0_to_p0.DRILL.log`）

环境：WSL2 Ubuntu / Linux 6.18 / GNU patch 2.8 / diffutils 3.12。

| 步骤 | 结果 |
|---|---|
| 临时目录复制 C0 66 文件，前态 sha256 对 C0 | 66/66 OK |
| `patch -p1 --dry-run` → `patch -p1` | 干净；21 文件 patching，0 reject |
| 逐文件 sha256 vs 当前工作区 | 66/66 OK |
| `patch -R -p1` 回 C0 → 再正向 | 反向干净；回 C0 66/66；往返后 66/66 = 当前 |
| 临时树 `bash scripts/linux/verify_dir1.sh --static-only` | `RESULT: PASS`（PASS=6 FAIL=0） |
| 汇总 | **PASS=12 FAIL=0，RESULT: PASS** |

演练限制：C0 基线只覆盖 66 文件、无全仓库 C0 快照；静态门禁临时树中 patch 作用域外文件
（42 个新增文件、docs、artifacts 基线等）复制自当前工作区。故演练证明的是
**patch 正确性 + 静态门禁 PASS**，不声称"C0 全仓库 + patch 可构建/18 阶段 CI 通过"。

## 7. 复跑演练

```bash
wsl -d Ubuntu -- bash -lc 'cd /mnt/c/Users/Administrator/Desktop/bustub-master && \
  bash artifacts/rollback/patches/drill_dir1_c0_to_p0.sh' \
  > artifacts/rollback/patches/dir1_c0_to_p0.DRILL.log 2>&1
```
