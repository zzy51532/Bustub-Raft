//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// linearizability_test.cpp
//
// 线性一致性检查器本身的自测：已知可线性化/不可线性化的历史。
// 检查器写错的话，后面拿它验证集群就是自欺欺人。
//
//===----------------------------------------------------------------------===//

#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "replication/linearizability.h"

namespace bustub::replication {

namespace {

auto Write(const std::string &value, std::int64_t start, std::int64_t end) -> LinearizabilityOp {
  return LinearizabilityOp{LinearizabilityOp::Kind::kWrite, value, start, end};
}

auto Read(const std::string &value, std::int64_t start, std::int64_t end) -> LinearizabilityOp {
  return LinearizabilityOp{LinearizabilityOp::Kind::kRead, value, start, end};
}

}  // namespace

TEST(LinearizabilityTest, SequentialWritesAndReadsAreLinearizable) {
  std::vector<LinearizabilityOp> history{
      Write("a", 0, 10), Read("a", 11, 20), Write("b", 21, 30), Read("b", 31, 40),
  };
  std::string reason;
  EXPECT_TRUE(CheckLinearizable(history, &reason)) << reason;
}

TEST(LinearizabilityTest, StaleReadIsRejected) {
  // 写完 b 之后还读到 a：无论怎么排序都不成立。
  std::vector<LinearizabilityOp> history{
      Write("a", 0, 10), Write("b", 11, 20), Read("a", 21, 30),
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

}  // namespace bustub::replication
