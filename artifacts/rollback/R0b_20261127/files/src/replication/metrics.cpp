//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// metrics.cpp
//
// Identification: src/replication/metrics.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/metrics.h"

#include <algorithm>
#include <sstream>

namespace bustub::replication {

namespace {

auto FormatLabels(const std::string &labels) -> std::string {
  if (labels.empty()) {
    return "";
  }
  return "{" + labels + "}";
}

auto FormatDouble(double value) -> std::string {
  std::ostringstream stream;
  stream.precision(9);
  stream << value;
  return stream.str();
}

}  // namespace

Histogram::Histogram(std::vector<double> buckets) : buckets_(std::move(buckets)) {
  std::sort(buckets_.begin(), buckets_.end());
  // 多一个桶放 "+Inf"（所有超过最大边界的观测）。
  bucket_counts_ = std::vector<std::atomic<std::uint64_t>>(buckets_.size() + 1);
  for (auto &counter : bucket_counts_) {
    counter.store(0, std::memory_order_relaxed);
  }
}

void Histogram::Observe(double value) {
  std::size_t index = buckets_.size();
  for (std::size_t i = 0; i < buckets_.size(); ++i) {
    if (value <= buckets_[i]) {
      index = i;
      break;
    }
  }
  bucket_counts_[index].fetch_add(1, std::memory_order_relaxed);
  count_.fetch_add(1, std::memory_order_relaxed);
  sum_micros_.fetch_add(static_cast<std::int64_t>(value * 1e6), std::memory_order_relaxed);
}

auto Histogram::BucketCount(std::size_t index) const -> std::uint64_t {
  return bucket_counts_[index].load(std::memory_order_relaxed);
}

auto Histogram::Sum() const -> double { return static_cast<double>(sum_micros_.load(std::memory_order_relaxed)) / 1e6; }

void MetricsRegistry::RegisterCounter(const std::string &name, const std::string &labels, const Counter *counter) {
  std::scoped_lock lock(latch_);
  entries_.push_back(Entry{name, labels, Entry::Kind::COUNTER, counter, nullptr, nullptr});
}

void MetricsRegistry::RegisterGauge(const std::string &name, const std::string &labels,
                                    std::function<double()> getter) {
  std::scoped_lock lock(latch_);
  entries_.push_back(Entry{name, labels, Entry::Kind::GAUGE, nullptr, std::move(getter), nullptr});
}

void MetricsRegistry::RegisterHistogram(const std::string &name, const std::string &labels,
                                        const Histogram *histogram) {
  std::scoped_lock lock(latch_);
  entries_.push_back(Entry{name, labels, Entry::Kind::HISTOGRAM, nullptr, nullptr, histogram});
}

auto MetricsRegistry::Render() const -> std::string {
  std::scoped_lock lock(latch_);
  std::ostringstream out;
  for (const auto &entry : entries_) {
    const auto labels = FormatLabels(entry.labels);
    switch (entry.kind) {
      case Entry::Kind::COUNTER:
        out << "# TYPE " << entry.name << " counter\n";
        out << entry.name << labels << " " << entry.counter->Value() << "\n";
        break;
      case Entry::Kind::GAUGE:
        out << "# TYPE " << entry.name << " gauge\n";
        out << entry.name << labels << " " << FormatDouble(entry.getter()) << "\n";
        break;
      case Entry::Kind::HISTOGRAM: {
        out << "# TYPE " << entry.name << " histogram\n";
        std::uint64_t cumulative = 0;
        for (std::size_t i = 0; i < entry.histogram->Buckets().size(); ++i) {
          cumulative += entry.histogram->BucketCount(i);
          out << entry.name << "_bucket{" << (entry.labels.empty() ? "" : entry.labels + ",") << "le=\""
              << FormatDouble(entry.histogram->Buckets()[i]) << "\"} " << cumulative << "\n";
        }
        cumulative += entry.histogram->BucketCount(entry.histogram->Buckets().size());
        out << entry.name << "_bucket{" << (entry.labels.empty() ? "" : entry.labels + ",") << "le=\"+Inf\"} "
            << cumulative << "\n";
        out << entry.name << "_sum" << labels << " " << FormatDouble(entry.histogram->Sum()) << "\n";
        out << entry.name << "_count" << labels << " " << entry.histogram->Count() << "\n";
        break;
      }
    }
  }
  return out.str();
}

}  // namespace bustub::replication
