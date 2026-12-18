//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// crash_point.h
//
// Identification: test/support/crash_point.h
//
// 方向一 C1：崩溃点注册表（仅测试基础设施，不进入生产 target）。
//
// 背景（docs/整合/34_崩溃矩阵与恢复语义.md）：
//   P/F/S/I/A 五类共 28 个崩溃点。C1 只提供**可重复寻址的崩溃点原语**；
//   各点在 RaftNode / SnapshotService / apply 路径上的真正调用点属 C5（crash_points_test），
//   且需要 RaftTestHooks（默认 nullptr）——本提交不改 src/replication 生产代码。
//
// 命中方式（环境变量，跨进程生效，便于 fork/exec 子进程真崩）：
//   BUSTUB_CRASH_POINT  = P-1..P-6 / F-1..F-6 / S-1..S-5 / I-1..I-7 / A-1..A-4
//                         / M-1..M-6（M5 成员配置条目 / joint→C_new / 自移除边界）
//                         （未设置或空 = 关闭所有崩溃点）
//   BUSTUB_CRASH_ACTION = abort（默认，std::abort → SIGABRT）
//                       | exit（std::_Exit(9)，跳过析构/close/flush，等价 kill -9）
//   BUSTUB_CRASH_TAG    = 可选，附加在命中日志里（用于区分场景/seed）
//
// 语义：
//   - `Hit(id)` 是"指令边界探针"：只有环境变量指定的点与 `id` 相同才终止进程，
//     否则立即返回（调用方继续正常路径）。因此同一个测试二进制既能当父进程，
//     也能被 crash_harness 以同一可执行文件 fork/exec 成"到点就崩"的子进程。
//   - 命中时先打印一行 `[crash-point] hit <POINT> action=... pid=... tag=...` 到 stderr
//     并 flush，再终止；父进程/测试断言可据此确认"真崩在了指定点"。
//   - 环境变量非法（拼错点号/动作）时**不静默**：打印配置错误并以
//     kCrashConfigErrorExitCode 退出，避免"没崩却算通过"的假绿。
//
// 平台：POSIX 下 abort/exit 都可被父进程 waitpid 精确识别；Windows 上
//   smoke harness 直接 GTEST_SKIP（见 crash_harness.h），但本文件本身可编译。
//
//===----------------------------------------------------------------------===//

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace bustub::replica::test {

/**
 * 28 个崩溃点（编号与 docs/整合/34 的 §2–§6 逐字一致）。
 *
 * 注意与不变量 I1–I14 的消歧：崩溃点**带连字符**（P-1、I-1…），
 * 不变量**不带**（I1…I14），不要把 I-4 与 I4 混读。
 */
enum class CrashPointId : std::uint8_t {
  // P 类：Propose / leader 写路径（6）
  kP1,
  kP2,
  kP3,
  kP4,
  kP5,
  kP6,
  // F 类：follower 入站 AppendEntries（6）
  kF1,
  kF2,
  kF3,
  kF4,
  kF5,
  kF6,
  // S 类：快照生成 / 发布 / 回收（5）
  kS1,
  kS2,
  kS3,
  kS4,
  kS5,
  // I 类：InstallSnapshot 安装（7；v1 全量 + v2 分块）
  kI1,
  kI2,
  kI3,
  kI4,
  kI5,
  kI6,
  kI7,
  // A 类：Apply / ACK 可见性（4）
  kA1,
  kA2,
  kA3,
  kA4,
  // M 类：membership 配置变更 / joint→C_new / 自移除（6；M5 新增）
  kM1,
  kM2,
  kM3,
  kM4,
  kM5,
  kM6,

  kCount,
};

/** 命中后的终止方式。 */
enum class CrashAction : std::uint8_t {
  kAbort,  // std::abort()：父进程 waitpid 看到 WIFSIGNALED + SIGABRT
  kExit,   // std::_Exit(kCrashExitCode)：跳过析构/close/flush，等价 kill -9
};

inline constexpr const char *kCrashPointEnv = "BUSTUB_CRASH_POINT";
inline constexpr const char *kCrashActionEnv = "BUSTUB_CRASH_ACTION";
inline constexpr const char *kCrashTagEnv = "BUSTUB_CRASH_TAG";

/** exit 动作使用的退出码（docs/整合/34 §1.3 与既有 crash_matrix_test 的 _exit(9) 口径一致）。 */
inline constexpr int kCrashExitCode = 9;

/** 环境变量非法时使用的退出码（父进程应据此判定"配置错误"，而不是"按预期崩溃"）。 */
inline constexpr int kCrashConfigErrorExitCode = 70;

/** `P-1` 这种规范名字；越界返回 "<invalid>"。 */
auto CrashPointName(CrashPointId point) -> const char *;

/** `abort` / `exit`。 */
auto CrashActionName(CrashAction action) -> const char *;

/** 返回 'P' / 'F' / 'S' / 'I' / 'A' / 'M'；越界返回 '?'。 */
auto CrashPointCategory(CrashPointId point) -> char;

/** 解析点名（大小写不敏感、允许首尾空白）；非法返回 nullopt。 */
auto ParseCrashPoint(std::string_view text) -> std::optional<CrashPointId>;

/** 解析动作名（大小写不敏感、允许首尾空白）；非法返回 nullopt。 */
auto ParseCrashAction(std::string_view text) -> std::optional<CrashAction>;

/** 既有 28 个点，按 P→F→S→I→A 顺序（旧矩阵/门禁口径不变）。 */
auto AllCrashPoints() -> const std::vector<CrashPointId> &;

/** M5 新增的 6 个 membership 崩溃点（M-1…M-6），按编号顺序。 */
auto AllMembershipCrashPoints() -> const std::vector<CrashPointId> &;

/** 环境变量解析结果（仅当至少设置了 BUSTUB_CRASH_POINT 时返回有值）。 */
struct CrashPointConfig {
  CrashPointId point{CrashPointId::kP1};
  CrashAction action{CrashAction::kAbort};  // 未设置 BUSTUB_CRASH_ACTION 时默认 abort
  std::string tag;
};

/**
 * 从环境变量读配置：
 *   - BUSTUB_CRASH_POINT 未设置/空 => nullopt（崩溃点关闭，不算错误）；
 *   - 非法值 => nullopt + *error 填原因；
 *   - 设置了点但 BUSTUB_CRASH_ACTION 为空 => action 默认 kAbort。
 */
auto CrashPointConfigFromEnv(std::string *error) -> std::optional<CrashPointConfig>;

/**
 * 崩溃点探针：命中则打印并终止，未命中立即返回。
 *
 * 生产代码**不得**调用本函数（静态门禁会检查 src/** 不含 crash_point.h）；
 * 它只在 test/ 的故障装饰器/子进程工作负载里使用。
 */
void Hit(CrashPointId point);

/** 同 `Hit`；`MaybeCrash` 这个名字强调调用点是"可能崩的指令边界"。 */
inline void MaybeCrash(CrashPointId point) { Hit(point); }

}  // namespace bustub::replica::test
