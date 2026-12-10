//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// metrics.h
//
// Identification: src/include/replication/metrics.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>  // NOLINT
#include <string>
#include <vector>

namespace bustub::replication {

/** 单调递增计数器。 */
class Counter {
 public:
  void Inc(std::uint64_t amount = 1) { value_.fetch_add(amount, std::memory_order_relaxed); }
  auto Value() const -> std::uint64_t { return value_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::uint64_t> value_{0};
};

/** 可增可减的瞬时值。 */
class Gauge {
 public:
  void Set(std::int64_t value) { value_.store(value, std::memory_order_relaxed); }
  void Inc(std::int64_t amount = 1) { value_.fetch_add(amount, std::memory_order_relaxed); }
  auto Value() const -> std::int64_t { return value_.load(std::memory_order_relaxed); }

 private:
  std::atomic<std::int64_t> value_{0};
};

/** 固定桶的直方图（Prometheus 语义：bucket 是累计值）。 */
class Histogram {
 public:
  /** 自定义桶边界；构造时排序，末尾另加一个 +Inf 桶承接溢出值。 */
  explicit Histogram(std::vector<double> buckets);
  /** 默认桶：1ms/5ms/10ms/50ms/100ms/500ms/1s/5s，覆盖 RPC/WAL 的常见量级。 */
  Histogram() : Histogram(std::vector<double>{0.001, 0.005, 0.01, 0.05, 0.1, 0.5, 1.0, 5.0}) {}

  /** 记一次观测：落到第一个 >= value 的桶并累加 count/sum；原子操作，可并发。 */
  void Observe(double value);
  auto Buckets() const -> const std::vector<double> & { return buckets_; }
  /** 第 index 个桶的原始计数（非累计）；index 不做检查，须 <= Buckets().size()。 */
  auto BucketCount(std::size_t index) const -> std::uint64_t;
  auto Count() const -> std::uint64_t { return count_.load(std::memory_order_relaxed); }
  /** 全部观测值之和；内部按微秒整数累加，读出时再折回原单位。 */
  auto Sum() const -> double;

 private:
  std::vector<double> buckets_;
  std::vector<std::atomic<std::uint64_t>> bucket_counts_;  // 非累计，渲染时累加
  std::atomic<std::uint64_t> count_{0};
  std::atomic<std::int64_t> sum_micros_{0};
};

/**
 * 指标注册表：只负责"登记 + 渲染成 Prometheus 文本"。
 * 指标对象的所有权在调用方（通常是 ReplicaServer / WalFile），注册表只存指针和取值函数。
 */
class MetricsRegistry {
 public:
  /** 登记计数器：只存指针、不接管所有权；同名重复登记会渲染出两条。 */
  void RegisterCounter(const std::string &name, const std::string &labels, const Counter *counter);
  /** 登记 Gauge：只存取值回调，Render 时才调用；回调需自行保证线程安全。 */
  void RegisterGauge(const std::string &name, const std::string &labels, std::function<double()> getter);
  /** 登记直方图：只存指针，对象须活到 Render() 之后。 */
  void RegisterHistogram(const std::string &name, const std::string &labels, const Histogram *histogram);

  /** 渲染成 Prometheus text exposition format。 */
  auto Render() const -> std::string;

 private:
  struct Entry {
    std::string name;
    std::string labels;
    enum class Kind { COUNTER, GAUGE, HISTOGRAM } kind;
    const Counter *counter{nullptr};
    std::function<double()> getter;
    const Histogram *histogram{nullptr};
  };

  mutable std::mutex latch_;
  std::vector<Entry> entries_;
};

}  // namespace bustub::replication
