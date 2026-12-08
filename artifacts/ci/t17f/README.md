# T17-F：Windows `snapshot_state_test` flake 修复证据包

> 任务：只修 Windows `snapshot_state_test` flake（固定 `%TEMP%` 跨进程共用 + `SnapshotStore` rename/remove 共享冲突）；
> 不改快照格式/语义，不触碰其他源码。
> 执行：子代理 `t17-followup-flake`，2026-11-27 10:16–10:40（Asia/Shanghai）。
> 结论：**修复完成**。Windows 构建 0 error；`snapshot_state_test` 在独立 `%TEMP%` 下 **10/10、累计 30/30** 通过；
> 跨进程共享 `%TEMP%` 的 A/B 由「旧代码 0/4 绿」变为「新代码 30/30 绿」；WSL 同测试 **10/10 + 并发 30/30** 通过、
> Linux 分支预处理输出证明无 Windows-only 重试/日志代码；`chunked_snapshot_test` 集群用例旧/新代码 A/B 失败率
> 8/30 vs 9/30（该用例在未含 T04 修复的冻结树中本就偶发），无归因于本次改动的回归。

---

## 1. 改动范围与备份（只改 2 个文件）

| 文件 | 改动 | before SHA256 | after SHA256 |
|---|---|---|---|
| `src/replication/snapshot_store.cpp` | Windows-only：发布路径 `remove_all`/`rename` 加 error_code + 有限重试（最多 3 次、间隔 10ms）+ stderr 日志；Linux 分支保持单次调用语义 | `43ee27c0322769dbe59d52a69083ce244e8813d08f5ea8a9ae847bb75614f55d` | `8e1fbadc14ae6f02ee0a6df0fa2952ed49b8f68667fdc99fe7fb90a339f0b6d4` |
| `test/recovery/snapshot_state_test.cpp` | 临时目录根由固定 `%TEMP%/bustub_snapshot_state_test` 改为**每进程唯一** `%TEMP%/bustub_snapshot_state_test_p<pid>` | `2fcd40ac2041dea95d387108633b40209f709a531006c53b8927d782c5c5f130` | `5c7ad294bfe50c6fd860605021e0bfde2c559a72522ded6c6b740fb5b5b4ecd0` |

- 备份目录：`%TEMP%\t17f_backup\`（`snapshot_store.cpp.bak`、`snapshot_state_test.cpp.bak` + `SHA256_before.txt`）。
  仓库无 git，回滚 = 把两个 `.bak` 拷回对应路径后重新 `Ninja` 构建。
- 补丁（GNU `diff -u`，`patch -p1` 可对备份**逐字节**还原当前文件，已实测 SHA 一致）：
  `snapshot_store_windows_retry.patch`、`snapshot_state_test_per_process_tmpdir.patch`。
- 快照格式/语义不变：MANIFEST 仍是 `version=2` + 原字段，目录命名 `snap-<index>` / `snap-<index>.tmp` 不变，
  `Save`/`SaveFromFile` 的写入内容、发布顺序、失败返回值语义不变；只把 Windows 的两次文件系统调用换成
  「带 error_code 的有限重试包装」。
- 本次只改上述 2 个文件；`10:16` 后工作区其它源码变动（`tcp_transport.*`、`wal_writer.*`）来自**并行子代理**，与本任务无关。

### 1.1 `snapshot_store.cpp` 核心改动（Windows 分支）

```cpp
#if defined(_WIN32)
constexpr int kPublishRetryCount = 3;                                   // 最多 3 次重试
constexpr auto kPublishRetryDelay = std::chrono::milliseconds(10);      // 每次间隔 10ms
void LogPublishRetry(...) { std::fprintf(stderr, "[snapshot_store] %s failed (attempt %d/%d) path=%s: %s (os error %d)\n", ...); }
void RemoveAllPublishedPath(...) { /* remove_all + error_code，失败重试并记录 */ }
void RenamePublishedPath(...)    { /* rename + error_code，失败重试并记录 */ }
#else
void RemoveAllPublishedPath(const std::string &path, std::error_code *e) { std::filesystem::remove_all(path, *e); }
void RenamePublishedPath(const std::string &a, const std::string &b, std::error_code *e) { std::filesystem::rename(a, b, *e); }
#endif
```

`Save` 与 `SaveFromFile` 各自的两个 `remove_all` + 一个 `rename` 全部改走上述包装（共 6 处调用点）。

---

## 2. 根因与红测复现（Windows）

根因两条，均已实测：

1. 测试临时目录写死 `%TEMP%/bustub_snapshot_state_test`。多个测试进程（并发 CI/并行子代理同时跑同一测试）互相
   `remove_all` 对方正在使用的目录 → `filesystem error: cannot remove all ... 另一个程序正在使用此文件`。
2. Windows 上 `remove_all`/`rename` 会与其它进程/线程短暂持有的句柄冲突（sharing violation / EACCES）。
   本机 Defender 实时防护开启（`RealTimeProtectionEnabled=True`，无排除路径），**逐次顺序运行**的 30 次里也有
   7 次 `rename` 第一次返回 `Permission denied (os error 13)`——旧代码在这些情况下直接 `cannot publish snapshot generation` 失败。

红测证据（旧二进制 = T17 冻结构建；2 个进程并发、共享同一 `%TEMP%`，各 3 轮）：

```
round 1: a=1 b=1 ; round 2: a=1 b=1 ; round 3: a=1 b=1     # 6/6 进程 rc=1
典型失败：filesystem error: cannot remove all: 另一个程序正在使用此文件... \
          ...\bustub_snapshot_state_test\tail-replay\wal\wal-000000003.log
（旧二进制另外还出现 cannot publish snapshot generation）
```
日志：`repro/old_conc_r{1..3}_{a,b}.log`。

## 3. 修复后验证矩阵

### 3.1 Windows（`build/` 增量构建 `snapshot_state_test`，0 error / 0 warning）

构建命令与日志：`cmake --build build -j8 --target snapshot_state_test` → `logs/build_windows_snapshot_state_test.log`
（4 步：`snapshot_store.cpp`、`snapshot_state_test.cpp`、libbustub、可执行文件）。
构建前后 `src_hash_prebuild.txt` / `src_hash_postbuild.txt` 一致（构建期间源码未漂移）。

| 场景 | 结果 | 证据 |
|---|---|---|
| **任务要求：10 次顺序运行，每次独立干净 `%TEMP%`** | **10/10 PASS（rc=0，各 10 tests）** | `win_runs/summary.txt`、`win_runs/iso_run{1..10}.log` |
| 追加：20 次顺序运行，每次独立干净 `%TEMP%` | **20/20 PASS** | `win_runs20/summary.txt` |
| 追加：默认共享 `%TEMP%`（不覆盖环境变量）顺序 5 次 | **5/5 PASS** | `default_temp/summary.txt` |
| 跨进程并发 A/B（共享 `%TEMP%`，只跑 `SnapshotStoreTest.*`，避免测试自身固定端口探测的并发竞态） | 旧二进制 **0/4 绿**；新二进制 **30/30 绿**（10 轮 × 3 并发） | `concurrent_ab/summary.txt`、`concurrent_ab/*.log` |
| `[snapshot_store]` 重试日志实际执行 | 顺序 30 次中 7 次首发 EACCES 均在第 2 次尝试成功；1 次在「2 进程并发跑全量」人为加压下 4 次尝试耗尽（见 §5 说明） | `win_runs*/`、`logs/tmpdir_isolation_evidence.txt` |

每进程独立临时目录的直接证据（并发 3 进程共享同一 `%TEMP%` 后残留）：

```
bustub_snapshot_state_test_p28180
bustub_snapshot_state_test_p68592
bustub_snapshot_state_test_p75220
```
旧二进制同场景只有一个固定根 `bustub_snapshot_state_test`（`logs/tmpdir_isolation_evidence.txt`）。

### 3.2 WSL（Ubuntu / g++ 15.2，独立树 `/home/administrator/t17-src` + `/home/administrator/t17-build`）

为避免扰动并行子代理的 WSL 构建，使用 T17 冻结树的私有副本；把改动后的 2 个文件同步进去（SHA 与工作区一致）后只重编相关目标：

| 场景 | 结果 | 证据 |
|---|---|---|
| **同测试 10 次顺序，每次独立干净 `TMPDIR`** | **10/10 PASS** | `wsl_new/summary.txt` |
| 10 轮 × 3 进程并发、共享 `TMPDIR`（`SnapshotStoreTest.*`） | **30/30 绿**（旧代码同场景 **1/15 绿**） | `wsl_new/`、`wsl_old_ab/summary.txt` |
| 最终状态复跑（A/B 后重新构建的二进制，SHA 与工作区一致） | **5/5 PASS** | `wsl_final/summary.txt` |
| Linux 分支行为不变证据 | GNU `g++ -E -P` 预处理 diff：**5 hunk / 18 行**，仅新增两个 `#else` 包装函数与 6 个调用点替换；新输出**不含** `kPublishRetry`/`sleep_for`/`[snapshot_store]`；所有 Linux 运行 **0 条** Windows-only 重试日志 | `logs/wsl_linux_branch_evidence.txt` |

### 3.3 WSL 相邻快照测试回归（新 store 代码，各 3 次）

| target | 结果 |
|---|---|
| `snapshot_state_test` | 3/3 次 × 10/10 PASS |
| `snapshot_test` | 3/3 次 × 1/1 PASS |
| `compaction_test` | 3/3 次 × 4/4 PASS |
| `crash_matrix_test` | 3/3 次 × 4/4 PASS |
| `chunked_snapshot_test` | 非集群 5 用例 3/3 次全绿；集群用例 `LeaderSendsSnapshotToLaggingFollower` 3 次中 1 次失败（该用例在**未含 T04 修复**的冻结树里本就偶发：旧 store 8/30 失败 vs 新 store 9/30 失败，见 `wsl_ab_chunked/summary.txt`）→ **不归因于本次改动** |

---

## 4. 回滚方法

```bash
cp "$TEMP/t17f_backup/snapshot_store.cpp.bak"      src/replication/snapshot_store.cpp
cp "$TEMP/t17f_backup/snapshot_state_test.cpp.bak" test/recovery/snapshot_state_test.cpp
# 重新构建 snapshot_state_test 即回到改动前状态
```

## 5. 说明 / 限制（不隐瞒）

1. **残余并发风险（既有、超出本任务范围）**：`snapshot_state_test` 的 server 用例用 `PickFreePort(19901/19911/19931/19941)`
   先探测再绑定，两个进程并发跑**全量**时仍可能抢同一端口（与 `%TEMP%` 无关）；本任务只修临时目录共享与 store 发布冲突，
   未改端口逻辑。修复后「全量 2 进程并发」仍会因此出现 server 用例失败；`SnapshotStoreTest.*` 并发 30/30 全绿。
2. **重试窗口 3×10ms 在极端人为加压下可能耗尽**：唯一一次耗尽发生在「2 进程并发跑全量 + Defender 实时扫描」时
   （`win_runs/conc_r5_a.log` 中有 `attempt 4/4 ... Permission denied`）。任务要求的「独立 `%TEMP%` 顺序 10 次」以及追加的
   20+5 次顺序运行均无失败（7 次首发 EACCES 全部 1 次重试内恢复）。若后续 CI 仍有残红，可考虑把窗口调大或把 `%TEMP%` 加入
   Defender 排除项；本次按任务卡「如 3×10ms」保持最小改动，未擅自扩大。
3. **共享 `build/` 的时效**：本证据的 Windows 构建发生在 10:21；此后并行子代理 T05 于 10:22–10:30 继续修改
   `tcp_transport.*`/`wal_writer.*`，因此 `build/` 相对最终工作区会再次变旧（属于并行任务的正常现象）。合并后需统一
   重建再跑全量 CI；本证据记录的构建时源码 SHA 见 `logs/src_hash_prebuild.txt`。
4. 证据包不含 `build/` 产物本身的哈希清单；可执行文件 mtime = `2026-11-27 10:21`，对应上述源码 SHA。

## 6. 证据索引（本目录）

| 路径 | 内容 |
|---|---|
| `snapshot_store_windows_retry.patch`、`snapshot_state_test_per_process_tmpdir.patch` | 两个文件的改动补丁（对 `%TEMP%\t17f_backup\*.bak` `patch -p1` 可逐字节还原当前文件） |
| `logs/sha256_before_after.txt`、`logs/SHA256_before.txt`、`logs/src_hash_pre/postbuild.txt` | 改动前后 / 构建前后 SHA256 |
| `logs/build_windows_snapshot_state_test.log` | Windows 构建日志（0 error / 0 warning） |
| `repro/` | 旧二进制 + 共享 `%TEMP%` 并发的红测复现（6/6 rc=1） |
| `win_runs/`、`win_runs20/`、`default_temp/` | Windows 顺序运行日志与 summary |
| `concurrent_ab/` | 共享 `%TEMP%` 并发 A/B（旧 0/4 绿 vs 新 30/30 绿） |
| `logs/tmpdir_isolation_evidence.txt` | 每进程唯一临时目录 / 旧固定目录对比 |
| `wsl_new/`、`wsl_final/`、`wsl_old_ab/` | WSL 顺序/并发/旧代码 A/B 日志 |
| `logs/wsl_linux_branch_evidence.txt` | Linux 预处理 diff（Windows-only 代码未进入 Linux 编译） |
| `wsl_siblings/`、`wsl_ab_chunked/` | WSL 相邻快照测试 + chunked 集群用例旧/新 A/B |
| `run_win_validation.sh`、`run_win_20x.sh`、`run_concurrent_ab.sh`、`wsl_*.sh`、`wsl_linux_branch_evidence.py` | 可复跑驱动脚本 |
