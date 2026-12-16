//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// merge_filter_nlj_test.cpp
//
// Identification: test/optimizer/merge_filter_nlj_test.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "binder/binder.h"
#include "binder/bound_statement.h"
#include "catalog/catalog.h"
#include "common/bustub_instance.h"
#include "execution/plans/abstract_plan.h"
#include "execution/plans/filter_plan.h"
#include "execution/plans/hash_join_plan.h"
#include "execution/plans/nested_loop_join_plan.h"
#include "execution/plans/seq_scan_plan.h"
#include "gtest/gtest.h"
#include "optimizer/optimizer.h"
#include "planner/planner.h"

namespace bustub {
namespace {

/** @brief optimize a SELECT statement with the public Binder -> Planner -> Optimizer pipeline. */
auto BuildOptimizedPlan(BusTubInstance &db, const std::string &sql, bool force_starter_rule = false)
    -> AbstractPlanNodeRef {
  Binder binder(*db.catalog_);
  binder.ParseAndSave(sql);
  EXPECT_EQ(binder.statement_nodes_.size(), 1U) << sql;
  if (binder.statement_nodes_.empty()) {
    return nullptr;
  }
  auto stmt = binder.BindStatement(binder.statement_nodes_[0]);
  Planner planner(*db.catalog_);
  planner.PlanQuery(*stmt);
  Optimizer optimizer(*db.catalog_, force_starter_rule);
  return optimizer.Optimize(planner.plan_);
}

/** @brief count plan nodes of a given type in the whole subtree. */
auto CountPlanNodes(const AbstractPlanNodeRef &plan, PlanType type) -> size_t {
  if (plan == nullptr) {
    return 0;
  }
  size_t count = plan->GetType() == type ? 1U : 0U;
  for (const auto &child : plan->GetChildren()) {
    count += CountPlanNodes(child, type);
  }
  return count;
}

/** @brief execute a statement that is expected to succeed; aborts the calling helper on failure. */
void Exec(BusTubInstance &db, const std::string &sql) {
  StringVectorWriter writer;
  ASSERT_TRUE(db.ExecuteSql(sql, writer)) << sql;
}

/** @brief execute a SELECT and return rows sorted lexicographically (so tests do not depend on output order). */
auto QueryRowsSorted(BusTubInstance &db, const std::string &sql) -> std::vector<std::vector<std::string>> {
  StringVectorWriter writer;
  EXPECT_TRUE(db.ExecuteSql(sql, writer)) << sql;
  auto rows = writer.values_;
  std::sort(rows.begin(), rows.end());
  return rows;
}

auto RowStrings(std::initializer_list<std::vector<std::string>> rows) -> std::vector<std::vector<std::string>> {
  std::vector<std::vector<std::string>> result(rows);
  std::sort(result.begin(), result.end());
  return result;
}

}  // namespace

/** @brief a(id, val) and b(id, val) with normal matches, NULL keys, NULL filter columns and unmatched rows. */
class MergeFilterNLJTest : public ::testing::Test {
 protected:
  void SetUp() override {
    db_ = std::make_unique<BusTubInstance>();
    Exec(*db_, "create table a(id int, val int)");
    Exec(*db_, "create table b(id int, val int)");
    Exec(*db_, "insert into a values (1,10),(2,20),(3,30),(4,null),(5,null),(6,10)");
    Exec(*db_, "insert into b values (1,100),(2,200),(3,300),(5,500),(6,null),(7,700)");
  }

  std::unique_ptr<BusTubInstance> db_;
};

// C1: ON 非等值 + WHERE 跨表等值：WHERE 中的等值条件被合入 NLJ 谓词，随后被 NLJAsHashJoin 提取成哈希 key。
TEST_F(MergeFilterNLJTest, PlanEqualityInWhereEnablesHashJoin) {
  const std::string sql = "select * from a inner join b on a.val < b.val where a.id = b.id";
  auto plan = BuildOptimizedPlan(*db_, sql);
  ASSERT_NE(plan, nullptr);
  ASSERT_EQ(plan->GetType(), PlanType::Filter);
  const auto &filter = dynamic_cast<const FilterPlanNode &>(*plan);
  const auto child = filter.GetChildPlan();
  ASSERT_EQ(child->GetType(), PlanType::HashJoin);
  const auto &hash_join = dynamic_cast<const HashJoinPlanNode &>(*child);

  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  EXPECT_EQ(hash_join.GetJoinType(), JoinType::INNER);
  ASSERT_EQ(hash_join.LeftJoinKeyExpressions().size(), 1U);
  ASSERT_EQ(hash_join.RightJoinKeyExpressions().size(), 1U);
  EXPECT_EQ(hash_join.LeftJoinKeyExpressions()[0]->ToString(), "#0.0");
  EXPECT_EQ(hash_join.RightJoinKeyExpressions()[0]->ToString(), "#1.0");
  // 原 ON 的非等值条件成为 HashJoin 之上的残余 Filter，列引用已按 join 输出 schema 复原。
  EXPECT_EQ(filter.GetPredicate()->ToString(), "(#0.1<#0.3)");
}

// C2: ON 等值 + WHERE 单侧条件：顶层 Filter 消失，条件下推并合入左输入 SeqScan。
TEST_F(MergeFilterNLJTest, PlanSingleSideWherePushedIntoScan) {
  const std::string sql = "select * from a inner join b on a.id = b.id where a.val > 10";
  auto plan = BuildOptimizedPlan(*db_, sql);
  ASSERT_NE(plan, nullptr);
  ASSERT_EQ(plan->GetType(), PlanType::HashJoin);
  const auto &hash_join = dynamic_cast<const HashJoinPlanNode &>(*plan);

  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);
  ASSERT_EQ(hash_join.GetLeftPlan()->GetType(), PlanType::SeqScan);
  const auto &left_scan = dynamic_cast<const SeqScanPlanNode &>(*hash_join.GetLeftPlan());
  ASSERT_NE(left_scan.filter_predicate_, nullptr);
  EXPECT_EQ(left_scan.table_name_, "a");
  EXPECT_EQ(left_scan.filter_predicate_->ToString(), "(#0.1>10)");
  ASSERT_EQ(hash_join.GetRightPlan()->GetType(), PlanType::SeqScan);
  const auto &right_scan = dynamic_cast<const SeqScanPlanNode &>(*hash_join.GetRightPlan());
  EXPECT_EQ(right_scan.filter_predicate_, nullptr);
}

// C3: WHERE 含 OR 时不得合并，否则 NLJAsHashJoin 的 ContainsOr 守卫会让原本的 HashJoin 退化回 NLJ。
TEST_F(MergeFilterNLJTest, PlanOrInWhereKeepsHashJoin) {
  const std::string sql = "select * from a inner join b on a.id = b.id where a.val > 10 or b.val > 10";
  auto plan = BuildOptimizedPlan(*db_, sql);
  ASSERT_NE(plan, nullptr);
  ASSERT_EQ(plan->GetType(), PlanType::Filter);
  const auto &filter = dynamic_cast<const FilterPlanNode &>(*plan);
  ASSERT_EQ(filter.GetChildPlan()->GetType(), PlanType::HashJoin);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  EXPECT_EQ(filter.GetPredicate()->ToString(), "((#0.1>10)or(#0.3>10))");
}

// C4: 外连接的 WHERE 不能移入 ON（否则未匹配行的语义会改变）；LEFT JOIN 保持 Filter -> NLJ(Left)。
TEST_F(MergeFilterNLJTest, PlanLeftJoinWhereNotMerged) {
  const std::string sql = "select * from a left join b on a.val < b.val where b.id > 1";
  auto plan = BuildOptimizedPlan(*db_, sql);
  ASSERT_NE(plan, nullptr);
  ASSERT_EQ(plan->GetType(), PlanType::Filter);
  const auto &filter = dynamic_cast<const FilterPlanNode &>(*plan);
  ASSERT_EQ(filter.GetChildPlan()->GetType(), PlanType::NestedLoopJoin);
  const auto &nlj = dynamic_cast<const NestedLoopJoinPlanNode &>(*filter.GetChildPlan());
  EXPECT_EQ(nlj.GetJoinType(), JoinType::LEFT);
  EXPECT_EQ(nlj.Predicate()->ToString(), "(#0.1<#1.1)");
  EXPECT_EQ(filter.GetPredicate()->ToString(), "(#0.2>1)");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 0U);
}

// C5: CROSS JOIN 的恒真谓词快速路径仍把 WHERE 合入 NLJ，随后转成 HashJoin，无残余 Filter。
TEST_F(MergeFilterNLJTest, PlanCrossJoinTruePredicateStillMerged) {
  const std::string sql = "select * from a, b where a.id = b.id";
  auto plan = BuildOptimizedPlan(*db_, sql);
  ASSERT_NE(plan, nullptr);
  ASSERT_EQ(plan->GetType(), PlanType::HashJoin);
  const auto &hash_join = dynamic_cast<const HashJoinPlanNode &>(*plan);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::Filter), 0U);
  EXPECT_EQ(CountPlanNodes(plan, PlanType::NestedLoopJoin), 0U);
  ASSERT_EQ(hash_join.LeftJoinKeyExpressions().size(), 1U);
  ASSERT_EQ(hash_join.RightJoinKeyExpressions().size(), 1U);
  EXPECT_EQ(hash_join.LeftJoinKeyExpressions()[0]->ToString(), "#0.0");
  EXPECT_EQ(hash_join.RightJoinKeyExpressions()[0]->ToString(), "#1.0");
}

// C6: 强制 starter 规则时保持旧形状（Filter -> NLJ），证明扩展开关只作用于默认自定义流水线。
TEST_F(MergeFilterNLJTest, PlanForceStarterPathUnchanged) {
  const std::string sql = "select * from a inner join b on a.id = b.id where a.val > 10";
  auto plan = BuildOptimizedPlan(*db_, sql, /*force_starter_rule=*/true);
  ASSERT_NE(plan, nullptr);
  ASSERT_EQ(plan->GetType(), PlanType::Filter);
  const auto &filter = dynamic_cast<const FilterPlanNode &>(*plan);
  ASSERT_EQ(filter.GetChildPlan()->GetType(), PlanType::NestedLoopJoin);
  const auto &nlj = dynamic_cast<const NestedLoopJoinPlanNode &>(*filter.GetChildPlan());
  EXPECT_EQ(nlj.GetJoinType(), JoinType::INNER);
  EXPECT_EQ(nlj.Predicate()->ToString(), "(#0.0=#1.0)");
  EXPECT_EQ(filter.GetPredicate()->ToString(), "(#0.1>10)");
  EXPECT_EQ(CountPlanNodes(plan, PlanType::HashJoin), 0U);
}

TEST_F(MergeFilterNLJTest, ResultInnerJoinWithNulls) {
  const std::string sql = "select * from a inner join b on a.val < b.val where a.id = b.id";
  auto rows = QueryRowsSorted(*db_, sql);
  auto expected = RowStrings({{"1", "10", "1", "100"}, {"2", "20", "2", "200"}, {"3", "30", "3", "300"}});
  EXPECT_EQ(rows, expected);
}

TEST_F(MergeFilterNLJTest, ResultSingleSideWhere) {
  const std::string sql = "select * from a inner join b on a.id = b.id where a.val > 10";
  auto rows = QueryRowsSorted(*db_, sql);
  auto expected = RowStrings({{"2", "20", "2", "200"}, {"3", "30", "3", "300"}});
  EXPECT_EQ(rows, expected);
}

TEST_F(MergeFilterNLJTest, ResultLeftJoinWhereNotMovedIntoOn) {
  const std::string sql = "select * from a left join b on a.val < b.val where b.id > 1";
  auto rows = QueryRowsSorted(*db_, sql);
  // 若误把 WHERE 合入 ON，a 中 val 为 NULL 的 (4,null)/(5,null) 会以 NULL 扩展行保留，行数会变多。
  EXPECT_EQ(rows.size(), 16U);
}

// ============================================================================
// 基准（默认 DISABLED；用 --gtest_also_run_disabled_tests 显式运行）
// ============================================================================

namespace {

void SetOptimizerMode(BusTubInstance &db, bool force_starter) {
  StringVectorWriter writer;
  EXPECT_TRUE(db.ExecuteSql(std::string("set force_optimizer_starter_rule=") + (force_starter ? "yes" : "no"), writer));
}

auto ExplainOptimizedText(BusTubInstance &db, const std::string &query) -> std::string {
  StringVectorWriter writer;
  EXPECT_TRUE(db.ExecuteSql("explain (o) " + query, writer));
  if (!writer.values_.empty() && !writer.values_[0].empty()) {
    return writer.values_[0][0];
  }
  return "";
}

/**
 * @brief 计时范围是 ExecuteSql 的端到端时间（parse/bind/plan/optimize/execute + 结果写 StringVectorWriter）。
 * 调用方负责在计时前设置好 `force_optimizer_starter_rule`；这里只执行并校验结果行数。
 */
auto TimeJoinQueryOnce(BusTubInstance &db, const std::string &query, const std::string &label) -> double {
  StringVectorWriter writer;
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(db.ExecuteSql(query, writer)) << label << " timed run failed";
  const auto end = std::chrono::steady_clock::now();
  EXPECT_EQ(writer.values_.size(), 2000U) << label << " unexpected row count";
  return std::chrono::duration<double, std::milli>(end - start).count();
}

auto Median(std::vector<double> samples) -> double {
  std::sort(samples.begin(), samples.end());
  return samples[samples.size() / 2];
}

}  // namespace

/**
 * @brief 计划/耗时对比基准。
 * 数据：a(id,val) = (i, i+1000000)，b(id,val) = (i, i)，i = 0..1999（各 2000 行）。
 * 查询：select * from a inner join b on a.val = b.val + 1000000 where a.id = b.id;
 *   - 默认自定义流水线（改造后）：WHERE 的 a.id = b.id 被合入 NLJ 谓词并提取为 HashJoin key，ON 的算术等值成为残余 Filter。
 *   - 强制 starter 规则：保持旧形状 Filter -> NLJ（本规则不改 starter 行为），作为 NLJ 对照。
 */
TEST(MergeFilterNLJBenchmark, DISABLED_HashJoinVsNestedLoop) {
  auto db = std::make_unique<BusTubInstance>();
  {
    StringVectorWriter writer;
    ASSERT_TRUE(db->ExecuteSql("create table a(id int, val int)", writer));
    ASSERT_TRUE(db->ExecuteSql("create table b(id int, val int)", writer));
  }
  constexpr int kRows = 2000;
  constexpr int kBatch = 500;
  for (int base = 0; base < kRows; base += kBatch) {
    std::ostringstream insert_a;
    std::ostringstream insert_b;
    insert_a << "insert into a values ";
    insert_b << "insert into b values ";
    for (int i = base; i < base + kBatch; i++) {
      if (i != base) {
        insert_a << ",";
        insert_b << ",";
      }
      insert_a << "(" << i << "," << (i + 1000000) << ")";
      insert_b << "(" << i << "," << i << ")";
    }
    StringVectorWriter writer;
    ASSERT_TRUE(db->ExecuteSql(insert_a.str(), writer)) << "failed to seed table a at batch " << base;
    ASSERT_TRUE(db->ExecuteSql(insert_b.str(), writer)) << "failed to seed table b at batch " << base;
  }

  const std::string query =
      "select * from a inner join b on a.val = b.val + 1000000 where a.id = b.id";
  constexpr int kRounds = 3;

  // 打印两组的计划，确认两条路径确实不同（改造后：HashJoin vs NLJ）。
  SetOptimizerMode(*db, /*force_starter=*/false);
  const auto default_plan = ExplainOptimizedText(*db, query);
  SetOptimizerMode(*db, /*force_starter=*/true);
  const auto starter_plan = ExplainOptimizedText(*db, query);
  std::cout << "\n[BENCH default-custom PLAN]\n" << default_plan << "\n[BENCH forced-starter PLAN]\n" << starter_plan
            << std::endl;

  // 每组各 1 次 warm-up（含执行器/分配器预热）。
  SetOptimizerMode(*db, /*force_starter=*/false);
  (void)TimeJoinQueryOnce(*db, query, "default-custom warm-up");
  SetOptimizerMode(*db, /*force_starter=*/true);
  (void)TimeJoinQueryOnce(*db, query, "forced-starter warm-up");

  // 两组交替计时（奇偶轮交换先后顺序），抵消机器负载/频率漂移带来的顺序偏差；取中位数。
  std::vector<double> default_samples;
  std::vector<double> starter_samples;
  for (int i = 0; i < kRounds; i++) {
    const bool default_first = (i % 2 == 0);
    for (int phase = 0; phase < 2; phase++) {
      const bool run_default = (phase == 0) == default_first;
      SetOptimizerMode(*db, /*force_starter=*/!run_default);
      const double ms = TimeJoinQueryOnce(*db, query, run_default ? "default-custom" : "forced-starter");
      (run_default ? default_samples : starter_samples).emplace_back(ms);
    }
  }

  const double default_ms = Median(default_samples);
  const double starter_ms = Median(starter_samples);
  std::cout << "[BENCH SAMPLES] default-custom ms =";
  for (const double ms : default_samples) {
    std::cout << " " << ms;
  }
  std::cout << "\n[BENCH SAMPLES] forced-starter ms =";
  for (const double ms : starter_samples) {
    std::cout << " " << ms;
  }
  std::cout << "\n[BENCH RESULT] N=" << kRows << " rows/table (" << kRounds
            << " interleaved timed runs/group after 1 warm-up); default-custom median=" << default_ms
            << " ms; forced-starter median=" << starter_ms << " ms; speedup=" << (starter_ms / default_ms) << "x"
            << std::endl;
}

}  // namespace bustub
