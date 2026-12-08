//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crash_harness.h
//
// Identification: test/support/crash_harness.h
//
// 方向一 C1：跨进程真崩 harness（仅测试基础设施，不进入生产 target）。
//
// 做三件事（对应 docs/整合/34 §1.3 的注入模型）：
//   1. **跑子进程**：`fork` + `execv` 重新执行"当前测试二进制"，用
//      `--gtest_filter=<child-test>` 只跑"子进程工作负载"用例；同时注入
//      BUSTUB_CRASH_POINT / BUSTUB_CRASH_ACTION / BUSTUB_CRASH_TAG 与调用方 env。
//      子进程在工作负载的指令边界调用 `crash_point::Hit(id)`，命中即 abort/_Exit——
//      跳过所有析构/close/flush，等价 kill -9 / 掉电。
//   2. **父进程等待**：`waitpid` 带超时（超时 kill -9 并标记 kTimedOut），并把子进程
//      stdout/stderr 重定向到临时文件、回读尾部（用于断言"命中点确实打印了"以及失败诊断）。
//   3. **重启/校验辅助**：`RunAndValidate` 校验"必须按指定动作真崩"（abort→SIGABRT，
//      exit→退出码 9），`CrashAndRecover` 再在同一工作目录上执行父进程恢复回调。
//
// "父进程重启"故意**不在 harness 里 fork**：恢复断言必须在父进程可见（与 C5
// crash_points_test 的判定模板一致：收尸 → 用同一目录重建组件 → 断言期望恢复状态）。
//
// 平台：
//   - Linux/macOS：完整实现（POSIX fork/exec）。
//   - Windows：`Run` 返回 `CrashChildStatus::kUnsupported`，调用方 `GTEST_SKIP` 并注明
//     （对应 docs/整合/33 §5.3 的平台差异表：fork+_exit 真崩仅 POSIX）。如需 Windows
//     支持，后续可用 CreateProcess 在此文件内补齐，测试侧 API 不变。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "crash_point.h"

namespace bustub::replica::test {

/** 子进程的结束方式。 */
enum class CrashChildStatus : std::uint8_t {
  kUnsupported,  // 当前平台不支持（Windows）
  kSpawnFailed,  // fork/exec/重定向失败（看 diagnostics）
  kTimedOut,     // 超过 spec.timeout，已被 SIGKILL
  kSignaled,     // 被信号终止（kAbort 期望 SIGABRT）
  kExited,       // 正常退出（kExit 期望 kCrashExitCode）
};

/**
 * 一次"崩溃子进程"的调度参数。
 *
 * 默认子进程 argv = `{可执行文件, [spec.args...]}`；调用方通常把 `args` 设为
 * `{"--gtest_filter=<Suite>.<ChildWorkloadTest>"}`，让子进程只跑工作负载用例。
 */
struct CrashChildSpec {
  CrashPointId point{CrashPointId::kP1};
  CrashAction action{CrashAction::kAbort};
  std::vector<std::string> args;
  /** 追加/覆盖的环境变量（在每次 spawn 时设置；BUSTUB_CRASH_* 由 harness 最后设置，不可被覆盖）。 */
  std::vector<std::pair<std::string, std::string>> env;
  /** 子进程工作目录（空 = 继承父进程 cwd）。相对路径按父进程 cwd 解析。 */
  std::string work_dir;
  std::chrono::milliseconds timeout{std::chrono::seconds(30)};
  /** 非空时设置 BUSTUB_CRASH_TAG，附加到命中日志，便于区分场景。 */
  std::string tag;
};

/** 子进程结果（含 stdout/stderr 尾部，报错时直接贴进 gtest 断言消息）。 */
struct CrashChildResult {
  CrashChildStatus status{CrashChildStatus::kSpawnFailed};
  bool spawn_ok{false};   // exec 成功且子进程确实运行了（退出码 126/127 视为 spawn 失败）
  int exit_code{-1};      // 仅 kExited 有意义
  int signal{0};          // 仅 kSignaled 有意义
  bool timed_out{false};
  std::string executable;
  std::vector<std::string> argv;
  std::string stdout_tail;  // 最后约 8 KiB
  std::string stderr_tail;
  std::string diagnostics;  // harness 自身的错误（spawn 失败/平台不支持等）

  auto Signaled() const -> bool { return status == CrashChildStatus::kSignaled; }
  auto Exited() const -> bool { return status == CrashChildStatus::kExited; }

  /**
   * 是否"按 expected_action 真崩"：
   *   - kAbort：被 SIGABRT 终止（std::abort）；
   *   - kExit ：正常退出且退出码为 kCrashExitCode（9）。
   */
  auto Crashed(CrashAction expected_action) const -> bool;

  /** 多行诊断：状态/退出码/信号 + argv + 输出尾部。 */
  auto Describe() const -> std::string;
};

/**
 * 真崩 harness。默认使用"当前测试二进制"作为子进程可执行文件（SelfExecutablePath）。
 */
class CrashHarness {
 public:
  explicit CrashHarness(std::string executable_path = {});

  auto ExecutablePath() const -> const std::string & { return executable_path_; }

  /** 当前平台是否支持真崩 harness（POSIX = true；Windows = false）。 */
  static auto SupportedByPlatform() -> bool;

  auto Supported() const -> bool { return SupportedByPlatform(); }

  /** 当前进程的可执行文件绝对路径（Linux: /proc/self/exe；Windows: GetModuleFileNameA）。 */
  static auto SelfExecutablePath() -> std::string;

  /** 跑子进程并等待其结束（超时则 SIGKILL）。 */
  auto Run(const CrashChildSpec &spec) -> CrashChildResult;

  /**
   * 跑子进程并校验"必须真崩"：
   * 返回 true 当且仅当 result.Crashed(spec.action)（同时把结果写进 result_out）。
   * 失败时向 stderr 打一行诊断（gtest 断言消息里再带 result.Describe()）。
   */
  auto RunAndValidate(const CrashChildSpec &spec, CrashChildResult *result_out) -> bool;

  /**
   * "崩溃 → 重启恢复"一条龙：
   *   1) RunAndValidate 确认子进程真崩；
   *   2) 在父进程执行 recovery()（要求返回 bool），作为"用同一目录重启并断言恢复状态"。
   * 返回 true 当且仅当"真崩"且 recovery() 为 true。
   */
  template <typename RecoveryFn>
  auto CrashAndRecover(const CrashChildSpec &spec, RecoveryFn &&recovery, CrashChildResult *result_out) -> bool {
    if (!RunAndValidate(spec, result_out)) {
      return false;
    }
    return static_cast<bool>(recovery());
  }

 private:
  std::string executable_path_;
};

}  // namespace bustub::replica::test
