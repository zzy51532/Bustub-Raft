# 49c · P2 结构清理（P1 拆分后）：测试钩子 / 探针 / 统一错误类型 / legacy 退场 / 结构门禁

> **性质**：方案文档。**本文件不改代码**；只定义"P1 拆分完成后"的 5 个结构清理包、每包的实施步骤、验收命令、回滚与估时。
> **前置**：P0（49a，README/代码地图/注释 banner）与 P1（49b，`tcp_transport.cpp` / `raft_node.cpp` 拆分）**均只写计划、未落代码**（2026-12-01 23:00 与两位并行作者确认）。本文按"P1 已执行或按其布局执行"写；若 P1 未执行，P2 步骤对拆分布局不敏感（每步都给出"拆分前/后"两套定位方式）。
> **基线**：2026-12-01 工作区（P1 未执行）实测事实，行号会漂移，**执行时按符号名 grep 定位**，不要盲信行号。
> **不变量（贯穿全文）**：不改 wire 帧格式/协议版本、不改 disk 字节格式、不改 `ReplicaServer` 61 兼容 API（P2-2 可选项除外且必须走 re-baseline 评审）、**崩溃矩阵 28 点能力零削弱**、不改既有错误文本字面量、不引入 C++20（仓库固定 C++17）。
> **目标读者**：作者本人照做（可逐条执行）+ 面试官（讲"我怎么在不破坏正确性门禁的前提下做结构清理"）。
> **路径约定**：仓库路径用行内代码（`src/...`、`scripts/...`），与 48c 一致；只链接已存在的文档，避免 lint_docs 失败。

---

## 0. 结论（TL;DR）

### 0.1 工作包总表（本批 / 可选 / 下批 / 不做）

| 编号 | 内容 | 优先级 | 估时 | 依赖 | 一句话验收 |
|---|---|---|---|---|---|
| **P2-0** | **预格式化**：把 P2 将触碰的 format `debt` 文件先独立格式化到 clean（避免机械 diff 混入结构 diff） | ★★★ 本批 | 0.3–0.5 人日 | P1 | `format_check.sh` 全 scope PASS 且仅目标文件 debt→clean |
| **P2-1a** | `RaftDeps::monotonic_now` 收进 `RaftTestHooks`（raw fn+ctx），`RaftTestHooks` 独立成头 | ★★★ 本批 | 0.5–1 人日 | P1、P2-0 | 28 崩溃点全绿 + `RaftTestHooks` trivially copyable |
| **P2-1b** | 3 个生命周期 `std::function` → `RaftHostPort` 虚接口 | ★ 下批 | 1 人日 | 生命周期代码稳定 | 本批**不做**，见 §8 |
| **P2-2a** | friend 探针改"独立 probe 文件"（`replica_probe.h/.cpp`），`ReplicaServer` 私有 friend 面收敛为 1 个类 | ★★★ 本批 | 0.5 人日 | P1、P2-0 | `verify_dir1.sh --static-only` S4/S6 全 PASS |
| **P2-2b** | 探针改只读 public 接口 + `public_api_61.txt` re-baseline | ★ 需作者批准 | 0.5 人日 + 评审 | 作者批准 | 本批**不做**，见 §8 |
| **P2-3 S0/S1** | 新增 `replication/status.h` + 单测 + 规则"新接口一律 `Status`" | ★★★ 本批 | 1 人日 | — | `status_test` 10+ 例 PASS；新代码无新 `std::string *error` |
| **P2-3 S2 试点** | 按簇迁移（试点：hard_state/config/startup + SnapshotStore） | ★★ 本批可选 | 2–2.5 人日 | S0 | 试点簇旧接口仅剩 inline 适配器 |
| **P2-3 S2 其余** | 其余 4 簇（WAL/归档/raft/app） | ★ 下批 | 3–4 人日 | 试点结论 | 见 §4.4 分簇表 |
| **P2-4 L1–L4** | `replicated_wal` 移入 `legacy/` + CMake 开关（先默认 ON）+ `LogManager` 指针收口 | ★★ 本批 | 2 人日 | P1 | `-DBUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 可构建生产 target |
| **P2-4 翻默认 OFF** | 双构建 CI + 覆盖率口径重算 | ★★ 本批末 | 0.5–1 人日 | L1–L4 | 默认构建 57 target 全绿 + legacy job 35 用例全绿 |
| **P2-4 退场** | 删 `LogManager` 指针/端口 + 重写 35 个 legacy 用例 | ☆ 不做 | 5–10 人日 | 另立 Phase | 见 §8 |
| **P2-5a** | `code_shape_check` 门禁（函数长度/嵌套/文件长度/TODO/错误 API ratchet）+ CI 接线 | ★★★ 本批 | 1–1.5 人日 | P1 | `ci.sh --quick` 新增 1 个阶段 PASS |
| **P2-5b** | format 增量治理（`--update-baseline` 只能减债）| ★★ 本批 | 0.5 人日 | a | 债务文件数只减不增 |
| **P2-5c** | 命名门禁（新代码 kCamel/PascalCase/snake_case_）+ 补 C1 静态门禁 | ★★ 本批 | 0.5–1 人日 | a | 新文件 0 违规；`src/**` 不 include crash_point |

**本批合计 ≈ 9–12 人日**（含 P2-0 预格式化、B0 基线与试点；不含 §8 不做项）。

### 0.2 预期结束状态（可量化的"结构债"变化）

| 指标 | 现状（2026-12-01） | P2 后目标 | 由谁负责 |
|---|---:|---:|---|
| `RaftDeps` 内 `std::function` 测试钩子 | 1（`monotonic_now`） | **0**（测试钩子全在 `RaftTestHooks`） | P2-1a |
| `RaftTestHooks` 定义位置 | `raft_node.h` 内（889 行头的一部分） | 独立 `raft_test_hooks.h`（≤120 行） | P2-1a |
| `ReplicaServer` 私有 friend 声明 | 1 个自由函数（返回类型来自 readiness.h） | 1 个 friend class（probe 头自包含） | P2-2a |
| `readiness.cpp` 依赖 `tcp_transport.h` | 是（为 probe） | **否**（纯判定 TU） | P2-2a |
| legacy `replicated_wal` 编译进生产/默认构建 | 已不链接生产，但文件在 `src/replication`、默认测试集 35 用例 | 移入 `legacy/`，开关默认可关，双构建验证 | P2-4 |
| `bool + std::string *error` 声明（scope 头文件） | 153 | 本批 −15（试点 2 簇）；终局 0 | P2-3 |
| 新代码错误接口 | 无统一类型 | `Status` 为唯一新接口错误类型 | P2-3 S0/S1 |
| 函数 >120 行的新违规 | 无门禁（现有长函数清单见 §6.1，仅 `raft_node.cpp` 就有 5 处 >120 行） | 新/changed 文件 0 新增；存量进基线 | P2-5a |
| format 债务（scope 170 文件） | 79 clean / 91 debt；P2 触碰文件里 8 个是 debt | debt 只减不增；P2 触碰文件全部 clean（相对执行时基线 debt −8） | P2-0（预格式化）/ P2-5b |
| C1 静态门禁（生产不 include crash_point.h） | **只写在注释里，未实现** | 脚本化，CI 每轮跑 | P2-5c |

### 0.3 三条硬规则

1. **先门禁、后重构**：任何"结构清理"提交必须先让 P2-5a 的门禁能跑（否则改着改着就回退）。但门禁脚本先以"基线+只收紧"方式落地，避免一上来全红。
2. **每包一个可独立回滚的批次**：仓库**没有 git**（`git status` = not a git repository），回滚只能靠 `artifacts/rollback/` 基线（沿用 R0b/R3 的 MANIFEST+SHA256SUMS 惯例，见 §7.3）。所以每批开始前先冻结触发文件。
3. **崩溃矩阵是红线**：28 点（25 真崩 + 3 等价）任何一项因结构改动失效 = 该批回滚，不得以"行为没变"为由豁免。改动 `RaftDeps`/hook 字段名必须在同一提交更新 `test/recovery/crash_points_test.cpp` 的字段访问，并跑 §2.4 的核对表。

---

## 1. 前置、边界与基线

### 1.1 与 P0 / P1 的分工（已与两位并行作者对齐）

| 工作 | P0（49a）负责 | P1（49b）负责 | 本文 P2（49c）负责 |
|---|---|---|---|
| 文档/注释入口 | README + `docs/代码阅读地图.md` 大文件分段读法 + legacy 清单；`sql_state_machine.cpp` 8 条 WHY/CONTRACT；`replicated_wal.cpp` legacy banner | — | 结构门禁文档回填（§7.4） |
| 文件拆分 | **不拆** | `tcp_transport.cpp` / `raft_node.cpp` 纯 `.cpp` 拆分 + 新内部头 + CMake 源列表 + 门禁重指（**不改公有头、不动 friend/RaftDeps**） | 拆分**后**的测试钩子/探针/错误类型/legacy/门禁 |
| `RaftDeps` / `RaftTestHooks` | 不碰 | **原位置不动**（明确约定） | P2-1a 收口（改 `raft_node.h` 与新 `raft_test_hooks.h`） |
| `friend ProbeReplicaServer` | 不碰 | 不碰（`tcp_transport.h` 逐字不动） | P2-2a 收敛为 friend class（private 段小改，公有段不动） |
| 错误类型 | 不碰 | 不碰 | P2-3 |
| legacy `replicated_wal` | 只加 banner/文档标注 | 不碰 | P2-4 目录迁移 + CMake 开关 + `LogManager` 指针 |
| 门禁脚本 | **不新增、不改** `format_check.sh`/`format_baseline.txt`，只跑一次 | 门禁重指（S5 wire 路径）| P2-5 新增 `code_shape_check`、format 收紧、C1 门禁 |
| 函数长度/嵌套/命名 | 不做 | 不做（只保证新文件 clean） | P2-5 |

> **顺序建议**：P0 → P1 → P2。P0/P1 都是"低冲突面"（P0 只改文档+两个注释文件；P1 只改 `.cpp`/CMake），P2 会改 `raft_node.h`、`tcp_transport.h`、CMake、脚本，必须放在最后，否则 P1 的拆分要反复 rebase（无 git，rebase 成本高）。

### 1.2 P1 目标布局 → P2 落点映射（来自 49b 并行方案）

| P1 新文件（`src/replication/`，内部头不进 `src/include`） | 对 P2 的意义 |
|---|---|
| `socket_internal.h`、`socket_posix.cpp`、`socket_win32.cpp` | P2-5 文件长度/命名门禁的首批"新文件"（必须首次即 clean） |
| `wire_codec.cpp`（MsgType/ByteWriter/Reader/帧 + 39 组 Encode/Decode） | P1 需同步重指 `verify_dir1.sh` S5 的 `tcp_transport.cpp` 路径；P2 不动 wire |
| `replica_server.cpp`（装配/生命周期/Facade 转发） | P2-2a 的 probe 定义与它同目录；P2-1b（若做）`RaftHostPort` 实现落这里 |
| `replica_server_serve.cpp`（ServeLoop/ServeConnection/Apply） | P2-5 的长函数基线（现 266 行 `ServeConnection` 会迁入） |
| `tcp_transport.cpp`（SocketHandle + TcpTransport 客户端，≈690 行） | 拆分后应低于 P2-5 文件长度阈值，作为"达标样例" |
| `raft_election.cpp` / `raft_replication.cpp` / `raft_apply.cpp` / `raft_snapshot.cpp` / `raft_recovery.cpp` / `raft_read.cpp` | P2-1a 的 18 处 `deps_.test_hooks` 调用点会分散到这些文件；迁移按 `grep -n "deps_.test_hooks"` 全改即可 |
| `raft_node_internal.h`（放 `InvokeTestHook` 模板） | P2-1a 的新 `raft_test_hooks.h` 由它 include（或反向：`raft_test_hooks.h` 只放结构体，`raft_node_internal.h` 放模板） |

> P1 明确"`tcp_transport.h` / `raft_node.h` 的公有/私有声明逐字不动"，所以 **P2-1a / P2-2a 改头文件不会与 P1 的拆分冲突**（P1 只改 `.cpp`），但必须在 P1 落盘后再做，避免同一 `raft_node.cpp`/`tcp_transport.cpp` 的写冲突。

### 1.3 不可破坏的不变量（自查表）

| # | 不变量 | 机器校验位置 | P2 影响面 |
|---|---|---|---|
| I1 | wire：`kMagic=0x314C5242`、帧头 `kProtocolVersion=3`、帧头单处写+顺序 | `scripts/linux/verify_dir1.sh` S5；`artifacts/ci/p5_s1_baseline/wire_constants.txt` | 无（P2 不碰 wire；P1 迁文件后要重指 S5 路径） |
| I2 | disk：WAL/Snapshot/HardState/SqlCommand/SQP5 25 文件 sha256 不变 | `verify_dir1.sh` S3；`artifacts/ci/p5_s1_baseline/disk_format.sha256` | 无（P2-3 只改内存错误表示） |
| I3 | `ReplicaServer` 公有声明 65 条 = 61 兼容 + 4 构造/析构/拷贝 | `verify_dir1.sh` S4；`artifacts/ci/t16_s6/public_api_61.txt` | P2-2a 不新增公有声明（只改 private friend 行） |
| I4 | 崩溃矩阵 28 点（25 真崩 + 3 等价）与 7 个 target | `ci.sh` "crash matrix gate"（行数/等价数/doc34 行数/TARGETS） | P2-1a 必查；P2-3/P2-4 不碰 |
| I5 | `/readyz` 唯一判定 + 两入口统一 + 三类测试 | `verify_dir1.sh` S6；`test/replica/replica_app_test.cpp` 用例名 | P2-2a 必查 |
| I6 | 错误文本字面量（测试 `find("...")` 依赖） | 测试断言（约 311 处错误文本断言） | P2-3 必须逐字保留 |
| I7 | 生产 `src/**` 不 include `test/support/crash_point.h`、测试钩子默认全 nullptr | **当前无脚本（C1 门禁只写在注释）** | P2-5c 补齐 |
| I8 | 现有 CI 门禁不降级：65 target、format 真实执行、coverage 行 ≥83.7% | `scripts/linux/ci.sh` | P2-4 翻默认 OFF 会改 target 数，必须同步文档与覆盖率口径 |

### 1.4 事实基线（2026-12-01，可复现）

| 事实 | 数值 | 采集命令 |
|---|---:|---|
| `RaftDeps` 成员 | 17 = 11 裸指针 + 1 函数指针 + 4 `std::function` + 1 `RaftTestHooks` | `sed -n '86,163p' src/include/replication/raft_node.h` |
| `RaftDeps` 内 `std::function` | 4（`monotonic_now` / `is_server_thread` / `mark_server_thread` / `raft_start_allowed`） | `grep -n "std::function" src/include/replication/raft_node.h` |
| `RaftTestHooks` 探针 | 11 个裸函数指针 | `sed -n '64,82p' src/include/replication/raft_node.h` |
| `deps_.test_hooks` 调用点 | 18（raft_node.cpp） | `grep -c "deps_.test_hooks" src/replication/raft_node.cpp` |
| 测试侧 hook 赋值点 | 8（3 个文件 + `Deps() = deps` 拷贝） | `grep -rn "Deps().test_hooks\|Deps() = deps" test` |
| `monotonic_now` 使用点 | 2（raft_node.cpp 读 / term_vote_lease_safety_test.cpp 写） | `grep -rn "monotonic_now" src test` |
| 崩溃矩阵 | 28 点（P6/F6/S5/I7/A4）= 25 真崩 + 3 等价；`crash_points_test` 34 例 | `docs/整合/34`；`grep -cE "^    \{CrashPointId::k(P\|F\|S\|I\|A)[0-9]," test/recovery/crash_points_test.cpp` |
| readiness 探针 | 读 3 个信号（fenced/raft_started/has_leader），实现 7 行 | `sed -n '66,72p' src/replication/readiness.cpp` |
| friend 声明 | 1 处（private 段） | `grep -n "friend auto ProbeReplicaServer" src/include/replication/tcp_transport.h` |
| include `tcp_transport.h` 的 TU | 46 | `grep -rln '#include "replication/tcp_transport.h"' src tools test \| wc -l` |
| `bool + std::string *error` 声明（scope 头） | 153 | `grep -rn "std::string \*error" src/include/replication src/include/recovery src/include/bustub_replica \| wc -l` |
| 其中全仓出现（含 .cpp/测试） | 350 | 同上加 `src/replication src/recovery src/bustub_replica` |
| `-> bool` 声明（scope 头） | 295 | `grep -rn "auto .*-> bool" src/include/replication src/include/recovery src/include/bustub_replica \| wc -l` |
| 测试 `&error` 调用点 | 1069 | `grep -rn "&error" test \| wc -l` |
| 错误文本断言 | ≈311 | `grep -rn "Error().find\|error.find\|error\." test/recovery test/replica \| wc -l` |
| `throw` in replication/recovery/bustub_replica | **0** | `grep -rn "throw " src/replication src/recovery src/bustub_replica \| wc -l` |
| `replicated_wal.cpp` | 1207 行；独立库 `bustub_legacy_replication` | `wc -l src/replication/replicated_wal.cpp`；`sed -n '71,90p' src/CMakeLists.txt` |
| legacy 测试 | 8 文件 / 35 个 `TEST` | `grep -l "replicated_wal.h" test/recovery/*.cpp`；`grep -c "^TEST" ...` |
| `LogManager` 可选指针生产调用点 | 0（只有测试 `AttachReplicatedWal`） | `grep -rn "AttachReplicatedWal" src test tools` |
| `WaitForReplicated` 生产调用点 | 2（`transaction_manager.cpp:199,248`） | `grep -rn "WaitForReplicated" src` |
| 长函数（>120 行，P1 前基线） | raft_node.cpp 5 处（最长 `RecoverFromWal` 216）| `python` 扫描，见附录 A |
| 最长的单函数 | `ReplicaServer::ServeConnection` ≈266 行（1854–2125） | 同上 |
| 最大嵌套 | `WalWriter::Loop` 花括号深度 8、137 行 | 同上 |
| format 基线 | scope 170 文件：79 clean / 91 debt；clang-format 固定 19.1.5 | `grep -cE "^(clean\|debt) " scripts/linux/format_baseline.txt` |
| 超 120 列行 | 12（都在 debt/未格式化文件） | 附录 A 脚本 |
| TODO/FIXME（scope） | 2 | `grep -rn "TODO\|FIXME\|HACK" src/replication src/bustub_replica src/include/... \| wc -l` |

### 1.5 协作与写范围（Agent Teams 注意事项）

- **无 git**：不要写"revert 某个 commit"；回滚 = 从 `artifacts/rollback/P2_Bn_<date>/files/` 拷贝回 + `sha256sum -c`（§7.3）。
- **同一文件只允许一个写手**：P2-1a（`raft_node.h`、新 `raft_test_hooks.h`、3 个测试文件）与 P2-2a（`readiness.*`、`tcp_transport.h`、`replica_readiness.cpp`、新 `replica_probe.*`）文件不重叠，可并行；P2-3/P2-4/P2-5 均应在 B1 之后再动，避免"头文件/CMake/脚本"互相踩。
- **每批结束必须留证据**：`artifacts/ci/p2_bn_<date>/`（日志 + SUMMARY.md），格式仿 `artifacts/p1_4/`（`ci_quick.log` / `ci_quick.rc.txt` / `summary/`）。

### 1.6 P2-0 预格式化：format ratchet 的连带成本（必须先处理）

**事实**：`scripts/linux/format_check.sh` 的 ratchet 规则是"`debt` 文件内容一变（sha256 变）就必须 clang-format 干净"。而 P2 要触碰的文件里 **8 个是 debt**（它们现在本来就不符合 120 列/格式）：

| P2 包 | debt 文件（`format_baseline.txt` 行号） | 用途 |
|---|---|---|
| P2-1a | `src/include/replication/raft_node.h`(:46)、`src/replication/raft_node.cpp`(:83)、`test/replica/term_vote_lease_safety_test.cpp`(:166) | 测试钩子收口 |
| P2-2a | `src/include/replication/tcp_transport.h`(:63)、`src/include/replication/readiness.h`(:50)、`test/replica/replica_app_test.cpp`(:150) | friend 探针 |
| P2-3 试点 B | `src/include/replication/snapshot_store.h`、`src/replication/snapshot_store.cpp` | 错误类型试点 |
| P2-4 | `src/include/replication/replicated_wal.h`(:52) | 迁移后新路径必须 clean |
| （P1 交叉） | `src/replication/raft_node.cpp`(:83)、`src/replication/tcp_transport.cpp`(:97)（P1 拆分直接重写这两个文件） | **P1 独家处理**：49b 已定稿新增 **S0b 预格式化（P1 范围）**——先 `clang-format -i` 这两个大 `.cpp`、自证纯格式（去空白/注释 token 相等）、`--update-baseline`（debt 91→89）、`ci.sh --quick` 行为不变，再拍"格式化后布局快照"做逐函数逐字节等价；P2 不重复格式化这两文件 |

**风险（若不处理）**：`raft_node.h` 889 行 / `tcp_transport.h` 627 行 / 测试文件几百行的**纯格式重排**会和结构 diff 混在同一提交里，review 无法区分"改语义"还是"改空白"，回滚粒度也变差；且 Windows 本机默认没有 clang-format 19.1.5（CI 在 Linux 上真实执行），本机改完无法自证。

**方案**：独立批次 **P2-0（B0 之后、B1 之前）**，只做格式化，不碰逻辑：
```bash
# 1) 在 Linux/CI 环境（或 WSL 的 build-linux 环境）安装固定版本
bash scripts/linux/install_clang_format.sh          # 固定 19.1.5；本机已有则跳过
# 2) 只格式化 P2 将要碰的 debt 文件（P1 未处理的大 .cpp 由 P1 自己先格式）
CF="$(command -v clang-format || echo "$HOME/.local/bin/clang-format")"
"$CF" -i src/include/replication/raft_node.h \
         src/include/replication/tcp_transport.h \
         src/include/replication/readiness.h \
         src/include/replication/snapshot_store.h src/replication/snapshot_store.cpp \
         src/include/replication/replicated_wal.h \
         test/replica/term_vote_lease_safety_test.cpp test/replica/replica_app_test.cpp
# 3) 验证：文件级 PASS；baseline 把目标条 debt→clean（debt 数量必须下降，不允许新增）
bash scripts/linux/format_check.sh --files <上面 8 个文件>
bash scripts/linux/format_check.sh --update-baseline
grep -cE "^(clean|debt) " scripts/linux/format_baseline.txt   # 预期 170 条不变，debt 减少 8 条
# 4) 证明"仅格式变化、行为不变"：quick CI 全绿
bash scripts/linux/ci.sh --quick
```
- 验收：`format_check.sh` 全 scope PASS；`format_baseline.txt` 中目标文件 debt→clean 且 debt 数**相对执行时基线减少 8 条**（若 P1 先行已把 `raft_node.cpp`/`tcp_transport.cpp` 还掉，则 91→81；否则 91→83），不得新增任何 debt 条目；`ci.sh --quick` PASS（行为未变）。
- 与 P1 的交叉（**2026-12-01 已与 49b 作者确认并写入 49b**）：P1 先执行自己的 **S0b 预格式化（P1 范围）**——`raft_node.cpp`/`tcp_transport.cpp` 两文件 debt→clean（debt 91→89），再纯移动拆分，并保证 S0b 之后 `format_check.sh` 始终绿（新文件随建随格式化）；**P2 不重复格式化这两文件**，P2-0 只处理其余 8 个 debt 文件（清单见上表）。两份清单不重叠，执行顺序 P1 → P2。另：预格式化会让行号整体漂移，本文引用 P1 后路径时**只用文件名 + 函数名**，不写行号（附录 B 的"P1 前"行号仅供 P1 前定位）。
- 估时：0.3–0.5 人日（格式化 + quick CI + baseline 记录）；已计入 §0.1 的 P2-0 行。

---

## 2. P2-1 RaftDeps：`std::function` 测试钩子收进 `RaftTestHooks`

### 2.1 现状（问题陈述）

`RaftDeps` 现在混了四类东西：

1. **生产借来依赖**（11 裸指针 + 1 函数指针）：`wal_storage` / `hard_state` / `state_machine_host` / `wal_writer` / `snapshot_file` / `snapshot_store` / `snapshot_service` / `install_snapshots_total` / `stopping` / `snapshot_send_latency` / `lifecycle_latch` / `fill_append_entries`；
2. **测试时钟注入**：`std::function<steady_clock::time_point()> monotonic_now`（`raft_node.h:130`）——**这是测试钩子，却和生产依赖平铺在一起**，且需要 `<functional>`、可堆分配、不可平凡拷贝；
3. **宿主生命周期回调**：`is_server_thread` / `mark_server_thread` / `raft_start_allowed`（`raft_node.h:146,148,154`）——实现全在 `ReplicaServer`（`tcp_transport.cpp:1275-1283`），是生产回调不是测试钩子；
4. **测试崩溃点钩子**：`RaftTestHooks test_hooks{}`（`raft_node.h:162`，结构体定义在 `:64-82`）。

问题：第 2 类本该在第 4 类里；现在 `RaftDeps` 同时承载"生产依赖 + 测试注入"，可读性差、测试装配散（`monotonic_now` 在 deps 顶层、`test_hooks` 在 deps 里套一层），且 `RaftTestHooks` 的大段契约注释把 `raft_node.h` 撑到 889 行的头部。

### 2.2 目标态与方案比较

**目标态**：`RaftDeps` 里**测试相关字段只剩 `RaftTestHooks test_hooks{}` 一个**；`RaftTestHooks` 独立成 `src/include/replication/raft_test_hooks.h`，包含全部测试注入（11 个崩溃探针 + 可注入单调钟）；`RaftDeps` 只留生产依赖。

| 方案 | 做法 | 改动量 | 收益 | 风险 | 结论 |
|---|---|---|---|---|---|
| **B0（降级）** | `RaftTestHooks` 里加 `std::function<steady_clock::time_point()> monotonic_now{}`，字段直接从 `deps_.monotonic_now` 变 `deps_.test_hooks.monotonic_now` | 源码 2 处 + 测试 1 行 | 测试注入收进一个袋子 | 仍带 `<functional>`/堆分配；`RaftTestHooks` 不可平凡拷贝 | 排期紧时可用 |
| **B1（推荐）** | `RaftTestHooks` 里加 raw 函数指针 + ctx：`time_point (*monotonic_now)(void *ctx)` + `void *monotonic_now_ctx`；`RaftTestHooks` 独立头 + `static_assert(trivially_copyable)` | 源码 2 处 + 测试 1 处（加 10 行 thunk） | 测试钩子全部是 POD 指针；无 `<functional>`、无堆分配；可用 static_assert 门禁 | 测试要写 static thunk | **本批做 B1** |
| **B2（可选）** | `RaftDeps` 持有 `const RaftTestPorts *test{nullptr}` 抽象接口，测试在 `test/support/` 实现（可继续用 lambda） | 新接口 + 4 个测试 harness + 生命周期约定 | 生产头里没有测试数据 | 指针所有权/生命周期约定；多一层虚调用（非热路径） | 留到 §8 再议 |

**生命周期 3 个 `std::function`** 属于第 3 类，**不塞进 RaftTestHooks**（它们不是测试钩子）。可选做法 P2-1b：转成 `RaftHostPort` 虚接口（`IsServerThread()` / `MarkServerThread()` / `RaftStartAllowed()`），让 `RaftDeps` 彻底无 `std::function`。收益是"RaftDeps 变纯指针结构"，但要动 B6/T05 生命周期契约（`tls_server_thread`、`lifecycle_`、`shutdown_done_`），风险中等——**本批不做**，理由见 §8。

### 2.3 方案 B1 实施步骤（建议一个提交，可独立回滚）

**Step 1：新建 `src/include/replication/raft_test_hooks.h`**（≤120 行）：

```cpp
//===----------------------------------------------------------------------===//
//                         BusTub — src/include/replication/raft_test_hooks.h
// 定位：RaftNode 的测试注入面（崩溃点探针 + 可注入单调钟）；生产默认全 nullptr，零行为变化。
// CONTRACT: 回调一律锁外/短临界区调用、不得重入 RaftNode；回调实现由 test/support 拥有。
//           ctx 指针由测试装配方拥有，必须比 RaftNode 活得久（只借用，不析构）。
// TEST HOOK: 28 点崩溃矩阵映射见 docs/整合/34_崩溃矩阵与恢复语义.md（本节头保留原映射表）。
//===----------------------------------------------------------------------===//

#pragma once
#include <chrono>
#include <type_traits>

namespace bustub::replication {

struct RaftTestHooks {
  // ---- 可注入单调钟（方向一 C5）：nullptr = std::chrono::steady_clock::now() ----
  std::chrono::steady_clock::time_point (*monotonic_now)(void *ctx){nullptr};
  void *monotonic_now_ctx{nullptr};

  // ---- 崩溃矩阵探针（原样搬移，字段名/签名一概不改）----
  void (*before_wal_append)(int index){nullptr};
  void (*after_wal_append)(int index){nullptr};
  void (*follower_before_wal_write)(int last_index){nullptr};
  void (*follower_after_rewind)(int last_index){nullptr};
  void (*follower_after_wal_fsync)(int last_index){nullptr};
  void (*on_install_stage)(int stage){nullptr};
  void (*mid_apply_batch)(int index, int applied_in_batch){nullptr};
  void (*after_apply_before_last_applied)(int target){nullptr};
  void (*after_apply_before_reply)(int index){nullptr};
  void (*after_apply_before_ack)(bool success, int index){nullptr};
  bool (*hard_state_save_fail)(int term, int voted_for){nullptr};
};

// P2-1a 门禁：测试注入面必须可平凡拷贝（不能偷偷塞 std::function/智能指针进来）。
static_assert(std::is_trivially_copyable_v<RaftTestHooks>);

}  // namespace bustub::replication
```

**Step 2：`raft_node.h` 收缩**：
- 删除 `RaftTestHooks` 结构体定义（原 `:64-82`）与顶部映射注释（移到新头，保留 doc34 链接）；
- `#include "replication/raft_test_hooks.h"`；
- `RaftDeps` 删除 `std::function<...> monotonic_now;`（原 `:130`），保留 `RaftTestHooks test_hooks{};`。

**Step 3：`raft_node.cpp`**：
```cpp
auto RaftNode::MonotonicNow() const -> std::chrono::steady_clock::time_point {
  const auto &hooks = deps_.test_hooks;
  if (hooks.monotonic_now != nullptr) {
    return hooks.monotonic_now(hooks.monotonic_now_ctx);
  }
  return std::chrono::steady_clock::now();
}
```
其余 18 处 `deps_.test_hooks.*` **不改**（字段名不变）。文件头注释 `:48` 的 `raft_node.h 的 RaftTestHooks` 改成 `raft_test_hooks.h 的 RaftTestHooks`。

**Step 4：测试侧唯一改动** `test/replica/term_vote_lease_safety_test.cpp`：
```cpp
// 原：deps_.monotonic_now = [this]() { std::scoped_lock lock(clock_mutex_); return clock_.SteadyNow(); };
deps_.test_hooks.monotonic_now = &NodeHarness::ClockThunk;
deps_.test_hooks.monotonic_now_ctx = this;

// NodeHarness 内新增（static，ctx=this）：
static auto ClockThunk(void *ctx) -> std::chrono::steady_clock::time_point {
  auto *self = static_cast<NodeHarness *>(ctx);
  std::scoped_lock lock(self->clock_mutex_);
  return self->clock_.SteadyNow();
}
```
生命周期安全：`NodeHarness` 中 `node_`（成员声明在 `clock_`/`clock_mutex_` 之后）先析构，随后 `deps_`、最后 `clock_`，ctx 不会悬空（当前声明顺序即满足；在该文件加一行注释说明）。

**Step 5：门禁与验证**
- `grep -c "std::function" src/include/replication/raft_node.h`：4 → **3**（只剩生命周期回调）；`grep -n "monotonic_now" src/include/replication/raft_node.h` 应为 0；
- `grep -n "RaftTestHooks" src/include/replication/raft_node.h` 只剩 include + `test_hooks` 字段；
- 崩溃矩阵核对（§2.4 表）；
- `bash scripts/linux/format_check.sh --files src/include/replication/raft_test_hooks.h src/include/replication/raft_node.h test/replica/term_vote_lease_safety_test.cpp` 必须 PASS（新头一次就 clean；`raft_node.h`/测试文件已由 P2-0 预格式化）。

**拆分前/后定位差异**：P1 后 `deps_.test_hooks` 调用点分散在 `raft_*.cpp`，本步第 3 项改为 `grep -rln "deps_.test_hooks" src/replication` 全改；`MonotonicNow` 若被 P1 挪进 `raft_read.cpp`/`raft_election.cpp`，按符号名找。

### 2.4 崩溃矩阵能力保持核对表（逐点）

| 崩溃点类 | 触发通道 | 本次改动影响 | 核对方式 |
|---|---|---|---|
| P-1/P-3（leader WAL） | `RaftTestHooks::before_wal_append` / `after_wal_append` | 字段名/签名不变，`SetHooks` 赋值路径不变 | `CrashPointsTest` 34 例全跑 |
| F-1/F-2/F-3 | `follower_*` 三个探针 | 同上 | 同上 |
| I-7 | `on_install_stage` | 同上（`install_atomicity_test` 直接改字段也仍编译） | `install_atomicity_test` |
| A-1…A-4 | `mid_apply_batch` / `after_apply_before_*` | 同上 | `term_vote_lease_safety_test` 2 例 + `crash_points_test` |
| I4/I5 软故障 | `hard_state_save_fail` | 同上 | `term_vote_lease_safety_test` |
| S-1/S-4、I-1…I-6、P-2、I-5 | **不经过 `RaftTestHooks`**（`SnapshotContext::test_stage` / `SnapshotStore::SetTestStageHook` / `WalLog::SetTestResetHook` / `WalWriter::SetIoTestHook`） | 不碰 | 原测试不动 |
| 时钟注入（lease/选举语义） | `RaftTestHooks::monotonic_now`（新位置） | 字段路径变 1 处 | `term_vote_lease_safety_test` 全量 |

验收命令（Windows 本机）：
```bash
cmake --build build --target crash_points_test crash_matrix_smoke_test wal_ack_durability_test \
  snapshot_atomicity_test install_atomicity_test recovery_determinism_test term_vote_lease_safety_test
for t in crash_points_test crash_matrix_smoke_test wal_ack_durability_test snapshot_atomicity_test \
         install_atomicity_test recovery_determinism_test term_vote_lease_safety_test; do
  ./build/test/$t.exe --gtest_brief=1 || exit 1
done
```
Linux（CI 口径）：`bash scripts/linux/ci.sh --quick`；`./build-linux/test/crash_points_test --gtest_list_tests | grep -cE "^  "` 应 ≥28。
静态门禁：`bash scripts/linux/verify_dir1.sh --static-only`（S1/S2 崩溃点登记、S6 readyz 不受影响）。

### 2.5 风险 / 测试 / 回滚 / 估时 / 优先级

| 项 | 内容 |
|---|---|
| **风险** | ① ctx 生命周期悬空（中，缓解：`NodeHarness` 析构顺序注释 + 只允许"比 node 活得久"的对象，`crash_points_test` 的 `deps_` 是局部/成员拷贝，检查所有 `Deps() = deps` 拷贝点）；② 测试侧漏改 `monotonic_now`（低，gr…编译即报，grep 兜底）；③ `raft_node.h` 变短后包含顺序变化导致隐式 `<functional>` 依赖暴露（低，`tcp_transport.h` 等自己 include `<functional>`，编译验证即可） |
| **测试** | 上表 7 target + `verify_dir1.sh --static-only` + `raft_node_test` / `raft_p0_regression_test`（RaftDeps 装配语义回归） |
| **回滚** | 恢复 `raft_node.h/.cpp`、删除 `raft_test_hooks.h`、恢复 `term_vote_lease_safety_test.cpp`（基线 `artifacts/rollback/P2_B1_<date>/`）；崩溃矩阵 gate 复跑 |
| **估时** | 0.5–1 人日（含测试装配 + 全量崩溃矩阵跑一遍） |
| **优先级** | ★★★ 本批必做（低风险、后续 P2-3/P2-5 都受益：头文件收口后单文件行数/依赖都更可控） |

---

## 3. P2-2 friend 探针：readiness / ReplicaServer

### 3.1 现状与"为什么不能直接加 public 方法"

现状链路：

```text
tools/replicationd 或 ReplicaBuilder
  → InstallReadinessRoute(http, app, sql_sm)                 （bustub_replica/replica_readiness.cpp）
  → EvaluateReadiness(app, sql_sm) → CollectReadinessInputs
  → ProbeReplicaServer(ReplicaServer &)                       （readiness.cpp:66-72，7 行）
       server.raft_node_.InstallFenced()   ← RaftNode 公有 const
       server.raft_node_.RaftStarted()     ← RaftNode 公有 const
       server.LeaderId() >= 0              ← ReplicaServer 公有
```

- `ReplicaServer::raft_node_` 是 private，所以 `ProbeReplicaServer` 是 `friend`（`tcp_transport.h:362-364`，private 段）；
- `tcp_transport.h` 为了这个返回类型 **include 了 `readiness.h`**（`:36`）；`readiness.cpp` 为了定义 probe **include 了 627 行的 `tcp_transport.h`**——"纯判定层"反向依赖了 Facade；
- 46 个 TU include `tcp_transport.h`，但其中只有 `readiness.cpp` 是"为了 probe"而 include；`replica_readiness.cpp` 也因为 probe 依赖大头。

**为什么不能直接加 `ReplicaServer::ProbeReadiness()`**：`scripts/linux/verify_dir1.sh` S4 会从 `class ReplicaServer {` 截取到 `\n private:` 的公有声明，逐条与 `artifacts/ci/t16_s6/public_api_61.txt`（65 条 = 61 兼容 + 4 构造/析构/拷贝）比对；**多一条就 FAIL**。公开面被 P0-5 冻结为"61 兼容 API 不变量"，新增方法必须走显式 re-baseline（§3.4），成本/风险与收益不匹配——**本批不做**。

### 3.2 方案比较

| 方案 | 做法 | 公有 API 变化 | 门禁影响 | 收益 | 结论 |
|---|---|---|---|---|---|
| **A1（最小）** | 把 `ProbeReplicaServer` 定义与 `ReplicaProbeResult` 搬到 `replica_probe.h/.cpp`；`tcp_transport.h` 仍 friend 自由函数 | 无 | 无（S4/S6 仍 PASS） | `readiness.cpp` 变纯；readiness.h 去掉 probe 类型 | 可用 |
| **A2（推荐）** | 同 A1，但 friend 收敛成 `friend class ReplicaProbe;`，探针实现为 `ReplicaProbe` 类；`ProbeReplicaServer` 作为兼容自由函数包装留在 probe 头 | 无 | 无（private 段变化不在 S4 解析范围；S6 只 grep readiness.h 的输入字段/判定函数，不动） | 额外收益：`tcp_transport.h` 不再 include `readiness.h`（改为 fwd `class ReplicaProbe;`），依赖方向变成 `probe → transport` | **本批做 A2** |
| **B（public 接口）** | `ReplicaServer` 加 `auto ProbeReadiness() -> ReplicaProbeResult`；删 friend | **+1 公有声明** | S4 需 re-baseline（65→66/61→62）+ 更新 doc37 + CI 注释 | 探针"名正言顺" | 需作者批准，本批不做 |

### 3.3 方案 A2 实施步骤（一个提交）

**新文件 1：`src/include/replication/replica_probe.h`**（≤80 行）

```cpp
#pragma once
namespace bustub::replication {
class ReplicaServer;

/** `/readyz` 需要的三个只读信号（纯数据，不依赖任何运行时对象）。 */
struct ReplicaProbeResult {
  bool fenced{false};       ///< RaftNode::InstallFenced()
  bool raft_started{false}; ///< RaftNode::RaftStarted()
  bool has_leader{false};   ///< LeaderId() >= 0
};

/**
 * ReplicaServer 的只读探针（ReplicaServer 的 friend class；不新增任何公有 API）。
 * CONTRACT: 只能在 server 存活期间调用；只读原子量 + 只取一次 Raft 锁。
 */
class ReplicaProbe {
 public:
  explicit ReplicaProbe(ReplicaServer &server) : server_(server) {}
  auto Collect() const -> ReplicaProbeResult;
 private:
  ReplicaServer &server_;
};

/** 兼容入口：等价于 ReplicaProbe(server).Collect()（现调用方零改动）。 */
auto ProbeReplicaServer(ReplicaServer &server) -> ReplicaProbeResult;
}  // namespace bustub::replication
```

**新文件 2：`src/replication/replica_probe.cpp`**

```cpp
#include "replication/replica_probe.h"
#include "replication/tcp_transport.h"   // 唯一需要完整 ReplicaServer 的地方
namespace bustub::replication {
auto ReplicaProbe::Collect() const -> ReplicaProbeResult {
  ReplicaProbeResult result;
  result.fenced = server_.raft_node_.InstallFenced();
  result.raft_started = server_.raft_node_.RaftStarted();
  result.has_leader = server_.LeaderId() >= 0;
  return result;
}
auto ProbeReplicaServer(ReplicaServer &server) -> ReplicaProbeResult { return ReplicaProbe(server).Collect(); }
}  // namespace bustub::replication
```

**改动清单（逐文件）**：

| 文件 | 动作 | 行数 |
|---|---|---|
| `src/include/replication/replica_probe.h` | 新增（结构体 + 类 + 兼容函数声明） | 新增 |
| `src/replication/replica_probe.cpp` | 新增（唯一 include `tcp_transport.h` 的探针 TU） | 新增 |
| `src/include/replication/readiness.h` | 删除 `ReplicaProbeResult` / `ProbeReplicaServer` / `class ReplicaServer;`；头注释去掉 probe 描述（保留判定契约） | −25 行 |
| `src/replication/readiness.cpp` | 删除 probe 实现与 `#include "replication/tcp_transport.h"`；保留 `ReadinessReasonName` / `EvaluateReadiness` | −14 行 |
| `src/include/replication/tcp_transport.h` | 删 `#include "replication/readiness.h"`；加 `class ReplicaProbe;` 前向声明；private 段 `friend auto ProbeReplicaServer(...)` → `friend class ReplicaProbe;` | 3 行 |
| `src/bustub_replica/replica_readiness.cpp` | include `replication/replica_probe.h`；**可删** `#include "replication/tcp_transport.h"`（验证：只用到 `app.Server()` 引用与 probe，fwd 足够） | 2 行 |
| `src/replication/CMakeLists.txt` | `bustub_replication` 对象列表加 `replica_probe.cpp` | 1 行 |
| `test/replica/replica_app_test.cpp` | 加 1 例 `ReplicaProbeReportsLeaderAndStarted`（启动后 `ProbeReplicaServer(app.Server())`：raft_started/has_leader 真、fenced 假；`Fence()` 后 fenced 真）——放在现有 readyz 用例旁；文件补 include `replication/replica_probe.h` | +12 行 |
| `docs/整合/34`、`docs/整合/41`、`docs/整合/37` | 若列出 readiness 文件/probe 位置，同步成 `replica_probe.*`（回填清单见 §7.4） | 文档 |

**门禁核对（必须逐条 PASS）**：
```bash
bash scripts/linux/verify_dir1.sh --static-only
# 关注：S4b ReplicaServer 公有声明 = 65（未变）；S6a/S6b readiness.h 仍有四个 bool 输入 + EvaluateReadiness；
#       S6i/S6j replica_app_test 两个用例名仍在
grep -n "ReplicaProbeResult" src/include/replication/tcp_transport.h   # 应为空
grep -n "readiness.h" src/include/replication/tcp_transport.h          # 应为空
grep -n "tcp_transport.h" src/replication/readiness.cpp               # 应为空
```
> 注意：`replica_readiness.cpp` 删 `tcp_transport.h` 的可行性要在编译时验证（`app.Server()` 返回 `ReplicaServer&`，只需要 fwd 声明即可绑定）。若编译报 incomplete type，保留该 include 即可（只损失一个 TU 的编译收益，不影响门禁）。

### 3.4 方案 B（public 接口 + re-baseline）——本批不做，仅登记成本

若未来 P3 决定公开探针（例如给外部监控复用），步骤是**一个原子提交**，缺任一都不行：

1. `tcp_transport.h` 公有段末尾（`SetPeerFaults` 之后）加 `auto ProbeReadiness() -> ReplicaProbeResult;`（非 const：`LeaderId()` 要取 Raft 锁）；
2. `ReplicaServer::ProbeReadiness()` 实现 = `ReplicaProbe(*this).Collect()`（或直接内联三行），删除 `friend class ReplicaProbe;`，`replica_probe.h` 只留纯数据类型；
3. `artifacts/ci/t16_s6/public_api_61.txt` 追加第 66 条（源序，追加在最后 → 前 65 条索引不变）；
4. `scripts/linux/verify_dir1.sh` S4b 的 `len(current) == 65 and len(current)-4 == 61` → `66 / 62`，S4 头部注释 65→66、61→62；
5. `docs/整合/37` P0-5 处写明"61 API 冻结已按评审扩到 62"；
6. 复跑 `verify_dir1.sh --static-only` + 全量 CI，证据存 `artifacts/ci/p2_public_probe_<date>/`。

估时 0.5 人日（代码 1 小时，剩下是 re-baseline 评审/文档/证据）。**风险**：任何第三方脚本/文档依赖"61"这个数字，需要一次 grep 全仓更新（`61 兼容 API` / `public_api_61` 出现在 doc37、doc34、scripts、artifacts 基线里）；且面试口径上"冻结 API 又改"需要解释。→ 除非有外部复用需求，**不建议现在做**（§8）。

### 3.5 风险 / 测试 / 回滚 / 估时 / 优先级

| 项 | 内容 |
|---|---|
| **风险** | ① `friend class ReplicaProbe` 后，`ReplicaProbe::Collect` 定义在 `.cpp`，若 P1 把 `ReplicaServer` 的成员拆分到多个类（不会，P1 只拆 .cpp）——低；② `replica_readiness.cpp` 删 include 后编译失败（低，失败就保留 include）；③ 新文件进 format 范围必须一次 clean（中，写之前先按 `.clang-format` 排好，或 `clang-format -i`）；④ S6 门禁 grep 的是 `readiness.h` 字面字段，若同时删了 `ReadinessInputs` 才会失败（本方案不删） |
| **测试** | `replica_app_test`（readyz 正常/FENCE/未选主/未启动矩阵 + 新 probe 用例）、`recovery_e2e_test`（`/readyz` 端到端）、`metrics_test`（HTTP 路由）；`verify_dir1.sh --static-only` |
| **回滚** | 恢复 `readiness.h/.cpp`、`tcp_transport.h`、`replica_readiness.cpp`、`CMakeLists.txt`，删除两个新文件，恢复测试；`verify_dir1.sh --static-only` 复跑（此包不碰产品行为，回滚成本≈0） |
| **估时** | 0.5 人日（A2）；A1 约 0.25 人日 |
| **优先级** | ★★★ 本批必做（消掉"纯判定层反向依赖 Facade"这一结构倒挂，且不付 API 变更代价） |

---

## 4. P2-3 统一错误类型（`bool + std::string *error` 混用）

### 4.1 现状量化与问题

| 错误表达族 | 数量（scope） | 例子 | 问题 |
|---|---:|---|---|
| `bool + std::string *error` | **153 处声明** | `WalStorage::Append(const WalEntry&, std::string*)`、`ObjectStore::Put(..., std::string*)`、`SnapshotStore::Save(..., std::string*)`、`HardState::Save(..., std::string*)` | 成功/失败 + 文本两套载体；`error` 可为 nullptr（每处都要判）；分类只能靠文本前缀 |
| `bool` 无错误 | 部分 `-> bool`（295 条 bool 声明中的一部分） | `RaftNode::CompactWal(int)`、`OnHigherTerm(int)`、`AdoptLeader(int,int)`、`WalLog::CloseActive()` | 失败原因丢失，只能看日志 |
| `int` 哨兵 | 少量 | `ReplicatedLogPort::Append -> int`（-1 失败）、`LeaderId -> int`（-1 无 leader） | 哨兵值语义分散 |
| 结构体 `success + bool/error 字段` | 少量 | `ProposeReply` / `AppendEntriesReply` / `SqlReply` / `ProtocolHelloReply` | **这是 wire/客户端语义，保持不动**（I1） |
| 异常 | **0 throw** | — | 现状是"无异常"风格，`Status` 与之一致 |

另外已有半个先例：`ObjectStoreError`（5 值）+ 4 个文本前缀（`not found:` / `unsupported:` / `io error:` / `checksum mismatch:`）+ `ClassifyObjectStoreError()`。说明"分类枚举 + 文本前缀兼容"是团队已验证的模式，`Status` 可以把它升级成通用类型。

### 4.2 设计：`src/include/replication/status.h`

```cpp
#pragma once
#include <cstdint>
#include <string>

namespace bustub::replication {

/** 稳定错误分类（日志/指标/告警用；不要按 message 文本分支）。 */
enum class ErrorCode : std::uint8_t {
  kOk = 0,
  kNotFound,          // 对象/文件/快照代不存在
  kUnsupported,       // 本 build/后端不支持
  kIo,                // 读写/持久化失败（兜底之一）
  kChecksum,          // size/CRC/manifest 校验失败
  kInvalidArgument,   // 参数/配置/URI/key 非法
  kFenced,            // 进入 FENCE 终态（必须重启）
  kNotLeader,         // 需 leader 的路径被非 leader 调用
  kTimeout,           // 等待/重试超时
  kInternal,          // 不变量破坏/兜底
};

/**
 * 操作结果：成功 / 分类 / 人类可读消息。
 * CONTRACT: 不抛异常；成功路径不分配 message（空串 SSO）；message 与旧 `std::string *error`
 *           的文本**逐字兼容**（迁移期日志/测试断言不受影响）。
 */
class Status {
 public:
  Status() = default;                                             // kOk
  static auto Ok() -> Status { return Status{}; }
  static auto Error(ErrorCode code, std::string message) -> Status;
  /** 旧接口适配：ok=true → Ok；否则按文本前缀归类（沿用 ObjectStoreError 的 4 个前缀）。 */
  static auto FromLegacy(bool ok, std::string error) -> Status;
  auto ok() const -> bool { return code_ == ErrorCode::kOk; }
  auto code() const -> ErrorCode { return code_; }
  auto message() const -> const std::string & { return message_; }
  /** 旧接口适配：ok 回填、error 非空时逐字写入（成功不写，保持旧"成功不碰 error"行为）。 */
  auto ToLegacy(bool *ok, std::string *error) const -> bool;
 private:
  ErrorCode code_{ErrorCode::kOk};
  std::string message_{};
};

auto ErrorCodeName(ErrorCode code) -> const char *;   // 稳定短名：ok/not_found/io/checksum/...
inline auto IsOk(const Status &s) -> bool { return s.ok(); }

}  // namespace bustub::replication
```

设计取舍：
- **为什么不用 `std::expected`**：仓库 `CMAKE_CXX_STANDARD 17`，没有；升级标准不在 P2 范围。
- **为什么不用异常**：replication 三个目录 0 throw；引入异常会与"失败返回 false"的既有链路（wire 回包、recorder）冲突。
- **命名冲突**：`ArchiveCoordinator` 已有成员函数 `Status() const -> ArchiveCoordinatorStatus`（`bustub::replica` 命名空间，53 处调用）。新类型在 `bustub::replication`，**不构成编译冲突**（类作用域优先），但 `ArchiveCoordinator` 成员函数体内若要用新类型需写 `replication::Status`；迁移到 F 簇时可选顺手把该方法改名 `GetStatus()`（纯机械，53 处，0.5 人日），本批不做。
- **默认构造 = 成功**：与 `bool` 的"默认 true 分支"一致，代码可以 `auto st = obj.Op(); if (!st.ok()) ...`。

### 4.3 渐进路线 S0–S4（先新接口，后旧接口适配）

| 阶段 | 做什么 | 产出 | 估时 | 是否本批 |
|---|---|---|---|---:|
| **S0 定义** | `status.h` + `src/replication/status.cpp` + `test/replica/status_test.cpp`（≥10 例：4 个前缀分类、FromLegacy/ToLegacy 往返、nullptr error、空消息、ErrorCodeName） | 新类型可用；`status.cpp` 加进 `ci.sh` 的 `NEW_FILES`（覆盖率 ≥80%） | 0.5 人日 | ✅ |
| **S1 新接口先行** | 规则：**新增/新改**接口一律返回 `Status`；旧接口不动。写入 review checklist（本文件 §4.6）；`code_shape_check --error-api` 只允许"文件内 `std::string *error` 计数 ≤ 基线" | 新代码不再扩大旧风格 | 0.5 人日 | ✅ |
| **S2 按簇迁移**（核心） | 每个接口簇：加 `Status` 重载（旧签名保留为**非虚 inline 适配器**，内部调新实现）→ 迁生产调用点 → 迁测试 → 旧签名标 `[[deprecated]]`。见 §4.4 分簇表 | 每簇一个可回滚提交 | 试点 2 簇 2–2.5 人日；其余 3–4 人日 | 试点 ✅ / 其余下批 |
| **S3 旧接口退场** | 删 inline 适配器与旧签名；测试全部改 `Status`（helper：`ASSERT_TRUE(st.ok()) << st.message()`） | `std::string *error` 声明归零 | 含在 S2 内 | 下批 |
| **S4 终局门禁** | `code_shape_check --error-api` 要求 `src/include/{replication,recovery,bustub_replica}` 下 `std::string *error` = 0（allowlist 为空）；`rg` 结果写进证据 | 不回归 | 0.25 人日 | 下批 |

**"重载过渡"技巧（关键，能让 1069 个测试调用点零改动）**：

```cpp
// 迁移期：同名重载，参数个数不同 → 旧调用点原样编译，新代码用 Status 版本
class WalStorage {
 public:
  virtual auto Append(const WalEntry &entry) -> Status = 0;                        // 新（唯一实现点）
  auto Append(const WalEntry &entry, std::string *error) -> bool {                 // 旧（非虚适配）
    return Append(entry).ToLegacy(nullptr, error);
  }
  virtual auto Recover(std::vector<WalEntry> *entries) -> Status = 0;
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool { ... }
  virtual auto Reset() -> Status = 0;
  auto Reset(std::string *error) -> bool { ... }
};
```

注意：
- 旧实现逻辑**搬进新纯虚**，旧适配器只做转换，禁止两份逻辑；
- 不要给新接口加默认参数（易与旧重载产生二义）；
- 参数里有 `bool *`/`std::string *key` 这类输出参数的方法，新签名保留输出参数、只换返回值；
- `FaultyWalStorage` 等装饰器/测试实现只需改新纯虚一处，旧签名自动继承。

### 4.4 逐簇迁移清单（按依赖/风险排序；试点只做 D+B）

| 序 | 簇 | 头文件（声明数） | 生产调用点 | 受影响测试（估） | 估时 | 备注 |
|---|---|---|---:|---|---:|---|
| 0 | **D 恢复基础**（试点） | `hard_state.h`(2)、`config.h`(1)、`startup.h`(1) | 少 | `durability_test` / `startup_test` / `replica_config_test` | 1 人日 | 最小闭环，验证重载过渡写法 |
| 1 | **B 快照存储**（试点） | `snapshot_store.h`(9)、`snapshot_file.h`(2) | 中 | `snapshot_state_test` / `snapshot_test` / `chunked_snapshot_test` / `recovery_*` | 1–1.5 人日 | 与 D 一起构成试点，出"每簇实际成本"数据 |
| 2 | **A WAL** | `wal_storage.h`(6)、`wal_file.h`(6)、`wal_writer.h`(7)、`wal_log.h`(19) | 中 | `wal_log_test`(91 处 &error)、`wal_file_test`(36)、`wal_ack_durability_test`、`append_batch_test` | 2–3 人日 | 声明最多；`FaultyWalStorage` 装饰器要同步 |
| 3 | **C 归档/对象存储** | `object_store.h`(12)、`local_object_store.h`(13)、`s3_object_store.h`(2)、`wal_archive.h`(7)、`wal_timeline.h`(10)、`snapshot_archiver.h`(17) | 多 | `object_store_test`(150)、`wal_archive_test`(122)、`snapshot_archiver_test`(115)、`wal_timeline_test`(67)、`s3_*` | 3–4 人日 | 已有 `ObjectStoreError` 分类，`Status` 直接吸收；文本前缀必须逐字保留 |
| 4 | **E Raft 恢复** | `raft_node.h`(3：`RecoverFromWal`/`LoadHardState`/…) | 少 | `raft_node_test`、`recovery_determinism_test`、`recovery_e2e_test` | 0.5–1 人日 | 只改恢复入口，不动热路径 |
| 5 | **F 装配/归档调度** | `replica_builder.h`(6)、`replica_app.h`(3)、`replica_archive_service.h`(10)、`archive_coordinator.h`(7) | 多 | `replica_builder_test`、`replica_app_test`、`archive_coordinator_test`、`replica_archive_service_test` | 2 人日 | 最后做（依赖前面全部）；可选顺手 `Status()`→`GetStatus()` |

> 迁移顺序依据：D（最小）验证写法 → B/A 是数据面核心 → C 是最大面（但分类先例最全）→ E/F 收口。每簇内部顺序：新重载 → 生产调用点 → 测试 → 标 deprecated；**一簇一个提交/一个回滚基线**。

### 4.5 迁移样板（WalStorage，改前改后）

**改前**：
```cpp
class WalStorage {
 public:
  virtual auto Append(const WalEntry &entry, std::string *error) -> bool = 0;
  virtual auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool = 0;
  virtual auto Reset(std::string *error) -> bool = 0;
};
// 调用方：
std::string error;
if (!wal->Append(entry, &error)) { Logger::Event(..., {{"error", error}}); return false; }
```

**迁移期**（S2）：
```cpp
class WalStorage {
 public:
  virtual auto Append(const WalEntry &entry) -> Status = 0;                       // 新：唯一实现点
  virtual auto Recover(std::vector<WalEntry> *entries) -> Status = 0;
  virtual auto Reset() -> Status = 0;
  // 旧适配（临时；S3 删除）
  auto Append(const WalEntry &entry, std::string *error) -> bool {
    return Append(entry).ToLegacy(nullptr, error);
  }
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool {
    return Recover(entries).ToLegacy(nullptr, error);
  }
  auto Reset(std::string *error) -> bool { return Reset().ToLegacy(nullptr, error); }
};
// 新调用方：
if (auto st = wal->Append(entry); !st.ok()) {
  Logger::Event(LogLevel::kError, "wal_append_fail", {{"error", st.message()}, {"code", ErrorCodeName(st.code())}});
  return false;   // 或把 st 继续向上返回
}
```

**终态**（S3）：删除三个旧适配器；测试改成 `auto st = wal->Append(entry); ASSERT_TRUE(st.ok()) << st.message();`。

### 4.6 兼容规则（任何一簇都必须满足）

1. **文本逐字兼容**：`Status.message()` 写进旧 `error` 时与迁移前字节一致；测试用 `find("hole")` / `find("term_fence")` 等 311 处断言不允许改。
2. **`error == nullptr` 容忍**：`ToLegacy` 必须接受 nullptr；旧实现里 `if (error != nullptr)` 的路径保持。
3. **成功不写 error**：与现状一致（不主动清空调用方缓冲），避免行为变化。
4. **wire/回包不动**：`SqlReply.error` / `ProtocolHelloReply.error` / `AppendEntriesReply` 等结构体字段属 wire（I1），不加 `Status`，不删。
5. **不抛异常、失败不分配**（成功路径 message 为空串）。
6. **`int` 哨兵逐步收口**：`ReplicatedLogPort::Append -> int` 随 P2-4 legacy 退场一起处理，不在本簇表内。

### 4.7 风险 / 测试 / 回滚 / 估时 / 优先级

| 项 | 内容 |
|---|---|
| **风险** | ① 重载二义（中：`Append(entry, nullptr)` 之类的字面量调用；缓解：编译期全量构建会暴露，先跑 A/B/C 簇的 test 目标）；② 测试文本断言漂移（中：`ToLegacy` 逐字写回 + 每簇跑原测试）；③ 遗漏实现（低：新旧同 TU 编译报 pure virtual）；④ 覆盖率下降（低：`status.cpp` 全分支有单测） |
| **测试** | `status_test`（新）+ 各簇原测试（不改断言）+ 全量 `ci.sh`；`--error-api` 门禁 |
| **回滚** | 每簇独立提交：删该簇新重载、恢复旧纯虚与调用点（基线 `artifacts/rollback/P2_B2_<簇>_<date>/`）；`status.h/.cpp` 可独立保留（不依赖则无害） |
| **估时** | S0+S1 1 人日；试点 2 簇 2–2.5 人日；其余 3–4 人日；终局 0.25 人日 |
| **优先级** | S0/S1 ★★★（新代码不扩债）；S2 试点 ★★；S2 其余 ★（下批） |

---

## 5. P2-4 legacy `replicated_wal` 迁移（`legacy/` + 默认不编译 + `LogManager` 可选指针）

### 5.1 现状：已经做了一半

**已做**（P4b，2026-11-28 前后）：
- `replicated_wal.cpp` 已从生产库 `bustub` 摘出，单独编 `bustub_legacy_replication` 静态库（`src/CMakeLists.txt:71-90`）；`bustub`（生产 target）不含其符号；
- `test/CMakeLists.txt:58-69` 通过 `string(FIND ... "replicated_wal.h")` 自动给 include 它的测试链接 legacy 库；
- `LogManager` 已改为依赖端口 `ReplicatedLogPort`（`src/include/replication/replicated_log_port.h`），不再 include `replicated_wal.h`；
- `ReplicatedWal` 已标 `[[deprecated]]`；`tools/replication-demo` 已迁走。

**未做（本文要做的）**：
1. 文件仍在 `src/replication/` 与 `src/include/replication/`，和生产的 `RaftNode`/`WalStorage` 混在一起，读代码时仍是"第二套 Raft"；头文件仍出现在生产 include 树里；
2. **不能默认不编译**：8 个 legacy 测试文件 / 35 个用例在默认测试集里（其中真正依赖 harness 的约 **27 例**；`wal_file_test` 的 9 例里只有 1 例用到 `ReplicatedWal`，其余 8 例是生产 `WalFile` 测试，被同一个 `include` 连坐），删/关就丢覆盖；且 `ci.sh` TARGETS 硬编码了这 8 个 target；
3. `LogManager` 的可选指针是"生产类里的测试后门"：`AttachReplicatedWal` 只有测试调用（0 个生产调用点），但 `transaction_manager.cpp:199,248` 在生产 commit 路径里调用 `WaitForReplicated`（未 attach 时恒 true 的空操作）；指针是裸指针、无原子/加锁约定；
4. `replicated_wal.h` 在 format 基线里是 **debt**（未格式化），`replicated_wal.cpp` 是 clean——移动会改变 ratchet 行为（见 §5.3 风险）。

### 5.2 目标态

```text
src/legacy/replication/replicated_wal.cpp          （新路径；内容不动）
src/include/legacy/replication/replicated_wal.h     （新路径；banner 由 P0 已加，保留）
```

- CMake：`option(BUSTUB_ENABLE_LEGACY_REPLICATION "..." ON)`（**先默认 ON**，保住 35 用例；B3 再翻 OFF），开关为 ON 时才 `add_library(bustub_legacy_replication ...)`；
- 测试：legacy 8 个文件在开关 ON 时正常构建；OFF 时从 `BUSTUB_TEST_SOURCES` 过滤掉，且不链接 legacy 库；
- `LogManager`：可选指针保留但**收口为明确的测试后门**（原子指针 + 注释 + 只有 legacy 构建才能从测试 attach）；`WaitForReplicated` 保留（生产空操作语义），但加"仅 legacy 有实际语义"注释；
- 覆盖率：`src/replication/*` 的 lcov 口径不再含 legacy；需在 B3 重算/登记（§5.3 L5）。

### 5.3 实施步骤 L1–L5

**L1 目录迁移（0.5 人日）**

| 动作 | 明细 |
|---|---|
| 移动文件 | `git mv` 不可用 → 用 `mkdir -p` + 复制 + sha 校验 + 删除原文件；源：`src/replication/replicated_wal.cpp`、`src/include/replication/replicated_wal.h` |
| 更新 include | 8 个测试 + `replicated_wal.cpp` 自身：`#include "replication/replicated_wal.h"` → `#include "legacy/replication/replicated_wal.h"`；`replicated_log_port.h` 的引用不变 |
| 更新 `src/CMakeLists.txt` | `bustub_legacy_replication` 的源路径 → `legacy/replication/replicated_wal.cpp` |
| 更新 `test/CMakeLists.txt` | 自动探测字符串仍含 `"replicated_wal.h"`，无需改；建议顺手改成**显式 legacy 测试清单**（8 个文件名），更可读 |
| format | 新路径不在 baseline → 按 gate 规则"新文件必须 clean"：`replicated_wal.cpp` 已 clean，直接过；`replicated_wal.h` 原本是 debt，**必须一次格式化到 clean**（约 360 行，机械），不要给新路径登记 debt（否则 ratchet 变宽） |
| 文档 | `docs/整合/41`（文件地图）、`34`（引用路径）同步 |
| （可选）`wal_file_test` 解耦 | 把 `WalCrashTest.ReplicatedWalRestoresCommittedPrefix` 挪到新的 legacy-only 测试文件，`wal_file_test` 删除 legacy include（8 例生产测试提前脱离 legacy 依赖）；+0.25 人日 |

**L2 CMake 开关（0.5 人日）**

```cmake
# CMakeLists.txt（root，DEPENDENCIES 之前）
option(BUSTUB_ENABLE_LEGACY_REPLICATION "P4b legacy: build the test-only in-process Raft harness (default ON until P2 收口)" ON)

# src/CMakeLists.txt
if (BUSTUB_ENABLE_LEGACY_REPLICATION)
  add_library(bustub_legacy_replication STATIC
    ${CMAKE_CURRENT_SOURCE_DIR}/legacy/replication/replicated_wal.cpp)
  target_link_libraries(bustub_legacy_replication PUBLIC bustub)
endif ()

# test/CMakeLists.txt（在 foreach 之前过滤）
set(BUSTUB_LEGACY_TEST_SOURCES
  compaction_test election_test idempotency_test log_replication_test
  partition_test replication_concurrency_test snapshot_test wal_file_test)
if (NOT BUSTUB_ENABLE_LEGACY_REPLICATION)
  foreach (legacy ${BUSTUB_LEGACY_TEST_SOURCES})
    list(FILTER BUSTUB_TEST_SOURCES EXCLUDE REGEX "/${legacy}\\.cpp$")
  endforeach ()
endif ()
```
- 验证：默认配置（ON）下 `cmake --build build --target log_replication_test` 通过；`-DBUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 时该 target 不存在、其余 target 构建通过。

**L3 `LogManager` 可选指针收口（0.5 人日）**

| 动作 | 细节 |
|---|---|
| 端口头归档位置 | `ReplicatedLogPort` 只服务 legacy 桥接，移到 `src/include/recovery/replicated_log_port.h`（生产层自己的端口，避免 `recovery → replication` 的层次倒挂）；同步改 `log_manager.h/.cpp`、`replicated_wal.h` 的 include（3 处） |
| 指针原子化 | `ReplicatedLogPort *replicated_wal_{nullptr}` → `std::atomic<ReplicatedLogPort *> replicated_wal_{nullptr}`；`AttachReplicatedWal()` 用 `store(release)`，`AppendLogRecord`/`WaitForReplicated`/`GetReplicatedCommittedLsn` 用 `load(acquire)`。理由：测试在 `BusTubInstance` 构造后 attach，与并发线程存在理论 data race；原子化零行为变化 |
| 契约注释 | `AttachReplicatedWal` 标 `TEST HOOK: 仅 legacy harness 使用；必须在产生并发 AppendLogRecord 之前调用`；新增 `assert(replicated_wal_.load() == nullptr \|\| !started_)` 之类的防御（或 debug-only 检查） |
| 生产调用点 | `transaction_manager.cpp:199,248` 的 `WaitForReplicated` 保留（未 attach → 立即 true），注释改为"legacy 桥接；生产恒空操作，P2-4 退场时删除" |

**L4 双构建 CI（0.5 人日，B2 末）**

- 新脚本 `scripts/linux/build_nolegacy_check.sh`（只读/构建到独立目录 `build-nolegacy/`）：
```bash
cmake -S . -B build-nolegacy -DBUSTUB_ENABLE_LEGACY_REPLICATION=OFF -DCMAKE_BUILD_TYPE=Debug
cmake --build build-nolegacy -j"$(nproc)" --target bustub bustub-replica replicationd
# 可选：跑非 legacy 的冒烟 target（raft_node_test + replica_app_test + startup_test）
cmake --build build-nolegacy -j"$(nproc)" --target raft_node_test replica_app_test startup_test
for t in raft_node_test replica_app_test startup_test; do ./build-nolegacy/test/$t; done
```
- `ci.sh` 增加阶段 `legacy decoupling`（quick 可只 configure+build `bustub`；full 跑 3 个冒烟 target）。
- **默认仍 ON**：`build-linux`/`build` 的 65 target 不变，`log_replication_test` 等 35 用例全保留。

**L5 翻默认 OFF（B3，需作者确认后做）**

1. `option(... OFF)`；
2. `ci.sh`：`TARGETS` 移除 8 个 legacy target（65→57）；新增 `LEGACY_TARGETS` 与 `scripts/linux/ci_legacy.sh`（`-DBUSTUB_ENABLE_LEGACY_REPLICATION=ON` 构建 + 跑 8 target；可作为 nightly/手动，不阻塞 quick）；
3. 覆盖率：`lcov --extract src/replication/*` 已不含 legacy（L1 后），需重跑 full ci 重新登记 `COV_LINE_GATE`（预期略升或持平；若降 >0.5pp 则补测试，不得直接降门禁）；
4. 文档：`docs/整合/41`、`README` known issues、`docs/代码阅读地图.md`（P0 已标 legacy；P2 改成"默认不编译，见 `--legacy` 开关"）。

### 5.4 35 个 legacy 用例处置矩阵（翻 OFF 前必须拍板）

| 文件（用例数） | 独有语义 | 现代 ReplicaServer 测试覆盖 | 建议处置 |
|---|---|---|---|
| `log_replication_test`(9) | 进程内同步/异步复制语义；`LogManager::AttachReplicatedWal` 链路；`TransactionCommitWaitsForReplication` | `symmetric_raft_test`、`multi_node_test`、`real socket` 用例部分覆盖；**`LogManager` 直连链路无替代** | 保留在 legacy CI job（OFF 默认 + ON job 跑），不重写 |
| `wal_file_test`(9) | `WalFile` 单文件 round-trip/截尾/CRC（**8 例与 legacy 无关**）；仅 `WalCrashTest.ReplicatedWalRestoresCommittedPrefix` 1 例依赖 harness | `wal_log_test` 覆盖分段实现；`WalFile` 本身仍被 `DurabilityTest` 用 | **L1 可选拆分**：把 1 个 legacy 崩溃用例挪到独立 legacy 测试文件，`wal_file_test` 去掉 legacy include → 8 例提前脱离 legacy 依赖；否则整文件留在 legacy job |
| `compaction_test`(4) | harness 内的 compact/snapshot/follower 追平 | `snapshot_state_test`、`chunked_snapshot_test` 有对应 | legacy job 保留 |
| `election_test`(4) | 进程内确定性选举/PreVote/退位时序 | `prevote_test`、`durability_test`、`multi_node_test` 有对应 | legacy job 保留 |
| `idempotency_test`(4) | `AppendWithSeq` 去重表（**生产无此功能**） | 无 | legacy job 保留；如要删，需先决定"幂等去重"是否进产品 |
| `partition_test`(3) | 进程内分区/崩溃追平 | `cluster_faults_test`、`multi_node_test` 有对应 | legacy job 保留 |
| `replication_concurrency_test`(1) | 慢 follower 不阻塞状态查询 | `multi_node_test` 有类似 | 可迁移/删除（1 例，成本低） |
| `snapshot_test`(1) | harness 内快照安装 | `snapshot_state_test` 有对应 | 可迁移/删除 |

**结论**：35 个用例**本期不重写**。翻默认 OFF 后保留 legacy CI job（ON）跑它们；"重写/删除"进入 §8 不做清单，另立 Phase（估 5–10 人日，主要成本是把 `LogManager` 直连链路换成 `ReplicaServer` 3 节点真实 socket 用例）。

### 5.5 风险 / 测试 / 回滚 / 估时 / 优先级

| 项 | 内容 |
|---|---|
| **风险** | ① **移动后 format 债务强制还账**（`replicated_wal.h` debt→clean，约 360 行机械格式化；可接受，不要给新路径登记 debt）；② **覆盖率分母变化**（legacy 移出 `src/replication/*`，行覆盖率可能变化；L5 必须重跑 full ci 并登记，不能偷降门禁）；③ CI target 数变化（65→57 默认 + 8 legacy 单独 job），任何脚本 grep "65 target" 的文档/证据要同步；④ 移动文件后 `test/CMakeLists.txt` 自动探测依赖字符串，若未来有人改 include 名字会静默断链（建议显式清单）；⑤ `[[deprecated]]` 在 MSVC/GCC 的告警在移动后依旧（测试里已局部关闭） |
| **测试** | 默认 ON：原 8 target 全绿 + 全量 `ci.sh`；OFF：`build_nolegacy_check.sh` 构建 + 3 冒烟 target；`verify_dir1.sh --static-only`（S1 文件存在性不涉及 legacy）；crash matrix gate 不受影响 |
| **回滚** | 文件移回原路径 + include 复原 + CMake option 删/翻 ON + CMakeLists 复原（基线 `artifacts/rollback/P2_B2_legacy_<date>/`，含 4 个 CMake/头文件 + 2 个被移文件 + 8 个测试 include + `transaction_manager.cpp` 若动过）；`ci.sh` 独立回滚 |
| **估时** | L1 0.5 + L2 0.5 + L3 0.5 + L4 0.5 + L5 0.5–1 = **2.5–3 人日**；退场（重写 35 用例）另算 5–10 人日 |
| **优先级** | L1–L4 ★★ 本批；L5 ★★ 本批末（需作者确认 target 数变化）；退场 ☆ 不做 |

---

## 6. P2-5 函数长度 / 嵌套 / 命名 / format 门禁

### 6.1 现状盘点（为什么需要门禁）

| 维度 | 现状（2026-12-01 基线） | 已有门禁 | 缺口 |
|---|---|---|---|
| 函数长度 | raft_node.cpp 5 个 >120 行（`RecoverFromWal` 216、`AppendEntries` 202、`StartElection` 198、`Propose` 156、`Query` 153）；`ServeConnection` ≈266；`WalWriter::Loop` 137；`ParseManifestText` 173 | 无 | 无任何长度门禁 |
| 嵌套深度 | `WalWriter::Loop` 花括号深度 8；`AppendEntries`/`TruncateBefore` 6；`ParseJsonString` 6 | 无 | 无 |
| 文件长度 | tcp_transport.cpp 2777、raft_node.cpp 2167、wal_archive.cpp 1464（P1 拆分后应 ≤~900） | 无 | 无 |
| 命名 | 新代码 `kCamel`（如 `ReadinessReason::kReady`），旧 `Role::FOLLOWER` 等 UPPER（118 处站点）；成员 `_` 后缀已统一 | `.clang-tidy` 配置了命名规则但**不在 CI** | 轻量命名门禁 |
| 格式 | 170 文件：79 clean / 91 debt；clang-format 固定 19.1.5；12 行 >120 列（均在 debt/未格式化文件） | `scripts/linux/format_check.sh`（真实执行、ratchet、版本固定，CI 每轮跑） | `--update-baseline` 可加债；`--all` 不做（会暴露全仓债） |
| 注释 | 风格规范见 [`44_注释风格规范.md`](../44_注释风格规范.md) | 无自动检查 | 不入门禁（人工 review） |
| TODO | 2 条 | 无 | 可加"新增 TODO 必须带 owner"弱检查 |
| C1（生产不 include 测试头） | **只在 `raft_node.h` 注释里声称"静态门禁检查"，实际脚本不存在** | 无 | **补脚本** |
| 错误 API ratchet | 153 处声明 | 无 | P2-3 配套 |
| clang-tidy / cpplint | `make check-clang-tidy` / `check-lint` 存在但**不在 CI** | 模板自带 | 本期不入 CI（成本/噪声，见 §8） |

### 6.2 阈值与 ratchet 规则

| 检查 | 硬失败（changed/new 文件） | 警告 | 基线豁免 | 说明 |
|---|---:|---:|---|---|
| 函数长度 | >120 行 | >80 行 | 存量函数按 `sha256(文件)` 进 baseline（文件内容变则要还账） | 与 format ratchet 同构 |
| 控制流/花括号深度 | >6 | >4 | 存量函数进 baseline（当前只有 `WalWriter::Loop`=8 等少数） | 用去注释/字符串后的花括号净深 |
| 文件长度 | >1200 行 | >800 行 | tcp/raft/wal_archive 等存量进 baseline | P1 拆分后新文件应 ≤900 |
| 行宽 | >120 列 | — | 存量 12 行进 baseline | `.clang-format` 已管，门禁防"没格式化" |
| 命名 | 新 enum 值非 `kCamel`、新函数非 PascalCase、成员无 `_` 后缀 | — | 旧枚举（`raft_types.h` 等）进 allowlist | 只查 changed/new 文件，不追历史债 |
| 错误 API | changed 文件 `std::string *error` 计数 > 基线 | — | 文件级计数基线 | P2-3 ratchet，只减不增 |
| TODO | 新增 `TODO` 不带 `(owner)` | — | 存量 2 条 | 防止随手留坑 |
| C1 | `src/**` include `test/support/crash_point.h`；`RaftTestHooks`/`RaftDeps` 出现非 nullptr 默认值 | — | 无（这是硬约束） | 补当前缺失的门禁 |

> 原则：**只收紧、不放宽**。新文件天然进"不得有债务"集合；文件内容一变（sha 变）就必须把该文件的门禁项还清（与 format 的 debt 规则一致，复用同一套 ratchet 语义）。

### 6.3 新脚本：`scripts/linux/code_shape_check.py` + `.sh` + baseline

**文件**：
- `scripts/linux/code_shape_check.py`（≈250 行，纯标准库；读 baseline、扫描、打印 `path:line: kind: detail`、`--report` 只列不失败、`--files` 只查指定文件、`--update-baseline` 维护者用）；
- `scripts/linux/code_shape_check.sh`（薄包装：找 `python3`，调 py，退出码透传；风格对齐 `format_check.sh`）；
- `scripts/linux/code_shape_baseline.txt`（格式仿 format：`debt <sha256> <path>` / `clean <sha256> <path>` + 头部注释；另加行级 `func_debt <sha256> <path> <symbol> <lines>`、`file_debt <path> <lines>`、`error_debt <path> <count>` 三类记录）。

**scope**（与 `format_check.sh` 一致，复用同一组 pattern）：
```text
src/replication/**/*.cpp        src/include/replication/**/*.h
src/bustub_replica/**/*.cpp     src/include/bustub_replica/**/*.h
test/replica/**/*.cpp           test/recovery/**/*.cpp
test/support/**/*.cpp           test/support/**/*.h
（legacy/ 目录整体排除：`src/legacy/**`、`src/include/legacy/**`）
```

**实现要点**：
1. 去注释/字符串（`//`、`/* */`、`"..."`、`'...'`）后再数括号——避免注释里的 `{` 干扰（`verify_dir1.sh` 的 python 内嵌代码已有类似 `strip_comments` 可参考复用）；
2. 函数识别：顶层/类内 `...(...) {` 起，花括号配对结束；排除 `class/struct/enum/namespace/if/for/while/switch` 等关键字与 lambda 赋值；
3. 深度 = 函数体起止区间内净花括号最大深度；行数 = 起止行差；
4. 命名规则用正则 + 文件 allowlist（`raft_types.h`、`log_record.h` 等旧枚举/常量文件）；
5. 每行输出可复制的修复提示；`--report` 按"最严重 top-20"排序，便于 P1/P2 排期；
6. 退出码：`0` 通过、`1` 有违规、`2` 脚本/参数错误（与 format 一致）。

**用法**：
```bash
bash scripts/linux/code_shape_check.sh            # CI/提交前（ratchet）
bash scripts/linux/code_shape_check.sh --report   # 只报告不失败（排期用）
bash scripts/linux/code_shape_check.sh --files src/include/replication/replica_probe.h
bash scripts/linux/code_shape_check.sh --update-baseline   # 仅维护者、仅允许减债
```

**`--update-baseline` 收紧规则**：脚本先读旧 baseline，若本次生成结果里"debt 条目数"或"error_debt 计数"**增加**则拒绝写入并退出 2（与 format 的"只收紧"一致；format 脚本也建议补同样规则，见 §6.4）。

### 6.4 format 收口（P0 明确不改 `format_check.sh`，由 P2 做）

| 动作 | 细节 | 估时 |
|---|---|---:|
| A. 规则收紧 | 在 `format_check.sh` 的 `--update-baseline` 分支加"新 baseline 的 debt 条目数不得多于旧 baseline"检查（约 8 行 bash）；不动其他逻辑 | 0.2 人日 |
| B. 增量还债 | P2 各包**碰到的文件必须 clean**：P2-1 的 `raft_test_hooks.h`（新）、`raft_node.h`（debt→P2-0 已还）；P2-2 的 4 个文件 + 2 新文件（`readiness.h`/`tcp_transport.h` debt→P2-0 已还）；P2-4 的 `replicated_wal.h`（debt→P2-0 或 L1 还）；P2-3 各簇改到的头文件（debt 的先进 P2-0 清单） | 含在各包 |
| C. `--all` 不入门禁 | 现状 91 个 debt + 全仓更多债，一次全仓格式化 = 大 diff、无业务收益、冲击面试节奏；`--all` 只作为 P3 独立"格式清理批次"（可另立） | 0 |
| D. 与 `make check-format` 的关系 | CMake 的 `check-format`（全仓）**不接 CI**；CI 继续只跑 `format_check.sh`（复制层 scope + ratchet） | 0 |

### 6.5 命名规则（只约束新代码，不追历史债）

| 对象 | 规则 | 例子（新代码） | 旧代码处理 |
|---|---|---|---|
| 函数/方法 | PascalCase | `ProbeReadiness()` | 已统一 |
| 局部变量/参数 | snake_case | `wal_entry` | 已统一 |
| 成员 | snake_case + `_` 后缀 | `raft_started_` | 已统一 |
| 类/结构体/枚举类型 | CamelCase | `ReplicaProbeResult` | 已统一 |
| 枚举值 | `kCamel` | `ErrorCode::kIo` | `Role::FOLLOWER` 等进 allowlist，**本期不改**（118 处，见 §8） |
| 常量 | `kCamel`（本仓惯例，与 `.clang-tidy` 的 UPPER_CASE 配置不同；**不改 clang-tidy 配置**） | `kMagic`、`kWireHeaderSize` | 已统一 |
| 文件名 | snake_case | `replica_probe.cpp` | 已统一 |
| 命名空间 | lower_snake | `bustub::replication` | 已统一 |

> `Role::FOLLOWER` 的字符串输出（`RoleName()` 返回 `"FOLLOWER"`）是 wire/CLI/JSON 可见文本，**改名只改枚举标识符、不改字符串**；但 118 个站点跨 tools/测试，本期只登记、不执行（§8）。

### 6.6 补 C1 静态门禁（当前只写在注释里）

检查项（并入 `code_shape_check.py`，新 section `C1`）：
1. `src/**` 任何文件不得 `#include "test/support/crash_point.h"`（当前 grep 为 0，属防回退）；
2. `RaftTestHooks` / `RaftDeps` 结构体内不得出现非 nullptr 默认初始化（正则检查字段 `= &...`、`= std::bind` 等；`{}`/`= nullptr`/`= 0` 允许）；
3. `src/**` 不得出现 `crash_point::Hit(...)` 等测试符号（可选，防止误用）；
4. 失败信息给出修复建议："测试钩子只允许测试装配方设置；生产代码不 include 测试头"。

### 6.7 CI 接线与本地用法

**`scripts/linux/ci.sh` 插入**（在 `format check` 阶段之后，约 `:200`）：

```bash
# ---------------------------------------------------------------- 2.75 结构门禁（P2-5；quick/full 都跑）
step "code shape gate"
if bash "$ROOT/scripts/linux/code_shape_check.sh" >/tmp/ci_shape.log 2>&1; then
  record "code shape gate" "ok"
else
  record "code shape gate" "FAILED"
  FAILED=1
  tail -40 /tmp/ci_shape.log
fi
```

- **不改 `verify_dir1.sh`**（避免"门禁套门禁"的循环依赖）；`verify_dir1.sh` 的 S7 CI 接线检查只 grep 既有字符串，新增阶段不影响；
- 新阶段失败 = CI 红，但只由"changed 文件"触发，存量债务不影响；
- 首次落地时 baseline 全绿（存量进 baseline），然后各包改动逐个还账；
- 本地：`bash scripts/linux/code_shape_check.sh --report` 先看存量排行，再决定 P1 拆分后哪些文件是"新文件天然无债"。

### 6.8 风险 / 测试 / 回滚 / 估时 / 优先级

| 项 | 内容 |
|---|---|
| **风险** | ① 误报（中：函数识别/嵌套深度的启发式，缓解：`--report` 先跑一轮人工核对，把误报写成 allowlist 或调整检测；`if/for` 关键字与 lambda 排除）；② 门禁过严影响大改动节奏（低：ratchet 只卡 changed 文件；紧急时可 `--report` 出报告 + 作者批准临时豁免，但豁免必须记 baseline 注释）；③ python 依赖（低：CI 已用 python3；Windows 本机用 `py`/`python`，.sh 里探测）；④ 脚本本身成为新债（低：单文件 ≤250 行 + 自带 `--report`） |
| **测试** | 门禁脚本自测：在 `test/` 外做一个 `scripts/linux/testdata/code_shape/` 样例集（3 个通过 / 5 个违规）+ `code_shape_check.sh --self-test`；CI 阶段跑真实 scope；`--update-baseline` 的"只减不增"用一个临时 baseline 验证 |
| **回滚** | 删 3 个新脚本/baseline + revert `ci.sh` 插入的 8 行（独立文件，不碰产品代码）；format 收紧若不适应先回滚 A 项，B/C 无回滚面 |
| **估时** | 脚本+baseline+CI 1–1.5 人日；format 收紧 0.2 人日；命名 + C1 0.5–1 人日；共 1.5–2.5 人日 |
| **优先级** | ★★★（P2 所有后续改动的护栏；先落门禁再拆/清） |

---

## 7. 总排期、验收与回滚

### 7.1 批次表（建议按此顺序，每批一个回滚基线）

| 批次 | 内容 | 文件写范围 | 估时 | 出口条件 |
|---|---|---|---:|---|
| **B0** 准备 | 冻结基线（`artifacts/rollback/P2_B0_<date>/`：P2 将触碰的现有文件——`raft_node.h`、`readiness.*`、`tcp_transport.h`、`replica_readiness.cpp`、`replicated_wal.*`、`log_manager.*`、`snapshot_store.*`、4 个 CMake、`format_baseline.txt`、`ci.sh`——外加 **P1 拆分产物**中 P2 会改的 `raft_*.cpp` / `replica_server*.cpp` / `wire_codec.cpp`）；`code_shape_check.sh --report` 留存现状排行；**P2-0 预格式化**（§1.6：8 个 debt 文件 → clean，debt 相对执行时基线 −8） | 只读+artifacts+格式化 | 0.6–0.8 人日 | `sha256sum -c` 全 OK；`format_check.sh` 全 scope PASS；`ci.sh --quick` PASS |
| **B1** 低风险结构 | P2-1a（测试钩子）+ P2-2a（探针）+ P2-5a（脚本 + baseline + CI 阶段；先用 `--report` 核对存量误报再接线） | `raft_node.h/.cpp`、新 `raft_test_hooks.h`、3 个测试文件；`readiness.*`、`tcp_transport.h`、`replica_readiness.cpp`、新 `replica_probe.*`、`CMakeLists`、新脚本 | 2–3 人日 | 崩溃矩阵 7 target + readyz 用例 + `verify_dir1.sh --static-only` + `ci.sh --quick`（含新 code shape 阶段）全 PASS |
| **B2** 错误类型与 legacy | P2-3 S0/S1（status.h + 单测 + 规则）+ P2-3 试点 D/B 两簇 + P2-4 L1–L4（目录/开关/指针/双构建） | `status.h/.cpp`、`status_test.cpp`；`hard_state.*`、`config.*`、`startup.*`、`snapshot_store.*`、`snapshot_file.*` 及对应测试；legacy 目录+4 CMake+`log_manager.*`+`transaction_manager.cpp` | 4.5–5.5 人日 | 试点簇测试全绿；默认 ON 全量 `ci.sh --quick` PASS；`-DBUSTUB_ENABLE_LEGACY_REPLICATION=OFF` 构建通过 |
| **B3** 收口 | P2-5b/c（format 收紧、命名+C1 门禁进 CI）+ P2-4 L5（翻默认 OFF + 双 CI job + 覆盖率重算）+ 文档回填 | `format_check.sh`、`code_shape_check.*`、baseline、`ci.sh`、`ci_legacy.sh`、root `CMakeLists.txt`、文档 | 2–3 人日 | `ci.sh` full PASS（新增 legacy decoupling 阶段）；默认 57 target + legacy job 8 target；覆盖率门禁按新口径登记 |

### 7.2 每批验收命令（Windows 本机 / Linux CI 双口径）

```bash
# 0) 结构基线（改前/改后各跑一次，存 artifacts/ci/p2_bn_<date>/）
bash scripts/linux/code_shape_check.sh --report > artifacts/ci/p2_bn_$(date +%Y%m%d)/shape_before.txt

# 1) 快速门禁（每批结束必须绿）
bash scripts/linux/format_check.sh
bash scripts/linux/verify_dir1.sh --static-only
bash scripts/linux/ci.sh --quick

# 2) 崩溃矩阵（B1 必须单独跑，不能只看 quick 汇总）
for t in crash_points_test crash_matrix_smoke_test wal_ack_durability_test snapshot_atomicity_test \
         install_atomicity_test recovery_determinism_test term_vote_lease_safety_test; do
  ./build-linux/test/$t || exit 1
done

# 3) Windows 本机（构建 + 关键目标）
cmake --build build --target crash_points_test replica_app_test raft_node_test
./build/test/crash_points_test.exe --gtest_brief=1

# 4) 全量（B3 收口）
bash scripts/linux/ci.sh
# 关注阶段：crash matrix gate / format check / code shape gate / dir1 static gate / coverage / crash matrix (POSIX)

# 5) 默认不编译验证（B2 末起每次收口跑）
bash scripts/linux/build_nolegacy_check.sh
```

### 7.3 回滚基线与步骤（无 git 环境）

沿用 R0b/R3 的冻结方式（`artifacts/rollback/<name>/MANIFEST.md` + `files/` + `SHA256SUMS`）：

1. 每批 **B0/B1/B2/B3 开始前**：把该批将触碰的**全部文件**复制到 `artifacts/rollback/P2_Bn_<yyyymmdd>/files/`（保持相对路径），生成 `SHA256SUMS`，写 `MANIFEST.md`（含：触发文件清单、原因、恢复命令、校验结果）；
2. 回滚：`cd artifacts/rollback/P2_Bn_<date> && sha256sum -c SHA256SUMS` 确认基线完好 → 拷回 → `sha256sum -c` 逐文件确认 → 跑 §7.2 第 1/2 步；
3. **CMake/开关类回滚更轻**：`BUSTUB_ENABLE_LEGACY_REPLICATION=ON` 翻回即可，不需要还原文件（只影响 OFF 路径）；
4. **脚本类回滚**：`code_shape_check.*` / `build_nolegacy_check.sh` 是独立新文件，删文件 + revert `ci.sh` 8 行即可；
5. 若某批失败但根因在**前一批**（如 P1 拆分），不要回滚 P2 整批；按"最小可回滚单元 = 单簇/单文件组"回退。

### 7.4 完成后文档回填清单

| 文档 | 回填内容 | 时机 |
|---|---|---|
| [`37_未完成项优先级与执行计划.md`](../37_未完成项优先级与执行计划.md) | 新增"P2 结构清理"完成块；61 API 口径（若做 P2-2b）；legacy 默认 OFF 说明 | B3 |
| [`41_文件结构与数据流图.md`](../41_文件结构与数据流图.md) | `replica_probe.*`、`raft_test_hooks.h`、`src/legacy/replication/*` 路径 | B1/B2 |
| [`34_崩溃矩阵与恢复语义.md`](../34_崩溃矩阵与恢复语义.md) | §7 探针位置表：`raft_node.h` → `raft_test_hooks.h`（P2-1a 必改，否则文档与代码不一致） | B1 |
| [`44_注释风格规范.md`](../44_注释风格规范.md) | 不新增规范；P2 只引用（P0 已改入口，不重复） | — |
| `docs/代码阅读地图.md`（P0 负责） | legacy 清单标注"默认不编译 + `--legacy` 开关"（P2 提供文案，P0 落） | B3 |
| `artifacts/ci/p2_*/SUMMARY.md` | 每批证据（命令、退出码、target 数、覆盖率） | 每批 |

---

## 8. 不建议现在做（附触发条件）

| # | 不做的事 | 为什么现在不做 | 什么时候可以做 |
|---|---|---|---|
| 1 | **`ReplicaServer` 加 public `ProbeReadiness()` + re-baseline 61 API** | 公开面被 `verify_dir1.sh` S4 冻结为不变量；re-baseline 要同步改基线文件/脚本数字/文档/证据，价值（一个内部探针换位置）远小于成本与面试口径风险 | 有外部复用需求（如独立监控进程要读 readiness 信号）时，作为独立交付评审 |
| 2 | **一次性替换全仓 153 处错误 API / 1069 个 `&error` 调用点** | 大 diff 无行为收益；`std::expected` 不可用（C++17）；逐簇过渡才有可回滚性 | 按 §4.4 分簇排期，P2 只做试点 |
| 3 | **删 `LogManager::replicated_wal_` 指针 / `WaitForReplicated` / 端口，重写 35 个 legacy 用例** | 35 用例里 `log_replication_test`（`LogManager` 直连链路）与 `idempotency`（去重表，生产无替代）没有现成等价测试；重写成本 5–10 人日且要动 `transaction_manager` commit 路径 | legacy 默认 OFF 跑满一个迭代无问题后；先决定"幂等去重是否进产品" |
| 4 | **`Role::FOLLOWER`/`CANDIDATE`/`LEADER` 全量改名 `kFollower` 等（118 处）** | 跨 `src`/`tools`/`test`；`RoleName()` 字符串是 CLI/JSON 可见文本，容易误改；结构收益低（门禁已防新代码） | 有人大规模碰 `raft_types.h` 附近代码时顺手做；或作为独立机械提交（含 build + 全量测试） |
| 5 | **继续拆第 N 层文件（P1 之后继续按行数拆）** | P1 拆分已把最长函数压到 ≤~270 行的存量里；再拆会制造"文件跳转税"和 review 成本，收益递减 | 出现新的 >1200 行文件或单函数 >200 行时（门禁会先报警） |
| 6 | **`format_check.sh --all` 全仓清零 / 把 `make check-format` 接 CI** | 91 个 debt + 全仓更多格式债，一次大 diff 与"面试前稳定"目标冲突；且会把 P1/P2 的 diff 淹没 | P3 独立"格式清理批次"，单独基线、单独证据 |
| 7 | **clang-tidy 全量入 CI** | 首次运行噪声/耗时大（仓库 clang-tidy 配置含整套 rules，且 `WarningsAsErrors: '*'`）；P2 的轻量门禁已覆盖命名/长度/嵌套的核心诉求 | 先 `check-clang-tidy-diff` 只跑 diff 文件（P3 试点），再全量 |
| 8 | **`SnapshotContext` 的 13 个 `std::function` 宿主回调重构为接口** | 与 P2-1b（`RaftHostPort`）同类问题，但回调面 14 个、锁序契约（R0-SNAP-10）复杂，review 成本高 | 与 P2-1b 一起，在生命周期/快照代码再次大改时 |
| 9 | **改 wire/回包错误字段**（`SqlReply.error` / `ProtocolHelloReply.error` → `Status`） | wire 冻结（I1）；客户端兼容性与 golden 测试全部要动 | 不做（状态码只用于进程内分类；wire 文本保持字符串） |
| 10 | **引入 C++20 `std::expected` / `std::span` 等** | 仓库 C++17 固定；升级会牵动全仓构建矩阵与 CI | 不在可预见范围 |

---

## 附录 A 事实采集命令与输出（2026-12-01）

```bash
# A.1 RaftDeps / 测试钩子
sed -n '64,163p' src/include/replication/raft_node.h
grep -n "std::function" src/include/replication/raft_node.h          # 4 个（130/146/148/154）
grep -c "deps_.test_hooks" src/replication/raft_node.cpp              # 18
grep -rn "monotonic_now" src test                                     # 2
grep -rn "Deps().test_hooks\|Deps() = deps" test                      # 8 个赋值/拷贝点

# A.2 readiness / friend
sed -n '66,72p' src/replication/readiness.cpp                         # probe 7 行
grep -n "friend auto ProbeReplicaServer" src/include/replication/tcp_transport.h   # :364
grep -rln '#include "replication/tcp_transport.h"' src tools test | wc -l          # 46
sed -n '211,290p' scripts/linux/verify_dir1.sh                        # S4 61 API 门禁

# A.3 错误类型
grep -rn "std::string \*error" src/include/replication src/include/recovery src/include/bustub_replica | wc -l   # 153
grep -rn "&error" test | wc -l                                        # 1069
grep -rn "throw " src/replication src/recovery src/bustub_replica | wc -l          # 0
grep -n "CMAKE_CXX_STANDARD" CMakeLists.txt                           # 17

# A.4 legacy
wc -l src/replication/replicated_wal.cpp                              # 1207
sed -n '71,90p' src/CMakeLists.txt
sed -n '58,69p' test/CMakeLists.txt
grep -l "replicated_wal.h" test/recovery/*.cpp                        # 8 文件
grep -c "^TEST" test/recovery/{compaction,election,idempotency,log_replication,partition,replication_concurrency,snapshot,wal_file}_test.cpp   # 35
grep -rn "AttachReplicatedWal" src test tools | wc -l                 # 8（全部在 log_replication_test）
grep -rn "WaitForReplicated" src                                     # 2（transaction_manager.cpp:199,248）

# A.5 门禁/格式
grep -cE "^(clean|debt) " scripts/linux/format_baseline.txt           # 170（79 clean / 91 debt）
sed -n '1,45p' scripts/linux/format_check.sh                          # 版本固定 19.1.5 + ratchet
grep -n "check-format\|check-lint\|check-clang-tidy" CMakeLists.txt | head
grep -n "format check\|dir1 static gate\|crash matrix gate" scripts/linux/ci.sh

# A.6 长函数/嵌套（P1 前基线；脚本见下）
python - <<'PY'
# 去注释/字符串后按花括号配对，统计函数行数与最大深度；输出 top-10
# 完整实现参考本次分析脚本（分析用，不落仓库）
PY
# 结果（P1 前）：
#   raft_node.cpp      RecoverFromWal 216 / AppendEntries 202 / StartElection 198 / Propose 156 / Query 153
#   tcp_transport.cpp  ServeConnection ~266
#   wal_writer.cpp     Loop 137（depth 8）
#   wal_archive.cpp    ParseManifestText 173
#   snapshot_archiver  FetchGeneration 105 / ListArchived 103 / ArchiveGeneration 97
#   archive_coordinator ProcessWal 92 / ParseJsonString 72（depth 6）
```

## 附录 B 关键符号定位速查（P1 前；P1 后按符号名 grep）

| 符号 | 位置（P1 前） | P1 后预计 |
|---|---|---|
| `struct RaftDeps` | `src/include/replication/raft_node.h:86` | 同（头不动） |
| `struct RaftTestHooks` | `src/include/replication/raft_node.h:64` | `raft_test_hooks.h`（P2-1a） |
| `RaftNode::MonotonicNow` | `src/replication/raft_node.cpp:315` | `raft_election.cpp` / `raft_read.cpp` |
| `ReplicaServer::ReplicaServer`（hook 装配） | `src/replication/tcp_transport.cpp:1217-1283` | `replica_server.cpp` |
| `ProbeReplicaServer` | `src/replication/readiness.cpp:66` | `replica_probe.cpp`（P2-2a） |
| `friend ProbeReplicaServer` | `src/include/replication/tcp_transport.h:364` | 同位置 → `friend class ReplicaProbe;` |
| `ReplicaServer::ServeConnection` | `src/replication/tcp_transport.cpp:1854` | `replica_server_serve.cpp` |
| `LogManager::AttachReplicatedWal` | `src/include/recovery/log_manager.h:61` | 同（P2-4 L3 改注释/类型） |
| `ReplicatedWal` | `src/include/replication/replicated_wal.h:146` | `src/include/legacy/replication/replicated_wal.h` |
| `bustub_legacy_replication` | `src/CMakeLists.txt:80` | 条件化（P2-4 L2） |
| format 基线 | `scripts/linux/format_baseline.txt` | 同（P2-5b 收紧） |
| 61 API 基线 | `artifacts/ci/t16_s6/public_api_61.txt` | 同（P2-2b 才动） |

---

> **收尾一句话**：P2 不是"再拆一次文件"，而是**给已经拆开的系统补上"结构契约 + 门禁 + 测试注入面分层"**——测试钩子收进一个 POD 袋子、探针从 friend 黑洞变成独立小文件、错误类型先立新后换旧、legacy 退到 `legacy/` 且默认不编译、所有约束交给脚本而不是记忆。做完这 5 件事，P1 拆分的收益才不会被随后的改动慢慢抵消。
