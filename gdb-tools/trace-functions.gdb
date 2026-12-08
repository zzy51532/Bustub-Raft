# ============================================================================
#  BusTub 函数调用跟踪脚本（不改源码、不重新编译）
#
#  效果：把「运行一条 SQL 时依次调用了哪些函数」自动打印出来，然后自动继续执行。
#
#  用法（在 build 目录下）：
#      gdb -q -x ../gdb-tools/trace-functions.gdb --args bin/bustub-shell.exe
#      (gdb) run < demo.sql
#
#  想少打一点：
#      (gdb) set $trace_nostop = 1     # 需要在下 run 之前设置
#  想自己增删跟踪对象：直接改下面 python 块里的 TARGETS 列表。
# ============================================================================

set pagination off
set confirm off
set print elements 0
set breakpoint pending on
set width 0
set height 0

python
import sys, glob, warnings
warnings.filterwarnings("ignore")
for _d in glob.glob("C:/mingw/mingw-w64-gcc-*/share/gcc-*/python"):
    if _d not in sys.path:
        sys.path.insert(0, _d)
    try:
        from libstdcxx.v6.printers import register_libstdcxx_printers
        register_libstdcxx_printers(None)
        break
    except Exception:
        pass
end

python
import gdb

# --- 跟踪哪些函数 ---------------------------------------------------------
# 顺序无所谓，命中顺序就是真实调用顺序。
TARGETS = [
    # SQL 流水线（每条语句一次）
    "bustub::Binder::ParseAndSave",
    "bustub::Planner::PlanQuery",
    "bustub::Planner::PlanSelect",
    "bustub::Optimizer::Optimize",
    # 执行器构造与驱动
    "bustub::ExecutorFactory::CreateExecutor",
    "bustub::ExecutionEngine::Execute",
    # 算子（每批元组一次，输出会比较密）
    "bustub::ValuesExecutor::Next",
    "bustub::SeqScanExecutor::Next",
    "bustub::IndexScanExecutor::Next",
    "bustub::FilterExecutor::Next",
    "bustub::ProjectionExecutor::Next",
    "bustub::NestedLoopJoinExecutor::Next",
    "bustub::NestedIndexJoinExecutor::Next",
    "bustub::HashJoinExecutor::Next",
    "bustub::AggregationExecutor::Next",
    "bustub::LimitExecutor::Next",
    "bustub::TopNExecutor::Next",
    "bustub::InsertExecutor::Next",
    "bustub::UpdateExecutor::Next",
    "bustub::DeleteExecutor::Next",
    # 存储层（很密，默认注释掉，需要时自行打开）
    # "bustub::BufferPoolManager::FetchPage",
    # "bustub::BufferPoolManager::NewPage",
    # "bustub::TableHeap::InsertTuple",
    # "bustub::TableHeap::GetTuple",
    # 事务
    "bustub::TransactionManager::Begin",
    "bustub::TransactionManager::Commit",
]

_counter = {"n": 0}


class FnTracer(gdb.Breakpoint):
    """命中即打印函数名，然后自动继续（stop() 返回 False）。"""

    def __init__(self, spec):
        super().__init__(spec, internal=False)
        self.silent = True
        self.spec = spec

    def stop(self):
        _counter["n"] += 1
        sys.stderr.write("[trace %4d] %s\n" % (_counter["n"], self.spec))
        sys.stderr.flush()
        return False


class SqlTracer(gdb.Breakpoint):
    """在每条 SQL 的执行入口把 SQL 文本打出来，便于对齐上下文。"""

    def __init__(self):
        super().__init__("bustub::BusTubInstance::ExecuteSqlTxn", internal=False)
        self.silent = True

    def stop(self):
        try:
            sql = gdb.parse_and_eval("sql")
            sys.stderr.write("\n===== SQL: %s\n" % str(sql))
        except Exception as e:
            sys.stderr.write("\n===== SQL: <unavailable: %s>\n" % e)
        sys.stderr.flush()
        return False


_ok, _bad = 0, 0
for _t in TARGETS:
    try:
        FnTracer(_t)
        _ok += 1
    except Exception as _e:
        _bad += 1
        gdb.write("[trace] 无法在 %s 下断点: %s\n" % (_t, _e))
try:
    SqlTracer()
except Exception as _e:
    gdb.write("[trace] SQL 断点失败: %s\n" % _e)

gdb.write("[trace] 已布点 %d 个函数（失败 %d 个）。现在执行 run < 你的.sql\n" % (_ok, _bad))
end
