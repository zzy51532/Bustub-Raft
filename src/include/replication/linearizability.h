//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// linearizability.h
//
// Identification: src/include/replication/linearizability.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace bustub::replication {

/**
 * 单寄存器（single register）的线性一致性检查。
 *
 * 输入是一段历史：每个操作带"发起时间 start"和"返回时间 end"、写/读、值以及
 * 可选的完成状态（默认 kOk）：
 *   - kOk：操作确定发生，必须全部线性化（写改寄存器，读必须等于当时寄存器值）；
 *   - kFailed：操作确定未生效（如明确被服务端拒绝），检查时跳过；
 *   - kUnknown：写可能生效也可能没生效（超时/连接错误），回溯时同时尝试
 *     "生效"和"跳过"两条分支；未知读没有观察到任何值，不进入有效历史。
 *
 * 算法就是 Wing & Gong 的回溯：
 *   - 每次从"还没有被线性化、且 start <= 其余所有未完成操作的 end"的候选里挑一个；
 *   - 写操作把寄存器改成它写的值；读操作必须等于当前值；
 *   - 未知写还可以选择"未生效"：只标记已处理、不改寄存器；
 *   - 全部线性化成功 → 历史是线性的；所有分支都失败 → 不是。
 *
 * 复杂度最坏是指数级，所以限制历史上限（256 个操作，位掩码 + 记忆化）。
 * 对测试里的几十到上百条历史足够；真要做更长历史的检查得换 porcupine 那类优化实现。
 */
struct LinearizabilityOp {
  enum class Kind { kWrite, kRead };
  enum class Status { kOk, kFailed, kUnknown };

  Kind kind{Kind::kRead};
  std::string value;
  std::int64_t start_ms{0};
  std::int64_t end_ms{0};
  Status status{Status::kOk};
};

namespace detail {

/** 检查器容量上限（输入历史的总操作数，含 failed/unknown）。 */
inline constexpr std::size_t kMaxLinearizabilityOps = 256;
inline constexpr std::size_t kMaskWords = (kMaxLinearizabilityOps + 63) / 64;

/** 固定 256 位的操作集合掩码（旧实现用单个 uint64_t，只能放 63 个操作）。 */
struct LinearizabilityMask {
  std::array<std::uint64_t, kMaskWords> words{};

  auto Test(std::size_t i) const -> bool { return (words[i / 64] & (1ULL << (i % 64))) != 0; }
  void Set(std::size_t i) { words[i / 64] |= (1ULL << (i % 64)); }

  auto Full(std::size_t count) const -> bool {
    const std::size_t whole = count / 64;
    for (std::size_t w = 0; w < whole; w++) {
      if (words[w] != ~0ULL) {
        return false;
      }
    }
    if (count % 64 == 0) {
      return true;
    }
    const std::uint64_t tail = (1ULL << (count % 64)) - 1ULL;
    return words[whole] == tail;
  }

  auto Key() const -> std::string {
    std::string key;
    key.resize(sizeof(words));
    for (std::size_t i = 0; i < sizeof(words); i++) {
      key[i] = static_cast<char>(words[i / 8] >> ((i % 8) * 8));
    }
    return key;
  }
};

struct LinearizabilitySolver {
  std::vector<LinearizabilityOp> ops;  // 已过滤（去掉 failed/未知读）、按 start 排序
  std::size_t op_count{0};
  std::unordered_set<std::string> dead;

  auto MinEnd(const LinearizabilityMask &mask) const -> std::int64_t {
    std::int64_t min_end = INT64_MAX;
    for (std::size_t i = 0; i < op_count; i++) {
      if (!mask.Test(i)) {
        min_end = std::min(min_end, ops[i].end_ms);
      }
    }
    return min_end;
  }

  auto Eligible(const LinearizabilityMask &mask, std::size_t i, std::int64_t min_end) const -> bool {
    return !mask.Test(i) && ops[i].start_ms <= min_end;
  }

  /**
   * 候选分支：读要求当前值等于观察值；确定写必须生效；未知写可生效也可跳过。
   * 与 Dfs 分开保持函数嵌套不超过 3 层。
   */
  auto TryCandidates(const LinearizabilityMask &mask, const std::string &value, std::int64_t min_end) -> bool {
    for (std::size_t i = 0; i < op_count; i++) {
      if (!Eligible(mask, i, min_end)) {
        continue;
      }
      const auto &op = ops[i];
      LinearizabilityMask next = mask;
      next.Set(i);
      if (op.kind == LinearizabilityOp::Kind::kRead) {
        if (op.value == value && Dfs(next, value)) {
          return true;
        }
        continue;
      }
      if (op.status == LinearizabilityOp::Status::kUnknown && Dfs(next, value)) {
        return true;  // 未知写：可能根本没生效
      }
      if (Dfs(next, op.value)) {
        return true;
      }
    }
    return false;
  }

  auto Dfs(const LinearizabilityMask &mask, const std::string &value) -> bool {
    if (mask.Full(op_count)) {
      return true;
    }
    std::string key = mask.Key();
    key += '\x1f';
    key += value;
    if (dead.find(key) != dead.end()) {
      return false;
    }
    if (TryCandidates(mask, value, MinEnd(mask))) {
      return true;
    }
    dead.insert(std::move(key));
    return false;
  }
};

}  // namespace detail

/**
 * 检查历史是否线性一致；`reason` 在失败时给出人话原因。
 * `initial_value` 是历史开始前的寄存器值（默认空串）。
 *
 * 先拒绝超过 256 条或 end<start 的非法输入（写 reason 并返回 false），
 * 再丢掉 kFailed 与未知读，对剩下的操作跑回溯搜索。
 */
inline auto CheckLinearizable(const std::vector<LinearizabilityOp> &history, std::string *reason,
                              const std::string &initial_value = "") -> bool {
  if (history.size() > detail::kMaxLinearizabilityOps) {
    if (reason != nullptr) {
      *reason = "history too large for this checker (max 256 ops)";
    }
    return false;
  }
  std::vector<LinearizabilityOp> effective;
  effective.reserve(history.size());
  for (const auto &op : history) {
    if (op.end_ms < op.start_ms) {
      if (reason != nullptr) {
        *reason = "operation ends before it starts";
      }
      return false;
    }
    if (op.status == LinearizabilityOp::Status::kFailed) {
      continue;  // 确定未生效
    }
    if (op.kind == LinearizabilityOp::Kind::kRead && op.status == LinearizabilityOp::Status::kUnknown) {
      continue;  // 未知读没有观察值，不形成历史约束
    }
    effective.push_back(op);
  }
  if (effective.empty()) {
    return true;
  }
  std::sort(effective.begin(), effective.end(),
            [](const LinearizabilityOp &a, const LinearizabilityOp &b) { return a.start_ms < b.start_ms; });
  detail::LinearizabilitySolver solver;
  solver.ops = std::move(effective);
  solver.op_count = solver.ops.size();
  if (solver.Dfs(detail::LinearizabilityMask{}, initial_value)) {
    return true;
  }
  if (reason != nullptr) {
    *reason = "no sequential ordering of the history matches the observed reads";
  }
  return false;
}

}  // namespace bustub::replication
