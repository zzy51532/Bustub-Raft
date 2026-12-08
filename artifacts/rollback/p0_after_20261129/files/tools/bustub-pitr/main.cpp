//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// main.cpp
//
// Identification: tools/bustub-pitr/main.cpp
//
// Phase 7 P2b：`bustub-pitr` 运维 CLI。
//
// 命令（目前只有 restore）：
//
//   bustub-pitr restore --object-store-uri URI --archive-prefix P \
//       (--snapshot-index N | --target-index N | --target-time TS) \
//       --out DIR [--force] [--timeline PATH] [--state-machine kv|log]
//
// 语义：
//   --snapshot-index N   只恢复该快照世代（不重放 WAL；target 即快照 index）；
//   --target-index N     选 index <= N 的最大快照，重放 WAL 到 N（PITR）；
//   --target-time TS     用 WalTimeline 把时间解析成 index 后按 target-index 恢复
//                        （TS = Unix 毫秒或 `YYYY-MM-DDTHH:MM:SS[.mmm]Z`；没有
//                        timeline 时明确报错，绝不猜）；
//   --snapshot-index N 也可与 --target-index/--target-time 组合：钉死快照 base；
//   --timeline PATH      本地 `wal_timeline.jsonl`（缺省从对象存储
//                        `<P>/wal/wal_timeline.jsonl` 拉；只用于 --target-time）。
//
// 退出码（与 scripts/linux/pitr_restore.sh 逐值对齐，不新增码值）：
//   0 成功
//   2 参数/用法错误、输出目录非空（未加 --force）、对象存储 URI 在本 build 不可用
//   3 快照归档/timeline 缺失或非法、恢复产物自检失败、输出目录写失败
//   4 target <= 所选快照 index
//   5 WAL 归档缺段/不连续（含整份 WAL 归档缺失）
//   6 WAL 段头/记录 CRC 或格式损坏
//   7 WAL 归档在 target 之前结束（最后 index != target）
//
//===----------------------------------------------------------------------===//

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include "pitr_restore.h"

namespace {

using bustub::pitr::ExitCode;
using bustub::pitr::ExitCodeValue;
using bustub::pitr::RestoreOptions;
using bustub::pitr::RestoreReport;

void Usage(std::FILE *stream) {
  std::fprintf(stream,
               "usage: bustub-pitr restore --object-store-uri URI --archive-prefix P \\\n"
               "           (--snapshot-index N | --target-index N | --target-time TS) \\\n"
               "           --out DIR [--force] [--timeline PATH] [--state-machine kv|log]\n"
               "\n"
               "  Restore a snapshot generation + a WAL truncated exactly to the target index/instant,\n"
               "  producing a directory that replicationd can start from (snap/snap-<N>, raft/CURRENT,\n"
               "  raft/wal-*.log, raft/hard_state.bin, plus hard_state.bin/PITR_INFO at the output root).\n"
               "\n"
               "  --object-store-uri URI   object store URI (file:///abs/root, /abs/root, C:/abs/root)\n"
               "  --archive-prefix P       archive namespace (snapshots at <P>/snapshots/, WAL at <P>/wal/);\n"
               "                           empty string = object store root\n"
               "  --snapshot-index N       restore exactly snapshot generation snap-<N> (snapshot only)\n"
               "  --target-index N         replay WAL up to (and including) Raft index N\n"
               "  --target-time TS         resolve TS through the WAL timeline, then replay to that index;\n"
               "                           TS = Unix epoch milliseconds, or YYYY-MM-DDTHH:MM:SS[.mmm]Z (UTC)\n"
               "  --out DIR                output directory (non-empty needs --force)\n"
               "  --force                  overwrite this tool's own outputs inside a non-empty DIR\n"
               "  --timeline PATH          local wal_timeline.jsonl override (default: the timeline\n"
               "                           archived inside <P>/wal/ and verified against the manifest;\n"
               "                           required for --target-time, exit 3 when it is missing)\n"
               "  --state-machine kv|log   recorded in PITR_INFO only (default: kv)\n"
               "  -h, --help               print this help and exit 0\n"
               "\n"
               "  exit codes (same as scripts/linux/pitr_restore.sh):\n"
               "    0 ok | 2 usage/output-dir-not-empty/object-store-unsupported\n"
               "    3 archive-or-timeline-invalid | 4 target<=snapshot | 5 wal-gap\n"
               "    6 wal-corrupt | 7 wal-ends-before-target\n");
}

/** 打印恢复成功摘要（与 pitr_restore.sh 的 `[pitr]` 文案同风格）。 */
void PrintSuccess(const bustub::pitr::RestoreOptions &options, const RestoreReport &report) {
  std::printf("[pitr] restored snapshot=%d (term=%d) target=%d last_index=%d to %s\n", report.snapshot_index,
              report.snapshot_term, report.target_index, report.last_wal_index, options.out_dir.c_str());
  if (report.timeline_used) {
    std::printf("[pitr] target-time=%lld resolved to index=%d via timeline (%s, record ts_ms=%lld)\n",
                static_cast<long long>(report.target_time_ms), report.target_index,
                report.timeline_source.c_str(), static_cast<long long>(report.resolved_time_ms));
  }
  std::printf("[pitr] mode=%s records_replayed=%d segments_emitted=%d hard_state_term=%d voted_for=-1\n",
              report.restore_mode.c_str(), report.records_replayed, report.segments_emitted,
              report.hard_state_term);
  std::printf("[pitr] layout: %s/ (kept) + %s/ (CURRENT.base_index=%d) + %s (term=%d voted_for=-1)\n",
              report.snapshot_generation.c_str(), report.wal_dir.c_str(), report.snapshot_index,
              report.hard_state_file.c_str(), report.hard_state_term);
  std::printf("[pitr] start with: replicationd --id 0 --port <PORT> --peers 0:127.0.0.1:<PORT> \\\n");
  std::printf("[pitr]   --data-dir '%s' --snapshot-dir '%s' --hard-state '%s' --state-machine '%s'\n",
              report.wal_dir.c_str(), (options.out_dir + "/snap").c_str(), report.hard_state_file.c_str(),
              options.state_machine.c_str());
}

/** `--flag value` 与 `--flag=value` 都支持；返回 false = 该 token 不是本 flag。 */
auto MatchFlag(int argc, char **argv, int *index, const char *name, std::string *value, std::string *error) -> int {
  const std::string token = argv[*index];
  const std::string flag = name;
  if (token == flag) {
    if (*index + 1 >= argc) {
      *error = "missing value for " + flag;
      return -1;
    }
    *value = argv[++(*index)];
    return 1;
  }
  const std::string prefix = flag + "=";
  if (token.rfind(prefix, 0) == 0) {
    *value = token.substr(prefix.size());
    return 1;
  }
  return 0;
}

/** 正整数解析（10 进制，>0，无符号/空白/溢出）。 */
auto ParsePositiveInt(const std::string &text, int *value) -> bool {
  if (text.empty()) {
    return false;
  }
  for (const char character : text) {
    if (character < '0' || character > '9') {
      return false;
    }
  }
  errno = 0;
  char *end = nullptr;
  const long long parsed = std::strtoll(text.c_str(), &end, 10);
  if (errno == ERANGE || end == nullptr || *end != '\0' || parsed <= 0 ||
      parsed > static_cast<long long>(std::numeric_limits<int>::max())) {
    return false;
  }
  *value = static_cast<int>(parsed);
  return true;
}

/** 解析 restore 子命令的全部参数（语法层；语义校验在 RunRestore 里）。 */
auto ParseRestoreArgs(int argc, char **argv, RestoreOptions *options, std::string *error) -> bool {
  bool seen_object_store = false;
  bool seen_prefix = false;
  bool seen_out = false;
  bool seen_snapshot_index = false;
  bool seen_target_index = false;
  bool seen_target_time = false;
  bool seen_state_machine = false;

  for (int index = 2; index < argc; index++) {
    const std::string token = argv[index];
    if (token == "-h" || token == "--help") {
      Usage(stdout);
      std::exit(0);
    }
    std::string value;
    int matched = MatchFlag(argc, argv, &index, "--object-store-uri", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      options->object_store_uri = value;
      seen_object_store = true;
      continue;
    }
    matched = MatchFlag(argc, argv, &index, "--archive-prefix", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      options->archive_prefix = value;
      seen_prefix = true;
      continue;
    }
    matched = MatchFlag(argc, argv, &index, "--out", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      options->out_dir = value;
      seen_out = true;
      continue;
    }
    matched = MatchFlag(argc, argv, &index, "--timeline", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      options->timeline_path = value;
      continue;
    }
    matched = MatchFlag(argc, argv, &index, "--state-machine", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      options->state_machine = value;
      seen_state_machine = true;
      continue;
    }
    matched = MatchFlag(argc, argv, &index, "--snapshot-index", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      if (seen_snapshot_index) {
        *error = "--snapshot-index given more than once";
        return false;
      }
      int parsed = 0;
      if (!ParsePositiveInt(value, &parsed)) {
        *error = "--snapshot-index must be a positive integer (got '" + value + "')";
        return false;
      }
      options->has_snapshot_index = true;
      options->snapshot_index = parsed;
      seen_snapshot_index = true;
      continue;
    }
    matched = MatchFlag(argc, argv, &index, "--target-index", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      if (seen_target_index) {
        *error = "--target-index given more than once";
        return false;
      }
      int parsed = 0;
      if (!ParsePositiveInt(value, &parsed)) {
        *error = "--target-index must be a positive integer (got '" + value + "')";
        return false;
      }
      options->has_target_index = true;
      options->target_index = parsed;
      seen_target_index = true;
      continue;
    }
    matched = MatchFlag(argc, argv, &index, "--target-time", &value, error);
    if (matched < 0) {
      return false;
    }
    if (matched > 0) {
      if (seen_target_time) {
        *error = "--target-time given more than once";
        return false;
      }
      std::int64_t parsed = 0;
      if (!bustub::pitr::ParseTargetTime(value, &parsed)) {
        *error = "--target-time must be Unix epoch milliseconds or YYYY-MM-DDTHH:MM:SS[.mmm]Z (got '" + value + "')";
        return false;
      }
      options->has_target_time = true;
      options->target_time_ms = parsed;
      seen_target_time = true;
      continue;
    }
    if (token == "--force") {
      options->force = true;
      continue;
    }
    *error = "unknown argument: " + token;
    return false;
  }

  if (!seen_object_store) {
    *error = "--object-store-uri is required";
    return false;
  }
  if (!seen_prefix) {
    *error = "--archive-prefix is required (use --archive-prefix \"\" for the object store root)";
    return false;
  }
  if (!seen_out || options->out_dir.empty()) {
    *error = "--out is required and must not be empty";
    return false;
  }
  if (seen_target_index && seen_target_time) {
    *error = "--target-index and --target-time are mutually exclusive";
    return false;
  }
  if (!seen_snapshot_index && !seen_target_index && !seen_target_time) {
    *error = "one of --snapshot-index/--target-index/--target-time is required";
    return false;
  }
  if (seen_state_machine && options->state_machine != "kv" && options->state_machine != "log") {
    *error = "--state-machine must be 'kv' or 'log' (got '" + options->state_machine + "')";
    return false;
  }
  return true;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 2) {
    Usage(stderr);
    return ExitCodeValue(ExitCode::kUsage);
  }
  const std::string command = argv[1];
  if (command == "-h" || command == "--help" || command == "help") {
    Usage(stdout);
    return 0;
  }
  if (command != "restore") {
    std::fprintf(stderr, "bustub-pitr: unknown command '%s' (expected 'restore'; see --help)\n", command.c_str());
    Usage(stderr);
    return ExitCodeValue(ExitCode::kUsage);
  }

  RestoreOptions options;
  std::string error;
  if (!ParseRestoreArgs(argc, argv, &options, &error)) {
    std::fprintf(stderr, "bustub-pitr: %s\n", error.c_str());
    Usage(stderr);
    return ExitCodeValue(ExitCode::kUsage);
  }

  RestoreReport report;
  const auto code = bustub::pitr::RunRestore(options, &report, &error);
  if (code != ExitCode::kOk) {
    std::fprintf(stderr, "bustub-pitr: %s (exit %d: %s)\n", error.c_str(), ExitCodeValue(code),
                 bustub::pitr::ExitCodeName(code));
    return ExitCodeValue(code);
  }
  PrintSuccess(options, report);
  return 0;
}
