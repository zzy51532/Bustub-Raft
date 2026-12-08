//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// config.cpp
//
// Identification: src/common/config.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "common/config.h"

namespace bustub {

std::atomic<bool> enable_logging(false);

/** 表统计默认开启：优化器用它替代"按表名猜基数"。 */
std::atomic<bool> enable_statistics(true);

std::chrono::duration<int64_t> log_timeout = std::chrono::seconds(1);

std::chrono::milliseconds cycle_detection_interval = std::chrono::milliseconds(50);

std::atomic<bool> global_disable_execution_exception_print{false};

}  // namespace bustub
