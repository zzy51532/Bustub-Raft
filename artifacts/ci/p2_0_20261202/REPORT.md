# P2-0 format 重基线：disk 25 的 2 个文件（2026-12-02）

仅 `src/include/replication/snapshot_store.h`、`src/replication/snapshot_store.cpp` 因 P2-0
（49c §1.6）的 `clang-format 19.1.5` 纯格式化导致整文件 sha256 变化；
**落盘格式未变**——格式化前后代码 token 流逐 token 相等、注释文字不变、落盘格式常量/布局未动，
证据见 `artifacts/rollback/P2_B0_20261202/_meta/evidence/`（`pure_format_proof.txt`、
`diffs/src_include_replication_snapshot_store.h.diff`、`diffs/src_replication_snapshot_store.cpp.diff`）。

## 新 sha256

| 文件 | before | after |
|---|---|---|
| `src/include/replication/snapshot_store.h` | `cda4cf096bbf1f5d6fda06ca672325ef2ca4cf8848e732a2b763baf8ecc86275` | `fad448a8afc37a9aa2fa318e4bc9545eff29cb88f2d46e5ef9faaa67186affde` |
| `src/replication/snapshot_store.cpp` | `b21c5b6f482b0226ae06534ef582dd20030e66099241bbc4c9b658062d033125` | `76b058afbe7b1480266889d676b5fb094b7facc91ed73bd9646467d0b037d5bd` |

只改 `artifacts/ci/p5_s1_baseline/disk_format.sha256` 中这 2 条哈希并在文件头追加 4 行说明；
其余 23 条哈希未变。沿用本仓库既有重基线做法：
`artifacts/ci/readability_p0_20261202/`（P0 注释改动重基线 `sql_state_machine.cpp`）、
`artifacts/ci/dir1_c2|dir1_c3|dir1_c4`、`artifacts/ci/p7_p4c`、`artifacts/ci/p0_1` 等。

更新后 `verify_dir1.sh --static-only`（S3b 25/25）与 `verify_phase6.sh --static-only`（C1 25/25）
恢复 PASS；证据见 `artifacts/rollback/P2_B0_20261202/_meta/evidence/verify_dir1_static_after.log`、
`verify_phase6_static_after.log`。

## 本目录文件

| 文件 | 说明 |
|---|---|
| `disk_format.sha256.before` | 重基线前副本（sha256 `c2ce13c1…`，CRLF 行尾） |
| `disk_format.sha256.after` | 重基线后副本 |
| `disk_format.sha256.diff` | 前后 `diff -u`（+4 行注释、−2/+2 行哈希） |
| `REPORT.md` | 本说明 |
