#!/usr/bin/env bash
#
# Minimal B+ tree verification runner (WSL/Linux).
#
# Runs the five legacy B+ tree tests, the six W3 concurrent/soak tests, and the
# opt-in OLC point-read prototype tests for each seed.  It does not modify
# ci.sh or its existing replication TARGETS.
#
# Exit codes:
#   0 = all runs passed
#   1 = configure/build failed, or at least one target/seed failed/timed out
#   2 = usage/configuration error (unsupported sanitizer, missing binary, ...)
#
# Sanitizer notes:
#   * tsan: runs data-race detection with lock-order detection disabled
#     (halt_on_error=0:detect_deadlocks=0).  Frame reuse makes TSan's
#     lock-order graph noisy; watchdog and static lock-order reasoning cover
#     deadlock checks.  Override TSAN_OPTIONS to inspect lock-order reports.
#   * ubsan: the B+ harness currently trips the pre-existing misaligned load at
#     src/type/bigint_type.cpp:275 (BigintType::DeserializeFrom, GenericKey<8>
#     comparison path).  Full UBSan passing requires fixing/filtering that
#     unrelated issue first; do not treat UBSan as currently passing.
#
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)" || exit 1
cd "$ROOT" || exit 1

TARGETS=(
  b_plus_tree_insert_test
  b_plus_tree_delete_test
  b_plus_tree_tombstone_test
  b_plus_tree_sequential_scale_test
  b_plus_tree_concurrent_test
  b_plus_tree_concurrency_model_test
  b_plus_tree_structural_conflict_test
  b_plus_tree_tombstone_concurrent_test
  b_plus_tree_iterator_concurrent_test
  b_plus_tree_soak_test
  txn_index_crabbing_test
  b_plus_tree_olc_test
)

usage() {
  cat <<'EOF'
Usage: scripts/linux/run_btree_nightly.sh [options]

Runs the 12 B+ tree tests (5 legacy + 6 concurrent/soak + 1 OLC prototype) once per seed with a
per-target timeout and isolated per-run logs.  No automatic retries are done.

Options:
  --build-dir DIR       Build directory (default: build-btree-nightly; relative
                        paths resolve from the repository root).
  --no-build            Do not configure/build; run existing binaries in
                        BUILD_DIR/test.  The directory must already contain all
                        12 targets (and be built for the selected sanitizer).
  --seeds "1 2 3"       Seeds to run (space or comma separated; default: "1 2 3").
  --profile ci|nightly  Passed as BTREE_TEST_PROFILE (default: nightly).
  --soak-ms MS          Passed as BTREE_SOAK_MS (default: 60000).
  --timeout SEC         Per target/seed timeout in seconds (default: 600).
                        Uses: timeout --signal=TERM --kill-after=10s SECs ...
  --out DIR             Output directory for summary/logs.  Relative paths
                        resolve from the repository root.  Default:
                        mktemp -d /var/tmp/btree-nightly.XXXXXX.
  --sanitizer MODE      none | asan | tsan | ubsan (default: none).
                        Uses the same RelWithDebInfo CMake flags as ci.sh.
                        Do not share one build dir across sanitizer modes.
  -h, --help            Show this help and exit.

Environment:
  BTREE_TEST_SEED, BTREE_TEST_PROFILE and BTREE_SOAK_MS are set per run.
  ASAN_OPTIONS (asan) and TSAN_OPTIONS (tsan) are appended to preserve existing
  user options.  The generated logs record the effective seed/options and an
  approximate reproduction command.

Sanitizer notes:
  tsan   TSan mode checks data races only.  It defaults to
         TSAN_OPTIONS=halt_on_error=0:detect_deadlocks=0: TSan's lock-order
         graph reports frame-reuse false positives here, and deadlock coverage
         comes from the in-test watchdog plus static lock-order validation.
         The broad "WARNING: ThreadSanitizer" log grep still fails on real
         data-race warnings.  To inspect lock-order noise explicitly, override
         TSAN_OPTIONS (e.g. TSAN_OPTIONS=detect_deadlocks=1 ...).
  ubsan  In the B+ harness, UBSan currently hits the pre-existing misaligned
         load in src/type/bigint_type.cpp:275 (BigintType::DeserializeFrom,
         reached through GenericKey<8> comparisons).  A clean full UBSan pass
         requires fixing or filtering that unrelated issue first.  Do not
         treat --sanitizer ubsan as currently passing.

Output:
  <out>/summary.txt
  <out>/logs/seed-<seed>/<target>.log
  <out>/configure.log and <out>/build.log when building.
  On failure the seed, target, exit code, timeout/sanitizer markers and log path
  are printed; the log, seed and reproduction header are retained.  No retry is
  attempted and the process exits non-zero.
EOF
}

usage_error() {
  printf 'error: %s\n' "$*" >&2
  printf 'Use --help for usage.\n' >&2
  exit 2
}

require_value() {
  if [ "$2" -lt 2 ]; then
    usage_error "option $1 requires a value"
  fi
}

BUILD_DIR="build-btree-nightly"
NO_BUILD=0
SEEDS="1 2 3"
PROFILE="nightly"
SOAK_MS=60000
TIMEOUT_S=600
OUT_DIR=""
SANITIZER="none"

while [ $# -gt 0 ]; do
  case "$1" in
    --build-dir)
      require_value "$1" "$#"
      BUILD_DIR="$2"
      shift 2
      ;;
    --build-dir=*)
      BUILD_DIR="${1#*=}"
      shift
      ;;
    --no-build)
      NO_BUILD=1
      shift
      ;;
    --seeds)
      require_value "$1" "$#"
      SEEDS="$2"
      shift 2
      ;;
    --seeds=*)
      SEEDS="${1#*=}"
      shift
      ;;
    --profile)
      require_value "$1" "$#"
      PROFILE="$2"
      shift 2
      ;;
    --profile=*)
      PROFILE="${1#*=}"
      shift
      ;;
    --soak-ms)
      require_value "$1" "$#"
      SOAK_MS="$2"
      shift 2
      ;;
    --soak-ms=*)
      SOAK_MS="${1#*=}"
      shift
      ;;
    --timeout)
      require_value "$1" "$#"
      TIMEOUT_S="$2"
      shift 2
      ;;
    --timeout=*)
      TIMEOUT_S="${1#*=}"
      shift
      ;;
    --out)
      require_value "$1" "$#"
      OUT_DIR="$2"
      shift 2
      ;;
    --out=*)
      OUT_DIR="${1#*=}"
      shift
      ;;
    --sanitizer)
      require_value "$1" "$#"
      SANITIZER="$2"
      shift 2
      ;;
    --sanitizer=*)
      SANITIZER="${1#*=}"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      usage_error "unknown option: $1"
      ;;
  esac
done

[ -n "$BUILD_DIR" ] || usage_error "--build-dir must not be empty"
[ -n "$SEEDS" ] || usage_error "--seeds must not be empty"
case "$PROFILE" in
  ci|nightly) ;;
  *) usage_error "unsupported --profile '$PROFILE' (expected ci or nightly)" ;;
esac
case "$SANITIZER" in
  none|asan|tsan|ubsan) ;;
  *) usage_error "unsupported --sanitizer '$SANITIZER' (expected none, asan, tsan or ubsan)" ;;
esac
if ! [[ "$SOAK_MS" =~ ^[1-9][0-9]*$ ]]; then
  usage_error "--soak-ms must be a positive integer (milliseconds)"
fi
if ! [[ "$TIMEOUT_S" =~ ^[1-9][0-9]*$ ]]; then
  usage_error "--timeout must be a positive integer (seconds)"
fi

SEEDS="${SEEDS//,/ }"
read -r -a RAW_SEEDS <<< "$SEEDS"
SEED_LIST=()
for seed in "${RAW_SEEDS[@]}"; do
  [ -n "$seed" ] || continue
  if ! [[ "$seed" =~ ^[A-Za-z0-9_.-]+$ ]]; then
    usage_error "invalid seed '$seed' (allowed: letters, digits, '_', '.', '-')"
  fi
  SEED_LIST+=("$seed")
done
if [ "${#SEED_LIST[@]}" -eq 0 ]; then
  usage_error "--seeds must contain at least one seed"
fi

command -v timeout >/dev/null 2>&1 || usage_error "timeout (coreutils) was not found in PATH"

case "$BUILD_DIR" in
  /*) ;;
  *) BUILD_DIR="$ROOT/$BUILD_DIR" ;;
esac

AUTO_OUT=0
if [ -z "$OUT_DIR" ]; then
  OUT_DIR="$(mktemp -d /var/tmp/btree-nightly.XXXXXX)" || {
    echo "error: failed to create a temporary output directory" >&2
    exit 1
  }
  AUTO_OUT=1
else
  case "$OUT_DIR" in
    /*) ;;
    *) OUT_DIR="$ROOT/$OUT_DIR" ;;
  esac
  mkdir -p "$OUT_DIR" || {
    echo "error: failed to create output directory: $OUT_DIR" >&2
    exit 2
  }
  OUT_DIR="$(cd "$OUT_DIR" && pwd)" || exit 2
fi

mkdir -p "$OUT_DIR/logs" || {
  echo "error: failed to create log directory under $OUT_DIR" >&2
  exit 1
}
SUMMARY="$OUT_DIR/summary.txt"
: > "$SUMMARY" || {
  echo "error: failed to create summary file: $SUMMARY" >&2
  exit 1
}

printf '== B+ tree nightly verification ==\n'
printf 'root:      %s\n' "$ROOT"
printf 'build_dir: %s\n' "$BUILD_DIR"
printf 'out_dir:   %s (%s)\n' "$OUT_DIR" "$([ "$AUTO_OUT" -eq 1 ] && echo "auto mktemp" || echo "user supplied")"
printf 'targets:   %s\n' "${#TARGETS[@]}"
printf 'seeds:     %s\n' "${SEED_LIST[*]}"
printf 'profile:   %s\n' "$PROFILE"
printf 'soak_ms:   %s\n' "$SOAK_MS"
printf 'timeout_s: %s\n' "$TIMEOUT_S"
printf 'sanitizer: %s\n' "$SANITIZER"

CXX_FLAGS=""
LINK_FLAGS=""
case "$SANITIZER" in
  none)
    ;;
  asan)
    # Same RelWithDebInfo sanitizer convention as scripts/linux/ci.sh.
    CXX_FLAGS="-fsanitize=address -fno-omit-frame-pointer -g -O1"
    LINK_FLAGS="-fsanitize=address"
    ;;
  tsan)
    CXX_FLAGS="-fsanitize=thread -g -O1"
    LINK_FLAGS="-fsanitize=thread"
    ;;
  ubsan)
    CXX_FLAGS="-fsanitize=undefined -fno-sanitize-recover=all -g -O1"
    LINK_FLAGS="-fsanitize=undefined"
    ;;
esac

if [ "$NO_BUILD" -eq 0 ]; then
  command -v cmake >/dev/null 2>&1 || usage_error "cmake was not found in PATH"
  command -v ninja >/dev/null 2>&1 || usage_error "ninja was not found in PATH"

  printf '\n-- configure/build --\n'
  if ! cmake -S "$ROOT" -B "$BUILD_DIR" -G Ninja \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo \
      -DBUSTUB_SANITIZER= \
      -DCMAKE_CXX_FLAGS="$CXX_FLAGS" \
      -DCMAKE_EXE_LINKER_FLAGS="$LINK_FLAGS" \
      >"$OUT_DIR/configure.log" 2>&1; then
    echo "error: cmake configure failed; see $OUT_DIR/configure.log" >&2
    tail -n 60 "$OUT_DIR/configure.log" >&2
    exit 1
  fi

  JOBS="$(nproc 2>/dev/null || echo 4)"
  if ! cmake --build "$BUILD_DIR" -j"$JOBS" --target "${TARGETS[@]}" \
      >"$OUT_DIR/build.log" 2>&1; then
    echo "error: build failed; see $OUT_DIR/build.log" >&2
    tail -n 80 "$OUT_DIR/build.log" >&2
    exit 1
  fi
  printf 'build: ok (configure.log=%s build.log=%s)\n' "$OUT_DIR/configure.log" "$OUT_DIR/build.log"
else
  printf '\n-- build skipped (--no-build) --\n'
  if [ "$SANITIZER" != "none" ]; then
    printf 'warning: --no-build with --sanitizer %s requires an already-matching build dir\n' \
      "$SANITIZER" >&2
  fi
fi

MISSING=0
for target in "${TARGETS[@]}"; do
  if [ ! -x "$BUILD_DIR/test/$target" ]; then
    printf 'missing test binary: %s/test/%s\n' "$BUILD_DIR" "$target" >&2
    MISSING=1
  fi
done
if [ "$MISSING" -ne 0 ]; then
  printf 'error: %s does not contain all 12 required test targets; run without --no-build or build them first\n' \
    "$BUILD_DIR" >&2
  printf 'diagnostics and partial logs: %s\n' "$OUT_DIR" >&2
  exit 2
fi

PASSED=0
FAILED=0
TOTAL_RUNS=$(( ${#SEED_LIST[@]} * ${#TARGETS[@]} ))
FAILED_RUNS=()
SCRIPT_START=$SECONDS

printf '\n-- run (%s target(s) x %s seed(s) = %s run(s)) --\n' \
  "${#TARGETS[@]}" "${#SEED_LIST[@]}" "$TOTAL_RUNS"

for seed in "${SEED_LIST[@]}"; do
  SEED_LOG_DIR="$OUT_DIR/logs/seed-$seed"
  mkdir -p "$SEED_LOG_DIR" || {
    echo "error: failed to create seed log directory: $SEED_LOG_DIR" >&2
    exit 1
  }

  for target in "${TARGETS[@]}"; do
    bin="$BUILD_DIR/test/$target"
    log="$SEED_LOG_DIR/$target.log"
    run_env=(BTREE_TEST_SEED="$seed" BTREE_TEST_PROFILE="$PROFILE" BTREE_SOAK_MS="$SOAK_MS")
    extra_desc=""
    case "$SANITIZER" in
      asan)
        asan_opts="detect_leaks=1${ASAN_OPTIONS:+:$ASAN_OPTIONS}"
        run_env+=("ASAN_OPTIONS=$asan_opts")
        extra_desc=" ASAN_OPTIONS=$asan_opts"
        ;;
      tsan)
        # Data-race-only mode: FrameHeader::rwlatch_ is keyed by frame address;
        # small-pool frame reuse and cross-time parent/child lock orders make
        # TSan's lock-order graph noisy without a real cross-thread ABBA.
        # Deadlocks are covered by watchdog/static lock-order reasoning.
        # Existing user TSAN_OPTIONS are appended after our defaults.
        tsan_opts="halt_on_error=0:detect_deadlocks=0${TSAN_OPTIONS:+:$TSAN_OPTIONS}"
        run_env+=("TSAN_OPTIONS=$tsan_opts")
        extra_desc=" TSAN_OPTIONS=$tsan_opts"
        ;;
    esac

    {
      printf '# target: %s\n' "$target"
      printf '# seed: %s\n' "$seed"
      printf '# profile: %s\n' "$PROFILE"
      printf '# soak_ms: %s\n' "$SOAK_MS"
      printf '# sanitizer: %s\n' "$SANITIZER"
      printf '# timeout_s: %s\n' "$TIMEOUT_S"
      if [ "$SANITIZER" = "tsan" ]; then
        printf '# note: TSan mode checks data races only; lock-order-inversion diagnostics are suppressed by default (deterministic watchdog + static lock-order validation cover deadlock). Set TSAN_OPTIONS to inspect lock-order noise; "WARNING: ThreadSanitizer" grep still catches real data races.\n'
      elif [ "$SANITIZER" = "ubsan" ]; then
        printf '# note: UBSan B+ harness currently hits pre-existing src/type/bigint_type.cpp:275 BigintType::DeserializeFrom misaligned load (GenericKey<8> compare path); full UBSan pass requires separately fixing/filtering that issue first.\n'
      fi
      printf '# command: env BTREE_TEST_SEED=%q BTREE_TEST_PROFILE=%q BTREE_SOAK_MS=%q%s timeout --signal=TERM --kill-after=10s %ss %q --gtest_brief=1\n' \
        "$seed" "$PROFILE" "$SOAK_MS" "$extra_desc" "$TIMEOUT_S" "$bin"
    } >"$log"

    RUN_START=$SECONDS
    env "${run_env[@]}" timeout --signal=TERM --kill-after=10s "${TIMEOUT_S}s" \
      "$bin" --gtest_brief=1 >>"$log" 2>&1
    rc=$?
    elapsed=$((SECONDS - RUN_START))

    marker_hit=0
    case "$SANITIZER" in
      asan)
        if grep -aEq 'ERROR: (AddressSanitizer|LeakSanitizer)' "$log"; then marker_hit=1; fi
        ;;
      tsan)
        # detect_deadlocks=0 removes lock-order-inversion noise; this broad
        # marker still matches every real TSan data-race report.
        if grep -aq 'WARNING: ThreadSanitizer' "$log"; then marker_hit=1; fi
        ;;
      ubsan)
        if grep -aq 'runtime error:' "$log"; then marker_hit=1; fi
        ;;
    esac

    status="PASS"
    note=""
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 137 ]; then
      status="TIMEOUT"
      note="timeout"
    elif [ "$rc" -ne 0 ]; then
      status="FAIL"
      note="rc=$rc"
    fi
    if [ "$marker_hit" -ne 0 ]; then
      if [ "$status" = "PASS" ]; then
        status="FAIL"
      fi
      note="${note:+$note,}sanitizer_marker"
    fi

    if [ "$status" = "PASS" ]; then
      PASSED=$((PASSED + 1))
    else
      FAILED=$((FAILED + 1))
      FAILED_RUNS+=("seed=$seed target=$target status=$status rc=$rc log=$log")
    fi

    line="$(printf '%-7s seed=%-14s target=%-40s rc=%-3s elapsed=%ss log=%s%s' \
      "$status" "$seed" "$target" "$rc" "$elapsed" "$log" "${note:+ note=$note}")"
    printf '%s\n' "$line"
    printf '%s\n' "$line" >>"$SUMMARY"
    if [ "$status" != "PASS" ]; then
      printf '  failed seed=%s target=%s; command/seed are recorded at the top of: %s\n' \
        "$seed" "$target" "$log" >&2
    fi
  done
done

TOTAL_ELAPSED=$((SECONDS - SCRIPT_START))
printf '\n===== B+ tree nightly summary: passed=%s failed=%s total=%s elapsed=%ss =====\n' \
  "$PASSED" "$FAILED" "$TOTAL_RUNS" "$TOTAL_ELAPSED"
cat "$SUMMARY"
printf 'output: %s\n' "$OUT_DIR"

if [ "$FAILED" -ne 0 ]; then
  printf 'RESULT: FAILED (%s/%s failed, no retries performed)\n' "$FAILED" "$TOTAL_RUNS" >&2
  if [ "${#FAILED_RUNS[@]}" -gt 0 ]; then
    printf 'Failed runs:\n' >&2
    for entry in "${FAILED_RUNS[@]}"; do
      printf '  %s\n' "$entry" >&2
    done
  fi
  exit 1
fi

printf 'RESULT: PASS (%s/%s, elapsed=%ss)\n' "$PASSED" "$TOTAL_RUNS" "$TOTAL_ELAPSED"
exit 0
