//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_server.h
//
// Identification: src/include/replication/sql_ingress_server.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// 可选的“事件驱动 SQL 入口”（默认关闭；ReplicaServer 的 sql_ingress_port > 0 才启用）。
// 单个 Linux epoll reactor 独占连接/缓冲/截止时间，SqlHandler 在有界 ThreadPool 执行；
// 只接收 SQL 客户端帧，Raft 对端/管理 RPC 仍走主端口。
// 约束：每连接最多一个在途 SQL；仅 Linux epoll；Start 失败不留线程/fd；Stop 可从外部线程
// 重复调用并等待运行中 handler；计数只统计本入口。
// 完整协议、认证/版本、背压、超时、生命周期与指标口径见
// docs/SQL事件驱动入口协议与边界.md。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "replication/client_messages.h"

namespace bustub::replication {

struct SqlIngressServerImpl;

/**
 * SqlIngressServer 的可选参数（构造时拷贝并夹取到安全区间）。
 *
 *   - worker_threads      ∈ [1, 64]（默认 4）
 *   - max_pending_tasks   >= 1（默认 128；只限制未开始的排队任务，正在执行的不计）
 *   - max_connections     >= 1（默认 128；超出的新连接按 kBusy 背压拒绝）
 *   - read_timeout_ms     ∈ [1 ms, 24 h]（默认 3000）
 *   - write_timeout_ms    ∈ [1 ms, 24 h]（默认 3000）
 *   - bind_address        默认 "127.0.0.1"；空或 "0.0.0.0" 监听所有 IPv4 地址；否则必须是 IPv4 字面量
 */
struct SqlIngressOptions {
  std::string bind_address{"127.0.0.1"};
  std::size_t worker_threads{4};
  std::size_t max_pending_tasks{128};
  std::size_t max_connections{128};
  int read_timeout_ms{3000};
  int write_timeout_ms{3000};
};

/**
 * 独立的事件驱动 SQL 入口（只服务 SQL 客户端协议；单 reactor + 有界工作池）。
 *
 * 典型用法由 ReplicaServer 在 Start() 中按 sql_ingress_port 创建并启动；也可单独构造用于
 * 测试。handler 对所有 SQL 请求的返回值按约定填 protocol_version（由本入口按连接协商版本
 * 覆写），并保持 HandleSql 的语义（leader/follower、term、错误文案等）。
 */
class SqlIngressServer {
 public:
  using SqlHandler = std::function<SqlReply(const SqlRequest &)>;

  /**
   * 只记录配置与 handler，不建 socket/epoll/线程；真正 bind/listen/启动在 Start()。
   * port 必须在 1..65535；handler 为空时运行时按异常处理（回 handler error）。
   * auth_token 非空时要求每条连接先发 kAuth（与主监听路径一致）。
   */
  SqlIngressServer(int port, SqlHandler handler, std::string auth_token = {}, SqlIngressOptions options = {});
  /** 等价于 Stop()：join reactor/pool、关闭 listener 与全部连接。 */
  ~SqlIngressServer();

  SqlIngressServer(const SqlIngressServer &) = delete;
  auto operator=(const SqlIngressServer &) -> SqlIngressServer & = delete;
  SqlIngressServer(SqlIngressServer &&) = delete;
  auto operator=(SqlIngressServer &&) -> SqlIngressServer & = delete;

  /**
   * 绑定端口并启动（仅 Linux）：epoll 实例 + eventfd + 非阻塞 listener + 有界 ThreadPool +
   * reactor 线程。失败返回 false 并写 error（含绑定失败/地址非法/端口非法/非 Linux/无法建线程），
   * 且不残留线程或 fd。已运行时再次 Start 返回 false（"already running"）。
   */
  auto Start(std::string *error) -> bool;

  /**
   * 停止并回收：可重复/外部线程调用；等待正在执行的 handler 结束（排队任务丢弃），关闭全部
   * 连接与资源。Stop() 之后可再次 Start()。从本入口的 reactor/handler 线程内调用只登记停止
   * 请求并立即返回（见 docs/SQL事件驱动入口协议与边界.md）。
   */
  void Stop();

  auto Port() const -> int { return port_; }

  /** reactor 线程是否在运行（Start 成功后为 true，线程退出/Stop 后为 false）。 */
  auto Running() const -> bool;

  /** 当前被跟踪的连接数（仅运行中的入口；Stop 后为 0）。 */
  auto ConnectionCount() const -> std::size_t;

  /** 因 max_connections 背压被 kBusy 拒绝的连接数（累计，含 Start→Stop→Start 全程）。 */
  auto RejectedCount() const -> std::uint64_t;

  /** 因工作池队列满/已停止而回 "sql ingress busy\n" 的次数。 */
  auto BusyCount() const -> std::uint64_t;

  /** 已完整读入并分发的帧数（含 kAuth/kProtocolHello/kSqlQuery；不含被帧头校验拒绝的字节）。 */
  auto RequestCount() const -> std::uint64_t;

  /** 已成功提交、正在排队等待 worker 的 SQL 任务数（运行中有效；Stop 后为 0）。 */
  auto QueuedHandlerTasks() const -> std::size_t;

  /** 正在 worker 上执行的 SQL handler 数（运行中有效；Stop 后为 0）。 */
  auto RunningHandlers() const -> std::size_t;

 private:
  int port_;
  std::unique_ptr<SqlIngressServerImpl> impl_;
};

}  // namespace bustub::replication
