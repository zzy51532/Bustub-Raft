//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// state_machine.h
//
// Identification: src/include/replication/state_machine.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "replication/wal_entry.h"

namespace bustub::replication {

/**
 * 状态机接口：Raft 只负责"按顺序交付已提交的日志"，状态怎么变是它的事。
 *
 * 三条约束（缺一条快照就是错的）：
 *   1. `Apply` 必须**确定性**：同样的日志序列，任何副本得到同样的状态；
 *   2. `Serialize` 必须包含"重放到某个下标之后的全部状态"，不能只存增量；
 *   3. `Restore` 之后必须能从 `last_included_index + 1` 继续 `Apply`。
 *
 * 当前仓库里有两个实现：
 *   - `LogPrefixStateMachine`：状态 = 日志前缀本身（历史行为，快照大小随日志增长）；
 *   - `KvStateMachine`：状态 = 一个 KV map（快照大小只和 key 数有关），
 *     用来证明"快照不再等于日志"——这是 P3 真正想拿到的东西。
 */
class StateMachine {
 public:
  virtual ~StateMachine() = default;

  /** 应用一条已提交的日志（必须幂等边界清晰：同一条只交付一次由调用方保证）。 */
  virtual void Apply(const WalEntry &entry) = 0;

  /** 把当前状态序列化进 `state`（覆盖写）。 */
  virtual auto Serialize(std::vector<char> *state) -> bool = 0;

  /** 用快照内容替换当前状态。 */
  virtual auto Restore(const char *data, std::size_t size) -> bool = 0;

  /** 可选：把状态流式写到文件，避免大状态整份进内存。默认不支持。 */
  virtual auto SerializeToFile(const std::string &path) -> bool {
    (void)path;
    return false;
  }

  /** 可选：从文件流式恢复状态。默认不支持。 */
  virtual auto RestoreFromFile(const std::string &path) -> bool {
    (void)path;
    return false;
  }

  /** 丢掉全部状态（安装快照前调用）。 */
  virtual void Reset() = 0;

  /**
   * 只读查询（线性一致性测试/客户端读用）。
   *
   * 语义约定：调用方保证"已经等到 last_applied >= 读点"，状态机只负责
   * 在**当前状态**上回答，不做任何等待。默认实现表示"不支持读"。
   */
  virtual auto Query(const std::string &key, std::string *value) -> bool {
    (void)key;
    (void)value;
    return false;
  }
};

namespace detail {

inline void SmPutU32(std::vector<char> *out, uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

inline void SmPutU64(std::vector<char> *out, uint64_t value) {
  for (int shift = 0; shift < 64; shift += 8) {
    out->push_back(static_cast<char>((value >> shift) & 0xFFU));
  }
}

inline auto SmGetU32(const char *data, std::size_t size, std::size_t *offset, uint32_t *value) -> bool {
  /** 剩余不足 4 字节即失败：返回 false，且不写 *value、不推进 *offset。 */
  if (*offset + 4 > size) {
    return false;
  }
  uint32_t result = 0;
  for (int shift = 0; shift < 32; shift += 8) {
    result |= static_cast<uint32_t>(static_cast<uint8_t>(data[*offset + static_cast<std::size_t>(shift / 8)])) << shift;
  }
  *offset += 4;
  *value = result;
  return true;
}

inline auto SmGetU64(const char *data, std::size_t size, std::size_t *offset, uint64_t *value) -> bool {
  /** 剩余不足 8 字节即失败：返回 false，且不写 *value、不推进 *offset。 */
  if (*offset + 8 > size) {
    return false;
  }
  uint64_t result = 0;
  for (int shift = 0; shift < 64; shift += 8) {
    result |= static_cast<uint64_t>(static_cast<uint8_t>(data[*offset + static_cast<std::size_t>(shift / 8)])) << shift;
  }
  *offset += 8;
  *value = result;
  return true;
}

}  // namespace detail

/**
 * 历史行为的等价实现：状态 = 已提交日志前缀。
 *
 * 序列化格式：count(4) + count × { term(4) | lsn(8) | len(4) | payload(len) }。
 * 大小是 O(日志)，所以它只能证明"快照链路能用"，不能证明"压缩有效"。
 */
class LogPrefixStateMachine final : public StateMachine {
 public:
  void Apply(const WalEntry &entry) override { entries_.push_back(entry); }

  auto Serialize(std::vector<char> *state) -> bool override {
    state->clear();
    detail::SmPutU32(state, static_cast<uint32_t>(entries_.size()));
    for (const auto &entry : entries_) {
      detail::SmPutU32(state, static_cast<uint32_t>(entry.term));
      detail::SmPutU64(state, static_cast<uint64_t>(entry.lsn));
      detail::SmPutU32(state, static_cast<uint32_t>(entry.payload.size()));
      state->insert(state->end(), entry.payload.begin(), entry.payload.end());
    }
    return true;
  }

  auto Restore(const char *data, std::size_t size) -> bool override {
    std::size_t offset = 0;
    uint32_t count = 0;
    if (!detail::SmGetU32(data, size, &offset, &count)) {
      return false;
    }
    std::vector<WalEntry> restored;
    restored.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
      WalEntry entry;
      uint32_t term = 0;
      uint64_t lsn = 0;
      uint32_t length = 0;
      if (!detail::SmGetU32(data, size, &offset, &term) || !detail::SmGetU64(data, size, &offset, &lsn) ||
          !detail::SmGetU32(data, size, &offset, &length) || offset + length > size) {
        return false;
      }
      entry.term = static_cast<int>(term);
      entry.lsn = static_cast<lsn_t>(lsn);
      entry.payload.assign(data + offset, length);
      offset += length;
      restored.push_back(std::move(entry));
    }
    entries_ = std::move(restored);
    return true;
  }

  void Reset() override { entries_.clear(); }

  auto Entries() const -> const std::vector<WalEntry> & { return entries_; }
  auto Size() const -> std::size_t { return entries_.size(); }

 private:
  std::vector<WalEntry> entries_;
};

/**
 * 一个真正"有状态"的状态机：payload 是 `k=v`（写入）或 `-k`（删除）。
 *
 * 它存在的意义：1000 条日志可以只对应 3 个 key，快照大小由状态决定、不由日志长度决定。
 * 序列化时按 key 排序，保证同一个状态产生**字节相同**的快照（可用来做校验/去重）。
 */
class KvStateMachine final : public StateMachine {
 public:
  void Apply(const WalEntry &entry) override {
    const auto &payload = entry.payload;
    if (payload.empty()) {
      return;
    }
    if (payload[0] == '-') {
      data_.erase(payload.substr(1));
      return;
    }
    const auto equals = payload.find('=');
    if (equals == std::string::npos) {
      data_[payload] = "";
      return;
    }
    data_[payload.substr(0, equals)] = payload.substr(equals + 1);
  }

  auto Serialize(std::vector<char> *state) -> bool override {
    state->clear();
    detail::SmPutU32(state, static_cast<uint32_t>(data_.size()));
    for (const auto &[key, value] : data_) {  // std::map 有序 → 快照字节稳定
      detail::SmPutU32(state, static_cast<uint32_t>(key.size()));
      state->insert(state->end(), key.begin(), key.end());
      detail::SmPutU32(state, static_cast<uint32_t>(value.size()));
      state->insert(state->end(), value.begin(), value.end());
    }
    return true;
  }

  auto Restore(const char *data, std::size_t size) -> bool override {
    std::size_t offset = 0;
    uint32_t count = 0;
    if (!detail::SmGetU32(data, size, &offset, &count)) {
      return false;
    }
    std::map<std::string, std::string> restored;
    for (uint32_t i = 0; i < count; i++) {
      uint32_t key_length = 0;
      uint32_t value_length = 0;
      if (!detail::SmGetU32(data, size, &offset, &key_length) || offset + key_length > size) {
        return false;
      }
      std::string key{data + offset, key_length};
      offset += key_length;
      if (!detail::SmGetU32(data, size, &offset, &value_length) || offset + value_length > size) {
        return false;
      }
      std::string value{data + offset, value_length};
      offset += value_length;
      restored[key] = std::move(value);
    }
    data_ = std::move(restored);
    return true;
  }

  void Reset() override { data_.clear(); }

  auto Query(const std::string &key, std::string *value) -> bool override {
    const auto it = data_.find(key);
    if (it == data_.end()) {
      if (value != nullptr) {
        value->clear();
      }
      return false;
    }
    if (value != nullptr) {
      *value = it->second;
    }
    return true;
  }

  auto Get(const std::string &key) const -> std::string {
    const auto it = data_.find(key);
    return it == data_.end() ? std::string{} : it->second;
  }
  auto Has(const std::string &key) const -> bool { return data_.find(key) != data_.end(); }
  auto Size() const -> std::size_t { return data_.size(); }
  auto Data() const -> const std::map<std::string, std::string> & { return data_; }

 private:
  std::map<std::string, std::string> data_;
};

}  // namespace bustub::replication
