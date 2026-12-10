//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// fault_injection.h
//
// Identification: src/include/replication/fault_injection.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "replication/wal_storage.h"

namespace bustub::replication {

/**
 * 故障计划：按"第几次调用"注入失败。
 *
 * 为什么按次数而不是概率：测试要可复现。概率注入适合 soak，但断言只能写成
 * "要么成功要么失败"；按次数可以把"第 3 次 append 失败"钉死。
 */
struct FaultPlan {
  int fail_append_at{0};          // 第 N 次 AppendBatch 失败（0 = 不注入）
  int fail_recover_at{0};         // 第 N 次 Recover 失败
  int fail_reset_at{0};           // 第 N 次 Reset 失败
  int fail_rewind_at{0};          // 第 N 次 RewindTo 失败
  int crash_before_append_at{0};  // 第 N 次 append 之前直接 _exit（需要 POSIX fork 才有意义）
  int crash_after_append_at{0};   // 第 N 次 append（含 fsync）之后直接 _exit
};

/**
 * `WalStorage` 的故障注入装饰器：除了计划里的失败点，其余行为完全透传。
 *
 * 用它来验证"失败路径"本身：
 *   - append 失败 → 上层不能回 success，也不能假装 persisted；
 *   - recover 失败 → 进程必须拒绝启动，而不是带着残缺日志对外服务；
 *   - reset/rewind 失败 → 快照安装/冲突回退不能半途而废。
 *
 * 崩溃点（crash_before/after_append）只在 fork 出来的子进程里用：
 * 直接 `_exit` 跳过所有析构，模拟掉电/被杀。
 */
class FaultyWalStorage : public WalStorage {
 public:
  /** 包装真实存储，按 FaultPlan 注入失败；构造不做 IO，未命中的调用全部透传。 */
  FaultyWalStorage(WalStorage *inner, FaultPlan plan) : inner_(inner), plan_(plan) {}

  auto Append(const WalEntry &entry, std::string *error) -> bool override;
  auto AppendBatch(const std::vector<WalEntry> &entries, std::string *error) -> bool override;
  auto Recover(std::vector<WalEntry> *entries, std::string *error) -> bool override;
  auto RewindTo(std::size_t records, std::string *error) -> bool override;
  auto Reset(std::string *error) -> bool override;

  auto SizeBytes() const -> std::uint64_t override { return inner_->SizeBytes(); }
  auto RecordCount() const -> std::size_t override { return inner_->RecordCount(); }
  auto FsyncCount() const -> std::uint64_t override { return inner_->FsyncCount(); }
  void SetBaseIndex(int index) override { inner_->SetBaseIndex(index); }
  auto BaseIndex() const -> int override { return inner_->BaseIndex(); }
  auto TruncateBefore(int index, std::string *error) -> bool override { return inner_->TruncateBefore(index, error); }

  auto AppendCalls() const -> int { return append_calls_; }
  auto RecoverCalls() const -> int { return recover_calls_; }
  auto InjectedFailures() const -> int { return injected_failures_; }

 private:
  WalStorage *inner_;
  FaultPlan plan_;
  int append_calls_{0};
  int recover_calls_{0};
  int reset_calls_{0};
  int rewind_calls_{0};
  int injected_failures_{0};
};

}  // namespace bustub::replication
