//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_sigv4.cpp
//
// Identification: src/replication/s3_sigv4.cpp
//
// P3：AWS Signature Version 4（S3 头签名）的自包含实现（SHA-256 + HMAC + 派生/签名）。
//
// 只使用标准库；不写日志、不保存/打印 secret。所有中间量都有纯函数入口，
// 便于用 AWS 官方测试向量做单测（`test/replica/s3_sigv4_test.cpp`）。
//
//===----------------------------------------------------------------------===//

#include "s3_sigv4.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>

namespace bustub::replication::s3_internal {
namespace {

constexpr std::array<std::uint32_t, 64> kSha256K = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

auto RotateRight(std::uint32_t value, unsigned bits) -> std::uint32_t {
  return (value >> bits) | (value << (32U - bits));
}

auto ToHex(const std::uint8_t *bytes, std::size_t size) -> std::string {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(size * 2U);
  for (std::size_t i = 0; i < size; ++i) {
    hex.push_back(kDigits[(bytes[i] >> 4U) & 0x0FU]);
    hex.push_back(kDigits[bytes[i] & 0x0FU]);
  }
  return hex;
}

auto ToHex(const std::string &raw) -> std::string {
  return ToHex(reinterpret_cast<const std::uint8_t *>(raw.data()), raw.size());
}

/** HMAC-SHA-256 的原始实现（key 先按 64 字节块做 ipad/opad；全程用原始字节，不回退到 hex）。 */
auto HmacSha256RawImpl(const void *key, std::size_t key_size, const void *data, std::size_t data_size) -> std::string {
  constexpr std::size_t kBlockSize = 64;
  std::array<std::uint8_t, kBlockSize> normalized_key{};
  if (key_size > kBlockSize) {
    Sha256Hasher key_hasher;
    key_hasher.Update(key, key_size);
    const auto key_digest = key_hasher.DigestBytes();
    std::memcpy(normalized_key.data(), key_digest.data(), key_digest.size());
  } else if (key_size > 0) {
    std::memcpy(normalized_key.data(), key, key_size);
  }

  std::array<std::uint8_t, kBlockSize> inner_pad{};
  std::array<std::uint8_t, kBlockSize> outer_pad{};
  for (std::size_t i = 0; i < kBlockSize; ++i) {
    inner_pad[i] = static_cast<std::uint8_t>(normalized_key[i] ^ 0x36U);
    outer_pad[i] = static_cast<std::uint8_t>(normalized_key[i] ^ 0x5CU);
  }

  Sha256Hasher inner_hasher;
  inner_hasher.Update(inner_pad.data(), inner_pad.size());
  inner_hasher.Update(data, data_size);
  const auto inner_digest = inner_hasher.DigestBytes();

  Sha256Hasher outer_hasher;
  outer_hasher.Update(outer_pad.data(), outer_pad.size());
  outer_hasher.Update(inner_digest.data(), inner_digest.size());
  const auto outer_digest = outer_hasher.DigestBytes();
  return std::string(reinterpret_cast<const char *>(outer_digest.data()), outer_digest.size());
}

auto RawToHex(const std::string &raw) -> std::string { return ToHex(raw); }

}  // namespace

Sha256Hasher::Sha256Hasher() { state_ = {0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU,
                                         0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U}; }

void Sha256Hasher::Transform(const std::uint8_t *block) {
  std::array<std::uint32_t, 64> schedule{};
  for (std::size_t i = 0; i < 16; ++i) {
    schedule[i] = (static_cast<std::uint32_t>(block[i * 4U]) << 24U) |
                  (static_cast<std::uint32_t>(block[i * 4U + 1U]) << 16U) |
                  (static_cast<std::uint32_t>(block[i * 4U + 2U]) << 8U) |
                  static_cast<std::uint32_t>(block[i * 4U + 3U]);
  }
  for (std::size_t i = 16; i < 64; ++i) {
    const auto s0 =
        RotateRight(schedule[i - 15U], 7U) ^ RotateRight(schedule[i - 15U], 18U) ^ (schedule[i - 15U] >> 3U);
    const auto s1 =
        RotateRight(schedule[i - 2U], 17U) ^ RotateRight(schedule[i - 2U], 19U) ^ (schedule[i - 2U] >> 10U);
    schedule[i] = schedule[i - 16U] + s0 + schedule[i - 7U] + s1;
  }

  auto a = state_[0];
  auto b = state_[1];
  auto c = state_[2];
  auto d = state_[3];
  auto e = state_[4];
  auto f = state_[5];
  auto g = state_[6];
  auto h = state_[7];

  for (std::size_t i = 0; i < 64; ++i) {
    const auto big_s1 = RotateRight(e, 6U) ^ RotateRight(e, 11U) ^ RotateRight(e, 25U);
    const auto choose = (e & f) ^ ((~e) & g);
    const auto temp1 = h + big_s1 + choose + kSha256K[i] + schedule[i];
    const auto big_s0 = RotateRight(a, 2U) ^ RotateRight(a, 13U) ^ RotateRight(a, 22U);
    const auto majority = (a & b) ^ (a & c) ^ (b & c);
    const auto temp2 = big_s0 + majority;

    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }

  state_[0] += a;
  state_[1] += b;
  state_[2] += c;
  state_[3] += d;
  state_[4] += e;
  state_[5] += f;
  state_[6] += g;
  state_[7] += h;
}

void Sha256Hasher::Update(const void *data, std::size_t size) {
  if (size == 0) {
    return;
  }
  const auto *bytes = static_cast<const std::uint8_t *>(data);
  total_bytes_ += static_cast<std::uint64_t>(size);
  std::size_t offset = 0;
  if (buffered_ > 0) {
    const auto take = std::min(size, buffer_.size() - buffered_);
    std::memcpy(buffer_.data() + buffered_, bytes, take);
    buffered_ += take;
    offset += take;
    if (buffered_ == buffer_.size()) {
      Transform(buffer_.data());
      buffered_ = 0;
    }
  }
  while (offset + buffer_.size() <= size) {
    Transform(bytes + offset);
    offset += buffer_.size();
  }
  if (offset < size) {
    const auto remaining = size - offset;
    std::memcpy(buffer_.data(), bytes + offset, remaining);
    buffered_ = remaining;
  }
}

auto Sha256Hasher::DigestBytes() const -> std::array<std::uint8_t, 32> {
  Sha256Hasher copy = *this;
  const std::uint64_t bit_length = copy.total_bytes_ * 8U;
  static constexpr std::uint8_t kPaddingByte = 0x80U;
  copy.Update(&kPaddingByte, 1);
  static constexpr std::uint8_t kZero = 0;
  while (copy.buffered_ != 56U) {
    copy.Update(&kZero, 1);
  }
  std::array<std::uint8_t, 8> length_bytes{};
  for (std::size_t i = 0; i < 8; ++i) {
    length_bytes[7U - i] = static_cast<std::uint8_t>((bit_length >> (i * 8U)) & 0xFFU);
  }
  copy.Update(length_bytes.data(), length_bytes.size());

  std::array<std::uint8_t, 32> digest{};
  for (std::size_t i = 0; i < 8; ++i) {
    digest[i * 4U] = static_cast<std::uint8_t>((copy.state_[i] >> 24U) & 0xFFU);
    digest[i * 4U + 1U] = static_cast<std::uint8_t>((copy.state_[i] >> 16U) & 0xFFU);
    digest[i * 4U + 2U] = static_cast<std::uint8_t>((copy.state_[i] >> 8U) & 0xFFU);
    digest[i * 4U + 3U] = static_cast<std::uint8_t>(copy.state_[i] & 0xFFU);
  }
  return digest;
}

auto Sha256Hasher::HexDigest() const -> std::string {
  const auto digest = DigestBytes();
  return ToHex(digest.data(), digest.size());
}

auto Sha256Hex(const std::string &data) -> std::string {
  Sha256Hasher hasher;
  hasher.Update(data.data(), data.size());
  return hasher.HexDigest();
}

auto Sha256HexOfBuffer(const void *data, std::size_t size) -> std::string {
  Sha256Hasher hasher;
  hasher.Update(data, size);
  return hasher.HexDigest();
}

auto HmacSha256Raw(const std::string &key, const void *data, std::size_t size) -> std::string {
  return HmacSha256RawImpl(key.data(), key.size(), data, size);
}

auto HmacSha256Raw(const std::string &key, const std::string &data) -> std::string {
  return HmacSha256RawImpl(key.data(), key.size(), data.data(), data.size());
}

auto HmacSha256Hex(const std::string &key, const std::string &data) -> std::string {
  return RawToHex(HmacSha256Raw(key, data));
}

auto DeriveSigningKey(const std::string &secret_key, const std::string &date_stamp, const std::string &region,
                      const std::string &service) -> std::string {
  const auto initial = std::string("AWS4") + secret_key;
  const auto date_key = HmacSha256Raw(initial, date_stamp);
  const auto region_key = HmacSha256Raw(date_key, region);
  const auto service_key = HmacSha256Raw(region_key, service);
  return HmacSha256Raw(service_key, "aws4_request");
}

auto AwsDateStamp(const std::string &amz_date) -> std::string {
  if (amz_date.size() < 8U) {
    return {};
  }
  const auto stamp = amz_date.substr(0, 8);
  if (!std::all_of(stamp.begin(), stamp.end(), [](char value) { return value >= '0' && value <= '9'; })) {
    return {};
  }
  return stamp;
}

auto AwsTimestampNowUtc() -> std::string {
  const auto now = std::chrono::system_clock::now();
  const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
  std::tm utc{};
#if defined(_WIN32)
  gmtime_s(&utc, &seconds);
#else
  gmtime_r(&seconds, &utc);
#endif
  char buffer[32];
  std::strftime(buffer, sizeof(buffer), "%Y%m%dT%H%M%SZ", &utc);
  return buffer;
}

auto BuildCanonicalRequest(const std::string &method, const std::string &canonical_uri,
                           const std::string &canonical_query, const std::string &canonical_headers,
                           const std::string &signed_headers, const std::string &payload_hash) -> std::string {
  std::string request;
  request.reserve(method.size() + canonical_uri.size() + canonical_query.size() + canonical_headers.size() +
                  signed_headers.size() + payload_hash.size() + 6U);
  request += method;
  request += '\n';
  request += canonical_uri;
  request += '\n';
  request += canonical_query;
  request += '\n';
  request += canonical_headers;
  request += '\n';
  request += signed_headers;
  request += '\n';
  request += payload_hash;
  return request;
}

auto BuildStringToSign(const std::string &amz_date, const std::string &scope,
                       const std::string &canonical_request) -> std::string {
  return std::string("AWS4-HMAC-SHA256\n") + amz_date + "\n" + scope + "\n" + Sha256Hex(canonical_request);
}

auto ComputeSignature(const std::string &signing_key, const std::string &string_to_sign) -> std::string {
  return HmacSha256Hex(signing_key, string_to_sign);
}

auto SignS3Request(const std::string &method, const std::string &host, const std::string &canonical_uri,
                   const std::string &canonical_query, const std::string &payload_hash,
                   const AwsCredentials &credentials, const std::string &region, const std::string &amz_date)
    -> SignedS3Request {
  SignedS3Request signed_request;
  signed_request.host = host;
  signed_request.amz_date = amz_date;
  signed_request.payload_hash = payload_hash;
  signed_request.session_token = credentials.session_token;

  const auto date_stamp = AwsDateStamp(amz_date);
  const auto scope = date_stamp + "/" + region + "/s3/aws4_request";

  std::string canonical_headers;
  canonical_headers += "host:" + host + "\n";
  canonical_headers += "x-amz-content-sha256:" + payload_hash + "\n";
  canonical_headers += "x-amz-date:" + amz_date + "\n";
  std::string signed_headers = "host;x-amz-content-sha256;x-amz-date";
  if (!credentials.session_token.empty()) {
    canonical_headers += "x-amz-security-token:" + credentials.session_token + "\n";
    signed_headers += ";x-amz-security-token";
  }

  const auto canonical_request =
      BuildCanonicalRequest(method, canonical_uri, canonical_query, canonical_headers, signed_headers, payload_hash);
  const auto string_to_sign = BuildStringToSign(amz_date, scope, canonical_request);
  const auto signing_key = DeriveSigningKey(credentials.secret_key, date_stamp, region, "s3");
  const auto signature = ComputeSignature(signing_key, string_to_sign);

  signed_request.authorization = "AWS4-HMAC-SHA256 Credential=" + credentials.access_key + "/" + scope +
                                 ", SignedHeaders=" + signed_headers + ", Signature=" + signature;
  return signed_request;
}

}  // namespace bustub::replication::s3_internal
