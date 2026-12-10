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
#include <utility>

namespace bustub::replication {

/**
 * 稳定错误分类（日志/指标/告警用；不要按 message 文本分支）。
 *
 * WHY: 现有接口大量使用 `bool + std::string *error`，错误分类只能靠文本前缀；
 *      Status 把“成功/失败 + 分类 + 消息”收敛成一个值，旧接口通过 FromLegacy/ToLegacy 适配。
 */
enum class ErrorCode : std::uint8_t {
  kOk = 0,
  kNotFound,         // 对象/文件/快照代不存在
  kUnsupported,      // 本 build/后端不支持
  kIo,               // 读写/持久化失败
  kChecksum,         // size/CRC/manifest 校验失败
  kInvalidArgument,  // 参数/配置/URI/key 非法
  kFenced,           // 进入 FENCE 终态（必须重启）
  kNotLeader,        // 需 leader 的路径被非 leader 调用
  kTimeout,          // 等待/重试超时
  kInternal,         // 不变量破坏/兜底
};

/** 稳定短名：ok / not_found / io / ...；不参与 wire/disk 格式。 */
auto ErrorCodeName(ErrorCode code) -> const char *;

/**
 * 操作结果：成功 / 分类 / 人类可读消息。
 *
 * CONTRACT: 不抛异常；成功路径 message 为空（SSO 不分配）；message 与旧
 *           `std::string *error` 文本逐字兼容，迁移期日志/测试断言不受影响。
 */
class Status {
 public:
  Status() = default;  // kOk

  static auto Ok() -> Status { return Status{}; }

  /** 构造失败结果：分类与消息原样保存，不校验 message 是否为空。 */
  static auto Error(ErrorCode code, std::string message) -> Status;

  /** 旧接口适配：ok=true → Ok；否则按文本前缀归类（沿用 ObjectStoreError 的前缀）。 */
  static auto FromLegacy(bool ok, std::string error) -> Status;

  [[nodiscard]] auto ok() const -> bool { return code_ == ErrorCode::kOk; }
  [[nodiscard]] auto code() const -> ErrorCode { return code_; }
  [[nodiscard]] auto message() const -> const std::string & { return message_; }

  /**
   * 旧接口适配：回填 ok；失败时把 message 原样写入 error（可为 nullptr）。
   * CONTRACT: 成功时不碰 error，保持旧接口“成功不写 error”的行为。
   */
  auto ToLegacy(bool *ok, std::string *error) const -> bool;

 private:
  Status(ErrorCode code, std::string message) : code_(code), message_(std::move(message)) {}

  ErrorCode code_{ErrorCode::kOk};
  std::string message_;
};

inline auto IsOk(const Status &status) -> bool { return status.ok(); }

}  // namespace bustub::replication
