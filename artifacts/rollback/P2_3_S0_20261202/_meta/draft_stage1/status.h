//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// status.h
//
// Identification: src/include/replication/status.h
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace bustub::replication {

/**
 * 统一错误码（P2-3 S0）。
 *
 * WHY: 现有接口大量使用 `bool + std::string *error`，错误分类只能靠文本前缀；
 *      新接口统一用 Status，旧接口通过 FromLegacy/ToLegacy 适配，文本逐字兼容。
 * CONTRACT: 成功路径不分配；错误消息只在 Error 时保存。
 */
enum class ErrorCode : std::uint8_t {
  kOk = 0,
  kUnsupported,
  kNotFound,
  kIo,
  kChecksum,
  kInvalidArgument,
  kConflict,
  kInternal,
};

/// 错误码的稳定短名，用于日志/测试；不参与 wire/disk 格式。
inline auto ErrorCodeName(ErrorCode code) -> std::string_view {
  switch (code) {
    case ErrorCode::kOk:
      return "ok";
    case ErrorCode::kUnsupported:
      return "unsupported";
    case ErrorCode::kNotFound:
      return "not-found";
    case ErrorCode::kIo:
      return "io";
    case ErrorCode::kChecksum:
      return "checksum";
    case ErrorCode::kInvalidArgument:
      return "invalid-argument";
    case ErrorCode::kConflict:
      return "conflict";
    case ErrorCode::kInternal:
      return "internal";
  }
  return "internal";
}

/**
 * 统一返回类型。
 *
 * WHY: 让“成功/失败 + 错误码 + 可读消息”成为一个值，调用方不再各自约定 bool 语义。
 * INVARIANT: `code_ == kOk` ⇔ `message_.empty()`；成功时不分配。
 */
class Status {
 public:
  Status() = default;

  static auto Ok() -> Status { return Status{}; }

  static auto Error(ErrorCode code, std::string message) -> Status { return Status(code, std::move(message)); }

  [[nodiscard]] auto ok() const -> bool { return code_ == ErrorCode::kOk; }
  [[nodiscard]] auto code() const -> ErrorCode { return code_; }
  [[nodiscard]] auto message() const -> const std::string & { return message_; }

  [[nodiscard]] auto ToString() const -> std::string {
    if (ok()) {
      return "ok";
    }
    return message_;
  }

 private:
  Status(ErrorCode code, std::string message) : code_(code), message_(std::move(message)) {}

  ErrorCode code_{ErrorCode::kOk};
  std::string message_;
};

namespace status_internal {

inline auto StartsWith(std::string_view text, std::string_view prefix) -> bool {
  return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

/// 按现有 ObjectStore/WAL 的文本前缀分类；未知前缀归 kInternal，文本保持原样。
inline auto Classify(std::string_view message) -> ErrorCode {
  if (StartsWith(message, "unsupported: ")) {
    return ErrorCode::kUnsupported;
  }
  if (StartsWith(message, "not found: ")) {
    return ErrorCode::kNotFound;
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
  if (StartsWith(message, "conflict: ")) {
    return ErrorCode::kConflict;
  }
  return ErrorCode::kInternal;
}

}  // namespace status_internal

/**
 * 旧接口 → Status。
 *
 * CONTRACT: `legacy_ok == true` 时返回 Ok 并忽略 error；
 *           false 时按 error 文本前缀分类；error 为空则返回 kInternal。
 *           不做文本改写，便于旧测试继续断言原文。
 */
inline auto StatusFromLegacy(bool legacy_ok, std::string *error) -> Status {
  if (legacy_ok) {
    return Status::Ok();
  }
  if (error == nullptr || error->empty()) {
    return Status::Error(ErrorCode::kInternal, "unknown error");
  }
  return Status::Error(status_internal::Classify(*error), *error);
}

/**
 * Status → 旧接口。
 *
 * CONTRACT: 成功时清空 *error 并返回 true；失败时把 message 原样写回并返回 false。
 *           error 可为 nullptr（只返回 bool）。
 */
inline auto StatusToLegacy(const Status &status, std::string *error) -> bool {
  if (status.ok()) {
    if (error != nullptr) {
      error->clear();
    }
    return true;
  }
  if (error != nullptr) {
    *error = status.message();
  }
  return false;
}

}  // namespace bustub::replication
