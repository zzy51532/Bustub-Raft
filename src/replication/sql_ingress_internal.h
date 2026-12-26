//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// sql_ingress_internal.h
//
// Identification: src/replication/sql_ingress_internal.h
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// Phase 2B：SqlIngressServer 的内部共享声明（sql_ingress_server.cpp 生命周期 / 公开 API 与
// sql_ingress_reactor.cpp epoll reactor / SQL 协议状态机两个 TU 共用）。
//
// 不属于公开头（公开头保持平台无关、只暴露 pimpl 前向声明）；也不属于 61 条兼容 API。
// 这里不 include 任何平台 socket/epoll 头：只有 Linux 专有类型（Connection/EpollContext/
// reactor 入口）放在 `#if defined(__linux__)` 里。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>  // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <unordered_map>
#include <vector>

#if defined(__linux__)
#include <unistd.h>
#endif

#include "replication/sql_ingress_server.h"
#include "replication/thread_pool.h"

namespace bustub::replication {

struct SqlIngressServerImpl;

// epoll token 值：listener / eventfd / 首个连接；连接 token 单调递增、不复用。
inline constexpr std::uint64_t kSqlIngressListenerToken = 0;
inline constexpr std::uint64_t kSqlIngressWakeToken = 1;
inline constexpr std::uint64_t kSqlIngressFirstConnectionToken = 2;

namespace sql_ingress_internal {

/** 离线 handler 任务计数（reactor 提交前 +1；worker 开始/结束时迁移；Stop join 后清零）。 */
struct HandlerTaskStats {
  std::atomic<std::size_t> queued{0};
  std::atomic<std::size_t> running{0};
};

#if defined(__linux__)

enum class ConnState : std::uint8_t {
  kReading,         // 等待/读取一帧（帧头 + body）
  kWaitingHandler,  // SQL 已提交 worker；仍监听对端 EOF，但不读取下一帧
  kWritingReply,    // 正在写唯一一个已入队应答帧
};

enum class WaitResult : std::uint8_t {
  kReady,
  kInterrupted,
  kFailed,
};

struct Connection {
  Connection() = default;
  ~Connection() {
    if (fd >= 0) {
      ::close(fd);
    }
  }
  Connection(const Connection &) = delete;
  auto operator=(const Connection &) -> Connection & = delete;
  Connection(Connection &&) = delete;
  auto operator=(Connection &&) -> Connection & = delete;

  int fd{-1};
  std::uint64_t token{0};
  ConnState state{ConnState::kReading};
  std::vector<char> input;              // 当前单帧的帧头 + 已到达的 body（≤ 8 MiB + 12）
  std::size_t expected_frame_bytes{0};  // 0 = 帧头尚未解析完成
  std::uint8_t frame_type{0};           // 当前帧的原始 MsgType 字节
  std::string output;                   // 待写的一个应答帧（≤ 8 MiB body + 帧头）
  std::size_t output_offset{0};
  std::uint32_t registered_events{0};
  std::chrono::steady_clock::time_point deadline{};
  bool authenticated{false};
  bool negotiated{false};
  std::uint32_t session_version{kSqlRpcProtocolVersionV1};
  std::uint32_t reply_version{kSqlRpcProtocolVersionV1};
  bool close_after_write{false};
};

struct Completion {
  std::uint64_t token{0};
  SqlReply reply;
};

/** worker → reactor 的完成队列（reactor 是连接状态的唯一读者/写者）。 */
class CompletionMailbox {
 public:
  void Post(std::uint64_t token, SqlReply reply) {
    std::scoped_lock lock(mutex_);
    items_.push_back(Completion{token, std::move(reply)});
  }

  auto TakeAll() -> std::vector<Completion> {
    std::vector<Completion> items;
    std::scoped_lock lock(mutex_);
    items.swap(items_);
    return items;
  }

 private:
  std::mutex mutex_;
  std::vector<Completion> items_;
};

struct EpollContext {
  SqlIngressServerImpl *impl{nullptr};
  int epoll_fd{-1};
  int wake_fd{-1};
  ThreadPool *pool{nullptr};
  std::shared_ptr<CompletionMailbox> mailbox;
  std::uint64_t next_token{kSqlIngressFirstConnectionToken};
  std::unordered_map<std::uint64_t, std::unique_ptr<Connection>> connections;
};

#endif  // defined(__linux__)

}  // namespace sql_ingress_internal

/** SqlIngressServer 的全部可变状态（公开头只用前向声明，避免泄漏平台头）。 */
struct SqlIngressServerImpl {
  SqlIngressServerImpl(int port_value, SqlIngressServer::SqlHandler handler_value, std::string token_value,
                       SqlIngressOptions requested);

  int port;
  SqlIngressServer::SqlHandler handler;
  std::string auth_token;
  SqlIngressOptions options;
  std::shared_ptr<sql_ingress_internal::HandlerTaskStats> stats;

  std::mutex stop_latch;
  std::atomic<bool> stop{false};
  std::atomic<bool> running{false};
  std::atomic<std::size_t> active_connections{0};
  std::atomic<std::uint64_t> rejected_total{0};
  std::atomic<std::uint64_t> busy_total{0};
  std::atomic<std::uint64_t> frames_total{0};
  std::thread reactor_thread;
#if defined(__linux__)
  int listener{-1};
  int epoll_fd{-1};
  int wake_fd{-1};
#endif
};

#if defined(__linux__)
/** 写 eventfd 唤醒 reactor（worker 完成 / Start / Stop 用；实现在 sql_ingress_server.cpp）。 */
void WakeSqlIngressEventFd(int wake_fd);

/**
 * reactor 线程主体（实现在 sql_ingress_reactor.cpp）。
 *
 * pool 按值传入并在线程返回前销毁（join 全部 worker）；listener/epoll_fd/wake_fd 的所有权
 * 仍归 SqlIngressServerImpl，由外部 Stop() 在本线程 join 之后关闭。
 */
void RunSqlIngressReactor(SqlIngressServerImpl &impl, int listener, int epoll_fd, int wake_fd,
                          std::shared_ptr<ThreadPool> pool);
#endif

}  // namespace bustub::replication
