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
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace bustub::replication {

/**
 * 单寄存器（single register）的线性一致性检查。
 *
 * 输入是一段历史：每个操作带"发起时间 start"和"返回时间 end"，
 * 以及写/读和值。算法就是 Wing & Gong 的回溯：
 *
 *   - 每次从"还没有被线性化、且 start <= 其余所有未完成操作的 end"的候选里挑一个；
 *   - 写操作把寄存器改成它写的值；读操作必须等于当前值；
 *   - 全部线性化成功 → 历史是线性的；所有分支都失败 → 不是。
 *
 * 复杂度最坏是指数级，所以限制历史上限（63 个操作，用位掩码记忆化）。
 * 对测试里的几十条历史足够；真要做长历史检查得换 porcupine 那类优化实现。
 */
struct LinearizabilityOp {
  enum class Kind { kWrite, kRead };

  Kind kind{Kind::kRead};
  std::string value;
  std::int64_t start_ms{0};
  std::int64_t end_ms{0};
};

namespace detail {

struct LinearizabilitySolver {
  std::vector<LinearizabilityOp> ops;  // 按 start 排序
  std::uint64_t full_mask{0};
  std::string initial_value;
  std::unordered_set<std::string> dead;

  auto Key(std::uint64_t mask, const std::string &value) const -> std::string {
    std::string key;
    key.resize(sizeof(mask));
    for (std::size_t i = 0; i < sizeof(mask); i++) {
      key[i] = static_cast<char>((mask >> (i * 8)) & 0xFFU);
    }
    key += '\x1f';
    key += value;
    return key;
  }

  auto Dfs(std::uint64_t mask, const std::string &value) -> bool {
    if (mask == full_mask) {
      return true;
    }
    const auto memo_key = Key(mask, value);
    if (dead.find(memo_key) != dead.end()) {
      return false;
    }
    // 候选：start 不晚于"所有未完成操作里最早的 end"。
    std::int64_t min_end = INT64_MAX;
    for (std::size_t i = 0; i < ops.size(); i++) {
      if ((mask & (1ULL << i)) == 0) {
        min_end = std::min(min_end, ops[i].end_ms);
      }
    }
    for (std::size_t i = 0; i < ops.size(); i++) {
      if ((mask & (1ULL << i)) != 0 || ops[i].start_ms > min_end) {
        continue;
      }
      const auto &op = ops[i];
      if (op.kind == LinearizabilityOp::Kind::kRead) {
        if (op.value != value) {
          continue;  // 这一步读不到这个值
        }
        if (Dfs(mask | (1ULL << i), value)) {
          return true;
        }
      } else if (Dfs(mask | (1ULL << i), op.value)) {
        return true;
      }
    }
    dead.insert(memo_key);
    return false;
  }
};

}  // namespace detail

/**
 * 检查历史是否线性一致；`reason` 在失败时给出人话原因。
 * `initial_value` 是历史开始前的寄存器值（默认空串）。
 */
inline auto CheckLinearizable(const std::vector<LinearizabilityOp> &history, std::string *reason,
                              const std::string &initial_value = "") -> bool {
  if (history.size() > 63) {
    if (reason != nullptr) {
      *reason = "history too large for this checker (max 63 ops)";
    }
    return false;
  }
  for (const auto &op : history) {
    if (op.end_ms < op.start_ms) {
      if (reason != nullptr) {
        *reason = "operation ends before it starts";
      }
      return false;
    }
  }
  if (history.empty()) {
    return true;
  }
  detail::LinearizabilitySolver solver;
  solver.ops = history;
  std::sort(solver.ops.begin(), solver.ops.end(),
            [](const LinearizabilityOp &a, const LinearizabilityOp &b) { return a.start_ms < b.start_ms; });
  solver.full_mask = (1ULL << solver.ops.size()) - 1ULL;
  solver.initial_value = initial_value;
  if (solver.Dfs(0, initial_value)) {
    return true;
  }
  if (reason != nullptr) {
    *reason = "no sequential ordering of the history matches the observed reads";
  }
  return false;
}

}  // namespace bustub::replication
