#!/usr/bin/env bash
# R0b_20261127 step B: verification, restore dry-run, cross-checks (R0/doc16), guard-after, drift
# Writes ONLY under artifacts/rollback/R0b_20261127/. Run from repo root.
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
ts() { date '+%Y-%m-%d %H:%M:%S %z'; }

[ -f "$BASE/SHA256SUMS" ] && [ -f "$BASE/FILELIST.tsv" ] || die "step A artifacts missing"

# ---------- load captured inventory ----------
declare -A SHA_OF BYTES_OF MT_OF
mapfile -t RELS < <(tail -n +2 "$BASE/FILELIST.tsv" | cut -f1)
for rel in "${RELS[@]}"; do :; done
while IFS=$'\t' read -r rel bytes mt sha; do
  [ "$rel" = "relpath" ] && continue
  SHA_OF["$rel"]="$sha"; BYTES_OF["$rel"]="$bytes"; MT_OF["$rel"]="$mt"
done < "$BASE/FILELIST.tsv"
n_files=${#RELS[@]}
[ "$n_files" -ge 100 ] || die "inventory too small: $n_files"

# ---------- 1) baseline self verification: sha256sum -c ----------
( cd "$BASE" && sha256sum -c SHA256SUMS ) > "$META/verify_self.log" 2>&1
self_rc=$?
self_ok=$(grep -c ': OK$' "$META/verify_self.log" || true)
self_failed=$(grep -c ': FAILED$' "$META/verify_self.log" || true)
self_failed=${self_failed:-0}
echo "SELF verify OK=$self_ok FAILED=$self_failed rc=$self_rc"
[ "$self_ok" -eq "$n_files" ] && [ "$self_failed" -eq 0 ] || die "baseline self verification failed"

# ---------- 2) restore dry-run: copy to temp dir, verify, diff vs workspace ----------
DR="$BASE/.dryrun_restore"
rm -rf "$DR"; mkdir -p "$DR" || die "mkdir dryrun"
cp -a "$BASE/files/." "$DR/" || die "dryrun copy failed"
( cd "$DR" && sed 's#  files/#  #' "$BASE/SHA256SUMS" | sha256sum -c ) > "$META/dryrun_restored.log" 2>&1
restored_rc=$?
restored_ok=$(grep -c ': OK$' "$META/dryrun_restored.log" || true)
restored_failed=$(grep -c ': FAILED$' "$META/dryrun_restored.log" || true)
restored_failed=${restored_failed:-0}
echo "RESTORED verify OK=$restored_ok FAILED=$restored_failed rc=$restored_rc"

: > "$META/dryrun_diff.log"
ndiff=0
drift_dirs=""
for d in "${DIRS[@]}"; do
  if diff -r "$DR/$d" "$ROOT/$d" >> "$META/dryrun_diff.log" 2>&1; then :; else ndiff=$((ndiff + 1)); drift_dirs="$drift_dirs $d"; fi
done
echo "DRYRUN diff_r_dirs=${#DIRS[@]} dirs_with_diff=$ndiff${drift_dirs:+ ->$drift_dirs}"

{
  echo "R0b_20261127 恢复 dry-run 记录"
  echo "执行时间: $(ts)"
  echo "临时恢复目录: ${DR#"$ROOT/"} (复制自 files/)"
  echo
  echo "[1] 基线自校验: cd artifacts/rollback/R0b_20261127 && sha256sum -c SHA256SUMS"
  echo "    结果: OK=${self_ok} FAILED=${self_failed} rc=${self_rc}  (raw: _meta/verify_self.log)"
  echo
  echo "[2] 恢复树校验: cd <临时目录> && sed 's#  files/#  #' SHA256SUMS | sha256sum -c"
  echo "    结果: OK=${restored_ok} FAILED=${restored_failed} rc=${restored_rc}  (raw: _meta/dryrun_restored.log)"
  echo
  echo "[3] diff -r <临时目录>/<dir> <工作区>/<dir> （13 个目录）"
  echo "    结果: 有差异目录数=${ndiff} / 13${drift_dirs:+ (${drift_dirs# })}  (raw: _meta/dryrun_diff.log)"
  echo
  echo "结论: $([ "$ndiff" -eq 0 ] && echo '恢复 dry-run 通过：复制恢复后逐文件 SHA256 全 OK 且与工作区无差异' || echo '恢复 dry-run 发现工作区漂移，详见 _meta/dryrun_diff.log 与 §9')"
} > "$BASE/DRYRUN.log"
rm -rf "$DR"

# ---------- 3) cross-check with R0 MANIFEST and doc16 §1.3 ----------
R0_UNCHANGED=(
  src/include/replication/raft_node.h
  src/include/replication/raft_state.h
  src/include/replication/state_machine_host.h
  src/replication/raft_node.cpp
  src/replication/state_machine_host.cpp
  src/replication/CMakeLists.txt
  scripts/linux/ci.sh
)
R0_CHANGED=(
  src/include/replication/tcp_transport.h
  src/replication/tcp_transport.cpp
  src/include/replication/snapshot_service.h
  src/replication/snapshot_service.cpp
)
declare -A R0_SHA=(
  [src/include/replication/tcp_transport.h]=a9f5256a84206f70c3cf317820aa85a217a3164c73e0bac75742afedddeae15c
  [src/include/replication/raft_node.h]=fa87a9a24487e837eecf28c973ad50f3505821daabb6183976a6cba0e80a90ac
  [src/include/replication/raft_state.h]=54f61c16afc447e34ec0c3d89e1e69e94d4212a52e6454d4e0a33ca0048e68f0
  [src/include/replication/snapshot_service.h]=ae132f3edb8478245377c0473012a1f6f51e180ebf8a53d87885905362a6b98b
  [src/include/replication/state_machine_host.h]=33c0b463ed4af7a6ee6a33e511d442f5a0c27f68b9a42cb47866dca39fa9b8b1
  [src/replication/tcp_transport.cpp]=3b89d2597e7e2f8839a46bd107099aaa3a9ac2810ab491a73ccdcaac40bd1c53
  [src/replication/raft_node.cpp]=7945c25447001c0bfed01941e0c6c4910243f73078835ddaec485f7e019f44d6
  [src/replication/snapshot_service.cpp]=20bb925e626e28794e7e4da17070b58937cfe1b0516639705f3c4155730e2572
  [src/replication/state_machine_host.cpp]=22eae658f0891f68d7049dcc019d5240fea06f4c46d6332e723b456a7651c818
  [src/replication/CMakeLists.txt]=61d73da7c7cb4e46ac10404d4b0371a0be6a39ae85c910c6917b52d54e03a79d
  [scripts/linux/ci.sh]=0c45d61c04cdddae2ccd67fad61c0bbf06ef43a980a1ce7d372880833f8d5051
)
declare -A DOC16_SHA=(
  [src/include/replication/tcp_transport.h]=3c7922105b7e74ba6569090e1b8027423d9e4b31e9e0c27a8a6e35ae7eaf40c4
  [src/replication/tcp_transport.cpp]=9f664909bf18412d027642cf35c41ae4cc5e0fad6deb693e40adf9c0d5bdb6bb
  [src/include/replication/snapshot_service.h]=69b7ddc09cc72e401bfa4910681a006648a869c6bb93ae7f89c11d4933098517
  [src/replication/snapshot_service.cpp]=d87b827ba16f97f696607cfc29f4e5030ec9e05fb7c473c2adf131c1a8cb5791
)

: > "$META/r0_cross.tsv"
printf 'relpath\tcategory\tr0_sha\tr0b_sha\tstatus\tdoc16_sha\tdoc16_match\n' >> "$META/r0_cross.tsv"
r0_unchanged_ok=0
for rel in "${R0_UNCHANGED[@]}"; do
  now=${SHA_OF[$rel]:-MISSING}
  [ "$now" = "${R0_SHA[$rel]}" ] && { st="SAME"; r0_unchanged_ok=$((r0_unchanged_ok + 1)); } || st="DRIFT"
  printf '%s\tr0_unchanged\t%s\t%s\t%s\t-\t-\n' "$rel" "${R0_SHA[$rel]}" "$now" "$st" >> "$META/r0_cross.tsv"
done
r0_changed_ok=0
doc16_ok=0
for rel in "${R0_CHANGED[@]}"; do
  now=${SHA_OF[$rel]:-MISSING}
  if [ "$now" != "${R0_SHA[$rel]}" ] && [ "$now" = "${DOC16_SHA[$rel]}" ]; then
    st="CHANGED_AS_DOC16"; r0_changed_ok=$((r0_changed_ok + 1)); doc16_ok=$((doc16_ok + 1)); dm="YES"
  else
    st="MISMATCH"; dm="NO"
  fi
  printf '%s\tr0_changed\t%s\t%s\t%s\t%s\t%s\n' "$rel" "${R0_SHA[$rel]}" "$now" "$st" "${DOC16_SHA[$rel]}" "$dm" >> "$META/r0_cross.tsv"
done
echo "CROSS_R0 unchanged_ok=$r0_unchanged_ok/7 changed_ok=$r0_changed_ok/4 doc16_sha_match=$doc16_ok/4"
[ "$r0_unchanged_ok" -eq 7 ] && [ "$r0_changed_ok" -eq 4 ] || die "R0/doc16 cross-check failed"

# ---------- 4) coverage of doc16 §9.2/§9.3/§9.4 gaps ----------
GAP_92=(
  src/include/bustub_replica/sql_replica_service.h
  src/bustub_replica/sql_replica_service.cpp
  src/include/bustub_replica/sql_state_machine_port.h
  test/replica/sql_replica_service_test.cpp
  src/include/bustub_replica/storage_engine.h
  src/include/bustub_replica/bus_tub_storage_engine.h
  src/bustub_replica/bus_tub_storage_engine.cpp
  src/include/replication/raft_transport.h
  src/include/replication/client_transport.h
  src/include/replication/tcp_client_transport.h
  src/include/replication/rpc_metrics.h
  src/include/replication/faulty_raft_transport.h
  src/include/replication/in_memory_raft_transport.h
  test/replica/transport_port_test.cpp
  src/include/replication/raft_messages.h
  test/replica/raft_node_test.cpp
  test/replica/raft_p0_regression_test.cpp
)
GAP_93=(
  docs/整合/12_RaftNode拆分方案.md
  docs/整合/13_RaftNode风险审查.md
  docs/整合/14_Phase4已完模块审核.md
  docs/整合/15_Raft锁序与线程契约.md
)
GAP_94=(
  src/bustub_replica/CMakeLists.txt
  tools/bustub-replica/main.cpp
  tools/bustub-sql-client/main.cpp
  tools/raftctl/raftctl.cpp
  src/include/bustub_replica/sql_state_machine.h
  src/bustub_replica/sql_state_machine.cpp
  src/include/replication/replicated_wal.h
  src/replication/replicated_wal.cpp
)
: > "$META/coverage.tsv"
printf 'section\trelpath\tpresent\tbytes\tsha256\n' >> "$META/coverage.tsv"
cov92=0; cov93=0; cov94=0
check_cov() {
  local section=$1 rel=$2 present=NO b=- s=-
  if [ -n "${SHA_OF[$rel]:-}" ] && [ -f "$BASE/files/$rel" ]; then
    present=YES; b=${BYTES_OF[$rel]}; s=${SHA_OF[$rel]}
  fi
  printf '%s\t%s\t%s\t%s\t%s\n' "$section" "$rel" "$present" "$b" "$s" >> "$META/coverage.tsv"
  [ "$present" = YES ] && echo 1 || echo 0
}
# NOTE: MSYS bash 5.3.20 mis-parses `$(( x + $(cmd "quoted") ))`; assign cmdsub first.
for rel in "${GAP_92[@]}"; do _r=$(check_cov 'doc16-9.2-P1~P4新增' "$rel"); cov92=$((cov92 + _r)); done
for rel in "${GAP_93[@]}"; do _r=$(check_cov 'doc16-9.3-文档' "$rel"); cov93=$((cov93 + _r)); done
for rel in "${GAP_94[@]}"; do _r=$(check_cov 'doc16-9.4-被修改' "$rel"); cov94=$((cov94 + _r)); done
cov_total=$((cov92 + cov93 + cov94))
echo "COVERAGE 9.2=$cov92/17 9.3=$cov93/4 9.4=$cov94/8 total=$cov_total/29"
[ "$cov_total" -eq 29 ] || die "coverage gap: $cov_total/29"

# ---------- 5) key facts (line counts / bytes / mtime) ----------
KEY_FILES=(
  src/include/replication/tcp_transport.h
  src/replication/tcp_transport.cpp
  src/include/replication/snapshot_service.h
  src/replication/snapshot_service.cpp
  src/include/replication/raft_node.h
  src/replication/raft_node.cpp
  src/include/replication/raft_state.h
  src/include/replication/raft_messages.h
  src/include/replication/state_machine_host.h
  src/replication/state_machine_host.cpp
  test/replica/raft_p0_regression_test.cpp
  scripts/linux/ci.sh
  docs/整合/16_Phase1-4修改文件清单.md
  docs/整合/17_Phase4后续执行计划.md
)
: > "$META/keyfacts.tsv"
printf 'relpath\tlines\tbytes\tsha256\tmtime\n' >> "$META/keyfacts.tsv"
for rel in "${KEY_FILES[@]}"; do
  fp="$BASE/files/$rel"
  [ -f "$fp" ] || die "key file missing: $rel"
  lines=$(wc -l < "$fp" | tr -d ' ')
  bytes=$(stat -c %s "$fp")
  sha=$(sha256sum "$fp" </dev/null | cut -d' ' -f1)
  mt=$(stat -c '%y' "$fp")
  printf '%s\t%s\t%s\t%s\t%s\n' "$rel" "$lines" "$bytes" "$sha" "$mt" >> "$META/keyfacts.tsv"
done

# ci.sh target count + test file counts
ci_targets=$(awk '/^TARGETS=\(/{f=1} f{print} f&&/\)/{exit}' "$BASE/files/scripts/linux/ci.sh" | tr -d '()' | tr ' ' '\n' | grep -E '_test$' | wc -l | tr -d ' ')
test_replica_cpp=$(find "$BASE/files/test/replica" -name '*.cpp' | wc -l | tr -d ' ')
test_recovery_files=$(find "$BASE/files/test/recovery" -type f | wc -l | tr -d ' ')
echo "KEY ci_targets=$ci_targets test/replica_cpp=$test_replica_cpp test/recovery_files=$test_recovery_files"

# ---------- 6) guard hashes (after) + third_party digest (after) ----------
mapfile -t CMAKE_ALL < <(find . -name CMakeLists.txt -not -path './build/*' -not -path './build_support/*' -not -path './third_party/*' -not -path './artifacts/*' -print | LC_ALL=C sort)
in_snapshot_path() {
  local f=$1 d
  for d in "${DIRS[@]}"; do case "$f" in "$d"/*) return 0 ;; esac; done
  return 1
}
: > "$META/guard_after.tsv"
printf 'relpath\tbytes\tsha256\n' >> "$META/guard_after.tsv"
for f in "${CMAKE_ALL[@]}"; do
  f="${f#./}"
  in_snapshot_path "$f" && continue
  bytes=$(stat -c %s "$ROOT/$f")
  sha=$(sha256sum "$ROOT/$f" </dev/null | cut -d' ' -f1)
  printf '%s\t%s\t%s\n' "$f" "$bytes" "$sha" >> "$META/guard_after.tsv"
done
if diff -q "$META/guard_before.tsv" "$META/guard_after.tsv" > /dev/null 2>&1; then guard_changed=0; else guard_changed=1; fi
tp_digest_before=$(grep '^digest=' "$META/third_party_before.txt" | cut -d= -f2)
tp_digest_after=$(find third_party -type f -print0 | LC_ALL=C sort -z | xargs -0 sha256sum | sha256sum | cut -d' ' -f1)
if [ "$tp_digest_before" = "$tp_digest_after" ]; then tp_stable=yes; else tp_stable=no; fi
echo "GUARD_AFTER rows=$(($(wc -l < "$META/guard_after.tsv") - 1)) changed=$guard_changed third_party_stable=$tp_stable"

# ---------- 7) workspace drift check at end of capture ----------
: > "$META/drift.tsv"
printf 'relpath\tcaptured_sha\tcurrent_sha\tstatus\tcurrent_mtime\n' >> "$META/drift.tsv"
ws_same=0
ws_drift=0
for rel in "${RELS[@]}"; do
  cur_fp="$ROOT/$rel"
  if [ ! -f "$cur_fp" ]; then
    printf '%s\t%s\t-\tMISSING_IN_WORKSPACE\t-\n' "$rel" "${SHA_OF[$rel]}" >> "$META/drift.tsv"
    ws_drift=$((ws_drift + 1)); continue
  fi
  cur=$(sha256sum "$cur_fp" </dev/null | cut -d' ' -f1)
  if [ "$cur" = "${SHA_OF[$rel]}" ]; then
    ws_same=$((ws_same + 1))
  else
    curmt=$(stat -c '%y' "$cur_fp")
    printf '%s\t%s\t%s\tDRIFT\t%s\n' "$rel" "${SHA_OF[$rel]}" "$cur" "$curmt" >> "$META/drift.tsv"
    ws_drift=$((ws_drift + 1))
  fi
done
echo "WORKSPACE same=$ws_same drift=$ws_drift"

# ---------- 8) write machine counts for manifest step ----------
{
  echo "files=$n_files"
  echo "total_bytes=$(awk -F'\t' 'NR>1{s+=$2} END{print s}' "$BASE/FILELIST.tsv")"
  echo "self_ok=$self_ok"
  echo "self_failed=$self_failed"
  echo "restored_ok=$restored_ok"
  echo "restored_failed=$restored_failed"
  echo "dryrun_dirs=${#DIRS[@]}"
  echo "dryrun_dirs_with_diff=$ndiff"
  echo "dryrun_drift_dirs=$drift_dirs"
  echo "r0_unchanged_ok=$r0_unchanged_ok"
  echo "r0_changed_ok=$r0_changed_ok"
  echo "doc16_sha_ok=$doc16_ok"
  echo "cov92=$cov92"
  echo "cov93=$cov93"
  echo "cov94=$cov94"
  echo "cov_total=$cov_total"
  echo "guard_cmake=$(( $(wc -l < "$META/guard_after.tsv") - 1 ))"
  echo "guard_changed=$guard_changed"
  echo "tp_digest_before=$tp_digest_before"
  echo "tp_digest_after=$tp_digest_after"
  echo "tp_stable=$tp_stable"
  echo "ws_same=$ws_same"
  echo "ws_drift=$ws_drift"
  echo "ci_targets=$ci_targets"
  echo "test_replica_cpp=$test_replica_cpp"
  echo "test_recovery_files=$test_recovery_files"
  echo "check_ts=$(ts)"
} > "$META/counts2.env"

echo "DONE_B"
