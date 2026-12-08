//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// tcp_transport.cpp
//
// Identification: src/replication/tcp_transport.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include "replication/tcp_transport.h"

#include <algorithm>
#include <cassert>
#include <chrono>   // NOLINT
#include <cstring>  // memcpy
#include <filesystem>
#include <fstream>
#include <random>
#include <string>
#include <thread>  // NOLINT

#include "replication/crc32.h"
#include "replication/hard_state.h"
#include "replication/log.h"
#include "replication/raft_node.h"
#include "replication/snapshot_file.h"
#include "replication/snapshot_store.h"
#include "replication/state_machine.h"
#include "replication/wal_file.h"
#include "replication/wal_storage.h"
#include "replication/wal_writer.h"
#include "socket_internal.h"
#include "wire_codec_internal.h"

namespace bustub::replication {
// P1-S1（49b §3.3）：平台 socket 原语搬到 tcp_internal；显式 using 保持原调用点逐字不变。
using tcp_internal::CloseSocket;
using tcp_internal::ConnectSocket;
using tcp_internal::EnsureWinsock;
using tcp_internal::kAcceptPollMs;
using tcp_internal::kAppendTimeoutMs;
using tcp_internal::kConnectTimeoutMs;
using tcp_internal::kInvalidSocket;
using tcp_internal::kSocketTimeoutMs;
using tcp_internal::kVoteTimeoutMs;
using tcp_internal::RecvAll;
using tcp_internal::SendAll;
using tcp_internal::SetNoDelay;
using tcp_internal::SetSocketTimeouts;
using tcp_internal::ShutdownSocket;
using tcp_internal::Socket;
using tcp_internal::SocketTimeoutScope;
using tcp_internal::WaitReadable;
// P1-S2（49b §3.4）：wire 编解码（帧 + 42 组 Encode/Decode + FillAppendEntries）搬到
// tcp_internal；显式 using 保持原调用点逐字不变。
using tcp_internal::ByteWriter;
using tcp_internal::ConstantTimeEquals;
using tcp_internal::DecodeAppendReply;
using tcp_internal::DecodeAppendRequest;
using tcp_internal::DecodeAuth;
using tcp_internal::DecodePeerFaults;
using tcp_internal::DecodePeerFaultsReply;
using tcp_internal::DecodePropose;
using tcp_internal::DecodeProposeReply;
using tcp_internal::DecodeProtocolHello;
using tcp_internal::DecodeProtocolReply;
using tcp_internal::DecodeQuery;
using tcp_internal::DecodeQueryReply;
using tcp_internal::DecodeReplicaStats;
using tcp_internal::DecodeRequestVote;
using tcp_internal::DecodeRequestVoteReply;
using tcp_internal::DecodeSnapshotChunk;
using tcp_internal::DecodeSnapshotChunkReply;
using tcp_internal::DecodeSnapshotReply;
using tcp_internal::DecodeSnapshotRequest;
using tcp_internal::DecodeSqlReply;
using tcp_internal::DecodeSqlRequest;
using tcp_internal::DecodeTakeSnapshotReply;
using tcp_internal::EncodeAppendReply;
using tcp_internal::EncodeAppendRequest;
using tcp_internal::EncodeAuth;
using tcp_internal::EncodePeerFaults;
using tcp_internal::EncodePeerFaultsReply;
using tcp_internal::EncodePropose;
using tcp_internal::EncodeProposeReply;
using tcp_internal::EncodeProtocolHello;
using tcp_internal::EncodeProtocolReply;
using tcp_internal::EncodeQuery;
using tcp_internal::EncodeQueryReply;
using tcp_internal::EncodeReplicaStats;
using tcp_internal::EncodeRequestVote;
using tcp_internal::EncodeRequestVoteReply;
using tcp_internal::EncodeSnapshotChunk;
using tcp_internal::EncodeSnapshotChunkReply;
using tcp_internal::EncodeSnapshotReply;
using tcp_internal::EncodeSnapshotRequest;
using tcp_internal::EncodeSqlReply;
using tcp_internal::EncodeSqlRequest;
using tcp_internal::EncodeTakeSnapshotReply;
using tcp_internal::FillAppendEntries;
using tcp_internal::MsgType;
using tcp_internal::ReadFrame;
using tcp_internal::WriteFrame;

namespace {

/**
 * B6/T05：线程归属标记。
 *
 * 在 ServeLoop / ServeConnection（worker）/ RaftLoop 入口置为所属 ReplicaServer。
 * Stop/StopRaft/Shutdown/StartRaft 先检查它：若调用线程就是本 server 的后台线程，
 * 记录 kError 后拒绝执行——否则 join 自己 = 永久挂起，违反 C15-6 第 3 条。
 * 用 thread_local 而不是比较 std::thread::id，是为了避免与 Start()/Stop() 并发时
 * 读 std::thread 对象的 data race（那些路径本身也在 lifecycle_latch_ 外读取）。
 */
thread_local const ReplicaServer *tls_server_thread = nullptr;

}  // namespace

//===----------------------------------------------------------------------===//
// SocketHandle
//===----------------------------------------------------------------------===//

SocketHandle::~SocketHandle() { Reset(); }

SocketHandle::SocketHandle(SocketHandle &&other) noexcept : value_(other.Release()) {}

auto SocketHandle::operator=(SocketHandle &&other) noexcept -> SocketHandle & {
  if (this != &other) {
    Reset(other.Release());
  }
  return *this;
}

auto SocketHandle::Release() -> std::uintptr_t {
  const auto value = value_;
  value_ = 0;
  return value;
}

void SocketHandle::Reset(std::uintptr_t value) {
  if (value_ != 0) {
    CloseSocket(static_cast<Socket>(value_));
  }
  value_ = value;
}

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
  listen_socket_.Reset(static_cast<std::uintptr_t>(listener));
  started_at_ = std::chrono::steady_clock::now();
  thread_ = std::thread([this]() { ServeLoop(); });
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

// S5c：follower 侧 AppendEntries 方法体已迁到 RaftNode（RaftNode::AppendEntries；doc12 目标名），
// 锁结构（apply_latch_ 全程 / latch_ 短持 / 锁外 WAL 组提交 / 结尾 ApplyCommitted）逐字保留；
// 这里只保留一行转发，ServeConnection 的调用面与锁时序都不变。
auto ReplicaServer::Apply(const AppendEntriesRequest &request) -> AppendEntriesReply {
  return raft_node_.AppendEntries(request);
}

void ReplicaServer::ServeLoop() {
  tls_server_thread = this;  // B6/T05：标记线程归属（accept 线程不得回调 Stop/Shutdown）
  while (!stop_) {
    sockaddr_in peer{};
    int peer_length = sizeof(peer);
    const auto listener = static_cast<Socket>(listen_socket_.Get());
    if (listener == kInvalidSocket || !WaitReadable(listener, kAcceptPollMs)) {
      continue;  // 没有新连接：回到 while 顶部检查 stop_
    }
    Socket connection =
        accept(listener, reinterpret_cast<sockaddr *>(&peer), reinterpret_cast<socklen_t *>(&peer_length));
    if (connection == kInvalidSocket) {
      if (stop_) {
        break;
      }
      continue;
    }
    // 服务端连接也设超时：客户端半死时，读线程不会永久挂住。
    SetSocketTimeouts(connection, kSocketTimeoutMs, kSocketTimeoutMs);
    SetNoDelay(connection);

    // 背压：连接数超过上限时明确回 busy 再关闭，而不是无限 accept 之后把线程数撑爆。
    if (ConnectionCount() >= max_connections_.load()) {
      ByteWriter busy;
      busy.PutU8(1);  // reason: too many connections
      WriteFrame(connection, MsgType::kBusy, busy);
      rejected_++;
      rejected_total_.Inc();
      CloseSocket(connection);
      continue;
    }
    {
      std::scoped_lock lock(connections_latch_);
      connections_.emplace_back(static_cast<std::uintptr_t>(connection));
    }
    // 每个连接一个线程：leader 的长连接与状态查询的短连接互不阻塞。
    // 先把已经退出的 worker 收掉，否则状态查询跑一天就会攒下几万个 joinable 线程。
    ReapWorkers();
    auto done = std::make_shared<std::atomic<bool>>(false);
    workers_.push_back(Worker{std::thread([this, connection, done]() {
                                ServeConnection(static_cast<std::uintptr_t>(connection));
                                done->store(true);
                              }),
                              done});
  }
}

void ReplicaServer::ServeConnection(std::uintptr_t connection_value) {
  tls_server_thread = this;  // B6/T05：worker 线程不得回调本 server 的 Stop/StopRaft/Shutdown
  const auto connection = static_cast<Socket>(connection_value);
  std::string required_token;
  {
    std::scoped_lock lock(raft_node_.Latch());
    required_token = auth_token_;
  }
  if (!required_token.empty()) {
    MsgType type{};
    std::vector<char> body;
    std::string token;
    if (!ReadFrame(connection, &type, &body) || type != MsgType::kAuth || !DecodeAuth(body, &token) ||
        !ConstantTimeEquals(token, required_token)) {
      CloseSocket(connection);
      return;
    }
  }
  //===--------------------------------------------------------------------===//
  // C6：SQL RPC 协议会话状态（每个连接独立，worker 线程私有）
  //   - 没收到 kProtocolHello 的连接按 legacy v1 处理（旧 client 逐字节兼容）；
  //   - hello 成功后，后续 kSqlQuery 必须声明与协商版本一致，否则回明确错误并关连接。
  // 注意：Raft/控制面消息不经过这里，仍按原有固定编码，行为不变。
  //===--------------------------------------------------------------------===//
  std::uint32_t sql_session_version = kSqlRpcProtocolVersionV1;
  bool sql_protocol_negotiated = false;
  /** 给 kSqlQuery 写一个"明确错误"应答：encode_version 决定是否带 v2 尾字段。 */
  auto write_sql_error = [&](const std::string &error, std::uint32_t encode_version) -> bool {
    SqlReply error_reply;
    error_reply.success = false;
    error_reply.error = error;
    error_reply.protocol_version = encode_version;
    ByteWriter reply_body;
    EncodeSqlReply(error_reply, &reply_body);
    return WriteFrame(connection, MsgType::kSqlQueryReply, reply_body);
  };
  while (!stop_) {
    MsgType type{};
    std::vector<char> body;
    if (!ReadFrame(connection, &type, &body)) {
      break;  // 连接断开，或帧非法（magic/版本/长度超限）
    }
    requests_++;
    requests_total_.Inc();
    if (type == MsgType::kProtocolHello) {
      // C6：连接级版本协商。畸形 / 无交集 / 重复协商都回明确错误，然后关连接
      // （不能假装成功继续，否则后续 SqlRequest 的版本语义不可判定 = 静默错位）。
      ProtocolHelloRequest hello;
      ProtocolHelloReply hello_reply;
      hello_reply.server_min_version = kSqlRpcProtocolVersionMin;
      hello_reply.server_max_version = kSqlRpcProtocolVersionMax;
      if (!DecodeProtocolHello(body, &hello)) {
        hello_reply.ok = false;
        hello_reply.error = "malformed protocol hello frame: expect min_version(u32)+max_version(u32)";
      } else if (hello.min_version < kSqlRpcProtocolVersionMin || hello.min_version > hello.max_version) {
        hello_reply.ok = false;
        hello_reply.error = "invalid protocol version range: client [" + std::to_string(hello.min_version) + "," +
                            std::to_string(hello.max_version) + "], server [" +
                            std::to_string(kSqlRpcProtocolVersionMin) + "," +
                            std::to_string(kSqlRpcProtocolVersionMax) + "]";
      } else if (sql_protocol_negotiated) {
        hello_reply.ok = false;
        hello_reply.error =
            "duplicate protocol hello on one connection: already negotiated v" + std::to_string(sql_session_version);
      } else {
        const auto overlap_hi = std::min(hello.max_version, kSqlRpcProtocolVersionMax);
        if (overlap_hi < hello.min_version) {
          // server 区间与 client 区间无交集：明确报错，不猜测对方能接受哪个版本。
          hello_reply.ok = false;
          hello_reply.error = "no overlapping sql rpc protocol version: client [" + std::to_string(hello.min_version) +
                              "," + std::to_string(hello.max_version) + "], server [" +
                              std::to_string(kSqlRpcProtocolVersionMin) + "," +
                              std::to_string(kSqlRpcProtocolVersionMax) + "]";
        } else {
          // "server 返回 min"：取双方上界的较小值，且已保证落在 client 区间内。
          hello_reply.ok = true;
          hello_reply.agreed_version = overlap_hi;
          sql_session_version = overlap_hi;
          sql_protocol_negotiated = true;
        }
      }
      ByteWriter reply_body;
      EncodeProtocolReply(hello_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kProtocolReply, reply_body)) {
        break;
      }
      if (!hello_reply.ok) {
        break;  // 明确错误已送达；不继续用未知版本语义
      }
      continue;
    }
    if (type == MsgType::kStatusRequest) {
      const auto stats = Stats();
      ByteWriter reply;
      EncodeReplicaStats(stats, &reply);
      if (!WriteFrame(connection, MsgType::kStatusReply, reply)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kRequestVote) {
      RequestVoteRequest vote_request;
      if (!DecodeRequestVote(body, &vote_request)) {
        break;
      }
      const auto vote_reply = Vote(vote_request);
      ByteWriter reply_body;
      EncodeRequestVoteReply(vote_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kRequestVoteReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kInstallSnapshot) {
      SnapshotRequest snapshot;
      if (!DecodeSnapshotRequest(body, &snapshot)) {
        break;
      }
      const auto snapshot_reply = InstallSnapshot(snapshot);
      ByteWriter reply_body;
      EncodeSnapshotReply(snapshot_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kInstallSnapshotReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kInstallSnapshotChunk) {
      SnapshotChunkRequest chunk;
      if (!DecodeSnapshotChunk(body, &chunk)) {
        break;
      }
      const auto chunk_reply = InstallSnapshotChunk(chunk);
      ByteWriter reply_body;
      EncodeSnapshotChunkReply(chunk_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kInstallSnapshotChunkReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kPropose) {
      ProposeRequest propose;
      if (!DecodePropose(body, &propose)) {
        break;
      }
      const auto propose_reply = Propose(propose.payload, propose.lsn);
      ByteWriter reply_body;
      EncodeProposeReply(propose_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kProposeReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kQuery) {
      QueryRequest query;
      if (!DecodeQuery(body, &query)) {
        break;
      }
      const auto query_reply = Query(query);
      ByteWriter reply_body;
      EncodeQueryReply(query_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kQueryReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kSetPeerFaults) {
      PeerFaultsRequest faults;
      if (!DecodePeerFaults(body, &faults)) {
        break;
      }
      const auto faults_reply = SetPeerFaults(faults);
      ByteWriter reply_body;
      EncodePeerFaultsReply(faults_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kSetPeerFaultsReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kTakeSnapshot) {
      TakeSnapshotReply snapshot_reply;
      snapshot_reply.term = Term();
      snapshot_reply.index = TakeSnapshot();
      snapshot_reply.bytes = SnapshotBytes();
      snapshot_reply.success = snapshot_reply.index >= 0;
      ByteWriter reply_body;
      EncodeTakeSnapshotReply(snapshot_reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kTakeSnapshotReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type == MsgType::kSqlQuery) {
      // C6：版本判定规则（任何不匹配都必须回明确错误，禁止静默错位）：
      //   1) 未协商（老 client 或没发 hello）→ 只接受 legacy v1（缺失=1），回 legacy 应答；
      //   2) 已协商 vN → 请求声明版本必须恰好等于 N（v2 客户端一定带尾字段；缺失=1 说明
      //      对方以为是 v1，属于不匹配）；
      //   3) 请求体畸形 → 回 "malformed sql request" 错误后关连接。
      // 错误应答的编码版本用"本连接协商版本"（未协商=1），保证对方用同一套解码能读出 error。
      SqlRequest request;
      if (!DecodeSqlRequest(body, &request)) {
        // 畸形请求：给明确错误（老 client 解 legacy 应答也读得懂 error）；然后关连接。
        write_sql_error("malformed sql request frame: body does not match any supported layout", sql_session_version);
        break;
      }
      const auto encode_version = sql_protocol_negotiated ? sql_session_version : kSqlRpcProtocolVersionV1;
      if (!sql_protocol_negotiated && request.protocol_version != kSqlRpcProtocolVersionV1) {
        write_sql_error("sql rpc protocol version mismatch: request declares v" +
                            std::to_string(request.protocol_version) + " but this connection did not negotiate",
                        encode_version);
        break;
      }
      if (sql_protocol_negotiated && request.protocol_version != sql_session_version) {
        write_sql_error("sql rpc protocol version mismatch: negotiated v" + std::to_string(sql_session_version) +
                            " but request declares v" + std::to_string(request.protocol_version),
                        encode_version);
        break;
      }
      if (request.protocol_version < kSqlRpcProtocolVersionMin ||
          request.protocol_version > kSqlRpcProtocolVersionMax) {
        // 理论上前面两条已覆盖；保留为防御（未知版本绝不按当前语义执行）。
        write_sql_error("unsupported sql rpc protocol version " + std::to_string(request.protocol_version) +
                            " (supported [" + std::to_string(kSqlRpcProtocolVersionMin) + "," +
                            std::to_string(kSqlRpcProtocolVersionMax) + "])",
                        encode_version);
        break;
      }
      request.protocol_version = encode_version;  // handler 也能看到"本连接实际使用的版本"
      auto reply = HandleSql(request);
      reply.protocol_version = encode_version;
      ByteWriter reply_body;
      EncodeSqlReply(reply, &reply_body);
      if (!WriteFrame(connection, MsgType::kSqlQueryReply, reply_body)) {
        break;
      }
      continue;
    }
    if (type != MsgType::kAppendEntries) {
      break;  // 未知类型：不猜，直接关
    }
    AppendEntriesRequest request;
    if (!DecodeAppendRequest(body, &request)) {
      break;  // 畸形请求：关连接，绝不按声明去分配内存
    }

    const auto reply = Apply(request);
    ByteWriter reply_body;
    EncodeAppendReply(reply, &reply_body);
    if (!WriteFrame(connection, MsgType::kAppendReply, reply_body)) {
      break;
    }
  }
  // 连接结束：先把 fd 从 connections_ 里摘掉（Release 放弃所有权），再自己 close。
  // 少了这一步，SocketHandle 仍持有这个已经关掉的 fd 号：fd 号会被内核复用，
  // Stop() 再 close 一次就可能关掉别的线程刚建好的 socket（double close）。
  {
    std::scoped_lock lock(connections_latch_);
    for (auto it = connections_.begin(); it != connections_.end(); ++it) {
      if (it->Get() == connection_value) {
        it->Release();
        connections_.erase(it);
        break;
      }
    }
  }
  CloseSocket(connection);
}
//===----------------------------------------------------------------------===//
// TcpTransport
//===----------------------------------------------------------------------===//

TcpTransport::TcpTransport(std::vector<int> ports)
    : ports_(std::move(ports)),
      hosts_(ports_.size(), "127.0.0.1"),
      sockets_(ports_.size()),
      locks_(ports_.size()),
      sql_protocol_versions_(ports_.size(), 0),
      faults_(ports_.size()),
      fault_counters_(ports_.size(), 0) {
  EnsureWinsock();
}

TcpTransport::~TcpTransport() = default;

TcpTransport::RpcScope::~RpcScope() {
  const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
  transport_->RecordRpc(kind_, !failed_, elapsed);
}

auto TcpTransport::RpcCalls(RpcKind kind) const -> std::uint64_t {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? rpc_stats_[index].calls.Value() : 0;
}

auto TcpTransport::RpcErrors(RpcKind kind) const -> std::uint64_t {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? rpc_stats_[index].errors.Value() : 0;
}

auto TcpTransport::RpcCallsCounter(RpcKind kind) -> const Counter * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].calls : nullptr;
}

auto TcpTransport::RpcErrorsCounter(RpcKind kind) -> const Counter * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].errors : nullptr;
}

auto TcpTransport::RpcLatency(RpcKind kind) -> Histogram * {
  const auto index = static_cast<std::size_t>(kind);
  return index < rpc_stats_.size() ? &rpc_stats_[index].latency : nullptr;
}

void TcpTransport::RecordRpc(RpcKind kind, bool ok, double seconds) {
  const auto index = static_cast<std::size_t>(kind);
  if (index >= rpc_stats_.size()) {
    return;
  }
  auto &stat = rpc_stats_[index];
  stat.calls.Inc();
  if (!ok) {
    stat.errors.Inc();
  }
  stat.latency.Observe(seconds);
}

void TcpTransport::SetNetworkFaults(int peer, const NetworkFaults &faults) {
  std::scoped_lock lock(fault_latch_);
  if (peer < 0 || peer >= static_cast<int>(faults_.size())) {
    return;
  }
  faults_[static_cast<std::size_t>(peer)] = faults;
}

void TcpTransport::ClearNetworkFaults() {
  std::scoped_lock lock(fault_latch_);
  std::fill(faults_.begin(), faults_.end(), NetworkFaults{});
}

auto TcpTransport::ShouldDrop(int peer) -> bool {
  NetworkFaults faults;
  {
    std::scoped_lock lock(fault_latch_);
    if (peer < 0 || peer >= static_cast<int>(faults_.size())) {
      return false;
    }
    faults = faults_[static_cast<std::size_t>(peer)];
    if (faults.partition) {
      dropped_++;
      return true;
    }
    if (faults.drop_every_nth > 0) {
      auto &counter = fault_counters_[static_cast<std::size_t>(peer)];
      counter++;
      if (counter % static_cast<std::uint64_t>(faults.drop_every_nth) == 0) {
        dropped_++;
        return true;
      }
    }
  }
  if (faults.delay_ms > 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(faults.delay_ms));
  }
  return false;
}

void TcpTransport::SetPeerAddress(int node, std::string host, int port) {
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    return;
  }
  hosts_[static_cast<std::size_t>(node)] = std::move(host);
  ports_[static_cast<std::size_t>(node)] = port;
}

auto TcpTransport::Connect(int follower) -> std::uintptr_t {
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    return 0;
  }
  if (sockets_[follower].Valid()) {
    return sockets_[follower].Get();
  }
  const auto port = static_cast<uint16_t>(ports_[follower]);
  const auto &host = hosts_[follower];
  Socket connection = kInvalidSocket;
  // 优先按 IPv4 字面量解析；失败再走 getaddrinfo（K8s 里 peer 是 DNS 名）。
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (inet_pton(AF_INET, host.c_str(), &address.sin_addr) == 1) {
    connection = ConnectSocket(address, kConnectTimeoutMs);
  } else {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *result = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &result) == 0 && result != nullptr) {
      auto *resolved = reinterpret_cast<sockaddr_in *>(result->ai_addr);
      resolved->sin_port = htons(port);
      connection = ConnectSocket(*resolved, kConnectTimeoutMs);
      freeaddrinfo(result);
    }
  }
  if (connection == kInvalidSocket) {
    return 0;
  }
  sockets_[follower].Reset(static_cast<std::uintptr_t>(connection));
  // C6：新连接上的 SQL 协议版本未知（0），首次 SqlQuery 时再协商；老连接复用已有结果。
  sql_protocol_versions_[follower] = 0;
  if (!auth_token_.empty()) {
    ByteWriter auth_body;
    EncodeAuth(auth_token_, &auth_body);
    if (!WriteFrame(connection, MsgType::kAuth, auth_body)) {
      sockets_[follower].Reset();
      return 0;
    }
  }
  return sockets_[follower].Get();
}

auto TcpTransport::EnsureSqlProtocolVersion(int node, std::uintptr_t connection_value, SqlReply *reply)
    -> std::uintptr_t {
  auto &version_slot = sql_protocol_versions_[static_cast<std::size_t>(node)];
  if (version_slot != 0) {
    return connection_value;  // 本连接已协商过（1=legacy 回退，2=v2）
  }
  const auto connection = static_cast<Socket>(connection_value);
  auto fail_with = [&](std::string message) -> std::uintptr_t {
    if (reply != nullptr) {
      reply->success = false;
      reply->error = std::move(message);
    }
    return 0;
  };

  ProtocolHelloRequest hello;
  hello.min_version = kSqlRpcProtocolVersionMin;
  hello.max_version = kSqlRpcProtocolVersionMax;
  ByteWriter hello_body;
  EncodeProtocolHello(hello, &hello_body);
  if (!WriteFrame(connection, MsgType::kProtocolHello, hello_body)) {
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with("protocol hello write failed: cannot start sql rpc protocol negotiation");
  }

  MsgType reply_type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &reply_type, &reply_body) || reply_type != MsgType::kProtocolReply) {
    // 老 server 不认识 kProtocolHello：按旧行为直接关连接。重建连接并回退 legacy v1
    // （v1 编码与 C6 之前逐字节一致，老 server 的严格解码可以继续工作）。
    sockets_[node].Reset();
    version_slot = 0;
    const auto reconnected = Connect(node);
    if (reconnected == 0) {
      return fail_with("protocol negotiation failed: legacy fallback reconnect failed");
    }
    version_slot = static_cast<int>(kSqlRpcProtocolVersionV1);
    return reconnected;
  }

  ProtocolHelloReply hello_reply;
  if (!DecodeProtocolReply(reply_body, &hello_reply)) {
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with("malformed protocol reply: server response is not a valid kProtocolReply body");
  }
  if (!hello_reply.ok) {
    // 新 server 明确拒绝（无交集/重复协商等）：直接上报，绝不静默降级成 v1。
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with(hello_reply.error.empty() ? std::string("protocol version mismatch: server rejected negotiation")
                                               : "protocol version mismatch: " + hello_reply.error);
  }
  if (hello_reply.agreed_version < hello.min_version || hello_reply.agreed_version > hello.max_version) {
    sockets_[node].Reset();
    version_slot = 0;
    return fail_with("protocol version mismatch: server agreed v" + std::to_string(hello_reply.agreed_version) +
                     " outside client range [" + std::to_string(hello.min_version) + "," +
                     std::to_string(hello.max_version) + "]");
  }
  version_slot = static_cast<int>(hello_reply.agreed_version);
  return connection_value;
}

void TcpTransport::Warmup() {
  for (int follower = 0; follower < static_cast<int>(ports_.size()); ++follower) {
    std::scoped_lock lock(locks_[follower]);
    Connect(follower);
  }
}

auto TcpTransport::Propose(int node, const std::string &payload, lsn_t lsn, ProposeReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kPropose};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ProposeRequest request;
  request.payload = payload;
  request.lsn = lsn;
  ByteWriter body;
  EncodePropose(request, &body);
  if (!WriteFrame(connection, MsgType::kPropose, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kProposeReply ||
      !DecodeProposeReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::Query(int node, const QueryRequest &request, QueryReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kQuery};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  EncodeQuery(request, &body);
  if (!WriteFrame(connection, MsgType::kQuery, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kQueryReply ||
      !DecodeQueryReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::SetPeerFaults(int node, const PeerFaultsRequest &request, PeerFaultsReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kFaults};
  if (node < 0 || node >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  EncodePeerFaults(request, &body);
  if (!WriteFrame(connection, MsgType::kSetPeerFaults, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kSetPeerFaultsReply ||
      !DecodePeerFaultsReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::InstallSnapshot(int follower, const SnapshotRequest &request, SnapshotReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kInstallSnapshot};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  if (!EncodeSnapshotRequest(request, &body)) {
    rpc_scope.Fail();
    return false;
  }
  if (!WriteFrame(connection, MsgType::kInstallSnapshot, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kInstallSnapshotReply ||
      !DecodeSnapshotReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::InstallSnapshotChunk(int follower, const SnapshotChunkRequest &request, SnapshotChunkReply *reply)
    -> bool {
  RpcScope rpc_scope{this, RpcKind::kInstallChunk};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter body;
  if (!EncodeSnapshotChunk(request, &body)) {
    rpc_scope.Fail();
    return false;
  }
  if (!WriteFrame(connection, MsgType::kInstallSnapshotChunk, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kInstallSnapshotChunkReply ||
      !DecodeSnapshotChunkReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::RequestVote(int follower, const RequestVoteRequest &request, RequestVoteReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kVote};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  SocketTimeoutScope timeout_scope{connection};
  SetSocketTimeouts(connection, kVoteTimeoutMs, kVoteTimeoutMs);

  ByteWriter body;
  EncodeRequestVote(request, &body);
  if (!WriteFrame(connection, MsgType::kRequestVote, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kRequestVoteReply ||
      !DecodeRequestVoteReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::TakeSnapshot(int node, TakeSnapshotReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kTakeSnapshot};
  if (node < 0 || node >= static_cast<int>(ports_.size()) || reply == nullptr) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  ByteWriter body;
  if (!WriteFrame(connection, MsgType::kTakeSnapshot, body)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kTakeSnapshotReply ||
      !DecodeTakeSnapshotReply(reply_body, reply)) {
    sockets_[node].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::SqlQuery(int node, const SqlRequest &request, SqlReply *reply) -> bool {
  RpcScope rpc_scope{this, RpcKind::kSql};
  if (node < 0 || node >= static_cast<int>(ports_.size()) || reply == nullptr) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(node)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[node]);
  const auto socket_value = Connect(node);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  // C6：首次使用本连接前做版本协商；老 server 会回退 v1，新 server 协商 v2。
  // 回退路径会重建连接，因此必须使用返回的 socket，不能继续用上面的 socket_value。
  const auto negotiated_socket = EnsureSqlProtocolVersion(node, socket_value, reply);
  if (negotiated_socket == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto negotiated = sql_protocol_versions_[node];
  // 版本由连接协商决定；调用方填的 protocol_version 不参与编码（避免"声明一套、发另一套"）。
  SqlRequest effective_request = request;
  effective_request.protocol_version = static_cast<std::uint32_t>(negotiated);
  const auto connection = static_cast<Socket>(negotiated_socket);
  ByteWriter body;
  EncodeSqlRequest(effective_request, &body);
  if (!WriteFrame(connection, MsgType::kSqlQuery, body)) {
    sockets_[node].Reset();
    sql_protocol_versions_[node] = 0;
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kSqlQueryReply ||
      !DecodeSqlReply(reply_body, reply)) {
    sockets_[node].Reset();
    sql_protocol_versions_[node] = 0;
    rpc_scope.Fail();
    return false;
  }
  // C6：应答版本必须与本连接协商版本一致；否则明确报错（不静默使用错位解析结果）。
  if (static_cast<std::uint32_t>(negotiated) != reply->protocol_version) {
    reply->success = false;
    reply->error = "sql rpc protocol version mismatch: connection negotiated v" + std::to_string(negotiated) +
                   " but reply declares v" + std::to_string(reply->protocol_version);
    sockets_[node].Reset();
    sql_protocol_versions_[node] = 0;
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::QueryStats(int follower, ReplicaStats *stats) -> bool {
  RpcScope rpc_scope{this, RpcKind::kStats};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);

  ByteWriter request;
  if (!WriteFrame(connection, MsgType::kStatusRequest, request)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> body;
  if (!ReadFrame(connection, &type, &body) || type != MsgType::kStatusReply || !DecodeReplicaStats(body, stats)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  return true;
}

auto TcpTransport::QueryStatus(int follower, int *log_size, int *commit_index) -> bool {
  ReplicaStats stats;
  if (!QueryStats(follower, &stats)) {
    return false;
  }
  if (log_size != nullptr) {
    *log_size = stats.log_size;
  }
  if (commit_index != nullptr) {
    *commit_index = stats.commit_index;
  }
  return true;
}

auto TcpTransport::Probe(int port, int timeout_ms) -> bool {
  EnsureWinsock();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Socket connection = ConnectSocket(address, 200);
    if (connection != kInvalidSocket) {
      CloseSocket(connection);
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return false;
}

auto TcpTransport::SendAppendEntries(int follower, const AppendEntriesRequest &request, AppendEntriesReply *reply)
    -> bool {
  RpcScope rpc_scope{this, RpcKind::kAppend};
  if (follower < 0 || follower >= static_cast<int>(ports_.size())) {
    rpc_scope.Fail();
    return false;
  }
  if (ShouldDrop(follower)) {
    rpc_scope.Fail();
    return false;
  }
  ByteWriter body;
  if (!EncodeAppendRequest(request, &body)) {
    return false;  // 本地就拒绝，省得发一个对端必然拒绝的包
  }
  std::scoped_lock lock(locks_[follower]);
  const auto socket_value = Connect(follower);
  if (socket_value == 0) {
    rpc_scope.Fail();
    return false;
  }
  const auto connection = static_cast<Socket>(socket_value);
  SocketTimeoutScope timeout_scope{connection};
  SetSocketTimeouts(connection, kAppendTimeoutMs, kAppendTimeoutMs);

  if (!WriteFrame(connection, MsgType::kAppendEntries, body)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  MsgType type{};
  std::vector<char> reply_body;
  if (!ReadFrame(connection, &type, &reply_body) || type != MsgType::kAppendReply) {
    sockets_[follower].Reset();  // 对端说 busy / 回了别的类型：这条连接不能复用
    rpc_scope.Fail();
    return false;
  }
  if (!DecodeAppendReply(reply_body, reply)) {
    sockets_[follower].Reset();
    rpc_scope.Fail();
    return false;
  }
  sends_++;
  return true;
}

}  // namespace bustub::replication
