//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// startup.h
//
// Identification: src/include/replication/startup.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

#include <string>
#include <vector>

#include "replication/config.h"

namespace bustub::replication {

/**
 * 启动校验：把"配置/目录/端口"这类一启动就能发现的问题挡在 `Start()` 之前。
 *
 * 为什么单独抽出来：systemd/K8s 的 `ExecStartPre`/initContainer 需要一种
 * "只校验、不服务"的模式（`replicationd --check-config`），否则配错目录要等到
 * 第一次写盘才发现，而那时候可能已经对外 ACK 过了。
 */
struct ConfigCheck {
  std::vector<std::string> errors;
  std::vector<std::string> warnings;

  auto Ok() const -> bool { return errors.empty(); }
};

/** 校验配置；会创建并探测目录可写性（不启动任何服务）。 */
auto ValidateConfig(const ReplicaConfig &config) -> ConfigCheck;

/** 目录可写探测：创建、写一个探针文件、删除；返回 false 时填 error。 */
auto ProbeWritableDirectory(const std::string &path, std::string *error) -> bool;

/** 把校验结果渲染成一行一条，方便日志/systemd 收集。 */
auto FormatConfigCheck(const ConfigCheck &check) -> std::string;

}  // namespace bustub::replication
