//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_sql_e2e_test.cpp
//
// M4 end-to-end: three real `bustub-replica --membership` SQL processes (owned
// SQL runtime, DynamicTcpTransport) with real TCP SQL RPCs + real raftctl admin
// commands:
//   1. 3-voter SQL cluster: CREATE TABLE / INSERT / SELECT; request_id dedup;
//      SQL follower read with a leader read_index;
//   2. leader snapshot (config-carrying v2 snapshot) -> empty-disk learners
//      100/101 join via --join, catch up and are promoted to 5 voters (simple);
//   3. kill leader -> new leader keeps serving; ACKed rows survive; restart;
//   4. --remove 100,101 -> 5 -> 3 voters; rows survive;
//   5. learner 102 joins, --replace <leader>=102 (3 -> 3): old leader is retired
//      (no SQL read/write including follower reads), restart stays retired;
//   6. all along: already-ACKed SQL rows stay visible and consistent on the new
//      leader after each membership change / leader kill / restart.
//
// Run mode: POSIX only (fork/exec of build-linux/bin/bustub-replica + raftctl).
// Windows skips this test (same policy as membership_e2e_test).
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <string>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#include "gtest/gtest.h"

#if !defined(_WIN32)
#include <sys/wait.h>
#include <unistd.h>
#include <csignal>

#include "../support/crash_harness.h"
#include "replication/client_messages.h"
#include "replication/dynamic_tcp_transport.h"
#include "replication/membership.h"
#include "replication/membership_messages.h"
#include "replication/tcp_client_transport.h"
#include "replication/tcp_transport.h"
#endif

namespace bustub::replication {

#if defined(_WIN32)
TEST(MembershipSqlE2eTest, ThreeNodesSqlJoinPromoteRemoveReplace) {
  GTEST_SKIP() << "SQL 成员模式 e2e 需要 POSIX fork/exec + 真实 bustub-replica/raftctl";
}
#else

namespace {

constexpr int kRoleLeader = 2;

auto ReadAll(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

auto FindTool(const char *name) -> std::string {
  const auto self = bustub::replica::test::CrashHarness::SelfExecutablePath();
  if (self.empty()) {
    return "";
  }
  auto candidate = std::filesystem::path(self).parent_path().parent_path() / "bin" / name;
  std::error_code error;
  return std::filesystem::exists(candidate, error) ? candidate.string() : "";
}

auto PickPort(int base_port) -> int {
  for (int port = base_port; port < base_port + 60; port++) {
    ReplicaServer probe{0, port};
    if (probe.Start()) {
      probe.Stop();
      return port;
    }
  }
  return -1;
}

auto WaitUntil(const std::function<bool()> &predicate, int timeout_ms) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (predicate()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  return predicate();
}

auto DecodeBlob(const std::vector<char> &blob, MembershipConfig *config) -> bool {
  if (blob.empty()) {
    return false;
  }
  std::string error;
  return DecodeMembershipConfig(std::string(blob.begin(), blob.end()), config, &error);
}

auto EndpointText(const ReplicaEndpoint &endpoint) -> std::string {
  return endpoint.host + ":" + std::to_string(endpoint.port);
}

auto CountOutputLines(const std::string &output) -> int {
  int lines = 0;
  std::size_t start = 0;
  while (start < output.size()) {
    const auto end = output.find('\n', start);
    const auto stop = end == std::string::npos ? output.size() : end;
    if (stop > start) {
      lines++;
    }
    start = end == std::string::npos ? output.size() : end + 1;
  }
  return lines;
}

class Daemons {
 public:
  ~Daemons() { StopAll(); }

  auto Spawn(const std::vector<std::string> &args, const std::string &log_path) -> int {
    std::fflush(nullptr);  // do not duplicate the parent's stdio buffers into the child
    const pid_t pid = fork();
    if (pid == 0) {
      (void)std::freopen("/dev/null", "r", stdin);
      (void)std::freopen(log_path.c_str(), "w", stdout);
      (void)std::freopen(log_path.c_str(), "w", stderr);
      std::vector<char *> argv;
      argv.reserve(args.size() + 1);
      for (const auto &arg : args) {
        argv.push_back(const_cast<char *>(arg.c_str()));
      }
      argv.push_back(nullptr);
      execv(args[0].c_str(), argv.data());
      _exit(127);
    }
    if (pid > 0) {
      pids_.push_back(pid);
    }
    return static_cast<int>(pid);
  }

  void Stop(int pid) {
    if (pid <= 0) {
      return;
    }
    kill(pid, SIGKILL);
    int status = 0;
    (void)waitpid(static_cast<pid_t>(pid), &status, 0);
    for (auto it = pids_.begin(); it != pids_.end(); ++it) {
      if (*it == pid) {
        pids_.erase(it);
        break;
      }
    }
  }

  void StopAll() {
    for (const int pid : pids_) {
      kill(pid, SIGKILL);
      int status = 0;
      (void)waitpid(static_cast<pid_t>(pid), &status, 0);
    }
    pids_.clear();
  }

 private:
  std::vector<int> pids_;
};

/**
 * In-test SQL client: discovers the leader + ReplicaId -> port map from real
 * membership status RPCs, then sends SQL over the existing TcpTransport
 * (SQL protocol negotiation + v2 frames). Each call opens a fresh connection
 * so a killed/restarted node is picked up immediately.
 */
class SqlClient {
 public:
  explicit SqlClient(std::string token) : rpc_(0), token_(std::move(token)) {
    rpc_.SetAuthToken(token_);
    client_id_ = "m4-sql-e2e-" + std::to_string(static_cast<long long>(getpid()));
  }

  void AddEndpoint(const ReplicaEndpoint &endpoint) { endpoints_.push_back(endpoint); }

  auto LeaderId() const -> int { return leader_id_; }

  auto Refresh() -> bool {
    int best_revision = -1;
    int discovered_leader = -1;
    std::map<int, int> best_ports;
    for (const auto &endpoint : endpoints_) {
      MembershipStatusReply status;
      if (!rpc_.MembershipStatusAt(endpoint.host, endpoint.port, &status) || !status.success) {
        continue;
      }
      if (status.role == kRoleLeader) {
        discovered_leader = status.node_id;
      }
      MembershipConfig config;
      const bool ok = DecodeBlob(status.committed_config, &config) || DecodeBlob(status.latest_config, &config);
      if (!ok || config.revision <= best_revision) {
        continue;
      }
      best_revision = config.revision;
      best_ports.clear();
      for (const auto &member : config.members) {
        best_ports[member.id] = member.endpoint.port;
      }
    }
    if (discovered_leader < 0 || best_ports.empty()) {
      return false;
    }
    leader_id_ = discovered_leader;
    port_by_id_ = std::move(best_ports);
    return true;
  }

  /** Send one logical SQL statement to the current leader, retrying on not_leader/timeout with the SAME request_id. */
  auto ExecuteOnLeader(const std::string &sql, SqlReply *reply, int timeout_ms, std::uint64_t fixed_request_id = 0)
      -> bool {
    const std::uint64_t request_id = fixed_request_id != 0 ? fixed_request_id : next_request_id_++;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      bool fatal = false;
      if (TryLeaderOnce(sql, request_id, reply, &fatal)) {
        return true;
      }
      if (fatal) {
        return false;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
  }

  /** Follower read: leader read_index first, then min_apply_index wait + local SQL on `follower_id`. */
  auto TryFollowerRead(int follower_id, const std::string &sql, SqlReply *reply, int timeout_ms) -> bool {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      if (!Refresh()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
      SqlRequest index_request;
      index_request.request_id = next_request_id_++;
      index_request.client_id = client_id_;
      index_request.request_read_index = true;
      SqlReply index_reply;
      if (!Send(leader_id_, index_request, &index_reply) || !index_reply.success) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        continue;
      }
      SqlRequest request;
      request.request_id = next_request_id_++;
      request.client_id = client_id_;
      request.sql = sql;
      request.allow_follower_read = true;
      request.read_policy = SqlReadPolicy::kFollowerReadIndex;
      request.min_apply_index = index_reply.read_index;
      if (Send(follower_id, request, reply) && reply->success) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return false;
  }

  /** Raw SQL RPC to a known id/port (used to probe retired nodes that are no longer in the config). */
  auto RawRequest(int replica_id, int port, const SqlRequest &request, SqlReply *reply) -> bool {
    return SendWithPorts(replica_id, port, request, reply);
  }

  auto NextRequestId() -> std::uint64_t { return next_request_id_++; }
  auto ClientId() const -> const std::string & { return client_id_; }

 private:
  /** One attempt against the currently discovered leader; *fatal = deterministic SQL error. */
  auto TryLeaderOnce(const std::string &sql, std::uint64_t request_id, SqlReply *reply, bool *fatal) -> bool {
    *fatal = false;
    if (!Refresh()) {
      return false;
    }
    SqlRequest request;
    request.request_id = request_id;
    request.client_id = client_id_;
    request.sql = sql;
    if (!Send(leader_id_, request, reply)) {
      return false;
    }
    if (reply->success) {
      return true;
    }
    *fatal = !reply->not_leader && !reply->error.empty();
    return false;
  }

  auto Send(int id, const SqlRequest &request, SqlReply *reply) -> bool {
    auto it = port_by_id_.find(id);
    if (it == port_by_id_.end()) {
      return false;
    }
    return SendWithPorts(id, it->second, request, reply);
  }

  auto SendWithPorts(int id, int port, const SqlRequest &request, SqlReply *reply) -> bool {
    if (id < 0 || port <= 0) {
      return false;
    }
    std::vector<int> ports(static_cast<std::size_t>(id) + 1, 0);
    ports[static_cast<std::size_t>(id)] = port;
    TcpTransport transport(ports);
    if (!token_.empty()) {
      transport.SetAuthToken(token_);
    }
    TcpClientTransport client(&transport);
    SqlRequest outgoing = request;
    outgoing.protocol_version = kSqlRpcProtocolVersionV1;  // negotiated by TcpTransport
    return client.SqlQuery(id, outgoing, reply);
  }

  DynamicTcpTransport rpc_;
  std::string token_;
  std::string client_id_;
  std::vector<ReplicaEndpoint> endpoints_;
  std::map<int, int> port_by_id_;
  int leader_id_{-1};
  std::uint64_t next_request_id_{1};
};

class SqlE2eCluster {
 public:
  auto Init() -> bool {
    replica_ = FindTool("bustub-replica");
    raftctl_ = FindTool("raftctl");
    if (replica_.empty() || raftctl_.empty()) {
      std::fprintf(stderr, "missing bustub-replica/raftctl binaries (build tools first)\n");
      return false;
    }
    root_ =
        (std::filesystem::temp_directory_path() / ("bustub_membership_sql_e2e_" + std::to_string(getpid()))).string();
    std::error_code error;
    std::filesystem::remove_all(root_, error);
    std::filesystem::create_directories(root_, error);
    const int base = 30000 + (static_cast<int>(getpid()) % 80) * 20;
    for (int i = 0; i < 6; i++) {
      ports_.push_back(PickPort(base + i * 3));
      if (ports_[i] <= 0) {
        return false;
      }
    }
    token_ = "m4-sql-secret";
    for (int i = 0; i < 3; i++) {
      seeds_.push_back(ReplicaEndpoint{"127.0.0.1", ports_[i]});
    }
    return true;
  }

  auto Run() -> bool {
    if (!StartThreeAndVerifySql()) {
      return false;
    }
    if (!SnapshotAndJoinLearners()) {
      return false;
    }
    if (!PromoteAndVerifySql()) {
      return false;
    }
    if (!KillLeaderRestartAndVerifySql()) {
      return false;
    }
    if (!RemoveTwoAndVerifySql()) {
      return false;
    }
    return Join102ReplaceLeaderAndVerify();
  }

 private:
  auto PortForId(int id) const -> int {
    if (id >= 0 && id < 3) {
      return ports_[static_cast<std::size_t>(id)];
    }
    if (id == 100) {
      return ports_[3];
    }
    if (id == 101) {
      return ports_[4];
    }
    if (id == 102) {
      return ports_[5];
    }
    return 0;
  }

  auto EndpointForId(int id) const -> ReplicaEndpoint { return ReplicaEndpoint{"127.0.0.1", PortForId(id)}; }

  auto NodeDirs(int id) const -> std::vector<std::string> {
    const std::string node = std::to_string(id);
    return {"--db",           root_ + "/db-" + node + "/bustub.db",
            "--raft-data",    root_ + "/wal-" + node,
            "--snapshot-dir", root_ + "/snap-" + node,
            "--hard-state",   root_ + "/hs-" + node + ".bin"};
  }

  auto VoterArgs(int id) const -> std::vector<std::string> {
    std::vector<std::string> args{replica_,           "--membership", "--id",
                                  std::to_string(id), "--port",       std::to_string(PortForId(id)),
                                  "--peers",          PeersText(),    "--advertise-host",
                                  "127.0.0.1"};
    AppendTailArgs(&args, id);
    return args;
  }

  auto JoinArgs(int id, int seed_port) const -> std::vector<std::string> {
    std::vector<std::string> args{replica_,
                                  "--membership",
                                  "--join",
                                  "127.0.0.1:" + std::to_string(seed_port),
                                  "--id",
                                  std::to_string(id),
                                  "--port",
                                  std::to_string(PortForId(id)),
                                  "--advertise-host",
                                  "127.0.0.1"};
    AppendTailArgs(&args, id);
    return args;
  }

  /** Restart from disk with an empty --peers/--join: recovery must adopt the disk config (or stay retired). */
  auto RestartArgs(int id) const -> std::vector<std::string> {
    std::vector<std::string> args{replica_,           "--membership", "--id",
                                  std::to_string(id), "--port",       std::to_string(PortForId(id)),
                                  "--advertise-host", "127.0.0.1"};
    AppendTailArgs(&args, id);
    return args;
  }

  auto PeersText() const -> std::string {
    return std::to_string(ports_[0]) + "," + std::to_string(ports_[1]) + "," + std::to_string(ports_[2]);
  }

  void AppendTailArgs(std::vector<std::string> *args, int id) const {
    const auto dirs = NodeDirs(id);
    args->insert(args->end(), dirs.begin(), dirs.end());
    args->insert(args->end(), {"--auth-token", token_, "--serve", "--wait-ms", "200"});
  }

  auto SpawnNode(int id, const std::vector<std::string> &args) -> bool {
    std::string log = root_ + "/node-" + std::to_string(id) + "-" + std::to_string(spawn_seq_++) + ".log";
    const int pid = daemons_.Spawn(args, log);
    if (pid <= 0) {
      return false;
    }
    pids_[id] = pid;
    return true;
  }

  void StopNode(int id) {
    auto it = pids_.find(id);
    if (it == pids_.end()) {
      return;
    }
    daemons_.Stop(it->second);
    pids_.erase(it);
  }

  auto RunRaftctl(const std::vector<std::string> &args, std::string *output) -> int {
    std::vector<std::string> full{raftctl_, "--auth-token", token_};
    full.insert(full.end(), args.begin(), args.end());
    const std::string log_path = root_ + "/last_raftctl.log";
    std::string command;
    for (std::size_t i = 0; i < full.size(); i++) {
      command += (i == 0 ? "\"" : " '") + full[i] + (i == 0 ? "\"" : "'");
    }
    command += " > \"" + log_path + "\" 2>&1";
    const int rc = std::system(command.c_str());
    *output = ReadAll(log_path);
    return rc == -1 ? -1 : (WIFEXITED(rc) ? WEXITSTATUS(rc) : 128);
  }

  auto StatusAt(const ReplicaEndpoint &endpoint, MembershipStatusReply *reply) -> bool {
    DynamicTcpTransport rpc{0};
    rpc.SetAuthToken(token_);
    return rpc.MembershipStatusAt(endpoint.host, endpoint.port, reply) && reply->success;
  }

  auto WaitLeader(const std::vector<ReplicaEndpoint> &endpoints, int timeout_ms) -> ReplicaEndpoint {
    ReplicaEndpoint leader;
    WaitUntil(
        [&] {
          for (const auto &endpoint : endpoints) {
            DynamicTcpTransport rpc{0};
            rpc.SetAuthToken(token_);
            ReplicaStats stats;
            if (rpc.QueryStatsAt(endpoint.host, endpoint.port, &stats) && stats.role == kRoleLeader) {
              leader = endpoint;
              return true;
            }
          }
          return false;
        },
        timeout_ms);
    return leader;
  }

  auto WaitStableMembers(const std::vector<int> &ids, int min_revision, const std::vector<int> &voters,
                         const std::vector<int> &learners, int timeout_ms) -> bool {
    const bool ok = WaitUntil(
        [&] {
          for (const int id : ids) {
            MembershipStatusReply status;
            if (!StatusAt(EndpointForId(id), &status)) {
              return false;
            }
            MembershipConfig latest;
            MembershipConfig committed;
            MembershipConfig applied;
            if (!DecodeBlob(status.latest_config, &latest) || !DecodeBlob(status.committed_config, &committed) ||
                !DecodeBlob(status.applied_config, &applied)) {
              return false;
            }
            if (latest.joint || committed.joint || applied.joint || committed.revision < min_revision ||
                committed.revision != latest.revision || committed.revision != applied.revision ||
                committed.index != latest.index || committed.index != applied.index || status.has_pending_config ||
                committed.VoterIds() != voters || committed.LearnerIds() != learners) {
              return false;
            }
          }
          return true;
        },
        timeout_ms);
    if (!ok) {
      std::fprintf(stderr, "WaitStableMembers(ids=%zu rev>=%d) timed out\n", ids.size(), min_revision);
      DumpStatuses(ids);
    }
    return ok;
  }

  auto WaitAppliedRevision(const ReplicaEndpoint &endpoint, int min_revision, int timeout_ms) -> bool {
    return WaitUntil(
        [&] {
          MembershipStatusReply status;
          MembershipConfig applied;
          return StatusAt(endpoint, &status) && DecodeBlob(status.applied_config, &applied) && !applied.joint &&
                 applied.revision >= min_revision;
        },
        timeout_ms);
  }

  auto WaitLearnersCaughtUp(const ReplicaEndpoint &leader, const std::vector<int> &learner_ids, int timeout_ms)
      -> bool {
    const bool ok = WaitUntil(
        [&] {
          MembershipStatusReply status;
          if (!StatusAt(leader, &status)) {
            return false;
          }
          for (const int id : learner_ids) {
            if (!LearnerCaughtUp(status, id)) {
              return false;
            }
          }
          return true;
        },
        timeout_ms);
    if (!ok) {
      std::string text;
      RunRaftctl({"--endpoint", EndpointText(leader), "--membership"}, &text);
      std::fprintf(stderr, "WaitLearnersCaughtUp timed out at %s:\n%s\n", EndpointText(leader).c_str(), text.c_str());
    }
    return ok;
  }

  auto LearnerCaughtUp(const MembershipStatusReply &status, int id) const -> bool {
    for (const auto &peer : status.peers) {
      if (peer.id == id && peer.role == 1 && peer.lag_entries == 0) {
        return true;
      }
    }
    return false;
  }

  void DumpStatuses(const std::vector<int> &ids) {
    for (const int id : ids) {
      std::string text;
      RunRaftctl({"--endpoint", EndpointText(EndpointForId(id)), "--membership"}, &text);
      std::fprintf(stderr, "--- membership status of id %d ---\n%s\n", id, text.c_str());
    }
  }

  auto SqlOk(const std::string &sql, int timeout_ms = 10000) -> bool {
    SqlReply reply;
    if (sql_client_.ExecuteOnLeader(sql, &reply, timeout_ms)) {
      return true;
    }
    std::fprintf(stderr, "SQL failed: %s (error=%s not_leader=%d)\n", sql.c_str(), reply.error.c_str(),
                 reply.not_leader ? 1 : 0);
    return false;
  }

  auto SqlSelectRows(int expected_rows, int timeout_ms = 10000) -> std::string {
    const std::string sql = "SELECT * FROM t";
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string last_output;
    while (std::chrono::steady_clock::now() < deadline) {
      SqlReply reply;
      if (sql_client_.ExecuteOnLeader(sql, &reply, 2000) && CountOutputLines(reply.output) == expected_rows) {
        return reply.output;
      }
      last_output = reply.output;
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::fprintf(stderr, "SQL SELECT expected %d rows, last output: [%s]\n", expected_rows, last_output.c_str());
    return "";
  }

  auto TakeLeaderSnapshot(const ReplicaEndpoint &leader) -> bool {
    std::string output;
    const int rc = RunRaftctl({"--endpoint", EndpointText(leader), "--snapshot"}, &output);
    if (rc != 0 || output.find("snapshot index=") == std::string::npos) {
      std::fprintf(stderr, "leader snapshot failed: %s\n", output.c_str());
      return false;
    }
    return true;
  }

  auto StartThreeAndVerifySql() -> bool {
    for (int id = 0; id < 3; id++) {
      if (!SpawnNode(id, VoterArgs(id))) {
        return false;
      }
    }
    const ReplicaEndpoint leader = WaitLeader(seeds_, 20000);
    if (leader.port == 0) {
      std::fprintf(stderr, "no SQL membership leader elected\n");
      return false;
    }
    sql_client_.AddEndpoint(seeds_[0]);
    sql_client_.AddEndpoint(seeds_[1]);
    sql_client_.AddEndpoint(seeds_[2]);
    if (!SqlOk("CREATE TABLE t(id INT, v VARCHAR(32))", 15000)) {
      return false;
    }
    if (!SqlOk("INSERT INTO t VALUES (1, 'one')") || !SqlOk("INSERT INTO t VALUES (2, 'two')")) {
      return false;
    }
    const std::string rows = SqlSelectRows(2);
    return !rows.empty() && rows.find("one") != std::string::npos && rows.find("two") != std::string::npos;
  }

  auto JoinLearner(int id, int seed_port, int expected_revision, const std::vector<int> &learners,
                   const std::vector<int> &voters) -> bool {
    if (!SpawnNode(id, JoinArgs(id, seed_port))) {
      return false;
    }
    const ReplicaEndpoint endpoint = EndpointForId(id);
    sql_client_.AddEndpoint(endpoint);
    const ReplicaEndpoint leader = WaitLeader(seeds_, 15000);
    const std::vector<int> ids{0, 1, 2, id};
    if (leader.port == 0 || !WaitStableMembers(ids, expected_revision, voters, learners, 25000)) {
      return false;
    }
    if (!WaitLearnersCaughtUp(leader, learners, 25000) || !WaitAppliedRevision(endpoint, expected_revision, 25000)) {
      return false;
    }
    MembershipStatusReply status;
    if (!StatusAt(endpoint, &status)) {
      return false;
    }
    MembershipConfig applied;
    if (!DecodeBlob(status.applied_config, &applied) || !applied.IsMember(id)) {
      return false;
    }
    std::printf("learner %d joined and caught up: revision=%d snapshot=%d\n", id, applied.revision,
                status.snapshot_index);
    return true;
  }

  auto SnapshotAndJoinLearners() -> bool {
    const ReplicaEndpoint leader = WaitLeader(seeds_, 15000);
    if (leader.port == 0 || !TakeLeaderSnapshot(leader)) {
      return false;
    }
    // rev1 -> rev2 (learner 100); snapshot before join forces snapshot + log tail catch-up.
    if (!JoinLearner(100, seeds_[0].port, 2, {100}, {0, 1, 2})) {
      return false;
    }
    // rev2 -> rev3 (learner 101).
    return JoinLearner(101, seeds_[1].port, 3, {100, 101}, {0, 1, 2});
  }

  auto PromoteAndVerifySql() -> bool {
    const ReplicaEndpoint leader = WaitLeader(seeds_, 15000);
    if (leader.port == 0) {
      return false;
    }
    std::string output;
    const int rc = RunRaftctl(
        {"--endpoint", EndpointText(leader), "--promote", "100,101", "--wait-change", "--timeout-ms", "25000"},
        &output);
    if (rc != 0 || output.find("promote ok ids=100,101") == std::string::npos ||
        output.find("change committed revision=5") == std::string::npos) {
      std::fprintf(stderr, "raftctl --promote failed (rc=%d): %s\n", rc, output.c_str());
      return false;
    }
    const std::vector<int> all{0, 1, 2, 100, 101};
    if (!WaitStableMembers(all, 5, all, {}, 25000)) {
      return false;
    }
    return VerifySqlAfterPromoteJson();
  }

  auto VerifySqlAfterPromoteJson() -> bool {
    const std::vector<int> all{0, 1, 2, 100, 101};
    if (!SqlOk("INSERT INTO t VALUES (3, 'three')")) {
      return false;
    }
    const std::string rows = SqlSelectRows(3);
    if (rows.empty() || rows.find("three") == std::string::npos) {
      return false;
    }
    // request_id dedup: resend the exact same (client_id, request_id) INSERT twice.
    SqlReply first;
    SqlReply second;
    const std::uint64_t fixed_id = sql_client_.NextRequestId();
    if (!sql_client_.ExecuteOnLeader("INSERT INTO t VALUES (4, 'dup')", &first, 8000, fixed_id) ||
        !sql_client_.ExecuteOnLeader("INSERT INTO t VALUES (4, 'dup')", &second, 8000, fixed_id)) {
      std::fprintf(stderr, "dedup INSERT failed: %s / %s\n", first.error.c_str(), second.error.c_str());
      return false;
    }
    const std::string rows4 = SqlSelectRows(4);
    if (rows4.empty() || rows4.find("dup") == std::string::npos) {
      return false;
    }
    // Follower read (leader read_index -> follower min_apply_index local SQL) on a real voter follower.
    const int leader_id = sql_client_.Refresh() ? sql_client_.LeaderId() : -1;
    int follower_id = -1;
    for (const int id : all) {
      if (id != leader_id) {
        follower_id = id;
        break;
      }
    }
    SqlReply read_reply;
    if (follower_id < 0 || !sql_client_.TryFollowerRead(follower_id, "SELECT * FROM t", &read_reply, 10000)) {
      std::fprintf(stderr, "SQL follower read on id %d failed: %s\n", follower_id, read_reply.error.c_str());
      return false;
    }
    if (read_reply.output.find("dup") == std::string::npos || CountOutputLines(read_reply.output) != 4) {
      std::fprintf(stderr, "SQL follower read output unexpected: [%s]\n", read_reply.output.c_str());
      return false;
    }
    return true;
  }

  auto KillLeaderRestartAndVerifySql() -> bool {
    if (!sql_client_.Refresh()) {
      return false;
    }
    const int leader_id = sql_client_.LeaderId();
    const std::vector<int> all{0, 1, 2, 100, 101};
    StopNode(leader_id);
    std::vector<ReplicaEndpoint> survivors;
    for (const int id : all) {
      if (id != leader_id) {
        survivors.push_back(EndpointForId(id));
      }
    }
    const ReplicaEndpoint new_leader = WaitLeader(survivors, 25000);
    if (new_leader.port == 0) {
      std::fprintf(stderr, "no leader after killing SQL leader %d\n", leader_id);
      return false;
    }
    if (!SqlOk("INSERT INTO t VALUES (5, 'after_kill')", 15000)) {
      return false;
    }
    const std::string rows5 = SqlSelectRows(5);
    if (rows5.empty() || rows5.find("one") == std::string::npos || rows5.find("after_kill") == std::string::npos) {
      return false;
    }
    // Restart the killed node from disk (no --join/--peers): it recovers config + state and catches up.
    if (!SpawnNode(leader_id, RestartArgs(leader_id))) {
      return false;
    }
    if (!WaitAppliedRevision(EndpointForId(leader_id), 5, 25000)) {
      std::fprintf(stderr, "restarted SQL node %d did not catch up to revision 5\n", leader_id);
      return false;
    }
    if (!SqlOk("INSERT INTO t VALUES (6, 'after_restart')", 15000)) {
      return false;
    }
    const std::string rows6 = SqlSelectRows(6);
    return !rows6.empty() && rows6.find("after_restart") != std::string::npos;
  }

  auto RemoveTwoAndVerifySql() -> bool {
    const std::vector<int> all{0, 1, 2, 100, 101};
    const ReplicaEndpoint leader = WaitLeader(AllEndpoints(all), 15000);
    if (leader.port == 0) {
      return false;
    }
    std::string output;
    const int rc = RunRaftctl(
        {"--endpoint", EndpointText(leader), "--remove", "100,101", "--wait-change", "--timeout-ms", "25000"}, &output);
    if (rc != 0 || output.find("remove ok ids=100,101") == std::string::npos ||
        output.find("change committed revision=7") == std::string::npos) {
      std::fprintf(stderr, "raftctl --remove 100,101 failed (rc=%d): %s\n", rc, output.c_str());
      return false;
    }
    if (!WaitStableMembers({0, 1, 2}, 7, {0, 1, 2}, {}, 25000)) {
      return false;
    }
    StopNode(100);
    StopNode(101);
    if (!SqlOk("INSERT INTO t VALUES (7, 'after_remove')", 15000)) {
      return false;
    }
    const std::string rows7 = SqlSelectRows(7);
    if (rows7.empty() || rows7.find("after_remove") == std::string::npos || rows7.find("one") == std::string::npos) {
      return false;
    }
    return true;
  }

  auto CheckRetiredSqlBlocked(int id, int port) -> bool {
    SqlRequest write;
    write.request_id = sql_client_.NextRequestId();
    write.client_id = sql_client_.ClientId();
    write.sql = "INSERT INTO t VALUES (99, 'retired_write')";
    SqlReply write_reply;
    if (sql_client_.RawRequest(id, port, write, &write_reply) && write_reply.success) {
      std::fprintf(stderr, "retired node %d still served a SQL write\n", id);
      return false;
    }
    SqlRequest read;
    read.request_id = sql_client_.NextRequestId();
    read.client_id = sql_client_.ClientId();
    read.sql = "SELECT * FROM t";
    read.allow_follower_read = true;
    read.read_policy = SqlReadPolicy::kFollowerReadIndex;
    read.min_apply_index = 1;
    SqlReply read_reply;
    if (sql_client_.RawRequest(id, port, read, &read_reply) && read_reply.success) {
      std::fprintf(stderr, "retired node %d still served a SQL follower read\n", id);
      return false;
    }
    return read_reply.error == "not_member" || read_reply.not_leader;
  }

  auto Join102ReplaceLeaderAndVerify() -> bool {
    const ReplicaEndpoint leader = WaitLeader(AllEndpoints({0, 1, 2}), 15000);
    if (leader.port == 0 || !JoinLearner(102, leader.port, 8, {102}, {0, 1, 2})) {
      return false;
    }
    const int old_leader_id = [&] {
      for (int id = 0; id < 3; id++) {
        if (PortForId(id) == leader.port) {
          return id;
        }
      }
      return -1;
    }();
    if (old_leader_id < 0) {
      return false;
    }
    std::vector<int> new_members;
    for (int id = 0; id < 3; id++) {
      if (id != old_leader_id) {
        new_members.push_back(id);
      }
    }
    new_members.push_back(102);
    std::string output;
    const std::string pairs = std::to_string(old_leader_id) + "=102";
    const int rc = RunRaftctl(
        {"--endpoint", EndpointText(leader), "--replace", pairs, "--wait-change", "--timeout-ms", "25000"}, &output);
    if (rc != 0 || output.find("replace ok pairs=" + pairs) == std::string::npos ||
        output.find("change committed revision=10") == std::string::npos) {
      std::fprintf(stderr, "raftctl --replace %s failed (rc=%d): %s\n", pairs.c_str(), rc, output.c_str());
      return false;
    }
    if (!WaitStableMembers(new_members, 10, new_members, {}, 25000)) {
      return false;
    }
    MembershipStatusReply retired_status;
    if (!WaitUntil(
            [&] {
              return StatusAt(EndpointForId(old_leader_id), &retired_status) && retired_status.retired &&
                     retired_status.role != kRoleLeader;
            },
            15000)) {
      std::fprintf(stderr, "old leader %d is not retired after replace\n", old_leader_id);
      return false;
    }
    if (!CheckRetiredSqlBlocked(old_leader_id, PortForId(old_leader_id))) {
      return false;
    }
    // Restart the retired old leader from disk: it must stay retired and never campaign.
    StopNode(old_leader_id);
    if (!SpawnNode(old_leader_id, RestartArgs(old_leader_id))) {
      return false;
    }
    if (!WaitUntil(
            [&] {
              MembershipStatusReply status;
              return StatusAt(EndpointForId(old_leader_id), &status) && status.retired && status.role != kRoleLeader;
            },
            20000)) {
      std::fprintf(stderr, "restarted old leader %d did not recover as retired\n", old_leader_id);
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    if (!CheckRetiredSqlBlocked(old_leader_id, PortForId(old_leader_id))) {
      return false;
    }
    const ReplicaEndpoint new_leader = WaitLeader(AllEndpoints(new_members), 15000);
    if (new_leader.port == 0 || new_leader.port == leader.port) {
      std::fprintf(stderr, "no new SQL leader after replacing the leader\n");
      return false;
    }
    if (!SqlOk("INSERT INTO t VALUES (8, 'after_replace')", 15000)) {
      return false;
    }
    const std::string rows8 = SqlSelectRows(8);
    if (rows8.empty() || rows8.find("one") == std::string::npos || rows8.find("after_remove") == std::string::npos ||
        rows8.find("after_replace") == std::string::npos) {
      return false;
    }
    return true;
  }

  auto AllEndpoints(const std::vector<int> &ids) const -> std::vector<ReplicaEndpoint> {
    std::vector<ReplicaEndpoint> endpoints;
    for (const int id : ids) {
      endpoints.push_back(EndpointForId(id));
    }
    return endpoints;
  }

  std::string replica_;
  std::string raftctl_;
  std::string root_;
  std::string token_;
  std::vector<int> ports_;
  std::vector<ReplicaEndpoint> seeds_;
  Daemons daemons_;
  std::map<int, int> pids_;
  int spawn_seq_{0};
  SqlClient sql_client_{"m4-sql-secret"};
};

}  // namespace

TEST(MembershipSqlE2eTest, ThreeNodesSqlJoinPromoteRemoveReplace) {
  SqlE2eCluster cluster;
  ASSERT_TRUE(cluster.Init());
  EXPECT_TRUE(cluster.Run());
}

#endif

}  // namespace bustub::replication
