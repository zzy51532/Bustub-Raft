//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// linearizability_test.cpp
//
// 线性一致性检查器本身的自测：已知可线性化/不可线性化的历史，以及
// ok/failed/unknown 状态语义与 256 操作容量。检查器写错的话，后面拿它验证
// 集群就是自欺欺人。
//
//===----------------------------------------------------------------------===//

#include <chrono>  // NOLINT
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/linearizability.h"

namespace bustub::replication {

namespace {

auto Write(const std::string &value, std::int64_t start, std::int64_t end,
           LinearizabilityOp::Status status = LinearizabilityOp::Status::kOk) -> LinearizabilityOp {
  return LinearizabilityOp{LinearizabilityOp::Kind::kWrite, value, start, end, status};
}

auto Read(const std::string &value, std::int64_t start, std::int64_t end,
          LinearizabilityOp::Status status = LinearizabilityOp::Status::kOk) -> LinearizabilityOp {
  return LinearizabilityOp{LinearizabilityOp::Kind::kRead, value, start, end, status};
}

using Status = LinearizabilityOp::Status;

}  // namespace

TEST(LinearizabilityTest, SequentialWritesAndReadsAreLinearizable) {
  std::vector<LinearizabilityOp> history{
      Write("a", 0, 10),
      Read("a", 11, 20),
      Write("b", 21, 30),
      Read("b", 31, 40),
  };
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;
}

TEST(LinearizabilityTest, StaleReadIsRejected) {
  // 写完 b 之后还读到 a：无论怎么排序都不成立。
  std::vector<LinearizabilityOp> history{
      Write("a", 0, 10),
      Write("b", 11, 20),
      Read("a", 21, 30),
  };
  std::string reason;
  EXPECT_FALSE(CheckLinearizable(history, &reason));
  EXPECT_FALSE(reason.empty());
}

TEST(LinearizabilityTest, OverlappingWritesAllowEitherOrder) {
  // 两次写重叠：b 后线性化读 b 可以；a 后线性化读 a 也可以（a 的线性化点可以晚于 b）。
  std::vector<LinearizabilityOp> ok{Write("a", 0, 10), Write("b", 5, 15), Read("b", 16, 20)};
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(ok, &reason)) << reason;

  std::vector<LinearizabilityOp> also_ok{Write("a", 0, 10), Write("b", 5, 15), Read("a", 16, 20)};
  EXPECT_TRUE(CheckLinearizable(also_ok, &reason)) << "重叠的写允许 a 排在 b 之后";

  // 不重叠就不行了：a 在 5 之前完成，b 在 6 之后开始，最后不可能还是 a。
  std::vector<LinearizabilityOp> bad{Write("a", 0, 5), Write("b", 6, 10), Read("a", 11, 15)};
  EXPECT_FALSE(CheckLinearizable(bad, &reason));
}

TEST(LinearizabilityTest, ReadBeforeWriteSeesInitialValue) {
  std::vector<LinearizabilityOp> history{Read("", 0, 5), Write("a", 6, 10), Read("a", 11, 15)};
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason, "")) << reason;
}

TEST(LinearizabilityTest, EmptyHistoryIsLinearizable) {
  std::string reason;
  EXPECT_TRUE(CheckLinearizable({}, &reason));
}

TEST(LinearizabilityTest, ReadOfValueNeverWrittenIsRejected) {
  std::vector<LinearizabilityOp> history{Write("a", 0, 10), Read("z", 11, 20)};
  std::string reason;
  EXPECT_FALSE(CheckLinearizable(history, &reason));
}

TEST(LinearizabilityTest, ManyOperationsStillTerminate) {
  std::vector<LinearizabilityOp> history;
  std::string value;
  for (int i = 0; i < 20; i++) {
    value = "v" + std::to_string(i);
    history.push_back(Write(value, i * 10, i * 10 + 8));
    history.push_back(Read(value, i * 10 + 9, i * 10 + 9));
  }
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;
}

TEST(LinearizabilityTest, FailedWriteIsSkipped) {
  // 明确失败的写没有生效：读初始值成立；把它当生效写就会失败。
  std::vector<LinearizabilityOp> skipped{Write("a", 0, 10, Status::kFailed), Read("", 11, 20)};
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(skipped, &reason)) << reason;

  std::vector<LinearizabilityOp> saw_failed{Write("a", 0, 10, Status::kFailed), Read("a", 11, 20)};
  EXPECT_FALSE(CheckLinearizable(saw_failed, &reason));

  // 夹在两次成功写之间的失败写不能改变寄存器值。
  std::vector<LinearizabilityOp> between{
      Write("a", 0, 10),
      Write("b", 11, 20, Status::kFailed),
      Read("a", 21, 30),
  };
  EXPECT_TRUE(CheckLinearizable(between, &reason)) << reason;
}

TEST(LinearizabilityTest, FailedOrUnknownReadDoesNotConstrainHistory) {
  // 失败读/未知读没有形成观察值：与任何值都不冲突，也不要求写入过该值。
  std::vector<LinearizabilityOp> history{
      Write("a", 0, 10),
      Read("never-written", 11, 20, Status::kFailed),
      Read("also-never-written", 21, 30, Status::kUnknown),
      Read("a", 31, 40),
  };
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;
}

TEST(LinearizabilityTest, UnknownWriteMayBeSkippedOrTakeEffect) {
  // 未知写可以不生效：两次读都看到初始值。
  std::vector<LinearizabilityOp> skipped{
      Read("", 0, 5),
      Write("a", 6, 10, Status::kUnknown),
      Read("", 11, 15),
  };
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(skipped, &reason)) << "未知写可被跳过：" << reason;

  // 未知写也可以生效：后面读到 a。
  std::vector<LinearizabilityOp> applied{Write("a", 0, 10, Status::kUnknown), Read("a", 11, 20)};
  EXPECT_TRUE(CheckLinearizable(applied, &reason)) << "未知写可生效：" << reason;

  // 若未知写必须被当成生效，上面两条都会失败；下面这条无论是否生效都不成立
  // （a 被 b 覆盖后不可能再读回 a；若跳过 a，则前面那次读 a 无来源）。
  std::vector<LinearizabilityOp> bad{
      Write("a", 0, 10, Status::kUnknown),
      Read("a", 11, 20),
      Write("b", 21, 30),
      Read("a", 31, 40),
  };
  EXPECT_FALSE(CheckLinearizable(bad, &reason));

  // 未知写读到从未写过的值仍然失败。
  std::vector<LinearizabilityOp> never{Write("a", 0, 10, Status::kUnknown), Read("z", 11, 20)};
  EXPECT_FALSE(CheckLinearizable(never, &reason));
}

TEST(LinearizabilityTest, UnknownWriteInterleavesWithConcurrentWrites) {
  // 两个并发未知写，最后读到 b：允许 a 跳过/生效、b 生效。
  std::vector<LinearizabilityOp> history{
      Write("a", 0, 10, Status::kUnknown),
      Write("b", 5, 15, Status::kUnknown),
      Read("b", 16, 20),
  };
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;
}

TEST(LinearizabilityTest, CheckerHandles128And256Operations) {
  // 128 次写 + 128 次读 = 256，正好在容量上限内，必须判定线性一致。
  std::vector<LinearizabilityOp> history;
  history.reserve(256);
  for (int i = 0; i < 128; i++) {
    const std::string value = "v" + std::to_string(i);
    history.push_back(Write(value, i * 10, i * 10 + 4));
    history.push_back(Read(value, i * 10 + 5, i * 10 + 8));
  }
  ASSERT_EQ(history.size(), 256U);
  std::string reason;
  const auto started = std::chrono::steady_clock::now();
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
  EXPECT_LT(elapsed_ms, 5000) << "256-op check took " << elapsed_ms << " ms";

  // 超过上限必须明确拒绝并写明容量，而不是悄悄截断。
  history.push_back(Write("overflow", 2000, 2001));
  ASSERT_EQ(history.size(), 257U);
  reason.clear();
  EXPECT_FALSE(CheckLinearizable(history, &reason));
  EXPECT_NE(reason.find("history too large"), std::string::npos) << reason;
  EXPECT_NE(reason.find("256"), std::string::npos) << reason;
}

TEST(LinearizabilityTest, CheckerHandles128ConcurrentWritesWithReaders) {
  // 128 写 + 128 读，写两两重叠、读跟随其后：仍有大量并发候选，验证回溯不死循环。
  std::vector<LinearizabilityOp> history;
  history.reserve(256);
  for (int i = 0; i < 64; i++) {
    const std::string a = "a" + std::to_string(i);
    const std::string b = "b" + std::to_string(i);
    history.push_back(Write(a, i * 20, i * 20 + 12));
    history.push_back(Write(b, i * 20 + 5, i * 20 + 15));
    history.push_back(Read(a, i * 20 + 13, i * 20 + 14));
    history.push_back(Read(b, i * 20 + 18, i * 20 + 19));
  }
  ASSERT_EQ(history.size(), 256U);
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;
}

TEST(LinearizabilityTest, RejectsEndBeforeStart) {
  std::vector<LinearizabilityOp> history{Write("a", 10, 5)};
  std::string reason;
  EXPECT_FALSE(CheckLinearizable(history, &reason));
  EXPECT_NE(reason.find("ends before it starts"), std::string::npos) << reason;
}

}  // namespace bustub::replication
