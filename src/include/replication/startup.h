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
 *
 * Phase 5 起它是 `ReplicaConfig` 的**唯一校验入口**：`replicationd --check-config`
 * 与 `ReplicaBuilder::Build()` 都调用同一个 `ValidateConfig`（fail-fast）。
 * `errors` 非空 = 拒绝启动；`warnings` = 只记录、不阻塞（两者分开便于工具层决定退出码）。
 */
struct ConfigCheck {
  std::vector<std::string> errors;
  std::vector<std::string> warnings;

  auto Ok() const -> bool { return errors.empty(); }
};

/**
 * 校验配置；会创建并探测目录可写性（不启动任何服务）。
 *
 * 覆盖：身份/端口、peers + peer_hosts 下标一致性、bind/metrics 地址、SQL db 路径、
 * 持久化/快照/归档目录可写性、wal chunk 与快照 chunk 的边界、心跳/选举/lease 安全边界、
 * 对象存储配置（Phase 6：`object_store_uri` 只校验 URI 格式、`archive_prefix` 只校验
 * key 前缀格式；不探测目录、不做网络 IO）。错误/警告规则见 doc22 §3.4。
 */
auto ValidateConfig(const ReplicaConfig &config) -> ConfigCheck;

/** 目录可写探测：创建、写一个探针文件、删除；返回 false 时填 error。 */
auto ProbeWritableDirectory(const std::string &path, std::string *error) -> bool;

/** 把校验结果渲染成一行一条，方便日志/systemd 收集。 */
auto FormatConfigCheck(const ConfigCheck &check) -> std::string;

}  // namespace bustub::replication
