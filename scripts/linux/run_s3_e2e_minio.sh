#!/usr/bin/env bash
# ===----------------------------------------------------------------------===#
#  P3：S3 Adapter 的 MinIO（docker）e2e 一键脚本
#
#  作用：起一个临时 MinIO 容器 → 建 bucket → 以 ON 构建跑
#        `build-linux/test/s3_object_store_e2e_test`（真实 Put/Get/List 分页/文件往返）。
#
#  前置：
#    - 已用 `cmake -S . -B build-linux -DBUSTUB_ENABLE_S3=ON` 配置并编出测试目标
#      （脚本会自己 `cmake --build ... --target s3_object_store_e2e_test`）；
#    - docker 可用（无 docker 时脚本打印 SKIP 并退出 0；`BUSTUB_S3_E2E_STRICT=1` 则退出 2）。
#
#  用法：
#    scripts/linux/run_s3_e2e_minio.sh
#    BUILD_DIR=build-linux PORT=19000 scripts/linux/run_s3_e2e_minio.sh
#
#  复用已有服务（跳过 docker）：
#    BUSTUB_S3_E2E_ENDPOINT=http://127.0.0.1:9000 BUSTUB_S3_E2E_BUCKET=mybucket \
#      AWS_ACCESS_KEY_ID=... AWS_SECRET_ACCESS_KEY=... scripts/linux/run_s3_e2e_minio.sh
#
#  说明：脚本里的 MinIO 凭据是**一次性测试凭据**，只在本机容器内有效，不是真实 secret。
# ===----------------------------------------------------------------------===#
set -u

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${ROOT_DIR}/build-linux}"
PORT="${PORT:-19000}"
BUCKET="${BUCKET:-bustub-s3-e2e}"
MINIO_USER="${MINIO_USER:-bustub-e2e}"
MINIO_PASSWORD="${MINIO_PASSWORD:-bustub-e2e-test-only}"
CONTAINER="bustub-s3-e2e-minio"
NETWORK="bustub-s3-e2e-net"
TEST_BIN="${BUILD_DIR}/test/s3_object_store_e2e_test"

log() { printf '[s3-e2e] %s\n' "$*"; }
skip() {
  log "SKIP: $*"
  if [ "${BUSTUB_S3_E2E_STRICT:-0}" = "1" ]; then
    exit 2
  fi
  exit 0
}

if [ ! -x "${TEST_BIN}" ]; then
  skip "test binary not built: ${TEST_BIN} (configure with -DBUSTUB_ENABLE_S3=ON and build the target)"
fi

# 如果调用方已经准备好了 endpoint + bucket，就直接跑测试（不碰 docker）。
if [ -n "${BUSTUB_S3_E2E_ENDPOINT:-}" ] && [ -n "${BUSTUB_S3_E2E_BUCKET:-}" ]; then
  log "using externally provided endpoint/bucket (docker not needed)"
  "${TEST_BIN}" --gtest_brief=1
  exit $?
fi

if ! command -v docker >/dev/null 2>&1; then
  skip "docker not found; provide BUSTUB_S3_E2E_ENDPOINT/BUSTUB_S3_E2E_BUCKET + credentials to run against an existing S3"
fi
if ! docker info >/dev/null 2>&1; then
  skip "docker daemon is not reachable"
fi

CACHE_FILE="${BUILD_DIR}/CMakeCache.txt"
if [ -f "${CACHE_FILE}" ] && grep -q '^BUSTUB_ENABLE_S3:BOOL=OFF' "${CACHE_FILE}"; then
  skip "${BUILD_DIR} was configured with BUSTUB_ENABLE_S3=OFF; reconfigure with -DBUSTUB_ENABLE_S3=ON"
fi

cleanup() {
  docker rm -f "${CONTAINER}" >/dev/null 2>&1 || true
  docker network rm "${NETWORK}" >/dev/null 2>&1 || true
}
trap cleanup EXIT

log "building test target in ${BUILD_DIR}"
cmake --build "${BUILD_DIR}" -j "$(nproc)" --target s3_object_store_e2e_test >/dev/null || {
  log "FAIL: build target s3_object_store_e2e_test"
  exit 1
}

log "starting MinIO container on 127.0.0.1:${PORT}"
docker network create "${NETWORK}" >/dev/null 2>&1 || true
docker rm -f "${CONTAINER}" >/dev/null 2>&1 || true
docker run -d --name "${CONTAINER}" --network "${NETWORK}" \
  -p "127.0.0.1:${PORT}:9000" \
  -e "MINIO_ROOT_USER=${MINIO_USER}" \
  -e "MINIO_ROOT_PASSWORD=${MINIO_PASSWORD}" \
  minio/minio:latest server /data >/dev/null || {
  log "FAIL: cannot start MinIO container (image pull failed?)"
  exit 1
}

log "waiting for MinIO readiness"
ready=0
for _ in $(seq 1 60); do
  if curl -fsS -m 2 "http://127.0.0.1:${PORT}/minio/health/live" >/dev/null 2>&1; then
    ready=1
    break
  fi
  sleep 1
done
if [ "${ready}" != "1" ]; then
  log "FAIL: MinIO did not become ready in 60s"
  docker logs --tail 40 "${CONTAINER}" 2>&1 || true
  exit 1
fi

log "creating bucket '${BUCKET}'"
docker run --rm --network "${NETWORK}" --entrypoint /bin/sh \
  -e "MC_HOST_e2e=http://${MINIO_USER}:${MINIO_PASSWORD}@${CONTAINER}:9000" \
  minio/mc:latest -c "mc mb --ignore-existing e2e/${BUCKET}" >/dev/null || {
  log "FAIL: cannot create bucket via minio/mc"
  exit 1
}

log "running e2e test"
BUSTUB_S3_E2E_ENDPOINT="http://127.0.0.1:${PORT}" \
BUSTUB_S3_E2E_BUCKET="${BUCKET}" \
BUSTUB_S3_E2E_REGION="${BUSTUB_S3_E2E_REGION:-us-east-1}" \
AWS_ACCESS_KEY_ID="${MINIO_USER}" \
AWS_SECRET_ACCESS_KEY="${MINIO_PASSWORD}" \
"${TEST_BIN}" --gtest_brief=1
status=$?
if [ "${status}" -eq 0 ]; then
  log "PASS: s3_object_store_e2e_test"
else
  log "FAIL: s3_object_store_e2e_test (exit ${status})"
fi
exit "${status}"
