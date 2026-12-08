//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// version.h
//
// Identification: src/include/replication/version.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#pragma once

namespace bustub::replication {

/** 语义化版本：部署/滚动升级/排障时先看这个。 */
inline constexpr const char *kReplicationVersion = "0.4.0";

/**
 * 线协议版本（帧头里的 version 字段会跟着这个走）。
 *
 * 4 = 分块快照（chunk 12/13）；3 = 对称 Raft + Propose；2 = 快照/压缩；1 = 基础复制。
 */
inline constexpr int kProtocolVersion = 4;

}  // namespace bustub::replication
