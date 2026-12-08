//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_object_store_aws.cpp
//
// Identification: src/replication/s3_object_store_aws.cpp
//
// P3：`BUSTUB_ENABLE_S3=ON` 的**首选后端** —— AWS SDK for C++（aws-cpp-sdk-s3）。
//
// 只在配置阶段 `find_package(AWSSDK COMPONENTS s3)` 成功时由 CMake 编入。
// 实现要点：
//   - 复用 SDK 的默认凭据链（环境变量 / shared credentials+config 文件 / ECS / EC2 IAM）
//     与 TLS/HTTP 栈；端点、region、超时来自 S3Config；
//   - 重试退避由本文件统一控制（SDK 内置重试关掉，`DefaultRetryStrategy(...,0)`），
//     对每个操作重建请求体（PutFile 每次重新打开文件流），因此重试是安全的；
//   - 错误分类映射到 object_store.h 的 not-found / io 前缀；`Delete` 幂等、`Exists`
//     不把 404 当错误；ListObjectsV2 用 continuation token 分页并按 key 升序去重；
//   - 所有日志/错误串只包含 bucket/key/HTTP 状态/S3 错误码，**不包含**任何凭据。
//
//===----------------------------------------------------------------------===//

// 本 TU 只由 BUSTUB_ENABLE_S3=ON 的构建编译；OFF 构建/未安装 AWS SDK 的
// IntelliSense 不解析 AWS 头，避免编辑器误报“找不到 aws/core/VersionConfig.h”。
#if defined(BUSTUB_ENABLE_S3) && BUSTUB_ENABLE_S3

#include "s3_object_store_internal.h"

#include <aws/core/Aws.h>
#include <aws/core/VersionConfig.h>
#include <aws/core/auth/AWSAuthSigner.h>
#include <aws/core/client/ClientConfiguration.h>
#include <aws/core/client/DefaultRetryStrategy.h>
#include <aws/core/http/HttpResponse.h>
#include <aws/core/utils/DateTime.h>
#include <aws/s3/S3Client.h>
#include <aws/s3/S3Errors.h>
#include <aws/s3/model/DeleteObjectRequest.h>
#include <aws/s3/model/GetObjectRequest.h>
#include <aws/s3/model/HeadObjectRequest.h>
#include <aws/s3/model/ListObjectsV2Request.h>
#include <aws/s3/model/PutObjectRequest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <system_error>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "replication/crc32.h"
#include "replication/file_util.h"

namespace bustub::replication::s3_internal {
namespace {

constexpr const char *kAwsSdkAllocationTag = "bustub-s3-aws";
constexpr std::size_t kStreamChunkBytes = 1024U * 1024U;

void SetError(std::string *error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
}

/** SDK 初始化一次（日志级别 Off：SDK 日志可能包含请求细节，且不需要）。 */
void EnsureAwsSdkInitialized() {
  static std::once_flag initialized;
  std::call_once(initialized, [] {
    Aws::SDKOptions options;
    options.loggingOptions.logLevel = Aws::Utils::Logging::LogLevel::Off;
    Aws::InitAPI(options);
    // 不调用 Aws::ShutdownAPI：本适配器可能被其他 SDK 使用者共享，进程退出时由 OS 回收。
  });
}

/** SDK 错误的可移植摘要（不携带 response body / header / 凭据）。 */
struct SdkFailure {
  long status{0};
  std::string code;
  std::string message;
  bool no_such_key{false};
  bool no_such_bucket{false};
};

auto ExtractFailure(const Aws::Client::AWSError<Aws::S3::S3Errors> &error) -> SdkFailure {
  SdkFailure failure;
  failure.status = static_cast<long>(error.GetResponseCode());
  failure.code = error.GetExceptionName();
  failure.message = error.GetMessage();
  failure.no_such_key = error.GetErrorType() == Aws::S3::S3Errors::NO_SUCH_KEY;
  failure.no_such_bucket = error.GetErrorType() == Aws::S3::S3Errors::NO_SUCH_BUCKET;
  return failure;
}

auto IsNotFoundFailure(const SdkFailure &failure) -> bool {
  if (failure.no_such_bucket) {
    return false;  // bucket 不存在不是"对象不存在"，按 io 报错。
  }
  return failure.status == 404 || failure.no_such_key || failure.code == "NoSuchKey" || failure.code == "NotFound";
}

auto IsRetryableFailure(const SdkFailure &failure) -> bool {
  if (failure.status == 0) {
    return true;  // 无响应 = 连接/超时/网络错误，可重试。
  }
  if (IsRetryableHttpStatus(failure.status)) {
    return true;
  }
  return failure.code == "RequestTimeout" || failure.code == "SlowDown" || failure.code == "TooManyRequests" ||
         failure.code == "Throttling" || failure.code == "InternalError" || failure.code == "ServiceUnavailable" ||
         failure.code == "RequestTimeTooSkewed";
}

auto DescribeFailure(const SdkFailure &failure) -> std::string {
  std::string detail;
  if (failure.status > 0) {
    detail = "HTTP " + std::to_string(failure.status);
  }
  if (!failure.code.empty()) {
    if (!detail.empty()) {
      detail += " ";
    }
    detail += failure.code;
  }
  if (!failure.message.empty()) {
    if (!detail.empty()) {
      detail += ": ";
    }
    detail += failure.message;
  }
  if (detail.empty()) {
    detail = "unknown AWS SDK error";
  }
  return detail;
}

/**
 * 统一的重试外壳：attempt() 负责每次重新构造请求；成功时交给 on_success 处理结果。
 * 重试只针对网络错误与可重试 HTTP 状态；4xx（除 408/429）立即失败。
 */
template <typename AttemptFn, typename SuccessFn>
auto RetrySdkCall(const S3Config &config, const char *operation, const std::string &key, bool not_found_is_object,
                  AttemptFn &&attempt, SuccessFn &&on_success, std::string *error) -> bool {
  for (int attempt_index = 0; attempt_index < config.max_attempts; ++attempt_index) {
    if (attempt_index > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(
          RetryDelayMs(config.initial_retry_delay_ms, config.max_retry_delay_ms, attempt_index - 1)));
    }
    auto outcome = attempt();
    if (outcome.IsSuccess()) {
      return on_success(std::move(outcome));
    }
    const auto failure = ExtractFailure(outcome.GetError());
    if (not_found_is_object && IsNotFoundFailure(failure)) {
      SetError(error, NotFoundError(key));
      return false;
    }
    const bool last_attempt = attempt_index + 1 >= config.max_attempts;
    if (last_attempt || !IsRetryableFailure(failure)) {
      std::string detail = DescribeFailure(failure);
      if (last_attempt && IsRetryableFailure(failure)) {
        detail += " (retried " + std::to_string(attempt_index) + " time(s))";
      }
      SetError(error, IoError(operation, key, detail));
      return false;
    }
  }
  SetError(error, IoError(operation, key, "retry budget exhausted"));
  return false;
}

auto BuildClientConfiguration(const S3Config &config) -> Aws::Client::ClientConfiguration {
  Aws::Client::ClientConfiguration client_configuration;
  client_configuration.region = config.region;
  client_configuration.scheme = config.endpoint_tls ? Aws::Http::Scheme::HTTPS : Aws::Http::Scheme::HTTP;
  client_configuration.connectTimeoutMs = config.connect_timeout_ms;
  client_configuration.requestTimeoutMs = config.request_timeout_ms;
  // 重试由 RetrySdkCall 统一控制（指数退避 + 抖动）；关掉 SDK 内置重试避免双重放大。
  client_configuration.retryStrategy =
      Aws::MakeShared<Aws::Client::DefaultRetryStrategy>(kAwsSdkAllocationTag, /*maxRetries=*/0);
  if (config.custom_endpoint) {
#if defined(AWS_SDK_VERSION_MAJOR) && (AWS_SDK_VERSION_MAJOR > 1 || AWS_SDK_VERSION_MINOR >= 11)
    // 1.11+：endpointOverride 接受完整 URI（含 scheme），便于 MinIO 等 S3 兼容实现。
    std::string endpoint = config.endpoint_tls ? "https://" : "http://";
    endpoint += config.endpoint_host;
    endpoint += config.endpoint_path_prefix;
    client_configuration.endpointOverride = endpoint;
#else
    // 旧版 SDK：endpointOverride 只接受 host[:port]，scheme 由 ClientConfiguration 决定。
    client_configuration.endpointOverride = config.endpoint_host;
#endif
  }
  return client_configuration;
}

class AwsSdkS3ObjectStore final : public ObjectStore {
 public:
  explicit AwsSdkS3ObjectStore(S3Config config) : config_(std::move(config)) {}

  auto Kind() const -> const char * override { return "s3"; }
  auto Uri() const -> const std::string & override { return config_.normalized_uri; }

  auto Put(const std::string &key, const void *data, std::size_t size, std::string *error) -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    if (data == nullptr && size != 0) {
      SetError(error, IoError("put", key, "data pointer is null while size != 0"));
      return false;
    }
    try {
      const auto full_key = FullObjectKey(config_, normalized_key);
      auto attempt = [&]() {
        Aws::S3::Model::PutObjectRequest request;
        request.SetBucket(config_.bucket);
        request.SetKey(full_key);
        auto body = std::make_shared<std::stringstream>();
        if (size > 0) {
          body->write(static_cast<const char *>(data), static_cast<std::streamsize>(size));
        }
        request.SetBody(body);
        request.SetContentLength(static_cast<long long>(size));
        return Client().PutObject(request);
      };
      return RetrySdkCall(config_, "put", key, false, attempt, [](auto && /*outcome*/) { return true; }, error);
    } catch (const std::exception &exception) {
      SetError(error, IoError("put", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("put", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto PutFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info, std::string *error)
      -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    if (local_path.empty()) {
      SetError(error, IoError("putfile", key, "source path is empty"));
      return false;
    }
    try {
      std::uint64_t file_size = 0;
      std::uint32_t file_crc = 0;
      std::string detail;
      if (!ScanLocalFile(local_path, config_.max_put_file_bytes, &file_size, info != nullptr ? &file_crc : nullptr,
                         &detail)) {
        SetError(error, IoError("putfile", key, detail));
        return false;
      }
      const auto full_key = FullObjectKey(config_, normalized_key);
      auto attempt = [&]() {
        Aws::S3::Model::PutObjectRequest request;
        request.SetBucket(config_.bucket);
        request.SetKey(full_key);
        // 每次尝试重新打开文件流：重试可以完整重传，不依赖 SDK 内部回卷。
        auto body = std::make_shared<std::fstream>(local_path, std::ios::in | std::ios::binary);
        request.SetBody(body);
        request.SetContentLength(static_cast<long long>(file_size));
        return Client().PutObject(request);
      };
      const bool ok =
          RetrySdkCall(config_, "putfile", key, false, attempt, [](auto && /*outcome*/) { return true; }, error);
      if (ok && info != nullptr) {
        info->bytes = file_size;
        info->crc32 = file_crc;
      }
      return ok;
    } catch (const std::exception &exception) {
      SetError(error, IoError("putfile", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("putfile", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto Get(const std::string &key, std::string *data, std::string *error) const -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    if (data == nullptr) {
      SetError(error, IoError("get", key, "data output must not be null"));
      return false;
    }
    data->clear();
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    try {
      const auto full_key = FullObjectKey(config_, normalized_key);
      auto attempt = [&]() {
        Aws::S3::Model::GetObjectRequest request;
        request.SetBucket(config_.bucket);
        request.SetKey(full_key);
        return Client().GetObject(request);
      };
      return RetrySdkCall(
          config_, "get", key, true, attempt,
          [&](auto &&outcome) {
            const auto &result = outcome.GetResult();
            const auto content_length = result.GetContentLength();
            if (content_length > 0 && static_cast<std::uint64_t>(content_length) > config_.max_get_bytes) {
              SetError(error, IoError("get", key,
                                      "object is larger than the " + std::to_string(config_.max_get_bytes) +
                                          " byte Get limit"));
              return false;
            }
            auto &body = result.GetBody();
            std::array<char, 64U * 1024U> buffer{};
            while (body.good()) {
              body.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
              const auto read = body.gcount();
              if (read <= 0) {
                break;
              }
              if (data->size() + static_cast<std::size_t>(read) > config_.max_get_bytes) {
                SetError(error, IoError("get", key,
                                        "object is larger than the " + std::to_string(config_.max_get_bytes) +
                                            " byte Get limit"));
                return false;
              }
              data->append(buffer.data(), static_cast<std::size_t>(read));
            }
            if (body.bad()) {
              SetError(error, IoError("get", key, "reading object body failed"));
              return false;
            }
            return true;
          },
          error);
    } catch (const std::exception &exception) {
      data->clear();
      SetError(error, IoError("get", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      data->clear();
      SetError(error, IoError("get", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto GetFile(const std::string &key, const std::string &local_path, ObjectFileInfo *info, std::string *error) const
      -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    if (local_path.empty()) {
      SetError(error, IoError("getfile", key, "destination path is empty"));
      return false;
    }
    try {
      const auto full_key = FullObjectKey(config_, normalized_key);
      auto attempt = [&]() {
        Aws::S3::Model::GetObjectRequest request;
        request.SetBucket(config_.bucket);
        request.SetKey(full_key);
        return Client().GetObject(request);
      };
      const std::string staging_path = local_path + ".part";
      return RetrySdkCall(
          config_, "getfile", key, true, attempt,
          [&](auto &&outcome) {
            std::FILE *destination = std::fopen(staging_path.c_str(), "wb");
            if (destination == nullptr) {
              SetError(error, IoError("getfile", key, "cannot create destination part file"));
              return false;
            }
            auto &body = outcome.GetResult().GetBody();
            std::array<char, kStreamChunkBytes> buffer{};
            Crc32Accumulator crc;
            std::uint64_t bytes = 0;
            bool ok = true;
            std::string detail;
            while (body.good()) {
              body.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
              const auto read = body.gcount();
              if (read <= 0) {
                break;
              }
              crc.Update(buffer.data(), static_cast<std::size_t>(read));
              bytes += static_cast<std::uint64_t>(read);
              if (std::fwrite(buffer.data(), 1, static_cast<std::size_t>(read), destination) !=
                  static_cast<std::size_t>(read)) {
                detail = "writing destination part file failed";
                ok = false;
                break;
              }
            }
            if (ok && body.bad()) {
              detail = "reading object body failed";
              ok = false;
            }
            ok = ok && std::fflush(destination) == 0 && file::SyncFile(destination);
            if (!ok && detail.empty()) {
              detail = "syncing destination part file failed";
            }
            const bool closed = std::fclose(destination) == 0;
            if (!ok || !closed) {
              std::error_code ignored;
              std::filesystem::remove(std::filesystem::path(staging_path), ignored);
              SetError(error,
                       IoError("getfile", key, detail.empty() ? "closing destination part file failed" : detail));
              return false;
            }
            std::string publish_detail;
            if (!PublishDownloadedFile(staging_path, local_path, &publish_detail)) {
              std::error_code ignored;
              std::filesystem::remove(std::filesystem::path(staging_path), ignored);
              SetError(error, IoError("getfile", key, publish_detail));
              return false;
            }
            if (info != nullptr) {
              info->bytes = bytes;
              info->crc32 = crc.Value();
            }
            return true;
          },
          error);
    } catch (const std::exception &exception) {
      SetError(error, IoError("getfile", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("getfile", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto Exists(const std::string &key, bool *exists, std::string *error) const -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    if (exists == nullptr) {
      SetError(error, IoError("exists", key, "exists output must not be null"));
      return false;
    }
    *exists = false;
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    try {
      const auto full_key = FullObjectKey(config_, normalized_key);
      for (int attempt_index = 0; attempt_index < config_.max_attempts; ++attempt_index) {
        if (attempt_index > 0) {
          std::this_thread::sleep_for(std::chrono::milliseconds(
              RetryDelayMs(config_.initial_retry_delay_ms, config_.max_retry_delay_ms, attempt_index - 1)));
        }
        Aws::S3::Model::HeadObjectRequest request;
        request.SetBucket(config_.bucket);
        request.SetKey(full_key);
        auto outcome = Client().HeadObject(request);
        if (outcome.IsSuccess()) {
          *exists = true;
          return true;
        }
        const auto failure = ExtractFailure(outcome.GetError());
        if (IsNotFoundFailure(failure)) {
          *exists = false;
          return true;  // 查询成功：不存在
        }
        const bool last_attempt = attempt_index + 1 >= config_.max_attempts;
        if (last_attempt || !IsRetryableFailure(failure)) {
          std::string detail = DescribeFailure(failure);
          if (last_attempt && IsRetryableFailure(failure)) {
            detail += " (retried " + std::to_string(attempt_index) + " time(s))";
          }
          SetError(error, IoError("exists", key, detail));
          return false;
        }
      }
      SetError(error, IoError("exists", key, "retry budget exhausted"));
      return false;
    } catch (const std::exception &exception) {
      SetError(error, IoError("exists", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("exists", key, "unexpected non-standard exception"));
      return false;
    }
  }

  auto List(const std::string &prefix, std::vector<ObjectInfo> *objects, std::string *error) const -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    if (objects == nullptr) {
      SetError(error, IoError("list", prefix, "objects output must not be null"));
      return false;
    }
    objects->clear();
    std::string match_prefix;
    if (!NormalizeListPrefix(prefix, &match_prefix, error)) {
      return false;
    }
    try {
      const auto remote_prefix = RemoteListPrefix(config_, match_prefix);
      std::vector<ObjectInfo> found;
      Aws::String continuation_token;
      constexpr int kMaxPages = 1000000;  // 防御服务端异常导致的死循环（1e6 页 = 10 亿 key）
      for (int page = 0; page < kMaxPages; ++page) {
        auto attempt = [&]() {
          Aws::S3::Model::ListObjectsV2Request request;
          request.SetBucket(config_.bucket);
          if (!remote_prefix.empty()) {
            request.SetPrefix(remote_prefix);
          }
          request.SetMaxKeys(config_.list_page_size);
          if (!continuation_token.empty()) {
            request.SetContinuationToken(continuation_token);
          }
          return Client().ListObjectsV2(request);
        };
        bool truncated = false;
        const bool page_ok = RetrySdkCall(
            config_, "list", prefix, false, attempt,
            [&](auto &&outcome) {
              const auto &result = outcome.GetResult();
              for (const auto &object : result.GetContents()) {
                const std::string full_key = object.GetKey();
                const auto relative_key = RelativeObjectKey(config_, full_key);
                if (relative_key.empty()) {
                  continue;
                }
                if (!match_prefix.empty() && relative_key.compare(0, match_prefix.size(), match_prefix) != 0) {
                  continue;
                }
                std::string normalized_key;
                if (!ValidateObjectKey(relative_key, &normalized_key, nullptr)) {
                  continue;  // 目录占位对象/非法 key 不属于本 Port 的 key 命名空间
                }
                ObjectInfo object_info;
                object_info.key = normalized_key;
                object_info.size = static_cast<std::uint64_t>(object.GetSize());
                object_info.mtime_ms = object.GetLastModified().Millis();
                found.push_back(std::move(object_info));
              }
              truncated = result.GetIsTruncated();
              continuation_token = result.GetNextContinuationToken();
              return true;
            },
            error);
        if (!page_ok) {
          return false;
        }
        if (!truncated) {
          break;
        }
        if (continuation_token.empty()) {
          SetError(error, IoError("list", prefix, "server reported truncated listing without a continuation token"));
          return false;
        }
      }
      std::sort(found.begin(), found.end(),
                [](const ObjectInfo &left, const ObjectInfo &right) { return left.key < right.key; });
      *objects = std::move(found);
      return true;
    } catch (const std::exception &exception) {
      objects->clear();
      SetError(error, IoError("list", prefix, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      objects->clear();
      SetError(error, IoError("list", prefix, "unexpected non-standard exception"));
      return false;
    }
  }

  auto Delete(const std::string &key, std::string *error) -> bool override {
    if (error != nullptr) {
      error->clear();
    }
    std::string normalized_key;
    if (!ValidateObjectKey(key, &normalized_key, error)) {
      return false;
    }
    try {
      const auto full_key = FullObjectKey(config_, normalized_key);
      auto attempt = [&]() {
        Aws::S3::Model::DeleteObjectRequest request;
        request.SetBucket(config_.bucket);
        request.SetKey(full_key);
        return Client().DeleteObject(request);
      };
      // DeleteObject 对不存在的 key 返回 204（幂等）；NoSuchBucket 走 io 错误。
      return RetrySdkCall(config_, "delete", key, false, attempt, [](auto && /*outcome*/) { return true; }, error);
    } catch (const std::exception &exception) {
      SetError(error, IoError("delete", key, std::string("unexpected exception: ") + exception.what()));
      return false;
    } catch (...) {
      SetError(error, IoError("delete", key, "unexpected non-standard exception"));
      return false;
    }
  }

 private:
  auto Client() const -> Aws::S3::S3Client & {
    std::call_once(client_once_, [this] {
      EnsureAwsSdkInitialized();
      client_configuration_ = BuildClientConfiguration(config_);
      // 使用 legacy 构造函数（1.8+ 均可用）：payload 不签名（S3 默认策略，HTTPS/TLS 下安全），
      // useVirtualAddressing = !path_style。
      client_ = std::make_unique<Aws::S3::S3Client>(
          client_configuration_, Aws::Client::AWSAuthV4Signer::PayloadSigningPolicy::Never, !config_.path_style);
    });
    return *client_;
  }

  S3Config config_;
  mutable std::once_flag client_once_;
  mutable std::unique_ptr<Aws::S3::S3Client> client_;
  mutable Aws::Client::ClientConfiguration client_configuration_;
};

}  // namespace

auto MakeAwsSdkObjectStore(const S3Config &config) -> std::unique_ptr<ObjectStore> {
  return std::make_unique<AwsSdkS3ObjectStore>(config);
}

}  // namespace bustub::replication::s3_internal

#endif  // defined(BUSTUB_ENABLE_S3) && BUSTUB_ENABLE_S3
