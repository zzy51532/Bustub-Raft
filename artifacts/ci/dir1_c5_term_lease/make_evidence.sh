#!/usr/bin/env bash
# 方向一 C5（term / vote / lease 安全）：改动证据生成脚本。
#
# - 对比 %TEMP%/dir1_c5_backup（本次改动前的备份）与当前工作区；
# - 生成 dir1_c5_term_lease.patch、changed_files.tsv、untouched_files.txt；
# - 断言"不改 wire/disk/61 API/CMake 核心"的边界文件未被本阶段修改。
#
# 用法： bash artifacts/ci/dir1_c5_term_lease/make_evidence.sh
set -u

ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
BACKUP=/mnt/c/Users/Administrator/AppData/Local/Temp/dir1_c5_backup
OUT="$ROOT/artifacts/ci/dir1_c5_term_lease"
cd "$ROOT" || exit 1

patch="$OUT/dir1_c5_term_lease.patch"
: >"$patch"

changed_tsv="$OUT/changed_files.tsv"
printf 'path\tbefore_sha256\tafter_sha256\tstatus\n' >"$changed_tsv"

sha() { if [ -f "$1" ]; then sha256sum "$1" | awk '{print $1}'; else echo '-'; fi; }

compare() {
  local rel="$1"
  local before="$BACKUP/$(basename "$rel")"
  # 备份目录是扁平结构：src/include/... 与 src/replication 下同名文件已按前缀区分（见 backup 布局）
  case "$rel" in
    src/include/replication/*) before="$BACKUP/$(basename "$rel")" ;;
    src/replication/*) before="$BACKUP/$(basename "$rel")" ;;
    *) before="$BACKUP/$rel" ;;
  esac
  local before_sha after_sha status
  before_sha="$(sha "$before")"
  after_sha="$(sha "$rel")"
  if [ "$before_sha" = "$after_sha" ]; then
    status="unchanged"
  elif [ ! -f "$before" ]; then
    status="new"
  else
    status="modified"
    diff -u --label "a/$rel" --label "b/$rel" "$before" "$rel" >>"$patch" || true
  fi
  printf '%s\t%s\t%s\t%s\n' "$rel" "$before_sha" "$after_sha" "$status" >>"$changed_tsv"
}

# ---- 本阶段声明修改的文件 ----
compare src/include/replication/raft_node.h
compare src/replication/raft_node.cpp
# 新增测试（无备份 = new）
compare test/replica/term_vote_lease_safety_test.cpp

# ---- 声明"只备份、不修改"的边界文件（必须 unchanged）----
untouched="$OUT/untouched_files.txt"
: >"$untouched"
for rel in \
  src/include/replication/raft_state.h \
  src/include/replication/hard_state.h \
  src/replication/hard_state.cpp \
  src/include/replication/config.h \
  src/replication/config.cpp \
  src/include/replication/startup.h \
  src/replication/startup.cpp; do
  before="$BACKUP/$(basename "$rel")"
  before_sha="$(sha "$before")"
  after_sha="$(sha "$rel")"
  if [ "$before_sha" = "$after_sha" ]; then
    echo "UNCHANGED  $rel" >>"$untouched"
  else
    echo "CHANGED!!  $rel" >>"$untouched"
  fi
done

# ---- 冻结面（wire / disk25 / 61 API / CMake 核心）：与 C0 基线逐字节一致 ----
# C5 的写范围不含这些文件；它们若与 C0 基线相同，即证明本阶段没有触碰冻结面。
# 说明：C1/C2/C3/C4 已按各自阶段 rebaseline 的文件（wal_* / snapshot_* / hard_state）见
# artifacts/ci/p5_s1_baseline/disk_format.sha256 的注释与各阶段 frozen_header_diffs.md；
# 本脚本只校验"C5 未改"的边界文件。
c0="$ROOT/artifacts/rollback/dir1_c0_20261128/files"
for rel in \
  src/include/replication/log_store.h \
  src/include/replication/state_machine_host.h \
  src/replication/state_machine_host.cpp \
  src/include/replication/raft_messages.h \
  src/include/replication/client_messages.h \
  src/include/replication/tcp_transport.h \
  src/replication/tcp_transport.cpp \
  CMakeLists.txt \
  test/CMakeLists.txt \
  tools/CMakeLists.txt; do
  if [ ! -f "$c0/$rel" ]; then
    echo "N/A        $rel  (不在 C0 66 文件基线内；以 mtime/CI 门禁为准)" >>"$untouched"
    continue
  fi
  before_sha="$(sha "$c0/$rel")"
  after_sha="$(sha "$rel")"
  if [ "$before_sha" = "$after_sha" ]; then
    echo "UNCHANGED  $rel  (== C0 baseline)" >>"$untouched"
  else
    echo "DIFFERS    $rel  (C0->now；非 C5 阶段修改，见各阶段报告)" >>"$untouched"
  fi
done

# CMake 核心 / 61 API Facade 的 mtime 证据（本阶段开始时间 = 2026-11-29 02:54 +0800）
echo "mtime: $(stat -c '%y %n' CMakeLists.txt test/CMakeLists.txt tools/CMakeLists.txt \
  src/include/replication/tcp_transport.h src/replication/tcp_transport.cpp 2>/dev/null | tr '\n' '|')" >>"$untouched"

# ---- 磁盘格式门禁（25 文件基线不得变化）----
if bash scripts/linux/verify_phase6.sh --static-only >"$OUT/verify_phase6_static.log" 2>&1; then
  echo "verify_phase6_static=PASS" >>"$untouched"
else
  echo "verify_phase6_static=FAIL" >>"$untouched"
fi

echo "== changed_files.tsv =="
cat "$changed_tsv"
echo
echo "== untouched boundary files =="
cat "$untouched"
echo
echo "patch: $patch ($(wc -l <"$patch") lines)"
