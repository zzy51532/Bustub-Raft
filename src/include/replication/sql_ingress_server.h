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
// Phase 2B：可选的"事件驱动 SQL 入口"（默认关闭；ReplicaServer 的 sql_ingress_port > 0 才启用）。
//
// 目标：把 SQL 客户端 RPC 从"每连接一个阻塞线程"里拿出来，交给一个 Linux epoll reactor 线程
// （拥有 listener/epoll/eventfd/全部连接与缓冲、解析帧并编码应答）+ 有界 ThreadPool（执行
// 可能阻塞在 Raft 共识上的 SqlHandler）。Raft 对端 RPC 仍然只走原有主端口/阻塞路径，本入口
// 只接受 SQL 客户端帧。
//
// wire 兼容（与 replica_server_serve.cpp 的 ServeConnection 逐条一致，帧头 magic/version/
// 长度上限与 wire_codec.cpp 相同）：
//   - 若构造时给了非空 auth_token：连接的第一帧必须是合法 kAuth，常量时间比较；失败/畸形
//     直接关闭（无应答）。token 为空时 kAuth 是意外帧 → 关闭。
//   - 之后只接受 kProtocolHello（C6 版本协商）与 kSqlQuery（legacy v1 / 协商 v2）；其他任何
//     帧类型（Raft 对端 RPC、管理 RPC、重复 kAuth 等）都直接关闭连接，绝不路由到 Raft。
//   - 版本状态、错误文案、v1/v2 编解码布局与 ServeConnection 完全一致；畸形帧/版本不匹配
//     先回明确错误再关闭连接。
//
// 线程/背压语义：
//   - 一个 epoll reactor 线程独占连接、输入/输出缓冲与截止时间；SqlHandler 永远不在 reactor
//     或调用线程上执行，而是提交给 ThreadPool（worker_threads 个 worker）。连接上同一时刻
//     最多一个在途 SQL 帧；在途期间不读取下一帧（内核里已到达的流水线字节留到应答发完后），
//     应答发出后才继续解析，保证顺序与连接级版本状态一致。
//   - 队列满（worker 全忙且 pending 已达 max_pending_tasks）不阻塞 reactor：立即回
//     success=false、error="sql ingress busy\n" 的 kSqlQueryReply（按该连接当前版本编码）
//     后关闭连接。Handler 抛异常不会杀 worker：回 success=false、
//     error="sql ingress handler error\n"，连接保持可用。
//   - 应答体上限 8 MiB（与单帧 body 上限一致）；handler 返回更大的应答时替换为
//     success=false、error="sql reply too large\n" 的合法错误应答（连接保持可用）。
//   - 被跟踪连接数已达 max_connections 时，新连接按主监听路径的背压语义尽力非阻塞发送
//     kBusy（body = {u8 1}）后关闭并计入 RejectedCount()。
//   - 超时：每帧有固定 read_timeout_ms 读预算（从 accept/上一帧处理完/上一应答写完后起算，
//     慢速滴灌不续期）；应答入队后有固定 write_timeout_ms 写预算（部分写不续期）。在途
//     handler 期间不设截止时间（不因 handler 慢而拆连接），但 reactor 持续监听对端 EOF/RST，
//     客户端在 handler 运行期间断开会被及时清理且其迟到结果被忽略。超时/EOF/错误/写失败
//     都直接关闭连接并释放缓冲。
//   - 每连接输出只保留一个待写应答帧（上限 8 MiB + 12 字节帧头）；空闲时不注册 EPOLLOUT，
//     eventfd 唤醒计数每次排空，避免忙轮询。listen backlog = 128。
//
// 生命周期与回调契约：
//   - 仅 Linux epoll 可用（其他平台 Start() 返回 false 并写明确 error，不留线程/fd）。
//   - Start() 失败不留线程/fd；Stop() 可从外部线程调用且幂等：先置停止标志并写 eventfd 唤醒
//     reactor，join reactor 线程（其退出时销毁 ThreadPool：丢弃排队任务、等待正在执行的
//     handler 结束并 join 全部 worker），关闭全部连接与 listener/epoll/eventfd。因此 Stop()
//     的耗时上界是"正在执行的 handler 的剩余时间"，而不是任何读/写超时。运行期重启
//     （Start→Stop→Start）受支持。
//   - 不要从本对象的 handler 线程或 reactor 线程里同步调用 Stop()/析构：这两类线程内调用
//     只会登记停止请求并立即返回，由之后的外部 Stop()/析构完成 join；对象本身只能由外部
//     线程析构。handler 必须是线程安全的（可被多个 worker 并发调用）；ReplicaServer 传入的
//     HandleSql 满足这一点。
//   - ReplicaServer 在 Stop() 里先停本入口再拆主监听/worker，保证 handler 捕获的 this 与
//     其依赖在回调全部结束后才失效。
//
// 观测口径：RequestCount()/BusyCount()/RejectedCount() 等只统计本入口自身的帧/背压计数，
// 不回填 ReplicaServer::RequestCount()/Stats()（主端口计数器语义不变）。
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
   * 请求并立即返回（见文件头）。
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
