//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// faulty_fs.h
//
// Identification: test/support/faulty_fs.h
//
// 方向一 C1：文件系统故障注入（写 / rename / fsync），仅测试基础设施，header-only。
//
// 设计目标（与 src/include/replication/fault_injection.h 的 FaultPlan 同哲学）：
//   - **按次数注入、可复现**：不用概率；"第 2 次写失败、且只失败 1 次"可以钉死；
//   - **有限次数**：每条规则自带 remaining，用尽自动移除；另可设全局注入次数上限；
//   - **可路径过滤**：只让匹配子串的路径失败（避免误伤同场景的其它文件）；
//   - **失败不产生半截副作用**：注入时直接返回 false，不碰磁盘（写失败语义）；
//     `Write(sync=true)` 的 fsync 是独立操作，会单独计数/可被单独注入。
//
// 不接入生产代码：C1 不改 src/**。C5 的崩溃/失败矩阵用本类在测试侧包住文件操作
// （例如"快照发布 rename 失败""WAL fsync 失败但其前记录不丢"），生产路径零改动。
//
// 用法示例：
//   FaultyFs fs;
//   fs.FailAt(FsOp::kWrite, /*call=*/2, /*times=*/1);   // 第 2 次写失败 1 次
//   fs.Write(路径, "data", /*sync=*/false);             // 失败
//   fs.FailNext(FsOp::kRename, /*times=*/2);            // 接下来 2 次 rename 失败
//   fs.FailAt(FsOp::kFsync, 1, 1, "snap-2.tmp");        // 只影响路径含该子串的 fsync
//
//===----------------------------------------------------------------------===//

#pragma once

#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <ios>
#include <mutex>  // NOLINT
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <share.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace bustub::replica::test {

/** 被注入故障的三类文件操作。 */
enum class FsOp : std::uint8_t {
  kWrite,   // 写文件（截断重写）
  kRename,  // rename / 原子发布
  kFsync,   // 持久化（POSIX fsync；Windows _commit）
};

inline constexpr std::size_t kFsOpCount = 3;

/**
 * 文件系统故障注入器：正常情况下透传真实文件操作，按规则注入有限次数失败。
 */
class FaultyFs {
 public:
  /** 一条注入规则：第 `call` 个"匹配调用"失败，连续 `remaining` 次。 */
  struct Rule {
    FsOp op{FsOp::kWrite};
    int call{0};       // 目标序号（对空 filter 即全局调用序号；对非空 filter 是注册后的匹配调用序号）
    int remaining{0};  // 剩余注入次数（有限次数，用尽即移除）
    int seen{0};       // 规则注册以来"匹配调用"的累计数
    std::string path_filter;  // 空 = 匹配所有路径
  };

  FaultyFs() = default;
  FaultyFs(const FaultyFs &) = delete;
  auto operator=(const FaultyFs &) -> FaultyFs & = delete;
  ~FaultyFs() = default;

  /**
   * 在第 `call` 次该 op 调用上注入失败，连续 `times` 次。
   * `times <= 0` 视为 1。
   *
   * `path_filter` 为空：`call` = 全局调用序号（1 起，与该 op 的 Calls 计数一致）。
   * `path_filter` 非空：只统计"路径包含该子串"的调用，`call` = 注册后的第 N 次**匹配调用**；
   * 不匹配的调用既不失败也不消耗该规则的计数。
   */
  void FailAt(FsOp op, int call, int times = 1, std::string path_filter = {}) {
    std::scoped_lock lock(latch_);
    Rule rule;
    rule.op = op;
    rule.call = call < 1 ? 1 : call;
    rule.remaining = times < 1 ? 1 : times;
    rule.path_filter = std::move(path_filter);
    rules_.push_back(std::move(rule));
  }

  /**
   * 从"该 op 的下一次匹配调用"起注入 `times` 次失败。
   * 若已有规则占用后续调用，则排在它们之后（不会互相吞掉）。
   */
  void FailNext(FsOp op, int times = 1, std::string path_filter = {}) {
    std::scoped_lock lock(latch_);
    int start = 1;  // 新规则自身 seen=0，目标序号相对"注册后的第 N 次匹配调用"
    for (const auto &rule : rules_) {
      if (rule.op != op || rule.path_filter != path_filter) {
        continue;
      }
      // 已有规则覆盖到目标序号 [call, call+remaining-1]；换算成新规则视角的序号区间。
      const int end_ordinal = rule.call + rule.remaining - 1;
      const int next_from_new_rule = end_ordinal - rule.seen + 1;
      if (next_from_new_rule > start) {
        start = next_from_new_rule;
      }
    }
    Rule rule;
    rule.op = op;
    rule.call = start;
    rule.remaining = times < 1 ? 1 : times;
    rule.path_filter = std::move(path_filter);
    rules_.push_back(std::move(rule));
  }

  /** 全局注入失败次数上限（0 = 不限，默认 0）；达到上限后规则存在也不再注入。 */
  void SetMaxInjectedFailures(int max_injected_failures) {
    std::scoped_lock lock(latch_);
    max_injected_ = max_injected_failures < 0 ? 0 : max_injected_failures;
  }

  /**
   * 写文件（截断重写），成功后可选 fsync。
   *
   * - 父目录不存在会自动创建（测试临时目录场景）；
   * - 注入失败时**不创建/不写**该文件（避免"半写"混淆失败语义）；
   * - `sync_after_write=true` 时内部调用 Fsync()，因此会额外计入一次 kFsync 调用，
   *   并可能被 kFsync 规则注入失败（此时数据已写但持久化失败，正是要测的窗口）。
   */
  auto Write(const std::string &path, std::string_view data, bool sync_after_write = true) -> bool {
    if (ShouldInject(FsOp::kWrite, path)) {
      return false;
    }
    std::error_code error;
    const auto parent = std::filesystem::path(path).parent_path();
    if (!parent.empty()) {
      std::filesystem::create_directories(parent, error);
      if (error) {
        return Fail("create_directories(" + parent.string() + "): " + error.message());
      }
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
      return Fail("open-for-write failed: " + path);
    }
    if (!data.empty()) {
      out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    out.flush();
    const bool write_ok = out.good();
    out.close();
    if (!write_ok) {
      return Fail("write failed: " + path);
    }
    if (!sync_after_write) {
      return true;
    }
    return Fsync(path);
  }

  /** rename（原子发布）：注入失败时源/目标都不动。 */
  auto Rename(const std::string &from, const std::string &to) -> bool {
    if (ShouldInject(FsOp::kRename, from)) {
      return false;
    }
    std::error_code error;
    std::filesystem::rename(from, to, error);
    if (error) {
      return Fail("rename(" + from + " -> " + to + "): " + error.message());
    }
    return true;
  }

  /** fsync 文件（Windows 用 _commit）；文件不存在/失败返回 false。 */
  auto Fsync(const std::string &path) -> bool {
    if (ShouldInject(FsOp::kFsync, path)) {
      return false;
    }
#if defined(_WIN32)
    // P0-3：这里必须用**可写**句柄。`_commit`（FlushFileBuffers）对以 _O_RDONLY 打开的
    // 句柄会失败（EACCES/EBADF）——那会让"注入一次 fsync 失败后下一次应成功"的用例在
    // Windows 上误红（Linux 的 fsync 对只读 fd 是允许的，问题只在 Windows 分支）。
    int fd = -1;
    if (_sopen_s(&fd, path.c_str(), _O_RDWR | _O_BINARY, _SH_DENYNO, 0) != 0 || fd < 0) {
      return Fail("open-for-fsync failed: " + path);
    }
    const int rc = _commit(fd);
    const int saved_errno = errno;
    _close(fd);
    if (rc != 0) {
      return Fail("_commit failed (" + std::to_string(saved_errno) + "): " + path);
    }
#else
    const int fd = ::open(path.c_str(), O_RDONLY);  // NOLINT(cppcoreguidelines-pro-type-vararg)
    if (fd < 0) {
      return Fail("open-for-fsync failed: " + path);
    }
    const int rc = ::fsync(fd);
    const int saved_errno = errno;
    ::close(fd);
    if (rc != 0) {
      return Fail("fsync failed (errno=" + std::to_string(saved_errno) + "): " + path);
    }
#endif
    return true;
  }

  /** 某类操作被调用了几次（失败与成功都算）。 */
  auto Calls(FsOp op) const -> int {
    std::scoped_lock lock(latch_);
    return calls_[static_cast<std::size_t>(op)];
  }

  /** 一共注入了多少次失败。 */
  auto InjectedFailures() const -> int {
    std::scoped_lock lock(latch_);
    return injected_failures_;
  }

  /** 最近一次失败/注入的错误描述（空 = 没有失败）。 */
  auto LastError() const -> std::string {
    std::scoped_lock lock(latch_);
    return last_error_;
  }

  /** 清空规则、计数与错误。 */
  void Reset() {
    std::scoped_lock lock(latch_);
    rules_.clear();
    calls_.fill(0);
    injected_failures_ = 0;
    last_error_.clear();
  }

  /** 当前剩余规则数（调试/断言用）。 */
  auto PendingRules() const -> std::size_t {
    std::scoped_lock lock(latch_);
    return rules_.size();
  }

  static auto OpName(FsOp op) -> const char * {
    switch (op) {
      case FsOp::kWrite:
        return "write";
      case FsOp::kRename:
        return "rename";
      case FsOp::kFsync:
        return "fsync";
    }
    return "<invalid>";
  }

 private:
  /** 若本次调用命中规则：计数、消耗规则、返回 true（调用方直接失败）。 */
  auto ShouldInject(FsOp op, const std::string &path) -> bool {
    std::scoped_lock lock(latch_);
    const auto index = static_cast<std::size_t>(op);
    ++calls_[index];  // Calls() 统计所有调用（含被注入失败与正常透传）
    if (max_injected_ > 0 && injected_failures_ >= max_injected_) {
      return false;  // 已达全局注入上限：即使规则还在也不再失败
    }
    for (auto rule = rules_.begin(); rule != rules_.end(); ++rule) {
      if (rule->op != op || rule->remaining <= 0) {
        continue;
      }
      if (!rule->path_filter.empty() && path.find(rule->path_filter) == std::string::npos) {
        continue;  // 路径不匹配：不消耗该规则的"匹配调用"计数
      }
      // `rule->call` 是该规则的第几个"匹配调用"失败；连续失败时逐次 +1。
      const int ordinal = ++rule->seen;
      if (ordinal != rule->call) {
        continue;
      }
      injected_failures_++;
      rule->remaining--;
      rule->call++;
      last_error_ = "[faulty-fs] injected " + std::string(OpName(op)) + " failure at matched call #" +
                    std::to_string(ordinal) + " path=" + path +
                    (rule->path_filter.empty() ? "" : " filter=" + rule->path_filter);
      if (rule->remaining <= 0) {
        rules_.erase(rule);  // 有限次数：用尽即移除
      }
      return true;
    }
    return false;
  }

  auto Fail(std::string message) -> bool {
    std::scoped_lock lock(latch_);
    last_error_ = "[faulty-fs] " + std::move(message);
    return false;
  }

  mutable std::mutex latch_;
  std::vector<Rule> rules_;
  std::array<int, kFsOpCount> calls_{};
  int injected_failures_{0};
  int max_injected_{0};
  std::string last_error_;
};

}  // namespace bustub::replica::test
