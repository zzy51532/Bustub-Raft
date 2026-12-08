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
//   W <value> <start_ms> <end_ms>
//   R <value> <start_ms> <end_ms>
// value 不能含空白；空字符串写成 `~`。
//
// 用法：
//   lincheck --file history.txt [--initial <value>] [--key k0]
// 退出码：0 = 线性一致，1 = 违例，2 = 用法/格式错误。
//
//===----------------------------------------------------------------------===//

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "replication/linearizability.h"

namespace {

auto ParseValue(const std::string &token) -> std::string { return token == "~" ? std::string{} : token; }

auto Usage() -> void {
  std::fprintf(stderr, "usage: lincheck --file <history.txt> [--initial <value>] [--key <name>]\n");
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
    std::string value;
    long long start = 0;
    long long end = 0;
    if (!(stream >> value >> start >> end)) {
      std::fprintf(stderr, "lincheck: bad history line %d: %s\n", line_no, line.c_str());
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
    op.value = ParseValue(value);
    op.start_ms = start;
    op.end_ms = end;
    history.push_back(std::move(op));
  }

  std::string reason;
  const bool linearizable = bustub::replication::CheckLinearizable(history, &reason, ParseValue(initial));
  std::printf("linearizable=%d key=%s ops=%zu reason=%s\n", linearizable ? 1 : 0, key.c_str(), history.size(),
              reason.empty() ? "ok" : reason.c_str());
  return linearizable ? 0 : 1;
}
