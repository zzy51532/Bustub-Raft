# 证据归属与并发环境说明（P2-3 S0 证据目录）

本目录日志来自同一份最终工作区（同一 `build-linux`、同一源码树，`ci.sh` sha256 = `7a69d363…`）。
为可审计，明确各日志的产出者与时间：

| 日志 | 产出者 | 时间（Asia/Shanghai） | 性质 |
|---|---|---|---|
| `ci_quick*.log`、`ci_quick_unit_tests_summary.txt`、`ci_quick_unit_tests/`、`replicationd_build_three_targets.log`、`cli_smoke_final.log` | **impl-p2-5b**（P2-5b 终验，单一写者） | 09:59:07–10:00:08 | `ci.sh --quick` 最终态 **PASS / CI_RC=0**（66 target、582 passed + 6 skipped、format ok）；`replicationd`/`raftctl`/`bustub-replica` build rc=0 + CLI 冒烟 |
| `status_test.log`、`replication_protocol_test.log`、`replicationd_version.log`、`build.log` | **impl-p2-3-s0**（本核验 agent） | 10:04 | 独立直测（不依赖他人的 xunit 结果）：14/14、10/10、`0.4.0 (protocol v4)`、`ninja: no work to do.` |
| `verify_dir1_static.log`、`verify_phase6_static.log`、`format_files.log`、`format_full.log`、`format_full_redlist.txt`、`code_shape.log`、`verify_rc.txt`、`status_test_case_count.txt` | **impl-p2-3-s0** | 10:03–10:04 | 独立复跑静态门禁/format/形状门禁 |
| `_races/` | 多方 | 09:33–09:48 | 并发 `ar` 写坏 `lib/libbustub.a` 的失败日志（`malformed archive` / `file truncated`），**非源码问题**；P2-5b 重建为 372 MB / 180 members 后终验通过 |

补充说明：

1. **源码作者归属**：最终 `status.h` / `status.cpp` / `status_test.cpp` / `src/replication/CMakeLists.txt` /
   `ci.sh` 两处由 **lead** 在共享工作区落盘（09:33 定稿，见 lead 09:32 报告与其实现记录）；
   impl-p2-3-s0 **未修改任何 src/test 源码**，只做独立核验、回滚基线与证据归档。
2. **多 agent 并发**：本批与 P2-5b（format 清理）并行，共享 `build-linux`。09:33–09:48 期间两次
   并发构建导致静态库损坏（非任何人的源码问题）；由 lead/P2-5b 约定"单一写者"后重新构建并通过终验。
   本目录的 `_races/` 保留失败现场，避免把环境竞争误读成产品缺陷。
3. **format 既有红**：P2-3 开工时全 scope 有 4 个既有红（均非 P2-3 文件）；P2-5b 实测 10 个并已清零
   （debt 81→74，lead 批准）。P2-3 的 3 个新文件首版即 clean，从未在红名单。
4. **`/tmp` 日志丢失说明**：WSL 中途重启导致 `/tmp` 下早期中间日志丢失；因此本目录只收录
   `artifacts/` 内已固化或可复现的证据，原始失败现场见 `_races/` 中已复制到仓库内的版本。
