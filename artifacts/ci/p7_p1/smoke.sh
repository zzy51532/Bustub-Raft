#!/usr/bin/env bash
# Phase 7 P1 归档闭环 smoke（WSL；只读 build-linux，不触碰 build/）
# 覆盖：
#   [1] --help 暴露 --archive-now，既有 --version/--check-config 不回归
#   [2] 没有对象存储时 --archive-now 退出码 1（明确报错）
#   [3] 有对象存储时 --archive-now 退出码 0 + archive_state.json 落盘
#   [4] 真实 WAL 归档段经 CLI 一次性上传到 file:// 对象存储（manifest 落地）
#   [5] 幂等：重复 --archive-now 仍返回 0
set -u

REPO=/mnt/c/Users/Administrator/Desktop/bustub-master
BIN="${REPO}/build-linux/bin/bustub-replica"
ROOT=/tmp/p7_p1_smoke
rm -rf "${ROOT}"
mkdir -p "${ROOT}/run"
cd "${ROOT}/run" || exit 1

FAILED=0
WARN=0
pass() { echo "PASS  $*"; }
fail() { echo "FAIL  $*"; FAILED=1; }
check_exit() { # <name> <expected> <actual>
  if [ "$2" = "$3" ]; then pass "$1 (exit=$3)"; else fail "$1 (expected exit=$2, got $3)"; fi
}
require_file() { # <name> <path>
  if [ -f "$2" ]; then pass "$1 ($2)"; else fail "$1 (missing: $2)"; fi
}

echo "=== [1] 既有 CLI 不回归 + --archive-now 出现在 usage ==="
if "${BIN}" --help | grep -q -- '--archive-now'; then pass "--help lists --archive-now"; else fail "--help missing --archive-now"; fi
"${BIN}" --help > help.log 2>&1
check_exit "--help" 0 $?
"${BIN}" --version > version.log 2>&1
check_exit "--version" 0 $?
mkdir -p common/{raft,snap,db}
"${BIN}" --port 29100 --check-config --db "${ROOT}/run/common/db/bustub.db" --raft-data "${ROOT}/run/common/raft" \
  --snapshot-dir "${ROOT}/run/common/snap" --hard-state "${ROOT}/run/common/hs.bin" > check_config.log 2>&1
check_exit "--check-config" 0 $?

echo "=== [2] 没有对象存储：--archive-now 退出码 1 ==="
mkdir -p neg/{raft,snap,db}
"${BIN}" --port 29101 --archive-now --db "${ROOT}/run/neg/db/bustub.db" --raft-data "${ROOT}/run/neg/raft" \
  --snapshot-dir "${ROOT}/run/neg/snap" --hard-state "${ROOT}/run/neg/hs.bin" > neg.log 2>&1
check_exit "no-object-store --archive-now" 1 $?
if grep -q 'archive-now failed' neg.log; then pass "no-object-store error message"; else fail "no-object-store error message"; fi
if [ -f "${ROOT}/run/neg/raft/archive_state.json" ]; then fail "disabled run must not persist archive_state.json"; else pass "disabled run did not persist state"; fi

echo "=== [3] 对象存储 + 空快照目录：--archive-now 退出码 0 ==="
mkdir -p pos/{raft,snap,db}
POS_ARGS=(--port 29102 --archive-now --object-store-uri "file://${ROOT}/object-store"
  --db "${ROOT}/run/pos/db/bustub.db" --raft-data "${ROOT}/run/pos/raft"
  --snapshot-dir "${ROOT}/run/pos/snap" --hard-state "${ROOT}/run/pos/hs.bin")
"${BIN}" "${POS_ARGS[@]}" > pos.log 2>&1
check_exit "object-store --archive-now" 0 $?
if grep -q 'archive-now ok' pos.log; then pass "archive-now ok message"; else fail "archive-now ok message"; fi
require_file "archive_state.json persisted" "${ROOT}/run/pos/raft/archive_state.json"
STATE_TEXT=$(cat "${ROOT}/run/pos/raft/archive_state.json" 2>/dev/null || true)
echo "archive_state.json: ${STATE_TEXT}"
for key in last_snapshot_index last_wal_index last_error updated_at; do
  if echo "${STATE_TEXT}" | grep -q "\"${key}\""; then pass "state key ${key}"; else fail "state key ${key}"; fi
done

echo "=== [4] 真实 WAL 归档段经 CLI 上传（file:// 对象存储）==="
WAL_SRC=$(ls -dt /tmp/bustub_replica_archive_coordinator_test_p*/periodic-wal/archive 2>/dev/null | head -1)
if [ -n "${WAL_SRC}" ] && [ -f "${WAL_SRC}/wal-000000001.log" ]; then
  mkdir -p real/{raft,snap,db}
  cp -a "${WAL_SRC}" "${ROOT}/run/real/wal-archive"
  "${BIN}" --port 29103 --archive-now --object-store-uri "file://${ROOT}/remote-wal" \
    --archive-prefix cluster/node-0 --archive-dir "${ROOT}/run/real/wal-archive" \
    --db "${ROOT}/run/real/db/bustub.db" --raft-data "${ROOT}/run/real/raft" \
    --snapshot-dir "${ROOT}/run/real/snap" --hard-state "${ROOT}/run/real/hs.bin" > real.log 2>&1
  check_exit "real WAL --archive-now" 0 $?
  require_file "remote WAL manifest" "${ROOT}/remote-wal/cluster/node-0/wal/wal_archive.manifest"
  require_file "remote WAL segment 1" "${ROOT}/remote-wal/cluster/node-0/wal/wal-000000001.log"
  REMOTE_STATE=$(cat "${ROOT}/run/real/raft/archive_state.json" 2>/dev/null || true)
  echo "real archive_state.json: ${REMOTE_STATE}"
  if echo "${REMOTE_STATE}" | grep -q '"last_wal_index": 4'; then pass "last_wal_index=4 persisted"; else fail "last_wal_index=4 persisted"; fi
else
  echo "SKIP  real WAL CLI smoke (no fixture under /tmp/bustub_replica_archive_coordinator_test_p*)"
  WARN=1
fi

echo "=== [5] 幂等：重复 --archive-now ==="
"${BIN}" "${POS_ARGS[@]}" > pos2.log 2>&1
check_exit "second --archive-now" 0 $?
if [ -n "${WAL_SRC:-}" ] && [ -f "${ROOT}/remote-wal/cluster/node-0/wal/wal_archive.manifest" ]; then
  "${BIN}" --port 29104 --archive-now --object-store-uri "file://${ROOT}/remote-wal" \
    --archive-prefix cluster/node-0 --archive-dir "${ROOT}/run/real/wal-archive" \
    --db "${ROOT}/run/real/db/bustub.db" --raft-data "${ROOT}/run/real/raft" \
    --snapshot-dir "${ROOT}/run/real/snap" --hard-state "${ROOT}/run/real/hs.bin" > real2.log 2>&1
  check_exit "second real WAL --archive-now" 0 $?
fi

echo "=============================================="
if [ "${FAILED}" -eq 0 ]; then
  echo "SMOKE RESULT: PASS (warnings=${WARN})"
else
  echo "SMOKE RESULT: FAIL"
fi
echo "logs: ${ROOT}/run/*.log  object-store: ${ROOT}/object-store  remote-wal: ${ROOT}/remote-wal"
exit "${FAILED}"
