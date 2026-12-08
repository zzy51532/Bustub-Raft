//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_object_store.cpp
//
// Identification: src/replication/s3_object_store.cpp
//
// Phase 6 S6（OPT）/ P3：可选 S3 ObjectStore Adapter 的编译期开关与工厂。
//
// 默认构建（`BUSTUB_ENABLE_S3=0`）**不引入任何第三方依赖、不联网、不读凭据**：
//   - `MakeS3ObjectStore("s3://...")` 恒返回 nullptr + `unsupported: ...`
//     （错误串含 `BUSTUB_ENABLE_S3=0` 与 external AWS SDK 提示；明确不可用，绝不静默降级）；
//   - 默认工厂 `MakeObjectStore` 的 s3 分支保持 Phase 6 的 fail-fast 语义不变。
//
// `BUSTUB_ENABLE_S3=1` 时：
//   - CMake 在**配置阶段**二选一（优先 aws-sdk-cpp，否则 libcurl），都找不到直接
//     FATAL_ERROR（见 `build_support/cmake/BustubS3Backend.cmake`）；
//   - 本文件把已经被 `ParseObjectStoreUri` 校验过的 s3 URI + 环境变量配置交给对应后端
//     工厂，返回真实网络 Adapter（`Kind() == "s3"`）。
//
// 为什么不是"直接调外部 CLI（rclone/aws s3）"：CLI 过渡方案已有
// `scripts/linux/sync_archive_object_store.sh`（保留但 deprecated），不放进 ObjectStore
// Port 的 Adapter 契约（无 URI 语义、无清单/时间线、`--delete` 破坏性、进程依赖不可测）。
//
//===----------------------------------------------------------------------===//

#include "replication/s3_object_store.h"

#include <string>
#include <utility>

#include "replication/object_store.h"

// CMake 通过 option(BUSTUB_ENABLE_S3 ...) 传入 0/1；单独编译（如手工 g++）时默认关闭。
#ifndef BUSTUB_ENABLE_S3
#define BUSTUB_ENABLE_S3 0
#endif

#if BUSTUB_ENABLE_S3
#define BUSTUB_S3_COMPILED_IN 1
#else
#define BUSTUB_S3_COMPILED_IN 0
#endif

#if BUSTUB_S3_COMPILED_IN
// ON 构建必须由 CMake 明确选择且只选择一个后端；这里把"配置错误"变成编译期错误，
// 避免出现 ON 却没编进任何实现、运行时悄悄不可用的情况。
#if defined(BUSTUB_S3_BACKEND_AWSSDK) && defined(BUSTUB_S3_BACKEND_CURL)
#error "BUSTUB_ENABLE_S3=ON must select exactly one backend (both AWSSDK and CURL macros are defined)"
#endif
#if !defined(BUSTUB_S3_BACKEND_AWSSDK) && !defined(BUSTUB_S3_BACKEND_CURL)
#error "BUSTUB_ENABLE_S3=ON but no backend macro was defined (check BustubS3Backend.cmake)"
#endif
#include "s3_object_store_internal.h"
#endif

namespace bustub::replication {
namespace {

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

auto Unsupport(const std::string &detail) -> std::string {
  return std::string(kObjectUnsupportedPrefix) + detail;
}

// 默认构建（OFF）的错误文案：Phase 6 的静态门禁（verify_phase6.sh S4g/S4h）依赖这两段
// 字面量，P3 保留不动 —— OFF 就必须是"明确不可用"，而不是"看起来可用"。
constexpr const char *kS3DisabledReason =
    "s3 object store is not available in this build (BUSTUB_ENABLE_S3=0; the default build ships LocalObjectStore "
    "only, S3 support requires an external AWS SDK or libcurl development package and -DBUSTUB_ENABLE_S3=ON)";

}  // namespace

auto IsS3AdapterCompiledIn() -> bool { return BUSTUB_S3_COMPILED_IN != 0; }

auto S3AdapterBackendKind() -> S3AdapterBackend {
#if !BUSTUB_S3_COMPILED_IN
  return S3AdapterBackend::kDisabled;
#elif defined(BUSTUB_S3_BACKEND_AWSSDK)
  return S3AdapterBackend::kAwsSdk;
#else
  return S3AdapterBackend::kCurl;
#endif
}

auto S3AdapterBackendName() -> const char * {
#if !BUSTUB_S3_COMPILED_IN
  return "disabled";
#elif defined(BUSTUB_S3_BACKEND_AWSSDK)
  return "aws-sdk";
#else
  return "curl";
#endif
}

auto MakeS3ObjectStore(const std::string &uri, std::string *error) -> std::unique_ptr<ObjectStore> {
  ObjectStoreUri parsed;
  if (!ParseObjectStoreUri(uri, &parsed, error)) {
    return nullptr;
  }
  if (parsed.scheme != "s3") {
    SetError(error, Unsupport("not an s3 object store URI (expected 's3://bucket/prefix'): " + parsed.normalized));
    return nullptr;
  }
#if BUSTUB_S3_COMPILED_IN
  // 构造只做配置校验（URI + 环境变量语法），不发网络请求、不读取凭据内容；
  // 凭据在首次 I/O 时按标准链解析（缺失时该次操作返回 io error + 明确提示）。
  s3_internal::S3Config config;
  if (!s3_internal::LoadConfig(parsed, &config, error)) {
    return nullptr;
  }
#if defined(BUSTUB_S3_BACKEND_AWSSDK)
  return s3_internal::MakeAwsSdkObjectStore(config);
#else
  return s3_internal::MakeCurlObjectStore(config);
#endif
#else
  SetError(error, Unsupport(kS3DisabledReason));
  return nullptr;
#endif
}

}  // namespace bustub::replication
