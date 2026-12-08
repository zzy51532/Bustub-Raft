#!/usr/bin/env bash
# P1-S4 重放后最终复验：构建 + 4 个必需测试 + 等价性 + verify_dir1 静态门禁。
set -uo pipefail
REPO="/mnt/c/Users/Administrator/Desktop/bustub-master"
ROLL="$REPO/artifacts/rollback/P1_S4_20261202"
EVID="$ROLL/_meta/evidence"
cd "$REPO" || exit 1

cmake --build build-linux -j16 --target replicationd raftctl bustub-replica \
  recovery_determinism_test crash_points_test install_atomicity_test term_vote_lease_safety_test \
  > "$EVID/build_linux_final.log" 2>&1
echo "FINAL_BUILD_RC=$?"
tail -4 "$EVID/build_linux_final.log"

python3 "$ROLL/_meta/s4_equiv.py" > "$EVID/s4_equiv_final.log" 2>&1
echo "FINAL_EQUIV_RC=$?"
tail -2 "$EVID/s4_equiv_final.log"

for t in recovery_determinism_test crash_points_test install_atomicity_test term_vote_lease_safety_test; do
  "./build-linux/test/$t" --gtest_brief=1 > "$EVID/run_${t}_linux_final.log" 2>&1
  echo "FINAL_TEST $t RC=$?"
done

bash scripts/linux/verify_dir1.sh --static-only > "$EVID/verify_dir1_static_final.log" 2>&1
echo "FINAL_VERIFY_DIR1_RC=$?"
tail -2 "$EVID/verify_dir1_static_final.log"
if cmp -s "$EVID/verify_dir1_static_after.log" "$EVID/verify_dir1_static_final.log"; then
  echo "FINAL_VERIFY_DIR1_IDENTICAL_TO_AFTER=YES"
else
  echo "FINAL_VERIFY_DIR1_IDENTICAL_TO_AFTER=NO"
fi
