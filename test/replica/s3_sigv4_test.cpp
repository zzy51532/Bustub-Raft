//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// s3_sigv4_test.cpp
//
// Identification: test/replica/s3_sigv4_test.cpp
//
// P3：内置 SigV4 签名实现的单测（AWS 官方测试向量 + 结构断言）。
//
// 默认构建（BUSTUB_ENABLE_S3=OFF）也会编译并通过：s3_sigv4.cpp / 共享层是纯标准库
// 实现、与第三方 SDK 无关，因此签名正确性不依赖"是否装了 SDK/是否有网络"。
//
//===----------------------------------------------------------------------===//

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "replication/s3_sigv4.h"

namespace bustub::replication::s3_internal {
namespace {

auto RawToHex(const std::string &raw) -> std::string {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(raw.size() * 2U);
  for (char value : raw) {
    const auto byte = static_cast<std::uint8_t>(value);
    hex.push_back(kDigits[(byte >> 4U) & 0x0FU]);
    hex.push_back(kDigits[byte & 0x0FU]);
  }
  return hex;
}

auto Repeat(char value, std::size_t count) -> std::string { return std::string(count, value); }

}  // namespace

// ───────────────────────────── SHA-256（FIPS 180-2 / NIST 向量） ─────────────────────────────

TEST(S3SigV4Test, Sha256KnownVectors) {
  EXPECT_EQ(Sha256Hex(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_EQ(Sha256Hex("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  EXPECT_EQ(Sha256Hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
            "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  // 1,000,000 个 'a'（覆盖多块 + 增量 Update 路径）
  EXPECT_EQ(Sha256Hex(Repeat('a', 1000000U)), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
  // 增量喂入与一次性喂入一致（跨 64 字节边界）
  Sha256Hasher hasher;
  std::string chunked;
  for (int i = 0; i < 100; ++i) {
    hasher.Update("0123456789");
    chunked += "0123456789";
  }
  EXPECT_EQ(hasher.HexDigest(), Sha256Hex(chunked));
}

// ───────────────────────────── HMAC-SHA-256（RFC 4231 向量） ─────────────────────────────

TEST(S3SigV4Test, HmacSha256KnownVectors) {
  // RFC 4231 Test Case 1
  EXPECT_EQ(HmacSha256Hex(Repeat('\x0b', 20), "Hi There"),
            "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
  // RFC 4231 Test Case 2
  EXPECT_EQ(HmacSha256Hex("Jefe", "what do ya want for nothing?"),
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  // 与 raw 接口一致
  EXPECT_EQ(RawToHex(HmacSha256Raw("Jefe", "what do ya want for nothing?")),
            "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
}

// ───────────────────────────── 派生签名密钥（AWS 文档向量） ─────────────────────────────

TEST(S3SigV4Test, SigningKeyDerivationMatchesAwsDocumentedVector) {
  // https://docs.aws.amazon.com/general/latest/gr/signature-v4-test-suite.html
  // secret = wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY
  // date = 20150830, region = us-east-1, service = iam
  const auto signing_key = DeriveSigningKey("wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "20150830", "us-east-1", "iam");
  EXPECT_EQ(RawToHex(signing_key), "c4afb1cc5771d871763a393e44b703571b55cc28424d1a5e86da6ed3c154a4b9");
}

// ───────────────────── SigV4 完整示例（AWS "Example: GET request" 向量） ─────────────────────

TEST(S3SigV4Test, FullSignatureMatchesAwsDocumentedExample) {
  const std::string method = "GET";
  const std::string canonical_uri = "/";
  const std::string canonical_query = "Action=ListUsers&Version=2010-05-08";
  const std::string canonical_headers =
      "content-type:application/x-www-form-urlencoded; charset=utf-8\n"
      "host:iam.amazonaws.com\n"
      "x-amz-date:20150830T123600Z\n";
  const std::string signed_headers = "content-type;host;x-amz-date";
  const std::string payload_hash = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";

  const auto canonical_request =
      BuildCanonicalRequest(method, canonical_uri, canonical_query, canonical_headers, signed_headers, payload_hash);
  EXPECT_EQ(canonical_request,
            "GET\n"
            "/\n"
            "Action=ListUsers&Version=2010-05-08\n"
            "content-type:application/x-www-form-urlencoded; charset=utf-8\n"
            "host:iam.amazonaws.com\n"
            "x-amz-date:20150830T123600Z\n"
            "\n"
            "content-type;host;x-amz-date\n"
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");

  const std::string scope = "20150830/us-east-1/iam/aws4_request";
  const auto string_to_sign = BuildStringToSign("20150830T123600Z", scope, canonical_request);
  EXPECT_EQ(string_to_sign,
            "AWS4-HMAC-SHA256\n"
            "20150830T123600Z\n"
            "20150830/us-east-1/iam/aws4_request\n"
            "f536975d06c0309214f805bb90ccff089219ecd68b2577efef23edd43b7e1a59");

  const auto signing_key = DeriveSigningKey("wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY", "20150830", "us-east-1", "iam");
  EXPECT_EQ(ComputeSignature(signing_key, string_to_sign),
            "5d672d79c15b13162d9279b0855cfba6789a8edb4c82c400e06b5924a6f2b5d7");
}

// ───────────────────────────── S3 请求头结构 ─────────────────────────────

TEST(S3SigV4Test, SignS3RequestProducesExpectedHeaders) {
  AwsCredentials credentials;
  credentials.access_key = "AKIDEXAMPLE";
  credentials.secret_key = "wJalrXUtnFEMI/K7MDENG+bPxRfiCYEXAMPLEKEY";

  const auto signed_request = SignS3Request("GET", "bucket-a.s3.us-east-1.amazonaws.com", "/prefix/x",
                                            "list-type=2&max-keys=1000",
                                            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                                            credentials, "us-east-1", "20150830T123600Z");
  EXPECT_EQ(signed_request.host, "bucket-a.s3.us-east-1.amazonaws.com");
  EXPECT_EQ(signed_request.amz_date, "20150830T123600Z");
  EXPECT_EQ(signed_request.session_token, "");
  EXPECT_EQ(signed_request.authorization.rfind(
                "AWS4-HMAC-SHA256 Credential=AKIDEXAMPLE/20150830/us-east-1/s3/aws4_request, "
                "SignedHeaders=host;x-amz-content-sha256;x-amz-date, Signature=",
                0),
            0U)
      << signed_request.authorization;
  // authorization 里只有 access key（ID），绝不能出现 secret。
  EXPECT_EQ(signed_request.authorization.find("wJalrXUtnFEMI"), std::string::npos);
}

TEST(S3SigV4Test, SignS3RequestSignsSessionTokenWhenPresent) {
  AwsCredentials credentials;
  credentials.access_key = "AKIDEXAMPLE";
  credentials.secret_key = "secret";
  credentials.session_token = "session-token-value";

  const auto signed_request =
      SignS3Request("PUT", "bucket.s3.amazonaws.com", "/key", "", Sha256Hex("payload"), credentials, "us-east-1",
                    "20260101T000000Z");
  EXPECT_EQ(signed_request.session_token, "session-token-value");
  EXPECT_NE(signed_request.authorization.find("SignedHeaders=host;x-amz-content-sha256;x-amz-date;"
                                              "x-amz-security-token"),
            std::string::npos)
      << signed_request.authorization;
}

TEST(S3SigV4Test, AwsDateStampExtractsDate) {
  EXPECT_EQ(AwsDateStamp("20150830T123600Z"), "20150830");
  EXPECT_EQ(AwsDateStamp("2015083"), "");
  EXPECT_EQ(AwsDateStamp("xxxxxxxxT123600Z"), "");
  EXPECT_EQ(AwsTimestampNowUtc().size(), 16U);
}

}  // namespace bustub::replication::s3_internal
