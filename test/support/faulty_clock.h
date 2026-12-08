//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// faulty_clock.h
//
// Identification: test/support/faulty_clock.h
//
// 方向一 C1：可注入的单调钟/墙钟（仅测试基础设施，header-only）。
//
// 用途：
//   - 租约（lease）/选举超时/快照周期等逻辑依赖 `std::chrono::steady_clock` 与
//     `std::chrono::system_clock`；测试需要**确定性地**推进时间、注入墙钟跳变
//     （NTP 回拨/前跳）而不真的 sleep，也不依赖机器速度。
//   - 本类不接入生产代码（C1 不改 src/** 的时钟调用点）：测试把 `FaultyClock` 的
//     `SteadyNow()/WallNow()` 作为"时间源"传给被测逻辑，或在断言里用它建立时间线。
//
// 语义：
//   - `SteadyNow()` = 构造时的单调钟基准 + 累积推进量（手动 Advance 才前进，绝不回退）；
//   - `WallNow()`   = 构造时的墙钟基准 + 累积推进量 + 墙钟偏移（偏移可为负，用于跳变）；
//   - `Advance(d)` 推进"经过的时间"（单调钟与墙钟一起走）；
//     `AdvanceWall(d)` 只改墙钟偏移（注入时钟跳变，单调钟不受影响）。
//
// 示例：
//   FaultyClock clock;
//   clock.Advance(std::chrono::milliseconds(250));   // 模拟 250ms 经过
//   clock.AdvanceWall(-std::chrono::seconds(2));     // 模拟 NTP 回拨 2s
//
//===----------------------------------------------------------------------===//

#pragma once

#include <chrono>

namespace bustub::replica::test {

/**
 * 可注入的时间源：单调钟与墙钟各自维护"基准 + 累积量"，手动推进。
 *
 * 线程安全：本类**不加锁**。测试时间线一般由单线程驱动；若多线程共享，
 * 调用方需自行保证同步（或者每个线程各自持有一份、在断言侧合并）。
 */
class FaultyClock {
 public:
  using SteadyClock = std::chrono::steady_clock;
  using WallClock = std::chrono::system_clock;
  using SteadyDuration = SteadyClock::duration;
  using WallDuration = WallClock::duration;

  /** 以"当前真实时间"为基准（之后只有手动推进/偏移才变化）。 */
  FaultyClock() : steady_origin_(SteadyClock::now()), wall_origin_(WallClock::now()) {}

  /** 指定基准时间（测试可固定到任意时间点，便于断言绝对时间）。 */
  FaultyClock(SteadyClock::time_point steady_origin, WallClock::time_point wall_origin)
      : steady_origin_(steady_origin), wall_origin_(wall_origin) {}

  /** 当前单调钟读数（只随 Advance/AdvanceSteady 前进）。 */
  auto SteadyNow() const -> SteadyClock::time_point { return steady_origin_ + elapsed_steady_; }

  /** 当前墙钟读数（随 Advance 前进，并受墙钟偏移影响；可因偏移而"倒流"）。 */
  auto WallNow() const -> WallClock::time_point {
    return std::chrono::time_point_cast<WallClock::duration>(wall_origin_ +
                                                             std::chrono::duration_cast<WallDuration>(elapsed_steady_) +
                                                             wall_offset_);
  }

  /** 自构造以来"经过的时间"（单调钟口径）。 */
  auto SteadyElapsed() const -> SteadyDuration { return elapsed_steady_; }

  /** 当前墙钟偏移（相对"单调经过时间"的额外偏差）。 */
  auto WallOffset() const -> WallDuration { return wall_offset_; }

  /** 推进经过的时间：单调钟与墙钟一起前进（不会让单调钟回退）。 */
  template <typename Rep, typename Period>
  void Advance(const std::chrono::duration<Rep, Period> &delta) {
    AdvanceSteady(delta);
  }

  /** 只推进单调钟（不改变墙钟偏移）。 */
  template <typename Rep, typename Period>
  void AdvanceSteady(const std::chrono::duration<Rep, Period> &delta) {
    elapsed_steady_ += std::chrono::duration_cast<SteadyDuration>(delta);
  }

  /** 只注入墙钟偏移（模拟 NTP 跳变；单调钟不动）。 */
  template <typename Rep, typename Period>
  void AdvanceWall(const std::chrono::duration<Rep, Period> &delta) {
    wall_offset_ += std::chrono::duration_cast<WallDuration>(delta);
  }

  /** 直接设置墙钟偏移（覆盖之前注入的所有偏移）。 */
  template <typename Rep, typename Period>
  void SetWallOffset(const std::chrono::duration<Rep, Period> &offset) {
    wall_offset_ = std::chrono::duration_cast<WallDuration>(offset);
  }

  /** 回到构造时的基准（清空推进量与偏移）。 */
  void Reset() {
    elapsed_steady_ = SteadyDuration::zero();
    wall_offset_ = WallDuration::zero();
  }

 private:
  SteadyClock::time_point steady_origin_;
  WallClock::time_point wall_origin_;
  SteadyDuration elapsed_steady_{SteadyDuration::zero()};
  WallDuration wall_offset_{WallDuration::zero()};
};

}  // namespace bustub::replica::test
