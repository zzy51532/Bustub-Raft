//===----------------------------------------------------------------------===//
//                         bustub-sql-client
//
// Phase 3 客户端：把 SQL 发给任意副本；跟随 NOT_LEADER 的 leader hint 重试。
//===----------------------------------------------------------------------===//

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <cctype>
#include <cstdio>
#include <vector>

#include "bustub_replica/sql_command.h"
#include "replication/tcp_client_transport.h"
#include "replication/tcp_transport.h"

namespace {

auto ParsePorts(const std::string &text) -> std::vector<int> {
  std::vector<int> ports;
  std::stringstream stream(text);
  std::string item;
  while (std::getline(stream, item, ',')) {
    if (!item.empty()) {
      ports.push_back(std::atoi(item.c_str()));
    }
  }
  return ports;
}

auto Trim(std::string text) -> std::string {
  const auto begin = text.find_first_not_of(" \t\r\n");
  if (begin == std::string::npos) {
    return {};
  }
  const auto end = text.find_last_not_of(" \t\r\n");
  return text.substr(begin, end - begin + 1);
}

}  // namespace

auto main(int argc, char **argv) -> int {
  std::string ports_text;
  std::string sql;
  std::string auth_token;
  bool allow_follower_read = false;
  bool stale_read = false;
  for (int i = 1; i + 1 < argc; i++) {
    if (std::string{argv[i]} == "--ports") {
      ports_text = argv[i + 1];
    }
    if (std::string{argv[i]} == "--sql") {
      sql = argv[i + 1];
    }
    if (std::string{argv[i]} == "--read-follower") {
      allow_follower_read = true;
    }
    if (std::string{argv[i]} == "--stale-read") {
      stale_read = true;
    }
    if (std::string{argv[i]} == "--auth-token") {
      auth_token = argv[i + 1];
    }
  }
  auto ports = ParsePorts(ports_text);
  if (ports.empty()) {
    std::cerr << "bustub-sql-client: --ports 27300,27301,27302 is required\n";
    return 2;
  }

  bustub::replication::TcpTransport transport{ports};
  bustub::replication::TcpClientTransport client{&transport};
  if (!auth_token.empty()) {
    transport.SetAuthToken(auth_token);
  }
  // 一次一进程的 CLI 也必须全局唯一；否则 state machine 的 request_id 去重会吃掉后续命令。
  std::random_device random_device;
  std::uint64_t next_request_id =
      (static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) << 16U) ^
      (static_cast<std::uint64_t>(random_device()) & 0xFFFFU);
  int current = 0;
  std::string session_txn_id;
  const std::string client_id = "client-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());

  auto first_word = [](const std::string &statement) -> std::string {
    const auto begin = statement.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
      return "";
    }
    std::string word;
    for (std::size_t i = begin; i < statement.size(); i++) {
      const auto c = static_cast<unsigned char>(statement[i]);
      if (!std::isalpha(c)) {
        break;
      }
      word.push_back(static_cast<char>(std::toupper(c)));
    }
    return word;
  };
  auto is_txn_begin = [&](const std::string &statement) -> bool {
    const auto word = first_word(statement);
    return word == "BEGIN" || word == "START";
  };

  auto is_txn_end = [](const std::string &statement) -> bool {
    const auto begin = statement.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos) {
      return false;
    }
    std::string word;
    for (std::size_t i = begin; i < statement.size(); i++) {
      const auto c = static_cast<unsigned char>(statement[i]);
      if (!std::isalpha(c)) {
        break;
      }
      word.push_back(static_cast<char>(std::toupper(c)));
    }
    return word == "COMMIT" || word == "ABORT" || word == "ROLLBACK";
  };

  auto run = [&](const std::string &statement) -> int {
    if (session_txn_id.empty() && is_txn_begin(statement)) {
      session_txn_id = "txn-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                       std::to_string(next_request_id);
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);

    // follower read：先从 leader 取 read_index，再让 follower 等到 apply 水位后读。
    if (allow_follower_read && bustub::replica::IsReadOnlySql(statement)) {
      std::uint64_t read_index = 0;
      bool got_read_index = false;
      auto read_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
      while (std::chrono::steady_clock::now() < read_deadline) {
        bustub::replication::SqlRequest index_request;
        index_request.request_id = next_request_id++;
        index_request.client_id = client_id;
        index_request.request_read_index = true;
        bustub::replication::SqlReply index_reply;
        const bool ok = client.SqlQuery(current, index_request, &index_reply);
        if (ok && index_reply.success) {
          // read_index 可以是 0（空日志也是合法读点），不能把 0 当失败。
          read_index = index_reply.read_index;
          got_read_index = true;
          break;
        }
        if (index_reply.not_leader && index_reply.leader_id >= 0 &&
            index_reply.leader_id < static_cast<int>(ports.size())) {
          current = index_reply.leader_id;
        } else {
          current = (current + 1) % static_cast<int>(ports.size());
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (!got_read_index) {
        std::cout << "ERROR: cannot obtain read_index\n" << std::flush;
        return 1;
      }
      const int follower = (current + 1) % static_cast<int>(ports.size());
      while (std::chrono::steady_clock::now() < deadline) {
        bustub::replication::SqlRequest request;
        request.request_id = next_request_id++;
      request.client_id = client_id;
        request.client_id = client_id;
        request.allow_follower_read = true;
        request.read_policy = bustub::replication::SqlReadPolicy::kFollowerReadIndex;
        request.min_apply_index = read_index;
        request.txn_id = session_txn_id;
        request.sql = statement;
        bustub::replication::SqlReply reply;
        if (client.SqlQuery(follower, request, &reply)) {
          if (reply.success) {
            if (!reply.output.empty()) {
              std::cout << reply.output;
              if (reply.output.back() != '\n') {
                std::cout << "\n";
              }
            }
            if (!reply.txn_id.empty()) {
              session_txn_id = reply.txn_id;
            } else if (is_txn_end(statement)) {
              session_txn_id.clear();
            }
            std::cout << "OK\n" << std::flush;
            return 0;
          }
          if (reply.not_ready) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
          }
          if (!reply.not_leader && !reply.error.empty()) {
            std::cout << "ERROR: " << reply.error << "\n" << std::flush;
            return 1;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      std::cout << "ERROR: follower read timeout\n" << std::flush;
      return 1;
    }

    while (std::chrono::steady_clock::now() < deadline) {
      bustub::replication::SqlRequest request;
      request.request_id = next_request_id++;
      request.client_id = client_id;
      request.allow_follower_read = allow_follower_read || stale_read;
      request.read_policy = stale_read ? bustub::replication::SqlReadPolicy::kLeaderStale
                                       : bustub::replication::SqlReadPolicy::kLeaderReadIndex;
      request.txn_id = session_txn_id;
      request.sql = statement;
      bustub::replication::SqlReply reply;
      if (client.SqlQuery(current, request, &reply)) {
        if (reply.success) {
          if (!reply.output.empty()) {
            std::cout << reply.output;
            if (reply.output.back() != '\n') {
              std::cout << "\n";
            }
          }
          if (!reply.txn_id.empty()) {
            session_txn_id = reply.txn_id;
          } else if (is_txn_end(statement)) {
            session_txn_id.clear();
          }
          std::cout << "OK\n" << std::flush;
          return 0;
        }
        if (!reply.not_leader && reply.error == "TXN_MISMATCH" && !session_txn_id.empty()) {
          bustub::replication::SqlRequest status_request;
          status_request.request_id = next_request_id++;
          status_request.client_id = client_id;
          status_request.request_txn_status = true;
          status_request.txn_id = session_txn_id;
          bustub::replication::SqlReply status_reply;
          if (client.SqlQuery(current, status_request, &status_reply) && status_reply.success) {
            if (status_reply.txn_status == 2) {
              session_txn_id.clear();
              std::cout << "OK (transaction already committed)\n" << std::flush;
              return 0;
            }
            if (status_reply.txn_status == 3) {
              session_txn_id.clear();
              std::cout << "ERROR: TXN_ABORTED\n" << std::flush;
              return 1;
            }
          }
        }
        if (!reply.not_leader && !reply.error.empty()) {
          std::cout << "ERROR: " << reply.error << "\n" << std::flush;
          return 1;
        }
        if (reply.not_leader && reply.leader_id >= 0 && reply.leader_id < static_cast<int>(ports.size())) {
          current = reply.leader_id;
        } else {
          current = (current + 1) % static_cast<int>(ports.size());
        }
      } else {
        current = (current + 1) % static_cast<int>(ports.size());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    std::cout << "ERROR: no leader / timeout\n" << std::flush;
    return 1;
  };

  if (!sql.empty()) {
    return run(sql);
  }

  std::string line;
  while (std::getline(std::cin, line)) {
    const auto statement = Trim(line);
    if (statement == "\\q" || statement == "quit" || statement == "exit") {
      break;
    }
    if (statement.empty()) {
      continue;
    }
    run(statement);
  }
  return 0;
}
