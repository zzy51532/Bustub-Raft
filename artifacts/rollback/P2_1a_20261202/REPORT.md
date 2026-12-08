# P2-1a 完成报告：`RaftTestHooks` 独立成头 + `monotonic_now` 收口（2026-12-02）

> **任务**：可读性 P2（[`49c`](../../../docs/整合/_drafts/49c_readability_p2.md) §2）**P2-1a / 方案 B1**——
> 把 `RaftDeps::monotonic_now`（`std::function`）收进独立 `RaftTestHooks`（raw fn + ctx），
> `RaftTestHooks` 独立成 `src/include/replication/raft_test_hooks.h`；**不改行为**。
> **边界**：不做 P2-1b（3 个生命周期 `std::function` → `RaftHostPort`）、不做 P2-2；不修既有 format 红。
> **回滚点**：[`artifacts/rollback/P2_1a_20261202/`](MANIFEST.md)（11 文件副本，`sha256sum -c` 11/11 OK）。

---

## 1. 结论（一句话）

P2-1a 已完成：新增 `raft_test_hooks.h`（83 行，12 个 raw 函数指针 + ctx，自带
`static_assert(trivially copyable)`），`raft_node.h` 删除 `RaftTestHooks` 定义与
`std::function monotonic_now`（891→850 行，`std::function` 4→3 且只剩生命周期回调），
`RaftNode::MonotonicNow` 改读 `deps_.test_hooks`（nullptr 回落 `steady_clock::now()`，
锁外调用契约不变），1 个测试改 static thunk+ctx（`test_hooks` 注入面 **0 个 `std::function`**）。
**28 崩溃点运行全绿**（33 PASS + 1 设计内 SKIP，0 FAILED）；5 个指定测试 68/69 PASS（唯一 SKIP 为
fork 子进程专用用例）；`verify_dir1.sh --static-only` / `verify_phase6.sh --static-only` **PASS**；
`ci.sh --quick` 只有 **format 阶段既有红**（10 个 P1-4 时代欠账，本批 +0 新增红），其余 11 行全 ok。

## 2. 改动清单（5 改 1 新；CMake 零改动）

| # | 文件 | 改动 | 行数/哈希变化 |
|---|---|---|---|
| 1 | `src/include/replication/raft_test_hooks.h` | **新建**：`RaftTestHooks` 结构体（`monotonic_now(void*)` + `monotonic_now_ctx` + 11 个崩溃点探针）、原 CONTRACT/WHY/28 点映射表原样搬移、`static_assert(std::is_trivially_copyable_v<...>)` 门禁 | 0 → 83 行 |
| 2 | `src/include/replication/raft_node.h` | 删 `RaftTestHooks` 定义 + 顶部映射注释 + `std::function<...> monotonic_now`；加 `#include "replication/raft_test_hooks.h"`；`RaftDeps` 只留 `RaftTestHooks test_hooks{}`；`test_hooks` 字段注释补一句类型来源 | 891 → 850 行（+3/−42）；sha `50c49160…` → `a7a24106…` |
| 3 | `src/replication/raft_node.cpp` | `RaftNode::MonotonicNow`：`if (deps_.monotonic_now) return deps_.monotonic_now();` → `const auto &hooks = deps_.test_hooks; if (hooks.monotonic_now != nullptr) return hooks.monotonic_now(hooks.monotonic_now_ctx);`（回落不变） | 421 → 422 行；sha `703974a6…` → `18837bda…` |
| 4 | `src/replication/raft_node_internal.h` | 注释 1 行：`raft_node.h 的 RaftTestHooks` → `raft_test_hooks.h 的 RaftTestHooks` | 44 行；sha `44d21521…` → `3c056464…` |
| 5 | `test/replica/term_vote_lease_safety_test.cpp` | `deps_.monotonic_now = [this]{ scoped_lock; SteadyNow(); }` → `deps_.test_hooks.monotonic_now = &NodeHarness::ClockThunk;` + `monotonic_now_ctx = this;`；新增 `static ClockThunk`（同锁同 `SteadyNow()`）+ 成员析构顺序注释；文件头注释同步。**CRLF 行尾保持** | 874 → 886 行（+18/−6）；sha `28603ea7…` → `46a42d50…` |
| 6 | `docs/整合/34_崩溃矩阵与恢复语义.md` | §7/§10 探针位置与类型名：`RaftDeps::RaftTestHooks` → `RaftTestHooks`（`raft_test_hooks.h`），文件清单加新头（49c 附录 B「P2-1a 必改」） | 585 行；sha `11bc1ffa…` → `8bf652dd…` |

**CMake/脚本零改动**（逐字节相同，diff 为空）：`CMakeLists.txt`、`src/CMakeLists.txt`、
`src/replication/CMakeLists.txt`、`src/bustub_replica/CMakeLists.txt`、`test/CMakeLists.txt`、
`scripts/linux/format_baseline.txt`——新头是 header-only，测试 target 由既有 glob 发现，
`format_baseline.txt` 的 `raft_node.h` clean 条目按内容每次真检（改后仍 clean），无需重建基线。

## 3. 方案 B1 步骤对照（49c §2.3）

| 步骤 | 落地 |
|---|---|
| Step 1 新头 ≤120 行、raw fn+ctx + 11 探针 + static_assert | ✅ 83 行；12 个 raw 函数指针（1 单调钟 + 11 探针）；`static_assert` 在头内 |
| Step 2 `raft_node.h` 收缩 | ✅ 删定义/注释/字段、改 include、保留 `test_hooks{}` |
| Step 3 `MonotonicNow` 读 `deps_.test_hooks`，nullptr 回落 | ✅ 代码与 §2.3 建议逐字一致 |
| Step 4 测试 static thunk+ctx（保留原 lambda 语义） | ✅ `ClockThunk` 同一把 `clock_mutex_` + 同一个 `clock_.SteadyNow()`；ctx=`this`，`node_` 先于 `clock_/clock_mutex_` 析构（成员声明顺序 + 注释） |
| Step 5 门禁与验证 | ✅ 见 §4；`grep` 门禁：`raft_node.h` 的 `std::function` 4→3、`monotonic_now`=0、`RaftTestHooks` 只剩字段；4 文件 `format_check --files` PASS |

**行为等价论证**：① 11 个崩溃探针字段名/签名/默认 nullptr 逐字未变，18 处 `deps_.test_hooks.*`
调用点未动；② `MonotonicNow` 仍是"调用方不得持 `latch_`"的锁外一次函数调用，无状态、无锁；
③ 生产路径从不设置钩子 → 两类注入在默认态都走 `steady_clock::now()`，行为一致；
④ `RaftDeps` 拷贝语义等价（`std::function` 拷贝 → 2 个平凡指针拷贝），ctx 生命周期由测试装配方
（`NodeHarness`）保证且优于原 lambda（原 lambda 捕获 `this`，风险相同）。

## 4. 验证证据（WSL2 Ubuntu / RelWithDebInfo / build-linux）

### 4.1 构建

```
cmake --build build-linux -j$(nproc) --target replicationd raftctl bustub-replica \
  term_vote_lease_safety_test crash_points_test recovery_determinism_test \
  query_read_index_test replication_protocol_test
→ [30/30] rc=0，1m56s
日志：artifacts/ci/p2_1a_20261202/after/build.log
```

### 4.2 测试（全量，0 FAILED）

| target | ran | PASSED | SKIPPED | FAILED |
|---|---|---|---|---|
| `term_vote_lease_safety_test` | 14 | 14 | 0 | 0 |
| `crash_points_test`（28 点全量） | 34 | 33 | 1（`ChildCrashWorkload`=fork 子进程专用，父进程侧按设计 SKIP） | 0 |
| `recovery_determinism_test` | 7 | 7 | 0 | 0 |
| `query_read_index_test` | 4 | 4 | 0 | 0 |
| `replication_protocol_test` | 10 | 10 | 0 | 0 |

日志：`artifacts/ci/p2_1a_20261202/after/<target>.log`；汇总 `tests_summary_accurate.txt`。

### 4.3 静态门禁 / format

| 命令 | 结果 |
|---|---|
| `bash scripts/linux/verify_dir1.sh --static-only` | **PASS**（checks: PASS=6 FAIL=0；18 PASS 行） |
| `bash scripts/linux/verify_phase6.sh --static-only` | **PASS**（9 PASS / 0 FAIL） |
| `bash scripts/linux/format_check.sh --files <本批 4 文件>` | **PASS**（4/4 符合 19.1.5） |
| `bash scripts/linux/format_check.sh`（ratchet 全 scope） | **rc=1，既有红 10 个**（与 P2-0 REPORT §7.2 及改动前复跑逐字一致；本批 +0 新增红，不强行修） |

format 红名单对比与双向证明：`artifacts/ci/p2_1a_20261202/proof/format_redlist_compare.txt`
（改动前 3 个 C++ 文件用同一 clang-format dry-run = clean；新头 clean；改后红名单与改前相同）。

### 4.4 `ci.sh --quick`（WSL2，08:48 → 08:52 ≈ 4 min）

```
build (pitr cli)  ok      p6 static gate    ok
build             ok      dir1 static gate  ok
unit tests        ok      crash matrix gate ok (28 pts: 25 real + 3 eq)
layer check       ok      online backup     ok
docs check        ok      p6 pitr e2e       ok
format check      FAILED  stress x10        ok
RESULT: FAILED（唯一 FAIL = format 既有红 10 个，非本批引入）
```

日志：`artifacts/ci/p2_1a_20261202/after/ci_quick.log`。**65 个既有 target 单测全 ok**，
崩溃矩阵门禁 ok（28 pts: 25 real + 3 eq），崩溃矩阵 target 真崩（full 模式）不在 `--quick` 口径内，
但本批已单独全量跑 `crash_points_test`（§4.2）。

### 4.5 P2-1a 专项自证（`proof/proof_report.txt`：**PROOF RESULT: PASS**）

- **A. `RaftTestHooks` trivially copyable**：独立 TU 编译期 `static_assert`
  （`is_trivially_copyable_v` / `is_trivially_destructible_v` / `is_standard_layout_v` /
  `sizeof == 13 * sizeof(void*)`）→ 运行 `sizeof=104, trivially_copyable=1, standard_layout=1`；
- **B. `std::function` 测试钩子 = 0**：新头 0 个；`raft_node.h` 仅剩 3 个 `std::function<bool()/void()>`
  生命周期回调（`is_server_thread` / `mark_server_thread` / `raft_start_allowed`，均非测试钩子）；
  旧 `std::function<...> monotonic_now` = 0，`raft_node.h` 中 `monotonic_now` 出现次数 = 0；
- **C. 28 崩溃点全绿**：`kPointStatus` 28 行、编号唯一、P/F/S/I/A = 6/6/5/7/4、等价覆盖 3 个
  （P-4/P-5/F-5）；`crash_points_test` 运行后 **28 个点用例 28/28 OK、0 FAILED**
  （名单 `proof/crash_points_ok_list.txt`）；
- **D. 新头规模/收缩**：83 行 ≤ 120；12 个 raw 函数指针字段；`RaftDeps` 测试字段只剩 `test_hooks{}`；
  `raft_node.h` 850 行 < 891。

## 5. 未做 / 已知边界

- **不做 P2-1b**：`RaftDeps` 仍有 3 个生命周期 `std::function`（`RaftHostPort` 化属 P2-1b，49c §8）；
- **不做 P2-2**（readiness 探针 / `replica_probe.*`）；
- **format 既有红 10 个不修**（lead 口径"不强行"；它们不在本批触碰面内，且已登记于 P2-0 REPORT）；
- 新头未加入 `docs/整合/41_文件结构与数据流图.md`（B1/B2 文档收口项，不在 P2-1a 字面清单内）；
- `format_baseline.txt` 中 `raft_node.cpp` 的 clean sha 条目仍是 P1-S0b 旧哈希（改前就已漂移、不是本批
  造成；ratchet 对 clean 文件按内容真检，不影响门禁）。

## 6. 回滚

```bash
bash artifacts/rollback/P2_1a_20261202/_meta/rollback.sh --yes
```

还原 11 个基线文件、删除本批新建的 `src/include/replication/raft_test_hooks.h`，并复核 sha256
（11/11）。回滚后建议复跑 §4.3 两条静态门禁 + 重建 target 复核。

## 7. 证据索引

| 类别 | 路径 |
|---|---|
| 回滚基线 | `artifacts/rollback/P2_1a_20261202/`（`MANIFEST.md` / `SHA256SUMS` / `FILELIST.tsv` / `_meta/diffs/` / `_meta/rollback.sh`） |
| 构建日志 | `artifacts/ci/p2_1a_20261202/after/build.log` |
| 测试日志 | `artifacts/ci/p2_1a_20261202/after/*_test.log` + `tests_summary_accurate.txt` |
| 门禁日志 | `artifacts/ci/p2_1a_20261202/after/{dir1_static,phase6_static,format_files_4,format_full}.log` |
| CI | `artifacts/ci/p2_1a_20261202/after/ci_quick.log` |
| 专项自证 | `artifacts/ci/p2_1a_20261202/proof/proof_report.txt`、`format_redlist_compare.txt`、`crash_points_ok_list.txt` |
| 改动前对照 | `artifacts/rollback/P2_1a_20261202/_meta/diffs/*.diff`（CMake/format_baseline 的 diff 为空） |
