#!/usr/bin/env bash
# P0-6 证据收集：verify_pitr.sh x2 + check_c4_hst1.sh + verify_dir1.sh 静态门禁
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 1
OUT="$ROOT/artifacts/p0_6/logs"
mkdir -p "$OUT"

for i in 1 2; do
  started=$(date +%s)
  bash scripts/linux/verify_pitr.sh >"$OUT/verify_pitr_$i.log" 2>&1
  rc=$?
  elapsed=$(($(date +%s) - started))
  echo "[collect] verify_pitr run$i rc=$rc elapsed=${elapsed}s"
done

started=$(date +%s)
bash artifacts/p0_6/check_c4_hst1.sh >"$OUT/c4_hst1.log" 2>&1
echo "[collect] check_c4_hst1 rc=$? elapsed=$(($(date +%s) - started))s"

started=$(date +%s)
bash scripts/linux/verify_dir1.sh --static-only >"$OUT/verify_dir1_static.log" 2>&1
echo "[collect] verify_dir1_static rc=$? elapsed=$(($(date +%s) - started))s"
