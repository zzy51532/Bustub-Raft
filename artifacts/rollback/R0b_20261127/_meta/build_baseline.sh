#!/usr/bin/env bash
# R0b_20261127 driver: reproduce the whole baseline under artifacts/ only.
# Usage (from repo root): rm -rf artifacts/rollback/R0b_20261127 && bash artifacts/rollback/R0b_20261127/_meta/build_baseline.sh
# NOTE: run it from this location only after the directory exists (it is shipped inside R0b_20261127/_meta).
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../../.." && pwd)"
cd "$ROOT" || exit 1
echo "ROOT=$ROOT"
bash "$HERE/_r0b_stepA_copy_hash.sh" || exit 1
bash "$HERE/_r0b_stepB_verify.sh" || exit 1
bash "$HERE/_r0b_stepC_manifest.sh" || exit 1
echo "R0b_20261127 baseline rebuilt."
