//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_server_internal.h
//
// Identification: src/replication/replica_server_internal.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// ReplicaServer 服务端的内部共享声明层。
//
// 只放跨 TU 共用的一个符号：线程归属标记 `tls_server_thread`。
// replica_server.cpp / replica_server_serve.cpp 两个 TU 必须共享同一份变量，故用
// C++17 `inline thread_local` 定义在本头；两个 TU 各自
// `using tcp_internal::tls_server_thread;`，调用点不变。
//
// 本头只做前向声明（不 include tcp_transport.h），避免扩大所有包含者的编译面。
// 内部层：不属于公开兼容 API。
//
//===----------------------------------------------------------------------===//

#pragma once

namespace bustub::replication {

class ReplicaServer;

namespace tcp_internal {

/**
 * 线程归属标记。
 *
 * 在 ServeLoop / ServeConnection（worker）/ RaftLoop 入口置为所属 ReplicaServer。
 * Stop/StopRaft/Shutdown/StartRaft 先检查它：若调用线程就是本 server 的后台线程，
 * 记录 kError 后拒绝执行——否则 join 自己 = 永久挂起。
 * 用 thread_local 而不是比较 std::thread::id，是为了避免与 Start()/Stop() 并发时
 * 读 std::thread 对象的 data race（那些路径本身也在 lifecycle_latch_ 外读取）。
 */
inline thread_local const ReplicaServer *tls_server_thread = nullptr;

}  // namespace tcp_internal

}  // namespace bustub::replication
