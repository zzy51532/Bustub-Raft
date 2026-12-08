//===----------------------------------------------------------------------===//
//
//                         BusTub
//
// log_recovery_test.cpp
//
// Identification: test/recovery/log_recovery_test.cpp
//
// Copyright (c) 2015-2025, Carnegie Mellon University Database Group
//
//===----------------------------------------------------------------------===//

#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "catalog/catalog.h"
#include "catalog/column.h"
#include "catalog/schema.h"
#include "common/bustub_instance.h"
#include "common/config.h"
#include "concurrency/transaction_manager.h"
#include "gtest/gtest.h"
#include "recovery/log_manager.h"
#include "recovery/log_recovery.h"
#include "storage/page/table_page.h"
#include "storage/table/table_heap.h"
#include "storage/table/tuple.h"
#include "type/value_factory.h"

namespace bustub {

static const std::filesystem::path db_fname("test_logrecovery.bustub");
static const std::filesystem::path log_fname("test_logrecovery.log");

static void Step(const char *msg) { std::cout << "[STEP] " << msg << std::endl; }

/**
 * 端到端验证 WAL + 崩溃恢复：
 *   1. 启动日志线程（enable_logging = true），表堆的每次写操作都会写 WAL；
 *   2. 一个事务插入 2 行后提交；另一个事务插入 1 行后**不提交**；
 *   3. 强制把日志刷盘，然后直接析构实例 —— 模拟崩溃（脏页不落盘，日志已在磁盘上）；
 *   4. 重新打开数据库，调用 LogRecovery::Redo()/Undo()；
 *   5. 校验：已提交的 2 行被重做出来且可见；未提交的 1 行被回滚（标记为已删除）。
 */
// NOLINTNEXTLINE
TEST(LogRecoveryTest, RedoCommittedAndUndoUncommitted) {
  remove(db_fname);
  remove(log_fname);

  std::vector<Column> cols;
  cols.emplace_back("v", TypeId::INTEGER);
  Schema schema{cols};

  const auto make_tuple = [&schema](int32_t v) -> Tuple {
    std::vector<Value> values;
    values.emplace_back(ValueFactory::GetIntegerValue(v));
    return Tuple{values, &schema};
  };

  page_id_t first_page_id = INVALID_PAGE_ID;
  std::optional<RID> committed[2];
  std::optional<RID> uncommitted;

  {
    Step("open instance #1");
    auto ins = std::make_unique<BusTubInstance>(db_fname);
    ASSERT_NE(ins->buffer_pool_manager_, nullptr);

    Step("start flush thread");
    ins->log_manager_->RunFlushThread();
    ASSERT_TRUE(enable_logging);

    Step("create table");
    Transaction *txn = ins->txn_manager_->Begin();
    auto table_info = ins->catalog_->CreateTable(txn, "t", schema);
    auto *heap = table_info->table_.get();
    first_page_id = heap->GetFirstPageId();

    Step("insert committed rows");
    committed[0] = heap->InsertTuple(TupleMeta{0, false}, make_tuple(11), nullptr, txn, table_info->oid_);
    committed[1] = heap->InsertTuple(TupleMeta{0, false}, make_tuple(22), nullptr, txn, table_info->oid_);
    ASSERT_TRUE(committed[0].has_value());
    ASSERT_TRUE(committed[1].has_value());
    ins->txn_manager_->Commit(txn);

    Step("insert uncommitted row");
    Transaction *txn2 = ins->txn_manager_->Begin();
    uncommitted = heap->InsertTuple(TupleMeta{0, false}, make_tuple(33), nullptr, txn2, table_info->oid_);
    ASSERT_TRUE(uncommitted.has_value());

    Step("force flush + stop thread");
    ins->log_manager_->ForceFlush();
    ins->log_manager_->StopFlushThread();

    Step("crash (destroy instance #1)");
    ins.reset();
  }
  Step("instance #1 destroyed");
  ASSERT_FALSE(enable_logging);
  ASSERT_NE(first_page_id, INVALID_PAGE_ID);

  {
    Step("open instance #2");
    auto ins = std::make_unique<BusTubInstance>(db_fname);

    Step("check page is empty before recovery");
    {
      auto guard = ins->buffer_pool_manager_->ReadPage(first_page_id);
      const auto *page = guard.As<TablePage>();
      EXPECT_EQ(page->GetNumTuples(), 0U) << "崩溃前脏页没有落盘，重做之前应该是空的";
    }

    Step("run recovery");
    LogRecovery log_recovery(ins->disk_manager_.get(), ins->buffer_pool_manager_.get());
    log_recovery.Redo();
    Step("redo done");
    log_recovery.Undo();
    Step("undo done");

    Step("verify");
    {
      auto guard = ins->buffer_pool_manager_->ReadPage(first_page_id);
      const auto *page = guard.As<TablePage>();

      ASSERT_GE(page->GetNumTuples(), 3U);
      for (int i = 0; i < 2; i++) {
        const auto rid = *committed[i];
        auto [meta, tuple] = page->GetTuple(rid);
        EXPECT_FALSE(meta.is_deleted_) << "已提交的元组 " << i << " 不应该被回滚";
        EXPECT_EQ(tuple.GetValue(&schema, 0).GetAs<int32_t>(), i == 0 ? 11 : 22);
      }

      auto [meta, tuple] = page->GetTuple(*uncommitted);
      EXPECT_TRUE(meta.is_deleted_) << "未提交事务插入的元组必须被回滚";
    }

    Step("flush + shutdown");
    ins->buffer_pool_manager_->FlushAllPages();
    ins.reset();
  }

  remove(db_fname);
  remove(log_fname);
  Step("done");
}

}  // namespace bustub