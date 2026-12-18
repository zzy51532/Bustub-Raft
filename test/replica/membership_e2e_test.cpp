//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// membership_e2e_test.cpp
//
// M1 end-to-end: three real replicationd --membership processes, writes,
// snapshot + WAL compaction, empty-disk --join learner catches up via the
// config-carrying snapshot + log tail, raftctl --membership verification,
// learner/voter restarts recover config from disk.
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
#include "replication/tcp_transport.h"
#endif

namespace bustub::replication {

#if defined(_WIN32)
TEST(MembershipE2eTest, ThreeVotersSnapshotAndEmptyLearnerJoin) {
  GTEST_SKIP() << "成员模式 e2e 需要 POSIX fork/exec + 真实 replicationd/raftctl";
}
#else

namespace {

auto ReadAll(const std::string &path) -> std::string {
  std::ifstream input(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

auto Tail(const std::string &path) -> std::string {
  const std::string text = ReadAll(path);
  return text.size() > 2000 ? text.substr(text.size() - 2000) : text;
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

auto HasCaughtUpLine(const std::string &text, int id) -> bool {
  const std::string needle = "progress: id=" + std::to_string(id) + " ";
  std::size_t pos = text.find(needle);
  while (pos != std::string::npos) {
    const std::size_t line_end = text.find('\n', pos);
    const std::string line = text.substr(pos, line_end == std::string::npos ? std::string::npos : line_end - pos);
    if (line.find("lag=0 ") != std::string::npos) {
      return true;
    }
    pos = text.find(needle, pos + needle.size());
  }
  return false;
}

auto AllLearnersCaughtUp(const std::string &text, const std::vector<int> &learner_ids) -> bool {
  for (const int id : learner_ids) {
    if (!HasCaughtUpLine(text, id)) {
      return false;
    }
  }
  return true;
}

class Daemons {
 public:
  ~Daemons() { StopAll(); }
  auto Spawn(const std::vector<std::string> &args, const std::string &log_path) -> int {
    const pid_t pid = fork();
    if (pid == 0) {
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
      pids_[static_cast<int>(pid)] = pid;
    }
    return static_cast<int>(pid);
  }
  void Stop(int id) {
    const auto it = pids_.find(id);
    if (it == pids_.end()) {
      return;
    }
    const pid_t pid = it->second;
    pids_.erase(it);
    kill(pid, SIGTERM);
    for (int i = 0; i < 100; i++) {
      int status = 0;
      if (waitpid(pid, &status, WNOHANG) == pid) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    kill(pid, SIGKILL);
    int status = 0;
    (void)waitpid(pid, &status, 0);
  }
  void StopAll() {
    while (!pids_.empty()) {
      Stop(pids_.begin()->first);
    }
  }

 private:
  std::map<int, pid_t> pids_;
};

class E2eCluster {
 public:
  auto Init() -> bool {
    replicationd_ = FindTool("replicationd");
    raftctl_ = FindTool("raftctl");
    if (replicationd_.empty() || raftctl_.empty()) {
      std::fprintf(stderr, "missing replicationd/raftctl binaries (build them under build-linux/bin)\n");
      return false;
    }
    root_ = (std::filesystem::temp_directory_path() / ("bustub_membership_e2e_" + std::to_string(getpid()))).string();
    std::error_code error;
    std::filesystem::remove_all(root_, error);
    std::filesystem::create_directories(root_, error);
    const int base = 28000 + (static_cast<int>(getpid()) % 100) * 10;
    for (int i = 0; i < 6; i++) {
      ports_.push_back(PickPort(base + i));
      if (ports_[i] <= 0) {
        return false;
      }
    }
    for (int i = 0; i < 3; i++) {
      ReplicaEndpoint endpoint{"127.0.0.1", ports_[i]};
      seeds_.push_back(endpoint);
    }
    learner_endpoint_ = ReplicaEndpoint{"127.0.0.1", ports_[3]};
    return true;
  }

  auto VoterArgs(int id) -> std::vector<std::string> {
    std::vector<std::string> args{replicationd_,      "--membership", "--id",
                                  std::to_string(id), "--port",       std::to_string(ports_[id])};
    std::string peers;
    for (int i = 0; i < 3; i++) {
      peers += (i == 0 ? "" : ",") + std::to_string(i) + ":127.0.0.1:" + std::to_string(ports_[i]);
    }
    args.insert(args.end(), {"--peers", peers, "--advertise-host", "127.0.0.1", "--data-dir",
                             root_ + "/wal-" + std::to_string(id), "--hard-state", root_ + "/hs-" + std::to_string(id),
                             "--snapshot-dir", root_ + "/snap-" + std::to_string(id), "--state-machine", "kv",
                             "--auth-token", token_, "--snapshot-interval-ms", "0"});
    return args;
  }

  auto LearnerArgs(int id, bool join) -> std::vector<std::string> {
    const int port_index = id == 100 ? 3 : (id == 101 ? 4 : 5);
    std::vector<std::string> args{replicationd_,      "--membership", "--id",
                                  std::to_string(id), "--port",       std::to_string(ports_[port_index]),
                                  "--advertise-host", "127.0.0.1"};
    if (join) {
      args.insert(args.end(), {"--join", "127.0.0.1:" + std::to_string(ports_[0])});
    }
    args.insert(args.end(),
                {"--data-dir", root_ + "/wal-" + std::to_string(id), "--hard-state",
                 root_ + "/hs-" + std::to_string(id), "--snapshot-dir", root_ + "/snap-" + std::to_string(id),
                 "--state-machine", "kv", "--auth-token", token_, "--snapshot-interval-ms", "0"});
    return args;
  }

  auto VoterArgsNoBootstrap(int id) -> std::vector<std::string> {
    return {replicationd_,
            "--membership",
            "--id",
            std::to_string(id),
            "--port",
            std::to_string(ports_[id]),
            "--advertise-host",
            "127.0.0.1",
            "--data-dir",
            root_ + "/wal-" + std::to_string(id),
            "--hard-state",
            root_ + "/hs-" + std::to_string(id),
            "--snapshot-dir",
            root_ + "/snap-" + std::to_string(id),
            "--state-machine",
            "kv",
            "--auth-token",
            token_,
            "--snapshot-interval-ms",
            "0"};
  }

  auto RunTool(const std::vector<std::string> &input_args, std::string *output) -> int {
    std::vector<std::string> args = input_args;
    if (!args.empty() && args[0] == raftctl_) {
      args.insert(args.begin() + 1, {"--auth-token", token_});
    }
    const auto log_path = root_ + "/last_tool.log";
    std::string command;
    for (std::size_t i = 0; i < args.size(); i++) {
      const auto &arg = args[i];
      const bool is_tool = i == 0;
      command += is_tool ? "\"" + arg + "\"" : " '" + arg + "'";
    }
    command += " > \"" + log_path + "\" 2>&1";
    const int rc = std::system(command.c_str());
    *output = ReadAll(log_path);
    return rc == -1 ? -1 : (WIFEXITED(rc) ? WEXITSTATUS(rc) : 128);
  }

  auto WaitFor(const std::string &endpoint, const std::string &needle, int timeout_ms) -> bool {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string output;
    while (std::chrono::steady_clock::now() < deadline) {
      RunTool({raftctl_, "--endpoint", endpoint, "--membership"}, &output);
      if (output.find(needle) != std::string::npos) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::fprintf(stderr, "WaitFor(%s, %s) timed out; last output:\n%s\n", endpoint.c_str(), needle.c_str(),
                 output.c_str());
    return false;
  }

  auto FindLeader(const std::vector<ReplicaEndpoint> &endpoints, int timeout_ms) -> ReplicaEndpoint {
    std::vector<std::string> args{raftctl_};
    for (const auto &endpoint : endpoints) {
      args.push_back("--endpoint");
      args.push_back(FormatEndpoint(endpoint));
    }
    args.insert(args.end(), {"--wait-leader", "--timeout-ms", std::to_string(timeout_ms)});
    std::string output;
    const int rc = RunTool(args, &output);
    ReplicaEndpoint leader;
    if (rc == 0) {
      const auto line = output.substr(0, output.find('\n'));
      (void)ParseHostPort(line, &leader.host, &leader.port);
    }
    return leader;
  }

  auto MembershipText(const ReplicaEndpoint &endpoint, std::string *output) -> bool {
    return RunTool({raftctl_, "--endpoint", FormatEndpoint(endpoint), "--membership"}, output) == 0;
  }

  void StartVoters() {
    for (int i = 0; i < 3; i++) {
      const int id = daemons_.Spawn(VoterArgs(i), root_ + "/replicationd-" + std::to_string(i) + ".log");
      voter_pids_[i] = id;
    }
  }
  void StartVoter(int id) {
    voter_pids_[id] = daemons_.Spawn(VoterArgs(id), root_ + "/replicationd-" + std::to_string(id) + ".log");
  }
  void StartVoterNoBootstrap(int id) {
    voter_pids_[id] =
        daemons_.Spawn(VoterArgsNoBootstrap(id), root_ + "/replicationd-" + std::to_string(id) + ".restart.log");
  }

  void StartLearner(int id, bool join) {
    learner_pids_[id] = daemons_.Spawn(LearnerArgs(id, join), root_ + "/replicationd-" + std::to_string(id) + ".log");
  }

  void StopVoter(int id) { daemons_.Stop(voter_pids_[id]); }
  void StopLearner(int id) { daemons_.Stop(learner_pids_[id]); }

  auto Run() -> bool {
    if (!Init()) {
      return false;
    }
    StartVoters();
    ReplicaEndpoint leader = FindLeader(seeds_, 15000);
    if (leader.port == 0) {
      std::fprintf(stderr, "no leader elected\n");
      return false;
    }
    std::string output;
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--propose", "k=v1", "--count", "10"}, &output) != 0) {
      std::fprintf(stderr, "propose before snapshot failed at %s: %s\n", FormatEndpoint(leader).c_str(),
                   output.c_str());
      std::string st;
      RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--status"}, &st);
      std::fprintf(stderr, "status probe: %s\n", st.c_str());
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--snapshot"}, &output) != 0) {
      std::fprintf(stderr, "leader snapshot failed: %s\n", output.c_str());
      return false;
    }
    StartLearner(100, true);
    if (!WaitFor(FormatEndpoint(leader), "learners=100@127.0.0.1:" + std::to_string(ports_[3]), 15000)) {
      return false;
    }
    if (!WaitFor(FormatEndpoint(leader), "applied: revision=2", 15000)) {
      return false;
    }
    if (!WaitFor(FormatEndpoint(leader), "progress: id=100 role=learner", 15000)) {
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--propose", "after=join", "--count", "3"}, &output) !=
        0) {
      std::fprintf(stderr, "propose after join failed: %s\n", output.c_str());
      return false;
    }
    if (!WaitFor(FormatEndpoint(leader), "id=100 role=learner", 15000)) {
      return false;
    }
    std::string learner_text;
    if (!MembershipText(learner_endpoint_, &learner_text) ||
        learner_text.find("applied: revision=2") == std::string::npos ||
        learner_text.find("learners=100@127.0.0.1:" + std::to_string(ports_[3])) == std::string::npos ||
        learner_text.find("pending: none") == std::string::npos) {
      std::fprintf(stderr, "learner membership status unexpected:\n%s\n", learner_text.c_str());
      return false;
    }
    return VerifyLearnerSnapshotAndRestart(leader);
  }

  auto VerifyLearnerSnapshotAndRestart(ReplicaEndpoint leader) -> bool {
    std::string output;
    // learner 自己打一份带 CONFIG(rev2) 的快照并压缩本地 WAL，然后不带 --join 重启验证磁盘恢复。
    // --port 模式（旧路径）在目标不是 leader 时会回退到第一个可达节点，用来让 learner 自己打快照。
    if (RunTool({raftctl_, "--port", std::to_string(ports_[3]), "--snapshot"}, &output) != 0) {
      std::fprintf(stderr, "learner snapshot failed: %s\n", output.c_str());
      return false;
    }
    bool has_config = false;
    const auto snap_dir = std::filesystem::path(root_) / "snap-100";
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(snap_dir, error)) {
      if (entry.is_directory() && std::filesystem::exists(entry.path() / "CONFIG")) {
        has_config = true;
      }
    }
    if (!has_config) {
      std::fprintf(stderr, "learner snapshot has no CONFIG under %s\n", snap_dir.string().c_str());
      return false;
    }
    StopLearner(100);
    StartLearner(100, false);
    if (!WaitFor(FormatEndpoint(learner_endpoint_), "applied: revision=2", 15000)) {
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--propose", "after=learner_restart"}, &output) != 0) {
      std::fprintf(stderr, "propose after learner restart failed: %s\n", output.c_str());
      return false;
    }
    return FailoverVoterRestart(leader);
  }

  auto FailoverVoterRestart(ReplicaEndpoint leader) -> bool {
    int leader_id = -1;
    for (int i = 0; i < 3; i++) {
      if (ports_[i] == leader.port) {
        leader_id = i;
      }
    }
    if (leader_id < 0) {
      return false;
    }
    StopVoter(leader_id);
    std::vector<ReplicaEndpoint> rest;
    for (int i = 0; i < 3; i++) {
      if (i != leader_id) {
        rest.push_back(ReplicaEndpoint{"127.0.0.1", ports_[i]});
      }
    }
    const ReplicaEndpoint new_leader = FindLeader(rest, 15000);
    if (new_leader.port == 0) {
      std::fprintf(stderr, "no leader after stopping old leader\n");
      return false;
    }
    std::string output;
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(new_leader), "--propose", "failover=ok"}, &output) != 0) {
      std::fprintf(stderr, "propose during failover failed: %s\n", output.c_str());
      return false;
    }
    voter_pids_[leader_id] =
        daemons_.Spawn(VoterArgs(leader_id), root_ + "/replicationd-" + std::to_string(leader_id) + ".restart.log");
    // 旧 leader 重启后从 WAL 恢复配置并追平（可能只是 follower）。
    if (!WaitFor(FormatEndpoint(ReplicaEndpoint{"127.0.0.1", ports_[leader_id]}), "applied: revision=2", 15000) ||
        !WaitFor(FormatEndpoint(new_leader), "applied: revision=2", 15000)) {
      return false;
    }
    return PromoteToFiveAndVerify();
  }

  auto WaitLearnersCaughtUp(const ReplicaEndpoint &leader, const std::vector<int> &learner_ids, int timeout_ms)
      -> bool {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
      std::string text;
      if (RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--membership"}, &text) == 0 &&
          AllLearnersCaughtUp(text, learner_ids)) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::fprintf(stderr, "WaitLearnersCaughtUp timed out for %s\n", FormatEndpoint(leader).c_str());
    return false;
  }

  auto CheckPromotedStatus(const ReplicaEndpoint &endpoint, std::string *text) -> bool {
    if (!MembershipText(endpoint, text)) {
      return false;
    }
    const std::string learner100 = "100@127.0.0.1:" + std::to_string(ports_[3]);
    const std::string learner101 = "101@127.0.0.1:" + std::to_string(ports_[4]);
    const bool ok = text->find("applied: revision=5") != std::string::npos &&
                    text->find("phase: simple") != std::string::npos &&
                    text->find("pending: none") != std::string::npos && text->find("voters=") != std::string::npos &&
                    text->find(learner100) != std::string::npos && text->find(learner101) != std::string::npos &&
                    text->find("learners= phase=simple") != std::string::npos &&
                    text->find("progress: id=100 role=voter") != std::string::npos &&
                    text->find("progress: id=101 role=voter") != std::string::npos;
    if (!ok) {
      std::fprintf(stderr, "promoted membership status unexpected at %s:\n%s\n", FormatEndpoint(endpoint).c_str(),
                   text->c_str());
    }
    return ok;
  }

  auto PromoteToFiveAndVerify() -> bool {
    std::vector<ReplicaEndpoint> all;
    for (int i = 0; i < 5; i++) {
      all.push_back(ReplicaEndpoint{"127.0.0.1", ports_[i]});
    }
    std::vector<ReplicaEndpoint> before_promote(all.begin(), all.begin() + 4);
    ReplicaEndpoint leader = FindLeader(before_promote, 15000);
    if (leader.port == 0) {
      std::fprintf(stderr, "no leader before promote\n");
      return false;
    }
    const std::string leader_text = FormatEndpoint(leader);
    // Learner 101 joins the 3-voter + learner-100 cluster.
    StartLearner(101, true);
    if (!WaitFor(leader_text, "101@127.0.0.1:" + std::to_string(ports_[4]), 20000)) {
      return false;
    }
    if (!WaitFor(leader_text, "applied: revision=3", 20000)) {
      return false;
    }
    if (!WaitLearnersCaughtUp(leader, {100, 101}, 20000)) {
      return false;
    }
    std::string output;
    const int promote_rc =
        RunTool({raftctl_, "--endpoint", leader_text, "--promote", "100,101", "--wait-change", "--timeout-ms", "20000"},
                &output);
    if (promote_rc != 0 || output.find("promote ok ids=100,101") == std::string::npos ||
        output.find("change committed revision=5") == std::string::npos) {
      std::fprintf(stderr, "raftctl --promote failed (rc=%d): %s\n", promote_rc, output.c_str());
      return false;
    }
    for (const auto &endpoint : all) {
      if (!WaitFor(FormatEndpoint(endpoint), "applied: revision=5", 20000)) {
        return false;
      }
      if (!CheckPromotedStatus(endpoint, &output)) {
        return false;
      }
    }
    ReplicaEndpoint current = FindLeader(all, 15000);
    if (current.port == 0) {
      std::fprintf(stderr, "no leader after promote\n");
      return false;
    }
    const std::string current_text = FormatEndpoint(current);
    if (RunTool({raftctl_, "--endpoint", current_text, "--query", "k"}, &output) != 0 ||
        output.find("found=1 value=v1") == std::string::npos) {
      std::fprintf(stderr, "query k after promote failed: %s\n", output.c_str());
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", current_text, "--propose", "after=promote"}, &output) != 0) {
      std::fprintf(stderr, "propose after promote failed: %s\n", output.c_str());
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", current_text, "--query", "after"}, &output) != 0 ||
        output.find("found=1 value=promote") == std::string::npos) {
      std::fprintf(stderr, "query after=promote failed: %s\n", output.c_str());
      return false;
    }
    // Kill the leader of the completed 5-voter configuration; the four survivors
    // (new-voter majority 3/5) must elect a new leader and keep serving.
    int leader_id = -1;
    for (int i = 0; i < 5; i++) {
      if (ports_[i] == current.port) {
        leader_id = i < 3 ? i : (i == 3 ? 100 : 101);
      }
    }
    if (leader_id < 0) {
      return false;
    }
    if (leader_id < 100) {
      StopVoter(leader_id);
    } else {
      StopLearner(leader_id);
    }
    std::vector<ReplicaEndpoint> survivors;
    for (const auto &endpoint : all) {
      if (endpoint.port != current.port) {
        survivors.push_back(endpoint);
      }
    }
    const ReplicaEndpoint new_leader = FindLeader(survivors, 20000);
    if (new_leader.port == 0) {
      std::fprintf(stderr, "no leader after killing promoted leader\n");
      return false;
    }
    const std::string new_leader_text = FormatEndpoint(new_leader);
    if (RunTool({raftctl_, "--endpoint", new_leader_text, "--propose", "after=kill"}, &output) != 0) {
      std::fprintf(stderr, "propose after killing leader failed: %s\n", output.c_str());
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", new_leader_text, "--query", "k"}, &output) != 0 ||
        output.find("found=1 value=v1") == std::string::npos) {
      std::fprintf(stderr, "query k after leader kill failed: %s\n", output.c_str());
      return false;
    }
    // Restart the killed node with its existing WAL/config (no --join) and wait
    // for it to recover and catch up to revision 5.
    if (leader_id < 100) {
      StartVoter(leader_id);
    } else {
      StartLearner(leader_id, false);
    }
    if (!WaitFor(FormatEndpoint(current), "applied: revision=5", 20000) ||
        !WaitFor(FormatEndpoint(current), "phase: simple", 10000)) {
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", new_leader_text, "--propose", "after=restart"}, &output) != 0) {
      std::fprintf(stderr, "propose after old leader restart failed: %s\n", output.c_str());
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", new_leader_text, "--query", "k"}, &output) != 0 ||
        output.find("found=1 value=v1") == std::string::npos) {
      return false;
    }
    return RemoveToThreeReplaceAndRemoveLeader();
  }

  auto RunMembershipChange(const std::vector<ReplicaEndpoint> &endpoints, const std::vector<std::string> &extra_args,
                           std::string *output) -> int {
    std::vector<std::string> args{raftctl_};
    for (const auto &endpoint : endpoints) {
      args.push_back("--endpoint");
      args.push_back(FormatEndpoint(endpoint));
    }
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    return RunTool(args, output);
  }

  auto RemovePromotedLearnersToThree(std::vector<ReplicaEndpoint> *retained_out, ReplicaEndpoint *leader_out) -> bool {
    std::vector<ReplicaEndpoint> all;
    std::vector<ReplicaEndpoint> retained;
    for (int i = 0; i < 3; i++) {
      retained.push_back(ReplicaEndpoint{"127.0.0.1", ports_[i]});
    }
    for (int i = 0; i < 5; i++) {
      all.push_back(ReplicaEndpoint{"127.0.0.1", ports_[i]});
    }
    std::string output;
    ReplicaEndpoint leader = FindLeader(all, 15000);
    if (leader.port == 0) {
      std::fprintf(stderr, "no leader before remove 100,101\n");
      return false;
    }
    // 5 voters {0,1,2,100,101} -> 3 voters {0,1,2}: joint rev6 + C_new rev7.
    const int remove_rc =
        RunMembershipChange(all, {"--remove", "100,101", "--wait-change", "--timeout-ms", "20000"}, &output);
    if (remove_rc != 0 || output.find("remove ok ids=100,101") == std::string::npos ||
        output.find("change committed revision=7") == std::string::npos) {
      std::fprintf(stderr, "raftctl --remove 100,101 failed (rc=%d): %s\n", remove_rc, output.c_str());
      return false;
    }
    for (const auto &endpoint : retained) {
      if (!WaitFor(FormatEndpoint(endpoint), "applied: revision=7", 20000)) {
        return false;
      }
    }
    leader = FindLeader(retained, 15000);
    if (leader.port == 0) {
      std::fprintf(stderr, "no leader among 0,1,2 after remove\n");
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--propose", "after=remove"}, &output) != 0 ||
        RunTool({raftctl_, "--endpoint", FormatEndpoint(leader), "--query", "k"}, &output) != 0 ||
        output.find("found=1 value=v1") == std::string::npos) {
      std::fprintf(stderr, "propose/query after remove failed: %s\n", output.c_str());
      return false;
    }
    // Idempotent retry through a follower endpoint only: the CLI follows the
    // leader endpoint advertised by the follower status and confirms no new entry.
    ReplicaEndpoint follower;
    for (const auto &endpoint : retained) {
      if (endpoint.port != leader.port) {
        follower = endpoint;
        break;
      }
    }
    if (follower.port == 0 ||
        RunMembershipChange({follower}, {"--remove", "100,101", "--wait-change", "--timeout-ms", "20000"}, &output) !=
            0 ||
        output.find("remove ok ids=100,101") == std::string::npos ||
        output.find("already_member=1") == std::string::npos) {
      std::fprintf(stderr, "idempotent remove via follower endpoint failed: %s\n", output.c_str());
      return false;
    }
    StopLearner(100);
    StopLearner(101);
    *retained_out = retained;
    *leader_out = leader;
    return true;
  }

  auto JoinLearner102(const ReplicaEndpoint &leader, ReplicaEndpoint *learner_out) -> bool {
    // Join fresh learner 102 (port index 5) -> simple rev8; then replace the
    // current leader with 102 in one 3->3 joint (rev9) + C_new (rev10).
    StartLearner(102, true);
    const ReplicaEndpoint learner102{"127.0.0.1", ports_[5]};
    if (!WaitFor(FormatEndpoint(leader), "102@127.0.0.1:" + std::to_string(ports_[5]), 20000) ||
        !WaitFor(FormatEndpoint(leader), "applied: revision=8", 20000) || !WaitLearnersCaughtUp(leader, {102}, 20000) ||
        !WaitFor(FormatEndpoint(learner102), "applied: revision=8", 20000)) {
      std::fprintf(stderr, "learner 102 join/catch-up failed\n");
      return false;
    }
    *learner_out = learner102;
    return true;
  }

  auto ReplaceLeaderWith102AndVerify(const std::vector<ReplicaEndpoint> &retained, const ReplicaEndpoint &leader,
                                     const ReplicaEndpoint &learner102) -> bool {
    std::string output;
    int old_leader_id = -1;
    for (int i = 0; i < 3; i++) {
      if (ports_[i] == leader.port) {
        old_leader_id = i;
      }
    }
    if (old_leader_id < 0) {
      return false;
    }
    const ReplicaEndpoint old_leader{"127.0.0.1", ports_[old_leader_id]};
    std::vector<ReplicaEndpoint> live = retained;
    live.push_back(learner102);
    const std::string pairs = std::to_string(old_leader_id) + "=102";
    const int replace_rc =
        RunMembershipChange(live, {"--replace", pairs, "--wait-change", "--timeout-ms", "20000"}, &output);
    if (replace_rc != 0 || output.find("replace ok pairs=" + pairs) == std::string::npos ||
        output.find("change committed revision=10") == std::string::npos) {
      std::fprintf(stderr, "raftctl --replace %s failed (rc=%d): %s\n", pairs.c_str(), replace_rc, output.c_str());
      return false;
    }
    std::vector<ReplicaEndpoint> new_members;
    for (int i = 0; i < 3; i++) {
      if (i != old_leader_id) {
        new_members.push_back(ReplicaEndpoint{"127.0.0.1", ports_[i]});
      }
    }
    new_members.push_back(learner102);
    for (const auto &endpoint : new_members) {
      if (!WaitFor(FormatEndpoint(endpoint), "applied: revision=10", 20000)) {
        return false;
      }
    }
    // The old leader stepped down as a retired node: it no longer serves client
    // writes/reads even though its process is still alive.
    if (!WaitFor(FormatEndpoint(old_leader), "retired=1", 15000)) {
      return false;
    }
    std::string old_text;
    if (!MembershipText(old_leader, &old_text) || old_text.find("role=0") == std::string::npos) {
      std::fprintf(stderr, "old leader membership status unexpected:\n%s\n", old_text.c_str());
      return false;
    }
    {
      DynamicTcpTransport rpc{0};
      rpc.SetAuthToken(token_);
      ProposeReply propose_reply;
      if (rpc.ProposeAt("127.0.0.1", old_leader.port, "old=leader", 100, &propose_reply) && propose_reply.success) {
        std::fprintf(stderr, "retired old leader still accepted a proposal\n");
        return false;
      }
      QueryRequest query;
      query.key = "k";
      QueryReply query_reply;
      if (rpc.QueryAt("127.0.0.1", old_leader.port, query, &query_reply) && query_reply.success) {
        std::fprintf(stderr, "retired old leader still served a query\n");
        return false;
      }
    }
    ReplicaEndpoint new_leader = FindLeader(new_members, 15000);
    if (new_leader.port == 0 || new_leader.port == old_leader.port) {
      std::fprintf(stderr, "no new leader after replacing the leader\n");
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(new_leader), "--propose", "after=replace_leader"}, &output) !=
            0 ||
        RunTool({raftctl_, "--endpoint", FormatEndpoint(new_leader), "--query", "after"}, &output) != 0 ||
        output.find("found=1 value=replace_leader") == std::string::npos) {
      std::fprintf(stderr, "propose/query after replacing the leader failed: %s\n", output.c_str());
      return false;
    }
    // Restart the removed old leader from disk without --peers/--join: it must
    // recover as retired, never campaign again, and the new cluster keeps serving.
    StopVoter(old_leader_id);
    StartVoterNoBootstrap(old_leader_id);
    if (!WaitFor(FormatEndpoint(old_leader), "retired=1", 20000)) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(900));
    if (!MembershipText(old_leader, &old_text) || old_text.find("retired=1") == std::string::npos ||
        old_text.find("role=0") == std::string::npos) {
      std::fprintf(stderr, "restarted old leader is not retired:\n%s\n", old_text.c_str());
      return false;
    }
    std::vector<ReplicaEndpoint> all_after = new_members;
    all_after.push_back(old_leader);
    const ReplicaEndpoint still_leader = FindLeader(all_after, 15000);
    if (still_leader.port == 0 || still_leader.port == old_leader.port) {
      std::fprintf(stderr, "restarted retired old leader took leadership back\n");
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(still_leader), "--propose", "after=retired_restart"},
                &output) != 0 ||
        RunTool({raftctl_, "--endpoint", FormatEndpoint(still_leader), "--query", "k"}, &output) != 0 ||
        output.find("found=1 value=v1") == std::string::npos) {
      std::fprintf(stderr, "cluster write/read after retired restart failed: %s\n", output.c_str());
      return false;
    }
    return RemoveCurrentLeaderAndVerify(new_members, still_leader);
  }

  auto RemoveCurrentLeaderAndVerify(const std::vector<ReplicaEndpoint> &members, const ReplicaEndpoint &leader)
      -> bool {
    int leader_id = -1;
    for (int i = 0; i < 3; i++) {
      if (ports_[i] == leader.port) {
        leader_id = i;
      }
    }
    if (leader.port == ports_[5]) {
      leader_id = 102;
    }
    if (leader_id < 0) {
      std::fprintf(stderr, "cannot map current leader port %d to a replica id\n", leader.port);
      return false;
    }
    // 3 voters -> 2 voters by removing the leader itself: joint rev11 + C_new rev12.
    std::string output;
    const std::string id_text = std::to_string(leader_id);
    const int rc =
        RunMembershipChange(members, {"--remove", id_text, "--wait-change", "--timeout-ms", "20000"}, &output);
    if (rc != 0 || output.find("remove ok ids=" + id_text) == std::string::npos ||
        output.find("change committed revision=12") == std::string::npos) {
      std::fprintf(stderr, "raftctl --remove leader %s failed (rc=%d): %s\n", id_text.c_str(), rc, output.c_str());
      return false;
    }
    std::vector<ReplicaEndpoint> remaining;
    for (const auto &endpoint : members) {
      if (endpoint.port != leader.port) {
        remaining.push_back(endpoint);
      }
    }
    for (const auto &endpoint : remaining) {
      if (!WaitFor(FormatEndpoint(endpoint), "applied: revision=12", 20000)) {
        return false;
      }
    }
    if (!WaitFor(FormatEndpoint(leader), "retired=1", 15000)) {
      return false;
    }
    std::string text;
    if (!MembershipText(leader, &text) || text.find("role=0") == std::string::npos) {
      std::fprintf(stderr, "leader removed via --remove is not retired:\n%s\n", text.c_str());
      return false;
    }
    const ReplicaEndpoint new_leader = FindLeader(remaining, 15000);
    if (new_leader.port == 0 || new_leader.port == leader.port) {
      std::fprintf(stderr, "no new leader after --remove leader\n");
      return false;
    }
    if (RunTool({raftctl_, "--endpoint", FormatEndpoint(new_leader), "--propose", "after=remove_leader"}, &output) !=
            0 ||
        RunTool({raftctl_, "--endpoint", FormatEndpoint(new_leader), "--query", "after"}, &output) != 0 ||
        output.find("found=1 value=remove_leader") == std::string::npos) {
      std::fprintf(stderr, "propose/query after --remove leader failed: %s\n", output.c_str());
      return false;
    }
    return true;
  }

  auto RemoveToThreeReplaceAndRemoveLeader() -> bool {
    std::vector<ReplicaEndpoint> retained;
    ReplicaEndpoint leader;
    if (!RemovePromotedLearnersToThree(&retained, &leader)) {
      return false;
    }
    ReplicaEndpoint learner102;
    if (!JoinLearner102(leader, &learner102)) {
      return false;
    }
    return ReplaceLeaderWith102AndVerify(retained, leader, learner102);
  }

 private:
  std::string replicationd_;
  std::string raftctl_;
  std::string token_{"m1secret"};
  std::string root_;
  std::vector<int> ports_;
  std::vector<ReplicaEndpoint> seeds_;
  ReplicaEndpoint learner_endpoint_;
  Daemons daemons_;
  std::map<int, int> voter_pids_;
  std::map<int, int> learner_pids_;
};

}  // namespace

TEST(MembershipE2eTest, ThreeVotersSnapshotAndEmptyLearnerJoin) {
  E2eCluster cluster;
  EXPECT_TRUE(cluster.Run());
}

#endif

}  // namespace bustub::replication
