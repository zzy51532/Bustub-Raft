# -*- coding: utf-8 -*-
"""P2-1a：把 term_vote_lease_safety_test.cpp 的 monotonic_now lambda 注入改成
RaftTestHooks raw fn+ctx（static thunk + this）。

该文件是 CRLF 行尾（P2-0 记录：clang-format 19.1.5 DeriveLF 原样保留），
所以统一按 "\r\n" 匹配/替换并保持原行尾。
"""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
TARGET = ROOT / "test/replica/term_vote_lease_safety_test.cpp"

OLD_HEADER = (
    "//   - 单调钟用 test/support/faulty_clock.h 注入（`RaftDeps::monotonic_now`），\r\n"
    "//     测试手动推进时间，因此 lease 边界/时钟跳变是**确定性**的、不 sleep 等过期；\r\n"
)
NEW_HEADER = (
    "//   - 单调钟用 test/support/faulty_clock.h 注入（`RaftTestHooks::monotonic_now` 的\r\n"
    "//     raw fn+ctx），测试手动推进时间，因此 lease 边界/时钟跳变是**确定性**的、不 sleep\r\n"
    "//     等过期；\r\n"
)

OLD_ASSEMBLY = (
    "    deps_.monotonic_now = [this]() {\r\n"
    "      std::scoped_lock lock(clock_mutex_);\r\n"
    "      return clock_.SteadyNow();\r\n"
    "    };\r\n"
)
NEW_ASSEMBLY = (
    "    // 方向一 C5（P2-1a）：单调钟注入走 RaftTestHooks 的 raw fn+ctx（static thunk + this）。\r\n"
    "    deps_.test_hooks.monotonic_now = &NodeHarness::ClockThunk;\r\n"
    "    deps_.test_hooks.monotonic_now_ctx = this;\r\n"
)

OLD_MEMBER = (
    "  std::unique_ptr<RaftNode> node_;\r\n"
    "};\r\n"
)
NEW_MEMBER = (
    "  // 声明顺序保证 ctx 不悬空：node_ 声明在 clock_/clock_mutex_ 之后，逆序析构时先于\r\n"
    "  // clock_ 销毁；deps_ 只借用 ctx，不拥有。\r\n"
    "  std::unique_ptr<RaftNode> node_;\r\n"
    "};\r\n"
)

THUNK = (
    "  /**\r\n"
    "   * RaftTestHooks::monotonic_now 的 static thunk：ctx = this，锁内读 FaultyClock\r\n"
    "   * （与改造前的 lambda 语义逐字等价：同一把 clock_mutex_、同一个 SteadyNow()）。\r\n"
    "   */\r\n"
    "  static auto ClockThunk(void *ctx) -> std::chrono::steady_clock::time_point {\r\n"
    "    auto *self = static_cast<NodeHarness *>(ctx);\r\n"
    "    std::scoped_lock lock(self->clock_mutex_);\r\n"
    "    return self->clock_.SteadyNow();\r\n"
    "  }\r\n"
    "\r\n"
)

OLD_PRIVATE = " private:\r\n  void ConfigurePeers() {\r\n"
NEW_PRIVATE = " private:\r\n" + THUNK + "  void ConfigurePeers() {\r\n"


def main() -> int:
    with open(TARGET, encoding="utf-8", newline="") as handle:
        text = handle.read()
    original = text
    for old, new in (
        (OLD_HEADER, NEW_HEADER),
        (OLD_ASSEMBLY, NEW_ASSEMBLY),
        (OLD_PRIVATE, NEW_PRIVATE),
        (OLD_MEMBER, NEW_MEMBER),
    ):
        if text.count(old) != 1:
            print(f"[p2_1a] FAIL: pattern count={text.count(old)} for {old[:60]!r}")
            return 1
        text = text.replace(old, new, 1)
    with open(TARGET, "w", encoding="utf-8", newline="") as handle:
        handle.write(text)
    print(f"[p2_1a] OK: {TARGET} {len(original)} -> {len(text)} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
