// P2-1a 门禁自证 TU：RaftTestHooks 必须可平凡拷贝（测试注入面不能偷偷塞 std::function /
// 智能指针），且所有测试钩子都是 raw 函数指针 + ctx。
//
// 编译（WSL）：
//   g++ -std=c++17 -Wall -Wextra -Werror -I src/include <本文件> -o /tmp/p2_1a_proof
#include <cstddef>
#include <cstdio>
#include <type_traits>

#include "replication/raft_test_hooks.h"

using bustub::replication::RaftTestHooks;

static_assert(std::is_trivially_copyable_v<RaftTestHooks>, "RaftTestHooks 必须可平凡拷贝");
static_assert(std::is_trivially_destructible_v<RaftTestHooks>, "RaftTestHooks 必须可平凡析构");
static_assert(std::is_standard_layout_v<RaftTestHooks>, "RaftTestHooks 必须是 standard layout");
// 13 个指针字段：1 个单调钟 fn + 1 个 ctx + 11 个崩溃点探针。
static_assert(sizeof(RaftTestHooks) == 13 * sizeof(void *), "RaftTestHooks 应正好是 13 个指针");

int main() {
  RaftTestHooks hooks{};
  RaftTestHooks copy = hooks;  // 平凡拷贝（编译期被 static_assert 保证是 memcpy 语义）
  (void)copy;
  std::printf("RaftTestHooks: sizeof=%zu, trivially_copyable=%d, standard_layout=%d\n",
              sizeof(RaftTestHooks), static_cast<int>(std::is_trivially_copyable_v<RaftTestHooks>),
              static_cast<int>(std::is_standard_layout_v<RaftTestHooks>));
  return 0;
}
