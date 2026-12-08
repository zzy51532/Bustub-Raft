# P1-4 flake 证据目录

每次重复都用**独立 TMPDIR**（`mktemp -d`，测试内 `std::filesystem::temp_directory_path()` 读取
`TMPDIR`），串行执行；`timeout 180` 兜底，120s 内未完成由用例自带 watchdog `abort`（rc=134），
视为"时序 hang"；其它非 0 视为断言/运行失败。运行器与复现脚本见 `../tools/`。

| 子目录 | 内容 |
|---|---|
| `baseline_idle/` | **修复前**三个 target 各 40 次（2026-11-30 09:30–09:33）。保留 summary、runs.tsv 与失败日志。 |
| `replica_extra_idle/` | `replica_no_setter_after_start_test` 追加 50 次（09:49–09:52），保留失败日志 run010/run049。 |
| `postfix_idle/` | **修复后** chunked/cluster 各 50 次（09:46–09:48），0 失败。 |
| `postfix_loaded/` | 修复后 + 10 个 CPU burner 负载下各 30 次（09:54–09:55），0 失败。 |
| `hang_backtrace/` | `hang.42.log`：gdb 作为父进程抓到的一次 120s hang 的**全线程栈**（`replica_no_setter_after_start_test`，stage=before propose）。判定为产品竞态的原始证据。 |
| `hang_backtrace_loaded/` | 负载放大（10 burner）60 次 gdb 复跑，未复现（保留 hangload.1.log 样本）。 |
| `hang_lockdiag/` | 带 mutex 结构打印的 150 次 gdb 复跑，未复现（保留 hangdiag.1.log 样本）。 |
| `tsan_repro/` | 用既有 `build-tsan` 二进制跑 12 次，TSan 未报 lock-order-inversion（保留 tsan.1.log 样本）。 |

说明：
- 为控制 artifacts 体积，重复运行中**通过**的 per-run 日志已裁剪（rc/耗时仍完整保留在各
  `*.runs.tsv`），失败日志与代表性样本保留；需要完整原始日志可重跑 `../tools/flake_repeat.sh`。
- 测量期间发现本机 WSL2 在"空闲/阻塞"时会被宿主挂起（guest `CLOCK_MONOTONIC` 不前进，
  120s watchdog 实际耗时会被拉长）。后两轮用常驻 1 核 keepalive burner 避免挂起；
  这不改变失败判据（rc/日志），但说明 wall-clock 耗时统计仅供参考。
- 汇总表：`../summary/flake_matrix.tsv`。
