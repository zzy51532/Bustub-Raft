# patches/ — 回滚补丁集（R0b → R3_after，S4-B0-2 BL）

> **生成**：2026-11-27 15:21–15:41（Asia/Shanghai）·`baseline-keeper`（S4-B0-2）
> **上游依据**：`docs/整合/17_Phase4后续执行计划.md` §9.1；`docs/整合/19_S4入口终审.md` §8.4-2、§11.2
> **写范围**：本目录（`artifacts/rollback/patches/**`）；未修改 `R0_20261127/`、`R0b_20261127/` 与既有 `artifacts/ci/**` 证据。
> **格式**：UTF-8 文本 unified diff（`a/` `b/` 前缀；路径相对仓库根）。断言：「可正向重放、可反向应用」。

---

## 1. 补丁清单

| # | 补丁 | 字节 | SHA256 | 来源 | 适用对象 | 重放起点 |
|---|---|---|---|---|---|---|
| 1 | `R0b_to_R3.full.patch` | 83688 | `dd3b62b921459f82c0066f5b269547d4ab36e27d53aa7f1350f9542dcca04080` | 本 BL 生成（R0b files/ ↔ R3_after files/ 全树 `git diff --no-index`） | R0b 226 文件树 ⇄ R3_after 227 文件树 | R0b 任意文件 |
| 2 | `b9.patch` | 678 | `438e016d1eba079614b1c8c6bf5195abf72d2aac606a06bc90408eeae2498f22` | 收回自 `artifacts/ci/b9/b9.patch`（T17/B9） | `src/replication/snapshot_store.cpp`（R0b 版） | R0b |
| 3 | `t17f/snapshot_store_windows_retry.patch` | 4457 | `cdefe2c13f63da97a157d47fd4777ed3924478bb6d1a9878d07bf45479139b27` | 收回自 `artifacts/ci/t17f/` | `src/replication/snapshot_store.cpp`（b9 之后） | b9 之后 |
| 4 | `t17f/snapshot_state_test_per_process_tmpdir.patch` | 1287 | `31cc0c2dd50af9f1ef4c84fccaa0bde355f2f9fb4aca471ff90b3e80dff77ade` | 收回自 `artifacts/ci/t17f/` | `test/recovery/snapshot_state_test.cpp`（R0b 版） | R0b |
| 5 | `t02w_fix.diff` | 3647 | `10b07490e1d9c04d9de5c2a2a4cf2afae62d5374cdb04312b6e4dfcfc3d01d34` | 收回自 `%TEMP%/t02w_backup/t02w_fix.diff`（t02w） | `src/bustub_replica/sql_state_machine.cpp`（R0b 版） | R0b |
| 6 | `T05T_on_R3_after.diff` | 31558 | `0c195de5b7134579fa1864f2d3c0b59ab345881da3b33eb07ec8a45e7dd70f64` | 本 BL 生成（R3_after → S4-B0-1/T05T 完成后工作区） | `tcp_transport.h`/`tcp_transport.cpp`（改）+ `test/replica/s4_lifecycle_regression_test.cpp`（新增） | R3_after |

> 说明：`%TEMP%` 是易失目录；T02-Windows 的 before/after 修复原先只存在于 `%TEMP%`，本 BL 已按 doc19 §8.4-2「不接受只有 %TEMP% 备份」收回仓库。

## 2. `R0b_to_R3.full.patch`（16 路径 = 15 修改 + 1 新增）

- 内容：`git diff --no-index --no-prefix a b` 目录对目录生成（a= R0b files/，b= R3_after files/），恰 **16 段**（15 修改 + 1 新增 `src/include/replication/client_messages.h`）；83688 B。
- 变更集独立复算：R0b 226 路径中 **211 同 / 15 变 / 0 缺**；R3 侧 **+1 新增**（= 227）。
- **重放实测（2026-11-27 15:32）**：

| 验证 | 工具/平台 | 正向 R0b→R3 | 反向 R3→R0b | 结论 |
|---|---|---|---|---|
| 权威 | **WSL Ubuntu · GNU patch 2.8** | **227/227 逐字节一致** | **226/226 逐字节一致**（新增文件被删除） | ✅ PASS |
| 兼容 | Windows Git Bash · `git apply [-R] -p1` | 227/227 | 226/226 | ✅ PASS |
| 本地工具限制 | Windows Git Bash · WinuxCmd `patch` 1.2.1 | 225/227 | —（未用） | ⚠ 2 个 CRLF 文件（新文件 `client_messages.h`、混合行尾 `client_transport.h`）受 WinuxCmd 行尾转换缺陷影响；**非补丁缺陷**（GNU patch/git apply 均逐字节通过）。详见 MANIFEST §6.4 |

### 用法（正向 / 反向）

```bash
# 正向：R0b → R3_after（在 R0b 副本树的根目录执行）
git apply -p1 /c/Users/Administrator/Desktop/bustub-master/artifacts/rollback/patches/R0b_to_R3.full.patch
# 或（WSL/Linux，GNU patch）
patch -p1 --batch < /mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/rollback/patches/R0b_to_R3.full.patch

# 反向：R3_after → R0b（在 R3_after/files 副本树的根目录执行）
git apply -R -p1 /c/Users/Administrator/Desktop/bustub-master/artifacts/rollback/patches/R0b_to_R3.full.patch
# 或（WSL/Linux，GNU patch）
patch -R -p1 --batch < /mnt/c/Users/Administrator/Desktop/bustub-master/artifacts/rollback/patches/R0b_to_R3.full.patch
```

## 3. 单任务补丁链（从 R0b 重放，Windows Git Bash 实测 3/3 OK）

```bash
cd /c/Users/Administrator/Desktop/bustub-master   # 或 R0b 副本树根；在仓库根直接回放只影响被 patch 扫到的文件
patch -p1 < artifacts/rollback/patches/b9.patch
patch -p1 < artifacts/rollback/patches/t17f/snapshot_store_windows_retry.patch
patch -p1 < artifacts/rollback/patches/t17f/snapshot_state_test_per_process_tmpdir.patch
patch -p1 < artifacts/rollback/patches/t02w_fix.diff
```

实测结果（`R3_after_20261127/_meta/patch_replay.log`）：重放后 SHA256 =

| 文件 | 期望（= R3_after） | 实测 |
|---|---|---|
| `src/replication/snapshot_store.cpp` | `8e1fbadc14ae6f02ee0a6df0fa2952ed49b8f68667fdc99fe7fb90a339f0b6d4` | ✅ |
| `test/recovery/snapshot_state_test.cpp` | `5c7ad294bfe50c6fd860605021e0bfde2c559a72522ded6c6b740fb5b5b4ecd0` | ✅ |
| `src/bustub_replica/sql_state_machine.cpp` | `352c7c167441d85b7fd216a68ad3e33366ceaaa5195e6ef09d90f283793812bf` | ✅ |

> 注：`b9.patch` / `t17f/*.patch` 用 `patch -p1`（GNU patch / WinuxCmd）或 `git apply -p1` 均可；`t02w_fix.diff` 的头部含 `%TEMP%` 原始路径（`git diff --no-index` 产物），请用 `patch -p1`（GNU patch 2.8 实测 OK；`git apply` 会因头部路径失败，已在 MANIFEST §6.4 备注）。

## 4. 未收录的独立任务补丁（T04 / T05 / T06）

- 按 doc19 §8.3 盘点，`T04`、`T05` 只有 `%TEMP%` 的 before 副本（T04 = R0b 原件；T05 = post-T04/pre-T05），`T06` 无 before 副本，三者**没有可靠独立补丁**。
- 因此本目录不伪造逐任务补丁；它们的全部变更都已包含在 `R0b_to_R3.full.patch` 中（16 路径之一部），单文件/单任务回滚可在 R3_after 树上用 `git apply -R` 该补丁的对应 hunk，或按 MANIFEST §3 的 before/after SHA 逐文件回拷 R0b 副本。

## 5. `T05T_on_R3_after.diff`（S4-B0-1 增量，R3_after 之后并行落地）

- 背景：R3_after 抓取于 2026-11-27 15:24:41（pre-T05T）；S4-B0-1（T05T）随后写入 **2 修改 + 1 新增**，因此 `R4a_before = R3_after + 本补丁`（T07 前叠加，见 MANIFEST §9.2）。
- 内容：3 段，31558 B（`a/` `b/` 前缀）：
  - `src/include/replication/tcp_transport.h`：C3 setter warning 声明 + `shutdown_done_` 原子化；
  - `src/replication/tcp_transport.cpp`：`WarnSetterAfterStart` 实现与 10 处 setter 调用 + `shutdown_done_` atomic 读写；
  - `test/replica/s4_lifecycle_regression_test.cpp`：新增（B0-1 回归测试）。
- **重放验证（实测 2026-11-27 15:39）**：Windows `git apply -p1` 正向 3/3、`git apply -R -p1` 反向 3/3（新增文件被删除、树回 227）；WSL GNU patch 2.8 正向/反向 PASS。
- 用法：`cd <R3_after/files 副本根> && git apply -p1 artifacts/rollback/patches/T05T_on_R3_after.diff`（WSL：`patch -p1 --batch < ...`）。

## 6. 校验

```bash
cd artifacts/rollback/patches && sha256sum -c SHA256SUMS
# 期望：6 行 OK（R0b_to_R3.full.patch / b9.patch / t17f×2 / t02w_fix.diff / T05T_on_R3_after.diff）
```
