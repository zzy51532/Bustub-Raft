#!/usr/bin/env bash
# R0b_20261127 step A (v2): copy writable-closure snapshot, per-file SHA256, guard hashes (before)
# T01 / docs/整合/17_Phase4后续执行计划.md §T01, §9.1
# Writes ONLY under artifacts/. Run from repo root.
# NOTE: paths are pre-loaded with mapfile because MSYS sha256sum consumes stdin inside read-loops.
set -u

ROOT="$(pwd)"
BASE="$ROOT/artifacts/rollback/R0b_20261127"
META="$BASE/_meta"

DIRS=(
  src/include/replication
  src/replication
  src/bustub_replica
  src/include/bustub_replica
  tools
  test/replica
  test/recovery
  src/catalog
  src/storage/table
  src/storage/index
  src/concurrency
  scripts/linux
  docs/整合
)

die() { echo "FATAL: $*" >&2; exit 1; }
in_snapshot_path() {
  local f=$1 d
  for d in "${DIRS[@]}"; do case "$f" in "$d"/*) return 0 ;; esac; done
  return 1
}

[ -f "$ROOT/CMakeLists.txt" ] && [ -d "$ROOT/src/include/replication" ] || die "must run from repo root (cwd=$ROOT)"
if [ -e "$BASE" ] && [ -n "$(ls -A "$BASE" 2>/dev/null)" ]; then die "$BASE already exists and is non-empty"; fi

mkdir -p "$BASE/files" "$META" || die "mkdir failed"
date '+%Y-%m-%d %H:%M:%S %z' > "$META/start_ts.txt"
echo "START $(cat "$META/start_ts.txt")"
echo "ROOT=$ROOT"

for d in "${DIRS[@]}"; do [ -d "$ROOT/$d" ] || die "missing source dir: $d"; done

# ---------- guard hashes (before): CMakeLists.txt root/each subdir not inside the snapshot ----------
mapfile -t CMAKE_ALL < <(find . -name CMakeLists.txt -not -path './build/*' -not -path './build_support/*' -not -path './third_party/*' -not -path './artifacts/*' -print | LC_ALL=C sort)
: > "$META/guard_before.tsv"
printf 'relpath\tbytes\tsha256\n' >> "$META/guard_before.tsv"
n_guard=0
for f in "${CMAKE_ALL[@]}"; do
  f="${f#./}"
  in_snapshot_path "$f" && continue
  [ -f "$ROOT/$f" ] || die "guard not a file: $f"
  bytes=$(stat -c %s "$ROOT/$f") || die "stat $f"
  sha=$(sha256sum "$ROOT/$f" </dev/null | cut -d' ' -f1) || die "sha $f"
  printf '%s\t%s\t%s\n' "$f" "$bytes" "$sha" >> "$META/guard_before.tsv"
  n_guard=$((n_guard + 1))
done
echo "GUARD_CMAKE=$n_guard"
[ "$n_guard" -ge 15 ] || die "too few guard CMakeLists: $n_guard"

# third_party tree digest (content + relative names), must not change
tp_files=$(find third_party -type f | wc -l | tr -d ' ')
tp_digest=$(find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1)
tp_digest2=$(find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1)
printf 'files=%s\ndigest=%s\n' "$tp_files" "$tp_digest" > "$META/third_party_before.txt"
echo "THIRD_PARTY files=$tp_files digest=$tp_digest stable=$([ "$tp_digest" = "$tp_digest2" ] && echo yes || echo no)"

# ---------- copy ----------
copy_start=$(date '+%Y-%m-%d %H:%M:%S %z')
for d in "${DIRS[@]}"; do
  parent=$(dirname "$d")
  mkdir -p "$BASE/files/$parent" || die "mkdir $parent"
  cp -a "$ROOT/$d" "$BASE/files/$parent/" || die "cp failed: $d"
done
copy_end=$(date '+%Y-%m-%d %H:%M:%S %z')
echo "COPY $copy_start -> $copy_end"

n_files=$(find "$BASE/files" -type f | wc -l | tr -d ' ')
echo "COPIED_FILES=$n_files"
[ "$n_files" -ge 100 ] || die "copied files $n_files < 100"

# ---------- per-file SHA256 + bytes + mtime (paths relative to files/) ----------
mapfile -d '' -t RELS < <(cd "$BASE/files" && find . -type f -print0 | LC_ALL=C sort -z)
[ "${#RELS[@]}" -eq "$n_files" ] || die "mapfile count ${#RELS[@]} != $n_files"
: > "$BASE/SHA256SUMS"
printf 'relpath\tbytes\tmtime\tsha256\n' > "$BASE/FILELIST.tsv"
n=0
total_bytes=0
for p in "${RELS[@]}"; do
  rel="${p#./}"
  fp="$BASE/files/$rel"
  [ -f "$fp" ] || die "not a regular file: $rel"
  sha=$(sha256sum "$fp" </dev/null | cut -d' ' -f1) || die "sha256 $rel"
  bytes=$(stat -c %s "$fp") || die "stat $rel"
  mt=$(stat -c '%y' "$fp") || die "mtime $rel"
  printf '%s  files/%s\n' "$sha" "$rel" >> "$BASE/SHA256SUMS"
  printf '%s\t%s\t%s\t%s\n' "$rel" "$bytes" "$mt" "$sha" >> "$BASE/FILELIST.tsv"
  n=$((n + 1))
  total_bytes=$((total_bytes + bytes))
done

printf 'files=%s\ntotal_bytes=%s\nguard_cmake=%s\nthird_party_files=%s\nthird_party_digest=%s\n' \
  "$n" "$total_bytes" "$n_guard" "$tp_files" "$tp_digest" > "$META/counts.env"
date '+%Y-%m-%d %H:%M:%S %z' > "$META/hash_done_ts.txt"

echo "HASHED files=$n total_bytes=$total_bytes sums_lines=$(wc -l < "$BASE/SHA256SUMS")"
echo "DONE_A"
