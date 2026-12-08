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
}

TEST(StatusTest, OkFactoryDoesNotAllocate) {
  const auto status = Status::Ok();
  EXPECT_TRUE(status.ok());
  EXPECT_TRUE(status.message().empty());
  EXPECT_TRUE(IsOk(status));
}

TEST(StatusTest, ErrorKeepsCodeAndMessage) {
  const auto status = Status::Error(ErrorCode::kIo, "io error: disk full");
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.code(), ErrorCode::kIo);
  EXPECT_EQ(status.message(), "io error: disk full");
}

TEST(StatusTest, CodeNamesAreStable) {
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kOk), "ok");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kNotFound), "not_found");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kUnsupported), "unsupported");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kIo), "io");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kChecksum), "checksum");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kInvalidArgument), "invalid_argument");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kFenced), "fenced");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kNotLeader), "not_leader");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kTimeout), "timeout");
  EXPECT_STREQ(ErrorCodeName(ErrorCode::kInternal), "internal");
}

TEST(StatusTest, FromLegacySuccessIgnoresError) {
  const auto status = Status::FromLegacy(true, "stale");
  EXPECT_TRUE(status.ok());
  EXPECT_TRUE(status.message().empty());
}

TEST(StatusTest, FromLegacyClassifiesKnownPrefixes) {
  EXPECT_EQ(Status::FromLegacy(false, "not found: snap-9").code(), ErrorCode::kNotFound);
  EXPECT_EQ(Status::FromLegacy(false, "unsupported: s3 disabled").code(), ErrorCode::kUnsupported);
  EXPECT_EQ(Status::FromLegacy(false, "io error: short read").code(), ErrorCode::kIo);
  EXPECT_EQ(Status::FromLegacy(false, "checksum mismatch: state.bin").code(), ErrorCode::kChecksum);
  EXPECT_EQ(Status::FromLegacy(false, "invalid argument: bad index").code(), ErrorCode::kInvalidArgument);
  EXPECT_EQ(Status::FromLegacy(false, "fenced: install failed").code(), ErrorCode::kFenced);
  EXPECT_EQ(Status::FromLegacy(false, "not leader: node 2").code(), ErrorCode::kNotLeader);
  EXPECT_EQ(Status::FromLegacy(false, "timeout: wait ack").code(), ErrorCode::kTimeout);
}

TEST(StatusTest, FromLegacyPreservesText) {
  const std::string text = "not found: snap-9";
  const auto status = Status::FromLegacy(false, text);
  EXPECT_EQ(status.message(), text);
}

TEST(StatusTest, FromLegacyUnknownPrefixIsInternal) {
  EXPECT_EQ(Status::FromLegacy(false, "something bad").code(), ErrorCode::kInternal);
}

TEST(StatusTest, FromLegacyEmptyErrorIsInternal) {
  const auto status = Status::FromLegacy(false, "");
  EXPECT_EQ(status.code(), ErrorCode::kInternal);
  EXPECT_FALSE(status.message().empty());
}

TEST(StatusTest, ToLegacySuccessDoesNotTouchError) {
  bool ok = false;
  std::string error = "stale";
  EXPECT_TRUE(Status::Ok().ToLegacy(&ok, &error));
  EXPECT_TRUE(ok);
  EXPECT_EQ(error, "stale");
}

TEST(StatusTest, ToLegacyFailureWritesMessage) {
  bool ok = true;
  std::string error;
  const auto status = Status::Error(ErrorCode::kChecksum, "checksum mismatch: state.bin");
  EXPECT_FALSE(status.ToLegacy(&ok, &error));
  EXPECT_FALSE(ok);
  EXPECT_EQ(error, status.message());
}

TEST(StatusTest, ToLegacyAllowsNullOutputs) {
  bool ok = false;
  EXPECT_TRUE(Status::Ok().ToLegacy(&ok, nullptr));
  EXPECT_TRUE(ok);
  EXPECT_TRUE(Status::Ok().ToLegacy(nullptr, nullptr));
  EXPECT_FALSE(Status::Error(ErrorCode::kInternal, "x").ToLegacy(nullptr, nullptr));
}

TEST(StatusTest, CopyAndMovePreserveValue) {
  const auto original = Status::Error(ErrorCode::kFenced, "fenced: install failed");
  auto copy = original;
  EXPECT_EQ(copy.code(), ErrorCode::kFenced);
  EXPECT_EQ(copy.message(), original.message());

  auto moved = std::move(copy);
  EXPECT_EQ(moved.code(), ErrorCode::kFenced);
  EXPECT_EQ(moved.message(), original.message());
}

TEST(StatusTest, LegacyRoundTripPreservesFailure) {
  bool ok = true;
  std::string error = "timeout: wait ack";
  const auto status = Status::FromLegacy(false, error);
  std::string round_trip;
  EXPECT_FALSE(status.ToLegacy(&ok, &round_trip));
  EXPECT_FALSE(ok);
  EXPECT_EQ(round_trip, error);
}

}  // namespace bustub::replication
