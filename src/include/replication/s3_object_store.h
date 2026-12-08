//===----------------------------------------------------------------------===//
// s3_object_store.h — `ObjectStore` Port 的可选远端 S3 Adapter（编译期开关 + 工厂）。
//
// WHY: 默认构建（BUSTUB_ENABLE_S3=OFF）不引入任何第三方依赖，`s3://` 必须
//      明确返回 nullptr + `unsupported:`；静默降级到本地或伪造"就绪"会让运维误以为
//      已备份。ON 构建配置阶段找不到后端直接 FATAL_ERROR，也不静默退回占位。
// CONTRACT: 与 object_store.h 一致：无异常、bool 返回 + `std::string *error`、失败
//      分类前缀可辨（unsupported/not-found/io/checksum）；凭据值永不进日志/错误串。
// 文档：docs/整合/29_Phase7_P3_S3真实适配.md（后端/配置/凭据链）。
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "replication/object_store.h"

namespace bustub::replication {

/**
 * 编译期选定的 S3 后端（运行时只读镜像，供测试/排障区分构建形态；不参与控制流）。
 *
 * WHY: 默认构建必须能断言"工厂恒 nullptr + unsupported"，启用构建必须断言"拿到真实
 * 后端"；枚举让测试不依赖宏透传。后端由 CMake 二选一：aws-sdk-cpp（优先，完整凭据链/
 * 超时/错误类型）> libcurl + 仓库内 SigV4；两者都缺 → 配置阶段 FATAL_ERROR，不静默。
 */
enum class S3AdapterBackend : std::uint8_t {
  kDisabled = 0,  ///< BUSTUB_ENABLE_S3=OFF（默认）：工厂恒 nullptr + unsupported
  kAwsSdk,        ///< BUSTUB_ENABLE_S3=ON：aws-sdk-cpp 后端（首选）
  kCurl,          ///< BUSTUB_ENABLE_S3=ON：libcurl + 仓库内 SigV4 后端（回退）
};

/**
 * 本 build 是否把 S3 真实适配器编译进来了（= `BUSTUB_ENABLE_S3=ON`）。
 *
 * WHY: 测试/调用方不继承 `bustub_replication` 的 PRIVATE compile definition，用本查询
 * 才能断言"默认构建明确 unsupported"或"启用构建拿到真实后端"两种契约之一。
 */
auto IsS3AdapterCompiledIn() -> bool;

/** 本 build 的 S3 后端种类（编译期常量的运行时镜像）。 */
auto S3AdapterBackendKind() -> S3AdapterBackend;

/**
 * 后端名字：`"disabled"` / `"aws-sdk"` / `"curl"`（日志/测试用；**不含凭据**）。
 */
auto S3AdapterBackendName() -> const char *;

// ── 运行时配置（环境变量；凭据值永不进日志/错误串）────────────────────────────
//   endpoint: BUSTUB_S3_ENDPOINT 或 AWS_ENDPOINT_URL（空 = AWS 默认，按 region 虚拟主机风格）
//   region:   AWS_REGION / AWS_DEFAULT_REGION（默认 us-east-1）
//   style:    BUSTUB_S3_PATH_STYLE（1 = path-style，自定义 endpoint 默认 1；0 = virtual-hosted）
//   timeout:  BUSTUB_S3_CONNECT_TIMEOUT_MS=3000 / BUSTUB_S3_REQUEST_TIMEOUT_MS=30000
//   retry:    BUSTUB_S3_MAX_ATTEMPTS=4（1..10）/ INITIAL_RETRY_DELAY_MS=100 / MAX_RETRY_DELAY_MS=5000
//   limits:   BUSTUB_S3_LIST_PAGE_SIZE=1000（1..1000）/ MAX_GET_BYTES=256MiB / MAX_PUT_FILE_BYTES=5GiB
//   凭据链:   AWS_ACCESS_KEY_ID / AWS_SECRET_ACCESS_KEY / AWS_SESSION_TOKEN；
//             AWS_SHARED_CREDENTIALS_FILE（默认 ~/.aws/credentials）/ AWS_CONFIG_FILE + AWS_PROFILE；
//             容器/EC2 IAM（AWS_CONTAINER_CREDENTIALS_*、EC2 IMDSv2，AWS_EC2_METADATA_DISABLED 可关）。
//   详见 docs/整合/29_Phase7_P3_S3真实适配.md §4。

/**
 * 构造可选的 S3 Adapter（工厂）。
 *
 * - `uri` 必须能被 `ParseObjectStoreUri` 解析且 `scheme == "s3"`；否则返回 nullptr +
 *   解释性 error（空串 / 非 s3 URI / 非法 s3 URI 都按调用错误处理，不发网络请求）；
 * - `BUSTUB_ENABLE_S3=OFF`（默认）：恒返回 nullptr + `unsupported: ...`（含
 *   `BUSTUB_ENABLE_S3=0` 与外部 SDK 提示），绝不静默降级到本地、绝不伪造"就绪"；
 * - `BUSTUB_ENABLE_S3=ON`：返回真实 S3 Adapter（`Kind() == "s3"`）。构造只做 URI 与
 *   配置/环境变量的语法校验，不发起网络请求、不读取凭据内容；凭据在首次 I/O 时按标准
 *   链解析（缺失时操作返回 `io error: ... credentials ...`）。
 *
 * 不抛异常；错误串/日志**绝不包含** secret/access key/session token。
 */
auto MakeS3ObjectStore(const std::string &uri, std::string *error) -> std::unique_ptr<ObjectStore>;

}  // namespace bustub::replication
