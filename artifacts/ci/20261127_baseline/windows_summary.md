T02 Windows side summary — STATUS: NOT RUN (open)
=================================================
Per lead instruction: "不要触碰 build/（Windows）" — the Windows build directory was NOT
reconfigured, rebuilt, or used for test runs in this task.

Verified untouched after the task:
  build/.ninja_log  mtime = 2026-11-26 22:55:43 +0800 (unchanged; doc17 §0.1 said the same)
  Windows source tree: 632 files under src/test/tools/scripts/CMakeLists.txt re-hashed after the
  task -> byte-identical to the pre-run baseline (WINDOWS_REPO_UNCHANGED).

Therefore T02's Windows acceptance items remain OPEN:
  - cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo + cmake --build build -j8
  - run 39 runnable tests (--gtest_brief=1), register B9 red test (chunked_snapshot_test 4/5)
    and POSIX-only skip list
  - build the 3 tools (bustub-replica, bustub-sql-client, raftctl)
  - windows_summary.md with per-test pass/skip/red table

Linux/WSL side of T02 is complete — see ../summary.md.

--------------------------------------------------------------------------------
T02-Windows rerun — STATUS: RUN (conditional: build PASS; 39 tests 2 known/1 new exceptions)
--------------------------------------------------------------------------------
Executed 2026-11-27 09:50–10:12 by t02-windows. Full report + evidence:
  windows_t02/windows_t02_report.md , windows_t02/logs/** , windows_t02/tests_run2..5/** ,
  windows_t02/table_per_target.md
(Original "STATUS: NOT RUN" note above is kept as history of the earlier T02 run.)

Build (RelWithDebInfo, MinGW g++ 13.2.0, CMake 3.31.6-msvc6, Ninja 1.12.1):
  cmake -S . -B build                      -> exit 0 (build type RelWithDebInfo)
  cmake --build build -j8                  -> 30/30 steps, 0 error, 0 warning
  cmake --build build -j8 --target <39>    -> 76/76 steps, 0 error, 0 warning
  cmake --build build -j8 --target build-tests -> 65/65 steps, 0 error (82 test exes, ctest 394)
  3 tools built: build/bin/{bustub-replica,bustub-sql-client,raftctl}.exe (09:51)
  build/.ninja_log moved from 2026-11-26 22:55:43 -> 2026-11-27 09:58:39 (> 00:48 source)

Tests — 5 full runs x 39 exes x 177 cases each (Linux baseline = 210 cases):
  run1 168 pass / 5 fail / 4 skip; run2 167/6/4; run3 166/7/4; run4 167/6/4; run5 168/5/4
  Canonical clean run (run5, XML in windows_t02/tests_run5/):
    177 ran / 168 passed / 5 failed / 4 skipped
    32/39 targets have >=1 case; 7 targets are 0-case (POSIX-only compiled out: auth,
    append_batch, cluster_faults, crash_matrix, fault_rpc, multi_node, prevote)
    POSIX runtime skips (4): ReplicationConcurrencyTest.StatusQueryNotBlockedBySlowFollower,
      ReplicationProtocolTest.PosixOnly, SymmetricRaftTest.ThreeNodesElectReplicateAndFailover,
      WalCrashTest.KillNineLeavesRecoverablePrefix
    33 cases compile-time excluded vs Linux (guards: multi_node 32-380, crash_matrix,
    append_batch, prevote, auth, cluster_faults, fault_rpc, chunked_snapshot 1,
    durability 2, metrics 2, partition 2, replication_protocol 10->1 stub)
  Deterministic red 1 (known B9): chunked_snapshot_test 4/5 red (5/5 runs + 3/3 repeats);
    root cause unchanged: snapshot_store.cpp:330 fopen("rb") + SyncFile -> _commit EBADF.
    FOLLOW-UP (after this baseline, T17): B9 FIXED by T17 (snapshot_store.cpp "r+b" on
    Windows only; SHA 7f1dfc74.. -> 43ee27c0..; file_util.cpp unchanged). Isolated A/B/C
    on Windows: patched 5/5 PASSED, reverted 1 passed/4 failed, patched again 5/5 PASSED;
    Linux 6/6 PASSED. Evidence: artifacts/ci/b9/. Shared build/ still holds the baseline
    binaries -> rebuild + rerun needed after T04/T17 settle to re-verify 5/5 here.
  Deterministic red 2 (NEW, not in doc18): sql_state_machine_test.FileSnapshotStreamsDatabase
    1/17 red, 5/5 runs + 3/3 repeats; root cause sql_state_machine.cpp:740 removes
    snapshot.bin.database.tmp while ifstream database_input (:683) is still open ->
    Windows sharing violation filesystem_error; Linux unlink-on-open is legal.
  Windows-only flake (NEW): snapshot_state_test, 4/50 case-executions in 5 full runs
    (0/1/2/1/0), plus isolated repeats; "cannot publish snapshot generation" from
    SnapshotStore::Save rename (snapshot_store.cpp:139-146) + occasional "cannot remove
    all ... another program is using this file". Proven trigger: fixed %TEMP% path shared
    by concurrent test processes (2 concurrent instances both red); residual failures
    persist with unique TEMP (Windows file-lock/AV transient; needs retry+error-code fix).

Source-freeze note: source was frozen 632/632 SHA during all builds and run1/run2
(09:52:56 recheck OK); T04/T17 modified 7 files starting 09:57:41 (after all baseline
builds), so all 5 runs used the 00:47-baseline binaries (exe mtime 09:52:19-09:52:37,
libbustub.a 09:51:42, build/ untouched after 09:58:39). build/ is now stale vs tree;
T04/T17 must rebuild for their own acceptance.

Verdict per doc18 §11.3-1: build criteria PASS; test criteria CONDITIONAL —
B9 + POSIX exceptions are registered, but the new sql_state_machine red and the
snapshot_state flake are outside doc18's exception list -> lead decision needed.
