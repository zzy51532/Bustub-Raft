//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// status_test.cpp
//
// Identification: test/replica/status_test.cpp
//
//===----------------------------------------------------------------------===//

#include "replication/status.h"

#include <string>
#include <utility>

#include "gtest/gtest.h"

namespace bustub::replication {

TEST(StatusTest, DefaultIsOk) {
  const Status status;
  EXPECT_TRUE(status.ok());
  EXPECT_EQ(status.code(), ErrorCode::kOk);
  EXPECT_TRUE(status.message().empty());
  EXPECT_EQ(status.ToString(), "ok");
}

TEST(StatusTest, OkFactoryDoesNotAllocate) {
  const auto status = Status::Ok();
  EXPECT_TRUE(status.ok());
  EXPECT_TRUE(status.message().empty());
}

TEST(StatusTest, ErrorKeepsCodeAndMessage) {
  const auto status = Status::Error(ErrorCode::kIo, "io error: disk full");
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), ErrorCode::kIo);
  EXPECT_EQ(status.message(), "io error: disk full");
  EXPECT_EQ(status.ToString(), "io error: disk full");
}

TEST(StatusTest, CodeNamesAreStable) {
  EXPECT_EQ(ErrorCodeName(ErrorCode::kOk), "ok");
  EXPECT_EQ(ErrorCodeName(ErrorCode::kUnsupported), "unsupported");
  EXPECT_EQ(ErrorCodeName(ErrorCode::kNotFound), "not-found");
  EXPECT_EQ(ErrorCodeName(ErrorCode::kIo), "io");
  EXPECT_EQ(ErrorCodeName(ErrorCode::kChecksum), "checksum");
  EXPECT_EQ(ErrorCodeName(ErrorCode::kInvalidArgument), "invalid-argument");
  EXPECT_EQ(ErrorCodeName(ErrorCode::kConflict), "conflict");
  EXPECT_EQ(ErrorCodeName(ErrorCode::kInternal), "internal");
}

TEST(StatusTest, FromLegacySuccessIgnoresError) {
  std::string error = "stale";
  const auto status = StatusFromLegacy(true, &error);
  EXPECT_TRUE(status.ok());
  EXPECT_EQ(status.message(), "");
  EXPECT_EQ(error, "stale");
}

TEST(StatusTest, FromLegacyClassifiesKnownPrefixes) {
  std::string error = "unsupported: s3 disabled";
  EXPECT_EQ(StatusFromLegacy(false, &error).code(), ErrorCode::kUnsupported);

  error = "not found: snap-9";
  EXPECT_EQ(StatusFromLegacy(false, &error).code(), ErrorCode::kNotFound);

  error = "io error: short read";
  EXPECT_EQ(StatusFromLegacy(false, &error).code(), ErrorCode::kIo);

  error = "checksum mismatch: state.bin";
  EXPECT_EQ(StatusFromLegacy(false, &error).code(), ErrorCode::kChecksum);

  error = "invalid argument: bad index";
  EXPECT_EQ(StatusFromLegacy(false, &error).code(), ErrorCode::kInvalidArgument);

  error = "conflict: base moved";
  EXPECT_EQ(StatusFromLegacy(false, &error).code(), ErrorCode::kConflict);
}

TEST(StatusTest, FromLegacyPreservesText) {
  std::string error = "not found: snap-9";
  const auto status = StatusFromLegacy(false, &error);
  EXPECT_EQ(status.message(), error);
}

TEST(StatusTest, FromLegacyUnknownPrefixIsInternal) {
  std::string error = "something bad";
  EXPECT_EQ(StatusFromLegacy(false, &error).code(), ErrorCode::kInternal);
}

TEST(StatusTest, FromLegacyNullErrorIsInternal) {
  const auto status = StatusFromLegacy(false, nullptr);
  EXPECT_EQ(status.code(), ErrorCode::kInternal);
  EXPECT_FALSE(status.message().empty());
}

TEST(StatusTest, ToLegacySuccessClearsError) {
  std::string error = "stale";
  EXPECT_TRUE(StatusToLegacy(Status::Ok(), &error));
  EXPECT_TRUE(error.empty());
}

TEST(StatusTest, ToLegacyFailureWritesMessage) {
  std::string error;
  const auto status = Status::Error(ErrorCode::kChecksum, "checksum mismatch: state.bin");
  EXPECT_FALSE(StatusToLegacy(status, &error));
  EXPECT_EQ(error, status.message());
}

TEST(StatusTest, ToLegacyAllowsNullError) {
  EXPECT_TRUE(StatusToLegacy(Status::Ok(), nullptr));
  EXPECT_FALSE(StatusToLegacy(Status::Error(ErrorCode::kInternal, "x"), nullptr));
}

TEST(StatusTest, CopyAndMovePreserveValue) {
  const auto original = Status::Error(ErrorCode::kConflict, "conflict: term changed");
  auto copy = original;
  EXPECT_EQ(copy.code(), ErrorCode::kConflict);
  EXPECT_EQ(copy.message(), original.message());

  auto moved = std::move(copy);
  EXPECT_EQ(moved.code(), ErrorCode::kConflict);
  EXPECT_EQ(moved.message(), original.message());
}

TEST(StatusTest, LegacyRoundTripPreservesFailure) {
  std::string error = "io error: disk full";
  const auto status = StatusFromLegacy(false, &error);
  std::string round_trip;
  EXPECT_FALSE(StatusToLegacy(status, &round_trip));
  EXPECT_EQ(round_trip, error);
}

}  // namespace bustub::replication
