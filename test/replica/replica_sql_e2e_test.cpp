//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// replica_sql_e2e_test.cpp
//
// Identification: test/replica/replica_sql_e2e_test.cpp
//
// Phase 5 S6：3 节点 SQL 集群端到端测试（真实 loopback TCP，复用既有集群测试风格）。
//
// 与 test/recovery/chunked_snapshot_test.cpp / multi_node_test.cpp 的差别：
//   - 集群不是手工 new ReplicaServer + 逐 setter 装配，而是每个节点都走
//     ReplicaBuilder::WithOwnedRuntime()（Phase 5 的 production 装配路径：
//     SQL 状态机 / 分段 WAL / 快照存储 / hard state / TcpTransport / SQL 服务
//     全部由 Builder 创建并移交 ReplicaApp 拥有）；
//   - 客户端请求走 TcpTransport 的 SqlQuery（wire RPC），验证 SQL 复制链路。
//
// 覆盖：
//   1. 3 节点选主；
//   2. SQL 写（CREATE TABLE + INSERT）经 leader 的 Raft 日志复制到两个 follower，
//      follower 用 min_apply_index + kFollowerReadIndex 读回数据（SQL 复制）；
//   3. 停掉一个 follower → leader 继续提交并打快照 → 用空目录重建该 follower，
//      它必须通过 leader 的 InstallSnapshot（分块）追上，并在追平后能本地 SQL 查询
//      （快照追平）。
//      为了让"必须走 InstallSnapshot"在 Windows 切主下仍然确定成立（P6 S7 flake 根因：
//      快照后换 leader，新 leader 日志未压缩 → 重建节点靠普通日志复制追平、不装快照），
//      两个存活节点都会在追平提交点后各自打一份快照，使任意新 leader 的日志 base 都
//      已越过起点，空目录节点只能安装快照。
//
// 测试边界：3 个节点都是 in-process ReplicaApp（不是独立进程），端口从 35xxx 起探测；
// 所有目录在 temp 下按用例名清空，可重复运行。
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <atomic>
#include <chrono>  // NOLINT
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "bustub_replica/replica_app.h"
#include "bustub_replica/replica_builder.h"
#include "gtest/gtest.h"
#include "replication/client_messages.h"
#include "replication/metrics.h"
#include "replication/raft_types.h"
#include "replication/tcp_transport.h"

namespace bustub::replica {

namespace {

// ── 通用测试工具 ────────────────────────────────────────────────────────────

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return predicate();
}

/**
 * 快照追平等待窗口：用 WaitUntil 轮询（20ms/次）而不是固定 sleep，超时后失败并打印诊断。
 *
 * Windows 上分块快照传输 + 线程调度明显更慢（P6 S7：30s 窗口 3 轮仅 1 绿），放宽到 120s；
 * Linux 保持 30s。两者都是**有限等待**，不会无限重试/挂死。
 */
#if defined(_WIN32)
constexpr int kSnapshotCatchUpTimeoutMs = 120000;
/** 看门狗必须覆盖"最长快照追平等待 + 其余步骤"，否则 Windows 上会先被看门狗 abort。 */
constexpr int kE2EWatchdogTimeoutMs = 240000;
#else
constexpr int kSnapshotCatchUpTimeoutMs = 30000;
constexpr int kE2EWatchdogTimeoutMs = 120000;
#endif

/** 端口探测（与既有集群测试同一手法）：临时 ReplicaServer 试 bind 后立刻释放。 */
auto PickFreePort(int base_port) -> int {
  for (int port = base_port; port < base_port + 40; port++) {
    replication::ReplicaServer probe{0, port};
    if (probe.Start()) {
      return port;
    }
  }
  return -1;
}

/** 临时目录（先清空，保证用例跨次运行可重复）。 */
auto TempDir(const std::string &name) -> std::string {
  const auto dir = std::filesystem::temp_directory_path() / "bustub_replica_sql_e2e_test" / name;
  std::error_code error;
  std::filesystem::remove_all(dir, error);
  std::filesystem::create_directories(dir);
  return dir.string();
}

class HangWatchdog {
 public:
  HangWatchdog(std::chrono::milliseconds timeout, std::string what) : what_(std::move(what)) {
    thread_ = std::thread([this, timeout]() {
      const auto deadline = std::chrono::steady_clock::now() + timeout;
      while (!done_.load(std::memory_order_relaxed)) {
        if (std::chrono::steady_clock::now() >= deadline) {
          std::fprintf(stderr, "\n[replica_sql_e2e_test] watchdog timeout: %s\n", what_.c_str());
          std::fflush(stderr);
          std::abort();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      }
    });
  }
  ~HangWatchdog() { Disarm(); }
  HangWatchdog(const HangWatchdog &) = delete;
  auto operator=(const HangWatchdog &) -> HangWatchdog & = delete;

  void Disarm() {
    done_.store(true, std::memory_order_relaxed);
    if (thread_.joinable()) {
      thread_.join();
    }
  }

 private:
  std::string what_;
  std::atomic<bool> done_{false};
  std::thread thread_;
};

// ── 集群装配 ────────────────────────────────────────────────────────────────

/** 单节点 SQL 配置（Builder owned-runtime 路径：路径齐全 → WAL/快照/hard state 都由 Builder 创建）。 */
auto MakeSqlConfig(const std::string &root, int node_id, const std::vector<int> &ports)
    -> replication::ReplicaConfig {
  const auto node_dir = (std::filesystem::path(root) / ("node" + std::to_string(node_id))).string();
  replication::ReplicaConfig config;
  config.node_id = node_id;
  config.port = ports[static_cast<std::size_t>(node_id)];
  config.peers = ports;
  config.state_machine = "sql";
  config.db_path = (std::filesystem::path(node_dir) / "bustub.db").string();
  config.data_dir = (std::filesystem::path(node_dir) / "raft").string();
  config.snapshot_dir = (std::filesystem::path(node_dir) / "snap").string();
  config.hard_state_path = (std::filesystem::path(node_dir) / "hard_state.bin").string();
  // 选主/心跳取小值，缩短 e2e 时间；仍满足 election_timeout >= 2 * heartbeat。
  config.election_timeout_ms = 300;
  config.heartbeat_ms = 50;
  return config;
}

auto BuildSqlApp(const replication::ReplicaConfig &config, std::string *error) -> std::unique_ptr<ReplicaApp> {
  ReplicaBuilder builder;
  builder.WithConfig(config).WithOwnedRuntime();
  return builder.Build(error);
}

/** 当前唯一 leader 的下标；没有/不唯一返回 -1。 */
auto LeaderIndex(const std::vector<std::unique_ptr<ReplicaApp>> &apps) -> int {
  int leader = -1;
  for (int i = 0; i < static_cast<int>(apps.size()); i++) {
    if (apps[static_cast<std::size_t>(i)] == nullptr) {
      continue;
    }
    if (apps[static_cast<std::size_t>(i)]->Server().GetRole() != replication::Role::LEADER) {
      continue;
    }
    if (leader >= 0) {
      return -1;  // 多 leader = 仍不稳定，继续等
    }
    leader = i;
  }
  return leader;
}

/** 失败诊断：把每个节点的 role/term/commit/last_applied 打出来（只在断言失败时使用）。 */
auto DescribeCluster(const std::vector<std::unique_ptr<ReplicaApp>> &apps) -> std::string {
  std::string text;
  for (int i = 0; i < static_cast<int>(apps.size()); i++) {
    text += "node" + std::to_string(i) + "{";
    if (apps[static_cast<std::size_t>(i)] == nullptr) {
      text += "null} ";
      continue;
    }
    auto &server = apps[static_cast<std::size_t>(i)]->Server();
    text += std::string("role=") + replication::RoleName(server.GetRole()) + ",term=" + std::to_string(server.Term()) +
            ",commit=" + std::to_string(server.CommitIndex()) + ",applied=" + std::to_string(server.LastApplied()) +
            ",log=" + std::to_string(server.LogSize()) + ",state=" + apps[static_cast<std::size_t>(i)]->StateName() +
            "} ";
  }
  return text;
}

/**
 * 从 `MetricsRegistry::Render()` 的 Prometheus 文本里取一条 series 的整数值；找不到返回 -1。
 * 只在失败诊断里用（快照发送进度没有公有访问器，只能从已注册指标读取）。
 */
auto MetricValue(const std::string &metrics_text, const std::string &series) -> long long {
  const std::string key = series + " ";
  const auto position = metrics_text.find(key);
  if (position == std::string::npos) {
    return -1;
  }
  const auto value_begin = position + key.size();
  char *end = nullptr;
  const long long value = std::strtoll(metrics_text.c_str() + value_begin, &end, 10);
  return end == metrics_text.c_str() + value_begin ? -1 : value;
}

/** 拼一条 Prometheus series；labels 顺序与 tcp_transport.cpp 注册时一致（node="<id>"）。 */
auto MetricSeries(const char *name, int node) -> std::string {
  return std::string(name) + "{node=\"" + std::to_string(node) + "\"}";
}

/**
 * 快照追平超时诊断（只在 WaitUntil 失败时调用，避免成功路径刷日志）：
 *   - snapshot_send = leader 当前要发送的快照 index（SnapshotService 的发送标号）；
 *   - offset = leader 已发送的快照字节/块数（发送进度，用已注册指标近似 snapshot_offset_）；
 *   - next / match = leader 侧记录的该 peer 的 next_index / match_index；
 *   - follower = 重建节点已安装的 snapshot / last_applied（本地实际追平进度）。
 */
auto DescribeSnapshotCatchUp(const std::vector<std::unique_ptr<ReplicaApp>> &apps, int down_node, int snapshot_index)
    -> std::string {
  std::ostringstream text;
  text << "快照追平超时（" << kSnapshotCatchUpTimeoutMs << "ms）：snapshot_send=" << snapshot_index;
  const int leader = LeaderIndex(apps);
  if (leader < 0) {
    text << " leader=none";
  } else {
    auto &server = apps[static_cast<std::size_t>(leader)]->Server();
    text << " leader=node" << leader << "{snapshot=" << server.SnapshotIndex()
         << ",snapshot_bytes=" << server.SnapshotBytes() << ",commit=" << server.CommitIndex()
         << ",log=" << server.LogSize() << "}";
    replication::MetricsRegistry *leader_metrics = apps[static_cast<std::size_t>(leader)]->Metrics();
    if (leader_metrics != nullptr) {
      const auto rendered = leader_metrics->Render();
      text << " offset{bytes_sent=" << MetricValue(rendered, MetricSeries("raft_snapshot_bytes_sent_total", leader))
           << ",chunks=" << MetricValue(rendered, MetricSeries("raft_snapshot_chunks_total", leader)) << "}";
    }
    text << " next=" << server.PeerNextIndex(down_node) << " match=" << server.PeerMatchIndex(down_node)
         << " last_ack_seconds=" << server.PeerLastAckSeconds(down_node);
  }
  const auto &follower = apps[static_cast<std::size_t>(down_node)];
  if (follower == nullptr) {
    text << " follower=node" << down_node << "{null}";
  } else {
    auto &server = follower->Server();
    text << " follower=node" << down_node << "{snapshot=" << server.SnapshotIndex()
         << ",snapshot_bytes=" << server.SnapshotBytes() << ",last_applied=" << server.LastApplied()
         << ",commit=" << server.CommitIndex() << ",log=" << server.LogSize() << "}";
    replication::MetricsRegistry *follower_metrics = follower->Metrics();
    if (follower_metrics != nullptr) {
      const auto rendered = follower_metrics->Render();
      text << " installs=" << MetricValue(rendered, MetricSeries("raft_install_snapshots_total", down_node));
    }
  }
  return text.str();
}

/** 所有存活节点的 LastApplied 都追上 leader 的 CommitIndex。 */
auto AllApplied(const std::vector<std::unique_ptr<ReplicaApp>> &apps) -> bool {
  const int leader = LeaderIndex(apps);
  if (leader < 0) {
    return false;
  }
  const int commit_index = apps[static_cast<std::size_t>(leader)]->Server().CommitIndex();
  for (const auto &app : apps) {
    if (app == nullptr) {
      continue;
    }
    if (app->Server().LastApplied() < commit_index) {
      return false;
    }
  }
  return true;
}

/** SQL 输出行数（sql_state_machine_test 的 CountRows 同款口径：按换行计行）。 */
auto CountRows(const std::string &output) -> std::size_t {
  std::size_t rows = 0;
  for (const char character : output) {
    if (character == '\n') {
      rows++;
    }
  }
  return rows;
}

}  // namespace

// ────────────────────────────────────────────────────────────────────────────
// 3 节点 SQL：复制 + 快照追平
// ────────────────────────────────────────────────────────────────────────────

TEST(ReplicaSqlE2ETest, ThreeNodesReplicateSqlAndCatchUpBySnapshot) {
  HangWatchdog watchdog(std::chrono::milliseconds(kE2EWatchdogTimeoutMs),
                        "3 节点 SQL e2e（选主/复制/快照追平/停机）");

  const auto root = TempDir("three_nodes");
  std::vector<int> ports;
  for (int i = 0; i < 3; i++) {
    const int port = PickFreePort(35300 + i * 10);
    ASSERT_GT(port, 0);
    ports.push_back(port);
  }

  // ── 1. 三个节点都走 Builder owned-runtime 装配并启动 ─────────────────────
  std::vector<std::unique_ptr<ReplicaApp>> apps(3);
  std::string error;
  for (int i = 0; i < 3; i++) {
    apps[static_cast<std::size_t>(i)] = BuildSqlApp(MakeSqlConfig(root, i, ports), &error);
    ASSERT_NE(apps[static_cast<std::size_t>(i)], nullptr) << "node" << i << ": " << error;
    ASSERT_TRUE(apps[static_cast<std::size_t>(i)]->Start(&error)) << "node" << i << ": " << error;
    EXPECT_TRUE(apps[static_cast<std::size_t>(i)]->OwnedRuntime().tcp_transport != nullptr)
        << "owned runtime 必须创建真实 TcpTransport";
  }

  ASSERT_TRUE(WaitUntil([&apps] { return LeaderIndex(apps) >= 0; }, 15000))
      << "15s 内没有选出唯一 leader：" << DescribeCluster(apps);
  const int leader = LeaderIndex(apps);
  ASSERT_GE(leader, 0);
  ASSERT_TRUE(WaitUntil(
                  [&apps] {
                    const int current_leader = LeaderIndex(apps);
                    return current_leader >= 0 && apps[static_cast<std::size_t>(current_leader)]
                                                     ->Server()
                                                     .CurrentTermCommitted();
                  },
                  10000))
      << "leader 的本任期 no-op 没有提交：" << DescribeCluster(apps);

  // 客户端：与 multi_node_test 同款，用 TcpTransport 走真实 wire RPC。
  replication::TcpTransport client{ports};
  std::uint64_t next_request_id = 1;

  auto write_sql = [&](const std::string &sql) -> bool {
    for (int attempt = 0; attempt < 200; attempt++) {
      const int current_leader = LeaderIndex(apps);
      if (current_leader < 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      replication::SqlRequest request;
      request.request_id = next_request_id;  // 同一逻辑写重试时复用 id：状态机按 request_id 去重
      request.sql = sql;
      replication::SqlReply reply;
      if (!client.SqlQuery(current_leader, request, &reply)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        continue;
      }
      if (reply.success) {
        next_request_id++;
        return true;
      }
      // 切主窗口：.not_leader 时等下一轮，用同一个 request_id 重试（去重是幂等的）。
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
  };

  // follower 读：min_apply_index 保证"已经 Apply 到读点"，再由 follower 本地执行只读 SQL。
  // 说明：复用同一个 client 时，对端重启（端口重 bind）会让缓存的 socket 变成半关闭；
  // 第一次 WriteFrame 失败会 Reset 并在下一次重连，所以这里做有限重试。
  auto read_sql_on = [&](int node, const std::string &sql, std::uint64_t min_apply_index,
                         replication::SqlReply *reply) -> bool {
    for (int attempt = 0; attempt < 100; attempt++) {
      replication::SqlRequest request;
      request.request_id = 0;
      request.sql = sql;
      request.allow_follower_read = true;
      request.read_policy = replication::SqlReadPolicy::kFollowerReadIndex;
      request.min_apply_index = min_apply_index;
      if (client.SqlQuery(node, request, reply) && reply->success) {
        return true;
      }
      // not_ready = 还没 apply 到读点；其余 = 连接/切主窗口：都短暂等待后重试。
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
  };

  // ── 2. SQL 写 + 复制到两个 follower ─────────────────────────────────────
  ASSERT_TRUE(write_sql("CREATE TABLE t(v int);")) << "CREATE TABLE 没有提交";
  for (int value = 1; value <= 8; value++) {
    ASSERT_TRUE(write_sql("INSERT INTO t VALUES (" + std::to_string(value) + ");")) << "INSERT " << value;
  }
  ASSERT_TRUE(WaitUntil([&apps] { return AllApplied(apps); }, 15000))
      << "follower 没有追上 leader 的 commit：" << DescribeCluster(apps);

  {
    const int current_leader = LeaderIndex(apps);
    ASSERT_GE(current_leader, 0);
    const auto commit_index = static_cast<std::uint64_t>(
        apps[static_cast<std::size_t>(current_leader)]->Server().CommitIndex());
    for (int node = 0; node < 3; node++) {
      if (node == current_leader) {
        continue;
      }
      replication::SqlReply reply;
      ASSERT_TRUE(read_sql_on(node, "SELECT * FROM t;", commit_index, &reply))
          << "follower " << node << " 的 SQL RPC 失败";
      ASSERT_TRUE(reply.success) << "follower " << node << " 读失败: " << reply.error;
      EXPECT_EQ(CountRows(reply.output), std::size_t{8}) << "follower " << node << " 的行数不对:\n" << reply.output;
      EXPECT_NE(reply.output.find("8"), std::string::npos) << reply.output;
    }
  }

  // ── 3. 停一个 follower，继续提交，然后 leader 打快照 ────────────────────
  int live_leader = LeaderIndex(apps);
  ASSERT_GE(live_leader, 0) << DescribeCluster(apps);
  int down_node = -1;
  for (int node = 0; node < 3; node++) {
    if (node != live_leader) {
      down_node = node;
      break;
    }
  }
  ASSERT_GE(down_node, 0);
  apps[static_cast<std::size_t>(down_node)]->Stop();
  EXPECT_EQ(apps[static_cast<std::size_t>(down_node)]->State(), ReplicaAppState::kStopped);
  apps[static_cast<std::size_t>(down_node)].reset();  // 模拟进程退出（关闭 DB/WAL/端口）
  std::error_code remove_error;
  std::filesystem::remove_all(std::filesystem::path(root) / ("node" + std::to_string(down_node)), remove_error);

  // quorum 2/3 仍然够：继续写 4 行（其中 9 是切主窗口后仍必须成功的第一条）。
  for (int value = 9; value <= 12; value++) {
    ASSERT_TRUE(write_sql("INSERT INTO t VALUES (" + std::to_string(value) + ");")) << "INSERT " << value;
  }
  ASSERT_TRUE(WaitUntil(
                  [&apps] {
                    const int current_leader = LeaderIndex(apps);
                    return current_leader >= 0 && apps[static_cast<std::size_t>(current_leader)]
                                                      ->Server()
                                                      .LastApplied() == apps[static_cast<std::size_t>(current_leader)]
                                                                           ->Server()
                                                                           .CommitIndex();
                  },
                  15000))
      << "leader 的状态机没有追平提交点：" << DescribeCluster(apps);

  // 快照必须打在"当前 leader"上（4 次写入期间 leader 可能已经换人）。
  // P6 S7 Windows flake 根因：快照后偶发切主，若新 leader 是"日志没被压缩过"的节点，
  // 空目录重建的 follower 会靠普通 AppendEntries 追平、永远不安装快照，原断言
  // （follower SnapshotIndex >= snapshot_index）就会误报超时。修复不靠放宽断言：
  // 让两个存活节点都先追平提交点、再各自打一份快照 —— 之后无论谁当 leader，其日志
  // base 都 >= 快照点，空目录重建节点只能靠 InstallSnapshot（分块）追平，断言重新确定性。
  ASSERT_TRUE(WaitUntil([&apps] { return AllApplied(apps); }, 15000))
      << "打快照前存活节点没有追平 leader 提交点：" << DescribeCluster(apps);
  live_leader = LeaderIndex(apps);
  ASSERT_GE(live_leader, 0) << DescribeCluster(apps);
  int mirror_node = -1;
  for (int node = 0; node < 3; node++) {
    if (node != live_leader && node != down_node) {
      mirror_node = node;
      break;
    }
  }
  ASSERT_GE(mirror_node, 0) << DescribeCluster(apps);
  const int snapshot_index = apps[static_cast<std::size_t>(live_leader)]->Server().TakeSnapshot();
  ASSERT_GT(snapshot_index, 0) << "leader 打快照失败（SQL 状态机 / SnapshotStore 未装配）";
  EXPECT_GE(snapshot_index, 10);
  EXPECT_GE(apps[static_cast<std::size_t>(live_leader)]->Server().SnapshotIndex(), snapshot_index);
  // 另一个存活节点也打一份快照（follower 允许打快照，纯本地 SnapshotStore 操作）。
  const int mirror_snapshot_index = apps[static_cast<std::size_t>(mirror_node)]->Server().TakeSnapshot();
  ASSERT_GT(mirror_snapshot_index, 0) << "node" << mirror_node << " 打快照失败（保证切主后仍必须走 InstallSnapshot）";
  EXPECT_GE(mirror_snapshot_index, 10);
  // 追平目标取两份快照的较小值：两个存活节点的日志 base 都 >= 它，重建节点必须安装快照。
  const int catch_up_target = std::min(snapshot_index, mirror_snapshot_index);

  // ── 4. 空目录重建被停节点：靠 InstallSnapshot 分块追平 ──────────────────
  apps[static_cast<std::size_t>(down_node)] = BuildSqlApp(MakeSqlConfig(root, down_node, ports), &error);
  ASSERT_NE(apps[static_cast<std::size_t>(down_node)], nullptr) << error;
  ASSERT_TRUE(apps[static_cast<std::size_t>(down_node)]->Start(&error)) << error;

  ASSERT_TRUE(WaitUntil(
      [&apps, down_node, catch_up_target] {
        const auto &app = apps[static_cast<std::size_t>(down_node)];
        return app != nullptr && app->Server().SnapshotIndex() >= catch_up_target &&
               app->Server().LastApplied() >= catch_up_target;
      },
      kSnapshotCatchUpTimeoutMs))
      << DescribeSnapshotCatchUp(apps, down_node, catch_up_target) << "；cluster{" << DescribeCluster(apps) << "}";

  // 追平后它能在本地读回全部 12 行（快照里是 SQL 状态机的整库 checkpoint）。
  {
    const int current_leader = LeaderIndex(apps);
    ASSERT_GE(current_leader, 0);
    const auto commit_index = static_cast<std::uint64_t>(
        apps[static_cast<std::size_t>(current_leader)]->Server().CommitIndex());
    replication::SqlReply reply;
    ASSERT_TRUE(read_sql_on(down_node, "SELECT * FROM t;", commit_index, &reply))
        << "重建节点 SQL RPC 失败：" << reply.error;
    ASSERT_TRUE(reply.success) << "重建节点读失败: " << reply.error;
    EXPECT_EQ(CountRows(reply.output), std::size_t{12}) << "快照追平后行数不对:\n" << reply.output;
    EXPECT_NE(reply.output.find("12"), std::string::npos) << reply.output;
  }

  // ── 5. 停机：顺序与 App 契约一致（幂等）────────────────────────────────
  for (auto &app : apps) {
    if (app != nullptr) {
      app->Stop();
      EXPECT_EQ(app->State(), ReplicaAppState::kStopped);
      app->Stop();
    }
  }
  watchdog.Disarm();
}

}  // namespace bustub::replica
