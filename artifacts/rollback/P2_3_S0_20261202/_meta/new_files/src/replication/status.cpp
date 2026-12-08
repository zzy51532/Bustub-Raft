//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// status.cpp
//
// Identification: src/replication/status.cpp
//
//===----------------------------------------------------------------------===//

#include "replication/status.h"

#include <string_view>
#include <utility>

namespace bustub::replication {

namespace {

auto StartsWith(std::string_view text, std::string_view prefix) -> bool {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix.data(), prefix.size()) == 0;
}

/// 按现有 ObjectStore/WAL 的文本前缀分类；未知前缀归 kInternal，文本保持原样。
auto Classify(std::string_view message) -> ErrorCode {
  if (StartsWith(message, "not found: ")) {
    return ErrorCode::kNotFound;
  }
  if (StartsWith(message, "unsupported: ")) {
    return ErrorCode::kUnsupported;
  }
  if (StartsWith(message, "io error: ")) {
    return ErrorCode::kIo;
  }
  if (StartsWith(message, "checksum mismatch: ")) {
    return ErrorCode::kChecksum;
  }
  if (StartsWith(message, "invalid argument: ")) {
    return ErrorCode::kInvalidArgument;
  }
  if (StartsWith(message, "fenced: ")) {
    return ErrorCode::kFenced;
  }
  if (StartsWith(message, "not leader: ")) {
    return ErrorCode::kNotLeader;
  }
  if (StartsWith(message, "timeout: ")) {
    return ErrorCode::kTimeout;
  }
  return ErrorCode::kInternal;
}

}  // namespace

auto ErrorCodeName(ErrorCode code) -> const char * {
  switch (code) {
    case ErrorCode::kOk:
      return "ok";
    case ErrorCode::kNotFound:
      return "not_found";
    case ErrorCode::kUnsupported:
      return "unsupported";
    case ErrorCode::kIo:
      return "io";
    case ErrorCode::kChecksum:
      return "checksum";
    case ErrorCode::kInvalidArgument:
      return "invalid_argument";
    case ErrorCode::kFenced:
      return "fenced";
    case ErrorCode::kNotLeader:
      return "not_leader";
    case ErrorCode::kTimeout:
      return "timeout";
    case ErrorCode::kInternal:
      return "internal";
  }
  return "internal";
}

auto Status::Error(ErrorCode code, std::string message) -> Status { return Status(code, std::move(message)); }

auto Status::FromLegacy(bool ok, std::string error) -> Status {
  if (ok) {
    return Status::Ok();
  }
  if (error.empty()) {
    return Status::Error(ErrorCode::kInternal, "unknown error");
  }
  const auto code = Classify(error);
  return Status::Error(code, std::move(error));
}

auto Status::ToLegacy(bool *ok, std::string *error) const -> bool {
  if (ok != nullptr) {
    *ok = this->ok();
  }
  if (!this->ok() && error != nullptr) {
    *error = message_;
  }
  return this->ok();
}

}  // namespace bustub::replication
