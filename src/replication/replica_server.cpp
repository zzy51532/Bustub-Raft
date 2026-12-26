//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_server.cpp
//
// Identification: src/replication/replica_server.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//
//
// P1-S3（49b §3.5）：ReplicaServer 装配 / 生命周期 / Facade 转发（从 tcp_transport.cpp 拆出）。
// 50 个成员函数定义（ctor/dtor + 48 个方法）逐字搬自拆分前 tcp_transport.cpp 第 151-734 行；
// 只改文件位置，不改函数体 / 锁序 / 调用点。类声明仍在 tcp_transport.h（零 diff）。
//
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <algorithm>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>  // NOLINT
#include <mutex>   // NOLINT
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "replica_server_internal.h"
#include "replication/crc32.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/sql_ingress_server.h"
#include "replication/state_machine.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"
#include "socket_internal.h"
#include "wire_codec_internal.h"

namespace bustub::replication {
// P1-S3（49b §3.5）：从 tcp_transport.cpp 拆出；显式 using 保持原调用点逐字不变。
using tcp_internal::CloseSocket;
using tcp_internal::EnsureWinsock;
using tcp_internal::kInvalidSocket;
using tcp_internal::ShutdownSocket;
using tcp_internal::Socket;
using tcp_internal::tls_server_thread;
// P1-S2（49b §3.4）：wire 符号在 tcp_internal；ctor 里以 `&FillAppendEntries` 引用。
using tcp_internal::FillAppendEntries;

//===----------------------------------------------------------------------===//
// ReplicaServer
//===----------------------------------------------------------------------===//

ReplicaServer::ReplicaServer(int id, int port) : id_(id), port_(port) {
  // S5b：节点 id 同步给 RaftNode（MajorityIndexLocked / ResetElectionDeadlineLocked 的 id*47ms
  // 偏置与多数派下标计算需要它；与 id_ 恒等，装配期注入一次）。
  raft_node_.SetNodeId(id);
  // S5c：停机标志借给 RaftNode（follower 侧 AppendEntries 入口快速失败用；所有权仍在本类，C15-6）。
  raft_node_.Deps().stopping = &stopping_;
  SnapshotContext context;
  context.last_applied = [this] { return raft_node_.LastApplied(); };
  context.term_at = [this](int index) { return raft_node_.SnapshotTermAt(index); };
  context.base_index = [this] { return raft_node_.SnapshotBaseIndex(); };
  context.compact_raft_log = [this](int index) {
    // 回调契约恒返回 true（与迁移前一致）；真正的 CompactTo 在 RaftNode 的锁内完成。
    raft_node_.CompactRaftLog(index);
    return true;
  };
  context.compact_wal = [this](int index) { return CompactWal(index); };
  context.current_term = [this] { return raft_node_.Term(); };
  context.node_id = [this] { return id_; };
  context.peer_count = [this] { return raft_node_.ClusterSize(); };
  context.on_higher_term = [this](int term) -> bool { return raft_node_.OnHigherTerm(term); };
  context.on_snapshot_sent = [this](int peer, int index) { raft_node_.OnSnapshotSent(peer, index); };
  context.adopt_leader = [this](int term, int leader_id) { return raft_node_.AdoptLeader(term, leader_id); };
  context.last_log_index = [this] { return raft_node_.LogSize(); };
  context.install_base = [this](int index, int term) -> bool { return raft_node_.InstallBase(index, term); };
  // R-SNAP-10：TakeSnapshot 的"读 last_applied/term → 序列化 → 落盘"必须与 ApplyCommitted 串行，
  // 否则快照标号可能落后于被序列化的实际状态（非幂等状态机恢复后直接错）。
  // 借用 RaftNode 的 apply_mutex_（与 apply 同一把锁）；锁序 take_latch_ → apply_mutex_ → latch_，
  // 见 raft_node.h 字段注释。
  context.apply_guard = [this](const std::function<void()> &fn) {
    std::scoped_lock apply_lock(raft_node_.ApplyMutex());
    fn();
  };
  // 方向一 C3/C4：安装失败（restore 后 WAL reset 失败）后 fence 到重启；fence 期间
  // SnapshotService 拒绝继续生成/发送/安装快照（否则会把半安装状态固化进正式代）。
  context.is_fenced = [this] { return raft_node_.InstallFenced(); };
  // M1：成员模式快照回调（静态模式下 membership_enabled 为 false，行为零变化）。
  context.membership_enabled = [this] { return raft_node_.MembershipEnabled(); };
  context.applied_config = [this] { return raft_node_.AppliedConfigBytes(); };
  context.install_base_with_config = [this](int index, int term, const std::string &config) {
    return raft_node_.InstallBaseWithConfig(index, term, config);
  };
  context.on_snapshot_unavailable = [this](int peer, const std::string &reason) {
    raft_node_.OnSnapshotUnavailable(peer, reason);
  };
  snapshot_service_ = std::make_unique<SnapshotService>();
  snapshot_service_->SetContext(std::move(context));
  SnapshotMetrics snapshot_metrics;
  snapshot_metrics.snapshots_total = &snapshots_total_;
  snapshot_metrics.snapshot_chunks_total = &snapshot_chunks_total_;
  snapshot_metrics.snapshot_bytes_sent_total = &snapshot_bytes_sent_total_;
  snapshot_metrics.snapshot_send_latency = &snapshot_send_latency_;
  snapshot_metrics.install_snapshots_total = &install_snapshots_total_;
  snapshot_metrics.install_snapshot_latency = &install_snapshot_latency_;
  snapshot_metrics.persist_errors = raft_node_.MetricRefs().persist_errors;
  snapshot_service_->SetMetrics(snapshot_metrics);

  // S5b：把本类拥有、而 RaftNode 只借用的依赖同步过去（v1 InstallSnapshot / RecoverFromWal 用）。
  // 唯一双写入口：snapshot_service_ 在构造期创建；其余依赖在各自装配 setter 里同步。
  raft_node_.Deps().snapshot_service = snapshot_service_.get();
  raft_node_.Deps().install_snapshots_total = &install_snapshots_total_;

  // S5d：leader 循环 / 客户端路径 / Raft 线程方法体迁入 RaftNode 后新增的借用钩子。
  // 所有权与实现仍在本类：生命周期互斥量、线程归属 thread_local 标记（B6/T05）、wire 侧的
  // FillAppendEntries 与快照发送耗时 Histogram 都不迁移。
  raft_node_.Deps().snapshot_send_latency = &snapshot_send_latency_;
  raft_node_.Deps().fill_append_entries = &FillAppendEntries;
  raft_node_.Deps().lifecycle_latch = &lifecycle_latch_;
  raft_node_.Deps().is_server_thread = [this] { return tls_server_thread == this; };
  raft_node_.Deps().mark_server_thread = [this] {
    tls_server_thread = this;  // B6/T05：raft 线程归属标记（迁移前在 RaftLoop 第一行）
  };
  raft_node_.Deps().raft_start_allowed = [this] {
    // 调用方（RaftNode::StartRaft）已持 lifecycle_latch_：与迁移前的拒绝条件逐字一致。
    return !(lifecycle_ == Lifecycle::kStopping || lifecycle_ == Lifecycle::kTerminated || shutdown_done_.load());
  };
}

ReplicaServer::~ReplicaServer() {
  // 析构必须把线程都收掉：只 Stop() 不 StopRaft() 会留下 joinable 的 raft 线程，
  // 到 std::thread 析构时直接 std::terminate（测试里 kill/restart 节点时踩过）。
  Shutdown();
}

auto ReplicaServer::Start() -> bool {
  // B6/T05：Start 只允许成功一次。状态迁移全部在 lifecycle_latch_ 下做：
  //   - 重复 Start / Step 之后 Start 返回 false + 告警，不碰 socket、更不会把
  //     std::thread 赋给 joinable 线程（std::terminate）；
  //   - Start 失败（端口占用等）从 kStarting 回到 kStopped，允许换配置后重试。
  std::scoped_lock lifecycle_lock(lifecycle_latch_);
  if (lifecycle_ == Lifecycle::kRunning || lifecycle_ == Lifecycle::kStarting) {
    Logger::Event(LogLevel::kWarn, "lifecycle_reject", {{"op", "start"}, {"reason", "already_started"}});
    return false;
  }
  if (lifecycle_ == Lifecycle::kStopping || lifecycle_ == Lifecycle::kTerminated || stopped_ || stopping_.load()) {
    Logger::Event(LogLevel::kWarn, "lifecycle_reject", {{"op", "start"}, {"reason", "start_after_stop"}});
    return false;
  }
  lifecycle_ = Lifecycle::kStarting;
  auto fail_start = [this]() {
    lifecycle_ = Lifecycle::kStopped;  // 可恢复失败：调用方可以换端口/配置后重试
    return false;
  };

  EnsureWinsock();
  Socket listener = socket(AF_INET, SOCK_STREAM, 0);
  if (listener == kInvalidSocket) {
    return fail_start();
  }
  int reuse = 1;
  setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port_));
  // 默认只绑回环（安全）；跨机部署用 SetBindAddress("0.0.0.0") 或节点内网地址。
  if (bind_address_ == "0.0.0.0" || bind_address_.empty()) {
    address.sin_addr.s_addr = htonl(INADDR_ANY);
  } else if (inet_pton(AF_INET, bind_address_.c_str(), &address.sin_addr) != 1) {
    CloseSocket(listener);
    return fail_start();
  }
  if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0) {
    CloseSocket(listener);
    return fail_start();
  }
  if (listen(listener, 8) != 0) {
    CloseSocket(listener);
    return fail_start();
  }
  // Phase 2B：可选事件驱动 SQL 入口（sql_ingress_port_ > 0 才启用；默认 0 = 完全沿用原路径）。
  // 在主 listener 已成功 bind/listen 之后、accept 线程启动之前启动：任何失败都关闭主 listener
  // 并回到 kStopped（可重试），不留下半启动线程。ingress handler 捕获 this 并调用 HandleSql；
  // Stop() 会先停入口再拆主监听/worker（见 Stop）。
  if (sql_ingress_port_ > 0) {
    std::string token;
    {
      std::scoped_lock lock(raft_node_.Latch());
      token = auth_token_;
    }
    SqlIngressOptions ingress_options;
    ingress_options.bind_address = bind_address_;
    ingress_options.worker_threads = static_cast<std::size_t>(std::max(1, sql_ingress_workers_));
    ingress_options.max_connections = std::max<std::size_t>(1, max_connections_.load());
    auto ingress = std::make_unique<SqlIngressServer>(
        sql_ingress_port_, [this](const SqlRequest &request) { return HandleSql(request); }, std::move(token),
        ingress_options);
    std::string ingress_error;
    if (!ingress->Start(&ingress_error)) {
      Logger::Event(LogLevel::kWarn, "sql_ingress_start_failed",
                    {{"port", std::to_string(sql_ingress_port_)}, {"error", ingress_error}});
      CloseSocket(listener);
      return fail_start();
    }
    sql_ingress_ = std::move(ingress);
  }
  listen_socket_.Reset(static_cast<std::uintptr_t>(listener));
  started_at_ = std::chrono::steady_clock::now();
  try {
    thread_ = std::thread([this]() { ServeLoop(); });
  } catch (...) {
    // 线程创建失败（资源耗尽）：停掉已启动的 ingress，主 listener 尚未交出所有权，一并关闭。
    if (sql_ingress_ != nullptr) {
      sql_ingress_->Stop();
      sql_ingress_.reset();
    }
    listen_socket_.Reset();
    return fail_start();
  }
  lifecycle_ = Lifecycle::kRunning;
  return true;
}

void ReplicaServer::Stop() {
  if (tls_server_thread == this) {
    // 禁止在 worker/accept/raft 线程里停自己：join 自己 = 永久挂起（C15-6 第 3 条）。
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "stop"}, {"reason", "from_own_thread"}});
    return;
  }
  // B6/T05：停机标志先置位（不需要持锁）：Propose/Query/Apply 入口快速失败，
  // 避免 Stop() join worker 时它们还在等 10s/2s 超时。
  stopping_.store(true);
  // 幂等：析构、测试、信号处理都可能从不同线程调 Stop()；第二次进来必须什么都不做，
  // 否则会 join 已经 join 过的线程、close 已经 close 的 fd。
  std::scoped_lock lifecycle_lock(lifecycle_latch_);
  if (stopped_ || lifecycle_ == Lifecycle::kStopping || lifecycle_ == Lifecycle::kTerminated) {
    return;
  }
  lifecycle_ = Lifecycle::kStopping;
  stopped_ = true;  // 先置位：并发/重入的 Stop 立刻返回，不再碰线程字段
  stop_ = true;
  // Phase 2B：先停可选 SQL ingress（join 其 reactor + worker 池），保证 handler 回调（捕获 this、
  // 经 HandleSql 访问 Raft/状态机）全部结束后再拆主监听与连接线程。默认未启用时为 nullptr 空操作。
  if (sql_ingress_ != nullptr) {
    sql_ingress_->Stop();
    sql_ingress_.reset();
  }
  // 顺序：先让 accept 线程退出，再关监听 fd。
  // 旧写法在 accept 线程还活着时就 listen_socket_.Reset()，等于把 fd 号提前还给内核，
  // 而 ServeLoop 可能正拿着这个号继续 accept —— TSan 报的就是这条竞争。
  if (thread_.joinable()) {
    thread_.join();  // ServeLoop 最多 kAcceptPollMs 后看到 stop_ 并退出
  }
  listen_socket_.Reset();  // 此时监听 fd 的唯一读者（ServeLoop）已经退出

  {
    // 先 shutdown 唤醒阻塞在 recv 里的 worker（半死连接下直接 join 会卡满收发超时）；
    // 这里不 close：每条连接的所有权归它的 worker，谁摘除谁关闭，避免 double close。
    std::scoped_lock lock(connections_latch_);
    for (auto &connection : connections_) {
      const auto sock = static_cast<Socket>(connection.Get());
      if (sock != kInvalidSocket) {
        ShutdownSocket(sock);
      }
    }
  }
  for (auto &worker : workers_) {
    if (worker.thread.joinable()) {
      worker.thread.join();  // worker 退出前会把自己从 connections_ 摘掉并 close
    }
  }
  workers_.clear();

  {
    // 兜底：没跑到清理逻辑的连接（例如线程没起来）在这里统一释放。
    std::scoped_lock lock(connections_latch_);
    for (auto &connection : connections_) {
      connection.Reset();
    }
    connections_.clear();
  }
  lifecycle_ = Lifecycle::kTerminated;  // Stop 后不可重启（C15-6）
}

void ReplicaServer::WarnSetterAfterStart(const char *setter) {
  // S4-B0-1/C3（A-25）：C15-8 要求配置在 Start() 前冻结；运行期 setter 只做兼容 + 告警，
  // 绝不在这里 assert / 返回失败 / 丢弃配置（既有测试依赖 Start 后 SetTransport 仍生效）。
  // 注意锁序：只短暂持 lifecycle_latch_ 读状态，随后立刻释放，再进入 setter 自己的 latch_；
  // 不能反过来（setter 持 latch_ 再取 lifecycle_latch_），否则与 Stop() 持 lifecycle_latch_
  // 等待 worker 释放 latch_ 的路径形成锁序反转。
  bool running = false;
  {
    std::scoped_lock lifecycle_lock(lifecycle_latch_);
    running = lifecycle_ == Lifecycle::kRunning;
  }
  if (running) {
    Logger::Event(LogLevel::kWarn, "setter_after_start", {{"op", setter}, {"reason", "config_frozen_after_start"}});
  }
}

auto ReplicaServer::ConnectionCount() -> size_t {
  std::scoped_lock lock(connections_latch_);
  return connections_.size();
}

// S5b：启动恢复方法体已迁到 RaftNode（快照优先顺序 / 锁内写回段 / WAL writer 启动顺序逐字保留），
// Facade 只保留一行转发。
auto ReplicaServer::RecoverFromWal(std::string *error) -> bool { return raft_node_.RecoverFromWal(error); }

// S5b：hard state 恢复方法体已迁到 RaftNode，Facade 只保留一行转发。
auto ReplicaServer::LoadHardState(std::string *error) -> bool { return raft_node_.LoadHardState(error); }

void ReplicaServer::SetWalStorage(WalStorage *wal_storage) {
  WarnSetterAfterStart("SetWalStorage");
  wal_storage_ = wal_storage;
  wal_writer_.reset();
  if (wal_storage_ != nullptr) {
    wal_writer_ = std::make_unique<WalWriter>(wal_storage_);
  }
  // S5b：CompactWal / WalFsyncCount / v1 InstallSnapshot / RecoverFromWal 已迁到 RaftNode，
  // 同步它借用的两个指针（仍是同一对象：wal_writer_ 由本类拥有并负责生命周期）。
  raft_node_.Deps().wal_storage = wal_storage_;
  raft_node_.Deps().wal_writer = wal_writer_.get();
}

// P4a：SetWalFile 是 SetWalStorage 的兼容别名，两者都已标 [[deprecated]]；别名内部的
// 转发属于实现细节（不是新的调用点），这里局部关闭 deprecation 警告。
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
void ReplicaServer::SetWalFile(WalFile *wal_file) { SetWalStorage(wal_file); }
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

// S5b：WAL GC 方法体已迁到 RaftNode（不持 latch_，只做 WAL IO），Facade 只保留一行转发。
auto ReplicaServer::CompactWal(int upto_index) -> bool { return raft_node_.CompactWal(upto_index); }

// S5b：fsync 计数方法体已迁到 RaftNode，Facade 只保留一行转发。
auto ReplicaServer::WalFsyncCount() const -> std::uint64_t { return raft_node_.WalFsyncCount(); }

void ReplicaServer::SetSnapshotStore(SnapshotStore *snapshot_store) {
  WarnSetterAfterStart("SetSnapshotStore");
  std::scoped_lock lock(raft_node_.Latch());
  snapshot_store_ = snapshot_store;
  if (snapshot_service_ != nullptr) {
    snapshot_service_->SetStore(snapshot_store);
  }
  // S5b：RecoverFromWal（v2 快照恢复）已迁到 RaftNode，同步借用指针（同一对象）。
  raft_node_.Deps().snapshot_store = snapshot_store_;
}

void ReplicaServer::SetStateMachine(StateMachine *state_machine) {
  WarnSetterAfterStart("SetStateMachine");
  std::scoped_lock lock(raft_node_.Latch());
  state_machine_host_ = std::make_unique<StateMachineHost>(state_machine);
  if (snapshot_service_ != nullptr) {
    snapshot_service_->SetHost(state_machine_host_.get());
  }
  // S5b：ApplyCommitted / RecoverFromWal / v1 InstallSnapshot 已迁到 RaftNode，同步宿主指针（同一对象）。
  raft_node_.Deps().state_machine_host = state_machine_host_.get();
}

auto ReplicaServer::TakeSnapshot() -> int { return snapshot_service_->TakeSnapshot(); }

auto ReplicaServer::HandleSql(const SqlRequest &request) -> SqlReply {
  SqlReply reply;
  {
    std::scoped_lock lock(raft_node_.Latch());
    const auto &state = raft_node_.State();
    reply.term = state.CurrentTerm();
    reply.leader_id = state.LeaderId();
    if (state.RoleValue() != Role::LEADER && !request.allow_follower_read) {
      reply.not_leader = true;
      return reply;
    }
  }
  // 方向一 C3/C4：安装快照失败（restore 之后 WAL reset 失败）已 fence：本节点内存状态机
  // 可能是"新快照状态"，但日志/WAL base 未推进（半安装），继续执行 SQL 会把错误状态暴露给
  // 客户端甚至写进本地状态机。这里统一拒绝（不区分读写），只能重启恢复。
  // 说明：不改 ReplicaServer 的 61 兼容 API（这是既有公有方法的方法体收口）。
  if (raft_node_.InstallFenced()) {
    reply.success = false;
    reply.error = "node fenced: install_base failed: " + raft_node_.InstallFenceReason();
    return reply;
  }
  // M4：成员模式下只有当前配置里的成员可以服务 SQL。retired（已被移除）与还没入群的
  // join 节点不服务任何读写（包括 allow_follower_read 的本地读——否则被移除的旧 leader
  // 仍可能用旧 min_apply_index 返回过期数据）。错误用 not_leader + not_member：
  // 旧客户端会按 not_leader 重试其它端口，明确错误码可被 raftctl/日志识别。
  if (raft_node_.MembershipEnabled() && (!raft_node_.IsMember() || raft_node_.IsRetired())) {
    reply.success = false;
    reply.not_leader = true;
    reply.leader_id = raft_node_.LeaderId();
    reply.error = "not_member";
    return reply;
  }
  if (!sql_handler_) {
    reply.not_leader = true;
    reply.error = "sql handler not configured";
    return reply;
  }
  return sql_handler_(request);
}

// S5a：观测方法体已迁到 RaftNode，Facade 只保留一行转发。
auto ReplicaServer::LastApplied() -> int { return raft_node_.LastApplied(); }

auto ReplicaServer::CurrentTermCommitted() -> bool { return raft_node_.CurrentTermCommitted(); }

auto ReplicaServer::SnapshotIndex() -> int { return snapshot_service_->Index(); }

auto ReplicaServer::SnapshotBytes() -> std::uint64_t { return snapshot_service_->Bytes(); }

auto ReplicaServer::LoadSnapshotForSend(int *index, int *term, std::string *state_path, std::uint64_t *state_size)
    -> bool {
  return snapshot_service_->LoadForSend(index, term, state_path, state_size);
}

auto ReplicaServer::SendSnapshotToPeer(int peer) -> bool { return snapshot_service_->SendToPeer(peer); }

auto ReplicaServer::InstallSnapshotChunk(const SnapshotChunkRequest &request) -> SnapshotChunkReply {
  // R-SNAP-01：分块安装（v2）必须和 v1 InstallSnapshot 一样整条与 follower 的
  // AppendEntries/Apply 互斥。否则 InstallChunk 在最后一块里的 SaveFromFile/RestoreFromFile/
  // install_base 会和另一条连接上的 Apply() 交错：本地日志可能被快照覆盖掉刚 ACK 的条目，
  // 状态机被"恢复"与"增量 apply"穿插。
  //
  // 锁序（与 tcp_transport.h 的锁层级一致，无反向路径）：
  //   apply_latch_ → SnapshotService::snapshot_stage_latch_ → RaftNode::latch_
  //   （Apply() 仍是 apply_latch_ → apply_mutex_ → latch_；apply_latch_ 在最外层，
  //    因此本方法内不会出现 latch_ → apply_latch_ 的反向嵌套。）
  // 持锁期间只有快照块落盘/恢复状态机，不发起出站 RPC，不会与 RaftLoop 的发送路径形成环。
  std::scoped_lock apply_lock(raft_node_.ApplyLatch());
  return snapshot_service_->InstallChunk(request);
}

// S5b：v1 全量安装快照方法体已迁到 RaftNode（全程持 apply_latch_，与 Apply() 串行），
// Facade 只保留一行转发。
auto ReplicaServer::InstallSnapshot(const SnapshotRequest &request) -> SnapshotReply {
  return raft_node_.InstallSnapshot(request);
}

namespace {

/**
 * M4 membership observability: change outcome counters + gauges derived from
 * MembershipMetricSnapshot (disabled/static nodes report enabled=0 and zeros).
 * Kept out of SetMetrics so the long-standing registration function stays compact.
 */
void RegisterMembershipMetrics(MetricsRegistry *metrics, const std::string &node_label, RaftNode *raft_node,
                               const RaftMetricRefs &raft_metrics) {
  metrics->RegisterCounter("raft_membership_changes_total", node_label, raft_metrics.membership_changes_total);
  metrics->RegisterCounter("raft_membership_change_failures_total", node_label,
                           raft_metrics.membership_change_failures_total);
  metrics->RegisterCounter("raft_membership_capability_rejects_total", node_label,
                           raft_metrics.membership_capability_rejects_total);
  const auto snapshot = [raft_node] { return raft_node->MembershipMetricSnapshot(); };
  metrics->RegisterGauge("raft_membership_enabled", node_label, [snapshot] { return snapshot().enabled ? 1.0 : 0.0; });
  metrics->RegisterGauge("raft_membership_config_revision", node_label,
                         [snapshot] { return static_cast<double>(snapshot().config_revision); });
  metrics->RegisterGauge("raft_membership_committed_revision", node_label,
                         [snapshot] { return static_cast<double>(snapshot().committed_revision); });
  metrics->RegisterGauge("raft_membership_applied_revision", node_label,
                         [snapshot] { return static_cast<double>(snapshot().applied_revision); });
  metrics->RegisterGauge("raft_membership_config_index", node_label,
                         [snapshot] { return static_cast<double>(snapshot().config_index); });
  metrics->RegisterGauge("raft_membership_pending", node_label, [snapshot] { return snapshot().pending ? 1.0 : 0.0; });
  metrics->RegisterGauge("raft_membership_joint", node_label, [snapshot] { return snapshot().joint ? 1.0 : 0.0; });
  metrics->RegisterGauge("raft_membership_joint_committed", node_label,
                         [snapshot] { return snapshot().joint_committed ? 1.0 : 0.0; });
  metrics->RegisterGauge("raft_membership_voters", node_label,
                         [snapshot] { return static_cast<double>(snapshot().voters); });
  metrics->RegisterGauge("raft_membership_learners", node_label,
                         [snapshot] { return static_cast<double>(snapshot().learners); });
  metrics->RegisterGauge("raft_membership_learner_lag_max", node_label,
                         [snapshot] { return static_cast<double>(snapshot().learner_lag_max); });
  metrics->RegisterGauge("raft_membership_snapshot_in_progress", node_label,
                         [snapshot] { return static_cast<double>(snapshot().snapshot_in_progress); });
  metrics->RegisterGauge("raft_membership_retired", node_label, [snapshot] { return snapshot().retired ? 1.0 : 0.0; });
  metrics->RegisterGauge("raft_membership_joiner", node_label, [snapshot] { return snapshot().joiner ? 1.0 : 0.0; });
}

}  // namespace

void ReplicaServer::SetMetrics(MetricsRegistry *metrics) {
  metrics_ = metrics;
  if (metrics_ == nullptr) {
    return;
  }
  const std::string node_label = "node=\"" + std::to_string(id_) + "\"";
  // S5e：Raft 指标对象的借用视图（地址与迁移前 `&xxx_` 相同；Raft 指标对象常驻 RaftNode 不重建）。
  const auto raft_metrics = raft_node_.MetricRefs();
  metrics_->RegisterGauge("raft_term", node_label, [this] { return static_cast<double>(Term()); });
  metrics_->RegisterGauge("raft_role", node_label, [this] { return static_cast<double>(static_cast<int>(GetRole())); });
  metrics_->RegisterGauge("raft_leader_id", node_label, [this] { return static_cast<double>(LeaderId()); });
  metrics_->RegisterGauge("raft_log_last_index", node_label, [this] { return static_cast<double>(LogSize()); });
  metrics_->RegisterGauge("raft_commit_index", node_label, [this] { return static_cast<double>(CommitIndex()); });
  metrics_->RegisterGauge("raft_last_applied", node_label, [this] { return static_cast<double>(LastApplied()); });
  metrics_->RegisterGauge("raft_snapshot_index", node_label, [this] { return static_cast<double>(SnapshotIndex()); });
  metrics_->RegisterGauge("raft_snapshot_bytes", node_label, [this] { return static_cast<double>(SnapshotBytes()); });
  metrics_->RegisterCounter("raft_snapshots_total", node_label, &snapshots_total_);
  metrics_->RegisterCounter("raft_install_snapshots_total", node_label, &install_snapshots_total_);
  metrics_->RegisterCounter("raft_snapshot_chunks_total", node_label, &snapshot_chunks_total_);
  metrics_->RegisterCounter("raft_snapshot_bytes_sent_total", node_label, &snapshot_bytes_sent_total_);
  metrics_->RegisterHistogram("raft_install_snapshot_seconds", node_label, &install_snapshot_latency_);
  metrics_->RegisterCounter("raft_appends_total", node_label, raft_metrics.appends_total);
  metrics_->RegisterCounter("raft_append_rejects_total", node_label, raft_metrics.append_rejects_total);
  metrics_->RegisterCounter("raft_elections_total", node_label, raft_metrics.elections_total);
  metrics_->RegisterCounter("raft_leader_changes_total", node_label, raft_metrics.leader_changes_total);
  metrics_->RegisterHistogram("raft_propose_latency_seconds", node_label, raft_metrics.propose_latency);
  metrics_->RegisterGauge("tcp_connections", node_label, [this] { return static_cast<double>(ConnectionCount()); });
  metrics_->RegisterGauge("wal_fsync_total", node_label, [this] { return static_cast<double>(WalFsyncCount()); });
  metrics_->RegisterGauge("raft_wal_base_index", node_label,
                          [this] { return static_cast<double>(raft_node_.WalBaseIndex()); });
  metrics_->RegisterGauge("raft_persist_errors", node_label,
                          [this] { return static_cast<double>(raft_node_.PersistErrors()); });
  if (wal_storage_ != nullptr) {
    metrics_->RegisterGauge("wal_bytes", node_label, [this] { return static_cast<double>(wal_storage_->SizeBytes()); });
    metrics_->RegisterGauge("wal_segments", node_label,
                            [this] { return static_cast<double>(wal_storage_->SegmentCount()); });
    metrics_->RegisterGauge("wal_records", node_label,
                            [this] { return static_cast<double>(wal_storage_->RecordCount()); });
  }
  metrics_->RegisterCounter("raft_wal_compactions_total", node_label, raft_metrics.wal_compactions_total);
  metrics_->RegisterCounter("raft_propose_failures_total", node_label, raft_metrics.propose_failures_total);
  metrics_->RegisterGauge("raft_apply_lag", node_label,
                          [this] { return static_cast<double>(CommitIndex() - LastApplied()); });
  metrics_->RegisterHistogram("raft_wal_append_seconds", node_label, raft_metrics.wal_append_latency);
  metrics_->RegisterHistogram("raft_snapshot_send_seconds", node_label, &snapshot_send_latency_);
  metrics_->RegisterCounter("raft_lease_renewals_total", node_label, raft_metrics.lease_renewals_total);
  metrics_->RegisterCounter("raft_lease_reads_total", node_label, raft_metrics.lease_reads_total);
  metrics_->RegisterCounter("raft_readindex_fallbacks_total", node_label, raft_metrics.readindex_fallbacks_total);
  metrics_->RegisterGauge("raft_lease_valid", node_label, [this] { return LeaseValid() ? 1.0 : 0.0; });
  RegisterMembershipMetrics(metrics_, node_label, &raft_node_, raft_metrics);

  // 出站 RPC：按类型统计 calls/errors/latency（Prometheus label type）。
  RaftTransport *raft_transport = raft_node_.Transport();
  if (auto *rpc_metrics = raft_transport == nullptr ? nullptr : raft_transport->RpcMetrics(); rpc_metrics != nullptr) {
    for (int index = 0; index < static_cast<int>(kRpcKindCount); ++index) {
      const auto kind = static_cast<RpcKind>(index);
      const std::string rpc_labels = node_label + ",type=\"" + RpcKindName(kind) + "\"";
      if (auto *calls = rpc_metrics->RpcCallsCounter(kind); calls != nullptr) {
        metrics_->RegisterCounter("raft_rpc_requests_total", rpc_labels, calls);
      }
      if (auto *errors = rpc_metrics->RpcErrorsCounter(kind); errors != nullptr) {
        metrics_->RegisterCounter("raft_rpc_errors_total", rpc_labels, errors);
      }
      if (auto *latency = rpc_metrics->RpcLatency(kind); latency != nullptr) {
        metrics_->RegisterHistogram("raft_rpc_latency_seconds", rpc_labels, latency);
      }
    }
  }

  // B6/LK15-01：注册指标时禁止持有 latch_。
  // /metrics 的 Render() 持 registry 锁回调 gauge，gauge（PeerMatchIndex 等）内部再取 latch_，
  // 即 registry → latch_；本函数若持 latch_ 调 Register*（latch_ → registry）就是 ABBA 死锁。
  // 因此先在锁内把 peer 表复制成局部量，释放 latch_ 后再注册；gauge lambda 本身无需持锁注册。
  const std::vector<int> cluster_ports = raft_node_.ClusterPorts();
  for (int peer = 0; peer < static_cast<int>(cluster_ports.size()); ++peer) {
    if (peer == id_) {
      continue;
    }
    const std::string labels = node_label + ",peer=\"" + std::to_string(peer) + "\"";
    metrics_->RegisterGauge("raft_peer_match_index", labels,
                            [this, peer] { return static_cast<double>(PeerMatchIndex(peer)); });
    metrics_->RegisterGauge("raft_peer_next_index", labels,
                            [this, peer] { return static_cast<double>(PeerNextIndex(peer)); });
    metrics_->RegisterGauge("raft_peer_last_ack_seconds", labels,
                            [this, peer] { return static_cast<double>(PeerLastAckSeconds(peer)); });
    metrics_->RegisterGauge("raft_follower_lag_entries", labels,
                            [this, peer] { return raft_node_.FollowerLagEntries(peer); });
  }
}

// S5a：观测方法体已迁到 RaftNode（同一把 latch_、同一临界区），Facade 只保留一行转发。
auto ReplicaServer::PeerMatchIndex(int peer) -> int { return raft_node_.PeerMatchIndex(peer); }

auto ReplicaServer::PeerNextIndex(int peer) -> int { return raft_node_.PeerNextIndex(peer); }

auto ReplicaServer::PeerLastAckSeconds(int peer) -> double { return raft_node_.PeerLastAckSeconds(peer); }

void ReplicaServer::SetClusterPorts(std::vector<int> ports) {
  WarnSetterAfterStart("SetClusterPorts");
  raft_node_.SetClusterPorts(std::move(ports));
}

void ReplicaServer::SetTransport(RaftTransport *transport) {
  WarnSetterAfterStart("SetTransport");
  std::scoped_lock lock(raft_node_.Latch());
  raft_node_.SetTransportLocked(transport);  // 调用方持 Latch（与原临界区一致）
  if (snapshot_service_ != nullptr) {
    snapshot_service_->SetTransport(transport);
  }
}

void ReplicaServer::SetAuthToken(std::string token) {
  WarnSetterAfterStart("SetAuthToken");
  std::scoped_lock lock(raft_node_.Latch());
  auth_token_ = std::move(token);
}

// S5a：lease 配置 / 判定方法体已迁到 RaftNode，Facade 只保留一行转发 + 既有生命周期告警。
void ReplicaServer::SetLeaseReadEnabled(bool enabled) {
  WarnSetterAfterStart("SetLeaseReadEnabled");
  raft_node_.SetLeaseReadEnabled(enabled);
}

void ReplicaServer::SetLeaseDurationMs(int ms) {
  WarnSetterAfterStart("SetLeaseDurationMs");
  raft_node_.SetLeaseDurationMs(ms);
}

void ReplicaServer::SetMaxClockDriftMs(int ms) {
  WarnSetterAfterStart("SetMaxClockDriftMs");
  raft_node_.SetMaxClockDriftMs(ms);
}

auto ReplicaServer::LeaseValid() -> bool { return raft_node_.LeaseValid(); }

// S5d：Raft 线程启停方法体已迁到 RaftNode（线程对象 raft_thread_ 仍由 RaftNode 拥有），
// Facade 只保留一行转发；生命周期互斥 / 线程归属标记通过 RaftDeps 借用（B6/T05 语义不变）。
void ReplicaServer::StartRaft() { raft_node_.StartRaft(); }

void ReplicaServer::StopRaft() { raft_node_.StopRaft(); }

void ReplicaServer::Shutdown() {
  // 禁止在 server 自己的线程里 Shutdown：会 join 自己（accept/worker/raft）。
  if (tls_server_thread == this) {
    Logger::Event(LogLevel::kError, "lifecycle_reject", {{"op", "shutdown"}, {"reason", "from_own_thread"}});
    return;
  }
  // 幂等 + 不可并发：shutdown_latch_ 串行化并发调用；第二个调用等第一个跑完后直接返回，
  // 不会 double join / 对已关闭 fd double close。shutdown_done_ 让析构里的第二次调用
  // 直接返回——此时 wal_log/hard_state/snapshot_store 可能已经先于 server 析构（R-TH-07）。
  std::scoped_lock shutdown_lock(shutdown_latch_);
  if (shutdown_done_.load()) {
    return;
  }
  // 先置 stopping_：停机中的 Propose/Query/ReplicateOnce/Apply 入口立即失败，
  // 不再发 RPC、不再写 WAL，也不会让 Stop() 的 join 等满 10s（C15-6/LK15-15）。
  stopping_.store(true);
  StopRaft();  // 先不再选举/发心跳，避免停机过程中还把日志写出去
  Stop();      // 再关监听与连接（join 所有 worker，之后的写都已完成）
  if (wal_writer_ != nullptr) {
    wal_writer_->Stop();  // 排空队列、join IO 线程：已 ACK 的记录一定已经落盘
  }
  shutdown_done_.store(true);
}

// S5a：观测方法体已迁到 RaftNode，Facade 只保留一行转发。
auto ReplicaServer::GetRole() -> Role { return raft_node_.GetRole(); }

auto ReplicaServer::LeaderId() -> int { return raft_node_.LeaderId(); }

// S6：S5b/S5d 的私有转发已删除（RaftLoop / StartElection / ReplicateOnce /
// ResetElectionDeadlineLocked / MajorityIndexLocked / AdvanceCommitLocked 只由 RaftNode
// 内部调用，ReplicaServer 侧无调用者；RaftNode 的 friend 一并删除）。

auto ReplicaServer::Propose(const std::string &payload, lsn_t lsn) -> ProposeReply {
  return raft_node_.Propose(payload, lsn);
}

auto ReplicaServer::Query(const QueryRequest &request) -> QueryReply { return raft_node_.Query(request); }

// S6：S5b/S5c 的私有转发已删除（PersistHardStateLocked / BecomeFollowerLocked / StepDownLocked
// 只由 RaftNode 内部调用，ReplicaServer 侧无调用者）。

// S5c：follower 侧投票方法体已迁到 RaftNode（PreVote 分支 / 先 fsync 再 granted=true /
// 落盘失败回滚 voted_for 的语义逐字保留），Facade 只保留一行转发。
auto ReplicaServer::Vote(const RequestVoteRequest &request) -> RequestVoteReply { return raft_node_.Vote(request); }

auto ReplicaServer::SetPeerFaults(const PeerFaultsRequest &request) -> PeerFaultsReply {
  PeerFaultsReply reply;
  auto *transport = raft_node_.Transport();
  if (transport == nullptr || !fault_injection_enabled_) {
    return reply;  // 默认关闭：远程故障注入必须显式 --allow-fault-rpc
  }
  NetworkFaults faults;
  faults.partition = request.partition;
  faults.drop_every_nth = request.drop_every_nth;
  faults.delay_ms = request.delay_ms;
  transport->SetNetworkFaults(request.peer, faults);
  reply.success = true;
  reply.dropped = transport->DroppedCount();
  return reply;
}

auto ReplicaServer::Stats() -> ReplicaStats {
  ReplicaStats stats;
  stats.log_size = LogSize();
  stats.commit_index = CommitIndex();
  stats.term = Term();
  stats.connections = static_cast<std::uint32_t>(ConnectionCount());
  stats.requests = requests_.load();
  stats.rejected = rejected_.load();
  stats.uptime_ms = static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started_at_).count());
  {
    std::scoped_lock lock(raft_node_.Latch());
    const auto &state = raft_node_.State();
    stats.leader_id = state.LeaderId();
    stats.role = static_cast<int>(state.RoleValue());
  }
  return stats;
}

void ReplicaServer::ReapWorkers() {
  for (auto it = workers_.begin(); it != workers_.end();) {
    if (it->done->load()) {
      if (it->thread.joinable()) {
        it->thread.join();
      }
      it = workers_.erase(it);
    } else {
      ++it;
    }
  }
}

// S5a：观测方法体已迁到 RaftNode，Facade 只保留一行转发。
auto ReplicaServer::LogSize() -> int { return raft_node_.LogSize(); }

auto ReplicaServer::InMemoryLogSize() -> std::size_t { return raft_node_.InMemoryLogSize(); }

auto ReplicaServer::CommitIndex() -> int { return raft_node_.CommitIndex(); }

auto ReplicaServer::Term() -> int { return raft_node_.Term(); }

}  // namespace bustub::replication
