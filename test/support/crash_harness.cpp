//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crash_harness.cpp
//
// Identification: test/support/crash_harness.cpp
//
// 方向一 C1：跨进程真崩 harness 的实现（见 crash_harness.h 的文件头说明）。
//
// POSIX 实现要点：
//   - fork 前先打开 stdout/stderr 日志文件，子进程 dup2 到 1/2；父进程等待后回读尾部；
//   - 子进程在 fork 与 exec 之间只做 dup2/chdir/setenv/execv/_exit（不分配、不析构）；
//   - 父进程用 WNOHANG + 5ms 轮询实现超时，超时 kill(SIGKILL) 后再 waitpid 收尸；
//   - 退出码 126/127 是"exec 前失败/exec 失败"的约定值，标记 spawn_ok=false。
//
//===----------------------------------------------------------------------===//

#include "crash_harness.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>  // NOLINT
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <csignal>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace bustub::replica::test {

namespace {

#if defined(_WIN32)
constexpr const char *kPlatformNote =
    "Windows：crash harness 需要 POSIX fork/exec（CreateProcess 未实现）；"
    "按 doc33 §5.3 以 GTEST_SKIP 登记平台差异";
#endif

/** 子进程输出最多回读多少字节（足够覆盖断言消息，不把大日志搬进内存）。 */
constexpr std::size_t kChildOutputTailBytes = 8U * 1024U;

/** 子进程日志文件序号（同一父进程内多子进程不重名）。 */
std::atomic<std::uint64_t> g_child_sequence{0};

auto ReadTail(const std::string &path) -> std::string {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return {};
  }
  in.seekg(0, std::ios::end);
  const auto end = in.tellg();
  if (end <= 0) {
    return {};
  }
  const auto size = static_cast<std::streamoff>(end);
  const auto start = size > static_cast<std::streamoff>(kChildOutputTailBytes)
                         ? size - static_cast<std::streamoff>(kChildOutputTailBytes)
                         : std::streamoff{0};
  in.seekg(start, std::ios::beg);
  std::string tail(static_cast<std::size_t>(size - start), '\0');
  in.read(tail.data(), static_cast<std::streamsize>(tail.size()));
  return tail;
}

auto StatusName(CrashChildStatus status) -> const char * {
  switch (status) {
    case CrashChildStatus::kUnsupported:
      return "unsupported";
    case CrashChildStatus::kSpawnFailed:
      return "spawn_failed";
    case CrashChildStatus::kTimedOut:
      return "timed_out";
    case CrashChildStatus::kSignaled:
      return "signaled";
    case CrashChildStatus::kExited:
      return "exited";
  }
  return "<invalid>";
}

auto Join(const std::vector<std::string> &items, const std::string &separator) -> std::string {
  std::string joined;
  for (std::size_t index = 0; index < items.size(); index++) {
    if (index != 0) {
      joined += separator;
    }
    joined += items[index];
  }
  return joined;
}

#if !defined(_WIN32)
/** 相对可执行路径按父进程 cwd 解析成绝对路径（子进程 chdir 后 execv 仍能找到）。 */
auto ResolveExecutable(const std::string &path) -> std::string {
  if (path.empty()) {
    return {};
  }
  std::error_code error;
  const auto absolute = std::filesystem::absolute(path, error);
  if (error) {
    return path;
  }
  return absolute.string();
}
#endif

}  // namespace

auto CrashChildResult::Crashed(CrashAction expected_action) const -> bool {
#if !defined(_WIN32)
  if (expected_action == CrashAction::kAbort) {
    return status == CrashChildStatus::kSignaled && signal == SIGABRT;
  }
  return status == CrashChildStatus::kExited && exit_code == kCrashExitCode;
#else
  (void)expected_action;  // Windows 不实现真崩（调用方 GTEST_SKIP）
  return false;
#endif
}

auto CrashChildResult::Describe() const -> std::string {
  std::string text = "[crash-harness] status=";
  text += StatusName(status);
  text += " exit_code=";
  text += std::to_string(exit_code);
  text += " signal=";
  text += std::to_string(signal);
  text += " timed_out=";
  text += timed_out ? "true" : "false";
  text += " spawn_ok=";
  text += spawn_ok ? "true" : "false";
  text += "\n  executable=";
  text += executable;
  text += "\n  argv=";
  text += Join(argv, " ");
  if (!diagnostics.empty()) {
    text += "\n  diagnostics=";
    text += diagnostics;
  }
  if (!stderr_tail.empty()) {
    text += "\n  --- child stderr tail ---\n";
    text += stderr_tail;
  }
  if (!stdout_tail.empty()) {
    text += "\n  --- child stdout tail ---\n";
    text += stdout_tail;
  }
  return text;
}

CrashHarness::CrashHarness(std::string executable_path) : executable_path_(std::move(executable_path)) {}

auto CrashHarness::SupportedByPlatform() -> bool {
#if defined(_WIN32)
  return false;
#else
  return true;
#endif
}

auto CrashHarness::SelfExecutablePath() -> std::string {
#if defined(_WIN32)
  char buffer[MAX_PATH] = {};
  const auto length = ::GetModuleFileNameA(nullptr, buffer, static_cast<DWORD>(sizeof(buffer)));
  if (length == 0 || length >= sizeof(buffer)) {
    return {};
  }
  return std::string(buffer, length);
#elif defined(__linux__)
  std::vector<char> buffer(4096, '\0');
  const auto length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (length <= 0) {
    return {};
  }
  return std::string(buffer.data(), static_cast<std::size_t>(length));
#elif defined(__APPLE__)
  std::vector<char> buffer(4096, '\0');
  std::uint32_t size = static_cast<std::uint32_t>(buffer.size());
  if (::_NSGetExecutablePath(buffer.data(), &size) != 0) {
    return {};
  }
  return std::string(buffer.data());
#else
  return {};
#endif
}

auto CrashHarness::Run(const CrashChildSpec &spec) -> CrashChildResult {
  CrashChildResult result;
  result.executable = executable_path_.empty() ? SelfExecutablePath() : executable_path_;
  result.argv.push_back(result.executable);
  for (const auto &argument : spec.args) {
    result.argv.push_back(argument);
  }

#if defined(_WIN32)
  result.status = CrashChildStatus::kUnsupported;
  result.diagnostics = kPlatformNote;
  return result;
#else
  if (result.executable.empty()) {
    result.status = CrashChildStatus::kSpawnFailed;
    result.diagnostics = "cannot determine current executable path (SelfExecutablePath returned empty)";
    return result;
  }
  result.executable = ResolveExecutable(result.executable);

  // 子进程 env：调用方 env 在前，BUSTUB_CRASH_* 在最后设置（harness 拥有最终解释权）。
  std::vector<std::pair<std::string, std::string>> environment = spec.env;
  environment.emplace_back(kCrashPointEnv, CrashPointName(spec.point));
  environment.emplace_back(kCrashActionEnv, CrashActionName(spec.action));
  if (!spec.tag.empty()) {
    environment.emplace_back(kCrashTagEnv, spec.tag);
  }
  for (const auto &[key, value] : environment) {
    if (key.empty() || key.find('=') != std::string::npos || value.find('\0') != std::string::npos) {
      result.status = CrashChildStatus::kSpawnFailed;
      result.diagnostics = "invalid env pair key=\"" + key + "\"";
      return result;
    }
  }

  // argv 的 char* 视图必须在 fork 前构造好（子进程里不做分配）。
  std::vector<char *> argv_ptrs;
  argv_ptrs.reserve(result.argv.size() + 1);
  for (auto &argument : result.argv) {
    argv_ptrs.push_back(const_cast<char *>(argument.c_str()));
  }
  argv_ptrs.push_back(nullptr);

  // 1) 准备重定向文件（父进程先打开；子进程只 dup2）。
  std::error_code log_error;
  auto log_dir = std::filesystem::temp_directory_path(log_error);
  if (log_error) {
    result.status = CrashChildStatus::kSpawnFailed;
    result.diagnostics = "temp_directory_path failed: " + log_error.message();
    return result;
  }
  log_dir /= "bustub_crash_harness";
  std::filesystem::create_directories(log_dir, log_error);
  if (log_error) {
    result.status = CrashChildStatus::kSpawnFailed;
    result.diagnostics = "create_directories(" + log_dir.string() + ") failed: " + log_error.message();
    return result;
  }
  const auto sequence = g_child_sequence.fetch_add(1, std::memory_order_relaxed);
  const auto stem = "child-" + std::to_string(static_cast<long>(::getpid())) + "-" + std::to_string(sequence);
  const auto stdout_path = (log_dir / (stem + ".out")).string();
  const auto stderr_path = (log_dir / (stem + ".err")).string();
  const int stdout_fd = ::open(stdout_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);  // NOLINT
  const int stderr_fd = ::open(stderr_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);  // NOLINT
  if (stdout_fd < 0 || stderr_fd < 0) {
    if (stdout_fd >= 0) {
      ::close(stdout_fd);
    }
    if (stderr_fd >= 0) {
      ::close(stderr_fd);
    }
    std::error_code ignored;
    std::filesystem::remove(stdout_path, ignored);
    std::filesystem::remove(stderr_path, ignored);
    result.status = CrashChildStatus::kSpawnFailed;
    result.diagnostics = "cannot open child log files: errno=" + std::to_string(errno);
    return result;
  }

  // 2) fork + exec。
  const pid_t pid = ::fork();
  if (pid < 0) {
    ::close(stdout_fd);
    ::close(stderr_fd);
    std::error_code ignored;
    std::filesystem::remove(stdout_path, ignored);
    std::filesystem::remove(stderr_path, ignored);
    result.status = CrashChildStatus::kSpawnFailed;
    result.diagnostics = "fork failed: errno=" + std::to_string(errno);
    return result;
  }
  if (pid == 0) {
    // 子进程：只做少量无分配调用，然后 execv。
    ::dup2(stdout_fd, STDOUT_FILENO);
    ::dup2(stderr_fd, STDERR_FILENO);
    ::close(stdout_fd);
    ::close(stderr_fd);
    if (!spec.work_dir.empty() && ::chdir(spec.work_dir.c_str()) != 0) {
      ::_exit(126);  // chdir 失败（exec 前约定退出码）
    }
    for (const auto &[key, value] : environment) {
      if (::setenv(key.c_str(), value.c_str(), 1) != 0) {
        ::_exit(126);
      }
    }
    ::execv(result.executable.c_str(), argv_ptrs.data());
    ::_exit(127);  // execv 失败
  }
  ::close(stdout_fd);
  ::close(stderr_fd);

  // 3) 父进程等待（带超时；超时 SIGKILL 后收尸）。
  int status = 0;
  bool wait_failed = false;
  bool timed_out = false;
  const auto deadline = std::chrono::steady_clock::now() + spec.timeout;
  while (true) {
    const pid_t waited = ::waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      break;
    }
    if (waited < 0) {
      if (errno == EINTR) {
        continue;
      }
      wait_failed = true;
      result.diagnostics = "waitpid failed: errno=" + std::to_string(errno);
      break;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      timed_out = true;
      ::kill(pid, SIGKILL);
      while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  // 4) 分类结果 + 回读子进程输出尾部。
  result.timed_out = timed_out;
  if (timed_out) {
    result.status = CrashChildStatus::kTimedOut;
  } else if (wait_failed) {
    result.status = CrashChildStatus::kSpawnFailed;
  } else if (WIFSIGNALED(status)) {
    result.status = CrashChildStatus::kSignaled;
    result.signal = WTERMSIG(status);
    result.spawn_ok = true;  // 子进程真实跑起来后被杀
  } else if (WIFEXITED(status)) {
    result.status = CrashChildStatus::kExited;
    result.exit_code = WEXITSTATUS(status);
    // 126 = chdir/setenv 失败，127 = execv 失败；两者都说明子进程没有真正跑起来。
    result.spawn_ok = result.exit_code != 126 && result.exit_code != 127;
  } else {
    result.status = CrashChildStatus::kSpawnFailed;
    result.spawn_ok = false;
  }
  result.stdout_tail = ReadTail(stdout_path);
  result.stderr_tail = ReadTail(stderr_path);
  std::error_code remove_error;
  std::filesystem::remove(stdout_path, remove_error);
  std::filesystem::remove(stderr_path, remove_error);
  return result;
#endif
}

auto CrashHarness::RunAndValidate(const CrashChildSpec &spec, CrashChildResult *result_out) -> bool {
  const auto result = Run(spec);
  if (result_out != nullptr) {
    *result_out = result;
  }
  if (!result.Crashed(spec.action)) {
    std::fprintf(stderr, "[crash-harness] child did not crash as expected (action=%s):\n%s\n",
                 CrashActionName(spec.action), result.Describe().c_str());
    return false;
  }
  return true;
}

}  // namespace bustub::replica::test
