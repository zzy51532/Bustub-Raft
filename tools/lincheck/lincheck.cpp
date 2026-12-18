//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// lincheck.cpp
//
// 线性一致性检查器 CLI：把一段时间内的读写历史交给 linearizability.h，现场判定
// “线性一致 / 违例”。供演示控制台（tools/showcase）在浏览器里现场调用。
//
// 历史文件格式（每行一个操作，`#` 开头是注释）：
//   W <value> <start_ms> <end_ms> [ok|failed|unknown]
//   R <value> <start_ms> <end_ms> [ok|failed|unknown]
// value 不能含空白；空字符串写成 `~`。第 5 列状态可省略，默认 ok；
// failed 表示操作确定未生效（跳过）；unknown 表示写可能生效也可能没生效
// （回溯同时尝试两条分支），unknown 读不形成观察值。旧的四列格式完全兼容。
//
// 用法：
//   lincheck --file history.txt [--initial <value>] [--key k0]
// 输出：
//   linearizable=<0|1> key=<k0> ops=<n> unknown=<n> failed=<n> reason=<...>
// 退出码：0 = 线性一致，1 = 违例/超出容量，2 = 用法/格式错误。
//
//===----------------------------------------------------------------------===//

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "replication/linearizability.h"

namespace {

auto ParseValue(const std::string &token) -> std::string { return token == "~" ? std::string{} : token; }

auto Usage() -> void {
  std::fprintf(stderr,
               "usage: lincheck --file <history.txt> [--initial <value>] [--key <name>]\n"
               "  history lines: <W|R> <value> <start_ms> <end_ms> [ok|failed|unknown]\n");
}

auto ParseInt64(const std::string &token, std::int64_t *out) -> bool {
  if (token.empty()) {
    return false;
  }
  errno = 0;
  char *end = nullptr;
  const long long value = std::strtoll(token.c_str(), &end, 10);
  if (errno != 0 || end == token.c_str() || *end != '\0') {
    return false;
  }
  *out = static_cast<std::int64_t>(value);
  return true;
}

auto ParseStatus(const std::string &token, bustub::replication::LinearizabilityOp::Status *out) -> bool {
  std::string lower;
  lower.reserve(token.size());
  for (const char raw : token) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw))));
  }
  using Status = bustub::replication::LinearizabilityOp::Status;
  if (lower == "ok") {
    *out = Status::kOk;
  } else if (lower == "failed") {
    *out = Status::kFailed;
  } else if (lower == "unknown") {
    *out = Status::kUnknown;
  } else {
    return false;
  }
  return true;
}

}  // namespace

auto main(int argc, char **argv) -> int {
  std::string path;
  std::string initial;
  std::string key = "-";
  for (int i = 1; i < argc; i++) {
    const std::string arg = argv[i];
    const auto next = [&]() -> const char * { return (i + 1 < argc) ? argv[++i] : nullptr; };
    if (arg == "--file") {
      const char *value = next();
      if (value == nullptr) {
        Usage();
        return 2;
      }
      path = value;
    } else if (arg == "--initial") {
      const char *value = next();
      initial = value == nullptr ? "" : value;
    } else if (arg == "--key") {
      const char *value = next();
      key = value == nullptr ? "-" : value;
    } else if (arg == "--help" || arg == "-h") {
      Usage();
      return 0;
    } else {
      std::fprintf(stderr, "lincheck: unknown argument: %s\n", arg.c_str());
      Usage();
      return 2;
    }
  }
  if (path.empty()) {
    Usage();
    return 2;
  }

  std::ifstream input{path};
  if (!input) {
    std::fprintf(stderr, "lincheck: cannot open %s\n", path.c_str());
    return 2;
  }

  std::vector<bustub::replication::LinearizabilityOp> history;
  std::string line;
  int line_no = 0;
  std::size_t unknown_count = 0;
  std::size_t failed_count = 0;
  while (std::getline(input, line)) {
    line_no++;
    std::istringstream stream{line};
    std::string kind;
    if (!(stream >> kind)) {
      continue;
    }
    if (kind[0] == '#') {
      continue;
    }
    std::string value_token;
    std::string start_token;
    std::string end_token;
    if (!(stream >> value_token >> start_token >> end_token)) {
      std::fprintf(stderr, "lincheck: bad history line %d: %s\n", line_no, line.c_str());
      return 2;
    }
    std::int64_t start = 0;
    std::int64_t end = 0;
    if (!ParseInt64(start_token, &start) || !ParseInt64(end_token, &end)) {
      std::fprintf(stderr, "lincheck: bad timestamp at line %d: %s\n", line_no, line.c_str());
      return 2;
    }
    bustub::replication::LinearizabilityOp op;
    if (kind == "W" || kind == "w") {
      op.kind = bustub::replication::LinearizabilityOp::Kind::kWrite;
    } else if (kind == "R" || kind == "r") {
      op.kind = bustub::replication::LinearizabilityOp::Kind::kRead;
    } else {
      std::fprintf(stderr, "lincheck: unknown op kind '%s' at line %d\n", kind.c_str(), line_no);
      return 2;
    }
    op.value = ParseValue(value_token);
    op.start_ms = start;
    op.end_ms = end;
    op.status = bustub::replication::LinearizabilityOp::Status::kOk;
    std::string status_token;
    if (stream >> status_token) {
      if (!ParseStatus(status_token, &op.status)) {
        std::fprintf(stderr, "lincheck: unknown status '%s' at line %d (expected ok|failed|unknown)\n",
                     status_token.c_str(), line_no);
        return 2;
      }
      std::string extra;
      if (stream >> extra) {
        std::fprintf(stderr, "lincheck: unexpected trailing token '%s' at line %d\n", extra.c_str(), line_no);
        return 2;
      }
    }
    if (op.status == bustub::replication::LinearizabilityOp::Status::kUnknown) {
      unknown_count++;
    } else if (op.status == bustub::replication::LinearizabilityOp::Status::kFailed) {
      failed_count++;
    }
    history.push_back(std::move(op));
  }

  std::string reason;
  const bool linearizable = bustub::replication::CheckLinearizable(history, &reason, ParseValue(initial));
  std::printf("linearizable=%d key=%s ops=%zu unknown=%zu failed=%zu reason=%s\n", linearizable ? 1 : 0, key.c_str(),
              history.size(), unknown_count, failed_count, reason.empty() ? "ok" : reason.c_str());
  return linearizable ? 0 : 1;
}
