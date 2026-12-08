#!/usr/bin/env bash
#
# P0-6（docs/整合/37 §2 P0-6）真实 3 节点 SQL 集群 → 快照 → `file://` 对象存储归档
# → 备份恢复 → PITR（`--target-index` / `--target-time`）→ 重启 Query 的端到端复验。
#
# 覆盖：
#   1) 3 个真实 `bustub-replica --serve` 进程（Raft + BusTub SQL），`--object-store-uri
#      file://...` + `--archive-prefix` + `--archive-dir`；
#   2) 写 10 行 → `raftctl --snapshot` → 再写 5 行（快照之后）；
#   3) 运行期 ArchiveCoordinator 自动把快照世代上传到 file:// 对象存储（真归档）；
#   4) 停机后把 leader 的真实 WAL 段 + `wal_timeline.jsonl` 按 GC 语义（已封存段复制到
#      archive-dir）放进本地归档目录，再由生产归档路径 `--archive-now`
#      （`ArchiveCoordinator::RunOnce` 同源）上传 `<prefix>/wal/`（真 WAL 归档）；
#   5) `bustub-pitr restore --snapshot-index`（备份恢复）、`--target-index`、`--target-time`
#      三种恢复；每种都启动 `bustub-replica`（SQL 状态机）→ `/readyz` → SQL Query；
#   6) 校验行数 / 精确行集合（checksum）/ WAL 精确截断 / HST1 合法 / term 不回退；
#   7) 崩溃重启恢复节点后再 Query（term 继续不回退）；
#   8) C4 严格 FENCE 负例：缺 HST1（term=0）与 HST1 term-1 都必须 FENCE（拒绝启动）。
#
# 边界（如实登记，不弱化 FENCE）：
#   * 小集群 WAL 远未达到 64 MiB 段轮转阈值，而 `wal_archive` 口径是"活动段永不归档"，
#     因此运行期不会产生 WAL 归档；第 4 步按 `WalLog::TruncateBefore` 的 GC 语义把
#     leader 停机后的真实段 + timeline 复制到 archive-dir，再走生产上传路径。对象存储里
#     的 WAL/快照/timeline 都是真实产物，无 mock。
#   * `bustub-pitr --state-machine` 只接受 kv|log（仅写入 PITR_INFO 元数据）；本脚本不传，
#     因此 PITR_INFO 里 `state_machine=kv` 是元数据，不代表恢复数据；恢复节点必须用
#     `bustub-replica`（SQL）启动，不能用 replicationd（其只有 kv/log 状态机）。
#
# 用法（WSL Linux，仓库根目录；build-linux 已构建）：
#   bash scripts/linux/verify_pitr.sh
#   bash scripts/linux/verify_pitr.sh --work-dir artifacts/p0_6/verify_pitr --keep
#
# 环境变量：BUILD_DIR（默认 <root>/build-linux）、WORK_DIR、BASE_PORT（默认 35200）。
# 退出码：0 = 全 PASS；1 = 有 FAIL。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-linux}"
WORK="${WORK_DIR:-$ROOT/artifacts/p0_6/verify_pitr}"
BASE_PORT="${BASE_PORT:-35200}"
KEEP=0

usage() {
  sed -n '2,40p' "$0" | sed 's/^# \{0,1\}//'
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --work-dir)
      WORK="${2:-}"
      shift 2
      ;;
    --work-dir=*)
      WORK="${1#*=}"
      shift
      ;;
    --base-port)
      BASE_PORT="${2:-}"
      shift 2
      ;;
    --base-port=*)
      BASE_PORT="${1#*=}"
      shift
      ;;
    --keep)
      KEEP=1
      shift
      ;;
    -h | --help)
      usage
      exit 0
      ;;
    *)
      echo "verify_pitr: unknown arg: $1" >&2
      usage
      exit 2
      ;;
  esac
done

BIN="$BUILD_DIR/bin/bustub-replica"
SQLCLIENT="$BUILD_DIR/bin/bustub-sql-client"
RAFTCTL="$BUILD_DIR/bin/raftctl"
PITR="$BUILD_DIR/bin/bustub-pitr"
for tool in "$BIN" "$SQLCLIENT" "$RAFTCTL" "$PITR"; do
  [[ -x "$tool" ]] || {
    echo "verify_pitr: 缺少可执行文件 $tool（先构建 $BUILD_DIR）" >&2
    exit 1
  }
done
command -v python3 >/dev/null 2>&1 || {
  echo "verify_pitr: 需要 python3" >&2
  exit 1
}

rm -rf "$WORK"
mkdir -p "$WORK"
STORE_DIR="$WORK/objectstore"
STORE_URI="file://$STORE_DIR"
PREFIX="p06"

FAILS=0
PIDS=()
NODE_IDS=(0 1 2)
PORTS=()
METRICS=()
LEADER=""
CSV=""
PEERS=""

log() { printf '[verify_pitr] %s\n' "$*"; }
fail() {
  printf '[verify_pitr] FAIL: %s\n' "$*" >&2
  FAILS=$((FAILS + 1))
}
ok() { printf '[verify_pitr] PASS: %s\n' "$*"; }

cleanup() {
  local pid
  for pid in ${PIDS[@]:-}; do
    kill -TERM "$pid" 2>/dev/null || true
  done
  sleep 0.2
  for pid in ${PIDS[@]:-}; do
    kill -KILL "$pid" 2>/dev/null || true
  done
  wait 2>/dev/null || true
  if [[ "$KEEP" -eq 1 ]]; then
    log "keep work dir: $WORK"
  fi
}
trap cleanup EXIT

# ── 端口：取 6 个当前空闲的 loopback 端口（3 raft + 3 metrics）───────────────
pick_ports() {
  python3 - <<'PY'
import socket
socks = []
try:
    for _ in range(6):
        s = socket.socket()
        s.bind(("127.0.0.1", 0))
        socks.append(s)
    print(" ".join(str(s.getsockname()[1]) for s in socks))
finally:
    for s in socks:
        s.close()
PY
}
read -r -a PORT_ARR <<<"$(pick_ports)"
[[ ${#PORT_ARR[@]} -eq 6 ]] || {
  echo "verify_pitr: 取空闲端口失败" >&2
  exit 1
}
PORTS=("${PORT_ARR[0]}" "${PORT_ARR[1]}" "${PORT_ARR[2]}")
METRICS=("${PORT_ARR[3]}" "${PORT_ARR[4]}" "${PORT_ARR[5]}")
CSV="${PORTS[0]},${PORTS[1]},${PORTS[2]}"
PEERS="$CSV"
SQL_PORTS="$CSV"
log "work=$WORK"
log "raft ports=${PORTS[*]} metrics ports=${METRICS[*]} base_port=$BASE_PORT(ignored: random free ports)"

# ── 小工具 ──────────────────────────────────────────────────────────────────
metric() { # <metrics_port> <name>
  curl -fsS "http://127.0.0.1:$1/metrics" 2>/dev/null |
    grep -E "^$2\{|^$2 " | head -1 | sed -E 's/.*[} ] +//'
}

wait_readyz() { # <metrics_port> <tries(default 150, x0.2s)>
  local mport="$1" tries="${2:-150}"
  local _
  for _ in $(seq 1 "$tries"); do
    if curl -fsS "http://127.0.0.1:$mport/readyz" >/dev/null 2>&1; then return 0; fi
    sleep 0.2
  done
  return 1
}

wait_leader() {
  local out _
  for _ in $(seq 1 150); do
    out="$("$RAFTCTL" --port "${PORTS[0]}" --port "${PORTS[1]}" --port "${PORTS[2]}" --leader 2>/dev/null)"
    if [[ -n "$out" ]]; then
      printf '%s\n' "$out"
      return 0
    fi
    sleep 0.2
  done
  return 1
}

sql_all() { # <stmt> -> stdout（客户端语义：先输出查询结果行，最后一行 OK）
  timeout 30 "$SQLCLIENT" --ports "$SQL_PORTS" --sql "$1"
}
sql_scalar() { # <stmt> -> 第一行去空白
  sql_all "$1" 2>/dev/null | sed -n '1p' | tr -d '[:space:]'
}
sql_rows() { # <table> -> 升序逗号串（checksum 口径）
  sql_all "SELECT v FROM $1;" 2>/dev/null |
    sed 's/[[:space:]]*$//' |
    grep -E '^[0-9]+$' |
    sort -n |
    paste -sd, -
}

snapshot_index_of() { sed -n 's/.*index=\([0-9][0-9]*\).*/\1/p' <<<"$1" | head -1; }
meta_field() { sed -n "s/^$2=//p" "$1" | head -1; }

hst_term() { # <hst_path> -> "term voted_for"；非法格式返回非 0
  python3 - "$1" <<'PY'
import struct, sys, zlib
path = sys.argv[1]
data = open(path, "rb").read()
if len(data) != 20:
    raise SystemExit(f"bad HST1 size {len(data)} != 20: {path}")
magic, version = struct.unpack_from("<IB", data, 0)
term, voted_for, crc = struct.unpack_from("<III", data, 8)
if magic != 0x31545348 or version != 1:
    raise SystemExit(f"bad HST1 magic/version: {path}")
if zlib.crc32(data[:16]) & 0xFFFFFFFF != crc:
    raise SystemExit(f"bad HST1 crc: {path}")
print(term, voted_for)
PY
}

write_hst() { # <path> <term>；写一份合法 HST1（voted_for=-1）
  python3 - "$1" "$2" <<'PY'
import struct, sys, zlib
path, term = sys.argv[1], int(sys.argv[2])
head = struct.pack("<IB3xII", 0x31545348, 1, term, 0xFFFFFFFF)
open(path, "wb").write(head + struct.pack("<I", zlib.crc32(head) & 0xFFFFFFFF))
PY
}

# ── 1. 启动 3 节点 ──────────────────────────────────────────────────────────
start_cluster_node() { # <id>
  local i="$1"
  local dir="$WORK/node$i"
  mkdir -p "$dir"
  "$BIN" --id "$i" --port "${PORTS[$i]}" --peers "$PEERS" --metrics-port "${METRICS[$i]}" \
    --db "$dir/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hs.bin" --pid-file "$dir/pid" --archive-dir "$dir/wal-archive" \
    --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" \
    --wait-ms 15000 --serve >"$dir/node.log" 2>&1 </dev/null &
  PIDS+=("$!")
}

log "== 1. 启动 3 节点（SQL state machine，object store=$STORE_URI prefix=$PREFIX）"
for i in "${NODE_IDS[@]}"; do
  start_cluster_node "$i"
  log "node$i pid=${PIDS[$i]} raft=${PORTS[$i]} metrics=${METRICS[$i]}"
done
READY=0
for i in "${NODE_IDS[@]}"; do
  if wait_readyz "${METRICS[$i]}" 300; then
    log "node$i /readyz 200"
  else
    fail "node$i /readyz 超时"
  fi
done
for i in "${NODE_IDS[@]}"; do
  curl -fsS "http://127.0.0.1:${METRICS[$i]}/readyz" >/dev/null 2>&1 && READY=$((READY + 1))
done
[[ "$READY" -eq 3 ]] || fail "readyz 只有 $READY/3"

LEADER_PORT="$(wait_leader)" || LEADER_PORT=""
if [[ -z "$LEADER_PORT" ]]; then
  fail "3 节点没有选出 leader"
  tail -20 "$WORK"/node*/node.log >&2
  exit 1
fi
LEADER=""
for i in "${NODE_IDS[@]}"; do
  [[ "${PORTS[$i]}" == "$LEADER_PORT" ]] && LEADER="$i"
done
[[ -n "$LEADER" ]] || {
  fail "leader 端口 $LEADER_PORT 不属于任何节点"
  exit 1
}
log "leader=node$LEADER port=$LEADER_PORT"
# 等 leader 提交首个 no-op（commit_index>=1），避免选举抖动窗口里开始写。
for _ in $(seq 1 100); do
  leader_commit="$(metric "${METRICS[$LEADER]}" raft_commit_index)"
  leader_commit="${leader_commit%.*}"
  [[ "$leader_commit" =~ ^[0-9]+$ && "$leader_commit" -ge 1 ]] && break
  sleep 0.1
done
log "leader commit_index=${leader_commit:-unknown}"

# ── 2. 写数据 → 快照 → 再写 ─────────────────────────────────────────────────
log "== 2. CREATE TABLE pitr(v int) + INSERT 0..9"
sql_all "CREATE TABLE pitr(v int);" >/dev/null || fail "CREATE TABLE 失败"
for i in $(seq 0 9); do
  sql_all "INSERT INTO pitr VALUES ($i);" >/dev/null || fail "INSERT $i 失败"
  sleep 0.03
done
COUNT_BEFORE="$(sql_scalar 'SELECT COUNT(*) FROM pitr;')"
SUM_BEFORE="$(sql_scalar 'SELECT SUM(v) FROM pitr;')"
ROWS_BEFORE="$(sql_rows pitr)"
[[ "$COUNT_BEFORE" == "10" ]] && ok "快照前行数=10" || fail "快照前行数=$COUNT_BEFORE != 10"
[[ "$SUM_BEFORE" == "45" ]] && ok "快照前 SUM=45" || fail "快照前 SUM=$SUM_BEFORE != 45"
log "快照前 rows checksum=$ROWS_BEFORE"

log "== 2. raftctl --snapshot 触发 leader 在线快照"
SNAP_OUT="$(timeout 30 "$RAFTCTL" --port "${PORTS[0]}" --port "${PORTS[1]}" --port "${PORTS[2]}" --snapshot 2>&1)"
SNAP_INDEX="$(snapshot_index_of "$SNAP_OUT")"
log "snapshot output: $SNAP_OUT"
if [[ -z "$SNAP_INDEX" || "$SNAP_INDEX" -le 0 ]]; then
  fail "快照 index 非法: $SNAP_OUT"
  exit 1
fi
LEADER_SNAP_DIR="$WORK/node$LEADER/snap"
if [[ -f "$LEADER_SNAP_DIR/snap-$SNAP_INDEX/MANIFEST" && -f "$LEADER_SNAP_DIR/snap-$SNAP_INDEX/state.bin" ]]; then
  ok "leader 本地快照世代 snap-$SNAP_INDEX 存在（MANIFEST+state.bin）"
else
  fail "leader 本地快照世代 snap-$SNAP_INDEX 缺失（$LEADER_SNAP_DIR）"
  exit 1
fi
SNAP_TERM="$(meta_field "$LEADER_SNAP_DIR/snap-$SNAP_INDEX/MANIFEST" last_term)"
log "snapshot_index=$SNAP_INDEX snapshot_term=$SNAP_TERM"

log "== 2. 快照之后写 5 行（10..14）"
for i in $(seq 10 14); do
  sql_all "INSERT INTO pitr VALUES ($i);" >/dev/null || fail "INSERT $i 失败"
  sleep 0.03
done
COUNT_AFTER="$(sql_scalar 'SELECT COUNT(*) FROM pitr;')"
SUM_AFTER="$(sql_scalar 'SELECT SUM(v) FROM pitr;')"
ROWS_AFTER="$(sql_rows pitr)"
[[ "$COUNT_AFTER" == "15" ]] && ok "快照后行数=15" || fail "快照后行数=$COUNT_AFTER != 15"
[[ "$SUM_AFTER" == "105" ]] && ok "快照后 SUM=105" || fail "快照后 SUM=$SUM_AFTER != 105"
log "快照后 rows checksum=$ROWS_AFTER"

# ── 3. 运行期对象存储归档（快照世代）─────────────────────────────────────────
log "== 3. 等待运行期 ArchiveCoordinator 上传快照世代到 file:// 对象存储"
ARCHIVED_SNAP=0
for _ in $(seq 1 80); do
  if [[ -f "$STORE_DIR/$PREFIX/snapshots/snap-$SNAP_INDEX/MANIFEST" &&
    -f "$STORE_DIR/$PREFIX/snapshots/snap-$SNAP_INDEX/state.bin" &&
    -f "$STORE_DIR/$PREFIX/snapshots/snap-$SNAP_INDEX/ARCHIVE_META" ]]; then
    ARCHIVED_SNAP=1
    break
  fi
  sleep 0.5
done
if [[ "$ARCHIVED_SNAP" -eq 1 ]]; then
  ok "对象存储已出现 snapshots/snap-$SNAP_INDEX/{MANIFEST,state.bin,ARCHIVE_META}"
else
  fail "30s 内对象存储没有 snap-$SNAP_INDEX 世代"
fi
# ARCHIVE_META 与 MANIFEST 的 term/bytes/state_crc 必须自洽（归档本身可校验）。
python3 - "$STORE_DIR/$PREFIX/snapshots/snap-$SNAP_INDEX" <<'PY' || fail "归档快照 MANIFEST/ARCHIVE_META/state.bin 交叉校验失败"
import pathlib, sys, zlib
gen = pathlib.Path(sys.argv[1])
def parse(path):
    fields = {}
    for line in path.read_text().splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            fields[k.strip()] = v.strip()
    return fields
manifest = parse(gen / "MANIFEST")
archive = parse(gen / "ARCHIVE_META")
state = (gen / "state.bin").read_bytes()
assert manifest["last_index"] == archive["index"], f"index mismatch {manifest['last_index']} != {archive['index']}"
assert manifest["last_term"] == archive["term"], "term mismatch"
assert int(manifest["state_bytes"]) == len(state) == int(archive["bytes"]), "state bytes mismatch"
crc = f"{zlib.crc32(state) & 0xFFFFFFFF:08x}"
assert crc == manifest["state_crc"] == archive["state_crc"], f"state crc mismatch {crc}"
print(f"[verify_pitr] 归档快照校验通过: index={manifest['last_index']} term={manifest['last_term']} bytes={len(state)}")
PY

log "== 3. 停机（3 节点）"
for pid in "${PIDS[@]}"; do kill -TERM "$pid" 2>/dev/null || true; done
sleep 0.5
for pid in "${PIDS[@]}"; do kill -KILL "$pid" 2>/dev/null || true; done
wait 2>/dev/null || true
PIDS=()
log "3 节点已停止"

# ── 4. WAL + timeline 归档（真实段，GC 语义 → archive-now 生产上传路径）──────
log "== 4. 按 GC 语义把 leader 真实 WAL 段 + timeline 放入 archive-dir，再 --archive-now 上传"
LEADER_DIR="$WORK/node$LEADER"
LEADER_RAFT="$LEADER_DIR/raft"
[[ -f "$LEADER_RAFT/CURRENT" ]] || fail "leader CURRENT 缺失: $LEADER_RAFT"
mkdir -p "$LEADER_DIR/wal-archive"
SEEDED=0
for f in "$LEADER_RAFT"/wal-*.log; do
  [[ -f "$f" ]] || continue
  cp -p "$f" "$LEADER_DIR/wal-archive/"
  SEEDED=$((SEEDED + 1))
done
[[ "$SEEDED" -ge 1 ]] || fail "leader WAL 段数量=$SEEDED"
if [[ -f "$LEADER_RAFT/wal_timeline.jsonl" ]]; then
  cp -p "$LEADER_RAFT/wal_timeline.jsonl" "$LEADER_DIR/wal-archive/"
  ok "timeline sidecar 已复制到 archive-dir"
else
  fail "leader wal_timeline.jsonl 缺失"
fi

ARCHIVE_NOW_LOG="$WORK/archive_now.log"
if "$BIN" --id 0 --port "${PORTS[0]}" --peers "${PORTS[0]}" \
  --db "$LEADER_DIR/bustub.db" --raft-data "$LEADER_RAFT" --snapshot-dir "$LEADER_DIR/snap" \
  --hard-state "$LEADER_DIR/hs.bin" --archive-dir "$LEADER_DIR/wal-archive" \
  --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" --archive-now \
  >"$ARCHIVE_NOW_LOG" 2>&1; then
  ok "--archive-now 成功（生产归档路径）"
else
  fail "--archive-now 失败（见 $ARCHIVE_NOW_LOG）"
  tail -20 "$ARCHIVE_NOW_LOG" >&2
fi

ARCHIVE_WAL_DIR="$STORE_DIR/$PREFIX/wal"
WAL_MANIFEST="$ARCHIVE_WAL_DIR/wal_archive.manifest"
[[ -f "$WAL_MANIFEST" ]] && ok "对象存储出现 wal/wal_archive.manifest" || fail "对象存储缺 wal_archive.manifest"
[[ -f "$ARCHIVE_WAL_DIR/wal_timeline.jsonl" ]] && ok "对象存储出现 wal/wal_timeline.jsonl" || fail "对象存储缺 wal_timeline.jsonl"
WAL_SEGMENTS=$(find "$ARCHIVE_WAL_DIR" -maxdepth 1 -name 'wal-*.log' 2>/dev/null | wc -l)
[[ "$WAL_SEGMENTS" -ge 1 ]] && ok "对象存储 WAL 段数量=$WAL_SEGMENTS" || fail "对象存储没有 WAL 段"
if [[ ! -f "$WAL_MANIFEST" ]]; then
  exit 1
fi

# ── 5. 解析真实 WAL：SQL 命令 → index / term / timeline 映射 ──────────────────
log "== 5. 解析归档 WAL 记录（SQL 命令 → index）与 timeline"
WAL_PARSE_OK=1
python3 - "$ARCHIVE_WAL_DIR" "$WORK/wal_index.tsv" "$WORK/wal_meta.txt" <<'PY' || WAL_PARSE_OK=0
import pathlib, re, struct, sys
archive, out_tsv, out_meta = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]), pathlib.Path(sys.argv[3])
seg_magic = 0x31534C57  # 'WLS1'
rec_magic = 0x524C4157  # 'WALR'
records = []
for path in sorted(archive.glob("wal-*.log")):
    data = path.read_bytes()
    if len(data) < 20 or struct.unpack_from("<I", data, 0)[0] != seg_magic:
        raise SystemExit(f"bad segment header: {path}")
    start = struct.unpack_from("<I", data, 8)[0]
    offset, idx = 20, start
    while offset < len(data):
        if struct.unpack_from("<I", data, offset)[0] != rec_magic:
            raise SystemExit(f"bad record magic {path}@{offset}")
        term = struct.unpack_from("<I", data, offset + 8)[0]
        payload_len = struct.unpack_from("<I", data, offset + 20)[0]
        payload = data[offset + 24 : offset + 24 + payload_len]
        records.append({"index": idx, "term": term, "payload": payload})
        offset += 24 + payload_len + 4
        idx += 1
timeline = {}
tl_path = archive / "wal_timeline.jsonl"
if not tl_path.exists():
    raise SystemExit("wal_timeline.jsonl missing")
import json
for line in tl_path.read_text().splitlines():
    line = line.strip()
    if not line:
        continue
    row = json.loads(line)
    timeline[int(row["index"])] = int(row["ts_ms"])
create_index = None
insert_indexes = {}
for rec in records:
    payload = rec["payload"]
    if b"CREATE TABLE pitr" in payload:
        create_index = rec["index"]
    m = re.search(rb"INSERT INTO pitr VALUES \((\d+)\)", payload)
    if m:
        insert_indexes[int(m.group(1))] = rec["index"]
lines = ["index\tterm\tsqlkind"]
for rec in records:
    payload = rec["payload"]
    kind = "noop" if not payload else "other"
    if b"CREATE TABLE pitr" in payload:
        kind = "create"
    m = re.search(rb"INSERT INTO pitr VALUES \((\d+)\)", payload)
    if m:
        kind = f"insert:{int(m.group(1))}"
    lines.append(f"{rec['index']}\t{rec['term']}\t{kind}")
out_tsv.write_text("\n".join(lines) + "\n")
last = records[-1]["index"] if records else 0
meta = {
    "records": len(records),
    "first_index": records[0]["index"] if records else 0,
    "last_index": last,
    "max_term": max((r["term"] for r in records), default=0),
    "create_index": create_index or 0,
    "timeline_records": len(timeline),
}
for value in sorted(insert_indexes):
    meta[f"insert_{value}"] = insert_indexes[value]
    meta[f"ts_{insert_indexes[value]}"] = timeline.get(insert_indexes[value], -1)
out_meta.write_text("\n".join(f"{k}={v}" for k, v in meta.items()) + "\n")
for k, v in meta.items():
    print(f"[verify_pitr] wal_meta {k}={v}")
PY
if [[ "$WAL_PARSE_OK" -ne 1 ]]; then
  fail "解析 WAL 失败"
  exit 1
fi

wal_meta_get() { sed -n "s/^$1=//p" "$WORK/wal_meta.txt" | head -1; }
WAL_FIRST="$(wal_meta_get first_index)"
WAL_LAST="$(wal_meta_get last_index)"
WAL_MAX_TERM="$(wal_meta_get max_term)"
CREATE_INDEX="$(wal_meta_get create_index)"
[[ "$WAL_FIRST" -ge 1 ]] || fail "WAL first_index=$WAL_FIRST"
[[ "$WAL_LAST" -gt "$SNAP_INDEX" ]] && ok "WAL last_index=$WAL_LAST > snapshot_index=$SNAP_INDEX" ||
  fail "WAL 没有覆盖快照之后的记录（last=$WAL_LAST snap=$SNAP_INDEX）"
[[ "$CREATE_INDEX" -gt 0 && "$CREATE_INDEX" -le "$SNAP_INDEX" ]] &&
  ok "CREATE TABLE 在快照内（index=$CREATE_INDEX <= $SNAP_INDEX）" ||
  fail "CREATE TABLE index=$CREATE_INDEX 不在快照前"
for v in 0 9 10 14; do
  idx="$(wal_meta_get "insert_$v")"
  [[ -n "$idx" && "$idx" -gt 0 ]] || fail "WAL 里找不到 INSERT $v 的 index"
done
POST_INDEXES=()
for v in 10 11 12 13 14; do
  POST_INDEXES+=("$(wal_meta_get "insert_$v")")
done
for v in 10 11 12 13 14; do
  idx="$(wal_meta_get "insert_$v")"
  [[ "$idx" -gt "$SNAP_INDEX" ]] && ok "INSERT $v index=$idx 在快照之后" || fail "INSERT $v index=$idx 不在快照之后"
done
# 目标：写入值 12 的那条 INSERT（快照之后第 3 条）。精确行集合 = 0..12。
TARGET_INDEX="$(wal_meta_get insert_12)"
[[ -n "$TARGET_INDEX" && "$TARGET_INDEX" -gt "$SNAP_INDEX" ]] || {
  fail "target_index 非法: $TARGET_INDEX"
  exit 1
}
EXPECT_SCORE_IDX=0
for v in 10 11 12 13 14; do
  idx="$(wal_meta_get "insert_$v")"
  [[ "$idx" -le "$TARGET_INDEX" ]] && EXPECT_SCORE_IDX=$((EXPECT_SCORE_IDX + 1))
done
EXPECT_COUNT_IDX=$((10 + EXPECT_SCORE_IDX))
EXPECT_SUM_IDX=$((45))
for v in 10 11 12 13 14; do
  idx="$(wal_meta_get "insert_$v")"
  [[ "$idx" -le "$TARGET_INDEX" ]] && EXPECT_SUM_IDX=$((EXPECT_SUM_IDX + v))
done
EXPECT_ROWS_IDX="$(seq 0 $((EXPECT_COUNT_IDX - 1)) | paste -sd, -)"
log "target_index(INSERT 12)=$TARGET_INDEX → 期望行数=$EXPECT_COUNT_IDX SUM=$EXPECT_SUM_IDX rows=$EXPECT_ROWS_IDX"

TARGET_TS="$(wal_meta_get "ts_$TARGET_INDEX")"
[[ -n "$TARGET_TS" && "$TARGET_TS" -gt 0 ]] || fail "timeline 里没有 index=$TARGET_INDEX 的 ts_ms"
log "target_time(TARGET_INDEX 的 ts_ms)=$TARGET_TS"

# ── 6. PITR 恢复 + 启动 Query（备份快照 / target-index / target-time）───────
BASE_TERM_FLOOR=$((SNAP_TERM > WAL_MAX_TERM ? SNAP_TERM : WAL_MAX_TERM))
log "term floor = max(snapshot_term=$SNAP_TERM, wal_max_term=$WAL_MAX_TERM) = $BASE_TERM_FLOOR"

start_restored_node() { # <dir> <rag_port> <metrics_port> <tag> -> pid
  local dir="$1" port="$2" mport="$3" tag="$4"
  mkdir -p "$dir/db"
  "$BIN" --id 0 --port "$port" --peers "$port" --metrics-port "$mport" \
    --db "$dir/db/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hard_state.bin" --wait-ms 15000 --serve \
    >"$WORK/$tag.node.log" 2>&1 </dev/null &
  echo $!
}

run_restored_query() { # <dir> <tag> <expected_count> <expected_sum> <expected_rows>
  local dir="$1" tag="$2" exp_count="$3" exp_sum="$4" exp_rows="$5"
  local port mport pid
  # P0-6 留档：启动节点前把"恢复时刻的 HST1"复制一份（节点起来后会按选举 term+1
  # 覆写 hard_state.bin，留档用于逐字节审计，见 artifacts/p0_6/check_c4_hst1.sh）。
  if [[ -f "$dir/hard_state.bin" && ! -f "$dir/hard_state.restore.bin" ]]; then
    cp -p "$dir/hard_state.bin" "$dir/hard_state.restore.bin"
  fi
  port="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  mport="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  pid="$(start_restored_node "$dir" "$port" "$mport" "$tag")"
  PIDS+=("$pid")
  local ready=0 _
  for _ in $(seq 1 300); do
    if ! kill -0 "$pid" 2>/dev/null; then break; fi
    if curl -fsS "http://127.0.0.1:$mport/readyz" >/dev/null 2>&1; then
      ready=1
      break
    fi
    sleep 0.2
  done
  if [[ "$ready" -ne 1 ]]; then
    fail "[$tag] 恢复节点 /readyz 未 200（进程可能 FENCE 退出；日志 $WORK/$tag.node.log）"
    tail -20 "$WORK/$tag.node.log" >&2
    kill -KILL "$pid" 2>/dev/null || true
    return 1
  fi
  if grep -q "recovery_fence\|term_fence" "$WORK/$tag.node.log"; then
    fail "[$tag] 恢复节点日志出现 FENCE"
  else
    ok "[$tag] /readyz 200，恢复过程无 FENCE"
  fi
  local term="" _
  for _ in $(seq 1 150); do
    term="$(metric "$mport" raft_term)"
    term="${term%.*}"
    [[ "$term" =~ ^[0-9]+$ ]] && break
    sleep 0.2
  done
  [[ "$term" =~ ^[0-9]+$ ]] || fail "[$tag] 读不到 raft_term"
  if [[ "$term" =~ ^[0-9]+$ && "$term" -ge "$BASE_TERM_FLOOR" ]]; then
    ok "[$tag] 启动后 raft_term=$term >= 归档 term 下界 $BASE_TERM_FLOOR（term 不回退）"
  else
    fail "[$tag] 启动后 raft_term=$term < 归档 term 下界 $BASE_TERM_FLOOR（term 回退）"
  fi
  local count sum rows saved_ports="$SQL_PORTS"
  SQL_PORTS="$port"
  count="$(sql_scalar 'SELECT COUNT(*) FROM pitr;')"
  sum="$(sql_scalar 'SELECT SUM(v) FROM pitr;')"
  rows="$(sql_rows pitr)"
  SQL_PORTS="$saved_ports"
  [[ "$count" == "$exp_count" ]] && ok "[$tag] 行数=$count（期望 $exp_count）" ||
    fail "[$tag] 行数=$count != $exp_count"
  [[ "$sum" == "$exp_sum" ]] && ok "[$tag] SUM=$sum（期望 $exp_sum）" ||
    fail "[$tag] SUM=$sum != $exp_sum"
  [[ "$rows" == "$exp_rows" ]] && ok "[$tag] 行集合 checksum 精确匹配" ||
    fail "[$tag] 行集合 checksum=$rows != $exp_rows"
  # 崩溃重启：同一恢复目录再起一次，Query 结果不变、term 不降。
  kill -KILL "$pid" 2>/dev/null || true
  wait "$pid" 2>/dev/null || true
  local pid2 term2 ready2=0 _
  port="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  mport="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  pid2="$(start_restored_node "$dir" "$port" "$mport" "$tag.restart")"
  PIDS+=("$pid2")
  for _ in $(seq 1 300); do
    if ! kill -0 "$pid2" 2>/dev/null; then break; fi
    if curl -fsS "http://127.0.0.1:$mport/readyz" >/dev/null 2>&1; then ready2=1; break; fi
    sleep 0.2
  done
  if [[ "$ready2" -eq 1 ]]; then
    for _ in $(seq 1 150); do
      term2="$(metric "$mport" raft_term)"
      term2="${term2%.*}"
      [[ "$term2" =~ ^[0-9]+$ ]] && break
      sleep 0.2
    done
    local count2 rows2
    SQL_PORTS="$port"
    count2="$(sql_scalar 'SELECT COUNT(*) FROM pitr;')"
    rows2="$(sql_rows pitr)"
    SQL_PORTS="$saved_ports"
    [[ "$count2" == "$exp_count" && "$rows2" == "$exp_rows" ]] &&
      ok "[$tag] 崩溃重启后 Query 仍一致（行数=$count2）" ||
      fail "[$tag] 崩溃重启后 Query 不一致（行数=$count2，期望 $exp_count）"
    if [[ "$term2" =~ ^[0-9]+$ && "$term" =~ ^[0-9]+$ && "$term2" -ge "$term" ]]; then
      ok "[$tag] 崩溃重启后 raft_term=$term2 >= 重启前 $term（term 不回退）"
    else
      fail "[$tag] 崩溃重启后 raft_term=$term2 < 重启前 $term"
    fi
  else
    fail "[$tag] 崩溃重启后 /readyz 未 200（日志 $WORK/$tag.restart.node.log）"
  fi
  kill -KILL "$pid2" 2>/dev/null || true
  wait "$pid2" 2>/dev/null || true
  return 0
}

check_restore_hst() { # <dir> <tag>
  local dir="$1" tag="$2" out term voted
  for p in "$dir/hard_state.bin" "$dir/raft/hard_state.bin"; do
    [[ -f "$p" ]] || {
      fail "[$tag] 缺 HST1: $p"
      continue
    }
    out="$(hst_term "$p" 2>&1)" || {
      fail "[$tag] HST1 非法: $out"
      continue
    }
    term="${out%% *}"
    voted="${out##* }"
    HST_REL="${p#"$dir/"}"
    if [[ "$term" -ge "$SNAP_TERM" ]]; then
      ok "[$tag] HST1 $HST_REL term=$term >= snapshot_term=$SNAP_TERM"
    else
      fail "[$tag] HST1 $HST_REL term=$term < snapshot_term=$SNAP_TERM（term 回退）"
    fi
    [[ "$voted" == "4294967295" ]] && ok "[$tag] HST1 voted_for=-1" || fail "[$tag] HST1 voted_for=$voted != -1"
  done
}

log "== 6a. 备份恢复：bustub-pitr restore --snapshot-index $SNAP_INDEX（只恢复备份点）"
RESTORE_SNAP="$WORK/restore_snapshot"
if "$PITR" restore --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" \
  --snapshot-index "$SNAP_INDEX" --out "$RESTORE_SNAP" >"$WORK/pitr_snapshot.log" 2>&1; then
  ok "--snapshot-index $SNAP_INDEX 恢复 rc=0"
else
  fail "--snapshot-index $SNAP_INDEX 恢复失败（$WORK/pitr_snapshot.log）"
  tail -20 "$WORK/pitr_snapshot.log" >&2
fi
[[ "$(meta_field "$RESTORE_SNAP/PITR_INFO" snapshot_index)" == "$SNAP_INDEX" ]] &&
  ok "PITR_INFO snapshot_index=$SNAP_INDEX" || fail "PITR_INFO snapshot_index 不匹配"
[[ "$(meta_field "$RESTORE_SNAP/PITR_INFO" restore_mode)" == "snapshot_only" ]] &&
  ok "PITR_INFO restore_mode=snapshot_only" || fail "PITR_INFO restore_mode 不是 snapshot_only"
HST_SNAP_META="$(meta_field "$RESTORE_SNAP/PITR_INFO" hard_state_term)"
if [[ "$HST_SNAP_META" =~ ^[0-9]+$ && "$HST_SNAP_META" -ge "$SNAP_TERM" ]]; then
  ok "PITR_INFO hard_state_term=$HST_SNAP_META >= snapshot_term=$SNAP_TERM"
else
  fail "PITR_INFO hard_state_term=$HST_SNAP_META < snapshot_term=$SNAP_TERM"
fi
check_restore_hst "$RESTORE_SNAP" snapshot
run_restored_query "$RESTORE_SNAP" restore_snapshot 10 45 "0,1,2,3,4,5,6,7,8,9"

log "== 6b. PITR --target-index $TARGET_INDEX（精确截断到目标 index）"
RESTORE_IDX="$WORK/restore_index"
if "$PITR" restore --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" \
  --target-index "$TARGET_INDEX" --out "$RESTORE_IDX" >"$WORK/pitr_index.log" 2>&1; then
  ok "--target-index $TARGET_INDEX 恢复 rc=0"
else
  fail "--target-index $TARGET_INDEX 恢复失败（$WORK/pitr_index.log）"
  tail -20 "$WORK/pitr_index.log" >&2
fi
if [[ "$(meta_field "$RESTORE_IDX/PITR_INFO" target_index)" == "$TARGET_INDEX" &&
  "$(meta_field "$RESTORE_IDX/PITR_INFO" last_wal_index)" == "$TARGET_INDEX" ]]; then
  ok "PITR_INFO target_index=last_wal_index=$TARGET_INDEX（WAL 精确截断）"
else
  fail "PITR_INFO target/last_wal_index 与 $TARGET_INDEX 不一致"
fi
RECORDS_REPLAYED="$(meta_field "$RESTORE_IDX/PITR_INFO" records_replayed)"
EXPECT_REPLAYED=$((TARGET_INDEX - SNAP_INDEX))
[[ "$RECORDS_REPLAYED" == "$EXPECT_REPLAYED" ]] &&
  ok "records_replayed=$RECORDS_REPLAYED == target-snapshot=$EXPECT_REPLAYED" ||
  fail "records_replayed=$RECORDS_REPLAYED != $EXPECT_REPLAYED"
check_restore_hst "$RESTORE_IDX" index
run_restored_query "$RESTORE_IDX" restore_index "$EXPECT_COUNT_IDX" "$EXPECT_SUM_IDX" "$EXPECT_ROWS_IDX"

log "== 6c. PITR --target-time $TARGET_TS（经归档 timeline 解析到 index）"
RESTORE_TIME="$WORK/restore_time"
if "$PITR" restore --object-store-uri "$STORE_URI" --archive-prefix "$PREFIX" \
  --target-time "$TARGET_TS" --out "$RESTORE_TIME" >"$WORK/pitr_time.log" 2>&1; then
  ok "--target-time $TARGET_TS 恢复 rc=0"
else
  fail "--target-time $TARGET_TS 恢复失败（$WORK/pitr_time.log）"
  tail -20 "$WORK/pitr_time.log" >&2
fi
RESOLVED_TARGET="$(meta_field "$RESTORE_TIME/PITR_INFO" target_index)"
[[ "$RESOLVED_TARGET" == "$TARGET_INDEX" ]] &&
  ok "target-time 解析为 index=$RESOLVED_TARGET（期望 $TARGET_INDEX）" ||
  fail "target-time 解析为 index=$RESOLVED_TARGET != $TARGET_INDEX"
[[ "$(meta_field "$RESTORE_TIME/PITR_INFO" resolved_target_time_ms)" == "$TARGET_TS" ]] &&
  ok "PITR_INFO resolved_target_time_ms=$TARGET_TS" || fail "resolved_target_time_ms 不匹配"
check_restore_hst "$RESTORE_TIME" time
run_restored_query "$RESTORE_TIME" restore_time "$EXPECT_COUNT_IDX" "$EXPECT_SUM_IDX" "$EXPECT_ROWS_IDX"

# ── 7. C4 严格 FENCE 负例（不弱化：缺 HST1 / term 回退都必须拒绝启动）────────
fence_case() { # <tag> <src_dir> <term_or_empty>
  local tag="$1" src="$2" term_value="${3:-}"
  local dir="$WORK/fence_$tag"
  rm -rf "$dir"
  cp -a "$src" "$dir" 2>/dev/null
  rm -rf "$dir/db"
  if [[ -z "$term_value" ]]; then
    rm -f "$dir/hard_state.bin" "$dir/raft/hard_state.bin"
    log "== 7. FENCE 负例[$tag]：删除 HST1（term=0）必须拒绝启动"
  else
    write_hst "$dir/hard_state.bin" "$term_value"
    write_hst "$dir/raft/hard_state.bin" "$term_value"
    log "== 7. FENCE 负例[$tag]：HST1 term=$term_value < snapshot_term=$SNAP_TERM 必须拒绝启动"
  fi
  local port mport logf pid _
  port="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  mport="$(python3 -c 'import socket;s=socket.socket();s.bind(("127.0.0.1",0));print(s.getsockname()[1]);s.close()')"
  logf="$WORK/fence_$tag.node.log"
  "$BIN" --id 0 --port "$port" --peers "$port" --metrics-port "$mport" \
    --db "$dir/db/bustub.db" --raft-data "$dir/raft" --snapshot-dir "$dir/snap" \
    --hard-state "$dir/hard_state.bin" --wait-ms 5000 --serve >"$logf" 2>&1 </dev/null &
  pid=$!
  PIDS+=("$pid")
  local exited=0 rc=0 readyz_ever=0 _
  for _ in $(seq 1 100); do
    if ! kill -0 "$pid" 2>/dev/null; then
      wait "$pid" 2>/dev/null
      rc=$?
      exited=1
      break
    fi
    if curl -fsS "http://127.0.0.1:$mport/readyz" >/dev/null 2>&1; then
      readyz_ever=1
      break
    fi
    sleep 0.2
  done
  if [[ "$readyz_ever" -eq 1 ]]; then
    fail "[$tag] FENCE 负例：节点竟然 /readyz 200（严格 FENCE 被弱化）"
    kill -KILL "$pid" 2>/dev/null || true
    return
  fi
  if [[ "$exited" -eq 1 && "$rc" -ne 0 ]] && grep -qE "term_fence|hard_state_fence" "$logf"; then
    ok "[$tag] 已按 C4 严格 FENCE 拒绝启动（rc=$rc，日志含 term_fence/hard_state_fence）"
  else
    fail "[$tag] 期望 FENCE 拒绝启动（exited=$exited rc=$rc），见 $logf"
    tail -10 "$logf" >&2
    kill -KILL "$pid" 2>/dev/null || true
  fi
}

fence_case missing_hst "$RESTORE_IDX" ""
fence_case rolled_back_hst "$RESTORE_IDX" "$((SNAP_TERM - 1))"

# ── 8. 汇总 ────────────────────────────────────────────────────────────────
if [[ "$FAILS" -eq 0 ]]; then
  log "RESULT: PASS（3 节点写入→快照→file:// 对象存储归档→备份恢复/PITR index+PITR time→重启 Query→C4 FENCE 负例）"
  exit 0
fi
log "RESULT: FAIL（$FAILS 项失败）"
exit 1
