//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_sigv4.h
//
// Identification: src/replication/s3_sigv4.h
//
// P3：AWS Signature Version 4（S3 头签名）的自包含实现。
//
// 为什么不用 OpenSSL：libcurl 回退后端只要求 `find_package(CURL)`（curl 开发包），
// 不额外要求 `libssl-dev` 头文件；SHA-256/HMAC-SHA-256 是固定算法，自带实现让
// 依赖面最小、行为可单测（见 `test/replica/s3_sigv4_test.cpp` 的 AWS 官方测试向量）。
//
// 本文件是**实现细节**（不在 61 条兼容 API 里），只被 `s3_object_store_curl.cpp`
// 与单测使用；不读写凭据、不发起网络请求、不记录 secret。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace bustub::replication::s3_internal {

/** AWS 凭据三元组（secret/token 只用于本地签名计算，绝不进日志/错误串）。 */
struct AwsCredentials {
  std::string access_key;
  std::string secret_key;
  std::string session_token;

  auto Empty() const -> bool { return access_key.empty() || secret_key.empty(); }
};

/** 增量 SHA-256（S3 SigV4 的 payload hash / 签名密钥派生用）。 */
class Sha256Hasher {
 public:
  /** 初始化为空消息的 SHA-256 状态；一个实例只算一条消息。 */
  Sha256Hasher();

  /** 追加数据；结果由 DigestBytes()/HexDigest() 取，取结果不改变状态。 */
  void Update(const void *data, std::size_t size);
  void Update(const std::string &data) { Update(data.data(), data.size()); }

  /** 返回 32 字节原始摘要；不改变 hasher 状态（拷贝内部状态后收尾）。 */
  auto DigestBytes() const -> std::array<std::uint8_t, 32>;

  /** 返回小写 hex；不改变 hasher 状态。 */
  auto HexDigest() const -> std::string;

 private:
  void Transform(const std::uint8_t *block);

  std::array<std::uint32_t, 8> state_{};
  std::array<std::uint8_t, 64> buffer_{};
  std::size_t buffered_{0};
  std::uint64_t total_bytes_{0};
};

/** SHA-256（小写 hex）。 */
auto Sha256Hex(const std::string &data) -> std::string;
auto Sha256HexOfBuffer(const void *data, std::size_t size) -> std::string;

/** HMAC-SHA-256：返回原始 32 字节 / 小写 hex。 */
auto HmacSha256Raw(const std::string &key, const void *data, std::size_t size) -> std::string;
auto HmacSha256Raw(const std::string &key, const std::string &data) -> std::string;
auto HmacSha256Hex(const std::string &key, const std::string &data) -> std::string;

/**
 * SigV4 签名密钥派生：kSigning = HMAC(...HMAC(HMAC(HMAC("AWS4"+secret, date), region), service), "aws4_request")
 * 返回原始 32 字节（AWS 文档里的 Testing Signature Calculation 向量可直接断言）。
 */
auto DeriveSigningKey(const std::string &secret_key, const std::string &date_stamp, const std::string &region,
                      const std::string &service) -> std::string;

/** `20150830T123600Z` -> `20150830`（日期戳）；输入非法时返回空串。 */
auto AwsDateStamp(const std::string &amz_date) -> std::string;

/** 当前 UTC 时间戳（`YYYYMMDDTHHMMSSZ`）。 */
auto AwsTimestampNowUtc() -> std::string;

// ─────────────────────── 签名中间量（纯函数，便于单测） ───────────────────────

/** SigV4 canonical request（`canonical_headers` 必须以 '\n' 结尾）。 */
auto BuildCanonicalRequest(const std::string &method, const std::string &canonical_uri,
                           const std::string &canonical_query, const std::string &canonical_headers,
                           const std::string &signed_headers, const std::string &payload_hash) -> std::string;

/** `AWS4-HMAC-SHA256\n<amz-date>\n<scope>\n<sha256(canonical-request)>`。 */
auto BuildStringToSign(const std::string &amz_date, const std::string &scope,
                       const std::string &canonical_request) -> std::string;

/** 对 string-to-sign 用 signing key 求 HMAC，返回小写 hex。 */
auto ComputeSignature(const std::string &signing_key, const std::string &string_to_sign) -> std::string;

/** 一次 S3 请求的签名头（值可直接放进 HTTP 头；不含 secret）。 */
struct SignedS3Request {
  std::string host;           ///< Host 头值（host[:port]；virtual-hosted 风格已含 bucket）
  std::string amz_date;       ///< x-amz-date
  std::string payload_hash;   ///< x-amz-content-sha256
  std::string authorization;  ///< Authorization
  std::string session_token;  ///< 非空时需发 x-amz-security-token（且已被签名）
};

/**
 * 生成 S3 请求签名头。
 *
 * 签名覆盖：`host`、`x-amz-content-sha256`、`x-amz-date`、以及（若有）`x-amz-security-token`。
 * `canonical_uri` / `canonical_query` 必须是**最终发送**的已编码形式（调用方负责）。
 */
auto SignS3Request(const std::string &method, const std::string &host, const std::string &canonical_uri,
                   const std::string &canonical_query, const std::string &payload_hash,
                   const AwsCredentials &credentials, const std::string &region, const std::string &amz_date)
    -> SignedS3Request;

}  // namespace bustub::replication::s3_internal
