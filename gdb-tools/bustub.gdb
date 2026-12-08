# ============================================================================
#  BusTub 专用 GDB 初始化脚本  (BusTub 2025.8 / CMU 15-445)
#
#  用法（在 build 目录下）：
#      gdb -x ../gdb-tools/bustub.gdb --args bin/bustub-shell.exe
#  或者：
#      gdb -x gdb-tools/bustub.gdb bin/bustub-shell.exe     # 在仓库根目录
#
#  这个脚本只做三件事：调好显示、挂上 libstdc++ 美化打印、定义一批断点快捷命令。
#  它不会自动 run，也不会改任何源码。
# ============================================================================

# ---------- 1. 基本设置 ----------
# 注意：gdb 命令文件里 # 只能整行注释，不能像 shell 那样写在命令后面
# 不要按回车翻页
set pagination off
# 退出、覆盖断点时不问 yes/no
set confirm off
# 结构体多行缩进显示
set print pretty on
# 打印容器时不省略元素
set print elements 0
set print array on
set print array-indexes on
set print demangle on
# 允许给暂时找不到符号的函数下断点（模板/未实例化时有用）
set breakpoint pending on
# 反汇编用 Intel 语法，默认 AT&T 更难读
set disassembly-flavor intel
set width 0
set height 0

# ---------- 2. libstdc++ 容器美化打印 ----------
# MSYS2 的 gdb 包不自带 std::vector / std::string 的 pretty printer，
# 这里直接借用 MinGW GCC 自带的那份（路径用通配符，换工具链也不用改）。
python
import sys, glob, warnings
warnings.filterwarnings("ignore")
_loaded = False
for _d in glob.glob("C:/mingw/mingw-w64-gcc-*/share/gcc-*/python"):
    if _d not in sys.path:
        sys.path.insert(0, _d)
    try:
        from libstdcxx.v6.printers import register_libstdcxx_printers
        register_libstdcxx_printers(None)
        _loaded = True
        break
    except Exception as _e:
        pass
print("[bustub.gdb] libstdc++ pretty printers: %s" % ("ON" if _loaded else "FAILED"))
end

# ---------- 3. 断点快捷命令：SQL 处理流水线 ----------
# 一条 SQL 的完整生命周期：
#   ExecuteSqlTxn -> Binder::ParseAndSave -> Planner::PlanQuery -> Optimizer::Optimize
#                 -> ExecutorFactory::CreateExecutor -> ExecutionEngine::Execute
#                 -> 各算子 Next()

define bsql
  break bustub::BusTubInstance::ExecuteSqlTxn
end
document bsql
  断在每一条 SQL 的执行入口（能看到 sql 字符串和事务指针）。实测 bustub_instance.cpp:321
end

define bparse
  break bustub::Binder::ParseAndSave
end
document bparse
  断在语法分析 + 绑定（binder.cpp:60），之后可以用 p statement 之类看绑定结果
end

define bplan
  break bustub::Planner::PlanQuery
end
document bplan
  断在逻辑计划生成（planner.cpp:38）
end

define bplanselect
  break bustub::Planner::PlanSelect
end
document bplanselect
  断在 SELECT 计划生成（plan_select.cpp:47）
end

define bopt
  break bustub::Optimizer::Optimize
end
document bopt
  断在优化器入口（optimizer.cpp:20），单步进去能看到每条优化规则
end

define bfactory
  break bustub::ExecutorFactory::CreateExecutor
end
document bfactory
  断在「计划节点 -> 执行器」的构造点（executor_factory.cpp:58）
end

define bexec
  break bustub::ExecutionEngine::Execute
end
document bexec
  断在执行引擎入口（注意：该函数会被内联，gdb 可能显示在 atomic_base.h 里）
end

# ---------- 4. 断点快捷命令：各个算子 ----------
define bscan
  break bustub::SeqScanExecutor::Next
end
document bscan
  顺序扫描算子（全表扫描）
end

define bidxscan
  break bustub::IndexScanExecutor::Next
end
document bidxscan
  索引扫描算子
end

define bproj
  break bustub::ProjectionExecutor::Next
end
document bproj
  投影算子（SELECT 列表）
end

define bfilter
  break bustub::FilterExecutor::Next
end
document bfilter
  过滤算子（WHERE）
end

define bnlj
  break bustub::NestedLoopJoinExecutor::Next
end
document bnlj
  嵌套循环连接
end

define bnij
  break bustub::NestedIndexJoinExecutor::Next
end
document bnij
  索引嵌套循环连接
end

define bhashjoin
  break bustub::HashJoinExecutor::Next
end
document bhashjoin
  哈希连接
end

define bagg
  break bustub::AggregationExecutor::Next
end
document bagg
  聚合算子（GROUP BY / 聚合函数）
end

define binsert
  break bustub::InsertExecutor::Next
end
document binsert
  INSERT 算子
end

define bupdate
  break bustub::UpdateExecutor::Next
end
document bupdate
  UPDATE 算子
end

define bdelete
  break bustub::DeleteExecutor::Next
end
document bdelete
  DELETE 算子
end

define blimit
  break bustub::LimitExecutor::Next
end
document blimit
  LIMIT 算子
end

define btopn
  break bustub::TopNExecutor::Next
end
document btopn
  ORDER BY ... LIMIT n 的 TopN 算子
end

define bvalues
  break bustub::ValuesExecutor::Next
end
document bvalues
  VALUES 子句算子
end

define bwindow
  break bustub::WindowFunctionExecutor::Next
end
document bwindow
  窗口函数算子
end

define bsort
  rbreak SortExecutor.*Next
end
document bsort
  排序算子（类在外部归并排序实现里还有一份，所以用 rbreak 一次全下）
end

# ---------- 5. 断点快捷命令：存储层 ----------
define bpage
  break bustub::BufferPoolManager::FetchPage
end
document bpage
  缓冲池取页（buffer_pool_manager.cpp:131）
end

define bnewpage
  break bustub::BufferPoolManager::NewPage
end
document bnewpage
  缓冲池新建页（buffer_pool_manager.cpp:124）
end

define binserttuple
  break bustub::TableHeap::InsertTuple
end
document binserttuple
  表堆插入元组（table_heap.cpp:70），能连带看到 WAL 日志写入
end

define bgettuple
  break bustub::TableHeap::GetTuple
end
document bgettuple
  表堆按 RID 取元组（table_heap.cpp:156）
end

define btree
  rbreak BPlusTree.*Insert
  rbreak BPlusTree.*GetValue
  rbreak BPlusTree.*Remove
end
document btree
  B+ 树读/写/删。模板类必须用 rbreak，会一次下很多个（每种 key 类型一个）
end

# ---------- 6. 断点快捷命令：事务 / 并发 ----------
define bbegin
  break bustub::TransactionManager::Begin
end
document bbegin
  事务开始（transaction_manager.cpp:44）
end

define bcommit
  break bustub::TransactionManager::Commit
end
document bcommit
  事务提交（transaction_manager.cpp:160）
end

# ---------- 7. 小工具 ----------
define show-sql
  p sql
end
document show-sql
  停在 ExecuteSqlTxn / ExecuteSql 时，打印当前正在执行的 SQL 文本
end

define tuplestart
  p *(tuples._M_impl._M_start)
end
document tuplestart
  -O2 下 p tuples[0] 会报 "Could not find operator[]"，用这个看批里的第 0 个元组
end

define where
  bt 12
end
document where
  打印 12 层调用栈（比默认 bt 更适合 BusTub 这种深栈）
end

echo [bustub.gdb] BusTub GDB 脚本已加载。输入 help bsql / help bscan 等查看快捷断点。\n
