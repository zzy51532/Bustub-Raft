#!/usr/bin/env bash
#
# P0-6 第 3 项：C4 严格 FENCE 之后，备份/恢复脚本生成的 HST1 是否合法。
#
# 前置：`artifacts/backup-verify/` 由 `bash scripts/linux/verify_backup.sh` 生成
#       （含 restore/hard_state.pre_start.bin：脚本在"启动恢复节点之前"留档的 HST1）。
#
# 检查内容（不弱化 FENCE，只验证与负例）：
#   1) hard_state.pre_start.bin 逐字段合法：20B / magic 'HST1' / version 1 /
#      term == MANIFEST.last_term / voted_for=-1 / CRC32(前 16B)；
#   2) 用这份"脚本生成的 HST1"启动恢复节点（kv 状态机）→ 选主、`/query k0` = v0，
#      说明它合法且足以通过 C4 的 term 不回退校验；
#   3) 负例 A：删掉 HST1（term=0）→ 必须 FENCE（term_fence）拒绝启动；
#   4) 负例 B：把 HST1 term 改成 snapshot_term-1（CRC 仍合法）→ 必须 FENCE 拒绝启动；
#   5) 若存在 `artifacts/p0_6/verify_pitr/`（verify_pitr.sh 产物），顺带校验 PITR 恢复
#      目录的 HST1：term == PITR_WAL_META.hard_state_term >= 快照 MANIFEST.last_term。
#
# 用法（WSL Linux，仓库根目录；build-linux 已构建）：
#   bash artifacts/p0_6/check_c4_hst1.sh
#
# 退出码：0 = 全 PASS；1 = 有 FAIL。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
BACKUP_VERIFY="${BACKUP_VERIFY:-$ROOT/artifacts/backup-verify}"
WORK="$ROOT/artifacts/p0_6/c4_hst1"
BIN="$BUILD_DIR/bin/replicationd"
RAFTCTL="$BUILD_DIR/bin/raftctl"
FAILS=0
PIDS=()

log() { printf '[c4_hst1] %s\n' "$*"; }
fail() {
  printf '[c4_hst1] FAIL: %s\n' "$*" >&2
  FAILS=$((FAILS + 1))
}
ok() { printf '[c4_hst1] PASS: %s\n' "$*"; }

cleanup() {
  local pid
  for pid in ${PIDS[@]:-}; do kill -KILL "$pid" 2>/dev/null || true; done
  wait 2>/dev/null || true
}
trap cleanup EXIT

[[ -x "$BIN" && -x "$RAFTCTL" ]] || {
  echo "check_c4_hst1: 先构建 $BUILD_DIR（replicationd/raftctl）" >&2
  exit 1
}

# ── 前置产物 ────────────────────────────────────────────────────────────────
if [[ ! -f "$BACKUP_VERIFY/backup/backup.meta" || ! -f "$BACKUP_VERIFY/restore/hard_state.pre_start.bin" ]]; then
  log "没有最新备份产物，先跑一次 verify_backup.sh ..."
  bash "$ROOT/scripts/linux/verify_backup.sh" >"$ROOT/artifacts/p0_6/logs/verify_backup_for_c4.log" 2>&1 ||
    {
      echo "check_c4_hst1: verify_backup.sh 失败" >&2
      exit 1
    }
fi
[[ -f "$BACKUP_VERIFY/restore/hard_state.pre_start.bin" ]] || {
  echo "check_c4_hst1: 缺 $BACKUP_VERIFY/restore/hard_state.pre_start.bin（verify_backup.sh 未生成）" >&2
  exit 1
}
IDX="$(sed -n 's/^snapshot_index=//p' "$BACKUP_VERIFY/backup/backup.meta" | head -1)"
SNAPDIR="$BACKUP_VERIFY/backup/snap-$IDX"
MANIFEST="$SNAPDIR/MANIFEST"
HST_SRC="$BACKUP_VERIFY/restore/hard_state.pre_start.bin"
[[ -f "$MANIFEST" && -f "$HST_SRC" ]] || {
  echo "check_c4_hst1: 备份/留档不完整（index=$IDX）" >&2
  exit 1
}
rm -rf "$WORK"
mkdir -p "$WORK"
log "backup snapshot_index=$IDX manifest=$MANIFEST"
log "script HST1 (pre-start) sha256=$(sha256sum "$HST_SRC" | cut -d' ' -f1)"

check_hst() { # <path> <expected_term>
  python3 - "$1" "$2" <<'PY'
import struct, sys, zlib
path, want_term = sys.argv[1], int(sys.argv[2])
data = open(path, "rb").read()
if len(data) != 20:
    raise SystemExit(f"HST1 长度 {len(data)} != 20")
magic, version = struct.unpack_from("<IB", data, 0)
term, voted_for, crc = struct.unpack_from("<III", data, 8)
if magic != 0x31545348 or version != 1:
    raise SystemExit("HST1 magic/version 非法")
if zlib.crc32(data[:16]) & 0xFFFFFFFF != crc:
    raise SystemExit("HST1 CRC32 非法")
if term != want_term:
    raise SystemExit(f"HST1 term={term} != 期望 {want_term}")
if voted_for != 0xFFFFFFFF:
    raise SystemExit(f"HST1 voted_for={voted_for} != -1")
print(f"magic=HST1 version=1 bytes=20 term={term} voted_for=-1 crc32={crc:08x}")
PY
}

write_hst() { # <path> <term>
  python3 - "$1" "$2" <<'PY'
import struct, sys, zlib
path, term = sys.argv[1], int(sys.argv[2])
head = struct.pack("<IB3xII", 0x31545348, 1, term, 0xFFFFFFFF)
open(path, "wb").write(head + struct.pack("<I", zlib.crc32(head) & 0xFFFFFFFF))
PY
}

meta_term() { sed -n 's/^last_term=//p' "$MANIFEST" | head -1; }
SNAP_TERM="$(meta_term)"
log "MANIFEST last_index=$IDX last_term=$SNAP_TERM"

# ── 1. 留档 HST1 逐字段校验 ─────────────────────────────────────────────────
if OUT="$(check_hst "$HST_SRC" "$SNAP_TERM" 2>&1)"; then
  ok "verify_backup.sh 生成的启动前 HST1 合法：$OUT"
else
  fail "verify_backup.sh 生成的 HST1 非法：$OUT"
fi

make_case() { # <tag> <hst_mode: pre|missing|term> [term]
  local tag="$1" mode="$2" term="${3:-}"
  local dir="$WORK/$tag"
  rm -rf "$dir"
  mkdir -p "$dir/snap" "$dir/wal"
  cp -a "$SNAPDIR" "$dir/snap/"
  if [[ "$mode" == "pre" ]]; then
    cp -p "$HST_SRC" "$dir/hard_state.bin"
  elif [[ "$mode" == "term" ]]; then
    write_hst "$dir/hard_state.bin" "$term"
  fi
  printf '%s\n' "$dir"
}

start_replica() { # <dir> <log> -> pid
  local dir="$1" logf="$2" port
  port="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  echo "$port" >"$dir/port"
  "$BIN" --id 0 --port "$port" --peers "0:127.0.0.1:$port" \
    --data-dir "$dir/wal" --snapshot-dir "$dir/snap" --hard-state "$dir/hard_state.bin" \
    --state-machine kv --metrics-port 0 --log-level warn \
    >"$logf" 2>&1 </dev/null &
  echo $!
}

query_k0() { # <port>
  local port="$1" out _
  for _ in $(seq 1 100); do
    if out="$("$RAFTCTL" --port "$port" --query k0 2>/dev/null)" && grep -q "found=1" <<<"$out"; then
      printf '%s\n' "$out"
      return 0
    fi
    sleep 0.1
  done
  return 1
}

# ── 2. 正例：脚本生成的 HST1 → 恢复节点可启动/选主/查询 ──────────────────────
POS="$(make_case positive pre)"
LOG_POS="$WORK/positive.node.log"
PORT_POS="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
"$BIN" --id 0 --port "$PORT_POS" --peers "0:127.0.0.1:$PORT_POS" \
  --data-dir "$POS/wal" --snapshot-dir "$POS/snap" --hard-state "$POS/hard_state.bin" \
  --state-machine kv --metrics-port 0 --log-level warn \
  >"$LOG_POS" 2>&1 </dev/null &
PID_POS=$!
PIDS+=("$PID_POS")
READY=0
QUERY_POS=""
for _ in $(seq 1 200); do
  if ! kill -0 "$PID_POS" 2>/dev/null; then break; fi
  if QUERY_POS="$(query_k0 "$PORT_POS")"; then
    READY=1
    break
  fi
  sleep 0.1
done
if [[ "$READY" -eq 1 && "$QUERY_POS" == *"value=v0"* ]]; then
  ok "用脚本生成的 HST1 启动恢复节点成功：$QUERY_POS"
else
  fail "用脚本生成的 HST1 启动恢复节点/查询失败（日志 $LOG_POS）"
  tail -20 "$LOG_POS" >&2
fi
if grep -qE "recovery_fence|term_fence" "$LOG_POS" 2>/dev/null; then
  fail "正例日志出现 FENCE（不应出现）"
else
  ok "正例恢复过程无 FENCE"
fi
kill -KILL "$PID_POS" 2>/dev/null || true
wait "$PID_POS" 2>/dev/null || true

# ── 3/4. 负例：C4 严格 FENCE 不许弱化 ────────────────────────────────────────
fence_must_reject() { # <tag> <dir> <expect_reason>
  local tag="$1" dir="$2" reason="$3" logf
  logf="$WORK/$tag.node.log"
  local port pid exited=0 rc=0 _
  port="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  "$BIN" --id 0 --port "$port" --peers "0:127.0.0.1:$port" \
    --data-dir "$dir/wal" --snapshot-dir "$dir/snap" --hard-state "$dir/hard_state.bin" \
    --state-machine kv --metrics-port 0 --log-level warn \
    >"$logf" 2>&1 </dev/null &
  pid=$!
  PIDS+=("$pid")
  for _ in $(seq 1 100); do
    if ! kill -0 "$pid" 2>/dev/null; then
      wait "$pid" 2>/dev/null
      rc=$?
      exited=1
      break
    fi
    sleep 0.2
  done
  if [[ "$exited" -eq 1 && "$rc" -ne 0 ]] && grep -qE "$reason" "$logf"; then
    ok "[$tag] 严格 FENCE 拒绝启动（rc=$rc，日志含 $reason）"
  else
    fail "[$tag] 期望 FENCE 拒绝启动（exited=$exited rc=$rc，日志 $logf）"
    tail -10 "$logf" >&2
    kill -KILL "$pid" 2>/dev/null || true
  fi
}

MISSING="$(make_case fence_missing_hst missing)"
log "== 负例 A：删除 HST1（term=0 < snapshot last_term=$SNAP_TERM）"
fence_must_reject fence_missing_hst "$MISSING" "term_fence"

ROLLBACK_TERM=$((SNAP_TERM - 1))
ROLLED="$(make_case fence_rolled_back_hst term "$ROLLBACK_TERM")"
log "== 负例 B：HST1 term=$ROLLBACK_TERM（< snapshot last_term=$SNAP_TERM，CRC 仍合法）"
fence_must_reject fence_rolled_back_hst "$ROLLED" "term_fence"

# ── 5. 顺带校验 PITR 恢复产物的 HST1（bustub-pitr / pitr_restore.sh 侧）──────
PITR_ROOT="$ROOT/artifacts/p0_6/verify_pitr"
if [[ -f "$PITR_ROOT/restore_index/PITR_INFO" && -f "$PITR_ROOT/restore_index/hard_state.restore.bin" ]]; then
  PITR_META="$PITR_ROOT/restore_index/PITR_INFO"
  PITR_TERM="$(sed -n 's/^hard_state_term=//p' "$PITR_META" | head -1)"
  PITR_SNAPT="$(sed -n 's/^snapshot_term=//p' "$PITR_META" | head -1)"
  if OUT="$(check_hst "$PITR_ROOT/restore_index/hard_state.restore.bin" "$PITR_TERM" 2>&1)"; then
    ok "bustub-pitr 恢复时刻 HST1 合法（留档）：$OUT（PITR_INFO hard_state_term=$PITR_TERM）"
  else
    fail "bustub-pitr 恢复时刻 HST1 非法：$OUT"
  fi
  if [[ "$PITR_TERM" =~ ^[0-9]+$ && "$PITR_SNAPT" =~ ^[0-9]+$ && "$PITR_TERM" -ge "$PITR_SNAPT" ]]; then
    ok "PITR HST1 term=$PITR_TERM >= snapshot_term=$PITR_SNAPT"
  else
    fail "PITR HST1 term=$PITR_TERM < snapshot_term=$PITR_SNAPT"
  fi
else
  log "未发现 artifacts/p0_6/verify_pitr/restore_index（先跑 verify_pitr.sh 可覆盖 PITR 侧）"
fi

log ""
if [[ "$FAILS" -eq 0 ]]; then
  log "RESULT: PASS（C4 后备份脚本 HST1 合法；严格 FENCE 负例均被拒绝启动）"
  exit 0
fi
log "RESULT: FAIL（$FAILS 项失败）"
exit 1
