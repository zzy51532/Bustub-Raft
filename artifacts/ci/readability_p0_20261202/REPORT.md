# P0 注释改动 disk 重基线（2026-12-02）

仅 `src/bustub_replica/sql_state_machine.cpp` 因 P0 增加 WHY/CONTRACT 注释导致整文件 sha256 变化；
落盘格式未变（diff 仅注释行，见 `sql_state_machine.diff`）。

新 sha256: `cdb6bb4dac9a6ddd7785a955709e788f8ab7a3d07cb70166c7c37f5b1b2c09d3`

更新后 `verify_dir1.sh --static-only` 应恢复 PASS。
