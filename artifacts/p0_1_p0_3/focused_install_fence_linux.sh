#!/usr/bin/env bash
set -u
ROOT=/mnt/c/Users/Administrator/Desktop/bustub-master
OUT="$ROOT/artifacts/p0_1_p0_3/focused_install_fence_linux.log"
TD=$(mktemp -d /tmp/p0_1_focused.XXXXXX)
TMPDIR="$TD" "$ROOT/build-linux/test/install_atomicity_test" \
  --gtest_filter='InstallAtomicityTest.InstallBaseFailureFencesNodeUntilRestart' \
  --gtest_repeat=3 > "$OUT" 2>&1
echo "rc=$?"
rm -rf "$TD"
